/*-
 * SPDX-License-Identifier: MPL-2.0
 *
 * Hogan: a persistent Vinyl Cache stevedore that serves hot objects from RAM
 * through Vinyl's SML object methods and saves finished objects to RocksDB
 * across three object column families, all keyed by the 8-byte big-endian
 * object id:
 *
 *   meta	mutable timers and ban time, rewritten on TTL or ban changes
 *   fixed	URL digest, oa_present, VXID, length, flags, Vary, and packed
 *		tag digests, written once
 *   body	headers, ESI data, gzip bits, last-modified, and response body,
 *		written once with BlobDB enabled. A body longer than 1 MiB is
 *		stored next to this record instead, in pieces of up to 1 MiB
 *		keyed by the object id and a 4-byte big-endian index, so that a
 *		delivery can send each one as soon as it is read
 *
 * The default column family holds Vinyl bans, id_mark, and tag_gen boundary
 * keys; cf_tag_gen holds the latest purge generation per 16-byte tag digest.
 *
 * When RAM is full, an idle saved object is dropped whole (body, headers,
 * and ESI data), leaving only struct hogan_obj (the stub) next to the
 * objcore. VXID, Vary, length, and flags are served from the stub so lookup
 * and expiry never wait on disk; other attributes and bodies reload from
 * RocksDB on demand.
 *
 * Ordinary saves, metadata updates, and deletes run asynchronously through
 * one FIFO queue and a single background writer thread (one rocksdb_write()
 * per batch, WAL disabled). Deleting an object whose save is still queued
 * cancels the save without touching RocksDB. Tag purges use a separate
 * synchronous writer thread (hogan_purge.inc) so they never wait behind
 * queued saves. A finished fetch whose save does not fit in the queue is
 * not saved (c_queue_full); its object stays in RAM unsaved. Metadata
 * updates, deletes and ban lists always queue.
 *
 * A store is restored only after a clean stop that drained the queue and
 * flushed every column family. After a crash, kill -9, panic, or power loss,
 * queued deletes or updates may be lost, so the next start empties the store
 * instead (see hogan_files.inc). New bans write immediately; full ban-list
 * exports go through the queue. A failed ordinary batch retries with backoff
 * while its objects stay in RAM.
 *
 * The allocator accounting follows Vinyl's storage_malloc.c. Storage options
 * are parsed in hogan_options.inc and documented in docs/options.md.
 *
 * Capacity limits (objects= and disk=): enforced by removing whole objects
 * through Vinyl's LRU nuke on allocation (hogan_allocobj()), up to nuke_limit
 * per fetch. An object stops counting when nuked rather than when expiry
 * frees it (g_nuked_pending), and temporary overshoot (c_cap_over) is cleared
 * by later fetches.
 *
 * disk= enforces two bounds: live record bytes stay near half of disk= via
 * LRU nukes (leaving half for obsolete blobs and compaction output), and
 * physical allocated blocks plus g_disk_reserve pause new saves when they
 * reach disk= or when the filesystem lacks space for one body compaction
 * (c_disk_full). Objects larger than min(queue=, live_target / 8) are refused
 * (c_too_big) and diverted to Transient when Content-Length is known.
 *
 * Unsaved objects (created during disk pressure, shutdown, or found unsavable
 * at fetch end or by a failed batch copy) cannot be demoted to disk
 * stubs, and none is ever written later. They keep their own TTL and are
 * served from RAM.
 *
 * No allocation for an object with a stub makes Vinyl's LRU nuke for RAM
 * (ESI data aside, hogan_setattr_esi()), because LRU victims are mostly
 * disk-only stubs that free no body RAM; only the caps nuke. Fetches and
 * delivery reloads reclaim by approximate last use, across both kinds: a saved
 * body is dropped to its disk stub, and a finished unsaved object is removed
 * from the cache.
 *
 * The configured RAM size covers cached bodies and headers only. Additional
 * RAM is used by RocksDB memtables and block cache (4.25 x memtable +
 * blockcache untagged; 4.75 x memtable + blockcache with tags), the active
 * writer batch, tag_filter=/reaper structures, per-object stubs, and Vinyl
 * itself. Overcommitted reloads (header-only reads under oh->mtx, or busy
 * body reloads) are reclaimed back toward the RAM cap by later allocations
 * and the writer thread.
 */

#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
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

#include "VSC_hogan.h"
#include "hogan_api.h"
#include "hogan_generations.h"
#include "hogan_tag_filter.h"
#include "hogan_tags.h"
#include "hogan_vary.h"

#define HOGAN_STRIPES	  256
#define HOGAN_EVICT_SCAN  64
#define HOGAN_EVICT_EMPTY 16
#define HOGAN_BATCH	  256
/* Metadata-only batches can grow up to HOGAN_META_BATCH so loader ban-update
 * bursts amortize RocksDB write overhead. Any other record kind caps the
 * batch at HOGAN_BATCH so saves are not delayed behind a large metadata burst. */
#define HOGAN_META_BATCH 2048
/* The loader waits once more records than this are in the queue, unless
 * writes are failing: two metadata batches, at 128 bytes of heap a record,
 * so one batch is ready while the writer commits the other. This holds the
 * queue near the limit, not strictly under it: the loader checks after each
 * record it adds, other producers do not wait here, and the batch the writer
 * has taken is no longer counted. */
#define HOGAN_LOAD_QUEUE (2 * HOGAN_META_BATCH)
/* New bans remembered for finding the bound of an export (struct
 * hogan_bannew). */
#define HOGAN_BAN_RING 1024

/* Every record carries the format version. A database written in another
 * format is cleared by the loader, not converted. */
#define HOGAN_FORMAT_VERSION 6
#define HOGAN_META_MAGIC     0x364d4748 /* "HGM6" */
#define HOGAN_FIXED_MAGIC    0x36464748 /* "HGF6" */
#define HOGAN_ATTR_MAGIC     0x36414748 /* "HGA6" */

/* The split point is part of the disk format. Only fixtures vary it. */
#define HOGAN_PIECE_SIZE (1U << 20)
#define HOGAN_PIECE_KEY	 12
#define HOGAN_PIECE_MIN	 (64U << 10)
/* RocksDB reads a piece into one buffer and copies it into another, and an
 * allocator may give an allocation of several MiB straight back to the
 * kernel when it is freed (jemalloc does from 8 MiB). Every read would then
 * wait for new pages for both buffers, which costs more than the read. */
#define HOGAN_PIECE_MAX (4U << 20)

#define HOGAN_AHEAD_STORE_MAX 32
/* Maximum depth per stream and the seconds per MiB above which sending a
 * piece counts as slow and the ones after it are not read ahead. */
#define HOGAN_AHEAD_MAX	 4
#define HOGAN_AHEAD_SLOW 2e-3
/* For a delete of an object whose body length is not known. */
#define HOGAN_LEN_UNKNOWN	UINT64_MAX
#define HOGAN_MAX_POINT_DELETES 4096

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

static const char hogan_bans_key[] = "bans";
static const char hogan_ban_prefix[] = "ban+";
/* CF default: 8 bytes, big-endian. No id at or above it has been written
 * to any per-object column family, so no id that reached disk is issued
 * again, even after the newest objects are deleted, or a database in
 * another format is cleared, and the cache restarts. Moved ahead a block
 * at a time, in the batch of the first save that needs it. */
static const char hogan_idmark_key[] = "id_mark";
/* CF default: 8 bytes, big-endian. The piece size the store was written with,
 * which with the body length says where each body is. */
static const char hogan_piece_size_key[] = "piece";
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
	/* bytes are in mem_alloc, not tags.pending_bytes: the object will
	 * not be saved (hogan_tag_pending_to_ram()). */
	uint8_t in_ram;
};

struct hogan_purge_job {
	char *tag;
	int   result;
	int   done;
	VTAILQ_ENTRY(hogan_purge_job) list;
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
	uint64_t id;
	VTAILQ_ENTRY(hogan_rec) list;
	union {
		struct {
			struct objcore *oc;
			/* Its share of q_bytes until the writer has copied
			 * it, then the charge of the records written. */
			uint64_t qbytes;
			int	 copied; /* writer only */
		} save;
		/* In the record, so a metadata update is one allocation. */
		struct hogan_meta meta;
		struct {
			/* The charge of the records deleted, for rec_bytes. */
			uint64_t qbytes;
			/* For the keys of the pieces; HOGAN_LEN_UNKNOWN for a
			 * placeholder. */
			uint64_t body_len;
		} del;
		/* Vinyl's exported list, and the bound of the ban+ keys it
		 * replaces: those numbered below it (hogan_banexport()). */
		struct {
			uint8_t *data;
			uint64_t bound;
			unsigned len;
		} bans;
	} u;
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
	/* Removed by Vinyl's LRU or by hogan_evict_unsaved(), and in
	 * g_nuked_pending until it is freed. */
#define HO_F_NUKED (1U << 9)
	/* Created while saves were stopped, and still fetched. Implies
	 * UNCOUNTED. */
#define HO_F_REFUSED (1U << 10)
	/* Finished and not saved: charged is its share of g_unsaved_bytes.
	 * Implies UNCOUNTED. */
#define HO_F_UNSAVED	 (1U << 11)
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
	 * purge, the object comes back fresh after a restart. */
	uint64_t saved_hash;
	/* What this object adds to g_live_bytes: an estimate from
	 * hogan_allocobj() until its save is queued, then the size of its
	 * records, and 0 once it will not be saved or no longer counts. The
	 * caps need it to take an object off again when it is nuked or
	 * freed, and a stub has nothing else to work it out from. A saved
	 * object that no longer counts keeps the size of its records, which
	 * its delete takes off rec_bytes: a nuked object's records stay on
	 * disk until it is freed. With REFUSED it is 0, and with UNSAVED,
	 * which keeps it out of the live bytes, it is the object's share of
	 * the unsaved bytes instead. Under q_mtx once the object is
	 * visible. */
	uint64_t charged;
	uint8_t	 vary[]; /* OA_VARY, vary_len bytes */
};

/* Only while something of the object can be evicted: made with the
 * hogan_obj, freed by an eviction, made again by a reload. That is while
 * struct object is in RAM, with or without its body. An object with
 * nothing in RAM to evict costs just its hogan_obj. */
struct hogan_res {
	struct objcore *oc;
	VTAILQ_ENTRY(hogan_res) list; /* res_list or unsaved_list, under res_mtx */
	/* Last use: set when the object is listed and by a hit, at most once
	 * per lru_interval (hogan_touch()). An allocation compares the heads
	 * of the two lists by it. */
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
	/* Listed on unsaved_list rather than res_list. Under res_mtx. */
	uint8_t unsaved;
	/* A delivery is collecting the pieces of the body to publish them
	 * (hogan_keep_claim()). Atomic, under no lock. */
	uint8_t keeping;
	/* When the body was last sent from disk (hogan_stream_again()), or 0.
	 * Atomic, under no lock. */
	uint32_t streamed;
};

_Static_assert(sizeof(struct hogan_obj) == 48, "hogan_obj grew");
/* docs/memory.md and docs/persistence.md document the per-record queue overhead. */
_Static_assert(sizeof(struct hogan_rec) == 72, "hogan_rec grew");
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

#define HOGAN_SC_MAGIC 0x686f6761

#define HOGAN_CLOSED_NONE    0 /* no file */
#define HOGAN_CLOSED_OK	     1
#define HOGAN_CLOSED_BAD     2 /* unreadable */
#define HOGAN_CLOSED_UNCLEAN 3 /* the marker was there */
#define HOGAN_CLOSED_CHANGED 4 /* the store was written after it */

#define HC_IDLE	 1 /* deletes in a quiet cache */
#define HC_FORCE 2 /* saves stopped */
#define HC_FLUSH 3 /* saves stopped, filesystem short */

#define HOGAN_OBJ_CFS 3

#define HOGAN_TAG_COMMIT_RING 64

struct hogan_tag_batch {
	struct hg_entry entries[16];
	unsigned	n;
};

#define HOGAN_REG_BUCKETS	 256
#define HOGAN_REAPER_PENDING_MAX 65536

struct hogan_reg {
	pthread_mutex_t	 mtx;
	struct objcore **slots;
	size_t		 count;
	size_t		 capacity;
};

struct hogan_sc {
	unsigned		magic;
	const struct stevedore *stv;
	struct VSC_hogan       *stats;

	struct hogan_reg reg[HOGAN_REG_BUCKETS];

	struct lock mtx;
	VCL_BYTES   mem_alloc;
	/* Unused buffers of one piece each, the last freed first, for the
	 * next pieces: allocated and freed by whichever threads read and evict
	 * bodies, they would pile up in the allocator's arenas while others
	 * ask the kernel for more. They only take what mem_alloc leaves of the
	 * RAM size (hogan_space_locked()). */
	struct hogan_idle *idle;
	VCL_BYTES	   idle_bytes;
	/* Bytes deliveries have read from disk. Atomic. */
	uint64_t streamed;

	pthread_mutex_t res_mtx;
	VTAILQ_HEAD(hogan_reshead, hogan_res) res_list;
	/* Finished objects that were not saved, least recently used first.
	 * Nothing on disk could bring one back, so making room with one
	 * removes it from the cache (hogan_evict_unsaved()). */
	struct hogan_reshead unsaved_list;

	/* Serialise reloads of one object, its eviction (trylocked) and the
	 * OEV_EXPIRE mark. Held across a RocksDB
	 * read and hogan_alloc_ram(). An attribute reload takes it under
	 * oh->mtx, so whoever holds it must never wait for an oh->mtx. */
	pthread_mutex_t	     stripes[HOGAN_STRIPES];
	struct hogan_mstripe meta_stripes[HOGAN_STRIPES];
	/* Full preparation may take the reload stripe to publish, but
	 * must never wait for a client collecting a body as it sends. */
	pthread_mutex_t prepare[HOGAN_STRIPES];

	uint64_t next_id;
	/* Writer thread only: the mark as queued in a batch, and as last
	 * written. A failed batch puts the first back to the second. */
	uint64_t id_mark;
	uint64_t id_mark_written;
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

	rocksdb_t			    *db;
	rocksdb_options_t		    *dbopt;
	rocksdb_options_t		    *defaultopt;
	rocksdb_options_t		    *metaopt;
	rocksdb_options_t		    *fixedopt;
	rocksdb_options_t		    *fixedcfopt;
	rocksdb_options_t		    *taggenopt;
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
	rocksdb_column_family_handle_t *obj_cfs[HOGAN_OBJ_CFS];
	rocksdb_writeoptions_t	       *wopt;
	/* For writes made after the writer has gone; see hogan_unclean(). */
	rocksdb_writeoptions_t *wopt_sync;
	rocksdb_readoptions_t  *ropt;

	struct {
		char	 *path;
		VCL_BYTES mem_max;
		size_t	  memtable;
		size_t	  blockcache;
		uint64_t  min_blob;
		/* The longest body kept in one record; 0 never splits one. */
		unsigned piece;
		/* Whether a delivery of a split body leaves it in RAM: never,
		 * always, or 2, once it is asked for again soon enough
		 * (hogan_stream_again()). */
		unsigned stream_retain;
		/* How many pieces a delivery has read while it sends the one
		 * before them. Up to so many per delivery wait in RAM without
		 * being counted against the RAM size, as the first piece does
		 * that hogan.stale() reads (struct hogan_park). */
		unsigned readahead;
		int	 direct_reads;
		int	 direct_writes;
		int	 blob_gc;
		double	 gc_cutoff;
		int	 max_open_files;
		/* The caps; 0 when off. */
		uint64_t cap_objects;
		uint64_t cap_disk;
		uint64_t live_target; /* cap_disk x HOGAN_FILL */
		uint64_t too_big;
		unsigned sst_index;
		/* RocksDB tuning (hogan_tuning_arg()); hogan_init() sets the
		 * defaults. */
		/* Bloom filter bits per key for table files above the last level;
		 * 0 for no filters. */
		unsigned read_filter;
		/* L0 index and filter blocks stay pinned in their table readers. */
		unsigned read_pin_l0;
		/* Flush threads; compactions keep the three that four jobs give. */
		unsigned flush_threads;
		/* What memtable= is divided by for the buffers of meta, fixed and
		 * tag_gen. */
		unsigned small_memtable_div;
		/* Full body memtables waiting for a flush before writes stop. */
		unsigned body_memtables;
		unsigned linger; /* µs */
		size_t	 q_cap;
		unsigned compact_idle; /* s */
		/* tags= enables exact response-header tags for this store. Pending sets
		 * remain visible until their atomic save batch commits. */
		char	*tags_header;
		int	 reaper;
		int	 reaper_set;
		unsigned tag_max_count;
		size_t	 tag_max_bytes;
		uint64_t tag_pending_limit;
		size_t	 tag_filter_bytes;
		int	 tag_filter_set;
		unsigned tag_fetch_limit;
	} cfg;

	/* Write-behind queue. A leaf lock: nothing else is taken while it is
	 * held. */
	struct {
		pthread_mutex_t mtx;
		pthread_cond_t	work; /* writer waits for records */
		pthread_cond_t	done; /* copies done, room freed */
		VTAILQ_HEAD(, hogan_rec) list;
		unsigned	len; /* records in queue */
		struct timespec first_t; /* CLOCK_MONOTONIC, when len
						 * last left 0 */
		/* Producers signal work only when the writer can be waiting for
		 * them: idle on an empty queue, or lingering and the batch is full
		 * or a save was turned away. Every wait clears its flag after. */
		int w_idle;
		int w_linger;
		/* Pausing before it writes a failed batch again. */
		int w_backoff;
		/* The writer's last batch write failed and it is trying again. */
		int failing;
		/* A save found no room and was turned away: the writer takes its
		 * batch without lingering, since only that makes room. */
		int full;
		/* An attribute reload went over mem_max: the writer drops the
		 * overshoot before it waits again. */
		int	  reclaim;
		size_t	  bytes; /* record bytes of saves queued,
						 * not copied */
		unsigned  items; /* queued or not yet written */
		int	  stop;
		int	  running;
		pthread_t writer;
		uint64_t  batch_seq; /* writer thread only */
		/* Set by the writer once a batch has been given up while stopping;
		 * others read it under q.mtx after q.running has gone to 0. */
		int lost;
		/* The ban list export still in the queue, not yet taken by the
		 * writer; there is at most one. Under q.mtx. */
		struct hogan_rec *bans;
		/* The highest bound of a ban list export put in a batch, 0 for none.
		 * Writer only until q.running is 0, then under q.mtx. */
		uint64_t bans_bound;
		/* Once q.running is 0, held from taking an export to writing it, so
		 * that two are written in the order they were taken. Taken before
		 * q.mtx. */
		pthread_mutex_t bans_mtx;
		/* One past the highest ban key that failed to write and that no
		 * written export holds yet, 0 for none. Under q.mtx. */
		uint64_t ban_unsaved;
		/* Every batch up to this one is written to the memtables, which reads
		 * see as well. Atomic. */
		uint64_t written_seq;
		/* The RAM of finished objects not saved. */
		uint64_t u_bytes;
	} q;

	struct {
		/* Atomic. The objects with records on disk and the sum of their
		 * hogan_fixed_charge(): what the loader restored, plus each save and
		 * less each delete once the writer has written it. A clean stop
		 * writes them to HOGAN_CLOSED, for the next start to skip the
		 * capacity scan when they fit. */
		uint64_t rec_objects;
		uint64_t rec_bytes;
		/* Atomic. The blocks of the database directory at the last scan,
		 * the batch bytes written since that scan started, and the reserve.
		 * The gauges thread sets the first and the last, and takes what it
		 * saw of the second off again once the scan is published. */
		uint64_t scanned;
		uint64_t written;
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
		uint64_t  reserve;
		/* Running average of the record bytes of recent saves: the expected
		 * size of a new object without a Content-Length. Atomic; a lost
		 * update between two fetches does not matter. */
		uint64_t avg_bytes;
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
		int	       c_busy;
		vtim_mono      c_done;
		uint64_t       c_del_seen; /* del_seq at the last request */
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
		/* Atomic, set by the writer: when it last saved an object, in ms of
		 * VTIM_mono(), and how many deletes it has written. */
		uint64_t last_save_ms;
		uint64_t del_seq;
		/* The gauges thread's own: the last scan could not read the
		 * directory, and when the last scan began. */
		int	  scan_failed;
		vtim_mono scan_t;
	} disk;

	struct {
		/* What hogan_store_open() and hogan_db_open() made of HOGAN_CLOSED:
		 * one of these, and the figures when it is usable. */
		unsigned closed_state;
		uint64_t closed_seq;
		uint64_t closed_objects;
		uint64_t closed_bytes;
		/* next_id when the database was opened, above every record then on
		 * disk. Nothing this run creates is saved before the loader ends. */
		uint64_t  load_hi;
		int	  tag_load_failed;
		pthread_t loader;
		/* Read by hogan_open() before BAN_Compile(): the newest ban, its
		 * time, and the time of the newest ban that still has tests (0 for
		 * none). load_ban is used by the loader only, which runs inside
		 * hogan_open(), under the hold on the ban list that Vinyl keeps until
		 * BAN_Compile(). */
		struct ban *load_ban;
		vtim_real   load_ban_t;
		vtim_real   load_pending_t;
		/* The marker; see hogan_store_open(). dir_fd is the database
		 * directory, held open and flock()ed for the life of the child. */
		int dir_fd;
		/* A leaf. unclean: something this run wrote may not be on disk, so
		 * the marker stays. marker_gone: a clean stop has removed it. */
		pthread_mutex_t marker_mtx;
		int		unclean;
		int		marker_gone;
		/* Every id issued is below this, as the marker says. Under
		 * tags.order_mtx once fetches can start. */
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
	} load;

	struct {
		uint64_t pending_bytes;
		unsigned fetch_count;
		/* The lock order is tags.order_mtx, then tags.view_mtx.
		 *
		 * tags.order_mtx serializes ID/generation reservations, fetch
		 * tracking, and pending membership updates.
		 * tags.view_mtx protects gen_high, epoch, in_flight, commit_ring,
		 * commit_seq, uncertain, and the pending hash buckets, and
		 * serializes updates to tags.filter (single writer).
		 *
		 * RocksDB reads and writes never run under tags.order_mtx or
		 * tags.view_mtx; unlocked lookups validate against in_flight and
		 * commit_ring under tags.view_mtx before returning HTG_FRESH. */
		pthread_mutex_t order_mtx;
		pthread_mutex_t view_mtx;
		uint64_t	epoch;
		uint64_t	gen_high;
		/* Raised before an ambiguous history write is reported. This is a
		 * process-local fence that remains until the store is stopped and
		 * restarted. */
		int			uncertain;
		struct hogan_tag_batch	in_flight;
		struct hogan_tag_batch *commit_ring;
		struct hogan_tag_filter filter;
		int			filter_enabled;
		uint64_t		commit_seq;
		uint64_t		disk_entries;
		VTAILQ_HEAD(, hogan_fetch_state) fetches;
		struct hogan_tag_pending **pending;
		pthread_mutex_t		   purge_mtx;
		pthread_cond_t		   purge_cond;
		VTAILQ_HEAD(, hogan_purge_job) purges;
		unsigned  purge_count;
		int	  purge_stop;
		int	  purge_started;
		pthread_t purger;
	} tags;

	struct {
		pthread_mutex_t	 mtx;
		pthread_cond_t	 cond;
		pthread_t	 thread;
		int		 started;
		int		 dirty;
		int		 pending_overflow;
		vtim_mono	 first_dirty_t;
		uint64_t	 pending_gen_high;
		struct hg_entry *pending;
		size_t		 pending_count;
	} reaper;

#ifdef HOGAN_DEBUG
	uint64_t test_read_fail;
	uint64_t test_reads; /* atomic */
	int	 test_park_fail;
	uint64_t test_piece_fail;
	uint64_t test_piece_reads; /* atomic */
	unsigned test_ahead_delay; /* µs */
	char	*test_write_fail;
	unsigned test_nofile;
	char	*test_write_gate;
	char	*test_flush_fail;
	char	*test_late_free;
	uint64_t test_late_ids[16];
	uint64_t test_late_lens[16];
	unsigned test_late_n; /* atomic */
	unsigned test_free_delay; /* µs */
	unsigned test_esi_nuke;
	char	*test_ban_fail;
	unsigned test_export_delay; /* µs */
	unsigned test_meta_delay; /* µs */
	char	*test_save_gate;
	char	*test_copy_fail_gate;
	char	*test_tag_save_fail;
	char	*test_tag_gen_fail;
	char	*test_tag_gen_ambiguous;
	char	*test_tag_gen_gate;
	char	*test_tag_pending_probe;
	unsigned test_tag_pending_one_bucket;
	uint64_t test_tag_read_fail;
	uint64_t test_tag_reads; /* atomic */
	char	*test_tag_gen_read_fail;
	char	*test_tag_lookup_gate;
	char	*test_tag_record_corrupt;
	char	*test_tag_record_missing;
	char	*test_load_gate;
	unsigned test_restore_unclean;
	char	*test_publish_gate;
	char	*test_fetch_end_gate;
	char	*test_stale_gate;
	unsigned test_reaper_delay_ms;
	int	 test_reaper_delay_set;
	size_t	 test_reaper_pending_cap;
	char	*test_reaper_gate;
#endif
};

struct hogan_st {
	unsigned magic;
#define HOGAN_ST_MAGIC 0x48535432
	struct storage s;
	/* The bytes counted in mem_alloc: s.space, or 0 (hogan_seg_new()). */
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

static void hogan_order_lock(struct hogan_sc *sc)
{
	PTOK(pthread_mutex_lock(&sc->tags.order_mtx));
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
	 * prevents an unknown record layout from being restored as this format. */
	uint8_t flags;
	/* The headers and ESI data in front of the body in the body record,
	 * so the loader can count the object's size for the caps without
	 * reading that record. */
	uint32_t attr_len;
	/* followed by vary_len bytes of OA_VARY */
};

/* CF body: the value starts with this, then headers_len bytes of
 * OA_HEADERS, esidata_len bytes of OA_ESIDATA and the body, whose length
 * is the fixed record's OA_LEN. One Get returns all of it, unless the body
 * spans several pieces: then the value ends with the ESI data, and the
 * body is in the piece records. */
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

#include "hogan_codec.inc"

enum hogan_tag_verdict {
	HTG_FRESH = 0,
	HTG_STALE = 1,
	HTG_UNAVAILABLE = 2,
};

static inline uint64_t	  hogan_mix(uint64_t);
static struct obj_methods hogan_methods;
static struct VSC_lck	 *lck_hogan;
static struct hogan_sc	 *hogan_tag_store(const char *);
static int		  hogan_tag_begin_fetch_inner(const struct vrt_ctx *, const char *);
static int hogan_tag_invalidate_inner(const struct vrt_ctx *, const char *, const char *);
static int hogan_res_copy_digests(struct hogan_sc *, const struct objcore *, struct hg_digest *,
    unsigned, const struct hg_digest **, struct hg_digest **, unsigned *);
static enum hogan_tag_verdict hogan_tag_digests_check(
    struct hogan_sc *, uint64_t, const struct hg_digest *, unsigned, uint64_t *, uint64_t *, int *);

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
	if (sc == NULL || sc->cfg.tags_header == NULL || !sc->tags.purge_started)
		return 0;
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	ready = !sc->tags.uncertain;
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	return ready;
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

/* Whether the body is in piece records. Valid with FA_FINAL, and never true
 * of a placeholder, whose length is 0. */
static inline int hogan_split(const struct hogan_sc *sc, const struct hogan_obj *ho)
{
	return hogan_npieces(hogan_body_len(ho), sc->cfg.piece) > 0;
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

/* The list a listed hogan_res is on. Call with res_mtx held. */
static inline struct hogan_reshead *hogan_res_head(struct hogan_sc *sc, const struct hogan_res *res)
{

	return res->unsaved ? &sc->unsaved_list : &sc->res_list;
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
	VTAILQ_REMOVE(&fs->sc->tags.fetches, fs, list);
	AN(fs->sc->tags.fetch_count);
	fs->sc->tags.fetch_count--;
	PTOK(pthread_mutex_unlock(&fs->sc->tags.order_mtx));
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
	if (sc == NULL || sc->cfg.tags_header == NULL)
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
	if (sc->tags.uncertain || sc->tags.fetch_count == sc->cfg.tag_fetch_limit) {
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
		free(fs);
		return 1;
	}
	if (sc->next_id == UINT64_MAX) {
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
		free(fs);
		return 1;
	}
	hogan_id_promise_locked(sc, 1);
	fs->reservation = sc->next_id++;
	VTAILQ_INSERT_TAIL(&sc->tags.fetches, fs, list);
	sc->tags.fetch_count++;
	PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	vp->priv = fs;
	vp->methods = &hogan_tag_fetch_methods;
	return 0;
}

static struct hogan_fetch_state *hogan_tag_fetch_locked(
    struct hogan_sc *sc, const struct busyobj *bo)
{
	struct hogan_fetch_state *fs;

	VTAILQ_FOREACH (fs, &sc->tags.fetches, list)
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
	if (sc->tags.pending == NULL) {
		HOGAN_PENDING_PROBE_DONE(sc, drop);
		return NULL;
	}
	link = &sc->tags.pending[hogan_tag_pending_bucket(sc, id)];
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

static void hogan_space_locked(struct hogan_sc *sc);

/* Final destruction owns the only path that can discard an uncommitted
 * membership; a cancelled save keeps it. The writer removes it only after
 * its batch commits. Returns whether there was one. */
static int hogan_tag_pending_drop(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_tag_pending *p = NULL, **link;

	hogan_order_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	link = hogan_tag_pending_link_locked(sc, id, 1);
	if (link != NULL && (p = *link) != NULL) {
		*link = p->next;
		if (!p->in_ram) {
			sc->tags.pending_bytes -= p->bytes;
			sc->stats->g_tag_pending_bytes = sc->tags.pending_bytes;
		}
	}
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	if (p == NULL)
		return 0;
	if (p->in_ram) {
		Lck_Lock(&sc->mtx);
		assert(sc->mem_alloc >= (VCL_BYTES)p->bytes);
		sc->mem_alloc -= (VCL_BYTES)p->bytes;
		hogan_space_locked(sc);
		Lck_Unlock(&sc->mtx);
	}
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
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	for (i = 0; i < nids; i++) {
		link = hogan_tag_pending_link_locked(sc, ids[i], 1);
		if (link == NULL || (p = *link) == NULL)
			continue;
		/* Only an object that will not be saved is moved to RAM. */
		AZ(p->in_ram);
		*link = p->next;
		sc->tags.pending_bytes -= p->bytes;
		p->next = dropped;
		dropped = p;
		dropped_n++;
	}
	sc->stats->g_tag_pending_bytes = sc->tags.pending_bytes;
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	while ((p = dropped) != NULL) {
		dropped = p->next;
		hogan_tagset_free(p->set);
		free(p);
	}
	return dropped_n;
}

static void hogan_tag_set_digests(const struct hogan_tagset *set, struct hg_digest *out)
{
	for (unsigned i = 0; i < set->n; i++)
		hg_digest_tag(set->tag[i].ptr, set->tag[i].len, &out[i]);
}

static int hogan_tag_digests_buf(const struct hogan_tagset *set, struct hg_digest *stack_buf,
    unsigned stack_cap, const struct hg_digest **out, struct hg_digest **heap_out, unsigned *nout)
{
	struct hg_digest *buf;

	*out = NULL;
	*heap_out = NULL;
	*nout = 0;
	if (set->n == 0)
		return 0;
	if (set->n <= stack_cap) {
		hogan_tag_set_digests(set, stack_buf);
		*out = stack_buf;
		*nout = set->n;
		return 0;
	}
	buf = malloc((size_t)set->n * sizeof *buf);
	if (buf == NULL)
		return -1;
	hogan_tag_set_digests(set, buf);
	*out = *heap_out = buf;
	*nout = set->n;
	return 0;
}

static int hogan_tag_batch_stale(
    const struct hogan_tag_batch *b, uint64_t id, const struct hg_digest *digests, unsigned n)
{
	for (unsigned i = 0; i < b->n; i++) {
		if (id >= b->entries[i].generation)
			continue;
		for (unsigned j = 0; j < n; j++)
			if (hg_digest_cmp(&b->entries[i].digest, &digests[j]) == 0)
				return 1;
	}
	return 0;
}

/* Caller holds tags.view_mtx. Returns 1 if stale, 0 if clean, -1 on ring overflow. */
static int hogan_tag_ring_stale_locked(const struct hogan_sc *sc, uint64_t since_cseq, uint64_t id,
    const struct hg_digest *digests, unsigned n)
{
	uint64_t delta, k;

	if (hogan_tag_batch_stale(&sc->tags.in_flight, id, digests, n))
		return 1;
	delta = sc->tags.commit_seq - since_cseq;
	if (delta > HOGAN_TAG_COMMIT_RING)
		return -1;
	for (k = 0; k < delta; k++) {
		const struct hogan_tag_batch *b =
		    &sc->tags.commit_ring[(since_cseq + k) % HOGAN_TAG_COMMIT_RING];
		if (hogan_tag_batch_stale(b, id, digests, n))
			return 1;
	}
	return 0;
}

/* Copy pending tag digests under tags.view_mtx into caller storage.
 * Returns 1 if copied, 0 if no pending entry (or race drop), -1 on OOM. */
static int hogan_pending_copy_digests(struct hogan_sc *sc, uint64_t id, struct hg_digest *stack_buf,
    unsigned stack_cap, const struct hg_digest **out, struct hg_digest **heap_out, unsigned *nout)
{
	struct hogan_tag_pending *p;
	struct hg_digest	 *heap = NULL;
	unsigned		  want_n = 0;

	*out = NULL;
	*heap_out = NULL;
	*nout = 0;
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	p = hogan_tag_pending_find_locked(sc, id);
	if (p != NULL && p->set != NULL && p->set->n > 0) {
		if (p->set->n <= stack_cap) {
			hogan_tag_set_digests(p->set, stack_buf);
			*out = stack_buf;
			*nout = p->set->n;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return 1;
		}
		want_n = p->set->n;
	}
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	if (want_n == 0)
		return 0;
	heap = malloc((size_t)want_n * sizeof *heap);
	if (heap == NULL)
		return -1;
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	p = hogan_tag_pending_find_locked(sc, id);
	if (p != NULL && p->set != NULL && p->set->n == want_n) {
		hogan_tag_set_digests(p->set, heap);
		*out = *heap_out = heap;
		*nout = want_n;
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		return 1;
	}
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	free(heap);
	return 0;
}

static const char *hogan_tag_header(
    struct worker *wrk, struct objcore *oc, const struct hogan_sc *sc, int *multiple)
{
	const char *h = NULL, *colon, *value = NULL;
	size_t	    name_len;

	*multiple = 0;
	if (sc->cfg.tags_header == NULL)
		return NULL;
	name_len = strlen(sc->cfg.tags_header);
	while (HTTP_IterHdrPack(wrk, oc, &h)) {
		colon = strchr(h, ':');
		if (colon == NULL || (size_t)(colon - h) != name_len ||
		    strncasecmp(h, sc->cfg.tags_header, name_len))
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
static size_t hogan_evict_unsaved(struct hogan_sc *sc, size_t want, int *more);

/* A saved body wins a tie because its disk copy survives eviction. */
static int hogan_unsaved_older(struct hogan_sc *sc)
{
	struct hogan_res *s, *u;
	int		  r;

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	u = VTAILQ_FIRST(&sc->unsaved_list);
	s = VTAILQ_FIRST(&sc->res_list);
	r = u != NULL && (s == NULL || u->touched < s->touched);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	return r;
}
/* A pass may find only held objects and rotate them past idle victims.
 * Try the other list before giving up, retaining both continuation hints. */
static size_t hogan_evict_round(struct hogan_sc *sc, size_t want, int *more)
{
	size_t freed;
	int    smore = 0, umore = 0;
	int    ufirst = hogan_unsaved_older(sc);

	if (ufirst && (freed = hogan_evict_unsaved(sc, want, &umore)) > 0)
		return freed;
	if ((freed = hogan_evict(sc, want, &smore)) > 0)
		return freed;
	if (!ufirst && (freed = hogan_evict_unsaved(sc, want, &umore)) > 0)
		return freed;
	*more = smore || umore;
	return 0;
}

static uint64_t hogan_obj_ram(const struct object *o);

/* In the buffer it stands for. */
struct hogan_idle {
	struct hogan_idle *next;
};

/* Call with sc->mtx held. Set rather than adjusted: a forced reload takes
 * mem_alloc past mem_max, and these gauges are unsigned. */
static void hogan_space_locked(struct hogan_sc *sc)
{

	assert(sc->idle_bytes == 0 || sc->mem_alloc + sc->idle_bytes <= sc->cfg.mem_max);
	sc->stats->g_idle_bytes = (uint64_t)sc->idle_bytes;
	sc->stats->g_bytes = (uint64_t)sc->mem_alloc;
	if (sc->mem_alloc < sc->cfg.mem_max) {
		sc->stats->g_space = (uint64_t)(sc->cfg.mem_max - sc->mem_alloc);
		sc->stats->g_overcommit_bytes = 0;
	} else {
		sc->stats->g_space = 0;
		sc->stats->g_overcommit_bytes = (uint64_t)(sc->mem_alloc - sc->cfg.mem_max);
	}
}

/* A buffer from the idle list, or NULL when it has none of this size. Call
 * with sc->mtx held, and hogan_space_locked() after it. */
static void *hogan_idle_take_locked(struct hogan_sc *sc, size_t size)
{
	struct hogan_idle *b;

	b = sc->idle;
	if (b == NULL || size != sc->cfg.piece)
		return NULL;
	sc->idle = b->next;
	sc->idle_bytes -= (VCL_BYTES)size;
	sc->stats->c_idle_reuse++;
	return b;
}

/* Whether the idle list took the buffer, which mem_alloc no longer counts.
 * Call with sc->mtx held, and hogan_space_locked() after it. */
static int hogan_idle_put_locked(struct hogan_sc *sc, void *ptr, size_t size)
{
	struct hogan_idle *b = ptr;

	if (sc->cfg.piece == 0 || size != sc->cfg.piece ||
	    sc->mem_alloc + sc->idle_bytes + (VCL_BYTES)size > sc->cfg.mem_max)
		return 0;
	b->next = sc->idle;
	sc->idle = b;
	sc->idle_bytes += (VCL_BYTES)size;
	return 1;
}

/* Count bytes against the RAM size, with sc->mtx held. Returns the idle
 * buffers there is no room for any more, for hogan_idle_free() once the lock
 * is released. */
static struct hogan_idle *hogan_ram_charge_locked(struct hogan_sc *sc, size_t bytes)
{
	struct hogan_idle *b, *drop = NULL;

	sc->mem_alloc += (VCL_BYTES)bytes;
	while ((b = sc->idle) != NULL && sc->mem_alloc + sc->idle_bytes > sc->cfg.mem_max) {
		sc->idle = b->next;
		sc->idle_bytes -= (VCL_BYTES)sc->cfg.piece;
		b->next = drop;
		drop = b;
	}
	hogan_space_locked(sc);
	return drop;
}

static void hogan_idle_free(struct hogan_idle *drop)
{
	struct hogan_idle *b;

	while ((b = drop) != NULL) {
		drop = b->next;
		free(b);
	}
}

enum hogan_alloc_mode {
	/* Fetches: fail when dropping objects cannot make room. A fetch whose
	 * own evictions have freed at least its size takes that room even if
	 * other allocations used it first (c_fetch_over). Otherwise, with
	 * every fetch evicting at a small RAM size, concurrent fetches keep
	 * taking each other's room until one runs out of retries and its
	 * fetch fails. The overshoot is at most one allocation per concurrent
	 * fetch, and later allocations drop it again. */
	HA_FETCH,
	/* Delivery reloads hold a stripe that slimming can need. Allocate
	 * without eviction, then reclaim the excess after releasing it.
	 * If all other bodies are held, keep the excess rather than truncate
	 * a response whose headers may already have been sent. */
	HA_FORCE,
	/* Attribute reloads: never drop anything and never refuse for lack
	 * of room. They may run under oh->mtx, where dropping objects could
	 * pick one on the same objhead, and their callers assert on a missing
	 * attribute. The writer thread drops the overshoot afterwards
	 * (hogan_reclaim()). */
	HA_NOEVICT,
};

/* *over is set when the allocation took mem_alloc past mem_max. Only
 * malloc failure refuses HA_FORCE and HA_NOEVICT allocations. */
static struct storage *hogan_alloc_ram(
    struct hogan_sc *sc, size_t size, enum hogan_alloc_mode mode, int *over)
{
	struct hogan_st	  *hs;
	struct hogan_idle *drop = NULL;
	unsigned	   attempt, tries = 0, empty = 0;
	size_t		   want, freed = 0, f;
	int		   ok = 0, last = 0, nofree = 0, wentover = 0, more;
	void		  *p = NULL;

	assert(size <= UINT_MAX);

	for (attempt = 0;; attempt++) {
		Lck_Lock(&sc->mtx);
		if (attempt == 0)
			sc->stats->c_req++;
		if (sc->mem_alloc + (VCL_BYTES)size <= sc->cfg.mem_max) {
			ok = 1;
		} else if (mode != HA_FETCH) {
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
			p = hogan_idle_take_locked(sc, size);
			drop = hogan_ram_charge_locked(sc, size);
		} else if (sc->mem_alloc > sc->cfg.mem_max) {
			/* Drop the overshoot too. Otherwise each allocation
			 * only drops its own size, and the overshoot stays
			 * until objects are freed. */
			want += (size_t)(sc->mem_alloc - sc->cfg.mem_max);
		}
		Lck_Unlock(&sc->mtx);
		if (ok)
			break;
		if (last)
			return NULL;
		/* Concurrent allocators can take reclaimed room first. Limit
		 * successful retries, but look past bounded runs of held or
		 * empty objects on both lists before declaring RAM unavailable. */
		if (tries >= 4) {
			last = 1;
		} else if ((f = hogan_evict_round(sc, want, &more)) > 0) {
			freed += f;
			tries++;
		} else if (!more || ++empty >= HOGAN_EVICT_EMPTY) {
			last = 1;
			nofree = 1;
		}
	}

	hogan_idle_free(drop);
	if (p == NULL)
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

/* A segment for a piece that may be kept, not counted against the RAM size
 * until hogan_seg_count(): one read ahead belongs to nobody until the
 * delivery gets to it. Returns NULL only when malloc fails. */
static struct storage *hogan_seg_new(struct hogan_sc *sc, size_t size)
{
	struct hogan_st *hs;
	void		*p;

	assert(size > 0 && size <= UINT_MAX);
	Lck_Lock(&sc->mtx);
	sc->stats->c_req++;
	p = hogan_idle_take_locked(sc, size);
	hogan_space_locked(sc);
	Lck_Unlock(&sc->mtx);
	if (p == NULL)
		p = malloc(size);
	ALLOC_OBJ(hs, HOGAN_ST_MAGIC);
	if (p == NULL || hs == NULL) {
		free(p);
		free(hs);
		Lck_Lock(&sc->mtx);
		sc->stats->c_fail++;
		Lck_Unlock(&sc->mtx);
		return NULL;
	}
	hs->sc = sc;
	hs->s.magic = STORAGE_MAGIC;
	hs->s.priv = hs;
	hs->s.ptr = p;
	hs->s.space = (unsigned)size;
	return &hs->s;
}

/* Count a segment from hogan_seg_new(), like an HA_FORCE allocation. Returns
 * whether that went past the RAM size. */
static int hogan_seg_count(struct storage *st)
{
	struct hogan_st	  *hs;
	struct hogan_sc	  *sc;
	struct hogan_idle *drop;
	int		   over;

	CHECK_OBJ_NOTNULL(st, STORAGE_MAGIC);
	CAST_OBJ_NOTNULL(hs, st->priv, HOGAN_ST_MAGIC);
	AZ(hs->sz);
	sc = hs->sc;
	hs->sz = st->space;
	Lck_Lock(&sc->mtx);
	drop = hogan_ram_charge_locked(sc, hs->sz);
	over = sc->mem_alloc > sc->cfg.mem_max;
	Lck_Unlock(&sc->mtx);
	hogan_idle_free(drop);
	return over;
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
	void		*p;

	CHECK_OBJ_NOTNULL(s, STORAGE_MAGIC);
	CAST_OBJ_NOTNULL(hs, s->priv, HOGAN_ST_MAGIC);
	sc = hs->sc;
	assert(hs->sz == hs->s.space || hs->sz == 0);
	p = hs->s.ptr;
	Lck_Lock(&sc->mtx);
	assert(sc->mem_alloc >= (VCL_BYTES)hs->sz);
	sc->mem_alloc -= hs->sz;
	if (hogan_idle_put_locked(sc, p, hs->s.space))
		p = NULL;
	hogan_space_locked(sc);
	Lck_Unlock(&sc->mtx);
	free(p);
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
	struct hogan_res  *res;
	struct hg_digest  *buf;
	struct hogan_idle *drop;
	size_t		   sz;
	int		   over = 0, attached = 0;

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
	drop = hogan_ram_charge_locked(sc, sz);
	over = (sc->mem_alloc > sc->cfg.mem_max);
	Lck_Unlock(&sc->mtx);
	hogan_idle_free(drop);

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

/* An object that will not be saved holds its tag membership until it is
 * freed, which may be its whole TTL. tag_pending_limit bounds what awaits a
 * save, and enough such objects would fill it and fail every new tagged
 * fetch, so the membership's bytes are counted against the RAM size
 * instead. The entry itself stays in tags.pending, where freshness checks
 * and purges read it; hogan_tag_pending_drop() gives the bytes back.
 *
 * A caller reference or HQ_COPYING keeps final destruction from coming
 * between the move and the charge. */
static void hogan_tag_pending_to_ram(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_tag_pending *p;
	struct hogan_idle	 *drop;
	size_t			  bytes = 0;
	int			  over;

	hogan_order_lock(sc);
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	p = hogan_tag_pending_find_locked(sc, id);
	if (p != NULL && !p->in_ram) {
		p->in_ram = 1;
		bytes = p->bytes;
		assert(sc->tags.pending_bytes >= bytes);
		sc->tags.pending_bytes -= bytes;
		sc->stats->g_tag_pending_bytes = sc->tags.pending_bytes;
	}
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	if (bytes == 0)
		return;
	Lck_Lock(&sc->mtx);
	drop = hogan_ram_charge_locked(sc, bytes);
	over = (sc->mem_alloc > sc->cfg.mem_max);
	Lck_Unlock(&sc->mtx);
	hogan_idle_free(drop);
	if (over)
		hogan_reclaim_wake(sc);
}

/* Copy resident digests under res_mtx (never nested with tags.view_mtx or
 * order_mtx) into stack_buf (if n <= stack_cap) or a heap allocation. Returns
 * 1 if copied, 0 if absent or OOM. */
static int hogan_res_copy_digests(struct hogan_sc *sc, const struct objcore *oc,
    struct hg_digest *stack_buf, unsigned stack_cap, const struct hg_digest **out,
    struct hg_digest **heap_out, unsigned *nout)
{
	struct hogan_res *res;
	struct hg_digest *heap;
	unsigned	  want_n = 0;

	*out = NULL;
	*heap_out = NULL;
	*nout = 0;
	if (oc == NULL)
		return 0;
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	res = hogan_res_of(oc);
	if (res != NULL && res->digests != NULL && res->ndigests > 0) {
		if (res->ndigests <= stack_cap) {
			*nout = res->ndigests;
			memcpy(stack_buf, res->digests, (size_t)*nout * sizeof stack_buf[0]);
			*out = stack_buf;
			PTOK(pthread_mutex_unlock(&sc->res_mtx));
			return 1;
		}
		want_n = res->ndigests;
	}
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	if (want_n == 0)
		return 0;
	heap = malloc((size_t)want_n * sizeof *heap);
	if (heap == NULL)
		return 0;
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	res = hogan_res_of(oc);
	if (res != NULL && res->digests != NULL && res->ndigests == want_n) {
		*nout = want_n;
		memcpy(heap, res->digests, (size_t)want_n * sizeof *heap);
		*out = *heap_out = heap;
		PTOK(pthread_mutex_unlock(&sc->res_mtx));
		return 1;
	}
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	free(heap);
	return 0;
}

static VCL_BYTES hogan_free_space(const struct stevedore *stv)
{
	struct hogan_sc *sc;
	VCL_BYTES	 used;

	CAST_OBJ_NOTNULL(sc, stv->priv, HOGAN_SC_MAGIC);
	/* Read once, unlocked: a forced reload can put it past mem_max. */
	used = __atomic_load_n(&sc->mem_alloc, __ATOMIC_RELAXED);
	return used < sc->cfg.mem_max ? sc->cfg.mem_max - used : 0;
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
 * leaves RAM full of these. Skipping them makes every allocation fail until
 * the expiry thread frees them, and fetches fail mid-body meanwhile.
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

/* With oh->mtx held: whether the expiry thread's reference is the only one,
 * so that nobody is reading the object and nobody can start until the lock
 * is released. */
static inline int hogan_idle_locked(const struct objcore *oc)
{

	return oc->refcnt == 1 && oc->boc == NULL && (oc->exp_flags & OC_EF_REFD) &&
	    !(oc->flags & (OC_F_BUSY | OC_F_PRIVATE));
}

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

	written = __atomic_load_n(&sc->q.written_seq, __ATOMIC_ACQUIRE);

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
		if (!hogan_idle_locked(oc)) {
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

/* Make room with finished objects that were not saved. Nothing on disk
 * could bring one back, so it cannot be left as a stub: it is removed from
 * the cache, the way Vinyl's LRU removes an object, but with a victim of
 * hogan's choosing. Vinyl's LRU takes the least recently used object of
 * all, which is mostly a stub, and frees no RAM. HSH_Snipe() marks an
 * object dying and takes a reference if the expiry thread's reference is
 * the only one, ObjSlim() frees the body (hogan_slim()), and the last
 * reference frees the rest.
 *
 * res_mtx plays the part of Vinyl's LRU lock: hogan_objfree() takes it to
 * unlink the object before the objcore goes, so a listed object is still
 * there while HSH_Snipe() looks at it. Nothing is slimmed or released under
 * it, because the last reference runs hogan_objfree() on this thread.
 *
 * An object that is dying already (purged, or replaced by a newer fetch)
 * cannot be sniped, and until the expiry thread reaches it its body would
 * hold RAM that nothing here could free; after a purge of many objects
 * that is most of the RAM. Its body is freed in place, under the locks and
 * tests hogan_evict() uses: with only the expiry thread's reference left
 * nobody is reading it, and no lookup returns a dying object. A reference
 * taken later without a lookup (the reaper's, by id) reads no body.
 * struct object stays for whoever reads an attribute before the free,
 * which also takes the bytes off the unsaved count.
 *
 * Only for the allocations Vinyl makes through hogan_alloc(), for a fetch or
 * a delivery buffer, and after a delivery reload releases its locks:
 * ObjSlim() waits for the
 * victim's reload stripe and the release for its oh->mtx, and a reload
 * allocates holding either.
 *
 * *more is set as by hogan_evict(): the pass stopped at HOGAN_EVICT_SCAN
 * entries with entries left that it had not looked at. Only what a slim or
 * a body freed in place gives back counts as freed. */
static size_t hogan_evict_unsaved(struct hogan_sc *sc, size_t want, int *more)
{
	struct storagehead victims;
	struct storage	  *st, *stn;
	struct worker	  *wrk;
	struct hogan_res  *res, *kept = NULL;
	struct objcore	  *oc, *sniped[HOGAN_EVICT_SCAN];
	struct objhead	  *oh;
	struct object	  *o;
	struct hogan_obj  *ho;
	pthread_mutex_t	  *stripe;
	unsigned	   scanned = 0, n = 0, ndead = 0, i;
	size_t		   freed = 0, before;
	int		   took, seen = 0;

	*more = 0;
	wrk = THR_GetWorker();
	if (wrk == NULL)
		return 0;
	VTAILQ_INIT(&victims);
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	while (freed < want && scanned++ < HOGAN_EVICT_SCAN) {
		res = VTAILQ_FIRST(&sc->unsaved_list);
		if (res == NULL || res == kept) {
			seen = 1;
			break;
		}
		VTAILQ_REMOVE(&sc->unsaved_list, res, list);
		oc = res->oc;
		CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
		/* An object is only listed with an objhead (hogan_bocdone()). */
		oh = oc->objhead;
		CHECK_OBJ_NOTNULL(oh, OBJHEAD_MAGIC);
		/* Never a stub: eviction only makes stubs of saved objects. */
		CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
		before = freed;
		took = HSH_Snipe(wrk, oc);
		if (took) {
			/* What the slim frees. Its own storage goes with the
			 * last reference, which may not be ours. */
			freed += hogan_obj_ram(o) - o->objstore->space;
			sniped[n++] = oc;
		} else if (!Lck_Trylock(&oh->mtx)) {
			ho = hogan_ho(oc);
			stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
			took = (oc->flags & OC_F_DYING) && hogan_idle_locked(oc) &&
			    !pthread_mutex_trylock(stripe);
			if (took && (hogan_flags(ho) & HO_F_EXPIRING)) {
				PTOK(pthread_mutex_unlock(stripe));
				took = 0;
			}
			if (took) {
				VTAILQ_FOREACH (st, &o->list, list)
					freed += st->space;
				VTAILQ_CONCAT(&victims, &o->list, list);
				if (o->aa_esidata != NULL) {
					CHECK_OBJ(o->aa_esidata, STORAGE_MAGIC);
					freed += o->aa_esidata->space;
					VTAILQ_INSERT_TAIL(&victims, o->aa_esidata, list);
					o->aa_esidata = NULL;
				}
				PTOK(pthread_mutex_unlock(stripe));
				/* Vinyl's LRU may have slimmed it already. */
				if (freed > before)
					ndead++;
			}
			Lck_Unlock(&oh->mtx);
		}
		if (!took) {
			/* In use: look further on the next pass. */
			VTAILQ_INSERT_TAIL(&sc->unsaved_list, res, list);
			if (kept == NULL)
				kept = res;
			continue;
		}
		res->unsaved = 0;
		hogan_flag_clear(hogan_ho(oc), HO_F_LISTED);
	}
	*more = (freed < want && !seen);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));

	for (i = 0; i < n; i++) {
		oc = sniped[i];
		ObjSlim(wrk, oc);
		(void)HSH_DerefObjCore(wrk, &oc);
	}
	VTAILQ_FOREACH_SAFE (st, &victims, list, stn) {
		VTAILQ_REMOVE(&victims, st, list);
		hogan_free(st);
	}
	if (n > 0)
		HSTAT_ADD(sc, c_unsaved_evict, n);
	if (ndead > 0)
		HSTAT_ADD(sc, c_unsaved_evict_dead, ndead);
	return freed;
}

/* A delivery holds its object but no eviction or reload lock here. Reclaim
 * only the actual excess, so concurrent readers of one stub do not each
 * evict an estimated body before discovering that another reader loaded it.
 * Each reload reclaims at most its own allocations when concurrent reloads
 * observe the same excess; whole-object victims can exceed that target.
 * need is room to leave free besides. Returns whether there is less. */
static int hogan_reclaim_delivery(struct hogan_sc *sc, size_t need, size_t budget)
{
	size_t	 over, freed;
	unsigned tries = 0, empty = 0;
	int	 more;

	for (;;) {
		Lck_Lock(&sc->mtx);
		over = sc->mem_alloc + (VCL_BYTES)need > sc->cfg.mem_max
		    ? (size_t)(sc->mem_alloc + (VCL_BYTES)need - sc->cfg.mem_max)
		    : 0;
		Lck_Unlock(&sc->mtx);
		if (over == 0 || tries >= 4 || budget == 0)
			return over != 0;
		if ((freed = hogan_evict_round(sc, over < budget ? over : budget, &more)) > 0) {
			budget = freed < budget ? budget - freed : 0;
			tries++;
		} else if (!more || ++empty >= HOGAN_EVICT_EMPTY)
			return 1;
	}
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

/* Shift past the low 8 bits already used to select one of the 256 shards so
 * entries within a shard spread uniformly instead of clustering on slot 0. */
static size_t hogan_reg_slot(uint64_t id, size_t capacity)
{
	return (hogan_mix(id) >> 8) & (capacity - 1);
}

/* Slots contain only objcore pointers. Immutable ids live in stubs.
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

	r = &sc->reg[hogan_mix(ho->id) & (HOGAN_REG_BUCKETS - 1)];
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

	if (!(hogan_flags(ho) & HO_F_REGISTERED))
		return;
	r = &sc->reg[hogan_mix(ho->id) & (HOGAN_REG_BUCKETS - 1)];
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
		/* Pull next back into hole if hole lies closer to next's home
		 * slot in circular probe distance, preserving linear-probe chains. */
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

/* Look up an object by id and take a hash reference while holding r->mtx.
 * OEV_EXPIRE calls hogan_reg_remove() and waits on r->mtx before expiry drops
 * its reference, so any oc still present here has oc->refcnt > 0 for HSH_Ref().
 * Lock order: r->mtx -> oh->mtx (HSH_Ref() acquires oc->objhead->mtx). */
static struct objcore *hogan_reg_ref(struct hogan_sc *sc, uint64_t id)
{
	struct hogan_reg *r;
	struct objcore	 *oc = NULL;
	size_t		  pos;

	r = &sc->reg[hogan_mix(id) & (HOGAN_REG_BUCKETS - 1)];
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

/* Evaluate whether any tag digest of an object/reservation with sequence id
 * was purged after id (id < generation), without holding tags.order_mtx or
 * tags.view_mtx across RocksDB lookups.
 *
 * Linearizability protocol across concurrent hogan_tag_generation_write():
 *  1. Phase 1 (tags.view_mtx): check uncertain, fast-path
 *     id > gen_high (no purge newer than id exists), capture commit_seq as
 *     cseq0, and check tags.in_flight (purges published before rocksdb_write()).
 *     Because the purger updates all 3 partitions of tags.filter before
 *     releasing tags.view_mtx, locking tags.view_mtx here synchronizes-with
 *     every prior purge and guarantees the unlocked filter queries in Phase 2
 *     observe an upper bound >= every purge that started before Phase 1.
 *  2. Phase 2 (unlocked): for each digest, query tags.filter (acquire loads,
 *     min across 3 partitions). If est <= id, no purge before Phase 1 can have
 *     invalidated that tag, so skip RocksDB. Otherwise run an exact point Get
 *     in cf_tag_gen; any read/decode error fails closed with HTG_UNAVAILABLE.
 *  3. Phase 3 (tags.view_mtx): recheck uncertain and scan
 *     tags.in_flight plus commit_ring[cseq0..commit_seq) for any purge that
 *     started or committed after Phase 1. If more than HOGAN_TAG_COMMIT_RING
 *     batches committed during Phase 2, retry (up to 5 attempts) before
 *     failing closed with HTG_UNAVAILABLE.
 *
 * On HTG_FRESH, *epochp and *cseqp record the Phase 3 tags.view_mtx state so
 * callers can memoize verdicts (hogan_tag_stale) or revalidate against
 * commit_ring under tags.order_mtx + tags.view_mtx (hogan_tag_register,
 * hogan_pub_judge). */
static enum hogan_tag_verdict hogan_tag_digests_check(struct hogan_sc *sc, uint64_t id,
    const struct hg_digest *digests, unsigned n, uint64_t *epochp, uint64_t *cseqp, int *uncertainp)
{
	int uncertain = 0;

	if (epochp != NULL)
		*epochp = 0;
	if (cseqp != NULL)
		*cseqp = 0;
	if (uncertainp != NULL)
		*uncertainp = 0;

	for (unsigned attempt = 0; attempt < 5; attempt++) {
		uint64_t cseq0;
		int	 r;

		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		uncertain = sc->tags.uncertain;
		if (uncertain) {
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			if (uncertainp != NULL)
				*uncertainp = uncertain;
			return HTG_UNAVAILABLE;
		}
		if (id == 0) {
			if (epochp != NULL)
				*epochp = sc->tags.epoch;
			if (cseqp != NULL)
				*cseqp = sc->tags.commit_seq;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return HTG_STALE;
		}
		if (n == 0 || id > sc->tags.gen_high) {
			if (epochp != NULL)
				*epochp = sc->tags.epoch;
			if (cseqp != NULL)
				*cseqp = sc->tags.commit_seq;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return HTG_FRESH;
		}
		cseq0 = sc->tags.commit_seq;
		if (hogan_tag_batch_stale(&sc->tags.in_flight, id, digests, n)) {
			if (epochp != NULL)
				*epochp = sc->tags.epoch;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return HTG_STALE;
		}
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));

		/* Strictly unlocked filter check and exact RocksDB cf_tag_gen lookups. */
		for (unsigned i = 0; i < n; i++) {
			size_t	 vl = 0;
			char	*val = NULL, *err = NULL;
			uint64_t gen;

			HSTAT_ADD(sc, c_tag_digests_checked, 1);
			if (sc->tags.filter_enabled &&
			    hogan_tag_filter_query_upper_bound(&sc->tags.filter, &digests[i]) <=
				id) {
				HSTAT_ADD(sc, c_tag_filter_skip, 1);
				continue;
			}
			HSTAT_ADD(sc, c_tag_gen_lookup, 1);
#ifdef HOGAN_DEBUG
			if (sc->test_tag_gen_read_fail != NULL &&
			    access(sc->test_tag_gen_read_fail, F_OK) == 0) {
				HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
				return HTG_UNAVAILABLE;
			}
#endif
			val = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_tag_gen,
			    (const char *)digests[i].bytes, HG_DIGEST_LEN, &vl, &err);
			if (err != NULL) {
				rocksdb_free(err);
				if (val != NULL)
					rocksdb_free(val);
				HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
				return HTG_UNAVAILABLE;
			}
			if (val != NULL) {
				if (vl != 8) {
					rocksdb_free(val);
					HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
					return HTG_UNAVAILABLE;
				}
				gen = hogan_key_id(val);
				rocksdb_free(val);
				if (gen == 0 || gen == UINT64_MAX) {
					HSTAT_ADD(sc, c_tag_gen_read_fail, 1);
					return HTG_UNAVAILABLE;
				}
				if (id < gen) {
					HSTAT_ADD(sc, c_tag_gen_match, 1);
					if (epochp != NULL) {
						PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
						*epochp = sc->tags.epoch;
						PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
					}
					return HTG_STALE;
				}
			}
		}

#ifdef HOGAN_DEBUG
		if (sc->test_tag_lookup_gate != NULL)
			hogan_test_gate(sc->test_tag_lookup_gate);
#endif
		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		uncertain = sc->tags.uncertain;
		if (uncertain) {
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			if (uncertainp != NULL)
				*uncertainp = uncertain;
			return HTG_UNAVAILABLE;
		}
		r = hogan_tag_ring_stale_locked(sc, cseq0, id, digests, n);
		if (r == 1) {
			if (epochp != NULL)
				*epochp = sc->tags.epoch;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return HTG_STALE;
		}
		if (r == 0) {
			if (epochp != NULL)
				*epochp = sc->tags.epoch;
			if (cseqp != NULL)
				*cseqp = sc->tags.commit_seq;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			return HTG_FRESH;
		}
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	}
	return HTG_UNAVAILABLE;
}

/* Obtain 304 source digests strictly outside tags.order_mtx / tags.view_mtx /
 * oh->mtx / q.mtx. Lookup order is resident slice (when stale_oc is pinned) ->
 * pending uncommitted save -> RocksDB cf_fixed. Returns 0 on success (*out_n == 0
 * if no check needed), 1 to reject/fail closed (dying, missing/corrupt cf_fixed,
 * or OOM). */
static int hogan_tag_304_src_prepare(struct hogan_sc *sc, const struct hogan_304_src *src,
    const struct objcore *stale_oc, struct hg_digest *stack_buf, unsigned stack_cap,
    const struct hg_digest **out_digests, struct hg_digest **heap_out, unsigned *out_n)
{
	struct hogan_fixed	fixed;
	const struct hg_digest *digests;
	struct hg_digest       *heap;
	char			key[8], *value, *err = NULL;
	size_t			len;
	unsigned		n = 0;
	int			pr;

	*out_digests = NULL;
	*heap_out = NULL;
	*out_n = 0;
	if (!src->present)
		return 0;
	if (src->dying)
		return 1;
	if (src->stv != sc->stv || !src->tagged)
		return 0;
	if (src->id == 0)
		return 1;
	if (stale_oc != NULL &&
	    hogan_res_copy_digests(
		sc, stale_oc, stack_buf, stack_cap, out_digests, heap_out, out_n))
		return *out_n == 0 ? 1 : 0;
	pr = hogan_pending_copy_digests(
	    sc, src->id, stack_buf, stack_cap, out_digests, heap_out, out_n);
	if (pr < 0)
		return 1;
	if (pr > 0)
		return *out_n == 0 ? 1 : 0;
	hogan_key(src->id, key);
	value = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_fixed, key, sizeof key, &len, &err);
	if (err != NULL || value == NULL ||
	    hogan_fixed_tags(value, len, &fixed, &digests, &n) != 0 || n == 0) {
		if (err != NULL)
			rocksdb_free(err);
		if (value != NULL)
			rocksdb_free(value);
		return 1;
	}
	if (n <= stack_cap) {
		memcpy(stack_buf, digests, (size_t)n * sizeof stack_buf[0]);
		*out_digests = stack_buf;
		*out_n = n;
		rocksdb_free(value);
		return 0;
	}
	heap = malloc((size_t)n * sizeof *heap);
	if (heap == NULL) {
		rocksdb_free(value);
		return 1;
	}
	memcpy(heap, digests, (size_t)n * sizeof *heap);
	rocksdb_free(value);
	*out_digests = *heap_out = heap;
	*out_n = n;
	return 0;
}

static enum hogan_tag_verdict hogan_tag_304_src_check(struct hogan_sc *sc,
    const struct hogan_304_src *src, const struct objcore *stale_oc, struct hg_digest *stack_buf,
    unsigned stack_cap, const struct hg_digest **out_digests, struct hg_digest **heap_out,
    unsigned *out_n, uint64_t *cseqp)
{
	*out_digests = NULL;
	*heap_out = NULL;
	*out_n = 0;
	if (cseqp != NULL)
		*cseqp = 0;
	if (!src->present)
		return HTG_FRESH;
	if (src->dying)
		return HTG_STALE;
	if (src->stv != sc->stv || !src->tagged)
		return HTG_FRESH;
	if (src->id == 0)
		return HTG_STALE;
	/* Fast path: when no purge newer than src->id has been published, skip
	 * reading cf_fixed; callers revalidate src->id > gen_high under
	 * tags.order_mtx + tags.view_mtx and retry if a purge arrived meanwhile. */
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	if (sc->tags.uncertain) {
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		return HTG_UNAVAILABLE;
	}
	if (src->id > sc->tags.gen_high) {
		if (cseqp != NULL)
			*cseqp = sc->tags.commit_seq;
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		return HTG_FRESH;
	}
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	if (hogan_tag_304_src_prepare(
		sc, src, stale_oc, stack_buf, stack_cap, out_digests, heap_out, out_n) != 0)
		return HTG_STALE;
	if (*out_n == 0)
		return HTG_FRESH;
	return hogan_tag_digests_check(sc, src->id, *out_digests, *out_n, NULL, cseqp, NULL);
}

/* Caller holds tags.view_mtx. Revalidates a 304 source after an unlocked
 * hogan_tag_304_src_check() returned HTG_FRESH. src_n == 0 signals that the
 * check took the gen_high fast path without reading digests, so revalidation
 * checks src->id > gen_high instead of scanning the commit ring. Returns 0 if
 * clean, 1 if stale, or -1 to retry (a purge crossed the shortcut or the ring
 * wrapped). */
static int hogan_tag_304_revalidate_locked(const struct hogan_sc *sc,
    const struct hogan_304_src *src, uint64_t src_cseq, const struct hg_digest *src_d,
    unsigned src_n)
{
	if (!src->present || src->stv != sc->stv || !src->tagged)
		return 0;
	if (src_n == 0)
		return src->id > sc->tags.gen_high ? 0 : -1;
	return hogan_tag_ring_stale_locked(sc, src_cseq, src->id, src_d, src_n);
}

/* Parse exactly one stored response header. Repeated fields are rejected so
 * an application cannot accidentally publish only the first tag set. Runs
 * unlocked tag-filter and exact RocksDB checks before taking tags.order_mtx. */
static int hogan_tag_register(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho)
{
	const char		 *value;
	struct hogan_tagset	 *set;
	struct hogan_tag_pending *p = NULL;
	struct hogan_fetch_state *fs;
	struct busyobj		 *bo;
	struct hogan_304_src	  src;
	struct hg_digest	  set_stack[16], src_stack[16];
	const struct hg_digest	 *set_d = NULL, *src_d = NULL;
	struct hg_digest	 *set_heap = NULL, *src_heap = NULL;
	unsigned		  set_n = 0, src_n = 0, bucket;
	size_t			  bytes = 0;
	uint64_t		  set_cseq = 0, src_cseq = 0;
	char			 *err = NULL;
	int			  multiple, has_src, ok = 0;

	if (sc->cfg.tags_header == NULL)
		return 1;
	value = hogan_tag_header(wrk, oc, sc, &multiple);
	if (multiple)
		return 0;
	bo = THR_GetBusyobj();
	has_src = bo != NULL && bo->was_304;
	if (has_src)
		hogan_304_src_copy(&src, bo->stale_oc);

	if (value == NULL) {
		if (!has_src)
			return 1;
		for (unsigned attempt = 0; attempt < 5; attempt++) {
			enum hogan_tag_verdict sv;
			int		       r;

			sv = hogan_tag_304_src_check(sc, &src, bo->stale_oc, src_stack, 16, &src_d,
			    &src_heap, &src_n, &src_cseq);
			if (sv != HTG_FRESH) {
				free(src_heap);
				src_heap = NULL;
				return 0;
			}
			hogan_order_lock(sc);
			PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
			if (sc->tags.uncertain || src.dying ||
			    (bo->stale_oc != NULL && (bo->stale_oc->flags & OC_F_DYING))) {
				PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
				PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
				free(src_heap);
				return 0;
			}
			r = hogan_tag_304_revalidate_locked(sc, &src, src_cseq, src_d, src_n);
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
			free(src_heap);
			src_heap = NULL;
			if (r == 0)
				return 1;
			if (r == 1)
				return 0;
		}
		return 0;
	}

	set = hogan_tags_parse(
	    value, strlen(value), sc->cfg.tag_max_count, sc->cfg.tag_max_bytes, &err);
	free(err);
	/* hogan_tags_parse() enforces this store's 512-tag maximum. Keep the
	 * independent guard so a future caller cannot make this accounting wrap. */
	if (set == NULL || set->n == 0 || set->n > 512) {
		hogan_tagset_free(set);
		return 0;
	}
	bytes = sizeof *p + sizeof *set + set->n * sizeof set->tag[0];
	if (set->bytes > SIZE_MAX - bytes) {
		hogan_tagset_free(set);
		return 0;
	}
	bytes += set->bytes;
	/* Deduplication reduces the visible set without shrinking its allocation. */
	if (set->allocated_bytes > bytes - sizeof *p)
		bytes = sizeof *p + set->allocated_bytes;
	if (bytes > sc->cfg.tag_pending_limit ||
	    hogan_tag_digests_buf(set, set_stack, 16, &set_d, &set_heap, &set_n) != 0) {
		free(set_heap);
		hogan_tagset_free(set);
		return 0;
	}
	p = calloc(1, sizeof *p);
	if (p == NULL) {
		free(set_heap);
		hogan_tagset_free(set);
		return 0;
	}
	p->id = ho->id;
	p->bytes = bytes;
	p->set = set;

	/* Retry up to 5 times if a concurrent purge wraps the commit ring or
	 * invalidates the 304 gen_high fast path; a verified stale verdict (1)
	 * breaks immediately to reject publication. */
	for (unsigned attempt = 0; attempt < 5; attempt++) {
		enum hogan_tag_verdict sv;
		int		       r_set, r_src = 0;

		if (hogan_tag_digests_check(sc, ho->id, set_d, set_n, NULL, &set_cseq, NULL) !=
		    HTG_FRESH)
			break;
		if (has_src) {
			free(src_heap);
			src_heap = NULL;
			sv = hogan_tag_304_src_check(sc, &src, bo->stale_oc, src_stack, 16, &src_d,
			    &src_heap, &src_n, &src_cseq);
			if (sv != HTG_FRESH)
				break;
		}
		hogan_order_lock(sc);
		fs = hogan_tag_fetch_locked(sc, bo);
		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		/* Re-verify reservation ownership under order_mtx + view_mtx:
		 * an unreserved fetch got a fresh next_id in hogan_stub_new()
		 * and must be rejected here because ho->id != fs->reservation. */
		if (sc->tags.uncertain || fs == NULL || fs->bo->fetch_objcore != oc ||
		    fs->reservation == 0 || ho->id != fs->reservation ||
		    (has_src &&
			(src.dying ||
			    (bo->stale_oc != NULL && (bo->stale_oc->flags & OC_F_DYING)))) ||
		    sc->tags.pending_bytes > sc->cfg.tag_pending_limit - bytes) {
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
			break;
		}
		r_set = hogan_tag_ring_stale_locked(sc, set_cseq, fs->reservation, set_d, set_n);
		if (r_set == 0 && has_src)
			r_src = hogan_tag_304_revalidate_locked(sc, &src, src_cseq, src_d, src_n);
		if (r_set == 1 || r_src == 1) {
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
			break;
		}
		if (r_set == -1 || r_src == -1) {
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
			PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
			continue;
		}
		p->reservation = fs->reservation;
		AN(sc->tags.pending);
		bucket = hogan_tag_pending_bucket(sc, ho->id);
		p->next = sc->tags.pending[bucket];
		sc->tags.pending[bucket] = p;
		sc->tags.pending_bytes += bytes;
		sc->stats->g_tag_pending_bytes = sc->tags.pending_bytes;
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
		ok = 1;
		break;
	}
	free(src_heap);
	free(set_heap);
	if (!ok) {
		hogan_tagset_free(set);
		free(p);
		return 0;
	}
	hogan_flag_set(ho, HO_F_TAGGED);
	return 1;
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

/* Every record of one object, in every column family keyed by id, and the
 * pieces of its body. The pieces go one by one: a range delete for each
 * object deleted would leave as many range tombstones for every later read
 * to look through. Bound the batch even if a rejected record claims a
 * huge length. A range covers all its pieces without trusting that length. */
static void hogan_wb_delete(
    const struct hogan_sc *sc, rocksdb_writebatch_t *wb, uint64_t id, uint64_t body_len)
{
	char	 key[8], pkey[HOGAN_PIECE_KEY];
	uint64_t k, n;
	unsigned u;

	hogan_key(id, key);
	for (u = 0; u < HOGAN_OBJ_CFS; u++)
		rocksdb_writebatch_delete_cf(wb, sc->obj_cfs[u], key, sizeof key);
	n = hogan_npieces(body_len, sc->cfg.piece);
	if (n > HOGAN_MAX_POINT_DELETES || (body_len == HOGAN_LEN_UNKNOWN && sc->cfg.piece)) {
		/* No object is ever given this id. */
		assert(id < UINT64_MAX);
		hogan_piece_key(id, 0, pkey);
		hogan_key(id + 1, key);
		rocksdb_writebatch_delete_range_cf(
		    wb, sc->cf_body, pkey, sizeof pkey, key, sizeof key);
		return;
	}
	for (k = 0; k < n; k++) {
		hogan_piece_key(id, k, pkey);
		rocksdb_writebatch_delete_cf(wb, sc->cf_body, pkey, sizeof pkey);
	}
}

/* After the final close, when the writer has gone. */
static void hogan_db_delete(struct hogan_sc *sc, uint64_t id, uint64_t body_len)
{
	rocksdb_writebatch_t *wb;
	char		     *err = NULL;

	wb = rocksdb_writebatch_create();
	hogan_wb_delete(sc, wb, id, body_len);
	rocksdb_write(sc->db, sc->wopt_sync, wb, &err);
	rocksdb_writebatch_destroy(wb);
	/* For the compaction request in a quiet cache, like the writer's
	 * deletes: the loader's deletes have no saves behind them. */
	if (err == NULL)
		__atomic_add_fetch(&sc->disk.del_seq, 1, __ATOMIC_RELAXED);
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
 * always agree with the sum. */
static void hogan_unsaved_gauges_locked(struct hogan_sc *sc)
{

	sc->stats->g_unsaved_bytes = sc->q.u_bytes;
	if (sc->q.u_bytes > sc->stats->g_unsaved_peak)
		sc->stats->g_unsaved_peak = sc->q.u_bytes;
}

/* Call with q_mtx held. Clears the mark of an object created while saves
 * were stopped, once its fetch is over one way or another. Returns whether
 * it had the mark. */
static int hogan_unrefuse_locked(struct hogan_obj *ho)
{

	if (!(hogan_flags(ho) & HO_F_REFUSED))
		return 0;
	hogan_flag_clear(ho, HO_F_REFUSED);
	return 1;
}

/* A caller reference or HQ_COPYING keeps the body and its resident record
 * alive until both the charge and list membership have been published. */
static void hogan_unsaved_charge_locked(struct hogan_sc *sc, struct objcore *oc)
{
	struct hogan_obj *ho = hogan_ho(oc);
	struct object	 *o = hogan_priv(oc);

	AZ(hogan_flags(ho) & HO_F_UNSAVED);
	(void)hogan_unrefuse_locked(ho);
	hogan_uncount_locked(sc, ho, 0);
	ho->charged = hogan_obj_ram(o);
	hogan_flag_set(ho, HO_F_UNSAVED);
	sc->q.u_bytes += ho->charged;
	hogan_unsaved_gauges_locked(sc);
}

static void hogan_unsaved_list(struct hogan_sc *sc, struct objcore *oc)
{
	struct hogan_obj *ho = hogan_ho(oc);
	struct hogan_res *res;

	PTOK(pthread_mutex_lock(&sc->res_mtx));
	res = hogan_res_of(oc);
	AN(res);
	AZ(hogan_flags(ho) & HO_F_LISTED);
	res->unsaved = 1;
	res->touched = VTIM_real();
	VTAILQ_INSERT_TAIL(&sc->unsaved_list, res, list);
	hogan_flag_set(ho, HO_F_LISTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	if (hogan_flags(ho) & HO_F_TAGGED)
		hogan_tag_pending_to_ram(sc, ho->id);
	HSTAT_ADD(sc, c_unsaved_kept, 1);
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

	if (sc->cfg.cap_disk == 0)
		return 0;
	if (__atomic_load_n(&sc->disk.fs_short, __ATOMIC_RELAXED))
		return 1;
	w = __atomic_load_n(&sc->disk.written, __ATOMIC_ACQUIRE);
	b = __atomic_load_n(&sc->disk.scanned, __ATOMIC_ACQUIRE) + w +
	    __atomic_load_n(&sc->disk.reserve, __ATOMIC_RELAXED) + bytes;
	return b >= sc->cfg.cap_disk;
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

	if (sc->q.len == 0 && sc->cfg.linger > 0)
		AZ(clock_gettime(CLOCK_MONOTONIC, &sc->q.first_t));
	VTAILQ_INSERT_TAIL(&sc->q.list, r, list);
	sc->q.len++;
	sc->q.items++;
	sc->stats->g_queue_items = sc->q.items;
	/* The writer only waits in those two places; a signal while it is
	 * copying or writing would be a futex call per record for nothing. */
	return sc->q.w_idle || (sc->q.w_linger && sc->q.len >= HOGAN_BATCH);
}

/* Writer, with q_mtx held and records queued: let a short batch fill for
 * up to linger µs after its first record arrived. Does not wait once a save
 * has been turned away for want of room, since only taking the batch makes
 * room, nor once stopping. */
static void hogan_linger(struct hogan_sc *sc)
{
	struct timespec dl;
	int		r;

	if (sc->cfg.linger == 0)
		return;
	dl = sc->q.first_t;
	dl.tv_sec += sc->cfg.linger / 1000000;
	dl.tv_nsec += (long)(sc->cfg.linger % 1000000) * 1000;
	if (dl.tv_nsec >= 1000000000) {
		dl.tv_sec++;
		dl.tv_nsec -= 1000000000;
	}
	for (;;) {
		if (sc->q.len >= HOGAN_BATCH) {
			sc->q.full = 0;
			sc->stats->c_batch_full++;
			return;
		}
		if (sc->q.stop || sc->q.full || sc->q.len == 0) {
			sc->q.full = 0;
			sc->stats->c_linger_cut++;
			return;
		}
		sc->q.w_linger = 1;
		r = pthread_cond_timedwait(&sc->q.work, &sc->q.mtx, &dl);
		sc->q.w_linger = 0;
		if (r == ETIMEDOUT) {
			sc->stats->c_linger_timeout++;
			return;
		}
		PTOK(r);
	}
}

/* Queue a metadata put, a delete, or a ban list. Returns 0
 * when no writer runs any more (after the final close), and the caller
 * must write it itself. With wake NULL the writer is signalled here;
 * otherwise *wake says whether the caller must call hogan_wake() once it
 * holds no lock. */
static int hogan_enqueue(struct hogan_sc *sc, struct hogan_rec *r, int *wake)
{
	int ok, w = 0;

	PTOK(pthread_mutex_lock(&sc->q.mtx));
	ok = sc->q.running;
	if (ok)
		w = hogan_enqueue_locked(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	if (wake != NULL)
		*wake = w;
	else if (w)
		PTOK(pthread_cond_signal(&sc->q.work));
	return ok;
}

static inline void hogan_wake(struct hogan_sc *sc, int wake)
{

	if (wake)
		PTOK(pthread_cond_signal(&sc->q.work));
}

/* Copy a body into the batch in pieces. vals and lens are its n segments,
 * oldest first. A segment that crosses the end of a piece is cut there: its
 * entry is shortened for that piece and then moved on to what is left of
 * it, so the arrays do not survive the call. */
static void hogan_batch_pieces(const struct hogan_sc *sc, rocksdb_writebatch_t *wb, uint64_t id,
    uint64_t npieces, const char **vals, size_t *lens, unsigned n)
{
	const char *keyp;
	char	    key[HOGAN_PIECE_KEY];
	size_t	    keylen = sizeof key, room, rest;
	uint64_t    k;
	unsigned    s = 0, e;

	keyp = key;
	for (k = 0; k < npieces; k++) {
		room = sc->cfg.piece;
		for (e = s; e < n && lens[e] < room; e++)
			room -= lens[e];
		rest = 0;
		assert(e < n || k + 1 == npieces);
		if (e < n) {
			rest = lens[e] - room;
			lens[e] = room;
			e++;
		}
		assert(e > s);
		hogan_piece_key(id, k, key);
		rocksdb_writebatch_putv_cf(
		    wb, sc->cf_body, 1, &keyp, &keylen, (int)(e - s), vals + s, lens + s);
		s = e;
		if (rest > 0) {
			s--;
			vals[s] += lens[s];
			lens[s] = rest;
		}
	}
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
	uint64_t		  npieces;
	struct hogan_tag_pending *pending = NULL;
#ifdef HOGAN_DEBUG
	int copy_fail;
#endif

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
	PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
	pending = hogan_tag_pending_find_locked(sc, ho->id);
	PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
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
	copy_fail = pending != NULL && sc->test_tag_save_fail != NULL &&
	    access(sc->test_tag_save_fail, F_OK) == 0;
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
#ifdef HOGAN_DEBUG
	if (!copy_fail)
#endif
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
	npieces = hogan_npieces(body_len, sc->cfg.piece);
	rocksdb_writebatch_putv_cf(
	    wb, sc->cf_body, 1, &keyp, &keylen, npieces > 0 ? 3 : (int)nv, vals, lens);
	if (npieces > 0)
		hogan_batch_pieces(sc, wb, ho->id, npieces, vals + 3, lens + 3, n);
	rocksdb_writebatch_putv_cf(wb, sc->cf_fixed, 1, &keyp, &keylen, 3, fvals, flens);
	rocksdb_writebatch_put_cf(
	    wb, sc->cf_meta, key, sizeof key, (const char *)&meta, sizeof meta);
#ifdef HOGAN_DEBUG
	if (copy_fail) {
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
	*charge = hogan_fixed_charge(&fixed, flens[0] + flens[1] + flens[2], sc->cfg.piece);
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
	if (sc->q.lost || r->u.bans.bound < sc->q.bans_bound)
		return 0;
	sc->q.bans_bound = r->u.bans.bound;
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

	l = snprintf(hi, sizeof hi, "%s%016jx", hogan_ban_prefix, (uintmax_t)r->u.bans.bound);
	assert(l > 0 && (size_t)l < sizeof hi);
	rocksdb_writebatch_delete_range_cf(
	    wb, sc->cf_default, hogan_ban_prefix, sizeof hogan_ban_prefix - 1, hi, (size_t)l);
	rocksdb_writebatch_put_cf(wb, sc->cf_default, hogan_bans_key, sizeof hogan_bans_key - 1,
	    (const char *)r->u.bans.data, r->u.bans.len);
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
	if (sc->mem_alloc > sc->cfg.mem_max)
		over = (size_t)(sc->mem_alloc - sc->cfg.mem_max);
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

	PTOK(pthread_mutex_lock(&sc->q.mtx));
	if (!sc->q.reclaim) {
		sc->q.reclaim = 1;
		if (sc->q.w_idle || sc->q.w_backoff)
			PTOK(pthread_cond_signal(&sc->q.work));
	}
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		stop = sc->q.stop;
		if (!stop && fails == 0) {
			sc->q.failing = 1;
			sc->stats->g_write_failing = 1;
		}
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		if (stop)
			return err;
		if (fails++ == 0) {
			fprintf(stderr,
			    "hogan: batch write failed, trying "
			    "again: %s\n",
			    err);
			/* The loader stops waiting for room (hogan_load_queue()). */
			PTOK(pthread_cond_broadcast(&sc->q.done));
		}
		rocksdb_free(err);
		AZ(clock_gettime(CLOCK_MONOTONIC, &dl));
		dl.tv_sec += ms / 1000;
		dl.tv_nsec += (long)(ms % 1000) * 1000000;
		if (dl.tv_nsec >= 1000000000) {
			dl.tv_sec++;
			dl.tv_nsec -= 1000000000;
		}
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		sc->q.w_backoff = 1;
		for (;;) {
			if (sc->q.reclaim) {
				sc->q.reclaim = 0;
				PTOK(pthread_mutex_unlock(&sc->q.mtx));
				hogan_reclaim(sc);
				PTOK(pthread_mutex_lock(&sc->q.mtx));
				continue;
			}
			if (sc->q.stop)
				break;
			r = pthread_cond_timedwait(&sc->q.work, &sc->q.mtx, &dl);
			if (r == ETIMEDOUT)
				break;
			PTOK(r);
		}
		sc->q.w_backoff = 0;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		if (ms < HOGAN_BACKOFF_MAX_MS)
			ms *= 2;
	}
	if (fails > 0) {
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		sc->q.failing = 0;
		sc->stats->g_write_failing = 0;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
	unsigned	      nrec, nother, nsave, nmeta, ndel, nfail, nbans, nbskip;
	unsigned	      ncancel;
	int		      onlymeta;
	uint64_t	      seq, saved_bytes, queued_bytes, prior_mark, bans_bound;
	uint64_t	      charge, saved_charge, deleted_charge;
	uint64_t	      tag_saved[HOGAN_BATCH];
	unsigned	      ntag_saved;
#ifdef HOGAN_DEBUG
	unsigned ntag_dropped;
#endif
	size_t	  wbsize;
	int64_t	  len;
	vtim_real now;

	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	(void)pthread_setname_np(pthread_self(), "hogan-write");
	VTAILQ_INIT(&batch);

	for (;;) {
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		while (VTAILQ_EMPTY(&sc->q.list) && !sc->q.stop && !sc->q.reclaim) {
			sc->q.w_idle = 1;
			PTOK(pthread_cond_wait(&sc->q.work, &sc->q.mtx));
			sc->q.w_idle = 0;
		}
		if (sc->q.reclaim) {
			/* One try per request, whatever it frees: when what
			 * is listed is all in use or not yet on disk, trying
			 * again at once would spin. */
			sc->q.reclaim = 0;
			PTOK(pthread_mutex_unlock(&sc->q.mtx));
			hogan_reclaim(sc);
			continue;
		}
		if (!VTAILQ_EMPTY(&sc->q.list))
			hogan_linger(sc);
		/* Every record may have been cancelled while lingering. */
		if (VTAILQ_EMPTY(&sc->q.list) && !sc->q.stop) {
			PTOK(pthread_mutex_unlock(&sc->q.mtx));
			continue;
		}
		if (VTAILQ_EMPTY(&sc->q.list)) {
			/* Stopping, and everything is written. */
			sc->q.running = 0;
			PTOK(pthread_cond_broadcast(&sc->q.done));
			PTOK(pthread_mutex_unlock(&sc->q.mtx));
			break;
		}
		/* Past HOGAN_BATCH only while every record, the next one
		 * included, is a metadata update: the batch stops in front of
		 * a save rather than taking it into a longer sync. Lingering
		 * still ends at HOGAN_BATCH, so no save waits for a large
		 * batch to fill. */
		nrec = nother = 0;
		onlymeta = 1;
		while ((r = VTAILQ_FIRST(&sc->q.list)) != NULL) {
			if (r->kind != HR_META)
				onlymeta = 0;
			if (nrec >= (onlymeta ? HOGAN_META_BATCH : HOGAN_BATCH))
				break;
			if (r->kind != HR_META)
				nother++;
			VTAILQ_REMOVE(&sc->q.list, r, list);
			VTAILQ_INSERT_TAIL(&batch, r, list);
			if (r == sc->q.bans)
				sc->q.bans = NULL;
			if (r->kind == HR_SAVE) {
				ho = hogan_ho(r->u.save.oc);
				assert(hogan_res_of(r->u.save.oc)->save == r);
				hogan_res_of(r->u.save.oc)->save = NULL;
				ho->qstate = HQ_COPYING;
			}
			nrec++;
		}
		assert(nrec <= HOGAN_META_BATCH);
		assert(nother == 0 || nrec <= HOGAN_BATCH);
		/* Records left behind keep q_first_t: they have waited at
		 * least that long, so the next batch does not linger. */
		sc->q.len -= nrec;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));

		seq = ++sc->q.batch_seq;
		wb = rocksdb_writebatch_create();
		nsave = nmeta = ndel = nfail = nbans = nbskip = 0;
		ncancel = 0;
		bans_bound = 0;
		ntag_saved = 0;
		saved_bytes = queued_bytes = 0;
		saved_charge = deleted_charge = 0;
		VTAILQ_FOREACH (r, &batch, list) {
			CHECK_OBJ_NOTNULL(r, HOGAN_REC_MAGIC);
			switch (r->kind) {
			case HR_SAVE:
				ho = hogan_ho(r->u.save.oc);
				queued_bytes += r->u.save.qbytes;
				/* Savepoint isolates each object's writes so a
				 * cancelled or failed copy rolls back cleanly without
				 * discarding the rest of the batch. */
				rocksdb_writebatch_set_save_point(wb);
				prior_mark = sc->id_mark;
				len = hogan_batch_save(sc, wb, r->u.save.oc, &charge);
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
				r->u.save.copied = len >= 0;
				if (len == HOGAN_SAVE_CANCELLED) {
					ncancel++;
				} else if (len < 0) {
#ifdef HOGAN_DEBUG
					hogan_test_gate(sc->test_copy_fail_gate);
#endif
					/* HQ_COPYING keeps free and slim waiting while the
					 * failed copy becomes reclaimable RAM-only content. */
					PTOK(pthread_mutex_lock(&sc->q.mtx));
					hogan_unsaved_charge_locked(sc, r->u.save.oc);
					PTOK(pthread_mutex_unlock(&sc->q.mtx));
					hogan_unsaved_list(sc, r->u.save.oc);
					HSTAT_ADD(sc, c_unsaved_at_end, 1);
					nfail++;
				} else {
					saved_bytes += (uint64_t)len;
					nsave++;
					r->u.save.qbytes = charge;
					saved_charge += charge;
				}
				break;
			case HR_META:
				hogan_key(r->id, key);
				rocksdb_writebatch_put_cf(wb, sc->cf_meta, key, sizeof key,
				    (const char *)&r->u.meta, sizeof r->u.meta);
				nmeta++;
				break;
			case HR_DELETE:
				hogan_wb_delete(sc, wb, r->id, r->u.del.body_len);
				ndel++;
				deleted_charge += r->u.del.qbytes;
				break;
			case HR_BANS:
				if (hogan_bans_take(sc, r)) {
					hogan_wb_bans(sc, wb, r);
					bans_bound = r->u.bans.bound;
					nbans++;
				} else
					nbskip++;
				break;
			default:
				WRONG("hogan: queue record kind");
			}
		}

		/* List the copied objects for eviction. save_seq keeps their
		 * bodies in RAM until this batch is on disk. */
		now = VTIM_real();
		PTOK(pthread_mutex_lock(&sc->res_mtx));
		VTAILQ_FOREACH (r, &batch, list) {
			if (r->kind != HR_SAVE || !r->u.save.copied)
				continue;
			ho = hogan_ho(r->u.save.oc);
			res = hogan_res_of(r->u.save.oc);
			res->save_seq = seq;
			res->touched = now;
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
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		VTAILQ_FOREACH (r, &batch, list) {
			if (r->kind != HR_SAVE)
				continue;
			ho = hogan_ho(r->u.save.oc);
			assert(ho->qstate == HQ_COPYING);
			ho->qstate = r->u.save.copied ? HQ_SAVED : HQ_NONE;
			if (!r->u.save.copied)
				hogan_charge_locked(sc, ho, 0);
			else
				hogan_charge_saved_locked(sc, ho, r->u.save.qbytes);
		}
		assert(sc->q.bytes >= queued_bytes);
		sc->q.bytes -= queued_bytes;
		sc->stats->g_queue_bytes = sc->q.bytes;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		PTOK(pthread_cond_broadcast(&sc->q.done));
		VTAILQ_FOREACH_SAFE (r, &batch, list, r2) {
			VTAILQ_REMOVE(&batch, r, list);
			if (r->kind == HR_BANS)
				free(r->u.bans.data);
			FREE_OBJ(r);
		}

		err = hogan_batch_write(sc, wb);
		/* Account written bytes immediately against the disk budget:
		 * ordinary writes skip the WAL and hit disk on flush, so this
		 * prevents overshooting disk= between periodic directory scans. */
		(void)rocksdb_writebatch_data(wb, &wbsize);
		__atomic_add_fetch(&sc->disk.written, (uint64_t)wbsize, __ATOMIC_RELEASE);
		rocksdb_writebatch_destroy(wb);

		/* g_queue_items counts records until they are written, so a
		 * test that waits for zero before kill -9 knows what survives. */
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		sc->q.items -= nrec;
		sc->stats->g_queue_items = sc->q.items;
		/* The export holds every ban numbered below its bound that is
		 * still in Vinyl's list. */
		if (err == NULL && sc->q.ban_unsaved != 0 && sc->q.ban_unsaved <= bans_bound)
			sc->q.ban_unsaved = 0;
		PTOK(pthread_cond_broadcast(&sc->q.done));
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
			HSTAT_ADD(sc, c_persist_fail, nrec - nbans - nbskip - ncancel);
			HSTAT_ADD(sc, c_cancel, ncancel);
			HSTAT_ADD(sc, c_ban_export_skip, nbans + nbskip);
			sc->id_mark = sc->id_mark_written;
			sc->q.lost = 1;
			hogan_unclean(sc,
			    "a write batch was given up while "
			    "stopping");
			continue;
		}
		/* Drop pending tag memberships only after rocksdb_write() commits
		 * cf_fixed, and before written_seq advances (which allows RAM
		 * eviction), so stale() never loses its digest source in between. */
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
		if (!sc->q.lost)
			__atomic_store_n(&sc->q.written_seq, seq, __ATOMIC_RELEASE);
		if (nsave > 0)
			__atomic_store_n(&sc->disk.last_save_ms, (uint64_t)(VTIM_mono() * 1e3),
			    __ATOMIC_RELAXED);
		if (ndel > 0)
			__atomic_add_fetch(&sc->disk.del_seq, ndel, __ATOMIC_RELAXED);
		/* Modulo 2^64: a batch can delete more than it saves. */
		(void)__atomic_add_fetch(
		    &sc->disk.rec_objects, (uint64_t)nsave - ndel, __ATOMIC_RELAXED);
		(void)__atomic_add_fetch(
		    &sc->disk.rec_bytes, saved_charge - deleted_charge, __ATOMIC_RELAXED);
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
 * whose charge remains until the free. The mark of an object created while
 * saves were stopped, still there at a free, means the fetch freed its own
 * object, as Vinyl does to replace a failed fetch that was not streamed
 * with an error response; nothing else counts it as dropped on that
 * path. */
static int hogan_q_detach(
    struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho, int nuked, int slim)
{
	struct hogan_rec *r = NULL;
	uint64_t	  len, keep = 0;
	int		  saved;

	PTOK(pthread_mutex_lock(&sc->q.mtx));
	if (ho->qstate == HQ_COPYING)
		sc->stats->c_copy_wait++;
	while (ho->qstate == HQ_COPYING)
		PTOK(pthread_cond_wait(&sc->q.done, &sc->q.mtx));
	if (ho->qstate == HQ_QUEUED) {
		/* A queued object has not been listed yet, so its body and
		 * its hogan_res are still there. */
		AN(hogan_res_of(oc));
		r = hogan_res_of(oc)->save;
		CHECK_OBJ_NOTNULL(r, HOGAN_REC_MAGIC);
		assert(r->kind == HR_SAVE);
		assert(r->u.save.oc == oc);
		hogan_res_of(oc)->save = NULL;
		VTAILQ_REMOVE(&sc->q.list, r, list);
		sc->q.len--;
		sc->q.items--;
		sc->stats->g_queue_items = sc->q.items;
		len = r->u.save.qbytes;
		assert(sc->q.bytes >= len);
		sc->q.bytes -= len;
		sc->stats->g_queue_bytes = sc->q.bytes;
		ho->qstate = HQ_NONE;
		/* Atomic: the writer counts cancels outside q_mtx. */
		HSTAT_ADD(sc, c_cancel, 1);
		PTOK(pthread_cond_broadcast(&sc->q.done));
	}
	saved = ho->qstate == HQ_SAVED;
	hogan_uncount_locked(sc, ho, nuked);
	if (hogan_flags(ho) & HO_F_UNSAVED) {
		/* A failed copy can become unsaved while this thread waits
		 * for HQ_COPYING. Determine the surviving storage afterwards. */
		if (slim) {
			struct object *o = hogan_priv(oc);
			CHECK_OBJ_NOTNULL(o, OBJECT_MAGIC);
			keep = o->objstore->space;
			if (keep > ho->charged)
				keep = ho->charged;
		}
		assert(sc->q.u_bytes >= ho->charged);
		sc->q.u_bytes -= ho->charged - keep;
		ho->charged = keep;
		if (!slim)
			hogan_flag_clear(ho, HO_F_UNSAVED);
		hogan_unsaved_gauges_locked(sc);
	}
	if (!slim && hogan_unrefuse_locked(ho))
		HSTAT_ADD(sc, c_unsaved_dropped, 1);
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
 * length, or against no body for one in pieces. Returns the slice and sets
 * *off to the start of the body, or returns NULL after logging why. */
static rocksdb_pinnableslice_t *hogan_read(const struct worker *wrk, struct hogan_sc *sc,
    const struct hogan_obj *ho, struct hogan_attr *attr, const char **val, size_t *vlen,
    size_t *off)
{
	rocksdb_pinnableslice_t *ps;
	uint64_t		 body_len;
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
	body_len = hogan_split(sc, ho) ? 0 : hogan_body_len(ho);
	*off = hogan_attr_check(*val, *vlen, body_len, attr);
	if (*off == 0) {
		hogan_log(wrk,
		    "hogan: id %ju: body record of %zu bytes does "
		    "not hold a %ju byte body",
		    (uintmax_t)ho->id, *vlen, (uintmax_t)body_len);
		rocksdb_pinnableslice_destroy(ps);
		return NULL;
	}
	return ps;
}

/* One Get of piece k of a split body, which must be want bytes long. Returns
 * the slice, or NULL with the reason in why. It takes no object and no
 * worker, because a read-ahead runs it on a thread that has no reference to
 * the object and no log of its own. */
#define HOGAN_WHY 160
static rocksdb_pinnableslice_t *hogan_piece_read(
    struct hogan_sc *sc, uint64_t id, uint64_t k, size_t want, char why[HOGAN_WHY])
{
	rocksdb_pinnableslice_t *ps;
	char			 key[HOGAN_PIECE_KEY], *err = NULL;
	size_t			 len;

#ifdef HOGAN_DEBUG
	if (sc->test_piece_fail > 0 &&
	    __atomic_add_fetch(&sc->test_piece_reads, 1, __ATOMIC_RELAXED) == sc->test_piece_fail) {
		(void)snprintf(why, HOGAN_WHY, "read failed (test_piece_fail)");
		return NULL;
	}
#endif
	hogan_piece_key(id, k, key);
	ps = rocksdb_get_pinned_cf(sc->db, sc->ropt, sc->cf_body, key, sizeof key, &err);
	if (err != NULL) {
		(void)snprintf(why, HOGAN_WHY, "read: %s", err);
		rocksdb_free(err);
		if (ps != NULL)
			rocksdb_pinnableslice_destroy(ps);
		return NULL;
	}
	if (ps == NULL) {
		(void)snprintf(why, HOGAN_WHY, "no record");
		return NULL;
	}
	(void)rocksdb_pinnableslice_value(ps, &len);
	if (len != want) {
		(void)snprintf(why, HOGAN_WHY, "%zu bytes, not %zu", len, want);
		rocksdb_pinnableslice_destroy(ps);
		return NULL;
	}
	return ps;
}

/* The length of piece k of a body. */
static size_t hogan_piece_len(const struct hogan_sc *sc, uint64_t body_len, uint64_t k)
{
	uint64_t len;

	len = body_len - k * sc->cfg.piece;
	return len < sc->cfg.piece ? (size_t)len : sc->cfg.piece;
}

static void hogan_piece_log(const struct worker *wrk, uint64_t id, uint64_t k, const char *why)
{

	hogan_log(wrk, "hogan: id %ju: piece %ju: %s", (uintmax_t)id, (uintmax_t)k, why);
}

/* A piece in hand: as RocksDB returned it, or copied into a segment that is
 * not counted against the RAM size yet. Empty after a failed read. */
struct hogan_piece {
	rocksdb_pinnableslice_t *ps;
	struct storage		*st;
};

static int hogan_piece_empty(const struct hogan_piece *pc)
{
	return pc->ps == NULL && pc->st == NULL;
}

static void hogan_piece_drop(struct hogan_piece *pc)
{

	if (pc->ps != NULL)
		rocksdb_pinnableslice_destroy(pc->ps);
	if (pc->st != NULL)
		hogan_free(pc->st);
	pc->ps = NULL;
	pc->st = NULL;
}

/* A piece that is kept must be a copy. RocksDB's own buffer would be freed
 * much later than it was allocated, and by another thread, and the allocator
 * then holds on to that memory while the next read asks the kernel for more.
 * Copied and freed at once by the thread that read it, the same few buffers
 * serve every read. Returns 0, with the piece as it was, when malloc fails. */
static int hogan_piece_copy(struct hogan_sc *sc, struct hogan_piece *pc)
{
	struct storage *st;
	const char     *ptr;
	size_t		len;

	if (pc->st != NULL)
		return 1;
	ptr = rocksdb_pinnableslice_value(pc->ps, &len);
	st = hogan_seg_new(sc, len);
	if (st == NULL)
		return 0;
	memcpy(st->ptr, ptr, len);
	st->len = (unsigned)len;
	rocksdb_pinnableslice_destroy(pc->ps);
	pc->ps = NULL;
	pc->st = st;
	return 1;
}

/* Read a piece, and copy it if it is to be kept. Without memory for the copy
 * it comes back as read: it can still be sent. */
static struct hogan_piece hogan_piece_load(
    struct hogan_sc *sc, uint64_t id, uint64_t k, size_t want, int copy, char why[HOGAN_WHY])
{
	struct hogan_piece pc;

	pc.st = NULL;
	pc.ps = hogan_piece_read(sc, id, k, want, why);
	if (pc.ps != NULL && copy)
		(void)hogan_piece_copy(sc, &pc);
	return pc;
}

/* The pieces a delivery is having read ahead of the one it is sending, each
 * by an idle worker thread. It lives in the delivery's frame, which the
 * readers write to, so the delivery cannot return before hogan_ahead_fini().
 *
 * Pieces k + 1 to k + n are asked for once piece k is in hand, so that piece
 * p can always have slot p % n: the one before in it, p - n, has been taken
 * by then. asked, k, want and copy belong to the delivery, the rest to the
 * reader until it sets done under mtx. */
struct hogan_slot {
	struct hogan_ahead *ra;
	uint64_t	    k;
	size_t		    want;
	int		    copy;
	int		    asked;
	struct hogan_piece  pc;
	int		    done;
	char		    why[HOGAN_WHY];
};

struct hogan_ahead {
	unsigned magic;
#define HOGAN_AHEAD_MAGIC 0x6d1f03b7
	unsigned	  n;
	struct hogan_sc	 *sc;
	uint64_t	  id;
	uint64_t	  body_len;
	uint64_t	  next; /* the first piece not asked for */
	pthread_mutex_t	  mtx;
	pthread_cond_t	  cond;
	struct hogan_slot slot[HOGAN_AHEAD_MAX];
};

static void v_matchproto_(task_func_t) hogan_ahead_task(struct worker *wrk, void *priv)
{
	struct hogan_slot  *s = priv;
	struct hogan_ahead *ra;
	struct hogan_piece  pc;

	(void)wrk;
	ra = s->ra;
	CHECK_OBJ_NOTNULL(ra, HOGAN_AHEAD_MAGIC);
#ifdef HOGAN_DEBUG
	if (ra->sc->test_ahead_delay > 0)
		(void)usleep(ra->sc->test_ahead_delay);
#endif
	pc = hogan_piece_load(ra->sc, ra->id, s->k, s->want, s->copy, s->why);
	CHECK_OBJ_NOTNULL(ra, HOGAN_AHEAD_MAGIC);
	PTOK(pthread_mutex_lock(&ra->mtx));
	s->pc = pc;
	s->done = 1;
	/* Before the unlock: from then on the frame may be gone. */
	PTOK(pthread_cond_signal(&ra->cond));
	PTOK(pthread_mutex_unlock(&ra->mtx));
}

static void hogan_ahead_init(
    struct hogan_ahead *ra, struct hogan_sc *sc, const struct hogan_obj *ho, unsigned n)
{

	INIT_OBJ(ra, HOGAN_AHEAD_MAGIC);
	assert(n <= HOGAN_AHEAD_MAX);
	ra->n = n;
	ra->sc = sc;
	ra->id = ho->id;
	ra->body_len = hogan_body_len(ho);
	if (n == 0)
		return;
	PTOK(pthread_mutex_init(&ra->mtx, NULL));
	PTOK(pthread_cond_init(&ra->cond, NULL));
}

/* Wait for the reader of a slot and empty it. */
static struct hogan_piece hogan_ahead_wait(struct hogan_ahead *ra, struct hogan_slot *s)
{

	AN(s->asked);
	PTOK(pthread_mutex_lock(&ra->mtx));
	while (!s->done)
		PTOK(pthread_cond_wait(&ra->cond, &ra->mtx));
	PTOK(pthread_mutex_unlock(&ra->mtx));
	s->asked = 0;
	HSTAT_SUB(ra->sc, g_stream_ahead, 1);
	return s->pc;
}

/* A completed piece still occupies memory until the delivery takes it.
 * A slot covers a full piece even if this is the shorter last one. */
static int hogan_ahead_reserve(struct hogan_sc *sc)
{
	uint64_t used;

	used = __atomic_load_n(&sc->stats->g_stream_ahead, __ATOMIC_RELAXED);
	while (used < sc->stats->g_stream_ahead_limit) {
		if (__atomic_compare_exchange_n(&sc->stats->g_stream_ahead, &used, used + 1, 0,
			__ATOMIC_RELAXED, __ATOMIC_RELAXED))
			return 1;
	}
	HSTAT_ADD(sc, c_stream_ahead_limited, 1);
	return 0;
}

/* Have the pieces after k read, and copied if they are to be kept. A task of
 * this priority runs at once on an idle thread above the pool's reserve or
 * is refused, and is never queued: it cannot hold up a request, and with no
 * thread to spare the delivery reads the piece itself. */
static void hogan_ahead_ask(struct worker *wrk, struct hogan_ahead *ra, uint64_t k, int copy)
{
	struct hogan_slot *s;
	struct pool_task   task;
	uint64_t	   npieces;

	if (ra->n == 0 || wrk->pool == NULL)
		return;
	npieces = hogan_npieces(ra->body_len, ra->sc->cfg.piece);
	if (ra->next <= k)
		ra->next = k + 1;
	for (; ra->next <= k + ra->n && ra->next < npieces; ra->next++) {
		s = &ra->slot[ra->next % ra->n];
		AZ(s->asked);
		if (!hogan_ahead_reserve(ra->sc))
			return;
		s->ra = ra;
		s->k = ra->next;
		s->want = hogan_piece_len(ra->sc, ra->body_len, s->k);
		s->copy = copy;
		s->done = 0;
		memset(&task, 0, sizeof task);
		task.func = hogan_ahead_task;
		task.priv = s;
		/* It copies the two members, so task may go. */
		if (Pool_Task(wrk->pool, &task, TASK_QUEUE_BG)) {
			HSTAT_SUB(ra->sc, g_stream_ahead, 1);
			HSTAT_ADD(ra->sc, c_stream_ahead_busy, 1);
			return;
		}
		s->asked = 1;
	}
}

/* Piece k, from the thread that is reading it ahead or read here. Returns an
 * empty one after logging why. A read-ahead that failed is not tried again,
 * like any other read. */
static struct hogan_piece hogan_ahead_get(
    struct worker *wrk, struct hogan_ahead *ra, uint64_t k, int copy)
{
	struct hogan_piece pc;
	struct hogan_slot *s;
	char		   why[HOGAN_WHY];

	if (ra->n > 0) {
		s = &ra->slot[k % ra->n];
		if (s->asked && s->k == k) {
			pc = hogan_ahead_wait(ra, s);
			if (hogan_piece_empty(&pc))
				hogan_piece_log(wrk, ra->id, k, s->why);
			else
				HSTAT_ADD(ra->sc, c_stream_ahead, 1);
			return pc;
		}
	}
	pc = hogan_piece_load(
	    ra->sc, ra->id, k, hogan_piece_len(ra->sc, ra->body_len, k), copy, why);
	if (hogan_piece_empty(&pc))
		hogan_piece_log(wrk, ra->id, k, why);
	return pc;
}

/* Every hogan_ahead must come here before its frame goes: a reader that is
 * still running writes to it. */
static int hogan_ahead_fini(struct worker *wrk, struct hogan_ahead *ra)
{
	int		   failed = 0;
	struct hogan_piece pc;
	unsigned	   u;

	for (u = 0; u < ra->n; u++) {
		if (!ra->slot[u].asked)
			continue;
		pc = hogan_ahead_wait(ra, &ra->slot[u]);
		if (hogan_piece_empty(&pc)) {
			hogan_piece_log(wrk, ra->id, ra->slot[u].k, ra->slot[u].why);
			failed = 1;
		}
		hogan_piece_drop(&pc);
	}
	if (ra->n > 0) {
		PTOK(pthread_cond_destroy(&ra->cond));
		PTOK(pthread_mutex_destroy(&ra->mtx));
	}
	FINI_OBJ(ra);
	return failed;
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
 * no lock): the body is read in the same Get, then excess RAM is reclaimed
 * after releasing the stripe. A split body stays on disk, for
 * hogan_iterator() to send piece by piece; any other only does after a
 * failed malloc, for hogan_ensure_body() to try again.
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
	size_t			 vlen = 0, off = 0, ltot, blen = 0, allocated = 0;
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

	/* save_seq stays 0: the save this came from is on disk. An attribute
	 * reload keeps the last use it had, or none, so that its object also
	 * looks old to an allocation choosing between the two lists. */
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	if (bst != NULL)
		VTAILQ_INSERT_HEAD(&o->list, bst, list);
	if (res != NULL) {
		res->oc = oc;
		hogan_res_set_object(o, res);
		if (bst != NULL) {
			res->touched = VTIM_real();
			VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
		} else {
			VTAILQ_INSERT_HEAD(&sc->res_list, res, list);
		}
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
	if (want_body && (over || nevict_over)) {
		allocated = o->objstore->space;
		if (o->aa_esidata != NULL)
			allocated += o->aa_esidata->space;
		if (bst != NULL)
			allocated += bst->space;
		over = hogan_reclaim_delivery(sc, 0, allocated);
		nevict_over = 0;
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

/* Give an object its body: the segments in body, newest first, which this
 * empties, and nres unless the object has a hogan_res already. Returns
 * whether nres was taken. Call with the reload stripe held and the body
 * still on disk. */
static int hogan_body_attach(struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho,
    struct storagehead *body, struct hogan_res *nres)
{
	struct hogan_res *res;
	struct object	 *o;
	int		  took = 0;

	CAST_OBJ_NOTNULL(o, hogan_priv(oc), OBJECT_MAGIC);
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	/* An attribute reload may have listed the object already. Eviction
	 * cannot free that hogan_res while the stripe is held. */
	res = hogan_res_of(oc);
	if (res == NULL) {
		AN(nres);
		nres->oc = oc;
		hogan_res_set(oc, nres);
		res = nres;
		took = 1;
	} else if (hogan_flags(ho) & HO_F_LISTED) {
		VTAILQ_REMOVE(&sc->res_list, res, list);
	}
	assert(VTAILQ_EMPTY(&o->list));
	VTAILQ_CONCAT(&o->list, body, list);
	/* save_seq stays 0: the save this body came from is on disk. */
	res->touched = VTIM_real();
	VTAILQ_INSERT_TAIL(&sc->res_list, res, list);
	hogan_flag_set(ho, HO_F_LISTED);
	hogan_flag_clear(ho, HO_F_EVICTED);
	PTOK(pthread_mutex_unlock(&sc->res_mtx));
	HSTAT_SUB(sc, g_ondisk, 1);
	HSTAT_ADD(sc, g_resident, 1);
	return took;
}

/* A restart may move to another worker. The request owns the pin until
 * its iterator takes it, or until VCL diverts delivery and the task ends. */
struct hogan_park {
	struct hogan_sc		*sc;
	uint64_t		 id;
	rocksdb_pinnableslice_t *ps;
};

static const char hogan_park_key;

static void hogan_park_drop(struct hogan_park *p)
{

	if (p->ps == NULL)
		return;
	rocksdb_pinnableslice_destroy(p->ps);
	p->ps = NULL;
	HSTAT_SUB(p->sc, g_stream_parked, 1);
}

static void v_matchproto_(vmod_priv_fini_f) hogan_park_fini(VRT_CTX, void *priv)
{
	struct hogan_park *p = priv;

	(void)ctx;
	hogan_park_drop(p);
	free(p);
}

static const struct vmod_priv_methods hogan_park_methods = {
    .magic = VMOD_PRIV_METHODS_MAGIC,
    .type = "hogan first piece",
    .fini = hogan_park_fini,
};

static rocksdb_pinnableslice_t *hogan_park_take(
    struct hogan_sc *sc, struct objcore *oc, uint64_t id)
{
	struct vrt_ctx		 ctx = {.magic = VRT_CTX_MAGIC, .req = THR_GetRequest()};
	struct vmod_priv	*vp;
	struct hogan_park	*p;
	rocksdb_pinnableslice_t *ps;

	/* An iterator can also run outside a client request. Looking up
	 * task data needs only req and must leave VCL handling untouched. */
	if (ctx.req == NULL || ctx.req->objcore != oc)
		return NULL;
	vp = VRT_priv_task_get(&ctx, &hogan_park_key);
	if (vp == NULL || vp->priv == NULL)
		return NULL;
	p = vp->priv;
	if (p->ps == NULL || p->sc != sc || p->id != id)
		return NULL;
	ps = p->ps;
	p->ps = NULL;
	HSTAT_SUB(sc, g_stream_parked, 1);
	return ps;
}

/* A body that could not be read once usually cannot be read again, and
 * while the headers stay in RAM nothing else would notice, so every later
 * client would get the same short response. Killed, the object is fetched
 * again by the next request. HSH_Kill() takes oh->mtx, so the caller must
 * hold a reference and no lock. */
static void hogan_body_fail(struct hogan_sc *sc, struct objcore *oc)
{

	HSTAT_ADD(sc, c_reload_fail, 1);
	HSTAT_ADD(sc, c_body_read_fail, 1);
	if (!(oc->flags & OC_F_DYING))
		HSH_Kill(oc);
}

static int hogan_ensure_body(struct worker *wrk, struct objcore *oc);

/* If there is nowhere to keep the checked piece, prepare the entire body
 * while VCL can still restart. A second read after headers could fail. */
static int hogan_park_first(VRT_CTX, struct objcore *oc)
{
	struct hogan_sc	  *sc = hogan_sc_of(oc);
	struct hogan_obj  *ho = hogan_ho(oc);
	struct vmod_priv  *vp;
	struct hogan_park *p;
	char		   why[HOGAN_WHY];

	vp = VRT_priv_task(ctx, &hogan_park_key);
	if (vp == NULL)
		goto fallback;
	p = vp->priv;
	if (p == NULL) {
#ifdef HOGAN_DEBUG
		if (sc->test_park_fail)
			goto fallback;
#endif
		p = calloc(1, sizeof *p);
		if (p == NULL)
			goto fallback;
		vp->priv = p;
		vp->methods = &hogan_park_methods;
	} else if (p->ps != NULL && p->sc == sc && p->id == ho->id) {
		return 0;
	}
	hogan_park_drop(p);
	p->sc = sc;
	p->id = ho->id;
	p->ps = hogan_piece_read(sc, ho->id, 0, hogan_piece_len(sc, hogan_body_len(ho), 0), why);
	if (p->ps == NULL) {
		hogan_piece_log(ctx->req->wrk, ho->id, 0, why);
		hogan_body_fail(sc, oc);
		return -1;
	}
	HSTAT_ADD(sc, g_stream_parked, 1);
	return 0;

fallback:
	HSTAT_ADD(sc, c_stream_park_fallback, 1);
	return hogan_ensure_body(ctx->req->wrk, oc);
}

static void hogan_segs_free(struct storagehead *segs)
{
	struct storage *st, *stn;

	VTAILQ_FOREACH_SAFE (st, segs, list, stn) {
		VTAILQ_REMOVE(segs, st, list);
		hogan_free(st);
	}
}

/* Make the pieces kept from a complete read the object's body. Another
 * thread may have done so meanwhile, and then the segments stay with the
 * caller, as they do when malloc fails. */
static int hogan_stream_publish(
    struct hogan_sc *sc, struct objcore *oc, struct hogan_obj *ho, struct storagehead *segs)
{
	struct hogan_res *nres = NULL;
	pthread_mutex_t	 *stripe;
	int		  done = 0;

	/* The caller's reference keeps a hogan_res once there is one. */
	if (hogan_res_of(oc) == NULL && (nres = calloc(1, sizeof *nres)) == NULL)
		return 0;
	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if ((hogan_flags(ho) & (HO_F_EVICTED | HO_F_STUB | HO_F_BROKEN)) == HO_F_EVICTED) {
		if (hogan_body_attach(sc, oc, ho, segs, nres))
			nres = NULL;
		done = 1;
	}
	PTOK(pthread_mutex_unlock(stripe));
	free(nres);
	return done;
}

/* One delivery at a time collects the pieces of an object, or many clients of
 * one cold body would each hold a copy of it until the first is done. The
 * claim is in hogan_res, which the caller's reference keeps. An object
 * without one was reloaded while malloc failed, and nothing is kept. */
static struct hogan_res *hogan_keep_claim(const struct objcore *oc)
{
	struct hogan_res *res;

	res = hogan_res_of(oc);
	if (res == NULL || __atomic_exchange_n(&res->keeping, 1, __ATOMIC_ACQ_REL))
		return NULL;
	return res;
}

/* Free what was collected and not published, then give up the claim. */
static void hogan_keep_end(struct storagehead *segs, struct hogan_res **claim)
{

	hogan_segs_free(segs);
	if (*claim != NULL)
		__atomic_store_n(&(*claim)->keeping, 0, __ATOMIC_RELEASE);
	*claim = NULL;
}

/* Whether a body kept in RAM by its previous delivery from disk would still
 * be there: whether the bodies read since, this one included, fit in the RAM
 * size. One that nobody asks for again then never pushes other objects out.
 * The time is counted in MiB read, plus one because 0 means never. Deliveries
 * that race here only lose a hint, and so does a record that has been freed
 * with the object's headers and made anew. */
static int hogan_stream_again(struct hogan_sc *sc, const struct objcore *oc)
{
	struct hogan_res *res;
	uint32_t	  now, last;

	res = hogan_res_of(oc);
	if (res == NULL)
		return 0;
	now = (uint32_t)(__atomic_load_n(&sc->streamed, __ATOMIC_RELAXED) >> 20) + 1;
	last = __atomic_exchange_n(&res->streamed, now, __ATOMIC_RELAXED);
	return last != 0 && now - last <= (uint64_t)sc->cfg.mem_max >> 20;
}

/* Evict before a delivery that keeps the body takes the buffers for piece k
 * and those it has read ahead of it. Once they are counted it is too late:
 * with the RAM full, the idle list is empty when a buffer is needed, and it
 * refuses those of the evicted body while mem_alloc is past the RAM size, so
 * every delivery would allocate some buffers and free as many. When nothing
 * can be evicted, the pieces go past the RAM size. */
static void hogan_stream_room(
    struct hogan_sc *sc, const struct hogan_ahead *ra, uint64_t k, int ask)
{
	uint64_t end, need;

	end = k + 1;
	if (ask)
		end += ra->n;
	else if (ra->next > end)
		end = ra->next;
	end *= sc->cfg.piece;
	need = (end < ra->body_len ? end : ra->body_len) - k * sc->cfg.piece;
	(void)hogan_reclaim_delivery(sc, (size_t)need, (size_t)need);
}

/* Read a split body that is on disk, one piece at a time, and hand each
 * piece to func. The pieces can stay behind as the object's body, so that the
 * next delivery is served from RAM. Without func, only that is wanted: 0 then
 * means the body is in RAM.
 *
 * No lock is held across a call to func, which may wait for a slow
 * client. The caller's reference is enough: eviction leaves struct object
 * alone while there is one, the records are deleted only once the last one
 * is gone, and no record is ever written again under the same id.
 *
 * The next pieces are read while func sends this one, unless
 * func is slow: a slow client gains nothing, and would have the pieces wait
 * in RAM for as long as its download takes.
 *
 * Every piece carries OBJ_ITER_FLUSH, after which func holds no pointer into
 * it, as for the leases SML_iterator() returns. What func returns is treated
 * as SML_iterator() treats it. After a failed read func gets no
 * OBJ_ITER_END, which says that the body is complete. */
static int hogan_stream(
    struct worker *wrk, struct objcore *oc, struct hogan_obj *ho, void *priv, objiterate_f *func)
{
	struct hogan_sc	  *sc = hogan_sc_of(oc);
	struct hogan_ahead ra;
	struct hogan_res  *claim = NULL;
	struct storagehead segs;
	struct hogan_piece pc;
	const char	  *ptr;
	uint64_t	   k, n, body_len, bytes = 0;
	size_t		   len;
	vtim_mono	   t0 = 0;
	unsigned	   u;
	int		   r = 0, keep, over, excess = 0, failed = 0, fast = 1;

	body_len = hogan_body_len(ho);
	n = hogan_npieces(body_len, sc->cfg.piece);
	assert(n > 1);
	keep = func == NULL;
	if (func != NULL && sc->cfg.stream_retain && body_len <= (uint64_t)sc->cfg.mem_max / 4 &&
	    (sc->cfg.stream_retain == 1 || hogan_stream_again(sc, oc))) {
		claim = hogan_keep_claim(oc);
		keep = claim != NULL;
	}
	VTAILQ_INIT(&segs);
	hogan_ahead_init(&ra, sc, ho, sc->cfg.readahead);
	pc.ps = func != NULL ? hogan_park_take(sc, oc, ho->id) : NULL;
	pc.st = NULL;
	for (k = 0; k < n && r == 0; k++) {
		if (keep && (hogan_flags(ho) & HO_F_EVICTED))
			hogan_stream_room(sc, &ra, k, fast);
		if (hogan_piece_empty(&pc))
			pc = hogan_ahead_get(wrk, &ra, k, keep);
		if (hogan_piece_empty(&pc)) {
			failed = 1;
			break;
		}
		/* Another thread has given the object its body: these copies
		 * would only take RAM until they are thrown away. */
		if (keep && !(hogan_flags(ho) & HO_F_EVICTED)) {
			keep = 0;
			hogan_keep_end(&segs, &claim);
			if (func == NULL) {
				hogan_piece_drop(&pc);
				break;
			}
		}
		if (fast)
			hogan_ahead_ask(wrk, &ra, k, keep);
		over = 0;
		if (keep && hogan_piece_copy(sc, &pc)) {
			over = hogan_seg_count(pc.st);
		} else if (keep) {
			hogan_log(wrk, "hogan: malloc failed for body");
			keep = 0;
			hogan_keep_end(&segs, &claim);
			if (func == NULL) {
				hogan_piece_drop(&pc);
				failed = 1;
				break;
			}
		}
		if (pc.st != NULL) {
			ptr = (const char *)pc.st->ptr;
			len = pc.st->len;
		} else {
			ptr = rocksdb_pinnableslice_value(pc.ps, &len);
		}
		bytes += len;
		if (func != NULL) {
			u = OBJ_ITER_FLUSH;
			if (k == n - 1)
				u |= OBJ_ITER_END;
			if (ra.n > 0)
				t0 = VTIM_mono();
			r = func(priv, u, ptr, (ssize_t)len);
			if (ra.n > 0)
				fast =
				    (VTIM_mono() - t0) * (1 << 20) < HOGAN_AHEAD_SLOW * (double)len;
		}
		if (keep && (r == 0 || (r > 0 && k == n - 1))) {
			VTAILQ_INSERT_HEAD(&segs, pc.st, list);
			pc.st = NULL;
		}
		hogan_piece_drop(&pc);
		if (over && hogan_reclaim_delivery(sc, 0, len))
			excess = 1;
	}
	/* A failed read past a completed Range invalidates the stored
	 * object without changing the result for the verified range. */
	if (hogan_ahead_fini(wrk, &ra) && !failed)
		hogan_body_fail(sc, oc);
	if (excess)
		HSTAT_ADD(sc, c_overcommit, 1);
	if (func != NULL) {
		HSTAT_ADD(sc, c_stream, 1);
		HSTAT_ADD(sc, c_stream_bytes, bytes);
		(void)__atomic_add_fetch(&sc->streamed, bytes, __ATOMIC_RELAXED);
		if (failed)
			HSTAT_ADD(sc, c_stream_fail, 1);
		else if (r != 0 && k < n)
			(void)func(priv, OBJ_ITER_END, NULL, 0);
	}
	if (failed) {
		hogan_keep_end(&segs, &claim);
		hogan_body_fail(sc, oc);
		return -1;
	}
	HSTAT_ADD(sc, c_reload, 1);
	HSTAT_ADD(sc, c_reload_bytes, bytes);
	if (keep && r >= 0 && k == n && hogan_stream_publish(sc, oc, ho, &segs) && func != NULL)
		HSTAT_ADD(sc, c_stream_publish, 1);
	hogan_keep_end(&segs, &claim);
	/* The reference keeps the body in RAM once it is there, so without
	 * func the flag can only still be set when publishing failed. */
	if (func == NULL && (hogan_flags(ho) & HO_F_EVICTED)) {
		hogan_log(wrk, "hogan: malloc failed for reload");
		hogan_body_fail(sc, oc);
		return -1;
	}
	return r;
}

/* Make sure the body is in RAM, for a delivery. On failure the object is
 * killed (hogan_body_fail()). Every caller holds a reference and no lock. */
static int hogan_ensure_body(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc		*sc;
	struct hogan_obj	*ho;
	struct hogan_res	*nres = NULL;
	struct hogan_attr	 attr;
	struct storagehead	 body;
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
	if (hogan_split(sc, ho)) {
		/* Several includes or refreshes can need the whole body.
		 * Only the first has to assemble it. */
		stripe = &sc->prepare[ho->id % HOGAN_STRIPES];
		PTOK(pthread_mutex_lock(stripe));
		r = (hogan_flags(ho) & HO_F_EVICTED) ? hogan_stream(wrk, oc, ho, NULL, NULL) : 0;
		PTOK(pthread_mutex_unlock(stripe));
		return r;
	}

	stripe = &sc->stripes[ho->id % HOGAN_STRIPES];
	PTOK(pthread_mutex_lock(stripe));
	if (!(hogan_flags(ho) & HO_F_EVICTED)) {
		PTOK(pthread_mutex_unlock(stripe));
		return 0;
	}

	if (hogan_res_of(oc) == NULL) {
		/* Before the read, so that a failed malloc costs no I/O. */
		nres = calloc(1, sizeof *nres);
		if (nres == NULL) {
			hogan_log(wrk, "hogan: malloc failed for reload");
			goto fail;
		}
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

	VTAILQ_INIT(&body);
	if (st != NULL)
		VTAILQ_INSERT_HEAD(&body, st, list);
	(void)hogan_body_attach(sc, oc, ho, &body, nres);
	HSTAT_ADD(sc, c_reload, 1);
	HSTAT_ADD(sc, c_reload_bytes, blen);
	r = 0;
	goto out;

fail:
	free(nres);
out:
	PTOK(pthread_mutex_unlock(stripe));
	if (r == 0 && over && hogan_reclaim_delivery(sc, 0, st != NULL ? st->space : 0))
		HSTAT_ADD(sc, c_overcommit, 1);
	if (r != 0)
		hogan_body_fail(sc, oc);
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

/* Create an object hogan manages, in RAM that only hogan's eviction makes
 * room in: it moves saved bodies out to disk and removes objects not saved.
 * When that finds no room, the object is refused, and Vinyl stores it in
 * Transient storage with its TTL cut to shortlived.
 *
 * Nothing is nuked for RAM: strangelove at 0 makes SML's loop give up
 * instead. What Vinyl's LRU nukes first is mostly stubs, which hold no
 * body, so each nuke would delete a saved object and free next to no RAM,
 * and SML would try up to nuke_limit of them. LRU_NukeOne() decrements
 * strangelove even when it refuses, so it is restored rather than left at
 * what SML made of it, for the caps' nukes. */
static int hogan_allocobj_ram(struct worker *wrk, const struct stevedore *stv, struct hogan_sc *sc,
    struct objcore *oc, unsigned wsl, uint64_t bytes, int unsaved)
{
	int ok, sl;

	sl = wrk->strangelove;
	wrk->strangelove = 0;
	ok = SML_allocobj(wrk, stv, oc, wsl);
	wrk->strangelove = sl;
	if (!ok) {
		if (unsaved)
			HSTAT_ADD(sc, c_unsaved_transient, 1);
		return 0;
	}
	hogan_admit.oc = oc;
	hogan_admit.bytes = bytes;
	hogan_admit.unsaved = unsaved;
	return 1;
}

/* Where the caps make room for a new object: in the fetch, with the fetch's
 * worker (and its nuke_limit) and without the objhead lock, from
 * vbf_beresp2obj(). Vinyl's other callers, for a VCL-chosen response or
 * request body storage, pass private objects, which hogan neither counts
 * nor saves.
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
	uint64_t	 bytes, n, live;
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
	if (cl >= 0)
		bytes = hogan_rec_bytes((uint64_t)cl, 0, wsl, sc->cfg.piece);
	else
		bytes = __atomic_load_n(&sc->disk.avg_bytes, __ATOMIC_RELAXED);

	/* Refused before it takes any RAM, so the fetch's vbf_allocobj()
	 * stores it in Transient storage with its TTL cut to shortlived and
	 * no grace or keep. Kept in RAM, it could hold most of it. */
	if (sc->cfg.cap_disk > 0 && cl >= 0 && bytes > sc->cfg.too_big) {
		HSTAT_ADD(sc, c_too_big, 1);
		return 0;
	}
	/* After the stop's warning nothing new is saved (hogan_bocdone()),
	 * so a new object is created like one created while saves are
	 * stopped. Ahead of the disk= check, whose last resort nukes: the
	 * clean stop would write the deletes. */
	if (hogan_closing(sc)) {
		HSTAT_ADD(sc, c_stop_unsaved, 1);
		return hogan_allocobj_ram(wrk, stv, sc, oc, wsl, 0, 1);
	}
	if (hogan_disk_full(sc, bytes)) {
		HSTAT_ADD(sc, c_disk_full, 1);
		__atomic_store_n(&sc->disk.refused, 1, __ATOMIC_RELAXED);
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
		if (__atomic_load_n(&sc->disk.stuck, __ATOMIC_RELAXED) &&
		    cache_param->nuke_limit > 0 && n > 0 && LRU_NukeOne(wrk, stv->lru)) {
			HSTAT_ADD(sc, c_cap_nuke_stuck, 1);
			__atomic_add_fetch(&sc->disk.stuck_bytes, live / n, __ATOMIC_RELAXED);
		}
		return hogan_allocobj_ram(wrk, stv, sc, oc, wsl, 0, 1);
	}
	if (!hogan_allocobj_ram(wrk, stv, sc, oc, wsl, bytes, 0))
		return 0;

	HSTAT_ADD(sc, g_objects, 1);
	HSTAT_ADD(sc, g_live_bytes, bytes);
	if (sc->cfg.cap_objects == 0 && sc->cfg.cap_disk == 0)
		return 1;

	for (;;) {
		n = __atomic_load_n(&sc->stats->g_objects, __ATOMIC_RELAXED);
		live = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		obj_over = sc->cfg.cap_objects > 0 && n > sc->cfg.cap_objects;
		disk_over = sc->cfg.cap_disk > 0 && live > sc->cfg.live_target;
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
			/* Without a stub its body goes straight to SML,
			 * which may nuke for it after all. */
			HSTAT_ADD(sc, c_unsaved_dropped, 1);
		} else if (admitted) {
			HSTAT_SUB(sc, g_objects, 1);
			HSTAT_SUB(sc, g_live_bytes, bytes);
		}
		return;
	}
	if (unsaved)
		hogan_flag_set(ho, HO_F_UNCOUNTED | HO_F_REFUSED);
	else if (!admitted)
		HSTAT_ADD(sc, g_objects, 1);
	ho->charged = bytes;
	ho->magic = HOGAN_OBJ_MAGIC;
	/* A tagged fetch reserved this id before reading the origin. Transfer it
	 * exactly once so a purge that completed during the fetch still wins.
	 * Unreserved fetches still take a unique next_id for untagged storage;
	 * if they carry tags, hogan_tag_register() catches ho->id != reservation
	 * and rejects reusable publication. */
	fs = NULL;
	if (sc->cfg.tags_header != NULL) {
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
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	} else {
		hogan_order_lock(sc);
		if (sc->next_id != UINT64_MAX) {
			hogan_id_promise_locked(sc, 1);
			ho->id = sc->next_id++;
		}
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
	}
	if (ho->id == 0) {
		free(ho);
		free(res);
		if (unsaved) {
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

/* Body storage for an object with a stub. SML may not nuke for it, for the
 * reason given at hogan_allocobj_ram(); hogan_alloc() moves saved bodies
 * out to disk and removes finished objects that were not saved. An object
 * without a stub (private, hit-for-miss) is on neither of hogan's lists,
 * so only a nuke or its TTL frees its RAM, and it goes straight to SML. A
 * failure is counted in c_fail, and in one of the counters below for an
 * object that will not be saved. */
static int v_matchproto_(objgetspace_f)
    hogan_getspace(struct worker *wrk, struct objcore *oc, ssize_t *sz, uint8_t **ptr)
{
	struct hogan_sc *sc;
	int		 refused, r, sl;

	if (oc->stobj->priv2 == 0)
		return SML_methods.objgetspace(wrk, oc, sz, ptr);
	sc = hogan_sc_of(oc);
	refused = (hogan_flags(hogan_ho(oc)) & HO_F_REFUSED) != 0;
	sl = wrk->strangelove;
	wrk->strangelove = 0;
	r = SML_methods.objgetspace(wrk, oc, sz, ptr);
	wrk->strangelove = sl;
	if (!r && refused)
		HSTAT_ADD(sc, c_unsaved_fail, 1);
	else if (!r && hogan_closing(sc))
		HSTAT_ADD(sc, c_stop_fetch_fail, 1);
	return r;
}

/* ESI data for an object with a stub, as for hogan_getspace(). It is the
 * one attribute SML allocates storage for, with nukes allowed.
 *
 * It is tried first with no nukes, and then once with them: a 304 copies
 * the stale object's ESI data and asserts that the copy succeeds, so
 * failing it would panic the child, where stock Vinyl nukes for it. ESI
 * data is small and few objects have it, so the nukes this allows stay
 * rare. */
static void *hogan_setattr_esi(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, ssize_t len, const void *ptr)
{
	struct object *o;
	void	      *r;
	int	       sl;

	(void)sc;
	CAST_OBJ_NOTNULL(o, oc->stobj->priv, OBJECT_MAGIC);
	sl = wrk->strangelove;
	wrk->strangelove = 0;
#ifdef HOGAN_DEBUG
	if (sc->test_esi_nuke && o->aa_esidata == NULL)
		r = NULL;
	else
#endif
		r = SML_methods.objsetattr(wrk, oc, OA_ESIDATA, len, ptr);
	wrk->strangelove = sl;
	if (r == NULL)
		r = SML_methods.objsetattr(wrk, oc, OA_ESIDATA, len, ptr);
	return r;
}

/* Only called during the fetch: ObjSetAttr() asserts a boc. */
static void *v_matchproto_(objsetattr_f) hogan_setattr(
    struct worker *wrk, struct objcore *oc, enum obj_attr attr, ssize_t len, const void *ptr)
{
	struct hogan_sc *sc;
	void		*r;

	sc = oc->stobj->priv2 != 0 ? hogan_sc_of(oc) : NULL;
	if (attr == OA_ESIDATA && sc != NULL)
		r = hogan_setattr_esi(wrk, sc, oc, len, ptr);
	else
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

/* Queue the save; the writer does the I/O. No objcore reference is taken:
 * objfree and slim take the object back out of the queue before its memory
 * goes. Vinyl calls this without oh->mtx (HSH_DerefBoc() unlocks first).
 *
 * An object created while saves were stopped keeps its mark until its
 * save is queued, it becomes a finished object not saved, or it is given
 * up, each under q_mtx. It counts in g_objects only once queued, after
 * every way out, so nothing has to take it out again.
 *
 * An object not saved keeps its own TTL and is listed for
 * hogan_evict_unsaved(). Nothing here may nuke: on a client's thread,
 * strangelove is the Vary counter. */
static void v_matchproto_(objbocdone_f)
    hogan_bocdone(struct worker *wrk, struct objcore *oc, struct boc *boc)
{
	struct hogan_obj *ho;
	struct hogan_sc	 *sc;
	struct hogan_rec *r;
	struct object	 *o = NULL;
	struct storage	 *st;
	uint64_t	  len = 0, bytes, avg;
	int		  unsaved = 0, refused, wake;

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
	/* After the stop's warning: not saved, and so charged and listed like
	 * any object not saved, where hogan_evict_unsaved() can reach it. */
	if (hogan_closing(sc)) {
		unsaved = 1;
		goto nosave;
	}
	VTAILQ_FOREACH (st, &o->list, list)
		len += st->len;
	bytes = hogan_rec_bytes(len, hogan_vary_len(sc, ho),
	    (uint64_t)o->va_headers_len + (o->aa_esidata != NULL ? o->aa_esidata->len : 0),
	    sc->cfg.piece);
	if (hogan_flags(ho) & HO_F_TAGGED) {
		struct hogan_tag_pending *pending;
		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		pending = hogan_tag_pending_find_locked(sc, ho->id);
		if (pending != NULL)
			bytes += HG_DIGEST_LEN * pending->set->n;
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
	}
	/* Without a Content-Length, this is the first time the size is
	 * known. Left out of the average: one such body would raise the
	 * expected size of the next hundred objects by megabytes.
	 *
	 * The late counters are for objects created while saves ran; the
	 * outcome of one created during a stop is in the c_unsaved_*
	 * counters, so each object is counted once. */
	if (sc->cfg.cap_disk > 0 && bytes > sc->cfg.too_big) {
		if (!refused)
			HSTAT_ADD(sc, c_late_too_big, 1);
		unsaved = 1;
		goto nosave;
	}
	avg = __atomic_load_n(&sc->disk.avg_bytes, __ATOMIC_RELAXED);
	__atomic_store_n(
	    &sc->disk.avg_bytes, avg == 0 ? bytes : avg - avg / 16 + bytes / 16, __ATOMIC_RELAXED);
	if (hogan_disk_full(sc, bytes)) {
		if (!refused)
			HSTAT_ADD(sc, c_late_disk_full, 1);
		__atomic_store_n(&sc->disk.refused, 1, __ATOMIC_RELAXED);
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
	r->u.save.oc = oc;
	r->u.save.copied = 0;

	PTOK(pthread_mutex_lock(&sc->q.mtx));
	/* Restored objects arrive here from the loader as HQ_SAVED. */
	if (ho->qstate != HQ_NONE || !sc->q.running || (hogan_flags(ho) & HO_F_TAG_INVALID)) {
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		FREE_OBJ(r);
		goto nosave;
	}
	/* The writer stores the body and the reload checks it against
	 * OA_LEN, so the two must agree. */
	assert(len == hogan_body_len(ho));
	/* Refusal lets finished bodies become evictable without waiting
	 * for the disk. Waiting pins both bodies and worker threads until
	 * the writer makes progress. Capacity removals made at admission
	 * are not undone if the replacement's save is refused.
	 *
	 * One save larger than the cap goes in alone. The record bytes are
	 * counted, not the body alone: with disk= the reserve's two queue=
	 * are meant to cover every save in flight, and saves of headers only
	 * would otherwise always fit. */
	if (sc->q.bytes > 0 && sc->q.bytes + bytes > sc->cfg.q_cap) {
		if (sc->q.failing) {
			if (!refused)
				HSTAT_ADD(sc, c_persist_fail, 1);
		} else {
			/* Only taking the batch makes room. */
			sc->q.full = 1;
			if (sc->q.w_linger)
				PTOK(pthread_cond_signal(&sc->q.work));
			if (!refused)
				HSTAT_ADD(sc, c_queue_full, 1);
		}
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		FREE_OBJ(r);
		unsaved = 1;
		goto nosave;
	}
	/* Saves resumed before the fetch ended. Nothing is nuked for it: a
	 * cap it takes over is won back by later new objects (c_cap_over). */
	if (refused) {
		AN(hogan_unrefuse_locked(ho));
		hogan_flag_clear(ho, HO_F_UNCOUNTED);
		HSTAT_ADD(sc, g_objects, 1);
		HSTAT_ADD(sc, c_unsaved_resumed, 1);
	}
	AN(hogan_res_of(oc));
	AZ(hogan_res_of(oc)->save);
	hogan_res_of(oc)->save = r;
	ho->qstate = HQ_QUEUED;
	r->u.save.qbytes = bytes;
	sc->q.bytes += bytes;
	sc->stats->g_queue_bytes = sc->q.bytes;
	/* Counted at the queue, not at the write: the bytes are known now,
	 * and queue= bounds how far ahead of the disk this runs. */
	hogan_charge_locked(sc, ho, bytes);
	wake = hogan_enqueue_locked(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	hogan_wake(sc, wake);
	return;

nosave:
	/* What allocobj expected to save is not coming. A restored object
	 * that a lookup reloaded before this ran is already saved, and is
	 * left as it is. */
	PTOK(pthread_mutex_lock(&sc->q.mtx));
	if (unsaved && ho->qstate == HQ_NONE) {
		hogan_unsaved_charge_locked(sc, oc);
	} else {
		unsaved = 0;
		if (hogan_unrefuse_locked(ho))
			HSTAT_ADD(sc, c_unsaved_dropped, 1);
		if (ho->qstate == HQ_NONE)
			hogan_charge_locked(sc, ho, 0);
	}
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	if (!unsaved)
		return;
	hogan_unsaved_list(sc, oc);
	if (!refused)
		HSTAT_ADD(sc, c_unsaved_at_end, 1);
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
	uint64_t	  body_len;

	if (!saved)
		return;
	/* hogan_placeholder() has zeroed the length of an object it made. */
	body_len = (hogan_flags(ho) & HO_F_BROKEN) ? HOGAN_LEN_UNKNOWN : hogan_body_len(ho);
#ifdef HOGAN_DEBUG
	if (sc->test_late_free != NULL && access(sc->test_late_free, F_OK) == 0) {
		unsigned n;

		n = __atomic_fetch_add(&sc->test_late_n, 1, __ATOMIC_ACQ_REL);
		if (n < 16) {
			sc->test_late_ids[n] = ho->id;
			sc->test_late_lens[n] = body_len;
			return;
		}
	}
#endif
	ALLOC_OBJ(r, HOGAN_REC_MAGIC);
	AN(r);
	r->kind = HR_DELETE;
	r->id = ho->id;
	r->u.del.qbytes = ho->charged;
	r->u.del.body_len = body_len;
	if (!hogan_enqueue(sc, r, NULL)) {
		FREE_OBJ(r);
		hogan_db_delete(sc, ho->id, body_len);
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
	saved = hogan_q_detach(sc, oc, ho, 0, 0);
	hogan_free_delete(sc, ho, saved);
	if (hogan_flags(ho) & HO_F_TAGGED)
		(void)hogan_tag_pending_drop(sc, ho->id);

	/* Under res_mtx, which an eviction holds while it sets STUB. */
	PTOK(pthread_mutex_lock(&sc->res_mtx));
	flags = hogan_flags(ho);
	res = hogan_res_of(oc);
	if (flags & HO_F_LISTED) {
		AN(res);
		VTAILQ_REMOVE(hogan_res_head(sc, res), res, list);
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

/* Both Vinyl's LRU and Hogan's unsaved eviction slim dying objects.
 * Remove their cap charge here rather than waiting for final destruction,
 * so later admissions do not remove extra victims for the same space. */
static void v_matchproto_(objslim_f) hogan_slim(struct worker *wrk, struct objcore *oc)
{
	struct hogan_sc	 *sc;
	struct hogan_obj *ho;
	pthread_mutex_t	 *stripe;

	if (oc->stobj->priv2 == 0) {
		SML_methods.objslim(wrk, oc);
		return;
	}
	sc = hogan_sc_of(oc);
	ho = hogan_ho(oc);
	(void)hogan_q_detach(sc, oc, ho, (oc->flags & OC_F_DYING) != 0, 1);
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
	struct hogan_obj *ho;

	if (oc->stobj->priv2 != 0) {
		ho = hogan_ho(oc);
		if (hogan_flags(ho) & HO_F_STUB)
			hogan_stub_reload(wrk, oc, ho, 1);
		/* The flags first: until the fetch has ended the length is not
		 * known, and until then no body is on disk only. */
		if ((hogan_flags(ho) & (HO_F_EVICTED | HO_F_BROKEN)) == HO_F_EVICTED &&
		    hogan_split(hogan_sc_of(oc), ho))
			return hogan_stream(wrk, oc, ho, priv, func);
	}
	if (hogan_ensure_body(wrk, oc))
		return -1;
	return SML_iterator(wrk, oc, priv, func, final);
}

static vai_hdl v_matchproto_(vai_init_f) hogan_vai_init(
    struct worker *wrk, struct objcore *oc, struct ws *ws, vai_notify_cb *notify, void *notify_priv)
{

	/* SML_iterator() calls vai_init after hogan_iterator() has already
	 * loaded the body, so this cannot fail on that path; a NULL return
	 * would trip SML_iterator()'s AN(hdl). */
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
	 * flags. Reloading here, with the body unless it is split, finds a
	 * failed read before any delivery code looks at the object. */
	if (hogan_flags(ho) & HO_F_STUB)
		hogan_stub_reload(wrk, oc, ho, 1);
	/* Our reference keeps eviction, and so the free of res, away until
	 * we return; only a concurrent reload can change the pointer, from
	 * NULL to a new one. A body on disk is listed by its reload. */
	res = hogan_res_of(oc);
	if (res == NULL)
		return;
	sc = hogan_sc_of(oc);
	if (pthread_mutex_trylock(&sc->res_mtx))
		return;
	if (now - res->touched < cache_param->lru_interval) {
		PTOK(pthread_mutex_unlock(&sc->res_mtx));
		return;
	}
	if (hogan_flags(ho) & HO_F_LISTED) {
		VTAILQ_REMOVE(hogan_res_head(sc, res), res, list);
		VTAILQ_INSERT_TAIL(hogan_res_head(sc, res), res, list);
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
	(void)ev;
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (oc->stobj->stevedore != sc->stv || oc->stobj->priv2 == 0)
		return;
	ho = hogan_ho(oc);
	if (oc->objhead == NULL)
		return;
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
	hogan_meta_build(&r->u.meta, oc, ban_t);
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
	rocksdb_put_cf(sc->db, sc->wopt_sync, sc->cf_meta, key, sizeof key,
	    (const char *)&r->u.meta, sizeof r->u.meta, &err);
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
	hogan_reg_remove(sc, oc, ho);
	if (sc->cfg.tags_header != NULL) {
		PTOK(pthread_mutex_lock(&sc->meta_stripes[ho->id % HOGAN_STRIPES].mtx));
		hogan_flag_set(ho, HO_F_TAG_INVALID);
		PTOK(pthread_mutex_unlock(&sc->meta_stripes[ho->id % HOGAN_STRIPES].mtx));
#ifdef HOGAN_DEBUG
		HSTAT_ADD(sc, c_test_tag_invalid, 1);
#endif
	}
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
 * Lock order: hogan_rej_mtx, then oh->mtx. Never taken under tags.order_mtx.
 *
 * A request told so restarts, which uses one of its max_restarts, and one
 * that sits through more rejected fetches in a row than that is answered
 * with a 503. The documented VCL therefore passes on its last restart.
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
		if (sc->cfg.tags_header == NULL)
			continue;
		hogan_order_lock(sc);
		VTAILQ_FOREACH (fs, &sc->tags.fetches, list)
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
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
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
 *    tags crossed its fetch, or if a reserved fetch cannot validate its
 *    tags (store uncertain, read error, or digest allocation
 *    failure), it is rejected so holders refetch under a new reservation.
 *    A header that does not parse or an unreserved fetch remains killed so
 *    waiters do not loop on restarts. */
static enum hogan_pub hogan_pub_judge(
    struct worker *wrk, struct hogan_sc *sc, struct objcore *oc, const struct hogan_pub_fetch *pf)
{
	struct hogan_tagset    *set = NULL;
	const char	       *value = NULL;
	char		       *err = NULL;
	struct hg_digest	set_stack[16], src_stack[16];
	const struct hg_digest *set_d = NULL, *src_d = NULL;
	struct hg_digest       *set_heap = NULL, *src_heap = NULL;
	unsigned		set_n = 0, src_n = 0;
	uint64_t		set_cseq = 0, src_cseq = 0;
	enum hogan_pub		v = HOGAN_PUB_KEEP;
	int			multiple = 0, tags, uncertain;
	int			check_src, check_set, set_oom = 0;

	AN(sc->cfg.tags_header);
	tags = hogan_pub_tags_apply(sc, oc);
	if (tags)
		value = hogan_tag_header(wrk, oc, sc, &multiple);
	/* Parsed before locks: allocation and digest checks stay unlocked. */
	if (value != NULL && !multiple && pf->sc == sc) {
		set = hogan_tags_parse(
		    value, strlen(value), sc->cfg.tag_max_count, sc->cfg.tag_max_bytes, &err);
		free(err);
	}
	if (set != NULL &&
	    hogan_tag_digests_buf(set, set_stack, 16, &set_d, &set_heap, &set_n) != 0) {
		hogan_tagset_free(set);
		set = NULL;
		set_oom = 1;
	}
	check_src = pf->was_304 && pf->src.stv == sc->stv;
	check_set = value != NULL && set != NULL && pf->reservation != 0;

	for (unsigned attempt = 0; attempt < 5; attempt++) {
		int src_stale = 0, set_stale = 0, r_src = 0, r_set = 0;

		if (check_src) {
			free(src_heap);
			src_heap = NULL;
			if (hogan_tag_304_src_check(sc, &pf->src, NULL, src_stack, 16, &src_d,
				&src_heap, &src_n, &src_cseq) != HTG_FRESH)
				src_stale = 1;
		}
		if (!src_stale && check_set) {
			if (hogan_tag_digests_check(sc, pf->reservation, set_d, set_n, NULL,
				&set_cseq, NULL) != HTG_FRESH)
				set_stale = 1;
		}

		hogan_order_lock(sc);
		PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
		uncertain = sc->tags.uncertain;
		if (src_stale)
			v = HOGAN_PUB_REJECT;
		else if (check_src && pf->src.dying)
			v = HOGAN_PUB_REJECT;
		else if (check_src && uncertain)
			v = HOGAN_PUB_REJECT;
		else if (check_src &&
		    (r_src = hogan_tag_304_revalidate_locked(
			 sc, &pf->src, src_cseq, src_d, src_n)) != 0) {
			if (r_src == 1)
				v = HOGAN_PUB_REJECT;
		} else if (value != NULL) {
			v = HOGAN_PUB_KILL;
			if (set_oom && pf->reservation != 0) {
				v = HOGAN_PUB_REJECT;
			} else if (check_set) {
				if (set_stale || uncertain)
					v = HOGAN_PUB_REJECT;
				else if ((r_set = hogan_tag_ring_stale_locked(
					      sc, set_cseq, pf->reservation, set_d, set_n)) == 1)
					v = HOGAN_PUB_REJECT;
			}
		} else if (uncertain && oc->stobj->stevedore == sc->stv) {
			v = HOGAN_PUB_KILL;
		} else {
			v = HOGAN_PUB_KEEP;
		}
		PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		PTOK(pthread_mutex_unlock(&sc->tags.order_mtx));
		if (r_src != -1 && r_set != -1) {
			free(src_heap);
			free(set_heap);
			hogan_tagset_free(set);
			return v;
		}
	}
	free(src_heap);
	free(set_heap);
	hogan_tagset_free(set);
	return check_src || check_set || (set_oom && pf->reservation != 0) ? HOGAN_PUB_REJECT
									   : HOGAN_PUB_KILL;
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
		if (sc->cfg.tags_header == NULL)
			continue;
		v = hogan_pub_judge(wrk, sc, oc, pf);
		hogan_pub_apply(sc, oc, v);
		if (v > worst)
			worst = v;
	}
	return worst;
}

/* A fetched object that hogan_objsetstate() did not see is judged here,
 * also when it is already dying: a lookup that found it first may have
 * killed it without the rejection that its waiters need. HSH_Kill() may
 * run here, because neither HSH_Unbusy() nor HSH_Insert() holds oh->mtx
 * across EXP_Insert(). A restored object has no busyobj and is not
 * judged. */
static void v_matchproto_(obj_event_f)
    hogan_oc_insert(struct worker *wrk, void *priv, struct objcore *oc, unsigned ev)
{
	struct hogan_sc	      *sc;
	struct hogan_pub_fetch pf;
	struct busyobj	      *bo;

	assert(ev == OEV_INSERT);
	CAST_OBJ_NOTNULL(sc, priv, HOGAN_SC_MAGIC);
	CHECK_OBJ_NOTNULL(oc, OBJCORE_MAGIC);
	if (sc->cfg.tags_header == NULL)
		return;
	/* Register live tagged objects on OEV_INSERT (not hogan_stub_new or
	 * hogan_objsetstate) so every registered oc is guaranteed to reach
	 * OEV_EXPIRE for removal and already carries its final HO_F_TAGGED flag. */
	if (sc->cfg.reaper && !hogan_closing(sc) && oc->stobj->stevedore == sc->stv &&
	    oc->stobj->priv2 != 0 && (hogan_flags(hogan_ho(oc)) & HO_F_TAGGED))
		(void)hogan_reg_insert(sc, oc, hogan_ho(oc));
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
 * finds. */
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
	if (sc->cfg.tags_header == NULL)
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
		PTOK(pthread_mutex_lock(&sc->q.mtx));
		if (sc->q.ban_unsaved < seq + 1)
			sc->q.ban_unsaved = seq + 1;
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
		r->u.bans.data = malloc(len > 0 ? len : 1);
	if (r == NULL || r->u.bans.data == NULL) {
		if (r != NULL)
			FREE_OBJ(r);
		HSTAT_ADD(sc, c_ban_export_skip, 1);
		return;
	}
	r->kind = HR_BANS;
	memcpy(r->u.bans.data, bans, len);
	r->u.bans.len = len;
	r->u.bans.bound = bound;

	/* While batch writes fail, every new ban's key fails too, and each
	 * one brings a whole list here. Only one waits in the queue: the one
	 * with the highest bound, which holds every ban the others do bar
	 * those retired since, and goes in behind everything they would have.
	 * Of two with the same bound, the one that came last stays, which
	 * may be the older snapshot; as hogan_bans_take() says, either is
	 * safe. */
	old = NULL;
	wake = 0;
	PTOK(pthread_mutex_lock(&sc->q.mtx));
	queued = sc->q.running;
	if (queued) {
		if (sc->q.bans != NULL && sc->q.bans->u.bans.bound > r->u.bans.bound) {
			old = r;
		} else {
			old = sc->q.bans;
			if (old != NULL) {
				VTAILQ_REMOVE(&sc->q.list, old, list);
				sc->q.len--;
				sc->q.items--;
			}
			sc->q.bans = r;
			wake = hogan_enqueue_locked(sc, r);
		}
	}
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	hogan_wake(sc, wake);
	if (old != NULL) {
		HSTAT_ADD(sc, c_ban_export_skip, 1);
		free(old->u.bans.data);
		FREE_OBJ(old);
	}
	if (queued)
		return;

	/* Fallback path if Vinyl exports bans after final close (when the writer
	 * thread has stopped). bans_mtx preserves the writer's ordering rule so
	 * an older export snapshot cannot overwrite a newer export's deletes. */
	PTOK(pthread_mutex_lock(&sc->q.bans_mtx));
	PTOK(pthread_mutex_lock(&sc->q.mtx));
	take = hogan_bans_take(sc, r);
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	if (take) {
		wb = rocksdb_writebatch_create();
		hogan_wb_bans(sc, wb, r);
		rocksdb_write(sc->db, sc->wopt_sync, wb, &err);
		rocksdb_writebatch_destroy(wb);
		if (err == NULL) {
			PTOK(pthread_mutex_lock(&sc->q.mtx));
			if (sc->q.ban_unsaved != 0 && sc->q.ban_unsaved <= r->u.bans.bound)
				sc->q.ban_unsaved = 0;
			PTOK(pthread_mutex_unlock(&sc->q.mtx));
		}
	}
	PTOK(pthread_mutex_unlock(&sc->q.bans_mtx));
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
	free(r->u.bans.data);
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
	sc->load.load_ban = VTAILQ_FIRST(&ban_head);
	CHECK_OBJ_NOTNULL(sc->load.load_ban, BAN_MAGIC);
	sc->load.load_ban_t = BAN_Time(sc->load.load_ban);
	sc->load.load_pending_t = 0.0;
	VTAILQ_FOREACH (b, &ban_head, list) {
		if (!(b->flags & BANS_FLAG_COMPLETED)) {
			sc->load.load_pending_t = BAN_Time(b);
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
	assert(hi <= sc->load.load_hi);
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
	__atomic_add_fetch(&sc->disk.del_seq, 1, __ATOMIC_RELAXED);
	return 1;
}

/* The loader can find millions of stale records after a broad purge; batch
 * their deletes in groups of HOGAN_BATCH to amortize rocksdb_write() calls. */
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
		sc->load.tag_load_failed = 1;
		return 0;
	}
	__atomic_add_fetch(&sc->disk.del_seq, *nids, __ATOMIC_RELAXED);
	HSTAT_ADD(sc, c_delete, *nids);
	rocksdb_writebatch_destroy(wb);
	*wbp = rocksdb_writebatch_create();
	*nids = 0;
	return 1;
}

/* fv is the object's CF fixed value, or NULL when it has none. */
static int hogan_load_delete_add(struct hogan_sc *sc, rocksdb_writebatch_t **wbp, unsigned *nids,
    uint64_t id, const char *fv, size_t fvl)
{
	assert(*nids < HOGAN_BATCH);
	hogan_wb_delete(sc, *wbp, id, hogan_fixed_len(fv, fvl));
	if (++*nids == HOGAN_BATCH)
		return hogan_load_delete_flush(sc, wbp, nids);
	return 1;
}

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
	sc->load.tag_load_failed = 1;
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

	*ban = NULL;
	if (m == NULL || fv == NULL || EXP_WHEN(m) < t_now)
		return NULL;
	vary = hogan_fixed_parse(fv, fvl, f, &digests, ntags);
	/* The last zero-based piece index must fit in its four key bytes. */
	if (vary == NULL || vbe64dec(f->fa_len) > INT64_MAX ||
	    hogan_npieces(vbe64dec(f->fa_len), sc->cfg.piece) > (uint64_t)UINT32_MAX + 1)
		return NULL;
	if (sc->cfg.tags_header != NULL && *ntags > 0 &&
	    hogan_tag_digests_check(sc, id, digests, *ntags, NULL, NULL, NULL) != HTG_FRESH)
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
	if (sc->cfg.cap_objects == 0 && sc->cfg.cap_disk == 0)
		return 0;
	assert(sc->load.load_hi > 0);
	hogan_key(sc->load.load_hi - 1, key);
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
		bytes += hogan_fixed_charge(&f, fvl, sc->cfg.piece);
		if ((sc->cfg.cap_objects > 0 && n > sc->cfg.cap_objects) ||
		    (sc->cfg.cap_disk > 0 && bytes > sc->cfg.live_target)) {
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

	PTOK(pthread_mutex_lock(&sc->q.mtx));
	AN(sc->q.running);
	if (sc->q.failing && sc->q.len > HOGAN_LOAD_QUEUE) {
		PTOK(pthread_mutex_unlock(&sc->q.mtx));
		return 0;
	}
	wake = hogan_enqueue_locked(sc, r);
	/* The writer broadcasts q_done when a write first fails. */
	while (sc->q.len > HOGAN_LOAD_QUEUE && !sc->q.failing) {
		if (wake) {
			PTOK(pthread_cond_signal(&sc->q.work));
			wake = 0;
		}
		PTOK(pthread_cond_wait(&sc->q.done, &sc->q.mtx));
	}
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
	if (ban_t >= sc->load.load_pending_t && ban_t < sc->load.load_ban_t) {
		ALLOC_OBJ(r, HOGAN_REC_MAGIC);
		if (r != NULL) {
			r->kind = HR_META;
			r->id = id;
			r->u.meta = *m;
			r->u.meta.ban_t = sc->load.load_ban_t;
			if (hogan_load_queue(sc, r)) {
				ban = sc->load.load_ban;
				ban_t = sc->load.load_ban_t;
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
	ho->charged = hogan_fixed_charge(&f, fvl, sc->cfg.piece);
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
	(void)__atomic_add_fetch(&sc->disk.rec_objects, 1, __ATOMIC_RELAXED);
	(void)__atomic_add_fetch(&sc->disk.rec_bytes, ho->charged, __ATOMIC_RELAXED);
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

	if (sc->cfg.cap_objects == 0 && sc->cfg.cap_disk == 0) {
		s = "off: no objects= or disk=";
		r = HOGAN_SCAN_OFF;
	} else if (sc->load.closed_state == HOGAN_CLOSED_NONE) {
		s = "ran: no figures from a clean stop";
		r = HOGAN_SCAN_NONE;
	} else if (sc->load.closed_state == HOGAN_CLOSED_BAD) {
		s = "ran: the figures of the last stop are unreadable";
		r = HOGAN_SCAN_BAD;
	} else if (sc->load.closed_state == HOGAN_CLOSED_UNCLEAN) {
		s = "ran: the last stop was not clean";
		r = HOGAN_SCAN_BAD;
	} else if (sc->load.closed_state == HOGAN_CLOSED_CHANGED) {
		s = "ran: the store was written after the figures of the "
		    "last clean stop";
		r = HOGAN_SCAN_BAD;
	} else {
		assert(sc->load.closed_state == HOGAN_CLOSED_OK);
		r = (sc->cfg.cap_objects > 0 && sc->load.closed_objects > sc->cfg.cap_objects) ||
			(sc->cfg.cap_disk > 0 && sc->load.closed_bytes > sc->cfg.live_target)
		    ? HOGAN_SCAN_OVER
		    : HOGAN_SCAN_SKIP;
		AN(snprintf(why, len,
		       "%s: at most %ju objects and %ju bytes "
		       "at the last clean stop, %s objects=%ju and a live target "
		       "of %ju bytes for disk=%ju (0 is off)",
		       r == HOGAN_SCAN_SKIP ? "skipped" : "ran", (uintmax_t)sc->load.closed_objects,
		       (uintmax_t)sc->load.closed_bytes, r == HOGAN_SCAN_SKIP ? "within" : "over",
		       (uintmax_t)sc->cfg.cap_objects, (uintmax_t)sc->cfg.live_target,
		       (uintmax_t)sc->cfg.cap_disk) > 0);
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
	if (sc->load.tag_load_failed) {
		rocksdb_writebatch_destroy(delete_wb);
		goto loader_done;
	}
	if (cut > 0) {
		if (hogan_db_clear(sc, 0, cut, "over objects= or disk=")) {
			HSTAT_ADD(sc, c_restore_capped, capped);
			fprintf(stderr,
			    "hogan: dropped the %ju oldest objects "
			    "to fit objects=%ju and disk=%ju (0 is off)\n",
			    (uintmax_t)capped, (uintmax_t)sc->cfg.cap_objects,
			    (uintmax_t)sc->cfg.cap_disk);
		} else {
			sc->load.tag_load_failed = 1;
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
			if (!hogan_db_clear(
				sc, id, sc->load.load_hi, "records in another format")) {
				sc->load.tag_load_failed = 1;
				delete_failed = 1;
				break;
			}
			cleared = 1;
			skipped++;
			continue;
		}
		/* A fixed record below id has lost its meta record. */
		while (have_f && fid < id) {
			fv = rocksdb_iter_value(fit, &fvl);
			if (!hogan_load_delete_add(sc, &delete_wb, &ndeleted, fid, fv, fvl)) {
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
		if (!one && !hogan_load_delete_add(sc, &delete_wb, &ndeleted, id, fv, fvl)) {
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
			fv = rocksdb_iter_value(fit, &fvl);
			if (!hogan_load_delete_add(sc, &delete_wb, &ndeleted, fid, fv, fvl)) {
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
	if (sc->load.tag_load_failed)
		hogan_unclean(sc, "the loader could not read or clean the store");
	/* load_ban may be retired once BAN_Compile() lets go of the ban
	 * list. */
	sc->load.load_ban = NULL;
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

#include "hogan_files.inc"

/*--------------------------------------------------------------------
 * Opening RocksDB, in the cache process: its background threads would not
 * survive the fork from the manager.
 */

/* Without a bound RocksDB keeps every table and blob file it has opened
 * open, and BlobDB writes a blob file per memtable flush, so a cache keeps
 * roughly its body bytes divided by memtable= of them. Once the process runs
 * out of descriptors the next RocksDB file open (flush, compaction, or read)
 * fails, which can wedge writes until reopen. max_open_files bounds the table
 * cache, which holds open blob files too. Hogan raises the soft limit to the
 * hard limit and gives RocksDB half minus HOGAN_FD_UNCACHED (for MANIFEST,
 * INFO LOG, and active flush/compaction files), leaving the other half for
 * Vinyl sockets.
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
	sc->cfg.max_open_files = (int)m;

	dir = opendir(sc->cfg.path);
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
	    (uintmax_t)rl.rlim_cur, (uintmax_t)was, sc->cfg.max_open_files,
	    (uintmax_t)((m * sc->cfg.memtable) >> 30), sc->cfg.memtable, files);
	if (e != 0)
		fprintf(stderr,
		    "hogan: warning: cannot raise the open file "
		    "limit to %ju: %s\n",
		    (uintmax_t)rl.rlim_max, strerror(e));
	if (sc->cfg.max_open_files < HOGAN_FD_LOW)
		fprintf(stderr,
		    "hogan: warning: open file limit %ju is low "
		    "for memtable=%zu: past %d files, reads reopen them; raise "
		    "it (ulimit -n) or memtable=\n",
		    (uintmax_t)rl.rlim_cur, sc->cfg.memtable, sc->cfg.max_open_files);
	if (files > (unsigned)sc->cfg.max_open_files)
		fprintf(stderr,
		    "hogan: warning: %u table and blob files, more "
		    "than the %d RocksDB may keep open: reads reopen files; "
		    "raise the open file limit (ulimit -n)\n",
		    files, sc->cfg.max_open_files);
}

/* RocksDB refuses to open with direct I/O on a filesystem without O_DIRECT,
 * and its message does not say which of hogan's options asked for it.
 * Matching its text can break with a RocksDB upgrade; the hint is then
 * left out, which is better than a wrong one. */
static void hogan_open_error(const struct hogan_sc *sc, const char *err)
{
	int    both = sc->cfg.direct_reads && sc->cfg.direct_writes;
	size_t l;

	if ((!sc->cfg.direct_reads && !sc->cfg.direct_writes) ||
	    strstr(err, "Direct I/O") == NULL) {
		fprintf(stderr, "hogan: rocksdb_open(%s): %s\n", sc->cfg.path, err);
		return;
	}
	l = strlen(err);
	if (l > 0 && err[l - 1] == '.')
		l--;
	fprintf(stderr,
	    "hogan: rocksdb_open(%s): %.*s (%s: this filesystem "
	    "needs %s)\n",
	    sc->cfg.path, (int)l, err,
	    both		       ? "direct_reads=1, direct_writes=1"
		: sc->cfg.direct_reads ? "direct_reads=1"
				       : "direct_writes=1",
	    both		       ? "direct_reads=0,direct_writes=0"
		: sc->cfg.direct_reads ? "direct_reads=0"
				       : "direct_writes=0");
}

#include "hogan_disk.inc"

static void hogan_db_open(struct hogan_sc *sc)
{
	const char		*cf_names[5] = {"default", "meta", "fixed", "body", "tag_gen"};
	const rocksdb_options_t *cf_opts[5];
	rocksdb_column_family_handle_t *cfh[5];
	rocksdb_iterator_t	       *it;
	const char		       *k, *v;
	size_t				kl, vl;
	char			       *err = NULL, mkey[8];
	uint64_t			mark = 0, history_floor = 0, history_max = 0;
	int				have_floor = 0, have_high = 0;
	size_t				logsz, small;
	unsigned			u;
	int				i;

	sc->cache = rocksdb_cache_create_lru(sc->cfg.blockcache);
	sc->bbto = rocksdb_block_based_options_create();
	rocksdb_block_based_options_set_block_cache(sc->bbto, sc->cache);
	rocksdb_block_based_options_set_cache_index_and_filter_blocks(sc->bbto, 1);
	if (sc->cfg.sst_index == 2)
		rocksdb_block_based_options_set_index_type(
		    sc->bbto, rocksdb_block_based_table_index_type_two_level_index_search);
	if (sc->cfg.read_filter > 0) {
		rocksdb_block_based_options_set_filter_policy(
		    sc->bbto, rocksdb_filterpolicy_create_bloom_full(sc->cfg.read_filter));
		if (sc->cfg.sst_index == 2)
			rocksdb_block_based_options_set_partition_filters(sc->bbto, 1);
	}
	if (sc->cfg.read_pin_l0)
		rocksdb_block_based_options_set_pin_l0_filter_and_index_blocks_in_cache(
		    sc->bbto, 1);

	sc->dbopt = rocksdb_options_create();
	rocksdb_options_set_create_if_missing(sc->dbopt, 1);
	rocksdb_options_set_create_missing_column_families(sc->dbopt, 1);
	rocksdb_options_increase_parallelism(sc->dbopt, 4);
	rocksdb_options_set_max_background_jobs(sc->dbopt, 4);
	/* Setting only one of the two would drop the other to 1
	 * (GetBGJobLimits()); three compactions is what four jobs give. */
	rocksdb_options_set_max_background_flushes(sc->dbopt, (int)sc->cfg.flush_threads);
	rocksdb_options_set_max_background_compactions(sc->dbopt, 3);
	rocksdb_options_set_enable_pipelined_write(sc->dbopt, 1);
	rocksdb_options_set_max_total_wal_size(sc->dbopt, 4 * sc->cfg.memtable);
	rocksdb_options_set_max_open_files(sc->dbopt, sc->cfg.max_open_files);
	rocksdb_options_set_block_based_table_factory(sc->dbopt, sc->bbto);
	/* Most reads of a live object find its key in the last level, so a
	 * filter there would only cost RAM. The filters that matter are those
	 * of the newer files, which hold a small share of the keys. */
	if (sc->cfg.read_filter > 0)
		rocksdb_options_set_optimize_filters_for_hits(sc->dbopt, 1);
	/* DB-wide: rocksdb_open_column_families() takes it from dbopt. Set
	 * before meta and body are copied so their options agree. */
	rocksdb_options_set_use_direct_reads(sc->dbopt, (unsigned char)sc->cfg.direct_reads);
	rocksdb_options_set_use_direct_io_for_flush_and_compaction(
	    sc->dbopt, (unsigned char)sc->cfg.direct_writes);
	/* The LOG keeps four files, enough for an hour or more of flush
	 * and compaction records under load. */
	if (sc->cfg.cap_disk > 0) {
		logsz = hogan_logsz(sc->cfg.cap_disk);
		rocksdb_options_set_max_log_file_size(sc->dbopt, logsz);
		rocksdb_options_set_keep_log_file_num(sc->dbopt, 4);
		rocksdb_options_set_max_manifest_file_size(sc->dbopt, logsz);
	}

	/* Metadata gets separate buffers so fixed-record reads and TTL rewrites
	 * do not need to traverse the body's BlobDB records. Shrink the default
	 * CF from RocksDB's 64 MiB default to memtable / 8: because ordinary
	 * writes skip the WAL, no WAL-size limit forces flushes, so frequent
	 * tag_gen_high updates would otherwise fill 64 MiB in RAM over hours. */
	sc->defaultopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->defaultopt, sc->cfg.memtable / 8);
	rocksdb_options_set_max_write_buffer_number(sc->defaultopt, 2);

	small = hogan_small_memtable(sc);

	sc->metaopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->metaopt, small);
	rocksdb_options_set_max_write_buffer_number(sc->metaopt, 2);

	sc->fixedopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->fixedopt, small);
	rocksdb_options_set_max_write_buffer_number(sc->fixedopt, 2);
	/* Unlike object lookups, tag_gen point lookups frequently miss for
	 * never-purged tags (on filter false positives or with tag_filter=0),
	 * so keep Bloom filters on its bottommost level as well. */
	sc->taggenopt = rocksdb_options_create_copy(sc->fixedopt);
	rocksdb_options_set_optimize_filters_for_hits(sc->taggenopt, 0);
	if (sc->cfg.sst_index == 1) {
		rocksdb_block_based_table_options_t *fixed_bbto;

		/* Only fixed gets this factory; both factories draw from the same
		 * block cache. */
		fixed_bbto = rocksdb_block_based_options_create();
		rocksdb_block_based_options_set_block_cache(fixed_bbto, sc->cache);
		rocksdb_block_based_options_set_cache_index_and_filter_blocks(fixed_bbto, 1);
		rocksdb_block_based_options_set_index_type(
		    fixed_bbto, rocksdb_block_based_table_index_type_two_level_index_search);
		if (sc->cfg.read_filter > 0) {
			rocksdb_block_based_options_set_filter_policy(fixed_bbto,
			    rocksdb_filterpolicy_create_bloom_full(sc->cfg.read_filter));
			rocksdb_block_based_options_set_partition_filters(fixed_bbto, 1);
		}
		if (sc->cfg.read_pin_l0)
			rocksdb_block_based_options_set_pin_l0_filter_and_index_blocks_in_cache(
			    fixed_bbto, 1);
		sc->fixedcfopt = rocksdb_options_create_copy(sc->fixedopt);
		rocksdb_options_set_block_based_table_factory(sc->fixedcfopt, fixed_bbto);
		rocksdb_block_based_options_destroy(fixed_bbto);
	}

	sc->bodyopt = rocksdb_options_create_copy(sc->dbopt);
	rocksdb_options_set_write_buffer_size(sc->bodyopt, sc->cfg.memtable);
	rocksdb_options_set_max_write_buffer_number(sc->bodyopt, (int)sc->cfg.body_memtables);
	rocksdb_options_set_enable_blob_files(sc->bodyopt, 1);
	rocksdb_options_set_min_blob_size(sc->bodyopt, sc->cfg.min_blob);
	rocksdb_options_set_blob_file_size(sc->bodyopt, 256 << 20);
	rocksdb_options_set_blob_compression_type(sc->bodyopt, rocksdb_no_compression);
	rocksdb_options_set_enable_blob_gc(sc->bodyopt, (unsigned char)sc->cfg.blob_gc);
	rocksdb_options_set_blob_gc_age_cutoff(sc->bodyopt, sc->cfg.gc_cutoff);
	rocksdb_options_set_blob_gc_force_threshold(sc->bodyopt, 0.5);

	cf_opts[0] = sc->defaultopt;
	cf_opts[1] = sc->metaopt;
	cf_opts[2] = sc->fixedcfopt != NULL ? sc->fixedcfopt : sc->fixedopt;
	cf_opts[3] = sc->bodyopt;
	cf_opts[4] = sc->taggenopt;

	/* RocksDB refuses to open a database without naming every column
	 * family it has, so a database holding a family this build does not
	 * name, written by an older or a newer build, is refused here. */
	sc->db =
	    rocksdb_open_column_families(sc->dbopt, sc->cfg.path, 5, cf_names, cf_opts, cfh, &err);
	if (err != NULL) {
		hogan_open_error(sc, err);
		WRONG("hogan: cannot open RocksDB");
	}
	/* RocksDB fsyncs the log directory before every flush until one sync
	 * of the current log has marked it synced (DBImpl::SyncWalImpl(),
	 * DBImpl::MarkLogsSynced()); without the WAL nothing else ever does,
	 * and the log never rolls. */
	rocksdb_flush_wal(sc->db, 1, &err);
	if (err != NULL)
		WRONG("hogan: cannot sync the empty log");
	/* A store that names none of these runs on the defaults, which the
	 * command line does not show. */
	fprintf(stderr,
	    "hogan: running with flush_threads=%u small_memtable_div=%u "
	    "body_memtables=%u read_filter=%u read_pin_l0=%u piece=%u "
	    "stream_retain=%u readahead=%u\n",
	    sc->cfg.flush_threads, sc->cfg.small_memtable_div, sc->cfg.body_memtables,
	    sc->cfg.read_filter, sc->cfg.read_pin_l0, sc->cfg.piece, sc->cfg.stream_retain,
	    sc->cfg.readahead);
	sc->cf_default = cfh[0];
	sc->cf_meta = cfh[1];
	sc->cf_fixed = cfh[2];
	sc->cf_body = cfh[3];
	sc->cf_tag_gen = cfh[4];
	sc->obj_cfs[0] = sc->cf_meta;
	sc->obj_cfs[1] = sc->cf_fixed;
	sc->obj_cfs[2] = sc->cf_body;
	/* Before this run's first write. */
	if (sc->load.closed_state == HOGAN_CLOSED_OK &&
	    rocksdb_get_latest_sequence_number(sc->db) != sc->load.closed_seq)
		sc->load.closed_state = HOGAN_CLOSED_CHANGED;

	sc->wopt = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(sc->wopt, 0);
	rocksdb_writeoptions_disable_WAL(sc->wopt, 1);
	sc->wopt_sync = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(sc->wopt_sync, 1);
	sc->ropt = rocksdb_readoptions_create();
	rocksdb_readoptions_set_verify_checksums(sc->ropt, 1);
	/* Validate durable tag history and populate the tag filter before the
	 * loader runs, which checks every restored record's tags against it. */
	if (sc->cfg.tags_header != NULL) {
		sc->tags.commit_ring = calloc(HOGAN_TAG_COMMIT_RING, sizeof *sc->tags.commit_ring);
		AN(sc->tags.commit_ring);
		if (sc->cfg.tag_filter_bytes > 0) {
			if (hogan_tag_filter_init(
				&sc->tags.filter, sc->cfg.tag_filter_bytes, NULL, 0) != 0)
				WRONG("hogan: cannot initialize tag generation filter");
			sc->tags.filter_enabled = 1;
			sc->stats->g_tag_filter_bytes = hogan_tag_filter_bytes(&sc->tags.filter);
		}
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
		if (history_floor > 0)
			WRONG("hogan: store has a nonzero tag generation floor; "
			      "start from an empty database directory");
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
		if (generation == 0 || generation == UINT64_MAX)
			WRONG("hogan: invalid retained tag generation");
		if (generation > history_max)
			history_max = generation;
		if (sc->tags.filter_enabled)
			hogan_tag_filter_observe_purge(&sc->tags.filter, &digest, generation);
		sc->tags.disk_entries++;
	}
	rocksdb_iter_get_error(it, &err);
	rocksdb_iter_destroy(it);
	if (err != NULL)
		WRONG("hogan: cannot load tag generation history");

	/* Ids carry on from the id mark, or from the newest record if that
	 * is higher (an empty or newly migrated store may have no mark yet). */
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
		sc->tags.gen_high = hogan_key_id(v);
		have_high = 1;
		if (sc->tags.gen_high == 0 || sc->tags.gen_high == UINT64_MAX)
			WRONG("hogan: exhausted tag generation sequence");
		if (sc->tags.gen_high >= sc->next_id)
			sc->next_id = sc->tags.gen_high + 1;
		rocksdb_free((void *)(uintptr_t)v);
	}
	if (have_floor != have_high || sc->tags.gen_high != history_max)
		WRONG("hogan: tag history exceeds its durable high-water mark");
	if (sc->cfg.tags_header != NULL) {
		sc->stats->g_tag_history_entries = sc->tags.disk_entries;
		sc->stats->g_tag_history_high = sc->tags.gen_high;
	}
	for (u = 0; u < HOGAN_OBJ_CFS; u++) {
		it = rocksdb_create_iterator_cf(sc->db, sc->ropt, sc->obj_cfs[u]);
		rocksdb_iter_seek_to_last(it);
		if (rocksdb_iter_valid(it)) {
			k = rocksdb_iter_key(it, &kl);
			/* The last key of body can be that of a piece. */
			if ((kl == 8 || kl == HOGAN_PIECE_KEY) && hogan_key_id(k) >= sc->next_id) {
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
	if (sc->load.wiped && sc->load.wipe_next_id > sc->next_id)
		sc->next_id = sc->load.wipe_next_id;
	/* Nothing in the store says how a body was split but this. Refused
	 * ahead of the marker, so that a start with the right size still finds
	 * a cleanly stopped store. */
	v = rocksdb_get_cf(sc->db, sc->ropt, sc->cf_default, hogan_piece_size_key,
	    sizeof hogan_piece_size_key - 1, &vl, &err);
	if (err != NULL)
		WRONG("hogan: cannot read the piece size");
	if (v != NULL) {
		if (vl != 8)
			WRONG("hogan: invalid piece size");
		if (hogan_key_id(v) != sc->cfg.piece) {
			fprintf(stderr,
			    "hogan: %s was written with piece=%ju, not piece=%u: start with "
			    "a matching build or an empty database directory\n",
			    sc->cfg.path, (uintmax_t)hogan_key_id(v), sc->cfg.piece);
			WRONG("hogan: the store was written with another piece size");
		}
		rocksdb_free((void *)(uintptr_t)v);
	}
	/* Before hogan's first write of the run. RocksDB has written already,
	 * in opening, but only to replay what was on disk. */
	sc->load.id_promised = hogan_id_bound(sc->next_id, HOGAN_ID_PROMISE);
	i = hogan_marker_write(sc, sc->load.id_promised);
	if (i != 0) {
		fprintf(
		    stderr, "hogan: writing %s/%s: %s\n", sc->cfg.path, HOGAN_MARKER, strerror(i));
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
	sc->load.load_hi = sc->next_id;
	/* The first save writes the mark a block ahead. */
	sc->id_mark = sc->next_id;
	sc->id_mark_written = sc->next_id;
	/* A header configured after objects were cached cannot retroactively
	 * record tags for those cold objects without reading their bodies.
	 * Reset their recoverability before publishing anything under the new
	 * contract. */
	{
		const char	 *header = sc->cfg.tags_header != NULL ? sc->cfg.tags_header : "";
		static const char marker[] = "tags_header";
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
			hogan_key(sc->load.load_hi, high);
			for (u = 0; u < HOGAN_OBJ_CFS; u++)
				rocksdb_writebatch_delete_range_cf(
				    change, sc->obj_cfs[u], zero, sizeof zero, high, sizeof high);
		}
		rocksdb_writebatch_put_cf(
		    change, sc->cf_default, marker, sizeof marker - 1, header, strlen(header));
		hogan_key(sc->cfg.piece, mkey);
		rocksdb_writebatch_put_cf(change, sc->cf_default, hogan_piece_size_key,
		    sizeof hogan_piece_size_key - 1, mkey, sizeof mkey);
		rocksdb_write(sc->db, sc->wopt, change, &err);
		rocksdb_writebatch_destroy(change);
		if (err != NULL)
			WRONG("hogan: cannot establish tag header configuration");
		if (changed && sc->load.load_hi > 1 && !sc->load.wiped)
			fprintf(stderr,
			    "hogan: tag header changed; discarded "
			    "cached records before id %ju\n",
			    (uintmax_t)sc->load.load_hi);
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

/* Compactions of meta, fixed and tag_gen: a compaction cannot write more
 * than the files it reads, so their live SST bytes bound it. A figure per
 * object would not: the packed tag record in fixed grows with the number
 * of tags. These families keep no values in blob files. */
static uint64_t hogan_reserve(const struct hogan_sc *sc)
{

	return hogan_reserve_job(sc->cfg.live_target, sc->cfg.gc_cutoff) + hogan_reserve_fixed(sc) +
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

	need = hogan_reserve_job(sc->cfg.live_target, sc->cfg.gc_cutoff);
	if (statvfs(sc->cfg.path, &fs) != 0) {
		avail = 0;
		shrt = 1;
	} else {
		avail = (uint64_t)fs.f_bavail * fs.f_frsize;
		shrt = avail < need;
	}
	/* At most once a minute, so that free space hovering at the line
	 * does not log every second. */
	now = VTIM_mono();
	if (shrt && !sc->disk.fs_said &&
	    (sc->disk.fs_logged == 0 || now - sc->disk.fs_logged >= 60.0)) {
		fprintf(stderr,
		    "hogan: %ju bytes free on the filesystem of "
		    "%s, less than one body compaction needs (%ju): saves "
		    "stop and no compaction is asked for until there is "
		    "more\n",
		    (uintmax_t)avail, sc->cfg.path, (uintmax_t)need);
		sc->disk.fs_logged = now;
		sc->disk.fs_said = 1;
	} else if (!shrt && sc->disk.fs_said) {
		fprintf(stderr,
		    "hogan: %ju bytes free on the filesystem of "
		    "%s again\n",
		    (uintmax_t)avail, sc->cfg.path);
		sc->disk.fs_said = 0;
	}
	__atomic_store_n(&sc->disk.fs_short, shrt, __ATOMIC_RELAXED);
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

	w = __atomic_load_n(&sc->disk.written, __ATOMIC_ACQUIRE);
	sc->disk.scan_t = VTIM_mono();
	e = hogan_disk_scan(sc, &phys);
	if (e != 0) {
		if (!sc->disk.scan_failed)
			fprintf(stderr,
			    "hogan: cannot read %s to measure it, "
			    "saves stop until it can be read: %s\n",
			    sc->cfg.path, strerror(e));
		sc->disk.scan_failed = 1;
		phys = sc->cfg.cap_disk;
	} else if (sc->disk.scan_failed) {
		fprintf(stderr, "hogan: %s can be read again\n", sc->cfg.path);
		sc->disk.scan_failed = 0;
	}
	hogan_fs_check(sc);
	reserve = hogan_reserve(sc);
	__atomic_store_n(&sc->disk.reserve, reserve, __ATOMIC_RELAXED);
	__atomic_store_n(&sc->disk.scanned, phys, __ATOMIC_RELEASE);
	__atomic_sub_fetch(&sc->disk.written, w, __ATOMIC_ACQ_REL);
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

	PTOK(pthread_mutex_lock(&sc->disk.g_mtx));
	while (!sc->disk.g_stop) {
		if (!sc->disk.c_want) {
			PTOK(pthread_cond_wait(&sc->disk.c_cond, &sc->disk.g_mtx));
			continue;
		}
		want = sc->disk.c_want;
		sc->disk.c_want = 0;
		sc->disk.c_busy = 1;
		PTOK(pthread_mutex_unlock(&sc->disk.g_mtx));
		HSTAT_ADD(sc, c_disk_compact, 1);
		if (want != HC_IDLE)
			HSTAT_ADD(sc, c_disk_compact_stopped, 1);
		/* Flush every column family so pending deletes and tombstones in
		 * meta, fixed, tag_gen, and default reach SSTs and can be compacted
		 * alongside body, rather than lingering in partially filled memtables. */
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
		PTOK(pthread_mutex_lock(&sc->disk.g_mtx));
		sc->disk.c_busy = 0;
		sc->disk.c_done = VTIM_mono();
		sc->disk.c_forced_judge = want != HC_IDLE;
	}
	PTOK(pthread_mutex_unlock(&sc->disk.g_mtx));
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

	if (sc->cfg.cap_disk == 0)
		return;
	if (!stopped) {
		sc->disk.c_gap = HOGAN_COMPACT_GAP;
		sc->disk.c_forced_judge = 0;
	}
	/* The last resort (hogan_allocobj()) nukes only while a compaction
	 * can follow to collect what it leaves: not once saves run again,
	 * however busy the compactor, and not while the directory cannot be
	 * read or the filesystem is too short for a compaction. Otherwise
	 * every refusal would nuke, and the cache would drain for nothing. */
	if (!stopped || sc->disk.scan_failed || sc->disk.fs_short)
		__atomic_store_n(&sc->disk.stuck, 0, __ATOMIC_RELAXED);
	sc->stats->g_disk_compact_gap = (uint64_t)sc->disk.c_gap;
	if (sc->disk.scan_failed || sc->disk.c_want || sc->disk.c_busy)
		return;
	phys = __atomic_load_n(&sc->disk.scanned, __ATOMIC_ACQUIRE);
	/* A forced request that freed less than a memtable will most
	 * likely free as little again: the garbage left is in blob files
	 * younger than the cutoff, and each request rewrote the same live
	 * bodies. Back off, up to HOGAN_COMPACT_GAP_MAX, until a request
	 * frees space or saves resume. */
	if (stopped && sc->disk.c_forced_judge && sc->disk.scan_t > sc->disk.c_done) {
		if (phys + sc->cfg.memtable > sc->disk.c_forced_from) {
			sc->disk.c_gap *= 2;
			if (sc->disk.c_gap > HOGAN_COMPACT_GAP_MAX)
				sc->disk.c_gap = HOGAN_COMPACT_GAP_MAX;
		} else
			sc->disk.c_gap = HOGAN_COMPACT_GAP;
		sc->disk.c_forced_judge = 0;
	}
	/* Stuck: kept until saves resume, since the nukes are what will
	 * end the stop. Once they have left about a memtable of garbage,
	 * the next request need not wait out the back-off. */
	if (stopped && !sc->disk.fs_short && sc->disk.c_gap >= HOGAN_COMPACT_STUCK)
		__atomic_store_n(&sc->disk.stuck, 1, __ATOMIC_RELAXED);
	if (__atomic_load_n(&sc->disk.stuck, __ATOMIC_RELAXED) &&
	    __atomic_load_n(&sc->disk.stuck_bytes, __ATOMIC_RELAXED) - sc->disk.c_stuck_seen >=
		sc->cfg.memtable)
		sc->disk.c_gap = HOGAN_COMPACT_GAP;
	sc->stats->g_disk_compact_gap = (uint64_t)sc->disk.c_gap;
	now = VTIM_mono();
	if (now - sc->disk.c_done < sc->disk.c_gap)
		return;
	del = __atomic_load_n(&sc->disk.del_seq, __ATOMIC_RELAXED);
	if (!stopped) {
		if (del == sc->disk.c_del_seen || now - sc->disk.c_done < sc->cfg.compact_idle)
			return;
		/* Signed: the writer can store a save time later than the
		 * now read here. */
		idle_ms = (int64_t)(now * 1e3) -
		    (int64_t)__atomic_load_n(&sc->disk.last_save_ms, __ATOMIC_RELAXED);
		if (idle_ms < (int64_t)sc->cfg.compact_idle * 1000)
			return;
		live = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		if (phys <= live + __atomic_load_n(&sc->disk.reserve, __ATOMIC_RELAXED))
			return;
	}
	sc->disk.c_del_seen = del;
	sc->disk.c_stuck_seen = __atomic_load_n(&sc->disk.stuck_bytes, __ATOMIC_RELAXED);
	/* When the filesystem lacks room for a body compaction, request flushes
	 * only so we do not fill the disk with temporary compaction output. */
	sc->disk.c_want = !stopped ? HC_IDLE : sc->disk.fs_short ? HC_FLUSH : HC_FORCE;
	sc->disk.c_forced_from = phys;
	PTOK(pthread_cond_signal(&sc->disk.c_cond));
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
	PTOK(pthread_mutex_lock(&sc->disk.g_mtx));
	while (!sc->disk.g_stop) {
		PTOK(pthread_mutex_unlock(&sc->disk.g_mtx));
		if (sc->cfg.cap_disk > 0) {
			stopped = hogan_disk_update(sc);
			if (__atomic_exchange_n(&sc->disk.refused, 0, __ATOMIC_RELAXED))
				stopped = 1;
		}
		v = __atomic_load_n(&sc->stats->g_objects, __ATOMIC_RELAXED);
		sc->stats->g_cap_over_objects = sc->cfg.cap_objects > 0 && v > sc->cfg.cap_objects
		    ? v - sc->cfg.cap_objects
		    : 0;
		v = __atomic_load_n(&sc->stats->g_live_bytes, __ATOMIC_RELAXED);
		sc->stats->g_cap_over_bytes =
		    sc->cfg.cap_disk > 0 && v > sc->cfg.live_target ? v - sc->cfg.live_target : 0;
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
			    sc->cfg.path);
			VSL(SLT_Error, NO_VXID, HOGAN_BG_ERR_FMT, (uintmax_t)v, (uintmax_t)bg_new,
			    sc->cfg.path);
			sc->stats->c_rocksdb_bg_errors = v;
		}
		pending = v = 0;
		for (unsigned i = 0; i < 5; i++) {
			pending += hogan_prop(sc, cfs[i], "rocksdb.size-all-mem-tables");
			v += hogan_prop(sc, cfs[i], "rocksdb.estimate-table-readers-mem");
		}
		sc->stats->g_rocksdb_memtable_bytes = pending;
		sc->stats->g_rocksdb_table_reader_bytes = v;
		if (sc->cfg.tags_header != NULL) {
			uint64_t disk_keys =
			    hogan_prop(sc, sc->cf_tag_gen, "rocksdb.estimate-num-keys");

			PTOK(pthread_mutex_lock(&sc->tags.view_mtx));
			sc->stats->g_tag_history_entries =
			    disk_keys > sc->tags.disk_entries ? disk_keys : sc->tags.disk_entries;
			sc->stats->g_tag_history_high = sc->tags.gen_high;
			sc->stats->g_tag_filter_bytes =
			    sc->tags.filter_enabled ? hogan_tag_filter_bytes(&sc->tags.filter) : 0;
			PTOK(pthread_mutex_unlock(&sc->tags.view_mtx));
		}

		AZ(clock_gettime(CLOCK_MONOTONIC, &dl));
		dl.tv_sec++;
		PTOK(pthread_mutex_lock(&sc->disk.g_mtx));
		hogan_compact_maybe(sc, stopped);
		while (!sc->disk.g_stop) {
			r = pthread_cond_timedwait(&sc->disk.g_cond, &sc->disk.g_mtx, &dl);
			if (r == ETIMEDOUT)
				break;
			PTOK(r);
		}
	}
	PTOK(pthread_mutex_unlock(&sc->disk.g_mtx));
	return NULL;
}

/*--------------------------------------------------------------------
 * Stevedore callbacks
 */

#include "hogan_options.inc"

static void v_matchproto_(storage_init_f)
    hogan_init(struct stevedore *parent, int ac, char *const *av)
{
	struct hogan_sc *sc;
	const char	*e;
	uintmax_t	 u;
	uint64_t	 min, lt, room = 0, have = 0;
	int		 fe;
	int		 memtable_set = 0, gc_cutoff_set = 0;

	ALLOC_OBJ(sc, HOGAN_SC_MAGIC);
	AN(sc);
	sc->cfg.blockcache = 16 << 20;
	sc->cfg.linger = 1000;
	sc->cfg.blob_gc = 1;
	sc->cfg.direct_reads = 1;
	sc->cfg.direct_writes = 1;
	sc->cfg.sst_index = 2;
	sc->cfg.flush_threads = 2;
	sc->cfg.small_memtable_div = 4;
	sc->cfg.body_memtables = 3;
	sc->cfg.read_filter = 10;
	sc->cfg.piece = HOGAN_PIECE_SIZE;
	sc->cfg.stream_retain = 2;
	sc->cfg.readahead = 2;
	sc->cfg.compact_idle = HOGAN_COMPACT_IDLE;
	sc->disk.c_gap = HOGAN_COMPACT_GAP;
	sc->cfg.tag_max_count = 512;
	sc->cfg.tag_max_bytes = 16 << 10;
	sc->cfg.tag_pending_limit = 16 << 20;
	sc->cfg.tag_filter_bytes = HOGAN_TAG_FILTER_DEFAULT_BYTES;
	sc->cfg.tag_fetch_limit = 4096;
	parent->priv = sc;

	AZ(av[ac]);
	if (ac < 2)
		ARGV_ERR("(-s%s) needs a directory and a RAM size\n", parent->name);
	if (*av[0] != '/')
		ARGV_ERR("(-s%s) directory must be an absolute path\n", parent->name);
	sc->cfg.path = strdup(av[0]);
	AN(sc->cfg.path);
	if (mkdir(sc->cfg.path, 0755) != 0 && errno != EEXIST)
		ARGV_ERR("(-s%s) mkdir %s: %s\n", parent->name, sc->cfg.path, strerror(errno));

	e = VNUM_2bytes(av[1], &u, 0);
	if (e != NULL)
		ARGV_ERR("(-s%s) size \"%s\": %s\n", parent->name, av[1], e);
	if (u < 1024 * 1024)
		ARGV_ERR("(-s%s) size \"%s\": too small\n", parent->name, av[1]);
	sc->cfg.mem_max = u;

	sc->cfg.reaper = 1;
	hogan_parse_args(sc, parent->name, ac, av, &memtable_set, &gc_cutoff_set);
	if (sc->cfg.reaper_set && sc->cfg.tags_header == NULL)
		ARGV_ERR("(-s%s) reaper= needs tags=\n", parent->name);
	if (sc->cfg.q_cap == 0) {
		sc->cfg.q_cap = sc->cfg.mem_max / 8;
		if (sc->cfg.q_cap > 64 << 20)
			sc->cfg.q_cap = 64 << 20;
	}
	/* Large memtables cut compaction work several times over, but the
	 * write buffers hold recent bodies in RAM outside the -s budget, so
	 * they scale with it: a fixed 256M next to a 256M budget would serve
	 * much of the "disk" traffic from the memtable instead. */
	if (!memtable_set) {
		sc->cfg.memtable = sc->cfg.mem_max / 8;
		if (sc->cfg.memtable < 16 << 20)
			sc->cfg.memtable = 16 << 20;
		if (sc->cfg.memtable > 256 << 20)
			sc->cfg.memtable = 256 << 20;
	}
	if (gc_cutoff_set && !sc->cfg.blob_gc)
		ARGV_ERR("(-s%s) gc_cutoff= needs blob_gc=1\n", parent->name);
	if (sc->cfg.tag_filter_set && sc->cfg.tags_header == NULL)
		ARGV_ERR("(-s%s) tag_filter= needs tags=\n", parent->name);
	if (sc->cfg.cap_disk > 0) {
		/* Without blob garbage collection a blob file comes back
		 * only once every body in it is deleted, so saves can stop
		 * for good, and the last resort could nuke the whole cache
		 * trying to empty one. */
		if (!sc->cfg.blob_gc)
			ARGV_ERR("(-s%s) disk= needs blob_gc=1: without blob "
				 "garbage collection a blob file is reclaimed only "
				 "once every body in it is deleted\n",
			    parent->name);
		/* The cutoff's default divides by it, and RocksDB would turn
		 * 0 into its own default behind the reserve's back. */
		if (sc->cfg.memtable == 0)
			ARGV_ERR("(-s%s) disk= needs a memtable= above 0\n", parent->name);
		/* A body stored inline in the SST rather than in a blob
		 * file is rewritten by every compaction of its level, so a
		 * body compaction could rewrite up to all live bytes, which
		 * the reserve does not cover. */
		if (sc->cfg.min_blob > 0)
			ARGV_ERR("(-s%s) disk= needs min_blob=0: bodies "
				 "kept in the SST files make a body compaction "
				 "rewrite up to all live bytes, more than the "
				 "reserve for one allows\n",
			    parent->name);
		sc->cfg.live_target = (uint64_t)((double)sc->cfg.cap_disk * HOGAN_FILL);
		/* No larger than queue=, so that the two queue= of the
		 * reserve cover every save in flight: one being written and
		 * one queued. A larger body would go in alone, and a second
		 * could follow it while it is written. */
		sc->cfg.too_big = sc->cfg.live_target / HOGAN_TOO_BIG_DIV;
		if (sc->cfg.too_big > sc->cfg.q_cap)
			sc->cfg.too_big = sc->cfg.q_cap;
	}
	if (!gc_cutoff_set)
		sc->cfg.gc_cutoff = sc->cfg.cap_disk > 0
		    ? hogan_cutoff_default(sc->cfg.memtable, sc->cfg.live_target)
		    : 0.25;
	if (sc->cfg.cap_disk > 0 && !hogan_disk_fits(sc, sc->cfg.cap_disk, gc_cutoff_set)) {
		min = hogan_disk_min(sc, gc_cutoff_set);
		if (min == 0)
			ARGV_ERR("(-s%s) gc_cutoff=%g is too high for any "
				 "disk=: one body compaction would take more room "
				 "than half of disk= leaves\n",
			    parent->name, sc->cfg.gc_cutoff);
		lt = (uint64_t)((double)sc->cfg.cap_disk * HOGAN_FILL);
		ARGV_ERR("(-s%s) disk=%ju is too small for these settings. "
			 "It must hold a full cache, %ju bytes (the live target, "
			 "half of disk=, x %g for the SST files and WAL beside the "
			 "blob files); one body compaction, %ju (%g x gc_cutoff=%g "
			 "x the live target, at least a tenth of it); the "
			 "memtables, two queue= and the WAL, %ju (at memtable=%ju "
			 "and queue=%ju); and an empty database, %ju; and still "
			 "leave room for garbage, or saves would stop for good. "
			 "The smallest disk= these settings allow is %juM\n",
		    parent->name, (uintmax_t)sc->cfg.cap_disk,
		    (uintmax_t)((double)lt * HOGAN_FULL_RATIO), HOGAN_FULL_RATIO,
		    (uintmax_t)hogan_reserve_job(lt, sc->cfg.gc_cutoff), HOGAN_JOB_FACTOR,
		    sc->cfg.gc_cutoff, (uintmax_t)hogan_reserve_fixed(sc),
		    (uintmax_t)sc->cfg.memtable, (uintmax_t)sc->cfg.q_cap,
		    (uintmax_t)hogan_disk_floor(sc->cfg.memtable),
		    (uintmax_t)((min + (1 << 20) - 1) >> 20));
	}
	/* Free space short of one compaction stops saves for good when
	 * nothing else on the filesystem will free any, so disk= must fit
	 * on it. On ext4 f_bavail leaves out the blocks kept for root. */
	if (sc->cfg.cap_disk > 0) {
		fe = hogan_fs_room(sc, &room, &have);
		if (fe != 0)
			ARGV_ERR("(-s%s) cannot measure the filesystem of %s: "
				 "%s\n",
			    parent->name, sc->cfg.path, strerror(fe));
		if (sc->cfg.cap_disk > room)
			ARGV_ERR("(-s%s) disk=%ju is more than the filesystem "
				 "of %s has room for: the database takes %ju bytes "
				 "and %ju more are free, so the largest disk= that "
				 "fits is %juM\n",
			    parent->name, (uintmax_t)sc->cfg.cap_disk, sc->cfg.path,
			    (uintmax_t)have, (uintmax_t)(room - have), (uintmax_t)(room >> 20));
	}
}

#include "hogan_reaper.inc"
#include "hogan_purge.inc"
#include "hogan_stale.inc"

static void v_matchproto_(storage_open_f) hogan_open(struct stevedore *st)
{
	struct hogan_sc	  *sc;
	pthread_condattr_t ca;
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
	for (i = 0; i < HOGAN_REG_BUCKETS; i++)
		PTOK(pthread_mutex_init(&sc->reg[i].mtx, NULL));
	for (i = 0; i < HOGAN_STRIPES; i++) {
		PTOK(pthread_mutex_init(&sc->stripes[i], NULL));
		PTOK(pthread_mutex_init(&sc->prepare[i], NULL));
		PTOK(pthread_mutex_init(&sc->meta_stripes[i].mtx, NULL));
	}
	VTAILQ_INIT(&sc->res_list);
	VTAILQ_INIT(&sc->unsaved_list);
	PTOK(pthread_mutex_init(&sc->tags.order_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->tags.view_mtx, NULL));
	VTAILQ_INIT(&sc->tags.fetches);
	/* The fixed directory costs 32 KiB on 64-bit builds; node/set bytes
	 * remain separately bounded and return to zero after the writer drains. */
	if (sc->cfg.tags_header != NULL) {
		sc->tags.pending = calloc(HOGAN_PENDING_BUCKETS, sizeof *sc->tags.pending);
		AN(sc->tags.pending);
	}
	PTOK(pthread_mutex_init(&sc->q.mtx, NULL));
	PTOK(pthread_mutex_init(&sc->ring_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->q.bans_mtx, NULL));
	PTOK(pthread_mutex_init(&sc->reaper.mtx, NULL));
	/* The linger, gauge and reaper deadlines are monotonic: a wall-clock
	 * step must not stall the writer, the gauges or the reaper. */
	PTOK(pthread_condattr_init(&ca));
	PTOK(pthread_condattr_setclock(&ca, CLOCK_MONOTONIC));
	PTOK(pthread_cond_init(&sc->q.work, &ca));
	PTOK(pthread_cond_init(&sc->disk.g_cond, &ca));
	PTOK(pthread_cond_init(&sc->reaper.cond, &ca));
	PTOK(pthread_condattr_destroy(&ca));
	PTOK(pthread_mutex_init(&sc->disk.g_mtx, NULL));
	PTOK(pthread_cond_init(&sc->q.done, NULL));
	PTOK(pthread_cond_init(&sc->disk.c_cond, NULL));
	/* After a restart, the loader's drops wait for a compaction as
	 * long as deletes in a quiet cache would. */
	sc->disk.last_save_ms = (uint64_t)(VTIM_mono() * 1e3);
	VTAILQ_INIT(&sc->q.list);
	sc->stats = VSC_hogan_New(NULL, NULL, "%s", st->ident);
	sc->stats->g_space = sc->cfg.mem_max;
	/* Budget one eighth of the RAM target for speculative payloads.
	 * A worker may hold both a pinned value and its copy. Demand reads
	 * need no reservation, even when a small store has no spare slots. */
	if (sc->cfg.piece != 0) {
		uint64_t slots = (uint64_t)sc->cfg.mem_max / (16 * sc->cfg.piece);
		sc->stats->g_stream_ahead_limit =
		    slots < HOGAN_AHEAD_STORE_MAX ? slots : HOGAN_AHEAD_STORE_MAX;
	}
	sc->stats->g_gc_cutoff = sc->cfg.blob_gc ? (uint64_t)(sc->cfg.gc_cutoff * 1000.0 + 0.5) : 0;
	/* Indices are process-local. Saturation keeps new values inline. */
	sc->vary = hogan_vary_new(4096, 1024 * 1024);

	hogan_store_open(sc);
	hogan_open_files(sc);
	hogan_db_open(sc);
	hogan_load_bans(sc);
	if (sc->cfg.cap_disk > 0) {
		/* Before any fetch can save: the files may already be over
		 * disk=, and then saves start stopped. */
		(void)hogan_disk_update(sc);
		fprintf(stderr,
		    "hogan: disk=%ju: live bytes kept to %ju, "
		    "objects over %ju bytes not saved, reserve %ju now, "
		    "%ju bytes in the directory, blob GC cutoff %.4f\n",
		    (uintmax_t)sc->cfg.cap_disk, (uintmax_t)sc->cfg.live_target,
		    (uintmax_t)sc->cfg.too_big, (uintmax_t)sc->disk.reserve,
		    (uintmax_t)sc->disk.scanned, sc->cfg.gc_cutoff);
		PTOK(pthread_create(&sc->disk.compactor, NULL, hogan_compactor, sc));
	}
	sc->q.running = 1;
	PTOK(pthread_create(&sc->q.writer, NULL, hogan_writer, sc));
	PTOK(pthread_create(&sc->disk.gauges, NULL, hogan_gauges, sc));
	PTOK(pthread_mutex_init(&sc->tags.purge_mtx, NULL));
	PTOK(pthread_cond_init(&sc->tags.purge_cond, NULL));
	VTAILQ_INIT(&sc->tags.purges);
	if (sc->cfg.tags_header != NULL) {
		WRK_BgThread(&sc->tags.purger, "hogan-tag-gen", hogan_tag_gen_writer, sc);
		sc->tags.purge_started = 1;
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
	WRK_BgThread(&sc->load.loader, "hogan-load", hogan_loader, sc);
	PTOK(pthread_join(sc->load.loader, NULL));
	/* Start the reaper only after restoration finishes so the object
	 * registry is populated and no background kills race the loader. */
	if (sc->cfg.tags_header != NULL && sc->cfg.reaper) {
		WRK_BgThread(&sc->reaper.thread, "hogan-reaper", hogan_reaper, sc);
		sc->reaper.started = 1;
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

static void hogan_set_closing(struct hogan_sc *sc)
{

	__atomic_store_n(&sc->closing, 1, __ATOMIC_RELEASE);
}

/* What was written without the log is only in the memtables, so a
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
	int		 i;

	/* Two-phase shutdown: Vinyl calls STV_warn() (warn=1) once listening
	 * sockets close while in-flight requests finish, then STV_close()
	 * (warn=0) after requests and expiry stop. Joining threads in the wrong
	 * phase would either double-join or cut off still-running requests.
	 *
	 * Teardown dependency order:
	 *  warn=1: stop new saves, join reaper (stops background HSH_Kill) and
	 *          wiper (stops background unlinks).
	 *  warn=0: join purger (last writer to reaper.pending, commit_ring,
	 *          and tag filter) -> join gauges -> free commit_ring/filter ->
	 *          abort/join compactor -> drain/join writer (last RocksDB
	 *          background writer) -> flush all CFs -> write hogan.closed ->
	 *          remove hogan.open marker. */
	CAST_OBJ_NOTNULL(sc, st->priv, HOGAN_SC_MAGIC);
	if (warn) {
		/* No new saves. Deletes and metadata updates still queue:
		 * the expiry thread runs until EXP_Shutdown(). */
		hogan_set_closing(sc);
		hogan_reaper_join(sc);
		if (sc->load.wiper_started) {
			__atomic_store_n(&sc->load.wiper_stop, 1, __ATOMIC_RELEASE);
			PTOK(pthread_join(sc->load.wiper, NULL));
			sc->load.wiper_started = 0;
		}
		return;
	}
	if (sc->db == NULL)
		return;
	if (sc->tags.purge_started) {
		PTOK(pthread_mutex_lock(&sc->tags.purge_mtx));
		sc->tags.purge_stop = 1;
		PTOK(pthread_cond_broadcast(&sc->tags.purge_cond));
		PTOK(pthread_mutex_unlock(&sc->tags.purge_mtx));
		PTOK(pthread_join(sc->tags.purger, NULL));
		free(sc->reaper.pending);
		sc->reaper.pending = NULL;
	}
	/* Stopped like the writer, so that no hogan thread is inside
	 * RocksDB while the child exits. */
	PTOK(pthread_mutex_lock(&sc->disk.g_mtx));
	sc->disk.g_stop = 1;
	PTOK(pthread_cond_signal(&sc->disk.g_cond));
	PTOK(pthread_cond_signal(&sc->disk.c_cond));
	PTOK(pthread_mutex_unlock(&sc->disk.g_mtx));
	PTOK(pthread_join(sc->disk.gauges, NULL));
	free(sc->tags.commit_ring);
	sc->tags.commit_ring = NULL;
	if (sc->tags.filter_enabled) {
		hogan_tag_filter_destroy(&sc->tags.filter);
		sc->tags.filter_enabled = 0;
	}
	if (sc->cfg.cap_disk > 0) {
		/* A compaction can run for seconds; this makes it return. */
		rocksdb_disable_manual_compaction(sc->db);
		PTOK(pthread_join(sc->disk.compactor, NULL));
	}
	/* The writer drains the queue before it exits. Anything freed later
	 * is written by its caller (hogan_enqueue() returns 0). */
	PTOK(pthread_mutex_lock(&sc->q.mtx));
	sc->q.stop = 1;
	PTOK(pthread_cond_signal(&sc->q.work));
	PTOK(pthread_cond_broadcast(&sc->q.done));
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
	PTOK(pthread_join(sc->q.writer, NULL));
	hogan_stop_flush(sc);
	/* BAN_Shutdown()'s export has been written by now, if it was going
	 * to be. */
	PTOK(pthread_mutex_lock(&sc->q.mtx));
	i = sc->q.ban_unsaved != 0;
	PTOK(pthread_mutex_unlock(&sc->q.mtx));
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
		hogan_db_delete(sc, sc->test_late_ids[u], sc->test_late_lens[u]);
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
