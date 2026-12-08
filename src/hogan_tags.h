/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The tag index has no Vinyl dependencies so its ordering and recovery
 * properties can be exercised without a cache process.
 */
#ifndef HOGAN_TAGS_H_INCLUDED
#define HOGAN_TAGS_H_INCLUDED

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct rocksdb_t;
struct rocksdb_column_family_handle_t;
struct rocksdb_readoptions_t;
struct rocksdb_snapshot_t;
struct rocksdb_writebatch_t;

struct hogan_tag {
	const void	*ptr;
	size_t		len;
};

struct hogan_tagset {
	unsigned		n;
	size_t			bytes;
	size_t			allocated_bytes;
	struct hogan_tag	tag[];
};

struct hogan_tags;

/* Tags are RFC token bytes separated by commas. They remain case-sensitive;
 * applications that need case folding must do it before setting the header. */
struct hogan_tagset *hogan_tags_parse(const void *, size_t, unsigned, size_t,
    char **);
void hogan_tagset_free(struct hogan_tagset *);

struct hogan_tags *hogan_tags_new(struct rocksdb_t *,
    struct rocksdb_column_family_handle_t *,
    struct rocksdb_column_family_handle_t *);
void hogan_tags_destroy(struct hogan_tags *);

/* Add or remove both directions in the caller's primary-object batch. */
int hogan_tags_put(struct hogan_tags *, struct rocksdb_writebatch_t *,
    uint64_t, const struct hogan_tagset *);
int hogan_tags_delete(struct hogan_tags *, struct rocksdb_writebatch_t *,
    uint64_t, const struct hogan_tagset *);

typedef int hogan_tag_visit_f(uint64_t, void *);

/*
 * Enumerate at most limit entries for tag from an immutable snapshot.  resume
 * is exclusive and receives the last ID visited, making each caller-owned
 * batch bounded.  A return of 1 means more matching entries remain.
 */
int hogan_tags_scan(struct hogan_tags *, const struct rocksdb_readoptions_t *,
    const struct rocksdb_snapshot_t *, const void *, size_t, uint64_t *resume,
    size_t, hogan_tag_visit_f *, void *, char **);

/* A missing primary record is stale. Errors are reported, never treated as
 * absence, so a collector cannot erase a live membership during an I/O fault. */
typedef int hogan_tag_live_f(uint64_t, void *); /* 1 live, 0 absent, -1 error */

struct hogan_tag_cursor {
	void	*key;
	size_t	len;
};
void hogan_tag_cursor_fini(struct hogan_tag_cursor *);
int hogan_tags_collect(struct hogan_tags *, const struct rocksdb_readoptions_t *,
    const struct rocksdb_snapshot_t *, struct rocksdb_writebatch_t *,
    size_t, struct hogan_tag_cursor *, hogan_tag_live_f *, void *, char **);

/* Remove both directions of one id's memberships, found through its reverse
 * entries in snap, adding at most limit memberships to the batch. The caller
 * must already know the id is dead. Returns 1 when more remain for a later
 * batch and snapshot, 0 when none do, -1 on error. */
int hogan_tags_collect_id(struct hogan_tags *, const struct rocksdb_snapshot_t *,
    struct rocksdb_writebatch_t *, uint64_t, size_t, size_t *, char **);

#endif
