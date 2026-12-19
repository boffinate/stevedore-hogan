/* SPDX-License-Identifier: BSD-2-Clause */
/* Store marker, clean-close metadata, and wipe helpers, included from hogan_storage.c. */

/*--------------------------------------------------------------------
 * The marker. HOGAN_MARKER is in the database directory from before
 * hogan's first write of a run until a clean stop removes it, and a stop
 * is clean only once everything the run wrote is on stable storage (see
 * hogan_close()). A start that finds it knows the run before ended some
 * other way: a crash, kill -9, a panic, power loss, or a stop that lost
 * writes. That run's queued deletes, metadata updates and bans may be
 * missing from disk, and restoring the store could bring back an object a
 * purge, a ban or an eviction had removed. The start empties the store
 * instead.
 *
 * Emptying renames every file except the info LOGs into a new directory,
 * and a thread deletes such directories while the cache runs. Start-up
 * then costs one rename per file, whatever the bytes: unlinking tens of GB
 * first could keep the child from answering the manager within
 * cli_timeout. RocksDB skips every name it cannot parse as one of its own
 * files, so it never sees the marker or those directories. The LOGs hold
 * no cache data and say what RocksDB saw before the stop.
 *
 * The marker also says that every object id the run issued is below a
 * bound, so that an emptied store carries on above it: object ids and
 * purge generations share one sequence, and a number that clients or
 * audits have seen is not given to a new object.
 */
#define HOGAN_MARKER	 "hogan.open"
#define HOGAN_MARKER_NEW "hogan.open.new"
#define HOGAN_WIPED	 "hogan-wiped."
/* How far past next_id the marker's bound is put: each emptied store skips
 * this many ids, and a run rewrites the marker once per this many. */
#define HOGAN_ID_PROMISE ((uint64_t)1 << 32)

static uint64_t hogan_id_bound(uint64_t id, uint64_t n)
{

	return id > UINT64_MAX - n ? UINT64_MAX : id + n;
}

/* A new file renamed over the old one, so that a crash leaves one or the
 * other whole. Returns 0 or an errno. */
static int hogan_marker_write(const struct hogan_sc *sc, uint64_t below)
{
	char	buf[64];
	ssize_t w;
	int	fd, l, e = 0;

	l = snprintf(buf, sizeof buf, "hogan store open; ids below %ju\n", (uintmax_t)below);
	assert(l > 0 && (size_t)l < sizeof buf);
	fd = openat(
	    sc->load.dir_fd, HOGAN_MARKER_NEW, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return errno;
	errno = 0;
	w = write(fd, buf, (size_t)l);
	if (w != l)
		e = errno != 0 ? errno : EIO;
	else if (fsync(fd) != 0)
		e = errno;
	if (close(fd) != 0 && e == 0)
		e = errno;
	if (e == 0 &&
	    renameat(sc->load.dir_fd, HOGAN_MARKER_NEW, sc->load.dir_fd, HOGAN_MARKER) != 0)
		e = errno;
	if (e == 0 && fsync(sc->load.dir_fd) != 0)
		e = errno;
	return e;
}

/* Whether the marker is there, and its bound in *below, 0 if it cannot be
 * read. A marker that cannot be read still counts. */
static int hogan_marker_read(const struct hogan_sc *sc, uint64_t *below)
{
	char	  buf[64], *p, *end;
	ssize_t	  n;
	uintmax_t u;
	int	  fd;

	*below = 0;
	fd = openat(sc->load.dir_fd, HOGAN_MARKER, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno != ENOENT;
	n = read(fd, buf, sizeof buf - 1);
	AZ(close(fd));
	if (n <= 0)
		return 1;
	buf[n] = '\0';
	p = strstr(buf, "ids below ");
	if (p == NULL)
		return 1;
	p += strlen("ids below ");
	errno = 0;
	u = strtoumax(p, &end, 10);
	if (errno == 0 && end != p && *end == '\n')
		*below = u;
	return 1;
}

/* With tags.order_mtx held, before n more ids are issued. */
static void hogan_id_promise_locked(struct hogan_sc *sc, uint64_t n)
{
	uint64_t want;
	int	 e = 0;

	if (sc->load.id_promised - sc->next_id >= n)
		return;
	want = hogan_id_bound(hogan_id_bound(sc->next_id, n), HOGAN_ID_PROMISE);
	PTOK(pthread_mutex_lock(&sc->load.marker_mtx));
	if (!sc->load.marker_gone)
		e = hogan_marker_write(sc, want);
	PTOK(pthread_mutex_unlock(&sc->load.marker_mtx));
	/* Advance id_promised even on write error so a failing disk does not
	 * trigger a blocking marker rewrite and fsync on every ID allocation. */
	sc->load.id_promised = want;
	if (e != 0)
		fprintf(stderr,
		    "hogan: cannot raise the id bound in %s/%s: "
		    "%s; if the store is emptied after a crash, object ids "
		    "may repeat\n",
		    sc->cfg.path, HOGAN_MARKER, strerror(e));
}

/* Something this run wrote may not be on disk: the marker must stay, and
 * the next start empties the store. After a clean stop has removed the
 * marker, the writes left are each synchronous (wopt_sync), so only a
 * failed one gets here; it puts the marker back. */
static void hogan_unclean(struct hogan_sc *sc, const char *why)
{
	int first, gone, e = 0;

	PTOK(pthread_mutex_lock(&sc->load.marker_mtx));
	first = !sc->load.unclean;
	sc->load.unclean = 1;
	gone = sc->load.marker_gone;
	if (gone) {
		e = hogan_marker_write(sc, sc->load.id_promised);
		if (e == 0)
			sc->load.marker_gone = 0;
	}
	PTOK(pthread_mutex_unlock(&sc->load.marker_mtx));
	sc->stats->g_unclean = 1;
	if (first)
		fprintf(stderr, "hogan: %s; the next start empties the store\n", why);
	if (e != 0)
		fprintf(stderr,
		    "hogan: cannot put back %s/%s: %s; the next "
		    "start may restore a store that lacks this write\n",
		    sc->cfg.path, HOGAN_MARKER, strerror(e));
}

/* Called during final close once all writer flushes finish and only late
 * Vinyl object frees remain. */
static void hogan_marker_remove(struct hogan_sc *sc)
{
	int e = 0, unclean;

	PTOK(pthread_mutex_lock(&sc->load.marker_mtx));
	unclean = sc->load.unclean;
	if (!unclean) {
		if (unlinkat(sc->load.dir_fd, HOGAN_MARKER, 0) != 0)
			e = errno;
		/* If this is lost the next start empties a good store, which
		 * is safe. */
		else if (fsync(sc->load.dir_fd) != 0)
			e = errno;
		sc->load.marker_gone = 1;
	}
	PTOK(pthread_mutex_unlock(&sc->load.marker_mtx));
	if (unclean)
		fprintf(stderr,
		    "hogan: stopped, but not cleanly; the next "
		    "start empties the store\n");
	else if (e != 0)
		fprintf(stderr,
		    "hogan: stopped cleanly, but removing %s/%s: "
		    "%s\n",
		    sc->cfg.path, HOGAN_MARKER, strerror(e));
	else
		fprintf(stderr,
		    "hogan: stopped cleanly; the next start "
		    "restores the store\n");
}

/*--------------------------------------------------------------------
 * HOGAN_CLOSED: what a clean stop left on disk, for the next start to skip
 * the capacity scan when it fits objects= and disk=. It holds rec_objects
 * and rec_bytes, which are at least what the scan would count: the scan
 * counts objects that have a fixed record, and those are written only by
 * saves and removed only by deletes, each of which the writer counts once
 * it is written (see hogan_free_delete() for the rest). It also holds
 * RocksDB's latest sequence number, which every write of a later run
 * moves on, so the figures are used only for the store they describe.
 *
 * Written only after a clean stop's last write and flush, while the marker
 * is still there: a crash before the marker goes empties the store, file
 * and all. A start removes it before its first write, although the
 * sequence number would turn it away anyway. Figures that are missing,
 * unreadable or turned away only cost the scan.
 */
#define HOGAN_CLOSED	 "hogan.closed"
#define HOGAN_CLOSED_NEW "hogan.closed.new"
#define HOGAN_CLOSED_FMT "hogan store stopped cleanly; sequence %ju; objects %ju; bytes %ju\n"

static int hogan_closed_num(const char **pp, uint64_t *u, const char *after)
{
	const char *p = *pp;
	char	   *end;
	uintmax_t   v;

	if (*p < '0' || *p > '9')
		return 0;
	errno = 0;
	v = strtoumax(p, &end, 10);
	if (errno != 0 || strncmp(end, after, strlen(after)))
		return 0;
	*u = v;
	*pp = end + strlen(after);
	return 1;
}

/* Parse HOGAN_CLOSED after confirming the unclean marker is absent. */
static void hogan_closed_read(struct hogan_sc *sc)
{
	static const char head[] = "hogan store stopped cleanly; sequence ";
	char		  buf[160];
	const char	 *p;
	ssize_t		  n;
	int		  fd;

	fd = openat(sc->load.dir_fd, HOGAN_CLOSED, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		sc->load.closed_state = errno == ENOENT ? HOGAN_CLOSED_NONE : HOGAN_CLOSED_BAD;
		return;
	}
	n = read(fd, buf, sizeof buf - 1);
	AZ(close(fd));
	sc->load.closed_state = HOGAN_CLOSED_BAD;
	if (n <= 0)
		return;
	buf[n] = '\0';
	if ((size_t)n != strlen(buf) || strncmp(buf, head, sizeof head - 1))
		return;
	p = buf + sizeof head - 1;
	if (hogan_closed_num(&p, &sc->load.closed_seq, "; objects ") &&
	    hogan_closed_num(&p, &sc->load.closed_objects, "; bytes ") &&
	    hogan_closed_num(&p, &sc->load.closed_bytes, "\n") && *p == '\0')
		sc->load.closed_state = HOGAN_CLOSED_OK;
}

/* hogan_close(), after the last write of the run and before the marker
 * goes. A file that cannot be written leaves none, or one an earlier run
 * left after its start failed to remove it, which the sequence number
 * turns away. */
static void hogan_closed_write(struct hogan_sc *sc)
{
	char	buf[160];
	ssize_t w;
	int	fd, l, e = 0, unclean;

	PTOK(pthread_mutex_lock(&sc->load.marker_mtx));
	unclean = sc->load.unclean;
	PTOK(pthread_mutex_unlock(&sc->load.marker_mtx));
	if (unclean)
		return;
	l = snprintf(buf, sizeof buf, HOGAN_CLOSED_FMT,
	    (uintmax_t)rocksdb_get_latest_sequence_number(sc->db),
	    (uintmax_t)__atomic_load_n(&sc->disk.rec_objects, __ATOMIC_RELAXED),
	    (uintmax_t)__atomic_load_n(&sc->disk.rec_bytes, __ATOMIC_RELAXED));
	assert(l > 0 && (size_t)l < sizeof buf);
	fd = openat(
	    sc->load.dir_fd, HOGAN_CLOSED_NEW, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		e = errno;
	else {
		errno = 0;
		w = write(fd, buf, (size_t)l);
		if (w != l)
			e = errno != 0 ? errno : EIO;
		else if (fsync(fd) != 0)
			e = errno;
		if (close(fd) != 0 && e == 0)
			e = errno;
		if (e == 0 &&
		    renameat(sc->load.dir_fd, HOGAN_CLOSED_NEW, sc->load.dir_fd, HOGAN_CLOSED) != 0)
			e = errno;
		if (e == 0 && fsync(sc->load.dir_fd) != 0)
			e = errno;
	}
	if (e != 0)
		fprintf(stderr,
		    "hogan: writing %s/%s: %s; the next start with "
		    "objects= or disk= runs the capacity scan\n",
		    sc->cfg.path, HOGAN_CLOSED, strerror(e));
}

static int hogan_wipe_moves(const char *name)
{

	if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, HOGAN_MARKER) ||
	    !strcmp(name, HOGAN_MARKER_NEW))
		return 0;
	return strcmp(name, "LOG") != 0 && strncmp(name, "LOG.old.", 8) != 0;
}

/* Moves every file of the old store into a new directory for
 * hogan_wiper(), and returns how many it moved. Directories stay: RocksDB
 * makes none here, and a mount point's lost+found is not ours to move. */
static unsigned hogan_wipe_move(struct hogan_sc *sc)
{
	struct dirent *de;
	struct stat    st;
	DIR	      *dir;
	char	      *sub;
	size_t	       l;
	unsigned       n = 0, moved;
	int	       sfd;

	l = strlen(sc->cfg.path) + sizeof "/" HOGAN_WIPED "XXXXXX";
	sub = malloc(l);
	AN(sub);
	AN(snprintf(sub, l, "%s/%sXXXXXX", sc->cfg.path, HOGAN_WIPED) > 0);
	if (mkdtemp(sub) == NULL) {
		fprintf(stderr, "hogan: mkdtemp(%s): %s\n", sub, strerror(errno));
		WRONG("hogan: cannot empty the store");
	}
	sfd = open(sub, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sfd < 0) {
		fprintf(stderr, "hogan: open(%s): %s\n", sub, strerror(errno));
		WRONG("hogan: cannot empty the store");
	}
	/* A rename while the directory is being read can make readdir()
	 * skip an entry, so it is read again until nothing is moved. */
	do {
		moved = 0;
		dir = opendir(sc->cfg.path);
		if (dir == NULL) {
			fprintf(stderr, "hogan: opendir(%s): %s\n", sc->cfg.path, strerror(errno));
			WRONG("hogan: cannot empty the store");
		}
		/* An error reading the directory must not pass for its end:
		 * the old store would then be opened as it is. */
		for (errno = 0; (de = readdir(dir)) != NULL; errno = 0) {
			if (!hogan_wipe_moves(de->d_name))
				continue;
			if (fstatat(sc->load.dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
				if (errno == ENOENT)
					continue;
				fprintf(stderr, "hogan: stat %s/%s: %s\n", sc->cfg.path, de->d_name,
				    strerror(errno));
				WRONG("hogan: cannot empty the store");
			}
			if (S_ISDIR(st.st_mode))
				continue;
			if (renameat(sc->load.dir_fd, de->d_name, sfd, de->d_name) != 0) {
				fprintf(stderr, "hogan: moving %s/%s to %s: %s\n", sc->cfg.path,
				    de->d_name, sub, strerror(errno));
				WRONG("hogan: cannot empty the store");
			}
			moved++;
		}
		if (errno != 0) {
			fprintf(stderr, "hogan: reading %s: %s\n", sc->cfg.path, strerror(errno));
			WRONG("hogan: cannot empty the store");
		}
		AZ(closedir(dir));
		n += moved;
	} while (moved > 0);
	/* Not fatal: the marker stays until a clean stop, so a start after
	 * moves that were lost empties the store again. */
	if (fsync(sfd) != 0 || fsync(sc->load.dir_fd) != 0)
		fprintf(stderr, "hogan: syncing %s after emptying it: %s\n", sc->cfg.path,
		    strerror(errno));
	AZ(close(sfd));
	free(sub);
	return n;
}

static void hogan_wipe_each(struct hogan_sc *sc, void (*f)(struct hogan_sc *, int, const char *))
{
	struct dirent *de;
	struct stat    st;
	DIR	      *dir;
	int	       fd;

	dir = opendir(sc->cfg.path);
	if (dir == NULL)
		return;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, HOGAN_WIPED, strlen(HOGAN_WIPED)) ||
		    fstatat(sc->load.dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISDIR(st.st_mode))
			continue;
		fd = openat(sc->load.dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd < 0)
			continue;
		f(sc, fd, de->d_name);
		/* f closes fd. */
		if (__atomic_load_n(&sc->load.wiper_stop, __ATOMIC_ACQUIRE))
			break;
	}
	AZ(closedir(dir));
}

static void hogan_wipe_count_dir(struct hogan_sc *sc, int fd, const char *name)
{
	struct dirent *de;
	struct stat    st;
	DIR	      *dir;

	(void)name;
	dir = fdopendir(fd);
	AN(dir);
	while ((de = readdir(dir)) != NULL) {
		if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || S_ISDIR(st.st_mode))
			continue;
		sc->load.wipe_files++;
	}
	AZ(closedir(dir));
}

static void hogan_wipe_dir(struct hogan_sc *sc, int fd, const char *name)
{
	struct dirent *de;
	struct stat    st;
	DIR	      *dir;

	dir = fdopendir(fd);
	AN(dir);
	while ((de = readdir(dir)) != NULL) {
		if (__atomic_load_n(&sc->load.wiper_stop, __ATOMIC_ACQUIRE))
			break;
		if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || S_ISDIR(st.st_mode))
			continue;
		if (unlinkat(fd, de->d_name, 0) != 0) {
			fprintf(stderr, "hogan: deleting %s/%s/%s: %s\n", sc->cfg.path, name,
			    de->d_name, strerror(errno));
			continue;
		}
		/* Unlocked decrement is safe: only the single hogan-wipe thread
		 * mutates wipe_files after startup counting finishes. */
		if (sc->load.wipe_files > 0)
			sc->stats->g_wipe_files = --sc->load.wipe_files;
	}
	AZ(closedir(dir));
	/* Fails while files remain, after a stop or an error: the next
	 * start carries on. */
	(void)unlinkat(sc->load.dir_fd, name, AT_REMOVEDIR);
}

/* Deletes what earlier wipes moved aside, while the cache runs. */
static void *hogan_wiper(void *priv)
{
	struct hogan_sc *sc;
	vtim_mono	 t0;
	uint64_t	 files;

	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	(void)pthread_setname_np(pthread_self(), "hogan-wipe");
	t0 = VTIM_mono();
	files = sc->load.wipe_files;
	hogan_wipe_each(sc, hogan_wipe_dir);
	fprintf(stderr,
	    "hogan: deleted %ju of %ju files of an emptied store "
	    "in %.3f s\n",
	    (uintmax_t)(files - sc->load.wipe_files), (uintmax_t)files, VTIM_mono() - t0);
	return NULL;
}

/* Acquire the directory lock and handle unclean-stop wiping before RocksDB
 * opens the store directory. */
static void hogan_store_open(struct hogan_sc *sc)
{
	vtim_mono t0;
	uint64_t  below;
	unsigned  n;
	int	  marker;

	sc->load.dir_fd = open(sc->cfg.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sc->load.dir_fd < 0) {
		fprintf(stderr, "hogan: open(%s): %s\n", sc->cfg.path, strerror(errno));
		WRONG("hogan: cannot open the database directory");
	}
	/* RocksDB's own lock is taken only at its open, after a wipe would
	 * have moved the files of another child still using them. */
	if (flock(sc->load.dir_fd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "hogan: %s is in use by another process: %s\n", sc->cfg.path,
		    strerror(errno));
		WRONG("hogan: the database directory is in use");
	}
	PTOK(pthread_mutex_init(&sc->load.marker_mtx, NULL));
	marker = hogan_marker_read(sc, &below);
	if (marker)
		sc->load.closed_state = HOGAN_CLOSED_UNCLEAN;
	else
		hogan_closed_read(sc);
	/* Unlink HOGAN_CLOSED unconditionally before opening RocksDB so the
	 * snapshot is consumed at most once, even if this start crashes before
	 * writing a new sequence number. */
	if (unlinkat(sc->load.dir_fd, HOGAN_CLOSED, 0) != 0 && errno != ENOENT)
		fprintf(stderr, "hogan: removing %s/%s: %s\n", sc->cfg.path, HOGAN_CLOSED,
		    strerror(errno));
	if (marker
#ifdef HOGAN_DEBUG
	    && !sc->test_restore_unclean
#endif
	) {
		t0 = VTIM_mono();
		n = hogan_wipe_move(sc);
		sc->load.wiped = 1;
		sc->load.wipe_next_id = below;
		sc->stats->g_unclean_wipe = 1;
		fprintf(stderr,
		    "hogan: the last stop was not clean: started "
		    "with an empty store; %u files moved aside in %.3f s, to "
		    "be deleted in the background\n",
		    n, VTIM_mono() - t0);
		if (below == 0)
			fprintf(stderr,
			    "hogan: %s/%s holds no id bound: new "
			    "object ids may repeat ones issued before\n",
			    sc->cfg.path, HOGAN_MARKER);
	}
	hogan_wipe_each(sc, hogan_wipe_count_dir);
	sc->stats->g_wipe_files = sc->load.wipe_files;
	if (sc->load.wipe_files > 0) {
		PTOK(pthread_create(&sc->load.wiper, NULL, hogan_wiper, sc));
		sc->load.wiper_started = 1;
	}
}
