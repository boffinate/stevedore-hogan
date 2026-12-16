/* SPDX-License-Identifier: BSD-2-Clause */

/* A trim takes the history down to its limit less this many entries. Its
 * deletes join the purge's synced write, but its selection and RAM
 * publication happen before that write while fetches can continue. Keeping
 * it small bounds the short publication hold and the temporary selection.
 * A limit under four times as many trims a quarter of itself, so that a
 * small history is not trimmed at nearly every purge. */
#define HOGAN_TRIM_CHUNK	4096

static size_t
hogan_tag_trim_chunk(const struct hogan_sc *sc, size_t capacity)
{
	size_t chunk;

	chunk = capacity < 4 * HOGAN_TRIM_CHUNK ? capacity / 4 :
	    HOGAN_TRIM_CHUNK;
#ifdef HOGAN_DEBUG
	/* Never the whole history: start-up needs the newest entry. */
	if (sc->test_tag_trim > 0)
		chunk = sc->test_tag_trim < capacity ? sc->test_tag_trim :
		    capacity - 1;
#else
	(void)sc;
#endif
	return (chunk);
}

/* Rebuilds the history in RAM with that many probe slots; the caller holds
 * tag_change_mtx and tag_order_mtx. Every change to the history is made
 * holding tag_order_mtx, so the copy can be made while hit checks go on
 * reading the old array under tag_view_mtx, which is taken only to swap
 * the two. Returns -1, the map unchanged, if the allocation fails. */
static int
hogan_tag_gen_rebuild(struct hogan_sc *sc, size_t slots)
{
	void *old;

	HOGAN_CHANGE_HELD(sc);
	if (hg_map_rebuild_prepare(sc->tag_gen, slots) != 0)
		return (-1);
	if (sc->stats->g_tag_history_peak_bytes <
	    hg_map_rebuild_bytes(sc->tag_gen))
		sc->stats->g_tag_history_peak_bytes =
		    hg_map_rebuild_bytes(sc->tag_gen);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	old = hg_map_rebuild_commit(sc->tag_gen);
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	free(old);
	HSTAT_ADD(sc, c_tag_history_rebuild, 1);
#ifdef HOGAN_WALK_SUITE
	/* So that a suite run can count the rebuilds of every store, also of
	 * those a test kills before anyone reads their counters. */
	fprintf(stderr, "hogan: walk suite: history rebuilt at %zu slots\n",
	    slots);
#endif
	return (0);
}

/* The ordering barrier gives the batch its generations and publishes its
 * complete conservative view. The synced write happens after that short
 * hold: fetches and publication can proceed during it, but see the new
 * generation and cannot make an older matching object reusable. Until the
 * write succeeds the caller has no acknowledgement. tag_change_mtx stays
 * held, so a trim or walker retirement cannot act on the early view.
 * Only a full history allocates a temporary list, and only a purge that
 * fills the history's present size rebuilds it larger; other purges cost at
 * most sixteen table updates, independent of object fan-out and history
 * size.
 *
 * A trim drops the oldest entries, those of the batch included, and raises
 * the floor over them in the same write. The batch's tags are known before
 * tag_order_mtx is taken, and so are the entries it adds and how many go;
 * since nothing but this thread changes the history while it holds
 * tag_change_mtx, the oldest entries it does not purge again are chosen
 * then, in one pass over the map, and fetches go on meanwhile. Only the
 * new generations are drawn under tag_order_mtx, where the batch's own
 * entries join the choice: with a limit smaller than the batch they can
 * be among the oldest. */
static int
hogan_tag_generation_write(struct hogan_sc *sc,
    struct hogan_purge_job **jobs, unsigned njobs, int *uncertain)
{
	struct hg_entry updates[16], sorted[16], *old = NULL, *trim = NULL;
	struct hg_digest digest, skip[16];
	rocksdb_writebatch_t *wb;
	rocksdb_writeoptions_t *wopt;
	uint64_t generation = 0, floor;
	size_t count, capacity, slots, added = 0, ndrop = 0, nold = 0;
	size_t found, bytes;
	unsigned job_update[16], nupdates = 0, nskip = 0, i, j;
	char value[8], *err = NULL;
	int result = -1, injected = 0, ambiguous = 0, order_locked = 0;

	assert(njobs > 0 && njobs <= 16);
	wb = rocksdb_writebatch_create();
	wopt = rocksdb_writeoptions_create();
	/* With wal=0 the history waits in the memtable for the stop's flush
	 * like every other write, and a stop that is not clean empties the
	 * store, so a crash cannot bring back what it covers either way. A
	 * synced write would also leave a log file behind every memtable
	 * switch, which nothing would clear while the cache runs. */
	if (sc->wal)
		rocksdb_writeoptions_set_sync(wopt, 1);
	else
		rocksdb_writeoptions_disable_WAL(wopt, 1);
	hogan_change_lock(sc);
	for (i = 0; i < njobs; i++) {
		hg_digest_tag(jobs[i]->tag, strlen(jobs[i]->tag), &digest);
		for (j = 0; j < nupdates; j++)
			if (hg_digest_cmp(&updates[j].digest, &digest) == 0)
				break;
		if (j == nupdates) {
			updates[j].digest = digest;
			nupdates++;
			if (hg_map_get(sc->tag_gen, &digest, NULL))
				skip[nskip++] = digest;
			else
				added++;
		}
		job_update[i] = j;
	}
	floor = hg_map_floor(sc->tag_gen);
	capacity = hg_map_capacity(sc->tag_gen);
	count = hg_map_count(sc->tag_gen);
	if (added > capacity - count) {
		/* Never forget a generation without durably making every
		 * object below it stale. The oldest nold of the entries this
		 * batch does not purge again are enough: no entry newer than
		 * those can be among the ndrop oldest. */
		ndrop = count + added -
		    (capacity - hogan_tag_trim_chunk(sc, capacity));
		nold = count - nskip < ndrop ? count - nskip : ndrop;
		old = malloc((nold + ndrop) * sizeof *old);
		if (old == NULL)
			goto out;
		trim = old + nold;
		bytes = hg_map_bytes(sc->tag_gen) + (nold + ndrop) * sizeof *old;
		if (sc->stats->g_tag_history_peak_bytes < bytes)
			sc->stats->g_tag_history_peak_bytes = bytes;
		found = hg_map_oldest(sc->tag_gen, nold, skip, nskip, old);
		assert(found == nold);
#ifdef HOGAN_DEBUG
		/* Retirement must not invalidate this selection before its write. */
		hogan_test_gate(sc->test_tag_trim_gate);
#endif
	}
	hogan_order_lock(sc);
	order_locked = 1;
	/* UINT64_MAX remains an exhausted sentinel, never an allocated ID. */
	/* A failed post-publication write also advances the epoch as it fences
	 * cached service, so reserve room for both transitions. */
	if (sc->next_id > UINT64_MAX - njobs || sc->tag_epoch > UINT64_MAX - 2)
		goto done;
	hogan_id_promise_locked(sc, njobs);
	/* A tag purged twice in the batch keeps the later generation. */
	for (i = 0; i < njobs; i++) {
		generation = sc->next_id++;
		updates[job_update[i]].generation = generation;
	}
	/* Room is made before the write: once a purge is durable it has to be
	 * published, and publication cannot fail. A failed allocation refuses
	 * the purge as a failed trim allocation does; nothing is written and
	 * the next purge tries again. Above the limit the trim makes room. */
	slots = hg_map_grow_slots(sc->tag_gen,
	    added > capacity - count ? capacity : count + added);
	if (slots != 0 && hogan_tag_gen_rebuild(sc, slots) != 0) {
		fprintf(stderr, "hogan: no memory to grow the purge history to "
		    "%zu slots; purge refused\n", slots);
		goto done;
	}
	if (sc->stats->g_tag_history_peak_bytes < hg_map_bytes(sc->tag_gen))
		sc->stats->g_tag_history_peak_bytes = hg_map_bytes(sc->tag_gen);
	if (ndrop > 0) {
		memcpy(sorted, updates, nupdates * sizeof *sorted);
		hg_entry_sort(sorted, nupdates);
		hg_trim_pick(old, nold, sorted, nupdates, ndrop, trim);
		if (trim[ndrop - 1].generation > floor)
			floor = trim[ndrop - 1].generation;
		for (size_t k = 0; k < ndrop; k++)
			rocksdb_writebatch_delete_cf(wb, sc->cf_tag_gen,
			    (const char *)trim[k].digest.bytes, HG_DIGEST_LEN);
	}
	for (i = 0; i < nupdates; i++) {
		if (updates[i].generation <= floor)
			continue;
		hogan_key(updates[i].generation, value);
		rocksdb_writebatch_put_cf(wb, sc->cf_tag_gen,
		    (const char *)updates[i].digest.bytes, HG_DIGEST_LEN,
		    value, sizeof value);
	}
	hogan_key(floor, value);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_taggen_floor_key,
	    sizeof hogan_taggen_floor_key - 1, value, sizeof value);
	hogan_key(generation, value);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_taggen_high_key,
	    sizeof hogan_taggen_high_key - 1, value, sizeof value);
#ifdef HOGAN_DEBUG
	injected = sc->test_tag_gen_fail != NULL &&
	    access(sc->test_tag_gen_fail, F_OK) == 0;
#endif
	if (injected)
		goto done;
	/* Make the complete invalidation visible before its synchronous write.
	 * That makes matching content unavailable a little before acknowledgement,
	 * which is conservative. More importantly, it lets unrelated work and
	 * fetches with later reservations proceed while storage acknowledges the
	 * purge. A write outcome after this point can be ambiguous, so errors
	 * fence serving instead of rolling the view back. */
	HOGAN_CHANGE_HELD(sc);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	/* Removed first, so that the limit leaves room for the sets. A dropped
	 * entry of the batch's own that was not there before is not found. */
	for (size_t k = 0; k < ndrop; k++)
		(void)hg_map_remove(sc->tag_gen, &trim[k].digest, NULL);
	for (i = 0; i < nupdates; i++)
		if (updates[i].generation > floor)
			AN(hg_map_set(sc->tag_gen, &updates[i].digest,
			    updates[i].generation));
	hg_map_set_floor(sc->tag_gen, floor);
	sc->tag_gen_high = generation;
	sc->tag_epoch++;
#ifdef HOGAN_DEBUG
	/* Before acknowledgement, so a one-at-a-time test can read its generation.
	 * g_tag_history_high is updated later by the gauges thread. */
	sc->stats->g_test_purge_generation = generation;
#endif
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	order_locked = 0;
#ifdef HOGAN_DEBUG
	if (sc->test_tag_gen_gate != NULL)
		hogan_test_gate(sc->test_tag_gen_gate);
#endif
#ifdef HOGAN_DEBUG
	/* A write error gives the caller no commit evidence. Exercise both
	 * durable outcomes through the same failure path. */
	if (sc->test_tag_gen_ambiguous != NULL) {
		char before[PATH_MAX];
		int length;

		length = snprintf(before, sizeof before, "%s.before",
		    sc->test_tag_gen_ambiguous);
		if (length > 0 && (size_t)length < sizeof before &&
		    access(before, F_OK) == 0)
			err = strdup("injected ambiguous write before commit");
	}
	if (err == NULL)
#endif
	rocksdb_write(sc->db, wopt, wb, &err);
#ifdef HOGAN_DEBUG
	/* Test the client-visible failure after a durable write. The published
	 * conservative view remains in force until reopen fences the uncertainty. */
	ambiguous = sc->test_tag_gen_ambiguous != NULL &&
	    access(sc->test_tag_gen_ambiguous, F_OK) == 0;
#endif
	if (err != NULL || ambiguous) {
		/* RocksDB may have committed despite reporting failure. Until open
		 * reloads durable history, issuing another purge could overwrite an
		 * unknown generation. The early view is never rolled back: fence cache
		 * service before reporting failure. */
		*uncertain = 1;
		hogan_order_lock(sc);
		order_locked = 1;
		PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
		sc->tag_uncertain = 1;
		sc->stats->g_tag_uncertain = 1;
		sc->tag_epoch++;
		PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		order_locked = 0;
		hogan_unclean(sc, "a purge's history write failed");
		if (err != NULL) {
			fprintf(stderr, "hogan: tag history write failed; store fenced "
			    "until reopen: %s\n", err);
			rocksdb_free(err);
		} else
			fprintf(stderr, "hogan: tag history write outcome ambiguous; "
			    "store fenced until reopen\n");
		goto done;
	}
	result = 0;
done:
	if (order_locked)
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
out:
	hogan_change_unlock(sc);
	free(old);
	rocksdb_writeoptions_destroy(wopt);
	rocksdb_writebatch_destroy(wb);
	return (result);
}

static void *
hogan_tag_gen_writer(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc = priv;
	struct hogan_purge_job *jobs[16], *job;
	unsigned n;
	int result, uncertain = 0;

	PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
	for (;;) {
		while (VTAILQ_EMPTY(&sc->tag_purges) && !sc->tag_purge_stop)
			PTOK(pthread_cond_wait(&sc->tag_purge_cond,
			    &sc->tag_purge_mtx));
		if (VTAILQ_EMPTY(&sc->tag_purges) && sc->tag_purge_stop)
			break;
		n = 0;
		while ((job = VTAILQ_FIRST(&sc->tag_purges)) != NULL) {
			assert(n < 16);
			jobs[n++] = job;
			VTAILQ_REMOVE(&sc->tag_purges, job, list);
		}
		PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
		result = uncertain ? -1 :
		    hogan_tag_generation_write(sc, jobs, n, &uncertain);
		HSTAT_ADD(sc, c_tag_purge_complete, result == 0 ? n : 0);
		HSTAT_ADD(sc, c_tag_purge_fail, result == 0 ? 0 : n);
		PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
		for (unsigned i = 0; i < n; i++) {
			jobs[i]->result = result;
			jobs[i]->done = 1;
		}
		sc->tag_purge_count -= n;
		sc->stats->g_tag_purge_jobs = sc->tag_purge_count;
		PTOK(pthread_cond_broadcast(&sc->tag_purge_cond));
		PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
		hogan_reject_sweep(wrk);
		PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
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
	hogan_reject_sweep(ctx->req->wrk);
	sc = hogan_tag_store(store);
	/* History is loaded synchronously at open. Object restoration cannot
	 * hide a dependency from generation checks, so it is not an admission gate. */
	/* Startup quarantine blocks cached service and publication, but the
	 * controller must still replay invalidations before it can reconcile.
	 * The purger itself serializes an ambiguous outcome behind tag_order_mtx. */
	if (sc == NULL || sc->tags_header == NULL || !sc->tag_purge_started)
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
		HSTAT_ADD(sc, c_tag_purge_refused, 1);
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
