/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_VARY_H
#define HOGAN_VARY_H

#include <stddef.h>
#include <stdint.h>

struct hogan_vary;

/* Indices and returned bytes remain valid until the store is destroyed.
 * hogan_vary_intern() returns 0 when empty, full, or over budget so the caller
 * stores the Vary value inline on the stub instead. */
struct hogan_vary *hogan_vary_new(uint16_t entries, size_t bytes);
void		   hogan_vary_delete(struct hogan_vary **);
uint16_t	   hogan_vary_intern(struct hogan_vary *, const void *, uint16_t);
const void	  *hogan_vary_get(const struct hogan_vary *, uint16_t, uint16_t *);
size_t		   hogan_vary_bytes(struct hogan_vary *);

#endif
