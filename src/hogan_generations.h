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

/* A map starts at its smallest size and is rebuilt larger or smaller as
 * its count changes, up to the size for cap_objects entries. */
struct hg_map *hg_map_new(uint64_t cap_objects);
/* The same with a smaller smallest size, 4 to 1,024 slots, so that tests
 * see the map rebuilt after a handful of purges; NULL outside that range.
 * The growth and shrink rules are those of every map. */
struct hg_map *hg_map_new_min(uint64_t cap_objects, size_t min_slots);
void	       hg_map_destroy(struct hg_map *);
/* The logical history limit, exact whatever the size of the probe array. */
size_t hg_map_capacity(const struct hg_map *);
size_t hg_map_count(const struct hg_map *);
/* Allocated now; with a rebuild prepared, hg_map_rebuild_bytes() counts
 * both arrays. */
size_t	 hg_map_bytes(const struct hg_map *);
size_t	 hg_map_rebuild_bytes(const struct hg_map *);
uint64_t hg_map_floor(const struct hg_map *);
void	 hg_map_set_floor(struct hg_map *, uint64_t);
bool	 hg_map_get(const struct hg_map *, const struct hg_digest *, uint64_t *);
/* Generation zero marks an empty slot and is rejected. Returns false when it
 * is zero or the map has no room at its present size, which is at the
 * logical history limit once the map is at its largest: a caller that adds
 * entries makes room first with hg_map_grow_slots(). Re-purging an existing
 * digest replaces its generation even while full. */
bool hg_map_set(struct hg_map *, const struct hg_digest *, uint64_t);

/* Resizing. A map is full at three quarters of its slots; a map more than
 * seven eighths empty can be rebuilt to the smallest size at most a quarter
 * full, so that it has to triple its entries to grow again and halve them
 * to shrink again.
 *
 * hg_map_grow_slots() is the size needed to hold n entries (at most the
 * limit), or 0 if the present size will do; hg_map_shrink_slots() the size
 * to shrink to, or 0 if the map should keep its size. A rebuild is in two
 * steps: hg_map_rebuild_prepare() allocates and fills the new array without
 * changing the map's view, and returns -1, the map unchanged, if the
 * allocation fails; hg_map_rebuild_commit() puts it in use and returns the
 * old array for the caller to free(). So a caller that serialises every
 * change can prepare while readers still look, and needs to exclude them
 * only for the commit. Every rebuild changes positions: see
 * hg_map_rebuilds(). hg_map_reserve() does both steps and the free. */
size_t hg_map_grow_slots(const struct hg_map *, size_t n);
size_t hg_map_shrink_slots(const struct hg_map *);
int    hg_map_rebuild_prepare(struct hg_map *, size_t slots);
void  *hg_map_rebuild_commit(struct hg_map *);
int    hg_map_reserve(struct hg_map *, size_t n);
/* Rebuilds so far; a position from hg_map_visit_run() means nothing after
 * this changes. */
uint64_t hg_map_rebuilds(const struct hg_map *);
bool	 hg_map_remove(struct hg_map *, const struct hg_digest *, uint64_t *);

/* A history entry, copied out of the map. */
struct hg_entry {
	struct hg_digest digest;
	uint64_t	 generation;
};

/* The trim's choice, made in two steps so that the first, which looks at
 * the whole map, can run while the history's order lock is free.
 *
 * hg_map_oldest() puts the n entries of lowest generation, oldest first,
 * in out, leaving out the nskip digests in skip, and returns how many it
 * found: fewer than n only when the map holds fewer. It makes one pass
 * over the map, keeping the n oldest so far in a heap, and copies no more
 * of the map than that. Generations are unique, so the choice is exact.
 *
 * hg_trim_pick() puts in out, oldest first, the ndrop entries of lowest
 * generation among old and add, both oldest first. When old is the
 * min(ndrop, all) oldest entries of a set, these are the ndrop oldest of
 * that set and add together, so the first step need not know add's
 * generations. ndrop is at most nold + nadd. */
size_t hg_map_oldest(const struct hg_map *, size_t n, const struct hg_digest *skip, size_t nskip,
    struct hg_entry *out);
void hg_trim_pick(const struct hg_entry *old, size_t nold, const struct hg_entry *add, size_t nadd,
    size_t ndrop, struct hg_entry *out);
/* Sorts entries oldest first. */
void hg_entry_sort(struct hg_entry *, size_t);

typedef int hg_map_visit_f(const struct hg_digest *, uint64_t, void *);
/* Removes oldest generations until count <= keep, raises floor to the
 * highest removed generation, and calls visit before each removal. Use this
 * only while publishing a state already made durable. Writers that must
 * compose their RocksDB batch first can visit and remove candidates later. */
int hg_map_prune(struct hg_map *, size_t keep, hg_map_visit_f *, void *);
int hg_map_visit(const struct hg_map *, hg_map_visit_f *, void *);
/* Probe slots, the positions hg_map_visit_run() counts in. */
size_t hg_map_slots(const struct hg_map *);
/* Visits the entries in up to n slots from position from, and returns the
 * position after the last slot looked at: hg_map_slots() once the end is
 * reached, earlier if visit returned non-zero. Lets a caller cover the map
 * in short holds of its lock. An entry that a removal moves across the
 * boundary between two runs can be visited twice or not at all; after a
 * rebuild, any entry can. A position past the end, as one from before a
 * rebuild to a smaller size can be, returns hg_map_slots() at once. */
size_t hg_map_visit_run(const struct hg_map *, size_t from, size_t n, hg_map_visit_f *, void *);

/* Stable 128-bit digest for a parsed tag. The two independent streams make
 * accidental collisions impractical for the bounded cache namespace. */
void hg_digest_tag(const void *, size_t, struct hg_digest *);
int  hg_digest_cmp(const struct hg_digest *, const struct hg_digest *);

/* Packed fixed-record suffix. It always starts with a version and state:
 * an absent suffix is invalid, while HG_PACKED_UNTAGGED is a known empty
 * list. Tagged payloads are strictly sorted and have no duplicate digest. */
#define HG_PACKED_VERSION  1
#define HG_PACKED_UNTAGGED 0
#define HG_PACKED_TAGGED   1

int hg_packed_encode(const struct hogan_tagset *, void **, size_t *);
int hg_packed_decode(const void *, size_t, const struct hg_digest **, unsigned *);

#endif
