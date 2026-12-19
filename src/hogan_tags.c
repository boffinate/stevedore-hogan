/* SPDX-License-Identifier: BSD-2-Clause */
#include "hogan_tags.h"

#include <stdlib.h>
#include <string.h>

/* RFC 9110 tchar. c != 0 is required because strchr() matches the NUL terminator. */
static bool ht_token(unsigned char c)
{
	return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
	    (c != 0 && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

struct hogan_tagset *hogan_tags_parse(
    const void *v, size_t l, unsigned max_tags, size_t max_bytes, char **err)
{
	const unsigned char *p = v;
	struct hogan_tagset *r;
	unsigned	     n = 0;
	size_t		     bytes = 0, i = 0, start, end, alloc;

	if (err != NULL)
		*err = NULL;
	if (l == 0)
		return calloc(1, sizeof *r);
	if (l > max_bytes || max_tags == 0) {
		if (err != NULL)
			*err = strdup("tag header exceeds its configured bound");
		return NULL;
	}
	/* First pass validates and counts. Empty members are deliberately rejected
	 * so two differently spelled headers cannot name the same tag set. */
	while (i < l) {
		while (i < l && (p[i] == ' ' || p[i] == '\t'))
			i++;
		start = i;
		while (i < l && p[i] != ',' && p[i] != ' ' && p[i] != '\t') {
			if (!ht_token(p[i]))
				goto invalid;
			i++;
		}
		end = i;
		while (i < l && (p[i] == ' ' || p[i] == '\t'))
			i++;
		if (i < l && p[i] != ',')
			goto invalid;
		if (end == start || ++n > max_tags || (bytes += end - start) > max_bytes)
			goto invalid;
		if (i < l) {
			i++;
			if (i == l)
				goto invalid;
		}
	}
	alloc = sizeof *r + n * sizeof r->tag[0] + bytes;
	r = malloc(alloc);
	if (r == NULL)
		return NULL;
	r->allocated_bytes = alloc;
	/* Keep the allocation sized for the validated header, then compact the
	 * copied representation. The bounds above deliberately apply before this
	 * pass: a repeated token cannot bypass the configured input limits. */
	r->n = 0;
	r->bytes = 0;
	unsigned char *dst = (unsigned char *)(r->tag + n);
	i = n = 0;
	while (i < l) {
		bool duplicate = false;
		while (i < l && (p[i] == ' ' || p[i] == '\t'))
			i++;
		start = i;
		while (i < l && p[i] != ',' && p[i] != ' ' && p[i] != '\t')
			i++;
		end = i;
		while (i < l && (p[i] == ' ' || p[i] == '\t'))
			i++;
		/* O(n^2) dedup avoids extra allocations; n is bounded by max_tags (<= 512). */
		for (unsigned u = 0; u < r->n; u++)
			if (r->tag[u].len == end - start &&
			    memcmp(r->tag[u].ptr, p + start, end - start) == 0) {
				duplicate = true;
				break;
			}
		if (!duplicate) {
			r->tag[r->n].ptr = dst;
			r->tag[r->n].len = end - start;
			memcpy(dst, p + start, end - start);
			dst += end - start;
			r->n++;
			r->bytes += end - start;
		}
		if (i < l)
			i++;
	}
	return r;
invalid:
	if (err != NULL)
		*err = strdup("tags must be nonempty RFC token values separated by commas");
	return NULL;
}

void hogan_tagset_free(struct hogan_tagset *t)
{
	free(t);
}
