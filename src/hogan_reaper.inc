/* SPDX-License-Identifier: BSD-2-Clause */
/* Best-effort background tag reaper, included from hogan_storage.c before
 * hogan_purge.inc.
 *
 * Freshness never depends on the reaper (cf_tag_gen on disk is authoritative
 * and never trimmed); the reaper exists to evict cold purged objects before
 * they waste stub RAM or force capacity LRU to drop valid objects.
 *
 * Two scan paths:
 *  - Dirty-tag table: normal purges are recorded in an open-addressed table
 *    capped at HOGAN_REAPER_PENDING_MAX (65,536 entries in 131,072 slots for
 *    <= 50% load factor). A pass scans cf_fixed in short chunks (closing the
 *    iterator between chunks so RocksDB snapshots do not pin SSTs/blobs) and
 *    kills objects matching the dirty table.
 *  - Overflow scan: if more than HOGAN_REAPER_PENDING_MAX distinct tags are
 *    purged before a pass starts, the table is dropped and the pass falls back
 *    to scanning cf_fixed against the 3-partition RAM tag filter with exact
 *    cf_tag_gen point lookups on filter misses.
 *
 * Passes coalesce purges for 5 s, pace chunks to <= 25% duty cycle, and wait
 * at least 60 s (or 16x pass work time, ~6% long-term duty) between passes. */

#define HOGAN_REAPER_PENDING_SLOTS  131072 /* 2x max entries for <= 50% load */
#define HOGAN_REAPER_CHUNK	    1024 /* max cf_fixed records per iterator */
#define HOGAN_REAPER_OVF_RECORDS    256 /* smaller chunks when doing tag_gen I/O */
#define HOGAN_REAPER_OVF_CANDS	    256
#define HOGAN_REAPER_OVF_DIGESTS    2048
#define HOGAN_REAPER_BACKLOG	    4096 /* pause kills if delete queue backs up */
#define HOGAN_REAPER_NAP_S	    0.010
#define HOGAN_REAPER_COALESCE_S	    5.0
#define HOGAN_REAPER_COOLDOWN_MIN_S 60.0

struct hogan_reaper_cand {
	uint64_t	 id;
	struct hg_digest digest;
};

static size_t hogan_reaper_slot(const struct hg_digest *d)
{
	uint64_t lo, hi;

	memcpy(&lo, d->bytes, sizeof lo);
	memcpy(&hi, d->bytes + sizeof lo, sizeof hi);
	return (size_t)(hogan_mix(lo ^ hogan_mix(hi)) & (HOGAN_REAPER_PENDING_SLOTS - 1));
}

static uint64_t hogan_reaper_table_get(const struct hg_entry *tbl, const struct hg_digest *d)
{
	size_t pos;

	if (tbl == NULL)
		return 0;
	pos = hogan_reaper_slot(d);
	for (;;) {
		if (tbl[pos].generation == 0)
			return 0;
		if (hg_digest_cmp(&tbl[pos].digest, d) == 0)
			return tbl[pos].generation;
		pos = (pos + 1) & (HOGAN_REAPER_PENDING_SLOTS - 1);
	}
}

/* Record committed tag purges for the background reaper. Called with zero
 * locks held; reaper.mtx is a pure leaf lock. */
static void hogan_reaper_note_purges(
    struct hogan_sc *sc, const struct hg_entry *updates, unsigned nupdates)
{
	unsigned i;
	int	 was_dirty;

	if (!sc->cfg.reaper || nupdates == 0 || hogan_closing(sc))
		return;
	PTOK(pthread_mutex_lock(&sc->reaper.mtx));
	for (i = 0; i < nupdates; i++) {
		if (updates[i].generation > sc->reaper.pending_gen_high)
			sc->reaper.pending_gen_high = updates[i].generation;
	}
	was_dirty = sc->reaper.dirty;
	sc->reaper.dirty = 1;
	if (!sc->reaper.pending_overflow) {
		size_t cap = HOGAN_REAPER_PENDING_MAX;

#ifdef HOGAN_DEBUG
		if (sc->test_reaper_pending_cap > 0)
			cap = sc->test_reaper_pending_cap;
#endif
		if (sc->reaper.pending == NULL) {
			sc->reaper.pending =
			    calloc(HOGAN_REAPER_PENDING_SLOTS, sizeof *sc->reaper.pending);
			if (sc->reaper.pending == NULL) {
				sc->reaper.pending_count = 0;
				sc->reaper.pending_overflow = 1;
			}
		}
		if (!sc->reaper.pending_overflow) {
			for (i = 0; i < nupdates; i++) {
				size_t pos;
				int    found = 0;

				if (updates[i].generation == 0)
					continue;
				pos = hogan_reaper_slot(&updates[i].digest);
				while (sc->reaper.pending[pos].generation != 0) {
					if (hg_digest_cmp(&sc->reaper.pending[pos].digest,
						&updates[i].digest) == 0) {
						if (updates[i].generation >
						    sc->reaper.pending[pos].generation)
							sc->reaper.pending[pos].generation =
							    updates[i].generation;
						found = 1;
						break;
					}
					pos = (pos + 1) & (HOGAN_REAPER_PENDING_SLOTS - 1);
				}
				if (found)
					continue;
				if (sc->reaper.pending_count >= cap) {
					free(sc->reaper.pending);
					sc->reaper.pending = NULL;
					sc->reaper.pending_count = 0;
					sc->reaper.pending_overflow = 1;
					break;
				}
				sc->reaper.pending[pos] = updates[i];
				sc->reaper.pending_count++;
			}
		}
	}
	if (!was_dirty) {
		sc->reaper.first_dirty_t = VTIM_mono();
		PTOK(pthread_cond_signal(&sc->reaper.cond));
	}
	PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
}

/* Wait on CLOCK_MONOTONIC until VTIM_mono() reaches deadline or shutdown
 * starts. Computes the timespec from clock_gettime(CLOCK_MONOTONIC) plus the
 * remaining delta so VTIM_mono()'s base offset does not matter. */
static int hogan_reaper_sleep_until(struct hogan_sc *sc, vtim_mono deadline)
{
	struct timespec ts;
	double		rem;
	time_t		sec;
	long		nsec;
	int		r;

	PTOK(pthread_mutex_lock(&sc->reaper.mtx));
	while (!hogan_closing(sc)) {
		rem = deadline - VTIM_mono();
		if (rem <= 0.0)
			break;
		AZ(clock_gettime(CLOCK_MONOTONIC, &ts));
		sec = (time_t)rem;
		nsec = (long)((rem - (double)sec) * 1e9);
		if (nsec < 0)
			nsec = 0;
		if (nsec >= 1000000000L) {
			sec++;
			nsec = 0;
		}
		if (sec == 0 && nsec == 0)
			nsec = 1;
		ts.tv_sec += sec;
		ts.tv_nsec += nsec;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		r = pthread_cond_timedwait(&sc->reaper.cond, &sc->reaper.mtx, &ts);
		if (r != 0 && r != ETIMEDOUT)
			PTOK(r);
	}
	PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
	return hogan_closing(sc);
}

#ifdef HOGAN_DEBUG
static void hogan_reaper_test_gate(struct hogan_sc *sc)
{
	char held[PATH_MAX];
	int  fd, len;

	if (sc->test_reaper_gate == NULL || hogan_closing(sc) ||
	    access(sc->test_reaper_gate, F_OK) != 0)
		return;
	len = snprintf(held, sizeof held, "%s.held", sc->test_reaper_gate);
	assert(len > 0 && (size_t)len < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	while (access(sc->test_reaper_gate, F_OK) == 0 && !hogan_closing(sc))
		(void)hogan_reaper_sleep_until(sc, VTIM_mono() + HOGAN_REAPER_NAP_S);
}
#endif

static void hogan_reaper_join(struct hogan_sc *sc)
{
	if (!sc->reaper.started)
		return;
	PTOK(pthread_mutex_lock(&sc->reaper.mtx));
	PTOK(pthread_cond_broadcast(&sc->reaper.cond));
	PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
	PTOK(pthread_join(sc->reaper.thread, NULL));
	sc->reaper.started = 0;
}

/* Pause killing while the writer queue is failing or backed up, or Vinyl's
 * expiry inbox has too many unprocessed mails. Called holding no iterator,
 * no object reference, and no mutex. */
static int hogan_reaper_backlog_wait(struct hogan_sc *sc)
{
	uint64_t received, mailed, inbox;
	unsigned queued;
	int	 failing;

	for (;;) {
		if (hogan_closing(sc))
			return 1;
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		queued = sc->q.len;
		failing = sc->q.failing;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		received = __atomic_load_n(&VSC_C_main->exp_received, __ATOMIC_ACQUIRE);
		mailed = __atomic_load_n(&VSC_C_main->exp_mailed, __ATOMIC_ACQUIRE);
		inbox = mailed > received ? mailed - received : 0;
		if (!failing && queued <= HOGAN_REAPER_BACKLOG && inbox <= HOGAN_REAPER_BACKLOG)
			return 0;
		if (hogan_reaper_sleep_until(sc, VTIM_mono() + HOGAN_REAPER_NAP_S))
			return 1;
	}
}

/* Advance the scan cursor past a malformed cf_fixed key (kl != 8) so a chunk
 * boundary cannot loop on the same key. Returns 1 if the scan reached
 * work_gen_high (*done set), 0 to continue. */
static int hogan_reaper_advance_bad_key(const char *k, size_t kl, uint64_t work_gen_high,
    uint64_t *cursor_id, unsigned *cursor_tag, int *done)
{
	if (kl < 8) {
		char	 buf[8];
		uint64_t id;

		memset(buf, 0, sizeof buf);
		if (kl > 0)
			memcpy(buf, k, kl);
		id = hogan_key_id(buf);
		if (id >= work_gen_high) {
			*done = 1;
			return 1;
		}
		if (id > *cursor_id) {
			*cursor_id = id;
			if (cursor_tag != NULL)
				*cursor_tag = 0;
		}
	} else {
		uint64_t prefix = hogan_key_id(k);

		if (prefix >= work_gen_high) {
			*done = 1;
			return 1;
		}
		if (prefix + 1 > *cursor_id) {
			*cursor_id = prefix + 1;
			if (cursor_tag != NULL)
				*cursor_tag = 0;
		}
	}
	return 0;
}

/* Exact cf_tag_gen point lookup for the overflow scan fallback. Uses sc->ropt
 * (caching enabled) so RocksDB keeps tag_gen Bloom filters cached. Returns 1
 * on a verified id < gen, 0 on miss or fresh, and -1 on read/decode failure. */
static int hogan_reaper_tag_gen_lookup(
    struct hogan_sc *sc, const struct hg_digest *digest, uint64_t id)
{
	size_t	 vl = 0;
	char	*val = NULL, *err = NULL;
	uint64_t gen;

#ifdef HOGAN_DEBUG
	if (sc->test_tag_gen_read_fail != NULL && access(sc->test_tag_gen_read_fail, F_OK) == 0) {
		HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
		return -1;
	}
#endif
	val = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_tag_gen, (const char *)digest->bytes,
	    HG_DIGEST_LEN, &vl, &err);
	if (err != NULL) {
		rocksdb_free(err);
		if (val != NULL)
			rocksdb_free(val);
		HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
		return -1;
	}
	if (val == NULL)
		return 0;
	if (vl != 8) {
		rocksdb_free(val);
		HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
		return -1;
	}
	gen = hogan_key_id(val);
	rocksdb_free(val);
	if (gen == 0 || gen == UINT64_MAX) {
		HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
		return -1;
	}
	return id < gen ? 1 : 0;
}

static void hogan_reaper_scan_dirty(struct hogan_sc *sc, rocksdb_readoptions_t *ropt_scan,
    const struct hg_entry *work, uint64_t work_gen_high, uint64_t *cursor_id, uint64_t *stale_ids,
    unsigned *nstale, int *done, int *iter_err)
{
	rocksdb_iterator_t *it;
	char		    seek_key[8];
	char		   *err = NULL;
	unsigned	    records = 0;

	hogan_key(*cursor_id, seek_key);
	it = rocksdb_create_iterator_cf(sc->db, ropt_scan, sc->cf_fixed);
	rocksdb_iter_seek(it, seek_key, sizeof seek_key);
	for (; rocksdb_iter_valid(it) && records < HOGAN_REAPER_CHUNK && !hogan_closing(sc);
	    rocksdb_iter_next(it)) {
		const char	       *k, *v;
		size_t			kl = 0, vl = 0;
		uint64_t		id;
		struct hogan_fixed	fixed;
		const struct hg_digest *digests;
		unsigned		ndigests = 0, i;

		records++;
		k = rocksdb_iter_key(it, &kl);
		if (kl != 8) {
			if (hogan_reaper_advance_bad_key(
				k, kl, work_gen_high, cursor_id, NULL, done))
				break;
			continue;
		}
		id = hogan_key_id(k);
		if (id >= work_gen_high) {
			*done = 1;
			break;
		}
		*cursor_id = id + 1;
		v = rocksdb_iter_value(it, &vl);
		if (hogan_fixed_tags(v, vl, &fixed, &digests, &ndigests) != 0 || ndigests == 0)
			continue;
		for (i = 0; i < ndigests; i++) {
			uint64_t gen = hogan_reaper_table_get(work, &digests[i]);
			if (gen != 0 && id < gen) {
				stale_ids[(*nstale)++] = id;
				break;
			}
		}
	}
	if (!*done && !hogan_closing(sc) && !rocksdb_iter_valid(it))
		*done = 1;
	rocksdb_iter_get_error(it, &err);
	rocksdb_iter_destroy(it);
	if (err != NULL) {
		fprintf(stderr, "hogan: tag reaper cf_fixed scan failed: %s\n", err);
		rocksdb_free(err);
		*iter_err = 1;
	}
}

/* Overflow scan chunk: walks cf_fixed from (*cursor_id, *cursor_tag), collects
 * digests that do not pass the RAM tag filter, closes the cf_fixed iterator so
 * no RocksDB snapshot stays open across cf_tag_gen reads, and then runs exact
 * lookups. Tracking *cursor_tag lets a chunk stop mid-object without skipping
 * or re-checking digests, and have_skip/last_skip_id skips the rest of an
 * object as soon as one digest proves stale or fails to read. */
static void hogan_reaper_scan_overflow(struct hogan_sc *sc, rocksdb_readoptions_t *ropt_scan,
    uint64_t work_gen_high, uint64_t *cursor_id, unsigned *cursor_tag, uint64_t *stale_ids,
    unsigned *nstale, int *done, int *iter_err)
{
	struct hogan_reaper_cand cands[HOGAN_REAPER_OVF_CANDS];
	rocksdb_iterator_t	*it;
	char			 seek_key[8];
	char			*err = NULL;
	unsigned		 records = 0, ncand = 0, digests_checked = 0, j;
	uint64_t		 last_skip_id = 0;
	int			 hit_limit = 0, have_skip = 0;

	hogan_key(*cursor_id, seek_key);
	it = rocksdb_create_iterator_cf(sc->db, ropt_scan, sc->cf_fixed);
	rocksdb_iter_seek(it, seek_key, sizeof seek_key);
	for (; rocksdb_iter_valid(it) && records < HOGAN_REAPER_OVF_RECORDS &&
	    ncand < HOGAN_REAPER_OVF_CANDS && digests_checked < HOGAN_REAPER_OVF_DIGESTS &&
	    !hogan_closing(sc);
	    rocksdb_iter_next(it)) {
		const char	       *k, *v;
		size_t			kl = 0, vl = 0;
		uint64_t		id;
		struct hogan_fixed	fixed;
		const struct hg_digest *digests;
		unsigned		ndigests = 0, start_tag, i;

		records++;
		k = rocksdb_iter_key(it, &kl);
		if (kl != 8) {
			if (hogan_reaper_advance_bad_key(
				k, kl, work_gen_high, cursor_id, cursor_tag, done))
				break;
			continue;
		}
		id = hogan_key_id(k);
		if (id >= work_gen_high) {
			*done = 1;
			break;
		}
		v = rocksdb_iter_value(it, &vl);
		if (hogan_fixed_tags(v, vl, &fixed, &digests, &ndigests) != 0 || ndigests == 0) {
			*cursor_id = id + 1;
			*cursor_tag = 0;
			continue;
		}
		start_tag = (id == *cursor_id) ? *cursor_tag : 0;
		for (i = start_tag; i < ndigests; i++) {
			if (ncand == HOGAN_REAPER_OVF_CANDS ||
			    digests_checked >= HOGAN_REAPER_OVF_DIGESTS) {
				*cursor_id = id;
				*cursor_tag = i;
				hit_limit = 1;
				break;
			}
			digests_checked++;
			if (sc->tags.filter_enabled &&
			    hogan_tag_filter_query_upper_bound(&sc->tags.filter, &digests[i]) <= id)
				continue;
			cands[ncand].id = id;
			/* Copy by value: iterator is destroyed before cf_tag_gen lookups. */
			cands[ncand].digest = digests[i];
			ncand++;
		}
		if (hit_limit)
			break;
		*cursor_id = id + 1;
		*cursor_tag = 0;
	}
	if (!*done && !hit_limit && !hogan_closing(sc) && !rocksdb_iter_valid(it))
		*done = 1;
	rocksdb_iter_get_error(it, &err);
	rocksdb_iter_destroy(it);
	if (err != NULL) {
		fprintf(stderr, "hogan: tag reaper cf_fixed scan failed: %s\n", err);
		rocksdb_free(err);
		*iter_err = 1;
		return;
	}

	for (j = 0; j < ncand && !hogan_closing(sc); j++) {
		int res;

		if (have_skip && cands[j].id == last_skip_id)
			continue;
		res = hogan_reaper_tag_gen_lookup(sc, &cands[j].digest, cands[j].id);
		if (res > 0)
			stale_ids[(*nstale)++] = cands[j].id;
		if (res != 0) {
			have_skip = 1;
			last_skip_id = cands[j].id;
			if (cands[j].id == *cursor_id) {
				*cursor_id = cands[j].id + 1;
				*cursor_tag = 0;
			}
		}
	}
}

static void *hogan_reaper(struct worker *wrk, void *priv)
{
	struct hogan_sc	      *sc = priv;
	rocksdb_readoptions_t *ropt_scan;
	double		       coalesce_s = HOGAN_REAPER_COALESCE_S;
	double		       cooldown_floor = HOGAN_REAPER_COOLDOWN_MIN_S;

#ifdef HOGAN_DEBUG
	if (sc->test_reaper_delay_set) {
		coalesce_s = (double)sc->test_reaper_delay_ms / 1000.0;
		cooldown_floor = coalesce_s;
	}
#endif
	ropt_scan = rocksdb_readoptions_create();
	AN(ropt_scan);
	/* Bypass the block cache for cf_fixed scans so background sweeps do not
	 * evict hot foreground lookup blocks; cf_tag_gen lookups still use sc->ropt. */
	rocksdb_readoptions_set_fill_cache(ropt_scan, 0);

	for (;;) {
		struct hg_entry *work;
		uint64_t	 work_gen_high, cursor_id = 0;
		vtim_mono	 first_dirty;
		unsigned	 cursor_tag = 0;
		double		 pass_work_s = 0.0, cooldown_s;
		int		 work_overflow, done = 0, iter_err = 0;

		PTOK(pthread_mutex_lock(&sc->reaper.mtx));
		while (!sc->reaper.dirty && !hogan_closing(sc))
			PTOK(pthread_cond_wait(&sc->reaper.cond, &sc->reaper.mtx));
		if (hogan_closing(sc)) {
			PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
			break;
		}
		first_dirty = sc->reaper.first_dirty_t;
		PTOK(pthread_mutex_unlock(&sc->reaper.mtx));

		if (coalesce_s > 0.0 && hogan_reaper_sleep_until(sc, first_dirty + coalesce_s))
			break;

		PTOK(pthread_mutex_lock(&sc->reaper.mtx));
		if (hogan_closing(sc)) {
			PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
			break;
		}
		if (!sc->reaper.dirty) {
			PTOK(pthread_mutex_unlock(&sc->reaper.mtx));
			continue;
		}
		work = sc->reaper.pending;
		work_gen_high = sc->reaper.pending_gen_high;
		work_overflow = sc->reaper.pending_overflow;
		sc->reaper.pending = NULL;
		sc->reaper.pending_count = 0;
		sc->reaper.pending_gen_high = 0;
		sc->reaper.dirty = 0;
		sc->reaper.pending_overflow = 0;
		PTOK(pthread_mutex_unlock(&sc->reaper.mtx));

		if (work_overflow)
			HSTAT_ADD(sc, c_reaper_overflow, 1);

		while (!done && !iter_err && !hogan_closing(sc) && cursor_id < work_gen_high) {
			uint64_t  stale_ids[HOGAN_REAPER_CHUNK];
			unsigned  nstale = 0;
			vtim_mono t0;
			double	  work_s;

#ifdef HOGAN_DEBUG
			hogan_reaper_test_gate(sc);
			if (hogan_closing(sc))
				break;
#endif
			t0 = VTIM_mono();
			if (work_overflow)
				hogan_reaper_scan_overflow(sc, ropt_scan, work_gen_high, &cursor_id,
				    &cursor_tag, stale_ids, &nstale, &done, &iter_err);
			else
				hogan_reaper_scan_dirty(sc, ropt_scan, work, work_gen_high,
				    &cursor_id, stale_ids, &nstale, &done, &iter_err);
			work_s = VTIM_mono() - t0;
			if (work_s < 0.0)
				work_s = 0.0;
			if (iter_err || hogan_closing(sc))
				break;
			if (nstale > 0) {
				unsigned i;
				double	 kill_s;

				if (hogan_reaper_backlog_wait(sc))
					break;
				t0 = VTIM_mono();
				for (i = 0; i < nstale && !hogan_closing(sc); i++) {
					struct objcore *oc;

					oc = hogan_reg_ref(sc, stale_ids[i]);
					if (oc == NULL)
						continue;
					HSH_Kill(oc);
					HSTAT_ADD(sc, c_reaper_killed, 1);
					(void)HSH_DerefObjCore(wrk, &oc);
				}
				kill_s = VTIM_mono() - t0;
				if (kill_s > 0.0)
					work_s += kill_s;
			}
			pass_work_s += work_s;
			/* Sleep 3x work_s between chunks to cap active scan duty at <= 25%. */
			if (!done && !hogan_closing(sc) && cursor_id < work_gen_high &&
			    work_s > 0.0) {
				if (hogan_reaper_sleep_until(sc, VTIM_mono() + 3.0 * work_s))
					break;
			}
		}

		free(work);
		if (hogan_closing(sc))
			break;
		if (!iter_err)
			HSTAT_ADD(sc, c_reaper_pass, 1);
		Pool_Sumstat(wrk);

		/* Sleep at least 16x pass work (~6% long-term duty) and >= cooldown_floor. */
		cooldown_s = 16.0 * pass_work_s;
		if (cooldown_s < cooldown_floor)
			cooldown_s = cooldown_floor;
		if (cooldown_s > 0.0 && hogan_reaper_sleep_until(sc, VTIM_mono() + cooldown_s))
			break;
	}

	rocksdb_readoptions_destroy(ropt_scan);
	return NULL;
}
