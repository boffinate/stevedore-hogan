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

VCL_BOOL v_matchproto_(td_hogan_stale)
vmod_stale(VRT_CTX)
{
	return (hogan_tag_stale(ctx));
}
