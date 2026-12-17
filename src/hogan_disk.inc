/* SPDX-License-Identifier: BSD-2-Clause */
/* Disk reserve and filesystem sizing helpers, included from hogan_storage.c. */

/* With disk=, the size at which RocksDB starts a new info LOG or MANIFEST:
 * both grow without a bound by default, and both count against disk=. */
static uint64_t hogan_logsz(uint64_t disk)
{
	uint64_t l;

	l = disk / 256;
	if (l < 1 << 20)
		l = 1 << 20;
	if (l > 64 << 20)
		l = 64 << 20;
	return l;
}

/* The size of each write buffer of meta, fixed and tag_gen. */
static uint64_t hogan_small_memtable(const struct hogan_sc *sc)
{

	return sc->cfg.memtable / sc->cfg.small_memtable_div;
}

/* What an empty database takes, measured: the MANIFEST preallocates 4 MiB;
 * the WAL preallocates 1.1 x the largest write buffer, up to
 * max_total_wal_size (4 x memtable), and the default column family keeps
 * RocksDB's 64 MiB write buffer, so this is 64 MiB at a 16M memtable and
 * 256K at 64K; the info LOG, OPTIONS, CURRENT and IDENTITY took about 100K.
 * The WAL is also in HOGAN_FULL_RATIO, which was measured with it, and in
 * the reserve's WAL part, so the minimum counts it more than once. That
 * margin is kept: the ratio was measured with 200K objects, and a cache of
 * small objects has more SST bytes per live byte.
 *
 * The info LOGs grow later, to the files keep_log_file_num keeps, of
 * hogan_logsz() each. That is left out, since at 4M or more it would
 * refuse small disk= sizes that run. The scans count it once it is there,
 * so it brings saves to a stop sooner; just above the minimum, where there
 * is little room for garbage, it can keep them stopped. */
static uint64_t hogan_disk_floor(uint64_t memtable)
{
	uint64_t wal;

	wal = (memtable > 64 << 20 ? memtable : 64 << 20) / 10 * 11;
	if (wal > 4 * memtable)
		wal = 4 * memtable;
	return (4 << 20) + wal + (256 << 10);
}

/* Best effort: a file the wiper deletes meanwhile is simply not counted. */
static uint64_t hogan_wipe_dir_bytes(int pfd, const char *name)
{
	struct dirent *de;
	struct stat    st;
	uint64_t       sum = 0;
	DIR	      *dir;
	int	       fd;

	fd = openat(pfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	dir = fdopendir(fd);
	if (dir == NULL) {
		AZ(close(fd));
		return 0;
	}
	while ((de = readdir(dir)) != NULL)
		if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
			sum += (uint64_t)st.st_blocks * 512;
	AZ(closedir(dir));
	return sum;
}

/* The blocks allocated to the files in the database directory, not their
 * sizes: RocksDB preallocates the WAL, by tens of MB past what it has
 * written. Includes the MANIFEST, the OPTIONS files and the info LOGs. */
static int hogan_disk_scan(const struct hogan_sc *sc, uint64_t *sump)
{
	DIR	      *dir;
	struct dirent *de;
	struct stat    st;
	uint64_t       sum = 0;
	int	       e = 0;

	dir = opendir(sc->cfg.path);
	if (dir == NULL)
		return errno;
	for (;;) {
		errno = 0;
		de = readdir(dir);
		if (de == NULL) {
			e = errno;
			break;
		}
		if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			/* RocksDB deletes files between readdir() and the
			 * stat. Any other error leaves the sum short. */
			if (errno == ENOENT)
				continue;
			e = errno;
			break;
		}
		if (S_ISREG(st.st_mode))
			sum += (uint64_t)st.st_blocks * 512;
		/* An emptied store's files take room until hogan_wiper() gets
		 * to them, and the manager must count them too: a restart
		 * before then would otherwise find the filesystem short of
		 * room for disk=. */
		else if (S_ISDIR(st.st_mode) &&
		    !strncmp(de->d_name, HOGAN_WIPED, strlen(HOGAN_WIPED)))
			sum += hogan_wipe_dir_bytes(dirfd(dir), de->d_name);
	}
	AZ(closedir(dir));
	if (e != 0)
		return e;
	*sump = sum;
	return 0;
}

/* The part of the reserve for one body compaction: 2.25 x gc_cutoff= x the
 * live target, and at least a tenth of it. A compaction's output has no
 * bound in bytes in RocksDB; the blob garbage collection cutoff sets it as
 * a share of live bytes. The largest body compactions measured under
 * churn were 0.36, 0.41 and 0.544 x live bytes in three runs at a cutoff
 * of 0.25, 0.048 at 0.0625, 0.017 at 0.02, and 0.10 to 0.15 at 0.1. Only
 * one is counted because body compactions cannot run in parallel: new ids
 * go in at the top of the key range and deletes land at the bottom, so
 * every L0 file of the body column family spans the whole range, and each
 * compaction takes all of L0 and the one L6 file. */
static uint64_t hogan_reserve_job(uint64_t live_target, double cutoff)
{
	uint64_t a, b;

	a = live_target / 10;
	b = (uint64_t)(HOGAN_JOB_FACTOR * cutoff * (double)live_target);
	return a > b ? a : b;
}

/* The part of the reserve that depends only on the settings:
 *  - one memtable flush;
 *  - every memtable that could still be flushed: body_memtables= of the
 *    body family, two of meta and two of fixed at their own size. The
 *    default column family holds only the bans and the id mark;
 *  - twice queue=: the queue, and the batch the writer is writing, whose
 *    bytes leave the queue before its write returns;
 *  - the WAL: 10 x memtable. max_total_wal_size is 4 x memtable, but
 *    RocksDB preallocates each WAL file ahead of what it writes, and under
 *    churn at a 16M memtable the WAL's allocated blocks reached 152 to 155
 *    MB while about 68 MB had been written.
 * The WAL already on disk is in the scanned bytes too, so it is counted
 * twice; that is the margin. */
static uint64_t hogan_reserve_fixed(const struct hogan_sc *sc)
{

	return sc->cfg.memtable + sc->cfg.body_memtables * sc->cfg.memtable +
	    4 * hogan_small_memtable(sc) + 2 * sc->cfg.q_cap + 10 * sc->cfg.memtable;
}

static uint64_t hogan_tag_reserve_fixed(const struct hogan_sc *sc)
{
	if (sc->cfg.tags_header == NULL)
		return 0;
	/* The two history buffers, plus publications that can still enter a
	 * save batch after the last directory scan. */
	return 2 * hogan_small_memtable(sc) + sc->cfg.tag_pending_limit;
}

/* Garbage collection stays cheap while the cutoff covers no more blob files
 * than one body compaction adds, four memtable flushes: then it reaches
 * only files that expiry and nukes have emptied. A larger cutoff moves live
 * bodies at every body compaction, about a fifth of live bytes at 0.25, so
 * its writes grow with the size of the cache. At small disk= the formula
 * gives large cutoffs, and a body compaction of up to 0.23 x the live
 * target was measured at 0.23; the cap of 0.1 keeps it near the reserve's
 * tenth. Without disk= there is no live target to divide by, and 0.25 is
 * RocksDB's default. */
static double hogan_cutoff_default(uint64_t memtable, uint64_t live_target)
{
	double d;

	d = 4.0 * (double)memtable / (double)live_target;
	return d < HOGAN_CUTOFF_MAX_DISK ? d : HOGAN_CUTOFF_MAX_DISK;
}

/* Whether disk= leaves any room for garbage beside a full cache, the
 * reserve for an empty cache and an empty database. Below that, saves stop
 * as soon as the cache is full, with no garbage for a compaction to free.
 * A full cache is the live target times HOGAN_FULL_RATIO, not the live
 * target: counting the live target alone let disk= sizes start at which a
 * full cache with no garbage was already over the line. */
static int hogan_disk_fits(const struct hogan_sc *sc, uint64_t disk, int cutoff_set)
{
	uint64_t lt;
	double	 cutoff;

	lt = (uint64_t)((double)disk * HOGAN_FILL);
	cutoff = cutoff_set ? sc->cfg.gc_cutoff : hogan_cutoff_default(sc->cfg.memtable, lt);
	return (uint64_t)((double)lt * HOGAN_FULL_RATIO) + hogan_reserve_job(lt, cutoff) +
	    hogan_reserve_fixed(sc) + hogan_tag_reserve_fixed(sc) +
	    hogan_disk_floor(sc->cfg.memtable) <
	    disk;
}

/* The smallest disk= that fits, or 0 if none does. */
static uint64_t hogan_disk_min(const struct hogan_sc *sc, int cutoff_set)
{
	uint64_t lo = 1, hi = (uint64_t)1 << 50, mid;

	if (!hogan_disk_fits(sc, hi, cutoff_set))
		return 0;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (hogan_disk_fits(sc, mid, cutoff_set))
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

/* The room disk= can have on the filesystem of the directory: what the
 * database already takes there, and the free space. The directory may not
 * exist yet; its parent then says where it will be. */
static int hogan_fs_room(const struct hogan_sc *sc, uint64_t *roomp, uint64_t *havep)
{
	struct statvfs fs;
	char	      *dir, *slash;
	uint64_t       have = 0;
	int	       e;

	e = hogan_disk_scan(sc, &have);
	if (e == ENOENT)
		have = 0;
	else if (e != 0)
		return e;
	dir = strdup(sc->cfg.path);
	AN(dir);
	while (statvfs(dir, &fs) != 0) {
		e = errno;
		slash = strrchr(dir, '/');
		if (e != ENOENT || !strcmp(dir, ".")) {
			free(dir);
			return e;
		}
		if (slash == NULL)
			strcpy(dir, ".");
		else if (slash == dir)
			slash[1] = '\0';
		else
			*slash = '\0';
	}
	free(dir);
	*havep = have;
	*roomp = have + (uint64_t)fs.f_bavail * fs.f_frsize;
	return 0;
}
