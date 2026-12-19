/* SPDX-License-Identifier: BSD-2-Clause */
/* The tag parser has no Vinyl dependencies so it can be tested without a
 * cache process. */
#ifndef HOGAN_TAGS_H_INCLUDED
#define HOGAN_TAGS_H_INCLUDED

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hogan_tag {
	const void *ptr;
	size_t	    len;
};

struct hogan_tagset {
	unsigned n;
	size_t	 bytes;
	/* Pre-dedup heap allocation size, retained for pending-memory accounting. */
	size_t		 allocated_bytes;
	struct hogan_tag tag[];
};

/* Tags are RFC token bytes separated by commas. They remain case-sensitive;
 * applications that need case folding must do it before setting the header. */
struct hogan_tagset *hogan_tags_parse(const void *, size_t, unsigned, size_t, char **);
void		     hogan_tagset_free(struct hogan_tagset *);

#endif
