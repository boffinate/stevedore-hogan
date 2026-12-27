/* SPDX-License-Identifier: MPL-2.0 */
/* Record key and binary codec helpers, included from hogan_storage.c. */

/* The piece records a body of this length takes, 0 when it is kept in the
 * body record itself. */
static inline uint64_t hogan_npieces(uint64_t body_len, unsigned piece)
{

	return piece > 0 && body_len > piece ? (body_len - 1) / piece + 1 : 0;
}

/* Key and value bytes of one object's records (3 x 8-byte keys plus
 * meta, fixed, untagged 4-byte packed-tag header, attr prefix, attrs, and body,
 * and the key of each piece of a split body):
 * what an object counts in g_live_bytes once its save is queued. */
static inline uint64_t hogan_rec_bytes(
    uint64_t body_len, unsigned vary_len, uint64_t attr_len, unsigned piece)
{

	return 3 * 8 + sizeof(struct hogan_meta) + sizeof(struct hogan_fixed) + vary_len + 4 +
	    sizeof(struct hogan_attr) + attr_len + body_len +
	    HOGAN_PIECE_KEY * hogan_npieces(body_len, piece);
}

static inline void hogan_key(uint64_t id, char key[8])
{
	int i;

	/* Big-endian, so RocksDB order matches allocation order. */
	for (i = 7; i >= 0; i--) {
		key[i] = (char)(id & 0xff);
		id >>= 8;
	}
}

/* The id comes first, so an object's pieces sort after its own 8-byte key
 * and before the next id's, and a range of ids covers their pieces. */
static inline void hogan_piece_key(uint64_t id, uint64_t k, char key[HOGAN_PIECE_KEY])
{

	assert(k <= UINT32_MAX);
	hogan_key(id, key);
	vbe32enc(key + 8, (uint32_t)k);
}

static inline uint64_t hogan_key_id(const char *key)
{
	uint64_t id = 0;
	int	 i;

	for (i = 0; i < 8; i++)
		id = (id << 8) | (uint8_t)key[i];
	return id;
}

static void hogan_meta_build(struct hogan_meta *m, const struct objcore *oc, vtim_real ban_t)
{

	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	memset(m, 0, sizeof *m);
	m->magic = HOGAN_META_MAGIC;
	m->version = HOGAN_FORMAT_VERSION;
	EXP_COPY(m, oc);
	m->ban_t = ban_t;
}

/* The loader's verdict on a CF meta value. */
enum hogan_rec_check {
	HRC_OK,
	HRC_BAD, /* this record only: drop the object */
	HRC_FORMAT, /* written in another format: clear the database */
};

static enum hogan_rec_check hogan_meta_check(const char *val, size_t len, struct hogan_meta *m)
{

	/* Earlier format versions kept magic and version at the same offsets. Only a
	 * recognisable "HGMn" record clears the database: a damaged record
	 * that merely fails the magic would otherwise take every later
	 * object with it. */
	if (len < 8)
		return HRC_BAD;
	memcpy(m, val, 8);
	if (m->magic != HOGAN_META_MAGIC || m->version != HOGAN_FORMAT_VERSION)
		return (m->magic & 0x00ffffff) == (HOGAN_META_MAGIC & 0x00ffffff) ? HRC_FORMAT
										  : HRC_BAD;
	if (len != sizeof *m)
		return HRC_BAD;
	memcpy(m, val, sizeof *m);
	return HRC_OK;
}

/* Validate a cf_fixed value and return its Vary bytes (NULL if corrupt).
 * Bit 0 of f->flags must match whether packed tags are present, and all
 * higher flag bits are reserved (must be 0). */
static const uint8_t *hogan_fixed_parse(const char *val, size_t len, struct hogan_fixed *f,
    const struct hg_digest **digests, unsigned *n)
{

	if (len < sizeof *f)
		return NULL;
	memcpy(f, val, sizeof *f);
	if (f->magic != HOGAN_FIXED_MAGIC || f->version != HOGAN_FORMAT_VERSION ||
	    len < sizeof *f + f->vary_len ||
	    hg_packed_decode((const uint8_t *)val + sizeof *f + f->vary_len,
		len - sizeof *f - f->vary_len, digests, n) != 0 ||
	    (f->flags & ~1U) != 0 || ((f->flags & 1) != (*n != 0)))
		return NULL;
	return (const uint8_t *)val + sizeof *f;
}

static int hogan_fixed_tags(const char *val, size_t len, struct hogan_fixed *f,
    const struct hg_digest **digests, unsigned *n)
{

	return hogan_fixed_parse(val, len, f, digests, n) == NULL ? -1 : 0;
}

/* What a saved object counts in g_live_bytes and against disk=, from its
 * fixed record of len bytes: restore and the capacity scan must agree.
 * Subtract 4 because hogan_rec_bytes() already includes the 4-byte packed-tag
 * suffix header, leaving only the extra digest payload. */
static uint64_t hogan_fixed_charge(const struct hogan_fixed *f, size_t len, unsigned piece)
{

	return hogan_rec_bytes(vbe64dec(f->fa_len), f->vary_len, f->attr_len, piece) + len -
	    sizeof *f - f->vary_len - 4;
}

/* The body length in a CF fixed value the loader is about to delete, or
 * HOGAN_LEN_UNKNOWN when there is no such value or it is not usable. */
static uint64_t hogan_fixed_len(const char *val, size_t len)
{
	struct hogan_fixed f;

	if (val == NULL || len < sizeof f)
		return HOGAN_LEN_UNKNOWN;
	memcpy(&f, val, sizeof f);
	if (f.magic != HOGAN_FIXED_MAGIC || f.version != HOGAN_FORMAT_VERSION)
		return HOGAN_LEN_UNKNOWN;
	return vbe64dec(f.fa_len);
}
