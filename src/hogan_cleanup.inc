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
 * index from monopolising a background worker or RocksDB's write group. */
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
	if (!sc->tag_cleanup_stop) {
		r = pthread_cond_timedwait(&sc->tag_cleanup_cond,
		    &sc->tag_cleanup_mtx, &deadline);
		if (r != 0 && r != ETIMEDOUT)
			PTOK(r);
	}
	r = sc->tag_cleanup_stop;
	PTOK(pthread_mutex_unlock(&sc->tag_cleanup_mtx));
	return (r);
}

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
		if (hogan_tag_cleanup_wait(sc, pause))
			return (-1);
		if (pause < HOGAN_TAG_CLEANUP_BACKOFF_MAX_US) {
			pause *= 2;
			if (pause > HOGAN_TAG_CLEANUP_BACKOFF_MAX_US)
				pause = HOGAN_TAG_CLEANUP_BACKOFF_MAX_US;
		}
	}
}

static void *
hogan_tag_cleanup(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc = priv;
	struct hogan_tag_cursor cursor = {0};
	struct hogan_tag_cleanup_run run;
	const rocksdb_snapshot_t *snapshot;
	rocksdb_writebatch_t *wb;
	char *err;
	unsigned pause = HOGAN_TAG_CLEANUP_PAUSE_US;
	int rc;

	(void)wrk;
	for (;;) {
		if (hogan_tag_cleanup_wait(sc, pause))
			break;
		if (!__atomic_load_n(&sc->tag_load_ready, __ATOMIC_ACQUIRE)) {
			pause = HOGAN_TAG_CLEANUP_PAUSE_US;
			continue;
		}
		memset(&run, 0, sizeof run);
		run.sc = sc;
		snapshot = rocksdb_create_snapshot(sc->db);
		run.ro = rocksdb_readoptions_create();
		rocksdb_readoptions_set_snapshot(run.ro, snapshot);
		wb = rocksdb_writebatch_create();
		err = NULL;
		rc = hogan_tags_collect(sc->tags, sc->ropt, snapshot, wb,
		    HOGAN_TAG_CLEANUP_BATCH, &cursor, hogan_tag_cleanup_live, &run,
		    &err);
		HSTAT_ADD(sc, c_tag_cleanup_scan, run.scanned);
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
			/* The batch is discarded and the cursor is rewound, so a read
			 * failure cannot turn an unexamined membership into a deletion. */
			rocksdb_writebatch_destroy(wb);
			hogan_tag_cursor_fini(&cursor);
			pause = HOGAN_TAG_CLEANUP_PAUSE_US;
			continue;
		}
		if (run.deleted != 0) {
			/* A tag key enters RocksDB in the same committed batch as its
			 * metadata. Therefore metadata absent in this exact snapshot
			 * proves the id is dead. Durable ids never recur, and a queued
			 * save has neither record in this snapshot, so this independent
			 * bounded write cannot delete a live membership. */
			if (hogan_tag_cleanup_write(sc, wb) == 0)
				HSTAT_ADD(sc, c_tag_cleanup_delete, run.deleted);
			else {
				fprintf(stderr, "hogan: tag cleanup stopping with %u "
				    "stale memberships pending\n", run.deleted);
				hogan_tag_cursor_fini(&cursor);
			}
		}
		rocksdb_writebatch_destroy(wb);
		if (rc == 0) {
			hogan_tag_cursor_fini(&cursor);
			pause = HOGAN_TAG_CLEANUP_PAUSE_US;
		} else
			pause = HOGAN_TAG_CLEANUP_ACTIVE_PAUSE_US;
	}
	hogan_tag_cursor_fini(&cursor);
	return (NULL);
}
