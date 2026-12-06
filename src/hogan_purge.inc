/* SPDX-License-Identifier: BSD-2-Clause */
/* Included after the queue and object lifetime helpers: the purge worker
 * needs the same private locks and FIFO as ordinary persistence producers. */
struct hogan_purge_run {
	struct hogan_sc *sc;
	struct worker *wrk;
	unsigned queued;
	uint64_t *pending;
	size_t npending;
};

static int
hogan_tag_id_cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return ((x > y) - (x < y));
}

static int
hogan_tag_fence(struct hogan_sc *sc)
{
	struct hogan_rec *r;
	uint64_t fence;
	int wake, ok;

	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL)
		return (-1);
	r->kind = HR_FENCE;
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (!sc->q_running || sc->closing || sc->tag_writer_failed) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		FREE_OBJ(r);
		return (-1);
	}
	fence = ++sc->tag_fence_next;
	r->bound = fence;
	wake = hogan_enqueue_locked(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	hogan_wake(sc, wake);
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	while (sc->tag_fence_done < fence && sc->q_running &&
	    !sc->q_failing && !sc->tag_writer_failed && !sc->closing)
		PTOK(pthread_cond_wait(&sc->q_done, &sc->q_mtx));
	ok = sc->tag_fence_done >= fence && !sc->tag_writer_failed;
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	return (ok ? 0 : -1);
}

static int
hogan_tag_kill_id(uint64_t id, void *priv)
{
	struct hogan_purge_run *run = priv;
	struct hogan_sc *sc = run->sc;
	struct objcore *oc;
	struct hogan_obj *ho;
	struct hogan_rec *r;
	struct hogan_mstripe *ms;
	int contended, wake;

	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL)
		return (-1);
	r->kind = HR_META_DELETE;
	r->id = id;
	for (;;) {
		oc = hogan_reg_ref(sc, id, &contended);
		if (!contended)
			break;
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		wake = sc->closing;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (wake) {
			FREE_OBJ(r);
			return (-1);
		}
		/* An unrelated ban may hold this objhead over a header reload.
		 * Drop every registry lock before waiting and resolve the id anew. */
		VTIM_sleep(0.001);
	}
	ms = &sc->meta_stripes[id % HOGAN_STRIPES];
	if (oc != NULL) {
		HSH_Kill(oc);
		HSTAT_ADD(sc, c_tag_purge_kill, 1);
		ho = hogan_ho(oc);
		PTOK(pthread_mutex_lock(&ms->mtx));
		hogan_flag_set(ho, HO_F_TAG_INVALID);
	} else
		PTOK(pthread_mutex_lock(&ms->mtx));
	/* The stripe orders this deletion after every metadata decision already
	 * made for the id. Later producers see TAG_INVALID before enqueueing. */
	if (!hogan_enqueue(sc, r, &wake)) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		FREE_OBJ(r);
		if (oc != NULL)
			(void)HSH_DerefObjCore(run->wrk, &oc);
		return (-1);
	}
	PTOK(pthread_mutex_unlock(&ms->mtx));
	hogan_wake(sc, wake);
	if (oc != NULL)
		(void)HSH_DerefObjCore(run->wrk, &oc);
	if (++run->queued == HOGAN_BATCH) {
		run->queued = 0;
		return (hogan_tag_fence(sc));
	}
	return (0);
}

static int
hogan_tag_scan_kill(uint64_t id, void *priv)
{
	struct hogan_purge_run *run = priv;

	/* A commit between the fence and snapshot can place an id in both sets. */
	if (run->npending != 0 && bsearch(&id, run->pending, run->npending,
	    sizeof id, hogan_tag_id_cmp) != NULL)
		return (0);
	return (hogan_tag_kill_id(id, priv));
}

static int
hogan_tag_matches(const struct hogan_tagset *set, const char *tag)
{
	size_t len = strlen(tag);
	unsigned i;

	for (i = 0; i < set->n; i++)
		if (set->tag[i].len == len &&
		    memcmp(set->tag[i].ptr, tag, len) == 0)
			return (1);
	return (0);
}

static int
hogan_tag_purge(struct worker *wrk, struct hogan_sc *sc, const char *tag)
{
	struct hogan_tag_pending *p;
	struct hogan_purge_run run = {sc, wrk, 0, NULL, 0};
	const rocksdb_snapshot_t *snapshot;
	uint64_t *ids = NULL, resume = 0;
	size_t n = 0, i;
	char *err = NULL;
	int rc = -1;

	if (!__atomic_load_n(&sc->tag_load_ready, __ATOMIC_ACQUIRE))
		return (-1);
	/* Fence first, rather than observing an empty queue: the writer may
	 * already own a batch. Failed writes never acquire a successful view. */
	if (hogan_tag_fence(sc) != 0)
		return (-1);
	PTOK(pthread_mutex_lock(&sc->tag_order_mtx));
	VTAILQ_FOREACH(p, &sc->tag_pending, list)
		if (hogan_tag_matches(p->set, tag))
			n++;
	if (n != 0) {
		ids = malloc(n * sizeof *ids);
		if (ids == NULL) {
			PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
			return (-1);
		}
	}
	i = 0;
	VTAILQ_FOREACH(p, &sc->tag_pending, list)
		if (hogan_tag_matches(p->set, tag))
			ids[i++] = p->id;
	/* A writer removes pending memberships only after committing. Under
	 * this lock each membership is in the snapshot, the pending copy, or
	 * both. New registrations observe the increment before publishing. */
	snapshot = rocksdb_create_snapshot(sc->db);
	if (sc->tag_epoch == UINT64_MAX) {
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		rocksdb_release_snapshot(sc->db, snapshot);
		free(ids);
		return (-1);
	}
	sc->tag_epoch++;
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	if (n != 0)
		qsort(ids, n, sizeof *ids, hogan_tag_id_cmp);
	run.pending = ids;
	run.npending = n;
	for (i = 0; i < n; i++)
		if (hogan_tag_kill_id(ids[i], &run) != 0)
			goto out;
	do {
		rc = hogan_tags_scan(sc->tags, sc->ropt, snapshot, tag,
		    strlen(tag), &resume, HOGAN_BATCH, hogan_tag_scan_kill, &run, &err);
	} while (rc > 0);
	if (rc != 0 || hogan_tag_fence(sc) != 0) {
		rc = -1;
		goto out;
	}
	/* Purge durability is independent of ordinary save sync=. The ordered
	 * fence proves all selected metadata deletes preceded this WAL sync. */
	rocksdb_flush_wal(sc->db, 1, &err);
	rc = err == NULL ? 0 : -1;
out:
	if (err != NULL) {
		fprintf(stderr, "hogan: tag purge failed: %s\n", err);
		rocksdb_free(err);
	}
	rocksdb_release_snapshot(sc->db, snapshot);
	free(ids);
	return (rc);
}

static void *
hogan_tag_purger(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc = priv;
	struct hogan_purge_job *job;
	int result;

	PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
	for (;;) {
		while (VTAILQ_EMPTY(&sc->tag_purges) && !sc->tag_purge_stop)
			PTOK(pthread_cond_wait(&sc->tag_purge_cond, &sc->tag_purge_mtx));
		if (VTAILQ_EMPTY(&sc->tag_purges) && sc->tag_purge_stop)
			break;
		job = VTAILQ_FIRST(&sc->tag_purges);
		VTAILQ_REMOVE(&sc->tag_purges, job, list);
		PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
		result = hogan_tag_purge(wrk, sc, job->tag);
		if (result == 0)
			HSTAT_ADD(sc, c_tag_purge_complete, 1);
		else
			HSTAT_ADD(sc, c_tag_purge_fail, 1);
		PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
		job->result = result;
		job->done = 1;
		sc->tag_purge_count--;
		sc->stats->g_tag_purge_jobs = sc->tag_purge_count;
		PTOK(pthread_cond_broadcast(&sc->tag_purge_cond));
	}
	PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
	return (NULL);
}

static int
hogan_tag_invalidate_inner(const struct vrt_ctx *ctx, const char *store,
    const char *tag)
{
	struct hogan_sc *sc;
	struct hogan_tagset *set;
	struct hogan_purge_job job;
	int result;

	if (ctx == NULL || ctx->req == NULL || tag == NULL)
		return (-1);
	sc = hogan_tag_store(store);
	if (sc == NULL || sc->tags_header == NULL || !sc->tag_purge_started ||
	    !__atomic_load_n(&sc->tag_load_ready, __ATOMIC_ACQUIRE))
		return (-1);
	set = hogan_tags_parse(tag, strlen(tag), 1, sc->tag_max_bytes, NULL);
	if (set == NULL || set->n != 1 || set->tag[0].len != strlen(tag)) {
		hogan_tagset_free(set);
		return (-1);
	}
	hogan_tagset_free(set);
	memset(&job, 0, sizeof job);
	job.tag = strdup(tag);
	if (job.tag == NULL)
		return (-1);
	PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
	if (sc->tag_purge_stop || sc->tag_purge_count >= 16) {
		PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
		free(job.tag);
		return (-1);
	}
	sc->tag_purge_count++;
	sc->stats->g_tag_purge_jobs = sc->tag_purge_count;
	VTAILQ_INSERT_TAIL(&sc->tag_purges, &job, list);
	PTOK(pthread_cond_broadcast(&sc->tag_purge_cond));
	while (!job.done)
		PTOK(pthread_cond_wait(&sc->tag_purge_cond, &sc->tag_purge_mtx));
	result = job.result;
	PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
	free(job.tag);
	return (result);
}
