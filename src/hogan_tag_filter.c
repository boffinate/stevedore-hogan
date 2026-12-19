/* SPDX-License-Identifier: BSD-2-Clause */
#include "hogan_tag_filter.h"

#include <stdlib.h>
#include <string.h>

static inline uint64_t tag_filter_le64(const uint8_t p[8])
{
	return ((uint64_t)p[0]) | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
	    ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	    ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static inline uint64_t tag_filter_mix64(uint64_t x)
{
	x ^= x >> 30;
	x *= UINT64_C(0xbf58476d1ce4e5b9);
	x ^= x >> 27;
	x *= UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

static size_t tag_filter_bucket(
    const struct hogan_tag_filter *f, const struct hg_digest *d, unsigned part)
{
	uint64_t lo = tag_filter_le64(d->bytes);
	uint64_t hi = tag_filter_le64(d->bytes + 8);
	uint64_t h;

	/* Independent 64-bit hash streams for each disjoint partition. */
	switch (part) {
	case 0:
		h = tag_filter_mix64(lo ^ UINT64_C(0x9e3779b97f4a7c15)) ^
		    tag_filter_mix64(hi + UINT64_C(0x517cc1b727220a95));
		break;
	case 1:
		h = tag_filter_mix64(hi ^ UINT64_C(0x94d049bb133111eb)) ^
		    tag_filter_mix64(
			(lo + UINT64_C(0xbf58476d1ce4e5b9)) * UINT64_C(0x9e3779b97f4a7c15));
		break;
	default:
		h = tag_filter_mix64((lo ^ hi) + UINT64_C(0xc2b2ae3d27d4eb4f)) ^
		    tag_filter_mix64(lo * UINT64_C(0x165667b19e3779f9) + hi);
		break;
	}
	return f->part_offset[part] + (size_t)(h % f->part_len[part]);
}

int hogan_tag_filter_init(
    struct hogan_tag_filter *f, size_t total_bytes, uint64_t *storage, size_t storage_buckets)
{
	size_t total_buckets, q, r, off = 0;

	if (f == NULL)
		return -1;
	memset(f, 0, sizeof *f);
	total_buckets = total_bytes / sizeof(uint64_t);
	if (total_buckets < HOGAN_TAG_FILTER_PARTS)
		return -1;
	if (storage != NULL) {
		if (storage_buckets < total_buckets)
			return -1;
		memset(storage, 0, total_buckets * sizeof(*storage));
		f->buckets = storage;
		f->owned = 0;
	} else {
		f->buckets = calloc(total_buckets, sizeof(*f->buckets));
		if (f->buckets == NULL)
			return -1;
		f->owned = 1;
	}
	f->total_buckets = total_buckets;
	q = total_buckets / HOGAN_TAG_FILTER_PARTS;
	r = total_buckets % HOGAN_TAG_FILTER_PARTS;
	for (unsigned p = 0; p < HOGAN_TAG_FILTER_PARTS; p++) {
		size_t len = q + (p < r ? 1U : 0U);
		f->part_offset[p] = off;
		f->part_len[p] = len;
		off += len;
	}
	return 0;
}

size_t hogan_tag_filter_bytes(const struct hogan_tag_filter *f)
{
	return f->total_buckets * sizeof(uint64_t);
}

/* Monotonic single-writer update across all three partitions. Because readers
 * inspect partitions sequentially without a lock, an overlapping query can
 * still observe the pre-purge minimum until all three stores complete; the
 * caller's view_mtx recheck supplies linearizability. */
void hogan_tag_filter_observe_purge(
    struct hogan_tag_filter *f, const struct hg_digest *d, uint64_t generation)
{
	for (unsigned p = 0; p < HOGAN_TAG_FILTER_PARTS; p++) {
		size_t	 idx = tag_filter_bucket(f, d, p);
		uint64_t cur = __atomic_load_n(&f->buckets[idx], __ATOMIC_RELAXED);

		if (generation > cur)
			__atomic_store_n(&f->buckets[idx], generation, __ATOMIC_RELEASE);
	}
}

uint64_t hogan_tag_filter_query_upper_bound(
    const struct hogan_tag_filter *f, const struct hg_digest *d)
{
	uint64_t est = UINT64_MAX;

	for (unsigned p = 0; p < HOGAN_TAG_FILTER_PARTS; p++) {
		uint64_t v =
		    __atomic_load_n(&f->buckets[tag_filter_bucket(f, d, p)], __ATOMIC_ACQUIRE);
		if (v < est)
			est = v;
	}
	return est;
}

void hogan_tag_filter_destroy(struct hogan_tag_filter *f)
{
	if (f == NULL)
		return;
	if (f->owned)
		free(f->buckets);
	memset(f, 0, sizeof *f);
}
