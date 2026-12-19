/* SPDX-License-Identifier: BSD-2-Clause */
/* Synchronous tag-purge writer and VMOD invalidate path, included from
 * hogan_storage.c. */

/* Persist each purged tag's latest generation in cf_tag_gen (keyed by 16-byte
 * digest, value 8-byte big-endian generation). tag_gen_floor is always written
 * as 0 alongside tag_gen_high so startup and offline audits verify paired
 * boundary records.
 *
 * Ordering and linearizability across unlocked readers:
 *  1. Under tags.order_mtx, draw monotonic generations from next_id (shared
 *     with fetch reservations) and build the RocksDB WriteBatch.
 *  2. Under tags.order_mtx + tags.view_mtx, publish the batch into
 *     tags.in_flight, raise tags.gen_high, update the 3-partition tag filter
 *     (single writer, release stores), and advance tags.epoch, then release
 *     both locks before rocksdb_write(). This makes matching objects stale
 *     immediately while letting concurrent fetches, reservations, and
 *     unrelated hits proceed during the write.
 *  3. Run rocksdb_write() unlocked. If it fails or its outcome is ambiguous,
 *     never roll back the early view: fence cached service with
 *     tags.uncertain = 1, advance tags.epoch, and in production exit the
 *     child for manager replacement after logging the failure.
 *  4. On success, under tags.view_mtx, archive tags.in_flight into
 *     tags.commit_ring[commit_seq % HOGAN_TAG_COMMIT_RING], increment
 *     tags.commit_seq, clear tags.in_flight, and advance tags.epoch.
 *
 * Because tags.in_flight holds the batch throughout step 3 and commit_ring
 * retains the last HOGAN_TAG_COMMIT_RING committed batches in step 4, any
 * unlocked hogan_tag_digests_check() whose initial view_mtx snapshot precedes
 * rocksdb_write() either sees the purge in in_flight/commit_ring during its
 * closing view_mtx validation, or retries if commit_seq advanced past the
 * ring's capacity. */
static int hogan_tag_generation_write(
    struct hogan_sc *sc, struct hogan_purge_job **jobs, unsigned njobs, int *uncertain)
{
	struct hg_entry		updates[16];
	struct hg_digest	digest;
	rocksdb_writebatch_t   *wb;
	rocksdb_writeoptions_t *wopt;
	uint64_t		generation = 0;
	unsigned		job_update[16], nupdates = 0, i, j;
	char			value[8], *err = NULL;
	int			result = -1, injected = 0, ambiguous = 0, order_locked = 0;

	assert(njobs > 0 && njobs <= 16);
	wb = rocksdb_writebatch_create();
	wopt = rocksdb_writeoptions_create();
	/* Ordinary writes and tag purges skip the WAL and wait in the memtables
	 * for the stop's flush; a stop that is not clean empties the store, so
	 * a crash cannot bring back what it covers either way. A synced WAL
	 * write would also leave a log file behind every memtable switch, which
	 * nothing would clear while the cache runs. */
	rocksdb_writeoptions_disable_WAL(wopt, 1);
	for (i = 0; i < njobs; i++) {
		hg_digest_tag(jobs[i]->tag, strlen(jobs[i]->tag), &digest);
		for (j = 0; j < nupdates; j++)
			if (hg_digest_cmp(&updates[j].digest, &digest) == 0)
				break;
		if (j == nupdates) {
			updates[j].digest = digest;
			nupdates++;
		}
		job_update[i] = j;
	}
	hogan_order_lock(sc);
	order_locked = 1;
	/* UINT64_MAX remains an exhausted sentinel, never an allocated ID.
	 * A successful write advances epoch twice (at early publication and at
	 * commit archival), and a failed post-publication write advances it
	 * once more when fencing cached service, so reserve room for both. */
	if (sc->next_id > UINT64_MAX - njobs || sc->tags.epoch > UINT64_MAX - 2 ||
	    sc->tags.commit_seq == UINT64_MAX || sc->tags.uncertain)
		goto done;
	hogan_id_promise_locked(sc, njobs);
	/* A tag purged twice in the batch keeps the later generation. */
	for (i = 0; i < njobs; i++) {
		generation = sc->next_id++;
		updates[job_update[i]].generation = generation;
	}
	for (i = 0; i < nupdates; i++) {
		hogan_key(updates[i].generation, value);
		rocksdb_writebatch_put_cf(wb, sc->cf_tag_gen, (const char *)updates[i].digest.bytes,
		    HG_DIGEST_LEN, value, sizeof value);
	}
	hogan_key(0, value);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_taggen_floor_key,
	    sizeof hogan_taggen_floor_key - 1, value, sizeof value);
	hogan_key(generation, value);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_taggen_high_key,
	    sizeof hogan_taggen_high_key - 1, value, sizeof value);
#ifdef HOGAN_DEBUG
	injected = sc->test_tag_gen_fail != NULL && access(sc->test_tag_gen_fail, F_OK) == 0;
#endif
	if (injected)
		goto done;
	/* Publish the invalidation view before calling rocksdb_write(). That
	 * makes matching content stale slightly before acknowledgement, which
	 * is conservative, and lets concurrent fetches and unrelated hits run
	 * unlocked while RocksDB accepts the batch. Because a write failure
	 * after publication can be ambiguous, errors fence serving instead of
	 * rolling the view back. */
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	memcpy(sc->tags.in_flight.entries, updates, nupdates * sizeof updates[0]);
	sc->tags.in_flight.n = nupdates;
	sc->tags.gen_high = generation;
	if (sc->tags.filter_enabled)
		for (i = 0; i < nupdates; i++)
			hogan_tag_filter_observe_purge(
			    &sc->tags.filter, &updates[i].digest, updates[i].generation);
	sc->tags.epoch++;
#ifdef HOGAN_DEBUG
	/* Before acknowledgement, so a one-at-a-time test can read its generation.
	 * g_tag_history_high is updated later by the gauges thread. */
	sc->stats->g_test_purge_generation = generation;
#endif
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	order_locked = 0;
#ifdef HOGAN_DEBUG
	if (sc->test_tag_gen_gate != NULL)
		hogan_test_gate(sc->test_tag_gen_gate);
#endif
#ifdef HOGAN_DEBUG
	/* A write error gives the caller no commit evidence. Exercise both
	 * possible apply outcomes through the same failure path. */
	if (sc->test_tag_gen_ambiguous != NULL) {
		char before[PATH_MAX];
		int  length;

		length = snprintf(before, sizeof before, "%s.before", sc->test_tag_gen_ambiguous);
		if (length > 0 && (size_t)length < sizeof before && access(before, F_OK) == 0)
			err = strdup("injected ambiguous write before commit");
	}
	if (err == NULL)
#endif
		rocksdb_write(sc->db, wopt, wb, &err);
#ifdef HOGAN_DEBUG
	/* A failed acknowledgement gives the caller no evidence that RocksDB
	 * accepted the batch, so it needs the same recovery as a lost write. */
	ambiguous =
	    sc->test_tag_gen_ambiguous != NULL && access(sc->test_tag_gen_ambiguous, F_OK) == 0;
#endif
	if (err != NULL || ambiguous) {
		/* A failed call can have applied the batch. Preserve the conservative
		 * view rather than guessing which outcome occurred. Production exits
		 * instead of waiting on unsafe storage or running exit handlers; that
		 * also leaves the unclean marker for the replacement child. */
		*uncertain = 1;
		hogan_order_lock(sc);
		order_locked = 1;
		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		sc->tags.uncertain = 1;
		sc->stats->g_tag_uncertain = 1;
		sc->tags.epoch++;
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
		order_locked = 0;
		hogan_unclean(sc, "a purge's history write failed");
		if (err != NULL) {
			fprintf(stderr, "hogan: tag history write failed; store fenced: %s\n", err);
			rocksdb_free(err);
		} else
			fprintf(
			    stderr, "hogan: tag history write outcome ambiguous; store fenced\n");
#ifdef HOGAN_DEBUG
		if (sc->test_tag_no_restart)
			goto done;
#endif
		fprintf(stderr, "hogan: child exiting for manager replacement if configured\n");
		_exit(1);
	}
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	sc->tags.commit_ring[sc->tags.commit_seq % HOGAN_TAG_COMMIT_RING] = sc->tags.in_flight;
	sc->tags.commit_seq++;
	sc->tags.in_flight.n = 0;
	sc->tags.epoch++;
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	hogan_reaper_note_purges(sc, updates, nupdates);
	result = 0;
done:
	if (order_locked)
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	rocksdb_writeoptions_destroy(wopt);
	rocksdb_writebatch_destroy(wb);
	return result;
}

static void *hogan_tag_gen_writer(struct worker *wrk, void *priv)
{
	struct hogan_sc	       *sc = priv;
	struct hogan_purge_job *jobs[16], *job;
	unsigned		n;
	int			result, uncertain = 0;

	PTOK(pthread_mutex_lock(&sc->tags.purge_mtx));
	for (;;) {
		while (VTAILQ_EMPTY(&sc->tags.purges) && !sc->tags.purge_stop)
			PTOK(pthread_cond_wait(&sc->tags.purge_cond, &sc->tags.purge_mtx));
		if (VTAILQ_EMPTY(&sc->tags.purges) && sc->tags.purge_stop)
			break;
		n = 0;
		while ((job = VTAILQ_FIRST(&sc->tags.purges)) != NULL) {
			assert(n < 16);
			jobs[n++] = job;
			VTAILQ_REMOVE(&sc->tags.purges, job, list);
		}
		PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
		result = uncertain ? -1 : hogan_tag_generation_write(sc, jobs, n, &uncertain);
		HSTAT_ADD(sc, c_tag_purge_complete, result == 0 ? n : 0);
		HSTAT_ADD(sc, c_tag_purge_fail, result == 0 ? 0 : n);
		PTOK(pthread_mutex_lock(&sc->tags.purge_mtx));
		for (unsigned i = 0; i < n; i++) {
			jobs[i]->result = result;
			jobs[i]->done = 1;
		}
		sc->tags.purge_count -= n;
		sc->stats->g_tag_purge_jobs = sc->tags.purge_count;
		PTOK(pthread_cond_broadcast(&sc->tags.purge_cond));
		PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
		/* Sweep rejected non-Hogan objects even during quiet hit periods. */
		hogan_reject_sweep(wrk);
		PTOK(pthread_mutex_lock(&sc->tags.purge_mtx));
	}
	PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
	return NULL;
}

static int hogan_tag_invalidate_inner(const struct vrt_ctx *ctx, const char *store, const char *tag)
{
	struct hogan_sc	      *sc;
	struct hogan_tagset   *set;
	struct hogan_purge_job job;
	int		       result;

	if (ctx == NULL || ctx->req == NULL || tag == NULL)
		return -1;
	hogan_reject_sweep(ctx->req->wrk);
	sc = hogan_tag_store(store);
	/* History is loaded synchronously at open, so object restoration cannot
	 * hide a dependency from generation checks. Startup quarantine blocks
	 * cached service and publication, but purges remain open so a controller
	 * can replay missed invalidations before reconciling; an ambiguous write
	 * outcome is serialized behind tags.order_mtx by the purger. */
	if (sc == NULL || sc->cfg.tags_header == NULL || !sc->tags.purge_started)
		return -1;
	set = hogan_tags_parse(tag, strlen(tag), 1, sc->cfg.tag_max_bytes, NULL);
	if (set == NULL || set->n != 1 || set->tag[0].len != strlen(tag)) {
		hogan_tagset_free(set);
		return -1;
	}
	hogan_tagset_free(set);
	memset(&job, 0, sizeof job);
	job.tag = strdup(tag);
	if (job.tag == NULL)
		return -1;
	PTOK(pthread_mutex_lock(&sc->tags.purge_mtx));
	/* Cap queued + in-flight purges at 16 so every batch fits in a fixed-size
	 * commit_ring slot and purge storms fail fast instead of growing RAM. */
	if (sc->tags.purge_stop || sc->tags.purge_count >= 16) {
		PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
		HSTAT_ADD(sc, c_tag_purge_refused, 1);
		free(job.tag);
		return -1;
	}
	sc->tags.purge_count++;
	sc->stats->g_tag_purge_jobs = sc->tags.purge_count;
	VTAILQ_INSERT_TAIL(&sc->tags.purges, &job, list);
	PTOK(pthread_cond_broadcast(&sc->tags.purge_cond));
	while (!job.done)
		PTOK(pthread_cond_wait(&sc->tags.purge_cond, &sc->tags.purge_mtx));
	result = job.result;
	PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
	free(job.tag);
	return result;
}
