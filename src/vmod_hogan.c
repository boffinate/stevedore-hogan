/* SPDX-License-Identifier: BSD-2-Clause */
#include "config.h"
#include "vdef.h"
#include "vrt.h"
#include "vcc_hogan_if.h"
#include "hogan_api.h"

VCL_VOID v_matchproto_(td_hogan_begin_fetch)
vmod_begin_fetch(VRT_CTX, VCL_STRING store)
{
	if (hogan_tag_begin_fetch(ctx, store) != 0)
		VRT_fail(ctx, "hogan.begin_fetch: invalid store or unavailable fetch state");
}

VCL_BOOL v_matchproto_(td_hogan_invalidate)
vmod_invalidate(VRT_CTX, VCL_STRING store, VCL_STRING tag)
{
	return (hogan_tag_invalidate(ctx, store, tag) == 0);
}

VCL_BOOL v_matchproto_(td_hogan_ready)
vmod_ready(VRT_CTX, VCL_STRING store)
{
	(void)ctx;
	return (hogan_tag_ready(store));
}

VCL_STRING v_matchproto_(td_hogan_incarnation)
vmod_incarnation(VRT_CTX, VCL_STRING store)
{
	(void)ctx;
	return (hogan_tag_incarnation(store));
}

VCL_BOOL v_matchproto_(td_hogan_reconcile)
vmod_reconcile(VRT_CTX, VCL_STRING store, VCL_STRING incarnation)
{
	(void)ctx;
	return (hogan_tag_reconcile(store, incarnation) == 0);
}

VCL_BOOL v_matchproto_(td_hogan_stale)
vmod_stale(VRT_CTX)
{
	return (hogan_tag_stale(ctx));
}

VCL_STRING v_matchproto_(td_hogan_object_id)
vmod_object_id(VRT_CTX)
{
	return (hogan_tag_object_id(ctx));
}

VCL_BOOL v_matchproto_(td_hogan_stopping)
vmod_stopping(VRT_CTX, VCL_STRING store)
{
	(void)ctx;
	return (hogan_stopping(store) > 0);
}

VCL_BOOL v_matchproto_(td_hogan_purged)
vmod_purged(VRT_CTX, VCL_STRING store, VCL_BLOB hash)
{
	int r;

	r = hogan_load_purged(ctx, store, hash == NULL ? NULL : hash->blob,
	    hash == NULL ? 0 : hash->len);
	if (r < 0)
		VRT_fail(ctx, "hogan.purged: invalid store or hash");
	return (r > 0);
}
