/* SPDX-License-Identifier: BSD-2-Clause */
/* This is included after Hogan's storage types so it can validate a fixed
 * record without exposing those private layouts to the VMOD. */

struct hogan_stale_memo {
	const struct objcore *oc;
	uint64_t	      id;
	uint64_t	      purge_counter;
	unsigned	      magic;
#define HOGAN_STALE_MEMO_MAGIC 0x30547a91
	int result;
};

static const char hogan_stale_priv_key;

static void hogan_stale_unref(const struct vrt_ctx *ctx, struct objcore **oc)
{
	(void)HSH_DerefObjCore(ctx->req->wrk, oc);
}

/* Return a request-local answer only while its object is still selectable and
 * the full published purge view is unchanged. next_id cannot certify this:
 * ordinary saves advance it without changing which cached verdict is valid. */
static int hogan_stale_memo_get(
    const struct vrt_ctx *ctx, const struct objcore *oc, uint64_t counter, int *result)
{
	struct vmod_priv	*priv;
	struct hogan_stale_memo *memo;

	priv = VRT_priv_task(ctx, &hogan_stale_priv_key);
	if (priv == NULL || priv->priv == NULL)
		return 0;
	CAST_OBJ_NOTNULL(memo, priv->priv, HOGAN_STALE_MEMO_MAGIC);
	if (memo->oc != oc || memo->id != hogan_ho(oc)->id || (oc->flags & OC_F_DYING) ||
	    memo->purge_counter != counter)
		return 0;
	*result = memo->result;
	return 1;
}

static void hogan_stale_memo_put(
    const struct vrt_ctx *ctx, const struct objcore *oc, uint64_t counter, int result)
{
	struct vmod_priv	*priv;
	struct hogan_stale_memo *memo;

	priv = VRT_priv_task(ctx, &hogan_stale_priv_key);
	if (priv == NULL)
		return;
	memo = priv->priv;
	if (memo == NULL) {
		memo = WS_Alloc(ctx->ws, sizeof *memo);
		if (memo == NULL)
			return;
		INIT_OBJ(memo, HOGAN_STALE_MEMO_MAGIC);
		priv->priv = memo;
	}
	CAST_OBJ_NOTNULL(memo, priv->priv, HOGAN_STALE_MEMO_MAGIC);
	memo->oc = oc;
	memo->id = hogan_ho(oc)->id;
	memo->purge_counter = counter;
	memo->result = result;
}

/* Whether the response being prepared in vcl_deliver will send a body:
 * cnt_deliver() and cnt_transmit() decide that after vcl_deliver, from the
 * same request and response, so their tests are repeated here. Reading a
 * body that HEAD or a 304 would not send costs a disk read and RAM for
 * nothing. */
static int hogan_stale_sends_body(const struct req *req, struct objcore *oc)
{
	uint16_t status;

	if (http_method_eq(req->http0->wkm, WKM_HEAD))
		return 0;
	status = http_GetStatus(req->resp);
	if (status < 200 || status == 204 || status == 304)
		return 0;
	if (ObjGetLen(req->wrk, oc) == 0)
		return 0;
	if (IS_TOPREQ(req) && RFC2616_Do_Cond(req))
		return 0;
	return 1;
}

/* An object whose headers alone were read back has its body on disk, and
 * a delivery would first read it while sending the response, too late to
 * do anything but cut it short. */
static int hogan_stale_body_on_disk(const struct hogan_obj *ho)
{

	return (hogan_flags(ho) & (HO_F_EVICTED | HO_F_STUB | HO_F_BROKEN)) == HO_F_EVICTED;
}

/* Read such a body while VCL can still restart or retry;
 * hogan_ensure_body() kills the object on failure, so that the restart or
 * retry fetches it again. */
static int hogan_stale_body(struct worker *wrk, struct objcore *oc)
{

	if (!hogan_stale_body_on_disk(hogan_ho(oc)))
		return 0;
	return hogan_ensure_body(wrk, oc) != 0;
}

/* In vcl_backend_refresh the backend has answered 304, and Vinyl is about
 * to copy the stale object's body into the new one, after it may already
 * be streaming. Only the body is checked: what a 304 means for tags is
 * decided when the copy is published. A true answer lets VCL retry, and
 * Vinyl drops the conditional headers for a stale object that is dying, so
 * the retry fetches the whole object. */
static int hogan_stale_refresh(const struct vrt_ctx *ctx)
{
	struct objcore *oc;

	if (ctx->bo == NULL || (oc = ctx->bo->stale_oc) == NULL)
		return 0;
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (!hogan_oc_stubbed(oc))
		return 0;
	return hogan_stale_body(ctx->bo->wrk, oc);
}

/* A lookup may have found oc after HSH_Unbusy() made it visible and
 * before hogan_oc_insert() judged it. The requests that waited for its
 * fetch, and the fetch's own request, come only after the judgment, and a
 * later lookup does not find it once it is killed. So it is judged here as
 * hogan_oc_insert() would judge it.
 *
 * Alive, any verdict but KEEP makes it stale: the restarted lookup then
 * misses, as it would have had the judgment come first.
 *
 * Already dying, only a rejection does. Something other than hogan, a URL
 * purge for one, can kill an object in the gap, and then only this
 * judgment can find the tag purge that crossed its fetch. A kill alone is
 * no reason to restart: the requests that waited for a tagged object still
 * streaming into Transient hold it killed but not rejected, and must
 * deliver it, or each would fetch again and run out of restarts.
 *
 * Without a begin_fetch() there is nothing that tells this a 304 copy, so
 * such a copy is not judged here by its source's tags.
 *
 * The boc outlives the judgment: a fetch drops it only after its task has
 * ended, and by then it has killed the source that a 304 copy replaces.
 * Judged in that moment, every such copy would be rejected for its dying
 * source, for a client that asks again straight after its first response.
 * So a finished fetch counts as judged, and the list answers for it:
 * ObjSetState() stores a state only once HSH_Unbusy() has returned, and
 * with it every store's hogan_oc_insert(), and Vinyl replaces the source
 * only after it has stored BOS_FINISHED.
 *
 * The source is read before the fetch is asked whether it has finished.
 * Asked first, the fetch could finish and kill the source in between. */
static int hogan_stale_gap(const struct vrt_ctx *ctx, struct objcore *oc, int dying)
{
	struct hogan_pub_fetch pf;
	enum hogan_pub	       v;

	(void)hogan_pub_fetch(&pf, NULL, oc, 1);
	/* HSH_RefBoc() gives no reference for a finished fetch. */
	if (HSH_RefBoc(oc) == NULL)
		return (oc->flags & OC_F_DYING) && hogan_reject_has(oc);
	HSH_DerefBoc(ctx->req->wrk, oc);
	v = hogan_pub_judge_all(ctx->req->wrk, oc, &pf);
	if (v == HOGAN_PUB_REJECT || (!dying && v != HOGAN_PUB_KEEP))
		return 1;
	return (oc->flags & OC_F_DYING) && hogan_reject_has(oc);
}

/* An object hogan_objsetstate() did not see. Once it has been judged,
 * only a rejection makes it stale, and the list holds the answer. A fetch
 * keeps the boc until after OEV_INSERT, so without one it has been. The
 * boc is read before the flags: read after, it could show the judgment's
 * end while the flags still showed the object alive from before it. */
static int hogan_stale_unstubbed(const struct vrt_ctx *ctx, struct objcore *oc)
{
	unsigned flags;
	int	 judged;

	judged = ctx->method != VCL_MET_HIT || hogan_tag_store_n == 0 ||
	    __atomic_load_n(&oc->boc, __ATOMIC_ACQUIRE) == NULL;
	flags = __atomic_load_n(&oc->flags, __ATOMIC_ACQUIRE);
	if (judged || (flags & OC_F_PRIVATE))
		return (flags & OC_F_DYING) && hogan_reject_has(oc);
	return hogan_stale_gap(ctx, oc, (flags & OC_F_DYING) != 0);
}

static inline int hogan_stale_dying(
    const struct hogan_sc *sc, const struct objcore *oc, const struct hogan_obj *ho)
{

	return (oc->flags & OC_F_DYING) != 0 && !(hogan_closing(sc) && hogan_unsaved_expired(ho));
}

static int hogan_stale_finish(const struct vrt_ctx *ctx, struct hogan_sc *sc, struct objcore *oc,
    const struct hogan_obj *ho, struct objcore **held, uint64_t id, uint64_t counter,
    enum hogan_tag_verdict tv, int uncertain, int startup)
{
	int stale;

	stale = (tv != HTG_FRESH) || hogan_stale_dying(sc, oc, ho) || hogan_ho(oc)->id != id;
	if (uncertain)
		HSTAT_ADD(sc, c_tag_stale_uncertain, 1);
	else if (startup)
		HSTAT_ADD(sc, c_tag_stale_startup, 1);
	else if (tv == HTG_UNAVAILABLE)
		HSTAT_ADD(sc, c_tag_stale_read_fail, 1);
	else if (tv == HTG_STALE)
		HSTAT_ADD(sc, c_tag_stale_generation, 1);
	if (stale)
		HSH_Kill(oc);
	/* Memoize deterministic fresh/stale verdicts for this request; never
	 * memoize HTG_UNAVAILABLE so a transient read error can retry cleanly. */
	if (tv != HTG_UNAVAILABLE && !stale)
		hogan_stale_memo_put(ctx, oc, counter, 0);
	else if (tv == HTG_STALE)
		hogan_stale_memo_put(ctx, oc, counter, 1);
	hogan_stale_unref(ctx, held);
	return stale;
}

int hogan_tag_stale(const struct vrt_ctx *ctx)
{
	struct objcore		 *oc, *held;
	struct hogan_sc		 *sc;
	struct hogan_obj	 *ho;
	struct hogan_tag_pending *pending;
	struct hogan_fixed	  fixed;
	rocksdb_perfcontext_t	 *perf;
	struct hg_digest	  res_stack[16];
	struct hg_digest	 *res_heap = NULL;
	const struct hg_digest	 *digests;
	uint64_t		  counter, id;
	uint64_t		  block_reads;
	size_t			  len;
	char			 *value, *err = NULL;
	unsigned		  n, res_n = 0, want_n = 0;
	int			  result, uncertain, startup;
	char			  key[8];

	if (ctx == NULL)
		return 0;
	if (ctx->method == VCL_MET_BACKEND_REFRESH)
		return hogan_stale_refresh(ctx);
	if (ctx->req == NULL || (oc = ctx->req->objcore) == NULL)
		return 0;
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	hogan_reject_sweep(ctx->req->wrk);
	if (!hogan_oc_stubbed(oc))
		return hogan_stale_unstubbed(ctx, oc);
	/* Ahead of every exception below, as for an object stored
	 * elsewhere. */
	if ((oc->flags & OC_F_DYING) && hogan_reject_has(oc))
		return 1;
	sc = hogan_sc_of(oc);
	ho = hogan_ho(oc);
	/* A placeholder for a failed read would be delivered as a 503. It is
	 * expired, but a restarted lookup measures age from the request's
	 * start and would pick it again, so it has to be killed. This and the
	 * body read come before the tag checks so that neither a store without
	 * tags nor a verdict remembered from vcl_hit, when the object had not
	 * been read yet, lets a failed read through. */
	if (hogan_flags(ho) & HO_F_BROKEN) {
		if (!(oc->flags & OC_F_DYING))
			HSH_Kill(oc);
		return 1;
	}
	if (ctx->method == VCL_MET_DELIVER && hogan_stale_body_on_disk(ho) &&
	    hogan_stale_sends_body(ctx->req, oc) && hogan_stale_body(ctx->req->wrk, oc))
		return 1;
	if (sc->cfg.tags_header == NULL)
		return 0;
	HSTAT_ADD(sc, c_tag_stale, 1);
	/* A dying object is stale, except one that hogan_bocdone() expired
	 * after the stop's warning because nothing is saved any more: its
	 * content is as good as any, and the request that fetched it is
	 * often still on its way here. Sent back, that request would fetch
	 * again, have that object expired too, and end in a 503 after
	 * max_restarts. Such an object goes on to the checks below, which
	 * decide from its tags. One kept unsaved and dying for any other
	 * reason, a purge among them, is stale like any other. A URL purge
	 * that comes after hogan's own kill finds the object dying and
	 * leaves no trace, so it is not seen here. */
	if (hogan_stale_dying(sc, oc, ho))
		return 1;
	/* Take the extra lifetime reference before tags.view_mtx: publication can
	 * reach that mutex while holding an object lock. */
	HSH_Ref(oc);
	held = oc;
#ifdef HOGAN_DEBUG
	hogan_test_gate(sc->test_stale_gate);
#endif

	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	uncertain = sc->tags.uncertain;
	startup = sc->tags.startup_unready;
	if (uncertain || startup) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		if (uncertain)
			HSTAT_ADD(sc, c_tag_stale_uncertain, 1);
		else
			HSTAT_ADD(sc, c_tag_stale_startup, 1);
		HSH_Kill(oc);
		hogan_stale_unref(ctx, &held);
		return 1;
	}
	counter = sc->tags.epoch;
	if (hogan_stale_memo_get(ctx, oc, counter, &result)) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		HSTAT_ADD(sc, c_tag_stale_memo, 1);
		hogan_stale_unref(ctx, &held);
		return result;
	}
	id = ho->id;
	if (id == 0) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		HSTAT_ADD(sc, c_tag_stale_bad_record, 1);
		HSH_Kill(oc);
		hogan_stale_unref(ctx, &held);
		return 1;
	}
	if (!(hogan_flags(ho) & HO_F_TAGGED)) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		HSTAT_ADD(sc, c_tag_stale_skip, 1);
		hogan_stale_memo_put(ctx, oc, counter, 0);
		hogan_stale_unref(ctx, &held);
		return 0;
	}
	if (id > sc->tags.gen_high) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		HSTAT_ADD(sc, c_tag_stale_skip, 1);
		hogan_stale_memo_put(ctx, oc, counter, 0);
		hogan_stale_unref(ctx, &held);
		return 0;
	}
	/* Copy pending set digests while tags.view_mtx holds pending valid so no
	 * RocksDB cf_tag_gen lookup runs under any lock. */
	pending = hogan_tag_pending_find_locked(sc, id);
	if (pending != NULL) {
		unsigned pn = pending->set->n;
		digests = NULL;
		if (pn <= 16) {
			res_n = pn;
			for (unsigned pi = 0; pi < pn; pi++)
				hg_digest_tag(pending->set->tag[pi].ptr, pending->set->tag[pi].len,
				    &res_stack[pi]);
			digests = res_stack;
		} else {
			want_n = pn;
		}
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		if (digests == NULL && want_n > 0) {
			res_heap = malloc((size_t)want_n * sizeof *res_heap);
			if (res_heap != NULL) {
				PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
				pending = hogan_tag_pending_find_locked(sc, id);
				if (pending != NULL && pending->set->n == want_n) {
					res_n = want_n;
					for (unsigned pi = 0; pi < want_n; pi++)
						hg_digest_tag(pending->set->tag[pi].ptr,
						    pending->set->tag[pi].len, &res_heap[pi]);
					digests = res_heap;
				}
				PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
				if (digests == NULL) {
					free(res_heap);
					res_heap = NULL;
				}
			} else {
				HSTAT_ADD(sc, c_tag_stale_read_fail, 1);
				HSH_Kill(oc);
				hogan_stale_unref(ctx, &held);
				return 1;
			}
		}
		if (digests != NULL) {
			enum hogan_tag_verdict tv;

			HSTAT_ADD(sc, c_tag_stale_queued, 1);
			tv = hogan_tag_digests_check(
			    sc, id, digests, res_n, &counter, NULL, &uncertain, &startup, 0);
			free(res_heap);
			return hogan_stale_finish(
			    ctx, sc, oc, ho, &held, id, counter, tv, uncertain, startup);
		}
		want_n = 0;
	} else {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	}

	if (hogan_res_copy_digests(sc, oc, res_stack, 16, &digests, &res_heap, &res_n)) {
		enum hogan_tag_verdict tv;

		HSTAT_ADD(sc, c_tag_stale_resident, 1);
		tv = hogan_tag_digests_check(
		    sc, id, digests, res_n, &counter, NULL, &uncertain, &startup, 0);
		free(res_heap);
		return hogan_stale_finish(
		    ctx, sc, oc, ho, &held, id, counter, tv, uncertain, startup);
	}

	hogan_key(id, key);
#ifdef HOGAN_DEBUG
	if (sc->test_tag_read_fail > 0 &&
	    __atomic_add_fetch(&sc->test_tag_reads, 1, __ATOMIC_RELAXED) ==
		sc->test_tag_read_fail) {
		HSTAT_ADD(sc, c_tag_stale_read_fail, 1);
		HSH_Kill(oc);
		hogan_stale_unref(ctx, &held);
		return 1;
	}
	if (sc->test_tag_record_missing != NULL && access(sc->test_tag_record_missing, F_OK) == 0) {
		HSTAT_ADD(sc, c_tag_stale_missing, 1);
		HSH_Kill(oc);
		hogan_stale_unref(ctx, &held);
		return 1;
	}
#endif
	HSTAT_ADD(sc, c_tag_stale_read, 1);
	if (hogan_flags(ho) & HO_F_EVICTED)
		HSTAT_ADD(sc, c_tag_stale_read_stub, 1);
	else
		HSTAT_ADD(sc, c_tag_stale_read_resident, 1);
	/* PerfContext is thread-local, so body reloads on other workers cannot
	 * be mistaken for I/O caused by this fixed-record lookup. */
	perf = rocksdb_perfcontext_create();
	rocksdb_set_perf_level(rocksdb_enable_count);
	rocksdb_perfcontext_reset(perf);
	value = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_fixed, key, sizeof key, &len, &err);
	block_reads = rocksdb_perfcontext_metric(perf, rocksdb_block_read_count);
	rocksdb_set_perf_level(rocksdb_disable);
	rocksdb_perfcontext_destroy(perf);
	HSTAT_ADD(sc, c_tag_stale_block_read, block_reads);
	if (block_reads != 0)
		HSTAT_ADD(sc, c_tag_stale_read_io, 1);
#ifdef HOGAN_DEBUG
	if (value != NULL && sc->test_tag_record_corrupt != NULL &&
	    access(sc->test_tag_record_corrupt, F_OK) == 0)
		len = 0;
#endif
	if (err != NULL || value == NULL ||
	    hogan_fixed_tags(value, len, &fixed, &digests, &n) != 0 || n == 0) {
		if (err != NULL)
			HSTAT_ADD(sc, c_tag_stale_read_fail, 1);
		else if (value == NULL)
			HSTAT_ADD(sc, c_tag_stale_missing, 1);
		else
			HSTAT_ADD(sc, c_tag_stale_bad_record, 1);
		if (err != NULL)
			rocksdb_free(err);
		if (value != NULL)
			rocksdb_free(value);
		HSH_Kill(oc);
		hogan_stale_unref(ctx, &held);
		return 1;
	}
	{
		enum hogan_tag_verdict tv;

		tv = hogan_tag_digests_check(
		    sc, id, digests, n, &counter, NULL, &uncertain, &startup, 0);
		/* Lazily cache parsed tag digests on live resident objects so later hits
		 * skip cf_fixed reads; skip stubs and dying objects. */
		if (tv == HTG_FRESH && !hogan_stale_dying(sc, oc, ho) && hogan_ho(oc)->id == id &&
		    !(hogan_flags(ho) & HO_F_STUB))
			hogan_res_attach_digests(sc, oc, digests, n);
		rocksdb_free(value);
		return hogan_stale_finish(
		    ctx, sc, oc, ho, &held, id, counter, tv, uncertain, startup);
	}
}
