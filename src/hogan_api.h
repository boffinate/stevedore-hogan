/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_API_H
#define HOGAN_API_H
#include <stddef.h>

struct vrt_ctx;

/* State lives in the extension, shared by every VCL and VMOD instance. */
int hogan_tag_begin_fetch(const struct vrt_ctx *, const char *);
int hogan_tag_invalidate(const struct vrt_ctx *, const char *, const char *);
int hogan_tag_stale(const struct vrt_ctx *);
const char *hogan_tag_object_id(const struct vrt_ctx *);
int hogan_tag_ready(const char *);
const char *hogan_tag_incarnation(const char *);
int hogan_tag_reconcile(const char *, const char *);
int hogan_stopping(const char *);
int hogan_load_purged(const struct vrt_ctx *, const char *, const void *,
    size_t);
#endif
