/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hogan_vary.h"

static void *insert(void *arg)
{
	struct hogan_vary *v = arg;
	uint16_t	   id, len;
	unsigned	   i;
	const char	   encoding[] = {'O', 'r', 'i', 'g', 'i', 'n', '\0', '\xff'};
	const void	  *p;

	for (i = 0; i < 10000; i++) {
		id = hogan_vary_intern(v, encoding, sizeof encoding);
		assert(id == 1);
		p = hogan_vary_get(v, id, &len);
		assert(len == sizeof encoding);
		assert(memcmp(p, encoding, len) == 0);
	}
	return NULL;
}

int main(void)
{
	struct hogan_vary *v;
	pthread_t	   threads[8];
	uint16_t	   len, id;
	unsigned	   i;
	size_t		   used;
	char		   long_value[65535];

	assert(hogan_vary_new(0, 1000) == NULL);
	assert(hogan_vary_new(100, 1) == NULL);
	v = hogan_vary_new(2, 1024);
	assert(v != NULL);
	for (i = 0; i < 8; i++)
		assert(pthread_create(&threads[i], NULL, insert, v) == 0);
	for (i = 0; i < 8; i++)
		assert(pthread_join(threads[i], NULL) == 0);
	id = hogan_vary_intern(v, "Origin", 6);
	assert(id == 2);
	assert(hogan_vary_intern(v, "origin", 6) == 0);
	assert(hogan_vary_intern(v, "", 0) == 0);
	assert(memcmp(hogan_vary_get(v, id, &len), "Origin", 6) == 0);
	assert(len == 6);
	used = hogan_vary_bytes(v);
	assert(used <= 1024);
	hogan_vary_delete(&v);
	assert(v == NULL);
	v = hogan_vary_new(8, 1024);
	assert(v != NULL);
	memset(long_value, 'x', sizeof long_value);
	used = hogan_vary_bytes(v);
	assert(hogan_vary_intern(v, long_value, sizeof long_value) == 0);
	assert(hogan_vary_bytes(v) == used);
	assert(hogan_vary_intern(v, "Origin", 6) == 1);
	hogan_vary_delete(&v);
	puts("Vary dictionary: exact bytes, concurrent insertion and bounds passed");
	return 0;
}
