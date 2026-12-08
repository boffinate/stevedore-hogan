/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rocksdb/c.h>

#include "hogan_tags.h"

struct seen { unsigned n; uint64_t ids[8]; };
struct counted { uint64_t n; };

static int
visit(uint64_t id, void *priv)
{
	struct seen *s = priv;
	assert(s->n < sizeof s->ids / sizeof s->ids[0]);
	s->ids[s->n++] = id;
	return (0);
}

static int
count(uint64_t id, void *priv)
{
	struct counted *c = priv;
	(void)id;
	c->n++;
	return (0);
}

struct primary {
	rocksdb_t *db;
	rocksdb_readoptions_t *ro;
	rocksdb_column_family_handle_t *meta;
};

static int
is_live(uint64_t id, void *priv)
{
	struct primary *p = priv;
	unsigned char key[8];
	size_t len;
	char *err = NULL;
	for (unsigned u = 0; u < 8; u++) key[u] = id >> (56 - 8 * u);
	char *v = rocksdb_get_cf(p->db, p->ro, p->meta, (char *)key, sizeof key,
	    &len, &err);
	if (err != NULL) { rocksdb_free(err); return (-1); }
	if (v == NULL) return (0);
	rocksdb_free(v);
	return (1);
}

int
main(int argc, char **argv)
{
	rocksdb_options_t *opt;
	rocksdb_column_family_handle_t *def, *tag, *obj, *meta;
	rocksdb_t *db;
	rocksdb_writeoptions_t *wo;
	rocksdb_readoptions_t *ro;
	rocksdb_writebatch_t *wb;
	struct hogan_tags *ht;
	struct hogan_tagset *tags;
	char *err = NULL;
	uint64_t resume = 0;
	struct seen seen = { 0 };

	assert(argc == 2 || (argc == 3 && strcmp(argv[2], "million") == 0));
	opt = rocksdb_options_create();
	rocksdb_options_set_create_if_missing(opt, 1);
	db = rocksdb_open(opt, argv[1], &err);
	assert(db != NULL && err == NULL);
	def = rocksdb_create_column_family(db, opt, "default_unused", &err);
	/* A fresh database already owns its default CF; only create our three. */
	assert(def != NULL && err == NULL);
	tag = rocksdb_create_column_family(db, opt, "tag_objects", &err);
	obj = rocksdb_create_column_family(db, opt, "object_tags", &err);
	meta = rocksdb_create_column_family(db, opt, "meta", &err);
	assert(tag != NULL && obj != NULL && meta != NULL && err == NULL);
	wo = rocksdb_writeoptions_create();
	ro = rocksdb_readoptions_create();
	ht = hogan_tags_new(db, tag, obj);
	tags = hogan_tags_parse(" blue,green\t", 12, 8, 64, &err);
	assert(tags != NULL && err == NULL && tags->n == 2);
	struct hogan_tagset *duplicates = hogan_tags_parse("blue,blue,green,blue",
	    20, 8, 64, &err);
	assert(duplicates != NULL && err == NULL && duplicates->n == 2 &&
	    duplicates->bytes == 9 && duplicates->tag[0].len == 4 &&
	    duplicates->tag[1].len == 5);
	/* Raw input bounds still apply before duplicate compaction. */
	assert(hogan_tags_parse("blue,blue", 9, 1, 64, &err) == NULL);
	free(err); err = NULL;
	assert(hogan_tags_parse("blue,,green", 11, 8, 64, &err) == NULL);
	free(err); err = NULL;
	assert(hogan_tags_parse("blue,", 5, 8, 64, &err) == NULL);
	free(err); err = NULL;
	assert(hogan_tags_parse("blue\0green", 10, 8, 64, &err) == NULL);
	free(err); err = NULL;
	const unsigned char nonascii[] = { 'b', 'l', 'u', 'e', 0xff };
	assert(hogan_tags_parse(nonascii, sizeof nonascii, 8, 64, &err) == NULL);
	free(err); err = NULL;

	wb = rocksdb_writebatch_create();
	assert(hogan_tags_put(ht, wb, 7, tags) == 0);
	unsigned char key[8] = { 0, 0, 0, 0, 0, 0, 0, 7 };
	rocksdb_writebatch_put_cf(wb, meta, (char *)key, sizeof key, "live", 4);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	struct hogan_tagset *blue = hogan_tags_parse("blue", 4, 8, 64, &err);
	assert(blue != NULL && err == NULL);
	wb = rocksdb_writebatch_create();
	assert(hogan_tags_put(ht, wb, 8, blue) == 0);
	assert(hogan_tags_put(ht, wb, 9, blue) == 0);
	unsigned char key8[8] = { 0, 0, 0, 0, 0, 0, 0, 8 };
	rocksdb_writebatch_put_cf(wb, meta, (char *)key8, sizeof key8, "live", 4);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	assert(hogan_tags_scan(ht, ro, NULL, "blue", 4, &resume, 1, visit, &seen,
	    &err) == 1 && err == NULL && seen.n == 1 && seen.ids[0] == 7);

	/* Removing a primary record leaves a stale reverse entry. The first batch
	 * must pass live entries before it reaches that tail entry. */
	wb = rocksdb_writebatch_create();
	rocksdb_writebatch_delete_cf(wb, meta, (char *)key, sizeof key);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	const rocksdb_snapshot_t *snapshot = rocksdb_create_snapshot(db);
	rocksdb_readoptions_set_snapshot(ro, snapshot);
	struct primary primary = { db, ro, meta };
	wb = rocksdb_writebatch_create();
	struct hogan_tag_cursor cursor = { 0 };
	assert(hogan_tags_collect(ht, ro, snapshot, wb, 2, &cursor, is_live, &primary,
	    &err) == 1 && err == NULL);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	wb = rocksdb_writebatch_create();
	assert(hogan_tags_collect(ht, ro, snapshot, wb, 100, &cursor, is_live, &primary,
	    &err) == 0 && err == NULL);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	rocksdb_readoptions_set_snapshot(ro, NULL);
	rocksdb_release_snapshot(db, snapshot);
	resume = 0; seen.n = 0;
	assert(hogan_tags_scan(ht, ro, NULL, "blue", 4, &resume, 8, visit, &seen,
	    &err) == 0 && seen.n == 1 && seen.ids[0] == 8);

	/* One id's memberships go through its reverse entries, at most limit
	 * per batch, and its neighbours keep theirs. */
	struct hogan_tagset *three = hogan_tags_parse("red,green,teal", 14, 8, 64,
	    &err);
	assert(three != NULL && err == NULL);
	wb = rocksdb_writebatch_create();
	for (uint64_t id = 20; id <= 22; id++)
		assert(hogan_tags_put(ht, wb, id, three) == 0);
	rocksdb_write(db, wo, wb, &err);
	assert(err == NULL);
	rocksdb_writebatch_destroy(wb);
	size_t removed;
	int more;
	do {
		snapshot = rocksdb_create_snapshot(db);
		wb = rocksdb_writebatch_create();
		more = hogan_tags_collect_id(ht, snapshot, wb, 21, 2, &removed, &err);
		assert(more >= 0 && err == NULL && removed == (more ? 2 : 1));
		rocksdb_write(db, wo, wb, &err);
		assert(err == NULL);
		rocksdb_writebatch_destroy(wb);
		rocksdb_release_snapshot(db, snapshot);
	} while (more);
	assert(hogan_tags_collect_id(ht, NULL, NULL, 21, 2, &removed, &err) == 0 &&
	    removed == 0 && err == NULL);
	static const char *const reds[] = { "red", "green", "teal" };
	for (unsigned u = 0; u < 3; u++) {
		resume = 0; seen.n = 0;
		assert(hogan_tags_scan(ht, ro, NULL, reds[u], strlen(reds[u]),
		    &resume, 8, visit, &seen, &err) == 0 && err == NULL &&
		    seen.n == 2 && seen.ids[0] == 20 && seen.ids[1] == 22);
	}
	hogan_tagset_free(three);

	if (argc == 3) {
		struct hogan_tagset *million = hogan_tags_parse("million", 7, 8, 64,
		    &err);
		rocksdb_flushoptions_t *fo;
		uint64_t tag_bytes = 0, object_bytes = 0;
		assert(million != NULL && err == NULL);
		for (uint64_t id = 1000; id < 1001000; id++) {
			wb = rocksdb_writebatch_create();
			assert(hogan_tags_put(ht, wb, id, million) == 0);
			rocksdb_write(db, wo, wb, &err);
			assert(err == NULL);
			rocksdb_writebatch_destroy(wb);
		}
		fo = rocksdb_flushoptions_create();
		rocksdb_flushoptions_set_wait(fo, 1);
		rocksdb_flush_cf(db, fo, tag, &err);
		assert(err == NULL);
		rocksdb_flush_cf(db, fo, obj, &err);
		assert(err == NULL);
		rocksdb_flushoptions_destroy(fo);
		assert(rocksdb_property_int_cf(db, tag,
		    "rocksdb.live-sst-files-size", &tag_bytes) == 0);
		assert(rocksdb_property_int_cf(db, obj,
		    "rocksdb.live-sst-files-size", &object_bytes) == 0);
		resume = 0;
		struct counted counted = { 0 };
		while (hogan_tags_scan(ht, ro, NULL, "million", 7, &resume, 4096,
		    count, &counted, &err) == 1)
			assert(err == NULL);
		assert(err == NULL && counted.n == 1000000);
		printf("million_tag_objects=1000000 tag_sst_bytes=%ju object_sst_bytes=%ju\n",
		    (uintmax_t)tag_bytes, (uintmax_t)object_bytes);
		hogan_tagset_free(million);
	}

	hogan_tag_cursor_fini(&cursor);
	hogan_tagset_free(duplicates); hogan_tagset_free(blue); hogan_tagset_free(tags); hogan_tags_destroy(ht);
	rocksdb_readoptions_destroy(ro); rocksdb_writeoptions_destroy(wo);
	rocksdb_column_family_handle_destroy(meta); rocksdb_column_family_handle_destroy(obj);
	rocksdb_column_family_handle_destroy(tag); rocksdb_column_family_handle_destroy(def);
	rocksdb_close(db); rocksdb_options_destroy(opt);
	return (0);
}
