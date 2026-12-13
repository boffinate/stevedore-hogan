/* SPDX-License-Identifier: BSD-2-Clause */
/* A URL purge sent while a restore is loading. Vinyl's purge reaches what
 * is in its hash, and an object the loader has not got to yet is not: the
 * purge would be answered, and the loader would then restore the old copy.
 * So the VCL passes the hash of each purged URL to purged(), which
 * remembers it until the load has run to its end, and the loader drops
 * every record it finds with a remembered digest. The digest is the
 * objhead's, so one entry covers every variant.
 *
 * Vinyl purges before it calls vcl_purge, so the loader can restore an
 * object between that purge and the call. purged() therefore says that the
 * purge holds only on a later call by the same request, which the VCL
 * reaches by restarting: the second purge comes after the digest was
 * remembered. For that to be enough, the loader's check and its insert must
 * not straddle the moment a digest is added: the loader checks under
 * lp_mtx and names the digest it goes on to insert (lp_cur), and purged()
 * waits while the loader is inserting that digest. An insert that began
 * before the digest was added has then finished before the first call
 * returns, where the request's second purge finds it; one that begins
 * later is refused by the check. A request that was under way when the
 * load ended goes through the second purge as well: the loader may have
 * inserted between its purge and the end.
 *
 * A stop can come before the load ends, and the records the loader did not
 * reach may still be there at the next start. Each entry is therefore also
 * a key in the default column family, written through the queue like a
 * delete: a clean stop flushes it, and after any other stop the store is
 * emptied. The next start reads the keys back before its loader runs, and
 * a load that runs to its end removes them. An entry names the id that
 * every object older than the purge is below, so that at a later start it
 * does not drop the copy fetched after the purge; for that to hold, a
 * later start gives out no id below one that an entry names
 * (hogan_db_open()).
 *
 * At most lp_max purges are remembered, persisted ones included. Past
 * that purged() returns false on every call until the load has ended, and
 * the VCL answers the purger with an error to try again; nothing changes
 * for requests that read.
 */

struct hogan_lp {
	uint8_t			digest[DIGEST_LEN];
	/* 0 marks a free slot: ids start at 1. */
	uint64_t		below;
};

static const char hogan_lp_prefix[] = "lpurge+";
/* One past the last key with the prefix. */
static const char hogan_lp_end[] = "lpurge,";
#define HOGAN_LP_KEYLEN		(sizeof hogan_lp_prefix - 1 + DIGEST_LEN)
#define HOGAN_LP_SLOTS_MIN	256

static const char hogan_lp_priv_key;

static void
hogan_lp_key(const uint8_t *digest, char key[HOGAN_LP_KEYLEN])
{

	memcpy(key, hogan_lp_prefix, sizeof hogan_lp_prefix - 1);
	memcpy(key + sizeof hogan_lp_prefix - 1, digest, DIGEST_LEN);
}

static void
hogan_lp_wb_put(const struct hogan_sc *sc, rocksdb_writebatch_t *wb,
    const uint8_t *digest, uint64_t below)
{
	char key[HOGAN_LP_KEYLEN], val[8];

	hogan_lp_key(digest, key);
	hogan_key(below, val);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, key, sizeof key, val,
	    sizeof val);
}

static void
hogan_lp_wb_clear(const struct hogan_sc *sc, rocksdb_writebatch_t *wb)
{

	rocksdb_writebatch_delete_range_cf(wb, sc->cf_default,
	    hogan_lp_prefix, sizeof hogan_lp_prefix - 1, hogan_lp_end,
	    sizeof hogan_lp_end - 1);
}

/* The slot of digest, or the free slot it would go into. A digest is a
 * SHA256, so its first bytes are a hash already. */
static struct hogan_lp *
hogan_lp_slot(struct hogan_lp *tab, size_t cap, const uint8_t *digest)
{
	uint64_t h;
	size_t i;

	memcpy(&h, digest, sizeof h);
	for (i = (size_t)h & (cap - 1); tab[i].below != 0;
	    i = (i + 1) & (cap - 1))
		if (!memcmp(tab[i].digest, digest, DIGEST_LEN))
			break;
	return (&tab[i]);
}

/* With lp_mtx held. NULL when the digest is not remembered. */
static struct hogan_lp *
hogan_lp_find_locked(const struct hogan_sc *sc, const uint8_t *digest)
{
	struct hogan_lp *e;

	if (sc->lp_n == 0)
		return (NULL);
	e = hogan_lp_slot(sc->lp_tab, sc->lp_cap, digest);
	return (e->below != 0 ? e : NULL);
}

/* With lp_mtx held. Returns 0 at the bound, or when the table cannot grow.
 * The table is kept at most half full, so a probe always ends. */
static int
hogan_lp_add_locked(struct hogan_sc *sc, const uint8_t *digest,
    uint64_t below, int bounded)
{
	struct hogan_lp *e, *tab;
	size_t cap, i;

	AN(below);
	if (bounded && sc->lp_n >= sc->lp_max)
		return (0);
	if (2 * (sc->lp_n + 1) > sc->lp_cap) {
		cap = sc->lp_cap == 0 ? HOGAN_LP_SLOTS_MIN : 2 * sc->lp_cap;
		tab = calloc(cap, sizeof *tab);
		if (tab == NULL)
			return (0);
		for (i = 0; i < sc->lp_cap; i++)
			if (sc->lp_tab[i].below != 0)
				*hogan_lp_slot(tab, cap,
				    sc->lp_tab[i].digest) = sc->lp_tab[i];
		free(sc->lp_tab);
		sc->lp_tab = tab;
		sc->lp_cap = cap;
	}
	e = hogan_lp_slot(sc->lp_tab, sc->lp_cap, digest);
	AZ(e->below);
	memcpy(e->digest, digest, DIGEST_LEN);
	e->below = below;
	sc->lp_n++;
	sc->stats->g_load_purges = sc->lp_n;
	return (1);
}

/* hogan_db_open(), before any id is given out: what the run before
 * remembered and did not get to use. Those all count against the bound,
 * but none is left out for it: each stands for a purge that was answered.
 * Returns the highest id bound among them, or 0. */
static uint64_t
hogan_lp_load(struct hogan_sc *sc)
{
	rocksdb_iterator_t *it;
	const char *k, *v;
	size_t kl, vl;
	uint64_t high = 0;
	char *err = NULL;

	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_default);
	PTOK(pthread_mutex_lock(&sc->lp_mtx));
	for (rocksdb_iter_seek(it, hogan_lp_prefix, sizeof hogan_lp_prefix - 1);
	    rocksdb_iter_valid(it); rocksdb_iter_next(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl < sizeof hogan_lp_prefix - 1 || memcmp(k,
		    hogan_lp_prefix, sizeof hogan_lp_prefix - 1))
			break;
		v = rocksdb_iter_value(it, &vl);
		if (kl != HOGAN_LP_KEYLEN || vl != 8 || hogan_key_id(v) == 0)
			WRONG("hogan: invalid remembered purge");
		sc->lp_stored = 1;
		if (hogan_key_id(v) > high)
			high = hogan_key_id(v);
		k += sizeof hogan_lp_prefix - 1;
		if (hogan_lp_find_locked(sc, (const uint8_t *)k) == NULL &&
		    !hogan_lp_add_locked(sc, (const uint8_t *)k,
		    hogan_key_id(v), 0))
			WRONG("hogan: no memory for the remembered purges");
	}
	PTOK(pthread_mutex_unlock(&sc->lp_mtx));
	rocksdb_iter_get_error(it, &err);
	rocksdb_iter_destroy(it);
	if (err != NULL) {
		fprintf(stderr, "hogan: reading the remembered purges: %s\n",
		    err);
		WRONG("hogan: cannot read the remembered purges");
	}
	if (sc->lp_n > 0)
		fprintf(stderr, "hogan: %zu purges remembered from a load that "
		    "did not end\n", sc->lp_n);
	return (high);
}

/* The loader, before it restores the record of id with this digest.
 * Returns 1 when a remembered purge covers it. Otherwise the loader is
 * taken to be inserting the digest until hogan_lp_leave(). */
static int
hogan_lp_enter(struct hogan_sc *sc, const uint8_t *digest, uint64_t id)
{
	const struct hogan_lp *e;
	int purged;

	PTOK(pthread_mutex_lock(&sc->lp_mtx));
	e = hogan_lp_find_locked(sc, digest);
	purged = e != NULL && id < e->below;
	if (!purged) {
		memcpy(sc->lp_cur, digest, DIGEST_LEN);
		sc->lp_busy = 1;
	}
	PTOK(pthread_mutex_unlock(&sc->lp_mtx));
	return (purged);
}

static void
hogan_lp_leave(struct hogan_sc *sc)
{

	PTOK(pthread_mutex_lock(&sc->lp_mtx));
	sc->lp_busy = 0;
	if (sc->lp_waiters > 0)
		PTOK(pthread_cond_broadcast(&sc->lp_cond));
	PTOK(pthread_mutex_unlock(&sc->lp_mtx));
}

/* The loader has ended. If it ran to its end, or the next start empties
 * the store anyway, nothing is left for a remembered purge to act on: the
 * table goes, and the keys with it. After a stop that cut the load short
 * both stay, and purges go on being remembered until the child exits. */
static void
hogan_lp_finish(struct hogan_sc *sc, int unfinished)
{
	struct hogan_rec *r = NULL;

	if (unfinished)
		return;
	PTOK(pthread_mutex_lock(&sc->lp_mtx));
	free(sc->lp_tab);
	sc->lp_tab = NULL;
	sc->lp_cap = 0;
	sc->lp_n = 0;
	sc->stats->g_load_purges = 0;
	sc->lp_done_t = VTIM_real();
	__atomic_store_n(&sc->lp_done, 1, __ATOMIC_RELEASE);
	/* Queued under lp_mtx, like every put: behind all of them. */
	if (sc->lp_stored) {
		ALLOC_OBJ(r, HOGAN_REC_MAGIC);
		AN(r);
		r->kind = HR_LPCLEAR;
		/* The writer runs until hogan_close() has joined the loader. */
		AN(hogan_enqueue(sc, r, NULL));
		sc->lp_stored = 0;
	}
	PTOK(pthread_mutex_unlock(&sc->lp_mtx));
}

/* With lp_mtx held: put the entry's key on its way to disk. Returns 0 when
 * that could not be done. */
static int
hogan_lp_store_locked(struct hogan_sc *sc, const uint8_t *digest,
    uint64_t below)
{
	struct hogan_rec *r;
	rocksdb_writebatch_t *wb;
	char *err = NULL;

	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL)
		return (0);
	r->bans = malloc(DIGEST_LEN);
	if (r->bans == NULL) {
		FREE_OBJ(r);
		return (0);
	}
	memcpy(r->bans, digest, DIGEST_LEN);
	r->banslen = DIGEST_LEN;
	r->bound = below;
	r->kind = HR_LPURGE;
	sc->lp_stored = 1;
	if (hogan_enqueue(sc, r, NULL))
		return (1);
	/* The writer has gone, so the clean stop's flush may be over: like
	 * a delete made this late, written through the log and synced. */
	free(r->bans);
	FREE_OBJ(r);
	wb = rocksdb_writebatch_create();
	hogan_lp_wb_put(sc, wb, digest, below);
	rocksdb_write(sc->db, sc->wopt_sync, wb, &err);
	rocksdb_writebatch_destroy(wb);
	if (err != NULL) {
		rocksdb_free(err);
		HSTAT_ADD(sc, c_persist_fail, 1);
		hogan_unclean(sc, "a purge could not be remembered after the "
		    "writer stopped");
		return (0);
	}
	return (1);
}

static void v_matchproto_(vmod_priv_fini_f)
hogan_lp_priv_fini(VRT_CTX, void *priv)
{

	(void)ctx;
	free(priv);
}

static const struct vmod_priv_methods hogan_lp_priv_methods = {
	.magic = VMOD_PRIV_METHODS_MAGIC,
	.type = "hogan load purge",
	.fini = hogan_lp_priv_fini,
};

/* Returns 1 when the purge the request has just made holds, 0 when it must
 * be made again, and -1 for arguments that can never work. */
int
hogan_load_purged(const struct vrt_ctx *ctx, const char *store,
    const void *hash, size_t len)
{
	struct hogan_sc *sc;
	struct hogan_lp *e;
	struct vmod_priv *vp;
	const uint8_t *digest = hash;
	uint8_t *seen;
	uint64_t below;
	int done, again, ok;

	sc = hogan_tag_store(store);
	if (ctx == NULL || sc == NULL || hash == NULL || len != DIGEST_LEN)
		return (-1);
	/* No load to protect, and none when the request began (ctx->now is
	 * from before its purge): the purge is Vinyl's alone. A request that
	 * was under way when the load ended is taken through the second
	 * purge like any other, because the loader may have inserted between
	 * its purge and the end. */
	done = __atomic_load_n(&sc->lp_done, __ATOMIC_ACQUIRE);
	if (done && ctx->now > sc->lp_done_t)
		return (1);
	vp = VRT_priv_task(ctx, &hogan_lp_priv_key);
	if (vp == NULL)
		return (0);
	/* The request has purged again since a call that left the digest
	 * protected. Another request's entry is not enough: this request's
	 * purge may have come before it. */
	seen = vp->priv;
	again = seen != NULL && !memcmp(seen, digest, DIGEST_LEN);

	if (!done) {
		/* Every object the purge was meant for has an id below
		 * this: ids are given out when an object is created. */
		hogan_order_lock(sc);
		below = sc->next_id;
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		PTOK(pthread_mutex_lock(&sc->lp_mtx));
	}
	if (!done && !sc->lp_done) {
		/* An entry read back at the start stops at the id of its
		 * own run, and this run's loader has records above that:
		 * the copies fetched since. It is raised to cover them,
		 * which needs no new slot. */
		e = hogan_lp_find_locked(sc, digest);
		if (e == NULL || e->below < sc->load_hi) {
			if (e != NULL) {
				e->below = below;
				ok = 1;
			} else
				ok = hogan_lp_add_locked(sc, digest, below, 1);
			/* If the key cannot be written the entry stays for
			 * this run's loader, but the purge is not answered
			 * as held: a later start would not know of it. */
			if (ok)
				ok = hogan_lp_store_locked(sc, digest, below);
			if (!ok) {
				PTOK(pthread_mutex_unlock(&sc->lp_mtx));
				HSTAT_ADD(sc, c_load_purge_full, 1);
				return (0);
			}
			HSTAT_ADD(sc, c_load_purge, 1);
		}
		while (sc->lp_busy && !memcmp(sc->lp_cur, digest, DIGEST_LEN)) {
			sc->lp_waiters++;
			PTOK(pthread_cond_wait(&sc->lp_cond, &sc->lp_mtx));
			sc->lp_waiters--;
		}
	}
	if (!done)
		PTOK(pthread_mutex_unlock(&sc->lp_mtx));
	if (again)
		return (1);
	/* Recorded only here, with the digest protected: by its entry, or
	 * by the load having ended. A call refused at the bound leaves no
	 * record, so the one after it cannot say that the purge holds. */
	if (seen == NULL) {
		seen = malloc(DIGEST_LEN);
		if (seen == NULL)
			return (0);
		vp->priv = seen;
		vp->methods = &hogan_lp_priv_methods;
	}
	memcpy(seen, digest, DIGEST_LEN);
	return (0);
}

int
hogan_stopping(const char *store)
{
	struct hogan_sc *sc;

	sc = hogan_tag_store(store);
	if (sc == NULL)
		return (-1);
	return (hogan_closing(sc));
}
