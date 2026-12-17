/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Hogan, configuration A: a Vinyl stevedore that serves objects from RAM
 * through Vinyl's SML object methods and saves every finished object to
 * RocksDB in three primary column families, all keyed by the object's id:
 *
 *   meta	the timers and ban time, rewritten on every TTL or ban change
 *   fixed	digest, oa_present, VXID, length, flags and Vary, written once
 *   body	headers, ESI data, gzip bits and last-modified, then the body,
 *		written once, with BlobDB enabled
 *
 * The layouts are struct hogan_meta, struct hogan_fixed and struct
 * hogan_attr below. The default column family holds the bans and the id
 * mark.
 *
 * When RAM is full, an idle saved object is dropped whole: its body, struct
 * object with its headers, and its ESI data. Only struct hogan_obj (the stub)
 * stays next to the objcore. VXID, Vary, length and flags are served from
 * the stub, so lookup and the expiry thread never wait for disk; any other
 * attribute is read back from RocksDB when it is asked for, and the body on
 * the next delivery.
 *
 * Writes happen behind the request path: finished objects, metadata changes
 * and deletes go into one FIFO queue, and a single writer thread turns them
 * into batches, one rocksdb_write() per batch. Written from worker threads
 * and the expiry thread directly, saves and deletes wait for each other in
 * RocksDB's write group, and many saved objects are deleted again before
 * their memtable is flushed; a delete that finds its save still queued
 * cancels it and nothing is written at all.
 *
 * A store is restored only after a clean stop, one that wrote everything
 * the run queued and synced it. After a crash, kill -9, a panic or power
 * loss, a delete or update that was queued or in the kernel may be missing,
 * so the next start empties the store instead (see "The marker"). New bans
 * are written at once; the ban list Vinyl exports goes through the queue.
 * A batch RocksDB refuses is written again, with a growing pause, until it
 * is taken; meanwhile its objects stay in RAM.
 *
 * The allocator accounting follows Vinyl's storage_malloc.c.
 *
 * Arguments: -s name=hogan,<directory>,<ram size>[,key=value...]
 *   memtable=<bytes>	body write buffer, up to three of them; meta and
 *			fixed get a quarter of it each, up to two (default
 *			an eighth of the RAM size, at least 16M and at most
 *			256M)
 *   blockcache=<bytes>	RocksDB block cache for metadata (default 16M)
 *   sst_index=binary|fixed|partitioned
 *			SST index layout: binary, two-level for fixed only,
 *			or two-level for every column family (default binary)
 *   min_blob=<bytes>	smallest body column family value stored as a
 *			blob; the value is the attribute block and the
 *			body (default 0). Refused above 0 with disk=
 *   sync=0|1		fsync the WAL on every batch (default 0); needs
 *			wal=1
 *   wal=0|1		write the write-ahead log (default 0). With 0, no
 *			write of the run goes to the log: everything waits
 *			in the memtables for a flush, and a clean stop
 *			flushes every column family before the marker goes
 *			(hogan_stop_flush()). Bodies then reach disk once,
 *			in the blob files, instead of twice
 *   wal_sync_once=0|1	with wal=0, sync the empty log once at open, after
 *			which RocksDB no longer syncs the log's directory
 *			before every flush (default 1 with wal=0, 0 with
 *			wal=1, where 1 is refused)
 *   flush_threads=<1-4>
 *			RocksDB threads that flush memtables (default 2)
 *   small_memtable_div=<1-64>
 *			what memtable= is divided by for the write buffers
 *			of meta, fixed and tag_gen (default 4)
 *   read_filter=<0-20>	Bloom filter bits per key in table files above the
 *			last level, 0 for none (default 10)
 *   direct_reads=0|1	open SST and blob files for reading with O_DIRECT,
 *			bypassing the page cache (default 1). Buffered, the
 *			page cache becomes a second cache outside the RAM
 *			size, which then no longer describes the memory hogan
 *			uses. Fellow reads with direct I/O too
 *   direct_writes=0|1	write SST and blob files from flushes and
 *			compactions with O_DIRECT (default 1); the WAL stays
 *			buffered. Buffered, these writes filled about 12G of
 *			page cache after a 3M-object fill. On a filesystem
 *			without O_DIRECT, RocksDB will not open unless both
 *			direct options are 0
 *   blob_gc=0|1		blob garbage collection (default 1). With 0, the
 *			bodies of deleted and replaced objects are never
 *			reclaimed: for diagnosis only. Refused with disk=
 *   queue=<bytes>	most record bytes of saves waiting for the writer
 *			(body, headers and metadata); a finished
 *			fetch waits for room beyond it (default the smaller
 *			of 64M and an eighth of the RAM size). With disk=,
 *			also the largest object saved
 *   linger=<µs>		how long the writer lets a short batch fill up,
 *			from the arrival of its first record (default
 *			1000; 0 turns it off)
 *   test_read_fail=<n>	HOGAN_DEBUG builds only: the n-th RocksDB read of a
 *			reload, counted from 1, fails as if RocksDB had
 *			returned an error
 *   test_write_fail=<path>
 *			HOGAN_DEBUG builds only: while the file exists, every
 *			batch write fails as if RocksDB had returned an error
 *   test_ban_fail=<path>
 *			HOGAN_DEBUG builds only: while the file exists, the
 *			key of every new ban fails to be written
 *   test_export_delay=<µs>
 *			HOGAN_DEBUG builds only: sleep at the start of every
 *			ban list export, after Vinyl has taken its snapshot
 *   test_meta_delay=<µs>
 *			HOGAN_DEBUG builds only: sleep in a TTL or ban event
 *			that changes the saved metadata, after its first
 *			check and before it checks again and queues
 *   test_save_gate=<path>
 *			HOGAN_DEBUG builds only: while the file exists, the
 *			writer's copy of a new object waits after reading its
 *			ban and before taking its meta stripe; <path>.held is
 *			created when one starts waiting
 *   test_load_gate=<path>
 *			HOGAN_DEBUG builds only: while the file exists, the
 *			loader waits before each saved object after the first;
 *			<path>.held is created when it starts waiting. The
 *			child does not answer the manager meanwhile
 *   test_flush_fail=<path>
 *			HOGAN_DEBUG builds only: while the file exists, the
 *			flushes of a clean stop with wal=0 fail as if RocksDB
 *			had returned an error, without flushing
 *   test_late_free=<path>
 *			HOGAN_DEBUG builds only: while the file exists, up to
 *			16 frees of saved objects hold their deletes back
 *			until the end of the final close, after the marker
 *			has gone, and write them there as a free after the
 *			writer has stopped would
 *   test_restore_unclean=1
 *			HOGAN_DEBUG builds only: a start after a stop that
 *			was not clean restores the store instead of emptying
 *			it, so that tests can still check what reached disk
 *   test_tag_pending_buckets=1
 *			HOGAN_DEBUG builds only: force pending memberships
 *			into one collision chain to exercise unlinking
 *   test_tag_pending_probe=<path>
 *			HOGAN_DEBUG builds only: while the file exists, record
 *			pending lookup comparisons and completed drop misses
 *   test_nofile=<n>	HOGAN_DEBUG builds only: set the open file limit to
 *			n instead of raising it
 *   objects=<n>		target for the number of objects hogan serves,
 *			in RAM and on disk together (default off)
 *   disk=<bytes>	target for the space the database directory takes
 *			(default off); live bytes are kept to half of it.
 *			Refused if it leaves no room for garbage, if it
 *			does not fit on the filesystem, or with min_blob=
 *			above 0, memtable=0 or blob_gc=0
 *   gc_cutoff=<fraction>
 *			blob garbage collection age cutoff (default 0.25;
 *			with disk=, 4 x memtable over the live target, at
 *			most 0.1)
 *   test_write_gate=<path>
 *			HOGAN_DEBUG builds only: while the file exists, every
 *			batch write waits before it is made; <path>.held is
 *			created when one starts waiting
 *   test_free_delay=<µs>
 *			HOGAN_DEBUG builds only: sleep in every free, which
 *			mostly runs on the expiry thread
 *   test_compact_idle=<s>
 *			HOGAN_DEBUG builds only: seconds with no save before
 *			deletes ask for a compaction (default 30)
 *   test_unsaved=<bytes>
 *			HOGAN_DEBUG builds only: the keep budget for objects
 *			not saved (default an eighth of the RAM size); the
 *			hard limit is twice it
 *   test_esi_nuke=1	HOGAN_DEBUG builds only: ESI data for an object
 *			created while saves are stopped gets no RAM until
 *			nukes are allowed, as if RAM were full
 *
 * The caps. objects= and disk= are kept by removing whole objects through
 * Vinyl's LRU nuke when a new object is created (hogan_allocobj()), least
 * recently used first, up to nuke_limit per fetch. An object stops counting
 * against them when it is nuked, not when the expiry thread frees it
 * (g_nuked_pending), and a new object is created even when nothing can be
 * nuked (c_cap_over): later new objects remove that overshoot too.
 *
 * disk= is two limits. Live bytes, hogan's count of the key and value bytes
 * of its objects' records, are kept at or under half of disk= by nuking;
 * the rest is room for garbage that compaction and blob garbage collection
 * have not reclaimed yet. Physical bytes, the blocks allocated to the files
 * in the directory, are kept under disk= by not saving new objects while
 * they plus a reserve for work RocksDB already has in hand reach it, or
 * while the filesystem is too short of space for one body compaction
 * (c_disk_full). Nothing in RocksDB bounds the output of a single
 * compaction in bytes, so disk= is a target kept with headroom, not a
 * guarantee. An object larger than an eighth of the live target, or than
 * queue=, is not saved at all (c_too_big). One that is too big and has a
 * Content-Length is refused at creation, and Vinyl keeps it in Transient
 * storage for shortlived seconds.
 *
 * Objects not saved for any other reason stay in hogan's RAM, within a
 * budget: created while saves are stopped (c_disk_full) or after the
 * warning that the child is stopping (c_stop_unsaved), or found unsaved
 * when the fetch ends. Hogan's eviction cannot drop them, because they are
 * not on disk, so they are counted in real bytes. While the fetch runs,
 * objects created during a stop of saves hold a reservation that grows
 * with the body, and together with finished unsaved objects stay under the
 * hard limit, a quarter of the RAM size: a new object over it goes to
 * Transient, and a body that would grow past it fails its fetch. Their
 * allocations never make Vinyl nuke: what an LRU nuke finds is mostly
 * stubs, so it would delete saved objects for no RAM. When the fetch ends,
 * an unsaved object is kept for shortlived seconds while finished unsaved
 * objects stay within the keep budget, an eighth of the RAM size, and is
 * expired at once otherwise (hogan_allocobj(), hogan_getspace(),
 * hogan_bocdone()).
 *
 * The RAM size covers bodies and object headers only. RocksDB's memtables
 * and block cache come on top: up to 4.25 x memtable + blockcache (1104M
 * at 2G with the defaults, 152M at 256M: three body buffers, two of a
 * quarter memtable each for meta and for fixed, two of an eighth for the
 * default family, which wal=1 does not give it; tag_gen's two of a quarter
 * more with tags), plus the batch being written (up to
 * the queue size in body copies) and Vinyl's own memory. A body reload that
 * cannot get room by dropping objects goes over the RAM size (c_overcommit)
 * by about the bodies being delivered; later allocations drop objects to
 * win it back. Attributes read back for a lookup or a ban also go over it,
 * and the writer thread wins that back.
 */

#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <rocksdb/c.h>

#include "cache/cache_int.h"
#include "cache/cache_ban.h"
#include "cache/cache_obj.h"
#include "cache/cache_objhead.h"
#include "common/heritage.h"

#include "storage/storage.h"
#include "storage/storage_simple.h"

#include "vcl.h"
#include "vend.h"
#include "vnum.h"
#include "vtim.h"
#include "vrnd.h"

#include "VSC_hogan.h"
#include "hogan_api.h"
#include "hogan_generations.h"
#include "hogan_tags.h"
#include "hogan_vary.h"

#define HOGAN_STRIPES	  256
#define HOGAN_EVICT_SCAN  64
#define HOGAN_EVICT_EMPTY 16
#define HOGAN_BATCH	  256
/* A batch of nothing but metadata updates may grow to this. At sync=1 a
 * restart is bound by the writer's syncs, one per batch, and the loader
 * queues one update per object it attaches to the newest ban. Any other
 * record kind holds a batch to HOGAN_BATCH, so a save never shares a sync
 * with more than HOGAN_BATCH - 1 other records. */
#define HOGAN_META_BATCH 2048
/* The loader waits once more records than this are in the queue, unless
 * writes are failing: two metadata batches, at 128 bytes of heap a record,
 * so that one is ready while the writer syncs the other. This holds the
 * queue near the limit, not under it: the loader checks after each record
 * it adds, other producers do not wait here, and the batch the writer has
 * taken is no longer counted. */
#define HOGAN_LOAD_QUEUE (2 * HOGAN_META_BATCH)
/* New bans remembered for finding the bound of an export (struct
 * hogan_bannew). */
#define HOGAN_BAN_RING	  1024
#define HOGAN_REG_BUCKETS 256

/* Every record carries the format version. A database written in another
 * format is cleared by the loader, not converted. */
#define HOGAN_FORMAT_VERSION 5
#define HOGAN_META_MAGIC     0x354d4748 /* "HGM5" */
#define HOGAN_FIXED_MAGIC    0x35464748 /* "HGF5" */
#define HOGAN_ATTR_MAGIC     0x35414748 /* "HGA5" */

/* disk=: live bytes are kept at or under this share of it. Above about
 * 0.55, saves stopped right after a fill, when the oldest blob files still
 * hold the most garbage. */
#define HOGAN_FILL 0.5
/* disk=: an object whose records take more than the live target divided by
 * this is not saved, so that one object cannot push out much of the cache. */
#define HOGAN_TOO_BIG_DIV 8
/* Seconds from the end of one flush and compaction request to the next. */
#define HOGAN_COMPACT_GAP 5
/* The longest gap that forced requests back off to while they free
 * nothing. */
#define HOGAN_COMPACT_GAP_MAX 320
/* The gap at which saves count as stuck: two forced requests in a row
 * freed less than a memtable each. */
#define HOGAN_COMPACT_STUCK 20
/* disk=: what a full cache with no garbage at all takes in the directory,
 * as a share of live bytes: the blob files, plus the SST files and the
 * WAL beside them. Measured up to 1.17 under churn at 2G, and 1.20 at 768M
 * with the WAL held by unflushed meta records. */
#define HOGAN_FULL_RATIO 1.17
/* The reserve's body compaction, as a multiple of gc_cutoff= x the live
 * target. At a cutoff of 0.25 the largest jobs in three runs were 0.36,
 * 0.41 and 0.544 x live bytes, the last 2.18 x the cutoff. */
#define HOGAN_JOB_FACTOR 2.25
/* Seconds with no object saved before deletes alone ask for a flush and
 * compaction while saves go on. */
#define HOGAN_COMPACT_IDLE 30
/* The highest default gc_cutoff= with disk=. */
#define HOGAN_CUTOFF_MAX_DISK 0.1
/* walk= for a store with tags= that does not set it, and the shortest gap
 * in seconds between two passes. The build for running the whole test
 * suite with another default (scripts/docker-test.sh, HOGAN_WALK_SUITE)
 * walks as HOGAN_WALK_SUITE says in every tagged store that does not set
 * walk=, with a gap short enough for passes to happen during a test. */
#ifdef HOGAN_WALK_SUITE
#define HOGAN_WALK_DEFAULT HOGAN_WALK_SUITE
#define HOGAN_WALK_BASE	   0.1
/* The purge history table's smallest size there: 4 slots, so that a
 * handful of purges rebuilds it larger and passes that retire most of it
 * rebuild it smaller, in every test. */
#define HOGAN_HISTORY_MIN 4
#else
#define HOGAN_WALK_DEFAULT HOGAN_WALK_ON
#define HOGAN_WALK_BASE	   60.0
#define HOGAN_HISTORY_MIN  0
#endif
/* wal= for a store that does not set it. The build for running the test
 * suite with the write-ahead log (scripts/docker-test.sh,
 * HOGAN_WAL_SUITE=1) defaults to wal=1. */
#ifdef HOGAN_WAL_SUITE
#define HOGAN_WAL_DEFAULT HOGAN_WAL_SUITE
#else
#define HOGAN_WAL_DEFAULT 0
#endif
/* The most tags a pass can find still carried: its table of them then
 * takes 2.2M. A pass that finds more clears nothing. */
#define HOGAN_WALK_SET_MAX 65536
/* The most stale objects a pass copies out of the queued tag sets, in the
 * start's hold of tag_order_mtx, to kill after it: 32 KiB. The rest are
 * left to the hit check and the next pass. */
#define HOGAN_WALK_QUEUED_MAX 4096
/* A pass pauses its kills while more records than this wait in the
 * writer's queue or more objects in the expiry thread's inbox. Each kill
 * becomes a delete record of 120 bytes that queue= does not count. */
#define HOGAN_WALK_BACKLOG 4096
/* The most history entries retained for a running fetch. */
#define HOGAN_WALK_HELD_MAX 65536

static const char hogan_bans_key[] = "bans";
static const char hogan_ban_prefix[] = "ban+";
/* CF default: 8 bytes, big-endian. No id at or above it has been written
 * to any per-object column family, so no id that reached disk is issued
 * again, even after the newest objects are deleted, or a database in
 * another format is cleared, and the cache restarts. Moved ahead a block
 * at a time, in the batch of the first save that needs it. */
static const char hogan_idmark_key[] = "id_mark";
static const char hogan_taggen_floor_key[] = "tag_gen_floor";
static const char hogan_taggen_high_key[] = "tag_gen_high";
#define HOGAN_ID_BLOCK (1ULL << 20)

struct hogan_obj;
struct hogan_res;
struct hogan_sc;

struct hogan_fetch_state {
	struct hogan_sc *sc;
	struct busyobj	*bo;
	/* Taken before the origin is read. A tag generation and an object id
	 * are draws from this same sequence, so they can never compare equal. */
	uint64_t reservation;
	VTAILQ_ENTRY(hogan_fetch_state) list;
};

#define HOGAN_PENDING_BUCKETS 4096

struct hogan_tag_pending {
	uint64_t		  id;
	uint64_t		  reservation;
	size_t			  bytes;
	struct hogan_tagset	 *set;
	struct hogan_tag_pending *next;
};

struct hogan_purge_job {
	char *tag;
	int   result;
	int   done;
	VTAILQ_ENTRY(hogan_purge_job) list;
};

/* Maps object IDs to objcores, from OEV_INSERT to OEV_EXPIRE, for the
 * walker. Shards protect raw pointers until expiry removes its lifetime
 * reference. No table entry owns a Vinyl reference, preserving idle
 * eviction eligibility. */
struct hogan_reg {
	pthread_mutex_t	 mtx;
	struct objcore **slots;
	size_t		 capacity;
	size_t		 count;
};

/* Records are in host byte order, like the objcore fields they copy, and
 * RocksDB gives values no alignment, so each header is copied out before
 * it is read. */

/* CF meta: what a TTL or ban change rewrites. Built from the objcore and
 * the ban time alone, so a rewrite never needs struct object. */
struct hogan_meta {
	uint32_t magic;
	uint16_t version;
	uint16_t pad0;
	double	 t_origin;
	float	 ttl;
	float	 grace;
	float	 keep;
	uint32_t pad1;
	double	 ban_t;
};

/* One entry in the writer's queue. Every kind is allocated when it is
 * queued and freed once it has left the queue: by the writer after its
 * batch, or by hogan_q_detach() when a queued save is cancelled. */
struct hogan_rec {
	unsigned magic;
#define HOGAN_REC_MAGIC 0x48524543
	unsigned kind;
#define HR_SAVE	  1
#define HR_META	  2
#define HR_DELETE 3
#define HR_BANS	  4
	/* The walker's: id is its number, and the writer reports it written
	 * once everything queued before it is (walk_fenced). */
#define HR_FENCE 5
	uint64_t	id;
	struct objcore *oc; /* HR_SAVE */
	int		copied; /* HR_SAVE, writer only */
	/* HR_SAVE: its share of q_bytes until the writer has copied it,
	 * then the charge of the records written. HR_DELETE: the charge of
	 * the records deleted, for rec_bytes. */
	uint64_t qbytes;
	/* HR_META: in the record, so an update is one allocation. */
	struct hogan_meta meta;
	/* HR_BANS: Vinyl's exported list, and the bound of the ban+ keys it
	 * replaces: those numbered below it (hogan_banexport()). */
	uint8_t *bans;
	unsigned banslen;
	uint64_t bound;
	VTAILQ_ENTRY(hogan_rec) list;
};

/* What every object stored by hogan keeps for its whole life. It is kept
 * to 48 bytes plus the Vary string, because there is one per cached
 * object; everything needed only while the body is in RAM lives in struct
 * hogan_res instead.
 *
 * It also holds copies of the attributes Vinyl reads without a reference
 * or without asking for the body: VXID (the expiry thread, with no lock),
 * Vary (every lookup, under oh->mtx), LEN and FLAGS. hogan_getattr()
 * serves those four from here, so they never need struct object.
 *
 * It is made by hogan_setattr() when the fetch sets OA_HEADERS, after
 * OA_VARY and OA_VXID and before HSH_Unbusy() hands the object to the
 * expiry thread under exphdl->mtx, so that thread always sees it. Private
 * and hit-for-miss objects get none (priv2 stays 0) and are left to SML
 * throughout, as are objects whose stub could not be allocated or whose
 * Vary does not fit in vary_len. */
struct hogan_obj {
	uint16_t magic;
#define HOGAN_OBJ_MAGIC 0x484f
	/* Changed only with atomic or/and, because the bits change under
	 * different locks: SAVED_VALID under a meta stripe, PERSISTED,
	 * EVICTED and LISTED under res_mtx, FA_FINAL in hogan_bocdone()
	 * under none, STUB and BROKEN under the reload stripe (and res_mtx
	 * when an eviction sets STUB), EXPIRING under the reload stripe,
	 * UNCOUNTED, NUKED, REFUSED and UNSAVED under q_mtx. */
	uint16_t flags;
#define HO_F_PERSISTED	 (1U << 0)
#define HO_F_EVICTED	 (1U << 1) /* body not in RAM */
#define HO_F_LISTED	 (1U << 2)
#define HO_F_SAVED_VALID (1U << 3)
#define HO_F_FA_FINAL	 (1U << 4) /* fa_len, fa_flags copied */
	/* No struct object: oc->stobj->priv is NULL. Implies EVICTED. */
#define HO_F_STUB (1U << 5)
	/* The expiry thread has sent OEV_EXPIRE, so only the expiry
	 * reference keeps the object and it must not be evicted again. */
#define HO_F_EXPIRING (1U << 6)
	/* Rebuilt as a placeholder after a failed read; never listed. */
#define HO_F_BROKEN (1U << 7)
	/* No longer in g_objects and g_live_bytes: nuked or freed. */
#define HO_F_UNCOUNTED (1U << 8)
	/* Nuked by Vinyl's LRU, and in g_nuked_pending until it is freed. */
#define HO_F_NUKED (1U << 9)
	/* Created while saves were stopped, and still fetched: charged is
	 * its share of g_unsaved_fetch_bytes. Implies UNCOUNTED. */
#define HO_F_REFUSED (1U << 10)
	/* Finished and not saved: charged is its share of g_unsaved_bytes.
	 * Implies UNCOUNTED. */
#define HO_F_UNSAVED (1U << 11)
	/* Present in the non-owning id registry. */
#define HO_F_REGISTERED	 (1U << 12)
#define HO_F_TAGGED	 (1U << 13)
#define HO_F_TAG_INVALID (1U << 14)
/* vary_len is a dictionary index rather than an inline byte length. */
#define HO_F_SHARED_VARY (1U << 15)
	/* OA_FLAGS, valid with FA_FINAL. */
	uint8_t fa_flags;
	/* Write-behind state, under q_mtx. A byte of its own, never part of
	 * the atomic flags word, because q_mtx is not the lock those
	 * flags change under. */
	uint8_t qstate;
#define HQ_NONE	   0 /* not saved, nothing queued */
#define HQ_QUEUED  1 /* save waiting in the queue */
#define HQ_COPYING 2 /* writer is reading the body */
#define HQ_SAVED   3 /* in a batch, or already on disk */
	uint16_t vary_len;
	uint64_t id;
	/* OA_VXID and OA_LEN in their stored form (big-endian). OA_LEN is
	 * also the body length, and is valid with FA_FINAL: the fetch is
	 * still writing it until hogan_bocdone() copies it. */
	uint8_t fa_vxid[8];
	uint8_t fa_len[8];
	/* A hash of the timers and ban time in the newest meta record written
	 * or queued, so an event that changes neither (OEV_TTLCHG follows
	 * every insert into the expiry heap) skips the rewrite. Read and
	 * written under the meta stripe; SAVED_VALID is clear until the
	 * writer has built the first record, and events before that are left
	 * to the writer, which reads the objcore when it copies. 64 bits
	 * because a collision skips a real change: if that change is a soft
	 * purge, the object comes back fresh after a restart.
	 *
	 * An object with UNSAVED is never saved and has no such record, so
	 * for it the field says instead whether hogan itself expired it for
	 * the unsaved budget (HOGAN_UNSAVED_EXPIRED) or not (0): the struct
	 * has no bit or byte left for that. Read and written atomically,
	 * under no lock. */
	uint64_t saved_hash;
#define HOGAN_UNSAVED_EXPIRED 1
	/* What this object adds to g_live_bytes: an estimate from
	 * hogan_allocobj() until its save is queued, then the size of its
	 * records, and 0 once it will not be saved or no longer counts. The
	 * caps need it to take an object off again when it is nuked or
	 * freed, and a stub has nothing else to work it out from. A saved
	 * object that no longer counts keeps the size of its records, which
	 * its delete takes off rec_bytes: a nuked object's records stay on
	 * disk until it is freed. With
	 * REFUSED or UNSAVED, which keep it out of the live bytes, it is the
	 * object's share of the unsaved bytes instead. Under q_mtx once the
	 * object is visible. */
	uint64_t charged;
	uint8_t	 vary[]; /* OA_VARY, vary_len bytes */
};

/* Only while something of the object can be evicted: made with the
 * hogan_obj, freed by an eviction, made again by a reload. That is while
 * struct object is in RAM, with or without its body. An object with
 * nothing in RAM to evict costs just its hogan_obj. */
struct hogan_res {
	struct objcore *oc;
	VTAILQ_ENTRY(hogan_res) list; /* res_list, under res_mtx */
	vtim_real touched;
	/* The batch this object was saved in. Its body may only be dropped
	 * once RocksDB has that batch (written_seq). */
	uint64_t save_seq;
	/* The queued save, under q_mtx. Set only while qstate is HQ_QUEUED,
	 * so that hogan_q_detach() can take it out of the queue. */
	struct hogan_rec *save;
	/* Sorted distinct tag digests cached while the object is resident,
	 * protected by res_mtx. */
	struct hg_digest *digests;
	uint16_t	  ndigests;
};

_Static_assert(sizeof(struct hogan_obj) == 48, "hogan_obj grew");
/* README.md gives this as the cost of each queued delete or metadata
 * update. */
_Static_assert(sizeof(struct hogan_rec) == 120, "hogan_rec grew");
_Static_assert(sizeof(struct hogan_res) == 64, "hogan_res grew");

/* Serialises building and queueing the metadata of one object, so a TTL or
 * ban change cannot be overtaken by an older record. The event callback
 * takes it with oh->mtx held (BAN_CheckObject in HSH_Lookup), so nothing
 * that can block on oh->mtx, on disk or on queue room may be done under
 * it. q_mtx nests inside, held briefly; ban_mtx only on the fallback in
 * hogan_meta_lock().
 *
 * gen moves with every record built under the stripe, and with every event
 * left to the writer's copy, for hogan_meta_lock(). Written under mtx, and
 * also read without it. */
struct hogan_mstripe {
	pthread_mutex_t mtx;
	uint64_t	gen;
};

/* A ban reported with BI_NEW: its time and the sequence number of its
 * ban+ key. hogan_banexport() looks the newest ban of an export up here to
 * learn which keys the export replaces. */
struct hogan_bannew {
	vtim_real t;
	uint64_t  seq;
};

struct hogan_sc {
	unsigned magic;
#define HOGAN_SC_MAGIC 0x686f6761
	char	 *path;
	VCL_BYTES mem_max;
	size_t	  memtable;
	size_t	  blockcache;
	uint64_t  min_blob;
	int	  sync;
	int	  wal;
	int	  direct_reads;
	int	  direct_writes;
	int	  blob_gc;
	double	  gc_cutoff;
	int	  max_open_files;
	/* The caps; 0 when off. */
	uint64_t cap_objects;
	uint64_t cap_disk;
	uint64_t live_target; /* cap_disk x HOGAN_FILL */
	uint64_t too_big;
	/* Atomic. The objects with records on disk and the sum of their
	 * hogan_fixed_charge(): what the loader restored, plus each save and
	 * less each delete once the writer has written it. A clean stop
	 * writes them to HOGAN_CLOSED, for the next start to skip the
	 * capacity scan when they fit. */
	uint64_t rec_objects;
	uint64_t rec_bytes;
	/* What hogan_store_open() and hogan_db_open() made of HOGAN_CLOSED:
	 * one of these, and the figures when it is usable. */
	unsigned closed_state;
#define HOGAN_CLOSED_NONE    0 /* no file */
#define HOGAN_CLOSED_OK	     1
#define HOGAN_CLOSED_BAD     2 /* unreadable */
#define HOGAN_CLOSED_UNCLEAN 3 /* the marker was there */
#define HOGAN_CLOSED_CHANGED 4 /* the store was written after it */
	uint64_t closed_seq;
	uint64_t closed_objects;
	uint64_t closed_bytes;
	/* Atomic. The blocks of the database directory at the last scan,
	 * the batch bytes written since that scan started, and the reserve.
	 * The gauges thread sets the first and the last, and takes what it
	 * saw of the second off again once the scan is published. */
	uint64_t disk_scanned;
	uint64_t disk_written;
	/* Atomic: the filesystem has less free space than one body
	 * compaction needs, so saves stop whatever disk= says. */
	int fs_short;
	/* Atomic: an object was refused for disk= since the gauges thread
	 * last looked. The refusals count the object's own size and the
	 * scan does not, so without this every new object could be refused
	 * while the scan said saves go on, and no forced compaction or last
	 * resort would follow. */
	int refused;
	/* The gauges thread's own: when a shortage was last logged, and
	 * whether its end is still to be logged. */
	vtim_mono fs_logged;
	int	  fs_said;
	uint64_t  disk_reserve;
	/* Running average of the record bytes of recent saves: the expected
	 * size of a new object without a Content-Length. Atomic; a lost
	 * update between two fetches does not matter. */
	uint64_t avg_bytes;
	/* Objects not saved: a finished one is kept while u_bytes stays
	 * within unsaved_keep, and a new one created during a stop is
	 * admitted, and its body grows, while u_bytes + u_fetch stays within
	 * unsaved_max. Both sums are under q_mtx. */
	uint64_t unsaved_keep;
	uint64_t unsaved_max;
	uint64_t u_bytes;
	uint64_t u_fetch;
#ifdef HOGAN_DEBUG
	uint64_t test_read_fail;
	uint64_t test_reads; /* atomic */
	char	*test_write_fail;
	unsigned test_nofile;
	char	*test_write_gate;
	char	*test_flush_fail;
	char	*test_late_free;
	uint64_t test_late_ids[16];
	unsigned test_late_n; /* atomic */
	unsigned test_free_delay; /* µs */
	unsigned test_esi_nuke;
	char	*test_ban_fail;
	unsigned test_export_delay; /* µs */
	unsigned test_meta_delay; /* µs */
	char	*test_save_gate;
	char	*test_tag_save_fail;
	char	*test_tag_gen_fail;
	char	*test_tag_gen_ambiguous;
	char	*test_tag_gen_gate;
	char	*test_tag_pending_probe;
	unsigned test_tag_pending_one_bucket;
	uint64_t test_tag_read_fail;
	uint64_t test_tag_reads; /* atomic */
	char	*test_tag_record_corrupt;
	char	*test_tag_record_missing;
	char	*test_load_gate;
	unsigned test_restore_unclean;
	char	*test_walk_now;
	char	*test_walk_gate;
	size_t	 test_walk_set_max;
	unsigned test_walk_nokill;
	char	*test_walk_record_corrupt;
	uint64_t test_walk_iter_fail;
	size_t	 test_walk_queued_max;
	size_t	 test_walk_held_max;
	unsigned test_walk_backlog;
	char	*test_walk_kill_id;
	char	*test_insert_gate;
	char	*test_publish_gate;
	char	*test_fetch_end_gate;
	char	*test_walk_sync_fail;
	char	*test_walk_retire_fail;
	double	 test_walk_wait; /* s, 0 for the default */
	char	*test_stale_gate;
	char	*test_free_gate;
	char	*test_write_step;
	size_t	 test_tag_trim;
	char	*test_tag_trim_gate;
#endif

	const struct stevedore *stv;
	struct VSC_hogan       *stats;
	/* tags= enables exact response-header tags for this store. Pending sets
	 * remain visible until their atomic save batch commits. */
	char	*tags_header;
	unsigned sst_index;
	/* RocksDB tuning (hogan_tuning_arg()); hogan_init() sets the
	 * defaults. */
	/* Bloom filter bits per key for table files above the last level;
	 * 0 for no filters. */
	unsigned read_filter;
	/* L0 index and filter blocks stay pinned in their table readers. */
	unsigned read_pin_l0;
	/* With wal=0, one sync of the empty log at open. */
	unsigned wal_sync_once;
	/* The store's own options named wal_sync_once=. */
	unsigned wal_sync_once_own;
	/* Flush threads; compactions keep the three that four jobs give. */
	unsigned flush_threads;
	/* What memtable= is divided by for the buffers of meta, fixed and
	 * tag_gen. */
	unsigned small_memtable_div;
	/* Full body memtables waiting for a flush before writes stop. */
	unsigned body_memtables;
	unsigned tag_max_count;
	size_t	 tag_max_bytes;
	uint64_t tag_pending_bytes;
	uint64_t tag_pending_limit;
	uint64_t tag_history_cap;
	/* The history table's smallest size in slots; 0 for hg_map_new()'s. */
	size_t	 tag_history_min;
	unsigned tag_fetch_count;
	unsigned tag_fetch_limit;
	/* The lock order is tag_change_mtx, tag_order_mtx, tag_view_mtx.
	 *
	 * Whoever changes the purge history in RAM holds tag_change_mtx
	 * throughout: the purge writer for the whole of a purge, and the
	 * walker for each hold in which it may retire entries or shrink the
	 * table, never across a pause between holds. Every change is also
	 * made under tag_order_mtx and tag_view_mtx, so readers under either
	 * see none half made. tag_change_mtx lets the purge writer read the history
	 * with tag_order_mtx free, to choose a trim's entries while fetches
	 * go on. Start-up loads the history before any of these threads runs.
	 *
	 * Order serializes reservations and RAM publication. Change keeps the
	 * published invalidation stable until its durable write finishes; view
	 * protects readers without holding them behind that write. */
	pthread_mutex_t tag_change_mtx;
	pthread_mutex_t tag_order_mtx;
	/* Threads waiting in hogan_order_lock() or hogan_change_lock(). */
	unsigned	order_waiting;
	pthread_mutex_t tag_view_mtx;
	uint64_t	tag_epoch;
	uint64_t	tag_gen_high;
	uint64_t	tag_purge_counter;
	/* Raised before an ambiguous history write is reported. This is a
	 * process-local fence; a new child still needs external replay before
	 * deployment can put its restored store back into cache service. */
	int	       tag_uncertain;
	int	       tag_readiness_required;
	int	       tag_startup_unready;
	char	       tag_incarnation[33];
	struct hg_map *tag_gen;
	VTAILQ_HEAD(, hogan_fetch_state) tag_fetches;
	struct hogan_tag_pending **tag_pending;
	pthread_mutex_t		   tag_purge_mtx;
	pthread_cond_t		   tag_purge_cond;
	VTAILQ_HEAD(, hogan_purge_job) tag_purges;
	unsigned  tag_purge_count;
	int	  tag_purge_stop;
	int	  tag_purge_started;
	pthread_t tag_purger;
	/* walk=: the background pass over the saved tag records. */
	unsigned walk;
#define HOGAN_WALK_OFF	 0
#define HOGAN_WALK_COUNT 1
#define HOGAN_WALK_KILL	 2
#define HOGAN_WALK_ON	 3
	int walk_set;
	/* Seconds; see hogan_walk_next(). */
	double	  walk_base;
	int	  walker_started;
	int	  walker_joined;
	pthread_t walker;
	/* The walker sleeps on walk_cond, which hogan_close() signals once
	 * closing is set, so that no sleep holds up a stop. */
	pthread_mutex_t walk_mtx;
	pthread_cond_t	walk_cond;

	struct lock mtx;
	VCL_BYTES   mem_alloc;

	pthread_mutex_t res_mtx;
	VTAILQ_HEAD(, hogan_res) res_list;

	/* See struct hogan_reg. Never held while calling into RocksDB. */
	struct hogan_reg reg[HOGAN_REG_BUCKETS];

	/* Serialise reloads of one object, its eviction (trylocked) and the
	 * OEV_EXPIRE mark. Held across a RocksDB
	 * read and hogan_alloc_ram(). An attribute reload takes it under
	 * oh->mtx, so whoever holds it must never wait for an oh->mtx. */
	pthread_mutex_t	     stripes[HOGAN_STRIPES];
	struct hogan_mstripe meta_stripes[HOGAN_STRIPES];

	uint64_t next_id;
	/* Writer thread only: the mark as queued in a batch, and as last
	 * written. A failed batch puts the first back to the second. */
	uint64_t id_mark;
	uint64_t id_mark_written;
	/* next_id when the database was opened, above every record then on
	 * disk. Nothing this run creates is saved before the loader ends. */
	uint64_t load_hi;
	int	 tag_load_failed;
	/* The next ban+ key's sequence number. Taken in hogan_baninfo(),
	 * which Vinyl calls under ban_mtx, so the order of the keys is the
	 * order of the bans in Vinyl's list. */
	uint64_t ban_seq;
	/* The newest HOGAN_BAN_RING bans reported with BI_NEW, oldest
	 * overwritten first; ring_n counts every one ever added, and
	 * ring_gone_t is the latest time of any overwritten. Under ring_mtx,
	 * a leaf taken under ban_mtx by hogan_baninfo(). */
	pthread_mutex_t	    ring_mtx;
	struct hogan_bannew ring[HOGAN_BAN_RING];
	uint64_t	    ring_n;
	vtim_real	    ring_gone_t;
	int		    closing;
	pthread_t	    loader;
	/* Read by hogan_open() before BAN_Compile(): the newest ban, its
	 * time, and the time of the newest ban that still has tests (0 for
	 * none). load_ban is used by the loader only, which runs inside
	 * hogan_open(), under the hold on the ban list that Vinyl keeps until
	 * BAN_Compile(). */
	struct ban *load_ban;
	vtim_real   load_ban_t;
	vtim_real   load_pending_t;

	/* Write-behind queue. A leaf lock: nothing else is taken while it is
	 * held. */
	pthread_mutex_t q_mtx;
	pthread_cond_t	q_work; /* writer waits for records */
	pthread_cond_t	q_done; /* copies done, room freed */
	VTAILQ_HEAD(, hogan_rec) queue;
	unsigned	q_len; /* records in queue */
	struct timespec q_first_t; /* CLOCK_MONOTONIC, when q_len
						 * last left 0 */
	unsigned	linger; /* µs */
	/* Producers signal q_work only when the writer can be waiting for
	 * them: idle on an empty queue, or lingering and the batch is full
	 * or someone waits for room. Every wait clears its flag after. */
	int w_idle;
	int w_linger;
	/* Pausing before it writes a failed batch again. */
	int w_backoff;
	/* The writer's last batch write failed and it is trying again. */
	int	 q_failing;
	unsigned q_waiters; /* producers waiting for room */
	/* An attribute reload went over mem_max: the writer drops the
	 * overshoot before it waits again. */
	int	  q_reclaim;
	size_t	  q_cap;
	size_t	  q_bytes; /* record bytes of saves queued,
						 * not copied */
	unsigned  q_items; /* queued or not yet written */
	int	  q_stop;
	int	  q_running;
	pthread_t writer;
	uint64_t  batch_seq; /* writer thread only */
	/* Set by the writer once a batch has been given up while stopping;
	 * others read it under q_mtx after q_running has gone to 0. */
	int q_lost;
	/* The number of the newest walker fence written, by a batch that
	 * came after no batch given up. Under q_mtx. */
	uint64_t walk_fenced;
	/* The ban list export still in the queue, not yet taken by the
	 * writer; there is at most one. Under q_mtx. */
	struct hogan_rec *q_bans;
	/* The highest bound of a ban list export put in a batch, 0 for none.
	 * Writer only until q_running is 0, then under q_mtx. */
	uint64_t bans_bound;
	/* Once q_running is 0, held from taking an export to writing it, so
	 * that two are written in the order they were taken. Taken before
	 * q_mtx. */
	pthread_mutex_t bans_mtx;

	/* The RocksDB gauges get a thread of their own: the writer blocks
	 * inside rocksdb_write() during a write stall, which is when they
	 * matter most. */
	pthread_t	gauges;
	pthread_mutex_t g_mtx;
	pthread_cond_t	g_cond;
	int		g_stop;
	/* disk=: flushes and compactions asked for so that deletes free
	 * space, on a thread of their own because both calls block. Under
	 * g_mtx. */
	pthread_t      compactor;
	pthread_cond_t c_cond;
	int	       c_want;
#define HC_IDLE	 1 /* deletes in a quiet cache */
#define HC_FORCE 2 /* saves stopped */
#define HC_FLUSH 3 /* saves stopped, filesystem short */
	int	  c_busy;
	vtim_mono c_done;
	uint64_t  c_del_seen; /* del_seq at the last request */
	/* Seconds from one request to the next, and for a forced request
	 * still to be judged, the scanned bytes when it was made. */
	double	 c_gap;
	uint64_t c_forced_from;
	int	 c_forced_judge;
	/* stuck_bytes when the last request was made. */
	uint64_t c_stuck_seen;
	/* Atomic: saves are stopped and compaction is not freeing anything
	 * (hogan_compact_maybe()), and the bytes allocobj has nuked for it. */
	int	 stuck;
	uint64_t stuck_bytes;
	unsigned compact_idle; /* s */
	/* Atomic, set by the writer: when it last saved an object, in ms of
	 * VTIM_mono(), and how many deletes it has written. */
	uint64_t last_save_ms;
	uint64_t del_seq;
	/* The gauges thread's own: the last scan could not read the
	 * directory, and when the last scan began. */
	int	  scan_failed;
	vtim_mono scan_t;
	/* Every batch up to this one is written: in the WAL, or with wal=0 in
	 * the memtables, which reads see as well. Atomic. */
	uint64_t written_seq;

	rocksdb_t			    *db;
	rocksdb_options_t		    *dbopt;
	rocksdb_options_t		    *defaultopt;
	rocksdb_options_t		    *metaopt;
	rocksdb_options_t		    *fixedopt;
	rocksdb_options_t		    *fixedcfopt;
	rocksdb_options_t		    *bodyopt;
	rocksdb_cache_t			    *cache;
	rocksdb_block_based_table_options_t *bbto;
	rocksdb_column_family_handle_t	    *cf_default;
	rocksdb_column_family_handle_t	    *cf_meta;
	rocksdb_column_family_handle_t	    *cf_fixed;
	rocksdb_column_family_handle_t	    *cf_body;
	rocksdb_column_family_handle_t	    *cf_tag_gen;
	/* Immutable entries live until the store has stopped every object and
	 * worker. A full table falls back to the object's inline representation. */
	struct hogan_vary *vary;
	/* Every column family keyed by object id. Deletes and clears go
	 * through this list, never through the handles one by one. */
#define HOGAN_OBJ_CFS 3
	rocksdb_column_family_handle_t *obj_cfs[HOGAN_OBJ_CFS];
	rocksdb_writeoptions_t	       *wopt;
	/* For writes made after the writer has gone; see hogan_unclean(). */
	rocksdb_writeoptions_t *wopt_sync;
	rocksdb_readoptions_t  *ropt;

	/* The marker; see hogan_store_open(). dir_fd is the database
	 * directory, held open and flock()ed for the life of the child. */
	int dir_fd;
	/* A leaf. unclean: something this run wrote may not be on disk, so
	 * the marker stays. marker_gone: a clean stop has removed it. */
	pthread_mutex_t marker_mtx;
	int		unclean;
	int		marker_gone;
	/* Every id issued is below this, as the marker says. Under
	 * tag_order_mtx once fetches can start. */
	uint64_t id_promised;
	/* This start emptied the store, and the old marker's promise, where
	 * its ids start. */
	int	 wiped;
	uint64_t wipe_next_id;
	/* Files moved aside by a wipe and not yet deleted; only the
	 * wiper changes it once it runs. */
	uint64_t  wipe_files;
	int	  wiper_started;
	int	  wiper_stop; /* atomic */
	pthread_t wiper;
	/* One past the highest ban key that failed to write and that no
	 * written export holds yet, 0 for none. Under q_mtx. */
	uint64_t ban_unsaved;
};

struct hogan_st {
	unsigned magic;
#define HOGAN_ST_MAGIC 0x48535432
	struct storage	 s;
	size_t		 sz;
	struct hogan_sc *sc;
	/* Only the allocation containing struct object owns a resident record.
	 * Chunks never publish one, so cold stubs retain no extra pointer. */
	struct hogan_res *res;
};

static void hogan_unclean(struct hogan_sc *, const char *);
static void hogan_id_promise_locked(struct hogan_sc *, uint64_t);

static inline int hogan_closing(const struct hogan_sc *sc)
{
	return __atomic_load_n(&sc->closing, __ATOMIC_ACQUIRE);
}

/* tag_order_mtx for every thread but the walker, which looks at the
 * history in a run of short holds and pauses between two only while a
 * thread waits here (hogan_walk_give_way()). The count is a hint read
 * without the mutex: a thread that has failed the trylock and not yet
 * counted itself waits one more hold. In test builds the wait is
 * measured, and the gauge is written holding the mutex. */
static void hogan_order_lock(struct hogan_sc *sc)
{
#ifdef HOGAN_DEBUG
	vtim_mono t0;
	uint64_t  us;
#endif
	int r;

	r = pthread_mutex_trylock(&sc->tag_order_mtx);
	if (r == 0)
		return;
	assert(r == EBUSY);
#ifdef HOGAN_DEBUG
	t0 = VTIM_mono();
#endif
	(void)__atomic_add_fetch(&sc->order_waiting, 1, __ATOMIC_RELAXED);
	PTOK(pthread_mutex_lock(&sc->tag_order_mtx));
	(void)__atomic_sub_fetch(&sc->order_waiting, 1, __ATOMIC_RELAXED);
#ifdef HOGAN_DEBUG
	us = (uint64_t)((VTIM_mono() - t0) * 1e6);
	if (us > sc->stats->g_test_order_wait_max_us)
		sc->stats->g_test_order_wait_max_us = us;
	if (us >= 1000)
		(void)__atomic_add_fetch(&sc->stats->c_test_order_wait_1ms, 1, __ATOMIC_RELAXED);
#endif
}

#ifdef HOGAN_DEBUG
/* The store whose tag_change_mtx this thread holds, so that test builds
 * check the rule at every change: a change made without it could race the
 * purge writer's choice of a trim, and no test could time that. */
static __thread const struct hogan_sc *hogan_change_holder;
#define HOGAN_CHANGE_HELD(sc) assert(hogan_change_holder == (sc))
#else
#define HOGAN_CHANGE_HELD(sc) ((void)0)
#endif

/* Counted in order_waiting like hogan_order_lock(): a purge waiting here
 * while the walker looks at the history is what the walker gives way
 * to. */
static void hogan_change_lock(struct hogan_sc *sc)
{
	int r;

	r = pthread_mutex_trylock(&sc->tag_change_mtx);
	if (r != 0) {
		assert(r == EBUSY);
#ifdef HOGAN_DEBUG
		(void)__atomic_add_fetch(&sc->stats->c_test_change_wait, 1, __ATOMIC_RELAXED);
#endif
		(void)__atomic_add_fetch(&sc->order_waiting, 1, __ATOMIC_RELAXED);
		PTOK(pthread_mutex_lock(&sc->tag_change_mtx));
		(void)__atomic_sub_fetch(&sc->order_waiting, 1, __ATOMIC_RELAXED);
	}
#ifdef HOGAN_DEBUG
	hogan_change_holder = sc;
#endif
}

static void hogan_change_unlock(struct hogan_sc *sc)
{

#ifdef HOGAN_DEBUG
	hogan_change_holder = NULL;
#endif
	PTOK(pthread_mutex_unlock(&sc->tag_change_mtx));
}

_Static_assert(sizeof(struct hogan_st) == 80, "hogan_st grew");

/* The records below name every object attribute Vinyl has. One added to
 * obj_attr.h must fail the build here, not be dropped from every save. */
#define OBJ_FIXATTR(U, l, s) +(s)
enum {
	HOGAN_FA_BYTES = 0
#include "tbl/obj_attr.h"
};
#define OBJ_VARATTR(U, l) +1
enum {
	HOGAN_VA_COUNT = 0
#include "tbl/obj_attr.h"
};
#define OBJ_AUXATTR(U, l) +1
enum {
	HOGAN_AA_COUNT = 0
#include "tbl/obj_attr.h"
};
_Static_assert(HOGAN_FA_BYTES == 8 + 8 + 1 + 32 + 8 && HOGAN_VA_COUNT == 2 && HOGAN_AA_COUNT == 1,
    "Vinyl's object attributes changed");

/* Hogan must run on stock Vinyl. Against a build tree patched with an
 * OEV_PUBLISH event or an extra object flag it would still compile, and
 * its tests would pass on behaviour stock Vinyl does not have. */
#ifdef OEV_PUBLISH
#error "Vinyl was built with the OEV_PUBLISH patch; rebuild it unpatched"
#endif
#define OBJ_FLAG(U, l, v) | (v)
enum {
	HOGAN_OF_BITS = 0
#include "tbl/obj_attr.h"
};
_Static_assert(HOGAN_OF_BITS == ((1 << 1) | (1 << 2) | (1 << 3) | (1 << 4)),
    "Vinyl's object flags changed: a patched build, or a new Vinyl");

/* CF fixed: written once, in the save's batch, and never rewritten. A
 * column family of its own, not a second key in meta, so that compactions
 * driven by meta rewrites never carry these records along, and a lookup
 * of the Vary string reads blocks that only change on save and delete.
 * It has no BlobDB, so the record stays in the SST. */
struct hogan_fixed {
	uint32_t magic;
	uint16_t version;
	uint16_t oa_present;
	uint8_t	 digest[DIGEST_LEN];
	uint8_t	 fa_len[8]; /* OA_LEN, as stored */
	uint8_t	 fa_vxid[8]; /* OA_VXID, as stored */
	uint16_t vary_len;
	uint8_t	 fa_flags; /* OA_FLAGS */
	/* Bit zero agrees with the packed tag payload. Rejecting other bits
	 * prevents an unknown record layout from being restored as format 5. */
	uint8_t flags;
	/* The headers and ESI data in front of the body in the body record,
	 * so the loader can count the object's size for the caps without
	 * reading that record. */
	uint32_t attr_len;
	/* followed by vary_len bytes of OA_VARY */
};

/* CF body: the value starts with this, then headers_len bytes of
 * OA_HEADERS, esidata_len bytes of OA_ESIDATA and the body, whose length
 * is the fixed record's OA_LEN. One Get returns all of it. */
struct hogan_attr {
	uint32_t magic;
	uint16_t version;
	uint16_t pad;
	uint32_t headers_len;
	uint32_t esidata_len;
	uint8_t	 fa_gzipbits[32];
	uint8_t	 fa_lastmodified[8];
};

_Static_assert(sizeof(struct hogan_meta) == 40, "hogan_meta size");
_Static_assert(sizeof(struct hogan_fixed) == 64, "hogan_fixed size");
_Static_assert(sizeof(struct hogan_attr) == 56, "hogan_attr size");

/* The key and value bytes of one object's three records: what it counts in
 * g_live_bytes once its save is queued. */
static inline uint64_t hogan_rec_bytes(uint64_t body_len, unsigned vary_len, uint64_t attr_len)
{

	return 3 * 8 + sizeof(struct hogan_meta) + sizeof(struct hogan_fixed) + vary_len + 4 +
	    sizeof(struct hogan_attr) + attr_len + body_len;
}

static inline uint64_t	  hogan_mix(uint64_t);
static struct obj_methods hogan_methods;
static struct VSC_lck	 *lck_hogan;
static struct hogan_sc	 *hogan_tag_store(const char *);
static int		  hogan_tag_begin_fetch_inner(const struct vrt_ctx *, const char *);
static int hogan_tag_invalidate_inner(const struct vrt_ctx *, const char *, const char *);
static int hogan_tag_set_stale_locked(
    const struct hogan_sc *, uint64_t, const struct hogan_tagset *);
static int hogan_tag_digests_stale_locked(
    const struct hogan_sc *, uint64_t, const struct hg_digest *, unsigned);
static int hogan_fixed_tags(
    const char *, size_t, struct hogan_fixed *, const struct hg_digest **, unsigned *);
static int hogan_tag_304_source_stale_locked(struct hogan_sc *, struct objcore *);

/* VMOD entry points live in the extension so every VMOD instance observes
 * one store registry and one purge order. The VMOD wrapper turns failures
 * into VCL failure (begin_fetch) or false (invalidate). */
int hogan_tag_begin_fetch(const struct vrt_ctx *ctx, const char *store)
{
	return hogan_tag_begin_fetch_inner(ctx, store);
}

int hogan_tag_invalidate(const struct vrt_ctx *ctx, const char *store, const char *tag)
{

	return hogan_tag_invalidate_inner(ctx, store, tag);
}

int hogan_tag_ready(const char *store)
{
	struct hogan_sc *sc;
	int		 ready;

	sc = hogan_tag_store(store);
	if (sc == NULL || sc->tags_header == NULL || !sc->tag_purge_started)
		return 0;
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	ready = !sc->tag_uncertain && !sc->tag_startup_unready;
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	return ready;
}

const char *hogan_tag_incarnation(const char *store)
{
	struct hogan_sc *sc;

	sc = hogan_tag_store(store);
	if (sc == NULL || !sc->tag_readiness_required)
		return NULL;
	return sc->tag_incarnation;
}

int hogan_tag_reconcile(const char *store, const char *incarnation)
{
	struct hogan_sc *sc;
	int		 result = -1;

	sc = hogan_tag_store(store);
	if (sc == NULL || incarnation == NULL || !sc->tag_readiness_required)
		return -1;
	/* Publication and admission hold tag_order_mtx before tag_view_mtx. The
	 * reconciliation transition uses the same order so a fetch cannot slip
	 * between the external assertion and the new readiness epoch. */
	hogan_order_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	if (!sc->tag_uncertain && sc->tag_startup_unready && sc->tag_epoch != UINT64_MAX &&
	    !strcmp(sc->tag_incarnation, incarnation)) {
		sc->tag_startup_unready = 0;
		sc->stats->g_tag_startup_unready = 0;
		sc->tag_epoch++;
		result = 0;
	}
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	return result;
}

static inline struct hogan_obj *hogan_ho(const struct objcore *oc)
{
	struct hogan_obj *ho;

	CAST_OBJ_NOTNULL(ho, (void *)oc->stobj->priv2, HOGAN_OBJ_MAGIC);
	return ho;
}

static inline struct hogan_sc *hogan_sc_of(const struct objcore *oc)
{
	struct hogan_sc *sc;

	CHECK_OBJ_NOTNULL(oc->stobj->stevedore, STEVEDORE_MAGIC);
	CAST_OBJ_NOTNULL(sc, oc->stobj->stevedore->priv, HOGAN_SC_MAGIC);
	return sc;
}

const char *hogan_tag_object_id(const struct vrt_ctx *ctx)
{
	const struct objcore *oc;

	if (ctx == NULL || ctx->req == NULL || ctx->ws == NULL || (oc = ctx->req->objcore) == NULL)
		return NULL;
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore == NULL || oc->stobj->priv2 == 0 ||
	    oc->stobj->stevedore->methods != &hogan_methods)
		return NULL;
	return WS_Printf(ctx->ws, "%ju", (uintmax_t)hogan_ho(oc)->id);
}

static inline void hogan_key(uint64_t id, char key[8])
{
	int i;

	/* Big-endian, so RocksDB order matches allocation order. */
	for (i = 7; i >= 0; i--) {
		key[i] = (char)(id & 0xff);
		id >>= 8;
	}
}

static inline uint64_t hogan_key_id(const char *key)
{
	uint64_t id = 0;
	int	 i;

	for (i = 0; i < 8; i++)
		id = (id << 8) | (uint8_t)key[i];
	return id;
}

static inline unsigned hogan_flags(const struct hogan_obj *ho)
{
	return __atomic_load_n(&ho->flags, __ATOMIC_ACQUIRE);
}

static inline void hogan_flag_set(struct hogan_obj *ho, unsigned f)
{
	(void)__atomic_fetch_or(&ho->flags, (uint16_t)f, __ATOMIC_ACQ_REL);
}

static inline void hogan_flag_clear(struct hogan_obj *ho, unsigned f)
{
	(void)__atomic_fetch_and(&ho->flags, (uint16_t)~f, __ATOMIC_ACQ_REL);
}

/* Whether hogan_bocdone() expired the object because the unsaved budget
 * had no room to keep it. */
static inline int hogan_unsaved_expired(const struct hogan_obj *ho)
{
	return (hogan_flags(ho) & HO_F_UNSAVED) &&
	    __atomic_load_n(&ho->saved_hash, __ATOMIC_ACQUIRE) == HOGAN_UNSAVED_EXPIRED;
}

static uint64_t hogan_reg_hash(uint64_t id)
{
	id ^= id >> 33;
	id *= UINT64_C(0xff51afd7ed558ccd);
	id ^= id >> 33;
	id *= UINT64_C(0xc4ceb9fe1a85ec53);
	return id ^ (id >> 33);
}

static size_t hogan_reg_slot(uint64_t id, size_t capacity)
{
	return (hogan_reg_hash(id) >> 8) & (capacity - 1);
}

/* Slots contain only objcore pointers; immutable ids already live in stubs.
 * Each shard grows independently, limiting expiry pauses and resize peaks. */
static int hogan_reg_resize(struct hogan_sc *sc, struct hogan_reg *r, size_t capacity)
{
	struct objcore **slots;
	size_t		 i, pos;

	slots = calloc(capacity, sizeof *slots);
	if (slots == NULL)
		return 0;
	for (i = 0; i < r->capacity; i++) {
		if (r->slots[i] == NULL)
			continue;
		pos = hogan_reg_slot(hogan_ho(r->slots[i])->id, capacity);
		while (slots[pos] != NULL)
			pos = (pos + 1) & (capacity - 1);
		slots[pos] = r->slots[i];
	}
	free(r->slots);
	r->slots = slots;
	(void)__atomic_add_fetch(&sc->stats->g_tag_registry_bytes,
	    (capacity - r->capacity) * sizeof *slots, __ATOMIC_RELAXED);
	r->capacity = capacity;
	return 1;
}

static int hogan_reg_insert(struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho)
{
	struct hogan_reg *r;
	size_t		  pos;
	int		  ok = 1;

	r = &sc->reg[hogan_reg_hash(ho->id) & (HOGAN_REG_BUCKETS - 1)];
	PTOK(pthread_mutex_lock(&r->mtx));
	if (hogan_flags(ho) & HO_F_REGISTERED)
		goto done;
	if (r->capacity == 0 || r->count + 1 > r->capacity * 3 / 4) {
		if (!hogan_reg_resize(sc, r, r->capacity == 0 ? 16 : r->capacity * 2)) {
			ok = 0;
			goto done;
		}
	}
	pos = hogan_reg_slot(ho->id, r->capacity);
	while (r->slots[pos] != NULL) {
		assert(hogan_ho(r->slots[pos])->id != ho->id);
		pos = (pos + 1) & (r->capacity - 1);
	}
	r->slots[pos] = oc;
	r->count++;
	hogan_flag_set(ho, HO_F_REGISTERED);
done:
	PTOK(pthread_mutex_unlock(&r->mtx));
	return ok;
}

/* Expiry removes the pointer before dropping its reference. Backward shift
 * deletion avoids tombstones and never allocates on the removal path. */
static void hogan_reg_remove(struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho)
{
	struct hogan_reg *r;
	size_t		  hole, next, home, mask;

	r = &sc->reg[hogan_reg_hash(ho->id) & (HOGAN_REG_BUCKETS - 1)];
	PTOK(pthread_mutex_lock(&r->mtx));
	if (!(hogan_flags(ho) & HO_F_REGISTERED))
		goto done;
	assert(r->capacity > 0);
	mask = r->capacity - 1;
	hole = hogan_reg_slot(ho->id, r->capacity);
	while (r->slots[hole] != oc) {
		AN(r->slots[hole]);
		hole = (hole + 1) & mask;
	}
	for (next = (hole + 1) & mask; r->slots[next] != NULL; next = (next + 1) & mask) {
		home = hogan_reg_slot(hogan_ho(r->slots[next])->id, r->capacity);
		if (((hole - home) & mask) < ((next - home) & mask)) {
			r->slots[hole] = r->slots[next];
			hole = next;
		}
	}
	r->slots[hole] = NULL;
	r->count--;
	hogan_flag_clear(ho, HO_F_REGISTERED);
	/* Reclaim the full array when a shard empties. Other removals cannot
	 * fail or incur an allocation on Vinyl's single expiry thread. */
	if (r->count == 0) {
		(void)__atomic_sub_fetch(&sc->stats->g_tag_registry_bytes,
		    r->capacity * sizeof *r->slots, __ATOMIC_RELAXED);
		free(r->slots);
		r->slots = NULL;
		r->capacity = 0;
	}
done:
	PTOK(pthread_mutex_unlock(&r->mtx));
}

/* A reference on the object with this id, or NULL if the registry does not
 * have it. An object is in the registry from OEV_INSERT to OEV_EXPIRE, and
 * expiry holds a reference over that whole time that it lets go of only
 * after OEV_EXPIRE, whose removal waits for this shard's mutex: while the
 * mutex is held the count is above zero, as HSH_Ref() asserts. HSH_Ref()
 * takes oh->mtx under the shard's mutex, so no thread may wait for a
 * shard's mutex while it holds an oh->mtx. The registry's other callers
 * cannot be holding one: OEV_INSERT and OEV_EXPIRE are sent with no
 * objhead locked, and objfree runs after the last one is let go. */
static struct objcore *hogan_reg_ref(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_reg *r;
	struct objcore	 *oc = NULL;
	size_t		  pos;

	r = &sc->reg[hogan_reg_hash(id) & (HOGAN_REG_BUCKETS - 1)];
	PTOK(pthread_mutex_lock(&r->mtx));
	if (r->count == 0)
		goto done;
	pos = hogan_reg_slot(id, r->capacity);
	while (r->slots[pos] != NULL) {
		if (hogan_ho(r->slots[pos])->id == id) {
			oc = r->slots[pos];
			HSH_Ref(oc);
			break;
		}
		pos = (pos + 1) & (r->capacity - 1);
	}
done:
	PTOK(pthread_mutex_unlock(&r->mtx));
	return oc;
}

/* Whether id is in the registry. Takes no reference, and reads no more of
 * an objcore than the id every registry lookup compares. */
static int hogan_reg_has(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_reg *r;
	size_t		  pos;
	int		  found = 0;

	r = &sc->reg[hogan_reg_hash(id) & (HOGAN_REG_BUCKETS - 1)];
	PTOK(pthread_mutex_lock(&r->mtx));
	if (r->count == 0)
		goto done;
	pos = hogan_reg_slot(id, r->capacity);
	while (r->slots[pos] != NULL) {
		if (hogan_ho(r->slots[pos])->id == id) {
			found = 1;
			break;
		}
		pos = (pos + 1) & (r->capacity - 1);
	}
done:
	PTOK(pthread_mutex_unlock(&r->mtx));
	return found;
}

static inline uint64_t hogan_body_len(const struct hogan_obj *ho)
{
	return vbe64dec(ho->fa_len);
}

static inline struct hogan_res *hogan_res_of(const struct objcore *oc)
{
	struct object	*o;
	struct hogan_st *hs;

	o = __atomic_load_n(&oc->stobj->priv, __ATOMIC_ACQUIRE);
	if (o == NULL)
		return NULL;
	CAST_OBJ_NOTNULL(hs, o->objstore->priv, HOGAN_ST_MAGIC);
	return __atomic_load_n(&hs->res, __ATOMIC_ACQUIRE);
}

/* Call with res_mtx held, or before publishing the object wrapper. */
static inline void hogan_res_set_object(struct object *o, struct hogan_res *res)
{
	struct hogan_st *hs;

	AN(o);
	CAST_OBJ_NOTNULL(hs, o->objstore->priv, HOGAN_ST_MAGIC);
	__atomic_store_n(&hs->res, res, __ATOMIC_RELEASE);
}

/* Call with res_mtx held, or before publishing the object wrapper. */
static inline void hogan_res_set(const struct objcore *oc, struct hogan_res *res)
{
	struct object *o;

	o = __atomic_load_n(&oc->stobj->priv, __ATOMIC_ACQUIRE);
	if (o == NULL) {
		/* A cold stub has no allocation wrapper to clear. */
		assert(res == NULL);
		return;
	}
	hogan_res_set_object(o, res);
}

static inline uint16_t hogan_vary_len(const struct hogan_sc *sc, const struct hogan_obj *ho)
{
	uint16_t len;

	if (!(hogan_flags(ho) & HO_F_SHARED_VARY))
		return ho->vary_len;
	(void)hogan_vary_get(sc->vary, ho->vary_len, &len);
	return len;
}

static inline const void *hogan_vary_data(const struct hogan_sc *sc, const struct hogan_obj *ho)
{
	uint16_t len;

	if (!(hogan_flags(ho) & HO_F_SHARED_VARY))
		return ho->vary;
	return hogan_vary_get(sc->vary, ho->vary_len, &len);
}

static const char hogan_tag_priv_key;

static struct hogan_sc *hogan_tag_store(const char *name)
{
	struct stevedore *stv;
	struct hogan_sc	 *sc;

	if (name == NULL || *name == '\0')
		return NULL;
	STV_Foreach(stv)
	{
		if (strcmp(stv->ident, name) || stv->methods != &hogan_methods)
			continue;
		CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
		return sc;
	}
	return NULL;
}

#ifdef HOGAN_DEBUG
static void hogan_test_gate(const char *path);
#endif

static void v_matchproto_(vmod_priv_fini_f) hogan_tag_fetch_fini(VRT_CTX, void *priv)
{
	struct hogan_fetch_state *fs = priv;

	(void)ctx;
	if (fs == NULL)
		return;
#ifdef HOGAN_DEBUG
	hogan_test_gate(fs->sc->test_fetch_end_gate);
#endif
	hogan_order_lock(fs->sc);
	VTAILQ_REMOVE(&fs->sc->tag_fetches, fs, list);
	AN(fs->sc->tag_fetch_count);
	fs->sc->tag_fetch_count--;
	PTOK(pthread_mutex_unlock(&fs->sc->tag_order_mtx));
	free(fs);
}

static const struct vmod_priv_methods hogan_tag_fetch_methods = {
    .magic = VMOD_PRIV_METHODS_MAGIC,
    .type = "hogan tag fetch",
    .fini = hogan_tag_fetch_fini,
};

static int hogan_tag_begin_fetch_inner(const struct vrt_ctx *ctx, const char *store)
{
	struct hogan_sc		 *sc;
	struct hogan_fetch_state *fs;
	struct vmod_priv	 *vp;

	if (ctx == NULL || ctx->bo == NULL)
		return 1;
	sc = hogan_tag_store(store);
	if (sc == NULL || sc->tags_header == NULL)
		return 1;
	vp = VRT_priv_task(ctx, &hogan_tag_priv_key);
	if (vp == NULL)
		return 1;
	if (vp->priv != NULL) {
		fs = vp->priv;
		return fs->sc == sc && fs->bo == ctx->bo ? 0 : 1;
	}
	fs = calloc(1, sizeof *fs);
	if (fs == NULL)
		return 1;
	fs->sc = sc;
	fs->bo = ctx->bo;
	hogan_order_lock(sc);
	if (sc->tag_uncertain || sc->tag_startup_unready ||
	    sc->tag_fetch_count == sc->tag_fetch_limit) {
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		free(fs);
		return 1;
	}
	if (sc->next_id == UINT64_MAX) {
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		free(fs);
		return 1;
	}
	hogan_id_promise_locked(sc, 1);
	fs->reservation = sc->next_id++;
	VTAILQ_INSERT_TAIL(&sc->tag_fetches, fs, list);
	sc->tag_fetch_count++;
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	vp->priv = fs;
	vp->methods = &hogan_tag_fetch_methods;
	return 0;
}

static struct hogan_fetch_state *hogan_tag_fetch_locked(
    struct hogan_sc *sc, const struct busyobj *bo)
{
	struct hogan_fetch_state *fs;

	VTAILQ_FOREACH (fs, &sc->tag_fetches, list)
		if (fs->bo == bo)
			return fs;
	return NULL;
}

#ifdef HOGAN_DEBUG
/* A file scopes probes to the interleaving under test, so populating a queue
 * cannot hide the work of a later miss or writer lookup in an aggregate. */
static void hogan_test_pending_probe(struct hogan_sc *sc, uint64_t steps, int drop_result)
{
	uint64_t maximum;

	if (sc->test_tag_pending_probe == NULL || access(sc->test_tag_pending_probe, F_OK) != 0)
		return;
	(void)__atomic_add_fetch(&sc->stats->c_test_tag_pending_lookup_calls, 1, __ATOMIC_RELAXED);
	(void)__atomic_add_fetch(
	    &sc->stats->c_test_tag_pending_lookup_steps, steps, __ATOMIC_RELAXED);
	maximum = __atomic_load_n(&sc->stats->g_test_tag_pending_lookup_max, __ATOMIC_RELAXED);
	while (maximum < steps &&
	    !__atomic_compare_exchange_n(&sc->stats->g_test_tag_pending_lookup_max, &maximum, steps,
		0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		continue;
	if (drop_result == 1)
		(void)__atomic_add_fetch(
		    &sc->stats->c_test_tag_pending_drop_miss, 1, __ATOMIC_RELEASE);
	else if (drop_result == 2)
		(void)__atomic_add_fetch(
		    &sc->stats->c_test_tag_pending_drop_hit, 1, __ATOMIC_RELEASE);
}
#define HOGAN_PENDING_PROBE_DECL	   uint64_t pending_steps = 0
#define HOGAN_PENDING_PROBE_STEP()	   (pending_steps++)
#define HOGAN_PENDING_PROBE_DONE(sc, miss) hogan_test_pending_probe(sc, pending_steps, miss)
#else
#define HOGAN_PENDING_PROBE_DECL
#define HOGAN_PENDING_PROBE_STEP()	   ((void)0)
#define HOGAN_PENDING_PROBE_DONE(sc, miss) ((void)0)
#endif

/* Mutations hold both order and view; either guard therefore keeps these
 * borrowed links stable for a reader. No resize introduces another lifetime. */
static unsigned hogan_tag_pending_bucket(const struct hogan_sc *sc, uint64_t id)
{
#ifdef HOGAN_DEBUG
	if (sc->test_tag_pending_one_bucket)
		return 0;
#else
	(void)sc;
#endif
	return (unsigned)hogan_mix(id) & (HOGAN_PENDING_BUCKETS - 1);
}

static struct hogan_tag_pending **hogan_tag_pending_link_locked(
    struct hogan_sc *sc, uint64_t id, int drop)
{
	struct hogan_tag_pending **link;
	HOGAN_PENDING_PROBE_DECL;

	(void)drop;
	/* Untagged saves still ask whether a pending tag set exists. */
	if (sc->tag_pending == NULL) {
		HOGAN_PENDING_PROBE_DONE(sc, drop);
		return NULL;
	}
	link = &sc->tag_pending[hogan_tag_pending_bucket(sc, id)];
	while (*link != NULL) {
		HOGAN_PENDING_PROBE_STEP();
		if ((*link)->id == id)
			break;
		link = &(*link)->next;
	}
	HOGAN_PENDING_PROBE_DONE(sc, !drop ? 0 : (*link == NULL ? 1 : 2));
	return link;
}

static struct hogan_tag_pending *hogan_tag_pending_find_locked(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_tag_pending **link;

	link = hogan_tag_pending_link_locked(sc, id, 0);
	return link == NULL ? NULL : *link;
}

/* The caller transfers set ownership on success. */
static int hogan_tag_pending_add(struct hogan_sc *sc, uint64_t id, uint64_t reservation,
    struct hogan_tagset *set, struct busyobj *bo)
{
	struct hogan_tag_pending *p;
	size_t			  bytes;
	unsigned		  bucket;

	/* hogan_tags_parse() enforces this store's 512-tag maximum. Keep the
	 * independent guard so a future caller cannot make this accounting wrap. */
	if (set->n > 512)
		return 0;
	bytes = sizeof *p + sizeof *set + set->n * sizeof set->tag[0];
	if (set->bytes > SIZE_MAX - bytes)
		return 0;
	bytes += set->bytes;
	/* Deduplication reduces the visible set without shrinking its allocation. */
	if (set->allocated_bytes > bytes - sizeof *p)
		bytes = sizeof *p + set->allocated_bytes;
	p = calloc(1, sizeof *p);
	if (p == NULL)
		return 0;
	p->id = id;
	p->reservation = reservation;
	p->bytes = bytes;
	p->set = set;
	hogan_order_lock(sc);
	if (bytes > sc->tag_pending_limit || sc->tag_uncertain || sc->tag_startup_unready ||
	    sc->tag_pending_bytes > sc->tag_pending_limit - bytes ||
	    hogan_tag_set_stale_locked(sc, reservation, set) ||
	    (bo != NULL && bo->was_304 && hogan_tag_304_source_stale_locked(sc, bo->stale_oc))) {
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		free(p);
		return 0;
	}
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	AN(sc->tag_pending);
	bucket = hogan_tag_pending_bucket(sc, id);
	p->next = sc->tag_pending[bucket];
	sc->tag_pending[bucket] = p;
	sc->tag_pending_bytes += bytes;
	sc->stats->g_tag_pending_bytes = sc->tag_pending_bytes;
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	return 1;
}

/* Final destruction owns the only path that can discard an uncommitted
 * membership; a cancelled save keeps it. The writer removes it only after
 * its batch commits. Returns whether there was one. */
static int hogan_tag_pending_drop(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_tag_pending *p = NULL, **link;

	hogan_order_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	link = hogan_tag_pending_link_locked(sc, id, 1);
	if (link != NULL && (p = *link) != NULL) {
		*link = p->next;
		sc->tag_pending_bytes -= p->bytes;
		sc->stats->g_tag_pending_bytes = sc->tag_pending_bytes;
	}
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	if (p == NULL)
		return 0;
	hogan_tagset_free(p->set);
	free(p);
	return 1;
}

/* The writer removes memberships only after its batch has committed. Doing
 * a whole committed batch in one hold keeps a purge from waiting once per
 * saved object; a purge on either side still sees a conservative state:
 * pending memberships before the hold, or durable fixed records after it. */
static unsigned hogan_tag_pending_drop_batch(
    struct hogan_sc *sc, const uint64_t *ids, unsigned nids)
{
	struct hogan_tag_pending *p, *dropped = NULL, **link;
	unsigned		  dropped_n = 0, i;

	hogan_order_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	for (i = 0; i < nids; i++) {
		link = hogan_tag_pending_link_locked(sc, ids[i], 1);
		if (link == NULL || (p = *link) == NULL)
			continue;
		*link = p->next;
		sc->tag_pending_bytes -= p->bytes;
		p->next = dropped;
		dropped = p;
		dropped_n++;
	}
	sc->stats->g_tag_pending_bytes = sc->tag_pending_bytes;
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	while ((p = dropped) != NULL) {
		dropped = p->next;
		hogan_tagset_free(p->set);
		free(p);
	}
	return dropped_n;
}

/* Either mutex protects this comparison because history writers hold both.
 * An id comes from the same sequence as generations, so equality is not a
 * possible boundary case. */
static int hogan_tag_set_stale_locked(
    const struct hogan_sc *sc, uint64_t id, const struct hogan_tagset *set)
{
	struct hg_digest digest;
	uint64_t	 generation;

	if (sc->tag_gen == NULL)
		return 0;
	if (id < hg_map_floor(sc->tag_gen))
		return 1;
	for (unsigned i = 0; i < set->n; i++) {
		hg_digest_tag(set->tag[i].ptr, set->tag[i].len, &digest);
		if (hg_map_get(sc->tag_gen, &digest, &generation) && id < generation)
			return 1;
	}
	return 0;
}

static int hogan_tag_digests_stale_locked(
    const struct hogan_sc *sc, uint64_t id, const struct hg_digest *digests, unsigned n)
{
	uint64_t generation;

	if (sc->tag_gen == NULL)
		return 0;
	if (id < hg_map_floor(sc->tag_gen))
		return 1;
	for (unsigned i = 0; i < n; i++)
		if (hg_map_get(sc->tag_gen, &digests[i], &generation) && id < generation)
			return 1;
	return 0;
}

static const char *hogan_tag_header(
    struct worker *wrk, struct objcore *oc, const struct hogan_sc *sc, int *multiple)
{
	const char *h = NULL, *colon, *value = NULL;
	size_t	    name_len;

	*multiple = 0;
	if (sc->tags_header == NULL)
		return NULL;
	name_len = strlen(sc->tags_header);
	while (HTTP_IterHdrPack(wrk, oc, &h)) {
		colon = strchr(h, ':');
		if (colon == NULL || (size_t)(colon - h) != name_len ||
		    strncasecmp(h, sc->tags_header, name_len))
			continue;
		if (value != NULL) {
			*multiple = 1;
			return value;
		}
		value = colon + 1;
		while (*value == ' ' || *value == '\t')
			value++;
	}
	return value;
}

/* Parse exactly one stored response header. Repeated fields are rejected so
 * an application cannot accidentally publish only the first tag set. */
static int hogan_tag_register(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho)
{
	const char		 *value;
	struct hogan_tagset	 *set;
	struct hogan_fetch_state *fs;
	struct busyobj		 *bo;
	char			 *err = NULL;
	uint64_t		  reservation;
	int			  multiple;

	if (sc->tags_header == NULL)
		return 1;
	value = hogan_tag_header(wrk, oc, sc, &multiple);
	if (multiple)
		return 0;
	bo = THR_GetBusyobj();
	if (value == NULL) {
		int stale;
		hogan_order_lock(sc);
		stale = bo != NULL && bo->was_304 &&
		    hogan_tag_304_source_stale_locked(sc, bo->stale_oc);
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		return !stale;
	}
	set = hogan_tags_parse(value, strlen(value), sc->tag_max_count, sc->tag_max_bytes, &err);
	free(err);
	if (set == NULL || set->n == 0) {
		hogan_tagset_free(set);
		return 0;
	}
	bo = THR_GetBusyobj();
	hogan_order_lock(sc);
	fs = bo == NULL ? NULL : hogan_tag_fetch_locked(sc, bo);
	if (sc->tag_uncertain || sc->tag_startup_unready || fs == NULL ||
	    fs->bo->fetch_objcore != oc || fs->reservation == 0 || ho->id != fs->reservation ||
	    (bo->was_304 && bo->stale_oc != NULL && (bo->stale_oc->flags & OC_F_DYING)) ||
	    hogan_tag_set_stale_locked(sc, fs->reservation, set))
		reservation = UINT64_MAX;
	else
		reservation = fs->reservation;
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	if (reservation == UINT64_MAX || !hogan_tag_pending_add(sc, ho->id, reservation, set, bo)) {
		hogan_tagset_free(set);
		return 0;
	}
	hogan_flag_set(ho, HO_F_TAGGED);
	return 1;
}

/* A reload publishes struct object with a release store, after filling it
 * in, so a reader that finds it non-NULL sees it whole. */
static inline struct object *hogan_priv(const struct objcore *oc)
{
	return __atomic_load_n(&oc->stobj->priv, __ATOMIC_ACQUIRE);
}

#define HSTAT_ADD(sc, f, n) (void)__atomic_add_fetch(&(sc)->stats->f, (n), __ATOMIC_RELAXED)
#define HSTAT_SUB(sc, f, n) (void)__atomic_sub_fetch(&(sc)->stats->f, (n), __ATOMIC_RELAXED)

/*--------------------------------------------------------------------
 * RAM allocator
 */

static size_t hogan_evict(struct hogan_sc *sc, size_t want, int *more);

/* Call with sc->mtx held. Set rather than adjusted: a forced reload takes
 * mem_alloc past mem_max, and these gauges are unsigned. */
static void hogan_space_locked(struct hogan_sc *sc)
{

	sc->stats->g_bytes = (uint64_t)sc->mem_alloc;
	if (sc->mem_alloc < sc->mem_max) {
		sc->stats->g_space = (uint64_t)(sc->mem_max - sc->mem_alloc);
		sc->stats->g_overcommit_bytes = 0;
	} else {
		sc->stats->g_space = 0;
		sc->stats->g_overcommit_bytes = (uint64_t)(sc->mem_alloc - sc->mem_max);
	}
}

enum hogan_alloc_mode {
	/* Fetches: fail when dropping objects cannot make room. A fetch whose
	 * own evictions have freed at least its size takes that room even if
	 * other allocations used it first (c_fetch_over). Otherwise, with
	 * every fetch evicting at a small RAM size, concurrent fetches keep
	 * taking each other's room until one runs out of retries, and Vinyl
	 * then nukes a whole object that only needed to leave RAM. The
	 * overshoot is at most one allocation per concurrent fetch, and later
	 * allocations drop it again. */
	HA_FETCH,
	/* Reloads for a delivery: go over mem_max rather than fail. Vinyl
	 * has already sent the headers, so failing truncates the response,
	 * while a failed fetch allocation makes Vinyl LRU-nuke a whole object
	 * instead. The overshoot is then about one body per concurrent
	 * reload: a reloaded body was saved long ago, so it can be dropped
	 * again as soon as its delivery ends, and later allocations do. */
	HA_FORCE,
	/* Attribute reloads: never drop anything and never refuse for lack
	 * of room. They may run under oh->mtx, where dropping objects could
	 * pick one on the same objhead, and their callers assert on a missing
	 * attribute. The writer thread drops the overshoot afterwards
	 * (hogan_reclaim()). */
	HA_NOEVICT,
};

/* *over is set when the allocation took mem_alloc past mem_max. Only
 * malloc failure makes an HA_NOEVICT allocation return NULL. */
static struct storage *hogan_alloc_ram(
    struct hogan_sc *sc, size_t size, enum hogan_alloc_mode mode, int *over)
{
	struct hogan_st *hs;
	unsigned	 attempt, tries = 0, empty = 0;
	size_t		 want, freed = 0, f;
	int		 ok = 0, last = 0, nofree = 0, wentover = 0, more;
	void		*p;

	assert(size <= UINT_MAX);

	for (attempt = 0;; attempt++) {
		Lck_Lock(&sc->mtx);
		if (attempt == 0)
			sc->stats->c_req++;
		if (sc->mem_alloc + (VCL_BYTES)size <= sc->mem_max) {
			ok = 1;
		} else if (mode == HA_NOEVICT || (last && mode == HA_FORCE)) {
			ok = 1;
			wentover = 1;
		} else if (mode == HA_FETCH && freed >= size) {
			ok = 1;
			wentover = 1;
			sc->stats->c_fetch_over++;
		} else if (last) {
			sc->stats->c_fail++;
			if (nofree)
				sc->stats->c_fail_nofree++;
			else
				sc->stats->c_fail_tries++;
		}
		want = size;
		if (ok) {
			sc->mem_alloc += size;
			hogan_space_locked(sc);
		} else if (sc->mem_alloc > sc->mem_max) {
			/* Drop the overshoot too. Otherwise each allocation
			 * only drops its own size, and the overshoot stays
			 * until objects are freed. */
			want += (size_t)(sc->mem_alloc - sc->mem_max);
		}
		Lck_Unlock(&sc->mtx);
		if (ok)
			break;
		if (last)
			return NULL;
		/* Dropping bodies only helps once the evictions land; a
		 * concurrent allocator can take the space first, so retry a
		 * few times before giving up.
		 *
		 * A pass that freed nothing moved what it looked at to the
		 * tail, so the next one looks further. Objects held by their
		 * readers gather at the head: an attribute reload lists its
		 * object there, and a conditional fetch holds the stale
		 * object it reloaded until the origin answers. One pass can
		 * meet only those while idle objects wait behind them, and
		 * failing then makes Vinyl nuke an object, most likely a
		 * stub, which frees nothing and loses a stale copy. So up to
		 * HOGAN_EVICT_EMPTY such passes, 1024 entries, are made
		 * before giving up. */
		if (tries >= 4) {
			last = 1;
		} else if ((f = hogan_evict(sc, want, &more)) > 0) {
			freed += f;
			tries++;
		} else if (!more || ++empty >= HOGAN_EVICT_EMPTY) {
			last = 1;
			nofree = 1;
		}
	}

	p = malloc(size);
	ALLOC_OBJ(hs, HOGAN_ST_MAGIC);
	if (p == NULL || hs == NULL) {
		free(p);
		free(hs);
		Lck_Lock(&sc->mtx);
		sc->mem_alloc -= size;
		hogan_space_locked(sc);
		sc->stats->c_fail++;
		Lck_Unlock(&sc->mtx);
		return NULL;
	}
	if (wentover && over != NULL)
		*over = 1;
	hs->sc = sc;
	hs->sz = size;
	hs->res = NULL;
	hs->s.magic = STORAGE_MAGIC;
	hs->s.priv = hs;
	hs->s.ptr = p;
	hs->s.len = 0;
	hs->s.space = size;
	return &hs->s;
}

static struct storage *hogan_alloc(const struct stevedore *stv, size_t size)
{
	struct hogan_sc *sc;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	return hogan_alloc_ram(sc, size, HA_FETCH, NULL);
}

static void hogan_free(struct storage *s)
{
	struct hogan_sc *sc;
	struct hogan_st *hs;

	CHECK_OBJ_NOTNULL(s, STORAGE_MAGIC);
	CAST_OBJ_NOTNULL(hs, s->priv, HOGAN_ST_MAGIC);
	sc = hs->sc;
	assert(hs->sz == hs->s.space);
	Lck_Lock(&sc->mtx);
	assert(sc->mem_alloc >= (VCL_BYTES)hs->sz);
	sc->mem_alloc -= hs->sz;
	hogan_space_locked(sc);
	Lck_Unlock(&sc->mtx);
	free(hs->s.ptr);
	FREE_OBJ(hs);
}

static VCL_BYTES hogan_used_space(const struct stevedore *stv)
{
	struct hogan_sc *sc;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	return sc->mem_alloc;
}

static void hogan_reclaim_wake(struct hogan_sc *sc);

static void hogan_res_free(struct hogan_sc *sc, struct hogan_res *res)
{
	size_t dbytes;

	if (res == NULL)
		return;
	if (res->digests != NULL) {
		dbytes = (size_t)res->ndigests * sizeof *res->digests;
		free(res->digests);
		Lck_Lock(&sc->mtx);
		assert(sc->mem_alloc >= (VCL_BYTES)dbytes);
		sc->mem_alloc -= (VCL_BYTES)dbytes;
		hogan_space_locked(sc);
		Lck_Unlock(&sc->mtx);
	}
	free(res);
}

static void hogan_res_attach_digests(
    struct hogan_sc *sc, struct objcore *oc, const struct hg_digest *digests, unsigned n)
{
	struct hogan_res *res;
	struct hg_digest *buf;
	size_t		  sz;
	int		  over = 0, attached = 0;

	if (n == 0 || n > UINT16_MAX)
		return;
	sz = (size_t)n * sizeof *digests;
	buf = malloc(sz);
	if (buf == NULL)
		return;
	memcpy(buf, digests, sz);

	/* Charge before attaching under res_mtx so a concurrent eviction or
	 * free cannot uncharge before mem_alloc reflects these bytes. */
	Lck_Lock(&sc->mtx);
	sc->mem_alloc += (VCL_BYTES)sz;
	over = (sc->mem_alloc > sc->mem_max);
	hogan_space_locked(sc);
	Lck_Unlock(&sc->mtx);

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	res = hogan_res_of(oc);
	if (res != NULL && res->digests == NULL) {
		res->digests = buf;
		res->ndigests = (uint16_t)n;
		attached = 1;
	}
	PTOK(pthread_mutex_unlock(&sc->res_mtx));

	if (!attached) {
		Lck_Lock(&sc->mtx);
		assert(sc->mem_alloc >= (VCL_BYTES)sz);
		sc->mem_alloc -= (VCL_BYTES)sz;
		hogan_space_locked(sc);
		Lck_Unlock(&sc->mtx);
		free(buf);
		return;
	}
	if (over)
		hogan_reclaim_wake(sc);
}

static VCL_BYTES hogan_free_space(const struct stevedore *stv)
{
	struct hogan_sc *sc;
	VCL_BYTES	 used;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	/* Read once, unlocked: a forced reload can put it past mem_max. */
	used = __atomic_load_n(&sc->mem_alloc, __ATOMIC_RELAXED);
	return used < sc->mem_max ? sc->mem_max - used : 0;
}

/*--------------------------------------------------------------------
 * Dropping objects from RAM
 *
 * Only a saved object with no user but the expiry thread may be dropped.
 * Every reader of a body (delivery, ESI, conditional fetch) holds a
 * reference, and references are taken under oh->mtx. The one remaining
 * reference must be the expiry reference: once an object is killed or
 * expired that reference goes away, and refcnt == 1 can then belong to a
 * client still delivering it. OC_EF_REFD is cleared before the expiry
 * reference is dropped, so seeing it set under oh->mtx with refcnt == 1
 * means nobody is reading the body and nobody can start until we unlock.
 *
 * struct object goes with the body, and for that the rule is not enough on
 * its own, because the expiry thread clears OC_EF_REFD without oh->mtx and
 * then reads the object holding nothing but its reference:
 *  - its ObjGetXID() is served from the stub, never from struct object;
 *  - its OEV_TTLCHG callback (hogan_oc_event) reads only the objcore;
 *  - before its OEV_EXPIRE reaches anyone else, hogan's callback marks the
 *    object EXPIRING under the reload stripe. Eviction holds that stripe
 *    (trylocked) while it detaches and skips EXPIRING objects, so a later
 *    subscriber finds either a stub, which it reloads, or an object that
 *    can no longer be evicted.
 * The stripe also keeps eviction away from an object whose reload is
 * publishing it.
 *
 * A killed object (OC_F_DYING) that the expiry thread has not reached yet
 * is the best victim of all: lookups skip it, so its body will never be
 * read again. A mass kill (a cachetag purge of a tag every object carries)
 * leaves RAM full of these. Skipping them makes every allocation fail;
 * Vinyl's LRU nuke then scans the whole LRU under its mutex, the expiry
 * thread waits for that mutex to free the killed objects, RAM stays full
 * and fetches fail mid-body.
 *
 * Only objects in res_list are candidates, and only the writer (once a
 * save is copied into a batch) and a reload put them there; queued and
 * in-flight saves are not. An object is dropped only once RocksDB has its
 * batch, so that a reload can read it back (from the memtables too): the
 * writer lists an object before its rocksdb_write() returns, and
 * written_seq never passes a batch not yet written, because the writer
 * writes a failed batch again before it takes the next.
 * Dropping also frees the object's hogan_res. Nothing else can be using
 * it: the reader that would (a delivery, a touch) holds a reference, and
 * objfree and the writer reach it under res_mtx or never see a listed
 * object.
 *
 * Lock order is res_mtx, then oh->mtx, then the reload stripe. Vinyl calls
 * into hogan with oh->mtx held (the event callback and attribute reads
 * from BAN_CheckObject), and an attribute reload takes the stripe under
 * it, so waiting for either here could deadlock. Both are only tried; a
 * contended objhead is usually one whose objects are in use.
 */

static void hogan_evict_keep(struct hogan_sc *sc, struct hogan_res *res, struct hogan_res **kept)
{

	VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
	if (*kept == NULL)
		*kept = res;
}

/* *more is set when the pass stopped at HOGAN_EVICT_SCAN entries with
 * entries left that it had not looked at. */
static size_t hogan_evict(struct hogan_sc *sc, size_t want, int *more)
{
	struct storagehead victims;
	struct storage	  *st, *stn;
	struct hogan_res  *res, *kept = NULL, *dead[HOGAN_EVICT_SCAN];
	struct hogan_obj  *ho;
	struct objcore	  *oc;
	struct objhead	  *oh;
	struct object	  *o;
	pthread_mutex_t	  *stripe;
	unsigned	   scanned = 0, n = 0, nbody = 0, nattr = 0, i;
	size_t		   freed = 0, bytes = 0;
	uint64_t	   written;
	int		   body, seen = 0;

	written = __atomic_load_n(&sc->written_seq, __ATOMIC_ACQUIRE);

	VTAILQ_INIT(&victims);
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	while (freed < want && scanned++ < HOGAN_EVICT_SCAN) {
		res = VTAILQ_FIRST(&sc->res_list);
		if (res == NULL || res == kept) {
			seen = 1;
			break;
		}
		VTAILQ_REMOVE(&sc->res_list, res, list);
		if (res->save_seq > written) {
			hogan_evict_keep(sc, res, &kept);
			continue;
		}
		oc = res->oc;
		CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
		ho = hogan_ho(oc);
		assert(hogan_res_of(oc) == res);
		oh = oc->objhead;
		if (oh == NULL || Lck_Trylock(&oh->mtx)) {
			hogan_evict_keep(sc, res, &kept);
			continue;
		}
		if (oc->refcnt != 1 || oc->boc != NULL || !(oc->exp_flags & OC_EF_REFD) ||
		    (oc->flags & (OC_F_BUSY | OC_F_PRIVATE))) {
			Lck_Unlock(&oh->mtx);
			hogan_evict_keep(sc, res, &kept);
			continue;
		}
		stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
		if (pthread_mutex_trylock(stripe)) {
			Lck_Unlock(&oh->mtx);
			hogan_evict_keep(sc, res, &kept);
			continue;
		}
		if (hogan_flags(ho) & HO_F_EXPIRING) {
			PTOK(pthread_mutex_unlock(stripe));
			Lck_Unlock(&oh->mtx);
			hogan_evict_keep(sc, res, &kept);
			continue;
		}
		CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
		body = !(hogan_flags(ho) & HO_F_EVICTED);
		VTAILQ_FOREACH (st, &o->list, list)
			freed += st->space;
		VTAILQ_CONCAT(&victims, &o->list, list);
		hogan_res_set(oc, NULL);
		hogan_flag_clear(ho, HO_F_LISTED);
		hogan_flag_set(ho, HO_F_EVICTED);
		/* sml_objfree()'s work, minus what the stub path of
		 * hogan_objfree() does later: the LRU, stobj and n_object. */
		if (o->aa_esidata != NULL) {
			CHECK_OBJ(o->aa_esidata, STORAGE_MAGIC);
			freed += o->aa_esidata->space;
			VTAILQ_INSERT_TAIL(&victims, o->aa_esidata, list);
		}
		st = o->objstore;
		CHECK_OBJ_NOTNULL(st, STORAGE_MAGIC);
		freed += st->space;
		FINI_OBJ(o);
		__atomic_store_n(&oc->stobj->priv, NULL, __ATOMIC_RELEASE);
		hogan_flag_set(ho, HO_F_STUB);
		VTAILQ_INSERT_TAIL(&victims, st, list);
		PTOK(pthread_mutex_unlock(stripe));
		nattr++;
		Lck_Unlock(&oh->mtx);
		if (body) {
			bytes += hogan_body_len(ho);
			nbody++;
		}
		if (res->digests != NULL)
			freed += (size_t)res->ndigests * sizeof *res->digests;
		dead[n++] = res;
	}
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	if (more != NULL)
		*more = (freed < want && !seen);

	VTAILQ_FOREACH_SAFE (st, &victims, list, stn) {
		VTAILQ_REMOVE(&victims, st, list);
		hogan_free(st);
	}
	{
		size_t dfreed = 0;
		for (i = 0; i < n; i++) {
			if (dead[i]->digests != NULL) {
				dfreed += (size_t)dead[i]->ndigests * sizeof *dead[i]->digests;
				free(dead[i]->digests);
			}
			free(dead[i]);
		}
		if (dfreed > 0) {
			Lck_Lock(&sc->mtx);
			assert(sc->mem_alloc >= (VCL_BYTES)dfreed);
			sc->mem_alloc -= (VCL_BYTES)dfreed;
			hogan_space_locked(sc);
			Lck_Unlock(&sc->mtx);
		}
	}
	if (nbody > 0) {
		HSTAT_ADD(sc, c_evict, nbody);
		HSTAT_ADD(sc, c_evict_bytes, bytes);
		HSTAT_SUB(sc, g_resident, nbody);
		HSTAT_ADD(sc, g_ondisk, nbody);
	}
	if (nattr > 0) {
		HSTAT_ADD(sc, c_attr_evict, nattr);
		HSTAT_ADD(sc, g_stub, nattr);
	}
	return freed;
}

/*--------------------------------------------------------------------
 * Metadata records
 */

/* Under ban_mtx: the writer holds no objcore reference, so the ban can be
 * moved by the lurker, or dropped by BAN_DestroyObj() just before objfree,
 * and then freed, while it reads it. oh->mtx does not cover either. */
static vtim_real hogan_ban_t(const struct objcore *oc)
{
	vtim_real t = 0.0;

	Lck_Lock(&ban_mtx);
	if (oc->ban != NULL)
		t = BAN_Time(oc->ban);
	Lck_Unlock(&ban_mtx);
	return t;
}

#ifdef HOGAN_DEBUG
/* Wait while the file at path exists, after creating path.held so that a
 * test knows a thread has reached the gate. */
static void hogan_test_gate(const char *path)
{
	char held[PATH_MAX];
	int  fd, l;

	if (path == NULL || access(path, F_OK) != 0)
		return;
	l = snprintf(held, sizeof held, "%s.held", path);
	assert(l > 0 && (size_t)l < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	while (access(path, F_OK) == 0)
		(void)usleep(10000);
}

/* The loader runs inside hogan_open(), so while this holds it the child
 * does not answer the manager, and the manager kills it once the start has
 * taken longer than its limit. */
static void hogan_test_load_gate(const char *path)
{
	char held[PATH_MAX];
	int  fd, l;

	if (path == NULL || access(path, F_OK) != 0)
		return;
	l = snprintf(held, sizeof held, "%s.held", path);
	assert(l > 0 && (size_t)l < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	while (access(path, F_OK) == 0)
		(void)usleep(10000);
}

/* test_write_step: while <path>.on exists, every batch write waits until
 * <path> exists and removes it before it goes on, so that a test lets
 * batches through one at a time; test_write_gate cannot, because removing
 * and creating its file again can let a second batch slip past.
 * <path>.held exists while one waits. A stop ends the wait, so that the
 * writer can drain its queue. */
static void hogan_test_step(struct hogan_sc *sc)
{
	char	    on[PATH_MAX], held[PATH_MAX];
	const char *path = sc->test_write_step;
	int	    fd, l, stop;

	if (path == NULL)
		return;
	l = snprintf(on, sizeof on, "%s.on", path);
	assert(l > 0 && (size_t)l < sizeof on);
	if (access(on, F_OK) != 0)
		return;
	l = snprintf(held, sizeof held, "%s.held", path);
	assert(l > 0 && (size_t)l < sizeof held);
	fd = open(held, O_WRONLY | O_CREAT, 0600);
	if (fd >= 0)
		(void)close(fd);
	for (;;) {
		if (unlink(path) == 0 || access(on, F_OK) != 0)
			break;
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		stop = sc->q_stop;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (stop)
			break;
		(void)usleep(10000);
	}
	(void)unlink(held);
}
#endif

#define HOGAN_META_TRIES 4

/* Take the object's meta stripe and read its ban time, without waiting for
 * ban_mtx while holding the stripe: ban_mtx is one lock for the whole cache,
 * and while hogan_baninfo() writes to RocksDB under it, every thread that
 * wanted this stripe would queue behind it too.
 *
 * The ban time is read first, with the stripe's gen in the same ban_mtx
 * section. Those sections are ordered, and an object's ban only ever moves
 * towards the head of Vinyl's list, so a thread that saw a newer ban for
 * the object read gen after this one did. Every event for the object moves
 * gen under the stripe once its ban has moved: by building a record, or,
 * while the object is not saved yet, by leaving the new ban to the
 * writer's copy. So when gen has not moved, the ban has not moved since
 * the read, or its event has not yet taken the stripe and will find what
 * is built now. Records for other objects on the stripe move gen too, so
 * after a few tries the time is read under the stripe instead. Returns
 * with the stripe held.
 *
 * gate is test_save_gate for the writer's copy, otherwise NULL. */
static void hogan_meta_lock(
    struct hogan_mstripe *ms, const struct objcore *oc, vtim_real *ban_t, const char *gate)
{
	vtim_real t;
	uint64_t  g;
	int	  i;

#ifndef HOGAN_DEBUG
	(void)gate;
#endif
	for (i = 0; i < HOGAN_META_TRIES; i++) {
		t = 0.0;
		Lck_Lock(&ban_mtx);
		g = __atomic_load_n(&ms->gen, __ATOMIC_RELAXED);
		if (oc->ban != NULL)
			t = BAN_Time(oc->ban);
		Lck_Unlock(&ban_mtx);
#ifdef HOGAN_DEBUG
		if (i == 0)
			hogan_test_gate(gate);
#endif
		PTOK(pthread_mutex_lock(&ms->mtx));
		if (ms->gen == g) {
			*ban_t = t;
			return;
		}
		PTOK(pthread_mutex_unlock(&ms->mtx));
	}
	PTOK(pthread_mutex_lock(&ms->mtx));
	*ban_t = hogan_ban_t(oc);
}

/* Under the stripe, once a record built from what hogan_meta_lock() read
 * is in place, or an event has left a moved ban to the writer's copy. */
static inline void hogan_meta_built(struct hogan_mstripe *ms)
{

	__atomic_store_n(&ms->gen, ms->gen + 1, __ATOMIC_RELAXED);
}

/* The MurmurHash3 finaliser: a bijection, so chaining it over the inputs
 * spreads a change in any bit over the whole result. */
static inline uint64_t hogan_mix(uint64_t h)
{

	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ULL;
	h ^= h >> 33;
	return h;
}

static uint64_t hogan_saved_hash(
    vtim_real t_origin, float ttl, float grace, float keep, vtim_real ban_t)
{
	uint64_t h, u;
	uint32_t a, b;

	memcpy(&u, &t_origin, sizeof u);
	h = hogan_mix(u);
	memcpy(&a, &ttl, sizeof a);
	memcpy(&b, &grace, sizeof b);
	h = hogan_mix(h ^ (((uint64_t)a << 32) | b));
	memcpy(&a, &keep, sizeof a);
	h = hogan_mix(h ^ a);
	memcpy(&u, &ban_t, sizeof u);
	return hogan_mix(h ^ u);
}

/* Call with the meta stripe held. */
static void hogan_saved_set(struct hogan_obj *ho, const struct objcore *oc, vtim_real ban_t)
{

	ho->saved_hash = hogan_saved_hash(oc->t_origin, oc->ttl, oc->grace, oc->keep, ban_t);
	hogan_flag_set(ho, HO_F_SAVED_VALID);
}

/* Call with the meta stripe held. */
static int hogan_saved_same(const struct hogan_obj *ho, const struct objcore *oc, vtim_real ban_t)
{

	return ho->saved_hash ==
	    hogan_saved_hash(oc->t_origin, oc->ttl, oc->grace, oc->keep, ban_t);
}

static void hogan_meta_build(struct hogan_meta *m, const struct objcore *oc, vtim_real ban_t)
{

	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	memset(m, 0, sizeof *m);
	m->magic = HOGAN_META_MAGIC;
	m->version = HOGAN_FORMAT_VERSION;
	EXP_COPY(m, oc);
	m->ban_t = ban_t;
}

/* The loader's verdict on a CF meta value. */
enum hogan_rec_check {
	HRC_OK,
	HRC_BAD, /* this record only: drop the object */
	HRC_FORMAT, /* written in another format: clear the database */
};

static enum hogan_rec_check hogan_meta_check(const char *val, size_t len, struct hogan_meta *m)
{

	/* Format 1 kept magic and version at the same offsets. Only a
	 * recognisable "HGMn" record clears the database: a damaged record
	 * that merely fails the magic would otherwise take every later
	 * object with it. */
	if (len < 8)
		return HRC_BAD;
	memcpy(m, val, 8);
	if (m->magic != HOGAN_META_MAGIC || m->version != HOGAN_FORMAT_VERSION)
		return (m->magic & 0x00ffffff) == (HOGAN_META_MAGIC & 0x00ffffff) ? HRC_FORMAT
										  : HRC_BAD;
	if (len != sizeof *m)
		return HRC_BAD;
	memcpy(m, val, sizeof *m);
	return HRC_OK;
}

/* Returns the Vary bytes inside val, or NULL if the record is unusable, and
 * the tag digests in *digests and *n. */
static const uint8_t *hogan_fixed_parse(const char *val, size_t len, struct hogan_fixed *f,
    const struct hg_digest **digests, unsigned *n)
{

	if (len < sizeof *f)
		return NULL;
	memcpy(f, val, sizeof *f);
	if (f->magic != HOGAN_FIXED_MAGIC || f->version != HOGAN_FORMAT_VERSION ||
	    len < sizeof *f + f->vary_len ||
	    hg_packed_decode((const uint8_t *)val + sizeof *f + f->vary_len,
		len - sizeof *f - f->vary_len, digests, n) != 0 ||
	    (f->flags & ~1U) != 0 || ((f->flags & 1) != (*n != 0)))
		return NULL;
	return (const uint8_t *)val + sizeof *f;
}

static int hogan_fixed_tags(const char *val, size_t len, struct hogan_fixed *f,
    const struct hg_digest **digests, unsigned *n)
{

	return hogan_fixed_parse(val, len, f, digests, n) == NULL ? -1 : 0;
}

/* What a saved object counts in g_live_bytes and against disk=, from its
 * fixed record of len bytes: the restore and the capacity scan must agree
 * on it. */
static uint64_t hogan_fixed_charge(const struct hogan_fixed *f, size_t len)
{

	return hogan_rec_bytes(vbe64dec(f->fa_len), f->vary_len, f->attr_len) + len - sizeof *f -
	    f->vary_len - 4;
}

/* What the 304 source check needs of the source object, copied while
 * something keeps the object alive, so that the check can run after that
 * guarantee is gone: an object's ID never changes. */
struct hogan_304_src {
	int			present;
	const struct stevedore *stv;
	uint64_t		id;
	int			dying;
	int			tagged;
};

static void hogan_304_src_copy(struct hogan_304_src *src, const struct objcore *oc)
{
	const struct hogan_obj *ho;

	memset(src, 0, sizeof *src);
	if (oc == NULL)
		return;
	src->present = 1;
	src->stv = oc->stobj->stevedore;
	src->dying = (oc->flags & OC_F_DYING) != 0;
	if (oc->stobj->priv2 == 0 || src->stv == NULL || src->stv->methods != &hogan_methods)
		return;
	ho = hogan_ho(oc);
	src->id = ho->id;
	src->tagged = (hogan_flags(ho) & HO_F_TAGGED) != 0;
}

/* Called only under sc's tag_order_mtx, which keeps the generation view
 * stable across the RocksDB read. */
static int hogan_tag_304_src_stale_locked(struct hogan_sc *sc, const struct hogan_304_src *src)
{
	struct hogan_tag_pending *pending;
	struct hogan_fixed	  fixed;
	const struct hg_digest	 *digests;
	char			  key[8], *value, *err = NULL;
	size_t			  len;
	unsigned		  n;

	if (sc->tag_uncertain || sc->tag_startup_unready)
		return 1;
	if (sc->tag_gen == NULL)
		return 0;
	if (!src->present)
		return 0;
	if (src->dying)
		return 1;
	if (src->stv != sc->stv || src->id == 0)
		return 0;
	if (src->id < hg_map_floor(sc->tag_gen))
		return 1;
	pending = hogan_tag_pending_find_locked(sc, src->id);
	if (pending != NULL)
		return hogan_tag_set_stale_locked(sc, src->id, pending->set);
	if (!src->tagged || src->id > sc->tag_gen_high)
		return 0;
	hogan_key(src->id, key);
	value = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_fixed, key, sizeof key, &len, &err);
	if (err != NULL || value == NULL ||
	    hogan_fixed_tags(value, len, &fixed, &digests, &n) != 0) {
		if (err != NULL)
			rocksdb_free(err);
		if (value != NULL)
			rocksdb_free(value);
		return 1;
	}
	if (hogan_tag_digests_stale_locked(sc, src->id, digests, n)) {
		rocksdb_free(value);
		return 1;
	}
	rocksdb_free(value);
	return 0;
}

/* Called only under the replacement store's tag_order_mtx. A 304 source
 * belongs to the busyobj, which the caller's fetch keeps alive. */
static int hogan_tag_304_source_stale_locked(struct hogan_sc *sc, struct objcore *oc)
{
	struct hogan_304_src src;

	hogan_304_src_copy(&src, oc);
	return hogan_tag_304_src_stale_locked(sc, &src);
}

/* Checks the attribute block at the start of a CF body value against the
 * body length from the fixed record. Returns the offset of the body, or 0
 * if the value is unusable; the block itself is never empty. */
static size_t hogan_attr_check(const char *val, size_t len, uint64_t body_len, struct hogan_attr *a)
{
	uint64_t want;

	if (len < sizeof *a)
		return 0;
	memcpy(a, val, sizeof *a);
	if (a->magic != HOGAN_ATTR_MAGIC || a->version != HOGAN_FORMAT_VERSION)
		return 0;
	want = sizeof *a + (uint64_t)a->headers_len + a->esidata_len;
	if (body_len > UINT64_MAX - want || len != want + body_len)
		return 0;
	return (size_t)want;
}

/* Every record of one object, in every column family keyed by id. */
static void hogan_wb_delete(const struct hogan_sc *sc, rocksdb_writebatch_t *wb, uint64_t id)
{
	char	 key[8];
	unsigned u;

	hogan_key(id, key);
	for (u = 0; u < HOGAN_OBJ_CFS; u++)
		rocksdb_writebatch_delete_cf(wb, sc->obj_cfs[u], key, sizeof key);
}

/* After the final close, when the writer has gone. */
static void hogan_db_delete(struct hogan_sc *sc, uint64_t id)
{
	rocksdb_writebatch_t *wb;
	char		     *err = NULL;

	wb = rocksdb_writebatch_create();
	hogan_wb_delete(sc, wb, id);
	rocksdb_write(sc->db, sc->wopt_sync, wb, &err);
	rocksdb_writebatch_destroy(wb);
	/* For the compaction request in a quiet cache, like the writer's
	 * deletes: the loader's deletes have no saves behind them. */
	if (err == NULL)
		__atomic_add_fetch(&sc->del_seq, 1, __ATOMIC_RELAXED);
	if (err != NULL) {
		HSTAT_ADD(sc, c_persist_fail, 1);
		rocksdb_free(err);
		hogan_unclean(sc, "a delete failed after the writer stopped");
		return;
	}
	HSTAT_ADD(sc, c_delete, 1);
}

/*--------------------------------------------------------------------
 * Counting objects and live bytes for the caps
 *
 * g_objects and g_live_bytes are the counts themselves, changed only by
 * atomic add and subtract, so a reader never sees a value one thread set
 * from a stale snapshot. An object enters both in hogan_allocobj(), or in
 * the loader, and leaves them once: when it is nuked (its slim, under
 * q_mtx in hogan_q_detach()) or freed, whichever comes first. Counting it
 * out at the nuke rather than at the free keeps a slow expiry thread from
 * making every new object nuke more than its own room.
 */

/* Call with q_mtx held. Moves the object's share of live bytes to bytes,
 * unless it no longer counts. */
static void hogan_charge_locked(struct hogan_sc *sc, struct hogan_obj *ho, uint64_t bytes)
{

	if (hogan_flags(ho) & HO_F_UNCOUNTED)
		return;
	if (bytes > ho->charged)
		HSTAT_ADD(sc, g_live_bytes, bytes - ho->charged);
	else if (bytes < ho->charged)
		HSTAT_SUB(sc, g_live_bytes, ho->charged - bytes);
	ho->charged = bytes;
}

/* Call with q_mtx held, for a save the writer has copied: the charge
 * becomes the size of the records written, which the object's delete takes
 * off rec_bytes again. */
static void hogan_charge_saved_locked(struct hogan_sc *sc, struct hogan_obj *ho, uint64_t bytes)
{

	if (hogan_flags(ho) & HO_F_UNCOUNTED)
		ho->charged = bytes;
	else
		hogan_charge_locked(sc, ho, bytes);
}

/* Call with q_mtx held. An object not saved is uncounted already, but a
 * nuke still leaves it waiting for the expiry thread, so it goes into
 * g_nuked_pending as well. */
static void hogan_uncount_locked(struct hogan_sc *sc, struct hogan_obj *ho, int nuked)
{
	unsigned flags = hogan_flags(ho);

	if (nuked && !(flags & HO_F_NUKED)) {
		hogan_flag_set(ho, HO_F_NUKED);
		HSTAT_ADD(sc, g_nuked_pending, 1);
	}
	if (flags & HO_F_UNCOUNTED)
		return;
	if (ho->qstate == HQ_SAVED)
		HSTAT_SUB(sc, g_live_bytes, ho->charged);
	else
		hogan_charge_locked(sc, ho, 0);
	hogan_flag_set(ho, HO_F_UNCOUNTED);
	HSTAT_SUB(sc, g_objects, 1);
}

/* Call with q_mtx held. Gauges are set rather than adjusted so that they
 * always agree with the sums the decisions are taken on. */
static void hogan_unsaved_gauges_locked(struct hogan_sc *sc)
{
	uint64_t t;

	sc->stats->g_unsaved_bytes = sc->u_bytes;
	sc->stats->g_unsaved_fetch_bytes = sc->u_fetch;
	t = sc->u_bytes + sc->u_fetch;
	if (t > sc->stats->g_unsaved_peak)
		sc->stats->g_unsaved_peak = t;
}

/* Call with q_mtx held. Gives back the reservation of an object created
 * while saves were stopped, once its fetch is over one way or another.
 * Returns whether it held one. */
static int hogan_unrefuse_locked(struct hogan_sc *sc, struct hogan_obj *ho)
{

	if (!(hogan_flags(ho) & HO_F_REFUSED))
		return 0;
	assert(sc->u_fetch >= ho->charged);
	sc->u_fetch -= ho->charged;
	ho->charged = 0;
	hogan_flag_clear(ho, HO_F_REFUSED);
	hogan_unsaved_gauges_locked(sc);
	return 1;
}

/* disk=: whether saving bytes more now could take the directory past it,
 * counting the blocks at the last scan, what the writer has written since,
 * and the reserve for what RocksDB will still write on its own; or whether
 * the filesystem is too short of space for that whatever disk= says.
 *
 * disk_written is read first, with acquire: hogan_disk_update() publishes
 * a new scan before it takes the bytes that scan covers off disk_written,
 * so a reader that sees the smaller disk_written sees the new scan too,
 * rather than an old scan without the bytes written since. */
static int hogan_disk_full(struct hogan_sc *sc, uint64_t bytes)
{
	uint64_t w, b;

	if (sc->cap_disk == 0)
		return 0;
	if (__atomic_load_n(&sc->fs_short, __ATOMIC_RELAXED))
		return 1;
	w = __atomic_load_n(&sc->disk_written, __ATOMIC_ACQUIRE);
	b = __atomic_load_n(&sc->disk_scanned, __ATOMIC_ACQUIRE) + w +
	    __atomic_load_n(&sc->disk_reserve, __ATOMIC_RELAXED) + bytes;
	return b >= sc->cap_disk;
}

/*--------------------------------------------------------------------
 * The write-behind queue and its writer
 *
 * One writer and one FIFO keep, for every id, the order save, metadata
 * updates, delete: an update or delete is only queued once the save has
 * left the queue (the event callback waits for SAVED_VALID, objfree for
 * HQ_SAVED), so it lands in a later batch. Ids come from next_id, which only
 * grows and starts at the id mark, above every id ever written, so no
 * record can be confused with an older object's.
 */

/* Returns whether the writer must be woken. The caller signals q_work once
 * it has let go of q_mtx and of any meta stripe, so that the woken writer
 * does not block on q_mtx at once, and a producer that loses the CPU inside
 * the futex call holds no lock. The record was queued under q_mtx, and the
 * writer looks at the queue under q_mtx before every wait, so a late signal
 * cannot be lost; at worst it wakes the writer for nothing. */
static int hogan_enqueue_locked(struct hogan_sc *sc, struct hogan_rec *r)
{

	if (sc->q_len == 0 && sc->linger > 0)
		AZ(clock_gettime(CLOCK_MONOTONIC, &sc->q_first_t));
	VTAILQ_INSERT_TAIL(&sc->queue, r, list);
	sc->q_len++;
	sc->q_items++;
	sc->stats->g_queue_items = sc->q_items;
	/* The writer only waits in those two places; a signal while it is
	 * copying or writing would be a futex call per record for nothing. */
	return sc->w_idle || (sc->w_linger && sc->q_len >= HOGAN_BATCH);
}

/* Writer, with q_mtx held and records queued: let a short batch fill for
 * up to linger µs after its first record arrived. Does not wait while a
 * producer is blocked on the byte cap, since only taking the batch frees
 * room, nor once stopping. */
static void hogan_linger(struct hogan_sc *sc)
{
	struct timespec dl;
	int		r;

	if (sc->linger == 0)
		return;
	dl = sc->q_first_t;
	dl.tv_sec += sc->linger / 1000000;
	dl.tv_nsec += (long)(sc->linger % 1000000) * 1000;
	if (dl.tv_nsec >= 1000000000) {
		dl.tv_sec++;
		dl.tv_nsec -= 1000000000;
	}
	for (;;) {
		if (sc->q_len >= HOGAN_BATCH) {
			sc->stats->c_batch_full++;
			return;
		}
		if (sc->q_stop || sc->q_waiters > 0 || sc->q_len == 0) {
			sc->stats->c_linger_cut++;
			return;
		}
		sc->w_linger = 1;
		r = pthread_cond_timedwait(&sc->q_work, &sc->q_mtx, &dl);
		sc->w_linger = 0;
		if (r == ETIMEDOUT) {
			sc->stats->c_linger_timeout++;
			return;
		}
		PTOK(r);
	}
}

/* Queue a metadata put, a delete, a ban list or a walker fence. Returns 0
 * when no writer runs any more (after the final close), and the caller
 * must write it itself. With wake NULL the writer is signalled here;
 * otherwise *wake says whether the caller must call hogan_wake() once it
 * holds no lock. */
static int hogan_enqueue(struct hogan_sc *sc, struct hogan_rec *r, int *wake)
{
	int ok, w = 0;

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	ok = sc->q_running;
	if (ok)
		w = hogan_enqueue_locked(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (wake != NULL)
		*wake = w;
	else if (w)
		PTOK(pthread_cond_signal(&sc->q_work));
	return ok;
}

static inline void hogan_wake(struct hogan_sc *sc, int wake)
{

	if (wake)
		PTOK(pthread_cond_signal(&sc->q_work));
}

/* Copy one object into the batch. Its qstate is HQ_COPYING, so objfree and
 * slim wait and the body stays put, and it is not listed, so it cannot be
 * evicted. Returns the body length. With nothing added, it returns
 * HOGAN_SAVE_CANCELLED for an object expired or killed while its save
 * waited, whose records must not be written once OEV_EXPIRE has marked it,
 * which is no failure, and -1 when the save failed. Sets *charge to the
 * hogan_fixed_charge() of what it added. */
#define HOGAN_SAVE_CANCELLED (-2)
static int64_t hogan_batch_save(
    struct hogan_sc *sc, rocksdb_writebatch_t *wb, struct objcore *oc, uint64_t *charge)
{
	struct hogan_obj	 *ho;
	struct object		 *o;
	struct storage		 *st;
	struct hogan_meta	  meta;
	struct hogan_fixed	  fixed;
	struct hogan_attr	  attr;
	const char		 *vals_s[16], **vals = vals_s;
	size_t			  lens_s[16], *lens = lens_s;
	const char		 *keyp, *fvals[3];
	size_t			  keylen, flens[3], packed_len;
	void			 *packed = NULL;
	uint64_t		  body_len = 0;
	unsigned		  n = 0, nv, i;
	struct hogan_mstripe	 *ms;
	vtim_real		  ban_t;
	char			  key[8];
	struct hogan_tag_pending *pending = NULL;

	ho = hogan_ho(oc);
	AN(hogan_res_of(oc));
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	CHECK_OBJ_NOTNULL(oc->objhead, OBJHEAD_MAGIC);
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	assert(hogan_flags(ho) & HO_F_FA_FINAL);

	memset(&attr, 0, sizeof attr);
	attr.magic = HOGAN_ATTR_MAGIC;
	attr.version = HOGAN_FORMAT_VERSION;
	attr.headers_len = o->va_headers_len;
	if (o->aa_esidata != NULL) {
		CHECK_OBJ(o->aa_esidata, STORAGE_MAGIC);
		attr.esidata_len = o->aa_esidata->len;
	}
	memcpy(attr.fa_gzipbits, o->fa_gzipbits, sizeof attr.fa_gzipbits);
	memcpy(attr.fa_lastmodified, o->fa_lastmodified, sizeof attr.fa_lastmodified);

	/* The attribute block, the headers and the ESI data go in front of
	 * the body slices. */
	VTAILQ_FOREACH (st, &o->list, list)
		n++;
	nv = 3 + n;
	if (nv > 16) {
		vals = malloc(nv * sizeof *vals);
		lens = malloc(nv * sizeof *lens);
		if (vals == NULL || lens == NULL) {
			free(vals);
			free(lens);
			return -1;
		}
	}
	vals[0] = (const char *)&attr;
	lens[0] = sizeof attr;
	vals[1] = attr.headers_len > 0 ? (const char *)o->va_headers : "";
	lens[1] = attr.headers_len;
	vals[2] = attr.esidata_len > 0 ? (const char *)o->aa_esidata->ptr : "";
	lens[2] = attr.esidata_len;
	/* The list is newest first; the body is stored oldest first. */
	i = nv;
	VTAILQ_FOREACH (st, &o->list, list) {
		i--;
		vals[i] = (const char *)st->ptr;
		lens[i] = st->len;
		body_len += st->len;
	}
	assert(i == 3);
	assert(body_len == hogan_body_len(ho));

	/* From the stub: these are the copies Vinyl is served from, and they
	 * are final once FA_FINAL is set. */
	memset(&fixed, 0, sizeof fixed);
	fixed.magic = HOGAN_FIXED_MAGIC;
	fixed.version = HOGAN_FORMAT_VERSION;
	fixed.oa_present = oc->oa_present;
	memcpy(fixed.digest, oc->objhead->digest, sizeof fixed.digest);
	memcpy(fixed.fa_len, ho->fa_len, sizeof fixed.fa_len);
	memcpy(fixed.fa_vxid, ho->fa_vxid, sizeof fixed.fa_vxid);
	fixed.vary_len = hogan_vary_len(sc, ho);
	fixed.fa_flags = ho->fa_flags;
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	pending = hogan_tag_pending_find_locked(sc, ho->id);
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	if (pending != NULL)
		fixed.flags |= 1;
	assert((uint64_t)attr.headers_len + attr.esidata_len <= UINT32_MAX);
	fixed.attr_len = attr.headers_len + attr.esidata_len;
	fvals[0] = (const char *)&fixed;
	flens[0] = sizeof fixed;
	fvals[1] = hogan_vary_data(sc, ho);
	flens[1] = hogan_vary_len(sc, ho);
	{
		struct hogan_tagset untagged = {0};
		if (hg_packed_encode(
			pending == NULL ? &untagged : pending->set, &packed, &packed_len) != 0) {
			if (vals != vals_s)
				free(vals);
			if (lens != lens_s)
				free(lens);
			return -1;
		}
	}
	fvals[2] = packed;
	flens[2] = packed_len;

	/* The record reflects the objcore as it is now. An event that came
	 * while the save was queued found SAVED_VALID clear and left it to
	 * us, moving gen so that a ban read before it moved is read again;
	 * one that comes after this sees what we wrote. */
	ms = &sc->meta_stripes[ho->id % HOGAN_STRIPES];
#ifdef HOGAN_DEBUG
	hogan_meta_lock(ms, oc, &ban_t, sc->test_save_gate);
#else
	hogan_meta_lock(ms, oc, &ban_t, NULL);
#endif
	if (hogan_flags(ho) & HO_F_TAG_INVALID) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		free(packed);
		if (vals != vals_s)
			free(vals);
		if (lens != lens_s)
			free(lens);
		return HOGAN_SAVE_CANCELLED;
	}
	hogan_meta_build(&meta, oc, ban_t);
	hogan_saved_set(ho, oc, ban_t);
	hogan_meta_built(ms);
	PTOK(pthread_mutex_unlock(&ms->mtx));

	/* In the same batch as the save, so no record on disk is ever at or
	 * above the mark on disk. */
	if (ho->id >= sc->id_mark) {
		sc->id_mark =
		    ho->id > UINT64_MAX - HOGAN_ID_BLOCK ? UINT64_MAX : ho->id + HOGAN_ID_BLOCK;
		hogan_key(sc->id_mark, key);
		rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_idmark_key,
		    sizeof hogan_idmark_key - 1, key, sizeof key);
	}

	hogan_key(ho->id, key);
	keyp = key;
	keylen = sizeof key;
	/* Every call copies the bytes into the batch, which is what lets
	 * objfree go ahead once we mark the object saved. */
	rocksdb_writebatch_putv_cf(wb, sc->cf_body, 1, &keyp, &keylen, (int)nv, vals, lens);
	rocksdb_writebatch_putv_cf(wb, sc->cf_fixed, 1, &keyp, &keylen, 3, fvals, flens);
	rocksdb_writebatch_put_cf(
	    wb, sc->cf_meta, key, sizeof key, (const char *)&meta, sizeof meta);
#ifdef HOGAN_DEBUG
	if (pending != NULL && sc->test_tag_save_fail != NULL &&
	    access(sc->test_tag_save_fail, F_OK) == 0) {
		free(packed);
		if (vals != vals_s)
			free(vals);
		if (lens != lens_s)
			free(lens);
		return -1;
	}
#endif
	if (vals != vals_s)
		free(vals);
	if (lens != lens_s)
		free(lens);
	if (pending != NULL) {
		const struct hg_digest *d;
		unsigned		nd;
		if (hg_packed_decode(packed, packed_len, &d, &nd) == 0)
			hogan_res_attach_digests(sc, oc, d, nd);
	}
	free(packed);
	*charge = hogan_fixed_charge(&fixed, flens[0] + flens[1] + flens[2]);
	return (int64_t)body_len;
}

/* Whether a ban list export is to be written. Writer only, or under q_mtx
 * and bans_mtx once the writer has stopped.
 *
 * Not after a batch was given up while stopping: that batch may have held
 * deletes of objects killed by bans this list keeps only in short form, or
 * records that name bans it no longer has. The list already on disk, with
 * the keys of the bans added since, holds every ban this one does except
 * one whose key could not be written.
 *
 * Not when an export with a higher bound was taken already. Vinyl takes
 * the snapshot under ban_mtx and calls us after dropping it, so two exports
 * can reach the queue in either order; the bound follows the order of the
 * snapshots, and the newer list must stay. Two exports with the same bound
 * have the same newest ban and differ only by bans retired at the old end
 * and bans marked completed, so whichever is written last is safe. */
static int hogan_bans_take(struct hogan_sc *sc, const struct hogan_rec *r)
{

	CHECK_OBJ_NOTNULL(r, HOGAN_REC_MAGIC);
	assert(r->kind == HR_BANS);
	if (sc->q_lost || r->bound < sc->bans_bound)
		return 0;
	sc->bans_bound = r->bound;
	return 1;
}

/* Replace the saved list: the ban+ keys below the bound go, in the same
 * batch as the new list. Keys at or above it are of bans added after
 * Vinyl's snapshot, which the list lacks. */
static void hogan_wb_bans(
    const struct hogan_sc *sc, rocksdb_writebatch_t *wb, const struct hogan_rec *r)
{
	char hi[sizeof hogan_ban_prefix + 16];
	int  l;

	l = snprintf(hi, sizeof hi, "%s%016jx", hogan_ban_prefix, (uintmax_t)r->bound);
	assert(l > 0 && (size_t)l < sizeof hi);
	rocksdb_writebatch_delete_range_cf(
	    wb, sc->cf_default, hogan_ban_prefix, sizeof hogan_ban_prefix - 1, hi, (size_t)l);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_bans_key, sizeof hogan_bans_key - 1,
	    (const char *)r->bans, r->banslen);
}

/* Attribute reloads go over mem_max without dropping anything, and when
 * the hot set fits in RAM no fetch allocation comes along to win the
 * overshoot back: a lurker sweep could leave every stub's attributes in
 * RAM. The writer holds no Vinyl lock, so it drops the overshoot for them.
 * Objects reloaded without their body are listed at the head of res_list,
 * so they go first. */
static void hogan_reclaim(struct hogan_sc *sc)
{
	size_t over = 0;

	Lck_Lock(&sc->mtx);
	if (sc->mem_alloc > sc->mem_max)
		over = (size_t)(sc->mem_alloc - sc->mem_max);
	Lck_Unlock(&sc->mtx);
	if (over == 0)
		return;
	HSTAT_ADD(sc, c_reclaim, 1);
	(void)hogan_evict(sc, over, NULL);
}

/* Called by an attribute reload that went over mem_max. q_mtx is a leaf,
 * so this is safe under oh->mtx and the reload stripe. A writer that is
 * lingering or busy reclaims after its batch. */
static void hogan_reclaim_wake(struct hogan_sc *sc)
{

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (!sc->q_reclaim) {
		sc->q_reclaim = 1;
		if (sc->w_idle || sc->w_backoff)
			PTOK(pthread_cond_signal(&sc->q_work));
	}
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
}

#define HOGAN_BACKOFF_MAX_MS 1000

/* Write a batch, and write it again until RocksDB takes it. Dropping it
 * instead would let written_seq pass it, and eviction would then drop
 * objects whose only copy is in RAM. Later records wait behind it, which
 * also keeps each object's save, updates and delete in order. While it
 * fails the writer pauses between tries, 1 ms doubling to a second, and
 * runs the reclaims asked for meanwhile, so objects saved in earlier
 * batches are still dropped.
 *
 * RocksDB latches some errors, a failed WAL creation among them: every
 * later write returns the same error until the database is reopened.
 * Hogan does not reopen it while running, so only a restart of the child
 * ends that kind of outage.
 *
 * Returns NULL once the batch is written. When stopping, a batch that still
 * fails is given up and the error returned, for the caller to free:
 * otherwise a write that can never succeed would keep the child from
 * exiting. */
static char *hogan_batch_write(struct hogan_sc *sc, rocksdb_writebatch_t *wb)
{
	struct timespec dl;
	unsigned	fails = 0, ms = 1;
	char	       *err;
	int		r, stop;

#ifdef HOGAN_DEBUG
	hogan_test_gate(sc->test_write_gate);
	hogan_test_step(sc);
#endif
	for (;;) {
		err = NULL;
#ifdef HOGAN_DEBUG
		/* rocksdb_free() is free(), so this copy goes the same way as
		 * RocksDB's own message. */
		if (sc->test_write_fail != NULL && access(sc->test_write_fail, F_OK) == 0) {
			err = strdup("test_write_fail");
			AN(err);
		} else
#endif
			rocksdb_write(sc->db, sc->wopt, wb, &err);
		if (err == NULL)
			break;
		HSTAT_ADD(sc, c_write_fail, 1);
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		stop = sc->q_stop;
		if (!stop && fails == 0) {
			sc->q_failing = 1;
			sc->stats->g_write_failing = 1;
		}
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (stop)
			return err;
		if (fails++ == 0) {
			fprintf(stderr,
			    "hogan: batch write failed, trying "
			    "again: %s\n",
			    err);
			/* Saves waiting for room stop waiting (hogan_bocdone()). */
			PTOK(pthread_cond_broadcast(&sc->q_done));
		}
		rocksdb_free(err);
		AZ(clock_gettime(CLOCK_MONOTONIC, &dl));
		dl.tv_sec += ms / 1000;
		dl.tv_nsec += (long)(ms % 1000) * 1000000;
		if (dl.tv_nsec >= 1000000000) {
			dl.tv_sec++;
			dl.tv_nsec -= 1000000000;
		}
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		sc->w_backoff = 1;
		for (;;) {
			if (sc->q_reclaim) {
				sc->q_reclaim = 0;
				PTOK(pthread_mutex_unlock(&sc->q_mtx));
				hogan_reclaim(sc);
				PTOK(pthread_mutex_lock(&sc->q_mtx));
				continue;
			}
			if (sc->q_stop)
				break;
			r = pthread_cond_timedwait(&sc->q_work, &sc->q_mtx, &dl);
			if (r == ETIMEDOUT)
				break;
			PTOK(r);
		}
		sc->w_backoff = 0;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		if (ms < HOGAN_BACKOFF_MAX_MS)
			ms *= 2;
	}
	if (fails > 0) {
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		sc->q_failing = 0;
		sc->stats->g_write_failing = 0;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		HSTAT_ADD(sc, c_write_recover, 1);
		fprintf(stderr, "hogan: batch written after %u failed tries\n", fails);
	}
	return NULL;
}

static void *hogan_writer(void *priv)
{
	struct hogan_sc	 *sc;
	struct hogan_rec *r, *r2;
	struct hogan_obj *ho;
	struct hogan_res *res;
	VTAILQ_HEAD(, hogan_rec) batch;
	rocksdb_writebatch_t *wb;
	char		      key[8], *err, *savepoint_error;
	unsigned	      nrec, nother, nsave, nmeta, ndel, nfail, nbans, nbskip, nfence;
	unsigned	      ncancel;
	int		      onlymeta;
	uint64_t	      seq, saved_bytes, queued_bytes, prior_mark, fence, bans_bound;
	uint64_t	      charge, saved_charge, deleted_charge;
	uint64_t	      tag_saved[HOGAN_BATCH];
	unsigned	      ntag_saved;
#ifdef HOGAN_DEBUG
	unsigned ntag_dropped;
#endif
	size_t	wbsize;
	int64_t len;

	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	(void)pthread_setname_np(pthread_self(), "hogan-write");
	VTAILQ_INIT(&batch);

	for (;;) {
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		while (VTAILQ_EMPTY(&sc->queue) && !sc->q_stop && !sc->q_reclaim) {
			sc->w_idle = 1;
			PTOK(pthread_cond_wait(&sc->q_work, &sc->q_mtx));
			sc->w_idle = 0;
		}
		if (sc->q_reclaim) {
			/* One try per request, whatever it frees: when what
			 * is listed is all in use or not yet on disk, trying
			 * again at once would spin. */
			sc->q_reclaim = 0;
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
			hogan_reclaim(sc);
			continue;
		}
		if (!VTAILQ_EMPTY(&sc->queue))
			hogan_linger(sc);
		/* Every record may have been cancelled while lingering. */
		if (VTAILQ_EMPTY(&sc->queue) && !sc->q_stop) {
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
			continue;
		}
		if (VTAILQ_EMPTY(&sc->queue)) {
			/* Stopping, and everything is written. */
			sc->q_running = 0;
			PTOK(pthread_cond_broadcast(&sc->q_done));
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
			break;
		}
		/* Past HOGAN_BATCH only while every record, the next one
		 * included, is a metadata update: the batch stops in front of
		 * a save rather than taking it into a longer sync. Lingering
		 * still ends at HOGAN_BATCH, so no save waits for a large
		 * batch to fill. */
		nrec = nother = 0;
		onlymeta = 1;
		while ((r = VTAILQ_FIRST(&sc->queue)) != NULL) {
			if (r->kind != HR_META)
				onlymeta = 0;
			if (nrec >= (onlymeta ? HOGAN_META_BATCH : HOGAN_BATCH))
				break;
			if (r->kind != HR_META)
				nother++;
			VTAILQ_REMOVE(&sc->queue, r, list);
			VTAILQ_INSERT_TAIL(&batch, r, list);
			if (r == sc->q_bans)
				sc->q_bans = NULL;
			if (r->kind == HR_SAVE) {
				ho = hogan_ho(r->oc);
				assert(hogan_res_of(r->oc)->save == r);
				hogan_res_of(r->oc)->save = NULL;
				ho->qstate = HQ_COPYING;
			}
			nrec++;
		}
		assert(nrec <= HOGAN_META_BATCH);
		assert(nother == 0 || nrec <= HOGAN_BATCH);
		/* Records left behind keep q_first_t: they have waited at
		 * least that long, so the next batch does not linger. */
		sc->q_len -= nrec;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));

		seq = ++sc->batch_seq;
		wb = rocksdb_writebatch_create();
		nsave = nmeta = ndel = nfail = nbans = nbskip = nfence = 0;
		ncancel = 0;
		bans_bound = 0;
		ntag_saved = 0;
		saved_bytes = queued_bytes = fence = 0;
		saved_charge = deleted_charge = 0;
		VTAILQ_FOREACH (r, &batch, list) {
			CHECK_OBJ_NOTNULL(r, HOGAN_REC_MAGIC);
			switch (r->kind) {
			case HR_SAVE:
				ho = hogan_ho(r->oc);
				queued_bytes += r->qbytes;
				rocksdb_writebatch_set_save_point(wb);
				prior_mark = sc->id_mark;
				len = hogan_batch_save(sc, wb, r->oc, &charge);
				savepoint_error = NULL;
				if (len < 0) {
					rocksdb_writebatch_rollback_to_save_point(
					    wb, &savepoint_error);
					/* Rollback removes the durable reservation too, so a
					 * later save must publish the mark again. */
					sc->id_mark = prior_mark;
				} else {
					rocksdb_writebatch_pop_save_point(wb, &savepoint_error);
					if (hogan_flags(ho) & HO_F_TAGGED) {
						assert(ntag_saved < HOGAN_BATCH);
						tag_saved[ntag_saved++] = ho->id;
					}
				}
				AZ(savepoint_error);
				r->copied = len >= 0;
				if (len == HOGAN_SAVE_CANCELLED) {
					ncancel++;
				} else if (len < 0) {
					nfail++;
				} else {
					saved_bytes += (uint64_t)len;
					nsave++;
					r->qbytes = charge;
					saved_charge += charge;
				}
				break;
			case HR_META:
				hogan_key(r->id, key);
				rocksdb_writebatch_put_cf(wb, sc->cf_meta, key, sizeof key,
				    (const char *)&r->meta, sizeof r->meta);
				nmeta++;
				break;
			case HR_DELETE:
				hogan_wb_delete(sc, wb, r->id);
				ndel++;
				deleted_charge += r->qbytes;
				break;
			case HR_BANS:
				if (hogan_bans_take(sc, r)) {
					hogan_wb_bans(sc, wb, r);
					bans_bound = r->bound;
					nbans++;
				} else
					nbskip++;
				break;
			case HR_FENCE:
				if (r->id > fence)
					fence = r->id;
				nfence++;
				break;
			default:
				WRONG("hogan: queue record kind");
			}
		}

		/* List the copied objects for eviction. save_seq keeps their
		 * bodies in RAM until this batch is on disk. */
		PTOK(pthread_mutex_lock(&sc->res_mtx));
		VTAILQ_FOREACH (r, &batch, list) {
			if (r->kind != HR_SAVE || !r->copied)
				continue;
			ho = hogan_ho(r->oc);
			res = hogan_res_of(r->oc);
			res->save_seq = seq;
			hogan_flag_set(ho, HO_F_PERSISTED | HO_F_LISTED);
			VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
		}
		PTOK(pthread_mutex_unlock(&sc->res_mtx));
		HSTAT_ADD(sc, g_resident, nsave);

		/* Release the objects. objfree may free an object as soon as
		 * its qstate leaves HQ_COPYING and q_mtx is dropped, so this
		 * is the writer's last look at them. The records themselves
		 * are freed after unlocking: free() can enter the kernel, and
		 * a writer that lost the CPU there held up every producer. */
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		VTAILQ_FOREACH (r, &batch, list) {
			if (r->kind != HR_SAVE)
				continue;
			ho = hogan_ho(r->oc);
			assert(ho->qstate == HQ_COPYING);
			ho->qstate = r->copied ? HQ_SAVED : HQ_NONE;
			if (!r->copied)
				hogan_charge_locked(sc, ho, 0);
			else
				hogan_charge_saved_locked(sc, ho, r->qbytes);
		}
		assert(sc->q_bytes >= queued_bytes);
		sc->q_bytes -= queued_bytes;
		sc->stats->g_queue_bytes = sc->q_bytes;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		PTOK(pthread_cond_broadcast(&sc->q_done));
		VTAILQ_FOREACH_SAFE (r, &batch, list, r2) {
			VTAILQ_REMOVE(&batch, r, list);
			free(r->bans);
			FREE_OBJ(r);
		}

		err = hogan_batch_write(sc, wb);
		/* The WAL grows by about this much at once, and the flush
		 * writes it again later; the reserve covers the flush. With
		 * wal=0 only the flush writes it, so this counts it early. */
		(void)rocksdb_writebatch_data(wb, &wbsize);
		__atomic_add_fetch(&sc->disk_written, (uint64_t)wbsize, __ATOMIC_RELEASE);
		rocksdb_writebatch_destroy(wb);

		/* g_queue_items counts records until they are written, so a
		 * test that waits for zero before kill -9 knows what survives. */
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		sc->q_items -= nrec;
		sc->stats->g_queue_items = sc->q_items;
		/* A batch given up earlier may have held a delete queued
		 * before this fence, so no later fence counts as written. */
		if (err == NULL && !sc->q_lost && fence > sc->walk_fenced)
			sc->walk_fenced = fence;
		/* The export holds every ban numbered below its bound that is
		 * still in Vinyl's list. */
		if (err == NULL && sc->ban_unsaved != 0 && sc->ban_unsaved <= bans_bound)
			sc->ban_unsaved = 0;
		PTOK(pthread_cond_broadcast(&sc->q_done));
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		HSTAT_ADD(sc, c_batch, 1);
		if (err != NULL) {
			/* Given up while stopping. written_seq stays where it
			 * is from now on, so nothing listed from this batch
			 * on is taken to be on disk. */
			fprintf(stderr,
			    "hogan: stopping, %u records not "
			    "written: %s\n",
			    nrec, err);
			rocksdb_free(err);
			HSTAT_ADD(sc, c_persist_fail, nrec - nbans - nbskip - nfence - ncancel);
			HSTAT_ADD(sc, c_cancel, ncancel);
			HSTAT_ADD(sc, c_ban_export_skip, nbans + nbskip);
			sc->id_mark = sc->id_mark_written;
			sc->q_lost = 1;
			hogan_unclean(sc,
			    "a write batch was given up while "
			    "stopping");
			continue;
		}
		if (ntag_saved > 0) {
#ifdef HOGAN_DEBUG
			ntag_dropped = hogan_tag_pending_drop_batch(sc, tag_saved, ntag_saved);
			HSTAT_ADD(sc, c_test_pending_drop_writer, ntag_dropped);
#else
			(void)hogan_tag_pending_drop_batch(sc, tag_saved, ntag_saved);
#endif
		}
		for (unsigned u = 0; u < ntag_saved; u++)
			HSTAT_ADD(sc, c_tag_save, 1);
		sc->id_mark_written = sc->id_mark;
		if (!sc->q_lost)
			__atomic_store_n(&sc->written_seq, seq, __ATOMIC_RELEASE);
		if (nsave > 0)
			__atomic_store_n(
			    &sc->last_save_ms, (uint64_t)(VTIM_mono() * 1e3), __ATOMIC_RELAXED);
		if (ndel > 0)
			__atomic_add_fetch(&sc->del_seq, ndel, __ATOMIC_RELAXED);
		/* Modulo 2^64: a batch can delete more than it saves. */
		(void)__atomic_add_fetch(
		    &sc->rec_objects, (uint64_t)nsave - ndel, __ATOMIC_RELAXED);
		(void)__atomic_add_fetch(
		    &sc->rec_bytes, saved_charge - deleted_charge, __ATOMIC_RELAXED);
		HSTAT_ADD(sc, c_persist, nsave);
		HSTAT_ADD(sc, c_persist_bytes, saved_bytes);
		HSTAT_ADD(sc, c_meta_update, nmeta);
		HSTAT_ADD(sc, c_delete, ndel);
		HSTAT_ADD(sc, c_persist_fail, nfail);
		HSTAT_ADD(sc, c_cancel, ncancel);
		HSTAT_ADD(sc, c_ban_export, nbans);
		HSTAT_ADD(sc, c_ban_export_skip, nbskip);
	}
	return NULL;
}

/* Take an object out of the write-behind path before its body goes away,
 * and out of the counts for the caps. Waits while the writer copies it,
 * cancels a save still queued, and says whether a save reached a batch, so
 * a delete must follow.
 *
 * An object not saved leaves the unsaved bytes in two steps when it is
 * slimmed first: a slim frees the body but not the object's own storage,
 * keep bytes, which go at the free. A reservation still held at a free
 * means the fetch freed its own object, as Vinyl does to replace a failed
 * fetch that was not streamed with an error response; nothing else gives
 * it back on that path. */
static int hogan_q_detach(struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho, int nuked,
    int slim, uint64_t keep)
{
	struct hogan_rec *r = NULL;
	uint64_t	  len;
	int		  saved;

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (ho->qstate == HQ_COPYING)
		sc->stats->c_copy_wait++;
	while (ho->qstate == HQ_COPYING)
		PTOK(pthread_cond_wait(&sc->q_done, &sc->q_mtx));
	if (ho->qstate == HQ_QUEUED) {
		/* A queued object has not been listed yet, so its body and
		 * its hogan_res are still there. */
		AN(hogan_res_of(oc));
		r = hogan_res_of(oc)->save;
		CHECK_OBJ_NOTNULL(r, HOGAN_REC_MAGIC);
		assert(r->oc == oc);
		hogan_res_of(oc)->save = NULL;
		VTAILQ_REMOVE(&sc->queue, r, list);
		sc->q_len--;
		sc->q_items--;
		sc->stats->g_queue_items = sc->q_items;
		len = r->qbytes;
		assert(sc->q_bytes >= len);
		sc->q_bytes -= len;
		sc->stats->g_queue_bytes = sc->q_bytes;
		ho->qstate = HQ_NONE;
		/* Atomic: the writer counts cancels outside q_mtx. */
		HSTAT_ADD(sc, c_cancel, 1);
		PTOK(pthread_cond_broadcast(&sc->q_done));
	}
	saved = ho->qstate == HQ_SAVED;
	hogan_uncount_locked(sc, ho, nuked);
	if (hogan_flags(ho) & HO_F_UNSAVED) {
		if (!slim)
			keep = 0;
		else if (keep > ho->charged)
			keep = ho->charged;
		assert(sc->u_bytes >= ho->charged);
		sc->u_bytes -= ho->charged - keep;
		ho->charged = keep;
		if (!slim)
			hogan_flag_clear(ho, HO_F_UNSAVED);
		hogan_unsaved_gauges_locked(sc);
	}
	if (!slim && hogan_unrefuse_locked(sc, ho))
		HSTAT_ADD(sc, c_unsaved_dropped, 1);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (r != NULL)
		FREE_OBJ(r);
	return saved;
}

/*--------------------------------------------------------------------
 * Reading an object back. Every caller holds a reference or oh->mtx, so the
 * object cannot be freed or evicted until it lets go. The reference is also
 * what bounds the overshoot when a delivery's reload has to go over the RAM
 * size: each forced body stays pinned only while it is delivered.
 */

static void hogan_vlog(const struct worker *wrk, enum VSL_tag_e tag, const char *fmt, va_list ap)
{

	if (wrk->vsl != NULL)
		VSLbv(wrk->vsl, tag, fmt, ap);
	else
		VSLv(tag, NO_VXID, fmt, ap);
}

static void v_printflike_(2, 3) hogan_log(const struct worker *wrk, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	hogan_vlog(wrk, SLT_Error, fmt, ap);
	va_end(ap);
}

/* One Get of the object's CF body value, checked against the stub's body
 * length. Returns the slice and sets *off to the start of the body, or
 * returns NULL after logging why. */
static rocksdb_pinnableslice_t *hogan_read(const struct worker *wrk, struct hogan_sc *sc,
    const struct hogan_obj *ho, struct hogan_attr *attr, const char **val, size_t *vlen,
    size_t *off)
{
	rocksdb_pinnableslice_t *ps;
	char			 key[8], *err = NULL;

#ifdef HOGAN_DEBUG
	if (sc->test_read_fail > 0 &&
	    __atomic_add_fetch(&sc->test_reads, 1, __ATOMIC_RELAXED) == sc->test_read_fail) {
		hogan_log(wrk, "hogan: id %ju: read failed (test_read_fail)", (uintmax_t)ho->id);
		return NULL;
	}
#endif
	hogan_key(ho->id, key);
	ps = rocksdb_get_pinned_cf(sc->db, sc->ropt, sc->cf_body, key, sizeof key, &err);
	if (err != NULL) {
		hogan_log(wrk, "hogan: id %ju: read: %s", (uintmax_t)ho->id, err);
		rocksdb_free(err);
		if (ps != NULL)
			rocksdb_pinnableslice_destroy(ps);
		return NULL;
	}
	if (ps == NULL) {
		hogan_log(wrk, "hogan: id %ju: no body record", (uintmax_t)ho->id);
		return NULL;
	}
	*val = rocksdb_pinnableslice_value(ps, vlen);
	*off = hogan_attr_check(*val, *vlen, hogan_body_len(ho), attr);
	if (*off == 0) {
		hogan_log(wrk,
		    "hogan: id %ju: body record of %zu bytes does "
		    "not hold a %ju byte body",
		    (uintmax_t)ho->id, *vlen, (uintmax_t)hogan_body_len(ho));
		rocksdb_pinnableslice_destroy(ps);
		return NULL;
	}
	return ps;
}

/* Fill in struct object for a stub, in the storage that will hold it. The
 * layout is SML_allocobj()'s: struct object, then the variable attributes.
 * SML_MkObject() is not used because it publishes priv before the object
 * is filled in, and other threads can see this objcore. */
static struct object *hogan_obj_build(struct storage *st, const struct hogan_obj *ho,
    const struct hogan_attr *a, const uint8_t *hdrs, size_t hdrs_len, struct storage *esi,
    const uint8_t *esidata)
{
	struct object	*o;
	struct hogan_st *hs;
	struct hogan_sc *sc;

	CAST_OBJ_NOTNULL(hs, st->priv, HOGAN_ST_MAGIC);
	sc = hs->sc;
	assert(st->space >= sizeof *o + hogan_vary_len(sc, ho) + hdrs_len);
	assert(PAOK(st->ptr));
	o = (void *)st->ptr;
	INIT_OBJ(o, OBJECT_MAGIC);
	VTAILQ_INIT(&o->list);
	o->objstore = st;
	st->len = sizeof *o;

	memcpy(o->fa_len, ho->fa_len, sizeof o->fa_len);
	memcpy(o->fa_vxid, ho->fa_vxid, sizeof o->fa_vxid);
	o->fa_flags[0] = ho->fa_flags;
	memcpy(o->fa_gzipbits, a->fa_gzipbits, sizeof o->fa_gzipbits);
	memcpy(o->fa_lastmodified, a->fa_lastmodified, sizeof o->fa_lastmodified);
	if (hogan_vary_len(sc, ho) > 0) {
		o->va_vary = st->ptr + st->len;
		memcpy(o->va_vary, hogan_vary_data(sc, ho), hogan_vary_len(sc, ho));
		o->va_vary_len = hogan_vary_len(sc, ho);
		st->len += hogan_vary_len(sc, ho);
	}
	if (hdrs_len > 0) {
		o->va_headers = st->ptr + st->len;
		memcpy(o->va_headers, hdrs, hdrs_len);
		o->va_headers_len = hdrs_len;
		st->len += hdrs_len;
	}
	if (esi != NULL) {
		memcpy(esi->ptr, esidata, a->esidata_len);
		esi->len = a->esidata_len;
		o->aa_esidata = esi;
	}
	return o;
}

/* The headers of the placeholder, in the layout HTTP_Encode() writes: the
 * header count plus one, the status, then :proto:, :status:, :reason: and
 * no headers. */
#define HOGAN_PH_STRINGS                                                                           \
	"HTTP/1.1\0"                                                                               \
	"503\0"                                                                                    \
	"Service Unavailable\0"
static const uint8_t hogan_ph_hdrs[] = {0,
    HTTP_HDR_FIRST + 1, /* HTTP_HDR_FIRST - 3, plus the three */
    503 >> 8, 503 & 0xff, 'H', 'T', 'T', 'P', '/', '1', '.', '1', 0, '5', '0', '3', 0, 'S', 'e',
    'r', 'v', 'i', 'c', 'e', ' ', 'U', 'n', 'a', 'v', 'a', 'i', 'l', 'a', 'b', 'l', 'e', 0, 0};
_Static_assert(sizeof hogan_ph_hdrs == 4 + sizeof HOGAN_PH_STRINGS, "placeholder header block");

/* Vinyl cannot handle a failed attribute read (HTTP_GetHdrPack() and the
 * gzip and ESI code assert), and a panic would come back after every
 * restart, because the loader restores the object. So a stub whose record
 * cannot be read becomes a 503 with no headers, no body (length 0, so
 * Vinyl sends Content-Length: 0 and no body), no flags, zero gzip bits and
 * last-modified time and no ESI data. Its Vary is kept, so lookups still
 * pick it for the same variant only. It is expired once published (see
 * hogan_stub_reload()). Call with the reload stripe held. */
static struct object *hogan_placeholder(
    struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho, int *over)
{
	struct hogan_attr a;
	struct storage	 *st;

	st = hogan_alloc_ram(sc,
	    sizeof(struct object) + hogan_vary_len(sc, ho) + sizeof hogan_ph_hdrs, HA_NOEVICT,
	    over);
	if (st == NULL)
		WRONG("hogan: no memory for a placeholder object");
	memset(&a, 0, sizeof a);
	memset(ho->fa_len, 0, sizeof ho->fa_len);
	ho->fa_flags = 0;
	(void)__atomic_fetch_and(&oc->oa_present, (uint16_t)~(1U << OA_ESIDATA), __ATOMIC_RELAXED);
	hogan_flag_set(ho, HO_F_BROKEN);
	return hogan_obj_build(st, ho, &a, hogan_ph_hdrs, sizeof hogan_ph_hdrs, NULL, NULL);
}

/* Rebuild struct object for a stub. With body, for a delivery (a reference,
 * no lock): the body is read in the same Get and may evict and force; only
 * a failed malloc leaves it on disk, for hogan_ensure_body() to try again.
 * Without body, for an attribute read that may hold oh->mtx:
 * nothing is evicted and nothing fails (HA_NOEVICT), and the object goes at
 * the head of res_list, to be dropped again first. */
static void hogan_stub_reload(
    struct worker *wrk, struct objcore *oc, struct hogan_obj *ho, int want_body)
{
	struct hogan_sc		*sc;
	struct hogan_res	*res;
	struct hogan_attr	 attr;
	struct storage		*ost = NULL, *esi = NULL, *bst = NULL;
	struct object		*o;
	rocksdb_pinnableslice_t *ps;
	pthread_mutex_t		*stripe;
	const char		*val = NULL;
	size_t			 vlen = 0, off = 0, ltot, blen = 0;
	int			 over = 0, nevict_over = 0, broken = 0;
	enum hogan_alloc_mode	 mode;

	sc = hogan_sc_of(oc);
	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if (!(hogan_flags(ho) & HO_F_STUB)) {
		PTOK(pthread_mutex_unlock(stripe));
		return;
	}
	AZ(hogan_priv(oc));
	AZ(hogan_res_of(oc));

	/* Before the read, so that a failed malloc costs no I/O. Without
	 * it the object stays unlisted until a body reload lists it. */
	res = calloc(1, sizeof *res);
	mode = want_body ? HA_FORCE : HA_NOEVICT;

	ps = hogan_read(wrk, sc, ho, &attr, &val, &vlen, &off);
	if (ps != NULL) {
		ltot = sizeof *o + hogan_vary_len(sc, ho) + attr.headers_len;
		ost = hogan_alloc_ram(sc, ltot, mode, &over);
		if (ost == NULL && mode != HA_NOEVICT)
			ost = hogan_alloc_ram(sc, ltot, HA_NOEVICT, &nevict_over);
		if (ost != NULL && attr.esidata_len > 0) {
			esi = hogan_alloc_ram(sc, attr.esidata_len, mode, &over);
			if (esi == NULL && mode != HA_NOEVICT)
				esi =
				    hogan_alloc_ram(sc, attr.esidata_len, HA_NOEVICT, &nevict_over);
		}
		if (ost == NULL || (attr.esidata_len > 0 && esi == NULL)) {
			hogan_log(wrk,
			    "hogan: id %ju: malloc failed for "
			    "attributes",
			    (uintmax_t)ho->id);
			if (ost != NULL)
				hogan_free(ost);
			ost = NULL;
			rocksdb_pinnableslice_destroy(ps);
			ps = NULL;
		}
	}
	if (ps == NULL) {
		o = hogan_placeholder(sc, oc, ho, &nevict_over);
		broken = 1;
		free(res);
		res = NULL;
	} else {
		blen = vlen - off;
		if (want_body && blen > 0) {
			bst = hogan_alloc_ram(sc, blen, HA_FORCE, &over);
			if (bst != NULL) {
				memcpy(bst->ptr, val + off, blen);
				bst->len = blen;
			}
		}
		o = hogan_obj_build(ost, ho, &attr, (const uint8_t *)val + sizeof attr,
		    attr.headers_len, esi, (const uint8_t *)val + sizeof attr + attr.headers_len);
		rocksdb_pinnableslice_destroy(ps);
	}
	if (mode == HA_NOEVICT)
		nevict_over |= over;

	/* save_seq stays 0: the save this came from is on disk. */
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	if (bst != NULL)
		VTAILQ_INSERT_HEAD(&o->list, bst, list);
	if (res != NULL) {
		res->oc = oc;
		hogan_res_set_object(o, res);
		if (bst != NULL)
			VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
		else
			VTAILQ_INSERT_HEAD(&sc->res_list, res, list);
		hogan_flag_set(ho, HO_F_LISTED);
	}
	__atomic_store_n(&oc->stobj->priv, o, __ATOMIC_RELEASE);
	if (bst != NULL)
		hogan_flag_clear(ho, HO_F_EVICTED);
	hogan_flag_clear(ho, HO_F_STUB);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	PTOK(pthread_mutex_unlock(stripe));

	HSTAT_SUB(sc, g_stub, 1);
	if (broken) {
		HSTAT_ADD(sc, c_reload_fail, 1);
		HSTAT_ADD(sc, c_placeholder, 1);
	} else {
		HSTAT_ADD(sc, c_attr_reload, 1);
	}
	if (bst != NULL) {
		HSTAT_ADD(sc, c_attr_reload_body, 1);
		HSTAT_ADD(sc, c_reload, 1);
		HSTAT_ADD(sc, c_reload_bytes, blen);
		HSTAT_SUB(sc, g_ondisk, 1);
		HSTAT_ADD(sc, g_resident, 1);
	}
	if (over || nevict_over)
		HSTAT_ADD(sc, c_overcommit, 1);
	if (nevict_over)
		hogan_reclaim_wake(sc);
	/* So that the next lookup misses instead of finding the
	 * placeholder. EXP_Reduce() needs no oh->mtx for an object that is
	 * not busy, so this is safe whatever the caller holds; HSH_Kill()
	 * would wait for oh->mtx, which an attribute read may already
	 * hold. */
	if (broken) {
		AZ(oc->flags & OC_F_BUSY);
		EXP_Reduce(oc, VTIM_real(), 0, 0, 0);
	}
}

/* Make sure the body is in RAM, for a delivery. On failure the object is
 * killed: a body that could not be read once usually cannot be read again,
 * and while the headers stay in RAM nothing else would notice, so every
 * later client would get the same short response. Killed, it is fetched
 * again by the next request. Every caller holds a reference and no
 * oh->mtx, which HSH_Kill() takes. */
static int hogan_ensure_body(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc		*sc;
	struct hogan_obj	*ho;
	struct hogan_res	*res, *nres = NULL;
	struct hogan_attr	 attr;
	struct object		*o;
	struct storage		*st = NULL;
	rocksdb_pinnableslice_t *ps;
	pthread_mutex_t		*stripe;
	const char		*val = NULL;
	size_t			 vlen = 0, off = 0, blen = 0;
	int			 r = -1, over = 0;

	if (oc->stobj->priv2 == 0)
		return 0;
	ho = hogan_ho(oc);
	if (hogan_flags(ho) & HO_F_STUB)
		hogan_stub_reload(wrk, oc, ho, 1);
	/* A placeholder has length 0 and nothing to read. */
	if ((hogan_flags(ho) & (HO_F_EVICTED | HO_F_BROKEN)) != HO_F_EVICTED)
		return 0;
	sc = hogan_sc_of(oc);

	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if (!(hogan_flags(ho) & HO_F_EVICTED)) {
		PTOK(pthread_mutex_unlock(stripe));
		return 0;
	}
	CAST_OBJ_NOTNULL(o, hogan_priv(oc), OBJECT_MAGIC);

	/* An attribute reload may have listed the object already. Eviction
	 * cannot free that hogan_res while we hold the stripe. */
	res = hogan_res_of(oc);
	if (res == NULL) {
		/* Before the read, so that a failed malloc costs no I/O. */
		nres = calloc(1, sizeof *nres);
		if (nres == NULL) {
			hogan_log(wrk, "hogan: malloc failed for reload");
			goto fail;
		}
		nres->oc = oc;
	}

	ps = hogan_read(wrk, sc, ho, &attr, &val, &vlen, &off);
	if (ps == NULL)
		goto fail;
	/* The attributes in front of the body are already in struct object;
	 * only the body is copied out. */
	blen = vlen - off;
	if (blen > 0) {
		st = hogan_alloc_ram(sc, blen, HA_FORCE, &over);
		if (st == NULL) {
			hogan_log(wrk, "hogan: malloc failed for body");
			rocksdb_pinnableslice_destroy(ps);
			goto fail;
		}
		memcpy(st->ptr, val + off, blen);
		st->len = blen;
	}
	rocksdb_pinnableslice_destroy(ps);

	/* save_seq stays 0: the save this body came from is on disk. */
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	if (st != NULL)
		VTAILQ_INSERT_HEAD(&o->list, st, list);
	if (nres != NULL) {
		AZ(hogan_res_of(oc));
		hogan_res_set(oc, nres);
		res = nres;
	} else if (hogan_flags(ho) & HO_F_LISTED) {
		VTAILQ_REMOVE(&sc->res_list, res, list);
	}
	VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
	hogan_flag_set(ho, HO_F_LISTED);
	hogan_flag_clear(ho, HO_F_EVICTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	HSTAT_ADD(sc, c_reload, 1);
	HSTAT_ADD(sc, c_reload_bytes, blen);
	HSTAT_SUB(sc, g_ondisk, 1);
	HSTAT_ADD(sc, g_resident, 1);
	if (over)
		HSTAT_ADD(sc, c_overcommit, 1);
	r = 0;
	goto out;

fail:
	free(nres);
	HSTAT_ADD(sc, c_reload_fail, 1);
	HSTAT_ADD(sc, c_body_read_fail, 1);
out:
	PTOK(pthread_mutex_unlock(stripe));
	if (r != 0 && !(oc->flags & OC_F_DYING))
		HSH_Kill(oc);
	return r;
}

/*--------------------------------------------------------------------
 * Object methods: SML's, with these overrides
 */

/* What hogan_allocobj() counted for the object this thread is creating,
 * until hogan_stub_new() gives it to the stub. The stub can only be made
 * once OA_VARY and OA_VXID are set, and Vinyl sets them and OA_HEADERS
 * right after a successful allocobj, in vbf_beresp2obj(), on the same
 * thread and with no way out in between. */
static __thread struct {
	const struct objcore *oc;
	uint64_t	      bytes;
	int		      unsaved;
} hogan_admit;

/* The RAM of the object this thread is fetching while saves are stopped,
 * so that hogan_getspace() need not walk a long body for every chunk.
 * Only the fetch thread adds chunks, and hogan_stub_new() starts it over
 * for each new object; one that does not match is summed again. */
static __thread struct {
	const struct objcore *oc;
	uint64_t	      ram;
} hogan_grow;

/* Admit an object created while saves are stopped, in RAM that hogan's
 * eviction cannot reach. Its estimate is reserved first, under q_mtx with
 * the check, so that concurrent fetches cannot all get in under the hard
 * limit. The reservation is in RAM bytes, records plus the object's own
 * storage, so that a body with a Content-Length stays within it as it
 * arrives and cannot fail for a few bytes of difference at the limit.
 * Over it, Vinyl stores the object in Transient storage with its TTL cut
 * to shortlived, as for any refusal.
 *
 * Nothing is nuked for it: strangelove at 0 makes SML's loop give up
 * instead. What Vinyl's LRU nukes first is mostly stubs, so the nuke would
 * delete a saved object to make room for one that will not be saved, and
 * free no RAM. LRU_NukeOne() decrements strangelove even when it refuses,
 * so it is restored rather than left at what SML made of it. */
static int hogan_allocobj_unsaved(struct worker *wrk, const struct stevedore *stv,
    struct hogan_sc *sc, struct objcore *oc, unsigned wsl, uint64_t bytes)
{
	int ok, sl;

	bytes += sizeof(struct object) + PRNDUP(wsl);
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (sc->u_bytes + sc->u_fetch + bytes > sc->unsaved_max) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		HSTAT_ADD(sc, c_unsaved_transient, 1);
		return 0;
	}
	sc->u_fetch += bytes;
	hogan_unsaved_gauges_locked(sc);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));

	sl = wrk->strangelove;
	wrk->strangelove = 0;
	ok = SML_allocobj(wrk, stv, oc, wsl);
	wrk->strangelove = sl;
	if (!ok) {
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		assert(sc->u_fetch >= bytes);
		sc->u_fetch -= bytes;
		hogan_unsaved_gauges_locked(sc);
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		HSTAT_ADD(sc, c_unsaved_transient, 1);
		return 0;
	}
	hogan_admit.oc = oc;
	hogan_admit.bytes = bytes;
	hogan_admit.unsaved = 1;
	return 1;
}

/* Where the caps make room for a new object: in the fetch, with the fetch's
 * worker (and its nuke_limit, which SML's own nukes for RAM have already
 * drawn on) and without the objhead lock, from vbf_beresp2obj(). Vinyl's
 * other callers, for a VCL-chosen response or request body storage, pass
 * private objects, which hogan neither counts nor saves.
 *
 * The object is counted before it nukes, so concurrent fetches see each
 * other's admissions, and each nukes only while the counts are over: a
 * burst of new objects at a full cache nukes about one each, not one for
 * every object ahead of it. */
static int v_matchproto_(storage_allocobj_f) hogan_allocobj(
    struct worker *wrk, const struct stevedore *stv, struct objcore *oc, unsigned wsl)
{
	struct hogan_sc *sc;
	struct busyobj	*bo;
	uint64_t	 bytes, n, live, floor;
	ssize_t		 cl = -1;
	int		 obj_over, disk_over;

	CHECK_OBJ_NOTNULL(wrk, WORKER_MAGIC);
	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	hogan_admit.oc = NULL;
	hogan_admit.unsaved = 0;
	if (oc->flags & (OC_F_PRIVATE | OC_F_HFM))
		return SML_allocobj(wrk, stv, oc, wsl);

	/* The filters that change the length (gzip, gunzip, ESI) remove
	 * Content-Length in VFP_Open(), which runs before this, so one that
	 * is left is the length that will be stored. wsl is Vinyl's estimate
	 * of the Vary and headers. */
	bo = THR_GetBusyobj();
	CHECK_OBJ_ORNULL(bo, BUSYOBJ_MAGIC);
	if (bo != NULL && bo->fetch_objcore == oc)
		cl = http_GetContentLength(bo->beresp);
	/* The average is 0 until a fetch has finished since the start, and
	 * an object created during a stop would then reserve nothing. The
	 * floor is the headers and one chunk; the body's growth is counted
	 * as it comes (hogan_getspace()). */
	if (cl >= 0) {
		bytes = hogan_rec_bytes((uint64_t)cl, 0, wsl);
	} else {
		bytes = __atomic_load_n(&sc->avg_bytes, __ATOMIC_RELAXED);
		floor = hogan_rec_bytes(cache_param->fetch_chunksize, 0, wsl);
		if (bytes < floor)
			bytes = floor;
	}

	/* Refused before it takes any RAM, so the fetch's vbf_allocobj()
	 * stores it in Transient storage with its TTL cut to shortlived and
	 * no grace or keep. Kept in RAM, it could hold most of it. */
	if (sc->cap_disk > 0 && cl >= 0 && bytes > sc->too_big) {
		HSTAT_ADD(sc, c_too_big, 1);
		return 0;
	}
	/* After the stop's warning nothing new is saved (hogan_bocdone()),
	 * so a new object is admitted like one created while saves are
	 * stopped: into reserved, bounded RAM for which nothing is nuked, or
	 * into Transient storage. Admitted the usual way it would stay where
	 * eviction cannot reach it, the RAM size would fill with such
	 * objects within seconds of a stop under misses, and every later
	 * allocation would make Vinyl nuke saved objects, whose deletes the
	 * clean stop then writes. Ahead of the disk= check, whose last
	 * resort nukes.
	 *
	 * Without a Content-Length it goes to Transient at once: admitted on
	 * an estimate, its body could outgrow the limit and fail the fetch
	 * (hogan_getspace()), and while saves are stopped for disk= that is
	 * the price of a full disk, but a stop is routine. */
	if (hogan_closing(sc)) {
		HSTAT_ADD(sc, c_stop_unsaved, 1);
		if (cl < 0) {
			HSTAT_ADD(sc, c_unsaved_transient, 1);
			return 0;
		}
		return hogan_allocobj_unsaved(wrk, stv, sc, oc, wsl, bytes);
	}
	if (hogan_disk_full(sc, bytes)) {
		HSTAT_ADD(sc, c_disk_full, 1);
		__atomic_store_n(&sc->refused, 1, __ATOMIC_RELAXED);
		/* The last resort. While saves are stopped no object is
		 * saved, so none is nuked and nothing makes garbage; if
		 * the directory is over the line with little garbage in it,
		 * compaction frees nothing and saves would stay stopped for
		 * good. One old object nuked for each one refused turns the
		 * cache over, slowly and only while new objects come, and
		 * the next compaction collects what they leave. Vinyl's LRU
		 * order is close to creation order, so their bodies are
		 * mostly in the oldest blob files, the ones blob garbage
		 * collection reaches. */
		/* nuke_limit=0 says no nukes at all: Vinyl would refuse
		 * each one and log it. Progress is counted in the bytes of
		 * an average object, live bytes over objects, which a
		 * restart knows too; an unsaved object nuked counts though
		 * it leaves no garbage. */
		n = __atomic_load_n(&sc->stats->g_objects, __ATOMIC_RELAXED);
		live = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		if (__atomic_load_n(&sc->stuck, __ATOMIC_RELAXED) && cache_param->nuke_limit > 0 &&
		    n > 0 && LRU_NukeOne(wrk, stv->lru)) {
			HSTAT_ADD(sc, c_cap_nuke_stuck, 1);
			__atomic_add_fetch(&sc->stuck_bytes, live / n, __ATOMIC_RELAXED);
		}
		return hogan_allocobj_unsaved(wrk, stv, sc, oc, wsl, bytes);
	}
	if (!SML_allocobj(wrk, stv, oc, wsl))
		return 0;

	HSTAT_ADD(sc, g_objects, 1);
	HSTAT_ADD(sc, g_live_bytes, bytes);
	hogan_admit.oc = oc;
	hogan_admit.bytes = bytes;
	if (sc->cap_objects == 0 && sc->cap_disk == 0)
		return 1;

	for (;;) {
		n = __atomic_load_n(&sc->stats->g_objects, __ATOMIC_RELAXED);
		live = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		obj_over = sc->cap_objects > 0 && n > sc->cap_objects;
		disk_over = sc->cap_disk > 0 && live > sc->live_target;
		if (!obj_over && !disk_over)
			break;
		/* Every candidate in use, or nuke_limit reached. Failing the
		 * fetch would turn a cache full of busy objects into errors;
		 * later new objects nuke the overshoot instead. */
		if (!LRU_NukeOne(wrk, stv->lru)) {
			HSTAT_ADD(sc, c_cap_over, 1);
			break;
		}
		if (obj_over)
			HSTAT_ADD(sc, c_cap_nuke_objects, 1);
		else
			HSTAT_ADD(sc, c_cap_nuke_disk, 1);
	}
	return 1;
}

/* Make the stub once the fetch has set OA_HEADERS. Without it (private,
 * hit-for-miss, a Vary too long for vary_len, no memory) priv2 stays 0:
 * SML serves the object and it is never saved or counted. */
static void hogan_stub_new(struct objcore *oc)
{
	struct hogan_sc		 *sc;
	struct hogan_obj	 *ho;
	struct hogan_res	 *res;
	struct hogan_fetch_state *fs;
	struct object		 *o;
	uint64_t		  bytes = 0;
	uint16_t		  vary_id = 0;
	int			  admitted, unsaved = 0;

	if (oc->flags & (OC_F_PRIVATE | OC_F_HFM))
		return;
	/* The stub's VXID is a copy, so it must already be set. Vinyl sets
	 * OA_VARY and OA_VXID before OA_HEADERS in vbf_beresp2obj(). */
	AN(oc->oa_present & (1 << OA_VXID));
	sc = hogan_sc_of(oc);
	admitted = hogan_admit.oc == oc;
	if (admitted) {
		bytes = hogan_admit.bytes;
		unsaved = hogan_admit.unsaved;
		hogan_admit.oc = NULL;
	}
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	ho = NULL;
	res = NULL;
	if (o->va_vary_len <= UINT16_MAX) {
		vary_id = hogan_vary_intern(sc->vary, o->va_vary, (uint16_t)o->va_vary_len);
		ho = calloc(1, sizeof *ho + (vary_id == 0 ? o->va_vary_len : 0));
		res = calloc(1, sizeof *res);
	}
	if (ho == NULL || res == NULL) {
		free(ho);
		free(res);
		if (unsaved) {
			/* Without a hogan_obj the object cannot be told
			 * apart from one to save, so its body may make SML
			 * nuke after all. */
			PTOK(pthread_mutex_lock(&sc->q_mtx));
			assert(sc->u_fetch >= bytes);
			sc->u_fetch -= bytes;
			hogan_unsaved_gauges_locked(sc);
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
			HSTAT_ADD(sc, c_unsaved_dropped, 1);
		} else if (admitted) {
			HSTAT_SUB(sc, g_objects, 1);
			HSTAT_SUB(sc, g_live_bytes, bytes);
		}
		return;
	}
	if (unsaved) {
		hogan_flag_set(ho, HO_F_UNCOUNTED | HO_F_REFUSED);
		AN(o->objstore);
		hogan_grow.oc = oc;
		hogan_grow.ram = o->objstore->space;
	} else if (!admitted)
		HSTAT_ADD(sc, g_objects, 1);
	ho->charged = bytes;
	ho->magic = HOGAN_OBJ_MAGIC;
	/* A tagged fetch reserved this id before reading the origin. Transfer it
	 * exactly once so a purge that completed during the fetch still wins. */
	fs = NULL;
	if (sc->tags_header != NULL) {
		struct busyobj *bo = THR_GetBusyobj();
		hogan_order_lock(sc);
		if (bo != NULL)
			fs = hogan_tag_fetch_locked(sc, bo);
		if (fs != NULL && fs->sc == sc && fs->bo->fetch_objcore == oc)
			ho->id = fs->reservation;
		else if (sc->next_id != UINT64_MAX) {
			hogan_id_promise_locked(sc, 1);
			ho->id = sc->next_id++;
		}
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	} else {
		hogan_order_lock(sc);
		if (sc->next_id != UINT64_MAX) {
			hogan_id_promise_locked(sc, 1);
			ho->id = sc->next_id++;
		}
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	}
	if (ho->id == 0) {
		free(ho);
		free(res);
		if (unsaved) {
			PTOK(pthread_mutex_lock(&sc->q_mtx));
			assert(sc->u_fetch >= bytes);
			sc->u_fetch -= bytes;
			hogan_unsaved_gauges_locked(sc);
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
			hogan_grow.oc = NULL;
			HSTAT_ADD(sc, c_unsaved_dropped, 1);
		} else if (admitted) {
			HSTAT_SUB(sc, g_objects, 1);
			HSTAT_SUB(sc, g_live_bytes, bytes);
		} else {
			HSTAT_SUB(sc, g_objects, 1);
		}
		return;
	}
	memcpy(ho->fa_vxid, o->fa_vxid, sizeof ho->fa_vxid);
	if (vary_id != 0) {
		ho->vary_len = vary_id;
		hogan_flag_set(ho, HO_F_SHARED_VARY);
	} else if (o->va_vary_len > 0) {
		AN(o->va_vary);
		memcpy(ho->vary, o->va_vary, o->va_vary_len);
		ho->vary_len = (uint16_t)o->va_vary_len;
	}
	res->oc = oc;
	hogan_res_set(oc, res);
	oc->stobj->priv2 = (uintptr_t)ho;
}

/* Body storage for an object created while saves are stopped. Its
 * reservation grows with the body, so a body without a Content-Length,
 * admitted on an estimate, is still held to the hard limit: one that would
 * pass it fails its fetch (c_unsaved_fail). Letting it grow until RAM ran
 * out would leave the fetches of objects to be saved without room, and
 * those make Vinyl nuke saved objects. As in hogan_allocobj_unsaved(), SML
 * may not nuke for it either; hogan_alloc() can still evict saved bodies,
 * which are on disk.
 *
 * The reservation is made for the most SML may allocate before calling it,
 * under q_mtx with the check, and brought down to what it did allocate
 * afterwards: SML halves the size when RAM is short. q_mtx is not held
 * across the allocation, which may evict. Every other object goes straight
 * to SML. */
static int v_matchproto_(objgetspace_f)
    hogan_getspace(struct worker *wrk, struct objcore *oc, ssize_t *sz, uint8_t **ptr)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	struct object	 *o;
	struct storage	 *st, *st2;
	uint64_t	  want, need, add, before;
	int		  r, sl;

	if (oc->stobj->priv2 == 0)
		return SML_methods.objgetspace(wrk, oc, sz, ptr);
	ho = hogan_ho(oc);
	sc = hogan_sc_of(oc);
	if (!(hogan_flags(ho) & HO_F_REFUSED)) {
		if (!hogan_closing(sc))
			return SML_methods.objgetspace(wrk, oc, sz, ptr);
		/* Created before the stop's warning and still fetched after
		 * it: it will not be saved either, so its body may evict
		 * saved bodies but nukes nothing. It holds no reservation,
		 * and there are no more of these than fetches were running
		 * when the warning came. */
		sl = wrk->strangelove;
		wrk->strangelove = 0;
		r = SML_methods.objgetspace(wrk, oc, sz, ptr);
		wrk->strangelove = sl;
		if (!r)
			HSTAT_ADD(sc, c_stop_fetch_fail, 1);
		return r;
	}
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	st = VTAILQ_FIRST(&o->list);
	if (st != NULL && st->len < st->space)
		return SML_methods.objgetspace(wrk, oc, sz, ptr);

	want = *sz > 0 ? (uint64_t)*sz : (uint64_t)cache_param->fetch_chunksize;
	if (want > cache_param->fetch_maxchunksize)
		want = cache_param->fetch_maxchunksize;
	if (hogan_grow.oc != oc) {
		hogan_grow.oc = oc;
		hogan_grow.ram = o->objstore->space;
		VTAILQ_FOREACH (st2, &o->list, list)
			hogan_grow.ram += st2->space;
		if (o->aa_esidata != NULL)
			hogan_grow.ram += o->aa_esidata->space;
	}
	need = hogan_grow.ram + want;

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	before = ho->charged;
	add = need > before ? need - before : 0;
	if (add > 0 && sc->u_bytes + sc->u_fetch + add > sc->unsaved_max) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		HSTAT_ADD(sc, c_unsaved_fail, 1);
		return 0;
	}
	sc->u_fetch += add;
	ho->charged += add;
	hogan_unsaved_gauges_locked(sc);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));

	sl = wrk->strangelove;
	wrk->strangelove = 0;
	r = SML_methods.objgetspace(wrk, oc, sz, ptr);
	wrk->strangelove = sl;
	st2 = VTAILQ_FIRST(&o->list);
	if (r && st2 != st)
		hogan_grow.ram += st2->space;

	need = hogan_grow.ram > before ? hogan_grow.ram : before;
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	assert(ho->charged >= need);
	sc->u_fetch -= ho->charged - need;
	ho->charged = need;
	hogan_unsaved_gauges_locked(sc);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (!r)
		HSTAT_ADD(sc, c_unsaved_fail, 1);
	return r;
}

/* ESI data for an object created while saves are stopped. It is the one
 * attribute SML allocates storage for, with nukes allowed.
 *
 * It is tried first with no nukes, for the reason given at
 * hogan_allocobj_unsaved(), and then once with them: a 304 copies the
 * stale object's ESI data and asserts that the copy succeeds, so failing
 * it would panic the child, where stock Vinyl nukes for it. ESI data is
 * small and few objects have it, so this does not let bodies not saved
 * push out saved objects.
 *
 * It is charged once allocated, without the hard limit check, like an
 * object found unsaved at the end of its fetch: refusing it would fail the
 * fetch or the 304 for a few bytes. The charge goes into ho->charged, so
 * whatever gives back the reservation gives it back too, and into
 * hogan_grow, so that a later chunk is not reserved against it. */
static void *hogan_setattr_esi_unsaved(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, ssize_t len, const void *ptr)
{
	struct hogan_obj *ho;
	struct object	 *o;
	void		 *r;
	uint64_t	  add;
	int		  sl, had;

	ho = hogan_ho(oc);
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	had = o->aa_esidata != NULL;
	sl = wrk->strangelove;
	wrk->strangelove = 0;
#ifdef HOGAN_DEBUG
	if (sc->test_esi_nuke && !had)
		r = NULL;
	else
#endif
		r = SML_methods.objsetattr(wrk, oc, OA_ESIDATA, len, ptr);
	wrk->strangelove = sl;
	if (r == NULL)
		r = SML_methods.objsetattr(wrk, oc, OA_ESIDATA, len, ptr);
	if (r == NULL || had)
		return r;
	CHECK_OBJ_NOTNULL(o->aa_esidata, STORAGE_MAGIC);
	add = o->aa_esidata->space;
	if (hogan_grow.oc == oc)
		hogan_grow.ram += add;
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	sc->u_fetch += add;
	ho->charged += add;
	hogan_unsaved_gauges_locked(sc);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	return r;
}

/* Only called during the fetch: ObjSetAttr() asserts a boc. */
static void *v_matchproto_(objsetattr_f) hogan_setattr(
    struct worker *wrk, struct objcore *oc, enum obj_attr attr, ssize_t len, const void *ptr)
{
	void *r;
	int   sl;

	if (attr == OA_ESIDATA && oc->stobj->priv2 != 0 &&
	    (hogan_flags(hogan_ho(oc)) & HO_F_REFUSED))
		r = hogan_setattr_esi_unsaved(wrk, hogan_sc_of(oc), oc, len, ptr);
	else if (attr == OA_ESIDATA && oc->stobj->priv2 != 0 && hogan_closing(hogan_sc_of(oc))) {
		/* Created before the stop's warning: tried without nukes
		 * first and then with them, for the reasons given at
		 * hogan_setattr_esi_unsaved(). It holds no reservation to
		 * charge. */
		sl = wrk->strangelove;
		wrk->strangelove = 0;
		r = SML_methods.objsetattr(wrk, oc, attr, len, ptr);
		wrk->strangelove = sl;
		if (r == NULL)
			r = SML_methods.objsetattr(wrk, oc, attr, len, ptr);
	} else
		r = SML_methods.objsetattr(wrk, oc, attr, len, ptr);
	if (oc->stobj->priv2 != 0) {
		/* The stub's copies would go stale. */
		assert(attr != OA_VXID && attr != OA_VARY);
		return r;
	}
	if (attr == OA_HEADERS && r != NULL)
		hogan_stub_new(oc);
	return r;
}

#ifdef HOGAN_DEBUG
/* Test builds: what the stub serves must be what SML would have, when
 * there is a struct object to compare with. The expiry thread reads the
 * VXID holding no lock and only its own reference, which eviction may
 * drop struct object under, so the VXID is never compared. Every other caller holds a reference or oh->mtx, so struct
 * object cannot go away during the compare. */
static void hogan_check_attr(
    struct worker *wrk, struct objcore *oc, enum obj_attr attr, const void *p, ssize_t l)
{
	const void *q;
	ssize_t	    ql = -1;

	if (attr == OA_VXID)
		return;
	if (hogan_priv(oc) == NULL)
		return;
	q = SML_methods.objgetattr(wrk, oc, attr, &ql);
	if (p == NULL) {
		AZ(q);
		return;
	}
	AN(q);
	assert(ql == l);
	AZ(memcmp(p, q, (size_t)l));
}
#endif

static const void *v_matchproto_(objgetattr_f)
    hogan_getattr(struct worker *wrk, struct objcore *oc, enum obj_attr attr, ssize_t *len)
{
	struct hogan_obj *ho;
	const void	 *p;
	ssize_t		  dummy, l;

	if (oc->stobj->priv2 == 0)
		return SML_methods.objgetattr(wrk, oc, attr, len);
	ho = hogan_ho(oc);
	if (len == NULL)
		len = &dummy;
	switch (attr) {
	case OA_VXID:
		p = ho->fa_vxid;
		l = sizeof ho->fa_vxid;
		break;
	case OA_VARY:
		/* As SML: no Vary is NULL, and *len is left alone. */
		p = hogan_vary_len(hogan_sc_of(oc), ho) > 0 ? hogan_vary_data(hogan_sc_of(oc), ho)
							    : NULL;
		l = hogan_vary_len(hogan_sc_of(oc), ho);
		break;
	case OA_LEN:
	case OA_FLAGS:
		if (!(hogan_flags(ho) & HO_F_FA_FINAL))
			return SML_methods.objgetattr(wrk, oc, attr, len);
		if (attr == OA_LEN) {
			p = ho->fa_len;
			l = sizeof ho->fa_len;
		} else {
			p = &ho->fa_flags;
			l = sizeof ho->fa_flags;
		}
		break;
	default:
		/* Headers, ESI data, gzip bits and last-modified are not in
		 * the stub. The caller may hold oh->mtx (a ban check at
		 * lookup), so this reload never evicts and never fails. */
		if (hogan_flags(ho) & HO_F_STUB)
			hogan_stub_reload(wrk, oc, ho, 0);
		return SML_methods.objgetattr(wrk, oc, attr, len);
	}
#ifdef HOGAN_DEBUG
	hogan_check_attr(wrk, oc, attr, p, l);
#endif
	if (p != NULL)
		*len = l;
	return p;
}

/* No asserting casts: this runs inside a panic. */
static void v_matchproto_(storage_panic_f) hogan_panic(struct vsb *vsb, const struct objcore *oc)
{
	const struct hogan_obj *ho;
	unsigned		flags;

	ho = (const void *)oc->stobj->priv2;
	if (ho == NULL)
		VSB_cat(vsb, "Hogan = (nil),\n");
	else if (ho->magic != HOGAN_OBJ_MAGIC)
		VSB_printf(vsb, "Hogan = %p {magic=0x%04x, bad},\n", ho, ho->magic);
	else {
		flags = __atomic_load_n(&ho->flags, __ATOMIC_RELAXED);
		VSB_printf(vsb,
		    "Hogan = %p {id=%ju, flags=0x%x, qstate=%u, "
		    "vxid=%ju, len=%ju, vary_ref=%u, state=%s},\n",
		    ho, (uintmax_t)ho->id, flags, ho->qstate, (uintmax_t)vbe64dec(ho->fa_vxid),
		    (uintmax_t)vbe64dec(ho->fa_len), ho->vary_len,
		    (flags & HO_F_BROKEN)	 ? "placeholder"
			: (flags & HO_F_STUB)	 ? "stub"
			: (flags & HO_F_EVICTED) ? "body on disk"
						 : "in RAM");
	}
	SML_panic(vsb, oc);
}

/* SML reaches struct object only through here. Every hogan method that
 * can meet a stub reloads it or handles it first, so a stub here is a
 * missed path: stop with a clear message rather than let the caller's
 * CHECK_OBJ_NOTNULL fail. */
static struct object *v_matchproto_(sml_getobj_f)
    hogan_getobj(struct worker *wrk, struct objcore *oc)
{
	struct object *o;

	(void)wrk;
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	o = hogan_priv(oc);
	if (o == NULL) {
		if (oc->stobj->priv2 != 0)
			WRONG("hogan: SML reached an evicted object");
		return NULL;
	}
	CHECK_OBJ(o, OBJECT_MAGIC);
	return o;
}

/* What an object not saved holds in RAM: everything SML allocated for it,
 * as hogan_evict() frees it. After SML's bocdone, so the trim is done. */
static uint64_t hogan_obj_ram(const struct object *o)
{
	const struct storage *st;
	uint64_t	      ram;

	CHECK_OBJ_NOTNULL(o, OBJECT_MAGIC);
	CHECK_OBJ_NOTNULL(o->objstore, STORAGE_MAGIC);
	ram = o->objstore->space;
	VTAILQ_FOREACH (st, &o->list, list)
		ram += st->space;
	if (o->aa_esidata != NULL)
		ram += o->aa_esidata->space;
	return ram;
}

/*--------------------------------------------------------------------
 * A TTL cut can be lost to the expiry thread. exp_inbox() reads the
 * timers and stores timer_when outside any lock, and EXP_Rearm() writes
 * the timers and then mails a move only if timer_when is already stored
 * and later than the new time. If the expiry thread reads the old TTL
 * before the cut is written, and EXP_Rearm() reads timer_when before the
 * expiry thread stores it, the object keeps its old time. Neither side
 * orders its write before its read, so each needs a full fence before it
 * checks: then at least one of hogan_unsaved_cut() and the OEV_TTLCHG
 * that follows the store sees the other's write, and mails the move. Both
 * seeing it only mails twice. EXP_Rearm() with NAN timers changes nothing
 * and mails a move when the stored time is too late.
 */
static void hogan_recut(struct hogan_sc *sc, struct objcore *oc)
{
	vtim_real stored;

	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	__atomic_load(&oc->timer_when, &stored, __ATOMIC_RELAXED);
	if (stored == 0 || !(EXP_WHEN(oc) < stored))
		return;
	EXP_Rearm(oc, VTIM_real(), NAN, NAN, NAN);
	HSTAT_ADD(sc, c_unsaved_recut, 1);
}

/* A finished object hogan does not save, within the keep budget. It is in
 * hogan's RAM, where hogan's eviction cannot drop it, so its life is cut to
 * shortlived from now, with no grace or keep. Measured from now rather than
 * from t_origin, as Vinyl does for Transient: the budget bounds the RAM,
 * and a response that arrived with an Age would otherwise miss on its next
 * request. Returns 0 if the object has expired already.
 *
 * Done from hogan_bocdone(), whose caller, HSH_DerefBoc(), holds a
 * reference and has dropped oh->mtx, which EXP_Rearm() may take. The
 * writer, which finds out that a batch cannot be written, holds neither a
 * reference to the objcore nor a safe way to get one, so objects in a
 * failing batch stay until it is written; they are at most queue= bytes.
 *
 * The cut usually comes just after the fetch's EXP_Insert(), and can race
 * the expiry thread's first time for the object; hogan_recut() is the
 * other half of the remedy. If the time was already stored before the
 * cut, EXP_Rearm() compared against it and mailed a move itself. */
static int hogan_unsaved_cut(struct objcore *oc)
{
	vtim_real now, stored;
	vtim_dur  ttl;

	now = VTIM_real();
	ttl = oc->t_origin + oc->ttl - now;
	if (ttl <= 0)
		return 0;
	if (ttl > cache_param->shortlived)
		ttl = cache_param->shortlived;
	__atomic_load(&oc->timer_when, &stored, __ATOMIC_RELAXED);
	EXP_Rearm(oc, now, ttl, 0, 0);
	if (stored == 0)
		hogan_recut(hogan_sc_of(oc), oc);
	return 1;
}

/* Queue the save; the writer does the I/O. No objcore reference is taken:
 * objfree and slim take the object back out of the queue before its memory
 * goes. Vinyl calls this without oh->mtx (HSH_DerefBoc() unlocks first), so
 * waiting for room here blocks no other lookup.
 *
 * An object created while saves were stopped keeps its reservation until
 * its save is queued, it becomes a finished object not saved, or it is
 * given up, each under q_mtx: released any earlier, a long wait for the
 * queue would let other fetches take its room. It counts in g_objects only
 * once queued, after every way out, so nothing has to take it out again.
 *
 * Expiring an object not saved uses HSH_Kill() rather than a TTL of 0:
 * EXP_Rearm() keeps it findable until the expiry thread gets to it, while
 * a kill marks it dying at once, so no lookup finds it. Nothing here may
 * nuke: on a client's thread, strangelove is the Vary counter. */
static void v_matchproto_(objbocdone_f)
    hogan_bocdone(struct worker *wrk, struct objcore *oc, struct boc *boc)
{
	struct hogan_obj *ho;
	struct hogan_sc	 *sc;
	struct hogan_rec *r;
	struct object	 *o = NULL;
	struct storage	 *st;
	uint64_t	  len = 0, bytes, avg;
	int		  waited = 0, unsaved = 0, refused, keep = 0, wake;

	SML_methods.objbocdone(wrk, oc, boc);

	if (oc->stobj->priv2 == 0) {
		/* No stub, so never saved, and nowhere to keep a charge:
		 * a Vary too long, or no memory. */
		if (boc->state == BOS_FINISHED && oc->objhead != NULL &&
		    !(oc->flags & (OC_F_PRIVATE | OC_F_FAILED | OC_F_HFM | OC_F_HFP | OC_F_DYING)))
			HSH_Kill(oc);
		return;
	}
	ho = hogan_ho(oc);
	/* A stub restored by the loader: already saved, and there is no
	 * struct object to read. */
	if (hogan_flags(ho) & HO_F_STUB)
		return;
	/* Every attribute is final now: ObjSetAttr() needs the boc, which
	 * is going. Their readers hold a reference or oh->mtx; until the
	 * flag is set they read struct object instead. Restored objects
	 * already have it. */
	if (!(hogan_flags(ho) & HO_F_FA_FINAL)) {
		CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
		memcpy(ho->fa_len, o->fa_len, sizeof ho->fa_len);
		ho->fa_flags = o->fa_flags[0];
		hogan_flag_set(ho, HO_F_FA_FINAL);
	}
	sc = hogan_sc_of(oc);
	/* Only this thread clears it, here or below. */
	refused = (hogan_flags(ho) & HO_F_REFUSED) != 0;
	if (boc->state != BOS_FINISHED)
		goto nosave;
	if (oc->flags & (OC_F_PRIVATE | OC_F_FAILED | OC_F_HFM | OC_F_HFP | OC_F_DYING))
		goto nosave;
	if (oc->objhead == NULL)
		goto nosave;
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	/* After the stop's warning: not saved, and so charged, cut to
	 * shortlived or expired like any object not saved. Left as it is, it
	 * would stay in RAM for its whole TTL where eviction cannot reach
	 * it. */
	if (hogan_closing(sc)) {
		unsaved = 1;
		goto nosave;
	}
	VTAILQ_FOREACH (st, &o->list, list)
		len += st->len;
	bytes = hogan_rec_bytes(len, hogan_vary_len(sc, ho),
	    (uint64_t)o->va_headers_len + (o->aa_esidata != NULL ? o->aa_esidata->len : 0));
	if (hogan_flags(ho) & HO_F_TAGGED) {
		struct hogan_tag_pending *pending;
		PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
		pending = hogan_tag_pending_find_locked(sc, ho->id);
		if (pending != NULL)
			bytes += HG_DIGEST_LEN * pending->set->n;
		PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	}
	/* Without a Content-Length, this is the first time the size is
	 * known. Left out of the average: one such body would raise the
	 * expected size of the next hundred objects by megabytes.
	 *
	 * The late counters are for objects created while saves ran; the
	 * outcome of one created during a stop is in the c_unsaved_*
	 * counters, so each object is counted once. */
	if (sc->cap_disk > 0 && bytes > sc->too_big) {
		if (!refused)
			HSTAT_ADD(sc, c_late_too_big, 1);
		unsaved = 1;
		goto nosave;
	}
	avg = __atomic_load_n(&sc->avg_bytes, __ATOMIC_RELAXED);
	__atomic_store_n(
	    &sc->avg_bytes, avg == 0 ? bytes : avg - avg / 16 + bytes / 16, __ATOMIC_RELAXED);
	if (hogan_disk_full(sc, bytes)) {
		if (!refused)
			HSTAT_ADD(sc, c_late_disk_full, 1);
		__atomic_store_n(&sc->refused, 1, __ATOMIC_RELAXED);
		unsaved = 1;
		goto nosave;
	}

	/* Allocated here rather than under q_mtx. Without it the object is
	 * not saved, as if the queue had stopped. */
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL) {
		if (!refused)
			HSTAT_ADD(sc, c_persist_fail, 1);
		unsaved = 1;
		goto nosave;
	}
	r->kind = HR_SAVE;
	r->id = ho->id;
	r->oc = oc;

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	/* Restored objects arrive here from the loader as HQ_SAVED. */
	if (ho->qstate != HQ_NONE || !sc->q_running || (hogan_flags(ho) & HO_F_TAG_INVALID)) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		FREE_OBJ(r);
		goto nosave;
	}
	/* The writer stores the body and the reload checks it against
	 * OA_LEN, so the two must agree. */
	assert(len == hogan_body_len(ho));
	/* Wait rather than drop the save: a dropped save would quietly turn
	 * into an object that does not survive a restart. One save larger
	 * than the cap goes in alone. The record bytes are counted, not the
	 * body alone: with disk= the reserve's two queue= are meant to cover
	 * every save in flight, and saves of headers only would otherwise
	 * never wait. */
	while (
	    sc->q_bytes > 0 && sc->q_bytes + bytes > sc->q_cap && sc->q_running && !sc->q_failing) {
		if (!waited++)
			sc->stats->c_queue_wait++;
		sc->q_waiters++;
		if (sc->w_linger)
			PTOK(pthread_cond_signal(&sc->q_work));
		PTOK(pthread_cond_wait(&sc->q_done, &sc->q_mtx));
		sc->q_waiters--;
	}
	if (!sc->q_running || ho->qstate != HQ_NONE || (hogan_flags(ho) & HO_F_TAG_INVALID)) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		FREE_OBJ(r);
		goto nosave;
	}
	/* Again after the wait: behind a slow writer many saves can wait
	 * here, and saves may have stopped meanwhile. */
	if (waited && hogan_disk_full(sc, bytes)) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		FREE_OBJ(r);
		if (!refused)
			HSTAT_ADD(sc, c_late_disk_full, 1);
		__atomic_store_n(&sc->refused, 1, __ATOMIC_RELAXED);
		unsaved = 1;
		goto nosave;
	}
	/* The writer cannot write. Waiting would hold this thread, and every
	 * fetch that finishes after it, for as long as RocksDB refuses. The
	 * object is not saved instead. */
	if (sc->q_failing && sc->q_bytes > 0 && sc->q_bytes + bytes > sc->q_cap) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		FREE_OBJ(r);
		if (!refused)
			HSTAT_ADD(sc, c_persist_fail, 1);
		unsaved = 1;
		goto nosave;
	}
	/* Saves resumed before the fetch ended. Nothing is nuked for it: a
	 * cap it takes over is won back by later new objects (c_cap_over). */
	if (refused) {
		AN(hogan_unrefuse_locked(sc, ho));
		hogan_flag_clear(ho, HO_F_UNCOUNTED);
		HSTAT_ADD(sc, g_objects, 1);
		HSTAT_ADD(sc, c_unsaved_resumed, 1);
	}
	AN(hogan_res_of(oc));
	AZ(hogan_res_of(oc)->save);
	hogan_res_of(oc)->save = r;
	ho->qstate = HQ_QUEUED;
	r->qbytes = bytes;
	sc->q_bytes += bytes;
	sc->stats->g_queue_bytes = sc->q_bytes;
	/* Counted at the queue, not at the write: the bytes are known now,
	 * and queue= bounds how far ahead of the disk this runs. */
	hogan_charge_locked(sc, ho, bytes);
	wake = hogan_enqueue_locked(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	hogan_wake(sc, wake);
	return;

nosave:
	/* What allocobj expected to save is not coming. A restored object
	 * that a lookup reloaded before this ran is already saved, and is
	 * left as it is. The keep decision is taken under q_mtx with the
	 * charge, so it reflects this object's bytes and no later ones. */
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	if (unsaved && ho->qstate == HQ_NONE) {
		(void)hogan_unrefuse_locked(sc, ho);
		hogan_uncount_locked(sc, ho, 0);
		ho->charged = hogan_obj_ram(o);
		hogan_flag_set(ho, HO_F_UNSAVED);
		sc->u_bytes += ho->charged;
		hogan_unsaved_gauges_locked(sc);
		keep = sc->u_bytes <= sc->unsaved_keep;
	} else {
		unsaved = 0;
		if (hogan_unrefuse_locked(sc, ho))
			HSTAT_ADD(sc, c_unsaved_dropped, 1);
		if (ho->qstate == HQ_NONE)
			hogan_charge_locked(sc, ho, 0);
	}
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (!unsaved)
		return;
	if (!refused)
		HSTAT_ADD(sc, c_unsaved_at_end, 1);
	if (keep && hogan_unsaved_cut(oc)) {
		HSTAT_ADD(sc, c_unsaved_kept, 1);
	} else {
		/* Before the kill, so that whoever sees the object dying for
		 * this sees the mark too (hogan_tag_stale()). Not when
		 * something else has killed it already. */
		if (!(oc->flags & OC_F_DYING))
			__atomic_store_n(&ho->saved_hash, HOGAN_UNSAVED_EXPIRED, __ATOMIC_RELEASE);
		HSH_Kill(oc);
		HSTAT_ADD(sc, c_unsaved_expired, 1);
	}
}

/* Deletes the records of a freed object whose save reached a batch. No
 * closing check: the child does not free its objects when it stops, and
 * the expiry thread runs on after STV_warn(), so every free that reaches
 * us is a real one. Skipping the delete would let a purged object come
 * back after a restart. A cancelled save never reached a batch, so it
 * needs no delete. A delete made here after the writer has stopped leaves
 * the object in rec_objects and rec_bytes: figures too high only cost the
 * next start a capacity scan. */
static void hogan_free_delete(struct hogan_sc *sc, const struct hogan_obj *ho, int saved)
{
	struct hogan_rec *r;

	if (!saved)
		return;
#ifdef HOGAN_DEBUG
	if (sc->test_late_free != NULL && access(sc->test_late_free, F_OK) == 0) {
		unsigned n;

		n = __atomic_fetch_add(&sc->test_late_n, 1, __ATOMIC_ACQ_REL);
		if (n < 16) {
			sc->test_late_ids[n] = ho->id;
			return;
		}
	}
#endif
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	AN(r);
	r->kind = HR_DELETE;
	r->id = ho->id;
	r->qbytes = ho->charged;
	if (!hogan_enqueue(sc, r, NULL)) {
		FREE_OBJ(r);
		hogan_db_delete(sc, ho->id);
	}
}

static void v_matchproto_(objfree_f) hogan_objfree(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	struct hogan_res *res;
	unsigned	  flags;
	int		  saved;

	if (oc->stobj->priv2 == 0) {
		SML_methods.objfree(wrk, oc);
		return;
	}
	sc = hogan_sc_of(oc);
	ho = hogan_ho(oc);
	hogan_reg_remove(sc, oc, ho);
#ifdef HOGAN_DEBUG
	if (sc->test_free_delay > 0)
		(void)usleep(sc->test_free_delay);
#endif

	/* First, so the writer is done with the object before it leaves
	 * res_list and before its memory goes. */
	saved = hogan_q_detach(sc, oc, ho, 0, 0, 0);
	/* The delete is queued before the queued tag set goes. A walker pass
	 * that starts in between finds the set; one that starts after it
	 * finds neither the set nor, if the save is not yet written, the
	 * record, and relies on the delete being queued ahead of its fence. */
	hogan_free_delete(sc, ho, saved);
#ifdef HOGAN_DEBUG
	hogan_test_gate(sc->test_free_gate);
#endif
	if (hogan_flags(ho) & HO_F_TAGGED)
		(void)hogan_tag_pending_drop(sc, ho->id);

	/* Under res_mtx, which an eviction holds while it sets STUB. */
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	flags = hogan_flags(ho);
	res = hogan_res_of(oc);
	if (flags & HO_F_LISTED) {
		AN(res);
		VTAILQ_REMOVE(&sc->res_list, res, list);
	}
	hogan_flag_clear(ho, HO_F_LISTED);
	hogan_res_set(oc, NULL);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	hogan_res_free(sc, res);

	if (flags & HO_F_PERSISTED) {
		if (flags & HO_F_EVICTED)
			HSTAT_SUB(sc, g_ondisk, 1);
		else
			HSTAT_SUB(sc, g_resident, 1);
	}
	if (flags & HO_F_NUKED)
		HSTAT_SUB(sc, g_nuked_pending, 1);

	if (flags & HO_F_STUB) {
		/* sml_objfree() would cast the NULL priv. Its side effects
		 * that apply to a stub: a stub has no boc and nothing left
		 * to slim or free in the budget, but it is still on Vinyl's
		 * LRU (LRU_Remove() skips private and failed objects
		 * itself). */
		AZ(oc->boc);
		AZ(hogan_priv(oc));
		LRU_Remove(oc);
		memset(oc->stobj, 0, sizeof oc->stobj);
		wrk->stats->n_object--;
		HSTAT_SUB(sc, g_stub, 1);
	} else
		SML_methods.objfree(wrk, oc);
	FREE_OBJ(ho);
}

/* LRU_NukeOne() slims its victim, freeing the body the writer may be
 * reading or about to read. It is the only caller for an object with a
 * stub (HSH_Cancel() slims transient objects only), and it has marked the
 * object dying first, so this is where a nuked object stops counting
 * against the caps. */
static void v_matchproto_(objslim_f) hogan_slim(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	struct object	 *o;
	pthread_mutex_t	 *stripe;
	uint64_t	  keep = 0;

	if (oc->stobj->priv2 == 0) {
		SML_methods.objslim(wrk, oc);
		return;
	}
	sc = hogan_sc_of(oc);
	ho = hogan_ho(oc);
	/* Read only for an object not saved, which is never a stub, so its
	 * struct object cannot go away meanwhile. */
	if (hogan_flags(ho) & HO_F_UNSAVED) {
		o = hogan_priv(oc);
		CHECK_OBJ_NOTNULL(o, OBJECT_MAGIC);
		CHECK_OBJ_NOTNULL(o->objstore, STORAGE_MAGIC);
		keep = o->objstore->space;
	}
	(void)hogan_q_detach(sc, oc, ho, (oc->flags & OC_F_DYING) != 0, 1, keep);
	/* A stub has nothing to slim. The stripe keeps a reload from
	 * publishing struct object between the test and SML's slim. A nuke
	 * of a stub wins back no RAM size, only a place under the caps;
	 * c_stub_slim counts them. */
	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if (hogan_flags(ho) & HO_F_STUB) {
		PTOK(pthread_mutex_unlock(stripe));
		HSTAT_ADD(sc, c_stub_slim, 1);
		return;
	}
	SML_methods.objslim(wrk, oc);
	PTOK(pthread_mutex_unlock(stripe));
}

static int v_matchproto_(objiterator_f) hogan_iterator(
    struct worker *wrk, struct objcore *oc, void *priv, objiterate_f *func, int final)
{

	if (hogan_ensure_body(wrk, oc))
		return -1;
	return SML_iterator(wrk, oc, priv, func, final);
}

static vai_hdl v_matchproto_(vai_init_f) hogan_vai_init(
    struct worker *wrk, struct objcore *oc, struct ws *ws, vai_notify_cb *notify, void *notify_priv)
{

	/* At this Vinyl commit only SML_iterator() calls vai_init, after
	 * hogan_iterator() has already loaded the body, so this cannot fail
	 * there. A NULL return would trip its AN(hdl). */
	if (hogan_ensure_body(wrk, oc))
		return NULL;
	return SML_methods.vai_init(wrk, oc, ws, notify, notify_priv);
}

static void v_matchproto_(objtouch_f)
    hogan_touch(struct worker *wrk, struct objcore *oc, vtim_real now)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	struct hogan_res *res;

	LRU_Touch(wrk, oc, now);
	if (oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	/* Vinyl's only caller is cnt_deliver(), with a reference and no
	 * lock, just before Resp_Setup_Deliver() reads the headers and the
	 * flags. Reloading here, body included, finds a failed read before
	 * any delivery code looks at the object. */
	if (hogan_flags(ho) & HO_F_STUB)
		hogan_stub_reload(wrk, oc, ho, 1);
	/* Our reference keeps eviction, and so the free of res, away until
	 * we return; only a concurrent reload can change the pointer, from
	 * NULL to a new one. A body on disk is listed by its reload. */
	res = hogan_res_of(oc);
	if (res == NULL || now - res->touched < cache_param->lru_interval)
		return;
	sc = hogan_sc_of(oc);
	if (pthread_mutex_trylock(&sc->res_mtx))
		return;
	if (hogan_flags(ho) & HO_F_LISTED) {
		VTAILQ_REMOVE(&sc->res_list, res, list);
		VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
	}
	res->touched = now;
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
}

/*--------------------------------------------------------------------
 * TTL and ban changes rewrite the metadata record. It is built from the
 * objcore and the ban alone: the expiry thread sends OEV_TTLCHG holding
 * only its own reference and no oh->mtx, so nothing here may rely on
 * struct object staying in RAM.
 */

static void v_matchproto_(obj_event_f)
    hogan_oc_event(struct worker *wrk, void *priv, struct objcore *oc, unsigned ev)
{
	struct hogan_sc	     *sc;
	struct hogan_obj     *ho;
	struct hogan_rec     *r;
	struct hogan_mstripe *ms;
	char		      key[8], *err = NULL;
	vtim_real	      ban_t;
	int		      valid, wake;

	(void)wrk;
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore != sc->stv || oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	if (oc->objhead == NULL)
		return;
	/* OEV_BANCHG can come under oh->mtx, which EXP_Rearm() may take. The
	 * flag is set before the cut, so after the fence it is seen whenever
	 * the cut is. */
	if (ev == OEV_TTLCHG) {
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (hogan_flags(ho) & HO_F_UNSAVED)
			hogan_recut(sc, oc);
	}
	ms = &sc->meta_stripes[ho->id % HOGAN_STRIPES];
	/* Not saved, or saved but not yet copied: the writer reads the
	 * objcore when it copies, so there is nothing to add. SAVED_VALID is
	 * never cleared, so only a clear flag needs the stripe to be sure.
	 * The copy may already have read the ban, outside the stripe, before
	 * it moved: moving gen makes it read the ban again. */
	if (!(hogan_flags(ho) & HO_F_SAVED_VALID)) {
		PTOK(pthread_mutex_lock(&ms->mtx));
		valid = (hogan_flags(ho) & HO_F_SAVED_VALID) != 0;
		if (!valid)
			hogan_meta_built(ms);
		PTOK(pthread_mutex_unlock(&ms->mtx));
		if (!valid)
			return;
	}
	hogan_meta_lock(ms, oc, &ban_t, NULL);
	if (hogan_flags(ho) & HO_F_TAG_INVALID) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		return;
	}
	if (hogan_saved_same(ho, oc, ban_t)) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		HSTAT_ADD(sc, c_meta_skip, 1);
		return;
	}
	/* Allocated with the stripe let go, since malloc() can enter the
	 * kernel and this can run under oh->mtx. The frequent events that
	 * change nothing have returned above without allocating. */
	PTOK(pthread_mutex_unlock(&ms->mtx));
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r == NULL) {
		HSTAT_ADD(sc, c_persist_fail, 1);
		hogan_unclean(sc, "a metadata update could not be queued");
		return;
	}
#ifdef HOGAN_DEBUG
	if (sc->test_meta_delay > 0)
		(void)usleep(sc->test_meta_delay);
#endif
	/* Read again: the object may have moved on meanwhile, and another
	 * event may have queued this very state. */
	hogan_meta_lock(ms, oc, &ban_t, NULL);
	if (hogan_flags(ho) & HO_F_TAG_INVALID) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		FREE_OBJ(r);
		return;
	}
	if (hogan_saved_same(ho, oc, ban_t)) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		FREE_OBJ(r);
		HSTAT_ADD(sc, c_meta_skip, 1);
		return;
	}
	r->kind = HR_META;
	r->id = ho->id;
	hogan_meta_build(&r->meta, oc, ban_t);
	hogan_saved_set(ho, oc, ban_t);
	hogan_meta_built(ms);
	/* Queued under the stripe, so two events for one object keep their
	 * order. This can run under oh->mtx; the queue lock is a leaf, and
	 * the writer is woken only once the stripe is let go. */
	if (hogan_enqueue(sc, r, &wake)) {
		PTOK(pthread_mutex_unlock(&ms->mtx));
		hogan_wake(sc, wake);
		return;
	}
	/* After the final close: write it here. */
	hogan_key(ho->id, key);
	rocksdb_put_cf(sc->db, sc->wopt_sync, sc->cf_meta, key, sizeof key, (const char *)&r->meta,
	    sizeof r->meta, &err);
	PTOK(pthread_mutex_unlock(&ms->mtx));
	FREE_OBJ(r);
	if (err != NULL) {
		HSTAT_ADD(sc, c_persist_fail, 1);
		rocksdb_free(err);
		hogan_unclean(sc,
		    "a metadata update failed after the writer "
		    "stopped");
		return;
	}
	HSTAT_ADD(sc, c_meta_update, 1);
}

/* Subscribed first, in hogan_open(), before any VCL can subscribe, so it
 * runs before every other OEV_EXPIRE subscriber. The expiry thread sends
 * the event holding only its own reference, which eviction cannot tell
 * from the reference of an idle object. Once this has run, nothing
 * evicts the object again, so a later subscriber that reads attributes
 * finds struct object, or a stub it can safely reload. */
static void v_matchproto_(obj_event_f)
    hogan_oc_expire(struct worker *wrk, void *priv, struct objcore *oc, unsigned ev)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	pthread_mutex_t	 *stripe;

	(void)wrk;
	assert(ev == OEV_EXPIRE);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore != sc->stv || oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	/* OEV_EXPIRE owns the final expiry reference. Remove the raw pointer
	 * before that reference can be dropped, so a resolver cannot race free. */
	if (sc->tags_header != NULL) {
		PTOK(pthread_mutex_lock(&sc->meta_stripes[ho->id % HOGAN_STRIPES].mtx));
		hogan_flag_set(ho, HO_F_TAG_INVALID);
		PTOK(pthread_mutex_unlock(&sc->meta_stripes[ho->id % HOGAN_STRIPES].mtx));
#ifdef HOGAN_DEBUG
		HSTAT_ADD(sc, c_test_tag_invalid, 1);
#endif
	}
	hogan_reg_remove(sc, oc, ho);
	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	hogan_flag_set(ho, HO_F_EXPIRING);
	PTOK(pthread_mutex_unlock(stripe));
}

/*--------------------------------------------------------------------
 * Rejected objects
 *
 * A response rejected at publication is killed, so no later lookup finds
 * it. The requests that already hold it still deliver it unless stale()
 * tells them otherwise: the request that made the fetch, the requests that
 * waited for it, those that a waiter passes it on to as it takes its own
 * hit, and a lookup that found it before it was judged. Vinyl hands a
 * dying object to waiters like any other, and dying alone is no reason to
 * restart, so for an object stored outside a tagged Hogan store nothing in
 * the object can carry the verdict. Hogan therefore keeps a reference to
 * each rejected object, on a list that stale() consults for a dying one.
 *
 * An entry goes once Hogan's reference is the only one left. A dying
 * object gains references only from requests that already hold it, so none
 * can come after that. OEV_EXPIRE is too early: for an object killed while
 * EXP_Insert() inserts it, expiry lets go before the waiters are woken.
 *
 * Lock order: hogan_rej_mtx, then oh->mtx. Never taken under tag_order_mtx.
 *
 * A request told so restarts, which uses one of its max_restarts, and one
 * that sits through more rejected fetches in a row than that is answered
 * with a 503. The documented VCL therefore passes on its last restart.
 *
 * Vinyl's lookup filter would spare a waiter the restart. While req->vcf
 * is set, hsh_rush_match() refuses the object handed over, and
 * HSH_Lookup() drops it and looks again, skipping the dying one: the
 * waiter fetches or waits anew without a restart. To use it:
 *  - Add a VMOD function, for vcl_recv or vcl_hash, that allocates a
 *    struct vcf on the request's workspace and sets req->vcf, as
 *    vmod_debug's catflap() does. Vinyl clears req->vcf after every
 *    lookup, so the VCL must call it on every pass, restarts included,
 *    and the documented VCL gains a required call.
 *  - Its callback need only return VCF_DEFAULT: a set req->vcf is the
 *    whole effect. It runs under oh->mtx, so it can neither judge an
 *    object nor take hogan_rej_mtx.
 *  - Decide what the requests waiting for a tagged response in Transient
 *    get. That response is killed, not rejected, and they share it. With
 *    the filter each would fetch in turn: the lookup skips a dying object
 *    before it asks the filter.
 *  - Measure it under load. Every woken waiter then takes oh->mtx for a
 *    lookup of its own, the queueing that Vinyl's hand-over avoids.
 *  - Keep the list and stale()'s use of it. The request that made a
 *    rejected fetch, and a lookup that found the object before it was
 *    judged, do not come through the hand-over.
 * cache_int.h calls the filter "deliberately undocumented, use at your
 * peril", and setting req->vcf writes a field of Vinyl's request, so it
 * wants agreeing before it is built.
 */

struct hogan_rej {
	struct objcore	*oc;
	struct hogan_sc *sc;
};

static pthread_mutex_t	 hogan_rej_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct hogan_rej *hogan_rej;
static unsigned		 hogan_rej_cap;
/* Written under hogan_rej_mtx, read without it on every stale() call, so
 * that an empty list costs a hit one load and one branch. */
static unsigned hogan_rej_n;

/* Returns whether oc was not on the list yet. Called before oc is killed,
 * so that a request that sees it dying finds it listed. */
static int hogan_reject_hold(struct hogan_sc *sc, struct objcore *oc)
{
	struct hogan_rej *r;
	unsigned	  i, cap;

	PTOK(pthread_mutex_lock(&hogan_rej_mtx));
	for (i = 0; i < hogan_rej_n; i++) {
		if (hogan_rej[i].oc == oc) {
			PTOK(pthread_mutex_unlock(&hogan_rej_mtx));
			return 0;
		}
	}
	if (hogan_rej_n == hogan_rej_cap) {
		cap = hogan_rej_cap == 0 ? 16 : hogan_rej_cap * 2;
		r = realloc(hogan_rej, cap * sizeof *r);
		/* Without its entry, the requests holding a rejected object
		 * would deliver it. */
		AN(r);
		hogan_rej = r;
		hogan_rej_cap = cap;
	}
	HSH_Ref(oc);
	hogan_rej[hogan_rej_n].oc = oc;
	hogan_rej[hogan_rej_n].sc = sc;
	__atomic_store_n(&hogan_rej_n, hogan_rej_n + 1, __ATOMIC_RELEASE);
	PTOK(pthread_mutex_unlock(&hogan_rej_mtx));
	HSTAT_ADD(sc, g_tag_reject_held, 1);
	return 1;
}

static int hogan_reject_has(const struct objcore *oc)
{
	unsigned i;
	int	 found = 0;

	if (__atomic_load_n(&hogan_rej_n, __ATOMIC_ACQUIRE) == 0)
		return 0;
	PTOK(pthread_mutex_lock(&hogan_rej_mtx));
	for (i = 0; i < hogan_rej_n && !found; i++)
		found = hogan_rej[i].oc == oc;
	PTOK(pthread_mutex_unlock(&hogan_rej_mtx));
	return found;
}

#define HOGAN_REJ_BATCH 16

/* Drops up to a batch of the entries whose only remaining reference is
 * Hogan's. The references go after the list is unlocked: a final one
 * frees the object.
 *
 * Nothing drops the entries still held at the stop. A rejected object
 * either has no stub or was killed before its fetch ended, and so was
 * never saved: there is no record on disk to delete, and the references
 * only keep memory the exiting child gives back anyway. */
static void hogan_reject_drop(struct worker *wrk)
{
	struct hogan_rej done[HOGAN_REJ_BATCH];
	struct objcore	*oc;
	struct objhead	*oh;
	unsigned	 i, j, n = 0;
	int		 last;

	if (pthread_mutex_trylock(&hogan_rej_mtx) != 0)
		return;
	for (i = j = 0; i < hogan_rej_n; i++) {
		oc = hogan_rej[i].oc;
		if (n == HOGAN_REJ_BATCH)
			last = 0;
		else {
			oh = oc->objhead;
			Lck_Lock(&oh->mtx);
			last = oc->refcnt == 1;
			Lck_Unlock(&oh->mtx);
		}
		if (last)
			done[n++] = hogan_rej[i];
		else
			hogan_rej[j++] = hogan_rej[i];
	}
	__atomic_store_n(&hogan_rej_n, j, __ATOMIC_RELEASE);
	PTOK(pthread_mutex_unlock(&hogan_rej_mtx));
	for (i = 0; i < n; i++) {
		HSTAT_SUB(done[i].sc, g_tag_reject_held, 1);
		(void)HSH_DerefObjCore(wrk, &done[i].oc);
	}
}

/* From any context with a worker that comes by while the list is not
 * empty: a hit, a purge, the purge writer. */
static inline void hogan_reject_sweep(struct worker *wrk)
{

	if (__atomic_load_n(&hogan_rej_n, __ATOMIC_RELAXED) != 0)
		hogan_reject_drop(wrk);
}

/*--------------------------------------------------------------------
 * Publication
 *
 * Vinyl makes a fetched object visible in HSH_Unbusy(). Before that it
 * calls the object's own stevedore, hogan_objsetstate() for an object in a
 * Hogan store, but nothing for an object stored elsewhere: in Transient,
 * in a store that is not Hogan's, or in a Hogan store without a stub
 * (hit-for-miss, a Vary too long to keep). For those the first call is
 * OEV_INSERT, which EXP_Insert() sends from HSH_Unbusy() once the object
 * is visible, in the same thread, before the requests that waited for the
 * fetch are woken and before the fetch's own request can go on. A lookup
 * can find such an object in between; stale() judges it itself then
 * (hogan_stale_gap()).
 *
 * Every tagged store judges every object by the same rules, wherever it
 * is stored: hogan_pub_judge().
 */

/* An object that hogan_objsetstate() judged before it was visible. */
static inline int hogan_oc_stubbed(const struct objcore *oc)
{

	return oc->stobj->stevedore != NULL && oc->stobj->priv2 != 0 &&
	    oc->stobj->stevedore->methods == &hogan_methods;
}

/* Stores with tags=, counted at open. */
static unsigned hogan_tag_store_n;

enum hogan_pub {
	HOGAN_PUB_KEEP,
	HOGAN_PUB_KILL,
	HOGAN_PUB_REJECT,
};

/* The fetch that made an object, as far as publication needs it. */
struct hogan_pub_fetch {
	/* The store that holds its reservation, if it has one. */
	struct hogan_sc	    *sc;
	uint64_t	     reservation;
	int		     was_304;
	struct hogan_304_src src;
};

/* With bo, the caller's own fetch, which stays alive; its reservation is
 * looked up only if reserved is set. Without bo, the fetch whose object is
 * oc, if one is still in its VCL task: a listed hogan_fetch_state keeps
 * its busyobj and that busyobj's stale_oc alive, because Vinyl leaves the
 * task before it drops either. Returns whether the fetch was found. */
static int hogan_pub_fetch(
    struct hogan_pub_fetch *pf, const struct busyobj *bo, const struct objcore *oc, int reserved)
{
	struct hogan_fetch_state *fs;
	struct stevedore	 *stv;
	struct hogan_sc		 *sc;

	memset(pf, 0, sizeof *pf);
	if (bo != NULL) {
		pf->was_304 = bo->was_304;
		if (bo->was_304)
			hogan_304_src_copy(&pf->src, bo->stale_oc);
		if (!reserved)
			return 1;
	}
	STV_Foreach(stv)
	{
		if (stv->methods != &hogan_methods)
			continue;
		CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
		if (sc->tags_header == NULL)
			continue;
		hogan_order_lock(sc);
		VTAILQ_FOREACH (fs, &sc->tag_fetches, list)
			if (bo != NULL ? fs->bo == bo : fs->bo->fetch_objcore == oc)
				break;
		if (fs != NULL) {
			pf->sc = sc;
			pf->reservation = fs->reservation;
			if (bo == NULL) {
				pf->was_304 = fs->bo->was_304;
				if (fs->bo->was_304)
					hogan_304_src_copy(&pf->src, fs->bo->stale_oc);
			}
		}
		PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
		if (fs != NULL)
			return 1;
	}
	return bo != NULL;
}

/* Whether sc's tag header decides about oc. A stubbed object in sc has its
 * tags registered by hogan_tag_register(). An object in another Hogan store
 * is that store's to judge, except in Transient, which every store
 * shares. */
static int hogan_pub_tags_apply(const struct hogan_sc *sc, const struct objcore *oc)
{
	const struct stevedore *stv = oc->stobj->stevedore;

	if (stv == sc->stv)
		return oc->stobj->priv2 == 0;
	return stv == stv_transient || stv->methods != &hogan_methods;
}

/* What tagged store sc decides about oc:
 *  - A 304 whose source is in sc and stale under its tags is rejected,
 *    wherever the copy is stored and whatever tags it now carries.
 *  - Nothing of sc's is published while sc is uncertain or not ready.
 *  - A response with sc's tag header that sc does not store with a stub
 *    cannot be checked later, so it is killed: the requests holding it
 *    deliver it, and no later lookup finds it. If a purge of one of its
 *    tags crossed its fetch, it is rejected as well, so that they fetch
 *    again under a new reservation. Only for a purge known to have
 *    crossed: a header that does not parse, a fetch without a reservation
 *    or a store that is not ready would reject the refetch too, and the
 *    requests would run out of restarts. */
static enum hogan_pub hogan_pub_judge(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, const struct hogan_pub_fetch *pf)
{
	struct hogan_tagset *set = NULL;
	const char	    *value = NULL;
	char		    *err = NULL;
	enum hogan_pub	     v = HOGAN_PUB_KEEP;
	int		     multiple = 0, tags, unready;

	AN(sc->tags_header);
	tags = hogan_pub_tags_apply(sc, oc);
	if (tags)
		value = hogan_tag_header(wrk, oc, sc, &multiple);
	/* Parsed before the lock: it allocates. */
	if (value != NULL && !multiple && pf->sc == sc) {
		set = hogan_tags_parse(
		    value, strlen(value), sc->tag_max_count, sc->tag_max_bytes, &err);
		free(err);
	}
	hogan_order_lock(sc);
	unready = sc->tag_uncertain || sc->tag_startup_unready;
	if (pf->was_304 && pf->src.stv == sc->stv && hogan_tag_304_src_stale_locked(sc, &pf->src))
		v = HOGAN_PUB_REJECT;
	else if (unready && oc->stobj->stevedore == sc->stv)
		v = HOGAN_PUB_KILL;
	else if (value != NULL) {
		v = HOGAN_PUB_KILL;
		if (set != NULL && pf->reservation != 0 && !unready &&
		    hogan_tag_set_stale_locked(sc, pf->reservation, set))
			v = HOGAN_PUB_REJECT;
	}
	PTOK(pthread_mutex_unlock(&sc->tag_order_mtx));
	hogan_tagset_free(set);
	return v;
}

/* Not under any lock: HSH_Kill() and HSH_Ref() take oh->mtx. */
static void hogan_pub_apply(struct hogan_sc *sc, struct objcore *oc, enum hogan_pub v)
{

	if (v == HOGAN_PUB_KEEP)
		return;
	if (v == HOGAN_PUB_REJECT && hogan_reject_hold(sc, oc))
		HSTAT_ADD(sc, c_tag_reject, 1);
	HSH_Kill(oc);
}

/* Every tagged store's verdict on oc, applied. Returns the strongest. */
static enum hogan_pub hogan_pub_judge_all(
    struct worker *wrk, struct objcore *oc, const struct hogan_pub_fetch *pf)
{
	struct stevedore *stv;
	struct hogan_sc	 *sc;
	enum hogan_pub	  v, worst = HOGAN_PUB_KEEP;

	STV_Foreach(stv)
	{
		if (stv->methods != &hogan_methods)
			continue;
		CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
		if (sc->tags_header == NULL)
			continue;
		v = hogan_pub_judge(wrk, sc, oc, pf);
		hogan_pub_apply(sc, oc, v);
		if (v > worst)
			worst = v;
	}
	return worst;
}

/* Every object, fetched or restored, enters the registry here and nowhere
 * else: EXP_Insert() sends OEV_INSERT holding the reference that expiry
 * keeps until after OEV_EXPIRE, so every entry is covered by it, also when
 * EXP_Remove() came first and EXP_Insert() sends OEV_EXPIRE straight
 * after. A fetched object is published a moment before this, and until
 * then the walker cannot find it by ID; its queued tag set keeps its tags
 * from being cleared, and the hit check or a later pass kills it.
 *
 * A fetched object that hogan_objsetstate() did not see is judged here,
 * also when it is already dying: a lookup that found it first may have
 * killed it without the rejection that its waiters need. HSH_Kill() may
 * run here, because neither HSH_Unbusy() nor HSH_Insert() holds oh->mtx
 * across EXP_Insert(). A restored object has no busyobj and is not
 * judged. */
static void v_matchproto_(obj_event_f)
    hogan_oc_insert(struct worker *wrk, void *priv, struct objcore *oc, unsigned ev)
{
	struct hogan_sc	      *sc;
	struct hogan_obj      *ho;
	struct hogan_pub_fetch pf;
	struct busyobj	      *bo;

	assert(ev == OEV_INSERT);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore == sc->stv && sc->tags_header != NULL && oc->stobj->priv2 != 0) {
#ifdef HOGAN_DEBUG
		hogan_test_gate(sc->test_insert_gate);
#endif
		ho = hogan_ho(oc);
		if (!hogan_reg_insert(sc, oc, ho))
			__atomic_fetch_or(&oc->flags, OC_F_DYING, __ATOMIC_RELEASE);
	}
	if (sc->tags_header == NULL)
		return;
	bo = THR_GetBusyobj();
	if (!hogan_oc_stubbed(oc) && bo != NULL && bo->fetch_objcore == oc) {
#ifdef HOGAN_DEBUG
		hogan_test_gate(sc->test_publish_gate);
#endif
		(void)hogan_pub_fetch(&pf, bo, oc, 1);
		hogan_pub_apply(sc, oc, hogan_pub_judge(wrk, sc, oc, &pf));
	}
	/* Killed before EXP_Insert() could take note, by hogan_objsetstate()
	 * or by a hit. Every tagged store's subscriber removes it now. */
	if (oc->flags & OC_F_DYING)
		EXP_Remove(oc, NULL);
}

/* The callback's const objcore is a Vinyl ABI choice. This runs before
 * HSH_Unbusy() publishes the object, so what it kills no lookup ever
 * finds; the object enters the registry later, in hogan_oc_insert(). */
static void v_matchproto_(objsetstate_f)
    hogan_objsetstate(struct worker *wrk, const struct objcore *coc, enum boc_state_e next)
{
	struct objcore	      *oc = (struct objcore *)(uintptr_t)coc;
	struct hogan_pub_fetch pf;
	struct hogan_sc	      *sc;
	struct hogan_obj      *ho;
	struct busyobj	      *bo;

	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore == NULL || oc->stobj->priv2 == 0 || oc->flags & OC_F_PRIVATE ||
	    oc->boc->state >= BOS_STREAM || next < BOS_STREAM || next == BOS_FAILED ||
	    next == BOS_REQ_DONE)
		return;
	if (hogan_tag_store_n == 0)
		return;
	bo = THR_GetBusyobj();
	if (bo != NULL && bo->fetch_objcore != oc)
		bo = NULL;
	/* Every tagged store first, whether or not this one has tags: a 304
	 * copied here can come from any of them. Only in Transient do other
	 * stores' tag rules, and with them the reservation, apply. */
	(void)hogan_pub_fetch(&pf, bo, oc, oc->stobj->stevedore == stv_transient);
	if (hogan_pub_judge_all(wrk, oc, &pf) != HOGAN_PUB_KEEP)
		return;
	sc = hogan_sc_of(oc);
	if (sc->tags_header == NULL)
		return;
	ho = hogan_ho(oc);
	/* Pending insertion rechecks both the replacement reservation and any
	 * copied 304 source against the same published history view. */
	if (!hogan_tag_register(wrk, sc, oc, ho)) {
		HSTAT_ADD(sc, c_tag_reject, 1);
		HSH_Kill(oc);
		return;
	}
}

/*--------------------------------------------------------------------
 * Bans: the full list from banexport, plus each later ban under its own key
 *
 * A new ban's key is written at once, under Vinyl's ban_mtx. An export goes
 * through the writer's queue, so it lands after every delete and metadata
 * record queued before it: a stop that loses those keeps the older, longer
 * list. Vinyl takes the export's snapshot under ban_mtx and calls
 * hogan_banexport() after dropping it, so a ban committed in between has a
 * key and is missing from the snapshot. The export therefore deletes only
 * the keys of bans reported up to its own newest ban.
 */

static int v_matchproto_(storage_baninfo_f)
    hogan_baninfo(const struct stevedore *stv, enum baninfo event, const uint8_t *ban, unsigned len)
{
	struct hogan_sc	    *sc;
	char		     key[sizeof hogan_ban_prefix + 16], *err = NULL;
	struct hogan_bannew *bn;
	uint64_t	     seq;
	int		     l;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	if (event != BI_NEW || sc->db == NULL)
		return 0;
	seq = __atomic_fetch_add(&sc->ban_seq, 1, __ATOMIC_RELAXED);
	/* Even if the put fails: Vinyl then exports a list whose newest ban
	 * is this one, and the export needs its number. */
	PTOK(pthread_mutex_lock(&sc->ring_mtx));
	bn = &sc->ring[sc->ring_n % HOGAN_BAN_RING];
	if (sc->ring_n >= HOGAN_BAN_RING && bn->t > sc->ring_gone_t)
		sc->ring_gone_t = bn->t;
	bn->t = ban_time(ban);
	bn->seq = seq;
	sc->ring_n++;
	PTOK(pthread_mutex_unlock(&sc->ring_mtx));
#ifdef HOGAN_DEBUG
	if (sc->test_ban_fail != NULL && access(sc->test_ban_fail, F_OK) == 0) {
		err = strdup("test_ban_fail");
		AN(err);
	} else
#endif
	{
		l = snprintf(key, sizeof key, "%s%016jx", hogan_ban_prefix, (uintmax_t)seq);
		assert(l > 0 && (size_t)l < sizeof key);
		rocksdb_put_cf(
		    sc->db, sc->wopt, sc->cf_default, key, (size_t)l, (const char *)ban, len, &err);
	}
	if (err != NULL) {
		rocksdb_free(err);
		HSTAT_ADD(sc, c_ban_fail, 1);
		/* The export Vinyl now makes must reach disk before a clean
		 * stop; see hogan_close(). */
		PTOK(pthread_mutex_lock(&sc->q_mtx));
		if (sc->ban_unsaved < seq + 1)
			sc->ban_unsaved = seq + 1;
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		return 1;
	}
	return 0;
}

/* The bound of the ban+ keys an export replaces, or 0 if it cannot be
 * known. BAN_Commit() reports a ban with BI_NEW in the same ban_mtx section
 * that puts it at the head of Vinyl's list. Bans reloaded at startup are
 * put in place before BAN_Compile(), which reports whichever ban is then at
 * the head before its own export, and bans are only ever removed from the
 * old end. So the newest ban of a snapshot is the last one reported before
 * it, and every key numbered above it was written after the snapshot.
 *
 * The export carries no number, only the ban's time, and Vinyl does not
 * keep times unique: BAN_Commit() reads the clock before it takes ban_mtx.
 * A ban with the same time as the snapshot's newest can be in the ring
 * while the newest itself has been overwritten, and its number would
 * delete the keys of bans the snapshot lacks. So no bound is given if any
 * ban that late has left the ring, or if two in the ring share the time. */
static uint64_t hogan_bans_bound(struct hogan_sc *sc, const uint8_t *bans, unsigned len)
{
	const uint8_t	    *p, *head = NULL;
	struct hogan_bannew *bn;
	uint64_t	     i, lo, bound = 0;
	vtim_real	     t;

	/* Oldest first, so the newest is the last. */
	for (p = bans; p < bans + len; p += ban_len(p)) {
		assert(p + BANS_HEAD_LEN <= bans + len);
		assert(ban_len(p) >= BANS_HEAD_LEN);
		head = p;
	}
	if (head == NULL)
		return 0;
	t = ban_time(head);
	PTOK(pthread_mutex_lock(&sc->ring_mtx));
	if (t <= sc->ring_gone_t) {
		PTOK(pthread_mutex_unlock(&sc->ring_mtx));
		return 0;
	}
	lo = sc->ring_n > HOGAN_BAN_RING ? sc->ring_n - HOGAN_BAN_RING : 0;
	for (i = lo; i < sc->ring_n; i++) {
		bn = &sc->ring[i % HOGAN_BAN_RING];
		if (bn->t != t)
			continue;
		if (bound != 0) {
			bound = 0;
			break;
		}
		bound = bn->seq + 1;
	}
	PTOK(pthread_mutex_unlock(&sc->ring_mtx));
	return bound;
}

static void v_matchproto_(storage_banexport_f)
    hogan_banexport(const struct stevedore *stv, const uint8_t *bans, unsigned len)
{
	struct hogan_sc	     *sc;
	struct hogan_rec     *r, *old;
	rocksdb_writebatch_t *wb;
	uint64_t	      bound;
	char		     *err = NULL;
	int		      take, queued, wake;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	if (sc->db == NULL)
		return;
#ifdef HOGAN_DEBUG
	if (sc->test_export_delay > 0)
		(void)usleep(sc->test_export_delay);
#endif
	bound = hogan_bans_bound(sc, bans, len);
	if (bound == 0) {
		/* Until an export is written, the list on disk stays, with the
		 * keys of the bans reported since. A ban whose key could not
		 * be written is on disk only once a later export is. */
		fprintf(stderr,
		    "hogan: ban list export not written: the "
		    "key of its newest ban is not known\n");
		HSTAT_ADD(sc, c_ban_export_skip, 1);
		return;
	}
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	if (r != NULL)
		r->bans = malloc(len > 0 ? len : 1);
	if (r == NULL || r->bans == NULL) {
		if (r != NULL)
			FREE_OBJ(r);
		HSTAT_ADD(sc, c_ban_export_skip, 1);
		return;
	}
	r->kind = HR_BANS;
	memcpy(r->bans, bans, len);
	r->banslen = len;
	r->bound = bound;

	/* While batch writes fail, every new ban's key fails too, and each
	 * one brings a whole list here. Only one waits in the queue: the one
	 * with the highest bound, which holds every ban the others do bar
	 * those retired since, and goes in behind everything they would have.
	 * Of two with the same bound, the one that came last stays, which
	 * may be the older snapshot; as hogan_bans_take() says, either is
	 * safe. */
	old = NULL;
	wake = 0;
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	queued = sc->q_running;
	if (queued) {
		if (sc->q_bans != NULL && sc->q_bans->bound > r->bound) {
			old = r;
		} else {
			old = sc->q_bans;
			if (old != NULL) {
				VTAILQ_REMOVE(&sc->queue, old, list);
				sc->q_len--;
				sc->q_items--;
			}
			sc->q_bans = r;
			wake = hogan_enqueue_locked(sc, r);
		}
	}
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	hogan_wake(sc, wake);
	if (old != NULL) {
		HSTAT_ADD(sc, c_ban_export_skip, 1);
		free(old->bans);
		FREE_OBJ(old);
	}
	if (queued)
		return;

	/* After the final close, which comes after BAN_Shutdown()'s export:
	 * nothing reaches this today. bans_mtx keeps to the writer's rule
	 * that an export is written only after every export taken before
	 * it, so an older list cannot land on a newer one's deletes. */
	PTOK(pthread_mutex_lock(&sc->bans_mtx));
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	take = hogan_bans_take(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (take) {
		wb = rocksdb_writebatch_create();
		hogan_wb_bans(sc, wb, r);
		rocksdb_write(sc->db, sc->wopt_sync, wb, &err);
		rocksdb_writebatch_destroy(wb);
		if (err == NULL) {
			PTOK(pthread_mutex_lock(&sc->q_mtx));
			if (sc->ban_unsaved != 0 && sc->ban_unsaved <= r->bound)
				sc->ban_unsaved = 0;
			PTOK(pthread_mutex_unlock(&sc->q_mtx));
		}
	}
	PTOK(pthread_mutex_unlock(&sc->bans_mtx));
	if (!take || err != NULL)
		HSTAT_ADD(sc, c_ban_export_skip, 1);
	else
		HSTAT_ADD(sc, c_ban_export, 1);
	if (err != NULL) {
		rocksdb_free(err);
		hogan_unclean(sc,
		    "a ban list export failed after the writer "
		    "stopped");
	}
	free(r->bans);
	FREE_OBJ(r);
}

static void hogan_load_bans(struct hogan_sc *sc)
{
	rocksdb_iterator_t *it;
	struct vsb	   *vsb;
	const char	   *k, *v;
	size_t		    kl, vl;
	char		   *err = NULL, seq[17];

	vsb = VSB_new_auto();
	AN(vsb);
	v = rocksdb_get_cf(
	    sc->db, sc->ropt, sc->cf_default, hogan_bans_key, sizeof hogan_bans_key - 1, &vl, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: reading bans: %s\n", err);
		rocksdb_free(err);
		err = NULL;
	} else if (v != NULL) {
		AZ(VSB_bcat(vsb, v, vl));
		rocksdb_free((void *)(uintptr_t)v);
	}
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_default);
	rocksdb_iter_seek(it, hogan_ban_prefix, sizeof hogan_ban_prefix - 1);
	for (; rocksdb_iter_valid(it); rocksdb_iter_next(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl < sizeof hogan_ban_prefix - 1 ||
		    memcmp(k, hogan_ban_prefix, sizeof hogan_ban_prefix - 1))
			break;
		/* New keys must sort after the ones left behind. */
		if (kl == sizeof hogan_ban_prefix - 1 + 16) {
			memcpy(seq, k + sizeof hogan_ban_prefix - 1, 16);
			seq[16] = '\0';
			sc->ban_seq = strtoull(seq, NULL, 16) + 1;
		}
		v = rocksdb_iter_value(it, &vl);
		AZ(VSB_bcat(vsb, v, vl));
	}
	rocksdb_iter_destroy(it);
	AZ(VSB_finish(vsb));
	if (VSB_len(vsb) > 0)
		BAN_Reload((const uint8_t *)VSB_data(vsb), VSB_len(vsb));
	VSB_destroy(&vsb);
}

/* What the loader needs to attach restored objects to the newest ban: that
 * ban, and the newest ban with tests left. Read here, on the CLI thread
 * after the reload and before BAN_Compile(), rather than in the loader:
 * once the CLI runs, a new ban can be on top, and the counts would depend
 * on timing. Bans added later go on top of this one, and a lookup tests
 * them as usual. Nothing is written to Vinyl's bans: their reference
 * counts are Vinyl's own. With a second persistent stevedore opened later,
 * its reload could insert bans after this read; hogan does not support
 * two. */
static void hogan_load_bans_read(struct hogan_sc *sc)
{
	struct ban *b;

	Lck_Lock(&ban_mtx);
	sc->load_ban = VTAILQ_FIRST(&ban_head);
	CHECK_OBJ_NOTNULL(sc->load_ban, BAN_MAGIC);
	sc->load_ban_t = BAN_Time(sc->load_ban);
	sc->load_pending_t = 0.0;
	VTAILQ_FOREACH (b, &ban_head, list) {
		if (!(b->flags & BANS_FLAG_COMPLETED)) {
			sc->load_pending_t = BAN_Time(b);
			break;
		}
	}
	Lck_Unlock(&ban_mtx);
}

int hogan_stopping(const char *store)
{
	struct hogan_sc *sc;

	sc = hogan_tag_store(store);
	if (sc == NULL)
		return -1;
	return hogan_closing(sc);
}

/*--------------------------------------------------------------------
 * Startup: recreate an objcore for every saved object. CF meta and CF fixed
 * are read in one pass, in step, since both are keyed by id, and each object
 * comes back as a stub, with nothing charged to the RAM size and no body
 * Get: a restart costs a scan of those two column families. Attributes and
 * body are read back at first use.
 */

/* Delete every object record from id lo up to hi, in every column family
 * keyed by id, with one range delete each in one batch. hi is at most
 * load_hi, above every record on disk. The bans in the default column
 * family are kept: their format is Vinyl's, not hogan's. */
static int hogan_db_clear(struct hogan_sc *sc, uint64_t lo, uint64_t hi, const char *why)
{
	rocksdb_writebatch_t *wb;
	char		      lok[8], hik[8], *err = NULL;
	unsigned	      u;

	assert(lo < hi);
	assert(hi <= sc->load_hi);
	hogan_key(lo, lok);
	hogan_key(hi, hik);
	wb = rocksdb_writebatch_create();
	for (u = 0; u < HOGAN_OBJ_CFS; u++)
		rocksdb_writebatch_delete_range_cf(
		    wb, sc->obj_cfs[u], lok, sizeof lok, hik, sizeof hik);
	rocksdb_write(sc->db, sc->wopt, wb, &err);
	rocksdb_writebatch_destroy(wb);
	if (err != NULL) {
		fprintf(stderr, "hogan: deleting ids %ju to %ju (%s): %s\n", (uintmax_t)lo,
		    (uintmax_t)(hi - 1), why, err);
		rocksdb_free(err);
		HSTAT_ADD(sc, c_persist_fail, 1);
		return 0;
	}
	fprintf(
	    stderr, "hogan: %s, deleted ids %ju to %ju\n", why, (uintmax_t)lo, (uintmax_t)(hi - 1));
	__atomic_add_fetch(&sc->del_seq, 1, __ATOMIC_RELAXED);
	return 1;
}

/* The loader can find millions of stale records after a broad purge.  It
 * owns this batch, so synchronous durability is unchanged while one WAL
 * write covers a bounded group of rejected ids. */
static int hogan_load_delete_flush(struct hogan_sc *sc, rocksdb_writebatch_t **wbp, unsigned *nids)
{
	rocksdb_writebatch_t *wb;
	char		     *err = NULL;

	if (*nids == 0)
		return 1;
	wb = *wbp;
	rocksdb_write(sc->db, sc->wopt, wb, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: loader deleting %u rejected ids failed: %s\n", *nids, err);
		rocksdb_free(err);
		HSTAT_ADD(sc, c_persist_fail, *nids);
		sc->tag_load_failed = 1;
		return 0;
	}
	__atomic_add_fetch(&sc->del_seq, *nids, __ATOMIC_RELAXED);
	HSTAT_ADD(sc, c_delete, *nids);
	rocksdb_writebatch_destroy(wb);
	*wbp = rocksdb_writebatch_create();
	*nids = 0;
	return 1;
}

static int hogan_load_delete_add(
    struct hogan_sc *sc, rocksdb_writebatch_t **wbp, unsigned *nids, uint64_t id)
{
	assert(*nids < HOGAN_BATCH);
	hogan_wb_delete(sc, *wbp, id);
	if (++*nids == HOGAN_BATCH)
		return hogan_load_delete_flush(sc, wbp, nids);
	return 1;
}

/* Move it to the next entry with an 8-byte key, if any, and return its
 * id. */
static int hogan_iter_id(rocksdb_iterator_t *it, uint64_t *id)
{
	const char *k;
	size_t	    kl;

	for (; rocksdb_iter_valid(it); rocksdb_iter_next(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl == 8) {
			*id = hogan_key_id(k);
			return 1;
		}
	}
	return 0;
}

/* hogan_iter_id(), backwards. */
static int hogan_iter_id_prev(rocksdb_iterator_t *it, uint64_t *id)
{
	const char *k;
	size_t	    kl;

	for (; rocksdb_iter_valid(it); rocksdb_iter_prev(it)) {
		k = rocksdb_iter_key(it, &kl);
		if (kl == 8) {
			*id = hogan_key_id(k);
			return 1;
		}
	}
	return 0;
}

/* RocksDB reports an iterator read error only after navigation. Treating
 * that as EOF would turn an unread suffix into missing counterparts. */
static int hogan_load_iter_ok(struct hogan_sc *sc, rocksdb_iterator_t *it, const char *which)
{
	char *err = NULL;

	rocksdb_iter_get_error(it, &err);
	if (err == NULL)
		return 1;
	fprintf(stderr, "hogan: loader %s scan failed: %s\n", which, err);
	rocksdb_free(err);
	sc->tag_load_failed = 1;
	return 0;
}

/* Whether the loader restores the object with these records: m is NULL when
 * its meta record is unusable, fv when it has no fixed record. Returns the
 * Vary bytes in fv, with the fixed record in *f, its tag count in *ntags
 * and the ban to attach the object to in *ban, or NULL to drop the object.
 * The capacity scan asks the same question with the same t_now, so that it
 * gives room only to objects that will be restored. The answer cannot
 * change between the scan and the load: no purge can reach the store
 * before the child answers the manager, and Vinyl's hold on the ban list
 * keeps every ban BAN_FindBan() finds. Were a purge to come in between,
 * it would only turn objects the scan counted into ones the loader drops,
 * which wastes their room but never goes over a cap.
 *
 * A saved ban that is missing is never replaced by another: it may have
 * been retired, which would be safe, or lost with its tests, which would
 * not. A body record that cannot be read shows at the first use, as a
 * placeholder, rather than here. */
static const uint8_t *hogan_load_usable(struct hogan_sc *sc, uint64_t id,
    const struct hogan_meta *m, const char *fv, size_t fvl, vtim_real t_now, struct hogan_fixed *f,
    unsigned *ntags, struct ban **ban)
{
	const struct hg_digest *digests;
	const uint8_t	       *vary;
	int			stale;

	*ban = NULL;
	if (m == NULL || fv == NULL || EXP_WHEN(m) < t_now)
		return NULL;
	vary = hogan_fixed_parse(fv, fvl, f, &digests, ntags);
	if (vary == NULL)
		return NULL;
	PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
	stale = hogan_tag_digests_stale_locked(sc, id, digests, *ntags);
	PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
	if (stale)
		return NULL;
	*ban = BAN_FindBan(m->ban_t);
	if (*ban == NULL)
		return NULL;
	return vary;
}

/* With a cap lower than what is on disk, find the oldest id to keep: walk
 * meta and fixed newest first, counting the objects the loader would
 * restore and their bytes, until one more would go over objects= or the
 * live target. Ids are given out when an object is created, so this keeps
 * the newest created, which is close to the newest saved; LRU order does
 * not survive a restart. Returns 0 to keep everything, and sets *dropped
 * to the objects below the id returned that had not expired. Those are
 * judged on their meta record alone, so the count can include some the
 * loader would have dropped anyway: reading their fixed records only for
 * a counter would make the scan longer. */
static uint64_t hogan_load_cut(struct hogan_sc *sc, vtim_real t_now, uint64_t *dropped)
{
	rocksdb_iterator_t  *it = NULL, *fit = NULL;
	struct hogan_meta    m;
	struct hogan_fixed   f;
	struct ban	    *ban;
	enum hogan_rec_check chk;
	const char	    *v, *fv;
	size_t		     vl, fvl;
	char		     key[8];
	uint64_t	     id, fid = 0, n = 0, bytes = 0, cut = 0;
	unsigned	     ntags;
	int		     have_f;

	*dropped = 0;
	if (sc->cap_objects == 0 && sc->cap_disk == 0)
		return 0;
	assert(sc->load_hi > 0);
	hogan_key(sc->load_hi - 1, key);
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_meta);
	fit = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_fixed);
	rocksdb_iter_seek_for_prev(fit, key, sizeof key);
	have_f = hogan_iter_id_prev(fit, &fid);
	for (rocksdb_iter_seek_for_prev(it, key, sizeof key); hogan_iter_id_prev(it, &id);
	    rocksdb_iter_prev(it)) {
		v = rocksdb_iter_value(it, &vl);
		chk = hogan_meta_check(v, vl, &m);
		/* Everything from here down is in another format, and the
		 * loader clears it all. */
		if (chk == HRC_FORMAT) {
			cut = 0;
			break;
		}
		if (chk != HRC_OK || EXP_WHEN(&m) < t_now)
			continue;
		if (cut != 0) {
			(*dropped)++;
			continue;
		}
		while (have_f && fid > id) {
			rocksdb_iter_prev(fit);
			have_f = hogan_iter_id_prev(fit, &fid);
		}
		if (!have_f || fid != id)
			continue;
		fv = rocksdb_iter_value(fit, &fvl);
		if (hogan_load_usable(sc, id, &m, fv, fvl, t_now, &f, &ntags, &ban) == NULL)
			continue;
		n++;
		bytes += hogan_fixed_charge(&f, fvl);
		if ((sc->cap_objects > 0 && n > sc->cap_objects) ||
		    (sc->cap_disk > 0 && bytes > sc->live_target)) {
			cut = id + 1;
			(*dropped)++;
		}
	}
	if (!hogan_load_iter_ok(sc, it, "meta") || !hogan_load_iter_ok(sc, fit, "fixed"))
		cut = 0;
	rocksdb_iter_destroy(fit);
	rocksdb_iter_destroy(it);
	if (cut == 0)
		*dropped = 0;
	return cut;
}

/* Queue a record from the loader, then wait while the queue is long:
 * metadata records do not count against queue=, and nothing else would
 * hold the loader back from queueing one for every object.
 *
 * The loader runs inside hogan_open(), and the manager kills a child that
 * takes too long to start, which empties the store at the next start. So
 * during a write outage it does not wait for writes to resume, as a save
 * in hogan_bocdone() does not: while writes fail and the queue is long it
 * queues nothing and returns 0. */
static int hogan_load_queue(struct hogan_sc *sc, struct hogan_rec *r)
{
	int wake;

	PTOK(pthread_mutex_lock(&sc->q_mtx));
	AN(sc->q_running);
	if (sc->q_failing && sc->q_len > HOGAN_LOAD_QUEUE) {
		PTOK(pthread_mutex_unlock(&sc->q_mtx));
		return 0;
	}
	wake = hogan_enqueue_locked(sc, r);
	/* The writer broadcasts q_done when a write first fails. */
	while (sc->q_len > HOGAN_LOAD_QUEUE && !sc->q_failing) {
		if (wake) {
			PTOK(pthread_cond_signal(&sc->q_work));
			wake = 0;
		}
		PTOK(pthread_cond_wait(&sc->q_done, &sc->q_mtx));
	}
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	hogan_wake(sc, wake);
	return 1;
}

/* Returns 0 when the object is dead or its records unusable. The loader
 * removes rejected records in its bounded synchronous batch. Sets *moved
 * when the object was attached to the newest ban rather than its saved one. */
static int hogan_restore_one(struct worker *wrk, struct hogan_sc *sc, uint64_t id,
    const struct hogan_meta *m, const char *fv, size_t fvl, vtim_real t_now, int *moved)
{
	struct hogan_fixed f;
	struct hogan_obj  *ho;
	struct hogan_rec  *r = NULL;
	struct objcore	  *oc;
	struct ban	  *ban;
	const uint8_t	  *vary;
	vtim_real	   ban_t;
	uint16_t	   vary_id = 0;
	unsigned	   ntags;

	*moved = 0;
	vary = hogan_load_usable(sc, id, m, fv, fvl, t_now, &f, &ntags, &ban);
	if (vary == NULL)
		return 0;
	AN(ban);
	ban_t = m->ban_t;

	/* When every ban newer than the saved one is completed, nothing is
	 * left to test, and the first lookup would only move the object to
	 * the newest ban, taking ban_mtx and sending OEV_BANCHG, which writes
	 * the metadata from the hit path. Attaching it to the newest ban here
	 * moves that write to the loader, for every object at every start.
	 * The saved ban may itself have tests: the object passed them before
	 * it was attached there. The list was in time order when
	 * hogan_open() read it, so times stand for places in it.
	 *
	 * The record must be rewritten: nothing would hold the saved ban any
	 * more, Vinyl would retire it, and the next start would drop the
	 * object. If the record cannot be allocated or queued, the object
	 * stays at its saved ban. Queued before HSH_Insert(), so that any
	 * event for the object queues after it. */
	if (ban_t >= sc->load_pending_t && ban_t < sc->load_ban_t) {
		ALLOC_OBJ(r, HOGAN_REC_MAGIC);
		if (r != NULL) {
			r->kind = HR_META;
			r->id = id;
			r->meta = *m;
			r->meta.ban_t = sc->load_ban_t;
			if (hogan_load_queue(sc, r)) {
				ban = sc->load_ban;
				ban_t = sc->load_ban_t;
				*moved = 1;
			} else
				FREE_OBJ(r);
		}
	}

	vary_id = hogan_vary_intern(sc->vary, vary, f.vary_len);
	ho = calloc(1, sizeof *ho + (vary_id == 0 ? f.vary_len : 0));
	AN(ho);
	ho->magic = HOGAN_OBJ_MAGIC;
	oc = ObjNew(wrk);
	/* What SML_MkObject() would set, with priv left NULL. The reloads
	 * build struct object at first use. */
	oc->stobj->stevedore = sc->stv;
	AZ(oc->stobj->priv);
	ho->id = id;
	memcpy(ho->fa_len, f.fa_len, sizeof ho->fa_len);
	memcpy(ho->fa_vxid, f.fa_vxid, sizeof ho->fa_vxid);
	ho->fa_flags = f.fa_flags;
	if (vary_id != 0) {
		ho->vary_len = vary_id;
		hogan_flag_set(ho, HO_F_SHARED_VARY);
	} else if (f.vary_len > 0) {
		memcpy(ho->vary, vary, f.vary_len);
		ho->vary_len = f.vary_len;
	}
	ho->flags |= HO_F_PERSISTED | HO_F_EVICTED | HO_F_SAVED_VALID | HO_F_FA_FINAL | HO_F_STUB;
	if (ntags != 0)
		hogan_flag_set(ho, HO_F_TAGGED);
	ho->qstate = HQ_SAVED;
	ho->charged = hogan_fixed_charge(&f, fvl);
	oc->stobj->priv2 = (uintptr_t)ho;
	EXP_COPY(oc, m);
	/* Not yet visible to events, so no meta stripe needed. With the ban
	 * the object is attached to, so that the OEV_TTLCHG every restored
	 * object gets from the expiry thread finds nothing to write. */
	ho->saved_hash = hogan_saved_hash(m->t_origin, m->ttl, m->grace, m->keep, ban_t);
	oc->oa_present = f.oa_present;
	/* Before HSH_Insert(): a lookup can reload the object as soon as it
	 * is in the objhead, and its decrements would wrap these gauges. */
	HSTAT_ADD(sc, g_ondisk, 1);
	HSTAT_ADD(sc, g_stub, 1);
	HSTAT_ADD(sc, g_objects, 1);
	HSTAT_ADD(sc, g_live_bytes, ho->charged);
	(void)__atomic_add_fetch(&sc->rec_objects, 1, __ATOMIC_RELAXED);
	(void)__atomic_add_fetch(&sc->rec_bytes, ho->charged, __ATOMIC_RELAXED);
	oc->refcnt++;
	HSH_Insert(wrk, f.digest, oc, ban);
	AN(oc->ban);
	HSH_DerefBoc(wrk, oc);
	(void)HSH_DerefObjCore(wrk, &oc);
	wrk->stats->n_object++;
	return 1;
}

/* What became of the capacity scan, in g_restore_scan. */
#define HOGAN_SCAN_OFF	0 /* no objects= or disk= */
#define HOGAN_SCAN_SKIP 1
#define HOGAN_SCAN_NONE 2 /* ran: no figures */
#define HOGAN_SCAN_BAD	3 /* ran: figures not usable */
#define HOGAN_SCAN_OVER 4 /* ran: figures over a limit */

/* The scan is skipped only when the figures of the clean stop that left
 * this store (HOGAN_CLOSED) are within the limits of this start. They are
 * at least what the scan would count, so the scan would cut nothing. Says
 * why in why. */
static unsigned hogan_load_scan_why(const struct hogan_sc *sc, char *why, size_t len)
{
	const char *s = NULL;
	unsigned    r;

	if (sc->cap_objects == 0 && sc->cap_disk == 0) {
		s = "off: no objects= or disk=";
		r = HOGAN_SCAN_OFF;
	} else if (sc->closed_state == HOGAN_CLOSED_NONE) {
		s = "ran: no figures from a clean stop";
		r = HOGAN_SCAN_NONE;
	} else if (sc->closed_state == HOGAN_CLOSED_BAD) {
		s = "ran: the figures of the last stop are unreadable";
		r = HOGAN_SCAN_BAD;
	} else if (sc->closed_state == HOGAN_CLOSED_UNCLEAN) {
		s = "ran: the last stop was not clean";
		r = HOGAN_SCAN_BAD;
	} else if (sc->closed_state == HOGAN_CLOSED_CHANGED) {
		s = "ran: the store was written after the figures of the "
		    "last clean stop";
		r = HOGAN_SCAN_BAD;
	} else {
		assert(sc->closed_state == HOGAN_CLOSED_OK);
		r = (sc->cap_objects > 0 && sc->closed_objects > sc->cap_objects) ||
			(sc->cap_disk > 0 && sc->closed_bytes > sc->live_target)
		    ? HOGAN_SCAN_OVER
		    : HOGAN_SCAN_SKIP;
		AN(snprintf(why, len,
		       "%s: at most %ju objects and %ju bytes "
		       "at the last clean stop, %s objects=%ju and a live target "
		       "of %ju bytes for disk=%ju (0 is off)",
		       r == HOGAN_SCAN_SKIP ? "skipped" : "ran", (uintmax_t)sc->closed_objects,
		       (uintmax_t)sc->closed_bytes, r == HOGAN_SCAN_SKIP ? "within" : "over",
		       (uintmax_t)sc->cap_objects, (uintmax_t)sc->live_target,
		       (uintmax_t)sc->cap_disk) > 0);
	}
	if (s != NULL)
		AN(snprintf(why, len, "%s", s) > 0);
	return r;
}

static void *hogan_loader(struct worker *wrk, void *priv)
{
	struct hogan_sc	     *sc;
	struct hogan_meta     mbuf;
	rocksdb_iterator_t   *it, *fit;
	enum hogan_rec_check  chk;
	const char	     *v, *fv;
	size_t		      vl, fvl;
	vtim_real	      t_now;
	vtim_mono	      t_start, t_scanned = 0, t_end;
	uint64_t	      id, fid = 0, restored = 0, skipped = 0, moved = 0, cut, capped;
	rocksdb_writebatch_t *delete_wb;
	unsigned	      ndeleted = 0;
	int		      have_f, cleared = 0, delete_failed = 0, scan_failed = 0;
	int		      m, one;
	unsigned	      scan;
	char		      ckey[8], why[256];

	CHECK_OBJ_NOTNULL(wrk, WORKER_MAGIC);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);

	t_start = VTIM_mono();
	t_now = VTIM_real();
	delete_wb = rocksdb_writebatch_create();

	/* The oldest go in one range delete per column family, rather than
	 * being restored and nuked one by one. From 0, so that records with
	 * no meta record below the first one go too. */
	scan = hogan_load_scan_why(sc, why, sizeof why);
	sc->stats->g_restore_scan = scan;
	cut = capped = 0;
	if (scan != HOGAN_SCAN_OFF && scan != HOGAN_SCAN_SKIP)
		cut = hogan_load_cut(sc, t_now, &capped);
	if (sc->tag_load_failed) {
		rocksdb_writebatch_destroy(delete_wb);
		goto loader_done;
	}
	if (cut > 0) {
		if (hogan_db_clear(sc, 0, cut, "over objects= or disk=")) {
			HSTAT_ADD(sc, c_restore_capped, capped);
			fprintf(stderr,
			    "hogan: dropped the %ju oldest objects "
			    "to fit objects=%ju and disk=%ju (0 is off)\n",
			    (uintmax_t)capped, (uintmax_t)sc->cap_objects, (uintmax_t)sc->cap_disk);
		} else {
			sc->tag_load_failed = 1;
			rocksdb_writebatch_destroy(delete_wb);
			goto loader_done;
		}
	}
	t_scanned = VTIM_mono();
	hogan_key(cut, ckey);

	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_meta);
	fit = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_fixed);
	rocksdb_iter_seek(fit, ckey, sizeof ckey);
	have_f = hogan_iter_id(fit, &fid);
	if (!have_f && !hogan_load_iter_ok(sc, fit, "fixed"))
		scan_failed = 1;
	for (rocksdb_iter_seek(it, ckey, sizeof ckey); hogan_iter_id(it, &id);
	    rocksdb_iter_next(it)) {
		if (scan_failed)
			break;
#ifdef HOGAN_DEBUG
		if (restored + skipped > 0)
			hogan_test_load_gate(sc->test_load_gate);
#endif
		/* Counted, so c_restore_skip says how much was cleared. */
		if (cleared) {
			skipped++;
			continue;
		}
		v = rocksdb_iter_value(it, &vl);
		chk = hogan_meta_check(v, vl, &mbuf);
		/* Ids only grow, so a database written in another format
		 * has all its records below this run's and the first one
		 * is enough to tell. The rest of the range goes in one
		 * batch rather than one write per object. */
		if (chk == HRC_FORMAT) {
			if (!hogan_db_clear(sc, id, sc->load_hi, "records in another format")) {
				sc->tag_load_failed = 1;
				delete_failed = 1;
				break;
			}
			cleared = 1;
			skipped++;
			continue;
		}
		/* A fixed record below id has lost its meta record. */
		while (have_f && fid < id) {
			if (!hogan_load_delete_add(sc, &delete_wb, &ndeleted, fid)) {
				delete_failed = 1;
				break;
			}
			rocksdb_iter_next(fit);
			have_f = hogan_iter_id(fit, &fid);
			if (!have_f && !hogan_load_iter_ok(sc, fit, "fixed")) {
				scan_failed = 1;
				break;
			}
		}
		if (delete_failed || scan_failed)
			break;
		fv = NULL;
		fvl = 0;
		if (have_f && fid == id)
			fv = rocksdb_iter_value(fit, &fvl);
		one = hogan_restore_one(
		    wrk, sc, id, chk == HRC_OK ? &mbuf : NULL, fv, fvl, t_now, &m);
		if (one) {
			restored++;
			moved += m;
		} else
			skipped++;
		if (!one && !hogan_load_delete_add(sc, &delete_wb, &ndeleted, id)) {
			delete_failed = 1;
			break;
		}
		/* Only now: fv points into the iterator. */
		if (fv != NULL) {
			rocksdb_iter_next(fit);
			have_f = hogan_iter_id(fit, &fid);
			if (!have_f && !hogan_load_iter_ok(sc, fit, "fixed")) {
				scan_failed = 1;
				break;
			}
		}
	}
	if (!hogan_load_iter_ok(sc, it, "meta"))
		scan_failed = 1;
	/* Fixed records above the last meta record have lost theirs too. */
	if (!cleared && !delete_failed && !scan_failed) {
		while (have_f) {
			if (!hogan_load_delete_add(sc, &delete_wb, &ndeleted, fid)) {
				delete_failed = 1;
				break;
			}
			rocksdb_iter_next(fit);
			have_f = hogan_iter_id(fit, &fid);
			if (!have_f && !hogan_load_iter_ok(sc, fit, "fixed")) {
				scan_failed = 1;
				break;
			}
		}
	}
	if (!scan_failed && !hogan_load_iter_ok(sc, fit, "fixed"))
		scan_failed = 1;
	if (!delete_failed && !scan_failed && !hogan_load_delete_flush(sc, &delete_wb, &ndeleted))
		delete_failed = 1;
	if (fit != NULL)
		rocksdb_iter_destroy(fit);
	if (it != NULL)
		rocksdb_iter_destroy(it);
	rocksdb_writebatch_destroy(delete_wb);

loader_done:
	/* What it could not read or delete stays on disk for the next start
	 * to trip over again. */
	if (sc->tag_load_failed)
		hogan_unclean(sc, "the loader could not read or clean the store");
	/* load_ban may be retired once BAN_Compile() lets go of the ban
	 * list. */
	sc->load_ban = NULL;
	Pool_Sumstat(wrk);
	/* c_restored is also the test harness's startup completion signal. */
	HSTAT_ADD(sc, c_restore_newest, moved);
	HSTAT_ADD(sc, c_restore_skip, skipped);
	HSTAT_ADD(sc, c_restored, restored);
	/* After the counts above: an external driver takes 1 to mean they
	 * are final, which c_restored alone cannot say for an empty store.
	 * The gauge starts at 0 because the statistics are visible from the
	 * moment they are allocated, before anything could be set in them. */
	__atomic_store_n(&sc->stats->g_loaded, 1, __ATOMIC_RELEASE);
	/* The two parts add up to the total. A load given up in the cap scan
	 * spent all of its time there. */
	t_end = VTIM_mono();
	if (t_scanned == 0)
		t_scanned = t_end;
	fprintf(stderr,
	    "hogan: restored %ju objects (%ju moved to the newest "
	    "ban), skipped %ju, in %.3f s: %.3f s cap scan, %.3f s loading; "
	    "cap scan %s\n",
	    (uintmax_t)restored, (uintmax_t)moved, (uintmax_t)skipped, t_end - t_start,
	    t_scanned - t_start, t_end - t_scanned, why);
	return NULL;
}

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
	fd = openat(sc->dir_fd, HOGAN_MARKER_NEW, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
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
	if (e == 0 && renameat(sc->dir_fd, HOGAN_MARKER_NEW, sc->dir_fd, HOGAN_MARKER) != 0)
		e = errno;
	if (e == 0 && fsync(sc->dir_fd) != 0)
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
	fd = openat(sc->dir_fd, HOGAN_MARKER, O_RDONLY | O_CLOEXEC);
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

/* With tag_order_mtx held, before n more ids are issued. */
static void hogan_id_promise_locked(struct hogan_sc *sc, uint64_t n)
{
	uint64_t want;
	int	 e = 0;

	if (sc->id_promised - sc->next_id >= n)
		return;
	want = hogan_id_bound(hogan_id_bound(sc->next_id, n), HOGAN_ID_PROMISE);
	PTOK(pthread_mutex_lock(&sc->marker_mtx));
	if (!sc->marker_gone)
		e = hogan_marker_write(sc, want);
	PTOK(pthread_mutex_unlock(&sc->marker_mtx));
	sc->id_promised = want;
	if (e != 0)
		fprintf(stderr,
		    "hogan: cannot raise the id bound in %s/%s: "
		    "%s; if the store is emptied after a crash, object ids "
		    "may repeat\n",
		    sc->path, HOGAN_MARKER, strerror(e));
}

/* Something this run wrote may not be on disk: the marker must stay, and
 * the next start empties the store. After a clean stop has removed the
 * marker, the writes left are each synchronous (wopt_sync), so only a
 * failed one gets here; it puts the marker back. */
static void hogan_unclean(struct hogan_sc *sc, const char *why)
{
	int first, gone, e = 0;

	PTOK(pthread_mutex_lock(&sc->marker_mtx));
	first = !sc->unclean;
	sc->unclean = 1;
	gone = sc->marker_gone;
	if (gone) {
		e = hogan_marker_write(sc, sc->id_promised);
		if (e == 0)
			sc->marker_gone = 0;
	}
	PTOK(pthread_mutex_unlock(&sc->marker_mtx));
	sc->stats->g_unclean = 1;
	if (first)
		fprintf(stderr, "hogan: %s; the next start empties the store\n", why);
	if (e != 0)
		fprintf(stderr,
		    "hogan: cannot put back %s/%s: %s; the next "
		    "start may restore a store that lacks this write\n",
		    sc->path, HOGAN_MARKER, strerror(e));
}

/* hogan_close(), once nothing is left to write but what Vinyl frees
 * later. */
static void hogan_marker_remove(struct hogan_sc *sc)
{
	int e = 0, unclean;

	PTOK(pthread_mutex_lock(&sc->marker_mtx));
	unclean = sc->unclean;
	if (!unclean) {
		if (unlinkat(sc->dir_fd, HOGAN_MARKER, 0) != 0)
			e = errno;
		/* If this is lost the next start empties a good store, which
		 * is safe. */
		else if (fsync(sc->dir_fd) != 0)
			e = errno;
		sc->marker_gone = 1;
	}
	PTOK(pthread_mutex_unlock(&sc->marker_mtx));
	if (unclean)
		fprintf(stderr,
		    "hogan: stopped, but not cleanly; the next "
		    "start empties the store\n");
	else if (e != 0)
		fprintf(stderr,
		    "hogan: stopped cleanly, but removing %s/%s: "
		    "%s\n",
		    sc->path, HOGAN_MARKER, strerror(e));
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

/* Reads one number and the text after it, which must follow at once. */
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

/* In hogan_store_open(), when the marker was not there. */
static void hogan_closed_read(struct hogan_sc *sc)
{
	static const char head[] = "hogan store stopped cleanly; sequence ";
	char		  buf[160];
	const char	 *p;
	ssize_t		  n;
	int		  fd;

	fd = openat(sc->dir_fd, HOGAN_CLOSED, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		sc->closed_state = errno == ENOENT ? HOGAN_CLOSED_NONE : HOGAN_CLOSED_BAD;
		return;
	}
	n = read(fd, buf, sizeof buf - 1);
	AZ(close(fd));
	sc->closed_state = HOGAN_CLOSED_BAD;
	if (n <= 0)
		return;
	buf[n] = '\0';
	if ((size_t)n != strlen(buf) || strncmp(buf, head, sizeof head - 1))
		return;
	p = buf + sizeof head - 1;
	if (hogan_closed_num(&p, &sc->closed_seq, "; objects ") &&
	    hogan_closed_num(&p, &sc->closed_objects, "; bytes ") &&
	    hogan_closed_num(&p, &sc->closed_bytes, "\n") && *p == '\0')
		sc->closed_state = HOGAN_CLOSED_OK;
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

	PTOK(pthread_mutex_lock(&sc->marker_mtx));
	unclean = sc->unclean;
	PTOK(pthread_mutex_unlock(&sc->marker_mtx));
	if (unclean)
		return;
	l = snprintf(buf, sizeof buf, HOGAN_CLOSED_FMT,
	    (uintmax_t)rocksdb_get_latest_sequence_number(sc->db),
	    (uintmax_t)__atomic_load_n(&sc->rec_objects, __ATOMIC_RELAXED),
	    (uintmax_t)__atomic_load_n(&sc->rec_bytes, __ATOMIC_RELAXED));
	assert(l > 0 && (size_t)l < sizeof buf);
	fd = openat(sc->dir_fd, HOGAN_CLOSED_NEW, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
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
		if (e == 0 && renameat(sc->dir_fd, HOGAN_CLOSED_NEW, sc->dir_fd, HOGAN_CLOSED) != 0)
			e = errno;
		if (e == 0 && fsync(sc->dir_fd) != 0)
			e = errno;
	}
	if (e != 0)
		fprintf(stderr,
		    "hogan: writing %s/%s: %s; the next start with "
		    "objects= or disk= runs the capacity scan\n",
		    sc->path, HOGAN_CLOSED, strerror(e));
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

	l = strlen(sc->path) + sizeof "/" HOGAN_WIPED "XXXXXX";
	sub = malloc(l);
	AN(sub);
	AN(snprintf(sub, l, "%s/%sXXXXXX", sc->path, HOGAN_WIPED) > 0);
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
		dir = opendir(sc->path);
		if (dir == NULL) {
			fprintf(stderr, "hogan: opendir(%s): %s\n", sc->path, strerror(errno));
			WRONG("hogan: cannot empty the store");
		}
		/* An error reading the directory must not pass for its end:
		 * the old store would then be opened as it is. */
		for (errno = 0; (de = readdir(dir)) != NULL; errno = 0) {
			if (!hogan_wipe_moves(de->d_name))
				continue;
			if (fstatat(sc->dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
				if (errno == ENOENT)
					continue;
				fprintf(stderr, "hogan: stat %s/%s: %s\n", sc->path, de->d_name,
				    strerror(errno));
				WRONG("hogan: cannot empty the store");
			}
			if (S_ISDIR(st.st_mode))
				continue;
			if (renameat(sc->dir_fd, de->d_name, sfd, de->d_name) != 0) {
				fprintf(stderr, "hogan: moving %s/%s to %s: %s\n", sc->path,
				    de->d_name, sub, strerror(errno));
				WRONG("hogan: cannot empty the store");
			}
			moved++;
		}
		if (errno != 0) {
			fprintf(stderr, "hogan: reading %s: %s\n", sc->path, strerror(errno));
			WRONG("hogan: cannot empty the store");
		}
		AZ(closedir(dir));
		n += moved;
	} while (moved > 0);
	/* Not fatal: the marker stays until a clean stop, so a start after
	 * moves that were lost empties the store again. */
	if (fsync(sfd) != 0 || fsync(sc->dir_fd) != 0)
		fprintf(
		    stderr, "hogan: syncing %s after emptying it: %s\n", sc->path, strerror(errno));
	AZ(close(sfd));
	free(sub);
	return n;
}

/* Calls f for each directory of moved files, with its descriptor. */
static void hogan_wipe_each(struct hogan_sc *sc, void (*f)(struct hogan_sc *, int, const char *))
{
	struct dirent *de;
	struct stat    st;
	DIR	      *dir;
	int	       fd;

	dir = opendir(sc->path);
	if (dir == NULL)
		return;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, HOGAN_WIPED, strlen(HOGAN_WIPED)) ||
		    fstatat(sc->dir_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISDIR(st.st_mode))
			continue;
		fd = openat(sc->dir_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd < 0)
			continue;
		f(sc, fd, de->d_name);
		/* f closes fd. */
		if (__atomic_load_n(&sc->wiper_stop, __ATOMIC_ACQUIRE))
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
		sc->wipe_files++;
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
		if (__atomic_load_n(&sc->wiper_stop, __ATOMIC_ACQUIRE))
			break;
		if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || S_ISDIR(st.st_mode))
			continue;
		if (unlinkat(fd, de->d_name, 0) != 0) {
			fprintf(stderr, "hogan: deleting %s/%s/%s: %s\n", sc->path, name,
			    de->d_name, strerror(errno));
			continue;
		}
		if (sc->wipe_files > 0)
			sc->stats->g_wipe_files = --sc->wipe_files;
	}
	AZ(closedir(dir));
	/* Fails while files remain, after a stop or an error: the next
	 * start carries on. */
	(void)unlinkat(sc->dir_fd, name, AT_REMOVEDIR);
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
	files = sc->wipe_files;
	hogan_wipe_each(sc, hogan_wipe_dir);
	fprintf(stderr,
	    "hogan: deleted %ju of %ju files of an emptied store "
	    "in %.3f s\n",
	    (uintmax_t)(files - sc->wipe_files), (uintmax_t)files, VTIM_mono() - t0);
	return NULL;
}

/* In hogan_open(), before RocksDB opens the directory. */
static void hogan_store_open(struct hogan_sc *sc)
{
	vtim_mono t0;
	uint64_t  below;
	unsigned  n;
	int	  marker;

	sc->dir_fd = open(sc->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sc->dir_fd < 0) {
		fprintf(stderr, "hogan: open(%s): %s\n", sc->path, strerror(errno));
		WRONG("hogan: cannot open the database directory");
	}
	/* RocksDB's own lock is taken only at its open, after a wipe would
	 * have moved the files of another child still using them. */
	if (flock(sc->dir_fd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "hogan: %s is in use by another process: %s\n", sc->path,
		    strerror(errno));
		WRONG("hogan: the database directory is in use");
	}
	PTOK(pthread_mutex_init(&sc->marker_mtx, NULL));
	marker = hogan_marker_read(sc, &below);
	if (marker)
		sc->closed_state = HOGAN_CLOSED_UNCLEAN;
	else
		hogan_closed_read(sc);
	if (unlinkat(sc->dir_fd, HOGAN_CLOSED, 0) != 0 && errno != ENOENT)
		fprintf(
		    stderr, "hogan: removing %s/%s: %s\n", sc->path, HOGAN_CLOSED, strerror(errno));
	if (marker
#ifdef HOGAN_DEBUG
	    && !sc->test_restore_unclean
#endif
	) {
		t0 = VTIM_mono();
		n = hogan_wipe_move(sc);
		sc->wiped = 1;
		sc->wipe_next_id = below;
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
			    sc->path, HOGAN_MARKER);
	}
	hogan_wipe_each(sc, hogan_wipe_count_dir);
	sc->stats->g_wipe_files = sc->wipe_files;
	if (sc->wipe_files > 0) {
		PTOK(pthread_create(&sc->wiper, NULL, hogan_wiper, sc));
		sc->wiper_started = 1;
	}
}

/*--------------------------------------------------------------------
 * Opening RocksDB, in the cache process: its background threads would not
 * survive the fork from the manager.
 */

/* Without a bound RocksDB keeps every table and blob file it has opened
 * open, and BlobDB writes a blob file per memtable flush, so a cache keeps
 * about its body bytes divided by memtable= of them: 801 blob files and 256
 * SSTs at 3M objects and 128m. Once the process runs out of descriptors the
 * next file RocksDB opens fails, and when that is a new WAL, RocksDB takes
 * no more writes until it is reopened. max_open_files bounds the table
 * cache, which holds the open blob files too. Hogan raises the soft limit
 * to the hard one and gives RocksDB's table cache half of it, less what
 * RocksDB keeps open outside that cache: the WAL, MANIFEST and LOG, and the
 * files a flush or compaction writes. The other half is Vinyl's, for its
 * sockets.
 *
 * Fewer, larger blob files would need a larger memtable, which is RAM
 * outside the cache size, or blob_file_starting_level, which writes every
 * body a second time; past the bound RocksDB only reopens a file now and
 * then. */
#define HOGAN_FD_UNCACHED 64
/* Below this many cached files a few GB of bodies already reopen files. */
#define HOGAN_FD_LOW 1024

static void hogan_open_files(struct hogan_sc *sc)
{
	struct rlimit  rl;
	rlim_t	       was, m;
	DIR	      *dir;
	struct dirent *de;
	size_t	       l;
	unsigned       files = 0;
	int	       e = 0;

	AZ(getrlimit(RLIMIT_NOFILE, &rl));
	was = rl.rlim_cur;
#ifdef HOGAN_DEBUG
	if (sc->test_nofile > 0) {
		rl.rlim_cur = sc->test_nofile;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
			e = errno;
	} else
#endif
	    if (rl.rlim_cur < rl.rlim_max) {
		rl.rlim_cur = rl.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
			e = errno;
	}
	if (e != 0)
		rl.rlim_cur = was;

	m = rl.rlim_cur / 2;
	m = m > HOGAN_FD_UNCACHED ? m - HOGAN_FD_UNCACHED : 0;
	/* RocksDB's own floor. */
	if (m < 20)
		m = 20;
	if (m > INT_MAX)
		m = INT_MAX;
	sc->max_open_files = (int)m;

	dir = opendir(sc->path);
	if (dir != NULL) {
		while ((de = readdir(dir)) != NULL) {
			l = strlen(de->d_name);
			if ((l > 4 && !strcmp(de->d_name + l - 4, ".sst")) ||
			    (l > 5 && !strcmp(de->d_name + l - 5, ".blob")))
				files++;
		}
		AZ(closedir(dir));
	}

	fprintf(stderr,
	    "hogan: open file limit %ju (was %ju), RocksDB keeps "
	    "up to %d table and blob files open, about %ju GB of bodies at "
	    "memtable=%zu; %u such files now\n",
	    (uintmax_t)rl.rlim_cur, (uintmax_t)was, sc->max_open_files,
	    (uintmax_t)((m * sc->memtable) >> 30), sc->memtable, files);
	if (e != 0)
		fprintf(stderr,
		    "hogan: warning: cannot raise the open file "
		    "limit to %ju: %s\n",
		    (uintmax_t)rl.rlim_max, strerror(e));
	if (sc->max_open_files < HOGAN_FD_LOW)
		fprintf(stderr,
		    "hogan: warning: open file limit %ju is low "
		    "for memtable=%zu: past %d files, reads reopen them; raise "
		    "it (ulimit -n) or memtable=\n",
		    (uintmax_t)rl.rlim_cur, sc->memtable, sc->max_open_files);
	if (files > (unsigned)sc->max_open_files)
		fprintf(stderr,
		    "hogan: warning: %u table and blob files, more "
		    "than the %d RocksDB may keep open: reads reopen files; "
		    "raise the open file limit (ulimit -n)\n",
		    files, sc->max_open_files);
}

/* RocksDB refuses to open with direct I/O on a filesystem without O_DIRECT,
 * and its message does not say which of hogan's options asked for it.
 * Matching its text can break with a RocksDB upgrade; the hint is then
 * left out, which is better than a wrong one. */
static void hogan_open_error(const struct hogan_sc *sc, const char *err)
{
	int    both = sc->direct_reads && sc->direct_writes;
	size_t l;

	if ((!sc->direct_reads && !sc->direct_writes) || strstr(err, "Direct I/O") == NULL) {
		fprintf(stderr, "hogan: rocksdb_open(%s): %s\n", sc->path, err);
		return;
	}
	l = strlen(err);
	if (l > 0 && err[l - 1] == '.')
		l--;
	fprintf(stderr,
	    "hogan: rocksdb_open(%s): %.*s (%s: this filesystem "
	    "needs %s)\n",
	    sc->path, (int)l, err,
	    both		   ? "direct_reads=1, direct_writes=1"
		: sc->direct_reads ? "direct_reads=1"
				   : "direct_writes=1",
	    both		   ? "direct_reads=0,direct_writes=0"
		: sc->direct_reads ? "direct_reads=0"
				   : "direct_writes=0");
}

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

	return sc->memtable / sc->small_memtable_div;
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

extern char **environ;

/* Experimental: RocksDB settings no storage option reaches, read from
 * HOGAN_X_* in the environment (docs/experiments.md). Unset or empty
 * leaves the setting as it is. The values are not checked. */
static long hogan_x(const char *name, long dflt)
{
	const char *v;

	v = getenv(name);
	if (v == NULL || *v == '\0')
		return dflt;
	return strtol(v, NULL, 0);
}

static void hogan_db_open(struct hogan_sc *sc)
{
	const char		*cf_names[5] = {"default", "meta", "fixed", "body", "tag_gen"};
	const rocksdb_options_t *cf_opts[5];
	rocksdb_column_family_handle_t *cfh[5];
	rocksdb_iterator_t	       *it;
	const char		       *k, *v;
	size_t				kl, vl;
	char			       *err = NULL, mkey[8];
	char			      **xe;
	uint64_t			mark = 0, history_floor = 0, history_max = 0;
	int				have_floor = 0, have_high = 0;
	size_t				logsz, small;
	unsigned			u;
	int				i;

	sc->cache = rocksdb_cache_create_lru(sc->blockcache);
	sc->bbto = rocksdb_block_based_options_create();
	rocksdb_block_based_options_set_block_cache(sc->bbto, sc->cache);
	rocksdb_block_based_options_set_cache_index_and_filter_blocks(sc->bbto, 1);
	if (sc->sst_index == 2)
		rocksdb_block_based_options_set_index_type(
		    sc->bbto, rocksdb_block_based_table_index_type_two_level_index_search);
	if (sc->read_filter > 0)
		rocksdb_block_based_options_set_filter_policy(
		    sc->bbto, rocksdb_filterpolicy_create_bloom_full(sc->read_filter));
	if (sc->read_pin_l0)
		rocksdb_block_based_options_set_pin_l0_filter_and_index_blocks_in_cache(
		    sc->bbto, 1);

	sc->dbopt = rocksdb_options_create();
	rocksdb_options_set_create_if_missing(sc->dbopt, 1);
	rocksdb_options_set_create_missing_column_families(sc->dbopt, 1);
	rocksdb_options_increase_parallelism(sc->dbopt, 4);
	rocksdb_options_set_max_background_jobs(sc->dbopt, 4);
	/* Setting only one of the two would drop the other to 1
	 * (GetBGJobLimits()); three compactions is what four jobs give. */
	rocksdb_options_set_max_background_flushes(sc->dbopt, (int)sc->flush_threads);
	rocksdb_options_set_max_background_compactions(sc->dbopt, 3);
	if (hogan_x("HOGAN_X_BYTES_PER_SYNC", 0) > 0)
		rocksdb_options_set_bytes_per_sync(
		    sc->dbopt, (uint64_t)hogan_x("HOGAN_X_BYTES_PER_SYNC", 0));
	if (hogan_x("HOGAN_X_FILE_BUFFER", 0) > 0)
		rocksdb_options_set_writable_file_max_buffer_size(
		    sc->dbopt, (uint64_t)hogan_x("HOGAN_X_FILE_BUFFER", 0));
	rocksdb_options_set_enable_pipelined_write(
	    sc->dbopt, (unsigned char)hogan_x("HOGAN_X_PIPELINED", 1));
	rocksdb_options_set_max_total_wal_size(sc->dbopt, 4 * sc->memtable);
	rocksdb_options_set_max_open_files(sc->dbopt, sc->max_open_files);
	rocksdb_options_set_block_based_table_factory(sc->dbopt, sc->bbto);
	/* Most reads of a live object find its key in the last level, so a
	 * filter there would only cost RAM. The filters that matter are those
	 * of the newer files, which hold a small share of the keys. */
	if (sc->read_filter > 0)
		rocksdb_options_set_optimize_filters_for_hits(sc->dbopt, 1);
	/* DB-wide: rocksdb_open_column_families() takes it from dbopt. Set
	 * before meta and body are copied so their options agree. */
	rocksdb_options_set_use_direct_reads(sc->dbopt, (unsigned char)sc->direct_reads);
	rocksdb_options_set_use_direct_io_for_flush_and_compaction(
	    sc->dbopt, (unsigned char)sc->direct_writes);
	/* The LOG keeps four files, enough for an hour or more of flush
	 * and compaction records under load. */
	if (sc->cap_disk > 0) {
		logsz = hogan_logsz(sc->cap_disk);
		rocksdb_options_set_max_log_file_size(sc->dbopt, logsz);
		rocksdb_options_set_keep_log_file_num(sc->dbopt, 4);
		rocksdb_options_set_max_manifest_file_size(sc->dbopt, logsz);
	}

	/* Metadata gets separate buffers so fixed-record reads and TTL rewrites
	 * do not need to traverse the body's BlobDB records. */
	/* RocksDB's own 64M write buffer for the default family, which holds
	 * a few small keys: with wal=1 "WAL Full" flushes keep it small. With
	 * wal=0 nothing does, and a purge's floor and high-water keys, written
	 * each time, would fill it to 64M over hours. */
	if (!sc->wal) {
		sc->defaultopt = rocksdb_options_create_copy(sc->dbopt);
		rocksdb_options_set_write_buffer_size(sc->defaultopt, sc->memtable / 8);
		rocksdb_options_set_max_write_buffer_number(sc->defaultopt, 2);
	}

	small = hogan_small_memtable(sc);

	sc->metaopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->metaopt, small);
	rocksdb_options_set_max_write_buffer_number(sc->metaopt, 2);

	sc->fixedopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->fixedopt, small);
	rocksdb_options_set_max_write_buffer_number(sc->fixedopt, 2);
	if (sc->sst_index == 1) {
		rocksdb_block_based_table_options_t *fixed_bbto;

		/* Other metadata families share fixedopt, so only fixed gets this
		 * factory. Both factories draw from the same block cache. */
		fixed_bbto = rocksdb_block_based_options_create();
		rocksdb_block_based_options_set_block_cache(fixed_bbto, sc->cache);
		rocksdb_block_based_options_set_cache_index_and_filter_blocks(fixed_bbto, 1);
		rocksdb_block_based_options_set_index_type(
		    fixed_bbto, rocksdb_block_based_table_index_type_two_level_index_search);
		if (sc->read_filter > 0)
			rocksdb_block_based_options_set_filter_policy(
			    fixed_bbto, rocksdb_filterpolicy_create_bloom_full(sc->read_filter));
		if (sc->read_pin_l0)
			rocksdb_block_based_options_set_pin_l0_filter_and_index_blocks_in_cache(
			    fixed_bbto, 1);
		sc->fixedcfopt = rocksdb_options_create_copy(sc->fixedopt);
		rocksdb_options_set_block_based_table_factory(sc->fixedcfopt, fixed_bbto);
		rocksdb_block_based_options_destroy(fixed_bbto);
	}

	sc->bodyopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->bodyopt, sc->memtable);
	rocksdb_options_set_max_write_buffer_number(sc->bodyopt, (int)sc->body_memtables);
	if (hogan_x("HOGAN_X_BODY_MERGE", 0) > 0)
		rocksdb_options_set_min_write_buffer_number_to_merge(
		    sc->bodyopt, (int)hogan_x("HOGAN_X_BODY_MERGE", 0));
	if (hogan_x("HOGAN_X_BODY_TARGET_FILE", 0) > 0)
		rocksdb_options_set_target_file_size_base(
		    sc->bodyopt, (uint64_t)hogan_x("HOGAN_X_BODY_TARGET_FILE", 0));
	if (hogan_x("HOGAN_X_BODY_L0_TRIGGER", 0) > 0)
		rocksdb_options_set_level0_file_num_compaction_trigger(
		    sc->bodyopt, (int)hogan_x("HOGAN_X_BODY_L0_TRIGGER", 0));
	if (hogan_x("HOGAN_X_BLOB_FILE_BUFFER", 0) > 0)
		rocksdb_options_set_blob_file_writable_file_max_buffer_size(
		    sc->bodyopt, (uint64_t)hogan_x("HOGAN_X_BLOB_FILE_BUFFER", 0));
	rocksdb_options_set_enable_blob_files(sc->bodyopt, 1);
	rocksdb_options_set_min_blob_size(sc->bodyopt, sc->min_blob);
	rocksdb_options_set_blob_file_size(
	    sc->bodyopt, (uint64_t)hogan_x("HOGAN_X_BLOB_FILE_SIZE", 256 << 20));
	rocksdb_options_set_blob_compression_type(sc->bodyopt, rocksdb_no_compression);
	rocksdb_options_set_enable_blob_gc(sc->bodyopt, (unsigned char)sc->blob_gc);
	rocksdb_options_set_blob_gc_age_cutoff(sc->bodyopt, sc->gc_cutoff);
	rocksdb_options_set_blob_gc_force_threshold(sc->bodyopt, 0.5);

	cf_opts[0] = sc->defaultopt != NULL ? sc->defaultopt : sc->dbopt;
	cf_opts[1] = sc->metaopt;
	cf_opts[2] = sc->fixedcfopt != NULL ? sc->fixedcfopt : sc->fixedopt;
	cf_opts[3] = sc->bodyopt;
	cf_opts[4] = sc->fixedopt;

	/* RocksDB refuses to open a database without naming every column
	 * family it has, so a database holding a family this build does not
	 * name, written by an older or a newer build, is refused here. */
	sc->db = rocksdb_open_column_families(sc->dbopt, sc->path, 5, cf_names, cf_opts, cfh, &err);
	if (err != NULL) {
		hogan_open_error(sc, err);
		WRONG("hogan: cannot open RocksDB");
	}
	/* The command line shows the experimental options; the environment
	 * is in no evidence unless it is logged. */
	for (xe = environ; *xe != NULL; xe++)
		if (!strncmp(*xe, "HOGAN_X_", 8))
			fprintf(stderr, "hogan: experimental setting %s\n", *xe);
	if (sc->wal_sync_once) {
		/* RocksDB fsyncs the log directory before every flush until one
		 * sync of the current log has marked it synced
		 * (DBImpl::SyncWalImpl(), DBImpl::MarkLogsSynced()); with wal=0
		 * nothing else ever does, and the log never rolls. */
		AZ(sc->wal);
		rocksdb_flush_wal(sc->db, 1, &err);
		if (err != NULL)
			WRONG("hogan: cannot sync the empty log");
	}
	/* A store that names none of these runs on the defaults, which the
	 * command line does not show, and the sync at open leaves no trace
	 * in RocksDB's OPTIONS file. */
	fprintf(stderr,
	    "hogan: running with wal=%u wal_sync_once=%u "
	    "flush_threads=%u small_memtable_div=%u body_memtables=%u "
	    "read_filter=%u read_pin_l0=%u\n",
	    sc->wal, sc->wal_sync_once, sc->flush_threads, sc->small_memtable_div,
	    sc->body_memtables, sc->read_filter, sc->read_pin_l0);
	sc->cf_default = cfh[0];
	sc->cf_meta = cfh[1];
	sc->cf_fixed = cfh[2];
	sc->cf_body = cfh[3];
	sc->cf_tag_gen = cfh[4];
	sc->obj_cfs[0] = sc->cf_meta;
	sc->obj_cfs[1] = sc->cf_fixed;
	sc->obj_cfs[2] = sc->cf_body;
	/* Before this run's first write. */
	if (sc->closed_state == HOGAN_CLOSED_OK &&
	    rocksdb_get_latest_sequence_number(sc->db) != sc->closed_seq)
		sc->closed_state = HOGAN_CLOSED_CHANGED;

	sc->wopt = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(sc->wopt, sc->sync);
	if (!sc->wal)
		rocksdb_writeoptions_disable_WAL(sc->wopt, 1);
	sc->wopt_sync = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(sc->wopt_sync, 1);
	sc->ropt = rocksdb_readoptions_create();
	rocksdb_readoptions_set_verify_checksums(sc->ropt, 1);
	/* Read before the loader runs, which checks every record's tags
	 * against it. */
	if (sc->tags_header != NULL) {
		uint64_t cap = sc->tag_history_cap == 0 ? sc->cap_objects : sc->tag_history_cap;

		sc->tag_gen = sc->tag_history_min == 0 ? hg_map_new(cap)
						       : hg_map_new_min(cap, sc->tag_history_min);
		AN(sc->tag_gen);
	}
	v = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_default, hogan_taggen_floor_key,
	    sizeof hogan_taggen_floor_key - 1, &vl, &err);
	if (err != NULL)
		WRONG("hogan: cannot read tag generation floor");
	if (v != NULL) {
		if (vl != 8)
			WRONG("hogan: invalid tag generation floor");
		history_floor = hogan_key_id(v);
		have_floor = 1;
		if (history_floor == UINT64_MAX)
			WRONG("hogan: invalid tag generation floor");
		if (sc->tag_gen != NULL)
			hg_map_set_floor(sc->tag_gen, history_floor);
		rocksdb_free((void *)(uintptr_t)v);
	}
	it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->cf_tag_gen);
	for (rocksdb_iter_seek_to_first(it); rocksdb_iter_valid(it); rocksdb_iter_next(it)) {
		uint64_t	 generation;
		struct hg_digest digest;
		k = rocksdb_iter_key(it, &kl);
		v = rocksdb_iter_value(it, &vl);
		if (kl != sizeof digest || vl != 8)
			WRONG("hogan: invalid tag generation record");
		memcpy(&digest, k, sizeof digest);
		generation = hogan_key_id(v);
		if (generation == 0 || generation == UINT64_MAX || generation <= history_floor)
			WRONG("hogan: invalid retained tag generation");
		if (generation > history_max)
			history_max = generation;
		/* Growing as it loads leaves the map at the size the loaded
		 * history needs. */
		if (sc->tag_gen != NULL &&
		    hg_map_reserve(sc->tag_gen, hg_map_count(sc->tag_gen) + 1) != 0)
			WRONG("hogan: no memory for the tag generation history");
		if (sc->tag_gen != NULL && !hg_map_set(sc->tag_gen, &digest, generation))
			WRONG("hogan: tag generation history exceeds its configured bound");
	}
	rocksdb_iter_get_error(it, &err);
	rocksdb_iter_destroy(it);
	if (err != NULL)
		WRONG("hogan: cannot load tag generation history");

	/* Ids carry on from the id mark, or from the newest record if that
	 * is higher: a database from a build without the mark has none. */
	v = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_default, hogan_idmark_key,
	    sizeof hogan_idmark_key - 1, &vl, &err);
	if (err != NULL) {
		fprintf(stderr, "hogan: reading the id mark: %s\n", err);
		WRONG("hogan: cannot read the id mark");
	}
	if (v != NULL) {
		if (vl != 8)
			WRONG("hogan: invalid object id mark");
		mark = hogan_key_id(v);
		rocksdb_free((void *)(uintptr_t)v);
	}
	sc->next_id = mark;
	v = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_default, hogan_taggen_high_key,
	    sizeof hogan_taggen_high_key - 1, &vl, &err);
	if (err != NULL)
		WRONG("hogan: cannot read tag generation high-water mark");
	if (v != NULL) {
		if (vl != 8)
			WRONG("hogan: invalid tag generation high-water mark");
		sc->tag_gen_high = hogan_key_id(v);
		have_high = 1;
		if (sc->tag_gen_high == 0 || sc->tag_gen_high == UINT64_MAX)
			WRONG("hogan: exhausted tag generation sequence");
		if (sc->tag_gen_high >= sc->next_id)
			sc->next_id = sc->tag_gen_high + 1;
		rocksdb_free((void *)(uintptr_t)v);
	}
	if (have_floor != have_high || sc->tag_gen_high != history_max ||
	    sc->tag_gen_high < history_floor)
		WRONG("hogan: tag history exceeds its durable high-water mark");
	if (history_floor >= sc->next_id)
		sc->next_id = history_floor + 1;
	for (u = 0; u < HOGAN_OBJ_CFS; u++) {
		it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->obj_cfs[u]);
		rocksdb_iter_seek_to_last(it);
		if (rocksdb_iter_valid(it)) {
			k = rocksdb_iter_key(it, &kl);
			if (kl == 8 && hogan_key_id(k) >= sc->next_id) {
				if (hogan_key_id(k) == UINT64_MAX)
					WRONG("hogan: exhausted object id sequence");
				sc->next_id = hogan_key_id(k) + 1;
			}
		}
		rocksdb_iter_get_error(it, &err);
		rocksdb_iter_destroy(it);
		if (err != NULL)
			WRONG("hogan: cannot recover highest object id");
	}
	if (sc->next_id == 0)
		sc->next_id = 1;
	if (sc->wiped && sc->wipe_next_id > sc->next_id)
		sc->next_id = sc->wipe_next_id;
	/* Before hogan's first write of the run. RocksDB has written already,
	 * in opening, but only to replay what was on disk. */
	sc->id_promised = hogan_id_bound(sc->next_id, HOGAN_ID_PROMISE);
	i = hogan_marker_write(sc, sc->id_promised);
	if (i != 0) {
		fprintf(stderr, "hogan: writing %s/%s: %s\n", sc->path, HOGAN_MARKER, strerror(i));
		WRONG("hogan: cannot write the marker");
	}
	/* Written now if the keys are ahead of it: the loader may clear
	 * those records, and without the mark the next start would issue
	 * their ids again. */
	if (mark < sc->next_id) {
		hogan_key(sc->next_id, mkey);
		rocksdb_put_cf(sc->db, sc->wopt, sc->cf_default, hogan_idmark_key,
		    sizeof hogan_idmark_key - 1, mkey, sizeof mkey, &err);
		if (err != NULL) {
			fprintf(stderr, "hogan: writing the id mark: %s\n", err);
			WRONG("hogan: cannot write the id mark");
		}
	}
	sc->load_hi = sc->next_id;
	/* The first save writes the mark a block ahead. */
	sc->id_mark = sc->next_id;
	sc->id_mark_written = sc->next_id;
	/* A header configured after objects were cached cannot retroactively
	 * record tags for those cold objects without reading their bodies.
	 * Reset their recoverability before publishing anything under the new
	 * contract. */
	{
		const char	     *header = sc->tags_header != NULL ? sc->tags_header : "";
		static const char     marker[] = "tags_header";
		rocksdb_writebatch_t *change;
		int		      changed;
		char		      zero[8], high[8];

		v = rocksdb_get_cf(
		    sc->db, sc->ropt, sc->cf_default, marker, sizeof marker - 1, &vl, &err);
		if (err != NULL)
			WRONG("hogan: cannot read tag header configuration");
		changed = v == NULL ? *header != '\0'
				    : vl != strlen(header) || memcmp(v, header, vl) != 0;
		if (v != NULL)
			rocksdb_free((void *)(uintptr_t)v);
		change = rocksdb_writebatch_create();
		if (changed) {
			hogan_key(0, zero);
			hogan_key(sc->load_hi, high);
			for (u = 0; u < HOGAN_OBJ_CFS; u++)
				rocksdb_writebatch_delete_range_cf(
				    change, sc->obj_cfs[u], zero, sizeof zero, high, sizeof high);
		}
		rocksdb_writebatch_put_cf(
		    change, sc->cf_default, marker, sizeof marker - 1, header, strlen(header));
		rocksdb_write(sc->db, sc->wopt, change, &err);
		rocksdb_writebatch_destroy(change);
		if (err != NULL)
			WRONG("hogan: cannot establish tag header configuration");
		if (changed && sc->load_hi > 1 && !sc->wiped)
			fprintf(stderr,
			    "hogan: tag header changed; discarded "
			    "cached records before id %ju\n",
			    (uintmax_t)sc->load_hi);
	}
}

/* What RocksDB is doing in the background, published once a second so a
 * benchmark can line up slow requests with flushes, compactions and write
 * stalls. Each property read takes RocksDB's DB mutex for a moment; no
 * request thread ever waits for this thread. */
static uint64_t hogan_prop(
    const struct hogan_sc *sc, rocksdb_column_family_handle_t *cf, const char *name)
{
	uint64_t v = 0;

	if (cf != NULL)
		(void)rocksdb_property_int_cf(sc->db, cf, name, &v);
	else
		(void)rocksdb_property_int(sc->db, name, &v);
	return v;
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

	dir = opendir(sc->path);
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

	return sc->memtable + sc->body_memtables * sc->memtable + 4 * hogan_small_memtable(sc) +
	    2 * sc->q_cap + 10 * sc->memtable;
}

static uint64_t hogan_tag_reserve_fixed(const struct hogan_sc *sc)
{
	if (sc->tags_header == NULL)
		return 0;
	/* The two history buffers, plus publications that can still enter a
	 * save batch after the last directory scan. */
	return 2 * hogan_small_memtable(sc) + sc->tag_pending_limit;
}

/* Compactions of meta, fixed and tag_gen: a compaction cannot write more
 * than the files it reads, so their live SST bytes bound it. A figure per
 * object would not: the packed tag record in fixed grows with the number
 * of tags. These families keep no values in blob files. */
static uint64_t hogan_reserve(const struct hogan_sc *sc)
{

	return hogan_reserve_job(sc->live_target, sc->gc_cutoff) + hogan_reserve_fixed(sc) +
	    hogan_tag_reserve_fixed(sc) +
	    hogan_prop(sc, sc->cf_meta, "rocksdb.live-sst-files-size") +
	    hogan_prop(sc, sc->cf_fixed, "rocksdb.live-sst-files-size") +
	    hogan_prop(sc, sc->cf_tag_gen, "rocksdb.live-sst-files-size");
}

/* The filesystem itself: disk= says nothing about other files sharing it,
 * or about a disk= lowered across a restart on a filesystem already full.
 * With less free space than one body compaction needs, saves stop and no
 * compaction is asked for, since RocksDB could not finish one. A statvfs()
 * that fails counts as short, like a scan that fails. */
static void hogan_fs_check(struct hogan_sc *sc)
{
	struct statvfs fs;
	uint64_t       avail, need;
	vtim_mono      now;
	int	       shrt;

	need = hogan_reserve_job(sc->live_target, sc->gc_cutoff);
	if (statvfs(sc->path, &fs) != 0) {
		avail = 0;
		shrt = 1;
	} else {
		avail = (uint64_t)fs.f_bavail * fs.f_frsize;
		shrt = avail < need;
	}
	/* At most once a minute, so that free space hovering at the line
	 * does not log every second. */
	now = VTIM_mono();
	if (shrt && !sc->fs_said && (sc->fs_logged == 0 || now - sc->fs_logged >= 60.0)) {
		fprintf(stderr,
		    "hogan: %ju bytes free on the filesystem of "
		    "%s, less than one body compaction needs (%ju): saves "
		    "stop and no compaction is asked for until there is "
		    "more\n",
		    (uintmax_t)avail, sc->path, (uintmax_t)need);
		sc->fs_logged = now;
		sc->fs_said = 1;
	} else if (!shrt && sc->fs_said) {
		fprintf(stderr,
		    "hogan: %ju bytes free on the filesystem of "
		    "%s again\n",
		    (uintmax_t)avail, sc->path);
		sc->fs_said = 0;
	}
	__atomic_store_n(&sc->fs_short, shrt, __ATOMIC_RELAXED);
}

/* Scan the directory and publish it with the reserve. The writer's bytes
 * read before the scan began are in the scan, so they are taken off the
 * running count only once the new figure is published; bytes written
 * during the scan are counted twice for a second. Returns whether saves
 * are stopped.
 *
 * A directory that cannot be read counts as full, so saves stop until a
 * scan succeeds: counting it as empty would never stop them, however full
 * the disk got. g_disk_bytes keeps the last figure read. */
static int hogan_disk_update(struct hogan_sc *sc)
{
	uint64_t w, phys = 0, reserve;
	int	 e;

	w = __atomic_load_n(&sc->disk_written, __ATOMIC_ACQUIRE);
	sc->scan_t = VTIM_mono();
	e = hogan_disk_scan(sc, &phys);
	if (e != 0) {
		if (!sc->scan_failed)
			fprintf(stderr,
			    "hogan: cannot read %s to measure it, "
			    "saves stop until it can be read: %s\n",
			    sc->path, strerror(e));
		sc->scan_failed = 1;
		phys = sc->cap_disk;
	} else if (sc->scan_failed) {
		fprintf(stderr, "hogan: %s can be read again\n", sc->path);
		sc->scan_failed = 0;
	}
	hogan_fs_check(sc);
	reserve = hogan_reserve(sc);
	__atomic_store_n(&sc->disk_reserve, reserve, __ATOMIC_RELAXED);
	__atomic_store_n(&sc->disk_scanned, phys, __ATOMIC_RELEASE);
	__atomic_sub_fetch(&sc->disk_written, w, __ATOMIC_ACQ_REL);
	if (e == 0)
		sc->stats->g_disk_bytes = phys;
	sc->stats->g_disk_reserve = reserve;
	return hogan_disk_full(sc, 0);
}

/* disk=: a flush and full compaction of the body column family, so that
 * deletes free space. RocksDB compacts the body column family only after
 * four flushes, and deletes alone hardly fill a memtable: after a burst of
 * expiries or purges with no new objects, nothing would be compacted, the
 * space would stay taken and saves, once stopped, would not resume.
 *
 * While saves are stopped, the bottommost level is compacted even when the
 * flush left nothing in L0, so that each request runs blob garbage
 * collection over the oldest gc_cutoff= share of blob files: by default
 * RocksDB leaves the bottommost level alone when nothing above it is
 * merged in, and then no blob file is collected and saves stay stopped.
 * Each request deletes the oldest files, so repeated requests reach younger
 * ones. Raising the cutoff to collect everything at once would rewrite up
 * to all live bytes, on a disk that is already short of space.
 *
 * While saves go on, a request is only for deletes with nothing behind
 * them: objects have been deleted since the last request, none has been
 * saved for compact_idle seconds, the last request was at least that long
 * ago, and the directory holds more than live bytes plus the reserve.
 * While objects are being saved, RocksDB's own body compactions free the
 * space. Asking every HOGAN_COMPACT_GAP seconds whenever the directory was
 * over the live target plus the reserve did not work: a full cache under
 * churn sits over that line for good, so each request flushed a small L0
 * file and rewrote the body column family with blob garbage collection
 * every few seconds, the write cost the gc_cutoff= default is there to
 * cut. The line is live bytes, not the live target, because a purge
 * empties the cache without shrinking the directory: in tests, purging 200
 * of 220 objects left 40 MB on disk for 4 MB live, under a live target of
 * 32 MiB plus a 9 MB reserve. These requests are not forced, so one that
 * finds nothing new to merge does nothing.
 *
 * One request at a time, and at least c_gap seconds apart, so they
 * never queue up behind each other. A directory that cannot be read gets
 * no requests, since nothing says whether they would help. A filesystem
 * with less free space than one body compaction needs gets flushes only,
 * since RocksDB could not finish the compaction. */
static void *hogan_compactor(void *priv)
{
	struct hogan_sc		       *sc;
	rocksdb_flushoptions_t	       *fo;
	rocksdb_compactoptions_t       *co, *co_force;
	rocksdb_column_family_handle_t *cfs[5];
	char			       *err = NULL;
	int				want, i;

	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	(void)pthread_setname_np(pthread_self(), "hogan-compact");
	cfs[0] = sc->cf_default;
	cfs[1] = sc->cf_meta;
	cfs[2] = sc->cf_fixed;
	cfs[3] = sc->cf_body;
	cfs[4] = sc->cf_tag_gen;
	fo = rocksdb_flushoptions_create();
	rocksdb_flushoptions_set_wait(fo, 1);
	/* Automatic compactions of the other column families go on. */
	co = rocksdb_compactoptions_create();
	rocksdb_compactoptions_set_exclusive_manual_compaction(co, 0);
	co_force = rocksdb_compactoptions_create();
	rocksdb_compactoptions_set_exclusive_manual_compaction(co_force, 0);
	/* BottommostLevelCompaction::kForceOptimized */
	rocksdb_compactoptions_set_bottommost_level_compaction(co_force, 3);

	PTOK(pthread_mutex_lock(&sc->g_mtx));
	while (!sc->g_stop) {
		if (!sc->c_want) {
			PTOK(pthread_cond_wait(&sc->c_cond, &sc->g_mtx));
			continue;
		}
		want = sc->c_want;
		sc->c_want = 0;
		sc->c_busy = 1;
		PTOK(pthread_mutex_unlock(&sc->g_mtx));
		HSTAT_ADD(sc, c_disk_compact, 1);
		if (want != HC_IDLE)
			HSTAT_ADD(sc, c_disk_compact_stopped, 1);
		/* Every column family: a WAL file goes only once every
		 * memtable with records in it is flushed. Flushing the body
		 * alone left the meta, fixed and default memtables holding
		 * the WAL when no writes came to fill them: 66 MB of it at
		 * disk=768M, with saves stopped for good. */
		for (i = 0; i < 5; i++) {
			rocksdb_flush_cf(sc->db, fo, cfs[i], &err);
			if (err != NULL) {
				fprintf(stderr,
				    "hogan: flush to free space: "
				    "%s\n",
				    err);
				rocksdb_free(err);
				err = NULL;
			}
		}
		if (want != HC_FLUSH)
			rocksdb_compact_range_cf_opt(sc->db, sc->cf_body,
			    want == HC_FORCE ? co_force : co, NULL, 0, NULL, 0);
		PTOK(pthread_mutex_lock(&sc->g_mtx));
		sc->c_busy = 0;
		sc->c_done = VTIM_mono();
		sc->c_forced_judge = want != HC_IDLE;
	}
	PTOK(pthread_mutex_unlock(&sc->g_mtx));
	rocksdb_compactoptions_destroy(co_force);
	rocksdb_compactoptions_destroy(co);
	rocksdb_flushoptions_destroy(fo);
	return NULL;
}

/* Call with g_mtx held. */
static void hogan_compact_maybe(struct hogan_sc *sc, int stopped)
{
	uint64_t  phys, live, del;
	int64_t	  idle_ms;
	vtim_mono now;

	if (sc->cap_disk == 0)
		return;
	if (!stopped) {
		sc->c_gap = HOGAN_COMPACT_GAP;
		sc->c_forced_judge = 0;
	}
	/* The last resort (hogan_allocobj()) nukes only while a compaction
	 * can follow to collect what it leaves: not once saves run again,
	 * however busy the compactor, and not while the directory cannot be
	 * read or the filesystem is too short for a compaction. Otherwise
	 * every refusal would nuke, and the cache would drain for nothing. */
	if (!stopped || sc->scan_failed || sc->fs_short)
		__atomic_store_n(&sc->stuck, 0, __ATOMIC_RELAXED);
	sc->stats->g_disk_compact_gap = (uint64_t)sc->c_gap;
	if (sc->scan_failed || sc->c_want || sc->c_busy)
		return;
	phys = __atomic_load_n(&sc->disk_scanned, __ATOMIC_ACQUIRE);
	/* A forced request that freed less than a memtable will most
	 * likely free as little again: the garbage left is in blob files
	 * younger than the cutoff, and each request rewrote the same live
	 * bodies. Back off, up to HOGAN_COMPACT_GAP_MAX, until a request
	 * frees space or saves resume. */
	if (stopped && sc->c_forced_judge && sc->scan_t > sc->c_done) {
		if (phys + sc->memtable > sc->c_forced_from) {
			sc->c_gap *= 2;
			if (sc->c_gap > HOGAN_COMPACT_GAP_MAX)
				sc->c_gap = HOGAN_COMPACT_GAP_MAX;
		} else
			sc->c_gap = HOGAN_COMPACT_GAP;
		sc->c_forced_judge = 0;
	}
	/* Stuck: kept until saves resume, since the nukes are what will
	 * end the stop. Once they have left about a memtable of garbage,
	 * the next request need not wait out the back-off. */
	if (stopped && !sc->fs_short && sc->c_gap >= HOGAN_COMPACT_STUCK)
		__atomic_store_n(&sc->stuck, 1, __ATOMIC_RELAXED);
	if (__atomic_load_n(&sc->stuck, __ATOMIC_RELAXED) &&
	    __atomic_load_n(&sc->stuck_bytes, __ATOMIC_RELAXED) - sc->c_stuck_seen >= sc->memtable)
		sc->c_gap = HOGAN_COMPACT_GAP;
	sc->stats->g_disk_compact_gap = (uint64_t)sc->c_gap;
	now = VTIM_mono();
	if (now - sc->c_done < sc->c_gap)
		return;
	del = __atomic_load_n(&sc->del_seq, __ATOMIC_RELAXED);
	if (!stopped) {
		if (del == sc->c_del_seen || now - sc->c_done < sc->compact_idle)
			return;
		/* Signed: the writer can store a save time later than the
		 * now read here. */
		idle_ms = (int64_t)(now * 1e3) -
		    (int64_t)__atomic_load_n(&sc->last_save_ms, __ATOMIC_RELAXED);
		if (idle_ms < (int64_t)sc->compact_idle * 1000)
			return;
		live = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		if (phys <= live + __atomic_load_n(&sc->disk_reserve, __ATOMIC_RELAXED))
			return;
	}
	sc->c_del_seen = del;
	sc->c_stuck_seen = __atomic_load_n(&sc->stuck_bytes, __ATOMIC_RELAXED);
	/* With the filesystem too short for a compaction, a flush alone:
	 * it writes little, and it lets RocksDB drop WAL files, which may be
	 * what brings the free space back. */
	sc->c_want = !stopped ? HC_IDLE : sc->fs_short ? HC_FLUSH : HC_FORCE;
	sc->c_forced_from = phys;
	PTOK(pthread_cond_signal(&sc->c_cond));
}

#define HOGAN_BG_ERR_FMT                                                                           \
	"hogan: RocksDB background flushes or compactions failed: "                                \
	"%ju since start, %ju new; writes may be refused until the "                               \
	"child restarts; RocksDB's LOG in %s has the error"

static void *hogan_gauges(void *priv)
{
	struct hogan_sc		       *sc;
	struct timespec			dl;
	rocksdb_column_family_handle_t *cfs[5];
	uint64_t			bg_new, pending, v;
	int				r, stopped = 0;

	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	cfs[0] = sc->cf_default;
	cfs[1] = sc->cf_meta;
	cfs[2] = sc->cf_fixed;
	cfs[3] = sc->cf_body;
	cfs[4] = sc->cf_tag_gen;
	(void)pthread_setname_np(pthread_self(), "hogan-gauges");
	PTOK(pthread_mutex_lock(&sc->g_mtx));
	while (!sc->g_stop) {
		PTOK(pthread_mutex_unlock(&sc->g_mtx));
		if (sc->cap_disk > 0) {
			stopped = hogan_disk_update(sc);
			if (__atomic_exchange_n(&sc->refused, 0, __ATOMIC_RELAXED))
				stopped = 1;
		}
		v = __atomic_load_n(&sc->stats->g_objects, __ATOMIC_RELAXED);
		sc->stats->g_cap_over_objects =
		    sc->cap_objects > 0 && v > sc->cap_objects ? v - sc->cap_objects : 0;
		v = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		sc->stats->g_cap_over_bytes =
		    sc->cap_disk > 0 && v > sc->live_target ? v - sc->live_target : 0;
		/* Running jobs and the stall state are DB-wide; pending
		 * compaction bytes are per column family. */
		sc->stats->g_rocksdb_compactions =
		    hogan_prop(sc, NULL, "rocksdb.num-running-compactions");
		sc->stats->g_rocksdb_flushes = hogan_prop(sc, NULL, "rocksdb.num-running-flushes");
		pending =
		    hogan_prop(sc, sc->cf_default, "rocksdb.estimate-pending-compaction-bytes");
		pending += hogan_prop(sc, sc->cf_meta, "rocksdb.estimate-pending-compaction-bytes");
		pending +=
		    hogan_prop(sc, sc->cf_fixed, "rocksdb.estimate-pending-compaction-bytes");
		pending += hogan_prop(sc, sc->cf_body, "rocksdb.estimate-pending-compaction-bytes");
		pending +=
		    hogan_prop(sc, sc->cf_tag_gen, "rocksdb.estimate-pending-compaction-bytes");
		sc->stats->g_rocksdb_pending_bytes = pending;
		sc->stats->g_rocksdb_write_delayed =
		    hogan_prop(sc, NULL, "rocksdb.actual-delayed-write-rate") != 0;
		sc->stats->g_rocksdb_write_stopped =
		    hogan_prop(sc, NULL, "rocksdb.is-write-stopped") != 0;
		/* The cache is shared; its usage must not be summed per family. */
		sc->stats->g_rocksdb_cache_bytes = rocksdb_cache_get_usage(sc->cache);
		sc->stats->g_rocksdb_cache_pinned_bytes = rocksdb_cache_get_pinned_usage(sc->cache);
		/* Failed flush and compaction jobs since the database was
		 * opened. RocksDB may then refuse every write until it is
		 * reopened, and saves stop with nothing else to show for it.
		 * The figure never goes down, so a rise is logged once: to
		 * stderr, which the manager passes to syslog, where an
		 * operator not watching the VSL will see it, and to the VSL,
		 * where a test can check it. */
		v = hogan_prop(sc, NULL, "rocksdb.background-errors");
		if (v > sc->stats->c_rocksdb_bg_errors) {
			bg_new = v - sc->stats->c_rocksdb_bg_errors;
			fprintf(stderr, HOGAN_BG_ERR_FMT "\n", (uintmax_t)v, (uintmax_t)bg_new,
			    sc->path);
			VSL(SLT_Error, NO_VXID, HOGAN_BG_ERR_FMT, (uintmax_t)v, (uintmax_t)bg_new,
			    sc->path);
			sc->stats->c_rocksdb_bg_errors = v;
		}
		pending = v = 0;
		for (unsigned i = 0; i < 5; i++) {
			pending += hogan_prop(sc, cfs[i], "rocksdb.size-all-mem-tables");
			v += hogan_prop(sc, cfs[i], "rocksdb.estimate-table-readers-mem");
		}
		sc->stats->g_rocksdb_memtable_bytes = pending;
		sc->stats->g_rocksdb_table_reader_bytes = v;
		if (sc->tag_gen != NULL) {
			PTOK(pthread_mutex_lock(&sc->tag_view_mtx));
			sc->stats->g_tag_history_entries = hg_map_count(sc->tag_gen);
			sc->stats->g_tag_history_bytes = hg_map_bytes(sc->tag_gen);
			sc->stats->g_tag_history_floor = hg_map_floor(sc->tag_gen);
			sc->stats->g_tag_history_high = sc->tag_gen_high;
			PTOK(pthread_mutex_unlock(&sc->tag_view_mtx));
		}

		AZ(clock_gettime(CLOCK_MONOTONIC, &dl));
		dl.tv_sec++;
		PTOK(pthread_mutex_lock(&sc->g_mtx));
		hogan_compact_maybe(sc, stopped);
		while (!sc->g_stop) {
			r = pthread_cond_timedwait(&sc->g_cond, &sc->g_mtx, &dl);
			if (r == ETIMEDOUT)
				break;
			PTOK(r);
		}
	}
	PTOK(pthread_mutex_unlock(&sc->g_mtx));
	return NULL;
}

/*--------------------------------------------------------------------
 * Stevedore callbacks
 */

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
	cutoff = cutoff_set ? sc->gc_cutoff : hogan_cutoff_default(sc->memtable, lt);
	return (uint64_t)((double)lt * HOGAN_FULL_RATIO) + hogan_reserve_job(lt, cutoff) +
	    hogan_reserve_fixed(sc) + hogan_tag_reserve_fixed(sc) + hogan_disk_floor(sc->memtable) <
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
	dir = strdup(sc->path);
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
		dst = &sc->read_filter;
		lo = 0;
		hi = 20;
		e = "read_filter must be 0 to 20 (Bloom filter bits per key)";
	} else if (!strncmp(arg, "read_pin_l0=", 12)) {
		v = arg + 12;
		dst = &sc->read_pin_l0;
		lo = 0;
		hi = 1;
		e = "read_pin_l0 must be 0 or 1";
	} else if (!strncmp(arg, "wal_sync_once=", 14)) {
		v = arg + 14;
		dst = &sc->wal_sync_once;
		lo = 0;
		hi = 1;
		e = "wal_sync_once must be 0 or 1";
	} else if (!strncmp(arg, "flush_threads=", 14)) {
		v = arg + 14;
		dst = &sc->flush_threads;
		lo = 1;
		hi = 4;
		e = "flush_threads must be 1 to 4";
	} else if (!strncmp(arg, "small_memtable_div=", 19)) {
		v = arg + 19;
		dst = &sc->small_memtable_div;
		lo = 1;
		hi = 64;
		e = "small_memtable_div must be 1 to 64";
	} else if (!strncmp(arg, "body_memtables=", 15)) {
		/* RocksDB raises 1 to 2 itself; each one more is another
		 * memtable= of RAM outside the RAM size. */
		v = arg + 15;
		dst = &sc->body_memtables;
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

static void v_matchproto_(storage_init_f)
    hogan_init(struct stevedore *parent, int ac, char *const *av)
{
	struct hogan_sc *sc;
	const char	*e, *arg;
	unsigned long	 lu;
	uintmax_t	 u;
	uint64_t	 min, lt, room = 0, have = 0;
	int		 fe;
	double		 d;
	char		*p;
	int		 i, memtable_set = 0, gc_cutoff_set = 0;

	ALLOC_OBJ(sc, HOGAN_SC_MAGIC);
	AN(sc);
	sc->blockcache = 16 << 20;
	sc->linger = 1000;
	sc->blob_gc = 1;
	sc->direct_reads = 1;
	sc->direct_writes = 1;
	sc->wal = HOGAN_WAL_DEFAULT;
	sc->wal_sync_once = 1;
	sc->flush_threads = 2;
	sc->small_memtable_div = 4;
	sc->body_memtables = 3;
	sc->read_filter = 10;
	sc->compact_idle = HOGAN_COMPACT_IDLE;
	sc->c_gap = HOGAN_COMPACT_GAP;
	sc->tag_max_count = 512;
	sc->tag_max_bytes = 16 << 10;
	sc->tag_pending_limit = 16 << 20;
	sc->tag_fetch_limit = 4096;
	sc->walk = HOGAN_WALK_DEFAULT;
	sc->walk_base = HOGAN_WALK_BASE;
	sc->tag_history_min = HOGAN_HISTORY_MIN;
	parent->priv = sc;

	AZ(av[ac]);
	if (ac < 2)
		ARGV_ERR("(-s%s) needs a directory and a RAM size\n", parent->name);
	if (*av[0] != '/')
		ARGV_ERR("(-s%s) directory must be an absolute path\n", parent->name);
	sc->path = strdup(av[0]);
	AN(sc->path);
	if (mkdir(sc->path, 0755) != 0 && errno != EEXIST)
		ARGV_ERR("(-s%s) mkdir %s: %s\n", parent->name, sc->path, strerror(errno));

	e = VNUM_2bytes(av[1], &u, 0);
	if (e != NULL)
		ARGV_ERR("(-s%s) size \"%s\": %s\n", parent->name, av[1], e);
	if (u < 1024 * 1024)
		ARGV_ERR("(-s%s) size \"%s\": too small\n", parent->name, av[1]);
	sc->mem_max = u;

#ifdef HOGAN_EXPERIMENT_SUITE
	hogan_experiment_suite(sc, parent->name);
#endif
	for (i = 2; i < ac; i++) {
		arg = av[i];
		if (!strncmp(arg, "memtable=", 9)) {
			memtable_set = 1;
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->memtable = u;
		} else if (!strncmp(arg, "blockcache=", 11)) {
			e = VNUM_2bytes(arg + 11, &u, 0);
			sc->blockcache = u;
		} else if (!strncmp(arg, "min_blob=", 9)) {
			e = VNUM_2bytes(arg + 9, &u, 0);
			sc->min_blob = u;
		} else if (!strcmp(arg, "sync=1")) {
			sc->sync = 1;
			e = NULL;
		} else if (!strcmp(arg, "sync=0")) {
			sc->sync = 0;
			e = NULL;
		} else if (!strcmp(arg, "wal=1")) {
			sc->wal = 1;
			e = NULL;
		} else if (!strcmp(arg, "wal=0")) {
			sc->wal = 0;
			e = NULL;
		} else if (!strncmp(arg, "tags=", 5)) {
			if (arg[5] == '\0' || strlen(arg + 5) > 128 ||
			    strpbrk(arg + 5, " :\t,\r\n") != NULL)
				e = "tags must be one HTTP field name";
			else {
				sc->tags_header = strdup(arg + 5);
				AN(sc->tags_header);
				e = NULL;
			}
		} else if (!strncmp(arg, "sst_index=", 10)) {
			e = NULL;
			if (!strcmp(arg + 10, "binary"))
				sc->sst_index = 0;
			else if (!strcmp(arg + 10, "fixed"))
				sc->sst_index = 1;
			else if (!strcmp(arg + 10, "partitioned"))
				sc->sst_index = 2;
			else
				e = "sst_index must be binary, fixed or partitioned";
		} else if (hogan_tuning_arg(sc, arg, &e)) {
			if (!strncmp(arg, "wal_sync_once=", 14))
				sc->wal_sync_once_own = 1;
		} else if (!strncmp(arg, "tag_history=", 12)) {
			errno = 0;
			u = strtoumax(arg + 12, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[12]) || *p != '\0' || u == 0)
				e = "tag_history must be a count from 1";
			else {
				sc->tag_history_cap = u;
				e = NULL;
			}
		} else if (!strncmp(arg, "walk=", 5)) {
			e = NULL;
			sc->walk_set = 1;
			if (!strcmp(arg + 5, "off"))
				sc->walk = HOGAN_WALK_OFF;
			else if (!strcmp(arg + 5, "count"))
				sc->walk = HOGAN_WALK_COUNT;
			else if (!strcmp(arg + 5, "kill"))
				sc->walk = HOGAN_WALK_KILL;
			else if (!strcmp(arg + 5, "on"))
				sc->walk = HOGAN_WALK_ON;
			else
				e = "walk must be off, count, kill or on";
		} else if (!strcmp(arg, "readiness=required")) {
			sc->tag_readiness_required = 1;
			e = NULL;
		} else if (!strcmp(arg, "readiness=legacy")) {
			sc->tag_readiness_required = 0;
			e = NULL;
		} else if (!strncmp(arg, "queue=", 6)) {
			e = VNUM_2bytes(arg + 6, &u, 0);
			sc->q_cap = u;
		} else if (!strncmp(arg, "linger=", 7)) {
			errno = 0;
			lu = strtoul(arg + 7, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[7]) || *p != '\0' || lu > 1000000)
				e = "linger must be 0 to 1000000 (µs)";
			else
				sc->linger = (unsigned)lu;
		} else if (!strcmp(arg, "direct_reads=1")) {
			sc->direct_reads = 1;
			e = NULL;
		} else if (!strcmp(arg, "direct_reads=0")) {
			sc->direct_reads = 0;
			e = NULL;
		} else if (!strcmp(arg, "direct_writes=1")) {
			sc->direct_writes = 1;
			e = NULL;
		} else if (!strcmp(arg, "direct_writes=0")) {
			sc->direct_writes = 0;
			e = NULL;
		} else if (!strcmp(arg, "blob_gc=1")) {
			sc->blob_gc = 1;
			e = NULL;
		} else if (!strcmp(arg, "blob_gc=0")) {
			sc->blob_gc = 0;
			e = NULL;
		} else if (!strncmp(arg, "objects=", 8)) {
			errno = 0;
			u = strtoumax(arg + 8, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[8]) || *p != '\0' || u == 0)
				e = "objects must be a count from 1";
			else
				sc->cap_objects = u;
		} else if (!strncmp(arg, "disk=", 5)) {
			e = VNUM_2bytes(arg + 5, &u, 0);
			if (e == NULL && u < 1024 * 1024)
				e = "disk must be at least 1M";
			sc->cap_disk = u;
		} else if (!strncmp(arg, "gc_cutoff=", 10)) {
			errno = 0;
			d = strtod(arg + 10, &p);
			if (errno != 0 || p == arg + 10 || *p != '\0' || !(d > 0.0 && d <= 1.0))
				e = "gc_cutoff must be a fraction above 0, up to 1";
			else {
				sc->gc_cutoff = d;
				gc_cutoff_set = 1;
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
				sc->tag_history_min = (size_t)u;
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
				sc->walk_base = lu / 1e3;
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
		} else if (!strncmp(arg, "test_walk_sync_fail=", 20)) {
			if (arg[20] != '/')
				e = "test_walk_sync_fail must be an absolute path";
			else {
				sc->test_walk_sync_fail = strdup(arg + 20);
				AN(sc->test_walk_sync_fail);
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
			sc->unsaved_keep = u;
		} else if (!strncmp(arg, "test_compact_idle=", 18)) {
			errno = 0;
			lu = strtoul(arg + 18, &p, 10);
			if (errno != 0 || !hogan_isdigit(arg[18]) || *p != '\0' || lu < 1 ||
			    lu > 3600)
				e = "test_compact_idle must be 1 to 3600 (s)";
			else
				sc->compact_idle = (unsigned)lu;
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
			ARGV_ERR("(-s%s) unknown option \"%s\"\n", parent->name, arg);
		if (e != NULL)
			ARGV_ERR("(-s%s) \"%s\": %s\n", parent->name, arg, e);
	}
	if (sc->q_cap == 0) {
		sc->q_cap = sc->mem_max / 8;
		if (sc->q_cap > 64 << 20)
			sc->q_cap = 64 << 20;
	}
	/* A fixed share, queue='s default, so that with that default any
	 * object small enough to save can be kept while saves are stopped.
	 * With the hard limit reached, a full queue and a batch being written
	 * still leave about half of the RAM size for saved bodies and the
	 * fetches of objects to save. */
	if (sc->unsaved_keep == 0)
		sc->unsaved_keep = sc->mem_max / 8;
	sc->unsaved_max = 2 * sc->unsaved_keep;
	/* Large memtables cut compaction work several times over, but the
	 * write buffers hold recent bodies in RAM outside the -s budget, so
	 * they scale with it: a fixed 256M next to a 256M budget would serve
	 * much of the "disk" traffic from the memtable instead. */
	if (!memtable_set) {
		sc->memtable = sc->mem_max / 8;
		if (sc->memtable < 16 << 20)
			sc->memtable = 16 << 20;
		if (sc->memtable > 256 << 20)
			sc->memtable = 256 << 20;
	}
	if (gc_cutoff_set && !sc->blob_gc)
		ARGV_ERR("(-s%s) gc_cutoff= needs blob_gc=1\n", parent->name);
	/* RocksDB refuses a synced write without the log, so every batch
	 * would fail and be tried again for ever. */
	if (sc->sync && !sc->wal)
		ARGV_ERR("(-s%s) sync=1 needs wal=1: with wal=0 there is no "
			 "write-ahead log to synchronise\n",
		    parent->name);
	/* With the log in use, every new log file puts RocksDB's directory
	 * sync back, so one sync at open would last only until the first
	 * memtable switch: the default is on with wal=0 only, and a store
	 * that names both wal=1 and wal_sync_once=1 is refused. */
	if (sc->wal_sync_once && sc->wal) {
		if (sc->wal_sync_once_own)
			ARGV_ERR("(-s%s) wal_sync_once=1 needs wal=0\n", parent->name);
		sc->wal_sync_once = 0;
	}
	if (sc->tag_readiness_required && sc->tags_header == NULL)
		ARGV_ERR("(-s%s) readiness=required needs tags=\n", parent->name);
	if (sc->walk_set && sc->walk != HOGAN_WALK_OFF && sc->tags_header == NULL)
		ARGV_ERR("(-s%s) walk=count, walk=kill and walk=on need "
			 "tags=\n",
		    parent->name);
	if (sc->tags_header == NULL)
		sc->walk = HOGAN_WALK_OFF;
#ifdef HOGAN_DEBUG
	if ((sc->test_walk_now != NULL || sc->test_walk_gate != NULL || sc->test_walk_wait > 0) &&
	    sc->walk == HOGAN_WALK_OFF)
		ARGV_ERR("(-s%s) test_walk_now=, test_walk_gate= and "
			 "test_walk_wait= need walk=count, walk=kill or walk=on\n",
		    parent->name);
	if ((sc->test_walk_nokill || sc->test_walk_backlog > 0 || sc->test_walk_kill_id != NULL) &&
	    sc->walk < HOGAN_WALK_KILL)
		ARGV_ERR("(-s%s) test_walk_nokill=, test_walk_backlog= and "
			 "test_walk_kill_id= need walk=kill or walk=on\n",
		    parent->name);
	if ((sc->test_walk_sync_fail != NULL || sc->test_walk_retire_fail != NULL) &&
	    sc->walk != HOGAN_WALK_ON)
		ARGV_ERR("(-s%s) test_walk_sync_fail= and "
			 "test_walk_retire_fail= need walk=on\n",
		    parent->name);
#endif
	if (sc->cap_disk > 0) {
		/* Without blob garbage collection a blob file comes back
		 * only once every body in it is deleted, so saves can stop
		 * for good, and the last resort could nuke the whole cache
		 * trying to empty one. */
		if (!sc->blob_gc)
			ARGV_ERR("(-s%s) disk= needs blob_gc=1: without blob "
				 "garbage collection a blob file is reclaimed only "
				 "once every body in it is deleted\n",
			    parent->name);
		/* The cutoff's default divides by it, and RocksDB would turn
		 * 0 into its own default behind the reserve's back. */
		if (sc->memtable == 0)
			ARGV_ERR("(-s%s) disk= needs a memtable= above 0\n", parent->name);
		/* A body stored inline in the SST rather than in a blob
		 * file is rewritten by every compaction of its level, so a
		 * body compaction could rewrite up to all live bytes, which
		 * the reserve does not cover. */
		if (sc->min_blob > 0)
			ARGV_ERR("(-s%s) disk= needs min_blob=0: bodies "
				 "kept in the SST files make a body compaction "
				 "rewrite up to all live bytes, more than the "
				 "reserve for one allows\n",
			    parent->name);
		sc->live_target = (uint64_t)((double)sc->cap_disk * HOGAN_FILL);
		/* No larger than queue=, so that the two queue= of the
		 * reserve cover every save in flight: one being written and
		 * one queued. A larger body would go in alone, and a second
		 * could follow it while it is written. */
		sc->too_big = sc->live_target / HOGAN_TOO_BIG_DIV;
		if (sc->too_big > sc->q_cap)
			sc->too_big = sc->q_cap;
	}
	if (!gc_cutoff_set)
		sc->gc_cutoff =
		    sc->cap_disk > 0 ? hogan_cutoff_default(sc->memtable, sc->live_target) : 0.25;
	if (sc->cap_disk > 0 && !hogan_disk_fits(sc, sc->cap_disk, gc_cutoff_set)) {
		min = hogan_disk_min(sc, gc_cutoff_set);
		if (min == 0)
			ARGV_ERR("(-s%s) gc_cutoff=%g is too high for any "
				 "disk=: one body compaction would take more room "
				 "than half of disk= leaves\n",
			    parent->name, sc->gc_cutoff);
		lt = (uint64_t)((double)sc->cap_disk * HOGAN_FILL);
		ARGV_ERR("(-s%s) disk=%ju is too small for these settings. "
			 "It must hold a full cache, %ju bytes (the live target, "
			 "half of disk=, x %g for the SST files and WAL beside the "
			 "blob files); one body compaction, %ju (%g x gc_cutoff=%g "
			 "x the live target, at least a tenth of it); the "
			 "memtables, two queue= and the WAL, %ju (at memtable=%ju "
			 "and queue=%ju); and an empty database, %ju; and still "
			 "leave room for garbage, or saves would stop for good. "
			 "The smallest disk= these settings allow is %juM\n",
		    parent->name, (uintmax_t)sc->cap_disk,
		    (uintmax_t)((double)lt * HOGAN_FULL_RATIO), HOGAN_FULL_RATIO,
		    (uintmax_t)hogan_reserve_job(lt, sc->gc_cutoff), HOGAN_JOB_FACTOR,
		    sc->gc_cutoff, (uintmax_t)hogan_reserve_fixed(sc), (uintmax_t)sc->memtable,
		    (uintmax_t)sc->q_cap, (uintmax_t)hogan_disk_floor(sc->memtable),
		    (uintmax_t)((min + (1 << 20) - 1) >> 20));
	}
	/* Free space short of one compaction stops saves for good when
	 * nothing else on the filesystem will free any, so disk= must fit
	 * on it. On ext4 f_bavail leaves out the blocks kept for root. */
	if (sc->cap_disk > 0) {
		fe = hogan_fs_room(sc, &room, &have);
		if (fe != 0)
			ARGV_ERR("(-s%s) cannot measure the filesystem of %s: "
				 "%s\n",
			    parent->name, sc->path, strerror(fe));
		if (sc->cap_disk > room)
			ARGV_ERR("(-s%s) disk=%ju is more than the filesystem "
				 "of %s has room for: the database takes %ju bytes "
				 "and %ju more are free, so the largest disk= that "
				 "fits is %juM\n",
			    parent->name, (uintmax_t)sc->cap_disk, sc->path, (uintmax_t)have,
			    (uintmax_t)(room - have), (uintmax_t)(room >> 20));
	}
}

#include "hogan_purge.inc"
#include "hogan_stale.inc"
#include "hogan_walk.inc"

static void v_matchproto_(storage_open_f) hogan_open(struct stevedore *st)
{
	struct hogan_sc	  *sc;
	pthread_condattr_t ca;
	unsigned char	   nonce[16];
	vtim_mono	   t0;
	vtim_dur	   took, limit;
	int		   i;

	ASSERT_CLI();
	t0 = VTIM_mono();
	CAST_OBJ_NOTNULL(sc, st->priv, HOGAN_SC_MAGIC);
	sc->stv = st;
	st->lru = LRU_Alloc();
	if (lck_hogan == NULL)
		lck_hogan = Lck_CreateClass(NULL, "hogan");
	Lck_New(&sc->mtx, lck_hogan);
	PTOK(pthread_mutex_init(&sc->res_mtx, NULL));
	for (i = 0; i < HOGAN_STRIPES; i++) {
		PTOK(pthread_mutex_init(&sc->stripes[i], NULL));
		PTOK(pthread_mutex_init(&sc->meta_stripes[i].mtx, NULL));
		PTOK(pthread_mutex_init(&sc->reg[i].mtx, NULL));
	}
	VTAILQ_INIT(&sc->res_list);
	PTOK(pthread_mutex_init(&sc->tag_change_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->tag_order_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->tag_view_mtx, NULL));
	VTAILQ_INIT(&sc->tag_fetches);
	/* The fixed directory costs 32 KiB on 64-bit builds; node/set bytes
	 * remain separately bounded and return to zero after the writer drains. */
	if (sc->tags_header != NULL) {
		sc->tag_pending = calloc(HOGAN_PENDING_BUCKETS, sizeof *sc->tag_pending);
		AN(sc->tag_pending);
	}
	PTOK(pthread_mutex_init(&sc->q_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->ring_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->bans_mtx, NULL));
	/* The linger and gauge deadlines are monotonic: a wall-clock step
	 * must not stall the writer or the gauges. */
	PTOK(pthread_condattr_init(&ca));
	PTOK(pthread_condattr_setclock(&ca, CLOCK_MONOTONIC));
	PTOK(pthread_cond_init(&sc->q_work, &ca));
	PTOK(pthread_cond_init(&sc->g_cond, &ca));
	PTOK(pthread_cond_init(&sc->walk_cond, &ca));
	PTOK(pthread_condattr_destroy(&ca));
	PTOK(pthread_mutex_init(&sc->walk_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->g_mtx, NULL));
	PTOK(pthread_cond_init(&sc->q_done, NULL));
	PTOK(pthread_cond_init(&sc->c_cond, NULL));
	/* After a restart, the loader's drops wait for a compaction as
	 * long as deletes in a quiet cache would. */
	sc->last_save_ms = (uint64_t)(VTIM_mono() * 1e3);
	VTAILQ_INIT(&sc->queue);
	sc->stats = VSC_hogan_New(NULL, NULL, "%s", st->ident);
	sc->stats->g_space = sc->mem_max;
	sc->stats->g_gc_cutoff = sc->blob_gc ? (uint64_t)(sc->gc_cutoff * 1000.0 + 0.5) : 0;
	if (sc->tag_readiness_required) {
		static const char hex[] = "0123456789abcdef";

		AZ(VRND_RandomCrypto(nonce, sizeof nonce));
		for (i = 0; i < (int)sizeof nonce; i++) {
			sc->tag_incarnation[2 * i] = hex[nonce[i] >> 4];
			sc->tag_incarnation[2 * i + 1] = hex[nonce[i] & 15];
		}
		sc->tag_startup_unready = 1;
		sc->stats->g_tag_startup_unready = 1;
	}
	/* Indices are process-local. Saturation keeps new values inline. */
	sc->vary = hogan_vary_new(4096, 1024 * 1024);

	hogan_store_open(sc);
	hogan_open_files(sc);
	hogan_db_open(sc);
	hogan_load_bans(sc);
	if (sc->cap_disk > 0) {
		/* Before any fetch can save: the files may already be over
		 * disk=, and then saves start stopped. */
		(void)hogan_disk_update(sc);
		fprintf(stderr,
		    "hogan: disk=%ju: live bytes kept to %ju, "
		    "objects over %ju bytes not saved, reserve %ju now, "
		    "%ju bytes in the directory, blob GC cutoff %.4f\n",
		    (uintmax_t)sc->cap_disk, (uintmax_t)sc->live_target, (uintmax_t)sc->too_big,
		    (uintmax_t)sc->disk_reserve, (uintmax_t)sc->disk_scanned, sc->gc_cutoff);
		PTOK(pthread_create(&sc->compactor, NULL, hogan_compactor, sc));
	}
	sc->q_running = 1;
	PTOK(pthread_create(&sc->writer, NULL, hogan_writer, sc));
	PTOK(pthread_create(&sc->gauges, NULL, hogan_gauges, sc));
	PTOK(pthread_mutex_init(&sc->tag_purge_mtx, NULL));
	PTOK(pthread_cond_init(&sc->tag_purge_cond, NULL));
	VTAILQ_INIT(&sc->tag_purges);
	if (sc->tags_header != NULL) {
		WRK_BgThread(&sc->tag_purger, "hogan-tag-gen", hogan_tag_gen_writer, sc);
		sc->tag_purge_started = 1;
		hogan_tag_store_n++;
	}

	/* Every object is restored before this returns, while the hold on
	 * the ban list that Vinyl takes in BAN_Init() and lets go of in
	 * BAN_Compile() keeps every reloaded ban alive and the ban lurker not
	 * yet started. HSH_Insert() needs that hold, and no request, purge or
	 * stop can come before the child answers the manager, so none can
	 * find the store half restored. The loader runs in a thread of its own
	 * only for the struct worker that HSH_Insert() needs. */
	hogan_load_bans_read(sc);
	(void)ObjSubscribeEvents(hogan_oc_event, sc, OEV_BANCHG | OEV_TTLCHG);
	(void)ObjSubscribeEvents(hogan_oc_insert, sc, OEV_INSERT);
	(void)ObjSubscribeEvents(hogan_oc_expire, sc, OEV_EXPIRE);
	WRK_BgThread(&sc->loader, "hogan-load", hogan_loader, sc);
	PTOK(pthread_join(sc->loader, NULL));
	if (sc->walk != HOGAN_WALK_OFF) {
		WRK_BgThread(&sc->walker, "hogan-walk", hogan_walker, sc);
		sc->walker_started = 1;
	}
	/* mgt_launch_child() kills a child that has not answered within the
	 * larger of the two, and the next start then empties the store. */
	took = VTIM_mono() - t0;
	limit = vmax(cache_param->startup_timeout, cache_param->cli_timeout);
	if (took > limit / 2)
		fprintf(stderr,
		    "hogan: opening the store took %.1f s, more than "
		    "half of the %.1f s the manager waits for the child to start "
		    "(the larger of startup_timeout and cli_timeout); raise "
		    "startup_timeout, or a slower start will be killed and the "
		    "store emptied\n",
		    took, limit);
}

/* Ends the walker's waits. */
static void hogan_set_closing(struct hogan_sc *sc)
{

	__atomic_store_n(&sc->closing, 1, __ATOMIC_RELEASE);
	PTOK(pthread_mutex_lock(&sc->walk_mtx));
	PTOK(pthread_cond_broadcast(&sc->walk_cond));
	PTOK(pthread_mutex_unlock(&sc->walk_mtx));
}

/* wal=0: what was written without the log is only in the memtables, so a
 * clean stop flushes every column family to table and blob files, which
 * RocksDB syncs with their directory and the MANIFEST before a flush
 * returns. Called once every hogan thread that writes without the log has
 * stopped. Writes that come later use wopt_sync and so the log; nothing
 * else of the run is in it, so the next start replays only those, on top
 * of the flushed files. RocksDB would flush like
 * this in rocksdb_close(), which hogan does not call.
 *
 * allow_write_stall: by default a flush first waits until it would not
 * stall writes, which can mean waiting for compactions; no writes follow
 * that it could stall. */
static void hogan_stop_flush(struct hogan_sc *sc)
{
	rocksdb_column_family_handle_t *cfs[5];
	rocksdb_flushoptions_t	       *fo;
	vtim_mono			t0;
	char			       *err;
	unsigned			i, failed = 0;

	cfs[0] = sc->cf_body;
	cfs[1] = sc->cf_meta;
	cfs[2] = sc->cf_fixed;
	cfs[3] = sc->cf_tag_gen;
	cfs[4] = sc->cf_default;
	fo = rocksdb_flushoptions_create();
	rocksdb_flushoptions_set_wait(fo, 1);
	rocksdb_flushoptions_set_allow_write_stall(fo, 1);
	t0 = VTIM_mono();
	/* Every family even after a failure: a test that restores the store
	 * anyway (test_restore_unclean) then sees all that could be saved. */
	for (i = 0; i < 5; i++) {
		err = NULL;
#ifdef HOGAN_DEBUG
		if (sc->test_flush_fail != NULL && access(sc->test_flush_fail, F_OK) == 0) {
			err = strdup("test_flush_fail");
			AN(err);
		} else
#endif
			rocksdb_flush_cf(sc->db, fo, cfs[i], &err);
		if (err != NULL) {
			fprintf(stderr, "hogan: flushing at the stop: %s\n", err);
			rocksdb_free(err);
			failed++;
		}
	}
	rocksdb_flushoptions_destroy(fo);
	if (failed > 0)
		hogan_unclean(sc, "a flush at the stop failed");
	fprintf(stderr, "hogan: flushed the memtables in %.3f s\n", VTIM_mono() - t0);
}

static void v_matchproto_(storage_close_f) hogan_close(const struct stevedore *st, int warn)
{
	struct hogan_sc *sc;
	char		*err = NULL;
	int		 i;

	/* Vinyl calls this twice: from STV_warn() with warn=1 once it has
	 * stopped accepting connections and the ban lurker has stopped,
	 * though requests already running go on, and from STV_close() with
	 * warn=0 after VCL_Shutdown() has waited for those requests and the
	 * expiry thread has stopped. Joining on both crashed in
	 * pthread_join. */
	CAST_OBJ_NOTNULL(sc, st->priv, HOGAN_SC_MAGIC);
	if (warn) {
		/* No new saves. Deletes and metadata updates still queue:
		 * the expiry thread runs until EXP_Shutdown(). The walker reads
		 * RocksDB and the history, so it stops before either writer
		 * does. */
		hogan_set_closing(sc);
		hogan_walk_join(sc);
		if (sc->wiper_started) {
			__atomic_store_n(&sc->wiper_stop, 1, __ATOMIC_RELEASE);
			PTOK(pthread_join(sc->wiper, NULL));
			sc->wiper_started = 0;
		}
		return;
	}
	if (sc->walker_started && !sc->walker_joined) {
		hogan_set_closing(sc);
		hogan_walk_join(sc);
	}
	if (sc->db == NULL)
		return;
	if (sc->tag_purge_started) {
		PTOK(pthread_mutex_lock(&sc->tag_purge_mtx));
		sc->tag_purge_stop = 1;
		PTOK(pthread_cond_broadcast(&sc->tag_purge_cond));
		PTOK(pthread_mutex_unlock(&sc->tag_purge_mtx));
		PTOK(pthread_join(sc->tag_purger, NULL));
	}
	/* Stopped like the writer, so that no hogan thread is inside
	 * RocksDB while the child exits. */
	PTOK(pthread_mutex_lock(&sc->g_mtx));
	sc->g_stop = 1;
	PTOK(pthread_cond_signal(&sc->g_cond));
	PTOK(pthread_cond_signal(&sc->c_cond));
	PTOK(pthread_mutex_unlock(&sc->g_mtx));
	PTOK(pthread_join(sc->gauges, NULL));
	if (sc->cap_disk > 0) {
		/* A compaction can run for seconds; this makes it return. */
		rocksdb_disable_manual_compaction(sc->db);
		PTOK(pthread_join(sc->compactor, NULL));
	}
	/* The writer drains the queue before it exits. Anything freed later
	 * is written by its caller (hogan_enqueue() returns 0). */
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	sc->q_stop = 1;
	PTOK(pthread_cond_signal(&sc->q_work));
	PTOK(pthread_cond_broadcast(&sc->q_done));
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	PTOK(pthread_join(sc->writer, NULL));
	if (sc->wal) {
		/* With sync=0 the writer's batches are in the kernel, not yet
		 * on stable storage. */
		rocksdb_flush_wal(sc->db, 1, &err);
		if (err != NULL) {
			fprintf(stderr, "hogan: flush_wal: %s\n", err);
			rocksdb_free(err);
			hogan_unclean(sc,
			    "the final sync of the write-ahead log "
			    "failed");
		}
	} else
		hogan_stop_flush(sc);
	/* BAN_Shutdown()'s export has been written by now, if it was going
	 * to be. */
	PTOK(pthread_mutex_lock(&sc->q_mtx));
	i = sc->ban_unsaved != 0;
	PTOK(pthread_mutex_unlock(&sc->q_mtx));
	if (i)
		hogan_unclean(sc,
		    "a ban is on disk neither by its key nor in "
		    "an export");
	hogan_closed_write(sc);
	/* The database stays open: Vinyl may still free objects, and the
	 * process exits next. Those frees write synchronously, so the
	 * marker can go now. */
	hogan_marker_remove(sc);
#ifdef HOGAN_DEBUG
	i = __atomic_load_n(&sc->test_late_n, __ATOMIC_ACQUIRE);
	for (unsigned u = 0; u < 16 && u < (unsigned)i; u++)
		hogan_db_delete(sc, sc->test_late_ids[u]);
#endif
}

const struct stevedore hogan_stevedore = {
    .magic = STEVEDORE_MAGIC,
    .name = "hogan",
    .init = hogan_init,
    .open = hogan_open,
    .close = hogan_close,
    .allocobj = hogan_allocobj,
    .baninfo = hogan_baninfo,
    .banexport = hogan_banexport,
    .panic = hogan_panic,
    .allocbuf = SML_AllocBuf,
    .freebuf = SML_FreeBuf,
    .sml_alloc = hogan_alloc,
    .sml_free = hogan_free,
    .sml_getobj = hogan_getobj,
    .methods = &hogan_methods,
    .var_free_space = hogan_free_space,
    .var_used_space = hogan_used_space,
};

static void __attribute__((constructor)) hogan_register(void)
{

	hogan_methods = SML_methods;
	hogan_methods.objfree = hogan_objfree;
	hogan_methods.objslim = hogan_slim;
	hogan_methods.objiterator = hogan_iterator;
	hogan_methods.objbocdone = hogan_bocdone;
	hogan_methods.objgetattr = hogan_getattr;
	hogan_methods.objsetattr = hogan_setattr;
	hogan_methods.objgetspace = hogan_getspace;
	hogan_methods.objtouch = hogan_touch;
	hogan_methods.objsetstate = hogan_objsetstate;
	hogan_methods.vai_init = hogan_vai_init;
	STV_Register(&hogan_stevedore, NULL);
}
