/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_GENERATIONS_H_INCLUDED
#define HOGAN_GENERATIONS_H_INCLUDED

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hogan_tagset;

/* The byte order is lexical: it is the order used in packed fixed records
 * and tag_gen keys.  It is deliberately independent of host byte order. */
#define HG_DIGEST_LEN 16
struct hg_digest {
	uint8_t bytes[HG_DIGEST_LEN];
};

struct hg_map;

/* cap_objects is normally objects=. A zero cap still needs history: it gets
 * this bounded default rather than making every purge raise the floor. */
#define HG_DEFAULT_CAP_OBJECTS (1U << 20)

struct hg_map *hg_map_new(uint64_t cap_objects);
void hg_map_destroy(struct hg_map *);
/* The logical history limit is exact, even when the probe array is rounded
 * up to a power of two. */
size_t hg_map_capacity(const struct hg_map *);
size_t hg_map_count(const struct hg_map *);
size_t hg_map_bytes(const struct hg_map *);
uint64_t hg_map_floor(const struct hg_map *);
void hg_map_set_floor(struct hg_map *, uint64_t);
bool hg_map_get(const struct hg_map *, const struct hg_digest *, uint64_t *);
/* Generation zero marks an empty slot and is rejected. Returns false when it
 * is zero or the logical history limit is full. Re-purging an existing digest
 * replaces its generation even while full. */
bool hg_map_set(struct hg_map *, const struct hg_digest *, uint64_t);
bool hg_map_remove(struct hg_map *, const struct hg_digest *, uint64_t *);

typedef int hg_map_visit_f(const struct hg_digest *, uint64_t, void *);
/* Removes oldest generations until count <= keep, raises floor to the
 * highest removed generation, and calls visit before each removal. Use this
 * only while publishing a state already made durable. Writers that must
 * compose their RocksDB batch first can visit and remove candidates later. */
int hg_map_prune(struct hg_map *, size_t keep, hg_map_visit_f *, void *);
int hg_map_visit(const struct hg_map *, hg_map_visit_f *, void *);

/* Stable 128-bit digest for a parsed tag. The two independent streams make
 * accidental collisions impractical for the bounded cache namespace. */
void hg_digest_tag(const void *, size_t, struct hg_digest *);
int hg_digest_cmp(const struct hg_digest *, const struct hg_digest *);

/* Packed fixed-record suffix. It always starts with a version and state:
 * an absent suffix is invalid, while HG_PACKED_UNTAGGED is a known empty
 * list. Tagged payloads are strictly sorted and have no duplicate digest. */
#define HG_PACKED_VERSION 1
#define HG_PACKED_UNTAGGED 0
#define HG_PACKED_TAGGED 1

int hg_packed_encode(const struct hogan_tagset *, void **, size_t *);
int hg_packed_decode(const void *, size_t, const struct hg_digest **,
    unsigned *);

#endif
