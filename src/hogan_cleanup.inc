/* SPDX-License-Identifier: BSD-2-Clause */
/* Included after the writer helpers. The tag index is derived data, so this
 * worker can repair memberships left behind by an interrupted object delete. */
#define HOGAN_TAG_CLEANUP_BATCH 256
#define HOGAN_TAG_CLEANUP_PAUSE_US 100000
#define HOGAN_TAG_CLEANUP_ACTIVE_PAUSE_US 1000
#define HOGAN_TAG_CLEANUP_BACKOFF_MAX_US 1000000

struct hogan_tag_cleanup_run {
	struct hogan_sc *sc;
	rocksdb_readoptions_t *ro;
	unsigned scanned;
	unsigned deleted;
	char *err;
};

static int
hogan_tag_cleanup_live(uint64_t id, void *priv)
{
	struct hogan_tag_cleanup_run *run = priv;
	char key[8], *value, *err = NULL;
	size_t len;

	run->scanned++;
	hogan_key(id, key);
	value = rocksdb_get_cf(run->sc->db, run->ro, run->sc->cf_meta, key,
	    sizeof key, &len, &err);
	if (err != NULL) {
		run->err = err;
		return (-1);
	}
	if (value != NULL) {
		rocksdb_free(value);
		return (1);
	}
	run->deleted++;
	return (0);
}

/* A timed condition wait keeps shutdown prompt while preventing a damaged
 * index from monopolising a background worker or RocksDB's write group. It
 * runs to its deadline whatever else signals, so the pause between batches
 * still paces a sweep, and deletes committed within the pause before a sweep
 * share it. */
static int
hogan_tag_cleanup_wait(struct hogan_sc *sc, unsigned pause)
{
	struct timespec deadline;
	int r;

	AZ(clock_gettime(CLOCK_REALTIME, &deadline));
	deadline.tv_sec += pause / 1000000;
	deadline.tv_nsec += (long)(pause % 1000000) * 1000;
	if (deadline.tv_nsec >= 1000000000) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000;
	}
	PTOK(pthread_mutex_lock(&sc->tag_cleanup_mtx));
	while (!sc->tag_cleanup_stop) {
		r = pthread_cond_timedwait(&sc->tag_cleanup_cond,
		    &sc->tag_cleanup_mtx, &deadline);
		if (r == ETIMEDOUT)
			break;
		PTOK(r);
	}
	r = sc->tag_cleanup_stop;
	PTOK(pthread_mutex_unlock(&sc->tag_cleanup_mtx));
	return (r);
}

static uint64_t
hogan_tag_cleanup_gen(struct hogan_sc *sc)
{
	uint64_t gen;

	PTOK(pthread_mutex_lock(&sc->tag_cleanup_mtx));
	gen = sc->tag_cleanup_gen;
	PTOK(pthread_mutex_unlock(&sc->tag_cleanup_mtx));
	return (gen);
}

#ifdef HOGAN_DEBUG
/* hogan_test_gate(), except that close does not wait for the file to go.
 * Returns whether the worker is stopping. */
static int
hogan_tag_cleanup_gate(struct hogan_sc *sc, const char *path)
{
	char held[PATH_MAX];
	int fd, l;

	if (path == NULL || access(path, F_OK) != 0)
		return (0);
	l = snprintf(held, sizeof held, "%s.held", path);
	assert(l > 0 && (size_t)l < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	while (access(path, F_OK) == 0)
		if (hogan_tag_cleanup_wait(sc,
		    HOGAN_TAG_CLEANUP_ACTIVE_PAUSE_US * 10))
			return (1);
	return (0);
}
#endif

/* Cleanup writes must not share the writer's failure state: close joins this
 * thread before setting q_stop. The bounded batch is retried until it lands
 * or this worker is explicitly stopped. */
static int
hogan_tag_cleanup_write(struct hogan_sc *sc, rocksdb_writebatch_t *wb)
{
	char *err;
	unsigned pause = 1000;
	size_t bytes;

	for (;;) {
		err = NULL;
		rocksdb_write(sc->db, sc->wopt, wb, &err);
		if (err == NULL) {
			(void)rocksdb_writebatch_data(wb, &bytes);
			__atomic_add_fetch(&sc->disk_written, (uint64_t)bytes,
			    __ATOMIC_RELEASE);
			return (0);
		}
		HSTAT_ADD(sc, c_write_fail, 1);
		fprintf(stderr, "hogan: tag cleanup write failed, retrying: %s\n",
		    err);
		rocksdb_free(err);
		if (hogan_tag_cleanup_wait(sc, pause)) {
			HSTAT_ADD(sc, c_tag_cleanup_error, 1);
			return (-1);
		}
		if (pause < HOGAN_TAG_CLEANUP_BACKOFF_MAX_US) {
			pause *= 2;
			if (pause > HOGAN_TAG_CLEANUP_BACKOFF_MAX_US)
				pause = HOGAN_TAG_CLEANUP_BACKOFF_MAX_US;
		}
	}
}

/* Ids taken off the ring, sorted so that an id queued twice, by a tag purge
 * and then by the object's free, is collected once per batch. */
struct hogan_tag_cleanup_ids {
	uint64_t	id[HOGAN_TAG_CLEANUP_BATCH];
	unsigned	n;
	unsigned	next;
};

static int
hogan_tag_cleanup_idcmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

/* Under tag_cleanup_mtx. */
static void
hogan_tag_cleanup_take(struct hogan_sc *sc, struct hogan_tag_cleanup_ids *q)
{

	q->n = q->next = 0;
	while (q->n < HOGAN_TAG_CLEANUP_BATCH && sc->tag_cleanup_ring_len > 0) {
		q->id[q->n++] = sc->tag_cleanup_ring[sc->tag_cleanup_ring_head];
		sc->tag_cleanup_ring_head = (sc->tag_cleanup_ring_head + 1) %
		    sc->tag_cleanup_ring_size;
		sc->tag_cleanup_ring_len--;
	}
	__atomic_store_n(&sc->stats->g_tag_cleanup_queue,
	    sc->tag_cleanup_ring_len, __ATOMIC_RELAXED);
}

static void
hogan_tag_cleanup_sort(struct hogan_tag_cleanup_ids *q)
{
	unsigned u, n;

	if (q->n < 2)
		return;
	qsort(q->id, q->n, sizeof q->id[0], hogan_tag_cleanup_idcmp);
	for (u = n = 1; u < q->n; u++)
		if (q->id[u] != q->id[n - 1])
			q->id[n++] = q->id[u];
	q->n = n;
}

/* One bounded write for queued ids. The ids were taken off the ring before
 * this snapshot, and each was queued after its metadata delete committed, so
 * the snapshot shows that delete: absent metadata here is the same proof the
 * sweep uses. An id whose metadata is present was not stale and is dropped.
 * An id with more memberships than the batch allows stays first in line; the
 * next snapshot no longer shows the ones removed here. Returns 0, -1 after a
 * read error, having dropped the ids, or -2 when stopping. */
static int
hogan_tag_cleanup_ids(struct hogan_sc *sc, struct hogan_tag_cleanup_ids *q)
{
	struct hogan_tag_cleanup_run run;
	const rocksdb_snapshot_t *snapshot;
	rocksdb_writebatch_t *wb;
	size_t budget = HOGAN_TAG_CLEANUP_BATCH, n, removed = 0;
	unsigned done = 0;
	uint64_t id;
	char *err = NULL;
	int r, rc = 0;

	memset(&run, 0, sizeof run);
	run.sc = sc;
	snapshot = rocksdb_create_snapshot(sc->db);
	run.ro = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(run.ro, snapshot);
	wb = rocksdb_writebatch_create();
	while (q->next < q->n && budget > 0) {
		id = q->id[q->next];
#ifdef HOGAN_DEBUG
		if (sc->test_tag_cleanup_read_fail != NULL &&
		    access(sc->test_tag_cleanup_read_fail, F_OK) == 0) {
			fprintf(stderr, "hogan: tag cleanup read failed "
			    "(test_tag_cleanup_read_fail)\n");
			rc = -1;
			break;
		}
#endif
		r = hogan_tag_cleanup_live(id, &run);
		if (r < 0) {
			fprintf(stderr, "hogan: tag cleanup metadata read: %s\n",
			    run.err);
			rocksdb_free(run.err);
			rc = -1;
			break;
		}
		if (r == 0) {
			r = hogan_tags_collect_id(sc->tags, snapshot, wb, id,
			    budget, &n, &err);
			if (r < 0) {
				fprintf(stderr, "hogan: tag cleanup reverse "
				    "index: %s\n", err != NULL ? err : "bad key");
				if (err != NULL)
					rocksdb_free(err);
				rc = -1;
				break;
			}
			budget -= n;
			removed += n;
			if (r > 0)
				break;
		}
		q->next++;
		done++;
	}
	rocksdb_readoptions_destroy(run.ro);
	rocksdb_release_snapshot(sc->db, snapshot);
	if (rc < 0) {
		/* Nothing from this batch is written, so a read failure cannot
		 * turn an unexamined membership into a deletion. */
		q->n = q->next = 0;
		HSTAT_ADD(sc, c_tag_cleanup_error, 1);
	} else if (removed > 0) {
		if (hogan_tag_cleanup_write(sc, wb) != 0)
			rc = -2;
		else
			HSTAT_ADD(sc, c_tag_cleanup_delete, removed);
	}
	rocksdb_writebatch_destroy(wb);
	HSTAT_ADD(sc, c_tag_cleanup_ids, done);
	__atomic_store_n(&sc->stats->g_tag_cleanup_inflight,
	    q->n - q->next, __ATOMIC_RELAXED);
	return (rc);
}

/* One bounded batch of a sweep over every membership. Returns 1 when more
 * remain, 0 when the sweep is complete, -1 after a read error, with the
 * cursor rewound, or -2 when stopping. */
static int
hogan_tag_cleanup_sweep(struct hogan_sc *sc, struct hogan_tag_cursor *cursor)
{
	struct hogan_tag_cleanup_run run;
	const rocksdb_snapshot_t *snapshot;
	rocksdb_writebatch_t *wb;
	char *err = NULL;
	int rc;

	memset(&run, 0, sizeof run);
	run.sc = sc;
	snapshot = rocksdb_create_snapshot(sc->db);
	run.ro = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(run.ro, snapshot);
	wb = rocksdb_writebatch_create();
	rc = hogan_tags_collect(sc->tags, sc->ropt, snapshot, wb,
	    HOGAN_TAG_CLEANUP_BATCH, cursor, hogan_tag_cleanup_live, &run, &err);
	HSTAT_ADD(sc, c_tag_cleanup_scan, run.scanned);
	HSTAT_ADD(sc, g_tag_cleanup_progress, run.scanned);
	rocksdb_readoptions_destroy(run.ro);
	rocksdb_release_snapshot(sc->db, snapshot);
	if (run.err != NULL) {
		fprintf(stderr, "hogan: tag cleanup metadata read: %s\n",
		    run.err);
		rocksdb_free(run.err);
		rc = -1;
	}
	if (err != NULL) {
		fprintf(stderr, "hogan: tag cleanup scan: %s\n", err);
		rocksdb_free(err);
		rc = -1;
	}
	if (rc < 0) {
		HSTAT_ADD(sc, c_tag_cleanup_error, 1);
		/* The batch is discarded and the cursor is rewound, so a read
		 * failure cannot turn an unexamined membership into a deletion. */
		rocksdb_writebatch_destroy(wb);
		hogan_tag_cursor_fini(cursor);
		return (-1);
	}
	if (run.deleted != 0) {
		/* A tag key enters RocksDB in the same committed batch as its
		 * metadata. Therefore metadata absent in this exact snapshot
		 * proves the id is dead. Durable ids never recur, and a queued
		 * save has neither record in this snapshot, so this independent
		 * bounded write cannot delete a live membership. */
		if (hogan_tag_cleanup_write(sc, wb) != 0) {
			fprintf(stderr, "hogan: tag cleanup stopping with %u "
			    "stale memberships pending\n", run.deleted);
			rocksdb_writebatch_destroy(wb);
			return (-2);
		}
		HSTAT_ADD(sc, c_tag_cleanup_delete, run.deleted);
	}
	rocksdb_writebatch_destroy(wb);
	if (rc == 0)
		hogan_tag_cursor_fini(cursor);
	return (rc);
}

/* A deleted id's memberships are removed through its reverse entries, so
 * cleanup costs follow deletes rather than the size of the index. The full
 * sweep remains for what the ring cannot carry: the first pass after the
 * loader (its own deletes, range deletes, and memberships an earlier process
 * left behind), ids the ring had no room for, and ids whose reads failed.
 *
 * A sweep request counted before a sweep reads gen is covered by that sweep:
 * every snapshot of the sweep is taken after the read, so after the delete.
 * One counted later leaves gen different from the value the sweep read, so
 * another sweep follows. The worker sleeps only with the ring empty and gen
 * unchanged since its last complete sweep began, both checked under the
 * mutex that every producer takes, so no wake is lost. */
static void *
hogan_tag_cleanup(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc = priv;
	struct hogan_tag_cursor cursor = {0};
	struct hogan_tag_cleanup_ids q;
	uint64_t sweep_gen = 0, swept_gen = 0;
	int sweep = 1, stop, taken, rc;

	(void)wrk;
	q.n = q.next = 0;
	while (!__atomic_load_n(&sc->tag_load_ready, __ATOMIC_ACQUIRE))
		if (hogan_tag_cleanup_wait(sc, HOGAN_TAG_CLEANUP_PAUSE_US))
			goto done;
	for (;;) {
		taken = 0;
		PTOK(pthread_mutex_lock(&sc->tag_cleanup_mtx));
		for (;;) {
			stop = sc->tag_cleanup_stop;
			if (stop)
				break;
			/* Before the batch's snapshot. */
			if (q.next == q.n) {
				hogan_tag_cleanup_take(sc, &q);
				taken = q.n > 0;
				__atomic_store_n(&sc->stats->g_tag_cleanup_inflight,
				    q.n - q.next, __ATOMIC_RELAXED);
			}
			if (sc->tag_cleanup_gen != swept_gen)
				sweep = 1;
			if (q.next < q.n || sweep)
				break;
			sc->tag_cleanup_idle = 1;
			PTOK(pthread_cond_wait(&sc->tag_cleanup_cond,
			    &sc->tag_cleanup_mtx));
			sc->tag_cleanup_idle = 0;
		}
		PTOK(pthread_mutex_unlock(&sc->tag_cleanup_mtx));
		if (stop)
			break;
		if (taken)
			hogan_tag_cleanup_sort(&q);
		if (q.next < q.n) {
#ifdef HOGAN_DEBUG
			if (hogan_tag_cleanup_gate(sc, sc->test_tag_cleanup_gate))
				break;
#endif
			rc = hogan_tag_cleanup_ids(sc, &q);
			if (rc == -2)
				break;
			if (rc < 0)
				hogan_tag_cleanup_sweep_request(sc);
		}
		if (sweep) {
			if (cursor.key == NULL) {
				/* Requests made within this pause share the
				 * sweep. */
				if (hogan_tag_cleanup_wait(sc,
				    HOGAN_TAG_CLEANUP_PAUSE_US))
					break;
				/* Before the sweep's first snapshot. */
				sweep_gen = hogan_tag_cleanup_gen(sc);
				__atomic_store_n(&sc->stats->g_tag_cleanup_active, 1,
				    __ATOMIC_RELAXED);
				__atomic_store_n(&sc->stats->g_tag_cleanup_progress, 0,
				    __ATOMIC_RELAXED);
			}
			rc = hogan_tag_cleanup_sweep(sc, &cursor);
			if (rc == -2)
				break;
			if (rc == 0) {
#ifdef HOGAN_DEBUG
				if (hogan_tag_cleanup_gate(sc,
				    sc->test_tag_sweep_gate))
					break;
#endif
				swept_gen = sweep_gen;
				sweep = 0;
				__atomic_store_n(&sc->stats->g_tag_cleanup_covered,
				    swept_gen, __ATOMIC_RELAXED);
				__atomic_store_n(&sc->stats->g_tag_cleanup_active, 0,
				    __ATOMIC_RELAXED);
				HSTAT_ADD(sc, c_tag_cleanup_sweep, 1);
				continue;
			}
		}
		/* Paces a backlog of ids or a sweep, and lets ids that arrive
		 * meanwhile share the next batch. */
		if (hogan_tag_cleanup_wait(sc, HOGAN_TAG_CLEANUP_ACTIVE_PAUSE_US))
			break;
	}
done:
	__atomic_store_n(&sc->stats->g_tag_cleanup_active, 0,
	    __ATOMIC_RELAXED);
	hogan_tag_cursor_fini(&cursor);
	return (NULL);
}
