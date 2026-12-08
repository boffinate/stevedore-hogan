/* SPDX-License-Identifier: BSD-2-Clause */
#include "hogan_tags.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <rocksdb/c.h>

/* The length makes tag boundaries unambiguous, including binary-safe callers.
 * The parser itself admits only RFC token bytes. */
#define HT_TAG_PREFIX 0x54
#define HT_OBJECT_PREFIX 0x4f
#define HT_ID_LEN 8
#define HT_TAG_HEAD 5

struct hogan_tags {
	rocksdb_t *db;
	rocksdb_column_family_handle_t *tag_objects;
	rocksdb_column_family_handle_t *object_tags;
};

static void
ht_u32(unsigned char *p, uint32_t n)
{
	p[0] = n >> 24;
	p[1] = n >> 16;
	p[2] = n >> 8;
	p[3] = n;
}

static void
ht_id(unsigned char *p, uint64_t n)
{
	for (unsigned u = 0; u < HT_ID_LEN; u++)
		p[u] = n >> (56 - u * 8);
}

static uint64_t
ht_get_id(const unsigned char *p)
{
	uint64_t n = 0;
	for (unsigned u = 0; u < HT_ID_LEN; u++)
		n = (n << 8) | p[u];
	return (n);
}

static bool
ht_token(unsigned char c)
{
	return ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
	    (c >= 'a' && c <= 'z') || (c != 0 && strchr("!#$%&'*+-.^_`|~", c) != NULL));
}

struct hogan_tagset *
hogan_tags_parse(const void *v, size_t l, unsigned max_tags, size_t max_bytes,
    char **err)
{
	const unsigned char *p = v;
	struct hogan_tagset *r;
	unsigned n = 0;
	size_t bytes = 0, i = 0, start, end, alloc;

	if (err != NULL)
		*err = NULL;
	if (l == 0)
		return (calloc(1, sizeof *r));
	if (l > max_bytes || max_tags == 0) {
		if (err != NULL)
			*err = strdup("tag header exceeds its configured bound");
		return (NULL);
	}
	/* First pass validates and counts. Empty members are deliberately rejected
	 * so two differently spelled headers cannot name the same tag set. */
	while (i < l) {
		while (i < l && (p[i] == ' ' || p[i] == '\t'))
			i++;
		start = i;
		while (i < l && p[i] != ',' && p[i] != ' ' && p[i] != '\t') {
			if (!ht_token(p[i])) goto invalid;
			i++;
		}
		end = i;
		while (i < l && (p[i] == ' ' || p[i] == '\t')) i++;
		if (i < l && p[i] != ',') goto invalid;
		if (end == start || ++n > max_tags || (bytes += end - start) > max_bytes)
			goto invalid;
		if (i < l) {
			i++;
			if (i == l) goto invalid;
		}
	}
	alloc = sizeof *r + n * sizeof r->tag[0] + bytes;
	r = malloc(alloc);
	if (r == NULL)
		return (NULL);
	r->allocated_bytes = alloc;
	/* Keep the allocation sized for the validated header, then compact the
	 * copied representation. The bounds above deliberately apply before this
	 * pass: a repeated token cannot bypass the configured input limits. */
	r->n = 0;
	r->bytes = 0;
	unsigned char *dst = (unsigned char *)(r->tag + n);
	i = n = 0;
	while (i < l) {
		bool duplicate = false;
		while (i < l && (p[i] == ' ' || p[i] == '\t')) i++;
		start = i;
		while (i < l && p[i] != ',' && p[i] != ' ' && p[i] != '\t') i++;
		end = i;
		while (i < l && (p[i] == ' ' || p[i] == '\t')) i++;
		for (unsigned u = 0; u < r->n; u++)
			if (r->tag[u].len == end - start &&
			    memcmp(r->tag[u].ptr, p + start, end - start) == 0) {
				duplicate = true;
				break;
			}
		if (!duplicate) {
			r->tag[r->n].ptr = dst;
			r->tag[r->n].len = end - start;
			memcpy(dst, p + start, end - start);
			dst += end - start;
			r->n++;
			r->bytes += end - start;
		}
		if (i < l) i++;
	}
	return (r);
invalid:
	if (err != NULL)
		*err = strdup("tags must be nonempty RFC token values separated by commas");
	return (NULL);
}

void
hogan_tagset_free(struct hogan_tagset *t)
{
	free(t);
}

struct hogan_tags *
hogan_tags_new(rocksdb_t *db, rocksdb_column_family_handle_t *tag_objects,
    rocksdb_column_family_handle_t *object_tags)
{
	struct hogan_tags *ht = calloc(1, sizeof *ht);
	if (ht != NULL) {
		ht->db = db;
		ht->tag_objects = tag_objects;
		ht->object_tags = object_tags;
	}
	return (ht);
}

void
hogan_tags_destroy(struct hogan_tags *ht)
{
	free(ht);
}

static unsigned char *
ht_tag_key(const struct hogan_tag *tag, uint64_t id, size_t *len)
{
	unsigned char *k;
	if (tag->len > UINT32_MAX)
		return (NULL);
	*len = HT_TAG_HEAD + tag->len + HT_ID_LEN;
	k = malloc(*len);
	if (k == NULL)
		return (NULL);
	k[0] = HT_TAG_PREFIX;
	ht_u32(k + 1, tag->len);
	memcpy(k + HT_TAG_HEAD, tag->ptr, tag->len);
	ht_id(k + HT_TAG_HEAD + tag->len, id);
	return (k);
}

static unsigned char *
ht_object_key(uint64_t id, const struct hogan_tag *tag, size_t *len)
{
	unsigned char *k;
	if (tag->len > UINT32_MAX)
		return (NULL);
	*len = 1 + HT_ID_LEN + 4 + tag->len;
	k = malloc(*len);
	if (k == NULL)
		return (NULL);
	k[0] = HT_OBJECT_PREFIX;
	ht_id(k + 1, id);
	ht_u32(k + 1 + HT_ID_LEN, tag->len);
	memcpy(k + 1 + HT_ID_LEN + 4, tag->ptr, tag->len);
	return (k);
}

static int
ht_batch(struct hogan_tags *ht, rocksdb_writebatch_t *wb, uint64_t id,
    const struct hogan_tagset *set, bool put)
{
	unsigned char *a, *b;
	size_t al, bl;
	for (unsigned u = 0; u < set->n; u++) {
		a = ht_tag_key(&set->tag[u], id, &al);
		b = ht_object_key(id, &set->tag[u], &bl);
		if (a == NULL || b == NULL) {
			free(a);
			free(b);
			return (-1);
		}
		if (put) {
			rocksdb_writebatch_put_cf(wb, ht->tag_objects, (char *)a, al, "", 0);
			rocksdb_writebatch_put_cf(wb, ht->object_tags, (char *)b, bl, "", 0);
		} else {
			rocksdb_writebatch_delete_cf(wb, ht->tag_objects, (char *)a, al);
			rocksdb_writebatch_delete_cf(wb, ht->object_tags, (char *)b, bl);
		}
		free(a);
		free(b);
	}
	return (0);
}

int
hogan_tags_put(struct hogan_tags *ht, rocksdb_writebatch_t *wb, uint64_t id,
    const struct hogan_tagset *set)
{
	return (ht_batch(ht, wb, id, set, true));
}

int
hogan_tags_delete(struct hogan_tags *ht, rocksdb_writebatch_t *wb, uint64_t id,
    const struct hogan_tagset *set)
{
	return (ht_batch(ht, wb, id, set, false));
}

int
hogan_tags_scan(struct hogan_tags *ht, const rocksdb_readoptions_t *base,
    const rocksdb_snapshot_t *snap, const void *tag, size_t taglen,
    uint64_t *resume, size_t limit, hogan_tag_visit_f *visit, void *priv,
    char **err)
{
	struct hogan_tag t = { tag, taglen };
	rocksdb_readoptions_t *ro;
	rocksdb_iterator_t *it;
	unsigned char *prefix, *key;
	size_t pl, kl, n = 0;
	int rc = 0;
	if (err != NULL) *err = NULL;
	prefix = ht_tag_key(&t, 0, &pl);
	if (prefix == NULL) return (-1);
	pl -= HT_ID_LEN;
	key = malloc(pl + HT_ID_LEN);
	if (key == NULL) { free(prefix); return (-1); }
	memcpy(key, prefix, pl);
	ht_id(key + pl, *resume);
	(void)base;
	ro = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(ro, snap);
	it = rocksdb_create_iterator_cf(ht->db, ro, ht->tag_objects);
	rocksdb_iter_seek(it, (char *)key, pl + HT_ID_LEN);
	while (rocksdb_iter_valid(it) && n < limit) {
		const unsigned char *k = (const unsigned char *)rocksdb_iter_key(it, &kl);
		if (kl != pl + HT_ID_LEN || memcmp(k, prefix, pl) != 0) break;
		uint64_t id = ht_get_id(k + pl);
		if (id > *resume) {
			*resume = id;
			n++;
			if (visit(id, priv) != 0) { rc = -1; break; }
		}
		rocksdb_iter_next(it);
	}
	if (rc == 0 && rocksdb_iter_valid(it)) {
		const unsigned char *k = (const unsigned char *)rocksdb_iter_key(it, &kl);
		if (kl == pl + HT_ID_LEN && memcmp(k, prefix, pl) == 0) rc = 1;
	}
	char *re = NULL;
	rocksdb_iter_get_error(it, &re);
	if (re != NULL) {
		if (err != NULL) *err = re; else rocksdb_free(re);
		rc = -1;
	}
	rocksdb_iter_destroy(it);
	rocksdb_readoptions_destroy(ro);
	free(key); free(prefix);
	return (rc);
}

int
hogan_tags_collect(struct hogan_tags *ht, const rocksdb_readoptions_t *base,
    const rocksdb_snapshot_t *snap, rocksdb_writebatch_t *wb, size_t limit,
    struct hogan_tag_cursor *resume, hogan_tag_live_f *live, void *priv,
    char **err)
{
	rocksdb_readoptions_t *ro;
	rocksdb_iterator_t *it;
	size_t kl, n = 0;
	int rc = 0;
	unsigned char seek[1] = { HT_TAG_PREFIX };
	if (err != NULL) *err = NULL;
	(void)base;
	ro = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(ro, snap);
	it = rocksdb_create_iterator_cf(ht->db, ro, ht->tag_objects);
	if (resume->key != NULL)
		rocksdb_iter_seek(it, resume->key, resume->len);
	else
		rocksdb_iter_seek(it, (char *)seek, sizeof seek);
	if (resume->key != NULL && rocksdb_iter_valid(it)) {
		const char *k = rocksdb_iter_key(it, &kl);
		if (kl == resume->len && memcmp(k, resume->key, kl) == 0)
			rocksdb_iter_next(it);
	}
	while (rocksdb_iter_valid(it) && n < limit) {
		const unsigned char *k = (const unsigned char *)rocksdb_iter_key(it, &kl);
		uint32_t tl;
		if (kl < HT_TAG_HEAD + HT_ID_LEN || k[0] != HT_TAG_PREFIX) break;
		tl = ((uint32_t)k[1] << 24) | ((uint32_t)k[2] << 16) |
		    ((uint32_t)k[3] << 8) | k[4];
		if (kl != HT_TAG_HEAD + (size_t)tl + HT_ID_LEN) { rc = -1; break; }
		uint64_t id = ht_get_id(k + kl - HT_ID_LEN);
		int state = live(id, priv);
		if (state < 0) { rc = -1; break; }
		if (state == 0) {
			struct hogan_tag t = { k + HT_TAG_HEAD, tl };
			size_t ol;
			unsigned char *ok = ht_object_key(id, &t, &ol);
			if (ok == NULL) { rc = -1; break; }
			rocksdb_writebatch_delete_cf(wb, ht->tag_objects, (char *)k, kl);
			rocksdb_writebatch_delete_cf(wb, ht->object_tags, (char *)ok, ol);
			free(ok);
		}
		void *last = malloc(kl);
		if (last == NULL) { rc = -1; break; }
		memcpy(last, k, kl);
		free(resume->key);
		resume->key = last;
		resume->len = kl;
		n++;
		rocksdb_iter_next(it);
	}
	if (rc == 0 && rocksdb_iter_valid(it))
		rc = 1;
	char *re = NULL;
	rocksdb_iter_get_error(it, &re);
	if (re != NULL) { if (err != NULL) *err = re; else rocksdb_free(re); rc = -1; }
	rocksdb_iter_destroy(it);
	rocksdb_readoptions_destroy(ro);
	return (rc);
}

int
hogan_tags_collect_id(struct hogan_tags *ht, const rocksdb_snapshot_t *snap,
    rocksdb_writebatch_t *wb, uint64_t id, size_t limit, size_t *removed,
    char **err)
{
	rocksdb_readoptions_t *ro;
	rocksdb_iterator_t *it;
	unsigned char lo[1 + HT_ID_LEN], hi[1 + HT_ID_LEN];
	size_t kl, n = 0;
	int rc = 0;

	if (err != NULL) *err = NULL;
	lo[0] = HT_OBJECT_PREFIX;
	ht_id(lo + 1, id);
	/* Without a bound the iterator would step through the tombstones that
	 * earlier collections left under the following ids. */
	if (id == UINT64_MAX) {
		hi[0] = HT_OBJECT_PREFIX + 1;
		ht_id(hi + 1, 0);
	} else {
		hi[0] = HT_OBJECT_PREFIX;
		ht_id(hi + 1, id + 1);
	}
	ro = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(ro, snap);
	rocksdb_readoptions_set_iterate_upper_bound(ro, (char *)hi, sizeof hi);
	it = rocksdb_create_iterator_cf(ht->db, ro, ht->object_tags);
	rocksdb_iter_seek(it, (char *)lo, sizeof lo);
	while (rocksdb_iter_valid(it) && n < limit) {
		const unsigned char *k = (const unsigned char *)rocksdb_iter_key(it, &kl);
		uint32_t tl;
		if (kl < sizeof lo + 4 || memcmp(k, lo, sizeof lo) != 0) { rc = -1; break; }
		tl = ((uint32_t)k[9] << 24) | ((uint32_t)k[10] << 16) |
		    ((uint32_t)k[11] << 8) | k[12];
		if (kl != sizeof lo + 4 + (size_t)tl) { rc = -1; break; }
		struct hogan_tag t = { k + sizeof lo + 4, tl };
		size_t tkl;
		unsigned char *tk = ht_tag_key(&t, id, &tkl);
		if (tk == NULL) { rc = -1; break; }
		rocksdb_writebatch_delete_cf(wb, ht->tag_objects, (char *)tk, tkl);
		rocksdb_writebatch_delete_cf(wb, ht->object_tags, (const char *)k, kl);
		free(tk);
		n++;
		rocksdb_iter_next(it);
	}
	if (rc == 0 && rocksdb_iter_valid(it))
		rc = 1;
	char *re = NULL;
	rocksdb_iter_get_error(it, &re);
	if (re != NULL) { if (err != NULL) *err = re; else rocksdb_free(re); rc = -1; }
	rocksdb_iter_destroy(it);
	rocksdb_readoptions_destroy(ro);
	*removed = n;
	return (rc);
}

void
hogan_tag_cursor_fini(struct hogan_tag_cursor *cursor)
{
	free(cursor->key);
	cursor->key = NULL;
	cursor->len = 0;
}
