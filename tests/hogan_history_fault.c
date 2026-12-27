/* SPDX-License-Identifier: MPL-2.0 */
/* Change one logical record while keeping its RocksDB checksum valid. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rocksdb/c.h>

static const char *const cf_names[] = {"default", "meta", "fixed", "body", "tag_gen"};

static void die(const char *what, char *err)
{
	fprintf(stderr, "hogan-history-fault: %s%s%s\n", what, err == NULL ? "" : ": ",
	    err == NULL ? "" : err);
	rocksdb_free(err);
	exit(2);
}

static void put64be(char value[8], uint64_t n)
{
	for (unsigned i = 0; i < 8; i++)
		value[i] = (char)(n >> (56 - i * 8));
}

int main(int argc, char **argv)
{
	rocksdb_options_t	       *opt;
	rocksdb_column_family_handle_t *cf[5];
	rocksdb_readoptions_t	       *ropt;
	rocksdb_writeoptions_t	       *wopt;
	rocksdb_writebatch_t	       *batch;
	rocksdb_iterator_t	       *it;
	rocksdb_t		       *db;
	const char		       *key;
	size_t				key_len;
	char				value[8], *err = NULL;

	if (argc != 3) {
		fprintf(stderr, "usage: %s DB CASE\n", argv[0]);
		return 2;
	}
	opt = rocksdb_options_create();
	rocksdb_options_set_create_if_missing(opt, 0);
	{
		const rocksdb_options_t *cfopt[5];
		for (unsigned i = 0; i < 5; i++)
			cfopt[i] = opt;
		db = rocksdb_open_column_families(opt, argv[1], 5, cf_names, cfopt, cf, &err);
	}
	if (db == NULL)
		die("open", err);
	wopt = rocksdb_writeoptions_create();
	ropt = rocksdb_readoptions_create();
	batch = rocksdb_writebatch_create();
	if (!strcmp(argv[2], "huge-length")) {
		const char *fixed;
		char	   *copy;
		size_t	    len;

		it = rocksdb_create_iterator_cf(db, ropt, cf[2]);
		rocksdb_iter_seek_to_first(it);
		if (!rocksdb_iter_valid(it))
			die("fixed is empty", NULL);
		key = rocksdb_iter_key(it, &key_len);
		fixed = rocksdb_iter_value(it, &len);
		/* The length follows the format header and 32-byte digest.
		 * This would require more than 32 bits for a piece index. */
		if (key_len != 8 || len < 48)
			die("invalid fixed record", NULL);
		copy = malloc(len);
		if (copy == NULL)
			die("malloc", NULL);
		memcpy(copy, fixed, len);
		put64be(copy + 40, INT64_MAX);
		rocksdb_writebatch_put_cf(batch, cf[2], key, key_len, copy, len);
		free(copy);
		rocksdb_iter_destroy(it);
	} else if (!strcmp(argv[2], "missing-floor")) {
		rocksdb_writebatch_delete_cf(batch, cf[0], "tag_gen_floor", 13);
	} else if (!strcmp(argv[2], "nonzero-floor")) {
		put64be(value, 1);
		rocksdb_writebatch_put_cf(batch, cf[0], "tag_gen_floor", 13, value, sizeof value);
	} else if (!strcmp(argv[2], "missing-high")) {
		rocksdb_writebatch_delete_cf(batch, cf[0], "tag_gen_high", 12);
	} else if (!strcmp(argv[2], "high-low")) {
		put64be(value, 0);
		rocksdb_writebatch_put_cf(batch, cf[0], "tag_gen_high", 12, value, sizeof value);
	} else if (!strcmp(argv[2], "zero") || !strcmp(argv[2], "max")) {
		it = rocksdb_create_iterator_cf(db, ropt, cf[4]);
		rocksdb_iter_seek_to_first(it);
		if (!rocksdb_iter_valid(it)) {
			rocksdb_iter_destroy(it);
			die("tag_gen is empty", NULL);
		}
		key = rocksdb_iter_key(it, &key_len);
		if (key_len != 16) {
			rocksdb_iter_destroy(it);
			die("invalid tag_gen key", NULL);
		}
		put64be(value, !strcmp(argv[2], "zero") ? 0 : UINT64_MAX);
		rocksdb_writebatch_put_cf(batch, cf[4], key, key_len, value, sizeof value);
		rocksdb_iter_destroy(it);
	} else {
		rocksdb_writebatch_destroy(batch);
		rocksdb_writeoptions_destroy(wopt);
		rocksdb_readoptions_destroy(ropt);
		rocksdb_close(db);
		rocksdb_options_destroy(opt);
		fprintf(stderr, "unknown case: %s\n", argv[2]);
		return 2;
	}
	rocksdb_write(db, wopt, batch, &err);
	if (err != NULL)
		die("write", err);
	rocksdb_writebatch_destroy(batch);
	rocksdb_writeoptions_destroy(wopt);
	rocksdb_readoptions_destroy(ropt);
	for (unsigned i = 0; i < 5; i++)
		rocksdb_column_family_handle_destroy(cf[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opt);
	return 0;
}
