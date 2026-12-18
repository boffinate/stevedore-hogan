/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hogan_generations.h"
#include "hogan_tag_filter.h"
#include "hogan_tags.h"

static void digest(const char *tag, struct hg_digest *d)
{
	hg_digest_tag(tag, strlen(tag), d);
}

static void digest_n(unsigned i, struct hg_digest *d)
{
	char t[24];

	snprintf(t, sizeof t, "n%u", i);
	digest(t, d);
}

static uint64_t rnd_state;

static uint64_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state;
}

static void test_tag_filter_budget(void)
{
	struct hogan_tag_filter f;
	uint64_t		ext[16];
	const size_t		sizes[] = {24, 32, 40, 56, 80};

	assert(hogan_tag_filter_init(NULL, 64, NULL, 0) != 0);
	assert(hogan_tag_filter_init(&f, 0, NULL, 0) != 0);
	assert(hogan_tag_filter_init(&f, 16, NULL, 0) != 0);
	assert(hogan_tag_filter_init(&f, 23, NULL, 0) != 0);
	assert(hogan_tag_filter_init(&f, 64, ext, 4) != 0);

	/* Default 32 MiB budget across 3 disjoint partitions (4,194,304 buckets). */
	assert(hogan_tag_filter_init(&f, HOGAN_TAG_FILTER_DEFAULT_BYTES, NULL, 0) == 0);
	assert(f.total_buckets == 4194304);
	assert(f.part_offset[0] == 0);
	assert(f.part_offset[1] == f.part_len[0]);
	assert(f.part_offset[2] == f.part_len[0] + f.part_len[1]);
	assert(f.part_len[0] + f.part_len[1] + f.part_len[2] == 4194304);
	assert(hogan_tag_filter_bytes(&f) == HOGAN_TAG_FILTER_DEFAULT_BYTES);
	hogan_tag_filter_destroy(&f);

	/* Uneven small budgets split cleanly into 3 disjoint partitions. */
	for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
		size_t expected = sizes[i] / sizeof(uint64_t);
		assert(hogan_tag_filter_init(&f, sizes[i], ext, sizeof ext / sizeof ext[0]) == 0);
		assert(f.total_buckets == expected);
		assert(hogan_tag_filter_bytes(&f) == expected * sizeof(uint64_t));
		assert(f.part_len[0] + f.part_len[1] + f.part_len[2] == expected);
		assert(f.part_offset[1] == f.part_len[0]);
		assert(f.part_offset[2] == f.part_len[0] + f.part_len[1]);
		hogan_tag_filter_destroy(&f);
	}
}

static void test_tag_filter_edge_cases(void)
{
	struct hogan_tag_filter f;
	struct hg_digest	d1, d2, d3, d4;
	uint64_t		backing[6], est;

	digest("tag-alpha", &d1);
	digest("tag-beta", &d2);
	digest("tag-gamma", &d3);
	digest("tag-delta", &d4);

	/* 3 buckets (1 per partition) forces every tag to collide in all 3 partitions. */
	assert(hogan_tag_filter_init(&f, HOGAN_TAG_FILTER_MIN_BYTES, backing, 3) == 0);
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) == 0);
	hogan_tag_filter_observe_purge(&f, &d1, 50);
	hogan_tag_filter_observe_purge(&f, &d1, 20); /* out-of-order lower gen never shrinks */
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) == 50);
	assert(hogan_tag_filter_query_upper_bound(&f, &d2) == 50);
	/* Boundary equality: estimate <= fetch_id is fresh; > requires exact lookup. */
	assert((hogan_tag_filter_query_upper_bound(&f, &d2) <= 50) == 1);
	assert((hogan_tag_filter_query_upper_bound(&f, &d2) <= 49) == 0);
	hogan_tag_filter_observe_purge(&f, &d2, UINT64_MAX - 1);
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) == UINT64_MAX - 1);
	hogan_tag_filter_observe_purge(&f, &d3, UINT64_MAX);
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) == UINT64_MAX);
	assert((hogan_tag_filter_query_upper_bound(&f, &d1) <= UINT64_MAX - 1) == 0);
	assert((hogan_tag_filter_query_upper_bound(&f, &d1) <= UINT64_MAX) == 1);
	hogan_tag_filter_destroy(&f);

	/* 6 buckets (2 per partition): single-partition collision stays below
	 * untouched partitions; observing a tag raises all 3 of its partitions. */
	assert(hogan_tag_filter_init(&f, 48, backing, 6) == 0);
	hogan_tag_filter_observe_purge(&f, &d1, 200);
	hogan_tag_filter_observe_purge(&f, &d2, 250);
	hogan_tag_filter_observe_purge(&f, &d3, 300);
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) >= 200);
	assert(hogan_tag_filter_query_upper_bound(&f, &d2) >= 250);
	assert(hogan_tag_filter_query_upper_bound(&f, &d3) >= 300);
	est = hogan_tag_filter_query_upper_bound(&f, &d4);
	assert(est <= 300);
	/* Verify independent partition hashing produces distinct bucket values. */
	unsigned saw_diff = 0;
	for (unsigned k = 0; k < 32; k++) {
		struct hg_digest dk;
		uint64_t	 pmin = UINT64_MAX, pmax = 0;
		digest_n(k + 100, &dk);
		hogan_tag_filter_observe_purge(&f, &dk, 500 + k);
		for (unsigned p = 0; p < HOGAN_TAG_FILTER_PARTS; p++) {
			size_t	 idx = f.part_offset[p];
			uint64_t v0 = f.buckets[idx];
			uint64_t v1 = f.buckets[idx + 1];
			if (v0 != v1)
				saw_diff = 1;
			if (v0 < pmin)
				pmin = v0;
			if (v1 > pmax)
				pmax = v1;
		}
		if (pmin != pmax)
			saw_diff = 1;
	}
	assert(saw_diff);
	hogan_tag_filter_destroy(&f);
}

static uint64_t tag_filter_wrong_max(const struct hogan_tag_filter *f)
{
	uint64_t est = 0;

	for (unsigned p = 0; p < HOGAN_TAG_FILTER_PARTS; p++) {
		for (size_t j = 0; j < f->part_len[p]; j++) {
			uint64_t v = f->buckets[f->part_offset[p] + j];
			if (v > est)
				est = v;
		}
	}
	return est;
}

static void test_tag_filter_oracle_seed(
    uint64_t seed, size_t ntags, size_t filter_bytes, size_t ops)
{
	struct hogan_tag_filter f;
	struct hg_digest       *tags;
	uint64_t	       *exact;
	unsigned		skips = 0, false_pos = 0, exact_stale = 0, queries = 0;

	rnd_state = seed;
	assert(hogan_tag_filter_init(&f, filter_bytes, NULL, 0) == 0);
	tags = calloc(ntags, sizeof *tags);
	exact = calloc(ntags, sizeof *exact);
	assert(tags != NULL && exact != NULL);
	for (size_t i = 0; i < ntags; i++)
		digest_n((unsigned)i, &tags[i]);

	uint64_t next_gen = 10;
	for (size_t step = 0; step < ops; step++) {
		size_t	 t = (size_t)(rnd() % ntags);
		uint64_t g;

		if ((rnd() % 5) == 0 && step > 10)
			g = 1 + (rnd() % next_gen); /* out-of-order lower/duplicate */
		else
			g = next_gen++;
		if (g > exact[t])
			exact[t] = g;
		hogan_tag_filter_observe_purge(&f, &tags[t], g);

		/* Probe purged, equality-boundary, and never-purged tags. */
		for (int q = 0; q < 3; q++) {
			size_t	 qt = (q == 0) ? t : (size_t)(rnd() % ntags);
			uint64_t est = hogan_tag_filter_query_upper_bound(&f, &tags[qt]);
			uint64_t fetch_id;
			int	 filter_says_fresh, oracle_says_stale, resolved_stale;

			/* Invariant: upper bound never underestimates exact purge generation. */
			assert(est >= exact[qt]);

			if (q == 1 && exact[qt] > 0)
				fetch_id = exact[qt];
			else if (q == 2 && exact[qt] > 1)
				fetch_id = exact[qt] - 1;
			else
				fetch_id = rnd() % (next_gen + 5);

			filter_says_fresh = (est <= fetch_id);
			oracle_says_stale = (exact[qt] > fetch_id);
			if (filter_says_fresh) {
				assert(!oracle_says_stale);
				resolved_stale = 0;
				skips++;
			} else {
				resolved_stale = oracle_says_stale;
				if (!oracle_says_stale)
					false_pos++;
			}
			assert(resolved_stale == oracle_says_stale);
			if (oracle_says_stale)
				exact_stale++;
			queries++;
		}
	}

	assert(queries == ops * 3);
	assert(exact_stale > 0);
	/* At 4 KiB+ the filter must actually skip checks (not a constant-infinity
	 * stub), and in the unsaturated 64 KiB regime skips must greatly exceed
	 * false positives. */
	if (filter_bytes >= 4096)
		assert(skips > 0);
	if (filter_bytes >= 65536)
		assert(skips > false_pos * 10);
	free(exact);
	free(tags);
	hogan_tag_filter_destroy(&f);
}

static void test_tag_filter_negative_combiner(void)
{
	struct hogan_tag_filter f;
	struct hg_digest	d1, d2;
	uint64_t		backing[6];

	digest("comb-1", &d1);
	digest("comb-2", &d2);
	assert(hogan_tag_filter_init(&f, 48, backing, 6) == 0);
	/* Raise every bucket in partition 0 while partitions 1 and 2 remain 0. */
	for (size_t i = 0; i < f.part_len[0]; i++)
		backing[f.part_offset[0] + i] = 100;
	assert(hogan_tag_filter_query_upper_bound(&f, &d2) == 0);
	assert(tag_filter_wrong_max(&f) == 100);
	assert(hogan_tag_filter_query_upper_bound(&f, &d2) < tag_filter_wrong_max(&f));
	/* Observing a purge for d1 updates all 3 partitions, so min recovers >= 200. */
	hogan_tag_filter_observe_purge(&f, &d1, 200);
	assert(hogan_tag_filter_query_upper_bound(&f, &d1) == 200);
	hogan_tag_filter_destroy(&f);
}

struct conc_ctx {
	struct hogan_tag_filter *f;
	const struct hg_digest	*tags;
	size_t			 ntags;
	int			 stop; /* atomic */
};

static void *tag_filter_reader(void *priv)
{
	struct conc_ctx *c = priv;
	uint64_t	*prev;

	prev = calloc(c->ntags, sizeof *prev);
	assert(prev != NULL);
	while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
		for (size_t i = 0; i < c->ntags; i++) {
			uint64_t est = hogan_tag_filter_query_upper_bound(c->f, &c->tags[i]);
			assert(est >= prev[i]);
			prev[i] = est;
		}
	}
	free(prev);
	return NULL;
}

static void test_tag_filter_concurrent(void)
{
	struct hogan_tag_filter f;
	struct hg_digest	tags[256];
	uint64_t		exact[256] = {0};
	struct conc_ctx		ctx;
	pthread_t		readers[4];

	assert(hogan_tag_filter_init(&f, 4096, NULL, 0) == 0);
	for (size_t i = 0; i < 256; i++)
		digest_n((unsigned)i, &tags[i]);
	ctx.f = &f;
	ctx.tags = tags;
	ctx.ntags = 256;
	ctx.stop = 0;
	for (unsigned i = 0; i < 4; i++)
		assert(pthread_create(&readers[i], NULL, tag_filter_reader, &ctx) == 0);
	for (uint64_t step = 1; step <= 10000; step++) {
		size_t idx = (size_t)((step * 73U) % 256U);
		hogan_tag_filter_observe_purge(&f, &tags[idx], step);
		exact[idx] = step;
	}
	__atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
	for (unsigned i = 0; i < 4; i++)
		assert(pthread_join(readers[i], NULL) == 0);
	for (size_t i = 0; i < 256; i++)
		assert(hogan_tag_filter_query_upper_bound(&f, &tags[i]) >= exact[i]);
	hogan_tag_filter_destroy(&f);
}

static void test_tag_filter(void)
{
	const uint64_t seeds[] = {
	    0x123456789abcdef0ULL, 0x9e3779b97f4a7c15ULL, 0xdeadbeefcafebabeULL};
	size_t b_tiny = HOGAN_TAG_FILTER_MIN_BYTES; /* 3 buckets -> total collision */
	size_t b_small = 256; /* 32 buckets -> heavy collisions */
	size_t b_med = 4096; /* 512 buckets -> saturated */
	size_t b_sparse = 65536; /* 8192 buckets -> low-collision operating regime */

	test_tag_filter_budget();
	test_tag_filter_edge_cases();
	test_tag_filter_negative_combiner();
	test_tag_filter_concurrent();
	for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++) {
		test_tag_filter_oracle_seed(seeds[i], 64, b_tiny, 500);
		test_tag_filter_oracle_seed(seeds[i], 256, b_small, 2000);
		test_tag_filter_oracle_seed(seeds[i] ^ 0x55aa55aaULL, 1024, b_med, 4000);
		test_tag_filter_oracle_seed(seeds[i] ^ 0xaa55aa55ULL, 1024, b_sparse, 1000);
	}
	printf("tag_filter: ok (default=%zu bytes; seeds=%#llx,%#llx,%#llx)\n",
	    HOGAN_TAG_FILTER_DEFAULT_BYTES, (unsigned long long)seeds[0],
	    (unsigned long long)seeds[1], (unsigned long long)seeds[2]);
}

int main(void)
{
	struct hg_digest	a, b;
	struct hogan_tagset    *set;
	const struct hg_digest *packed;
	void		       *record;
	size_t			len;
	unsigned		n;
	char		       *err = NULL;

	/* Distinct tags produce distinct stable digests. */
	digest("green", &a);
	digest("blue", &b);
	assert(hg_digest_cmp(&a, &b) != 0);
	digest("green", &b);
	assert(hg_digest_cmp(&a, &b) == 0);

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

	test_tag_filter();
	printf("hogan_generations_test: ok\n");
	return 0;
}
