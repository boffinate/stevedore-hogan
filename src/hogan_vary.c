/* SPDX-License-Identifier: BSD-2-Clause */
/* Append-only, fixed-capacity OA_VARY interning dictionary.
 * IDs are 1..capacity so 0 acts as the uninterned/inline fallback sentinel.
 * Entries never move or disappear, allowing lock-free reads via hogan_vary_get(). */
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "hogan_vary.h"

struct vary_entry {
	uint64_t      hash;
	uint16_t      length;
	uint16_t      next;
	unsigned char data[];
};

struct hogan_vary {
	pthread_mutex_t	    mutex;
	uint16_t	    capacity;
	uint32_t	    count;
	size_t		    budget;
	size_t		    bytes;
	uint16_t	   *buckets;
	struct vary_entry **entries;
};

struct hogan_vary *hogan_vary_new(uint16_t entries, size_t bytes)
{
	struct hogan_vary *v;
	size_t		   fixed;

	if (entries == 0)
		return NULL;
	fixed = sizeof *v + ((size_t)entries + 1) * (sizeof *v->entries + sizeof *v->buckets);
	if (fixed > bytes)
		return NULL;
	v = calloc(1, sizeof *v);
	if (v == NULL)
		return NULL;
	/* Allocate entries + 1 slots because IDs are 1-based (0 means uninterned). */
	v->entries = calloc((size_t)entries + 1, sizeof *v->entries);
	v->buckets = calloc((size_t)entries + 1, sizeof *v->buckets);
	if (v->entries == NULL || v->buckets == NULL || pthread_mutex_init(&v->mutex, NULL) != 0) {
		free(v->entries);
		free(v->buckets);
		free(v);
		return NULL;
	}
	v->capacity = entries;
	v->budget = bytes;
	v->bytes = fixed;
	return v;
}

void hogan_vary_delete(struct hogan_vary **vp)
{
	struct hogan_vary *v = *vp;
	uint32_t	   i;

	if (v == NULL)
		return;
	for (i = 1; i <= v->count; i++)
		free(v->entries[i]);
	(void)pthread_mutex_destroy(&v->mutex);
	free(v->entries);
	free(v->buckets);
	free(v);
	*vp = NULL;
}

uint16_t hogan_vary_intern(struct hogan_vary *v, const void *data, uint16_t len)
{
	const unsigned char *p = data;
	struct vary_entry   *e;
	uint64_t	     hash = UINT64_C(14695981039346656037);
	uint16_t	     slot, id;
	uint32_t	     i;
	size_t		     cost;

	if (v == NULL || len == 0)
		return 0;
	for (i = 0; i < len; i++) {
		hash ^= p[i];
		hash *= UINT64_C(1099511628211);
	}
	slot = (uint16_t)(hash % v->capacity);
	if (pthread_mutex_lock(&v->mutex) != 0)
		abort();
	for (id = v->buckets[slot]; id != 0; id = e->next) {
		e = v->entries[id];
		if (e->hash == hash && e->length == len && memcmp(e->data, data, len) == 0)
			goto done;
	}
	cost = sizeof *e + len;
	if (v->count == v->capacity || cost > v->budget - v->bytes)
		goto done;
	e = malloc(cost);
	if (e == NULL)
		goto done;
	e->hash = hash;
	e->length = len;
	e->next = v->buckets[slot];
	memcpy(e->data, data, len);
	id = (uint16_t)++v->count;
	/* Readers need no dictionary lock: entries never move or disappear. */
	__atomic_store_n(&v->entries[id], e, __ATOMIC_RELEASE);
	v->buckets[slot] = id;
	v->bytes += cost;
done:
	if (pthread_mutex_unlock(&v->mutex) != 0)
		abort();
	return id;
}

const void *hogan_vary_get(const struct hogan_vary *v, uint16_t id, uint16_t *len)
{
	struct vary_entry *e;

	assert(v != NULL && id > 0 && id <= v->capacity);
	e = __atomic_load_n(&v->entries[id], __ATOMIC_ACQUIRE);
	assert(e != NULL);
	*len = e->length;
	return e->data;
}

size_t hogan_vary_bytes(struct hogan_vary *v)
{
	size_t bytes;

	if (pthread_mutex_lock(&v->mutex) != 0)
		abort();
	bytes = v->bytes;
	if (pthread_mutex_unlock(&v->mutex) != 0)
		abort();
	return bytes;
}
