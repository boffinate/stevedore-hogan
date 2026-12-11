/* SPDX-License-Identifier: BSD-2-Clause */
#include "hogan_generations.h"
#include "hogan_tags.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The unit test replaces the allocator to make a rebuild fail. */
#ifndef HG_CALLOC
#define HG_CALLOC calloc
#endif

/* The fewest probe slots, 24 KiB: a store that is rarely purged pays for
 * little more than its struct, and a map grows from here in about a dozen
 * doublings to the largest size. */
#define HG_MIN_SLOTS 1024
/* hg_room() leaves an empty slot only from 4 slots up; a probe for an absent
 * digest in a map with none would not end. */
#define HG_MIN_SLOTS_TEST 4

struct hg_slot {
	struct hg_digest digest;
	uint64_t generation;
};

struct hg_map {
	struct hg_slot *slots;
	size_t capacity; /* probe slots */
	size_t limit;
	size_t count;
	uint64_t floor;
	/* Probe slots for limit entries, the largest size, and the smallest. */
	size_t top;
	size_t bottom;
	/* A copy being made by hg_map_rebuild_prepare(), not yet in use. */
	struct hg_slot *next;
	size_t next_capacity;
	uint64_t rebuilds;
};

static uint64_t
hg_mix(uint64_t x)
{
	x ^= x >> 30;
	x *= UINT64_C(0xbf58476d1ce4e5b9);
	x ^= x >> 27;
	x *= UINT64_C(0x94d049bb133111eb);
	return (x ^ (x >> 31));
}

static uint64_t
hg_hash(const struct hg_digest *d)
{
	uint64_t a, b;
	memcpy(&a, d->bytes, sizeof a);
	memcpy(&b, d->bytes + sizeof a, sizeof b);
	return (hg_mix(a) ^ hg_mix(b + UINT64_C(0x9e3779b97f4a7c15)));
}

/* Linear probing must always reach an empty slot, or a lookup of an absent
 * digest would not end: hg_room() keeps every size short of full. */
static size_t
hg_probe(const struct hg_slot *slots, size_t capacity, const struct hg_digest *d,
    bool *found)
{
	size_t i = hg_hash(d) % capacity;
	while (slots[i].generation != 0) {
		if (memcmp(&slots[i].digest, d, sizeof *d) == 0) {
			*found = true;
			return (i);
		}
		if (++i == capacity)
			i = 0;
	}
	*found = false;
	return (i);
}

static size_t
hg_find(const struct hg_map *m, const struct hg_digest *d, bool *found)
{
	return (hg_probe(m->slots, m->capacity, d, found));
}

/* Entries a map of this many slots may hold: three quarters, and at the
 * largest size the limit, which is three quarters of it too. */
static size_t
hg_room(const struct hg_map *m, size_t slots)
{
	size_t room = slots >= m->top ? m->limit : slots - slots / 4;
	return (room < m->limit ? room : m->limit);
}

/* The sizes are the smallest doubled until the next would pass the
 * largest, then the largest. The largest is not rounded up to a power of
 * two: that would cost up to half as much again at the limit. */
static size_t
hg_step(const struct hg_map *m, size_t slots)
{
	return (slots >= m->top / 2 ? m->top : slots * 2);
}

static struct hg_slot *
hg_alloc(size_t slots)
{
	return (HG_CALLOC(slots, sizeof(struct hg_slot)));
}

struct hg_map *
hg_map_new(uint64_t cap_objects)
{
	return (hg_map_new_min(cap_objects, HG_MIN_SLOTS));
}

struct hg_map *
hg_map_new_min(uint64_t cap_objects, size_t min_slots)
{
	struct hg_map *m;
	size_t top;
	uint64_t want = cap_objects == 0 ? HG_DEFAULT_CAP_OBJECTS : cap_objects;

	if (min_slots < HG_MIN_SLOTS_TEST || min_slots > HG_MIN_SLOTS)
		return (NULL);
	/* Leave slack for linear probing. Cap overflow must fail allocation rather
	 * than silently creating a table that can never meet its stated bound. */
	if (want > SIZE_MAX / 4)
		return (NULL);
	top = (size_t)(want + want / 3 + 1);
	m = calloc(1, sizeof *m);
	if (m == NULL)
		return (NULL);
	m->top = top;
	m->bottom = top < min_slots ? top : min_slots;
	m->slots = hg_alloc(m->bottom);
	if (m->slots == NULL) {
		free(m);
		return (NULL);
	}
	m->capacity = m->bottom;
	m->limit = (size_t)want;
	return (m);
}

void
hg_map_destroy(struct hg_map *m)
{
	if (m == NULL)
		return;
	free(m->slots);
	free(m->next);
	free(m);
}

size_t hg_map_capacity(const struct hg_map *m) { return (m->limit); }
size_t hg_map_count(const struct hg_map *m) { return (m->count); }
size_t hg_map_bytes(const struct hg_map *m)
{
	return (sizeof *m + m->capacity * sizeof *m->slots);
}
size_t hg_map_rebuild_bytes(const struct hg_map *m)
{
	return (hg_map_bytes(m) + m->next_capacity * sizeof *m->next);
}
uint64_t hg_map_rebuilds(const struct hg_map *m) { return (m->rebuilds); }

size_t
hg_map_grow_slots(const struct hg_map *m, size_t n)
{
	size_t slots = m->bottom;

	while (slots < m->top && hg_room(m, slots) < n)
		slots = hg_step(m, slots);
	return (slots > m->capacity ? slots : 0);
}

size_t
hg_map_shrink_slots(const struct hg_map *m)
{
	size_t slots = m->bottom;

	if (m->capacity == m->bottom || m->count >= m->capacity / 8)
		return (0);
	while (slots < m->top && slots / 4 < m->count)
		slots = hg_step(m, slots);
	return (slots < m->capacity ? slots : 0);
}

int
hg_map_rebuild_prepare(struct hg_map *m, size_t slots)
{
	struct hg_slot *next;
	bool found;

	if (m->next != NULL || slots < m->bottom || slots > m->top ||
	    m->count > hg_room(m, slots))
		abort();
	next = hg_alloc(slots);
	if (next == NULL)
		return (-1);
	for (size_t i = 0; i < m->capacity; i++)
		if (m->slots[i].generation != 0)
			next[hg_probe(next, slots, &m->slots[i].digest, &found)] =
			    m->slots[i];
	m->next = next;
	m->next_capacity = slots;
	return (0);
}

void *
hg_map_rebuild_commit(struct hg_map *m)
{
	struct hg_slot *old = m->slots;

	if (m->next == NULL)
		abort();
	m->slots = m->next;
	m->capacity = m->next_capacity;
	m->next = NULL;
	m->next_capacity = 0;
	m->rebuilds++;
	return (old);
}

int
hg_map_reserve(struct hg_map *m, size_t n)
{
	size_t slots = hg_map_grow_slots(m, n);

	if (slots == 0)
		return (0);
	if (hg_map_rebuild_prepare(m, slots) != 0)
		return (-1);
	free(hg_map_rebuild_commit(m));
	return (0);
}
uint64_t hg_map_floor(const struct hg_map *m) { return (m->floor); }
void hg_map_set_floor(struct hg_map *m, uint64_t floor) { m->floor = floor; }

bool
hg_map_get(const struct hg_map *m, const struct hg_digest *d, uint64_t *g)
{
	bool found;
	size_t i = hg_find(m, d, &found);
	if (!found)
		return (false);
	if (g != NULL)
		*g = m->slots[i].generation;
	return (true);
}

bool
hg_map_set(struct hg_map *m, const struct hg_digest *d, uint64_t g)
{
	bool found;
	size_t i = hg_find(m, d, &found);
	if (found) {
		m->slots[i].generation = g;
		return (true);
	}
	if (g == 0 || m->count >= hg_room(m, m->capacity))
		return (false);
	m->slots[i].digest = *d;
	m->slots[i].generation = g;
	m->count++;
	return (true);
}

static void
hg_delete(struct hg_map *m, size_t gone)
{
	size_t i = gone, next = gone + 1;
	if (next == m->capacity)
		next = 0;
	m->slots[i].generation = 0;
	m->count--;
	/* Reinsert the following cluster. Leaving a hole would make lookup stop
	 * before keys that collided with the removed one. */
	while (m->slots[next].generation != 0) {
		struct hg_slot s = m->slots[next];
		m->slots[next].generation = 0;
		m->count--;
		(void)hg_map_set(m, &s.digest, s.generation);
		if (++next == m->capacity)
			next = 0;
	}
}

bool
hg_map_remove(struct hg_map *m, const struct hg_digest *d, uint64_t *g)
{
	bool found;
	size_t i = hg_find(m, d, &found);
	if (!found)
		return (false);
	if (g != NULL)
		*g = m->slots[i].generation;
	hg_delete(m, i);
	return (true);
}

int
hg_map_visit(const struct hg_map *m, hg_map_visit_f *visit, void *priv)
{
	for (size_t i = 0; i < m->capacity; i++)
		if (m->slots[i].generation != 0 && visit(&m->slots[i].digest,
		    m->slots[i].generation, priv) != 0)
			return (-1);
	return (0);
}

size_t hg_map_slots(const struct hg_map *m) { return (m->capacity); }

size_t
hg_map_visit_run(const struct hg_map *m, size_t from, size_t n,
    hg_map_visit_f *visit, void *priv)
{
	size_t i, end;

	if (from >= m->capacity)
		return (m->capacity);
	end = n > m->capacity - from ? m->capacity : from + n;
	for (i = from; i < end; i++)
		if (m->slots[i].generation != 0 && visit(&m->slots[i].digest,
		    m->slots[i].generation, priv) != 0)
			return (i + 1);
	return (end);
}

static int
hg_slot_generation_cmp(const void *a, const void *b)
{
	const struct hg_slot *aa = a, *bb = b;
	return ((aa->generation > bb->generation) -
	    (aa->generation < bb->generation));
}

int
hg_map_prune(struct hg_map *m, size_t keep, hg_map_visit_f *visit, void *priv)
{
	struct hg_slot *drop;
	size_t n;
	if (keep >= m->count)
		return (0);
	n = m->count - keep;
	drop = malloc(m->count * sizeof *drop);
	if (drop == NULL)
		return (-1);
	for (size_t i = 0, u = 0; i < m->capacity; i++)
		if (m->slots[i].generation != 0)
			drop[u++] = m->slots[i];
	qsort(drop, m->count, sizeof *drop, hg_slot_generation_cmp);
	for (size_t i = 0; i < n; i++)
		if (visit != NULL && visit(&drop[i].digest, drop[i].generation,
		    priv) != 0) {
			free(drop);
			return (-1);
		}
	for (size_t i = 0; i < n; i++) {
		if (drop[i].generation > m->floor)
			m->floor = drop[i].generation;
		if (!hg_map_remove(m, &drop[i].digest, NULL))
			abort();
	}
	free(drop);
	return (0);
}

/* The order hg_map_oldest() keeps: its heap's top is the newest entry it
 * holds, the first to give way to an older one. */
static inline bool
hg_older(uint64_t a, uint64_t b)
{
	return (a < b);
}

static void
hg_heap_up(struct hg_entry *h, size_t i)
{
	struct hg_entry e = h[i];

	while (i > 0 && hg_older(h[(i - 1) / 2].generation, e.generation)) {
		h[i] = h[(i - 1) / 2];
		i = (i - 1) / 2;
	}
	h[i] = e;
}

static void
hg_heap_down(struct hg_entry *h, size_t n, size_t i)
{
	struct hg_entry e = h[i];
	size_t c;

	while ((c = 2 * i + 1) < n) {
		if (c + 1 < n && hg_older(h[c].generation, h[c + 1].generation))
			c++;
		if (!hg_older(e.generation, h[c].generation))
			break;
		h[i] = h[c];
		i = c;
	}
	h[i] = e;
}

static bool
hg_skipped(const struct hg_digest *skip, size_t nskip,
    const struct hg_digest *d)
{
	for (size_t i = 0; i < nskip; i++)
		if (memcmp(&skip[i], d, sizeof *d) == 0)
			return (true);
	return (false);
}

size_t
hg_map_oldest(const struct hg_map *m, size_t n, const struct hg_digest *skip,
    size_t nskip, struct hg_entry *out)
{
	const struct hg_slot *s;
	struct hg_entry e;
	size_t k = 0, j;

	if (n == 0)
		return (0);
	for (size_t i = 0; i < m->capacity; i++) {
		s = &m->slots[i];
		if (s->generation == 0)
			continue;
		/* Once the heap is full, most entries are newer than its top
		 * and cost one comparison; skip is looked at only for those
		 * that would come in. */
		if (k == n && !hg_older(s->generation, out[0].generation))
			continue;
		if (hg_skipped(skip, nskip, &s->digest))
			continue;
		if (k < n) {
			out[k].digest = s->digest;
			out[k].generation = s->generation;
			hg_heap_up(out, k++);
		} else {
			out[0].digest = s->digest;
			out[0].generation = s->generation;
			hg_heap_down(out, n, 0);
		}
	}
	/* Heap sort, which leaves the oldest first. */
	for (j = k; j > 1; j--) {
		e = out[0];
		out[0] = out[j - 1];
		out[j - 1] = e;
		hg_heap_down(out, j - 1, 0);
	}
	return (k);
}

void
hg_trim_pick(const struct hg_entry *old, size_t nold,
    const struct hg_entry *add, size_t nadd, size_t ndrop,
    struct hg_entry *out)
{
	size_t i = 0, j = 0;

	if (ndrop > nold + nadd)
		abort();
	for (size_t k = 0; k < ndrop; k++)
		if (j == nadd ||
		    (i < nold && old[i].generation < add[j].generation))
			out[k] = old[i++];
		else
			out[k] = add[j++];
}

static int
hg_entry_cmp(const void *a, const void *b)
{
	const struct hg_entry *ea = a, *eb = b;

	return ((ea->generation > eb->generation) -
	    (ea->generation < eb->generation));
}

void
hg_entry_sort(struct hg_entry *e, size_t n)
{

	qsort(e, n, sizeof *e, hg_entry_cmp);
}

void
hg_digest_tag(const void *v, size_t len, struct hg_digest *out)
{
	const uint8_t *p = v;
	uint64_t a = UINT64_C(0xcbf29ce484222325);
	uint64_t b = UINT64_C(0x9e3779b97f4a7c15);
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

int
hg_digest_cmp(const struct hg_digest *a, const struct hg_digest *b)
{
	return (memcmp(a->bytes, b->bytes, HG_DIGEST_LEN));
}

static int
hg_digest_qsort(const void *a, const void *b)
{
	return (hg_digest_cmp(a, b));
}

int
hg_packed_encode(const struct hogan_tagset *tags, void **out, size_t *len)
{
	struct hg_digest *d;
	uint8_t *p;
	size_t bytes;
	if (tags == NULL || out == NULL || len == NULL || tags->n > UINT16_MAX)
		return (EINVAL);
	bytes = 4 + tags->n * sizeof *d;
	p = malloc(bytes);
	if (p == NULL)
		return (ENOMEM);
	p[0] = HG_PACKED_VERSION;
	p[1] = tags->n == 0 ? HG_PACKED_UNTAGGED : HG_PACKED_TAGGED;
	p[2] = tags->n >> 8;
	p[3] = tags->n;
	d = (struct hg_digest *)(p + 4);
	for (unsigned i = 0; i < tags->n; i++)
		hg_digest_tag(tags->tag[i].ptr, tags->tag[i].len, &d[i]);
	qsort(d, tags->n, sizeof *d, hg_digest_qsort);
	for (unsigned i = 1; i < tags->n; i++)
		if (hg_digest_cmp(&d[i - 1], &d[i]) == 0) {
			free(p);
			return (EINVAL);
		}
	*out = p;
	*len = bytes;
	return (0);
}

int
hg_packed_decode(const void *v, size_t len, const struct hg_digest **out,
    unsigned *n)
{
	const uint8_t *p = v;
	unsigned count;
	if (v == NULL || len < 4 || p[0] != HG_PACKED_VERSION)
		return (EINVAL);
	count = ((unsigned)p[2] << 8) | p[3];
	if ((p[1] == HG_PACKED_UNTAGGED && count != 0) ||
	    (p[1] == HG_PACKED_TAGGED && count == 0) ||
	    (p[1] != HG_PACKED_UNTAGGED && p[1] != HG_PACKED_TAGGED) ||
	    count > (len - 4) / HG_DIGEST_LEN || len != 4 + count * HG_DIGEST_LEN)
		return (EINVAL);
	for (unsigned i = 1; i < count; i++)
		if (memcmp(p + 4 + (i - 1) * HG_DIGEST_LEN,
		    p + 4 + i * HG_DIGEST_LEN, HG_DIGEST_LEN) >= 0)
			return (EINVAL);
	if (out != NULL)
		*out = (const struct hg_digest *)(p + 4);
	if (n != NULL)
		*n = count;
	return (0);
}
