/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_API_H
#define HOGAN_API_H
#include <stddef.h>

struct vrt_ctx;

/* State lives in the extension, shared by every VCL and VMOD instance.
 * Return conventions:
 *  - begin_fetch: 0 on success, 1 on failure.
 *  - invalidate, reconcile: 0 on success, -1 on failure.
 *  - ready, stale: boolean 0 or 1.
 *  - stopping: 1 if stopping, 0 if running, -1 if store is unknown. */
int	    hogan_tag_begin_fetch(const struct vrt_ctx *, const char *);
int	    hogan_tag_invalidate(const struct vrt_ctx *, const char *, const char *);
int	    hogan_tag_stale(const struct vrt_ctx *);
const char *hogan_tag_object_id(const struct vrt_ctx *);
int	    hogan_tag_ready(const char *);
const char *hogan_tag_incarnation(const char *);
int	    hogan_tag_reconcile(const char *, const char *);
int	    hogan_stopping(const char *);
#endif
