/* SPDX-License-Identifier: BSD-2-Clause */
/* Configuration and argument parsing helpers, included from hogan_storage.c. */

/* strtoul() and strtoumax() take a sign and wrap a negative number to a
 * large one, so a count must start with a digit. */
static int hogan_isdigit(char c)
{

	return c >= '0' && c <= '9';
}

/* The options that tune RocksDB: four whose defaults were chosen by
 * measurement, and the experimental body_memtables= and read_pin_l0=
 * (docs/experiments.md). Returns 0 when arg is not one of them. Otherwise
 * 1, with *ep set to what is wrong with the value, or to NULL once the
 * value is stored. */
static int hogan_tuning_arg(struct hogan_sc *sc, const char *arg, const char **ep)
{
	const char   *v, *e;
	unsigned     *dst, lo, hi;
	unsigned long lu;
	char	     *p;

	if (!strncmp(arg, "read_filter=", 12)) {
		v = arg + 12;
		dst = &sc->cfg.read_filter;
		lo = 0;
		hi = 20;
		e = "read_filter must be 0 to 20 (Bloom filter bits per key)";
	} else if (!strncmp(arg, "read_pin_l0=", 12)) {
		v = arg + 12;
		dst = &sc->cfg.read_pin_l0;
		lo = 0;
		hi = 1;
		e = "read_pin_l0 must be 0 or 1";
	} else if (!strncmp(arg, "flush_threads=", 14)) {
		v = arg + 14;
		dst = &sc->cfg.flush_threads;
		lo = 1;
		hi = 4;
		e = "flush_threads must be 1 to 4";
	} else if (!strncmp(arg, "small_memtable_div=", 19)) {
		v = arg + 19;
		dst = &sc->cfg.small_memtable_div;
		lo = 1;
		hi = 64;
		e = "small_memtable_div must be 1 to 64";
	} else if (!strncmp(arg, "body_memtables=", 15)) {
		/* RocksDB raises 1 to 2 itself; each one more is another
		 * memtable= of RAM outside the RAM size. */
		v = arg + 15;
		dst = &sc->cfg.body_memtables;
		lo = 2;
		hi = 8;
		e = "body_memtables must be 2 to 8";
	} else
		return 0;
	errno = 0;
	lu = strtoul(v, &p, 10);
	if (errno == 0 && hogan_isdigit(v[0]) && *p == '\0' && lu >= lo && lu <= hi) {
		*dst = (unsigned)lu;
		e = NULL;
	}
	*ep = e;
	return 1;
}

#ifdef HOGAN_EXPERIMENT_SUITE
/* The build for running the test suite with other values of these options
 * (scripts/docker-test.sh, HOGAN_EXPERIMENT_SUITE) starts every store
 * from that list; the store's own options, read after it, still win. */
static void hogan_experiment_suite(struct hogan_sc *sc, const char *name)
{
	char	    buf[256], *arg, *save;
	const char *e;

	bprintf(buf, "%s", HOGAN_EXPERIMENT_SUITE);
	for (arg = strtok_r(buf, ",", &save); arg != NULL; arg = strtok_r(NULL, ",", &save)) {
		e = NULL;
		if (!hogan_tuning_arg(sc, arg, &e) || e != NULL)
			ARGV_ERR("(-s%s) HOGAN_EXPERIMENT_SUITE: \"%s\" is not "
				 "a valid tuning option\n",
			    name, arg);
	}
}
#endif

static void hogan_parse_args(struct hogan_sc *sc, const char *name, int ac, char *const *av,
    int *memtable_setp, int *gc_cutoff_setp)
{
	const char   *e = NULL, *arg;
	unsigned long lu;
	uintmax_t     u = 0;
	double	      d;
	char	     *p;
	int	      i;

#ifdef HOGAN_EXPERIMENT_SUITE
	hogan_experiment_suite(sc, name);
#endif
	for (i = 2; i < ac; i++) {
		e = NULL;
		u = 0;
		arg = av[i];
		if (!strncmp(arg, "memtable=", 9)) {
			*memtable_setp = 1;
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->cfg.memtable = u;
		} else if (!strncmp(arg, "blockcache=", 11)) {
			e = VNUM_2bytes(arg + 11, &u, 0);
			sc->cfg.blockcache = u;
		} else if (!strncmp(arg, "min_blob=", 9)) {
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->cfg.min_blob = u;
		} else if (!strncmp(arg, "tags=", 5)) {
			if (arg[5] == '\0' || strlen(arg + 5) > 128 ||
			    strpbrk(arg + 5, " :\t,\r\n") != NULL)
				e = "tags must be one HTTP field name";
			else {
				sc->cfg.tags_header = strdup(arg + 5);
				AN(sc->cfg.tags_header);
				e = NULL;
			}
		} else if (!strncmp(arg, "sst_index=", 10)) {
			e = NULL;
			if (!strcmp(arg + 10, "binary"))
				sc->cfg.sst_index = 0;
			else if (!strcmp(arg + 10, "fixed"))
				sc->cfg.sst_index = 1;
			else if (!strcmp(arg + 10, "partitioned"))
				sc->cfg.sst_index = 2;
			else
				e = "sst_index must be binary, fixed or partitioned";
		} else if (hogan_tuning_arg(sc, arg, &e)) {
		} else if (!strncmp(arg, "tag_history=", 12)) {
			errno = 0;
			u = strtoumax(arg + 12, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[12]) || *p != '\0' || u == 0)
				e = "tag_history must be a count from 1";
			else {
				sc->cfg.tag_history_cap = u;
				e = NULL;
			}
		} else if (!strncmp(arg, "walk=", 5)) {
			e = NULL;
			sc->cfg.walk_set = 1;
			if (!strcmp(arg + 5, "off"))
				sc->cfg.walk = HOGAN_WALK_OFF;
			else if (!strcmp(arg + 5, "count"))
				sc->cfg.walk = HOGAN_WALK_COUNT;
			else if (!strcmp(arg + 5, "kill"))
				sc->cfg.walk = HOGAN_WALK_KILL;
			else if (!strcmp(arg + 5, "on"))
				sc->cfg.walk = HOGAN_WALK_ON;
			else
				e = "walk must be off, count, kill or on";
		} else if (!strcmp(arg, "readiness=required")) {
			sc->cfg.tag_readiness_required = 1;
			e = NULL;
		} else if (!strcmp(arg, "readiness=legacy")) {
			sc->cfg.tag_readiness_required = 0;
			e = NULL;
		} else if (!strncmp(arg, "queue=", 6)) {
			e = VNUM_2bytes(arg + 6, &u, 0);
			sc->cfg.q_cap = u;
		} else if (!strncmp(arg, "linger=", 7)) {
			errno = 0;
			lu = strtoul(arg + 7, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[7]) || *p != '\0' || lu > 1000000)
				e = "linger must be 0 to 1000000 (µs)";
			else
				sc->cfg.linger = (unsigned)lu;
		} else if (!strcmp(arg, "direct_reads=1")) {
			sc->cfg.direct_reads = 1;
			e = NULL;
		} else if (!strcmp(arg, "direct_reads=0")) {
			sc->cfg.direct_reads = 0;
			e = NULL;
		} else if (!strcmp(arg, "direct_writes=1")) {
			sc->cfg.direct_writes = 1;
			e = NULL;
		} else if (!strcmp(arg, "direct_writes=0")) {
			sc->cfg.direct_writes = 0;
			e = NULL;
		} else if (!strcmp(arg, "blob_gc=1")) {
			sc->cfg.blob_gc = 1;
			e = NULL;
		} else if (!strcmp(arg, "blob_gc=0")) {
			sc->cfg.blob_gc = 0;
			e = NULL;
		} else if (!strncmp(arg, "objects=", 8)) {
			errno = 0;
			u = strtoumax(arg + 8, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[8]) || *p != '\0' || u == 0)
				e = "objects must be a count from 1";
			else
				sc->cfg.cap_objects = u;
		} else if (!strncmp(arg, "disk=", 5)) {
			e = VNUM_2bytes(arg + 5, &u, 0);
			if (e == NULL && u < 1024 * 1024)
				e = "disk must be at least 1M";
			sc->cfg.cap_disk = u;
		} else if (!strncmp(arg, "gc_cutoff=", 10)) {
			errno = 0;
			d = strtod(arg + 10, &p);
			if (errno != 0 || p == arg + 10 || *p != '\0' || !(d > 0.0 && d <= 1.0))
				e = "gc_cutoff must be a fraction above 0, up to 1";
			else {
				sc->cfg.gc_cutoff = d;
				*gc_cutoff_setp = 1;
			}
#ifdef HOGAN_DEBUG
		} else if (!strncmp(arg, "test_write_gate=", 16)) {
			if (arg[16] != '/')
				e = "test_write_gate must be an absolute path";
			else {
				sc->test_write_gate = strdup(arg + 16);
				AN(sc->test_write_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_flush_fail=", 16)) {
			if (arg[16] != '/')
				e = "test_flush_fail must be an absolute path";
			else {
				sc->test_flush_fail = strdup(arg + 16);
				AN(sc->test_flush_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_late_free=", 15)) {
			if (arg[15] != '/')
				e = "test_late_free must be an absolute path";
			else {
				sc->test_late_free = strdup(arg + 15);
				AN(sc->test_late_free);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_restore_unclean=", 21)) {
			if (strcmp(arg + 21, "1"))
				e = "test_restore_unclean must be 1";
			else {
				sc->test_restore_unclean = 1;
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_pending_buckets=", 25)) {
			if (strcmp(arg + 25, "1"))
				e = "test_tag_pending_buckets must be 1";
			else {
				sc->test_tag_pending_one_bucket = 1;
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_pending_probe=", 23)) {
			if (arg[23] != '/')
				e = "test_tag_pending_probe must be an absolute path";
			else {
				sc->test_tag_pending_probe = strdup(arg + 23);
				AN(sc->test_tag_pending_probe);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_save_fail=", 19)) {
			if (arg[19] != '/')
				e = "test_tag_save_fail must be an absolute path";
			else {
				sc->test_tag_save_fail = strdup(arg + 19);
				AN(sc->test_tag_save_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_gen_gate=", 18)) {
			if (arg[18] != '/')
				e = "test_tag_gen_gate must be an absolute path";
			else {
				sc->test_tag_gen_gate = strdup(arg + 18);
				AN(sc->test_tag_gen_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_gen_fail=", 18)) {
			if (arg[18] != '/')
				e = "test_tag_gen_fail must be an absolute path";
			else {
				sc->test_tag_gen_fail = strdup(arg + 18);
				AN(sc->test_tag_gen_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_gen_ambiguous=", 23)) {
			if (arg[23] != '/')
				e = "test_tag_gen_ambiguous must be an absolute path";
			else {
				sc->test_tag_gen_ambiguous = strdup(arg + 23);
				AN(sc->test_tag_gen_ambiguous);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_read_fail=", 19)) {
			errno = 0;
			u = strtoumax(arg + 19, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[19]) || *p != '\0' || u == 0)
				e = "test_tag_read_fail must be a read number from 1";
			else
				sc->test_tag_read_fail = u;
		} else if (!strncmp(arg, "test_tag_record_corrupt=", 24)) {
			if (arg[24] != '/')
				e = "test_tag_record_corrupt must be an absolute path";
			else {
				sc->test_tag_record_corrupt = strdup(arg + 24);
				AN(sc->test_tag_record_corrupt);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_record_missing=", 24)) {
			if (arg[24] != '/')
				e = "test_tag_record_missing must be an absolute path";
			else {
				sc->test_tag_record_missing = strdup(arg + 24);
				AN(sc->test_tag_record_missing);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_save_gate=", 15)) {
			if (arg[15] != '/')
				e = "test_save_gate must be an absolute path";
			else {
				sc->test_save_gate = strdup(arg + 15);
				AN(sc->test_save_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_load_gate=", 15)) {
			if (arg[15] != '/')
				e = "test_load_gate must be an absolute path";
			else {
				sc->test_load_gate = strdup(arg + 15);
				AN(sc->test_load_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_now=", 14)) {
			if (arg[14] != '/')
				e = "test_walk_now must be an absolute path";
			else {
				sc->test_walk_now = strdup(arg + 14);
				AN(sc->test_walk_now);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_gate=", 15)) {
			if (arg[15] != '/')
				e = "test_walk_gate must be an absolute path";
			else {
				sc->test_walk_gate = strdup(arg + 15);
				AN(sc->test_walk_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_history_min=", 21)) {
			errno = 0;
			u = strtoumax(arg + 21, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[21]) || *p != '\0' || u < 4 ||
			    u > 1024)
				e = "test_tag_history_min must be 4 to 1024 (slots)";
			else
				sc->cfg.tag_history_min = (size_t)u;
		} else if (!strncmp(arg, "test_tag_trim_gate=", 19)) {
			if (arg[19] != '/')
				e = "test_tag_trim_gate must be an absolute path";
			else {
				sc->test_tag_trim_gate = strdup(arg + 19);
				AN(sc->test_tag_trim_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_tag_trim=", 14)) {
			errno = 0;
			u = strtoumax(arg + 14, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[14]) || *p != '\0' || u < 1 ||
			    u > UINT32_MAX)
				e = "test_tag_trim must be 1 to 4294967295 (entries)";
			else
				sc->test_tag_trim = (size_t)u;
		} else if (!strncmp(arg, "test_walk_set_max=", 18)) {
			errno = 0;
			u = strtoumax(arg + 18, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[18]) || *p != '\0' || u == 0 ||
			    u > HOGAN_WALK_SET_MAX)
				e = "test_walk_set_max must be 1 to 65536";
			else
				sc->test_walk_set_max = (size_t)u;
		} else if (!strncmp(arg, "test_walk_interval=", 19)) {
			errno = 0;
			lu = strtoul(arg + 19, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[19]) || *p != '\0' || lu < 1 ||
			    lu > 3600000)
				e = "test_walk_interval must be 1 to 3600000 (ms)";
			else
				sc->cfg.walk_base = lu / 1e3;
		} else if (!strncmp(arg, "test_walk_nokill=", 17)) {
			if (strcmp(arg + 17, "1"))
				e = "test_walk_nokill must be 1";
			else {
				sc->test_walk_nokill = 1;
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_record_corrupt=", 25)) {
			if (arg[25] != '/')
				e = "test_walk_record_corrupt must be an absolute path";
			else {
				sc->test_walk_record_corrupt = strdup(arg + 25);
				AN(sc->test_walk_record_corrupt);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_iter_fail=", 20)) {
			errno = 0;
			u = strtoumax(arg + 20, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[20]) || *p != '\0' || u == 0)
				e = "test_walk_iter_fail must be a record count from 1";
			else
				sc->test_walk_iter_fail = u;
		} else if (!strncmp(arg, "test_walk_queued_max=", 21)) {
			errno = 0;
			u = strtoumax(arg + 21, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[21]) || *p != '\0' || u == 0 ||
			    u > HOGAN_WALK_QUEUED_MAX)
				e = "test_walk_queued_max must be 1 to 4096";
			else
				sc->test_walk_queued_max = (size_t)u;
		} else if (!strncmp(arg, "test_walk_held_max=", 19)) {
			errno = 0;
			u = strtoumax(arg + 19, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[19]) || *p != '\0' || u == 0 ||
			    u > HOGAN_WALK_HELD_MAX)
				e = "test_walk_held_max must be 1 to 65536";
			else
				sc->test_walk_held_max = (size_t)u;
		} else if (!strncmp(arg, "test_walk_backlog=", 18)) {
			errno = 0;
			lu = strtoul(arg + 18, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[18]) || *p != '\0' || lu < 1 ||
			    lu > HOGAN_WALK_BACKLOG)
				e = "test_walk_backlog must be 1 to 4096";
			else
				sc->test_walk_backlog = (unsigned)lu;
		} else if (!strncmp(arg, "test_walk_kill_id=", 18)) {
			if (arg[18] != '/')
				e = "test_walk_kill_id must be an absolute path";
			else {
				sc->test_walk_kill_id = strdup(arg + 18);
				AN(sc->test_walk_kill_id);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_insert_gate=", 17)) {
			if (arg[17] != '/')
				e = "test_insert_gate must be an absolute path";
			else {
				sc->test_insert_gate = strdup(arg + 17);
				AN(sc->test_insert_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_publish_gate=", 18)) {
			if (arg[18] != '/')
				e = "test_publish_gate must be an absolute path";
			else {
				sc->test_publish_gate = strdup(arg + 18);
				AN(sc->test_publish_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_fetch_end_gate=", 20)) {
			if (arg[20] != '/')
				e = "test_fetch_end_gate must be an absolute path";
			else {
				sc->test_fetch_end_gate = strdup(arg + 20);
				AN(sc->test_fetch_end_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_retire_fail=", 22)) {
			if (arg[22] != '/')
				e = "test_walk_retire_fail must be an absolute path";
			else {
				sc->test_walk_retire_fail = strdup(arg + 22);
				AN(sc->test_walk_retire_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_walk_wait=", 15)) {
			errno = 0;
			lu = strtoul(arg + 15, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[15]) || *p != '\0' || lu < 1 ||
			    lu > 30000)
				e = "test_walk_wait must be 1 to 30000 (ms)";
			else
				sc->test_walk_wait = lu / 1e3;
		} else if (!strncmp(arg, "test_stale_gate=", 16)) {
			if (arg[16] != '/')
				e = "test_stale_gate must be an absolute path";
			else {
				sc->test_stale_gate = strdup(arg + 16);
				AN(sc->test_stale_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_free_gate=", 15)) {
			if (arg[15] != '/')
				e = "test_free_gate must be an absolute path";
			else {
				sc->test_free_gate = strdup(arg + 15);
				AN(sc->test_free_gate);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_write_step=", 16)) {
			if (arg[16] != '/')
				e = "test_write_step must be an absolute path";
			else {
				sc->test_write_step = strdup(arg + 16);
				AN(sc->test_write_step);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_free_delay=", 16)) {
			errno = 0;
			lu = strtoul(arg + 16, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[16]) || *p != '\0' || lu > 10000000)
				e = "test_free_delay must be 0 to 10000000 (µs)";
			else
				sc->test_free_delay = (unsigned)lu;
		} else if (!strcmp(arg, "test_esi_nuke=1")) {
			sc->test_esi_nuke = 1;
		} else if (!strncmp(arg, "test_unsaved=", 13)) {
			e = VNUM_2bytes(arg + 13, &u, 0);
			if (e == NULL && u == 0)
				e = "test_unsaved must be above 0";
			sc->cfg.unsaved_keep = u;
		} else if (!strncmp(arg, "test_compact_idle=", 18)) {
			errno = 0;
			lu = strtoul(arg + 18, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[18]) || *p != '\0' || lu < 1 ||
			    lu > 3600)
				e = "test_compact_idle must be 1 to 3600 (s)";
			else
				sc->cfg.compact_idle = (unsigned)lu;
		} else if (!strncmp(arg, "test_read_fail=", 15)) {
			errno = 0;
			u = strtoumax(arg + 15, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[15]) || *p != '\0' || u == 0)
				e = "test_read_fail must be a read number from 1";
			else
				sc->test_read_fail = u;
		} else if (!strncmp(arg, "test_write_fail=", 16)) {
			if (arg[16] != '/')
				e = "test_write_fail must be an absolute path";
			else {
				sc->test_write_fail = strdup(arg + 16);
				AN(sc->test_write_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_ban_fail=", 14)) {
			if (arg[14] != '/')
				e = "test_ban_fail must be an absolute path";
			else {
				sc->test_ban_fail = strdup(arg + 14);
				AN(sc->test_ban_fail);
				e = NULL;
			}
		} else if (!strncmp(arg, "test_export_delay=", 18)) {
			errno = 0;
			lu = strtoul(arg + 18, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[18]) || *p != '\0' || lu > 10000000)
				e = "test_export_delay must be 0 to 10000000 (µs)";
			else
				sc->test_export_delay = (unsigned)lu;
		} else if (!strncmp(arg, "test_meta_delay=", 16)) {
			errno = 0;
			lu = strtoul(arg + 16, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[16]) || *p != '\0' || lu > 10000000)
				e = "test_meta_delay must be 0 to 10000000 (µs)";
			else
				sc->test_meta_delay = (unsigned)lu;
		} else if (!strncmp(arg, "test_nofile=", 12)) {
			errno = 0;
			u = strtoumax(arg + 12, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[12]) || *p != '\0' || u < 64 ||
			    u > UINT_MAX)
				e = "test_nofile must be a limit from 64";
			else
				sc->test_nofile = (unsigned)u;
#endif
		} else
			ARGV_ERR("(-s%s) unknown option \"%s\"\n", name, arg);
		if (e != NULL)
			ARGV_ERR("(-s%s) \"%s\": %s\n", name, arg, e);
	}
}
