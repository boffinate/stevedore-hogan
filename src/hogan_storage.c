/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Hogan, configuration A: a Vinyl stevedore that serves objects from RAM
 * through Vinyl's SML object methods and saves every finished object to
 * RocksDB. Metadata (expiry, ban time, attributes) goes to the "meta" column
 * family; bodies go to the "body" column family, which has BlobDB enabled.
 *
 * When RAM is full, the body of an idle saved object is dropped and read back
 * from RocksDB on its next delivery. Headers and the objcore stay in RAM, so
 * lookup, Vary, the ban lurker and the expiry thread never wait for disk.
 *
 * The allocator accounting follows Vinyl's storage_malloc.c.
 *
 * Arguments: -s name=hogan,<directory>,<ram size>[,key=value...]
 *   memtable=<bytes>	body write buffer, up to three of them; meta gets
 *			a quarter of it, up to two (default 16M)
 *   blockcache=<bytes>	RocksDB block cache for metadata (default 16M)
 *
 * The RAM size covers bodies and object headers only. RocksDB's memtables
 * and block cache come on top, so at the defaults cache-main can use up to
 * about 72M more than the RAM size, plus Vinyl's own memory.
 *   min_blob=<bytes>	smallest body stored as a blob (default 0)
 *   sync=0|1		fsync the WAL on every write (default 0)
 *   direct_reads=0|1	open SST and blob files for reading with O_DIRECT,
 *			bypassing the page cache (default 0). Flush and
 *			compaction writes stay buffered.
 */

#include "config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <rocksdb/c.h>

#include "cache/cache_int.h"
#include "cache/cache_obj.h"
#include "cache/cache_objhead.h"
#include "common/heritage.h"

#include "storage/storage.h"
#include "storage/storage_simple.h"

#include "vnum.h"
#include "vtim.h"

#include "VSC_hogan.h"

#define HOGAN_STRIPES		256
#define HOGAN_EVICT_SCAN	64

#define HOGAN_META_MAGIC	0x314d4748	/* "HGM1" */
#define HOGAN_META_VERSION	1

static const char hogan_bans_key[] = "bans";
static const char hogan_ban_prefix[] = "ban+";

struct hogan_obj {
	unsigned		magic;
#define HOGAN_OBJ_MAGIC		0x484f424a
	/* Changed only with atomic or/and, because PERSISTED is set under a
	 * meta stripe while EVICTED and LISTED change under res_mtx. */
	unsigned		flags;
#define HO_F_PERSISTED		(1U << 0)
#define HO_F_EVICTED		(1U << 1)
#define HO_F_LISTED		(1U << 2)
	uint64_t		id;
	struct objcore		*oc;
	VTAILQ_ENTRY(hogan_obj)	list;
	uint64_t		body_len;
	vtim_real		touched;
	/* What the meta record on disk holds, so an event that changes
	 * neither (OEV_TTLCHG follows every insert into the expiry heap)
	 * skips the rewrite. Read and written under the meta stripe. */
	vtim_real		saved_t_origin;
	float			saved_ttl;
	float			saved_grace;
	float			saved_keep;
	vtim_real		saved_ban_t;
};

struct hogan_sc {
	unsigned		magic;
#define HOGAN_SC_MAGIC		0x686f6761
	char			*path;
	VCL_BYTES		mem_max;
	size_t			memtable;
	size_t			blockcache;
	uint64_t		min_blob;
	int			sync;
	int			direct_reads;

	const struct stevedore	*stv;
	struct VSC_hogan	*stats;

	struct lock		mtx;
	VCL_BYTES		mem_alloc;

	pthread_mutex_t		res_mtx;
	VTAILQ_HEAD(, hogan_obj) res_list;

	/* Serialise body reloads of one object. Held across a RocksDB read
	 * and hogan_alloc(). */
	pthread_mutex_t		stripes[HOGAN_STRIPES];
	/* Serialise metadata writes of one object, so a TTL or ban change
	 * cannot be overtaken by an older record. A leaf lock: the event
	 * callback takes it with oh->mtx held (BAN_CheckObject in
	 * HSH_Lookup), so nothing that can block on oh->mtx or on a body
	 * read may be done under it. */
	pthread_mutex_t		meta_stripes[HOGAN_STRIPES];

	uint64_t		next_id;
	uint64_t		ban_seq;
	int			closing;
	pthread_t		loader;

	rocksdb_t		*db;
	rocksdb_options_t	*dbopt;
	rocksdb_options_t	*metaopt;
	rocksdb_options_t	*bodyopt;
	rocksdb_cache_t		*cache;
	rocksdb_block_based_table_options_t *bbto;
	rocksdb_column_family_handle_t *cf_default;
	rocksdb_column_family_handle_t *cf_meta;
	rocksdb_column_family_handle_t *cf_body;
	rocksdb_writeoptions_t	*wopt;
	rocksdb_readoptions_t	*ropt;
};

struct hogan_st {
	unsigned		magic;
#define HOGAN_ST_MAGIC		0x48535432
	struct storage		s;
	size_t			sz;
	struct hogan_sc		*sc;
};

/* Fixed attribute bytes, in obj_attr.h order. */
#define OBJ_FIXATTR(U, l, s)	+ (s)
static const size_t hogan_fa_size = 0
#include "tbl/obj_attr.h"
    ;

struct hogan_meta {
	uint32_t		magic;
	uint16_t		version;
	uint16_t		oa_present;
	uint8_t			digest[DIGEST_LEN];
	double			t_origin;
	float			ttl;
	float			grace;
	float			keep;
	uint32_t		fa_size;
	double			ban_t;
	uint64_t		body_len;
	uint32_t		vary_len;
	uint32_t		headers_len;
	uint32_t		esidata_len;
	uint32_t		pad;
	/* followed by fixed attributes, vary, headers, esidata */
};

static struct obj_methods hogan_methods;
static struct VSC_lck *lck_hogan;

static inline struct hogan_obj *
hogan_ho(const struct objcore *oc)
{
	struct hogan_obj *ho;

	CAST_OBJ_NOTNULL(ho, (void *)oc->stobj->priv2, HOGAN_OBJ_MAGIC);
	return (ho);
}

static inline struct hogan_sc *
hogan_sc_of(const struct objcore *oc)
{
	struct hogan_sc *sc;

	CHECK_OBJ_NOTNULL(oc->stobj->stevedore, STEVEDORE_MAGIC);
	CAST_OBJ_NOTNULL(sc, oc->stobj->stevedore->priv, HOGAN_SC_MAGIC);
	return (sc);
}

static inline void
hogan_key(uint64_t id, char key[8])
{
	int i;

	/* Big-endian, so RocksDB order matches allocation order. */
	for (i = 7; i >= 0; i--) {
		key[i] = (char)(id & 0xff);
		id >>= 8;
	}
}

static inline uint64_t
hogan_key_id(const char *key)
{
	uint64_t id = 0;
	int i;

	for (i = 0; i < 8; i++)
		id = (id << 8) | (uint8_t)key[i];
	return (id);
}

static inline unsigned
hogan_flags(const struct hogan_obj *ho)
{
	return (__atomic_load_n(&ho->flags, __ATOMIC_ACQUIRE));
}

static inline void
hogan_flag_set(struct hogan_obj *ho, unsigned f)
{
	(void)__atomic_fetch_or(&ho->flags, f, __ATOMIC_ACQ_REL);
}

static inline void
hogan_flag_clear(struct hogan_obj *ho, unsigned f)
{
	(void)__atomic_fetch_and(&ho->flags, ~f, __ATOMIC_ACQ_REL);
}

#define HSTAT_ADD(sc, f, n) \
	(void)__atomic_add_fetch(&(sc)->stats->f, (n), __ATOMIC_RELAXED)
#define HSTAT_SUB(sc, f, n) \
	(void)__atomic_sub_fetch(&(sc)->stats->f, (n), __ATOMIC_RELAXED)

/*--------------------------------------------------------------------
 * RAM allocator
 */

static size_t hogan_evict(struct hogan_sc *sc, size_t want);

static struct storage *
hogan_alloc(const struct stevedore *stv, size_t size)
{
	struct hogan_sc *sc;
	struct hogan_st *hs;
	unsigned attempt;
	int ok = 0;
	void *p;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	assert(size <= UINT_MAX);

	for (attempt = 0; ; attempt++) {
		Lck_Lock(&sc->mtx);
		if (attempt == 0)
			sc->stats->c_req++;
		if (sc->mem_alloc + (VCL_BYTES)size <= sc->mem_max) {
			sc->mem_alloc += size;
			sc->stats->g_bytes += size;
			sc->stats->g_space -= size;
			ok = 1;
		}
		Lck_Unlock(&sc->mtx);
		if (ok)
			break;
		/* Dropping bodies only helps once the evictions land; a
		 * concurrent allocator can take the space first, so retry a
		 * few times before giving up to Vinyl's LRU nuke. */
		if (attempt >= 4 || hogan_evict(sc, size) == 0) {
			Lck_Lock(&sc->mtx);
			sc->stats->c_fail++;
			Lck_Unlock(&sc->mtx);
			return (NULL);
		}
	}

	p = malloc(size);
	ALLOC_OBJ(hs, HOGAN_ST_MAGIC);
	if (p == NULL || hs == NULL) {
		free(p);
		free(hs);
		Lck_Lock(&sc->mtx);
		sc->mem_alloc -= size;
		sc->stats->g_bytes -= size;
		sc->stats->g_space += size;
		sc->stats->c_fail++;
		Lck_Unlock(&sc->mtx);
		return (NULL);
	}
	hs->sc = sc;
	hs->sz = size;
	hs->s.magic = STORAGE_MAGIC;
	hs->s.priv = hs;
	hs->s.ptr = p;
	hs->s.len = 0;
	hs->s.space = size;
	return (&hs->s);
}

static void
hogan_free(struct storage *s)
{
	struct hogan_sc *sc;
	struct hogan_st *hs;

	CHECK_OBJ_NOTNULL(s, STORAGE_MAGIC);
	CAST_OBJ_NOTNULL(hs, s->priv, HOGAN_ST_MAGIC);
	sc = hs->sc;
	assert(hs->sz == hs->s.space);
	Lck_Lock(&sc->mtx);
	sc->mem_alloc -= hs->sz;
	sc->stats->g_bytes -= hs->sz;
	sc->stats->g_space += hs->sz;
	Lck_Unlock(&sc->mtx);
	free(hs->s.ptr);
	FREE_OBJ(hs);
}

static VCL_BYTES
hogan_used_space(const struct stevedore *stv)
{
	struct hogan_sc *sc;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	return (sc->mem_alloc);
}

static VCL_BYTES
hogan_free_space(const struct stevedore *stv)
{
	struct hogan_sc *sc;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	return (sc->mem_max - sc->mem_alloc);
}

/*--------------------------------------------------------------------
 * Dropping bodies from RAM
 *
 * Only a saved object with no user but the expiry thread may lose its body.
 * Every reader of a body (delivery, ESI, conditional fetch) holds a
 * reference, and references are taken under oh->mtx. The one remaining
 * reference must be the expiry reference: once an object is killed or
 * expired that reference goes away, and refcnt == 1 can then belong to a
 * client still delivering it. OC_EF_REFD is cleared before the expiry
 * reference is dropped, so seeing it set under oh->mtx with refcnt == 1
 * means nobody is reading the body and nobody can start until we unlock.
 *
 * A killed object (OC_F_DYING) that the expiry thread has not reached yet
 * is the best victim of all: lookups skip it, so its body will never be
 * read again. A mass kill (a cachetag purge of a tag every object carries)
 * leaves RAM full of these. Skipping them makes every allocation fail;
 * Vinyl's LRU nuke then scans the whole LRU under its mutex, the expiry
 * thread waits for that mutex to free the killed objects, RAM stays full
 * and fetches fail mid-body.
 *
 * Lock order is res_mtx then oh->mtx. Vinyl calls into hogan with oh->mtx
 * held (the event callback from BAN_CheckObject), so waiting for oh->mtx
 * here would put hogan one callback change away from a deadlock. It is
 * only tried; a contended objhead is usually one whose objects are in use.
 */

static size_t
hogan_evict(struct hogan_sc *sc, size_t want)
{
	struct storagehead victims;
	struct storage *st, *stn;
	struct hogan_obj *ho;
	struct objcore *oc;
	struct objhead *oh;
	struct object *o;
	unsigned scanned = 0, n = 0;
	size_t freed = 0, bytes = 0;

	VTAILQ_INIT(&victims);
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	while (freed < want && scanned++ < HOGAN_EVICT_SCAN) {
		ho = VTAILQ_FIRST(&sc->res_list);
		if (ho == NULL)
			break;
		CHECK_OBJ_NOTNULL(ho, HOGAN_OBJ_MAGIC);
		VTAILQ_REMOVE(&sc->res_list, ho, list);
		oc = ho->oc;
		CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
		oh = oc->objhead;
		if (oh == NULL || Lck_Trylock(&oh->mtx)) {
			VTAILQ_INSERT_TAIL(&sc->res_list, ho, list);
			continue;
		}
		if (oc->refcnt != 1 || oc->boc != NULL ||
		    !(oc->exp_flags & OC_EF_REFD) ||
		    (oc->flags & (OC_F_BUSY | OC_F_PRIVATE))) {
			Lck_Unlock(&oh->mtx);
			VTAILQ_INSERT_TAIL(&sc->res_list, ho, list);
			continue;
		}
		CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
		VTAILQ_FOREACH(st, &o->list, list)
			freed += st->space;
		VTAILQ_CONCAT(&victims, &o->list, list);
		hogan_flag_clear(ho, HO_F_LISTED);
		hogan_flag_set(ho, HO_F_EVICTED);
		Lck_Unlock(&oh->mtx);
		bytes += ho->body_len;
		n++;
	}
	PTOK(pthread_mutex_unlock(&sc->res_mtx));

	VTAILQ_FOREACH_SAFE(st, &victims, list, stn) {
		VTAILQ_REMOVE(&victims, st, list);
		hogan_free(st);
	}
	if (n > 0) {
		HSTAT_ADD(sc, c_evict, n);
		HSTAT_ADD(sc, c_evict_bytes, bytes);
		HSTAT_SUB(sc, g_resident, n);
		HSTAT_ADD(sc, g_ondisk, n);
	}
	return (freed);
}

/*--------------------------------------------------------------------
 * Metadata records
 */

static inline vtim_real
hogan_ban_t(const struct objcore *oc)
{

	return (oc->ban != NULL ? BAN_Time(oc->ban) : 0.0);
}

/* Call with the meta stripe held. */
static void
hogan_saved_set(struct hogan_obj *ho, const struct objcore *oc)
{

	ho->saved_t_origin = oc->t_origin;
	ho->saved_ttl = oc->ttl;
	ho->saved_grace = oc->grace;
	ho->saved_keep = oc->keep;
	ho->saved_ban_t = hogan_ban_t(oc);
}

/* Call with the meta stripe held. */
static int
hogan_saved_same(const struct hogan_obj *ho, const struct objcore *oc)
{

	return (ho->saved_t_origin == oc->t_origin &&
	    ho->saved_ttl == oc->ttl &&
	    ho->saved_grace == oc->grace &&
	    ho->saved_keep == oc->keep &&
	    ho->saved_ban_t == hogan_ban_t(oc));
}

static void *
hogan_meta_build(struct objcore *oc, const struct object *o,
    uint64_t body_len, size_t *lenp)
{
	struct hogan_meta *m;
	const uint8_t *esi = NULL;
	uint32_t esi_len = 0;
	size_t len;
	uint8_t *p;

	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	CHECK_OBJ_NOTNULL(oc->objhead, OBJHEAD_MAGIC);
	CHECK_OBJ_NOTNULL(o, OBJECT_MAGIC);

	if (o->aa_esidata != NULL) {
		esi = o->aa_esidata->ptr;
		esi_len = o->aa_esidata->len;
	}
	len = sizeof *m + hogan_fa_size + o->va_vary_len +
	    o->va_headers_len + esi_len;
	m = calloc(1, len);
	if (m == NULL)
		return (NULL);
	m->magic = HOGAN_META_MAGIC;
	m->version = HOGAN_META_VERSION;
	m->oa_present = oc->oa_present;
	memcpy(m->digest, oc->objhead->digest, sizeof m->digest);
	EXP_COPY(m, oc);
	m->fa_size = (uint32_t)hogan_fa_size;
	m->ban_t = hogan_ban_t(oc);
	m->body_len = body_len;
	m->vary_len = o->va_vary_len;
	m->headers_len = o->va_headers_len;
	m->esidata_len = esi_len;

	p = (uint8_t *)(m + 1);
#define OBJ_FIXATTR(U, l, s)					\
	memcpy(p, o->fa_##l, s);				\
	p += s;
#include "tbl/obj_attr.h"
	if (o->va_vary_len > 0) {
		memcpy(p, o->va_vary, o->va_vary_len);
		p += o->va_vary_len;
	}
	if (o->va_headers_len > 0) {
		memcpy(p, o->va_headers, o->va_headers_len);
		p += o->va_headers_len;
	}
	if (esi_len > 0) {
		memcpy(p, esi, esi_len);
		p += esi_len;
	}
	assert((size_t)(p - (uint8_t *)m) == len);
	*lenp = len;
	return (m);
}

/* RocksDB values carry no alignment promise, so the header is copied out
 * before its doubles are read. */
static const uint8_t *
hogan_meta_check(const char *val, size_t len, struct hogan_meta *m)
{

	if (len < sizeof *m)
		return (NULL);
	memcpy(m, val, sizeof *m);
	if (m->magic != HOGAN_META_MAGIC || m->version != HOGAN_META_VERSION ||
	    m->fa_size != hogan_fa_size)
		return (NULL);
	if (len != sizeof *m + hogan_fa_size + (size_t)m->vary_len +
	    m->headers_len + m->esidata_len)
		return (NULL);
	return ((const uint8_t *)val + sizeof *m);
}

static void
hogan_db_delete(struct hogan_sc *sc, uint64_t id)
{
	rocksdb_writebatch_t *wb;
	char key[8], *err = NULL;

	hogan_key(id, key);
	wb = rocksdb_writebatch_create();
	rocksdb_writebatch_delete_cf(wb, sc->cf_meta, key, sizeof key);
	rocksdb_writebatch_delete_cf(wb, sc->cf_body, key, sizeof key);
	rocksdb_write(sc->db, sc->wopt, wb, &err);
	rocksdb_writebatch_destroy(wb);
	if (err != NULL) {
		HSTAT_ADD(sc, c_persist_fail, 1);
		rocksdb_free(err);
		return;
	}
	HSTAT_ADD(sc, c_delete, 1);
}

/*--------------------------------------------------------------------
 * Saving a finished object
 */

static void
hogan_persist(struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho)
{
	struct object *o;
	struct storage *st;
	rocksdb_writebatch_t *wb;
	const char *vals_s[16], **vals = vals_s;
	size_t lens_s[16], *lens = lens_s;
	const char *keyp;
	size_t keylen, metalen;
	uint64_t body_len = 0;
	unsigned n = 0, i;
	char key[8], *err = NULL;
	pthread_mutex_t *mstripe;
	void *meta;

	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);

	VTAILQ_FOREACH(st, &o->list, list)
		n++;
	if (n > 16) {
		vals = malloc(n * sizeof *vals);
		lens = malloc(n * sizeof *lens);
		if (vals == NULL || lens == NULL) {
			free(vals);
			free(lens);
			HSTAT_ADD(sc, c_persist_fail, 1);
			return;
		}
	}
	/* The list is newest first; the body is stored oldest first. */
	i = n;
	VTAILQ_FOREACH(st, &o->list, list) {
		i--;
		vals[i] = (const char *)st->ptr;
		lens[i] = st->len;
		body_len += st->len;
	}

	/* A TTL or ban change that lands while we build the record either
	 * finds PERSISTED clear and leaves it to us, or waits for the stripe
	 * and rewrites the record after ours. */
	mstripe = &sc->meta_stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(mstripe));
	ho->body_len = body_len;
	hogan_flag_set(ho, HO_F_PERSISTED);
	meta = hogan_meta_build(oc, o, body_len, &metalen);
	if (meta == NULL) {
		hogan_flag_clear(ho, HO_F_PERSISTED);
		PTOK(pthread_mutex_unlock(mstripe));
		HSTAT_ADD(sc, c_persist_fail, 1);
		goto out;
	}

	hogan_key(ho->id, key);
	keyp = key;
	keylen = sizeof key;
	wb = rocksdb_writebatch_create();
	rocksdb_writebatch_putv_cf(wb, sc->cf_body, 1, &keyp, &keylen,
	    (int)n, vals, lens);
	rocksdb_writebatch_put_cf(wb, sc->cf_meta, key, sizeof key, meta,
	    metalen);
	rocksdb_write(sc->db, sc->wopt, wb, &err);
	rocksdb_writebatch_destroy(wb);
	free(meta);
	if (err != NULL) {
		hogan_flag_clear(ho, HO_F_PERSISTED);
		PTOK(pthread_mutex_unlock(mstripe));
		HSTAT_ADD(sc, c_persist_fail, 1);
		rocksdb_free(err);
		goto out;
	}
	hogan_saved_set(ho, oc);
	PTOK(pthread_mutex_unlock(mstripe));
	HSTAT_ADD(sc, c_persist, 1);
	HSTAT_ADD(sc, c_persist_bytes, body_len);

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	VTAILQ_INSERT_TAIL(&sc->res_list, ho, list);
	hogan_flag_set(ho, HO_F_LISTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	HSTAT_ADD(sc, g_resident, 1);

  out:
	if (vals != vals_s)
		free(vals);
	if (lens != lens_s)
		free(lens);
}

/*--------------------------------------------------------------------
 * Reading a dropped body back. The caller holds a reference, so the object
 * cannot lose its body again until it lets go.
 */

static int
hogan_ensure_body(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;
	struct object *o;
	struct storage *st = NULL;
	rocksdb_pinnableslice_t *ps;
	pthread_mutex_t *stripe;
	const char *val;
	size_t vlen;
	char key[8], *err = NULL;
	int r = -1;

	ho = hogan_ho(oc);
	if (!(hogan_flags(ho) & HO_F_EVICTED))
		return (0);
	sc = hogan_sc_of(oc);
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);

	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if (!(hogan_flags(ho) & HO_F_EVICTED)) {
		PTOK(pthread_mutex_unlock(stripe));
		return (0);
	}

	hogan_key(ho->id, key);
	ps = rocksdb_get_pinned_cf(sc->db, sc->ropt, sc->cf_body, key,
	    sizeof key, &err);
	if (err != NULL || ps == NULL) {
		if (err != NULL) {
			VSLb(wrk->vsl, SLT_Error, "hogan: body read: %s", err);
			rocksdb_free(err);
		} else
			VSLb(wrk->vsl, SLT_Error, "hogan: body missing");
		goto fail;
	}
	val = rocksdb_pinnableslice_value(ps, &vlen);
	if (vlen != ho->body_len) {
		VSLb(wrk->vsl, SLT_Error, "hogan: body length %zu != %ju",
		    vlen, (uintmax_t)ho->body_len);
		rocksdb_pinnableslice_destroy(ps);
		goto fail;
	}
	if (vlen > 0) {
		st = hogan_alloc(sc->stv, vlen);
		if (st == NULL) {
			VSLb(wrk->vsl, SLT_Error, "hogan: no RAM for body");
			rocksdb_pinnableslice_destroy(ps);
			goto fail;
		}
		memcpy(st->ptr, val, vlen);
		st->len = vlen;
	}
	rocksdb_pinnableslice_destroy(ps);

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	if (st != NULL)
		VTAILQ_INSERT_HEAD(&o->list, st, list);
	VTAILQ_INSERT_TAIL(&sc->res_list, ho, list);
	hogan_flag_set(ho, HO_F_LISTED);
	hogan_flag_clear(ho, HO_F_EVICTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	HSTAT_ADD(sc, c_reload, 1);
	HSTAT_ADD(sc, c_reload_bytes, vlen);
	HSTAT_SUB(sc, g_ondisk, 1);
	HSTAT_ADD(sc, g_resident, 1);
	r = 0;
	goto out;

  fail:
	HSTAT_ADD(sc, c_reload_fail, 1);
  out:
	PTOK(pthread_mutex_unlock(stripe));
	return (r);
}

/*--------------------------------------------------------------------
 * Object methods: SML's, with these overrides
 */

static int v_matchproto_(storage_allocobj_f)
hogan_allocobj(struct worker *wrk, const struct stevedore *stv,
    struct objcore *oc, unsigned wsl)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	ALLOC_OBJ(ho, HOGAN_OBJ_MAGIC);
	if (ho == NULL)
		return (0);
	if (!SML_allocobj(wrk, stv, oc, wsl)) {
		FREE_OBJ(ho);
		return (0);
	}
	ho->id = __atomic_fetch_add(&sc->next_id, 1, __ATOMIC_RELAXED);
	ho->oc = oc;
	oc->stobj->priv2 = (uintptr_t)ho;
	return (1);
}

static void v_matchproto_(objbocdone_f)
hogan_bocdone(struct worker *wrk, struct objcore *oc, struct boc *boc)
{
	struct hogan_obj *ho;
	struct hogan_sc *sc;

	SML_methods.objbocdone(wrk, oc, boc);

	ho = hogan_ho(oc);
	if (hogan_flags(ho) & HO_F_PERSISTED)
		return;
	if (boc->state != BOS_FINISHED)
		return;
	if (oc->flags & (OC_F_PRIVATE | OC_F_FAILED | OC_F_HFM | OC_F_HFP |
	    OC_F_DYING))
		return;
	if (oc->objhead == NULL)
		return;
	sc = hogan_sc_of(oc);
	if (sc->closing)
		return;
	hogan_persist(sc, oc, ho);
}

static void v_matchproto_(objfree_f)
hogan_objfree(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;
	unsigned flags;

	sc = hogan_sc_of(oc);
	ho = hogan_ho(oc);

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	flags = hogan_flags(ho);
	if (flags & HO_F_LISTED)
		VTAILQ_REMOVE(&sc->res_list, ho, list);
	hogan_flag_clear(ho, HO_F_LISTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));

	/* No closing check: the child does not free its objects when it
	 * stops, and the expiry thread runs on after STV_warn(), so every
	 * free that reaches us is a real one. Skipping the delete would let
	 * a purged object come back after a restart. */
	if (flags & HO_F_PERSISTED) {
		if (flags & HO_F_EVICTED)
			HSTAT_SUB(sc, g_ondisk, 1);
		else
			HSTAT_SUB(sc, g_resident, 1);
		hogan_db_delete(sc, ho->id);
	}

	SML_methods.objfree(wrk, oc);
	FREE_OBJ(ho);
}

static int v_matchproto_(objiterator_f)
hogan_iterator(struct worker *wrk, struct objcore *oc, void *priv,
    objiterate_f *func, int final)
{

	if (hogan_ensure_body(wrk, oc))
		return (-1);
	return (SML_iterator(wrk, oc, priv, func, final));
}

static vai_hdl v_matchproto_(vai_init_f)
hogan_vai_init(struct worker *wrk, struct objcore *oc, struct ws *ws,
    vai_notify_cb *notify, void *notify_priv)
{

	/* At this Vinyl commit only SML_iterator() calls vai_init, after
	 * hogan_iterator() has already loaded the body, so this cannot fail
	 * there. A NULL return would trip its AN(hdl). */
	if (hogan_ensure_body(wrk, oc))
		return (NULL);
	return (SML_methods.vai_init(wrk, oc, ws, notify, notify_priv));
}

static void v_matchproto_(objtouch_f)
hogan_touch(struct worker *wrk, struct objcore *oc, vtim_real now)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;

	LRU_Touch(wrk, oc, now);
	if (oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	if (now - ho->touched < cache_param->lru_interval)
		return;
	sc = hogan_sc_of(oc);
	if (pthread_mutex_trylock(&sc->res_mtx))
		return;
	if (ho->flags & HO_F_LISTED) {
		VTAILQ_REMOVE(&sc->res_list, ho, list);
		VTAILQ_INSERT_TAIL(&sc->res_list, ho, list);
	}
	ho->touched = now;
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
}

/*--------------------------------------------------------------------
 * TTL and ban changes rewrite the metadata record
 */

static void v_matchproto_(obj_event_f)
hogan_oc_event(struct worker *wrk, void *priv, struct objcore *oc,
    unsigned ev)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;
	struct object *o;
	pthread_mutex_t *mstripe;
	char key[8], *err = NULL;
	size_t metalen;
	void *meta;

	(void)wrk;
	(void)ev;
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore != sc->stv || oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	if (oc->objhead == NULL)
		return;
	mstripe = &sc->meta_stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(mstripe));
	if (!(hogan_flags(ho) & HO_F_PERSISTED)) {
		PTOK(pthread_mutex_unlock(mstripe));
		return;
	}
	if (hogan_saved_same(ho, oc)) {
		PTOK(pthread_mutex_unlock(mstripe));
		HSTAT_ADD(sc, c_meta_skip, 1);
		return;
	}
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	meta = hogan_meta_build(oc, o, ho->body_len, &metalen);
	if (meta == NULL) {
		PTOK(pthread_mutex_unlock(mstripe));
		HSTAT_ADD(sc, c_persist_fail, 1);
		return;
	}
	hogan_key(ho->id, key);
	rocksdb_put_cf(sc->db, sc->wopt, sc->cf_meta, key, sizeof key, meta,
	    metalen, &err);
	if (err == NULL)
		hogan_saved_set(ho, oc);
	PTOK(pthread_mutex_unlock(mstripe));
	free(meta);
	if (err != NULL) {
		HSTAT_ADD(sc, c_persist_fail, 1);
		rocksdb_free(err);
		return;
	}
	HSTAT_ADD(sc, c_meta_update, 1);
}

/*--------------------------------------------------------------------
 * Bans: the full list from banexport, plus each later ban under its own key
 */

static int v_matchproto_(storage_baninfo_f)
hogan_baninfo(const struct stevedore *stv, enum baninfo event,
    const uint8_t *ban, unsigned len)
{
	struct hogan_sc *sc;
	char key[sizeof hogan_ban_prefix + 16], *err = NULL;
	uint64_t seq;
	int l;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	if (event != BI_NEW || sc->db == NULL)
		return (0);
	seq = __atomic_fetch_add(&sc->ban_seq, 1, __ATOMIC_RELAXED);
	l = snprintf(key, sizeof key, "%s%016jx", hogan_ban_prefix,
	    (uintmax_t)seq);
	assert(l > 0 && (size_t)l < sizeof key);
	rocksdb_put_cf(sc->db, sc->wopt, sc->cf_default, key, (size_t)l,
	    (const char *)ban, len, &err);
	if (err != NULL) {
		rocksdb_free(err);
		return (1);
	}
	return (0);
}

static void v_matchproto_(storage_banexport_f)
hogan_banexport(const struct stevedore *stv, const uint8_t *bans,
    unsigned len)
{
	struct hogan_sc *sc;
	rocksdb_writebatch_t *wb;
	char lo[sizeof hogan_ban_prefix], hi[sizeof hogan_ban_prefix];
	char *err = NULL;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	if (sc->db == NULL)
		return;
	memcpy(lo, hogan_ban_prefix, sizeof lo - 1);
	memcpy(hi, hogan_ban_prefix, sizeof hi - 1);
	hi[sizeof hi - 2]++;
	wb = rocksdb_writebatch_create();
	rocksdb_writebatch_delete_range_cf(wb, sc->cf_default, lo,
	    sizeof lo - 1, hi, sizeof hi - 1);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_bans_key,
	    sizeof hogan_bans_key - 1, (const char *)bans, len);
	rocksdb_write(sc->db, sc->wopt, wb, &err);
	rocksdb_writebatch_destroy(wb);
	if (err != NULL)
		rocksdb_free(err);
}

static void
hogan_load_bans(struct hogan_sc *sc)
{
	rocksdb_iterator_t *it;
	struct vsb *vsb;
	const char *k, *v;
	size_t kl, vl;
	char *err = NULL, seq[17];

	vsb = VSB_new_auto();
	AN(vsb);
	v = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_default, hogan_bans_key,
	    sizeof hogan_bans_key - 1, &vl, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: reading bans: %s\n", err);
		rocksdb_free(err);
		err = NULL;
	} else if (v != NULL) {
		AZ(VSB_bcat(vsb, v, vl));
		rocksdb_free((void *)(uintptr_t)v);
	}
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_default);
	rocksdb_iter_seek(it, hogan_ban_prefix, sizeof hogan_ban_prefix - 1);
	for (; rocksdb_iter_valid(it); rocksdb_iter_next(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl < sizeof hogan_ban_prefix - 1 || memcmp(k,
		    hogan_ban_prefix, sizeof hogan_ban_prefix - 1))
			break;
		/* New keys must sort after the ones left behind. */
		if (kl == sizeof hogan_ban_prefix - 1 + 16) {
			memcpy(seq, k + sizeof hogan_ban_prefix - 1, 16);
			seq[16] = '\0';
			sc->ban_seq = strtoull(seq, NULL, 16) + 1;
		}
		v = rocksdb_iter_value(it, &vl);
		AZ(VSB_bcat(vsb, v, vl));
	}
	rocksdb_iter_destroy(it);
	AZ(VSB_finish(vsb));
	if (VSB_len(vsb) > 0)
		BAN_Reload((const uint8_t *)VSB_data(vsb), VSB_len(vsb));
	VSB_destroy(&vsb);
}

/*--------------------------------------------------------------------
 * Startup: recreate an objcore for every saved object. Headers come back
 * into RAM, bodies stay on disk until first delivery.
 */

static struct object *
hogan_restore_object(struct hogan_sc *sc, struct objcore *oc,
    const struct hogan_meta *m, const uint8_t *p)
{
	struct storage *st, *esi = NULL;
	struct object *o;
	size_t ltot;

	ltot = sizeof *o + m->vary_len + m->headers_len;
	st = hogan_alloc(sc->stv, ltot);
	if (st == NULL)
		return (NULL);
	if (m->esidata_len > 0) {
		esi = hogan_alloc(sc->stv, m->esidata_len);
		if (esi == NULL) {
			hogan_free(st);
			return (NULL);
		}
	}
	o = SML_MkObject(sc->stv, oc, st->ptr);
	CHECK_OBJ_NOTNULL(o, OBJECT_MAGIC);
	st->len = sizeof *o;
	o->objstore = st;

#define OBJ_FIXATTR(U, l, s)					\
	memcpy(o->fa_##l, p, s);				\
	p += s;
#include "tbl/obj_attr.h"
	if (m->vary_len > 0) {
		o->va_vary = st->ptr + st->len;
		memcpy(o->va_vary, p, m->vary_len);
		o->va_vary_len = m->vary_len;
		st->len += m->vary_len;
		p += m->vary_len;
	}
	if (m->headers_len > 0) {
		o->va_headers = st->ptr + st->len;
		memcpy(o->va_headers, p, m->headers_len);
		o->va_headers_len = m->headers_len;
		st->len += m->headers_len;
		p += m->headers_len;
	}
	if (esi != NULL) {
		memcpy(esi->ptr, p, m->esidata_len);
		esi->len = m->esidata_len;
		o->aa_esidata = esi;
	}
	return (o);
}

static void *
hogan_loader(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc;
	struct hogan_obj *ho;
	struct hogan_meta mbuf, *m;
	const uint8_t *payload;
	rocksdb_iterator_t *it;
	struct objcore *oc;
	struct ban *ban;
	const char *k, *v;
	size_t kl, vl;
	vtim_real t_now;
	uint64_t restored = 0, skipped = 0;

	CHECK_OBJ_NOTNULL(wrk, WORKER_MAGIC);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);

	t_now = VTIM_real();
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_meta);
	for (rocksdb_iter_seek_to_first(it); rocksdb_iter_valid(it);
	    rocksdb_iter_next(it)) {
		if (sc->closing)
			break;
		k = rocksdb_iter_key(it, &kl);
		v = rocksdb_iter_value(it, &vl);
		if (kl != 8)
			continue;
		payload = hogan_meta_check(v, vl, &mbuf);
		m = payload != NULL ? &mbuf : NULL;
		ban = NULL;
		if (m != NULL && EXP_WHEN(m) >= t_now)
			ban = BAN_FindBan(m->ban_t);
		if (ban == NULL) {
			hogan_db_delete(sc, hogan_key_id(k));
			skipped++;
			continue;
		}
		ALLOC_OBJ(ho, HOGAN_OBJ_MAGIC);
		AN(ho);
		oc = ObjNew(wrk);
		if (hogan_restore_object(sc, oc, m, payload) == NULL) {
			/* RAM is full of headers. The rest stay on disk
			 * and are tried again at the next start. */
			FREE_OBJ(ho);
			ObjDestroy(wrk, &oc);
			skipped++;
			break;
		}
		ho->id = hogan_key_id(k);
		ho->oc = oc;
		ho->body_len = m->body_len;
		ho->flags = HO_F_PERSISTED | HO_F_EVICTED;
		oc->stobj->priv2 = (uintptr_t)ho;
		EXP_COPY(oc, m);
		/* Not yet visible to events, so no meta stripe needed. */
		ho->saved_t_origin = m->t_origin;
		ho->saved_ttl = m->ttl;
		ho->saved_grace = m->grace;
		ho->saved_keep = m->keep;
		ho->saved_ban_t = m->ban_t;
		oc->oa_present = m->oa_present;
		oc->refcnt++;
		HSH_Insert(wrk, m->digest, oc, ban);
		AN(oc->ban);
		HSH_DerefBoc(wrk, oc);
		(void)HSH_DerefObjCore(wrk, &oc);
		wrk->stats->n_object++;
		HSTAT_ADD(sc, g_ondisk, 1);
		restored++;
	}
	rocksdb_iter_destroy(it);
	HSTAT_ADD(sc, c_restored, restored);
	HSTAT_ADD(sc, c_restore_skip, skipped);
	BAN_Release();
	Pool_Sumstat(wrk);
	fprintf(stderr, "hogan: restored %ju objects, skipped %ju\n",
	    (uintmax_t)restored, (uintmax_t)skipped);
	return (NULL);
}

/*--------------------------------------------------------------------
 * Opening RocksDB, in the cache process: its background threads would not
 * survive the fork from the manager.
 */

static void
hogan_db_open(struct hogan_sc *sc)
{
	const char *cf_names[3] = { "default", "meta", "body" };
	const rocksdb_options_t *cf_opts[3];
	rocksdb_column_family_handle_t *cfh[3];
	rocksdb_iterator_t *it;
	const char *k;
	size_t kl;
	char *err = NULL;

	sc->cache = rocksdb_cache_create_lru(sc->blockcache);
	sc->bbto = rocksdb_block_based_options_create();
	rocksdb_block_based_options_set_block_cache(sc->bbto, sc->cache);
	rocksdb_block_based_options_set_cache_index_and_filter_blocks(sc->bbto,
	    1);

	sc->dbopt = rocksdb_options_create();
	rocksdb_options_set_create_if_missing(sc->dbopt, 1);
	rocksdb_options_set_create_missing_column_families(sc->dbopt, 1);
	rocksdb_options_increase_parallelism(sc->dbopt, 4);
	rocksdb_options_set_max_background_jobs(sc->dbopt, 4);
	rocksdb_options_set_enable_pipelined_write(sc->dbopt, 1);
	rocksdb_options_set_max_total_wal_size(sc->dbopt, 4 * sc->memtable);
	rocksdb_options_set_block_based_table_factory(sc->dbopt, sc->bbto);
	/* DB-wide: rocksdb_open_column_families() takes it from dbopt. Set
	 * before meta and body are copied so their options agree. */
	rocksdb_options_set_use_direct_reads(sc->dbopt,
	    (unsigned char)sc->direct_reads);

	sc->metaopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->metaopt, sc->memtable / 4);
	rocksdb_options_set_max_write_buffer_number(sc->metaopt, 2);

	sc->bodyopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->bodyopt, sc->memtable);
	rocksdb_options_set_max_write_buffer_number(sc->bodyopt, 3);
	rocksdb_options_set_enable_blob_files(sc->bodyopt, 1);
	rocksdb_options_set_min_blob_size(sc->bodyopt, sc->min_blob);
	rocksdb_options_set_blob_file_size(sc->bodyopt, 256 << 20);
	rocksdb_options_set_blob_compression_type(sc->bodyopt,
	    rocksdb_no_compression);
	rocksdb_options_set_enable_blob_gc(sc->bodyopt, 1);
	rocksdb_options_set_blob_gc_age_cutoff(sc->bodyopt, 0.25);
	rocksdb_options_set_blob_gc_force_threshold(sc->bodyopt, 0.5);

	cf_opts[0] = sc->dbopt;
	cf_opts[1] = sc->metaopt;
	cf_opts[2] = sc->bodyopt;

	sc->db = rocksdb_open_column_families(sc->dbopt, sc->path, 3, cf_names,
	    cf_opts, cfh, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: rocksdb_open(%s): %s\n", sc->path, err);
		WRONG("hogan: cannot open RocksDB");
	}
	sc->cf_default = cfh[0];
	sc->cf_meta = cfh[1];
	sc->cf_body = cfh[2];

	sc->wopt = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(sc->wopt, sc->sync);
	sc->ropt = rocksdb_readoptions_create();
	rocksdb_readoptions_set_verify_checksums(sc->ropt, 1);

	/* Ids carry on from the newest saved object. */
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_meta);
	rocksdb_iter_seek_to_last(it);
	if (rocksdb_iter_valid(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl == 8)
			sc->next_id = hogan_key_id(k) + 1;
	}
	rocksdb_iter_destroy(it);
	if (sc->next_id == 0)
		sc->next_id = 1;
}

/*--------------------------------------------------------------------
 * Stevedore callbacks
 */

static void v_matchproto_(storage_init_f)
hogan_init(struct stevedore *parent, int ac, char * const *av)
{
	struct hogan_sc *sc;
	const char *e, *arg;
	uintmax_t u;
	int i;

	ALLOC_OBJ(sc, HOGAN_SC_MAGIC);
	AN(sc);
	sc->memtable = 16 << 20;
	sc->blockcache = 16 << 20;
	parent->priv = sc;

	AZ(av[ac]);
	if (ac < 2)
		ARGV_ERR("(-s%s) needs a directory and a RAM size\n",
		    parent->name);
	if (*av[0] != '/')
		ARGV_ERR("(-s%s) directory must be an absolute path\n",
		    parent->name);
	sc->path = strdup(av[0]);
	AN(sc->path);
	if (mkdir(sc->path, 0755) != 0 && errno != EEXIST)
		ARGV_ERR("(-s%s) mkdir %s: %s\n", parent->name, sc->path,
		    strerror(errno));

	e = VNUM_2bytes(av[1], &u, 0);
	if (e != NULL)
		ARGV_ERR("(-s%s) size \"%s\": %s\n", parent->name, av[1], e);
	if (u < 1024 * 1024)
		ARGV_ERR("(-s%s) size \"%s\": too small\n", parent->name,
		    av[1]);
	sc->mem_max = u;

	for (i = 2; i < ac; i++) {
		arg = av[i];
		if (!strncmp(arg, "memtable=", 9)) {
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->memtable = u;
		} else if (!strncmp(arg, "blockcache=", 11)) {
			e = VNUM_2bytes(arg + 11, &u, 0);
			sc->blockcache = u;
		} else if (!strncmp(arg, "min_blob=", 9)) {
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->min_blob = u;
		} else if (!strcmp(arg, "sync=1")) {
			sc->sync = 1;
			e = NULL;
		} else if (!strcmp(arg, "sync=0")) {
			sc->sync = 0;
			e = NULL;
		} else if (!strcmp(arg, "direct_reads=1")) {
			sc->direct_reads = 1;
			e = NULL;
		} else if (!strcmp(arg, "direct_reads=0")) {
			sc->direct_reads = 0;
			e = NULL;
		} else
			ARGV_ERR("(-s%s) unknown option \"%s\"\n",
			    parent->name, arg);
		if (e != NULL)
			ARGV_ERR("(-s%s) \"%s\": %s\n", parent->name, arg, e);
	}
}

static void v_matchproto_(storage_open_f)
hogan_open(struct stevedore *st)
{
	struct hogan_sc *sc;
	int i;

	ASSERT_CLI();
	CAST_OBJ_NOTNULL(sc, st->priv, HOGAN_SC_MAGIC);
	sc->stv = st;
	st->lru = LRU_Alloc();
	if (lck_hogan == NULL)
		lck_hogan = Lck_CreateClass(NULL, "hogan");
	Lck_New(&sc->mtx, lck_hogan);
	PTOK(pthread_mutex_init(&sc->res_mtx, NULL));
	for (i = 0; i < HOGAN_STRIPES; i++) {
		PTOK(pthread_mutex_init(&sc->stripes[i], NULL));
		PTOK(pthread_mutex_init(&sc->meta_stripes[i], NULL));
	}
	VTAILQ_INIT(&sc->res_list);
	sc->stats = VSC_hogan_New(NULL, NULL, "%s", st->ident);
	sc->stats->g_space = sc->mem_max;

	hogan_db_open(sc);
	hogan_load_bans(sc);

	/* Holding the ban list keeps every reloaded ban alive until each
	 * restored object has been attached to its own. */
	BAN_Hold();
	(void)ObjSubscribeEvents(hogan_oc_event, sc, OEV_BANCHG | OEV_TTLCHG);
	WRK_BgThread(&sc->loader, "hogan-load", hogan_loader, sc);
}

static void v_matchproto_(storage_close_f)
hogan_close(const struct stevedore *st, int warn)
{
	struct hogan_sc *sc;
	char *err = NULL;

	/* Vinyl calls this twice: from STV_warn() with warn=1 once requests
	 * have stopped, and from STV_close() with warn=0 after the expiry
	 * thread has. Joining on both crashed in pthread_join. */
	CAST_OBJ_NOTNULL(sc, st->priv, HOGAN_SC_MAGIC);
	if (warn) {
		sc->closing = 1;
		return;
	}
	PTOK(pthread_join(sc->loader, NULL));
	if (sc->db == NULL)
		return;
	rocksdb_flush_wal(sc->db, 1, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: flush_wal: %s\n", err);
		rocksdb_free(err);
	}
	/* The database stays open: Vinyl may still free objects, and the
	 * process exits next. */
}

const struct stevedore hogan_stevedore = {
	.magic		=	STEVEDORE_MAGIC,
	.name		=	"hogan",
	.init		=	hogan_init,
	.open		=	hogan_open,
	.close		=	hogan_close,
	.allocobj	=	hogan_allocobj,
	.baninfo	=	hogan_baninfo,
	.banexport	=	hogan_banexport,
	.panic		=	SML_panic,
	.allocbuf	=	SML_AllocBuf,
	.freebuf	=	SML_FreeBuf,
	.sml_alloc	=	hogan_alloc,
	.sml_free	=	hogan_free,
	.methods	=	&hogan_methods,
	.var_free_space =	hogan_free_space,
	.var_used_space =	hogan_used_space,
};

static void __attribute__((constructor))
hogan_register(void)
{

	hogan_methods = SML_methods;
	hogan_methods.objfree = hogan_objfree;
	hogan_methods.objiterator = hogan_iterator;
	hogan_methods.objbocdone = hogan_bocdone;
	hogan_methods.objtouch = hogan_touch;
	hogan_methods.vai_init = hogan_vai_init;
	STV_Register(&hogan_stevedore, NULL);
}
