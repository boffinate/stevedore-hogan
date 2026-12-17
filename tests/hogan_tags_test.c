/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <stdlib.h>

#include "hogan_tags.h"

int main(void)
{
	struct hogan_tagset *tags, *duplicates;
	char		    *err = NULL;

	tags = hogan_tags_parse(" blue,green\t", 12, 8, 64, &err);
	assert(tags != NULL && err == NULL && tags->n == 2);
	duplicates = hogan_tags_parse("blue,blue,green,blue", 20, 8, 64, &err);
	assert(duplicates != NULL && err == NULL && duplicates->n == 2 && duplicates->bytes == 9 &&
	    duplicates->tag[0].len == 4 && duplicates->tag[1].len == 5);
	/* Raw input bounds still apply before duplicate compaction. */
	assert(hogan_tags_parse("blue,blue", 9, 1, 64, &err) == NULL);
	free(err);
	err = NULL;
	assert(hogan_tags_parse("blue,,green", 11, 8, 64, &err) == NULL);
	free(err);
	err = NULL;
	assert(hogan_tags_parse("blue,", 5, 8, 64, &err) == NULL);
	free(err);
	err = NULL;
	assert(hogan_tags_parse("blue\0green", 10, 8, 64, &err) == NULL);
	free(err);
	err = NULL;
	const unsigned char nonascii[] = {'b', 'l', 'u', 'e', 0xff};
	assert(hogan_tags_parse(nonascii, sizeof nonascii, 8, 64, &err) == NULL);
	free(err);
	err = NULL;
	hogan_tagset_free(duplicates);
	hogan_tagset_free(tags);
	return 0;
}
