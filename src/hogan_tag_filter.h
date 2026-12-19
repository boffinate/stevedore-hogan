/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_TAG_FILTER_H_INCLUDED
#define HOGAN_TAG_FILTER_H_INCLUDED

#include <stddef.h>
#include <stdint.h>

#include "hogan_generations.h"

/* 3-partition 64-bit generation upper-bound filter.
 *
 * Each partition holds per-bucket maximum purge generations. Recording a
 * purge raises the bucket selected in all three partitions to at least the
 * purge generation; querying a tag digest returns the minimum across its
 * three buckets, which is always >= the latest recorded purge generation for
 * that digest (never a false negative, only bounded false positives from
 * collisions).
 *
 * Concurrency contract: hogan_tag_filter_observe_purge() is single-writer
 * (serialized by startup load or sc->tags.view_mtx on the purge thread);
 * hogan_tag_filter_query_upper_bound() is lock-free and safe concurrently
 * with observe_purge(). An overlapping query can still see the pre-update
 * bound until all three partition stores complete, so linearizability relies
 * on the caller's view_mtx / in_flight / commit_ring recheck. */
#define HOGAN_TAG_FILTER_PARTS	       3U
#define HOGAN_TAG_FILTER_DEFAULT_BYTES ((size_t)32U << 20)
#define HOGAN_TAG_FILTER_MIN_BYTES     (HOGAN_TAG_FILTER_PARTS * sizeof(uint64_t))

struct hogan_tag_filter {
	uint64_t *buckets;
	size_t	  total_buckets;
	size_t	  part_offset[HOGAN_TAG_FILTER_PARTS];
	size_t	  part_len[HOGAN_TAG_FILTER_PARTS];
	int	  owned;
};

int hogan_tag_filter_init(
    struct hogan_tag_filter *f, size_t total_bytes, uint64_t *storage, size_t storage_buckets);
size_t hogan_tag_filter_bytes(const struct hogan_tag_filter *f);
void   hogan_tag_filter_observe_purge(
      struct hogan_tag_filter *f, const struct hg_digest *d, uint64_t generation);
uint64_t hogan_tag_filter_query_upper_bound(
    const struct hogan_tag_filter *f, const struct hg_digest *d);
void hogan_tag_filter_destroy(struct hogan_tag_filter *f);

#endif
