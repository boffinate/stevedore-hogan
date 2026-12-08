/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HOGAN_API_H
#define HOGAN_API_H
struct vrt_ctx;

/* State lives in the extension, shared by every VCL and VMOD instance. */
int hogan_tag_begin_fetch(const struct vrt_ctx *, const char *);
int hogan_tag_invalidate(const struct vrt_ctx *, const char *, const char *);
int hogan_tag_stale(const struct vrt_ctx *);
#endif
