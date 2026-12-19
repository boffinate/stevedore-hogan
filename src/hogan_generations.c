/* SPDX-License-Identifier: BSD-2-Clause */
#include "hogan_generations.h"
#include "hogan_tags.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static uint64_t hg_mix(uint64_t x)
{
	x ^= x >> 30;
	x *= UINT64_C(0xbf58476d1ce4e5b9);
	x ^= x >> 27;
	x *= UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

/* Persisted 128-bit tag digest: 64-bit FNV-1a paired with a position-weighted
 * SplitMix64 stream, encoded big-endian for lexical key ordering.
 * FORMAT-FROZEN: changing any constant invalidates persisted cf_tag_gen keys
 * and cf_fixed packed tag suffixes. */
void hg_digest_tag(const void *v, size_t len, struct hg_digest *out)
{
	const uint8_t *p = v;
	uint64_t       a = UINT64_C(0xcbf29ce484222325);
	uint64_t       b = UINT64_C(0x9e3779b97f4a7c15);
	for (size_t i = 0; i < len; i++) {
		a = (a ^ p[i]) * UINT64_C(0x100000001b3);
		b = hg_mix(b ^ ((uint64_t)p[i] + (uint64_t)i));
	}
	a = hg_mix(a ^ len);
	b = hg_mix(b ^ (len << 1));
	for (unsigned i = 0; i < 8; i++) {
		out->bytes[i] = a >> (56 - i * 8);
		out->bytes[8 + i] = b >> (56 - i * 8);
	}
}

int hg_digest_cmp(const struct hg_digest *a, const struct hg_digest *b)
{
	return memcmp(a->bytes, b->bytes, HG_DIGEST_LEN);
}

static int hg_digest_qsort(const void *a, const void *b)
{
	return hg_digest_cmp(a, b);
}

int hg_packed_encode(const struct hogan_tagset *tags, void **out, size_t *len)
{
	struct hg_digest *d;
	uint8_t		 *p;
	size_t		  bytes;
	if (tags == NULL || out == NULL || len == NULL || tags->n > UINT16_MAX)
		return EINVAL;
	bytes = 4 + tags->n * sizeof *d;
	p = malloc(bytes);
	if (p == NULL)
		return ENOMEM;
	p[0] = HG_PACKED_VERSION;
	p[1] = tags->n == 0 ? HG_PACKED_UNTAGGED : HG_PACKED_TAGGED;
	p[2] = tags->n >> 8;
	p[3] = tags->n;
	d = (struct hg_digest *)(p + 4);
	for (unsigned i = 0; i < tags->n; i++)
		hg_digest_tag(tags->tag[i].ptr, tags->tag[i].len, &d[i]);
	qsort(d, tags->n, sizeof *d, hg_digest_qsort);
	/* hogan_tags_parse() already deduplicates tag strings; a duplicate
	 * digest here means an unparsed input or a 128-bit hash collision, so
	 * fail closed rather than silently dropping a tag. */
	for (unsigned i = 1; i < tags->n; i++)
		if (hg_digest_cmp(&d[i - 1], &d[i]) == 0) {
			free(p);
			return EINVAL;
		}
	*out = p;
	*len = bytes;
	return 0;
}

/* Wire layout: [version:1][state:1][count:2 BE][strictly sorted 16B digests]. */
int hg_packed_decode(const void *v, size_t len, const struct hg_digest **out, unsigned *n)
{
	const uint8_t *p = v;
	unsigned       count;
	if (v == NULL || len < 4 || p[0] != HG_PACKED_VERSION)
		return EINVAL;
	count = ((unsigned)p[2] << 8) | p[3];
	if ((p[1] == HG_PACKED_UNTAGGED && count != 0) ||
	    (p[1] == HG_PACKED_TAGGED && count == 0) ||
	    (p[1] != HG_PACKED_UNTAGGED && p[1] != HG_PACKED_TAGGED) ||
	    count > (len - 4) / HG_DIGEST_LEN || len != 4 + count * HG_DIGEST_LEN)
		return EINVAL;
	for (unsigned i = 1; i < count; i++)
		if (memcmp(p + 4 + (i - 1) * HG_DIGEST_LEN, p + 4 + i * HG_DIGEST_LEN,
			HG_DIGEST_LEN) >= 0)
			return EINVAL;
	if (out != NULL)
		*out = (const struct hg_digest *)(p + 4);
	if (n != NULL)
		*n = count;
	return 0;
}
