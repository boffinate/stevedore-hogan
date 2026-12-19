/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_GENERATIONS_H_INCLUDED
#define HOGAN_GENERATIONS_H_INCLUDED

#include <stddef.h>
#include <stdint.h>

struct hogan_tagset;

/* The byte order is lexical: it is the order used in packed fixed records
 * and tag_gen keys.  It is deliberately independent of host byte order. */
#define HG_DIGEST_LEN 16
struct hg_digest {
	uint8_t bytes[HG_DIGEST_LEN];
};

struct hg_entry {
	struct hg_digest digest;
	uint64_t	 generation;
};

/* Stable 128-bit digest for a parsed tag. Persisted verbatim in cf_tag_gen
 * keys and cf_fixed packed suffixes, so the algorithm is format-frozen.
 * The two independent streams make accidental collisions impractical. */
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
