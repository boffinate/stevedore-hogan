/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "hogan_generations.h"
#include "hogan_tags.h"

struct pruned {
	unsigned count;
	uint64_t last;
};

static int
seen(const struct hg_digest *digest, uint64_t generation, void *priv)
{
	struct pruned *p = priv;
	(void)digest;
	p->count++;
	p->last = generation;
	return (0);
}

static void
digest(const char *tag, struct hg_digest *d)
{
	hg_digest_tag(tag, strlen(tag), d);
}

int
main(void)
{
	struct hg_map *m;
	struct hg_digest a, b, c;
	struct pruned p = { 0 };
	struct hogan_tagset *set;
	const struct hg_digest *packed;
	void *record;
	size_t len;
	unsigned n;
	char *err = NULL;

	/* objects=off still gives purges a useful finite table. */
	m = hg_map_new(0);
	assert(m != NULL && hg_map_capacity(m) == HG_DEFAULT_CAP_OBJECTS);
	hg_map_destroy(m);
	m = hg_map_new(2);
	assert(m != NULL);
	digest("one", &a); digest("two", &b); digest("three", &c);
	assert(hg_map_set(m, &a, 10));
	assert(hg_map_set(m, &b, 20));
	/* A re-purge updates in place and cannot need another slot. */
	assert(hg_map_set(m, &a, 30));
	assert(hg_map_get(m, &a, &p.last) && p.last == 30);
	assert(!hg_map_set(m, &c, 40));
	assert(hg_map_prune(m, 1, seen, &p) == 0);
	assert(p.count == 1 && p.last == 20 && hg_map_floor(m) == 20);
	assert(!hg_map_get(m, &b, NULL));
	assert(hg_map_get(m, &a, NULL));
	assert(hg_map_set(m, &c, 40));
	hg_map_destroy(m);
	/* The requested history bound is exact, independent of probe slack. */
	m = hg_map_new(1);
	assert(m != NULL && hg_map_capacity(m) == 1);
	digest("only", &a);
	assert(!hg_map_set(m, &a, 0));
	assert(hg_map_set(m, &a, 1));
	digest("full", &a);
	assert(!hg_map_set(m, &a, 99));
	hg_map_destroy(m);

	set = hogan_tags_parse("green, blue", 11, 8, 64, &err);
	assert(set != NULL && err == NULL);
	assert(hg_packed_encode(set, &record, &len) == 0);
	assert(hg_packed_decode(record, len, &packed, &n) == 0 && n == 2);
	assert(hg_digest_cmp(&packed[0], &packed[1]) < 0);
	/* These all must be rejected rather than making damaged tags look empty. */
	assert(hg_packed_decode(record, len - 1, NULL, NULL) != 0);
	((unsigned char *)record)[0]++;
	assert(hg_packed_decode(record, len, NULL, NULL) != 0);
	((unsigned char *)record)[0]--;
	((unsigned char *)record)[1] = HG_PACKED_UNTAGGED;
	assert(hg_packed_decode(record, len, NULL, NULL) != 0);
	free(record);
	hogan_tagset_free(set);
	set = hogan_tags_parse("blue, blue, green", 17, 8, 64, &err);
	assert(set != NULL && err == NULL && set->n == 2);
	assert(hg_packed_encode(set, &record, &len) == 0);
	assert(hg_packed_decode(record, len, &packed, &n) == 0 && n == 2);
	free(record);
	hogan_tagset_free(set);
	set = hogan_tags_parse("", 0, 8, 64, &err);
	assert(set != NULL && err == NULL);
	assert(hg_packed_encode(set, &record, &len) == 0);
	assert(hg_packed_decode(record, len, &packed, &n) == 0 && n == 0);
	free(record);
	hogan_tagset_free(set);
	return (0);
}
