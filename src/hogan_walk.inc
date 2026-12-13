/* SPDX-License-Identifier: BSD-2-Clause */
/* The walker: one thread for each store with tags= that from time to time
 * makes a pass over the store. A pass reads every saved tag record in
 * fixed and every tag set still queued for saving, compares their tags
 * with the purge history, and with walk=count and walk=on then looks at
 * each history entry to see whether any object the pass found still needs
 * it. With walk=count it only counts: it takes no reference, kills
 * nothing, removes no entry and writes nothing. With walk=kill it kills
 * the objects it finds stale, as a hit check would, and does not look at
 * the history at all, since it would remove nothing; it writes nothing
 * itself, and the records of a killed object are deleted by
 * hogan_objfree() once its last reference is gone, as after any kill.
 * With walk=on it kills too, and also retires the entries no object needs
 * any more: removes them from tag_gen and from the history in RAM.
 *
 * A pass begins in one hold of tag_order_mtx, in which it notes the cut,
 * the next ID to be drawn, takes a RocksDB snapshot and looks at the
 * queued tag sets. The writer drops a queued set only once the batch with
 * its save is written, and only under tag_order_mtx, so an object whose
 * tags were accepted before the cut is in the snapshot or in a queued set,
 * and cannot be in neither.
 *
 * Retirement. An entry (tag, generation) goes only if the generation is
 * below the cut, the pass found no object that carries the tag below the
 * generation and could look at everything, no running fetch holds a
 * reservation below the generation, and it is not the newest entry, which
 * hogan_db_open() requires. Those are hogan_walk_verdict(). Before the
 * first entry goes, the writer has written everything queued before the
 * pass began (its fence) and, with wal=1, the write-ahead log has been
 * synced: a freed object whose save was in a batch not yet written when
 * the pass began, and whose queued set hogan_objfree() had already
 * dropped, is in neither place the pass looks, but its delete was queued
 * before that drop, so ahead of the fence, and is written before the
 * entry that covers its object is removed. The removal itself need not be
 * synced: if a crash loses it, the entry is back, which is safe. With
 * wal=0 neither reaches disk before the stop's flush, which writes both,
 * and a crash empties the store.
 *
 * Locks. The walker holds one of tag_order_mtx, tag_view_mtx, q_mtx and a
 * registry shard's mutex at a time, but for q_mtx and tag_view_mtx inside
 * tag_order_mtx, and oh->mtx inside the shard's mutex in hogan_reg_ref().
 * Each hold of tag_order_mtx in which it may change the history, in
 * hogan_walk_run() and hogan_walk_fit(), is inside one of tag_change_mtx
 * (see struct hogan_sc).
 * It writes removals holding tag_order_mtx so that no reservation or tag
 * registration comes between the decision and the removal. Purges instead
 * release that lock after publishing their conservative RAM view, while
 * tag_change_mtx excludes retirement until their synced write finishes.
 * It calls HSH_Kill() and
 * HSH_DerefObjCore() holding none of them: those take oh->mtx, a ban event
 * can take a meta stripe and q_mtx under oh->mtx, publication can reach
 * tag_view_mtx under it, and the last dereference runs hogan_objfree(),
 * which takes a shard's mutex, the tag locks, q_mtx and res_mtx itself,
 * and waits while the writer copies the object into a batch. */

/* Records read between two holds of tag_view_mtx. */
#define HOGAN_WALK_GROUP	256
/* History slots looked at in one hold of tag_order_mtx. */
#define HOGAN_WALK_RUN		4096
/* The most history entries removed in one hold of tag_order_mtx, and so in
 * one write. The write takes most of the hold, 1 to 2 µs an entry: a hold
 * that removed a full run of a dense history lasted 2 to 5 ms. */
#define HOGAN_WALK_RETIRE	512
/* After each group the scan sleeps this many times as long as the group
 * took, so that it takes about a quarter of a core and of the reads; the
 * look at the history pauses as long after a hold of tag_order_mtx that
 * another thread waited for. */
#define HOGAN_WALK_PACE		3
/* The gap after a pass is at least this many times its active duration,
 * excluding deliberate scan sleeps, writer/expiry waits, and the waits or
 * yields inside history review, so slow scans take about 5% of the time. */
#define HOGAN_WALK_SLOW		20
/* A pass due only to confirm the one before waits up to this many times
 * the usual gap. */
#define HOGAN_WALK_BACKOFF_MAX	16
/* With walk=on, the longest gap while the history is more than half full
 * and passes make room; see hogan_walk_next(). */
#define HOGAN_WALK_FULL_WAIT	1.0
#define HOGAN_WALK_SET_MIN	64
/* Seconds a pass may pause its kills and wait for its fence in all before
 * it gives up. While it pauses its kills it holds its snapshot, which pins
 * old versions and files; the fence wait comes after the snapshot is
 * released and shares the limit so that every pass ends in bounded time. */
#define HOGAN_WALK_WAIT		30.0
/* One look at the backlogs or the fence to the next, while waiting. */
#define HOGAN_WALK_NAP		0.01
/* The most IDs test_walk_kill_id names to one pass. */
#define HOGAN_WALK_TEST_IDS	16
/* Seconds between two tries of the entries a running fetch held back. */
#define HOGAN_WALK_RETRY	1.0

/* The tags a pass has found still carried by an object below their
 * generation. Open addressing over digests, which are hashes already. */
struct hogan_walk_set {
	struct hg_digest	*slot;
	uint8_t			*used;
	size_t			size;	/* a power of two */
	size_t			count;
	size_t			max;
};

struct hogan_walk_rec {
	uint64_t		id;
	size_t			first;	/* in hogan_walk.dig */
	unsigned		n;
};

/* A history entry as the walker saw it. */
struct hogan_walk_entry {
	struct hg_digest	d;
	uint64_t		generation;
};

struct hogan_walk {
	struct hogan_sc		*sc;
	struct worker		*wrk;
	struct hogan_walk_set	set;
	/* One group of records, copied out of the iterator so that no
	 * RocksDB call is made under tag_view_mtx. */
	struct hogan_walk_rec	rec[HOGAN_WALK_GROUP];
	uint64_t		stale_id[HOGAN_WALK_GROUP];
	struct hg_digest	*dig;
	size_t			dig_size;
	/* Stale objects found in queued tag sets, copied out in the start's
	 * hold of tag_order_mtx and killed after it. HOGAN_WALK_QUEUED_MAX
	 * are allocated; at most qid_max are used. */
	uint64_t		*qid;
	size_t			nqid;
	size_t			qid_max;
	/* walk=on: unsynced, see the top of this file. */
	rocksdb_writeoptions_t	*wopt;
	/* The number of this walker's last fence. */
	uint64_t		fence;
	/* The entries one hold of tag_order_mtx retires, HOGAN_WALK_RETIRE
	 * of them allocated. */
	struct hogan_walk_entry	*ret;
	size_t			nret;
	/* Entries the last pass kept only for a running fetch, tried again
	 * by hogan_walk_retry() until they go or the next pass begins. A try
	 * looks at held[held_next] onwards and moves those it keeps down to
	 * held[held_keep]. */
	struct hogan_walk_entry	*held;
	size_t			nheld;
	size_t			held_size;
	size_t			held_next;
	size_t			held_keep;
	vtim_mono		retry_t;

	/* The pass under way. */
	uint64_t		cut;
	/* The pass cannot show that any tag is no longer carried. */
	int			clears_nothing;
	/* It was cut short, and does not look at the history, or stopped
	 * retiring. */
	int			stopped;
	const char		*why;
	/* For a reason an operator should see, logged as an error. */
	int			error;
#ifdef HOGAN_DEBUG
	int			iter_failed;
#endif
	uint64_t		scanned;
	uint64_t		tagged;
	uint64_t		stale;
	uint64_t		stale_floor;
	uint64_t		stale_queued;
	uint64_t		queued_left;
	uint64_t		resolved;
	uint64_t		unresolved;
	uint64_t		killed;
	/* Kills tried, numbering the kill.<n> pause points. */
	uint64_t		kills;
	/* Seconds paused for the backlogs and waited for the fence. */
	double			waited;
	/* Seconds deliberately slept between fixed-record scan groups. */
	double			scan_slept;
	uint64_t		would_retire;
	uint64_t		held_fetch;
	uint64_t		held_left;
	uint64_t		retired;
	uint64_t		read_bytes;
	uint64_t		start_us;
	uint64_t		view_max_us;
	/* History entries looked at; see hogan_walk_run(). */
	uint64_t		seen;
	/* hg_map_rebuilds() when the look last began from the start. */
	uint64_t		rebuilds;
	/* The look at the history: its holds of tag_order_mtx, and its
	 * pauses for threads that waited for it. */
	double			hold;	/* s, the last one */
	uint64_t		order_max_us;
	uint64_t		history_us;
	uint64_t		history_held_us;
	uint64_t		history_paused_us;

	/* From one pass to the next; see hogan_walk_next(). */
	vtim_mono		last_end;
	double			last_len;
	double			last_work;
	uint64_t		last_cut;
	/* The history was more than half full when the last pass ended. */
	int			last_full;
	/* A later full pass must cover work this pass could not finish. The
	 * delayed fetch retry covers entries it remembers; an overflow needs a
	 * new snapshot, because those entries were deliberately not retained. */
	int			confirm;
	unsigned		backoff;
};

enum hogan_walk_verdict {
	HWV_KEEP,
	HWV_HELD_FETCH,
	HWV_RETIRE,
};

/* Returns non-zero once the store is closing. */
static int
hogan_walk_sleep(struct hogan_sc *sc, double s)
{
	struct timespec dl;
	int r;

	if (s < 0)
		s = 0;
	AZ(clock_gettime(CLOCK_MONOTONIC, &dl));
	dl.tv_sec += (time_t)s;
	dl.tv_nsec += (long)((s - (double)(time_t)s) * 1e9);
	if (dl.tv_nsec >= 1000000000L) {
		dl.tv_sec++;
		dl.tv_nsec -= 1000000000L;
	}
	PTOK(pthread_mutex_lock(&sc->walk_mtx));
	while (!hogan_closing(sc)) {
		r = pthread_cond_timedwait(&sc->walk_cond, &sc->walk_mtx, &dl);
		if (r == ETIMEDOUT)
			break;
		PTOK(r);
	}
	PTOK(pthread_mutex_unlock(&sc->walk_mtx));
	return (hogan_closing(sc));
}

#ifdef HOGAN_DEBUG
/* Wait while <test_walk_gate>/<point> exists, after creating
 * <point>.held. A stop ends the wait, as it ends the loader's. */
static void
hogan_walk_gate(const struct hogan_sc *sc, const char *point)
{
	char path[PATH_MAX], held[PATH_MAX];
	int fd, l;

	if (sc->test_walk_gate == NULL)
		return;
	l = snprintf(path, sizeof path, "%s/%s", sc->test_walk_gate, point);
	assert(l > 0 && (size_t)l < sizeof path);
	if (access(path, F_OK) != 0)
		return;
	l = snprintf(held, sizeof held, "%s.held", path);
	assert(l > 0 && (size_t)l < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	while (!hogan_closing(sc) && access(path, F_OK) == 0)
		(void)usleep(10000);
}

/* Before the n-th kill of a pass: the point kill holds every kill, and
 * kill.<n> only that one, so that a test can let earlier kills through
 * without a race. */
static void
hogan_walk_gate_kill(const struct hogan_sc *sc, uint64_t n)
{
	char point[32];
	int l;

	hogan_walk_gate(sc, "kill");
	l = snprintf(point, sizeof point, "kill.%ju", (uintmax_t)n);
	assert(l > 0 && (size_t)l < sizeof point);
	hogan_walk_gate(sc, point);
}
#define HOGAN_WALK_GATE(sc, point)	hogan_walk_gate(sc, point)
#define HOGAN_WALK_GATE_KILL(sc, n)	hogan_walk_gate_kill(sc, n)
#else
#define HOGAN_WALK_GATE(sc, point)	((void)0)
#define HOGAN_WALK_GATE_KILL(sc, n)	((void)0)
#endif

static void v_printflike_(3, 4)
hogan_walk_log(const struct hogan_walk *w, enum VSL_tag_e tag,
    const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	hogan_vlog(w->wrk, tag, fmt, ap);
	va_end(ap);
}

/* Replaces the arrays only once both new ones are allocated. */
static int
hogan_walk_set_size(struct hogan_walk_set *s, size_t size)
{
	struct hg_digest *slot;
	uint8_t *used;

	slot = calloc(size, sizeof *slot);
	used = calloc(size, 1);
	if (slot == NULL || used == NULL) {
		free(slot);
		free(used);
		return (0);
	}
	free(s->slot);
	free(s->used);
	s->slot = slot;
	s->used = used;
	s->size = size;
	s->count = 0;
	return (1);
}

static size_t
hogan_walk_set_find(const struct hogan_walk_set *s, const struct hg_digest *d,
    int *found)
{
	uint64_t h;
	size_t i;

	memcpy(&h, d->bytes, sizeof h);
	for (i = h & (s->size - 1); s->used[i]; i = (i + 1) & (s->size - 1))
		if (!memcmp(&s->slot[i], d, sizeof *d)) {
			*found = 1;
			return (i);
		}
	*found = 0;
	return (i);
}

static int
hogan_walk_set_has(const struct hogan_walk_set *s, const struct hg_digest *d)
{
	int found;

	(void)hogan_walk_set_find(s, d, &found);
	return (found);
}

static int
hogan_walk_set_grow(struct hogan_walk_set *s)
{
	struct hogan_walk_set n;
	size_t i, pos;
	int found;

	memset(&n, 0, sizeof n);
	if (!hogan_walk_set_size(&n, s->size * 2))
		return (0);
	for (i = 0; i < s->size; i++) {
		if (!s->used[i])
			continue;
		pos = hogan_walk_set_find(&n, &s->slot[i], &found);
		n.slot[pos] = s->slot[i];
		n.used[pos] = 1;
	}
	free(s->slot);
	free(s->used);
	s->slot = n.slot;
	s->used = n.used;
	s->size = n.size;
	return (1);
}

/* Returns 0 when the set is full or cannot grow: the tag is then not
 * recorded, and the caller must make the pass clear nothing. */
static int
hogan_walk_set_add(struct hogan_walk_set *s, const struct hg_digest *d)
{
	size_t pos;
	int found;

	pos = hogan_walk_set_find(s, d, &found);
	if (found)
		return (1);
	if (s->count == s->max)
		return (0);
	if ((s->count + 1) * 4 > s->size * 3) {
		if (!hogan_walk_set_grow(s))
			return (0);
		pos = hogan_walk_set_find(s, d, &found);
	}
	s->slot[pos] = *d;
	s->used[pos] = 1;
	s->count++;
	return (1);
}

static void
hogan_walk_set_reset(struct hogan_walk_set *s)
{

	/* A broad purge can grow the set to 2.2M; give that back. */
	if (s->size > HOGAN_WALK_SET_MIN &&
	    hogan_walk_set_size(s, HOGAN_WALK_SET_MIN))
		return;
	memset(s->used, 0, s->size);
	s->count = 0;
}

/* The first reason is the one logged. A reason that is not an error is one
 * the operator learns of otherwise, such as the store closing. */
static void
hogan_walk_spoil(struct hogan_walk *w, const char *why, int error)
{

	w->clears_nothing = 1;
	if (error)
		w->error = 1;
	if (w->why == NULL)
		w->why = why;
}

static void
hogan_walk_stop(struct hogan_walk *w, const char *why, int error)
{

	w->stopped = 1;
	hogan_walk_spoil(w, why, error);
}

static int
hogan_walk_room(struct hogan_walk *w, size_t need)
{
	struct hg_digest *dig;
	size_t size;

	if (need <= w->dig_size)
		return (1);
	for (size = w->dig_size; size < need; size *= 2)
		continue;
	dig = realloc(w->dig, size * sizeof *dig);
	if (dig == NULL)
		return (0);
	w->dig = dig;
	w->dig_size = size;
	return (1);
}

/* Why no pass can run or go on, or NULL; *error says whether the reason
 * is one to log as an error. With tag_order_mtx held, as order says, the
 * history's state can be read without tag_view_mtx: whoever changes it
 * holds both. q_mtx is a leaf.
 *
 * A pass does not go on while the writer is failing: it would hold its
 * snapshot and iterator for as long as the outage lasts, which pins old
 * versions and files, and with disk= delays the space coming back. */
static const char *
hogan_walk_blocked(struct hogan_sc *sc, int order, int *error)
{
	const char *why = NULL;

	*error = 0;
	if (hogan_closing(sc))
		return ("the store is closing");
	if (!order)
		PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	if (sc->tag_uncertain)
		why = "the history is fenced";
	else if (sc->tag_startup_unready)
		why = "the store is not ready";
	if (!order)
		PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	if (why != NULL)
		return (why);
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (sc->q_lost || !sc->q_running)
		why = "the writer has stopped";
	else if (sc->q_failing) {
		why = "the writer is failing";
		*error = 1;
	}
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	return (why);
}

/* Marks every tag of object id whose generation is above id as not
 * cleared, and returns whether the object is stale. *by_floor is set when
 * it is stale only because its ID is below the floor. Every tag is looked
 * at, not just up to the first that makes the object stale: the history
 * keeps an entry while any object still carries its tag below it, also
 * one below the floor. Call with tag_order_mtx or tag_view_mtx held. */
static int
hogan_walk_eval(struct hogan_walk *w, uint64_t id, const struct hg_digest *d,
    unsigned n, uint64_t floor, int *by_floor)
{
	uint64_t generation;
	unsigned i;
	int marked = 0, full = 0;

	for (i = 0; i < n; i++) {
		if (!hg_map_get(w->sc->tag_gen, &d[i], &generation) ||
		    id >= generation)
			continue;
		marked = 1;
		if (!hogan_walk_set_add(&w->set, &d[i]))
			full = 1;
	}
	if (full)
		hogan_walk_spoil(w, "more tags still carried than a pass tracks", 1);
	*by_floor = !marked && id < floor;
	return (marked || id < floor);
}

static void
hogan_walk_found(struct hogan_walk *w, int by_floor, int queued)
{

	w->stale++;
	if (by_floor)
		w->stale_floor++;
	if (queued)
		w->stale_queued++;
}

static double
hogan_walk_wait_max(const struct hogan_sc *sc)
{

#ifdef HOGAN_DEBUG
	if (sc->test_walk_wait > 0)
		return (sc->test_walk_wait);
#else
	(void)sc;
#endif
	return (HOGAN_WALK_WAIT);
}

/* One nap of a wait for the writer, counted towards HOGAN_WALK_WAIT.
 * Returns non-zero when the pass stops: the store is closing, or the
 * pass has waited long enough. */
static int
hogan_walk_nap(struct hogan_walk *w)
{
	vtim_mono t0;

	if (w->waited >= hogan_walk_wait_max(w->sc)) {
		hogan_walk_stop(w, "kills and the fence waited too long for "
		    "the writer or the expiry thread", 1);
		return (1);
	}
	t0 = VTIM_mono();
	if (hogan_walk_sleep(w->sc, HOGAN_WALK_NAP)) {
		hogan_walk_stop(w, "the store is closing", 0);
		return (1);
	}
	w->waited += VTIM_mono() - t0;
	return (0);
}

/* Before each kill, waits while the writer's queue or the expiry thread's
 * inbox is long, so that a broad purge does not put millions of objects
 * in the one and delete records in the other at once. This paces kills;
 * it does not bound either backlog, which other threads add to as well.
 * The inbox is read from Vinyl's counters: received first, so that the
 * later read of mailed is not below it.
 *
 * The pass gives up once the writer fails, or once its waits come to
 * HOGAN_WALK_WAIT in all, for the same reason it stops for a failing
 * writer between groups. Returns non-zero when the pass stops. */
static int
hogan_walk_pace(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	uint64_t mailed, received, inbox, max = HOGAN_WALK_BACKLOG;
	unsigned queued;
	int failing, paused = 0;

#ifdef HOGAN_DEBUG
	if (sc->test_walk_backlog > 0)
		max = sc->test_walk_backlog;
#endif
	for (;;) {
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		queued = sc->q_len;
		failing = sc->q_failing;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (failing) {
			hogan_walk_stop(w, "the writer is failing", 1);
			return (1);
		}
		received = __atomic_load_n(&VSC_C_main->exp_received,
		    __ATOMIC_ACQUIRE);
		mailed = __atomic_load_n(&VSC_C_main->exp_mailed,
		    __ATOMIC_ACQUIRE);
		inbox = mailed > received ? mailed - received : 0;
		if (queued <= max && inbox <= max)
			return (0);
		if (!paused) {
			paused = 1;
			HSTAT_ADD(sc, c_walk_kill_wait, 1);
		}
		if (hogan_walk_nap(w))
			return (1);
	}
}

/* With walk=kill or walk=on, kills the object with this ID if the
 * registry has it, through Vinyl's own calls and holding no lock of
 * Hogan's (see the top of this file). The kill deletes nothing: the
 * expiry thread sends OEV_EXPIRE, and hogan_objfree() queues the delete
 * once the last reference, which may be a client's, is let go. An object
 * the registry does not have is already expired or freed, or not yet in
 * it (see hogan_oc_insert()); the pass leaves it to the hit check and to
 * the next pass. With walk=count, only looks the ID up. Returns non-zero
 * when the pass stops. */
static int
hogan_walk_kill(struct hogan_walk *w, uint64_t id)
{
	struct hogan_sc *sc = w->sc;
	struct objcore *oc;
	int nokill = 0;

	if (sc->walk < HOGAN_WALK_KILL) {
		if (hogan_reg_has(sc, id))
			w->resolved++;
		else
			w->unresolved++;
		return (0);
	}
#ifdef HOGAN_DEBUG
	nokill = sc->test_walk_nokill;
#endif
	if (!nokill && hogan_walk_pace(w))
		return (1);
	HOGAN_WALK_GATE_KILL(sc, ++w->kills);
	if (hogan_closing(sc)) {
		hogan_walk_stop(w, "the store is closing", 0);
		return (1);
	}
	oc = hogan_reg_ref(sc, id);
	if (oc == NULL) {
		w->unresolved++;
		return (0);
	}
	w->resolved++;
	if (!nokill && !(oc->flags & OC_F_DYING)) {
		HSH_Kill(oc);
		w->killed++;
		HSTAT_ADD(sc, c_walk_killed, 1);
	}
	(void)HSH_DerefObjCore(w->wrk, &oc);
	return (0);
}

/* The pause point is right after the snapshot, so that a test can hold the
 * pass between the snapshot and the look at the queued tag sets. */
static const rocksdb_snapshot_t *
hogan_walk_snapshot(const struct hogan_sc *sc)
{
	const rocksdb_snapshot_t *snap;

	snap = rocksdb_create_snapshot(sc->db);
	HOGAN_WALK_GATE(sc, "snapshot");
	return (snap);
}

/* The start of a pass: the cut, the snapshot and the queued tag sets in
 * one hold of tag_order_mtx. With the snapshot taken outside it, a save
 * written and its set dropped in between would be in neither. The stale
 * objects found here are killed after the hold, and only as many as fit
 * the list: a kill takes oh->mtx, which may not be waited for under
 * tag_order_mtx. */
static const rocksdb_snapshot_t *
hogan_walk_start(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	struct hogan_tag_pending *p;
	const rocksdb_snapshot_t *snap;
	vtim_mono t0;
	uint64_t floor;
	unsigned b, i;
	int by_floor;

	PTOK(pthread_mutex_lock(&sc->tag_order_mtx));
	t0 = VTIM_mono();
	w->cut = sc->next_id;
	snap = hogan_walk_snapshot(sc);
	floor = hg_map_floor(sc->tag_gen);
	w->rebuilds = hg_map_rebuilds(sc->tag_gen);
	/* The chains directly: hogan_tag_pending_link_locked() feeds the
	 * pending lookup probe that tests count. */
	for (b = 0; b < HOGAN_PENDING_BUCKETS; b++) {
		for (p = sc->tag_pending[b]; p != NULL; p = p->next) {
			if (!hogan_walk_room(w, p->set->n)) {
				hogan_walk_spoil(w, "out of memory", 1);
				continue;
			}
			for (i = 0; i < p->set->n; i++)
				hg_digest_tag(p->set->tag[i].ptr,
				    p->set->tag[i].len, &w->dig[i]);
			if (!hogan_walk_eval(w, p->id, w->dig, p->set->n,
			    floor, &by_floor))
				continue;
			hogan_walk_found(w, by_floor, 1);
			if (w->nqid < w->qid_max)
				w->qid[w->nqid++] = p->id;
			else
				w->queued_left++;
		}
	}
	w->start_us = (uint64_t)((VTIM_mono() - t0) * 1e6);
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	return (snap);
}

/* walk=on: queued after the start of the pass, so behind every delete
 * queued before it. Returns its number, or 0 when it could not be queued
 * and the pass clears nothing. */
static uint64_t
hogan_walk_fence(struct hogan_walk *w)
{
	struct hogan_rec *r;
	uint64_t fence;

	if (w->sc->walk != HOGAN_WALK_ON)
		return (0);
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL) {
		hogan_walk_spoil(w, "out of memory", 1);
		return (0);
	}
	fence = ++w->fence;
	r->kind = HR_FENCE;
	r->id = fence;
	if (!hogan_enqueue(w->sc, r, NULL)) {
		FREE_OBJ(r);
		hogan_walk_spoil(w, "the writer has stopped", 0);
		return (0);
	}
	return (fence);
}

/* Waits until the writer has written the fence. It gives up, and the
 * pass stops, when the writer fails or has stopped, the store closes, or
 * the pass has waited HOGAN_WALK_WAIT in all. Returns non-zero once the
 * fence is written. */
static int
hogan_walk_fenced(struct hogan_walk *w, uint64_t fence)
{
	struct hogan_sc *sc = w->sc;
	int done, failing, lost;

	for (;;) {
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		done = sc->walk_fenced >= fence;
		failing = sc->q_failing;
		lost = sc->q_lost || !sc->q_running;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (done)
			return (1);
		if (lost) {
			hogan_walk_stop(w, "the writer has stopped", 0);
			return (0);
		}
		if (failing) {
			hogan_walk_stop(w, "the writer is failing", 1);
			return (0);
		}
		if (hogan_walk_nap(w))
			return (0);
	}
}

/* The deletes the fence covers are written, but with sync=0 perhaps not
 * yet on stable storage. Syncing the write-ahead log puts every write
 * that returned before it there, in every column family. Returns non-zero
 * once it has. */
static int
hogan_walk_synced(struct hogan_walk *w)
{
	char *sync_err = NULL;

	/* With wal=0 the deletes are only in the memtables until the stop's
	 * flush, and a stop that is not clean empties the store, so there is
	 * nothing a sync would make safer. */
	if (!w->sc->wal)
		return (1);
#ifdef HOGAN_DEBUG
	/* rocksdb_free() is free(), so this copy goes the same way as
	 * RocksDB's own message. Not calling RocksDB leaves it writable,
	 * unlike a real failed sync. */
	if (w->sc->test_walk_sync_fail != NULL &&
	    access(w->sc->test_walk_sync_fail, F_OK) == 0) {
		sync_err = strdup("test_walk_sync_fail");
		AN(sync_err);
	} else
#endif
		rocksdb_flush_wal(w->sc->db, 1, &sync_err);
	if (sync_err != NULL) {
		hogan_log(w->wrk, "hogan walk: sync of the write-ahead log "
		    "failed: %s", sync_err);
		rocksdb_free(sync_err);
		/* After a failed fsync the kernel may have dropped writes a
		 * later sync would report as synced. */
		hogan_unclean(w->sc, "a sync of the write-ahead log failed");
		hogan_walk_stop(w, "the WAL could not be synced", 1);
		return (0);
	}
	return (1);
}

#ifdef HOGAN_DEBUG
/* test_walk_kill_id: the pass also tries to kill each ID listed in the
 * file, as if it had found it stale, so that a test can name an object the
 * walker cannot find by itself. */
static void
hogan_walk_test_ids(struct hogan_walk *w)
{
	FILE *f;
	uintmax_t id;
	unsigned n;

	if (w->sc->test_walk_kill_id == NULL || w->stopped)
		return;
	f = fopen(w->sc->test_walk_kill_id, "r");
	if (f == NULL)
		return;
	for (n = 0; n < HOGAN_WALK_TEST_IDS && fscanf(f, "%ju", &id) == 1; n++)
		if (hogan_walk_kill(w, (uint64_t)id))
			break;
	(void)fclose(f);
}

/* test_walk_iter_fail: the iterator fails after that many records, as it
 * would on a read error. */
static int
hogan_walk_valid(struct hogan_walk *w, rocksdb_iterator_t *it)
{

	if (w->sc->test_walk_iter_fail > 0 &&
	    w->scanned >= w->sc->test_walk_iter_fail) {
		w->iter_failed = 1;
		return (0);
	}
	return (rocksdb_iter_valid(it));
}

static int
hogan_walk_corrupt(const struct hogan_walk *w)
{

	return (w->sc->test_walk_record_corrupt != NULL &&
	    access(w->sc->test_walk_record_corrupt, F_OK) == 0);
}
#else
#define hogan_walk_valid(w, it)		rocksdb_iter_valid(it)
#define hogan_walk_corrupt(w)		0
#endif

/* Copies the record the iterator is at into the group, as record *n with
 * its digests from *ndig. A record whose tags cannot be read makes the
 * pass clear nothing: any tag could be on it. */
static void
hogan_walk_record(struct hogan_walk *w, rocksdb_iterator_t *it, unsigned *n,
    size_t *ndig)
{
	struct hogan_walk_rec *rec;
	struct hogan_fixed fixed;
	const struct hg_digest *d;
	const char *k, *v;
	size_t kl, vl;
	unsigned nt;

	k = rocksdb_iter_key(it, &kl);
	if (kl != 8)
		return;
	w->scanned++;
	v = rocksdb_iter_value(it, &vl);
	if (hogan_walk_corrupt(w) ||
	    hogan_fixed_tags(v, vl, &fixed, &d, &nt) != 0) {
		hogan_walk_spoil(w, "a record could not be decoded", 1);
		return;
	}
	if (!hogan_walk_room(w, *ndig + nt)) {
		hogan_walk_spoil(w, "out of memory", 1);
		return;
	}
	rec = &w->rec[(*n)++];
	rec->id = hogan_key_id(k);
	rec->first = *ndig;
	rec->n = nt;
	memcpy(w->dig + *ndig, d, nt * sizeof *d);
	*ndig += nt;
	if (nt > 0)
		w->tagged++;
}

/* Reads fixed through the snapshot in ID order. fill_cache=0: fixed is
 * far larger than the default block cache, and a scan that filled it
 * would push out the blocks hit checks use, once a pass. The stale objects
 * of each group are killed once tag_view_mtx is let go. */
static void
hogan_walk_scan(struct hogan_walk *w, const rocksdb_snapshot_t *snap)
{
	struct hogan_sc *sc = w->sc;
	struct hogan_walk_rec *rec;
	rocksdb_readoptions_t *ropt;
	rocksdb_iterator_t *it;
	rocksdb_perfcontext_t *perf;
	const char *why;
	char *iter_err = NULL;
	size_t ndig;
	uint64_t floor, held_us;
	vtim_mono t0, t1, sleep0;
	double active, waited;
	unsigned n, nstale, i;
	int by_floor, error;

	ropt = rocksdb_readoptions_create();
	rocksdb_readoptions_set_snapshot(ropt, snap);
	rocksdb_readoptions_set_fill_cache(ropt, 0);
	/* Thread-local, so only this scan's reads are counted. */
	perf = rocksdb_perfcontext_create();
	rocksdb_set_perf_level(rocksdb_enable_count);
	rocksdb_perfcontext_reset(perf);
	it = rocksdb_create_iterator_cf(sc->db, ropt, sc->cf_fixed);
	rocksdb_iter_seek_to_first(it);
	while (hogan_walk_valid(w, it)) {
		t0 = VTIM_mono();
		n = 0;
		ndig = 0;
		while (n < HOGAN_WALK_GROUP && hogan_walk_valid(w, it)) {
			hogan_walk_record(w, it, &n, &ndig);
			rocksdb_iter_next(it);
		}

		nstale = 0;
		PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
		t1 = VTIM_mono();
		floor = hg_map_floor(sc->tag_gen);
		for (i = 0; i < n; i++) {
			rec = &w->rec[i];
			if (!hogan_walk_eval(w, rec->id, w->dig + rec->first,
			    rec->n, floor, &by_floor))
				continue;
			hogan_walk_found(w, by_floor, 0);
			w->stale_id[nstale++] = rec->id;
		}
		held_us = (uint64_t)((VTIM_mono() - t1) * 1e6);
		PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
		if (held_us > w->view_max_us)
			w->view_max_us = held_us;
		waited = w->waited;
		for (i = 0; i < nstale; i++)
			if (hogan_walk_kill(w, w->stale_id[i]))
				break;
		if (w->stopped)
			break;

		why = hogan_walk_blocked(sc, 0, &error);
		/* Pacing gives the scan and its kills a quarter of a core. Waiting
		 * for the writer or expiry thread uses no such resource, so it must
		 * neither make this group sleep longer nor lengthen the next gap. */
		active = VTIM_mono() - t0 - (w->waited - waited);
		if (why == NULL && hogan_walk_valid(w, it)) {
			sleep0 = VTIM_mono();
			if (hogan_walk_sleep(sc, HOGAN_WALK_PACE * active))
				why = "the store is closing";
			w->scan_slept += VTIM_mono() - sleep0;
		}
		if (why != NULL) {
			hogan_walk_stop(w, why, error);
			break;
		}
	}
	/* RocksDB reports a read error only through the status: an iterator
	 * that is no longer valid has not necessarily reached the end. */
	if (!w->stopped) {
		rocksdb_iter_get_error(it, &iter_err);
#ifdef HOGAN_DEBUG
		/* rocksdb_free() is free(), so this copy goes the same way as
		 * RocksDB's own message. */
		if (iter_err == NULL && w->iter_failed) {
			iter_err = strdup("test_walk_iter_fail");
			AN(iter_err);
		}
#endif
		if (iter_err != NULL) {
			hogan_log(w->wrk, "hogan walk: scan of fixed failed: %s",
			    iter_err);
			rocksdb_free(iter_err);
			hogan_walk_stop(w, "the scan failed", 1);
		}
	}
	w->read_bytes = rocksdb_perfcontext_metric(perf,
	    rocksdb_block_read_byte);
	rocksdb_set_perf_level(rocksdb_disable);
	rocksdb_perfcontext_destroy(perf);
	rocksdb_iter_destroy(it);
	rocksdb_readoptions_destroy(ropt);
}

/* Whether the pass may drop the history entry (d, generation), given the
 * lowest reservation of a running fetch and the newest generation, all
 * read in one hold of tag_order_mtx. Each test is one line of its own, so
 * that each can be broken alone to show that a test notices. */
static enum hogan_walk_verdict
hogan_walk_verdict(const struct hogan_walk *w, const struct hg_digest *d,
    uint64_t generation, uint64_t lowest, uint64_t high)
{

	/* A purge after the cut can cover objects the pass never saw. */
	if (generation >= w->cut)
		return (HWV_KEEP);
	/* An object the pass found still carries the tag below the
	 * generation, or the pass could not look at everything. */
	if (w->clears_nothing || hogan_walk_set_has(&w->set, d))
		return (HWV_KEEP);
	/* hogan_db_open() refuses a history without its newest entry. */
	if (generation == high)
		return (HWV_KEEP);
	/* A fetch that drew its ID before the purge can still have its tags
	 * checked against the entry, and must find it there. */
	if (generation >= lowest)
		return (HWV_HELD_FETCH);
	return (HWV_RETIRE);
}

struct hogan_walk_judge {
	struct hogan_walk	*w;
	uint64_t		lowest;
	uint64_t		high;
};

/* Remembers an entry held back only by a running fetch, for the retry. */
static void
hogan_walk_hold(struct hogan_walk *w, const struct hg_digest *d,
    uint64_t generation)
{
	struct hogan_walk_entry *held;
	size_t max = HOGAN_WALK_HELD_MAX;
	size_t size;

#ifdef HOGAN_DEBUG
	if (w->sc->test_walk_held_max > 0)
		max = w->sc->test_walk_held_max;
#endif
	if (w->nheld == w->held_size) {
		size = w->held_size == 0 ? 64 : 2 * w->held_size;
		held = size > max ? NULL :
		    realloc(w->held, size * sizeof *held);
		if (held == NULL) {
			w->held_left++;
			return;
		}
		w->held = held;
		w->held_size = size;
	}
	w->held[w->nheld].d = *d;
	w->held[w->nheld++].generation = generation;
}

static int
hogan_walk_judge_one(const struct hg_digest *d, uint64_t generation,
    void *priv)
{
	struct hogan_walk_judge *j = priv;
	struct hogan_walk *w = j->w;

	w->seen++;
	switch (hogan_walk_verdict(w, d, generation, j->lowest, j->high)) {
	case HWV_RETIRE:
		w->would_retire++;
		if (w->sc->walk != HOGAN_WALK_ON)
			break;
		assert(w->nret < HOGAN_WALK_RETIRE);
		w->ret[w->nret].d = *d;
		w->ret[w->nret++].generation = generation;
		/* The next hold goes on from the next slot. */
		if (w->nret == HOGAN_WALK_RETIRE)
			return (1);
		break;
	case HWV_HELD_FETCH:
		w->held_fetch++;
		if (w->sc->walk == HOGAN_WALK_ON)
			hogan_walk_hold(w, d, generation);
		break;
	default:
		break;
	}
	return (0);
}

/* The retry's share of one hold: up to HOGAN_WALK_RUN remembered entries,
 * each judged again on what the history says now, and up to
 * HOGAN_WALK_RETIRE of them retired. Returns whether any are left to look
 * at. */
static int
hogan_walk_late(struct hogan_walk *w, const struct hogan_walk_judge *j)
{
	struct hogan_walk_entry *e;
	uint64_t generation;
	unsigned n;

	for (n = 0; n < HOGAN_WALK_RUN && w->held_next < w->nheld &&
	    w->nret < HOGAN_WALK_RETIRE; n++) {
		e = &w->held[w->held_next++];
		/* A purge since the pass may have given the tag a new
		 * generation, which the pass did not judge; a trim may have
		 * removed the entry. */
		if (!hg_map_get(w->sc->tag_gen, &e->d, &generation))
			continue;
		switch (hogan_walk_verdict(w, &e->d, generation, j->lowest,
		    j->high)) {
		case HWV_RETIRE:
			w->ret[w->nret].d = e->d;
			w->ret[w->nret++].generation = generation;
			break;
		case HWV_HELD_FETCH:
			w->held[w->held_keep++] = *e;
			break;
		default:
			break;
		}
	}
	return (w->held_next < w->nheld);
}

/* Removes the w->nret entries chosen in this hold of tag_order_mtx, which
 * the caller holds with tag_change_mtx: from tag_gen, then from the
 * history in RAM. Holding both throughout, nothing else changes the
 * history meanwhile.
 *
 * A failed write leaves the entries in RAM and stops the pass. Whether or
 * not RocksDB kept the deletes, both are safe: every record of an object
 * the entries cover was durably gone before the write (the fence and the
 * sync), and in RAM the entries still make any such object stale. So the
 * history is not marked uncertain, as a failed purge write marks it.
 * Returns non-zero once the entries are gone from RAM. */
static int
hogan_walk_retire(struct hogan_walk *w, int late)
{
	struct hogan_sc *sc = w->sc;
	rocksdb_writebatch_t *wb;
	char *write_err = NULL;
	size_t i;

	wb = rocksdb_writebatch_create();
	for (i = 0; i < w->nret; i++)
		rocksdb_writebatch_delete_cf(wb, sc->cf_tag_gen,
		    (const char *)w->ret[i].d.bytes, HG_DIGEST_LEN);
#ifdef HOGAN_DEBUG
	if (sc->test_walk_retire_fail != NULL &&
	    access(sc->test_walk_retire_fail, F_OK) == 0) {
		write_err = strdup("test_walk_retire_fail");
		AN(write_err);
	} else
#endif
		rocksdb_write(sc->db, w->wopt, wb, &write_err);
	rocksdb_writebatch_destroy(wb);
	if (write_err != NULL) {
		hogan_log(w->wrk, "hogan walk: removal of %zu history entries "
		    "failed: %s", w->nret, write_err);
		rocksdb_free(write_err);
		hogan_walk_stop(w, "a removal could not be written", 1);
		return (0);
	}
	HOGAN_WALK_GATE(sc, "written");
	HOGAN_CHANGE_HELD(sc);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	for (i = 0; i < w->nret; i++)
		AN(hg_map_remove(sc->tag_gen, &w->ret[i].d, NULL));
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	w->retired += w->nret;
	HSTAT_ADD(sc, c_walk_retired, w->nret);
	if (late)
		HSTAT_ADD(sc, c_walk_retired_late, w->nret);
	return (1);
}

/* Whether the history can still hold an entry the pass has not looked at,
 * with tag_order_mtx held: fewer entries looked at and kept than there
 * are. So a history with few entries in a large map is not looked at past
 * its last entry. A removal by the pass takes one from both sides. An
 * entry moved between two holds, or a purge's trim, can end the look
 * before every entry was seen; one not seen is kept, which is safe. */
static int
hogan_walk_unseen(const struct hogan_walk *w)
{

	return (w->seen - w->retired < hg_map_count(w->sc->tag_gen));
}

/* With tag_order_mtx held, before a hold of the look: a purge that grew
 * the history since the last hold rebuilt it, which moved every entry, so
 * the position and the count of entries looked at mean nothing any more.
 * Going on from the position would read inside the array and end, but
 * could skip most entries and judge others twice. The look begins again
 * from the start instead, as though it had seen none of the entries still
 * there; those retired are gone and stay counted. Growth is bounded by the
 * limit, and only the walker shrinks the history, so a look begins again
 * a bounded number of times. */
static void
hogan_walk_rebuilt(struct hogan_walk *w, size_t *pos)
{
	uint64_t rebuilds = hg_map_rebuilds(w->sc->tag_gen);

	if (rebuilds == w->rebuilds)
		return;
	w->rebuilds = rebuilds;
	*pos = 0;
	w->seen = w->would_retire = w->retired;
	w->held_fetch = w->held_left = 0;
	w->nheld = 0;
}

/* One hold of tag_order_mtx: checks again that the pass may go on, reads
 * the lowest reservation and the newest generation afresh, judges up to
 * HOGAN_WALK_RUN history slots from *pos, or with late the remembered
 * entries, and with walk=on retires those that may go. The head of
 * tag_fetches is the lowest reservation, because reservations only grow
 * and each joins at the tail. Returns whether there is more to look at;
 * 0 too when the pass stops. */
static int
hogan_walk_run(struct hogan_walk *w, size_t *pos, int late)
{
	struct hogan_sc *sc = w->sc;
	struct hogan_walk_judge j;
	struct hogan_fetch_state *fs;
	const char *why;
	vtim_mono t0;
	uint64_t us;
	int error, more = 0, retired = 0;

	hogan_change_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tag_order_mtx));
	t0 = VTIM_mono();
	w->nret = 0;
	/* A failed purge leaves durability uncertain even with its conservative
	 * RAM view, so retirement must not proceed after that failure. */
	if ((why = hogan_walk_blocked(sc, 1, &error)) != NULL) {
		hogan_walk_stop(w, why, error);
		goto done;
	}
	fs = VTAILQ_FIRST(&sc->tag_fetches);
	j.w = w;
	j.lowest = fs == NULL ? UINT64_MAX : fs->reservation;
	j.high = sc->tag_gen_high;
	if (!late)
		hogan_walk_rebuilt(w, pos);
	if (late)
		more = hogan_walk_late(w, &j);
	else if (hogan_walk_unseen(w)) {
		*pos = hg_map_visit_run(sc->tag_gen, *pos, HOGAN_WALK_RUN,
		    hogan_walk_judge_one, &j);
		more = *pos < hg_map_slots(sc->tag_gen);
	}
	if (w->nret > 0) {
		retired = hogan_walk_retire(w, late);
		if (!retired)
			more = 0;
	}
	if (!late && more)
		more = hogan_walk_unseen(w);
 done:
	w->hold = VTIM_mono() - t0;
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	hogan_change_unlock(sc);
	if (!late) {
		us = (uint64_t)(w->hold * 1e6);
		if (us > w->order_max_us)
			w->order_max_us = us;
		w->history_held_us += us;
	}
	if (retired)
		HOGAN_WALK_GATE(sc, "retired");
	return (more);
}

/* Between two holds of tag_order_mtx, while another thread waits for it or
 * for tag_change_mtx:
 * a pause HOGAN_WALK_PACE times as long as the last hold, as the scan
 * pauses between its groups. Letting the mutex go wakes a thread waiting
 * for it, but does not hand it over: taken again at once, the walker
 * nearly always won it back, and a fetch or a purge could wait through a
 * hundred holds or more. A pause after every hold would do as well, but a
 * short sleep can take a millisecond on a virtual machine, which would
 * make a look at a large history last a good part of a second for
 * nothing. Returns non-zero once the store is closing; the pass then
 * stops. */
static int
hogan_walk_give_way(struct hogan_walk *w)
{
	vtim_mono t0;
	int closing;

	if (__atomic_load_n(&w->sc->order_waiting, __ATOMIC_RELAXED) == 0)
		return (0);
	t0 = VTIM_mono();
	closing = hogan_walk_sleep(w->sc, HOGAN_WALK_PACE * w->hold);
	w->history_paused_us += (uint64_t)((VTIM_mono() - t0) * 1e6);
	if (!closing)
		return (0);
	hogan_walk_stop(w, "the store is closing", 0);
	return (1);
}

/* At the end of a look, in one more hold of tag_order_mtx, counted with
 * the look's: rebuilds the history smaller once it is less than an eighth
 * full. If there is no memory for the smaller copy, the map keeps its
 * size until the next look. */
static void
hogan_walk_fit(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	vtim_mono t0;
	uint64_t us;
	size_t slots;

	hogan_change_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tag_order_mtx));
	t0 = VTIM_mono();
	slots = hg_map_shrink_slots(sc->tag_gen);
	if (slots != 0)
		(void)hogan_tag_gen_rebuild(sc, slots);
	us = (uint64_t)((VTIM_mono() - t0) * 1e6);
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	hogan_change_unlock(sc);
	if (us > w->order_max_us)
		w->order_max_us = us;
	w->history_held_us += us;
}

static int
hogan_walk_entry_cmp(const void *a, const void *b)
{
	const struct hogan_walk_entry *ea = a, *eb = b;

	return (hg_digest_cmp(&ea->d, &eb->d));
}

/* An entry judged twice in one look, which a removal that moves it across
 * a hold's boundary allows, may have been remembered twice for the retry.
 * The retry looks each one up and retires it in one hold, so two copies
 * would be removed twice. Sorted here, outside the locks. */
static void
hogan_walk_held_unique(struct hogan_walk *w)
{
	size_t i, n;

	if (w->nheld < 2)
		return;
	qsort(w->held, w->nheld, sizeof *w->held, hogan_walk_entry_cmp);
	for (i = n = 1; i < w->nheld; i++)
		if (hg_digest_cmp(&w->held[i].d, &w->held[n - 1].d) != 0)
			w->held[n++] = w->held[i];
	w->nheld = n;
}

/* With walk=count and walk=on: looks at every history entry, in short
 * holds of tag_order_mtx that give way to a waiting thread, and counts
 * those the pass would drop; with walk=on it drops them. An entry that a
 * purge's trim or a removal moves between two holds can be looked at twice
 * or not at all: one not looked at is kept, for the pass that follows one
 * that retired anything (hogan_walk_next()). After a rebuild the look
 * begins again (hogan_walk_rebuilt()).
 * With walk=on the writer must first have written everything queued
 * before the pass began, and the write-ahead log be synced (see the top of
 * this file); a pass that clears nothing retires nothing and need not
 * wait. At the end the history is rebuilt smaller if it has room to
 * spare. */
static void
hogan_walk_settle(struct hogan_walk *w, uint64_t fence)
{
	size_t pos = 0;
	vtim_mono t0;

	if (w->sc->walk == HOGAN_WALK_ON && !w->clears_nothing) {
		if (!hogan_walk_fenced(w, fence))
			return;
		if (!hogan_walk_synced(w))
			return;
		HOGAN_WALK_GATE(w->sc, "synced");
	}
	t0 = VTIM_mono();
	while (hogan_walk_run(w, &pos, 0) && !hogan_walk_give_way(w))
		continue;
	if (!w->stopped)
		hogan_walk_fit(w);
	w->history_us = (uint64_t)((VTIM_mono() - t0) * 1e6);
	hogan_walk_held_unique(w);
}

/* walk=on: once a second, the entries the last pass kept only for a
 * running fetch are judged again, without a new scan. The pass's cut,
 * its set of tags not cleared, its fence and its sync still hold for
 * them: an object that carries such a tag below its generation would
 * have had to exist when the pass began, or come from a fetch that held
 * the entry back. Everything else is read afresh. */
static void
hogan_walk_retry(struct hogan_walk *w)
{
	vtim_mono now;

	if (w->nheld == 0)
		return;
	now = VTIM_mono();
	if (now - w->retry_t < HOGAN_WALK_RETRY)
		return;
	w->retry_t = now;
	HSTAT_ADD(w->sc, c_walk_retries, 1);
	w->held_next = w->held_keep = 0;
	while (hogan_walk_run(w, NULL, 1) && !hogan_walk_give_way(w))
		continue;
	if (w->stopped) {
		hogan_walk_log(w, w->error ? SLT_Error : SLT_Debug,
		    "hogan walk: retry stopped, %zu entries left for the next "
		    "pass: %s", w->nheld, w->why);
		w->nheld = 0;
		return;
	}
	/* Any not looked at stay too. */
	while (w->held_next < w->nheld)
		w->held[w->held_keep++] = w->held[w->held_next++];
	w->nheld = w->held_keep;
}

static void
hogan_walk_reset(struct hogan_walk *w)
{

	hogan_walk_set_reset(&w->set);
	w->nqid = 0;
	w->nret = 0;
	w->nheld = 0;
	w->cut = 0;
	w->clears_nothing = 0;
	w->stopped = 0;
	w->why = NULL;
	w->error = 0;
#ifdef HOGAN_DEBUG
	w->iter_failed = 0;
#endif
	w->scanned = w->tagged = 0;
	w->stale = w->stale_floor = w->stale_queued = w->queued_left = 0;
	w->resolved = w->unresolved = 0;
	w->killed = w->kills = 0;
	w->waited = w->scan_slept = 0;
	w->would_retire = w->held_fetch = w->held_left = w->retired = 0;
	w->read_bytes = 0;
	w->start_us = w->view_max_us = 0;
	w->seen = 0;
	w->order_max_us = w->history_us = w->history_held_us = 0;
	w->history_paused_us = 0;
}

/* Before a test's .done file, so that the test reads the pass's counts.
 * c_walk_killed, c_walk_kill_wait and c_walk_retired are counted as they
 * happen. A pass that cleared nothing for a reason an operator should
 * see is logged as an error, any other as a debug record. */
static void
hogan_walk_publish(const struct hogan_walk *w, double len)
{
	struct hogan_sc *sc = w->sc;
	char entries[96];

	HSTAT_ADD(sc, c_walk_pass, 1);
	if (w->clears_nothing)
		HSTAT_ADD(sc, c_walk_stopped, 1);
	HSTAT_ADD(sc, c_walk_scanned, w->scanned);
	HSTAT_ADD(sc, c_walk_tagged, w->tagged);
	HSTAT_ADD(sc, c_walk_stale, w->stale);
	HSTAT_ADD(sc, c_walk_stale_floor, w->stale_floor);
	HSTAT_ADD(sc, c_walk_stale_queued, w->stale_queued);
	HSTAT_ADD(sc, c_walk_queued_left, w->queued_left);
	HSTAT_ADD(sc, c_walk_resolved, w->resolved);
	HSTAT_ADD(sc, c_walk_unresolved, w->unresolved);
	HSTAT_ADD(sc, c_walk_not_cleared, w->set.count);
	HSTAT_ADD(sc, c_walk_would_retire, w->would_retire);
	HSTAT_ADD(sc, c_walk_held_fetch, w->held_fetch);
	HSTAT_ADD(sc, c_walk_read_bytes, w->read_bytes);
	sc->stats->g_walk_last_ms = (uint64_t)(len * 1e3);
	sc->stats->g_walk_work_us = (uint64_t)(w->last_work * 1e6);
	sc->stats->g_walk_wait_us = (uint64_t)(w->waited * 1e6);
	sc->stats->g_walk_paced_us = (uint64_t)(w->scan_slept * 1e6);
	sc->stats->g_walk_last_start_us = w->start_us;
	sc->stats->g_walk_view_max_us = w->view_max_us;
	sc->stats->g_walk_order_max_us = w->order_max_us;
	sc->stats->g_walk_history_us = w->history_us;
	sc->stats->g_walk_history_held_us = w->history_held_us;
	sc->stats->g_walk_history_paused_us = w->history_paused_us;
	__atomic_store_n(&sc->stats->g_walk_running, 0, __ATOMIC_RELEASE);
	entries[0] = '\0';
	if (sc->walk != HOGAN_WALK_KILL)
		bprintf(entries, "; entries: %ju would be retired, %ju held "
		    "by a fetch", (uintmax_t)w->would_retire,
		    (uintmax_t)w->held_fetch);
	hogan_walk_log(w, w->error ? SLT_Error : SLT_Debug,
	    "hogan walk: %ju records in %.3f s; stale: %ju "
	    "(%ju below the floor, %ju queued, %ju queued left for later, "
	    "%ju not in the registry); killed: %ju; tags not cleared: %zu"
	    "%s%s%s",
	    (uintmax_t)w->scanned, len, (uintmax_t)w->stale,
	    (uintmax_t)w->stale_floor, (uintmax_t)w->stale_queued,
	    (uintmax_t)w->queued_left, (uintmax_t)w->unresolved,
	    (uintmax_t)w->killed, w->set.count, entries,
	    w->clears_nothing ? "; clears nothing: " : "",
	    w->clears_nothing ? w->why : "");
	/* A line of its own: VSL cuts records at vsl_reclen, and the one
	 * above has to keep its reason. */
	if (sc->walk == HOGAN_WALK_ON)
		hogan_walk_log(w, SLT_Debug, "hogan walk: %ju entries retired, "
		    "%ju left for the retry, %ju not remembered",
		    (uintmax_t)w->retired, (uintmax_t)w->nheld,
		    (uintmax_t)w->held_left);
}

/* One pass. Returns 0 if none could begin. Queued stale objects are killed
 * before the scan, so that the next pass does not find them saved. */
static int
hogan_walk_pass(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	const rocksdb_snapshot_t *snap;
	vtim_mono t0;
	uint64_t fence;
	size_t i;
	int error;

	if (hogan_walk_blocked(sc, 0, &error) != NULL)
		return (0);
	hogan_walk_reset(w);
	t0 = VTIM_mono();
	__atomic_store_n(&sc->stats->g_walk_running, 1, __ATOMIC_RELEASE);
	snap = hogan_walk_start(w);
	HOGAN_WALK_GATE(sc, "started");
	fence = hogan_walk_fence(w);
	for (i = 0; i < w->nqid; i++)
		if (hogan_walk_kill(w, w->qid[i]))
			break;
#ifdef HOGAN_DEBUG
	hogan_walk_test_ids(w);
#endif
	if (!w->stopped)
		hogan_walk_scan(w, snap);
	rocksdb_release_snapshot(sc->db, snap);
	HOGAN_WALK_GATE(sc, "scanned");
	/* walk=kill never retires, so its look would only count, and in a
	 * store purged for a long time it takes tag_order_mtx hundreds of
	 * times a pass, each time behind purges and fetch starts. */
	if (!w->stopped && sc->walk != HOGAN_WALK_KILL)
		hogan_walk_settle(w, fence);
	if (w->stopped || w->clears_nothing)
		w->nheld = 0;
	w->retry_t = VTIM_mono();
	/* A last dereference here freed the object on this thread, and
	 * MAIN.n_object counts down only when the worker's stats are summed. */
	Pool_Sumstat(w->wrk);
	w->last_end = VTIM_mono();
	w->last_len = w->last_end - t0;
	/* Account for scan work without multiplying a writer/expiry outage or
	 * deliberate pacing. History-review contention is excluded separately;
	 * waiting for the initial snapshot lock still contributes to this value. */
	w->last_work = w->last_len -
	    (double)(w->history_us - w->history_held_us) / 1e6 -
	    w->waited - w->scan_slept;
	if (w->last_work < 0)
		w->last_work = 0;
	w->last_cut = w->cut;
	hogan_walk_publish(w, w->last_len);
	return (1);
}

/* Waits until a pass is due, and makes it. Returns non-zero once the
 * store is closing.
 *
 * A pass is due when published purge history has advanced since the last
 * pass began, which gives it a generation at or above that pass's cut, or when
 * the last pass found a tag still carried or killed an object, which a
 * later pass has to see gone, or when the last pass retired an entry: a
 * removal can move an entry the look had not reached to a slot it had
 * passed (see hogan_walk_settle()), and with no purge to follow such an
 * entry would stay until the next one. It waits for the larger of walk_base and
 * HOGAN_WALK_SLOW times the last pass's active work from the end of that
 * pass. Writer and expiry waits, deliberate scan sleeps, and history-review
 * lock waits or yields are excluded. A pass due only for the second reason
 * that neither killed nor retired anything doubles the gap for the next, up to
 * HOGAN_WALK_BACKOFF_MAX times, until the next purge, kill or retirement:
 * an object that a client holds for a long time would otherwise make every
 * pass due.
 *
 * With walk=on, while the history is more than half full, the gap is
 * HOGAN_WALK_FULL_WAIT at most, so that retirement makes room before the
 * history reaches its limit and is trimmed. That holds for the first pass
 * after the history passed half full, and after that only while the last
 * pass, with its retries, retired something: when every entry is kept,
 * by an object that still carries its tag or a fetch that holds it back,
 * hurrying cannot make room and would only rescan the store every second.
 * Other modes retire nothing, so they never hurry. */
static int
hogan_walk_next(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	uint64_t high;
	size_t count, limit;
	double poll, wait, left;
	uint64_t retired;
	int purged;

	/* A remembered slow fetch is retried in place. Only a retry that could
	 * not finish, or that removed an entry and may have moved another one,
	 * needs a fresh snapshot. */
	retired = w->retired;
	hogan_walk_retry(w);
	if (w->clears_nothing || w->retired != retired)
		w->confirm = 1;
	poll = sc->walk_base < 1.0 ? sc->walk_base : 1.0;
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	high = sc->tag_gen_high;
	count = hg_map_count(sc->tag_gen);
	limit = hg_map_capacity(sc->tag_gen);
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	/* Generations start above 0, so a store that was never purged has
	 * nothing to look for. */
	purged = high != 0 && high >= w->last_cut;
	if (purged)
		w->backoff = 1;
	else if (!w->confirm)
		return (hogan_walk_sleep(sc, poll));
	wait = sc->walk_base;
	if (wait < HOGAN_WALK_SLOW * w->last_work)
		wait = HOGAN_WALK_SLOW * w->last_work;
	if (!purged)
		wait *= w->backoff;
	if (sc->walk == HOGAN_WALK_ON && count > limit / 2 &&
	    (!w->last_full || w->retired > 0) && wait > HOGAN_WALK_FULL_WAIT)
		wait = HOGAN_WALK_FULL_WAIT;
	left = w->last_end + wait - VTIM_mono();
	if (left > 0)
		return (hogan_walk_sleep(sc, left < poll ? left : poll));
	if (!hogan_walk_pass(w))
		return (hogan_walk_sleep(sc, poll));
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	w->last_full = hg_map_count(sc->tag_gen) > limit / 2;
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	if (w->killed > 0 || w->retired > 0)
		w->backoff = 1;
	else if (!purged && w->backoff < HOGAN_WALK_BACKOFF_MAX)
		w->backoff *= 2;
	/* A registry miss can be an object between publication and insertion,
	 * and a bounded pending list can leave stale IDs behind. The next pass
	 * is their only cleanup path when no request or purge follows. An
	 * overflow was not retained for the delayed retry, so it needs a new
	 * snapshot too. */
	w->confirm = w->set.count > 0 || w->clears_nothing || w->killed > 0 ||
	    w->retired > 0 || w->unresolved > 0 || w->queued_left > 0 ||
	    w->held_left > 0;
	return (hogan_closing(sc));
}

#ifdef HOGAN_DEBUG
/* test_walk_now: a pass each time the file appears, and none otherwise.
 * The retry still runs once a second. */
static int
hogan_walk_now(struct hogan_walk *w)
{
	struct hogan_sc *sc = w->sc;
	char done[PATH_MAX];
	int fd, l;

	if (hogan_walk_sleep(sc, 0.01))
		return (1);
	hogan_walk_retry(w);
	if (access(sc->test_walk_now, F_OK) != 0)
		return (0);
	(void)unlink(sc->test_walk_now);
	(void)hogan_walk_pass(w);
	l = snprintf(done, sizeof done, "%s.done", sc->test_walk_now);
	assert(l > 0 && (size_t)l < sizeof done);
	fd = open(done, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	return (hogan_closing(sc));
}
#endif

static void *
hogan_walker(struct worker *wrk, void *priv)
{
	struct hogan_sc *sc;
	struct hogan_walk *w;

	CHECK_OBJ_NOTNULL(wrk, WORKER_MAGIC);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	AN(sc->tag_gen);
	/* No pass competes with the loader for the disk, and none runs after
	 * a load that failed, which may have left stale records behind. */
	while (!__atomic_load_n(&sc->stats->g_loaded, __ATOMIC_ACQUIRE))
		if (hogan_walk_sleep(sc, 0.05))
			return (NULL);
	if (sc->tag_load_failed) {
		hogan_log(wrk, "hogan walk: no passes, the loader failed");
		return (NULL);
	}
	w = calloc(1, sizeof *w);
	AN(w);
	w->sc = sc;
	w->wrk = wrk;
	w->set.max = HOGAN_WALK_SET_MAX;
	w->qid_max = HOGAN_WALK_QUEUED_MAX;
#ifdef HOGAN_DEBUG
	if (sc->test_walk_set_max > 0)
		w->set.max = sc->test_walk_set_max;
	if (sc->test_walk_queued_max > 0)
		w->qid_max = sc->test_walk_queued_max;
#endif
	AN(hogan_walk_set_size(&w->set, HOGAN_WALK_SET_MIN));
	/* A queued set holds at most 512 tags, so the start of a pass never
	 * needs to allocate under tag_order_mtx. */
	w->dig_size = 4 * HOGAN_WALK_GROUP;
	w->dig = malloc(w->dig_size * sizeof *w->dig);
	AN(w->dig);
	w->qid = malloc(HOGAN_WALK_QUEUED_MAX * sizeof *w->qid);
	AN(w->qid);
	if (sc->walk == HOGAN_WALK_ON) {
		w->ret = malloc(HOGAN_WALK_RETIRE * sizeof *w->ret);
		AN(w->ret);
		w->wopt = rocksdb_writeoptions_create();
		AN(w->wopt);
		rocksdb_writeoptions_set_sync(w->wopt, 0);
		if (!sc->wal)
			rocksdb_writeoptions_disable_WAL(w->wopt, 1);
	}
	w->backoff = 1;
	w->last_end = VTIM_mono();
	for (;;) {
#ifdef HOGAN_DEBUG
		if (sc->test_walk_now != NULL) {
			if (hogan_walk_now(w))
				break;
			continue;
		}
#endif
		if (hogan_walk_next(w))
			break;
	}
	if (w->wopt != NULL)
		rocksdb_writeoptions_destroy(w->wopt);
	free(w->set.slot);
	free(w->set.used);
	free(w->dig);
	free(w->qid);
	free(w->ret);
	free(w->held);
	free(w);
	return (NULL);
}

static void
hogan_walk_join(struct hogan_sc *sc)
{

	if (!sc->walker_started || sc->walker_joined)
		return;
	PTOK(pthread_join(sc->walker, NULL));
	sc->walker_joined = 1;
}
