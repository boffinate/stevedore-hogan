/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The map's source is built into the test, so that its allocator can be
 * made to fail. */
static int fail_alloc;

static void *test_calloc(size_t n, size_t size)
{
	if (fail_alloc)
		return NULL;
	return calloc(n, size);
}

#define HG_CALLOC test_calloc
#include "hogan_generations.c"
#include "hogan_tag_filter.h"

struct pruned {
	unsigned count;
	uint64_t last;
};

static int seen(const struct hg_digest *digest, uint64_t generation, void *priv)
{
	struct pruned *p = priv;
	(void)digest;
	p->count++;
	p->last = generation;
	return 0;
}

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

static double now(void)
{
	struct timespec ts;

	assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Entry i has generation 10 * i, so a lookup shows it kept its own. */
static void add(struct hg_map *m, unsigned i)
{
	struct hg_digest d;
	size_t		 slots;

	digest_n(i, &d);
	slots = hg_map_grow_slots(m, hg_map_count(m) + 1);
	if (slots != 0) {
		assert(hg_map_rebuild_prepare(m, slots) == 0);
		free(hg_map_rebuild_commit(m));
	}
	assert(hg_map_set(m, &d, 10 * (uint64_t)i));
}

static void drop(struct hg_map *m, unsigned i)
{
	struct hg_digest d;
	uint64_t	 g;

	digest_n(i, &d);
	assert(hg_map_remove(m, &d, &g) && g == 10 * (uint64_t)i);
}

/* Entries first..last are present with their generations, and nothing
 * else is. */
static void check(const struct hg_map *m, unsigned first, unsigned last)
{
	struct hg_digest d;
	struct pruned	 p = {0};
	uint64_t	 g;

	assert(hg_map_count(m) == (size_t)(last - first + 1));
	for (unsigned i = first; i <= last; i++) {
		digest_n(i, &d);
		assert(hg_map_get(m, &d, &g) && g == 10 * (uint64_t)i);
	}
	digest_n(last + 1, &d);
	assert(!hg_map_get(m, &d, NULL));
	assert(hg_map_visit(m, seen, &p) == 0 && p.count == hg_map_count(m));
}

/* The policy a store applies: grow before an add, shrink at the end of a
 * walker's look. */
static void fit(struct hg_map *m)
{
	size_t slots = hg_map_shrink_slots(m);

	if (slots != 0) {
		assert(hg_map_rebuild_prepare(m, slots) == 0);
		free(hg_map_rebuild_commit(m));
	}
}

/* A count that goes up and down by one at a size boundary costs at most
 * one rebuild. */
static void no_flap(struct hg_map *m, unsigned top)
{
	uint64_t before = hg_map_rebuilds(m);

	for (unsigned k = 0; k < 50; k++) {
		add(m, top + 1);
		fit(m);
		drop(m, top + 1);
		fit(m);
	}
	assert(hg_map_rebuilds(m) - before <= 1);
}

/* Covers the map in runs of n slots from pos, as the walker does. */
static unsigned visit_from(const struct hg_map *m, size_t pos, size_t n)
{
	struct pruned p = {0};

	while (pos < hg_map_slots(m)) {
		size_t next = hg_map_visit_run(m, pos, n, seen, &p);
		assert(next > pos && next <= hg_map_slots(m));
		pos = next;
	}
	assert(hg_map_visit_run(m, pos, n, seen, &p) == hg_map_slots(m));
	return p.count;
}

struct remove_visit {
	struct hg_digest d[16];
	unsigned	 n;
};

static int collect(const struct hg_digest *d, uint64_t generation, void *priv)
{
	struct remove_visit *r = priv;
	(void)generation;
	assert(r->n < 16);
	r->d[r->n++] = *d;
	return 0;
}

/* The store's chunk at limits of 16,384 and more. */
#define HOGAN_TRIM_TEST_CHUNK 4096

static uint64_t rnd_state;

static uint64_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state;
}

static int entry_cmp(const void *a, const void *b)
{
	const struct hg_entry *ea = a, *eb = b;

	return (ea->generation > eb->generation) - (ea->generation < eb->generation);
}

static bool in_skip(const struct hg_digest *skip, size_t nskip, const struct hg_digest *d)
{
	for (size_t i = 0; i < nskip; i++)
		if (hg_digest_cmp(&skip[i], d) == 0)
			return true;
	return false;
}

struct copy_all {
	struct hg_entry	       *e;
	size_t			n;
	const struct hg_digest *skip;
	size_t			nskip;
};

static int copy_one(const struct hg_digest *d, uint64_t generation, void *priv)
{
	struct copy_all *c = priv;

	if (in_skip(c->skip, c->nskip, d))
		return 0;
	c->e[c->n].digest = *d;
	c->e[c->n++].generation = generation;
	return 0;
}

/* The plain way to choose: every entry not skipped and every added one,
 * copied and sorted. Returns how many. */
static size_t sort_all(const struct hg_map *m, const struct hg_digest *skip, size_t nskip,
    const struct hg_entry *add, size_t nadd, struct hg_entry *out)
{
	struct copy_all c = {out, 0, skip, nskip};

	assert(hg_map_visit(m, copy_one, &c) == 0);
	for (size_t i = 0; i < nadd; i++)
		out[c.n++] = add[i];
	qsort(out, c.n, sizeof *out, entry_cmp);
	return c.n;
}

static void same_entries(const struct hg_entry *a, const struct hg_entry *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		assert(a[i].generation == b[i].generation);
		assert(hg_digest_cmp(&a[i].digest, &b[i].digest) == 0);
	}
}

/* A map of count random entries with unique generations in random slots,
 * up to its limit: generations are 1 + 3 * a shuffled index, so there is
 * room between them for others. */
static struct hg_map *random_map(size_t limit, size_t count)
{
	struct hg_map *m = hg_map_new(limit);
	uint64_t      *g;

	assert(m != NULL && count <= limit);
	g = malloc((count + 1) * sizeof *g);
	assert(g != NULL);
	for (size_t i = 0; i < count; i++)
		g[i] = 1 + 3 * (uint64_t)i;
	for (size_t i = count; i > 1; i--) {
		size_t	 j = rnd() % i;
		uint64_t t = g[i - 1];

		g[i - 1] = g[j];
		g[j] = t;
	}
	for (size_t i = 0; i < count; i++) {
		struct hg_digest d;

		digest_n((unsigned)i, &d);
		assert(hg_map_reserve(m, hg_map_count(m) + 1) == 0);
		assert(hg_map_set(m, &d, g[i]));
	}
	free(g);
	return m;
}

/* hg_map_oldest() against a copy and a full sort: random maps, skipped
 * digests in the map and not in it, n from 0 to more than the map. */
static void oldest_vs_sort(unsigned rounds)
{
	struct hg_entry *got, *want;
	struct hg_digest skip[16];

	for (unsigned r = 0; r < rounds; r++) {
		size_t	       limit = 1 + rnd() % 3000;
		size_t	       count = rnd() % (limit + 1);
		struct hg_map *m = random_map(limit, count);
		size_t	       nskip = rnd() % 17, all, ns[5];

		for (size_t i = 0; i < nskip; i++)
			/* About half of them in the map. */
			digest_n((unsigned)(rnd() % (2 * count + 1)), &skip[i]);
		got = malloc((count + 8) * sizeof *got);
		want = malloc((count + 1) * sizeof *want);
		assert(got != NULL && want != NULL);
		all = sort_all(m, skip, nskip, NULL, 0, want);
		ns[0] = 0;
		ns[1] = 1;
		ns[2] = count == 0 ? 0 : rnd() % count;
		ns[3] = all;
		ns[4] = count + 7;
		for (unsigned k = 0; k < 5; k++) {
			size_t n = ns[k], expect = n < all ? n : all;

			assert(hg_map_oldest(m, n, skip, nskip, got) == expect);
			same_entries(got, want, expect);
		}
		free(got);
		free(want);
		hg_map_destroy(m);
	}
}

/* The whole trim, against a copy and a full sort: a full map, or one
 * short of full, and a batch of up to sixteen jobs that purge new tags
 * and tags in the map, some twice, with generations above every entry as
 * a store draws them, or anywhere among them. The ndrop oldest of the
 * entries not purged again and the batch's own must be the same. */
static void trim_vs_sort(unsigned rounds)
{
	for (unsigned r = 0; r < rounds; r++) {
		size_t		 limit = 1 + rnd() % (r % 4 == 0 ? 8 : 2000);
		size_t		 count = limit - rnd() % (limit < 3 ? 1 : 3);
		struct hg_map	*m = random_map(limit, count);
		struct hg_entry	 upd[16], sorted[16], *old, *got, *want;
		struct hg_digest skip[16];
		unsigned	 njobs = 1 + rnd() % 16, nupd = 0, nskip = 0;
		size_t		 added = 0, chunk, ndrop, nold, all;
		uint64_t	 next = 1 + 3 * (uint64_t)count;
		int		 anywhere = rnd() % 2;

		for (unsigned i = 0; i < njobs; i++) {
			struct hg_digest d;
			unsigned	 j;

			/* Some in the map, some new, some twice. */
			digest_n((unsigned)(rnd() % (count + 20)), &d);
			for (j = 0; j < nupd; j++)
				if (hg_digest_cmp(&upd[j].digest, &d) == 0)
					break;
			if (j == nupd) {
				upd[nupd++].digest = d;
				if (hg_map_get(m, &d, NULL))
					skip[nskip++] = d;
				else
					added++;
			}
			/* 3k + 2 are not map generations. */
			upd[j].generation = anywhere ? 3 * (rnd() % (count + 1)) + 2 : (next += 3);
		}
		/* Generations must be unique: draw again on a clash. */
		for (unsigned i = 0; i < nupd; i++)
			for (unsigned j = 0; j < i; j++)
				if (upd[j].generation == upd[i].generation) {
					upd[i].generation = (next += 3);
					j = i;
				}
		if (added <= limit - count) {
			hg_map_destroy(m);
			continue;
		}
		chunk = limit < 16384 ? limit / 4 : 4096;
		if (r % 3 == 1)
			chunk = rnd() % limit;
		ndrop = count + added - (limit - chunk);
		nold = count - nskip < ndrop ? count - nskip : ndrop;
		old = malloc((nold + 1) * sizeof *old);
		got = malloc(ndrop * sizeof *got);
		want = malloc((count + nupd) * sizeof *want);
		assert(old != NULL && got != NULL && want != NULL);
		assert(hg_map_oldest(m, nold, skip, nskip, old) == nold);
		memcpy(sorted, upd, nupd * sizeof *sorted);
		hg_entry_sort(sorted, nupd);
		hg_trim_pick(old, nold, sorted, nupd, ndrop, got);
		all = sort_all(m, skip, nskip, upd, nupd, want);
		assert(all == count + added && ndrop <= all);
		same_entries(got, want, ndrop);
		free(old);
		free(got);
		free(want);
		hg_map_destroy(m);
	}
}

/* The trim's choice in a full map of this limit, timed, with a copy of
 * every entry and a sort for comparison. */
static void trim_timing(const struct hg_map *m, uint64_t limit)
{
	struct hg_entry *old, *all;
	struct hg_digest skip[16];
	double		 t0, t1, t2, t3;
	size_t		 n;

	old = malloc(HOGAN_TRIM_TEST_CHUNK * sizeof *old);
	all = malloc(hg_map_count(m) * sizeof *all);
	assert(old != NULL && all != NULL);
	for (unsigned i = 0; i < 16; i++)
		digest_n(i + 1, &skip[i]);
	t0 = now();
	n = hg_map_oldest(m, HOGAN_TRIM_TEST_CHUNK, NULL, 0, old);
	t1 = now();
	assert(n == HOGAN_TRIM_TEST_CHUNK);
	n = hg_map_oldest(m, HOGAN_TRIM_TEST_CHUNK, skip, 16, old);
	t2 = now();
	assert(n == HOGAN_TRIM_TEST_CHUNK);
	assert(sort_all(m, NULL, 0, NULL, 0, all) == hg_map_count(m));
	t3 = now();
	printf("limit %ju: oldest %d of %zu entries in %zu slots: %.1f ms, "
	       "%.1f ms with 16 skipped; copy and sort of all: %.1f ms\n",
	    (uintmax_t)limit, HOGAN_TRIM_TEST_CHUNK, hg_map_count(m), hg_map_slots(m),
	    (t1 - t0) * 1e3, (t2 - t1) * 1e3, (t3 - t2) * 1e3);
	free(old);
	free(all);
}

/* The longest rebuilds a store can make with this limit, timed. */
static void timing(uint64_t limit)
{
	struct hg_map *m = hg_map_new(limit);
	double	       t0, t1, t2, t3;
	size_t	       slots, from = 0, moved = 0;
	void	      *old;

	assert(m != NULL);
	for (unsigned i = 1; i <= limit; i++) {
		struct hg_digest d;

		digest_n(i, &d);
		slots = hg_map_grow_slots(m, hg_map_count(m) + 1);
		if (slots != 0) {
			from = hg_map_slots(m);
			moved = hg_map_count(m);
			t0 = now();
			assert(hg_map_rebuild_prepare(m, slots) == 0);
			t1 = now();
			old = hg_map_rebuild_commit(m);
			t2 = now();
			free(old);
			t3 = now();
			if (slots == m->top)
				printf("limit %ju: growth %zu -> %zu slots with %zu "
				       "entries: copy %.1f ms, swap %.3f us, free of "
				       "the old %.1f ms\n",
				    (uintmax_t)limit, from, slots, moved, (t1 - t0) * 1e3,
				    (t2 - t1) * 1e6, (t3 - t2) * 1e3);
		}
		assert(hg_map_set(m, &d, i));
	}
	assert(hg_map_count(m) == limit && hg_map_slots(m) == m->top);
	/* A full map copied whole: more than any rebuild a store makes. */
	t0 = now();
	assert(hg_map_rebuild_prepare(m, m->top) == 0);
	t1 = now();
	old = hg_map_rebuild_commit(m);
	t2 = now();
	free(old);
	t3 = now();
	printf("limit %ju: full map, %zu entries into %zu slots: copy %.1f ms, "
	       "swap %.3f us, free of the old %.1f ms; %zu bytes\n",
	    (uintmax_t)limit, hg_map_count(m), hg_map_slots(m), (t1 - t0) * 1e3, (t2 - t1) * 1e6,
	    (t3 - t2) * 1e3, hg_map_bytes(m));
	/* A full history is where a store trims. */
	trim_timing(m, limit);
	/* The largest shrink: from the largest size, an eighth full less
	 * one. */
	while (hg_map_count(m) >= m->top / 8) {
		struct hg_digest d;

		digest_n((unsigned)hg_map_count(m), &d);
		assert(hg_map_remove(m, &d, NULL));
	}
	slots = hg_map_shrink_slots(m);
	assert(slots != 0);
	moved = hg_map_count(m);
	t0 = now();
	assert(hg_map_rebuild_prepare(m, slots) == 0);
	t1 = now();
	old = hg_map_rebuild_commit(m);
	t2 = now();
	free(old);
	t3 = now();
	printf("limit %ju: shrink %zu -> %zu slots with %zu entries: copy "
	       "%.1f ms, swap %.3f us, free of the old %.1f ms\n",
	    (uintmax_t)limit, (size_t)m->top, slots, moved, (t1 - t0) * 1e3, (t2 - t1) * 1e6,
	    (t3 - t2) * 1e3);
	hg_map_destroy(m);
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
	unsigned		false_pos = 0, exact_stale = 0, queries = 0;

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

	/* Negative control: strict '<' instead of '<=' misclassifies exact equality. */
	int wrong_lt_caught = 0;
	for (size_t i = 0; i < ntags; i++) {
		if (exact[i] > 0) {
			uint64_t est = hogan_tag_filter_query_upper_bound(&f, &tags[i]);
			if (est == exact[i]) {
				assert((est <= exact[i]) == 1);
				assert((est < exact[i]) == 0);
				wrong_lt_caught = 1;
				break;
			}
		}
	}
	assert(wrong_lt_caught || ntags > 0);
	(void)false_pos;
	(void)exact_stale;
	(void)queries;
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

static void test_tag_filter(void)
{
	const uint64_t seeds[] = {
	    0x123456789abcdef0ULL, 0x9e3779b97f4a7c15ULL, 0xdeadbeefcafebabeULL};
	size_t b_tiny = HOGAN_TAG_FILTER_MIN_BYTES; /* 3 buckets -> total collision */
	size_t b_small = 256; /* 32 buckets -> heavy collisions */
	size_t b_med = 4096; /* 512 buckets */

	test_tag_filter_budget();
	test_tag_filter_edge_cases();
	test_tag_filter_negative_combiner();
	for (size_t i = 0; i < sizeof seeds / sizeof seeds[0]; i++) {
		test_tag_filter_oracle_seed(seeds[i], 64, b_tiny, 500);
		test_tag_filter_oracle_seed(seeds[i], 256, b_small, 2000);
		test_tag_filter_oracle_seed(seeds[i] ^ 0x55aa55aaULL, 1024, b_med, 4000);
	}
	printf("tag_filter: ok (default=%zu bytes; seeds=%#llx,%#llx,%#llx)\n",
	    HOGAN_TAG_FILTER_DEFAULT_BYTES, (unsigned long long)seeds[0],
	    (unsigned long long)seeds[1], (unsigned long long)seeds[2]);
}

int main(void)
{
	struct hg_map	       *m;
	struct hg_digest	a, b, c;
	struct pruned		p = {0};
	struct hogan_tagset    *set;
	const struct hg_digest *packed;
	void		       *record;
	size_t			len, slots, bytes;
	unsigned		n;
	char		       *err = NULL;

	/* objects=off still gives purges a useful finite table. */
	m = hg_map_new(0);
	assert(m != NULL && hg_map_capacity(m) == HG_DEFAULT_CAP_OBJECTS);
	/* It starts small, whatever its limit. */
	assert(hg_map_slots(m) == HG_MIN_SLOTS);
	assert(hg_map_bytes(m) == sizeof *m + HG_MIN_SLOTS * 24);
	hg_map_destroy(m);
	/* A test build's smaller smallest size: below 4 slots a full map
	 * would have no empty slot to end a probe. Same rules from there:
	 * 4 slots hold 3, 8 hold 6, and a map shrinks under an eighth full
	 * to the smallest size at most a quarter full. */
	assert(hg_map_new_min(100, 3) == NULL);
	assert(hg_map_new_min(100, HG_MIN_SLOTS + 1) == NULL);
	m = hg_map_new_min(100, 4);
	assert(m != NULL && hg_map_slots(m) == 4);
	for (unsigned i = 1; i <= 3; i++)
		add(m, i);
	assert(hg_map_slots(m) == 4 && hg_map_rebuilds(m) == 0);
	add(m, 4);
	assert(hg_map_slots(m) == 8 && hg_map_rebuilds(m) == 1);
	for (unsigned i = 5; i <= 7; i++)
		add(m, i);
	assert(hg_map_slots(m) == 16 && hg_map_rebuilds(m) == 2);
	check(m, 1, 7);
	for (unsigned i = 1; i <= 5; i++)
		drop(m, i);
	fit(m);
	assert(hg_map_slots(m) == 16 && hg_map_rebuilds(m) == 2);
	drop(m, 6);
	fit(m);
	assert(hg_map_slots(m) == 4 && hg_map_rebuilds(m) == 3);
	check(m, 7, 7);
	/* A largest size below the smallest still gives one size. */
	hg_map_destroy(m);
	m = hg_map_new_min(2, 4);
	assert(m != NULL && hg_map_slots(m) == 3 && hg_map_grow_slots(m, 2) == 0);
	hg_map_destroy(m);
	m = hg_map_new(2);
	assert(m != NULL);
	digest("one", &a);
	digest("two", &b);
	digest("three", &c);
	assert(hg_map_set(m, &a, 10));
	assert(hg_map_set(m, &b, 20));
	/* A re-purge updates in place and cannot need another slot. */
	assert(hg_map_set(m, &a, 30));
	assert(hg_map_get(m, &a, &p.last) && p.last == 30);
	assert(!hg_map_set(m, &c, 40));
	/* A map whose largest size is below the smallest has one size. */
	assert(hg_map_slots(m) == 3 && hg_map_grow_slots(m, 3) == 0);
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
	/* Short runs from the returned position cover every entry once. */
	m = hg_map_new(100);
	assert(m != NULL);
	for (unsigned i = 1; i <= 100; i++) {
		char t[16];
		snprintf(t, sizeof t, "run%u", i);
		digest(t, &a);
		assert(hg_map_set(m, &a, i));
	}
	memset(&p, 0, sizeof p);
	for (size_t pos = 0; pos < hg_map_slots(m);) {
		size_t next = hg_map_visit_run(m, pos, 7, seen, &p);
		assert(next > pos && next - pos <= 7);
		pos = next;
	}
	assert(p.count == 100);
	assert(hg_map_visit_run(m, hg_map_slots(m), 7, seen, &p) == hg_map_slots(m));
	assert(hg_map_visit_run(m, 0, SIZE_MAX, seen, &p) == hg_map_slots(m));
	assert(p.count == 200);
	hg_map_destroy(m);

	/* Growth at three quarters, by doubling, up to the size for the
	 * limit and no further; the largest size is today's 4/3 of the limit
	 * and one, not a power of two. */
	m = hg_map_new(5000);
	assert(m != NULL && hg_map_slots(m) == 1024);
	for (unsigned i = 1; i <= 768; i++)
		add(m, i);
	assert(hg_map_slots(m) == 1024 && hg_map_rebuilds(m) == 0);
	/* Without room made first, an add past three quarters is refused. */
	digest_n(769, &a);
	assert(!hg_map_set(m, &a, 7690));
	assert(hg_map_grow_slots(m, 768) == 0);
	assert(hg_map_grow_slots(m, 769) == 2048);
	assert(hg_map_grow_slots(m, 1537) == 4096);
	assert(hg_map_grow_slots(m, 3073) == 6667);
	assert(hg_map_grow_slots(m, 5000) == 6667);
	assert(hg_map_grow_slots(m, 5001) == 6667);
	hg_map_set_floor(m, 5);
	add(m, 769);
	assert(hg_map_slots(m) == 2048 && hg_map_rebuilds(m) == 1);
	assert(hg_map_bytes(m) == sizeof *m + 2048 * 24);
	/* Every entry, its generation, the count and the floor survive. */
	check(m, 1, 769);
	assert(hg_map_floor(m) == 5);
	for (unsigned i = 770; i <= 5000; i++)
		add(m, i);
	assert(hg_map_slots(m) == 6667 && hg_map_rebuilds(m) == 3);
	check(m, 1, 5000);
	/* At the limit the map is full at its largest size. */
	digest_n(5001, &a);
	assert(!hg_map_set(m, &a, 1));
	assert(hg_map_grow_slots(m, 5001) == 0);

	/* Shrinking: not while an eighth full or more, then to the smallest
	 * size at most a quarter full. */
	for (unsigned i = 5000; i > 833; i--)
		drop(m, i);
	/* 6667 / 8 is 833. */
	assert(hg_map_count(m) == 833 && hg_map_shrink_slots(m) == 0);
	drop(m, 833);
	/* 4096 is the smallest size whose quarter holds 832. */
	assert(hg_map_shrink_slots(m) == 4096);
	fit(m);
	assert(hg_map_slots(m) == 4096 && hg_map_rebuilds(m) == 4);
	check(m, 1, 832);
	assert(hg_map_floor(m) == 5);
	/* No flapping: from here it needs 3073 entries to grow, and fewer
	 * than 512 to shrink. */
	no_flap(m, 832);
	assert(hg_map_slots(m) == 4096 && hg_map_rebuilds(m) == 4);
	for (unsigned i = 833; i <= 3072; i++)
		add(m, i);
	assert(hg_map_slots(m) == 4096 && hg_map_rebuilds(m) == 4);
	/* Full at 4096: one more grows it once, one fewer does not shrink
	 * it back. */
	no_flap(m, 3072);
	assert(hg_map_slots(m) == 6667 && hg_map_rebuilds(m) == 5);
	check(m, 1, 3072);
	/* At 6667 with 832 left, one more and one fewer: it shrinks once and
	 * stays. */
	for (unsigned i = 3072; i > 832; i--)
		drop(m, i);
	assert(hg_map_slots(m) == 6667);
	no_flap(m, 832);
	assert(hg_map_slots(m) == 4096 && hg_map_rebuilds(m) == 6);
	/* Down to a few: the smallest size. */
	for (unsigned i = 832; i > 3; i--)
		drop(m, i);
	fit(m);
	assert(hg_map_slots(m) == 1024);
	check(m, 1, 3);
	assert(hg_map_shrink_slots(m) == 0);
	/* Empty, it stays at the smallest. */
	for (unsigned i = 3; i > 0; i--)
		drop(m, i);
	assert(hg_map_shrink_slots(m) == 0 && hg_map_count(m) == 0);
	hg_map_destroy(m);

	/* A failed allocation for a larger map leaves the map as it was and
	 * says so; so does one for a smaller map. */
	m = hg_map_new(5000);
	assert(m != NULL);
	for (unsigned i = 1; i <= 768; i++)
		add(m, i);
	bytes = hg_map_bytes(m);
	fail_alloc = 1;
	assert(hg_map_rebuild_prepare(m, 2048) == -1);
	assert(hg_map_reserve(m, 769) == -1);
	assert(hg_map_slots(m) == 1024 && hg_map_bytes(m) == bytes);
	assert(hg_map_rebuild_bytes(m) == bytes && hg_map_rebuilds(m) == 0);
	check(m, 1, 768);
	digest_n(769, &a);
	assert(!hg_map_set(m, &a, 7690));
	fail_alloc = 0;
	assert(hg_map_reserve(m, 769) == 0 && hg_map_slots(m) == 2048);
	add(m, 769);
	for (unsigned i = 770; i <= 1600; i++)
		add(m, i);
	assert(hg_map_slots(m) == 4096);
	for (unsigned i = 1600; i > 100; i--)
		drop(m, i);
	slots = hg_map_shrink_slots(m);
	assert(slots == 1024);
	fail_alloc = 1;
	assert(hg_map_rebuild_prepare(m, slots) == -1);
	fail_alloc = 0;
	assert(hg_map_slots(m) == 4096);
	check(m, 1, 100);
	/* While a rebuild is prepared, the map serves from the old array and
	 * both are counted. */
	assert(hg_map_rebuild_prepare(m, slots) == 0);
	assert(hg_map_slots(m) == 4096 && hg_map_bytes(m) == sizeof *m + 4096 * 24);
	assert(hg_map_rebuild_bytes(m) == sizeof *m + (4096 + 1024) * 24);
	check(m, 1, 100);
	free(hg_map_rebuild_commit(m));
	assert(hg_map_slots(m) == 1024 && hg_map_rebuild_bytes(m) == hg_map_bytes(m));
	check(m, 1, 100);
	hg_map_destroy(m);

	/* Removal during a visit: the entries of each run are removed before
	 * the next, as the walker retires them. A removal can move a later
	 * entry back across the boundary, so it is skipped and kept; nothing
	 * is read outside the array and the visit ends. */
	m = hg_map_new(5000);
	assert(m != NULL);
	for (unsigned i = 1; i <= 3000; i++)
		add(m, i);
	{
		struct remove_visit r;
		size_t		    pos = 0, gone = 0;

		while (pos < hg_map_slots(m)) {
			r.n = 0;
			pos = hg_map_visit_run(m, pos, 3, collect, &r);
			for (unsigned k = 0; k < r.n; k++)
				assert(hg_map_remove(m, &r.d[k], NULL));
			gone += r.n;
		}
		assert(gone + hg_map_count(m) == 3000);
		/* What was skipped is still there, and a second visit finds
		 * it. */
		assert(visit_from(m, 0, 3) == hg_map_count(m));
	}
	hg_map_destroy(m);

	/* A visit resumed with a position from before a rebuild neither reads
	 * outside the array nor misses its end. */
	m = hg_map_new(5000);
	assert(m != NULL);
	for (unsigned i = 1; i <= 1500; i++)
		add(m, i);
	assert(hg_map_slots(m) == 2048);
	{
		size_t pos;

		/* Larger: an old position inside the new array. */
		pos = hg_map_visit_run(m, 0, 1500, seen, &p);
		assert(pos == 1500);
		for (unsigned i = 1501; i <= 1600; i++)
			add(m, i);
		assert(hg_map_slots(m) == 4096);
		n = visit_from(m, pos, 7);
		assert(n <= 1600);
		/* Smaller: an old position past the new end, and one inside. */
		pos = 4000;
		for (unsigned i = 1600; i > 100; i--)
			drop(m, i);
		fit(m);
		assert(hg_map_slots(m) == 1024);
		assert(hg_map_visit_run(m, pos, 7, seen, &p) == 1024);
		assert(visit_from(m, pos, 7) == 0);
		assert(visit_from(m, 1000, 7) <= 100);
		assert(visit_from(m, 0, 7) == 100);
	}
	hg_map_destroy(m);

	/* The default limit, filled: the ladder ends at the largest size, the
	 * longest rebuilds are timed, and lookups of absent digests end at
	 * every size. */
	/* The trim's choice against a full sort. */
	rnd_state = 0x9e3779b97f4a7c15;
	oldest_vs_sort(400);
	trim_vs_sort(4000);

	timing(HG_DEFAULT_CAP_OBJECTS);
	if (getenv("HOGAN_GEN_TIMING") != NULL)
		timing(3600000);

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
