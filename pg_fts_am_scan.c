/*-------------------------------------------------------------------------
 *
 * pg_fts_am_scan.c
 *		Bitmap scan for the bm25 access method.
 *
 * Included directly into pg_fts_am.c -- NOT a separate translation unit.  This
 * is deliberate (see the comment at the #include site in pg_fts_am.c for the
 * measured reasons: 15 statics would go extern, shared types would land in the
 * on-disk-format header, and the hot-path inlines would stop inlining).  To
 * syntax-check this file, compile pg_fts_am.c.  It
 * evaluates an ftsquery by set algebra over posting lists (a term yields the
 * TIDs whose document contains it; AND intersects, OR unions, NOT complements
 * against the indexed universe) for the bitmap and index-only scans, and runs
 * block-max WAND / MaxScore top-k for the <=> ordering scan.  Fuzzy/regex use
 * a Levenshtein automaton / trigram funnel; counts use a visibility-map-aware
 * bulk path.  Results are exact against @@@ semantics; the boolean and ranked
 * paths need no heap access beyond MVCC visibility.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  pg_fts_am_scan.c
 *
 *-------------------------------------------------------------------------
 */

#include "storage/predicate.h"
#include "utils/rls.h"

/* A materialized, sorted, duplicate-free set of TIDs. */
typedef struct TidSet
{
	ItemPointerData *tids;
	int			n;
} TidSet;

/* forward decl: trigram-index candidate lookup (pg_fts_trgm_index.c) */
static bool bm25_trgm_candidates(Relation index, BlockNumber trgmstart,
								 BlockNumber dictstart,
								 const char *term, int termlen,
								 int min_trigrams, bool is_regex, bool has_doclen_col,
								 TidSet *out);
static void bm25_collect_matches(Relation index, FtsQuery query, TidSet *out, bool *recheck);
static void bm25_collect_matches_split(Relation index, FtsQuery query,
									   TidSet *exact, TidSet *unsure);
static void bm25_recheck_exact(Relation index, FtsQuery query, TidSet *set);
static double bm25_query_maxhits(Relation index, FtsQuery q);
static double bm25_query_segdf(Relation index, FtsQuery q, BM25MetaPageData *metap,
							   double cap, bool *noest);
static TidSet bm25_universe(Relation index, BlockNumber dictstart, bool has_doclen_col);
/* forward decl: blob reader (pg_fts_trgm_index.c, included after this file) */
static uint8 *bm25_read_blob(Relation index, BlockNumber blk, Size len);

/*
 * Return freed heap memory to the OS (I37).  A recheck or ranked-scoring loop
 * over a large candidate set churns through one detoasted ftsdoc per candidate
 * (tens of KB each); each is freed per tuple, but glibc keeps freed chunks in
 * the process arena, so RSS climbs to the churn high-water mark even though
 * live palloc stays small.  Under concurrency that retained-but-free memory is
 * what OOMs the container (txfs19260817).  malloc_trim releases the arena's
 * free top back to the kernel.  glibc-only (the deployment target); a no-op
 * elsewhere.  Called at the end of the churning loops, not per tuple (trim is
 * not free).
 */
static inline void
bm25_release_freed_memory(void)
{
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

/*
 * EOF-tolerant page read for the scan's directory-following chain walks.
 *
 * A scan reads the segment directory (metapage + per-segment chain heads) under
 * a transient SHARE lock, releases it, then follows dict/posting chains by
 * block number, re-checking the metapage `generation` afterward and retrying if
 * it moved (the A1 race).  But a concurrent fts_vacuum can TRUNCATE the index
 * tail; a block number from the pre-truncation snapshot then points past EOF and
 * ReadBuffer raises a hard "could not read blocks N: read only 0 of 8192" ERROR
 * before the generation re-check can discard the stale result.  So a chain walk
 * must treat an out-of-range block as END OF CHAIN: return InvalidBuffer, let
 * the walk stop, and let the caller's generation guard restart from a fresh
 * (post-truncation) directory.  RelationGetNumberOfBlocks reads the smgr size
 * cache (refreshed on the truncation's relcache invalidation), so this is cheap.
 */
static inline Buffer
bm25_scan_readbuf(Relation index, BlockNumber blk)
{
	if (blk == InvalidBlockNumber || blk >= RelationGetNumberOfBlocks(index))
		return InvalidBuffer;
	return ReadBuffer(index, blk);
}

/* Max terms in a phrase chain we evaluate positionally, and the per-docid
 * position scratch bound.  A phrase with more terms, or a per-(term,doc) tf
 * beyond BM25_PHRASE_POSBUF, falls back to the (correct) recheck path.  16383
 * matches the analyzer's MAXENTRYPOS cap, so a well-formed posting never
 * exceeds it. */
#define FTS_QUERY_MAX_PHRASE_TERMS 32
#define BM25_PHRASE_POSBUF 16384

/* A scored heap tuple (score, or distance in an ordering scan). */
typedef struct ScoredTid
{
	ItemPointerData tid;
	double		score;
}			ScoredTid;

static int bm25_topk_visible(Relation index, FtsQuery q, const FtsRankStats *rs,
							 int k, bool as_distance, ScoredTid **out);
static int bm25_topk_candidates_range(Relation index, FtsQuery q,
									  const FtsRankStats *rs, int wantk,
									  uint64 docid_lo, uint64 docid_hi,
									  ScoredTid **out);

typedef struct BM25ScanOpaqueData
{
	MemoryContext owner;		/* the execution's: shares its statistics (bm25_scan_stats) */
	MemoryContext cxt;			/* what the scan allocates; emptied by a rescan */
	FtsQuery	query;			/* the WHERE query the scan evaluates (bm25_rescan) */
	bool		queryValid;
	bool		keysRecheck;	/* more than one WHERE key, or an ORDER BY query
								 * that differs from it: rows are returned with
								 * xs_recheck so the executor applies every
								 * original qual (1.12.1) */
	bool		orderNull;		/* the ORDER BY argument is NULL: NULL distances */
	FtsQuery	orderQuery;		/* ORDER BY query when it differs from query */
	/* ordering-scan (amgettuple) state, materialized on first call */
	bool		orderInit;		/* have we computed the ordered results? */
	ScoredTid  *ordered;		/* top-k by ascending distance */
	int			nordered;
	int			ordpos;			/* next result to return */
	int			curk;			/* current materialized k (grows on demand) */
	bool		orderMore;		/* the last batch was full: more rows may match */
	TidSet		emitted;		/* rows returned from earlier batches */
	double		maxhits;		/* provable upper bound on result size (cap growth) */
	/* plain-scan (amgettuple, no ORDER BY) state for index-only counts */
	bool		plainInit;		/* have we materialized the matching TIDs? */
	ItemPointerData *plainTids; /* sorted matching TIDs */
	int			nplain;
	int			plainpos;
	bool		plainRecheck;	/* results need a heap recheck (fuzzy/regex) */
	IndexTuple	plainItup;		/* cached all-NULL itup for index-only scans */
	TupleDesc	plainItupDesc;
} BM25ScanOpaqueData;

typedef BM25ScanOpaqueData *BM25ScanOpaque;

/* last <=> distance returned by an ordering scan in this backend (see
 * fts_allow_reuse in pg_fts_customscan.c) */
double		fts_current_distance_value = 0.0;
bool		fts_current_distance_isnull = false;

/*
 * IDF for index-side scoring: the SAME formula and clamping as the heap-side
 * scorer bm25_idf(BM25_LUCENE) in pg_fts_rank.c.  N is the LIVE corpus size
 * (metapage ndocs, tombstones subtracted) but df is the dictionary df, which
 * still counts tombstoned postings until a merge rewrites the segment.  After
 * enough deletes df > N, the unclamped formula goes NEGATIVE, every score flips
 * sign, and block-max WAND -- whose bounds assume non-negative contributions --
 * returned the WORST documents as the top-k (found by the dense_score test,
 * 2026-10-01; present in every release).  Clamping df to [1, N] keeps idf >= 0
 * and makes index scores equal fts_bm25's.  See CHANGELOG 1.9.0.
 */
static inline double
bm25_index_idf(double N, double df)
{
	if (df < 1.0)
		df = 1.0;
	if (df > N)
		df = N;
	return log(1.0 + (N - df + 0.5) / (df + 0.5));
}

/* GUC (1.9.0, C2): a single-term, single-segment ranked query whose df is at
 * least this many postings is scored exhaustively (fts_search_dense1) instead of
 * via WAND.  0 disables.  Registered in pg_fts_customscan.c. */
int			pg_fts_dense_score_min_df = 32768;
bool		pg_fts_lazy_phrase = true;
static bool lazy_phrase_suppressed = false;	/* set during the collect-path redo */

/*
 * Inlined TID sort for tidset_sort_uniq (every collect path funnels through it).
 * qsort + a function-pointer ItemPointerCompare was 75% of a ranked prefix
 * query (perf, 2026-10-01): 52k TIDs, ~800k out-of-line compares.  Comparing
 * the 48-bit (block, offset) key inline gives the same order.
 */
static inline int
tid_key_cmp(const ItemPointerData *a, const ItemPointerData *b)
{
	uint64		ka = ((uint64) ItemPointerGetBlockNumberNoCheck(a) << 16) |
		ItemPointerGetOffsetNumberNoCheck(a);
	uint64		kb = ((uint64) ItemPointerGetBlockNumberNoCheck(b) << 16) |
		ItemPointerGetOffsetNumberNoCheck(b);

	return (ka > kb) - (ka < kb);
}
#define ST_SORT sort_tids_inline
#define ST_ELEMENT_TYPE ItemPointerData
#define ST_COMPARE(a, b) tid_key_cmp(a, b)
#define ST_SCOPE static
#define ST_CHECK_FOR_INTERRUPTS
#define ST_DEFINE
#include "lib/sort_template.h"

static void
tidset_sort_uniq(TidSet *s)
{
	int			i,
				j;

	if (s->n <= 1)
		return;
	sort_tids_inline(s->tids, s->n);
	for (i = 0, j = 1; j < s->n; j++)
		if (!ItemPointerEquals(&s->tids[i], &s->tids[j]))
			s->tids[++i] = s->tids[j];
	s->n = i + 1;
}

/* a tombstone with a cursor positioned on it (bm25_tomb_seek) */
typedef struct BM25TombCkpt
{
	uint64		member;
	sm_cursor_t cur;
} BM25TombCkpt;

/*
 * Tombstone (deleted-docid) sets, one per segment, loaded from each segment's
 * livedocs blob.  VACUUM (bm25_bulkdelete) records docids of vacuumed heap
 * tuples here; scans/counts MUST subtract them, because the index-only and
 * count paths trust the visibility map and would otherwise report a
 * vacuumed-and-reused heap slot as a match.  hasany is false (the common,
 * delete-free case) => zero overhead: no membership checks at all.
 */
typedef struct BM25Tombstones
{
	bool		hasany;
	uint32		nseg;
	uint8	  **blobs;			/* per-segment palloc'd blob, or NULL */
	sm_t	   *maps;			/* per-segment opened sm_t (valid iff blobs[i]) */
	bool	   *present;		/* whether segment i has a tombstone map */
	BM25TombCkpt **ckpt;		/* per segment, built on demand (bm25_tomb_seek) */
	int		   *nckpt;			/* -1 = not built */
	Relation	index;			/* for the memo (bm25_tomb_seek) */
	uint32		generation;		/* metapage generation the maps came from */
	BlockNumber *blobblk;		/* per segment: the blob's first block and */
	uint32	   *bloblen;		/* length, naming it in the memo */
}			BM25Tombstones;

/*
 * Per-backend memo of tombstone work that depends only on the stored blob
 * (CHANGELOG 1.16.0, ROADMAP I25): whether it passed sm_validate, and its
 * checkpoints (bm25_tomb_seek).  A segment's blob is immutable while the
 * metapage generation stands -- bulkdelete writes a new blob and bumps the
 * generation, a merge frees the segment and bumps it -- so (relfilenode,
 * generation, segment, blob block, blob length) names one byte string.  Each
 * scan still reads its own copy of the blob; the memo holds no pointer into a
 * scan's memory, and a scan copies the checkpoints out, so replacing an entry
 * can never free memory a concurrent scan in this backend is using.  Before
 * this, every ranked scan validated each tombstone blob and rebuilt its
 * checkpoints: most of a top-10 on a segment with 23k scattered tombstones.
 */
#define BM25_TOMB_MEMO_SLOTS 16

typedef struct BM25TombMemo
{
	RelFileLocator loc;
	uint32		generation;
	uint32		seg;
	BlockNumber blk;
	uint32		len;
	uint64		lastuse;
	int			nckpt;			/* -1: checkpoints not built yet */
	BM25TombCkpt *ckpt;			/* TopMemoryContext, nckpt entries */
} BM25TombMemo;

static BM25TombMemo bm25_tomb_memo[BM25_TOMB_MEMO_SLOTS];
static uint64 bm25_tomb_memo_clock = 0;

/* The memo slot for (index, generation, segment, blob), or NULL. */
static BM25TombMemo *
bm25_tomb_memo_find(Relation index, uint32 generation, uint32 seg,
					BlockNumber blk, uint32 len)
{
	int			i;

	for (i = 0; i < BM25_TOMB_MEMO_SLOTS; i++)
	{
		BM25TombMemo *m = &bm25_tomb_memo[i];

		if (m->len != 0 && m->len == len && m->blk == blk && m->seg == seg &&
			m->generation == generation &&
			RelFileLocatorEquals(m->loc, index->rd_locator))
		{
			m->lastuse = ++bm25_tomb_memo_clock;
			return m;
		}
	}
	return NULL;
}

/* Record that this blob validated; returns its slot (the least recent one is
 * reused). */
static BM25TombMemo *
bm25_tomb_memo_add(Relation index, uint32 generation, uint32 seg,
				   BlockNumber blk, uint32 len)
{
	BM25TombMemo *m = &bm25_tomb_memo[0];
	int			i;

	for (i = 1; i < BM25_TOMB_MEMO_SLOTS; i++)
		if (bm25_tomb_memo[i].lastuse < m->lastuse)
			m = &bm25_tomb_memo[i];
	if (m->ckpt)
		pfree(m->ckpt);
	m->ckpt = NULL;
	m->nckpt = -1;
	m->loc = index->rd_locator;
	m->generation = generation;
	m->seg = seg;
	m->blk = blk;
	m->len = len;
	m->lastuse = ++bm25_tomb_memo_clock;
	return m;
}

static void
bm25_tombstones_load(Relation index, const BM25MetaPageData *meta, BM25Tombstones *t)
{
	uint32		s;

	t->hasany = false;
	t->nseg = meta->nsegments;
	t->blobs = NULL;
	t->maps = NULL;
	t->present = NULL;
	t->ckpt = NULL;
	t->nckpt = NULL;
	t->blobblk = NULL;
	t->bloblen = NULL;
	t->index = NULL;
	t->generation = 0;
	for (s = 0; s < meta->nsegments; s++)
		if (meta->segs[s].livedocs != InvalidBlockNumber &&
			meta->segs[s].livedocslen > 0)
		{
			t->hasany = true;
			break;
		}
	if (!t->hasany)
		return;

	t->blobs = (uint8 **) palloc0(meta->nsegments * sizeof(uint8 *));
	/*
	 * sm_t (struct sparsemap) is declared with 8-byte alignment; plain palloc
	 * only guarantees MAXALIGN (4 on ILP32), so allocate the array 8-aligned to
	 * satisfy that requirement (a misaligned sm_t trips -fsanitize=alignment).
	 */
	t->maps = (sm_t *) palloc_aligned(meta->nsegments * sizeof(sm_t), 8, 0);
	memset(t->maps, 0, meta->nsegments * sizeof(sm_t));
	t->present = (bool *) palloc0(meta->nsegments * sizeof(bool));
	t->ckpt = (BM25TombCkpt **) palloc0(meta->nsegments * sizeof(BM25TombCkpt *));
	t->nckpt = (int *) palloc(meta->nsegments * sizeof(int));
	t->blobblk = (BlockNumber *) palloc(meta->nsegments * sizeof(BlockNumber));
	t->bloblen = (uint32 *) palloc0(meta->nsegments * sizeof(uint32));
	for (s = 0; s < meta->nsegments; s++)
	{
		const BM25SegMeta *sg = &meta->segs[s];

		t->nckpt[s] = -1;
		t->blobblk[s] = sg->livedocs;
		t->bloblen[s] = sg->livedocslen;

		if (sg->livedocs != InvalidBlockNumber && sg->livedocslen > 0)
		{
			BM25TombMemo *m = bm25_tomb_memo_find(index, meta->generation, s,
												  sg->livedocs, sg->livedocslen);

			t->blobs[s] = bm25_read_blob(index, sg->livedocs, sg->livedocslen);
			if (m != NULL)
				sm_open(&t->maps[s], (uint8_t *) t->blobs[s], sg->livedocslen);	/* validated before */
			else
			{
				bm25_sm_open_checked(index, sg->livedocs, "tombstone",
									 &t->maps[s], t->blobs[s], sg->livedocslen);
				m = bm25_tomb_memo_add(index, meta->generation, s,
									   sg->livedocs, sg->livedocslen);
			}
			if (m->nckpt >= 0)
			{
				/* copied, not shared: see BM25TombMemo */
				t->ckpt[s] = (BM25TombCkpt *) palloc((Size) Max(m->nckpt, 1) * sizeof(BM25TombCkpt));
				memcpy(t->ckpt[s], m->ckpt, (Size) m->nckpt * sizeof(BM25TombCkpt));
				t->nckpt[s] = m->nckpt;
			}
			t->present[s] = true;
		}
	}
	t->generation = meta->generation;
	t->index = index;
}

/*
 * Idempotent (1.11.0): bm25_collect_matches frees the maps after collecting
 * and again on its generation-retry path, so a scan that raced a directory
 * change freed every map twice; the reload after the retry could then get the
 * same chunks back and a later pfree corrupted them (a SIGSEGV in
 * sm_contains_many reading a garbage m_data, found by the 1.11.0 churn gate).
 * The retry is rare, which is why it went unseen in every release since the
 * generation re-check was added.
 */
static void
bm25_tombstones_free(BM25Tombstones *t)
{
	uint32		s;

	if (!t->hasany)
		return;
	for (s = 0; s < t->nseg; s++)
	{
		if (t->present[s])
			pfree(t->blobs[s]);
		if (t->ckpt[s])
			pfree(t->ckpt[s]);
	}
	pfree(t->blobs);
	pfree(t->maps);
	pfree(t->present);
	pfree(t->ckpt);
	pfree(t->nckpt);
	pfree(t->blobblk);
	pfree(t->bloblen);
	t->hasany = false;
	t->blobs = NULL;
	t->maps = NULL;
	t->present = NULL;
	t->ckpt = NULL;
	t->nckpt = NULL;
}

/*
 * A tombstone cursor for lookups from `docid` upward in segment s (CHANGELOG
 * 1.15.2).  The best-first paths visit posting blocks out of docid order, and
 * an sm cursor only resumes forward, so they reset it per block -- and the
 * reset cursor head-walks the chunk list.  Deleted rows scattered over a large
 * heap give about one chunk per tombstone (23k chunks after a 23k-row move), so
 * every visited block paid a walk over thousands of chunks.  The first seek in
 * a segment records up to BM25_TOMB_NCKPT tombstones spaced evenly by docid,
 * each with a cursor on it (one sm_next_member jump each, which skips whole
 * chunks); a seek then starts from the last checkpoint at or before docid.  A
 * cursor left by lookups on the same unmodified map gives the exact answer for
 * any index (sm resumes only from a chunk boundary at or before it, and these
 * maps are read-only for the scan), so this changes only the cost.
 */
#define BM25_TOMB_NCKPT 1024

static void
bm25_tomb_seek(BM25Tombstones *t, uint32 s, uint64 docid, sm_cursor_t *out)
{
	sm_cursor_t ini = SM_CURSOR_INIT;
	int			a,
				b,
				j;

	*out = ini;
	if (!t->hasany || s >= t->nseg || !t->present[s])
		return;
	if (t->nckpt[s] < 0)
	{
		sm_t	   *map = &t->maps[s];
		sm_cursor_t c = SM_CURSOR_INIT;
		uint64		v = sm_next_member(map, (uint64_t) -1, &c);
		uint64		hi = sm_maximum(map);	/* a chunk walk: once */
		uint64		step;
		int			n = 0;
		BM25TombCkpt *ck = (BM25TombCkpt *) palloc((BM25_TOMB_NCKPT + 1) * sizeof(BM25TombCkpt));	/* alloc-ok: fixed 1025 entries */

		step = (v == SM_IDX_MAX || hi <= v) ? 1 : (hi - v) / BM25_TOMB_NCKPT + 1;
		/* each pass asks for the first member >= v + step: at most
		 * NCKPT + 1 checkpoints, strictly ascending */
		while (v != SM_IDX_MAX && n <= BM25_TOMB_NCKPT)
		{
			ck[n].member = v;
			ck[n].cur = c;
			n++;
			if (v > SM_IDX_MAX - step - 1)
				break;
			v = sm_next_member(map, v + step - 1, &c);
		}
		t->ckpt[s] = ck;
		t->nckpt[s] = n;
		{
			BM25TombMemo *mm = t->index ? bm25_tomb_memo_find(t->index, t->generation, s,
															  t->blobblk[s], t->bloblen[s]) : NULL;

			if (mm != NULL && mm->nckpt < 0)
			{
				mm->ckpt = (BM25TombCkpt *) MemoryContextAlloc(TopMemoryContext,
															   (Size) Max(n, 1) * sizeof(BM25TombCkpt));
				memcpy(mm->ckpt, ck, (Size) n * sizeof(BM25TombCkpt));
				mm->nckpt = n;
			}
		}
	}
	/* the last checkpoint with member <= docid */
	a = 0;
	b = t->nckpt[s] - 1;
	j = -1;
	while (a <= b)
	{
		int			m = a + (b - a) / 2;

		if (t->ckpt[s][m].member <= docid)
		{
			j = m;
			a = m + 1;
		}
		else
			b = m - 1;
	}
	if (j >= 0)
		*out = t->ckpt[s][j].cur;
}

/*
 * Drop TIDs tombstoned in ONE specific segment from a TidSet in place.
 * Tombstones are per-segment: a docid deleted in segment A must only be
 * suppressed among matches produced BY segment A -- the same heap TID may have
 * been reused by a live document in a newer segment or the pending list, and
 * that document must not be filtered.  Applied to each segment's own match
 * contribution at collection time.
 */
static void
bm25_filter_tombstoned_seg(BM25Tombstones *t, uint32 segidx, TidSet *s)
{
	int			j = 0;
	uint64		stackids[256];
	bool		stackres[256];

	if (!t->hasany || s->n == 0 || segidx >= t->nseg || !t->present[segidx])
		return;

	/*
	 * Batched membership: extract this set's docids (already ascending, since
	 * the TidSet is TID-sorted and docid is monotonic in TID) and test them
	 * with sm_contains_many -- O(chunks + n) instead of n independent
	 * head-walks.  Process in fixed-size batches so the scratch buffer is
	 * bounded regardless of the match-set size: a wide boolean filter over a
	 * large corpus can match tens of millions of rows, and a scratch buffer
	 * sized to the whole set (uint64 per doc) overran MaxAllocSize and raised
	 * "invalid memory alloc request size".  The compaction below carries `j`
	 * across batches, so the single left-to-right sweep is unchanged; only the
	 * working buffer is capped.  `stackids`/`stackres` (256-wide) serve the
	 * common small case without any heap allocation.
	 */
	{
		int			off;

		for (off = 0; off < s->n; off += (int) lengthof(stackids))
		{
			int			bn = Min((int) lengthof(stackids), s->n - off);
			int			b;

			CHECK_FOR_INTERRUPTS();

			for (b = 0; b < bn; b++)
				stackids[b] = bm25_tid_to_docid(&s->tids[off + b]);

			sm_contains_many(&t->maps[segidx], stackids, stackres, (size_t) bn);

			for (b = 0; b < bn; b++)
				if (!stackres[b])
					s->tids[j++] = s->tids[off + b];
		}
	}
	s->n = j;
}

/* Read the metapage for corpus stats + dictstart. */
static void
bm25_read_meta(Relation index, BM25MetaPageData *out)
{
	Buffer		buffer = ReadBuffer(index, BM25_METAPAGE_BLKNO);
	Page		page;

	LockBuffer(buffer, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buffer);
	bm25_check_meta(page, index);
	bm25_meta_from_page(page, out);	/* version-aware: expands a v3 metapage */
	UnlockReleaseBuffer(buffer);
}

/*
 * Read just the current segment-directory generation (cheap SHARE-locked
 * metapage peek).  A scan records this at its metapage snapshot and re-checks
 * it after collecting; if it moved, a concurrent merge/vacuum may have freed +
 * recycled pages the scan read from a now-stale segment descriptor, so the scan
 * must discard its result and restart from a fresh snapshot.
 */
static uint32
bm25_read_meta_generation(Relation index)
{
	Buffer		buffer = ReadBuffer(index, BM25_METAPAGE_BLKNO);
	uint32		gen;

	LockBuffer(buffer, BUFFER_LOCK_SHARE);
	/* generation is at the SAME offset only within one format version; read it
	 * version-aware so a v3 metapage's generation (at the v3 offset) is correct. */
	{
		BM25MetaPageData m;

		bm25_meta_from_page(BufferGetPage(buffer), &m);
		gen = m.generation;
	}
	UnlockReleaseBuffer(buffer);
	return gen;
}

/*
 * Must a scan that read the directory at `generation` start again?  Only if a
 * page it read can have been reused, which needs more than a changed directory:
 * a freed page keeps its contents until bm25_page_recyclable() sees its free-time
 * XID behind every snapshot, and another session can cut it off or reuse it
 * earlier only under a lock that the scan's own blocks.  So what an MVCC snapshot
 * found in the directory stays readable, and complete for that snapshot.  Long
 * queries beside writers depend on it: the directory can change several times a
 * second.
 *
 * Two cases are not covered.  The scan's own session can take that lock, if the
 * index expression, which a recheck evaluates, calls fts_vacuum(); `reuses` is
 * bm25_forced_reuses from before the directory was read.  And replay on a standby
 * reuses pages without asking the snapshots there, so a snapshot taken during
 * recovery does not count.
 */
static bool
bm25_scan_is_stale(Relation index, uint32 generation, uint64 reuses)
{
	if (ActiveSnapshotSet() && bm25_forced_reuses == reuses)
	{
		Snapshot	snap = GetActiveSnapshot();

		if (snap->snapshot_type == SNAPSHOT_MVCC && !snap->takenDuringRecovery)
			return false;
	}
	return bm25_read_meta_generation(index) != generation;
}

/*
 * Use a segment's sparse block index to find the single dictionary page that
 * could contain `term`: the last index entry whose term <= target.  Returns
 * that page's block number, or `dictstart` if the segment has no block index
 * (empty segment or pre-index format).  The located page is the ONLY page that
 * can hold the term (the next page's first term is > target), so point lookups
 * scan just that page.
 */
static BlockNumber
bm25_dict_seek(Relation index, const BM25SegMeta *seg,
			   const char *term, int termlen)
{
	BlockNumber iblk = seg->dictindexstart;
	BlockNumber best = seg->dictstart;

	/*
	 * The dictionary index is a chain of pages of sorted (first-term, blk)
	 * entries, one entry per dictionary page.  Each index page's entries are
	 * variable length, so a page is searched by first collecting its entry
	 * offsets (one pass over the page, no comparisons), then binary searching
	 * them.  The chain is walked page by page only while the term sorts after
	 * the page's last entry (the next page is prefetched only where the chain
	 * jumps, see bm25_chain_prefetch).  1.10.0 compared the term against every entry of every page up
	 * to the target: ~31k memcmp per lookup on 2.19M Wikipedia (91 index
	 * pages, 31k dictionary pages), twice per query term -- 21% of a common-term
	 * top-10 once the posting walk itself became cheap (perf, 2026-10-07).
	 */
	while (iblk != InvalidBlockNumber)
	{
		Buffer		buf;
		Page		page;
		BlockNumber next;
		uint16		offs[BM25_DICTINDEX_MAXENTRIES];
		int			n,
					cand;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buf = ReadBuffer(index, iblk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, iblk, next);
		n = bm25_dictindex_entries(page, offs);
		cand = bm25_dictindex_search(page, offs, n, term, termlen);
		if (cand >= 0)
			best = ((BM25DictIndexEntry *) ((char *) page + offs[cand]))->blk;
		UnlockReleaseBuffer(buf);
		/* the term sorts before this page's last entry: no later page can
		 * hold a closer candidate (entries are sorted across the chain) */
		if (n == 0 || cand < n - 1)
			break;
		iblk = next;
	}
	return best;
}

/*
 * Look up a term in the dictionary; on hit, read its full posting list into a
 * TidSet.  Returns true if found.  bm25_dict_seek uses the segment's sparse
 * block index to jump straight to the one dictionary page that can hold the
 * term (scanning the whole chain only for a segment that predates the index).
 */
static bool
bm25_lookup_term(Relation index, const BM25SegMeta *seg,
				 const char *term, int termlen, TidSet *out)
{
	BlockNumber blk = bm25_dict_seek(index, seg, term, termlen);
	bool		onlyone = (seg->dictindexstart != InvalidBlockNumber);

	out->tids = NULL;
	out->n = 0;

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		Page		page;
		char	   *ptr;
		char	   *end;
		BlockNumber firstposting = InvalidBlockNumber;
		uint32		firstoffset = 0;
		uint32		df = 0;
		bool		found = false;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);

			if (bm25_dict_entry_is(de, term, termlen))
			{
				firstposting = de->firstposting;
				firstoffset = de->firstoffset;
				df = de->df;
				found = true;
				break;
			}
			ptr += esize;
		}
		blk = BM25PageGetOpaque(page)->nextblk;
		UnlockReleaseBuffer(buffer);

		if (found)
		{
			/* read exactly this term's df postings from the shared chain */
			BM25Posting *post;
			int			np = bm25_decode_term(index, firstposting, firstoffset,
										  df, &post, NULL, false, NULL, true,
										  seg->doclenstart == InvalidBlockNumber);
			ItemPointerData *tids = FTS_ALLOC_MAYBE_HUGE((Size) Max(np, 1) * sizeof(ItemPointerData));
			int			n = 0;
			int			i;

			for (i = 0; i < np; i++)
				tids[n++] = post[i].tid;
			pfree(post);
			out->tids = tids;
			out->n = n;
			tidset_sort_uniq(out);
			return true;
		}
		if (onlyone)
			break;				/* block index located the only possible page */
	}
	return false;
}

/*
 * Copy a dictionary page and let go of it.  A buffer lock holds interrupts off,
 * so a walk that decodes postings between two entries must not keep the page
 * locked: with a common word that is most of the query.
 */
static Page
bm25_copy_page(Buffer buffer, PGAlignedBlock *copy)
{
	LockBuffer(buffer, BUFFER_LOCK_SHARE);
	memcpy(copy->data, BufferGetPage(buffer), BLCKSZ);
	UnlockReleaseBuffer(buffer);
	return (Page) copy->data;
}

/*
 * Set operations on sorted TidSets.  A set can hold every row of the table, so
 * each loop looks for a cancel every 65,536 steps.
 */
#define TIDSET_CHECK_INTERRUPTS(steps) \
	do { \
		if (unlikely((++(steps) & 0xFFFF) == 0)) \
			CHECK_FOR_INTERRUPTS(); \
	} while (0)

/*
 * Galloping (exponential) search: return the least index >= lo in t[0..n) whose
 * tid >= key.  Used to skip runs when intersecting a small set against a large
 * one (O(|small| * log|large|) instead of O(|small|+|large|)).
 */
static inline int
tidset_gallop(const ItemPointerData *t, int n, int lo, const ItemPointerData *key)
{
	int			step = 1;
	int			hi;

	while (lo < n && ItemPointerCompare((ItemPointer) &t[lo], (ItemPointer) key) < 0)
	{
		if (lo + step < n &&
			ItemPointerCompare((ItemPointer) &t[lo + step], (ItemPointer) key) < 0)
		{
			lo += step;
			step <<= 1;
		}
		else
			break;
	}
	/* binary search in (lo, min(lo+step, n)] */
	hi = Min(lo + step, n - 1);
	while (lo < hi)
	{
		int			mid = (lo + hi) / 2;

		if (ItemPointerCompare((ItemPointer) &t[mid], (ItemPointer) key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/*
 * A TidSet counts its members in an int.  Members are distinct rows, so only a
 * query matching more than 2^31 of them gets here.
 */
static void
tidset_too_large(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
			 errmsg("fts query matches too many rows")));
}

static TidSet
tidset_and(TidSet a, TidSet b)
{
	TidSet		r;
	int			i = 0,
				j = 0,
				k = 0;
	uint32		steps = 0;

	r.tids = FTS_ALLOC_MAYBE_HUGE((Size) Min(a.n, b.n) * sizeof(ItemPointerData) + 1);

	/*
	 * When the sets differ greatly in size, gallop the smaller through the
	 * larger (skip-list style) so a highly selective AND does not touch every
	 * posting of the common term.  Otherwise a linear merge is cheapest.
	 */
	if (a.n > 0 && b.n > 0 && (a.n > 4 * b.n || b.n > 4 * a.n))
	{
		const ItemPointerData *sm = a.n <= b.n ? a.tids : b.tids;
		const ItemPointerData *lg = a.n <= b.n ? b.tids : a.tids;
		int			sn = Min(a.n, b.n);
		int			ln = Max(a.n, b.n);
		int			li = 0;
		int			si;

		for (si = 0; si < sn; si++)
		{
			TIDSET_CHECK_INTERRUPTS(steps);
			li = tidset_gallop(lg, ln, li, &sm[si]);
			if (li >= ln)
				break;
			if (ItemPointerCompare((ItemPointer) &lg[li], (ItemPointer) &sm[si]) == 0)
				r.tids[k++] = sm[si];
		}
		r.n = k;
		return r;
	}

	while (i < a.n && j < b.n)
	{
		int			c = ItemPointerCompare(&a.tids[i], &b.tids[j]);

		TIDSET_CHECK_INTERRUPTS(steps);
		if (c == 0)
		{
			r.tids[k++] = a.tids[i];
			i++;
			j++;
		}
		else if (c < 0)
			i++;
		else
			j++;
	}
	r.n = k;
	return r;
}

static TidSet
tidset_or(TidSet a, TidSet b)
{
	TidSet		r;
	int			i = 0,
				j = 0,
				k = 0;
	uint32		steps = 0;

	if ((int64) a.n + b.n > PG_INT32_MAX)
		tidset_too_large();
	r.tids = FTS_ALLOC_MAYBE_HUGE(((Size) a.n + b.n) * sizeof(ItemPointerData) + 1);
	while (i < a.n && j < b.n)
	{
		int			c = tid_key_cmp(&a.tids[i], &b.tids[j]);

		TIDSET_CHECK_INTERRUPTS(steps);
		if (c == 0)
		{
			r.tids[k++] = a.tids[i];
			i++;
			j++;
		}
		else if (c < 0)
			r.tids[k++] = a.tids[i++];
		else
			r.tids[k++] = b.tids[j++];
	}
	if (i < a.n)
		memcpy(&r.tids[k], &a.tids[i], (Size) (a.n - i) * sizeof(ItemPointerData));
	else if (j < b.n)
		memcpy(&r.tids[k], &b.tids[j], (Size) (b.n - j) * sizeof(ItemPointerData));
	r.n = k + (a.n - i) + (b.n - j);
	return r;
}

/* a AND NOT b (b subtracted from a) */
static TidSet
tidset_andnot(TidSet a, TidSet b)
{
	TidSet		r;
	int			i = 0,
				j = 0,
				k = 0;
	uint32		steps = 0;

	r.tids = FTS_ALLOC_MAYBE_HUGE((Size) a.n * sizeof(ItemPointerData) + 1);
	while (i < a.n)
	{
		TIDSET_CHECK_INTERRUPTS(steps);
		if (j >= b.n)
			r.tids[k++] = a.tids[i++];
		else
		{
			int			c = ItemPointerCompare(&a.tids[i], &b.tids[j]);

			if (c == 0)
			{
				i++;
				j++;
			}
			else if (c < 0)
				r.tids[k++] = a.tids[i++];
			else
				j++;
		}
	}
	r.n = k;
	return r;
}

/*
 * Union of many posting lists.  Their total length can be hundreds of times the
 * number of documents, so duplicates are dropped along the way: postings go to
 * `buf`, and a full buffer is sorted and merged into `set`.  The buffer grows
 * with the set, which keeps the merging linear overall and the memory within a
 * few times the result's.
 */
#define TIDUNION_MIN_BUF	(4 * 1024 * 1024)
#define TIDUNION_MAX_BUF	(16 * 1024 * 1024)

typedef struct TidUnion
{
	TidSet		set;			/* what was merged so far */
	ItemPointerData *buf;
	int			n;
	int			cap;
} TidUnion;

static void
tidunion_merge(TidUnion *u)
{
	TidSet		part;

	part.tids = u->buf;
	part.n = u->n;
	tidset_sort_uniq(&part);
	if (u->set.n > 0)
	{
		TidSet		both = tidset_or(u->set, part);

		pfree(u->set.tids);
		pfree(u->buf);
		u->set = both;
	}
	else
		u->set = part;
	u->buf = NULL;
	u->n = u->cap = 0;
}

static void
tidunion_add(TidUnion *u, const BM25Posting *post, int np)
{
	int			i;

	for (i = 0; i < np; i++)
	{
		if (u->n == u->cap)
		{
			int			max = Min(Max(u->set.n, TIDUNION_MIN_BUF), TIDUNION_MAX_BUF);

			if (u->cap >= max)
				tidunion_merge(u);
			u->cap = Min(Max(u->cap * 2, 64), max);
			u->buf = u->buf
				? (ItemPointerData *) FTS_REALLOC_MAYBE_HUGE(u->buf, (Size) u->cap * sizeof(ItemPointerData))
				: (ItemPointerData *) FTS_ALLOC_MAYBE_HUGE((Size) u->cap * sizeof(ItemPointerData));
		}
		u->buf[u->n++] = post[i].tid;
	}
}

static TidSet
tidunion_finish(TidUnion *u)
{
	if (u->n > 0)
		tidunion_merge(u);
	return u->set;
}

/*
 * bm25_lookup_prefix -- union the posting lists of every dictionary term that
 * begins with the given prefix.  Dictionary entries are byte-sorted, so the
 * matching terms are contiguous: seek (via the sparse per-page block index) to
 * the page that can hold the prefix, then scan forward only while entries could
 * still start with the prefix, stopping at the first term that sorts past it.
 * Sublinear in the dictionary rather than a full scan.
 */
static void
bm25_lookup_prefix(Relation index, const BM25SegMeta *seg,
				   const char *prefix, int prefixlen, TidSet *out)
{
	BlockNumber blk = bm25_dict_seek(index, seg, prefix, prefixlen);
	TidUnion	u = {{NULL, 0}, NULL, 0, 0};
	bool		done = false;

	while (blk != InvalidBlockNumber && !done)
	{
		Buffer		buffer;
		PGAlignedBlock copy;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		page = bm25_copy_page(buffer, &copy);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;
			int			cmplen;
			int			c;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
			if (BM25_DICT_NOTERMS(de))
			{
				ptr += esize;
				continue;
			}
			cmplen = Min((int) de->termlen, prefixlen);
			c = memcmp(de->term, prefix, cmplen);

			if (c < 0 || (c == 0 && (int) de->termlen < prefixlen))
			{
				/* term sorts before the prefix: not there yet, keep scanning */
				ptr += esize;
				continue;
			}
			if (c > 0)
			{
				/* first prefixlen bytes exceed the prefix: sorted, so no more
				 * matches can follow -- stop */
				done = true;
				break;
			}
			/* c == 0 and de->termlen >= prefixlen: a prefix match */
			{
				BM25Posting *post;
				int			np = bm25_decode_term(index, de->firstposting,
												  de->firstoffset, de->df,
												  &post, NULL, false, NULL, true,
												  seg->doclenstart == InvalidBlockNumber);

				tidunion_add(&u, post, np);
				pfree(post);
			}
			ptr += esize;
		}
		blk = next;
	}

	*out = tidunion_finish(&u);
}

/*
 * Pattern leaves in compound queries must contribute their own candidate set;
 * unioning only pattern leaves loses ordinary OR alternatives. Native matching
 * also keeps Unicode edit distances identical to the positional heap matcher.
 * ponytail: linear dictionary scan; add safe pattern pruning if it dominates.
 */
static TidSet
bm25_lookup_pattern(Relation index, const BM25SegMeta *seg,
                    FtsQuery q, FtsQueryItem *it)
{
	TidUnion u = {{NULL, 0}, NULL, 0, 0};
	BlockNumber blk = seg->dictstart;
	const char *term = FTS_QUERY_ITEMTEXT(q, it);
	text *pattern = it->flags & FTS_QF_REGEX ?
		cstring_to_text_with_len(term, it->termlen) : NULL;

	while (blk != InvalidBlockNumber)
	{
		Buffer buffer;
		PGAlignedBlock copy;
		Page page;
		char *ptr, *end;
		BlockNumber next;

		CHECK_FOR_INTERRUPTS();
		buffer = bm25_scan_readbuf(index, blk);
		if (!BufferIsValid(buffer))
			break;
		page = bm25_copy_page(buffer, &copy);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			bool matches;

			if (!bm25_dict_entry_fits(de, end))
				break;
			matches = BM25_DICT_NOTERMS(de) ? false :
				pattern ? RE_compile_and_execute(pattern, de->term,
				de->termlen, REG_ADVANCED, C_COLLATION_OID, 0, NULL) :
				varstr_levenshtein_less_equal(term, it->termlen, de->term,
					de->termlen, 1, 1, 1, it->distance, true) <= (int) it->distance;
			if (matches)
			{
				BM25Posting *post;
				int np = bm25_decode_term(index, de->firstposting,
					de->firstoffset, de->df, &post, NULL, false, NULL, true,
					seg->doclenstart == InvalidBlockNumber);

				tidunion_add(&u, post, np);
				pfree(post);
			}
			ptr += MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
		}
		blk = next;
	}
	if (pattern)
		pfree(pattern);
	return tidunion_finish(&u);
}

/*
 * Evaluate the query into a TidSet via a stack machine over the RPN items.
 * NOT is handled specially: a bare NOT is only meaningful as "a AND NOT b", so
 * we track whether each stack entry is "positive" (a TID set) or "negative"
 * (the complement of a TID set).  AND/OR combine them with De Morgan; only a
 * top-level negative result is complemented against all indexed TIDs (via the
 * segment's universe set, built on demand).
 */
/*
 * One stack entry.  `set` (or, if `negated`, its complement) approximates the
 * entry's true match set M:
 *   approx == 0: exact;  +1: a SUPERSET of M;  -1: a SUBSET of M.
 * A PHRASE is evaluated as the AND of its operands, a superset.  NOT flips the
 * direction (complement of a superset is a subset).  AND/OR are monotone, so
 * they keep the direction of their operands; mixing a superset with a subset
 * gives an unknown direction, which is not allowed to survive (see below).
 *
 * The final result must be a SUPERSET (the heap recheck can only remove rows).
 * Every release until 1.12.1 ignored the direction, so NOT over a phrase
 * returned a subset: `alpha & !"bravo cherry"` under-counted through every
 * index scan (GitHub #8).  Now a subset never reaches the result: an entry
 * that would become a subset is replaced by its sound superset -- the universe
 * (for a negated entry: the complement of the empty set) -- which the recheck
 * narrows.  Double negation keeps the original superset (+1 -> -1 -> +1), so
 * `!!"b c"` stays as tight as `"b c"`.
 */
typedef struct EvalVal
{
	TidSet		set;
	bool		negated;		/* true => set represents docs NOT to include */
	int8		approx;			/* 0 exact, +1 superset, -1 subset of the truth */
} EvalVal;

/* Widen an entry that under-approximates its truth to the universe, a sound
 * superset of anything: a negated entry with an empty set means "everything". */
static void
eval_widen(EvalVal *v)
{
	if (v->approx < 0)
	{
		v->set.tids = NULL;
		v->set.n = 0;
		v->negated = true;
		v->approx = +1;
	}
}

/*
 * Direction of a monotone combination (AND/OR) of two entries.  `odd`: the
 * node sits under an odd number of NOTs.
 *
 * Under an even number a subset can only end up widened (at the root, or
 * after flipping twice), and widening it HERE is the tightest place: by
 * monotonicity `w5 & U` is a subset of anything a later widening yields.
 * Until 1.13.0 a subset beside an exact operand stayed a subset and was
 * widened at the root, so `w5 & !"hot dog"` evaluated as the whole segment
 * (2M candidates for the span matcher; 2.2 s instead of 0.1 s).  Under an odd
 * number it is kept: the NOT above flips it into a tight superset
 * (`!(a & !"b c")`).
 */
static int8
eval_combine(EvalVal *a, EvalVal *b, bool odd)
{
	if (!odd)
	{
		eval_widen(a);			/* no-op unless a subset */
		eval_widen(b);
	}
	else if (a->approx < 0 && b->approx > 0)
		eval_widen(a);			/* mixed directions: keep the result a superset */
	else if (b->approx < 0 && a->approx > 0)
		eval_widen(b);
	return (a->approx > 0 || b->approx > 0) ? +1 : (a->approx < 0 || b->approx < 0) ? -1 : 0;
}

/* Per item: is it under an odd number of NOTs?  (Walk the RPN from its root,
 * each operator handing its parity down to its operands.) */
static bool *
eval_not_parity(FtsQuery q)
{
	bool	   *odd = palloc(q->nitems * sizeof(bool));
	bool	   *work = palloc(q->nitems * sizeof(bool));
	int			depth = 0;
	uint32		i;

	work[depth++] = false;
	for (i = q->nitems; i-- > 0;)
	{
		FtsQueryItem *it = &q->items[i];
		bool		p = (depth > 0) ? work[--depth] : false;

		odd[i] = p;
		if (it->type == FTS_QI_VAL)
			continue;
		if (it->op == FTS_OP_NOT)
			work[depth++] = !p;
		else if (depth + 2 <= (int) q->nitems)
		{
			work[depth++] = p;
			work[depth++] = p;
		}
	}
	pfree(work);
	return odd;
}

/*
 * The operands of the AND chain at the root of q's RPN (ROADMAP I19a/I19b,
 * CHANGELOG 1.15.0): `a & (b | c) & !d` -> a, (b | c), !d.  Each is reported by
 * the RPN index where its subtree ENDS (ops[]); start[n] is where node n's
 * subtree starts, so its items are start[n]..n, and pos[n] says the subtree has
 * no NOT.  Every match satisfies every operand.  Returns the number of
 * operands, 0 when the root is not an AND.  The arrays are q->nitems long.
 */
static uint32 bm25_lookup_df(Relation index, const BM25SegMeta *seg,
							 const char *term, int termlen);

static int
query_and_operands(FtsQuery q, int *ops, int *start, bool *pos)
{
	int		   *stk = (int *) palloc(Max(q->nitems, 1) * sizeof(int));	/* alloc-ok: query items */
	int		   *lchild = (int *) palloc(Max(q->nitems, 1) * sizeof(int));	/* alloc-ok: query items */
	int			sp = 0,
				nops = 0;
	uint32		i;

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		lchild[i] = -1;
		if (it->type == FTS_QI_VAL)
		{
			start[i] = (int) i;
			pos[i] = true;
		}
		else if (it->op == FTS_OP_NOT)
		{
			int			c = stk[--sp];

			start[i] = start[c];
			pos[i] = false;
		}
		else
		{
			int			b = stk[--sp];
			int			a = stk[--sp];

			start[i] = start[a];
			pos[i] = pos[a] && pos[b];
			lchild[i] = a;
		}
		stk[sp++] = (int) i;
	}
	if (sp == 1 && q->items[stk[0]].type != FTS_QI_VAL && q->items[stk[0]].op == FTS_OP_AND)
	{
		int			wl[64];		/* AND nodes to expand */
		int			nwl = 0;

		wl[nwl++] = stk[0];
		while (nwl > 0)
		{
			int			n = wl[--nwl];
			int			kids[2];
			int			j;

			kids[0] = lchild[n];
			kids[1] = n - 1;	/* the right subtree ends just before its operator */
			for (j = 0; j < 2; j++)
			{
				int			c = kids[j];

				/* past 64 nested ANDs an AND is itself reported as an operand:
				 * coarser, never wrong (every match still satisfies it) */
				if (q->items[c].type != FTS_QI_VAL && q->items[c].op == FTS_OP_AND &&
					nwl < (int) lengthof(wl))
					wl[nwl++] = c;
				else
					ops[nops++] = c;
			}
		}
	}
	pfree(stk);
	pfree(lchild);
	return nops;
}

/*
 * Does an operand of the root AND chain that every match must hold have no
 * posting in this segment (ROADMAP I19b, CHANGELOG 1.15.0 and 1.16.0)?
 * Then the segment contributes nothing, and bm25_eval_query skips
 * building the other operands' sets -- `zzzq & (apple | ban:*)` built both OR
 * operands in full before meeting the empty `zzzq`.  Only plain terms are
 * tested (a dictionary lookup each); a prefix/fuzzy/regex leaf has no cheap
 * emptiness test, and a weighted one is left to the normal evaluation.  An
 * operand that is an OR of plain terms (a word with several readings,
 * `(zzzq | zzzx) & kur:*`, Codeberg #6) is empty when every term is absent; the
 * lookups stop at the first present one.
 */
static bool
bm25_required_term_absent(Relation index, const BM25SegMeta *seg, FtsQuery q)
{
	int		   *ops,
			   *start;
	bool	   *pos;
	int			nops,
				j;
	bool		absent = false;

	if (q->nitems < 3)
		return false;
	ops = (int *) palloc(q->nitems * sizeof(int));	/* alloc-ok: query items */
	start = (int *) palloc(q->nitems * sizeof(int));	/* alloc-ok: query items */
	pos = (bool *) palloc(q->nitems * sizeof(bool));	/* alloc-ok: query items */
	nops = query_and_operands(q, ops, start, pos);
	for (j = 0; j < nops && !absent; j++)
	{
		int			n = ops[j],
					m;

		/* shape first (no I/O): plain terms joined by OR only */
		absent = true;
		for (m = start[n]; m <= n && absent; m++)
		{
			FtsQueryItem *it = &q->items[m];

			if (it->type == FTS_QI_VAL
				? (it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX | FTS_QF_WEIGHTED)) != 0
				: it->op != FTS_OP_OR)
				absent = false;
		}
		for (m = start[n]; m <= n && absent; m++)
		{
			FtsQueryItem *it = &q->items[m];

			if (it->type == FTS_QI_VAL &&
				bm25_lookup_df(index, seg, FTS_QUERY_ITEMTEXT(q, it), it->termlen) != 0)
				absent = false;
		}
	}
	pfree(ops);
	pfree(start);
	pfree(pos);
	return absent;
}

static TidSet
bm25_eval_query(Relation index, const BM25SegMeta *seg, FtsQuery q)
{
	EvalVal    *stack;
	bool	   *odd;
	int			top = 0;
	uint32		i;
	TidSet		result;

	if (q->nitems == 0 || bm25_required_term_absent(index, seg, q))
	{
		result.tids = NULL;
		result.n = 0;
		return result;
	}

	stack = palloc(q->nitems * sizeof(EvalVal));
	odd = eval_not_parity(q);

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			TidSet		s;

			if (it->flags & (FTS_QF_FUZZY | FTS_QF_REGEX))
				s = bm25_lookup_pattern(index, seg, q, it);
			else if (it->flags & FTS_QF_PREFIX)
				bm25_lookup_prefix(index, seg,
								   FTS_QUERY_ITEMTEXT(q, it), it->termlen, &s);
			else if (!bm25_lookup_term(index, seg,
									   FTS_QUERY_ITEMTEXT(q, it), it->termlen, &s))
			{
				/*
				 * bm25_lookup_term writes *out ONLY when the term is present in
				 * this segment; on a miss it returns false and leaves `s`
				 * UNINITIALIZED.  Pushing that uninitialized TidSet left stale
				 * stack bytes in .tids/.n (e.g. .n picking up a leftover
				 * pointer's low word), which a later tidset_or/tidset_and read as
				 * a multi-billion-element set -> "invalid memory alloc request
				 * size" / SIGSEGV.  A term absent from a segment is the empty set.
				 * (bm25_lookup_prefix always writes *out, so it needs no guard.)
				 */
				s.tids = NULL;
				s.n = 0;
			}
			stack[top].set = s;
			stack[top].negated = false;
			/* term:LABEL is read as the term's presence (postings carry no
			 * labels): a superset, which a NOT turns into a subset */
			stack[top].approx = (it->flags & FTS_QF_WEIGHTED) ? +1 : 0;
			top++;
		}
		else if (it->op == FTS_OP_NOT)
		{
			Assert(top >= 1);
			stack[top - 1].negated = !stack[top - 1].negated;
			stack[top - 1].approx = (int8) -stack[top - 1].approx;
		}
		else					/* AND / OR / PHRASE */
		{
			EvalVal		b = stack[--top];
			EvalVal		a = stack[--top];
			EvalVal		res;
			int8		dir = eval_combine(&a, &b, odd[i]);

			if (it->op == FTS_OP_PHRASE || it->op == FTS_OP_WITHIN ||
				it->op == FTS_OP_EXACT)
			{
				/* phrase-as-AND over-generates: positive operands only (the
				 * parser builds phrases from terms); anything else is
				 * widened so the superset claim holds */
				eval_widen(&a);
				eval_widen(&b);
				dir = +1;
			}
			res.approx = dir;
			if (it->op == FTS_OP_AND || it->op == FTS_OP_PHRASE ||
				it->op == FTS_OP_WITHIN || it->op == FTS_OP_EXACT)
			{
				/* Proximity is treated as AND for candidate generation; the
				 * bitmap heap recheck (@@@) enforces distance exactly. */
				if (!a.negated && !b.negated)
				{
					res.set = tidset_and(a.set, b.set);
					res.negated = false;
				}
				else if (!a.negated && b.negated)
				{
					res.set = tidset_andnot(a.set, b.set);
					res.negated = false;
				}
				else if (a.negated && !b.negated)
				{
					res.set = tidset_andnot(b.set, a.set);
					res.negated = false;
				}
				else			/* !a AND !b = !(a OR b) */
				{
					res.set = tidset_or(a.set, b.set);
					res.negated = true;
				}
			}
			else				/* OR */
			{
				if (!a.negated && !b.negated)
				{
					res.set = tidset_or(a.set, b.set);
					res.negated = false;
				}
				else if (a.negated && b.negated)	/* !a OR !b = !(a AND b) */
				{
					res.set = tidset_and(a.set, b.set);
					res.negated = true;
				}
				else
				{
					/* positive OR negative: !x OR y = !(x AND NOT y) */
					TidSet		pos = a.negated ? b.set : a.set;
					TidSet		neg = a.negated ? a.set : b.set;

					res.set = tidset_andnot(neg, pos);
					res.negated = true;
				}
			}
			stack[top++] = res;
		}
	}

	Assert(top == 1);
	pfree(odd);
	eval_widen(&stack[0]);		/* the result must not under-approximate */
	if (stack[0].negated)
	{
		/*
		 * Only a negated final result is complemented against the universe, so
		 * build it here, not up front: it decodes every posting list in the
		 * segment, and a NOT under an AND ("a & !b") never needs it --
		 * tidset_andnot above already answered it.
		 */
		TidSet		universe;

		universe = bm25_universe(index, seg->dictstart,
								 seg->doclenstart == InvalidBlockNumber);
		result = tidset_andnot(universe, stack[0].set);
	}
	else
		result = stack[0].set;

	return result;
}

/*
 * bm25_fuzzy_terms -- collect the postings of every dictionary term within edit
 * distance k of `term`. ASCII terms use the Levenshtein automaton
 * (pg_fts_lev.c); other terms use PostgreSQL's character-aware matcher.
 * This is exact, so no heap recheck is needed. *out is a sorted TidSet.
 * Query terms longer than the automaton bound return false so the caller
 * uses the native dictionary matcher for the whole query term.
 */
static bool
bm25_fuzzy_terms(Relation index, const BM25SegMeta *seg,
				 const char *term, int termlen, int k, TidSet *out)
{
	FtsLevAut	aut;
	bool		query_ascii = true;
	int			qi;
	BlockNumber blk;
	ItemPointerData *tids;
	unsigned char nextkey[FTS_LEV_MAXQ + 2];

	/* per-matching-term sorted runs, merged (not sorted) at the end */
	ItemPointerData **runs = NULL;
	int		   *runlen = NULL;
	int			nruns = 0;
	int			runcap = 0;
	int64		total = 0;

	if (termlen > FTS_LEV_MAXQ)
		return false;			/* native dictionary fallback */

	for (qi = 0; qi < termlen; qi++)
		if ((unsigned char) term[qi] >= 0x80)
			query_ascii = false;

	aut.q = (const unsigned char *) term;
	aut.m = termlen;
	aut.k = k;

	/*
	 * Automaton-guided dictionary walk.  Terms are byte-sorted, so when a term
	 * dead-ends at prefix cand[0..deadlen), every term sharing that prefix is
	 * also a dead end -- we jump past them by seeking (via the per-page block
	 * index) to the smallest string greater than that prefix.  This turns an
	 * O(all terms) scan into roughly O(matching terms + boundaries), the effect
	 * an FST/DFA intersection gives.
	 */
	blk = seg->dictstart;
	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		PGAlignedBlock copy;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;
		bool		reseek = false;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		page = bm25_copy_page(buffer, &copy);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;
			int			deadlen;
			bool		match;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
			if (BM25_DICT_NOTERMS(de))
			{
				ptr += esize;
				continue;
			}

			{
				bool ascii = query_ascii;
				int j;

				for (j = 0; ascii && j < (int) de->termlen; j++)
					if ((unsigned char) de->term[j] >= 0x80)
						ascii = false;
				if (ascii && k < FTS_LEV_MAXQ)
					match = fts_lev_match_prefix(&aut,
						(const unsigned char *) de->term, de->termlen, &deadlen);
				else
				{
					/* An ASCII dead prefix cannot match any continuation, even
					 * Unicode. Non-ASCII prefixes need character-based matching;
					 * do not apply byte-prefix skipping to them. Large k also
					 * bypasses the automaton's int16 rows and fixed seek buffer. */
					match = varstr_levenshtein_less_equal(term, termlen, de->term,
						de->termlen, 1, 1, 1, k, true) <= k;
					deadlen = de->termlen;
				}
			}

			if (match)
			{
				BM25Posting *post;
				int			np = bm25_decode_term(index, de->firstposting,
												  de->firstoffset, de->df,
												  &post, NULL, false, NULL, true,
												  seg->doclenstart == InvalidBlockNumber);

				/* keep this term's docid-sorted TIDs as a run for k-way merge */
				if (np > 0)
				{
					/* One term's posting TIDs; np is the term's df, which a common
					 * term pushes to corpus scale, past MaxAllocSize. */
					ItemPointerData *run = FTS_ALLOC_MAYBE_HUGE((Size) np * sizeof(ItemPointerData));
					int			i;

					for (i = 0; i < np; i++)
						run[i] = post[i].tid;
					if (nruns >= runcap)
					{
						runcap = Max(runcap * 2, 16);
						runs = runs ? repalloc(runs, runcap * sizeof(ItemPointerData *))	/* alloc-ok: runcap counts OR operands (query size), not matches */
							: palloc(runcap * sizeof(ItemPointerData *));	/* alloc-ok: runcap counts OR operands (query size), not matches */
						runlen = runlen ? repalloc(runlen, runcap * sizeof(int))	/* alloc-ok: runcap counts OR operands (query size), not matches */
							: palloc(runcap * sizeof(int));	/* alloc-ok: runcap counts OR operands (query size), not matches */
					}
					runs[nruns] = run;
					runlen[nruns] = np;
					nruns++;
					total += np;
				}
				pfree(post);
				ptr += esize;
				continue;
			}

			/*
			 * Dead end at cand[0..deadlen).  The next term that could match is
			 * >= that prefix with its last byte incremented.  If that key is
			 * beyond the next dictionary entry, seek to it via the block index
			 * (jumping whole pages); otherwise just step to the next entry.
			 */
			/*
			 * Skip only on a GENUINE prefix death: the automaton exceeded k while
			 * still consuming the term (deadlen < termlen), so every term sharing
			 * cand[0..deadlen) is dead.  If deadlen == termlen the term was fully
			 * consumed without dying (it failed only on length or final accept),
			 * so LONGER terms with this prefix may still match -- must NOT skip.
			 */
			if (deadlen > 0 && deadlen < (int) de->termlen &&
				deadlen <= FTS_LEV_MAXQ)
			{
				int			kl = deadlen;

				memcpy(nextkey, de->term, kl);
				/* increment the last byte of the dead prefix; carry on 0xff */
				while (kl > 0 && nextkey[kl - 1] == 0xff)
					kl--;
				if (kl == 0)
				{
					/* prefix is all 0xff: nothing greater can match; done */
					goto done;
				}
				nextkey[kl - 1]++;

				/* is the very next entry already >= nextkey? then no gain */
				{
					char	   *nptr = ptr + esize;

					if (nptr < end && bm25_dict_entry_fits((BM25DictEntry *) nptr, end))
					{
						BM25DictEntry *nde = (BM25DictEntry *) nptr;
						int			cmplen = Min((int) nde->termlen, kl);
						int			c = memcmp(nde->term, nextkey, cmplen);

						if (c > 0 || (c == 0 && (int) nde->termlen >= kl))
						{
							ptr = nptr;		/* next entry is past the dead run */
							continue;
						}
					}
				}
				/* seek to the page holding nextkey; only jump if it advances to a
				 * LATER page (else keep scanning this page linearly -- avoids
				 * re-seeking onto the same/earlier page and looping) */
				{
					BlockNumber tgt = bm25_dict_seek(index, seg,
													 (const char *) nextkey, kl);

					if (tgt != InvalidBlockNumber && tgt != blk)
					{
						reseek = true;
						blk = tgt;
						break;
					}
				}
				/* target is on this same page: just step to the next entry */
				ptr += esize;
				continue;
			}
			ptr += esize;
		}
		if (reseek)
			continue;
		blk = next;
	}

done:
	/*
	 * k-way merge the per-term docid-sorted runs into one sorted, de-duplicated
	 * TID array.  Each posting list is already docid-ordered, so merging avoids
	 * the O(n log n) qsort over the whole (up to ~1.3M) union -- which a profiler
	 * showed was the dominant fuzzy-count cost (a 1.28M qsort with a
	 * function-pointer comparator is ~400ms) -- replacing it with O(n log k)
	 * and cheap inline comparisons.
	 */
	{
		int		   *pos;			/* current index into each run */
		int		   *heap;			/* min-heap of run indices by current head TID */
		int			hn = 0;
		int			nout = 0;
		int			r;

		tids = FTS_ALLOC_MAYBE_HUGE((Size) Max(total, 1) * sizeof(ItemPointerData));
		pos = palloc0(Max(nruns, 1) * sizeof(int));
		heap = palloc(Max(nruns, 1) * sizeof(int));

#define RUN_HEAD(ri) (&runs[(ri)][pos[(ri)]])
#define HEAP_LESS(x, y) (ItemPointerCompare(RUN_HEAD(heap[x]), RUN_HEAD(heap[y])) < 0)
		/* build the heap with each non-empty run's head */
		for (r = 0; r < nruns; r++)
		{
			if (runlen[r] > 0)
			{
				int			c = hn++;

				heap[c] = r;
				while (c > 0 && HEAP_LESS(c, (c - 1) / 2))
				{
					int			t = heap[c];

					heap[c] = heap[(c - 1) / 2];
					heap[(c - 1) / 2] = t;
					c = (c - 1) / 2;
				}
			}
		}
		while (hn > 0)
		{
			int			best = heap[0];
			int			c = 0;

			CHECK_FOR_INTERRUPTS();	/* per merged posting; no lock held (chain released above) */
			if (nout == 0 ||
				ItemPointerCompare(&tids[nout - 1], RUN_HEAD(best)) != 0)
				tids[nout++] = *RUN_HEAD(best);
			pos[best]++;
			if (pos[best] >= runlen[best])
			{
				heap[0] = heap[--hn];	/* drop exhausted run */
			}
			/* sift down heap[0] */
			for (;;)
			{
				int			l = 2 * c + 1,
							ri = 2 * c + 2,
							sm = c;

				if (hn == 0)
					break;
				if (l < hn && HEAP_LESS(l, sm))
					sm = l;
				if (ri < hn && HEAP_LESS(ri, sm))
					sm = ri;
				if (sm == c)
					break;
				{
					int			t = heap[c];

					heap[c] = heap[sm];
					heap[sm] = t;
					c = sm;
				}
			}
		}
#undef RUN_HEAD
#undef HEAP_LESS
		out->tids = tids;
		out->n = nout;
	}
	return true;
}

/* Build the universe: the set of DISTINCT TIDs present in any posting list of
 * the segment, BM25_DICT_NOTERMS included, for a query that is a negation as a
 * whole. */
static TidSet
bm25_universe(Relation index, BlockNumber dictstart, bool has_doclen_col)
{
	TidUnion	u = {{NULL, 0}, NULL, 0, 0};
	BlockNumber blk = dictstart;

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		PGAlignedBlock copy;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		page = bm25_copy_page(buffer, &copy);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;
			BM25Posting *post;
			int			np;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
			np = bm25_decode_term(index, de->firstposting,
								  de->firstoffset, de->df,
								  &post, NULL, false, NULL, true,
								  has_doclen_col);
			tidunion_add(&u, post, np);
			pfree(post);
			ptr += esize;
		}
		blk = next;
	}

	return tidunion_finish(&u);
}

IndexScanDesc
bm25_beginscan(Relation r, int nkeys, int norderbys)
{
	IndexScanDesc scan = RelationGetIndexScan(r, nkeys, norderbys);
	BM25ScanOpaque so = (BM25ScanOpaque) palloc0(sizeof(BM25ScanOpaqueData));

	so->owner = CurrentMemoryContext;
	so->cxt = AllocSetContextCreate(CurrentMemoryContext, "pg_fts scan",
									ALLOCSET_DEFAULT_SIZES);
	so->query = NULL;
	so->queryValid = false;
	so->keysRecheck = false;
	so->orderNull = false;
	so->orderQuery = NULL;
	so->orderInit = false;
	so->ordered = NULL;
	so->nordered = 0;
	so->ordpos = 0;
	so->plainInit = false;
	so->plainTids = NULL;
	so->nplain = 0;
	so->plainpos = 0;
	so->plainRecheck = false;
	scan->opaque = so;
	/* the AM owns allocation of the order-by result arrays */
	if (norderbys > 0)
	{
		scan->xs_orderbyvals = palloc0(sizeof(Datum) * norderbys);
		scan->xs_orderbynulls = palloc(sizeof(bool) * norderbys);
	}
	return scan;
}

void
bm25_rescan(IndexScanDesc scan, ScanKey scankey, int nscankeys,
			ScanKey orderbys, int norderbys)
{
	BM25ScanOpaque so = (BM25ScanOpaque) scan->opaque;
	int			i;
	bool		nullkey = false;
	FtsQuery	where = NULL;
	MemoryContext old;

	if (scankey && scan->numberOfKeys > 0)
		memmove(scan->keyData, scankey,
				scan->numberOfKeys * sizeof(ScanKeyData));
	if (orderbys && scan->numberOfOrderBys > 0)
		memmove(scan->orderByData, orderbys,
				scan->numberOfOrderBys * sizeof(ScanKeyData));

	MemoryContextReset(so->cxt);
	so->plainItup = NULL;
	/* where float8 is passed by reference core frees the previous distance, which
	 * the reset has just freed */
	if (scan->numberOfOrderBys > 0)
		memset(scan->xs_orderbynulls, true, sizeof(bool) * scan->numberOfOrderBys);
	so->orderInit = false;
	so->ordered = NULL;
	so->nordered = 0;
	so->ordpos = 0;
	so->orderMore = false;
	so->emitted.tids = NULL;
	so->emitted.n = 0;
	so->plainInit = false;
	so->plainTids = NULL;
	so->nplain = 0;
	so->plainpos = 0;
	so->plainRecheck = false;

	/*
	 * Which query to evaluate (1.12.1; GitHub #9, #10, and a NULL-argument
	 * crash).  Until 1.12.1 this took keyData[0], replaced it with the ORDER BY
	 * argument for an ordering scan, and reported no recheck: a second WHERE
	 * key was never applied (#10), a WHERE query different from the ORDER BY
	 * query was replaced by it (#9), and a NULL argument was dereferenced (a
	 * prepared `ORDER BY d <=> $1` with $1 = NULL crashed the backend).
	 *
	 *  - Any NULL WHERE key: no rows (`@@@` is strict), as GiST/SP-GiST.
	 *  - One WHERE key and no ORDER BY, or an ORDER BY query equal to the
	 *    WHERE query (the normal ranked form): unchanged -- one query, exact,
	 *    no recheck.
	 *  - More than one WHERE key: evaluate keyData[0] and set keysRecheck; the
	 *    executor then applies every original WHERE qual to each returned row
	 *    (nodeIndexscan.c applies indexqualorig when xs_recheck is set,
	 *    ordering scans included).
	 *  - ORDER BY query different from the WHERE query: the scan must return
	 *    EVERY row passing WHERE, in ORDER BY distance; the ORDER BY query
	 *    alone does not reach rows it does not match.  orderQuery is set and
	 *    the ordering scan takes bm25_order_split (exhaustive over the WHERE
	 *    match set, scored by the ORDER BY query).
	 *  - NULL ORDER BY argument: every distance is NULL; the WHERE rows are
	 *    returned with NULL distances, as GiST does.
	 */
	/* bm25_costestimate prices such a scan out; never answer it wrongly */
	if (scan->numberOfOrderBys > 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("an fts index scan cannot order by more than one <=> expression"),
				 errhint("Leave enable_seqscan, enable_bitmapscan or enable_sort on for this query.")));

	so->queryValid = false;
	so->keysRecheck = false;
	so->orderNull = false;
	so->orderQuery = NULL;
	so->query = NULL;

	for (i = 0; i < scan->numberOfKeys; i++)
		if (scan->keyData[i].sk_flags & SK_ISNULL)
			nullkey = true;
	if (nullkey)
		return;
	old = MemoryContextSwitchTo(so->cxt);	/* for the detoasted keys */
	if (scan->numberOfKeys >= 1)
		where = DatumGetFtsQuery(scan->keyData[0].sk_argument);
	if (scan->numberOfKeys > 1)
		so->keysRecheck = true;
	so->query = where;
	if (scan->numberOfOrderBys >= 1)
	{
		if (scan->orderByData[0].sk_flags & SK_ISNULL)
			so->orderNull = true;
		else
		{
			FtsQuery	ord = DatumGetFtsQuery(scan->orderByData[0].sk_argument);

			if (where == NULL || fts_query_same(where, ord))
				so->query = ord;	/* the normal ranked form; ord carries the
									 * planner's LIMIT hint (flags) */
			else
				so->orderQuery = ord;
		}
		if (so->orderNull || so->orderQuery != NULL)
			so->keysRecheck = true;
	}
	MemoryContextSwitchTo(old);
	so->queryValid = (so->query != NULL);
}

/*
 * bm25_canreturn: whether the index can return a column value for an
 * index-only scan.  The bm25 index is NOT covering, so it cannot -- see the
 * body.
 */
bool
bm25_canreturn(Relation index, int attno)
{
	/*
	 * The bm25 index is NOT covering: it stores analyzed postings, not the
	 * original ftsdoc, so it cannot reproduce a column value.  Returning true
	 * caused an index-only scan that SELECTs the indexed column to yield NULLs
	 * (a placeholder tuple).  Return false so the planner never uses an
	 * index-only scan to fetch a real attribute.  (count(*)/EXISTS need no
	 * attribute but still include the @@@ restriction column in the IOS
	 * coverage check, so they run through a bitmap/plain index scan; our
	 * visibility-map-aware fts_count() is the explicit fast count.)
	 */
	return false;
}

/*
 * Fill scan->xs_itup with a cached all-NULL index tuple if the executor ever
 * requests one for an index-only scan (xs_want_itup).  Currently inactive:
 * bm25_canreturn() returns false, so the planner never chooses an index-only
 * scan and xs_want_itup is never set -- this is a guarded no-op kept so the
 * gettuple paths remain correct if a covering capability is ever added.
 */
static inline void
bm25_set_itup(IndexScanDesc scan, BM25ScanOpaque so)
{
	if (!scan->xs_want_itup)
		return;
	if (so->plainItup == NULL)
	{
		TupleDesc	td = RelationGetDescr(scan->indexRelation);
		Datum	   *values = palloc0(sizeof(Datum) * td->natts);
		bool	   *isnull = palloc(sizeof(bool) * td->natts);
		int			a;

		for (a = 0; a < td->natts; a++)
			isnull[a] = true;
		so->plainItup = index_form_tuple(td, values, isnull);
		so->plainItupDesc = td;
		pfree(values);
		pfree(isnull);
	}
	scan->xs_itup = so->plainItup;
	scan->xs_itupdesc = so->plainItupDesc;
}

/*
 * bm25_order_split (1.12.1): every visible row matching `where`, as distances
 * ascending under `order` (NULL order: in TID order, distances unused).
 *
 * The rows are the exact WHERE set (bm25_collect_matches + heap recheck, the
 * set fts_count counts); each is scored from its heap ftsdoc with the index's
 * own BM25: N and avgdl from the metapage, idf from the global df of each
 * ORDER BY term, and the document length the index scores with (quantized on
 * a v4 sidecar segment), so a row's distance equals what an equal WHERE/ORDER
 * BY scan reports for it.  Rows ORDER BY does not reach score 0 (distance 1),
 * as `d <=> q` does on the heap.  Cost is O(|WHERE set|) heap fetches; this
 * query shape returned wrong rows before 1.12.1 (GitHub #9).
 */
static uint32 bm25_lookup_df(Relation index, const BM25SegMeta *seg,
							 const char *term, int termlen);
static uint64 *bm25_rank_df(Relation index, const BM25MetaPageData *meta,
							const char **terms, const int *lens, int nterms,
							BM25DoclenDirCache *dir);
static bool bm25_lookup_dict(Relation index, const BM25SegMeta *seg,
							 const char *term, int termlen,
							 uint32 *df, uint32 *max_tf, BlockNumber *firstposting,
							 uint32 *firstoffset, BM25DoclenDirCache *dc);

static bool fts_query_has_modifier(FtsQuery q);

/*
 * Does this index score documents by their rounded length?  A sidecar segment
 * stores only that, so if there is one, every length is rounded: a document must
 * not change its score when a merge moves it to another kind of segment.
 */
static bool
bm25_scores_rounded(const BM25MetaPageData *meta)
{
	uint32		s;

	for (s = 0; s < meta->nsegments; s++)
		if (meta->segs[s].doclenstart != InvalidBlockNumber)
			return true;
	return false;
}

static int
cmp_scored_dist(const void *a, const void *b)
{
	const ScoredTid *x = (const ScoredTid *) a,
			   *y = (const ScoredTid *) b;

	if (x->score != y->score)
		return x->score < y->score ? -1 : 1;
	return ItemPointerCompare((ItemPointer) &x->tid, (ItemPointer) &y->tid);
}

/*
 * Open an index to read its statistics; NULL if it is gone.
 *
 * It can belong to a table that the statement has not locked, such as another
 * partition.  To wait there could deadlock: DDL holds that table and may go on to
 * one that the statement holds.  So give a short lock, such as that of a VACUUM
 * which truncates, a moment to go away, and then do without this index.  *waits
 * counts the milliseconds waited, by one execution of a statement together.
 */
#define BM25_STATS_MAX_WAITS	10

static Relation
bm25_open_for_stats(Oid indexoid, int *waits)
{
	Oid			heapid = IndexGetRelation(indexoid, true);
	Relation	index;

	if (!OidIsValid(heapid))
		return NULL;
	if (CheckRelationOidLockedByMe(heapid, AccessShareLock, true))
		return try_index_open(indexoid, AccessShareLock);
	while (!ConditionalLockRelationOid(indexoid, AccessShareLock))
	{
		if (*waits >= BM25_STATS_MAX_WAITS)
			return NULL;
		(*waits)++;
		CHECK_FOR_INTERRUPTS();
		pg_usleep(1000L);
	}
	index = try_index_open(indexoid, NoLock);
	if (index == NULL)
		UnlockRelationOid(indexoid, AccessShareLock);
	return index;
}

/*
 * Does an fts index of the table over this document (a column, or an expression)
 * round lengths?  A scan may use that one, and must give the same distances.
 * Statistics are read for tables that the query has not locked, so this takes no
 * lock on the table and only one at a time on indexes: DDL locks the table first
 * and then its indexes.
 */
static bool
bm25_table_rounds(Oid heapid, Oid am, AttrNumber att, List *exprs, int *waits)
{
	Relation	pgindex = table_open(IndexRelationId, AccessShareLock);
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tup;
	List	   *indexes = NIL;
	ListCell   *lc;
	bool		result = false;

	ScanKeyInit(&key, Anum_pg_index_indrelid, BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(heapid));
	scan = systable_beginscan(pgindex, IndexIndrelidIndexId, true, NULL, 1, &key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_index form = (Form_pg_index) GETSTRUCT(tup);

		if (form->indisvalid && form->indkey.values[0] == att)
			indexes = lappend_oid(indexes, form->indexrelid);
	}
	systable_endscan(scan);
	table_close(pgindex, AccessShareLock);

	foreach(lc, indexes)
	{
		Relation	index = result ? NULL : bm25_open_for_stats(lfirst_oid(lc), waits);
		BM25MetaPageData meta;

		if (index == NULL)
			continue;			/* dropped meanwhile, or not needed any more */
		if (index->rd_rel->relam == am &&
			equal(RelationGetIndexExpressions(index), exprs))
		{
			bm25_read_meta(index, &meta);
			result = bm25_scores_rounded(&meta);
		}
		index_close(index, AccessShareLock);
	}
	list_free(indexes);
	return result;
}

/*
 * Load what scoring `q` needs: average length and one idf per term.  Over several
 * indexes, or the partitions of a partitioned one, these are totals, so that
 * distances from all of them can be compared.  Allocates in the current context;
 * the result points into q.  False if none of the indexes is left.
 */
static bool
bm25_rank_stats(List *indexes, FtsQuery q, FtsRankStats *rs, int *waits)
{
	List	   *leaves = NIL;
	double		ndocs = 0.0;
	double		sumdoclen = 0.0;
	uint64	   *df;
	bool		found = false;
	ListCell   *lc;
	int			t;

	foreach(lc, indexes)
		if (get_rel_relkind(lfirst_oid(lc)) == RELKIND_PARTITIONED_INDEX)
			leaves = list_concat_unique_oid(leaves,
											find_all_inheritors(lfirst_oid(lc), NoLock, NULL));
		else
			leaves = list_append_unique_oid(leaves, lfirst_oid(lc));

	rs->nterms = fts_query_terms(q, &rs->terms, &rs->lens);
	rs->quantize = false;
	df = (uint64 *) palloc0(Max(rs->nterms, 1) * sizeof(uint64));	/* alloc-ok: query terms */
	foreach(lc, leaves)
	{
		Relation	leaf;
		BM25MetaPageData meta;
		uint64	   *leafdf;
		Oid			heapid;
		Oid			am;
		AttrNumber	att;
		List	   *exprs;

		CHECK_FOR_INTERRUPTS();
		if (get_rel_relkind(lfirst_oid(lc)) != RELKIND_INDEX)
			continue;			/* a partitioned index, or dropped meanwhile */
		leaf = bm25_open_for_stats(lfirst_oid(lc), waits);
		if (leaf == NULL)
			continue;
		/* again if the segments' pages were reused while they were read */
		for (;;)
		{
			uint64		reuses = bm25_forced_reuses;

			CHECK_FOR_INTERRUPTS();
			bm25_read_meta(leaf, &meta);
			/* a cache for each of many indexes would cost more than it saves */
			leafdf = bm25_rank_df(leaf, &meta, rs->terms, rs->lens, rs->nterms,
								  list_length(leaves) == 1 ? bm25_doclendir_cache(leaf, &meta) : NULL);
			if (!bm25_scan_is_stale(leaf, meta.generation, reuses))
				break;
			pfree(leafdf);
		}
		found = true;
		ndocs += meta.ndocs;
		sumdoclen += meta.sumdoclen;
		for (t = 0; t < rs->nterms; t++)
			df[t] += leafdf[t];
		pfree(leafdf);
		rs->quantize |= bm25_scores_rounded(&meta);
		heapid = leaf->rd_index->indrelid;
		am = leaf->rd_rel->relam;
		att = leaf->rd_index->indkey.values[0];
		exprs = RelationGetIndexExpressions(leaf);
		index_close(leaf, AccessShareLock);
		/* not the default, or nothing flushed yet; an empty index scores nothing */
		if (!rs->quantize && (meta.nsegments > 0 || meta.npending > 0))
			rs->quantize = bm25_table_rounds(heapid, am, att, exprs, waits);
	}
	rs->idf = (double *) palloc0(Max(rs->nterms, 1) * sizeof(double));	/* alloc-ok: query terms */
	/* a term the index does not have counts as being in one document: the
	 * document scored can be newer than the statistics */
	for (t = 0; t < rs->nterms; t++)
		rs->idf[t] = bm25_index_idf(Max(ndocs, 1.0), (double) df[t]);
	pfree(df);
	rs->avgdl = ndocs > 0 && sumdoclen > 0 ? sumdoclen / ndocs : 1.0;	/* as fts_bm25_score */
	/* as the scan does: bm25_topk_exact scores the length in the document */
	if (fts_query_has_modifier(q))
		rs->quantize = false;
	return found;
}

/* The same for the indexes attached to q (fts_query_bind). */
bool
bm25_rank_stats_attached(FtsQuery q, FtsRankStats *rs, int *waits)
{
	return bm25_rank_stats(fts_query_attached(q), q, rs, waits);
}

double
bm25_rank_doc(const FtsRankStats *rs, FtsDoc doc)
{
	const double k1 = 1.2,
				b = 0.75;
	double		dl = rs->quantize
		? (double) fts_byte_to_doclen(fts_doclen_to_byte(doc->doclen))
		: (double) doc->doclen;
	double		score = 0.0;
	int			t;

	for (t = 0; t < rs->nterms; t++)
	{
		FtsTermEntry *e = fts_doc_lookup(doc, rs->terms[t], rs->lens[t]);

		if (e != NULL)
		{
			double		tf = (double) e->tf;

			score += rs->idf[t] * (k1 + 1.0) * tf /
				(tf + k1 * (1.0 - b) + k1 * b / rs->avgdl * dl);
		}
	}
	return score;
}

#define ST_SORT sort_scored_dist
#define ST_ELEMENT_TYPE ScoredTid
#define ST_COMPARE(a, b) cmp_scored_dist(a, b)
#define ST_SCOPE static
#define ST_CHECK_FOR_INTERRUPTS
#define ST_DEFINE
#include "lib/sort_template.h"

static int
bm25_order_split(Relation index, FtsQuery where, const FtsRankStats *rs,
				 ScoredTid **out)
{
	TidSet		matches;
	bool		recheck;
	Relation	heap;
	IndexInfo  *indexInfo;
	EState	   *estate;
	ExprContext *econtext;
	TupleTableSlot *slot;
	IndexFetchTableData *fetch;
	Snapshot	snap = GetActiveSnapshot();
	ScoredTid  *res;
	int			i,
				n = 0;

	*out = NULL;
	bm25_collect_matches(index, where, &matches, &recheck);
	if (matches.n == 0)
		return 0;

	res = (ScoredTid *) FTS_ALLOC_MAYBE_HUGE((Size) matches.n * sizeof(ScoredTid));
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	indexInfo = BuildIndexInfo(index);
	estate = CreateExecutorState();
	econtext = GetPerTupleExprContext(estate);
	slot = table_slot_create(heap, NULL);
	econtext->ecxt_scantuple = slot;
#if PG_VERSION_NUM >= 190000
	fetch = table_index_fetch_begin(heap, SO_NONE);
#else
	fetch = table_index_fetch_begin(heap);
#endif
	for (i = 0; i < matches.n; i++)
	{
		ItemPointerData tid = matches.tids[i];
		bool		call_again = false;
		bool		all_dead = false;
		Datum		values[INDEX_MAX_KEYS];
		bool		isnull[INDEX_MAX_KEYS];

		CHECK_FOR_INTERRUPTS();	/* per row; no index buffer lock held */
		ExecClearTuple(slot);
		if (table_index_fetch_tuple(fetch, &tid, snap, slot, &call_again, &all_dead))
		{
			/*
			 * Evaluate the index expression and detoast in the per-tuple context
			 * so each candidate's ftsdoc is freed by the ResetExprContext below.
			 * FormIndexDatum otherwise allocates in estate's per-QUERY context
			 * (not reset until this scan ends), so scoring a large candidate set
			 * accumulated one ftsdoc per row and OOMed under concurrency (the
			 * same leak as bm25_recheck_exact; ROADMAP I37).  Scalars written to
			 * the pre-allocated res[] are unaffected by the context switch.
			 */
			MemoryContext oldctx = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));

			FormIndexDatum(indexInfo, slot, estate, values, isnull);
			if (!isnull[0])
			{
				FtsDoc		doc = (FtsDoc) PG_DETOAST_DATUM(values[0]);

				if (!recheck || fts_doc_matches(doc, where))
				{
					/* not `tid`: the fetch moved it to the visible HOT member, and
					 * the executor can only follow a chain from its root */
					res[n].tid = matches.tids[i];
					res[n].score = rs == NULL ? 1.0 : 1.0 / (1.0 + bm25_rank_doc(rs, doc));
					n++;
				}
			}
			MemoryContextSwitchTo(oldctx);
		}
		ResetExprContext(econtext);
		if ((i & 0x3FFF) == 0x3FFF)
			bm25_release_freed_memory();
	}
	table_index_fetch_end(fetch);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	table_close(heap, AccessShareLock);
	pfree(matches.tids);
	if (rs != NULL && n > 1)
		sort_scored_dist(res, n);
	*out = res;
	return n;
}

/*
 * The statistics an ordering scan ranks with: those of the indexes the planner
 * attached to the query, which can be more than this one, else its own.  Asked for
 * again for each batch, which finds them loaded.
 */
static const FtsRankStats *
bm25_scan_stats(Relation index, BM25ScanOpaque so, FtsQuery q)
{
	const FtsRankStats *rs = NULL;

	if (fts_query_is_bound(q))
		rs = fts_shared_rank_stats(so->owner, q);
	if (rs == NULL)
	{
		Oid			own = RelationGetRelid(index);

		rs = fts_shared_rank_stats(so->owner, fts_query_bind(q, &own, 1));
	}
	return rs;
}

/*
 * Replace an ordering scan's exhausted batch with the next so->curk rows less
 * those already returned.  They are matched by TID, not by position: a batch is
 * ranked with the statistics of the moment, and documents added since the last
 * one, even if this snapshot cannot see them, can reorder the rest.
 */
static void
bm25_next_batch(Relation index, BM25ScanOpaque so)
{
	int			i,
				n,
				keep = 0;

	if (so->nordered > 0)
	{
		TidSet		done,
					all;

		done.tids = (ItemPointerData *) FTS_ALLOC_MAYBE_HUGE((Size) so->nordered * sizeof(ItemPointerData));
		done.n = so->nordered;
		for (i = 0; i < so->nordered; i++)
			done.tids[i] = so->ordered[i].tid;
		tidset_sort_uniq(&done);
		all = tidset_or(so->emitted, done);
		pfree(done.tids);
		if (so->emitted.tids)
			pfree(so->emitted.tids);
		so->emitted = all;
	}
	if (so->ordered)
		pfree(so->ordered);
	so->ordered = NULL;

	n = bm25_topk_visible(index, so->query, bm25_scan_stats(index, so, so->query),
						  so->curk, true, &so->ordered);
	so->orderMore = (n == so->curk);
	if (so->emitted.n > 0)
	{
		uint32		steps = 0;

		for (i = 0; i < n; i++)
		{
			ItemPointerData *tid = &so->ordered[i].tid;
			int			at = tidset_gallop(so->emitted.tids, so->emitted.n, 0, tid);

			TIDSET_CHECK_INTERRUPTS(steps);
			if (at >= so->emitted.n || !ItemPointerEquals(&so->emitted.tids[at], tid))
				so->ordered[keep++] = so->ordered[i];
		}
		n = keep;
	}
	so->nordered = n;
	so->ordpos = 0;
}

/*
 * bm25_gettuple: ordering scan for ORDER BY (ftsdoc <=> ftsquery) LIMIT k.
 * On the first call it computes the block-max WAND top-k (visibility-filtered)
 * into scan state, then returns tuples one per call in ascending distance
 * (descending relevance), setting xs_orderbyvals so the executor can honor the
 * ORDER BY without a sort.  Only forward scans are supported.
 */
static bool
bm25_gettuple_internal(IndexScanDesc scan, ScanDirection dir)
{
	BM25ScanOpaque so = (BM25ScanOpaque) scan->opaque;

	if (dir != ForwardScanDirection)
		elog(ERROR, "bm25: only forward ordering scans are supported");

	if (!so->queryValid || so->query == NULL)
		return false;

	/*
	 * Plain scan (no ORDER BY <=>): stream the matching TIDs in heap order for
	 * a plain Index Scan.  (The common @@@ path is the bitmap scan via
	 * amgetbitmap; this amgettuple path serves a plain index scan when the
	 * planner chooses one, e.g. with bitmap scans disabled.)  The matches come
	 * from the same evaluator, so results are identical; the executor applies
	 * MVCC visibility on the heap fetch.
	 */
	if (scan->numberOfOrderBys == 0)
	{
		if (!so->plainInit)
		{
			TidSet		m;

			pgstat_count_index_scan(scan->indexRelation);
			bm25_collect_matches(scan->indexRelation, so->query, &m, &so->plainRecheck);
			so->plainTids = m.tids;
			so->nplain = m.n;
			so->plainpos = 0;
			so->plainInit = true;
		}
		if (so->plainpos >= so->nplain)
			return false;
		scan->xs_heaptid = so->plainTids[so->plainpos++];
		scan->xs_recheck = so->plainRecheck || so->keysRecheck;
		bm25_set_itup(scan, so);
		return true;
	}

	if (!so->orderInit && (so->orderNull || so->orderQuery != NULL))
	{
		/* 1.12.1: the WHERE set, ordered by the ORDER BY query (or unordered
		 * with NULL distances); exhaustive, see bm25_rescan */
		pgstat_count_index_scan(scan->indexRelation);
		so->nordered = bm25_order_split(scan->indexRelation, so->query,
										so->orderNull ? NULL :
										bm25_scan_stats(scan->indexRelation, so, so->orderQuery),
										&so->ordered);
		so->curk = so->nordered;
		so->maxhits = (double) so->nordered;
		so->ordpos = 0;
		so->orderInit = true;
	}

	if (!so->orderInit)
	{
		/*
		 * Adaptive-k WAND: start small so a small LIMIT (the common first page)
		 * does minimal work -- WAND prunes hard for small k -- and grow on
		 * demand.  The top-k engine over-fetches (wantk = k*4) for MVCC, and we
		 * KEEP all those extra ranked candidates (see bm25_topk_visible), so a
		 * page-sized LIMIT is usually served from the first pass without a
		 * recompute.  Growth is capped at the query's provable max hits so we
		 * never recompute past the actual result size.
		 */
		pgstat_count_index_scan(scan->indexRelation);
		so->maxhits = bm25_query_maxhits(scan->indexRelation, so->query);
		/*
		 * Start k at a full first page (100).  Measured trade: vs k=64 this costs
		 * the top-10 case ~1ms, but serves the entire LIMIT 11..100 range in ONE
		 * WAND pass instead of a pass-then-recompute (which for a common-term
		 * query is ~35ms vs ~12ms) -- a net reduction for typical "first page of
		 * results" pagination.  Beyond 100, grow x4 (capped).
		 *
		 * 1.9.0: when the planner hook attached the query's LIMIT(+OFFSET) to the
		 * ORDER BY Const (FtsQueryData.flags), start at exactly that k.  A deep k
		 * keeps WAND's threshold low enough that no block can be skipped; the
		 * hinted k is what lets block-max WAND prune.  Growth below is unchanged,
		 * so pulling past the hint still returns every row in exact order.
		 */
		so->curk = so->query->flags > 0 ? (int) so->query->flags : 100;
		if ((double) so->curk > so->maxhits)
			so->curk = Max((int) so->maxhits, 1);
		bm25_next_batch(scan->indexRelation, so);
		so->orderInit = true;
	}

	/*
	 * Batch exhausted but it was full: the executor wants more than we
	 * materialized.  Grow k and recompute, skipping the rows already returned.
	 * (WAND is a batch top-k; this bounds work to demand without a full
	 * resumable-cursor rewrite.)
	 */
	if (so->ordpos >= so->nordered && so->orderMore)
	{
		/*
		 * Grow k for deeper scrolling.  The ONLY correct stop is the query's
		 * provable max hits: an ORDER BY <=> index scan is an amcanorderbyop
		 * (KNN) scan and MUST be able to return EVERY matching tuple in score
		 * order -- the executor's LIMIT bounds how many are actually pulled, so
		 * the access method must not impose its own ceiling (doing so silently
		 * truncated a query matching more than the ceiling to that ceiling; see
		 * the "orderby distance scan undercounts" report).  Grow x4 until every
		 * possible match is materialized.  A broad query with a large (or no)
		 * LIMIT is inherently expensive here, but correctness wins: a small-LIMIT
		 * page is still served cheaply from the first pass (WAND prunes hard for
		 * small k); only an explicit deep/unbounded scan pays for the deep pass.
		 */
		if ((double) so->curk >= so->maxhits)
			return false;		/* already have every possible match */
		so->curk = (int) Min((double) so->curk * 4, Min(so->maxhits, (double) PG_INT32_MAX));
		bm25_next_batch(scan->indexRelation, so);
	}

	if (so->ordpos >= so->nordered)
		return false;

	scan->xs_heaptid = so->ordered[so->ordpos].tid;
	scan->xs_recheck = so->keysRecheck;	/* score is exact; quals per bm25_rescan */
	bm25_set_itup(scan, so);
	if (scan->numberOfOrderBys > 0)
	{
		IndexOrderByDistance dist;
		Oid			typ = FLOAT8OID;

		dist.value = so->ordered[so->ordpos].score;
		dist.isnull = so->orderNull;
		index_store_float8_orderby_distances(scan, &typ, &dist, false);
		/* the planner may have replaced the target-list copy of this same
		 * <=> expression with fts_current_distance(); see pg_fts_customscan.c */
		fts_current_distance_value = dist.value;
		fts_current_distance_isnull = dist.isnull;
	}
	so->ordpos++;
	return true;
}

bool
bm25_gettuple(IndexScanDesc scan, ScanDirection dir)
{
	MemoryContext old = MemoryContextSwitchTo(((BM25ScanOpaque) scan->opaque)->cxt);
	bool		found = bm25_gettuple_internal(scan, dir);

	MemoryContextSwitchTo(old);
	return found;
}

/*
 * ------------------- positional phrase evaluation (from postings) -------------
 *
 * When the index is built WITH (positions=on), a phrase/NEAR query can be
 * answered DIRECTLY from the posting lists -- no heap access, no recheck.  We
 * intersect the phrase's terms on docid (cheap and selective), then verify
 * adjacency per surviving docid using the stored token positions via the shared
 * fts_phrase_step_pos() -- the exact adjacency logic the heap recheck uses, so
 * the result is identical.  need_recheck is then false and the recheck cliff is
 * gone.
 *
 * "Identical" is verified, not assumed: on a corpus where only a third of rows
 * have the phrase adjacent, seq scan (heap matcher), index scan with
 * positions=off (heap recheck) and index scan with positions=on (this path) all
 * return the same count, matching a regex ground truth (2026-09-08; see
 * CHANGELOG 1.6.0).  The recheck fallback is also
 * genuinely correct rather than merely slower, as of the 1.6.0 fix that made an
 * UNVERIFIABLE phrase return false instead of degrading to a conjunction.
 *
 * This fast path handles a PURE PHRASE CHAIN: an RPN of plain (non prefix/
 * fuzzy/regex) term operands combined only by FTS_OP_PHRASE -- i.e. the shape
 * to_ftsquery produces for "a b c" and NEAR(a b c, k).  Anything mixing phrase
 * with boolean AND/OR/NOT, or a phrase term that is a prefix/fuzzy/regex, is
 * left to the existing AND + recheck path (still correct, just slower).
 * A single two-term WITHIN also uses this path, checking both word orders.
 */

/* one term's postings decoded with positions, docid-sorted */
typedef struct PosPosting
{
	uint64		docid;
	uint32	   *pos;			/* tf ascending positions (into an arena), or
								 * NULL when the posting's block stored none */
	int			npos;
}			PosPosting;

typedef struct PosTermList
{
	PosPosting *posts;
	int			nposts;
	bool		complete;		/* every posting has its positions */
	BM25Posting *raw;			/* decoder output (owns tids/pos slots) */
	uint32	   *arena;			/* positions arena to free */
}			PosTermList;

/*
 * Recognize a pure, left-deep PHRASE chain, a two-term WITHIN, or one of the
 * two three-term shapes (A OR B) WITHIN C / C WITHIN (A OR B).  All VALs must
 * be plain terms.  The OR shapes use C as the posting-list driver; *or_anchor
 * is its position in termidx (otherwise -1).  Other shapes use heap recheck.
 */
static bool
bm25_phrase_chain(FtsQuery q, int *termidx, uint32 *stepdist, bool *stepexact,
                  int *nterms,
				  int *or_anchor)
{
	int			nt = 0;
	uint32		i;
	int			stack = 0;

	*or_anchor = -1;

	if (q->nitems < 3)
		return false;			/* need at least v v PHRASE */
	if (q->nitems == 5 && q->items[4].type == FTS_QI_OPR &&
		q->items[4].op == FTS_OP_WITHIN)
	{
		int			or_idx = (q->items[2].type == FTS_QI_OPR &&
						  q->items[2].op == FTS_OP_OR) ? 2 : 3;
		int			val_idx[3] = {0, 1, or_idx == 2 ? 3 : 2};

		if (q->items[or_idx].type == FTS_QI_OPR &&
			q->items[or_idx].op == FTS_OP_OR)
		{
			for (i = 0; i < 3; i++)
			{
				FtsQueryItem *it = &q->items[val_idx[i]];

				if (it->type != FTS_QI_VAL ||
					(it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX)))
					return false;
				termidx[i] = val_idx[i];
			}
			stepdist[0] = q->items[4].distance;
			*nterms = 3;
			*or_anchor = or_idx == 2 ? 2 : 0;
			return true;
		}
	}

	{
		bool all_exact = true;
		int ends[FTS_QUERY_MAX_PHRASE_TERMS];

		for (i = 0; i < q->nitems; i++)
			if (q->items[i].type == FTS_QI_OPR && q->items[i].op != FTS_OP_EXACT)
				all_exact = false;
		if (all_exact)
		{
			for (i = 0; i < q->nitems; i++)
			{
				FtsQueryItem *it = &q->items[i];

				if (it->type == FTS_QI_VAL)
				{
					if (it->flags != 0 || nt >= FTS_QUERY_MAX_PHRASE_TERMS)
						return false;
					termidx[nt] = i;
					ends[stack++] = nt++;
				}
				else
				{
					int boundary = ends[stack - 2];

					stepdist[boundary] = it->distance;
					stepexact[boundary] = true;
					ends[stack - 2] = ends[stack - 1];
					stack--;
				}
			}
			*nterms = nt;
			return stack == 1 && nt >= 2;
		}
	}

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			if (it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX))
				return false;
			if (nt >= FTS_QUERY_MAX_PHRASE_TERMS)
				return false;
			/*
			 * Only the CANONICAL LEFT-DEEP chain (v1 v2 PHRASE v3 PHRASE ...)
			 * is safe here: it evaluates as phrase(phrase(v1,v2),v3), pairing
			 * consecutive terms -- which is what "a b c" emits and what this
			 * loop's left-to-right stepdist chaining computes.  NEAR(a b c,k)
			 * instead emits all terms first then the PHRASE ops (v1 v2 v3
			 * PHRASE PHRASE), which the recheck stack machine evaluates
			 * RIGHT-deep as phrase(v1,phrase(v2,v3)) -- a different match set.
			 * A VAL pushed while >=2 operands are already pending is that
			 * non-left-deep shape: bail to the (correct) recheck path.
			 */
			if (stack >= 2)
				return false;
			termidx[nt++] = (int) i;
			stack++;
		}
		else if (it->type == FTS_QI_OPR &&
				 (it->op == FTS_OP_PHRASE || it->op == FTS_OP_EXACT ||
				  (it->op == FTS_OP_WITHIN && q->nitems == 3 && i == 2)))
		{
			if (stack < 2)
				return false;
			/* step k joins term (nt-1) to its predecessor: record its distance */
			stepdist[nt - 2] = it->distance;
			stepexact[nt - 2] = it->op == FTS_OP_EXACT;
			stack--;			/* phrase collapses two operands to one */
		}
		else
			return false;		/* any boolean op / other operator: not pure */
	}
	*nterms = nt;
	return (stack == 1 && nt >= 2);
}

/*
 * Proximity combined in any way with AND / OR / NOT, over plain terms, can use
 * the span matcher (bm25_span_eval_seg).  A prefix, fuzzy, regex or
 * weight-restricted term cannot: the postings hold neither its expansions'
 * positions nor zone labels.
 */
static bool
bm25_span_query(FtsQuery q)
{
	uint32		i;
	bool		has_proximity = false;

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			if (it->flags != 0)
				return false;
		}
		else if (it->op == FTS_OP_PHRASE || it->op == FTS_OP_WITHIN ||
				 it->op == FTS_OP_EXACT)
			has_proximity = true;
	}
	return has_proximity;
}

static int
cmp_pospost_docid(const void *a, const void *b)
{
	uint64		da = ((const PosPosting *) a)->docid;
	uint64		db = ((const PosPosting *) b)->docid;

	return (da < db) ? -1 : (da > db) ? 1 : 0;
}

/*
 * Look up one term in a segment and decode its postings WITH positions,
 * docid-sorted.  Returns false if the term is absent from the segment.  A
 * posting whose block dropped its positions (Sum(tf) overflowed a page) keeps
 * pos == NULL and clears out->complete: adjacency cannot be verified for that
 * document here, only by the heap recheck.
 */
static bool
bm25_lookup_term_pos(Relation index, const BM25SegMeta *seg,
					 const char *term, int termlen, PosTermList *out)
{
	BlockNumber blk = bm25_dict_seek(index, seg, term, termlen);
	bool		onlyone = (seg->dictindexstart != InvalidBlockNumber);

	out->posts = NULL;
	out->nposts = 0;
	out->complete = true;
	out->raw = NULL;
	out->arena = NULL;

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber firstposting = InvalidBlockNumber;
		uint32		firstoffset = 0;
		uint32		df = 0;
		bool		found = false;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);

			if (bm25_dict_entry_is(de, term, termlen))
			{
				firstposting = de->firstposting;
				firstoffset = de->firstoffset;
				df = de->df;
				found = true;
				break;
			}
			ptr += esize;
		}
		blk = BM25PageGetOpaque(page)->nextblk;
		UnlockReleaseBuffer(buffer);

		if (found)
		{
			BM25Posting *post;
			uint32	   *arena = NULL;
			int			np = bm25_decode_term(index, firstposting, firstoffset,
											  df, &post, NULL, true, &arena, false,
										  seg->doclenstart == InvalidBlockNumber);
			PosPosting *pp = (PosPosting *) FTS_ALLOC_MAYBE_HUGE((Size) Max(np, 1) * sizeof(PosPosting));
			int			k;

			for (k = 0; k < np; k++)
			{
				if (post[k].pos == NULL && post[k].tf > 0)
					out->complete = false;
				pp[k].docid = bm25_tid_to_docid(&post[k].tid);
				pp[k].pos = post[k].pos;
				pp[k].npos = (int) post[k].tf;
			}
			if (np > 1)
				qsort(pp, np, sizeof(PosPosting), cmp_pospost_docid);
			out->posts = pp;
			out->nposts = np;
			out->raw = post;
			out->arena = arena;
			return true;
		}
		if (onlyone)
			break;
	}
	return false;				/* term absent in this segment */
}

static void
bm25_free_posterm(PosTermList *pl)
{
	if (pl->posts)
		pfree(pl->posts);
	if (pl->raw)
		pfree(pl->raw);
	if (pl->arena)
		pfree(pl->arena);
	pl->posts = NULL;
	pl->raw = NULL;
	pl->arena = NULL;
	pl->nposts = 0;
}

/*
 * Find the PosPosting for docid (NULL if absent), for an ASCENDING sequence of
 * docids: gallop forward from *hint
 * (the previous hit or insertion point) instead of binary-searching the whole
 * list each time.  The phrase intersection drives docids in increasing order,
 * so this makes the per-term probe O(log gap) rather than O(log n) -- the
 * full-list binary search it replaced was ~18% of a positions=on ranked
 * phrase query (perf, 2026-10-01).  Requires docid >= the previous call's
 * docid; *hint only ever moves forward.
 */
static PosPosting *
bm25_pospost_find_fwd(PosTermList *pl, uint64 docid, int *hint)
{
	int			lo = *hint,
				step = 1,
				hi;

	if (lo >= pl->nposts)
		return NULL;
	/* gallop: find hi with posts[hi].docid >= docid */
	hi = lo;
	while (hi < pl->nposts && pl->posts[hi].docid < docid)
	{
		lo = hi + 1;
		hi += step;
		step <<= 1;
	}
	if (hi >= pl->nposts)
		hi = pl->nposts - 1;
	/* binary search in [lo, hi] for the first docid >= target */
	while (lo < hi)
	{
		int			mid = lo + (hi - lo) / 2;

		if (pl->posts[mid].docid < docid)
			lo = mid + 1;
		else
			hi = mid;
	}
	*hint = lo;
	if (lo < pl->nposts && pl->posts[lo].docid == docid)
		return &pl->posts[lo];
	return NULL;
}

/* append one TID to a growable array (NULL when empty) */
static void
bm25_tidbuf_push(ItemPointerData **tids, int *ntids, int *captids,
				 ItemPointerData tid)
{
	if (*ntids >= *captids)
	{
		if (*captids > PG_INT32_MAX / 2)
			tidset_too_large();
		*captids = Max(*captids * 2, 16);
		/* A candidate TID buffer (phrase/proximity path) can grow to match-set
		 * scale on a common term over a large corpus, past MaxAllocSize; use the
		 * huge-safe path, as the collect-path result arrays do. */
		*tids = *tids ? FTS_REALLOC_MAYBE_HUGE(*tids, (Size) *captids * sizeof(ItemPointerData)) :
			FTS_ALLOC_MAYBE_HUGE((Size) *captids * sizeof(ItemPointerData));
	}
	(*tids)[(*ntids)++] = tid;
}

/*
 * Evaluate a pure phrase chain positionally over one segment, appending exact
 * matches to *out (a growable TidSet-like buffer).  Returns true on success;
 * false means the span evaluator must decide the segment instead (a term
 * lacked positions, or one document's positions overflowed the buffer), and
 * the caller discards what this call appended.
 */
static bool
bm25_phrase_eval_seg(Relation index, const BM25SegMeta *seg, FtsQuery q,
					 const int *termidx, const uint32 *stepdist,
                     const bool *stepexact, int nterms,
					 int or_anchor,
					 ItemPointerData **tids, int *ntids, int *captids)
{
	PosTermList *tl = (PosTermList *) palloc0(nterms * sizeof(PosTermList));	/* alloc-ok: nterms = query term count */
	int			t;
	int			base = or_anchor;	/* OR: common term; phrase: smallest-df term */
	PosPosting *driver;
	int			di;
	bool		ok = true;
	uint32	   *acc = (uint32 *) palloc(BM25_PHRASE_POSBUF * sizeof(uint32));
	uint32	   *tmp = (uint32 *) palloc(BM25_PHRASE_POSBUF * sizeof(uint32));

	for (t = 0; t < nterms; t++)
	{
		FtsQueryItem *it = &q->items[termidx[t]];
		bool		found = bm25_lookup_term_pos(index, seg,
												 FTS_QUERY_ITEMTEXT(q, it),
												 it->termlen, &tl[t]);

		if (found && !tl[t].complete)
		{
			ok = false;			/* positions missing: the span evaluator decides */
			goto done;
		}
		if (!found && (or_anchor < 0 || t == or_anchor))
			goto done;			/* term absent: phrase cannot match this segment */
		if (or_anchor < 0 && (base < 0 || tl[t].nposts < tl[base].nposts))
			base = t;
	}

	/* For OR drive C; otherwise intersect from the smallest posting list. */
	driver = tl[base].posts;
	{
		int			fwd[FTS_QUERY_MAX_PHRASE_TERMS];

		memset(fwd, 0, sizeof(fwd));
	for (di = 0; di < tl[base].nposts; di++)
	{
		uint64		docid = driver[di].docid;
		PosPosting *pp[FTS_QUERY_MAX_PHRASE_TERMS];
		bool		allpresent = true;
		int			nacc;
		ItemPointerData tid;

		CHECK_FOR_INTERRUPTS();	/* per driver posting; posting lists in memory, no lock held */

		for (t = 0; t < nterms; t++)
		{
			pp[t] = (t == base) ? &driver[di] : bm25_pospost_find_fwd(&tl[t], docid, &fwd[t]);
			if (pp[t] == NULL && (or_anchor < 0 || t == or_anchor))
			{
				allpresent = false;
				break;
			}
		}
		if (!allpresent)
			continue;
		if (or_anchor >= 0)
		{
			nacc = 0;
			for (t = 0; t < nterms; t++)
			{
				if (pp[t] && pp[t]->npos > BM25_PHRASE_POSBUF)
				{
					ok = false;
					goto done;
				}
			}
			for (t = 0; t < nterms; t++)
			{
				if (t == or_anchor || pp[t] == NULL)
					continue;
				fts_phrase_step_pos(pp[t]->pos, pp[t]->npos,
								pp[or_anchor]->pos, pp[or_anchor]->npos,
								stepdist[0], false, tmp, &nacc);
				if (nacc == 0)
					fts_phrase_step_pos(pp[or_anchor]->pos, pp[or_anchor]->npos,
									pp[t]->pos, pp[t]->npos,
									stepdist[0], false, tmp, &nacc);
				if (nacc > 0)
					break;
			}
		}
		else
		{
			/* Chain phrase steps from the first term's positions. */
			if (pp[0]->npos > BM25_PHRASE_POSBUF)
			{
				ok = false;		/* pathological tf: bounded buffer */
				goto done;
			}
			memcpy(acc, pp[0]->pos, pp[0]->npos * sizeof(uint32));
			nacc = pp[0]->npos;
			for (t = 1; t < nterms && nacc > 0; t++)
			{
				int			nout = 0;

				if (pp[t]->npos > BM25_PHRASE_POSBUF)
				{
					ok = false;
					goto done;
				}
				fts_phrase_step_pos(acc, nacc, pp[t]->pos, pp[t]->npos,
									stepdist[t - 1], stepexact[t - 1], tmp, &nout);
				memcpy(acc, tmp, nout * sizeof(uint32));
				nacc = nout;
			}
			if (nacc == 0 && nterms == 2 && q->items[2].op == FTS_OP_WITHIN)
				fts_phrase_step_pos(pp[1]->pos, pp[1]->npos,
									pp[0]->pos, pp[0]->npos,
									stepdist[0], false, tmp, &nacc);
		}
		if (nacc > 0)
		{
			bm25_docid_to_tid(docid, &tid);
			bm25_tidbuf_push(tids, ntids, captids, tid);
		}
	}
	}							/* fwd[] scope */

done:
	for (t = 0; t < nterms; t++)
		bm25_free_posterm(&tl[t]);
	pfree(tl);
	pfree(acc);
	pfree(tmp);
	return ok;
}

/*
 * Decide compound proximity candidates from the stored positions, without
 * fetching heap tuples.  The candidates are bm25_eval_query's superset (a
 * proximity operand read as the AND of its terms, or as nothing under an odd
 * number of NOTs); the shared span matcher (fts_match_eval) then evaluates
 * the whole query for each one, so the index and the heap recheck agree by
 * construction.  Each distinct term is decoded once per segment.  A candidate
 * that a proximity operand cannot decide here -- its positions were not
 * stored, or they overflow the span bound -- is appended to utids for the heap
 * recheck; a term read only for its presence never needs positions.  Every
 * other candidate is decided, and the matches are appended to tids.  Both come
 * out in ascending TID order.
 */
static void
bm25_span_eval_seg(Relation index, const BM25SegMeta *seg, FtsQuery q,
				   ItemPointerData **tids, int *ntids, int *captids,
				   ItemPointerData **utids, int *nutids, int *caputids)
{
	MemoryContext segctx = AllocSetContextCreate(CurrentMemoryContext,
											  "pg_fts span segment", ALLOCSET_DEFAULT_SIZES);
	MemoryContext docctx;
	MemoryContext oldctx = MemoryContextSwitchTo(segctx);
	PosTermList *terms = palloc0((Size) q->nitems * sizeof(PosTermList));
	int		   *fwd = palloc0((Size) q->nitems * sizeof(int));	/* alloc-ok: query items */
	int		   *owner = palloc((Size) q->nitems * sizeof(int));	/* the VAL whose decode an equal VAL shares */
	bool	   *needpos = palloc((Size) Max(q->nitems, 1) * sizeof(bool));
	TidSet		candidates = bm25_eval_query(index, seg, q);
	uint32		i,
				j;
	int			ci;

	if (candidates.n == 0)
		goto done;
	fts_match_needpos(q, needpos);
	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type != FTS_QI_VAL)
			continue;
		owner[i] = (int) i;
		for (j = 0; j < i; j++)
			if (q->items[j].type == FTS_QI_VAL &&
				q->items[j].termlen == it->termlen &&
				memcmp(FTS_QUERY_ITEMTEXT(q, &q->items[j]),
					   FTS_QUERY_ITEMTEXT(q, it), it->termlen) == 0)
			{
				owner[i] = owner[j];
				break;
			}
		if (owner[i] == (int) i)
			(void) bm25_lookup_term_pos(index, seg, FTS_QUERY_ITEMTEXT(q, it),
										it->termlen, &terms[i]);
	}
	docctx = AllocSetContextCreate(segctx, "pg_fts span document",
									 ALLOCSET_SMALL_SIZES);
	MemoryContextSwitchTo(oldctx);

	for (ci = 0; ci < candidates.n; ci++)
	{
		uint64		docid = bm25_tid_to_docid(&candidates.tids[ci]);
		FtsMatchValue *values;
		bool		undecided = false;
		bool		matched = false;

		CHECK_FOR_INTERRUPTS();
		MemoryContextSwitchTo(docctx);
		values = palloc0((Size) q->nitems * sizeof(FtsMatchValue));
		for (i = 0; i < q->nitems; i++)
		{
			PosPosting *pp;
			int			k;

			if (q->items[i].type != FTS_QI_VAL)
				continue;
			/* candidates are TID-sorted, so docids ascend: gallop forward */
			pp = bm25_pospost_find_fwd(&terms[owner[i]], docid, &fwd[owner[i]]);
			if (pp == NULL)
				continue;
			values[i].present = true;
			if (!needpos[i])
				continue;
			if (pp->pos == NULL || pp->npos > BM25_PHRASE_POSBUF)
			{
				undecided = true;
				break;
			}
			values[i].nspans = pp->npos;
			values[i].spans = palloc((Size) Max(pp->npos, 1) * sizeof(FtsMatchSpan)); /* alloc-ok: npos <= BM25_PHRASE_POSBUF above */
			for (k = 0; k < pp->npos; k++)
				values[i].spans[k].start = values[i].spans[k].end =
					FTS_POS_ORD(pp->pos[k]);
		}
		if (!undecided)
			matched = fts_match_eval(q, values, BM25_PHRASE_POSBUF, &undecided);
		MemoryContextSwitchTo(oldctx);
		MemoryContextReset(docctx);
		if (undecided)
			bm25_tidbuf_push(utids, nutids, caputids, candidates.tids[ci]);
		else if (matched)
			bm25_tidbuf_push(tids, ntids, captids, candidates.tids[ci]);
	}
done:
	MemoryContextSwitchTo(oldctx);
	MemoryContextDelete(segctx);
}

/*
 * Per-scan evaluation state shared between bm25_collect_matches_split and the
 * per-segment evaluator it delegates to.  Bundled so the evaluator's signature
 * stays readable; every field is owned by bm25_collect_matches_split.
 */
typedef struct BM25CollectCtx
{
	FtsQuery	query;
	BM25Tombstones *seg_tombs;
	/* query classification (set once, read per segment) */
	bool		has_fuzzy_regex;
	bool		has_phrase;
	/* positional-phrase fast path */
	bool		use_pos_phrase;
	bool		use_pos_span;
	int		   *pterm;
	uint32	   *pstep;
	bool	   *pexact;
	int			npterm;
	int			or_anchor;
	ItemPointerData *ptids;		/* decided matches */
	int			nptids;
	int			captids;
	ItemPointerData *utids;		/* candidates only the heap recheck can decide */
	int			nutids;
	int			caputids;
	/* accumulators */
	TidSet		acc;
	bool		need_recheck;	/* acc as a whole needs the heap recheck */
} BM25CollectCtx;

/* drop segment s's tombstoned TIDs from tids[start..*n), which ascend */
static void
bm25_tidbuf_filter_seg(BM25Tombstones *t, uint32 s, ItemPointerData *tids,
					   int start, int *n)
{
	TidSet		part;

	if (*n <= start)
		return;
	part.tids = tids + start;
	part.n = *n - start;
	bm25_filter_tombstoned_seg(t, s, &part);
	*n = start + part.n;
}

/*
 * Estimate the transient memory (bytes) a positional phrase/NEAR decode would
 * take for one segment, to decide whether to use the positional fast path or
 * fall back to the bounded heap recheck (I37).  bm25_lookup_term_pos decodes,
 * for each phrase term, the term's full df-length posting list: a BM25Posting
 * array, a PosPosting array, and a position arena of roughly Sum(tf) uint32s.
 * We do not know Sum(tf) without decoding, so bound it by the term's df times
 * a small positions-per-document factor; the dominant and reliably-known term
 * is df itself.  Charge a fixed per-posting cost plus the position estimate.
 * Reads only the dictionary (bm25_lookup_df), never a posting list.
 */
static Size
bm25_phrase_pos_decode_estimate(Relation index, const BM25SegMeta *sg,
								const BM25CollectCtx *ctx)
{
	FtsQuery	q = ctx->query;
	Size		bytes = 0;
	int			t;

	/* per decoded posting: BM25Posting + PosPosting + a small positions arena.
	 * sizeof(BM25Posting)+sizeof(PosPosting) is ~40-56 B; add ~8 positions x 4 B
	 * as a conservative average.  The constant need not be exact -- it only sets
	 * where a common-word phrase trips the budget. */
	const Size	per_posting = sizeof(BM25Posting) + sizeof(PosPosting) + 32;

	for (t = 0; t < ctx->npterm; t++)
	{
		FtsQueryItem *it = &q->items[ctx->pterm[t]];
		uint32		df = bm25_lookup_df(index, sg, FTS_QUERY_ITEMTEXT(q, it),
									   it->termlen);

		bytes += (Size) df * per_posting;
	}
	return bytes;
}

/*
 * bm25_collect_segment: evaluate the query against ONE segment and fold its
 * matches into ctx->acc (or, on the positional fast path, its decided matches
 * into ctx->ptids and its undecided candidates into ctx->utids).
 *
 * A fuzzy or regex term is matched against the segment's dictionary, never
 * against its documents: the terms are few and each is tested once.
 */
static void
bm25_collect_segment(Relation index, BM25SegMeta *sg, uint32 s, BM25CollectCtx *ctx)
{
	FtsQuery	query = ctx->query;

	if (sg->dictstart == InvalidBlockNumber)
		return;

	if (ctx->has_fuzzy_regex && query->nitems > 1)
	{
		TidSet		candidates = bm25_eval_query(index, sg, query);

		ctx->need_recheck = true;
		bm25_filter_tombstoned_seg(ctx->seg_tombs, s, &candidates);
		if (candidates.n > 0)
			ctx->acc = tidset_or(ctx->acc, candidates);
		return;
	}

	if (ctx->has_fuzzy_regex)
	{
		/* the query is this one term */
		FtsQueryItem *it = &query->items[0];
		TidSet		cands;

		if ((it->flags & FTS_QF_FUZZY) &&
			bm25_fuzzy_terms(index, sg, FTS_QUERY_ITEMTEXT(query, it),
							 it->termlen, (int) it->distance, &cands))
			 /* exact */ ;
		else if ((it->flags & FTS_QF_REGEX) &&
				 bm25_trgm_candidates(index, sg->trgmstart, sg->dictstart,
									  FTS_QUERY_ITEMTEXT(query, it),
									  it->termlen, 3, true,
									  sg->doclenstart == InvalidBlockNumber, &cands))
			ctx->need_recheck = true;	/* the trigrams only narrow the terms */
		else
			cands = bm25_lookup_pattern(index, sg, query, it);

		bm25_filter_tombstoned_seg(ctx->seg_tombs, s, &cands);
		if (cands.n > 0)
			ctx->acc = tidset_or(ctx->acc, cands);
		return;
	}

	if (ctx->use_pos_phrase)
	{
		/*
		 * Decide the proximity query from this segment's positional postings:
		 * decided matches accumulate in ptids and undecided candidates in
		 * utids, both folded in after the segment loop.  The pure-chain
		 * evaluator hands a segment it cannot finish (a term lacked positions,
		 * or one document's overflowed its buffer) to the span evaluator,
		 * which settles every document it can and leaves only the rest to the
		 * heap recheck.
		 *
		 * Memory guard (I37): decoding every phrase term's full positional
		 * posting list costs O(sum df) and a common-word phrase can take tens of
		 * GB per backend.  When this segment's estimated positional decode
		 * exceeds pg_fts.phrase_pos_budget_mb, skip the positional path for this
		 * segment and evaluate the phrase as AND for candidates with
		 * need_recheck = true, so the heap recheck enforces adjacency exactly --
		 * identical results, memory bounded per document (the same path a
		 * positions=off index always takes).  The decision is per segment, so a
		 * query mixing a small and a huge segment still uses positions where it
		 * is cheap.
		 */
		int			seg_start = ctx->nptids;
		int			useg_start = ctx->nutids;
		Size		budget = (Size) pg_fts_phrase_pos_budget_mb * 1024 * 1024;

		if (budget > 0 &&
			bm25_phrase_pos_decode_estimate(index, sg, ctx) > budget)
		{
			TidSet		result = bm25_eval_query(index, sg, query);

			if (result.n > 0)
			{
				bm25_filter_tombstoned_seg(ctx->seg_tombs, s, &result);
				if (result.n > 0)
				{
					ctx->need_recheck = true;	/* heap recheck enforces adjacency */
					ctx->acc = tidset_or(ctx->acc, result);
				}
			}
			return;
		}

		if (ctx->use_pos_span ||
			!bm25_phrase_eval_seg(index, sg, query, ctx->pterm, ctx->pstep,
								  ctx->pexact, ctx->npterm, ctx->or_anchor,
								  &ctx->ptids, &ctx->nptids, &ctx->captids))
		{
			ctx->nptids = seg_start;
			bm25_span_eval_seg(index, sg, query,
							   &ctx->ptids, &ctx->nptids, &ctx->captids,
							   &ctx->utids, &ctx->nutids, &ctx->caputids);
		}
		/* this segment's new TIDs ascend; filter them against its own
		 * tombstones (earlier segments' were filtered against theirs) */
		bm25_tidbuf_filter_seg(ctx->seg_tombs, s, ctx->ptids, seg_start, &ctx->nptids);
		bm25_tidbuf_filter_seg(ctx->seg_tombs, s, ctx->utids, useg_start, &ctx->nutids);
		return;
	}

	{
		TidSet		result = bm25_eval_query(index, sg, query);

		if (result.n > 0)
		{
			bm25_filter_tombstoned_seg(ctx->seg_tombs, s, &result);
			if (result.n > 0)
			{
				/* PHRASE/NEAR is evaluated as AND here (positions=off or a
				 * non-pure-phrase query); the heap ftsdoc carries positions,
				 * so a heap recheck of @@@ enforces adjacency exactly. */
				if (ctx->has_phrase)
					ctx->need_recheck = true;
				ctx->acc = tidset_or(ctx->acc, result);
			}
		}
	}
}

/*
 * bm25_collect_pending: walk the unmerged pending list and OR into *out every
 * document that matches the query exactly (a pending doc is stored verbatim, so
 * fts_doc_matches() is the full predicate -- no recheck needed).
 *
 * Split out of bm25_collect_matches, which had grown to 412 lines with this and
 * the per-segment evaluation inlined.  Behaviour is unchanged.
 */
/*
 * What a walk of the pending list gathers: matching documents scored exactly as
 * they will be once flushed (bm25_rank_doc), or how many documents hold each term.
 */
typedef struct PendingRank
{
	const FtsRankStats *rs;		/* rank mode: what to score with */
	ScoredTid  *hits;			/* matching pending docs, scored */
	int			nhits;
	int			caphits;
	uint64	   *pdf;			/* count mode: pending docs holding each term */
	int			nterms;
	const char **terms;
	const int  *lens;
} PendingRank;

static void bm25_collect_pending_ex(Relation index, const BM25MetaPageData *meta,
									FtsQuery query, TidSet *out, PendingRank *pr);

static void
bm25_collect_pending(Relation index, const BM25MetaPageData *meta,
					 FtsQuery query, TidSet *out)
{
	bm25_collect_pending_ex(index, meta, query, out, NULL);
}

/* as bm25_collect_pending; with `pr`, also score each match into pr->hits */
static void
bm25_collect_pending_ex(Relation index, const BM25MetaPageData *meta,
						FtsQuery query, TidSet *out, PendingRank *pr)
{
	BlockNumber blk = meta->pendinghead;
	ItemPointerData *acc = NULL;	/* matches, in list order */
	int			nacc = 0,
				capacc = 0;

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;

		CHECK_FOR_INTERRUPTS();	/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25PendingItem *pi = (BM25PendingItem *) ptr;
			FtsDoc		pdoc;

			/*
			 * Bounds-guard the pending item before trusting pi->doclen.
			 * The pending list is read under only BUFFER_LOCK_SHARE, and a
			 * concurrent flush (INSERT pending-buffer -> segment, VACUUM,
			 * fts_merge) clears the list and frees these pages, which a
			 * concurrent insert can recycle and overwrite (pg_fts recycles
			 * freed pages with no deletion-xid gate).  A scan that snapshotted
			 * pendinghead before that then walks a recycled page whose
			 * pi->doclen is arbitrary; without this guard fts_doc_is_valid /
			 * fts_doc_matches read out of bounds and the ptr advance runs off
			 * the page (observed as a wild multi-gigabyte allocation / crash
			 * under concurrent merge + ingestion).  If the header or the
			 * doclen-sized body does not fit the page, stop the page walk; the
			 * scan's generation re-check then detects the stale read and
			 * restarts.
			 */
			if (!bm25_fits(pi, sizeof(BM25PendingItem), end) ||
				!bm25_fits(pi, MAXALIGN(sizeof(BM25PendingItem) + (Size) pi->doclen), end))
				break;
			pdoc = (FtsDoc) ((char *) pi + sizeof(BM25PendingItem));

			/* A pending doc is raw page bytes; validate before the matcher
			 * walks its offsets, so a torn/corrupt page cannot segfault a
			 * SELECT.  A malformed doc is simply not matched (and flagged). */
			if (!fts_doc_is_valid(pdoc, pi->doclen))
				ereport(WARNING,
						(errcode(ERRCODE_DATA_CORRUPTED),
						 errmsg("pg_fts: skipping malformed pending document in index \"%s\" during scan",
								RelationGetRelationName(index)),
						 errhint("REINDEX the index to rebuild it from the heap.")));
			else if (pr != NULL && pr->pdf != NULL)
			{
				int			t;

				for (t = 0; t < pr->nterms; t++)
					if (fts_doc_lookup(pdoc, pr->terms[t], pr->lens[t]) != NULL)
						pr->pdf[t]++;
			}
			else if (fts_doc_matches(pdoc, query))
			{
				/*
				 * Append; sorted and de-duplicated once after the walk.  Until
				 * 1.13.0 each match was tidset_or'ed into *out -- a fresh
				 * allocation and copy of the whole set per match, O(n^2) in
				 * the pending list: 32k pending matches took 4.5 s and 5 GB in
				 * one backend, and t/012's readers were OOM-killed once 1.13.0
				 * made every ranked query read the pending list (every
				 * release, for bitmap/count scans over a long pending list).
				 */
				if (out != NULL)
					bm25_tidbuf_push(&acc, &nacc, &capacc, pi->tid);
				if (pr != NULL)
				{
					if (pr->nhits >= pr->caphits)
					{
						pr->caphits = Max(pr->caphits * 2, 16);
						pr->hits = pr->hits
							? repalloc(pr->hits, (Size) pr->caphits * sizeof(ScoredTid))	/* alloc-ok: bounded by the pending list */
							: palloc((Size) pr->caphits * sizeof(ScoredTid));
					}
					pr->hits[pr->nhits].tid = pi->tid;
					pr->hits[pr->nhits].score = bm25_rank_doc(pr->rs, pdoc);
					pr->nhits++;
				}
			}
			ptr += MAXALIGN(sizeof(BM25PendingItem) + pi->doclen);
		}
		UnlockReleaseBuffer(buffer);
		blk = next;
	}
	if (out != NULL && nacc > 0)
	{
		TidSet		got;

		got.tids = acc;
		got.n = nacc;
		tidset_sort_uniq(&got);
		*out = (out->n > 0) ? tidset_or(*out, got) : got;
	}
}

/*
 * Pending documents holding each ranked term (NULL if the list is empty).  The
 * ranked scan adds them to the segments' df (1.13.0): the metapage N already
 * counts pending documents, so with the segment df alone a term held only by
 * pending documents had idf 0, and every other idf was off by the pending
 * share.  With them, a ranked scan scores as it will after the next flush.
 */
static uint64 *
bm25_pending_df(Relation index, const BM25MetaPageData *meta,
				const char **terms, const int *lens, int nterms)
{
	PendingRank pr;

	if (meta->npending == 0 || meta->pendinghead == InvalidBlockNumber)
		return NULL;
	memset(&pr, 0, sizeof(pr));
	pr.nterms = nterms;
	pr.terms = terms;
	pr.lens = lens;
	pr.pdf = (uint64 *) palloc0(Max(nterms, 1) * sizeof(uint64));	/* alloc-ok: nterms = query term count */
	bm25_collect_pending_ex(index, meta, NULL, NULL, &pr);
	return pr.pdf;
}

/* each term's document count: segments plus pending documents */
static uint64 *
bm25_rank_df(Relation index, const BM25MetaPageData *meta,
			 const char **terms, const int *lens, int nterms,
			 BM25DoclenDirCache *dir)
{
	uint64	   *df = bm25_pending_df(index, meta, terms, lens, nterms);
	int			t;

	if (df == NULL)
		df = (uint64 *) palloc0(Max(nterms, 1) * sizeof(uint64));	/* alloc-ok: nterms = query term count */
	for (t = 0; t < nterms; t++)
	{
		uint32		s;

		for (s = 0; s < meta->nsegments; s++)
		{
			uint32		segdf,
						max_tf,
						firstoff;
			BlockNumber firstblk;

			if (bm25_lookup_dict(index, &meta->segs[s], terms[t], lens[t],
								 &segdf, &max_tf, &firstblk, &firstoff, dir))
				df[t] += segdf;
		}
	}
	return df;
}

/*
 * bm25_collect_matches_split: evaluate the scan's query across all segments +
 * the pending list.  *exact gets the TIDs that match, *unsure the candidates
 * only the heap recheck can decide: everything, on the paths that over-
 * generate as a whole (the fuzzy/regex trigram funnel, a weight-restricted
 * term, a proximity operator without stored positions), but on the positional
 * path only the documents whose positions were not stored.  Both sorted,
 * unique and disjoint.  Callers recheck *unsure alone.
 */
static void
bm25_collect_matches_split(Relation index, FtsQuery query, TidSet *exact,
						   TidSet *unsure)
{
	BM25MetaPageData meta;
	TidSet		acc;
	TidSet		unsure_acc;
	TidSet		pending_acc;
	BM25Tombstones seg_tombs;
	bool		has_fuzzy_regex = false;
	bool		has_phrase = false;
	bool		has_weighted = false;
	bool		need_recheck = false;
	bool		use_pos_phrase = false;	/* positional phrase fast path applies */
	bool		use_pos_span = false;
	int			pterm[FTS_QUERY_MAX_PHRASE_TERMS];
	uint32		pstep[FTS_QUERY_MAX_PHRASE_TERMS] = {0};
	bool		pexact[FTS_QUERY_MAX_PHRASE_TERMS] = {false};
	int			npterm = 0;
	int			or_anchor = -1;
	uint32		i;
	uint32		s;
	uint32		gen0;			/* directory generation at the metapage snapshot */
	int			gen_retries = 0;
	uint64		reuses = bm25_forced_reuses;

	exact->tids = NULL;
	exact->n = 0;
	unsure->tids = NULL;
	unsure->n = 0;
	if (query == NULL)
		return;

	bm25_read_meta(index, &meta);

#ifdef PG_FTS_TEST_HOOKS
	/*
	 * TEST-ONLY window: after snapshotting the segment directory but before
	 * reading any segment page, briefly acquire+release the configured advisory
	 * lock.  A blocker session holding pg_advisory_lock(key) stalls the scan
	 * here while a merger frees the snapshotted segment and an inserter recycles
	 * its pages -- exposing the A1 scan-vs-merge recycle race deterministically.
	 * No effect when the key is 0 (default / production).
	 */
	if (pg_fts_test_pause_advisory_key != 0)
	{
		LOCKTAG		tag;
		int64		k = pg_fts_test_pause_advisory_key;

		SET_LOCKTAG_ADVISORY(tag, MyDatabaseId,
							 (uint32) (k >> 32), (uint32) k, 1);
		(void) LockAcquire(&tag, ShareLock, true, false);
		LockRelease(&tag, ShareLock, true);
	}
#endif

collect_retry:
	gen0 = meta.generation;
	acc.tids = NULL;
	acc.n = 0;
	unsure_acc.tids = NULL;
	unsure_acc.n = 0;

	for (i = 0; i < query->nitems; i++)
	{
		FtsQueryItem *it = &query->items[i];

		if (it->type == FTS_QI_OPR &&
			(it->op == FTS_OP_PHRASE || it->op == FTS_OP_WITHIN ||
			 it->op == FTS_OP_EXACT))
			has_phrase = true;
		if (it->type == FTS_QI_VAL && (it->flags & (FTS_QF_FUZZY | FTS_QF_REGEX)))
			has_fuzzy_regex = true;
		if (it->type == FTS_QI_VAL && (it->flags & FTS_QF_WEIGHTED))
			has_weighted = true;
	}

	/*
	 * A weight-restricted (term:LABEL) query cannot be answered from the index
	 * alone -- the posting positions carry only the ordinal, not the field
	 * label (labels live in the heap ftsdoc value).  So the index over-generates
	 * (every doc containing the term) and the heap recheck applies the label
	 * filter, exactly as it does for fuzzy/regex.  Force recheck.
	 */
	need_recheck = has_weighted;

	/*
	 * Positional fast path: if the index carries token positions (WITH
	 * positions=on) and every term is plain, decide the proximity operators
	 * DIRECTLY from the posting lists -- a pure phrase chain by intersecting on
	 * docid, anything combining proximity with AND / OR / NOT by the span
	 * matcher -- with NO heap access except for the documents whose positions
	 * were not stored.  When positions are off we keep the AND + heap-recheck
	 * path below (correct, slower).
	 */
	if (has_phrase && !has_fuzzy_regex && !has_weighted &&
		bm25_index_wants_positions(index))
	{
		if (bm25_phrase_chain(query, pterm, pstep, pexact, &npterm, &or_anchor))
			use_pos_phrase = true;
		else if (bm25_span_query(query))
			use_pos_phrase = use_pos_span = true;
	}

	/*
	 * Load per-segment tombstones once.  Each segment's match contribution is
	 * filtered against THAT segment's own tombstone map before being unioned,
	 * because a heap TID deleted in one segment may be reused by a live doc in
	 * another segment or the pending list.
	 */
	bm25_tombstones_load(index, &meta, &seg_tombs);

	{
		BM25CollectCtx ctx;

		ctx.query = query;
		ctx.seg_tombs = &seg_tombs;
		ctx.has_fuzzy_regex = has_fuzzy_regex;
		ctx.has_phrase = has_phrase;
		ctx.use_pos_phrase = use_pos_phrase;
		ctx.use_pos_span = use_pos_span;
		ctx.pterm = pterm;
		ctx.pstep = pstep;
		ctx.pexact = pexact;
		ctx.npterm = npterm;
		ctx.or_anchor = or_anchor;
		ctx.ptids = NULL;
		ctx.nptids = 0;
		ctx.captids = 0;
		ctx.utids = NULL;
		ctx.nutids = 0;
		ctx.caputids = 0;
		ctx.acc = acc;
		ctx.need_recheck = need_recheck;

		for (s = 0; s < meta.nsegments; s++)
		{
			CHECK_FOR_INTERRUPTS();	/* per segment; no lock/window held (meta is in memory) */
			bm25_collect_segment(index, &meta.segs[s], s, &ctx);
		}

		/*
		 * Fold in the positional path's decided matches and undecided
		 * candidates (each already tombstone-filtered per segment).  They
		 * ascend per segment but not globally (segments overlap in docid
		 * range), so sort+uniq before the merge.
		 */
		acc = ctx.acc;
		need_recheck = ctx.need_recheck;
		if (ctx.nptids > 0)
		{
			TidSet		phr;

			phr.tids = ctx.ptids;
			phr.n = ctx.nptids;
			tidset_sort_uniq(&phr);
			acc = tidset_or(acc, phr);
		}
		if (ctx.nutids > 0)
		{
			unsure_acc.tids = ctx.utids;
			unsure_acc.n = ctx.nutids;
			tidset_sort_uniq(&unsure_acc);
		}
		if (ctx.ptids)
			pfree(ctx.ptids);
	}

	/* pending list: verbatim docs matched by the exact per-doc matcher.
	 * Collect these separately from the segment matches: a pending doc is a
	 * live heap tuple that was just inserted, so it must NOT be subjected to
	 * the segment tombstone filter below -- a reused heap slot (same TID as a
	 * previously deleted, tombstoned doc) would otherwise be wrongly dropped. */
	pending_acc.tids = NULL;
	pending_acc.n = 0;
	if (meta.pendinghead != InvalidBlockNumber)
		bm25_collect_pending(index, &meta, query, &pending_acc);

	tidset_sort_uniq(&acc);
	/*
	 * Segment matches were already filtered against each segment's own
	 * tombstone map above; pending matches are live tuples and are never
	 * tombstoned.  Just release the loaded maps.
	 */
	bm25_tombstones_free(&seg_tombs);
	/* fold in the (unfiltered) pending matches and re-uniq */
	if (pending_acc.n > 0)
	{
		acc = tidset_or(acc, pending_acc);
		tidset_sort_uniq(&acc);
	}
	/*
	 * Concurrency guard: if a concurrent merge/vacuum/bulkdelete may have freed +
	 * recycled pages we read from a now-stale segment descriptor
	 * (bm25_scan_is_stale), our result may be a stale read.
	 * Discard it and redo from a fresh snapshot.  Bounded so a pathological
	 * merge storm can't spin forever; after the cap we proceed with the last
	 * result (still no worse than the pre-fix behavior, and merges are rare
	 * relative to a scan).
	 */
	if (bm25_scan_is_stale(index, gen0, reuses) && gen_retries++ < 10)
	{
		if (acc.tids)
			pfree(acc.tids);
		if (unsure_acc.tids)
			pfree(unsure_acc.tids);
		if (pending_acc.tids)
			pfree(pending_acc.tids);
		reuses = bm25_forced_reuses;
		bm25_read_meta(index, &meta);
		goto collect_retry;
	}

	if (need_recheck)
	{
		/* an over-generating path: the heap recheck decides every candidate */
		*unsure = (unsure_acc.n > 0) ? tidset_or(acc, unsure_acc) : acc;
		return;
	}
	*exact = acc;
	/* a TID matched exactly (e.g. as a pending doc) needs no recheck */
	*unsure = (unsure_acc.n > 0) ? tidset_andnot(unsure_acc, acc) : unsure_acc;
}

/*
 * bm25_collect_matches: the matches as one sorted TID set, with *recheck set
 * iff some of them still need the heap recheck.
 */
static void
bm25_collect_matches(Relation index, FtsQuery query, TidSet *out, bool *recheck)
{
	TidSet		exact,
				unsure;

	bm25_collect_matches_split(index, query, &exact, &unsure);
	*recheck = (unsure.n > 0);
	*out = (unsure.n > 0) ? tidset_or(exact, unsure) : exact;
}

int64
bm25_getbitmap(IndexScanDesc scan, TIDBitmap *tbm)
{
	BM25ScanOpaque so = (BM25ScanOpaque) scan->opaque;
	TidSet		exact,
				unsure;
	MemoryContext work,
				old;

	if (!so->queryValid || so->query == NULL)
		return 0;
	/* Count the index scan for pg_stat_user_indexes.idx_scan; idx_tup_read is
	 * added by index_getbitmap() from our return value. */
	pgstat_count_index_scan(scan->indexRelation);
	/* only the rows the index could not decide carry the recheck flag; every
	 * row does when the executor must re-apply more than one key */
	work = AllocSetContextCreate(so->cxt, "pg_fts bitmap", ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(work);
	bm25_collect_matches_split(scan->indexRelation, so->query, &exact, &unsure);
	MemoryContextSwitchTo(old);
	if (exact.n > 0)
		tbm_add_tuples(tbm, exact.tids, exact.n, so->keysRecheck);
	if (unsure.n > 0)
		tbm_add_tuples(tbm, unsure.tids, unsure.n, true);
	MemoryContextDelete(work);
	return (int64) exact.n + unsure.n;
}

/*
 * bm25_recheck_exact: shrink `set` to the EXACT @@@ match set.
 *
 * bm25_collect_matches_split returns in `unsure` the candidates the index
 * cannot decide (FUZZY/REGEX: the trigram funnel yields candidates; a
 * weight-restricted term: positions carry no labels; PHRASE/NEAR where the
 * positions were not stored).  The bitmap-heap scan hands these to the
 * executor with a recheck flag so it re-evaluates @@@ against the heap
 * ftsdoc.  The ranked <=> scan and fts_count() have no executor recheck, so
 * they must do it here, on that set alone: recompute the indexed ftsdoc from
 * each candidate's live heap tuple (evaluating the index expression, exactly
 * as build/insert do) and drop any that fail fts_doc_matches.  After this the
 * TID set is precisely what "WHERE d @@@ q" (with heap recheck) admits.
 *
 * Non-live tuples (not visible / vacuumed) are dropped too; the caller's own
 * MVCC visibility pass would drop them anyway, so this never widens the set.
 */
static void
bm25_recheck_exact(Relation index, FtsQuery query, TidSet *set)
{
	Relation	heap;
	IndexInfo  *indexInfo;
	EState	   *estate;
	ExprContext *econtext;
	TupleTableSlot *slot;
	IndexFetchTableData *fetch;
	Snapshot	snap = GetActiveSnapshot();
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];
	int			i,
				keep = 0;

	if (set->n == 0)
		return;

	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	indexInfo = BuildIndexInfo(index);
	estate = CreateExecutorState();
	econtext = GetPerTupleExprContext(estate);
	slot = table_slot_create(heap, NULL);
	econtext->ecxt_scantuple = slot;
#if PG_VERSION_NUM >= 190000
	fetch = table_index_fetch_begin(heap, SO_NONE);
#else
	fetch = table_index_fetch_begin(heap);
#endif

	for (i = 0; i < set->n; i++)
	{
		ItemPointerData tid = set->tids[i];
		bool		call_again = false;
		bool		all_dead = false;
		MemoryContext oldcxt;

		CHECK_FOR_INTERRUPTS();	/* per candidate; no index buffer lock held (heap fetch self-manages) */
		ExecClearTuple(slot);
		if (table_index_fetch_tuple(fetch, &tid, snap, slot,
									&call_again, &all_dead))
		{
			FtsDoc		doc;

			/*
			 * Evaluate the index expression (to_ftsdoc(column)) and detoast the
			 * result in the per-tuple context so both are freed by the
			 * ResetExprContext below.  FormIndexDatum otherwise allocates in
			 * estate's per-QUERY context, which is not reset until the whole
			 * recheck ends: a phrase/NEAR filter over a common-term candidate set
			 * (hundreds of thousands of rows, each ftsdoc tens of KB) then
			 * accumulated tens of GB per backend and OOMed a container under
			 * concurrency (txfs19260817, ROADMAP I37).  This is the per-tuple
			 * context pattern a core index build uses around FormIndexDatum.
			 */
			oldcxt = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
			FormIndexDatum(indexInfo, slot, estate, values, isnull);
			if (!isnull[0])
			{
				doc = (FtsDoc) PG_DETOAST_DATUM(values[0]);
				if (fts_doc_matches(doc, query))
					set->tids[keep++] = set->tids[i];
			}
			MemoryContextSwitchTo(oldcxt);
		}
		ResetExprContext(econtext);
		/* return the churned per-candidate ftsdoc memory to the OS periodically,
		 * so RSS tracks the (small) live set, not the candidate-count high-water */
		if ((i & 0x3FFF) == 0x3FFF)
			bm25_release_freed_memory();
	}

	table_index_fetch_end(fetch);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	table_close(heap, AccessShareLock);
	set->n = keep;
}

void
bm25_endscan(IndexScanDesc scan)
{
	MemoryContextDelete(((BM25ScanOpaque) scan->opaque)->cxt);
}

/* ----- index-maintained corpus statistics (stage 5) ----- */

/*
 * Look up a term's dictionary entry (df, max_tf, first posting block) without
 * reading any postings.  Returns true if found.  This is what the lazy WAND
 * cursors need to start; postings are then paged in on demand.
 */
static bool
bm25_lookup_dict(Relation index, const BM25SegMeta *seg,
				 const char *term, int termlen,
				 uint32 *df, uint32 *max_tf, BlockNumber *firstposting,
				 uint32 *firstoffset, BM25DoclenDirCache *dc)
{
	/* I7: a cached dictionary-index directory replaces the chain walk; the
	 * located page is the same one bm25_dict_seek would return */
	const BM25DictDir *dd = bm25_dictdir_find(dc, seg);
	BlockNumber blk = dd != NULL
		? bm25_dictdir_seek(index, dc, dd, term, termlen)
		: bm25_dict_seek(index, seg, term, termlen);
	bool		onlyone = (seg->dictindexstart != InvalidBlockNumber);

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;
		bool		found = false;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;

			if (!bm25_dict_entry_fits(de, end))
				break;			/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);

			if (bm25_dict_entry_is(de, term, termlen))
			{
				*df = de->df;
				*max_tf = de->max_tf;
				*firstposting = de->firstposting;
				*firstoffset = de->firstoffset;
				found = true;
				break;
			}
			ptr += esize;
		}
		UnlockReleaseBuffer(buffer);
		if (found)
			return true;
		if (onlyone)
			break;				/* block index located the only possible page */
		blk = next;
	}
	*df = 0;
	*max_tf = 0;
	*firstposting = InvalidBlockNumber;
	*firstoffset = 0;
	return false;
}

/* Look up the document frequency of a term in the index, 0 if absent. */
static uint32
bm25_lookup_df(Relation index, const BM25SegMeta *seg,
			   const char *term, int termlen)
{
	BlockNumber blk = bm25_dict_seek(index, seg, term, termlen);
	bool		onlyone = (seg->dictindexstart != InvalidBlockNumber);

	while (blk != InvalidBlockNumber)
	{
		Buffer		buffer;
		Page		page;
		char	   *ptr,
				   *end;
		BlockNumber next;
		uint32		df = 0;
		bool		found = false;

		CHECK_FOR_INTERRUPTS();		/* between pages, no buffer lock held: safe to let a cancel unwind */
		buffer = bm25_scan_readbuf(index, blk);
		if (buffer == InvalidBuffer)
			break;			/* block truncated by a concurrent fts_vacuum: end of chain */
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);
		ptr = (char *) PageGetContents(page);
		end = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		bm25_chain_prefetch(index, blk, next);

		while (ptr < end)
		{
			BM25DictEntry *de = (BM25DictEntry *) ptr;
			Size		esize;

			if (!bm25_dict_entry_fits(de, end))
				break;		/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
			esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);

			if (bm25_dict_entry_is(de, term, termlen))
			{
				df = de->df;
				found = true;
				break;
			}
			ptr += esize;
		}
		UnlockReleaseBuffer(buffer);
		if (found)
			return df;
		if (onlyone)
			break;
		blk = next;
	}
	return 0;
}

static void bm25_check_maintainable(Relation index);

/*
 * May userid read everything this index was built from?  SELECT on the table,
 * or on each column the index uses (its predicate included), and no row-level
 * security that would hide rows from them.  The table's owner needs no SELECT.
 */
static bool
bm25_index_readable(Relation index, Oid userid, bool *rls)
{
	Oid			heapoid = index->rd_index->indrelid;
	Bitmapset  *cols = NULL;
	int			i = -1;

	*rls = false;
	if (!object_ownercheck(RelationRelationId, heapoid, userid) &&
		pg_class_aclcheck(heapoid, userid, ACL_SELECT) != ACLCHECK_OK)
	{
		int			c;

		for (c = 0; c < index->rd_index->indnatts; c++)
			if (index->rd_index->indkey.values[c] != 0)
				cols = bms_add_member(cols, index->rd_index->indkey.values[c] -
									  FirstLowInvalidHeapAttributeNumber);
		pull_varattnos((Node *) RelationGetIndexExpressions(index), 1, &cols);
		pull_varattnos((Node *) RelationGetIndexPredicate(index), 1, &cols);
		if (bms_is_empty(cols))
			return false;
		while ((i = bms_next_member(cols, i)) >= 0)
		{
			AttrNumber	att = (AttrNumber) (i + FirstLowInvalidHeapAttributeNumber);
			AclResult	res = (att == InvalidAttrNumber)	/* the whole row */
				? pg_attribute_aclcheck_all(heapoid, userid, ACL_SELECT, ACLMASK_ALL)
				: pg_attribute_aclcheck(heapoid, att, userid, ACL_SELECT);

			if (res != ACLCHECK_OK)
				return false;
		}
	}
	*rls = (check_enable_rls(heapoid, userid, true) == RLS_ENABLED);
	return !*rls;
}

/*
 * Open an index for an SQL function that returns something derived from the
 * indexed text.  Such a function reads the index directly, so nothing else
 * checks the caller's rights to the table, and a count alone is enough to spell
 * out the text with prefix and regex queries.
 */
static Relation
bm25_open_readable(Oid indexoid)
{
	Relation	index = index_open(indexoid, AccessShareLock);
	bool		rls;

	bm25_check_maintainable(index);
	if (!bm25_index_readable(index, GetUserId(), &rls))
	{
		char	   *table = get_rel_name(index->rd_index->indrelid);

		if (rls)
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("permission denied for table %s", table),
					 errdetail("The table's row-level security applies to you, and this function reads the index without it."),
					 errhint("Query the table with @@@ and <=> instead.")));
		aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_TABLE, table);
	}
	/* index_beginscan() does this for an index scan */
	PredicateLockRelation(index, GetActiveSnapshot());
	return index;
}

PG_FUNCTION_INFO_V1(fts_index_nsegments);

/* fts_index_nsegments(regclass) -> int : number of live segments.
 * Works on an in-progress (indisvalid=f) index so a build can be polled; returns
 * NULL while the metapage is not yet a valid pg_fts metapage (very early in a
 * build) rather than erroring, so a monitoring query is safe. */
Datum
fts_index_nsegments(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	Relation	index;
	BM25MetaPageData meta;
	bool		ok = false;

	index = index_open(indexoid, AccessShareLock);
	bm25_check_maintainable(index);
	if (RelationGetNumberOfBlocks(index) > BM25_METAPAGE_BLKNO)
	{
		Buffer		buf = ReadBuffer(index, BM25_METAPAGE_BLKNO);

		LockBuffer(buf, BUFFER_LOCK_SHARE);
		if (BM25PageGetMeta(BufferGetPage(buf))->magic == BM25_MAGIC)
		{
			bm25_meta_from_page(BufferGetPage(buf), &meta);
			ok = true;
		}
		UnlockReleaseBuffer(buf);
	}
	index_close(index, AccessShareLock);
	if (!ok)
		PG_RETURN_NULL();
	PG_RETURN_INT32((int32) meta.nsegments);
}

PG_FUNCTION_INFO_V1(fts_index_stats);

/* fts_index_stats(regclass) -> (ndocs float8, avgdl float8, nterms bigint) */
Datum
fts_index_stats(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	Relation	index;
	BM25MetaPageData meta;
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};
	HeapTuple	tuple;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	tupdesc = BlessTupleDesc(tupdesc);

	index = index_open(indexoid, AccessShareLock);
	bm25_check_maintainable(index);
	bm25_read_meta(index, &meta);
	index_close(index, AccessShareLock);

	values[0] = Float8GetDatum(meta.ndocs);
	values[1] = Float8GetDatum(meta.ndocs > 0 ?
							   meta.sumdoclen / meta.ndocs : 0.0);
	{
		uint32		s;
		int64		nterms = 0;

		for (s = 0; s < meta.nsegments; s++)
			nterms += meta.segs[s].nterms;
		values[2] = Int64GetDatum(nterms);	/* bigint: no int32 wrap at scale */
	}

	tuple = heap_form_tuple(tupdesc, values, nulls);
	PG_RETURN_DATUM(HeapTupleGetDatum(tuple));
}

PG_FUNCTION_INFO_V1(fts_index_segments);

/*
 * fts_index_segments(regclass) -> one row per segment (1.17.0): its documents,
 * how many are tombstoned, its terms and storage.  Tombstoned documents still
 * cost every scan of their segment until a merge, fts_vacuum or REINDEX drops
 * them; through 1.16.0 nothing in SQL showed them (ROADMAP I25).
 */
Datum
fts_index_segments(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Relation	index;
	BM25MetaPageData meta;
	uint32		s;

	InitMaterializedSRF(fcinfo, 0);
	index = index_open(indexoid, AccessShareLock);
	bm25_check_maintainable(index);
	bm25_read_meta(index, &meta);
	index_close(index, AccessShareLock);

	for (s = 0; s < meta.nsegments; s++)
	{
		const BM25SegMeta *sg = &meta.segs[s];
		Datum		v[6];
		bool		n[6] = {0};

		v[0] = Int32GetDatum((int32) s);
		v[1] = Int64GetDatum((int64) sg->ndocs);
		v[2] = Int64GetDatum((int64) sg->ndeleted);
		v[3] = Int64GetDatum((int64) sg->nterms);
		v[4] = BoolGetDatum(sg->doclenstart != InvalidBlockNumber);
		v[5] = Int64GetDatum((int64) sg->livedocslen);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, v, n);
	}
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(fts_index_df);

/* fts_index_df(regclass, ftsquery) -> float8[] of df per query term occurrence,
 * in fts_query_terms() order (duplicates are not removed).  The df is the one
 * the ordering scan uses for IDF: segments plus pending documents (CHANGELOG
 * 1.14.3; through 1.14.2 the pending documents were left out).  A term in
 * neither reports 1, which fts_bm25 scores the same as 0 (bm25_idf clamps). */
Datum
fts_index_df(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	FtsQuery	q = PG_GETARG_FTSQUERY(1);
	Relation	index;
	BM25MetaPageData meta;
	Datum	   *elems;
	const char **terms;
	int		   *lens;
	int			nterms;
	uint64	   *pdf;
	int			t;
	uint32		gen0;
	uint64		reuses;
	int			retries = 0;
	ArrayType  *result;

	index = bm25_open_readable(indexoid);
	nterms = fts_query_terms(q, &terms, &lens);
	elems = (Datum *) palloc(Max(nterms, 1) * sizeof(Datum));	/* alloc-ok: nterms = query term count */

	/* a concurrent flush/merge moves pending docs into a segment and frees the
	 * pages read: redo from a fresh snapshot if the generation moved (bounded) */
	do
	{
		reuses = bm25_forced_reuses;
		bm25_read_meta(index, &meta);
		gen0 = meta.generation;
		pdf = bm25_pending_df(index, &meta, terms, lens, nterms);
		for (t = 0; t < nterms; t++)
		{
			uint64		df = pdf ? pdf[t] : 0;	/* uint64 so a term in >2^32 docs
												 * does not wrap (consumed as double) */
			uint32		s;

			for (s = 0; s < meta.nsegments; s++)
				df += bm25_lookup_df(index, &meta.segs[s], terms[t], lens[t]);
			elems[t] = Float8GetDatum((double) (df == 0 ? 1 : df));
		}
		if (pdf)
			pfree(pdf);
	} while (bm25_scan_is_stale(index, gen0, reuses) && retries++ < 10);
	index_close(index, AccessShareLock);

	result = construct_array(elems, nterms, FLOAT8OID, 8, true, 'd');
	PG_FREE_IF_COPY(q, 1);
	PG_RETURN_ARRAYTYPE_P(result);
}

/* ----- index-only scored top-K search (WAND-style) ----- */

#include "funcapi.h"
#include "access/htup_details.h"
#include "utils/builtins.h"

/*
 * fts_search(index regclass, query ftsquery, k int)
 *   -> setof (ctid tid, score float8)
 *
 * Index-only BM25 top-k: scores are computed entirely from the index (postings
 * give per-doc tf, the dictionary gives df and the max-tf impact bound, the
 * metapage gives N and avgdl) with no heap access.  A WAND-style upper-bound
 * check on each document's best possible score prunes documents that cannot
 * enter the current top-k, which is the early-termination win.
 *
 * Cursors load posting pages lazily and use each page's block-max_tf (stored in
 * the page opaque) to skip entire pages whose best possible contribution cannot
 * beat the current top-k threshold -- block-max WAND -- so most of a long
 * posting list is never decoded.  Per-document |D| is read from the postings
 * for exact BM25 length normalization.
 */
/* ----- document-at-a-time block-max WAND top-k (item 2) ----- */

/*
 * scored_worse(a, b): a ranks strictly below b under the final result order
 * (score descending, then TID ascending -- cmp_scored_desc).  The top-k heaps
 * evict the WORST entry by this order, so among equal-scored docs at the
 * cut-off the lowest TIDs survive.  That makes every top-k batch a prefix of
 * any larger batch, which the ordering scan's grow-and-resume depends on.
 */
static inline bool
scored_worse(const ScoredTid *a, const ScoredTid *b)
{
	if (a->score != b->score)
		return a->score < b->score;
	return ItemPointerCompare((ItemPointer) &a->tid, (ItemPointer) &b->tid) > 0;
}

static int
cmp_scored_desc(const void *a, const void *b)
{
	double		sa = ((const ScoredTid *) a)->score;
	double		sb = ((const ScoredTid *) b)->score;

	if (sa < sb)
		return 1;
	if (sa > sb)
		return -1;
	/*
	 * Ties: ascending TID.  WAND admits a doc only when it STRICTLY beats the
	 * threshold and walks docids ascending, so among equal scores the lowest
	 * docids are the ones kept.  Ordering ties the same way makes a top-k batch a
	 * prefix of every larger batch, which the ordering scan's grow-and-resume
	 * (ordpos = prev) relies on; an unstable tie order could repeat or skip a
	 * row across a recompute.  More recomputes happen since 1.9.0's LIMIT hint.
	 */
	return ItemPointerCompare((ItemPointer) &((const ScoredTid *) a)->tid,
							  (ItemPointer) &((const ScoredTid *) b)->tid);
}

/* qsort, but it can be cancelled: a deep LIMIT sorts millions */
#define ST_SORT sort_scored_desc
#define ST_ELEMENT_TYPE ScoredTid
#define ST_COMPARE(a, b) cmp_scored_desc(a, b)
#define ST_SCOPE static
#define ST_CHECK_FOR_INTERRUPTS
#define ST_DEFINE
#include "lib/sort_template.h"

/*
 * The best k (score, TID) pairs offered so far.  Every top-k path keeps its
 * results in one of these, so they all break ties the same way (scored_worse).
 * The entries are in arrival order until there are k of them, and a binary heap
 * with the worst at the root from then on.  Memory follows the entries held,
 * not k, which a query without a LIMIT makes as large as it likes.
 */
typedef struct TopK
{
	ScoredTid  *h;
	int			n;
	int			k;
	int			cap;
	bool		unordered;		/* documents are not offered in TID order */
	double		threshold;		/* the worst score held once n == k; negative before */
} TopK;

static inline void
topk_init(TopK *t, int k)
{
	t->k = Max(k, 1);
	t->n = 0;
	t->cap = Min(t->k, 256);
	t->unordered = false;
	t->h = (ScoredTid *) palloc((Size) t->cap * sizeof(ScoredTid));
	t->threshold = -1.0;
}

/*
 * Is a document that scores at most `bound` sure to stay out?  While documents
 * come in TID order, one that ties with the worst entry does: it has the higher
 * TID.
 */
static inline bool
topk_excludes(const TopK *t, double bound)
{
	return t->n == t->k &&
		(t->unordered ? bound < t->threshold : bound <= t->threshold);
}

static inline void
topk_siftdown(TopK *t, int i)
{
	ScoredTid	e = t->h[i];

	for (;;)
	{
		int			c = 2 * i + 1;

		if (c >= t->n)
			break;
		if (c + 1 < t->n && scored_worse(&t->h[c + 1], &t->h[c]))
			c++;
		if (!scored_worse(&t->h[c], &e))
			break;
		t->h[i] = t->h[c];
		i = c;
	}
	t->h[i] = e;
}

/* Store an entry that belongs among the best k.  Kept out of line: see topk_add. */
static pg_noinline void
topk_insert(TopK *t, ScoredTid e)
{
	if (t->n < t->k)
	{
		int			i;

		if (t->n == t->cap)
		{
			t->cap = (t->cap > t->k / 2) ? t->k : t->cap * 2;
			t->h = (ScoredTid *) FTS_REALLOC_MAYBE_HUGE(t->h, (Size) t->cap * sizeof(ScoredTid));
		}
		t->h[t->n++] = e;
		if (t->n < t->k)
			return;
		for (i = t->n / 2 - 1; i >= 0; i--)
			topk_siftdown(t, i);
	}
	else
	{
		t->h[0] = e;
		topk_siftdown(t, 0);
	}
	t->threshold = t->h[0].score;
}

/*
 * Offer one document; it stays while it is among the best k.  Nearly every
 * document of a common word is turned away here, often on a tied score, so that
 * test must stay inline in the scoring loops.
 */
static pg_attribute_always_inline void
topk_add(TopK *t, const ItemPointerData *tid, double score)
{
	ScoredTid	e;

	e.tid = *tid;
	e.score = score;
	if (t->n < t->k || scored_worse(&t->h[0], &e))
		topk_insert(t, e);
}

/* The entries, best first; returns how many. */
static int
topk_finish(TopK *t, ScoredTid **out)
{
	sort_scored_desc(t->h, t->n);
	*out = t->h;
	return t->n;
}

/*
 * A per-term cursor for the WAND merge.  posts is the term's docid-sorted
 * posting list; cursors load posting pages lazily from the index and skip
 * whole pages via the page block-max when they cannot beat the threshold.
 */
typedef struct WandCursor
{
	Relation	index;
	BlockNumber curblk;			/* page holding the current block */
	uint32		curoff;			/* byte offset of the CURRENT block on curblk */
	int			nread;			/* postings consumed so far (stop at df) */
	BlockNumber firstblk;		/* first posting block for the term */
	uint32		firstoff;		/* byte offset of the term's first block */
	uint32		df;				/* term document frequency (postings to read) */
	int			termidx;		/* ordinal VAL/term index (for the BoolGate) */

	/*
	 * Current block only, decoded LAZILY: docids are unpacked eagerly (needed
	 * to pivot/skip), but tf and doclen stay bit-packed in blkbuf and are
	 * extracted per-posting on demand (bm25_for_get) only when a posting is
	 * actually scored -- so blocks pruned by block-max never pay for tf/dl.
	 */
	unsigned char *blkbuf;		/* copy of the current block's FOR payload */
	uint64		docids[BM25_BLOCK_SIZE];	/* decoded docids of current block */
	uint32		tfoff;			/* offset of tf column within blkbuf */
	uint32		dloff;			/* offset of doclen column within blkbuf (v3 only) */
	bool		blk_no_dl;		/* v3 cursor, but the current block has no doclen
								 * column (merged by 1.5.0-1.5.2): |D| is the
								 * block's min length (wand_inline_dl) */
	bool		rounded;		/* score every length rounded (bm25_scores_rounded) */
	bool		has_doclen_col;	/* v3 segment: doclen inline in the block (read at
								 * dloff).  v4 segment: false -- doclen comes from
								 * the doclen sidecar cursor. */
	BM25DoclenCursor doclenc;	/* v4: forward-cursored sidecar reader (reads only
								 * the pages covering scored docids, not the whole
								 * segment sidecar up front). */
	int			blkcount;		/* postings in the current block */
	uint32		blk_max_tf;		/* block-max tf (from header) */
	uint32		blk_min_dl;		/* block-min |D| (from header) */
	int			cur;			/* index within the current block */
	uint64		docid;			/* current docid (UINT64_MAX = exhausted) */

	double		idf;
	double		avgdl;
	double		k1b_inv_avgdl;	/* precomputed k1*b/avgdl (norm hot path) */
	double		k1_1mb;			/* precomputed k1*(1-b) */
	double		idf_k1p1;		/* precomputed idf*(k1+1) */
	double		max_contrib;	/* term-wide upper bound (shortest-doc norm) */
	BM25Tombstones *tombs;		/* loaded per-segment tombstones (or NULL) */
	uint32		segidx;			/* which segment this cursor's postings belong to */
	sm_cursor_t tombcursor;		/* forward-resume cursor for tombstone lookups.
								 * The WAND scan visits this cursor's docids in
								 * monotonically non-decreasing order and the
								 * tombstone map is read-only for the scan's
								 * lifetime, so a single-chunk resume cursor turns
								 * the otherwise O(postings x chunks) head-walk
								 * into O(postings + chunks).  (An 8-way MRU cache
								 * degenerates to a per-lookup head-walk once an
								 * ascending scan runs past its 8 cached chunks --
								 * the cause of the tombstone-bloat blowup.) */
	/*
	 * Optional docid range [docid_lo, docid_hi) for a parallel worker's slice.
	 * docid_lo = 0 and docid_hi = UINT64_MAX means "whole term" (the serial
	 * path).  The cursor seeks to docid_lo at prime time and reports itself
	 * exhausted (docid = UINT64_MAX) once it reaches docid_hi, so the WAND/
	 * MaxScore loops need no range awareness -- they already stop when every
	 * cursor is exhausted.  Ranges partition the corpus disjointly across
	 * workers, so each worker scores a disjoint candidate set exactly.
	 */
	uint64		docid_lo;
	uint64		docid_hi;

	/*
	 * Lazy phrase gate (1.9.1): a copy of the current block's positions
	 * column (posbytelen bytes, taken with blkbuf).  posoff[i] is the start of
	 * posting i's run in it (prefix sum of tf), built on demand the first time
	 * a doc of this block reaches the gate; posdecoded says posoff is valid
	 * for the CURRENT block.  want_pos is set only on the gated path.
	 */
	bool		want_pos;
	unsigned char *posbuf;
	uint32		posbytelen;
	bool		posdecoded;
	int		   *posoff;			/* BM25_BLOCK_SIZE + 1 entries, palloc'd only when
								 * want_pos: WAND swaps whole cursors while sorting,
								 * so the struct must stay small */
}			WandCursor;

static inline void wand_skip_own_tombstoned(WandCursor *c);
static void wand_seek(WandCursor *c, uint64 target);

static inline uint64
tid_to_docid_s(ItemPointer tid)
{
	return (uint64) ItemPointerGetBlockNumber(tid) *
		(uint64) MaxHeapTuplesPerPage +
		(uint64) ItemPointerGetOffsetNumber(tid);
}

/*
 * Lazily load the next page-worth of THIS TERM's postings into the cursor.
 * Decodes blocks starting at (c->curblk, c->curoff) until the page ends or the
 * term's df is exhausted, remembering where to resume (curblk/curoff) so a huge
 * term is streamed a page at a time -- WAND/BMW can then skip most of it without
 * ever decoding it (the whole point of block-max WAND).
 */
static void
wand_load_block(WandCursor *c)
{
	Buffer		buf;
	Page		page;
	char	   *p,
			   *pend;
	BM25BlockHdr *bh;
	const unsigned char *stream;
	uint64		gaps[BM25_BLOCK_SIZE];
	uint64		base;
	int			cnt;
	int			glen;
	int			tflen;
	int			i;
	uint64		used2 = 0;

	if (c->blkbuf)
	{
		pfree(c->blkbuf);
		c->blkbuf = NULL;
	}
	if (c->posbuf)
	{
		pfree(c->posbuf);
		c->posbuf = NULL;
	}
	c->posbytelen = 0;
	c->posdecoded = false;
	if (c->curblk == InvalidBlockNumber || c->nread >= (int) c->df)
	{
		c->blkcount = 0;
		c->cur = 0;
		c->docid = UINT64_MAX;
		return;
	}

	buf = ReadBuffer(c->index, c->curblk);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	pend = bm25_page_data_end(page);
	p = (char *) page + c->curoff;

	/* skip any empty tail; advance across pages until a real block or EOF */
	while (!(bm25_fits(p, sizeof(BM25BlockHdr), pend)) ||
		   ((BM25BlockHdr *) p)->count == 0)
	{
		BlockNumber next = BM25PageGetOpaque(page)->nextblk;

		UnlockReleaseBuffer(buf);
		if (next == InvalidBlockNumber)
		{
			c->curblk = InvalidBlockNumber;
			c->blkcount = 0;
			c->cur = 0;
			c->docid = UINT64_MAX;
			return;
		}
		c->curblk = next;
		c->curoff = MAXALIGN(SizeOfPageHeaderData);
		CHECK_FOR_INTERRUPTS();	/* buffer already released above, next not yet read: no lock held */
		buf = ReadBuffer(c->index, c->curblk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		pend = bm25_page_data_end(page);
		p = (char *) page + c->curoff;
	}

	bh = (BM25BlockHdr *) p;
	stream = (const unsigned char *) (bh + 1);
	cnt = (int) bh->count;
	if (bh->count == 0 || bh->count > (uint32) BM25_BLOCK_SIZE)
		cnt = BM25_BLOCK_SIZE;	/* defensive: uint32 count, guard both ends */

	/*
	 * Validate the block payload fits within the page BEFORE trusting bytelen.
	 * This page is pinned only BUFFER_LOCK_SHARE; a scan can run concurrently
	 * with a merge/vacuum that frees this segment's pages and a concurrent
	 * insert/flush that recycles and OVERWRITES the freed block (pg_fts recycles
	 * freed pages with no deletion-xid gate).  If that happened between the
	 * segment-directory snapshot and this read, bh->bytelen/posbytelen are
	 * whatever bytes now occupy the page -- e.g. a multi-gigabyte length, which
	 * turned palloc(bh->bytelen) into "invalid memory alloc request size" and
	 * the following memcpy/decode into an out-of-bounds read (SIGSEGV) under
	 * concurrent merge + ingestion.  A genuine block's payload always fits the
	 * page; if it does not, treat it as end-of-chain for this cursor (the
	 * scan's generation re-check catches the stale read and restarts).  Same
	 * bounded-wrong-result-not-a-crash contract as the other decode guards.
	 */
	if ((uint64) bh->bytelen + bh->posbytelen > (uint64) ((const unsigned char *) pend - stream) ||
		!bm25_for_cols_fit(stream, bh->bytelen, cnt, 2, &used2) ||
		(c->has_doclen_col && used2 < (uint64) bh->bytelen &&
		 !bm25_for_cols_fit(stream, bh->bytelen, cnt, 3, NULL)))
	{
		UnlockReleaseBuffer(buf);
		c->curblk = InvalidBlockNumber;
		c->blkcount = 0;
		c->cur = 0;
		c->docid = UINT64_MAX;
		return;
	}

	/* copy the block's FOR payload so tf/dl bytes stay valid after we unlock */
	c->blkbuf = (unsigned char *) palloc(bh->bytelen);
	memcpy(c->blkbuf, stream, bh->bytelen);
	/* lazy phrase gate: keep this block's positions column (decoded only if a
	 * doc of this block reaches the gate).  posbytelen == 0 means the block
	 * carries no positions; the gate then reports "unknown" (see phrase_gate) */
	if (c->want_pos && bh->posbytelen > 0)
	{
		c->posbuf = (unsigned char *) palloc(bh->posbytelen);
		memcpy(c->posbuf, stream + bh->bytelen, bh->posbytelen);
		c->posbytelen = bh->posbytelen;
	}

	/* eagerly decode ONLY docids (gaps); record tf/dl column offsets for lazy
	 * per-posting access -- pruned blocks never touch tf/dl */
	glen = bm25_for_unpack(c->blkbuf, cnt, gaps);
	tflen = bm25_for_bytelen(c->blkbuf + glen, cnt);
	c->tfoff = (uint32) glen;
	c->dloff = (uint32) (glen + tflen);	/* v3: doclen column follows tf; unused for v4 */
	/*
	 * A cursor on a v3 segment (no sidecar) reads |D| from a third column.  A
	 * block with only two -- a segment merged by 1.5.0-1.5.2, written without
	 * the doclen column but with no sidecar either (CHANGELOG 1.5.3) -- has
	 * none: reading it ran past the copied block.  bm25_decode_term detects
	 * the column count per block; here a two-column block on a v3 cursor
	 * scores every posting with the block's min length (wand_inline_dl).
	 * Those scores are approximate; 1.5.3's advice to REINDEX such segments
	 * stands.
	 */
	c->blk_no_dl = c->has_doclen_col && used2 == (uint64) bh->bytelen;

	base = ((uint64) bh->first_docid_hi << 32) | bh->first_docid_lo;
	for (i = 0; i < cnt; i++)
	{
		base += gaps[i];		/* first gap is 0 from first_docid */
		c->docids[i] = base;
	}
	c->blkcount = cnt;
	c->blk_max_tf = bh->max_tf;
	c->blk_min_dl = bh->min_doclen;
	c->cur = 0;
	c->docid = c->docids[0];
	/* advance the resume pointer to the next block (or next page).  Skip past
	 * BOTH the three FOR columns (bytelen) and the trailing positions column
	 * (posbytelen) -- the WAND scan never decodes positions, but it must step
	 * over them to find the next block's header. */
	{
		char	   *nextp = (char *) MAXALIGN((char *) (bh + 1) + bh->bytelen + bh->posbytelen);

		if (bm25_fits(nextp, sizeof(BM25BlockHdr), pend) &&
			c->nread + cnt < (int) c->df)
			c->curoff = (uint32) (nextp - (char *) page);
		else
		{
			c->curblk = BM25PageGetOpaque(page)->nextblk;
			c->curoff = MAXALIGN(SizeOfPageHeaderData);
		}
		/*
		 * The current page's last block was just taken: the cursor's next read
		 * is the next page of the chain, known now (1.11.0); prefetched only
		 * when the chain jumps (bm25_chain_prefetch).  Not issued on a page
		 * the cursor will keep reading, where the link may never be followed.
		 */
		if (c->curblk != BufferGetBlockNumber(buf) && c->nread + cnt < (int) c->df)
			bm25_chain_prefetch(c->index, BufferGetBlockNumber(buf), c->curblk);
	}
	c->nread += cnt;
	UnlockReleaseBuffer(buf);
}

/* Prime the cursor at the term's first block and load it. */
static void
wand_prime(WandCursor *c)
{
	c->blkbuf = NULL;
	c->curblk = c->firstblk;
	c->curoff = c->firstoff;
	c->nread = 0;
	if (c->firstblk == InvalidBlockNumber || c->df == 0)
	{
		c->blkcount = 0;
		c->cur = 0;
		c->docid = UINT64_MAX;
		return;
	}
	wand_load_block(c);
	/* seek to this cursor's docid range start (parallel worker slice); for the
	 * serial path docid_lo == 0 so this is a no-op */
	if (c->docid_lo > 0 && c->docid != UINT64_MAX)
		wand_seek(c, c->docid_lo);
	else
		wand_skip_own_tombstoned(c);
}

/*
 * The length a block's score bound assumes, from its header.  The header was
 * computed from the lengths the segment stores.  Where those are exact but
 * scored rounded, rounding the header's length is not enough: it can lie above
 * max_tf * |D| / tf for the rounded |D| of a posting.  Rounding takes less than a
 * ninth off a length, so take that much off the header's.
 */
static inline double
wand_bound_doclen(const WandCursor *c, uint32 min_doclen)
{
	if (!c->rounded)
		return (double) min_doclen;
	if (c->has_doclen_col)
		return (double) ((uint64) min_doclen * 8 / 9);
	return (double) fts_byte_to_doclen(fts_doclen_to_byte(min_doclen));
}

/* The block-max contribution upper bound for the current 128-block.
 * Uses the block's max_tf AND min |D|: impact is increasing in tf and
 * decreasing in |D|, so impact(max_tf, min_dl) is a sound (and much tighter
 * than the shortest-possible-doc) upper bound for every posting in the block.
 *
 * SOUNDNESS with the v4 doclen sidecar: scoring reads the QUANTIZED doclen
 * (fts_byte_to_doclen, which truncates -> the effective |D| is <= the exact
 * |D|, i.e. a doc can score HIGHER than its exact length implies).  The block
 * header stores the EXACT min |D| from build time; using it directly would make
 * the bound too small (a quantized-down doc could out-score the bound and be
 * wrongly skipped -- WAND unsoundness that misses true top-k docs on multi-term
 * AND).  wand_bound_doclen() gives a length no larger than any scoring can use.
 *
 * The expression is wand_contrib_cur's, operation for operation, at (max tf,
 * min |D|): the order a double expression is evaluated in changes its last
 * bit, and this used idf * mtf * (k1 + 1) where the score uses
 * (idf * (k1 + 1)) * tf, which put the bound one ulp BELOW the score of the
 * block's own (max tf, min |D|) posting in ~0.02% of blocks (found by
 * test/cbmc bound_harness; CHANGELOG 1.16.0).  bestfirst_collect's bound
 * already used the score's order. */
static inline double
wand_block_max_contrib(WandCursor *c)
{
	double		mtf = (double) c->blk_max_tf;
	double		mindl = wand_bound_doclen(c, c->blk_min_dl);

	return c->idf_k1p1 * mtf / (mtf + c->k1_1mb + c->k1b_inv_avgdl * mindl);
}

/* True if the cursor's CURRENT docid is tombstoned in the cursor's OWN
 * segment.  Tombstones are per-segment, so a cursor must ignore only its own
 * segment's deletions -- a reused heap TID that is live in another segment or
 * the pending list must still be produced by the segments that legitimately
 * contain it. */
static inline bool
wand_cur_own_tombstoned(WandCursor *c)
{
	if (c->tombs == NULL || !c->tombs->hasany || c->docid == UINT64_MAX)
		return false;
	if (c->segidx >= c->tombs->nseg || !c->tombs->present[c->segidx])
		return false;
	/* Forward-resume cursor: the WAND scan feeds this cursor docids in
	 * monotonically non-decreasing order, so sm_contains resumes the chunk
	 * walk from the last located chunk instead of head-walking from chunk 0.
	 * This is O(1) amortized even when the segment carries millions of
	 * tombstones (the tombstone-bloat pathology). */
	return sm_contains(&c->tombs->maps[c->segidx], c->docid,
					   &c->tombcursor);
}

/* After the current docid is (re)positioned, skip forward over any docids
 * deleted in this cursor's own segment.  Loads successive blocks as needed;
 * wand_load_block does not itself skip, so there is no recursion. */
static inline void
wand_skip_own_tombstoned(WandCursor *c)
{
	while (wand_cur_own_tombstoned(c))
	{
		c->cur++;
		if (c->cur < c->blkcount)
			c->docid = c->docids[c->cur];
		else
			wand_load_block(c);
	}
	/* enforce the worker's docid range upper bound: past it, this cursor is
	 * done (its slice ends before docid_hi; another worker owns the rest) */
	if (c->docid >= c->docid_hi)
		c->docid = UINT64_MAX;
}

/* Advance the cursor to the next posting, loading the next block if needed. */
static void
wand_next(WandCursor *c)
{
	c->cur++;
	if (c->cur < c->blkcount)
		c->docid = c->docids[c->cur];
	else
		wand_load_block(c);		/* stream the next block of this term */
	wand_skip_own_tombstoned(c);
}

/* |D| of posting i of a v3 cursor's current block, from its inline column.
 * A block without one (wand_load_block's blk_no_dl) uses the header's min
 * length: the length its block bound assumes (wand_block_max_contrib,
 * bestfirst_collect), so every posting still scores at or below the bound. */
static inline uint64
wand_inline_dl(const WandCursor *c, int i)
{
	uint32		dl = c->blk_no_dl ? c->blk_min_dl : bm25_for_get(c->blkbuf + c->dloff, i);

	return c->rounded ? fts_byte_to_doclen(fts_doclen_to_byte(dl)) : dl;
}

/* Exact BM25 contribution of the current posting.  tf and |D| are extracted
 * from the block's still-packed FOR columns ON DEMAND (bm25_for_get) -- only
 * for postings actually scored, so pruned blocks never decode tf/dl. */
static inline double
wand_contrib_cur(WandCursor *c)
{
	double		tf = (double) bm25_for_get(c->blkbuf + c->tfoff, c->cur);
	double		dl = c->has_doclen_col
		? (double) wand_inline_dl(c, c->cur)	/* v3: inline */
		: (double) bm25_doclen_cursor_lookup(&c->doclenc, c->docid);	/* v4: sidecar */
	double		norm = tf + c->k1_1mb + c->k1b_inv_avgdl * dl;

	return c->idf_k1p1 * tf / norm;
}

/*
 * Skip the cursor past the rest of its current 128-block: load the next block.
 * Sound to call ONLY when this cursor is the single one at/before the pivot
 * (its block is then a contiguous docid run that blocksum bounded whole, and no
 * other cursor holds a docid in the block's range).  The abandoned block never
 * had its tf/doclen decoded (block-max pruning pays only for docids), so this
 * is O(1) amortized and is what keeps common-term BMW fast.  Always makes
 * forward progress.
 */
static void
wand_skip_block(WandCursor *c)
{
	wand_load_block(c);
	wand_skip_own_tombstoned(c);
}

/*
 * Advance the cursor's paging state (curblk/curoff/nread) past whole 128-blocks
 * whose docids are all < target, reading only block HEADERS (no FOR decode).
 * A block is entirely below target when the NEXT block's first_docid <= target
 * (blocks are docid-ordered); the last block on a chain we cannot prove-skip
 * this way, so we stop and let the caller decode it.  This is what lets a seek
 * over a high-df term skip hundreds of thousands of postings without decoding.
 */
static void
wand_skip_blocks(WandCursor *c, uint64 target)
{
	while (c->curblk != InvalidBlockNumber && c->nread < (int) c->df)
	{
		Buffer		buf;
		Page		page;
		char	   *p,
				   *pend;
		BlockNumber nextblk;
		bool		stopped = false;

		CHECK_FOR_INTERRUPTS();	/* between posting-list pages, no buffer lock held: safe to unwind */
		buf = ReadBuffer(c->index, c->curblk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		pend = bm25_page_data_end(page);
		nextblk = BM25PageGetOpaque(page)->nextblk;
		p = (char *) page + c->curoff;
		while (bm25_fits(p, sizeof(BM25BlockHdr), pend) && c->nread < (int) c->df)
		{
			BM25BlockHdr *bh = (BM25BlockHdr *) p;
			char	   *nextp;

			if (bh->count == 0 ||
				(uint64) bh->bytelen + bh->posbytelen >
				(uint64) (pend - (char *) (bh + 1)))
			{
				/* empty tail, or a block running past the page (torn or
				 * recycled): stop, and let wand_load_block's guard end the
				 * chain.  Checked before nextp exists (AGENTS.md rule 16). */
				stopped = true;
				break;
			}
			nextp = (char *) MAXALIGN((char *) (bh + 1) + bh->bytelen + bh->posbytelen);
			/*
			 * The term's LAST block is never prove-skipped: posting chains of
			 * consecutive terms share pages, so the header after this term's
			 * last block belongs to the NEXT term and its first_docid says
			 * nothing about this one.  Reading it as "our next block" skipped a
			 * whole live block whenever the next term started at a lower docid
			 * -- the final postings of the term were never scored.  Stop and
			 * let the caller decode it (the same rule wand_load_block uses to
			 * end the chain: nread + count reaching df).  See CHANGELOG 1.9.0.
			 */
			if (c->nread + (int) bh->count >= (int) c->df)
			{
				stopped = true;
				break;
			}
			/* can we prove this whole block is < target? need the next block's
			 * first_docid (on this page) to be <= target. */
			/* The following header may belong to a different term when this is
			 * the final block in this term's posting list.  Its first_docid cannot
			 * prove this block is below target. */
			if (c->nread + (int) bh->count < (int) c->df &&
				bm25_fits(nextp, sizeof(BM25BlockHdr), pend))
			{
				BM25BlockHdr *nb = (BM25BlockHdr *) nextp;
				uint64		nbfirst = ((uint64) nb->first_docid_hi << 32) | nb->first_docid_lo;

				if (nbfirst <= target)
				{
					/* whole block < target: skip it (headers only) */
					c->nread += (int) bh->count;
					c->curoff = (uint32) (nextp - (char *) page);
					p = nextp;
					continue;
				}
			}
			/* this block may contain target (or is the page's last block): stop
			 * so the caller decodes from here */
			stopped = true;
			break;
		}
		if (!stopped)
		{
			/* consumed all blocks on this page as skippable; move to next page */
			c->curblk = nextblk;
			c->curoff = MAXALIGN(SizeOfPageHeaderData);
			UnlockReleaseBuffer(buf);
			continue;
		}
		UnlockReleaseBuffer(buf);
		return;
	}
}

/* Advance a cursor to the first posting with docid >= target (or exhaust). */
static void
wand_seek(WandCursor *c, uint64 target)
{
	if (c->docid >= target)
	{
		wand_skip_own_tombstoned(c);
		return;
	}
	/* first, fast-forward within the current (already-decoded) block's docids */
	while (c->cur < c->blkcount && c->docids[c->cur] < target)
		c->cur++;
	if (c->cur < c->blkcount)
	{
		c->docid = c->docids[c->cur];
		wand_skip_own_tombstoned(c);
		return;
	}
	/* current block exhausted: skip whole undecoded blocks by header, then
	 * load the block containing target and land on it */
	wand_skip_blocks(c, target);
	for (;;)
	{
		wand_load_block(c);
		if (c->docid == UINT64_MAX)
			return;
		while (c->cur < c->blkcount && c->docids[c->cur] < target)
			c->cur++;
		if (c->cur < c->blkcount)
		{
			c->docid = c->docids[c->cur];
			wand_skip_own_tombstoned(c);
			return;
		}
		/* target beyond this block; loop to load/skip the next */
	}
}

/*
 * DocidFilter: an optional docid-membership gate for the ranked scan.
 *
 * A candidate doc may enter the top-k heap only if its docid is a member.
 * `docids` is sorted ascending (membership = binary search).  A NULL filter
 * means "admit everything" -- the pure-OR fast path, where the term
 * disjunction the WAND engine ranks IS the boolean match set, so no gating is
 * needed and there is zero overhead.  For any non-pure-OR query (AND/NOT/
 * PHRASE/prefix/fuzzy/regex) the filter carries the exact @@@ boolean match
 * set (from bm25_collect_matches), so the ranked traversal -- otherwise
 * disjunctive -- returns only docs @@@ accepts.
 */
typedef struct DocidFilter
{
	const uint64 *docids;		/* sorted ascending, or NULL for "admit all" */
	int			n;
} DocidFilter;

/* True if docid is admitted by the filter (NULL filter admits everything). */
static inline bool
docid_admitted(const DocidFilter *f, uint64 docid)
{
	int			lo,
				hi;

	if (f == NULL || f->docids == NULL)
		return true;			/* pure-OR fast path: no gating */
	lo = 0;
	hi = f->n - 1;
	while (lo <= hi)
	{
		int			mid = lo + (hi - lo) / 2;
		uint64		v = f->docids[mid];

		if (v == docid)
			return true;
		else if (v < docid)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return false;
}

/*
 * fts_query_is_pure_or: true iff the query's boolean structure is a plain
 * disjunction of plain terms -- only OR operators, and every operand is an
 * exact term (no PREFIX/FUZZY/REGEX flag, no AND/NOT/PHRASE).  For such a
 * query the WAND term-disjunction == the @@@ match set, so the ranked scan
 * needs no membership filter.  Any other shape (AND/NOT/PHRASE, or a
 * prefix/fuzzy/regex operand, whose contribution the scorer flattens but @@@
 * evaluates as a set) is NOT pure OR and must be filtered.
 */
static bool
fts_query_is_pure_or(FtsQuery q)
{
	uint32		i;

	if (q == NULL || q->nitems == 0)
		return true;
	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			/* a term:LABEL leaf matches only in its zones, which the index
			 * cannot see (labels live in the heap ftsdoc): not pure (1.11.0;
			 * before, ranked term:A returned documents without an A zone) */
			if (it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX |
							 FTS_QF_WEIGHTED))
				return false;
		}
		else					/* operator */
		{
			if (it->op != FTS_OP_OR)
				return false;
		}
	}
	return true;
}

/*
 * fts_query_is_pure_boolean: true iff the query is a boolean combination
 * (AND/OR/NOT, no PHRASE/NEAR) of PLAIN term operands (no PREFIX/FUZZY/REGEX).
 * For such a query, a doc's @@@ membership is a pure function of WHICH query
 * terms are present in the doc -- exactly what the WAND scan knows at each
 * pivot (which cursors sit at the pivot docid).  So membership can be decided
 * LAZILY at heap-admission time by evaluating the query's RPN over term
 * presence, instead of pre-collecting the whole @@@ match set.
 *
 * Broader than fts_query_is_pure_or (which is the all-OR special case).  Any
 * PHRASE/NEAR operator, or any prefix/fuzzy/regex operand, is NOT pure boolean
 * -- those need positions or term-expansion the cursor-presence test cannot
 * see, so they keep the collect+recheck+DocidFilter path.
 */
static bool
fts_query_is_pure_boolean(FtsQuery q)
{
	uint32		i;

	if (q == NULL || q->nitems == 0)
		return true;
	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			/* term:LABEL: presence in the index is not a match (see
			 * fts_query_is_pure_or) */
			if (it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX |
							 FTS_QF_WEIGHTED))
				return false;
		}
		else					/* operator */
		{
			if (it->op != FTS_OP_AND && it->op != FTS_OP_OR &&
				it->op != FTS_OP_NOT)
				return false;	/* PHRASE/NEAR */
		}
	}
	return true;
}

/*
 * BoolGate: lazy boolean @@@ membership over term presence at a pivot docid.
 *
 * For a pure-boolean query (see fts_query_is_pure_boolean) the DocidFilter's
 * pre-collected match set is unnecessary: at each scored pivot the WAND scan
 * already knows which query terms are present (a cursor sits at pivot_docid).
 * `present[t]` (indexed by the ordinal VAL/term index that fts_query_terms
 * assigns) is set by the caller, then bool_gate_admits evaluates the query's
 * RPN with each VAL leaf = present[its term index] and AND/OR/NOT combining.
 * This is the exact @@@ truth value for the doc, computed WITHOUT a collect
 * pass.  `q` is pure boolean, so the stack machine mirrors fts_doc_matches's
 * boolean cases (no phrase, no prefix/fuzzy/regex leaves).
 */
typedef struct PhraseGate PhraseGate;

typedef struct BoolGate
{
	FtsQuery	q;				/* pure-boolean query (NULL => no RPN gate) */
	bool	   *present;			/* present[termidx], nterms entries */
	bool	   *stack;			/* scratch RPN stack, nitems entries */
	int			nterms;
	PhraseGate *phrase;			/* lazy phrase gate (q == NULL then), or NULL */
}			BoolGate;

static bool phrase_gate_admits(PhraseGate *g, WandCursor *cursors, int nterms,
							   uint64 pivot_docid);

/*
 * Evaluate the pure-boolean query's RPN over the current present[] flags.
 * Leaf VAL i (i = ordinal among VAL items) is true iff present[i]; AND/OR/NOT
 * combine.  Returns the doc's @@@ membership.  NULL gate admits everything.
 */
static inline bool
bool_gate_admits(const BoolGate *g)
{
	FtsQuery	q;
	bool	   *st;
	int			top = 0;
	int			vi = 0;
	uint32		i;

	if (g == NULL || g->q == NULL)
		return true;
	q = g->q;
	st = g->stack;
	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
			st[top++] = g->present[vi++];
		else if (it->op == FTS_OP_NOT)
			st[top - 1] = !st[top - 1];
		else if (it->op == FTS_OP_AND)
		{
			st[top - 2] = st[top - 2] && st[top - 1];
			top--;
		}
		else					/* FTS_OP_OR */
		{
			st[top - 2] = st[top - 2] || st[top - 1];
			top--;
		}
	}
	return top == 1 ? st[0] : false;
}

/*
 * Fill the gate's present[] from which cursors sit at `pivot_docid`, then
 * evaluate.  A term is present iff ANY of its (per-segment) cursors is at the
 * pivot.  NULL gate admits everything (pure-OR / DocidFilter path).
 */
static inline bool
bmw_gate_admits(BoolGate *g, WandCursor *cursors, int nterms, uint64 pivot_docid)
{
	int			i;

	if (g == NULL)
		return true;
	if (g->phrase != NULL)
		return phrase_gate_admits(g->phrase, cursors, nterms, pivot_docid);
	if (g->q == NULL)
		return true;
	for (i = 0; i < g->nterms; i++)
		g->present[i] = false;
	for (i = 0; i < nterms; i++)
		if (cursors[i].docid == pivot_docid)
			g->present[cursors[i].termidx] = true;
	return bool_gate_admits(g);
}

/* Fixed tie order keeps floating-point score addition stable across WAND
 * seek paths and adaptive top-k passes. */
static inline bool
wand_cursor_before(const WandCursor *a, const WandCursor *b)
{
	if (a->docid != b->docid)
		return a->docid < b->docid;
	if (a->termidx != b->termidx)
		return a->termidx < b->termidx;
	return a->segidx < b->segidx;
}

/*
 * Lazy phrase gate (1.9.1).  For a ranked pure phrase chain over a positions=on
 * index, WAND ranks the bag of words and this gate decides heap admission by
 * checking adjacency for the ONE pivot doc, from the positions column of the
 * block each phrase-term cursor is already sitting on -- instead of building
 * the full phrase match set before ranking (bm25_collect_matches), which was
 * ~60% of a ranked phrase query.  Same predicate as bm25_phrase_eval_seg (all
 * terms present, then fts_phrase_step_pos chained over the step distances),
 * so the admitted set -- and therefore the top-k -- is identical.
 */
struct PhraseGate
{
	int			npt;			/* phrase terms, in phrase order */
	int			term[FTS_QUERY_MAX_PHRASE_TERMS];	/* fts_query_terms ordinal of each */
	uint32		step[FTS_QUERY_MAX_PHRASE_TERMS];	/* distance joining term i to i+1 */
	bool		exact[FTS_QUERY_MAX_PHRASE_TERMS];	/* step i is an exact <N> gap */
	uint32	   *acc;			/* scratch, BM25_PHRASE_POSBUF each */
	uint32	   *tmp;
	uint32	   *right;
	bool		unknown;		/* a block lacked positions: answer not knowable here */
};

/*
 * Make c->posoff valid for the current block: posoff[i] = Sum(tf[0..i-1]), the
 * start of posting i's run in the positions column.  Done once per block, and
 * only for a block whose doc reaches the gate.  Returns false if the block has
 * no positions or its column disagrees with the tf column (the same exact-
 * length check bm25_decode_term applies); the caller then reports "unknown".
 */
static bool
wand_block_pos_index(WandCursor *c)
{
	uint64		tfs[BM25_BLOCK_SIZE];
	Size		sumtf = 0;
	Size		need;
	unsigned int pw;
	int			i;

	if (c->posdecoded)
		return true;
	if (c->posbuf == NULL || c->posbytelen == 0 || c->blkcount <= 0)
		return false;
	bm25_for_unpack(c->blkbuf + c->tfoff, c->blkcount, tfs);
	for (i = 0; i < c->blkcount; i++)
	{
		c->posoff[i] = (int) sumtf;
		if (tfs[i] > (uint64) INT_MAX || sumtf + (Size) tfs[i] > (Size) INT_MAX)
			return false;		/* corrupt tf column: bounded before it can wrap */
		sumtf += (Size) tfs[i];
	}
	c->posoff[c->blkcount] = (int) sumtf;
	pw = c->posbuf[0];
	need = (pw == 0) ? 1 : (Size) 1 + ((sumtf * pw + 7) / 8);
	/* every value read below lies inside [1, need): bm25_for_get touches only
	 * the bytes covering its bits for a width <= 64 */
	if (pw > 64 || need > (Size) c->posbytelen)
		return false;
	c->posdecoded = true;
	return true;
}

/* Decode the current posting's positions (its slice of the block's column,
 * un-delta'd) into out[]; returns the count, or -1 if it exceeds cap. */
static int
wand_cur_positions(WandCursor *c, uint32 *out, int cap)
{
	int			lo = c->posoff[c->cur];
	int			n = c->posoff[c->cur + 1] - lo;
	uint32		run = 0;
	int			t;

	if (n > cap)
		return -1;
	for (t = 0; t < n; t++)
	{
		run += (uint32) bm25_for_get(c->posbuf, lo + t);	/* delta resets per posting */
		out[t] = run;
	}
	return n;
}

/*
 * Adjacency for one segment's cursors pc[0..npt-1], all sitting on the same
 * docid.  Exactly bm25_phrase_eval_seg's per-doc test.  Sets g->unknown when
 * a block lacks positions or a posting exceeds BM25_PHRASE_POSBUF (the cases
 * that make the collect path fall back too).
 */
static bool
phrase_gate_adjacent(PhraseGate *g, WandCursor **pc)
{
	int			t,
				nacc;

	for (t = 0; t < g->npt; t++)
		if (!wand_block_pos_index(pc[t]))
		{
			g->unknown = true;
			return false;
		}
	nacc = wand_cur_positions(pc[0], g->acc, BM25_PHRASE_POSBUF);
	for (t = 1; t < g->npt && nacc > 0; t++)
	{
		int			nt = wand_cur_positions(pc[t], g->right, BM25_PHRASE_POSBUF);
		int			nout = 0;

		if (nt < 0)
		{
			nacc = -1;
			break;
		}
		fts_phrase_step_pos(g->acc, nacc, g->right, nt, g->step[t - 1], g->exact[t - 1], g->tmp, &nout);
		memcpy(g->acc, g->tmp, nout * sizeof(uint32));
		nacc = nout;
	}
	if (nacc < 0)
	{
		g->unknown = true;		/* a posting beyond BM25_PHRASE_POSBUF: the collect
								 * path bails to recheck there too */
		return false;
	}
	return nacc > 0;
}

/*
 * Admit pivot_docid iff, in some segment, every phrase term has a cursor on it
 * and the positions are adjacent -- the union over segments that
 * bm25_collect_matches builds.  (A live docid has postings in one segment
 * only, so the segment match is defence in depth -- the phrase_gate test
 * cannot tell it apart from matching any segment; looping over term 0's
 * cursors keeps this exact without relying on that.)
 * Once g->unknown is set the result is discarded and recomputed on the
 * collect path, so admit nothing further.
 */
static bool
phrase_gate_admits(PhraseGate *g, WandCursor *cursors, int nterms, uint64 pivot_docid)
{
	WandCursor *pc[FTS_QUERY_MAX_PHRASE_TERMS];
	int			i0;

	if (g->unknown)
		return false;
	for (i0 = 0; i0 < nterms; i0++)
	{
		int			t;
		bool		all = true;

		if (cursors[i0].termidx != g->term[0] || cursors[i0].docid != pivot_docid)
			continue;
		pc[0] = &cursors[i0];
		for (t = 1; t < g->npt && all; t++)
		{
			int			i;

			pc[t] = NULL;
			for (i = 0; i < nterms; i++)
				if (cursors[i].termidx == g->term[t] &&
					cursors[i].segidx == pc[0]->segidx &&
					cursors[i].docid == pivot_docid)
				{
					pc[t] = &cursors[i];
					break;
				}
			all = (pc[t] != NULL);
		}
		if (all && phrase_gate_adjacent(g, pc))
			return true;
		if (g->unknown)
			return false;
	}
	return false;
}

/*
 * fts_search_wand: exact top-k identical to the accumulate path, but using
 * document-at-a-time WAND so that documents which cannot enter the current
 * top-k are skipped via the per-term max-contribution bounds.  Returns the
 * number of (tid, score) results written to *out (palloc'd), capped at k.
 *
 * `filter` (may be NULL) gates heap admission by docid membership: a
 * fully-scored candidate enters the top-k only if the filter admits its docid.
 * This threads the exact @@@ boolean match set into the proven single-pass
 * WAND/MaxScore traversal WITHOUT changing the traversal or the block-skip /
 * threshold math -- filtered docs simply never reach the heap (and so never
 * raise the threshold).
 */
/*
 * A document's score is the sum of its terms' contributions IN QUERY-TERM
 * ORDER, on every path (1.11.0).  Floating-point addition is not associative:
 * BMW summed in cursor order, which its selection sort leaves arbitrary among
 * equal docids, so a 3-term score could differ in the last bit between two
 * traversals of the same query (the lazy phrase gate and the collect path
 * disagreed on 46 of 199 scores).  acc[] holds one slot per query term
 * (contributions are > 0: idf > 0 and tf >= 1); this adds the touched slots in
 * term order and clears them.
 */
static inline double
sum_term_order(double *acc, int nq)
{
	double		s = 0.0;
	int			t;

	for (t = 0; t < nq; t++)
		if (acc[t] != 0.0)
		{
			s += acc[t];
			acc[t] = 0.0;
		}
	return s;
}

/* one past the largest query-term ordinal among the cursors */
static int
cursors_nq(const WandCursor *cursors, int nterms)
{
	int			nq = 0,
				i;

	for (i = 0; i < nterms; i++)
		nq = Max(nq, cursors[i].termidx + 1);
	return nq;
}

static void
fts_search_bmw(WandCursor *cursors, int nterms, TopK *top, const DocidFilter *filter,
			   BoolGate *gate)
{
	int			t;
	int			nq = cursors_nq(cursors, nterms);
	double	   *acc = (double *) palloc0(Max(nq, 1) * sizeof(double));	/* alloc-ok: nq = query term count */

	/* prime each cursor with its first page */
	for (t = 0; t < nterms; t++)
		wand_prime(&cursors[t]);

	for (;;)
	{
		int			i,
					j;
		uint64		pivot_docid;
		double		maxsum;
		double		score;

		CHECK_FOR_INTERRUPTS();	/* per document-at-a-time step; cursor blocks are palloc'd copies, no lock held */

		/* selection-sort by docid and fixed term identity (nterms is small) */
		for (i = 0; i < nterms; i++)
			for (j = i + 1; j < nterms; j++)
				if (wand_cursor_before(&cursors[j], &cursors[i]))
				{
					WandCursor	tmp = cursors[i];

					cursors[i] = cursors[j];
					cursors[j] = tmp;
				}

		if (cursors[0].docid == UINT64_MAX)
			break;				/* all exhausted */

		/*
		 * WAND pivot: accumulate max_contrib in docid order until the running
		 * sum could exceed the threshold; that cursor's docid is the pivot.
		 */
		maxsum = 0.0;
		pivot_docid = UINT64_MAX;
		for (i = 0; i < nterms; i++)
		{
			if (cursors[i].docid == UINT64_MAX)
				break;
			maxsum += cursors[i].max_contrib;
			if (!topk_excludes(top, maxsum))
			{
				pivot_docid = cursors[i].docid;
				break;
			}
		}
		if (pivot_docid == UINT64_MAX)
			break;				/* no document can beat the threshold */

		/*
		 * Block-max WAND (BMW) refinement: the pivot passed the term-wide
		 * bound, but the *current blocks* may bound tighter.  Sum the per-block
		 * max contribution of every cursor whose docid <= pivot; if even that
		 * cannot beat the threshold, no document up to the pivot can enter the
		 * top-k, so skip the earliest cursor past its current 128-block instead
		 * of scoring.  Sound because block max_tf >= every tf in the block.
		 */
		if (top->n == top->k)
		{
			double		blocksum = 0.0;
			int			nle = 0;		/* cursors with docid <= pivot */
			int			lei = -1;		/* index of the (single) such cursor */

			for (i = 0; i < nterms; i++)
			{
				if (cursors[i].docid == UINT64_MAX)
					break;
				if (cursors[i].docid <= pivot_docid)
				{
					blocksum += wand_block_max_contrib(&cursors[i]);
					nle++;
					lei = i;
				}
			}
			if (topk_excludes(top, blocksum))
			{
				/*
				 * FAST PATH -- exactly one cursor is at/before the pivot AND
				 * no other term's cursor falls within that cursor's current
				 * block's docid range.  Then blocksum bounded the WHOLE block,
				 * every docid in it contains ONLY this term (all other cursors
				 * sit strictly past the block's last docid), so no document in
				 * the block -- even under a conjunctive/AND score -- can beat the
				 * threshold.  Skipping the entire block is exact and O(1).
				 *
				 * The block-range guard is essential for correctness with
				 * multi-term AND: "other cursors are past the PIVOT" does NOT
				 * imply "past the block"; a cursor at docid in (pivot, blocklast]
				 * means a document in the skipped range could contain BOTH terms
				 * and score sum-of-both -- which blocksum (one term) never
				 * bounded.  Skipping it then drops true top-k AND docs (the
				 * pre-existing multi-term AND recall gap).
				 *
				 * SAFE PATH -- two or more cursors sit at/before the pivot, OR a
				 * cursor overlaps the block's docid range: advance every cursor
				 * at-or-before the pivot to the earliest current block end + 1 (or
				 * the first later cursor), below.  The current-block bounds only
				 * cover postings through the earliest current block end; a later
				 * block before the pivot may have a higher contribution.
				 */
				bool		block_isolated = false;

				if (nle == 1 && cursors[lei].blkcount > 0)
				{
					uint64		blocklast = cursors[lei].docids[cursors[lei].blkcount - 1];

					block_isolated = true;
					for (i = 0; i < nterms; i++)
						if (i != lei && cursors[i].docid != UINT64_MAX &&
							cursors[i].docid <= blocklast)
						{
							block_isolated = false;
							break;
						}
				}
				if (block_isolated)
					wand_skip_block(&cursors[lei]);
				else
				{
					/*
					 * Block-max WAND skip (1.11.0).  blocksum bounds every
					 * document in [pivot, d) where d is the smallest of
					 *   - one past the last docid of any at-or-before cursor's
					 *     current block (beyond it that cursor's bound changes),
					 *   - the docid of the first cursor AFTER the pivot (from
					 *     there that term can add its contribution).
					 * No document below d can beat the threshold, so every
					 * at-or-before cursor may jump to d.  The 1.10.0 code
					 * advanced only to pivot+1, which on a two-common-term OR
					 * was ~240k seeks to score ~94k postings.  With the
					 * effective-length block bounds this branch is the common
					 * one, so the jump is what makes them pay off.
					 */
					uint64		skipto = UINT64_MAX;

					for (i = 0; i < nterms; i++)
					{
						if (cursors[i].docid == UINT64_MAX)
							continue;
						if (cursors[i].docid <= pivot_docid)
						{
							if (cursors[i].blkcount > 0)
							{
								uint64		last = cursors[i].docids[cursors[i].blkcount - 1];

								if (last + 1 < skipto)
									skipto = last + 1;
							}
							else if (pivot_docid + 1 < skipto)
								skipto = pivot_docid + 1;
						}
						else if (cursors[i].docid < skipto)
							skipto = cursors[i].docid;
					}
					/*
					 * No "always make progress" clamp to pivot + 1 (1.15.2,
					 * from jimdawdy-hub/pg_fts e4bba08): when an at-or-before
					 * cursor's current block ends before the pivot, skipto is
					 * at or below it, and a later block of that term may score
					 * the pivot higher than blocksum did -- jumping past the
					 * pivot dropped it unscored (a wrong top-k, test
					 * bmw_block_end).  Progress holds without it: that cursor
					 * sits at or below its block end, so it moves to skipto.
					 */
					for (i = 0; i < nterms; i++)
						if (cursors[i].docid != UINT64_MAX &&
							cursors[i].docid <= pivot_docid)
							wand_seek(&cursors[i], skipto);
				}
				continue;
			}
		}

		/* if the smallest docid equals the pivot, score it fully */
		if (cursors[0].docid == pivot_docid)
		{
			ItemPointerData tid;

			bm25_docid_to_tid(pivot_docid, &tid);

			for (i = 0; i < nterms; i++)
				if (cursors[i].docid == pivot_docid)
					acc[cursors[i].termidx] += wand_contrib_cur(&cursors[i]);
			score = sum_term_order(acc, nq);

			/* push into the top-k min-heap -- but only if the docid is admitted
			 * by the boolean match-set gate.  Two equivalent gates:
			 *  - DocidFilter (filter): binary-search a pre-collected @@@ set
			 *    (used for non-pure-boolean: phrase/near/prefix/fuzzy/regex).
			 *  - BoolGate (gate): evaluate the query's RPN LAZILY over which
			 *    terms have a cursor at the pivot (pure-boolean AND/NOT); no
			 *    collect pass.  For pure-OR both are NULL (admit all).
			 * A rejected doc does NOT count toward k and does NOT raise the
			 * threshold; the traversal and its block-skip math are unchanged
			 * (the threshold may just stay lower longer, costing pruning only,
			 * never correctness). */
			/* a doc that cannot enter a full heap never needs the gate -- for
			 * the lazy phrase gate that skips a positions decode */
			if (!topk_excludes(top, score) &&
				docid_admitted(filter, pivot_docid) &&
				bmw_gate_admits(gate, cursors, nterms, pivot_docid))
				topk_add(top, &tid, score);

			/* advance every cursor positioned at the pivot */
			for (i = 0; i < nterms; i++)
				if (cursors[i].docid == pivot_docid)
					wand_next(&cursors[i]);
		}
		else
		{
			/*
			 * Advance every cursor before the pivot up to pivot_docid.  Use a
			 * seek (block-skipping) rather than stepping one posting at a time:
			 * for a high-df term this skips entire 128-blocks whose docids are
			 * all below the pivot, instead of decoding hundreds of thousands of
			 * postings individually (the Q5/Q7 cost).
			 */
			for (i = 0; i < nterms; i++)
				if (cursors[i].docid < pivot_docid)
					wand_seek(&cursors[i], pivot_docid);
		}
	}

	/* release any still-loaded block buffers + doclen page directories */
	for (t = 0; t < nterms; t++)
	{
		if (cursors[t].blkbuf)
			pfree(cursors[t].blkbuf);
		if (cursors[t].posbuf)
			pfree(cursors[t].posbuf);
		if (cursors[t].posoff)
			pfree(cursors[t].posoff);
		cursors[t].blkbuf = NULL;
		cursors[t].posbuf = NULL;
		cursors[t].posoff = NULL;
		bm25_doclen_cursor_free(&cursors[t].doclenc);
	}

	pfree(acc);
}

/*
 * fts_search_maxscore: exact top-k via the MaxScore algorithm.  Cursors are
 * split into ESSENTIAL and NON-ESSENTIAL sets by ascending max_contrib: a
 * prefix of low-impact terms whose cumulative max_contrib cannot, by itself,
 * reach the current threshold is non-essential -- a document containing only
 * non-essential terms can never enter the top-k.  We therefore iterate
 * candidate docids from the ESSENTIAL cursors only (document-at-a-time over the
 * smallest essential docid), then add the non-essential terms' contributions by
 * seeking.  As the threshold rises, more terms become non-essential, so long
 * queries do progressively less work.  Complements BMW (which excels on short
 * queries); identical exact top-k.
 */
static void
fts_search_maxscore(WandCursor *cursors, int nterms, TopK *top,
					const DocidFilter *filter, BoolGate *gate)
{
	double	   *suffix;			/* suffix[i] = sum of max_contrib over [0, i) (a
								 * prefix sum; name kept for the diff) */
	int			t,
				i,
				j;
	int			first_essential;	/* cursors[first_essential..) are essential */
	int			nq = cursors_nq(cursors, nterms);
	double	   *acc = (double *) palloc0(Max(nq, 1) * sizeof(double));	/* alloc-ok: nq = query term count */

	suffix = (double *) palloc((nterms + 1) * sizeof(double));	/* alloc-ok: nterms = query term count */

	for (t = 0; t < nterms; t++)
		wand_prime(&cursors[t]);

	/* order cursors by ascending term-wide max_contrib (once; it is static) */
	for (i = 0; i < nterms; i++)
		for (j = i + 1; j < nterms; j++)
			if (cursors[j].max_contrib < cursors[i].max_contrib)
			{
				WandCursor	tmp = cursors[i];

				cursors[i] = cursors[j];
				cursors[j] = tmp;
			}
	/*
	 * prefix[i] = sum of max_contrib over cursors [0, i): the most the first i
	 * (lowest-impact) terms can add to any document.  1.10.0 used a SUFFIX sum
	 * here and declared term i non-essential when the terms AFTER it could not
	 * reach the threshold -- the wrong side: it then iterated candidates only
	 * from the high-impact terms and missed documents whose score came mostly
	 * from the "non-essential" ones.  Found by an exhaustive-reference check
	 * (bench/data_A_2026-10-07): a 4-term OR returned none of the true top-10.
	 */
	suffix[0] = 0.0;
	for (i = 0; i < nterms; i++)
		suffix[i + 1] = suffix[i] + cursors[i].max_contrib;

	first_essential = 0;

	for (;;)
	{
		uint64		cand = UINT64_MAX;
		double		score;

		CHECK_FOR_INTERRUPTS();	/* per document-at-a-time step; cursor blocks are palloc'd copies, no lock held */

		/* recompute the essential boundary from the current threshold: the
		 * longest low-impact prefix whose max_contrib sum cannot beat it is
		 * non-essential, because a document containing only those terms cannot
		 * enter the top-k */
		while (first_essential < nterms &&
			   topk_excludes(top, suffix[first_essential + 1]))
			first_essential++;

		/* smallest docid among essential cursors drives the iteration */
		for (i = first_essential; i < nterms; i++)
			if (cursors[i].docid < cand)
				cand = cursors[i].docid;
		if (cand == UINT64_MAX)
			break;				/* essential cursors exhausted */

		/* score cand: essential contributions + upper bound of non-essentials;
		 * the exact score is summed in query-term order (sum_term_order) */
		score = 0.0;
		for (i = first_essential; i < nterms; i++)
			if (cursors[i].docid == cand)
			{
				double		c = wand_contrib_cur(&cursors[i]);

				score += c;
				acc[cursors[i].termidx] += c;
			}

		/* early-exit check: essential score + every non-essential term's max
		 * (prefix sum over [0, first_essential)) <= threshold => cand cannot
		 * make the top-k, skip the non-essential lookups */
		if (topk_excludes(top, score + suffix[first_essential]))
			(void) sum_term_order(acc, nq);	/* clears acc */
		else
		{
			/* add exact non-essential contributions by seeking to cand */
			for (i = 0; i < first_essential; i++)
			{
				wand_seek(&cursors[i], cand);
				if (cursors[i].docid == cand)
					acc[cursors[i].termidx] += wand_contrib_cur(&cursors[i]);
			}
			score = sum_term_order(acc, nq);

			/* gate heap admission by the boolean match-set (DocidFilter for
			 * non-pure-boolean, or the lazy BoolGate over term-presence at cand
			 * for pure-boolean AND/NOT).  A rejected doc never enters the heap
			 * and never raises the threshold.  The essential/non-essential
			 * traversal (incl. the non-essential seeks above) is unchanged --
			 * only heap insertion is gated. */
			if (!topk_excludes(top, score) &&
				docid_admitted(filter, cand) &&
				bmw_gate_admits(gate, cursors, nterms, cand))
			{
				ItemPointerData tid;

				bm25_docid_to_tid(cand, &tid);
				topk_add(top, &tid, score);
			}
		}

		/* advance every essential cursor sitting at cand */
		for (i = first_essential; i < nterms; i++)
			if (cursors[i].docid == cand)
				wand_next(&cursors[i]);
	}

	for (t = 0; t < nterms; t++)
	{
		if (cursors[t].blkbuf)
			pfree(cursors[t].blkbuf);
		if (cursors[t].posbuf)
			pfree(cursors[t].posbuf);
		if (cursors[t].posoff)
			pfree(cursors[t].posoff);
		cursors[t].blkbuf = NULL;
		cursors[t].posbuf = NULL;
		cursors[t].posoff = NULL;
		bm25_doclen_cursor_free(&cursors[t].doclenc);
	}

	pfree(acc);
}

/*
 * Dispatch to the top-k algorithm best suited to the query shape.  The block
 * headers decide what to visit for one term (best-first) and for several
 * (windows).  The docid-order walks are for when those cannot be used or are
 * turned off: BMW for short queries, MaxScore for long ones.  All return the
 * identical exact top-k.
 */
/*
 * fts_search_dense1 (1.9.0, C2): exact top-k for ONE cursor (a single plain term
 * in a single segment) by scoring EVERY posting, without WAND.
 *
 * For a common term block-max WAND skips ~9% of blocks on real text (the bound
 * and the threshold sit ~12% apart on a flat impact plateau), so per posting it
 * pays a cursor sort, a pivot accumulation and a block-max bound check before
 * it scores -- control overhead that was the largest single cost of a
 * common-term ranked query after C1 (perf, 2026-10-01).  This loop instead
 * decodes each block's tf column once (bm25_for_unpack), reads each doclen
 * through the cursor's normal lookup (C1's slot array when resident), and keeps
 * a top-k min-heap.
 *
 * Exactness: every live posting is scored with the same arithmetic as
 * wand_contrib_cur, tombstoned docids are skipped exactly as wand_next does, and
 * the heap evicts by scored_worse (score, then TID), the order WAND uses -- so
 * the result is the same top-k, ties included.  It is the reference algorithm
 * WAND approximates.  Gated by pg_fts.dense_score_min_df (fts_search_wand).
 */
/*
 * Kept out of line deliberately.  Inlined into its one caller, this loop's
 * speed moved with unrelated code elsewhere in that function: the 1.9.1 phrase
 * gate adds nothing to it, yet a common-term top-10 went from 7.1-7.2 to
 * 7.5-7.9 ms on two hosts.  Out of line it measured 7.0-7.1 ms in 8 of 10
 * server starts and 7.6-7.9 in the other 2 (2026-10-06): a code-layout effect,
 * not an algorithmic one, so treat small changes here as needing a re-measure.
 */
pg_noinline static int
fts_search_dense1(WandCursor *c, int k, ScoredTid **out)
{
	TopK		top;
	uint64		tfs[BM25_BLOCK_SIZE];

	topk_init(&top, k);
	wand_prime(c);
	while (c->docid != UINT64_MAX)
	{
		int			i;

		CHECK_FOR_INTERRUPTS();	/* per 128-posting block; block is a palloc'd copy, no lock held */
		bm25_for_unpack(c->blkbuf + c->tfoff, c->blkcount, tfs);
		for (i = c->cur; i < c->blkcount; i++)
		{
			uint64		docid = c->docids[i];
			double		tf,
						dl,
						score;
			ItemPointerData tid;

			if (docid >= c->docid_hi)
				break;
			if (c->tombs != NULL && c->tombs->hasany)
			{
				c->cur = i;
				c->docid = docid;
				if (wand_cur_own_tombstoned(c))
					continue;
			}
			tf = (double) tfs[i];
			dl = c->has_doclen_col
				? (double) wand_inline_dl(c, i)
				: (double) bm25_doclen_cursor_lookup(&c->doclenc, docid);
			score = c->idf_k1p1 * tf / (tf + c->k1_1mb + c->k1b_inv_avgdl * dl);
			if (score < top.threshold)
				continue;		/* cannot enter: strictly below the k-th score */
			bm25_docid_to_tid(docid, &tid);
			topk_add(&top, &tid, score);
		}
		if (c->blkcount > 0 && c->docids[c->blkcount - 1] >= c->docid_hi)
			break;
		wand_load_block(c);
	}
	if (c->blkbuf)
		pfree(c->blkbuf);
	c->blkbuf = NULL;
	bm25_doclen_cursor_free(&c->doclenc);
	return topk_finish(&top, out);
}

/*
 * Best-first single-term top-k (1.11.0).
 *
 * With the effective-length block bound (bm25_write_postings) the per-block
 * score bound is tight: on 2.19M Wikipedia, a top-10 over `year` (735k
 * postings) needs only the 32 highest-bound blocks.  A docid-ordered walk
 * cannot use that -- its threshold starts at zero and rises slowly -- so:
 *
 *   pass 1  read every block HEADER of the term (24 bytes each, ~46 per page;
 *           the payload is not decoded) and record (page, offset, bound);
 *   pass 2  visit blocks in DESCENDING bound order, decode and score each one,
 *           and stop at the first block whose bound cannot beat the current
 *           k-th score.
 *
 * Exact: every unvisited block's bound is <= the k-th score already found, so
 * no unvisited posting can enter the heap (the heap evicts by scored_worse,
 * score then TID, the order every ranked path uses; a posting EQUAL to the
 * k-th score could still displace it by TID, so the stop test is strict).
 * Scoring arithmetic, tombstone skipping and the doclen lookup are the same
 * as fts_search_dense1, which stays as the reference this is tested against.
 *
 * Kept out of line deliberately (pg_noinline), for the same code-layout
 * reason as fts_search_dense1: inlined into bm25_topk_candidates_range, a hot
 * loop's speed moved with unrelated code in that function (1.9.1).
 */
typedef struct BestFirstBlock
{
	BlockNumber blk;
	uint32		nbefore;		/* the term's postings in earlier blocks */
	uint16		off;			/* byte offset of the block header on blk */
	uint16		grp;			/* fts_search_bestfirst_n: the block's cursor */
	uint64		first;			/* first docid of the block */
	float8		bound;
} BestFirstBlock;

/*
 * Binary max-heap on bound.  A full sort of the block list was 39% of a
 * common-term top-10 (perf), and only the first few dozen blocks are ever
 * visited: heapify is O(n) and each pop O(log n), so the order costs only what
 * is consumed.
 */
static void
bestfirst_siftdown(BestFirstBlock *v, int n, int i)
{
	for (;;)
	{
		int			l = 2 * i + 1,
					r = l + 1,
					m = i;
		BestFirstBlock t;

		if (l < n && v[l].bound > v[m].bound)
			m = l;
		if (r < n && v[r].bound > v[m].bound)
			m = r;
		if (m == i)
			return;
		t = v[i];
		v[i] = v[m];
		v[m] = t;
		i = m;
	}
}

/*
 * A block's bound from its score frontier, never above `bound`, the one from its
 * header.  Each pair is scored with wand_contrib_cur's expression, like there.
 */
static inline double
wand_frontier_bound(const WandCursor *c, const BM25BlockHdr *bh, double bound)
{
	const unsigned char *pairs;
	int			n = bm25_frontier_find((const unsigned char *) (bh + 1), bh->bytelen,
									   (int) bh->count, &pairs);
	double		most = 0.0;
	int			i;

	if (n == 0)
		return bound;
	for (i = 0; i < n; i++)
	{
		double		tf = (double) (i == 0 ? bh->max_tf : pairs[2 * i - 1]);
		double		dl = (double) fts_byte_to_doclen(pairs[2 * i]);

		most = Max(most, c->idf_k1p1 * tf / (tf + c->k1_1mb + c->k1b_inv_avgdl * dl));
	}
	return Min(most, bound);
}

/* Collect every block header of c's term.  Returns the count, or -1 if the
 * chain looks inconsistent (the caller then uses the docid-order path). */
static int
bestfirst_collect(WandCursor *c, BestFirstBlock **out)
{
	BlockNumber blk = c->firstblk;
	uint32		off = c->firstoff;
	int			nblocks = (int) ((c->df + BM25_BLOCK_SIZE - 1) / BM25_BLOCK_SIZE);
	int			n = 0;
	int			nread = 0;
	BlockNumber nrel = RelationGetNumberOfBlocks(c->index);
	BestFirstBlock *v;

	v = (BestFirstBlock *) palloc(Max(nblocks, 1) * sizeof(BestFirstBlock));	/* alloc-ok: one entry per 128 postings of ONE term */
	while (blk != InvalidBlockNumber && nread < (int) c->df)
	{
		Buffer		buf;
		Page		page;
		char	   *p,
				   *pend;
		BlockNumber next;

		CHECK_FOR_INTERRUPTS();
		if (blk >= nrel)
			break;
		buf = ReadBuffer(c->index, blk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		pend = bm25_page_data_end(page);
		next = BM25PageGetOpaque(page)->nextblk;
		/* this walk reads every page of the term's chain: read ahead along
		 * it (a one-page prefetch left a cold common-term top-10 36 ms in
		 * this loop against 10 ms for the dense path's windowed read-ahead) */
		bm25_chain_prefetch(c->index, blk, next);
		p = (char *) page + off;
		while (bm25_fits(p, sizeof(BM25BlockHdr), pend) && nread < (int) c->df)
		{
			BM25BlockHdr *bh = (BM25BlockHdr *) p;
			const char *stream = (const char *) (bh + 1);
			uint64		first = ((uint64) bh->first_docid_hi << 32) | bh->first_docid_lo;
			double		mtf = (double) bh->max_tf;
			double		mindl;

			if (bh->count == 0)
				break;			/* empty tail of the page */
			/* the callers rely on ascending docids to divide them up */
			if ((n > 0 && first <= v[n - 1].first) ||
				bh->count > (uint32) BM25_BLOCK_SIZE ||
				(uint64) bh->bytelen + bh->posbytelen > (uint64) (pend - stream) ||
				n >= nblocks)
			{
				UnlockReleaseBuffer(buf);
				pfree(v);
				return -1;		/* torn or recycled page: let the caller fall back */
			}
			mindl = wand_bound_doclen(c, bh->min_doclen);
			v[n].blk = blk;
			v[n].off = (uint16) (p - (char *) page);
			v[n].nbefore = (uint32) nread;
			v[n].grp = 0;
			v[n].first = first;
			/* the scoring expression of wand_contrib_cur, at (max tf, min
			 * length): the same operations in the same order, so the bound is
			 * never an ulp below a score it covers */
			v[n].bound = c->idf_k1p1 * mtf /
				(mtf + c->k1_1mb + c->k1b_inv_avgdl * mindl);
			v[n].bound = wand_frontier_bound(c, bh, v[n].bound);
			n++;
			nread += (int) bh->count;
			p = (char *) MAXALIGN(stream + bh->bytelen + bh->posbytelen);
		}
		UnlockReleaseBuffer(buf);
		blk = next;
		off = MAXALIGN(SizeOfPageHeaderData);
	}
	if (nread != (int) c->df)
	{
		pfree(v);
		return -1;				/* chain shorter/longer than df: fall back */
	}
	*out = v;
	return n;
}

/*
 * Best-first top-k over ONE term in one or more segments (1.14.0, I12): the
 * blocks of every cursor go into one max-heap on their exact bound, so the
 * visit order is the global one and the k-th score stops all segments at once.
 * Until 1.14.0 this path took one cursor only, and a single term with a cursor
 * per segment fell to MaxScore: on 2.19M rows a rare-term top-10 went from
 * 0.22 ms on one segment to 3.8 ms on seven, which is the state an index is in
 * under continuous inserts (each flush adds a level-0 segment until the tiered
 * merge runs).  `grp` carries the block's cursor.
 */
pg_noinline static int
fts_search_bestfirst_n(WandCursor *cs, int ncur, int k, ScoredTid **out)
{
	BestFirstBlock *v = NULL;
	int			nb = 0,
				bi,
				ci;
	TopK		best;
	uint64		tfs[BM25_BLOCK_SIZE];

	for (ci = 0; ci < ncur; ci++)
	{
		BestFirstBlock *one;
		int			n1 = bestfirst_collect(&cs[ci], &one);

		if (n1 < 0)
		{
			if (v)
				pfree(v);
			return -1;
		}
		if (n1 > 0)
		{
			int			j;

			v = v ? (BestFirstBlock *) repalloc(v, (Size) (nb + n1) * sizeof(BestFirstBlock))	/* alloc-ok: one entry per 128 postings of ONE term */
				: (BestFirstBlock *) palloc((Size) n1 * sizeof(BestFirstBlock));	/* alloc-ok: as above */
			for (j = 0; j < n1; j++)
			{
				v[nb + j] = one[j];
				v[nb + j].grp = (uint16) ci;
			}
			nb += n1;
		}
		pfree(one);
	}
	for (bi = nb / 2 - 1; bi >= 0; bi--)
		bestfirst_siftdown(v, nb, bi);
	topk_init(&best, k);

	while (nb > 0)
	{
		int			i;
		BestFirstBlock top = v[0];
		WandCursor *c = &cs[top.grp];

		/* every remaining block is bounded by top.bound: once that cannot beat
		 * the k-th score, nothing left can enter (strict, see above) */
		if (top.bound < best.threshold)
			break;
		v[0] = v[--nb];
		bestfirst_siftdown(v, nb, 0);
		CHECK_FOR_INTERRUPTS();
		/* prefetch the next block in visit order if it is on another page */
		if (nb > 0 && (v[0].blk != top.blk || v[0].grp != top.grp))
			PrefetchBuffer(cs[v[0].grp].index, MAIN_FORKNUM, v[0].blk);
		/* position the cursor on this block and decode it (wand_load_block
		 * reads the block at curblk/curoff and copies its payload) */
		c->curblk = top.blk;
		c->curoff = top.off;
		c->nread = 0;
		wand_load_block(c);
		if (c->blkcount == 0)
		{
			/* the block vanished (concurrent recycle): the caller's
			 * generation re-check restarts the scan; return what we have */
			break;
		}
		/* tombstone lookups resume forward only: re-seek per block (blocks are
		 * visited out of docid order) */
		if (c->tombs != NULL && c->tombs->hasany)
			bm25_tomb_seek(c->tombs, c->segidx, c->docids[0], &c->tombcursor);
		bm25_for_unpack(c->blkbuf + c->tfoff, c->blkcount, tfs);
		for (i = 0; i < c->blkcount; i++)
		{
			uint64		docid = c->docids[i];
			double		tf,
						dl,
						score;
			ItemPointerData tid;

			if (docid < c->docid_lo || docid >= c->docid_hi)
				continue;
			if (c->tombs != NULL && c->tombs->hasany)
			{
				c->cur = i;
				c->docid = docid;
				if (wand_cur_own_tombstoned(c))
					continue;
			}
			tf = (double) tfs[i];
			dl = c->has_doclen_col
				? (double) wand_inline_dl(c, i)
				: (double) bm25_doclen_cursor_lookup(&c->doclenc, docid);
			score = c->idf_k1p1 * tf / (tf + c->k1_1mb + c->k1b_inv_avgdl * dl);
			if (score < best.threshold)
				continue;
			bm25_docid_to_tid(docid, &tid);
			topk_add(&best, &tid, score);
		}
	}
	for (ci = 0; ci < ncur; ci++)
	{
		WandCursor *c = &cs[ci];

		if (c->blkbuf)
			pfree(c->blkbuf);
		c->blkbuf = NULL;
		if (c->posbuf)
			pfree(c->posbuf);
		c->posbuf = NULL;
		bm25_doclen_cursor_free(&c->doclenc);
	}
	if (v)
		pfree(v);
	return topk_finish(&best, out);
}

pg_noinline static int
fts_search_bestfirst1(WandCursor *c, int k, ScoredTid **out)
{
	return fts_search_bestfirst_n(c, 1, k, out);
}

/* GUC: ranked queries read all block headers first and visit the most promising
 * blocks first (fts_search_bestfirst_n, fts_search_windows). */
bool		pg_fts_bestfirst = true;

/*
 * Can the segment walk admit any document (CHANGELOG 1.14.3, Codeberg #6)?
 * An upper bound on bool_gate_admits at every pivot: a leaf is true iff its
 * term has a segment cursor, except that a leaf under an odd number of NOTs is
 * false (the RPN only grows as such a leaf falls).  At a real pivot each
 * present[] is at most this, so false here means the walk admits nothing --
 * `absent & (a | b)` returns at once instead of visiting every a/b posting
 * (a rejected pivot never raises the threshold, so nothing is pruned).
 * Pending documents are not part of the walk; the caller merges them in.
 */
static bool
bool_gate_may_admit(BoolGate *g, const WandCursor *cursors, int ncur)
{
	bool	   *odd = eval_not_parity(g->q);
	int			vi = 0;
	uint32		i;

	memset(g->present, 0, (Size) g->nterms * sizeof(bool));
	for (i = 0; i < (uint32) ncur; i++)
		g->present[cursors[i].termidx] = true;
	for (i = 0; i < g->q->nitems; i++)
	{
		if (g->q->items[i].type != FTS_QI_VAL)
			continue;
		if (odd[i])
			g->present[vi] = false;
		vi++;
	}
	pfree(odd);
	return bool_gate_admits(g);
}

/*
 * The driver of a pure-boolean query that is an AND at the root (ROADMAP I19a,
 * CHANGELOG 1.15.0): among the operands of the top-level AND chain, the
 * positive one (no NOT inside) whose leaves' summed df is smallest.  Every
 * match satisfies that operand, and a positive AND/OR tree of plain terms is
 * satisfied only by a document holding at least one of its leaves, so the
 * union of its leaves' postings enumerates every match.  Fills drv[termidx]
 * (VAL ordinal) for the driver's leaves and returns its cost (summed cursor
 * df); returns -1 when the root is not an AND or no operand is positive.
 */
static double
bool_gate_driver(const BoolGate *g, const WandCursor *cursors, int ncur, bool *drv)
{
	FtsQuery	q = g->q;
	int		   *ops = (int *) palloc(Max(q->nitems, 1) * sizeof(int));	/* alloc-ok: query items */
	int		   *start = (int *) palloc(Max(q->nitems, 1) * sizeof(int));	/* alloc-ok: query items */
	bool	   *pos = (bool *) palloc(Max(q->nitems, 1) * sizeof(bool));	/* alloc-ok: query items */
	int		   *vord = (int *) palloc(Max(q->nitems, 1) * sizeof(int));	/* alloc-ok: query items */
	double	   *tdf = (double *) palloc0(Max(g->nterms, 1) * sizeof(double));	/* alloc-ok: query term count */
	int			nops = query_and_operands(q, ops, start, pos);
	int			best = -1,
				vi = 0,
				j;
	double		bestcost = -1;
	uint32		i;

	for (i = 0; i < q->nitems; i++)
		vord[i] = (q->items[i].type == FTS_QI_VAL) ? vi++ : -1;
	for (j = 0; j < ncur; j++)	/* a term's df over all its segment cursors, once */
		if (cursors[j].termidx >= 0 && cursors[j].termidx < g->nterms)
			tdf[cursors[j].termidx] += cursors[j].df;
	for (j = 0; j < nops; j++)
	{
		int			n = ops[j];
		double		cost = 0;
		int			m;

		if (!pos[n])
			continue;
		for (m = start[n]; m <= n; m++)
			if (vord[m] >= 0 && vord[m] < g->nterms)
				cost += tdf[vord[m]];
		if (best < 0 || cost < bestcost)
		{
			best = n;
			bestcost = cost;
		}
	}
	if (best >= 0)
	{
		memset(drv, 0, (Size) g->nterms * sizeof(bool));
		for (j = start[best]; j <= best; j++)
			if (vord[j] >= 0)
				drv[vord[j]] = true;
	}
	pfree(ops);
	pfree(start);
	pfree(pos);
	pfree(vord);
	pfree(tdf);
	return best >= 0 ? bestcost : -1;
}

/*
 * Top-k over several terms, a window of docids at a time.
 *
 * All the terms' block headers are read first.  They cut each segment's docids
 * into windows, and no document in a window can score more than the sum of the
 * terms' largest block bounds there.  The windows with the largest sums are
 * visited first, which brings the k-th score close to its final value.  Then the
 * others follow in docid order, without those that cannot beat the k-th score.
 *
 * A visit collects candidates and then looks up the other terms for them, one
 * term at a time, dropping the candidates that cannot reach the k-th score any
 * more.  The candidates are
 *	 - the matches, where the caller has computed them (a DocidFilter);
 *	 - the documents with a term of the operand of an AND that has the fewest
 *	   postings (bool_gate_driver), or with the rarest word of a phrase; or
 *	 - the documents with one of the terms that are left after setting aside as
 *	   many of those with the lowest bounds in the window as cannot reach the
 *	   k-th score together.  This is MaxScore, with the bounds of the window
 *	   instead of the whole term's.
 * A visit works on arrays because the document-at-a-time walks spend most of
 * their time on finding the next document.
 *
 * A candidate's contributions are added up in the order the terms are looked at,
 * so the sum can differ from its score in the last bits and is compared with a
 * little slack.  The score itself is always summed in query-term order.
 */
#define FTS_WINDOW_BLOCKS	2	/* a window has at most this many blocks of a term */
#define FTS_WINDOWS_FIRST	32	/* windows visited by bound, before the others */
/* for the block headers of a query without drivers: half a byte per posting with
 * the windows */
#define FTS_WINDOW_MEMORY	(256.0 * 1024 * 1024)

typedef struct WindowTerm
{
	WandCursor *c;
	BestFirstBlock *hdr;		/* all the term's blocks in this segment */
	int			nhdr;
	int			from;			/* the block that covers the window's start */
	int			nblk;			/* how many of the blocks are in the window */
	int			loaded;			/* the block in c, or -1 */
	bool		scored;			/* sc is filled for that block */
	bool		required;		/* every match has this term */
	bool		excluded;		/* no match has it */
	bool		driver;			/* the drivers' documents include all matches */
	double		bound;			/* largest bound in the window; 0 if excluded */
	double		sc[BM25_BLOCK_SIZE];
} WindowTerm;

typedef struct WindowSeg
{
	WindowTerm *terms;			/* in query-term order, as their cursors */
	int			n;
} WindowSeg;

typedef struct Window
{
	uint64		lo,
				hi;				/* docids lo <= d < hi */
	double		bound;			/* -1 once visited */
	int			seg;			/* index into WindowScan.seg */
} Window;

typedef struct WindowScan
{
	WindowSeg  *seg;
	int			nseg;
	bool		driven;			/* the query has drivers */
	const DocidFilter *filter;
	bool		filtered;		/* take the candidates from the filter */
	BoolGate   *gate;
	double		slack;
	bool		byscore;		/* this visit drops candidates mostly by score */
	double		ntried;			/* candidates of the visits that did not, and */
	double		nleft;			/* how many of them had all required terms */
	WindowTerm **order;			/* the window's terms, as they are looked at */
	double	   *rest;
	int			maxcand;
	uint64	   *docid[2];		/* candidates, and a spare pair to merge into */
	double	   *score[2];
	TopK		top;
} WindowScan;

/* Bring block j of the term into its cursor. */
static inline void
window_load(WindowTerm *w, int j)
{
	if (w->loaded == j)
		return;
	w->c->curblk = w->hdr[j].blk;
	w->c->curoff = w->hdr[j].off;
	w->c->nread = (int) w->hdr[j].nbefore;
	wand_load_block(w->c);
	w->loaded = j;
	w->scored = false;
}

/* Score all postings of the block in the cursor. */
static void
window_score_block(WindowTerm *w)
{
	WandCursor *c = w->c;
	uint64		tfs[BM25_BLOCK_SIZE];
	int			i;

	if (w->scored || c->blkcount == 0)
		return;
	bm25_for_unpack(c->blkbuf + c->tfoff, c->blkcount, tfs);
	for (i = 0; i < c->blkcount; i++)
	{
		double		tf = (double) tfs[i];
		double		dl = c->has_doclen_col
			? (double) wand_inline_dl(c, i)
			: (double) bm25_doclen_cursor_lookup(&c->doclenc, c->docids[i]);

		w->sc[i] = c->idf_k1p1 * tf / (tf + c->k1_1mb + c->k1b_inv_avgdl * dl);
	}
	w->scored = true;
}

/* The index of the first of n ascending docids that is >= d, or n.  Without a
 * branch on the docids, which no predictor can guess. */
static inline int
window_find(const uint64 *docids, int n, uint64 d)
{
	const uint64 *p = docids;

	while (n > 1)
	{
		int			half = n / 2;

		p += (p[half - 1] < d) ? half : 0;
		n -= half;
	}
	return (int) (p - docids) + (n == 1 && *p < d);
}

/* The last block at or after j that starts at or before d, or else j. */
static inline int
window_block(const WindowTerm *w, int j, uint64 d)
{
	int			step = 1,
				hi;

	while (j + step < w->nhdr && w->hdr[j + step].first <= d)
	{
		j += step;
		step *= 2;
	}
	hi = Min(j + step, w->nhdr);
	while (hi - j > 1)
	{
		int			mid = j + (hi - j) / 2;

		if (w->hdr[mid].first <= d)
			j = mid;
		else
			hi = mid;
	}
	return j;
}

/*
 * The term's contribution to document d, or 0 if it does not have the term.
 * d must lie in block j.  The cursor is left on d if it has the term; and it is
 * never on d if not, which the boolean and phrase gates rely on.
 */
static inline double
window_lookup(WindowTerm *w, int j, uint64 d)
{
	WandCursor *c = w->c;
	int			i;

	window_load(w, j);
	i = window_find(c->docids, c->blkcount, d);
	if (i >= c->blkcount || c->docids[i] != d)
		return 0.0;
	c->cur = i;
	c->docid = d;
	return w->scored ? w->sc[i] : wand_contrib_cur(c);
}

/* Merge two lists in docid order, adding the scores of a document in both.  As
 * in window_find, nothing branches on the docids. */
static int
window_merge(const uint64 *da, const double *sa, int na,
			 const uint64 *db, const double *sb, int nb,
			 uint64 *d, double *s)
{
	int			i = 0,
				j = 0,
				n = 0;

	while (i < na && j < nb)
	{
		uint64		x = da[i],
					y = db[j];
		int			a = x <= y,
					b = y <= x;

		d[n] = Min(x, y);
		s[n++] = sa[i] * a + sb[j] * b;
		i += a;
		j += b;
	}
	if (i < na)
	{
		memcpy(d + n, da + i, (na - i) * sizeof(uint64));
		memcpy(s + n, sa + i, (na - i) * sizeof(double));
		n += na - i;
	}
	else if (j < nb)
	{
		memcpy(d + n, db + j, (nb - j) * sizeof(uint64));
		memcpy(s + n, sb + j, (nb - j) * sizeof(double));
		n += nb - j;
	}
	return n;
}

/* Add the term's documents in the window to the n candidates, with their
 * contributions or else 0; returns how many there are then. */
static int
window_add_term(WindowScan *ws, WindowTerm *w, const Window *win, int n, bool scored)
{
	static const double zero[BM25_BLOCK_SIZE] = {0.0};
	int			j;

	for (j = w->from; j < w->from + w->nblk; j++)
	{
		WandCursor *c = w->c;
		uint64	   *d;
		double	   *s;
		int			a,
					b;

		CHECK_FOR_INTERRUPTS();
		window_load(w, j);
		a = window_find(c->docids, c->blkcount, win->lo);
		b = window_find(c->docids, c->blkcount, win->hi);
		if (a >= b)
			continue;
		if (scored)
			window_score_block(w);
		Assert(n + b - a <= ws->maxcand);
		n = window_merge(ws->docid[0], ws->score[0], n,
						 c->docids + a, scored ? w->sc + a : zero, b - a,
						 ws->docid[1], ws->score[1]);
		d = ws->docid[0];
		s = ws->score[0];
		ws->docid[0] = ws->docid[1];
		ws->score[0] = ws->score[1];
		ws->docid[1] = d;
		ws->score[1] = s;
	}
	return n;
}

/*
 * Look the term up for the n candidates, when the terms to be looked up after it
 * add up to at most `rest`.  First drops those that cannot reach the k-th score,
 * and then, if every match has the term, those without it.  Returns how many are
 * left.
 */
static int
window_probe_term(WindowScan *ws, WindowTerm *w, int n, double rest)
{
	uint64	   *d = ws->docid[0];
	double	   *s = ws->score[0];
	double		cut = ws->top.threshold * ws->slack;
	int			m = 0,
				a = 0,
				i,
				j;

	for (i = 0; i < n; i++)
	{
		d[m] = d[i];
		s[m] = s[i];
		m += (s[i] + w->bound + rest >= cut);
	}
	n = m;
	m = 0;
	for (j = w->from; j < w->from + w->nblk && a < n; j++)
	{
		WandCursor *c = w->c;
		int			cand[BM25_BLOCK_SIZE],	/* candidates with the term, and */
					post[BM25_BLOCK_SIZE];	/* their postings in the block */
		int			nhit = 0,
					b = n,
					p = 0;

		a += window_find(d + a, n - a, w->hdr[j].first);
		if (j + 1 < w->nhdr)
			b = a + window_find(d + a, n - a, w->hdr[j + 1].first);
		if (a == b)
			continue;
		window_load(w, j);
		if ((b - a) * 3 < c->blkcount)
		{
			/* few candidates: skip ahead in the block */
			for (i = a; i < b; i++)
			{
				uint64		x = d[i];

				while (p + 8 <= c->blkcount && c->docids[p + 7] < x)
					p += 8;
				while (p < c->blkcount && c->docids[p] < x)
					p++;
				if (p == c->blkcount)
					break;
				cand[nhit] = i;
				post[nhit] = p;
				nhit += (c->docids[p] == x);
			}
		}
		else
		{
			/* step through both, like window_merge */
			for (i = a; i < b && p < c->blkcount;)
			{
				uint64		x = d[i],
							y = c->docids[p];

				cand[nhit] = i;
				post[nhit] = p;
				nhit += (x == y);
				i += (x <= y);
				p += (y <= x);
			}
		}
		for (i = 0; i < nhit; i++)
		{
			double		x;

			c->cur = post[i];
			c->docid = d[cand[i]];
			x = s[cand[i]] + (w->scored ? w->sc[post[i]] : wand_contrib_cur(c));
			if (!w->required)
				s[cand[i]] = x;
			else
			{
				d[m] = d[cand[i]];
				s[m++] = x;
			}
		}
		a = b;
	}
	return w->required ? m : n;
}

/* Is d deleted in the cursor's segment?  Needs no order among the docids. */
static bool
window_tombstoned(const WandCursor *c, uint64 d)
{
	sm_cursor_t at;

	if (c->tombs == NULL || !c->tombs->hasany || !c->tombs->present[c->segidx])
		return false;
	bm25_tomb_seek(c->tombs, c->segidx, d, &at);
	return sm_contains(&c->tombs->maps[c->segidx], d, &at);
}

/* Score a candidate exactly and offer it to the top k if it is a match. */
static void
window_offer(WindowScan *ws, const WindowSeg *seg, uint64 d)
{
	WandCursor *c = seg->terms[0].c;	/* the first of the segment's cursors */
	double		score = 0.0;
	ItemPointerData tid;
	int			i;

	if (d < c->docid_lo || d >= c->docid_hi)
		return;
	for (i = 0; i < seg->n; i++)
	{
		WindowTerm *w = &seg->terms[i];

		if (w->nblk > 0)
			score += window_lookup(w, window_block(w, w->from, d), d);
	}
	/* a match with none of the terms scores 0: bm25_topk_add_termless */
	if (score == 0.0 || topk_excludes(&ws->top, score) ||
		!(ws->filtered || docid_admitted(ws->filter, d)) ||
		!bmw_gate_admits(ws->gate, c, seg->n, d) ||
		window_tombstoned(c, d))
		return;
	bm25_docid_to_tid(d, &tid);
	topk_add(&ws->top, &tid, score);
}

/* Look up order[0 .. todo) for the n candidates and offer what is left.  Returns
 * how many that is. */
static int
window_finish(WindowScan *ws, const WindowSeg *seg, int todo, int n)
{
	double		rest = 0.0;
	int			i;

	for (i = todo - 1; i >= 0; i--)
	{
		ws->rest[i] = rest;
		rest += ws->order[i]->bound;
	}
	for (i = 0; i < todo && n > 0; i++)
	{
		CHECK_FOR_INTERRUPTS();
		n = window_probe_term(ws, ws->order[i], n, ws->rest[i]);
	}
	for (i = 0; i < n; i++)
		if (ws->score[0][i] >= ws->top.threshold * ws->slack)
		{
			CHECK_FOR_INTERRUPTS();
			window_offer(ws, seg, ws->docid[0][i]);
		}
	return n;
}

/*
 * Should a be looked up before b?  The one with the higher bound drops more by
 * score.  Else the required terms come first, rare ones before common ones and
 * the drivers, which all candidates have, after them.
 */
static inline bool
window_term_before(const WindowScan *ws, const WindowTerm *a, const WindowTerm *b)
{
	if (ws->byscore || !(a->required || b->required))
		return a->bound > b->bound;
	if (a->required != b->required)
		return a->required;
	if (a->driver != b->driver)
		return b->driver;
	return a->c->df < b->c->df;
}

/* Find the term's blocks in the window and their largest bound. */
static inline void
window_place(WindowTerm *w, uint64 lo, uint64 hi)
{
	int			j;

	if (w->hdr[w->from].first > lo)
		w->from = 0;
	w->from = window_block(w, w->from, lo);
	w->bound = 0.0;
	for (j = w->from; j < w->nhdr && w->hdr[j].first < hi; j++)
		if (!w->excluded)
			w->bound = Max(w->bound, w->hdr[j].bound);
	w->nblk = j - w->from;
}

/* The same for qsort. */
static int
window_term_cmp(const void *a, const void *b, void *ws)
{
	const WindowTerm *x = *(WindowTerm *const *) a,
			   *y = *(WindowTerm *const *) b;

	return window_term_before(ws, x, y) ? -1 : window_term_before(ws, y, x);
}

static void
window_visit(WindowScan *ws, const Window *win)
{
	const WindowSeg *seg = &ws->seg[win->seg];
	bool		manyterms = seg->n > 64;	/* too many for an insertion sort */
	bool		full = ws->top.n == ws->top.k;
	bool		drive = ws->driven;
	int			nord = 0,
				ness,
				n = 0,
				i,
				j;

	/*
	 * Scoring the drivers' postings before the other required terms are found
	 * pays off when the scores drop candidates, which needs k documents, and
	 * when many of them have those terms.
	 */
	ws->byscore = full && !(drive && ws->nleft * 4 < ws->ntried);
	for (i = 0; i < seg->n; i++)
	{
		WindowTerm *w = &seg->terms[i];

		window_place(w, win->lo, win->hi);
		if (w->nblk == 0 || w->excluded)
			continue;
		if (manyterms)
		{
			ws->order[nord++] = w;	/* sorted below */
			continue;
		}
		for (j = nord++; j > 0 && window_term_before(ws, w, ws->order[j - 1]); j--)
			ws->order[j] = ws->order[j - 1];
		ws->order[j] = w;
	}
	if (manyterms)
		qsort_arg(ws->order, nord, sizeof(WindowTerm *), window_term_cmp, ws);

	if (ws->filtered)
	{
		const DocidFilter *f = ws->filter;

		for (j = window_find(f->docids, f->n, win->lo);
			 j < f->n && f->docids[j] < win->hi; j += n)
		{
			for (n = 0; n < ws->maxcand && j + n < f->n && f->docids[j + n] < win->hi; n++)
			{
				ws->docid[0][n] = f->docids[j + n];
				ws->score[0][n] = 0.0;
			}
			CHECK_FOR_INTERRUPTS();
			window_finish(ws, seg, nord, n);
		}
		return;
	}

	/*
	 * With k documents found, a candidate must have one of order[0 .. ness).
	 * Those can have fewer postings than the drivers.
	 */
	ness = nord;
	if (ws->byscore)
	{
		double		sum = 0.0;
		int			more = 0;

		while (ness > 0 &&
			   sum + ws->order[ness - 1]->bound < ws->top.threshold * ws->slack)
			sum += ws->order[--ness]->bound;
		for (i = 0; i < nord; i++)
			more += (i < ness ? ws->order[i]->nblk : 0) -
				(ws->order[i]->driver ? ws->order[i]->nblk : 0);
		drive = drive && more >= 0;
	}
	for (i = 0, j = 0; i < nord; i++)
	{
		WindowTerm *w = ws->order[i];
		bool		candidates = drive ? w->driver : i < ness;
		bool		scored = ws->byscore || !drive;

		if (candidates)
			n = window_add_term(ws, w, win, n, scored);
		if (!candidates || !scored)
			ws->order[j++] = w;
	}
	if (drive && !ws->byscore)
		ws->ntried += n;
	n = window_finish(ws, seg, j, n);
	if (drive && !ws->byscore)
		ws->nleft += n;
}

/*
 * Advance to the next window that can have a match, from the one in *win or,
 * with win->seg = -1, from the start.  Returns false at the end.
 */
static bool
window_next(WindowScan *ws, Window *win)
{
	for (;;)
	{
		WindowSeg  *seg;
		int			i;

		CHECK_FOR_INTERRUPTS();
		if (win->seg < 0 || win->hi == UINT64_MAX)
		{
			if (++win->seg >= ws->nseg)
				return false;
			win->hi = 0;
			for (i = 0; i < ws->seg[win->seg].n; i++)
				ws->seg[win->seg].terms[i].from = 0;
		}
		seg = &ws->seg[win->seg];
		win->lo = win->hi;
		win->hi = UINT64_MAX;
		for (i = 0; i < seg->n; i++)
		{
			WindowTerm *w = &seg->terms[i];
			int			next;

			if (w->excluded || (ws->driven && !w->driver))
				continue;
			w->from = window_block(w, w->from, win->lo);
			next = w->from + (ws->driven ? 1 : FTS_WINDOW_BLOCKS);
			if (next < w->nhdr)
				win->hi = Min(win->hi, w->hdr[next].first);
		}
		/* summed in the order of the score, so it is not below one by rounding */
		win->bound = 0.0;
		for (i = 0; i < seg->n; i++)
		{
			WindowTerm *w = &seg->terms[i];

			window_place(w, win->lo, win->hi);
			if (w->nblk == 0 && w->required)
				break;
			win->bound += w->bound;
		}
		if (i < seg->n || win->bound == 0.0)
			continue;
		if (ws->filtered)
		{
			int			f = window_find(ws->filter->docids, ws->filter->n, win->lo);

			if (f == ws->filter->n || ws->filter->docids[f] >= win->hi)
				continue;
		}
		return true;
	}
}

/*
 * What the query's structure says about its terms: which are in every match or in
 * none, and which are the drivers.  Returns whether there are any.
 */
static bool
window_plan(const BoolGate *gate, const WandCursor *cursors, int ncur,
			bool *required, bool *excluded, bool *driver)
{
	FtsQuery	q;
	int		   *ops,
			   *start;
	bool	   *pos;
	bool		driven;
	int			nops,
				vi = 0,
				i,
				j;

	if (gate == NULL)
		return false;
	if (gate->phrase != NULL)
	{
		double	   *df = (double *) palloc0(gate->nterms * sizeof(double));	/* alloc-ok: query term count */
		int			rarest = 0;

		for (i = 0; i < ncur; i++)
			df[cursors[i].termidx] += cursors[i].df;
		for (i = 0; i < gate->nterms; i++)
		{
			required[i] = true;
			if (df[i] < df[rarest])
				rarest = i;
		}
		driver[rarest] = true;
		pfree(df);
		return true;
	}
	q = gate->q;
	driven = bool_gate_driver(gate, cursors, ncur, driver) >= 0;
	ops = (int *) palloc(q->nitems * sizeof(int));	/* alloc-ok: query items */
	start = (int *) palloc(q->nitems * sizeof(int));	/* alloc-ok: query items */
	pos = (bool *) palloc(q->nitems * sizeof(bool));	/* alloc-ok: query items */
	nops = query_and_operands(q, ops, start, pos);
	for (i = 0; i < (int) q->nitems; i++)
	{
		if (q->items[i].type != FTS_QI_VAL)
			continue;
		for (j = 0; j < nops; j++)
		{
			FtsQueryItem *op = &q->items[ops[j]];
			int			m;

			if (i < start[ops[j]] || i > ops[j])
				continue;
			if (ops[j] == i)
				required[vi] = true;
			else if (op->type != FTS_QI_VAL && op->op == FTS_OP_NOT)
			{
				/* !(a | b): neither */
				for (m = start[ops[j]]; m < ops[j]; m++)
					if (q->items[m].type != FTS_QI_VAL && q->items[m].op != FTS_OP_OR)
						break;
				excluded[vi] = (m == ops[j]);
			}
		}
		vi++;
	}
	pfree(ops);
	pfree(start);
	pfree(pos);
	return driven;
}

/*
 * Returns -1 if a posting chain looks inconsistent or the block headers would
 * need more than FTS_WINDOW_MEMORY; the caller then walks the postings in docid
 * order.  The cursors come segment by segment.
 *
 * Kept out of line for the reason given at fts_search_dense1.
 */
pg_noinline static int
fts_search_windows(WandCursor *cursors, int ncur, int k, const DocidFilter *filter,
				   BoolGate *gate, ScoredTid **out)
{
	int			nq = (gate != NULL) ? gate->nterms : cursors_nq(cursors, ncur);
	WindowTerm *terms = (WindowTerm *) palloc(ncur * sizeof(WindowTerm));	/* alloc-ok: query terms x segments */
	bool	   *required = (bool *) palloc0(nq * sizeof(bool));	/* alloc-ok: query term count */
	bool	   *excluded = (bool *) palloc0(nq * sizeof(bool));	/* alloc-ok: query term count */
	bool	   *driver = (bool *) palloc0(nq * sizeof(bool));	/* alloc-ok: query term count */
	WindowScan	ws;
	Window	   *win;
	int			best[FTS_WINDOWS_FIRST];
	int			nbest = 0,
				nwin = 0,
				nblocks = 0,
				nreq = 0,
				ngot = 0,
				ret = -1,
				i,
				j;
	double		total = 0;

	ws.driven = window_plan(gate, cursors, ncur, required, excluded, driver);
	ws.seg = (WindowSeg *) palloc(ncur * sizeof(WindowSeg));	/* alloc-ok: query terms x segments */
	ws.nseg = 0;
	for (i = 0; i < nq; i++)
		nreq += required[i];
	for (i = 0; i < ncur; i++)
	{
		WindowTerm *w = &terms[i];
		WindowSeg  *seg;

		w->c = &cursors[i];
		w->hdr = NULL;
		w->from = 0;
		w->loaded = -1;
		w->required = required[cursors[i].termidx];
		w->excluded = excluded[cursors[i].termidx];
		w->driver = driver[cursors[i].termidx];
		cursors[i].docid = UINT64_MAX;
		total += cursors[i].df;
		if (i == 0 || cursors[i].segidx != cursors[i - 1].segidx)
		{
			ws.seg[ws.nseg].terms = w;
			ws.seg[ws.nseg++].n = 0;
			ngot = 0;
		}
		seg = &ws.seg[ws.nseg - 1];
		seg->n++;
		ngot += w->required;
		/* a segment without one of the required terms has no match */
		if ((i + 1 == ncur || cursors[i + 1].segidx != cursors[i].segidx) && ngot < nreq)
			ws.nseg--;
	}
	if (!ws.driven && total / BM25_BLOCK_SIZE * (sizeof(BestFirstBlock) + sizeof(Window)) > FTS_WINDOW_MEMORY)
		goto done;
	for (i = 0; i < ws.nseg; i++)
		for (j = 0; j < ws.seg[i].n; j++)
		{
			WindowTerm *w = &ws.seg[i].terms[j];

			w->nhdr = bestfirst_collect(w->c, &w->hdr);
			if (w->nhdr <= 0)
			{
				w->hdr = NULL;
				goto done;
			}
			nblocks += w->nhdr;
		}

	ws.filter = filter;
	ws.filtered = filter != NULL && filter->n < total;
	ws.gate = gate;
	ws.slack = 1.0 - 4.0 * (nq + 2) * DBL_EPSILON;
	ws.order = (WindowTerm **) palloc(nq * sizeof(WindowTerm *));	/* alloc-ok: query term count */
	ws.rest = (double *) palloc(nq * sizeof(double));	/* alloc-ok: query term count */
	/* see window_next and, for the driven queries, window_visit */
	ws.maxcand = FTS_WINDOW_BLOCKS * nq * BM25_BLOCK_SIZE;
	for (i = 0; i < 2; i++)
	{
		ws.docid[i] = (uint64 *) palloc(ws.maxcand * sizeof(uint64));	/* alloc-ok: a few blocks per query term */
		ws.score[i] = (double *) palloc(ws.maxcand * sizeof(double));	/* alloc-ok: a few blocks per query term */
	}
	ws.ntried = ws.nleft = 0;
	topk_init(&ws.top, k);
	ws.top.unordered = true;	/* the windows are not visited in TID order */

	/* every window starts where a block does, or at the start of a segment; one
	 * more entry for the call that finds none */
	win = (Window *) FTS_ALLOC_MAYBE_HUGE((Size) (nblocks + ws.nseg + 1) * sizeof(Window));
	win[0].seg = -1;
	while (window_next(&ws, &win[nwin]))
	{
		if (nbest < FTS_WINDOWS_FIRST || win[nwin].bound > win[best[nbest - 1]].bound)
		{
			for (i = (nbest < FTS_WINDOWS_FIRST) ? nbest++ : nbest - 1;
				 i > 0 && win[best[i - 1]].bound < win[nwin].bound; i--)
				best[i] = best[i - 1];
			best[i] = nwin;
		}
		win[nwin + 1] = win[nwin];
		nwin++;
	}
	for (i = 0; i < nbest + nwin; i++)
	{
		Window	   *v = (i < nbest) ? &win[best[i]] : &win[i - nbest];

		if (v->bound < 0.0 || topk_excludes(&ws.top, v->bound))
			continue;
		/* a tie goes to the lower TID, and no document here has one */
		if (ws.top.n == ws.top.k && v->bound == ws.top.threshold &&
			v->lo > tid_to_docid_s(&ws.top.h[0].tid))
			continue;
		CHECK_FOR_INTERRUPTS();
		window_visit(&ws, v);
		v->bound = -1.0;
		if (gate != NULL && gate->phrase != NULL && gate->phrase->unknown)
			break;				/* the caller discards this and recomputes */
	}
	pfree(win);

	for (i = 0; i < 2; i++)
	{
		pfree(ws.docid[i]);
		pfree(ws.score[i]);
	}
	pfree(ws.order);
	pfree(ws.rest);
	for (i = 0; i < ncur; i++)
	{
		if (cursors[i].blkbuf)
			pfree(cursors[i].blkbuf);
		if (cursors[i].posbuf)
			pfree(cursors[i].posbuf);
		if (cursors[i].posoff)
			pfree(cursors[i].posoff);
		cursors[i].blkbuf = NULL;
		cursors[i].posbuf = NULL;
		cursors[i].posoff = NULL;
		bm25_doclen_cursor_free(&cursors[i].doclenc);
	}
	ret = topk_finish(&ws.top, out);
done:
	for (i = 0; i < ncur; i++)
		if (terms[i].hdr != NULL)
			pfree(terms[i].hdr);
	pfree(terms);
	pfree(ws.seg);
	pfree(required);
	pfree(excluded);
	pfree(driver);
	return ret;
}

static int
fts_search_wand(WandCursor *cursors, int nterms, int k,
				const DocidFilter *filter, BoolGate *gate, ScoredTid **out)
{
	if (nterms == 1 && filter == NULL && gate == NULL && pg_fts_bestfirst)
	{
		int			n = fts_search_bestfirst1(&cursors[0], k, out);

		if (n >= 0)
			return n;
		/* inconsistent chain: fall through to the docid-order paths */
	}
	else if (nterms > 1 && filter == NULL && gate == NULL && pg_fts_bestfirst &&
			 cursors_nq(cursors, nterms) == 1)
	{
		/* one term, a cursor per segment (I12) */
		int			n = fts_search_bestfirst_n(cursors, nterms, k, out);

		if (n >= 0)
			return n;
	}
	else if (nterms > 0 && pg_fts_bestfirst)
	{
		int			n = fts_search_windows(cursors, nterms, k, filter, gate, out);

		if (n >= 0)
			return n;
	}
	if (nterms == 1 && filter == NULL && gate == NULL &&
		pg_fts_dense_score_min_df > 0 &&
		cursors[0].df >= (uint32) pg_fts_dense_score_min_df)
		return fts_search_dense1(&cursors[0], k, out);

	/*
	 * One segment at a time, all into the same top-k.  A document is in one
	 * segment only, so the bounds of two cursors of different segments never add
	 * up; walked together, every further segment loosened the bounds and the
	 * walk skipped less of all of them.
	 */
	{
		TopK		top;
		int			i,
					n;

		topk_init(&top, k);
		for (i = 0; i < nterms; i += n)
		{
			for (n = 1; i + n < nterms && cursors[i + n].segidx == cursors[i].segidx;)
				n++;
			if (n >= 4)
				fts_search_maxscore(&cursors[i], n, &top, filter, gate);
			else
				fts_search_bmw(&cursors[i], n, &top, filter, gate);
			top.unordered = true;	/* the next segment starts at a low TID again */
		}
		return topk_finish(&top, out);
	}
}

/*
 * bm25_query_maxhits: an upper bound on the number of documents a query can
 * match, computed by walking the RPN with a stack -- VAL pushes the term's
 * global df; AND/PHRASE -> min of operands; OR -> sum; NOT -> N, at least the
 * number of documents in the index (a NOT can match all of them).
 * Fuzzy/regex terms over-generate and have no cheap df, so any such term makes
 * the bound N (unbounded for our purposes).
 * Used to decide whether the ordering scan can compute the WHOLE result set in
 * one WAND pass (avoiding the adaptive-k recompute) when the result is small.
 */
static double
bm25_query_maxhits(Relation index, FtsQuery q)
{
	BM25MetaPageData meta;
	double		N;
	uint32		s;

	if (q->nitems == 0)
		return 0;
	bm25_read_meta(index, &meta);
	/* those with terms, plus a bound on those without */
	N = Max(meta.ndocs, 0.0) + meta.npending;
	for (s = 0; s < meta.nsegments; s++)
		N += meta.segs[s].ndocs;
	if (meta.npending > 0)
		return N;			/* segment df omits pending documents */
	return bm25_query_segdf(index, q, &meta, N, NULL);
}

/*
 * The RPN walk behind bm25_query_maxhits and bm25_estimate_matchfrac, over the
 * SEGMENT dictionaries only (pending documents are not counted): VAL -> the
 * term's df summed across segments; AND/PHRASE -> min; OR -> sum; NOT -> cap.
 * A term with a modifier (prefix, fuzzy, regex, weight) has no cheap df and
 * yields cap.  *noest (if given) is set when the walk cannot estimate the
 * query: a modifier term, or a term in no segment while documents are pending
 * (it may be in none of them or in all of them).
 */
static double
bm25_query_segdf(Relation index, FtsQuery q, BM25MetaPageData *metap,
				 double cap, bool *noest)
{
	BM25DoclenDirCache *dc;
	double	   *stack;
	int			top = 0;
	uint32		i;
	double		result;
	double		N = cap;

	if (noest)
		*noest = false;
	if (q->nitems == 0)
		return 0;
	dc = bm25_doclendir_cache(index, metap);	/* I7: cached dictionary directory */
	stack = (double *) palloc(q->nitems * sizeof(double));

	for (i = 0; i < q->nitems; i++)
	{
		FtsQueryItem *it = &q->items[i];

		if (it->type == FTS_QI_VAL)
		{
			if (it->flags != 0)
			{
				stack[top++] = N;	/* over-generating: no cheap bound */
				if (noest)
					*noest = true;
			}
			else
			{
				uint64		gdf = 0;	/* summed across segments; uint64 (consumed as double) */
				uint32		s;

				for (s = 0; s < metap->nsegments; s++)
				{
					uint32		df,
								mtf;
					BlockNumber fb;
					uint32		fo;

					if (bm25_lookup_dict(index, &metap->segs[s],
										 FTS_QUERY_ITEMTEXT(q, it), it->termlen,
										 &df, &mtf, &fb, &fo, dc))
						gdf += df;
				}
				if (gdf == 0 && metap->npending > 0 && noest)
					*noest = true;
				stack[top++] = (double) gdf;
			}
		}
		else if (it->op == FTS_OP_NOT)
		{
			/* !x can match up to N docs */
			if (top >= 1)
				stack[top - 1] = N;
		}
		else					/* AND / OR / PHRASE: binary */
		{
			double		b = (top >= 1) ? stack[--top] : 0;
			double		a = (top >= 1) ? stack[--top] : 0;

			if (it->op == FTS_OP_OR)
				stack[top++] = a + b;
			else				/* AND, PHRASE: bounded by the smaller side */
				stack[top++] = Min(a, b);
		}
	}
	result = (top >= 1) ? stack[top - 1] : N;
	pfree(stack);
	return Min(result, N);
}

static bool
fts_query_has_modifier(FtsQuery q)
{
	uint32		i;

	for (i = 0; i < q->nitems; i++)
		if (q->items[i].type == FTS_QI_VAL && q->items[i].flags != 0)
			return true;
	return false;
}

/*
 * Pending documents have no WAND cursors, and modifier matches can come from
 * lexemes other than the literal query term.  Score the exact @@@ set from the
 * heap in those cases, keeping only k results.  Expansion-only matches can
 * have zero literal-term BM25 score; term-expansion scoring is a separate
 * ranking change.
 */
static int
bm25_topk_exact(Relation index, FtsQuery q, const FtsRankStats *rs, int k,
				uint64 docid_lo, uint64 docid_hi, ScoredTid **out)
{
	TidSet		matches;
	bool		recheck;
	TopK		best;
	Relation	heap;
	IndexInfo  *indexInfo;
	EState	   *estate;
	ExprContext *econtext;
	TupleTableSlot *slot;
	IndexFetchTableData *fetch;
	Snapshot	snap = GetActiveSnapshot();
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];
	int			i;

	topk_init(&best, k);
	bm25_collect_matches(index, q, &matches, &recheck);
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	indexInfo = BuildIndexInfo(index);
	estate = CreateExecutorState();
	econtext = GetPerTupleExprContext(estate);
	slot = table_slot_create(heap, NULL);
	econtext->ecxt_scantuple = slot;
#if PG_VERSION_NUM >= 190000
	fetch = table_index_fetch_begin(heap, SO_NONE);
#else
	fetch = table_index_fetch_begin(heap);
#endif
	for (i = 0; i < matches.n; i++)
	{
		ItemPointerData tid = matches.tids[i];
		uint64		docid = bm25_tid_to_docid(&tid);
		bool		call_again = false;
		bool		all_dead = false;
		double		score;

		CHECK_FOR_INTERRUPTS();
		if (docid < docid_lo || docid > docid_hi)
			continue;
		ExecClearTuple(slot);
		if (!table_index_fetch_tuple(fetch, &tid, snap, slot,
									 &call_again, &all_dead))
			continue;
		{
			MemoryContext oldctx = MemoryContextSwitchTo(econtext->ecxt_per_tuple_memory);
			FtsDoc		doc;

			FormIndexDatum(indexInfo, slot, estate, values, isnull);
			if (isnull[0])
			{
				MemoryContextSwitchTo(oldctx);
				ResetExprContext(econtext);
				continue;
			}
			doc = (FtsDoc) PG_DETOAST_DATUM(values[0]);
			if (!fts_doc_matches(doc, q))
			{
				MemoryContextSwitchTo(oldctx);
				ResetExprContext(econtext);
				continue;
			}
			score = bm25_rank_doc(rs, doc);
			MemoryContextSwitchTo(oldctx);
			ResetExprContext(econtext);
		}
		/* not `tid`: the fetch moved it to the visible HOT member, and the
		 * executor can only follow a chain from its root */
		topk_add(&best, &matches.tids[i], score);
	}
	table_index_fetch_end(fetch);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	table_close(heap, AccessShareLock);
	if (matches.tids)
		pfree(matches.tids);
	return topk_finish(&best, out);
}

/*
 * bm25_topk_visible: shared top-k engine for both the fts_search SRF and the
 * amgettuple ordering scan.  Runs block-max WAND / MaxScore over the index's
 * SEGMENTS for `q`, over-fetches candidates so MVCC visibility filtering still
 * yields k visible rows, drops tombstoned docs, and returns them (palloc'd in
 * the current context) sorted by descending score.  When as_distance is true,
 * each result's .score field is replaced by the ordering distance 1/(1+score)
 * (ascending distance = the same order).  The index must already be open; the
 * base table is opened here for the visibility check.  Returns the number of
 * visible results.
 *
 * Plain merged queries use WAND; documents still in the
 * pending write buffer and modifier queries use bm25_topk_exact instead.
 * Its literal-term scores preserve the existing BM25 formula.
 */
/*
 * Can the ranked scan use the lazy phrase gate for q?  The SAME conditions
 * under which bm25_collect_matches takes its exact positional fast path: a
 * positions=on index and a pure phrase chain (VAL/PHRASE only, plain terms,
 * canonical left-deep).  Fills g's term ordinals (fts_query_terms numbering:
 * the k-th VAL item) and step distances.
 */
static bool
bm25_lazy_phrase_ok(Relation index, FtsQuery q, PhraseGate *g)
{
	int			itemidx[FTS_QUERY_MAX_PHRASE_TERMS];
	int			or_anchor;
	int			t;
	uint32		k;

	memset(g, 0, sizeof(*g));
	/*
	 * The gate chains ordered steps left to right: PHRASE / NEAR (within N) and
	 * exact <N> (a quoted phrase is <-> since 1.13.0).  w/N (either order) and
	 * the OR-anchored shape take the collect path.  bm25_phrase_chain's
	 * all-exact branch builds a nested chain whose step order is not the
	 * left-to-right one, so a mixed or nested exact shape is refused here too.
	 */
	for (k = 0; k < q->nitems; k++)
		if (q->items[k].type == FTS_QI_OPR && q->items[k].op != FTS_OP_PHRASE &&
			q->items[k].op != FTS_OP_EXACT)
			return false;
	if (!bm25_index_wants_positions(index) ||
		!bm25_phrase_chain(q, itemidx, g->step, g->exact, &g->npt, &or_anchor) ||
		or_anchor >= 0)
		return false;
	/* left-deep only: item order v0 v1 OP v2 OP ... (what a quoted phrase and
	 * a PHRASE chain emit), so step t joins term t to term t+1 */
	for (t = 0; t < g->npt; t++)
		if (itemidx[t] != (t == 0 ? 0 : 2 * t - 1))
			return false;
	for (t = 0; t < g->npt; t++)
	{
		int			vi = 0;
		uint32		i;

		/* item index -> ordinal among VAL items (= WandCursor.termidx) */
		for (i = 0; i < (uint32) itemidx[t]; i++)
			if (q->items[i].type == FTS_QI_VAL)
				vi++;
		if (q->items[itemidx[t]].flags & FTS_QF_WEIGHTED)
			return false;		/* label filter needs the heap recheck */
		g->term[t] = vi;
	}
	return true;
}

/*
 * Merge the pending list's matches into a segment top-k (1.13.0).  Pending
 * documents have no WAND cursors; until 1.13.0 the ranked scan skipped them
 * (documented), and PR #12 ranked every query with a pending document through
 * a heap pass over the whole match set (155 ms vs 1.2 ms for a common term on
 * 200k rows).  The pending list is small and stored verbatim, so score its
 * matches exactly (bm25_rank_doc: the cursors' formula and idf) and keep
 * the best wantk of both lists.  `cand` is sorted best-first (cmp_scored_desc);
 * `rs` is what the cursors score with (pending documents are counted in it).
 */
static int
bm25_topk_add_pending(Relation index, FtsQuery q, const BM25MetaPageData *meta,
					  const FtsRankStats *rs, int wantk,
					  ScoredTid *cand, int ncand, ScoredTid **out)
{
	PendingRank pr;
	ScoredTid  *merged;
	int			n;

	memset(&pr, 0, sizeof(pr));
	pr.rs = rs;
	bm25_collect_pending_ex(index, meta, q, NULL, &pr);
	if (pr.nhits == 0)
	{
		*out = cand;
		return ncand;
	}
	merged = (ScoredTid *) FTS_ALLOC_MAYBE_HUGE(((Size) ncand + pr.nhits) * sizeof(ScoredTid));
	if (ncand > 0)
		memcpy(merged, cand, (Size) ncand * sizeof(ScoredTid));
	memcpy(merged + ncand, pr.hits, (Size) pr.nhits * sizeof(ScoredTid));
	n = ncand + pr.nhits;
	sort_scored_desc(merged, n);
	/*
	 * A TID can come from both: a row that was dead to everyone, whose heap slot a
	 * VACUUM freed and a new row took after this scan read the directory, which
	 * does not list the tombstone yet.  The snapshot sees neither of the two.
	 */
	if (cand)
		pfree(cand);
	pfree(pr.hits);
	*out = merged;
	return Min(n, wantk);
}

/* Does a document holding none of the query's terms match (`!a`, `a | !b`)? */
static bool
fts_query_matches_without_terms(FtsQuery q)
{
	FtsMatchValue *values = (FtsMatchValue *) palloc0(Max(q->nitems, 1) * sizeof(FtsMatchValue));
	bool		overflow;
	bool		result = fts_match_eval(q, values, 0, &overflow);

	pfree(values);
	return result;
}

/*
 * Add the matches that hold none of the query's terms to a top-k that has room
 * for them.  The cursors only reach documents holding a term.  The others score
 * 0, below every document the cursors return, so they are needed only once
 * fewer than wantk documents have a positive score; then `cand` already has all
 * of those, and the rest of `matches` (the whole match set) scores 0.
 */
static int
bm25_topk_add_termless(TidSet matches, int wantk, ScoredTid *cand, int ncand,
					   ScoredTid **out)
{
	TidSet		held,
				rest;
	int			i,
				nadd;

	held.tids = (ItemPointerData *) FTS_ALLOC_MAYBE_HUGE((Size) Max(ncand, 1) * sizeof(ItemPointerData));
	held.n = ncand;
	for (i = 0; i < ncand; i++)
		held.tids[i] = cand[i].tid;
	tidset_sort_uniq(&held);
	rest = tidset_andnot(matches, held);
	pfree(held.tids);

	nadd = Min(rest.n, wantk);
	*out = (ScoredTid *) FTS_ALLOC_MAYBE_HUGE((Size) Max((Size) ncand + nadd, 1) * sizeof(ScoredTid));
	if (ncand > 0)
		memcpy(*out, cand, (Size) ncand * sizeof(ScoredTid));
	for (i = 0; i < nadd; i++)
	{
		(*out)[ncand + i].tid = rest.tids[i];
		(*out)[ncand + i].score = 0.0;
	}
	pfree(rest.tids);
	if (cand)
		pfree(cand);
	/* pending documents without a term are in `cand` with score 0 as well */
	sort_scored_desc(*out, ncand + nadd);
	return Min(ncand + nadd, wantk);
}

/* The query's exact match set: candidates the index cannot decide are settled
 * against the heap. */
static TidSet
bm25_collect_exact(Relation index, FtsQuery q)
{
	TidSet		matches,
				unsure;

	bm25_collect_matches_split(index, q, &matches, &unsure);
	if (unsure.n > 0)
	{
		bm25_recheck_exact(index, q, &unsure);
		if (unsure.n > 0)
			matches = tidset_or(matches, unsure);
	}
	return matches;
}

static int
bm25_topk_candidates_range(Relation index, FtsQuery q, const FtsRankStats *rs,
						   int wantk, uint64 docid_lo, uint64 docid_hi,
						   ScoredTid **out)
{
	BM25MetaPageData meta;
	double		avgdl = rs->avgdl;
	const char **terms = rs->terms;
	int		   *lens = rs->lens;
	int			nterms = rs->nterms;
	WandCursor *cursors;
	ScoredTid  *cand;
	BM25DoclenDirCache *doclendir;	/* this index's relcache chunk; borrowed by the
									 * cursors below */
	BM25DoclenResident *doclenres;	/* one per SEGMENT: where its lengths come from,
									 * and one resident doclen block, so a multi-term
									 * query does not decode it once per term */
	BM25Tombstones tombs;
	DocidFilter filter;
	DocidFilter *filterp = NULL;
	uint64	   *filter_docids = NULL;
	TidSet		matches = {NULL, 0};	/* the match set, with filterp only */
	BoolGate	gate;
	BoolGate   *gatep = NULL;
	PhraseGate	phrase;
	PhraseGate *pgate = NULL;
	int			ncand;
	uint32		s;
	int			t,
				nactive = 0;
	double		k1 = 1.2;

	if (wantk < 1)
		wantk = 1;

	bm25_read_meta(index, &meta);
	if (fts_query_has_modifier(q))
		return bm25_topk_exact(index, q, rs, wantk, docid_lo, docid_hi, out);

	/*
	 * Boolean-structure gating.  The WAND cursors below rank the term
	 * DISJUNCTION (fts_query_terms flattens operators), a SUPERSET of the @@@
	 * match set for any non-pure-OR query, so heap admission must be gated to
	 * the exact @@@ set.  Two gates, both byte-identical top-k:
	 *
	 *  - PURE-BOOLEAN (AND/OR/NOT over plain terms, no phrase/prefix/fuzzy/
	 *    regex): the LAZY BoolGate.  A doc's @@@ truth is a pure function of
	 *    which query terms are present, which the WAND scan already knows at
	 *    each pivot (which cursors sit at the pivot).  So evaluate the query's
	 *    RPN over cursor-presence at admission time -- NO collect pass.  This
	 *    removes the redundant bm25_collect_matches materialization that made
	 *    ranked AND/NOT slow (e.g. `year & hungary` no longer materializes all
	 *    735k `year` postings before the WAND scan).
	 *
	 *  - NON-PURE-BOOLEAN (phrase/proximity present): the exact
	 *    @@@ set must be computed (positions / term-expansion the cursor test
	 *    cannot see) -- keep bm25_collect_matches + recheck + DocidFilter.
	 *
	 *  - PURE-OR: neither gate (the disjunction IS the @@@ set); NULL, zero
	 *    overhead, as before.
	 */
	if (!fts_query_is_pure_or(q) && fts_query_is_pure_boolean(q))
	{
		/* lazy path: gate built after cursors so nterms is known */
		gatep = &gate;
	}
	else if (pg_fts_lazy_phrase && !lazy_phrase_suppressed &&
			 bm25_lazy_phrase_ok(index, q, &phrase))
	{
		/*
		 * Pure phrase chain over a positions=on index: the LAZY phrase gate
		 * (1.9.1).  Same predicate bm25_collect_matches' positional fast path
		 * computes, evaluated per pivot from the cursors' own blocks instead
		 * of materializing every match first.  If a block turns out to lack
		 * positions the gate reports unknown and we redo the query below on
		 * the collect path.
		 */
		pgate = &phrase;
		gatep = &gate;
	}
	else if (!fts_query_is_pure_or(q))
	{
		int			i;

		matches = bm25_collect_exact(index, q);
		/*
		 * matches is the SAME boolean set @@@ uses through this index (it is
		 * built by the identical evaluator).  The candidates the index cannot
		 * decide -- a phrase/proximity query's documents whose positions were
		 * not stored or whose span set exceeds the index evaluator's bound --
		 * a bitmap-heap scan leaves to the executor's recheck of @@@; the
		 * ranked scan has none, so bm25_collect_exact rechecks them against
		 * the heap ftsdoc.  The docid filter is then precise, and the ranked
		 * scan never admits a doc "WHERE d @@@ q" would reject.
		 *
		 * Modifier queries use bm25_topk_exact above: the literal-only WAND
		 * cursors cannot generate documents that match only an expanded term.
		 *
		 * TidSet is TID-sorted and bm25_tid_to_docid is monotonic in TID
		 * order, so the docid array comes out sorted (binary-searchable).
		 */
		if (matches.n > 0)
		{
			/*
			 * One docid per matching row, sorted ascending for the downstream
			 * binary-search filter.  A wide boolean filter over a large corpus
			 * can match tens of millions of rows, so this array can exceed
			 * MaxAllocSize (8 bytes/row); use the huge-alloc path, as the match
			 * TidSet itself (above) already does.
			 */
			filter_docids = (uint64 *) FTS_ALLOC_MAYBE_HUGE((Size) matches.n * sizeof(uint64));
			for (i = 0; i < matches.n; i++)
				filter_docids[i] = bm25_tid_to_docid(&matches.tids[i]);
		}
		filter.docids = filter_docids;
		filter.n = matches.n;
		filterp = &filter;
		/* empty match set: no segment row satisfies @@@ (pending rows may) */
		if (matches.n == 0)
		{
			if (matches.tids)
				pfree(matches.tids);
			*out = NULL;
			if (meta.npending > 0)
				return bm25_topk_add_pending(index, q, &meta, rs, wantk, NULL, 0, out);
			return 0;
		}
	}

	/*
	 * relcache page directory over the v4 doclen sidecars (built once per backend,
	 * keyed by meta.generation); NULL if no v4 sidecar segment exists.  Not before
	 * bm25_collect_exact above: it evaluates the index expression, and an
	 * invalidation that arrives meanwhile frees the directory.
	 */
	doclendir = bm25_doclendir_cache(index, &meta);
	doclenres = (BM25DoclenResident *)
		palloc0(sizeof(BM25DoclenResident) * Max((int) meta.nsegments, 1));

	/* up to one cursor per (term, segment) */
	cursors = (WandCursor *) palloc(Max(nterms * Max((int) meta.nsegments, 1), 1) *	/* alloc-ok: query terms x <=128 segments */
									sizeof(WandCursor));

	/* per-segment tombstones: each cursor skips docids deleted in its own
	 * segment, so reused heap TIDs live in another segment still rank */
	bm25_tombstones_load(index, &meta, &tombs);

	/* in segment order, a segment's cursors in term order: fts_search_wand and
	 * fts_search_windows take them in groups */
	for (s = 0; s < meta.nsegments; s++)
	{
		const double b = 0.75;

		/* one cursor per term that the segment contains */
		for (t = 0; t < nterms; t++)
		{
			double		idf = rs->idf[t];
			uint32		df,
						max_tf;
			BlockNumber firstblk;
			uint32		firstoff;
			double		mtf;

			if (!bm25_lookup_dict(index, &meta.segs[s], terms[t], lens[t],
								  &df, &max_tf, &firstblk, &firstoff, doclendir))
				continue;
			mtf = (double) max_tf;
			cursors[nactive].index = index;
			cursors[nactive].firstblk = firstblk;
			cursors[nactive].firstoff = firstoff;
			cursors[nactive].df = df;
			cursors[nactive].termidx = t;
			cursors[nactive].blkbuf = NULL;
			cursors[nactive].want_pos = (pgate != NULL);
			cursors[nactive].posbuf = NULL;
			cursors[nactive].posbytelen = 0;
			cursors[nactive].posdecoded = false;
			cursors[nactive].posoff = (pgate != NULL)
				? (int *) palloc((BM25_BLOCK_SIZE + 1) * sizeof(int))
				: NULL;
			cursors[nactive].blkcount = 0;
			cursors[nactive].cur = 0;
			cursors[nactive].docid = 0;
			cursors[nactive].idf = idf;
			cursors[nactive].avgdl = avgdl;
			cursors[nactive].k1b_inv_avgdl = k1 * b / avgdl;
			cursors[nactive].k1_1mb = k1 * (1.0 - b);
			cursors[nactive].idf_k1p1 = idf * (k1 + 1.0);
			/* the score's expression (wand_contrib_cur) at (max tf, |D| = 0) */
			cursors[nactive].max_contrib =
				cursors[nactive].idf_k1p1 * mtf / (mtf + cursors[nactive].k1_1mb);
			cursors[nactive].tombs = &tombs;
			cursors[nactive].segidx = s;
			cursors[nactive].has_doclen_col =
				(meta.segs[s].doclenstart == InvalidBlockNumber);
			/* a merge can have added the first sidecar since rs was loaded */
			cursors[nactive].rounded = rs->quantize || !cursors[nactive].has_doclen_col;
			cursors[nactive].docid_lo = docid_lo;
			cursors[nactive].docid_hi = docid_hi;
			{
				sm_cursor_t ini = SM_CURSOR_INIT;

				cursors[nactive].tombcursor = ini;
			}
			nactive++;
		}
	}

	/* where each cursor reads document lengths: open the segments first, since
	 * that can move the relcache chunk the cursors then point into */
	for (t = 0; t < nactive; t++)
	{
		s = cursors[t].segidx;
		if (!doclenres[s].opened)
			doclendir = bm25_doclen_open(index, &meta.segs[s], doclendir, &doclenres[s]);
	}
	for (t = 0; t < nactive; t++)
		bm25_doclen_cursor_init(&cursors[t].doclenc, index, &meta.segs[cursors[t].segidx],
								doclendir, &doclenres[cursors[t].segidx]);

	/* build the lazy BoolGate now that nterms is known (pure-boolean path) */
	if (gatep != NULL)
	{
		gate.q = (pgate != NULL) ? NULL : q;
		gate.nterms = nterms;
		gate.present = (bool *) palloc0(Max(nterms, 1) * sizeof(bool));	/* alloc-ok: nterms = query term count */
		gate.stack = (bool *) palloc(Max(q->nitems, 1) * sizeof(bool));
		gate.phrase = pgate;
	}
	if (pgate != NULL)
	{
		/* a phrase term absent from every segment: no doc can match (the
		 * collect path returns its empty set here too) */
		int			pt;

		for (pt = 0; pt < pgate->npt; pt++)
		{
			int			i;

			for (i = 0; i < nactive; i++)
				if (cursors[i].termidx == pgate->term[pt])
					break;
			if (i == nactive)
			{
				bm25_tombstones_free(&tombs);
				*out = NULL;
				if (meta.npending > 0)
					return bm25_topk_add_pending(index, q, &meta, rs, wantk,
												 NULL, 0, out);
				return 0;
			}
		}
		pgate->acc = (uint32 *) palloc(BM25_PHRASE_POSBUF * sizeof(uint32));
		pgate->tmp = (uint32 *) palloc(BM25_PHRASE_POSBUF * sizeof(uint32));
		pgate->right = (uint32 *) palloc(BM25_PHRASE_POSBUF * sizeof(uint32));
		pgate->unknown = false;
	}

	if (gatep != NULL && gate.q != NULL && !bool_gate_may_admit(&gate, cursors, nactive))
	{
		cand = NULL;			/* no segment document can match */
		ncand = 0;
	}
	else
		ncand = fts_search_wand(cursors, nactive, wantk, filterp, gatep, &cand);
	bm25_tombstones_free(&tombs);
	if (meta.npending > 0)
		ncand = bm25_topk_add_pending(index, q, &meta, rs, wantk, cand, ncand, &cand);
	if ((ncand < wantk || cand[ncand - 1].score <= 0.0) &&
		fts_query_matches_without_terms(q))
	{
		if (filterp == NULL)
			matches = bm25_collect_exact(index, q);
		ncand = bm25_topk_add_termless(matches, wantk, cand, ncand, &cand);
	}
	if (matches.tids)
		pfree(matches.tids);
	if (filter_docids)
		pfree(filter_docids);
	if (gatep != NULL)
	{
		pfree(gate.present);
		pfree(gate.stack);
	}
	if (pgate != NULL)
	{
		bool		unknown = pgate->unknown;

		pfree(pgate->acc);
		pfree(pgate->tmp);
		pfree(pgate->right);
		if (unknown)
		{
			/*
			 * Some block on the path had no positions column (the page-
			 * overflow case bm25_lookup_term_pos reports as NOPOS), so the
			 * gate could not decide every pivot.  Discard this result and
			 * recompute on the exact collect path; it is the same answer the
			 * pre-1.9.1 code gave for every phrase.
			 */
			if (cand)
				pfree(cand);
			pfree(cursors);
			lazy_phrase_suppressed = true;
			PG_TRY();
			{
				ncand = bm25_topk_candidates_range(index, q, rs, wantk, docid_lo,
												   docid_hi, &cand);
			}
			PG_FINALLY();
			{
				lazy_phrase_suppressed = false;
			}
			PG_END_TRY();
		}
	}

	*out = cand;
	return ncand;
}

/*
 * bm25_topk_visible: serial top-k for the fts_search SRF and the amgettuple
 * ordering scan.  Generates candidates over the WHOLE corpus (docid range
 * [0, MAX)) then applies MVCC visibility, over-fetching (wantk = k*4) so k
 * visible rows survive.  When as_distance is true each result's .score is the
 * ordering distance 1/(1+score).  Returns visible results (palloc'd) sorted by
 * descending score.
 *
 * Any number of the top candidates can be invisible: another session's
 * uncommitted bulk insert, or a bulk delete before its VACUUM.  Fewer than k
 * results mean to every caller that no more rows match, so a short batch is
 * generated again with a larger wantk until k rows are visible or generation
 * returns fewer candidates than asked for, which means it has no more.
 */
static int
bm25_topk_visible(Relation index, FtsQuery q, const FtsRankStats *rs, int k,
				  bool as_distance, ScoredTid **out)
{
	ScoredTid  *cand;
	ScoredTid  *results = NULL;
	int			ncand;
	int			nvis = 0;
	int			i;
	int			wantk;
	int			pfwin,
				pfnext;
	Snapshot	snap = GetActiveSnapshot();
	Relation	heap;
	IndexFetchTableData *fetch;
	uint32		gen0;

	if (k < 1)
		k = 1;
	wantk = Max((int) Min((int64) k * 4, PG_INT32_MAX), 64);

	/*
	 * Over-fetch only where visibility is uncertain (1.9.0).  The x4 margin (and
	 * the 64 floor) exist purely to avoid the retry below when some top
	 * candidates turn out invisible; correctness never depended on them, because
	 * a short result with a full batch always retries with a doubled wantk.  But
	 * a deep wantk keeps WAND's threshold low and defeats block skipping, so a
	 * LIMIT 10 ran as a top-400.  When pg_class says the heap is (almost) all-
	 * visible -- the normal state after VACUUM -- ask for exactly k.  relallvisible
	 * is a statistic and may be stale: that can only cost a retry, never a row.
	 */
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	if (heap->rd_rel->relpages > 0 &&
		(double) heap->rd_rel->relallvisible >= 0.99 * (double) heap->rd_rel->relpages)
		wantk = k;
	table_close(heap, AccessShareLock);

	for (;;)
	{
		int			gen_retries = 0;

		/*
		 * Candidate generation reads segment pages under only per-page SHARE
		 * locks off a metapage snapshot; a concurrent merge/vacuum can free +
		 * recycle those pages mid-scan (the A1 race).  Bracket it with the
		 * directory generation: if that makes it stale (bm25_scan_is_stale),
		 * discard the candidates and redo from a fresh snapshot (bounded).  The subsequent MVCC visibility
		 * loop reads the heap, not the index, so it needs no guard.  After the
		 * cap, keep the last attempt's candidates, as bm25_collect_matches
		 * does.  Until 1.14.3 the last failed attempt freed them and left
		 * ncand set, so the loop below read cand[i] through NULL: SIGSEGV
		 * under inserts that flush often (CHANGELOG 1.14.3).
		 */
		cand = NULL;
		for (;;)
		{
			uint64		reuses = bm25_forced_reuses;

			gen0 = bm25_read_meta_generation(index);
			ncand = bm25_topk_candidates_range(index, q, rs, wantk, 0, UINT64_MAX, &cand);
			if (!bm25_scan_is_stale(index, gen0, reuses) || gen_retries++ >= 10)
				break;
			if (cand)
				pfree(cand);
			cand = NULL;
		}

		/* Drop any results from a prior (short) attempt before re-filling. */
		if (results)
			pfree(results);
		results = (ScoredTid *) FTS_ALLOC_MAYBE_HUGE((Size) Max(Min(k, ncand), 1) * sizeof(ScoredTid));
		nvis = 0;

		heap = table_open(index->rd_index->indrelid, AccessShareLock);
#if PG_VERSION_NUM >= 190000
		fetch = table_index_fetch_begin(heap, SO_NONE);
#else
		fetch = table_index_fetch_begin(heap);
#endif
		/*
		 * Prefetch the candidates' heap blocks a window ahead of the
		 * visibility check (1.11.0): the fetches are in score order, so their
		 * heap blocks are scattered, and a cold heap read per row was the whole
		 * cost of a cold ranked query.  The window is the heap tablespace's
		 * effective_io_concurrency; PrefetchBuffer is a no-op for a resident
		 * block and for a build without posix_fadvise.
		 */
		pfwin = get_tablespace_io_concurrency(heap->rd_rel->reltablespace);
		pfnext = 0;
		for (i = 0; i < ncand && nvis < k; i++)
		{
			ItemPointerData tid = cand[i].tid;
			bool		call_again = false;
			bool		all_dead = false;
			TupleTableSlot *slot;

			CHECK_FOR_INTERRUPTS();
			while (pfnext < ncand && pfnext <= i + pfwin)
			{
				PrefetchBuffer(heap, MAIN_FORKNUM,
							   ItemPointerGetBlockNumber(&cand[pfnext].tid));
				pfnext++;
			}
			slot = table_slot_create(heap, NULL);

			if (table_index_fetch_tuple(fetch, &tid, snap, slot,
										&call_again, &all_dead))
			{
				results[nvis] = cand[i];
				if (as_distance)
					results[nvis].score = 1.0 / (1.0 + cand[i].score);
				else
					results[nvis].tid = tid;	/* the visible HOT member: a ctid */
				nvis++;
			}
			ExecDropSingleTupleTableSlot(slot);
		}
		table_index_fetch_end(fetch);
		table_close(heap, AccessShareLock);
		if (cand)
			pfree(cand);
#ifdef USE_ASSERT_CHECKING
		/* no visible row twice, see bm25_topk_add_pending */
		if (nvis > 0)
		{
			TidSet		seen;

			seen.tids = (ItemPointerData *) FTS_ALLOC_MAYBE_HUGE((Size) nvis * sizeof(ItemPointerData));
			for (i = 0; i < nvis; i++)
				seen.tids[i] = results[i].tid;
			seen.n = nvis;
			tidset_sort_uniq(&seen);
			Assert(seen.n == nvis);
			pfree(seen.tids);
		}
#endif

		if (nvis >= k || ncand < wantk || wantk == PG_INT32_MAX)
			break;
		wantk = (int) Min((int64) wantk * 4, PG_INT32_MAX);
	}

	*out = results;
	return nvis;
}

/*
 * bm25_count_dictdf_fastpath: answer count(*) for a SINGLE plain positive term
 * straight from the dictionary df, with ZERO posting decode and ZERO heap
 * probe, when it is provably exact.  Returns the count, or -1 when any gate
 * fails (caller then takes the full bm25_collect_matches path).
 *
 * A term's dictionary df is the number of documents that contained the term
 * AT INDEX TIME, summed here across all segments.  Sum(df) equals the count of
 * documents visible to the current snapshot ONLY under all of these gates --
 * each closes a way Sum(df) could diverge from the live/visible truth:
 *
 *  (1) The query is exactly one plain positive term: nitems==1, the item is a
 *      FTS_QI_VAL, and it carries none of PREFIX/FUZZY/REGEX (a prefix matches
 *      many dict terms, fuzzy/regex fan out via the trigram funnel -- none is a
 *      single df).  No operators means no AND/OR/NOT/PHRASE.  So the match set
 *      is exactly this one term's postings, i.e. exactly Sum(df) documents.
 *      (This term also never sets recheck, so the full path would be exact too.)
 *
 *  (2) Every segment has ndeleted==0 AND livedocslen==0 (no tombstones).  A
 *      tombstone marks an index posting whose heap doc was deleted; df still
 *      counts it, so ANY tombstone makes Sum(df) an OVERCOUNT.  Requiring zero
 *      tombstones everywhere means every counted posting is a doc that was
 *      never deleted-then-vacuumed.
 *
 *  (3) npending==0.  Newly inserted docs live verbatim in the pending list
 *      until merged; they are NOT in any segment df.  A nonzero pending list
 *      could add matches df does not see (undercount), so bail.
 *
 *  (4) The heap is ENTIRELY all-visible to this snapshot: every heap page is
 *      marked all-visible in the visibility map.  The VM all-visible bit is set
 *      only when every tuple on the page is visible to ALL snapshots (it is the
 *      same guarantee the full path relies on to skip a heap probe), so this is
 *      snapshot-safe -- not a stale pg_class heuristic.  This gate is what makes
 *      Sum(df) equal the VISIBLE count rather than the index-time count: with no
 *      tombstones (2) the index believes every posting doc is live, and an all-
 *      visible heap confirms every one of those docs is in fact visible now and
 *      none was deleted-but-not-yet-vacuumed (a dead tuple would leave its page
 *      NOT all-visible) nor inserted-after-build outside pending (also not all-
 *      visible).  Hence each of the Sum(df) postings is one visible document,
 *      one-to-one, and the count is exact.
 *
 * Any concurrent change to tombstones/pending/segments between our metapage
 * read and returning would invalidate the arithmetic; we re-check the directory
 * generation at the end (as the full path does) and bail to it on any change.
 *
 * Note: cost is one O(nblocks) VM scan + one dict lookup per segment, replacing
 * a decode of every posting of a common term.  Falls back on any doubt -- a
 * wrong count is worse than a slow one.
 */
static int64
bm25_count_dictdf_fastpath(Relation index, FtsQuery q)
{
	BM25MetaPageData meta;
	FtsQueryItem *it;
	const char *term;
	int			termlen;
	uint32		gen0;
	uint64		sumdf = 0;
	uint32		s;
	Relation	heap;
	BlockNumber nblocks;
	bool		all_visible = true;

	/* Gate (1): exactly one plain positive term. */
	if (q == NULL || q->nitems != 1)
		return -1;
	it = &q->items[0];
	if (it->type != FTS_QI_VAL ||
		(it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX | FTS_QF_WEIGHTED)) != 0)
		return -1;				/* weighted (term:LABEL) needs the heap recheck, not Sum(df) */

	bm25_read_meta(index, &meta);
	gen0 = meta.generation;

	/* Gate (3): no unmerged pending docs. */
	if (meta.npending != 0)
		return -1;

	/* Gate (2): no tombstones in any segment. */
	for (s = 0; s < meta.nsegments && s < BM25_MAX_SEGMENTS; s++)
		if (meta.segs[s].ndeleted != 0 || meta.segs[s].livedocslen != 0)
			return -1;

	/* Sum the term's df across the segments where it is present. */
	term = FTS_QUERY_ITEMTEXT(q, it);
	termlen = (int) it->termlen;
	for (s = 0; s < meta.nsegments && s < BM25_MAX_SEGMENTS; s++)
	{
		BM25SegMeta *sg = &meta.segs[s];
		uint32		df,
					max_tf,
					foff;
		BlockNumber fpost;

		if (sg->dictstart == InvalidBlockNumber)
			continue;
		if (bm25_lookup_dict(index, sg, term, termlen,
							 &df, &max_tf, &fpost, &foff, NULL))
			sumdf += df;
	}

	/*
	 * Gate (4): the whole heap must be all-visible to this snapshot.  Scan the
	 * VM over every heap page; any page not marked all-visible aborts the fast
	 * path.  (RelationGetNumberOfBlocks is the current physical length; a page
	 * appended by a concurrent inserter is not all-visible, so it fails here or
	 * is caught by the generation re-check below.)
	 */
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	nblocks = RelationGetNumberOfBlocks(heap);
	/*
	 * One visibilitymap_count() -- a popcount over the VM pages -- instead of a
	 * VM_ALL_VISIBLE() call per heap block, which was ~90% of this path on a
	 * 501k-block heap (perf, 2026-10-01).  Every heap block is all-visible iff
	 * the number of all-visible bits equals nblocks: the count cannot exceed
	 * the blocks that exist (the VM's tail bits past nblocks are zero -- the VM
	 * is extended zero-filled and truncated with the heap), and a block the VM
	 * does not cover is simply not counted, so count < nblocks -> bail.  The
	 * count is read without the VM page lock, exactly like the per-block loop
	 * it replaces (VM_ALL_VISIBLE reads the bit unlocked too); the generation
	 * re-check below still guards the index side.
	 */
	{
		BlockNumber nvis = 0;

		visibilitymap_count(heap, &nvis, NULL);
		all_visible = (nvis >= nblocks);	/* nblocks == 0: vacuously true, as before */
	}
	table_close(heap, AccessShareLock);
	if (!all_visible)
		return -1;

	/*
	 * Concurrency: if the segment directory changed while we read it (a merge/
	 * vacuum could have added tombstones or folded pending docs), our gates and
	 * df sum may be stale.  Bail to the full path, which restarts on generation
	 * change itself.
	 */
	if (bm25_read_meta_generation(index) != gen0)
		return -1;

	/* the count depends on every row the index covers and has read none */
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	PredicateLockRelation(heap, GetActiveSnapshot());
	table_close(heap, AccessShareLock);
	return (int64) sumdf;
}

/*
 * How many of the sorted, distinct TIDs are visible to the snapshot.  With
 * `usevm`, those on a page the visibility map marks all-visible are counted
 * without reading it; the map is asked once per page.
 */
static int64
bm25_count_tids(Relation heap, TidSet set, Snapshot snap, bool usevm)
{
	IndexFetchTableData *fetch;
	TupleTableSlot *slot = table_slot_create(heap, NULL);
	Buffer		vmbuf = InvalidBuffer;
	BlockNumber lastblk = InvalidBlockNumber;
	bool		lastvis = false;
	int64		count = 0;
	int			i;

#if PG_VERSION_NUM >= 190000
	fetch = table_index_fetch_begin(heap, SO_NONE);
#else
	fetch = table_index_fetch_begin(heap);
#endif
	for (i = 0; i < set.n; i++)
	{
		ItemPointerData tid = set.tids[i];
		BlockNumber blk = ItemPointerGetBlockNumber(&tid);
		bool		call_again = false,
					all_dead = false;

		if (usevm && blk != lastblk)
		{
			CHECK_FOR_INTERRUPTS();
			lastvis = VM_ALL_VISIBLE(heap, blk, &vmbuf);
			lastblk = blk;
			/* rows counted unread are read all the same, as in an index-only
			 * scan; the fetch below locks the rows it finds itself */
			if (lastvis)
				PredicateLockPage(heap, blk, snap);
		}
		if (lastvis)
		{
			count++;
			continue;
		}
		CHECK_FOR_INTERRUPTS();
		if (table_index_fetch_tuple(fetch, &tid, snap, slot, &call_again, &all_dead))
			count++;
		ExecClearTuple(slot);
	}
	table_index_fetch_end(fetch);
	ExecDropSingleTupleTableSlot(slot);
	if (vmbuf != InvalidBuffer)
		ReleaseBuffer(vmbuf);
	return count;
}

/*
 * bm25_count_visible: MVCC-correct count of documents matching `q`, computed in
 * bulk from the index without the per-tuple executor round-trips of an
 * index(-only) scan: collect the exact match set, then count the visible ones.
 * The caller has predicate-locked the index.
 */
static int64
bm25_count_visible(Relation index, FtsQuery q)
{
	TidSet		matches;
	Snapshot	snap = GetActiveSnapshot();
	Relation	heap;
	int64		count;
	uint32		gen0;

	/*
	 * The count pushdown (CustomScan), fts_count() and bm25_count_visible_oid()
	 * all funnel through here and bypass the executor's index-scan machinery, so
	 * account for the scan explicitly: one index scan, and idx_tup_read = the
	 * matching index entries (like a bitmap index scan reports its bitmap size).
	 */
	pgstat_count_index_scan(index);

	/*
	 * Fast path: a single plain term over a fully-visible, tombstone-free,
	 * pending-free index is counted from the dictionary df alone -- no posting
	 * decode, no heap probe.  Returns -1 (fall through) on any doubt.
	 */
	count = bm25_count_dictdf_fastpath(index, q);
	if (count >= 0)
	{
		pgstat_count_index_tuples(index, count);
		return count;
	}

	gen0 = bm25_read_meta_generation(index);
	matches = bm25_collect_exact(index, q);
	pgstat_count_index_tuples(index, matches.n);
	if (matches.n == 0)
		return 0;

	/*
	 * No index page stays pinned between collecting the TIDs and reading the
	 * visibility map, so a VACUUM can remove dead rows among them and then mark
	 * their pages all-visible.  It records its tombstones in the index first,
	 * which moves the generation: if that happened, take nothing from the map.
	 * The heap knows which of these TIDs are visible, whatever became of them.
	 */
	heap = table_open(index->rd_index->indrelid, AccessShareLock);
	count = bm25_count_tids(heap, matches, snap, true);
	if (bm25_read_meta_generation(index) != gen0)
		count = bm25_count_tids(heap, matches, snap, false);
	table_close(heap, AccessShareLock);
	pfree(matches.tids);
	return count;
}

/*
 * bm25_count_visible_oid: same as fts_count() but callable from C with an index
 * OID (used by the COUNT-pushdown CustomScan).  Opens the index under
 * AccessShareLock, counts, closes.
 */
int64
bm25_count_visible_oid(Oid indexoid, FtsQuery q)
{
	Relation	index = index_open(indexoid, AccessShareLock);
	int64		c;

	PredicateLockRelation(index, GetActiveSnapshot());
	c = bm25_count_visible(index, q);
	index_close(index, AccessShareLock);
	return c;
}

/*
 * bm25_estimate_matchfrac: the planner's selectivity for `d @@@ q` on this index
 * (fts_matchsel, pg_fts_customscan.c): the query's match-count bound over the
 * segment dictionaries (bm25_query_segdf: a term's df, AND/PHRASE the min, OR
 * the sum, NOT the segment total) divided by the segment document count.  A
 * real estimate from the index instead of tsmatchsel's fixed default, so a
 * common term is not priced like a rare one -- which made the planner choose a
 * bitmap scan + Sort for an ORDER BY <=> LIMIT (I11): the Sort then
 * re-evaluated the index expression per match.  Returns -1 -- the caller
 * falls back to tsmatchsel -- if the index is not a bm25 index, its segments
 * hold fewer documents than its pending list, or bm25_query_segdf cannot
 * estimate the query (a modifier term; a term only the pending list may hold).
 */
double
bm25_estimate_matchfrac(Oid indexoid, FtsQuery q)
{
	Relation	index;
	BM25MetaPageData meta;
	double		n,
				hits,
				frac;
	bool		noest;
	uint32		s;

	index = index_open(indexoid, AccessShareLock);
	if (index->rd_rel->relam != get_index_am_oid("fts", true))
	{
		index_close(index, AccessShareLock);
		return -1.0;
	}
	bm25_read_meta(index, &meta);
	/*
	 * Estimate from the segments alone and read the pending list as a sample of
	 * the same corpus: selectivity = segment df / segment documents (both count
	 * tombstoned documents, so the ratio is consistent).  1.14.0 used the
	 * ordering scan's upper bound here, which is the whole corpus whenever
	 * anything is pending -- the steady state of an index taking inserts -- so
	 * every @@@ looked like it matched the table and the planner chose Seq
	 * Scans (CHANGELOG 1.14.1).  A prefix/fuzzy/regex/weighted term has
	 * no cheap df, and a term in no segment may be in any number of pending
	 * documents: fall back to tsmatchsel (the 1.13.0 estimate) rather than claim
	 * the query matches everything or nothing.  So does an index whose
	 * segments hold fewer documents than its pending list (or none): the
	 * estimate is about segment df x (n + npending) / n and the true count is
	 * at least segment df, so requiring n >= npending caps the overestimate
	 * at 2x (10 indexed documents read as all-match must not mean a Seq Scan).
	 */
	n = 0;
	for (s = 0; s < meta.nsegments; s++)
		n += meta.segs[s].ndocs;
	if (n < 1.0 || n < (double) meta.npending)
	{
		index_close(index, AccessShareLock);
		return -1.0;
	}
	hits = bm25_query_segdf(index, q, &meta, n, &noest);
	index_close(index, AccessShareLock);
	if (noest)
		return -1.0;
	frac = hits / n;
	if (frac < 0.0)
		frac = 0.0;
	if (frac > 1.0)
		frac = 1.0;
	return frac;
}

PG_FUNCTION_INFO_V1(fts_count);

/* fts_count(regclass, ftsquery) -> bigint : MVCC-correct count via the index */
Datum
fts_count(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	FtsQuery	q = PG_GETARG_FTSQUERY(1);
	Relation	index;
	int64		c;

	index = bm25_open_readable(indexoid);
	c = bm25_count_visible(index, q);
	index_close(index, AccessShareLock);
	PG_RETURN_INT64(c);
}

PG_FUNCTION_INFO_V1(fts_search);

Datum
fts_search(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;
	ScoredTid  *results;

	if (SRF_IS_FIRSTCALL())
	{
		Oid			indexoid = PG_GETARG_OID(0);
		FtsQuery	q = PG_GETARG_FTSQUERY(1);
		int			k = PG_GETARG_INT32(2);
		MemoryContext oldctx;
		Relation	index;
		FtsRankStats rs;
		int			waits = 0;
		int			nvis;
		TupleDesc	tupdesc;

		funcctx = SRF_FIRSTCALL_INIT();
		oldctx = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
			elog(ERROR, "return type must be a row type");
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		index = bm25_open_readable(indexoid);
		/* This native top-k bypasses the executor's index-scan machinery; count
		 * the scan and the returned index entries ourselves. */
		pgstat_count_index_scan(index);
		(void) bm25_rank_stats(list_make1_oid(indexoid), q, &rs, &waits);
		nvis = bm25_topk_visible(index, q, &rs, k, false, &results);
		pgstat_count_index_tuples(index, nvis);
		index_close(index, AccessShareLock);

		funcctx->max_calls = nvis;
		funcctx->user_fctx = results;
		MemoryContextSwitchTo(oldctx);
	}

	funcctx = SRF_PERCALL_SETUP();
	results = (ScoredTid *) funcctx->user_fctx;

	if (funcctx->call_cntr < funcctx->max_calls)
	{
		Datum		values[2];
		bool		nulls[2] = {false, false};
		HeapTuple	tuple;
		ItemPointer tidcopy = palloc(sizeof(ItemPointerData));

		*tidcopy = results[funcctx->call_cntr].tid;
		values[0] = PointerGetDatum(tidcopy);
		values[1] = Float8GetDatum(results[funcctx->call_cntr].score);
		tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
		SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
	}
	SRF_RETURN_DONE(funcctx);
}

/* ----- lexical anomaly detection: rare-term (low-df) dictionary tail ----- */

/* term-df hash key width; matches the build side's BM25_TERMKEYLEN ceiling */
#define BM25_ANOM_TERMKEYLEN 64

/*
 * fts_anomalous_docs(index regclass, k int, max_df int)
 *   -> setof (ctid tid, score float8, rarest_term text, min_df int)
 *
 * Surface the top-k most lexically-anomalous documents: those containing
 * globally rare terms.  A document's anomaly score is the MAX idf over its
 * terms -- i.e. it is driven by the document's single rarest term.  Because the
 * rarest terms have the SHORTEST posting lists, this is answered by walking the
 * LOW-df tail of the dictionary and emitting those few documents; the vast bulk
 * of the dictionary (common, high-df terms) is skipped before any posting is
 * decoded, so it is cheap and NOT a full-corpus scan.
 *
 * idf = log(1 + (N - df + 0.5)/(df + 0.5)), the same rarity value BM25 uses.
 * `df` is the GLOBAL document frequency: a term is summed across all segments
 * (segments share one corpus) before its idf is computed, so a doc split across
 * two segments is not made to look artificially rare.
 *
 * `max_df` caps which terms count as "rare": only terms with global df <=
 * max_df contribute.  When NULL (-1 from the strict SQL wrapper's default) it
 * defaults to max(N/1000, 1) -- a small fraction of the corpus, keeping the
 * walk on the low-df tail.
 *
 * MVCC: only documents visible to the caller's snapshot are returned, each with
 * the ctid of its visible row version, so the ctid joins back to the table.
 */

/* term -> summed-across-segments df; key is the NUL-terminated term text.
 * Note: a term longer than BM25_ANOM_TERMKEYLEN-1 is truncated for the df
 * key (same ceiling the build side takes at 64); two such terms sharing that
 * prefix would share a df bucket -> slightly conservative rarity.  Widen the
 * key or chain (like add_posting) if long distinct tokens must rank exactly. */
typedef struct AnomTermDf
{
	char		term[BM25_ANOM_TERMKEYLEN]; /* dynahash string key */
	uint64		gdf;			/* global df, summed across segments (uint64 so a
								 * term in >2^32 docs does not wrap) */
} AnomTermDf;

/* per-document running max: its best (rarest) term's idf and that term's df */
typedef struct AnomDoc
{
	uint64		docid;			/* dynahash blob key */
	double		score;			/* best idf seen for this doc */
	uint32		min_df;			/* the driving term's global df */
	char	   *rarest_term;	/* palloc'd copy of the driving term */
	int			rarest_len;
}			AnomDoc;

typedef struct AnomResult
{
	ItemPointerData tid;
	double		score;
	char	   *rarest_term;
	int			rarest_len;
	int32		min_df;
}			AnomResult;

static int
cmp_anom_desc(const void *a, const void *b)
{
	double		sa = ((const AnomResult *) a)->score;
	double		sb = ((const AnomResult *) b)->score;

	if (sa < sb)
		return 1;
	if (sa > sb)
		return -1;
	return 0;
}

PG_FUNCTION_INFO_V1(fts_anomalous_docs);

Datum
fts_anomalous_docs(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;
	AnomResult *results;

	if (SRF_IS_FIRSTCALL())
	{
		Oid			indexoid;
		int			k = PG_ARGISNULL(1) ? 100 : PG_GETARG_INT32(1);
		/* max_df NULL -> auto (small fraction of N); the func is non-STRICT so a
		 * NULL default reaches C rather than short-circuiting to no rows */
		bool		max_df_null = PG_ARGISNULL(2);
		int			max_df_arg = max_df_null ? -1 : PG_GETARG_INT32(2);
		MemoryContext oldctx;
		Relation	index;
		BM25MetaPageData meta;
		BM25Tombstones tombs;
		TupleDesc	tupdesc;
		HTAB	   *dfht;		/* term -> global df */
		HTAB	   *docht;		/* docid -> AnomDoc */
		HASHCTL		ctl;
		double		N;
		int			max_df;
		uint32		s;
		HASH_SEQ_STATUS seq;
		AnomDoc    *dslot;
		int			ndocs_found;
		int			nfound;
		int			nout;
		int			i;
		Relation	heap;
		TupleTableSlot *slot;
		IndexFetchTableData *fetch;

		funcctx = SRF_FIRSTCALL_INIT();
		oldctx = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
			elog(ERROR, "return type must be a row type");
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		if (PG_ARGISNULL(0))
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("index argument must not be null")));
		indexoid = PG_GETARG_OID(0);

		if (k <= 0)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("k must be positive")));

		index = bm25_open_readable(indexoid);
		bm25_read_meta(index, &meta);
		N = meta.ndocs;

		/* effective max_df: arg, else a small fraction of N (floor 1) */
		if (!max_df_null && max_df_arg >= 0)
			max_df = max_df_arg;
		else
			max_df = Max((int) (N / 1000.0), 1);

		/* empty index (or nothing to rank): return no rows */
		if (N <= 0 || meta.nsegments == 0)
		{
			index_close(index, AccessShareLock);
			funcctx->max_calls = 0;
			MemoryContextSwitchTo(oldctx);
			funcctx = SRF_PERCALL_SETUP();
			SRF_RETURN_DONE(funcctx);
		}

		bm25_tombstones_load(index, &meta, &tombs);

		/*
		 * Pass 1 -- walk every segment's DICTIONARY (no postings decoded) and
		 * sum df per distinct term text into dfht.  This is cheap: dict pages
		 * only, one entry per distinct term.  It gives the true global df so a
		 * term appearing in several segments is not mistaken for rarer than it
		 * is.
		 */
		MemSet(&ctl, 0, sizeof(ctl));
		ctl.keysize = BM25_ANOM_TERMKEYLEN;
		ctl.entrysize = sizeof(AnomTermDf);
		ctl.hcxt = CurrentMemoryContext;
		dfht = hash_create("fts anomaly term df", 4096, &ctl,
						   HASH_ELEM | HASH_STRINGS | HASH_CONTEXT);

		for (s = 0; s < meta.nsegments; s++)
		{
			BlockNumber blk = meta.segs[s].dictstart;

			while (blk != InvalidBlockNumber)
			{
				Buffer		buffer;
				Page		page;
				char	   *ptr,
						   *end;
				BlockNumber next;

				CHECK_FOR_INTERRUPTS();	/* between dict pages, no buffer lock held: safe to unwind */
				buffer = bm25_scan_readbuf(index, blk);
				if (buffer == InvalidBuffer)
					break;	/* block truncated by a concurrent fts_vacuum: end of chain */
				LockBuffer(buffer, BUFFER_LOCK_SHARE);
				page = BufferGetPage(buffer);
				ptr = (char *) PageGetContents(page);
				end = bm25_page_data_end(page);
				next = BM25PageGetOpaque(page)->nextblk;

				while (ptr < end)
				{
					BM25DictEntry *de = (BM25DictEntry *) ptr;
					Size		esize;
					char		key[BM25_ANOM_TERMKEYLEN];
					int			klen;
					AnomTermDf *te;
					bool		found;

					if (!bm25_dict_entry_fits(de, end))
						break;	/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
					esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
					if (BM25_DICT_NOTERMS(de))
					{
						ptr += esize;
						continue;
					}
					klen = Min((int) de->termlen, BM25_ANOM_TERMKEYLEN - 1);
					memcpy(key, de->term, klen);
					key[klen] = '\0';
					te = (AnomTermDf *) hash_search(dfht, key, HASH_ENTER,
													&found);
					if (!found)
						te->gdf = 0;
					te->gdf += de->df;
					ptr += esize;
				}
				UnlockReleaseBuffer(buffer);
				blk = next;
			}
		}

		/*
		 * Pass 2 -- walk the dicts again; for terms whose GLOBAL df <= max_df
		 * (the rare tail only), decode their (few) postings and keep, per
		 * document, the maximum idf seen (the doc's rarest term).  Common terms
		 * are skipped BEFORE any posting decode -- this is the cheap-tail
		 * filter that keeps the whole thing off a full-corpus scan.
		 */
		MemSet(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(uint64);
		ctl.entrysize = sizeof(AnomDoc);
		ctl.hcxt = CurrentMemoryContext;
		docht = hash_create("fts anomaly docs", 4096, &ctl,
							HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

		for (s = 0; s < meta.nsegments; s++)
		{
			BlockNumber blk = meta.segs[s].dictstart;

			while (blk != InvalidBlockNumber)
			{
				Buffer		buffer;
				Page		page;
				char	   *ptr,
						   *end;
				BlockNumber next;

				CHECK_FOR_INTERRUPTS();	/* between dict pages, no buffer lock held: safe to unwind */
				buffer = bm25_scan_readbuf(index, blk);
				if (buffer == InvalidBuffer)
					break;	/* block truncated by a concurrent fts_vacuum: end of chain */
				LockBuffer(buffer, BUFFER_LOCK_SHARE);
				page = BufferGetPage(buffer);
				ptr = (char *) PageGetContents(page);
				end = bm25_page_data_end(page);
				next = BM25PageGetOpaque(page)->nextblk;

				while (ptr < end)
				{
					BM25DictEntry *de = (BM25DictEntry *) ptr;
					Size		esize;
					char		key[BM25_ANOM_TERMKEYLEN];
					int			klen;
					AnomTermDf *te;
					uint64		gdf;
					double		idf;
					BM25Posting *post;
					int			np,
								j;
					sm_cursor_t tc = SM_CURSOR_INIT;	/* postings ascend: one forward cursor */

					if (!bm25_dict_entry_fits(de, end))
						break;	/* recycled/corrupt page: stop (see bm25_dict_entry_fits) */
					esize = MAXALIGN(offsetof(BM25DictEntry, term) + de->termlen);
					if (BM25_DICT_NOTERMS(de))
					{
						ptr += esize;
						continue;
					}
					klen = Min((int) de->termlen, BM25_ANOM_TERMKEYLEN - 1);
					memcpy(key, de->term, klen);
					key[klen] = '\0';
					te = (AnomTermDf *) hash_search(dfht, key, HASH_FIND, NULL);
					gdf = te ? te->gdf : de->df;

					/* THE cheap-tail filter: skip common terms before decode.
					 * Compare as unsigned against the (non-negative) max_df so a
					 * huge gdf cannot cast to a negative int and slip past the
					 * filter (max_df is >= 1 here). */
					if (gdf == 0 || gdf > (uint64) max_df)
					{
						ptr += esize;
						continue;
					}

					idf = bm25_index_idf(N, (double) gdf);

					np = bm25_decode_term(index, de->firstposting,
										  de->firstoffset, de->df,
										  &post, NULL, false, NULL, true,
										  meta.segs[s].doclenstart == InvalidBlockNumber);
					for (j = 0; j < np; j++)
					{
						uint64		docid = bm25_tid_to_docid(&post[j].tid);
						AnomDoc    *doc;
						bool		found;

						/* skip docs tombstoned in THIS segment */
						if (tombs.hasany && tombs.present[s] &&
							sm_contains(&tombs.maps[s], docid, &tc))
							continue;

						doc = (AnomDoc *) hash_search(docht, &docid, HASH_ENTER,
													  &found);
						if (!found || idf > doc->score)
						{
							if (!found)
								doc->docid = docid;
							doc->score = idf;
							doc->min_df = gdf;
							doc->rarest_term = (char *) palloc(de->termlen + 1);
							memcpy(doc->rarest_term, de->term, de->termlen);
							doc->rarest_term[de->termlen] = '\0';
							doc->rarest_len = de->termlen;
						}
					}
					pfree(post);
					ptr += esize;
				}
				UnlockReleaseBuffer(buffer);
				blk = next;
			}
		}

		bm25_tombstones_free(&tombs);

		/* collect the rare-tail doc set and take the top-k by score */
		ndocs_found = (int) hash_get_num_entries(docht);
		results = (AnomResult *) palloc(Max(ndocs_found, 1) *	/* alloc-ok: rare-tail result set (low-df anomaly scan) */
										sizeof(AnomResult));
		nfound = 0;
		hash_seq_init(&seq, docht);
		while ((dslot = (AnomDoc *) hash_seq_search(&seq)) != NULL)
		{
			bm25_docid_to_tid(dslot->docid, &results[nfound].tid);
			results[nfound].score = dslot->score;
			results[nfound].min_df = (int32) dslot->min_df;
			results[nfound].rarest_term = dslot->rarest_term;
			results[nfound].rarest_len = dslot->rarest_len;
			nfound++;
		}

		qsort(results, nfound, sizeof(AnomResult), cmp_anom_desc);

		/* keep the first k visible ones, under their visible version's ctid */
		heap = table_open(index->rd_index->indrelid, AccessShareLock);
		slot = table_slot_create(heap, NULL);
#if PG_VERSION_NUM >= 190000
		fetch = table_index_fetch_begin(heap, SO_NONE);
#else
		fetch = table_index_fetch_begin(heap);
#endif
		nout = 0;
		for (i = 0; i < nfound && nout < k; i++)
		{
			bool		call_again = false;
			bool		all_dead = false;

			CHECK_FOR_INTERRUPTS();
			if (table_index_fetch_tuple(fetch, &results[i].tid, GetActiveSnapshot(),
										slot, &call_again, &all_dead))
				results[nout++] = results[i];
			ExecClearTuple(slot);
		}
		table_index_fetch_end(fetch);
		ExecDropSingleTupleTableSlot(slot);
		table_close(heap, AccessShareLock);
		index_close(index, AccessShareLock);

		funcctx->max_calls = nout;
		funcctx->user_fctx = results;
		MemoryContextSwitchTo(oldctx);
	}

	funcctx = SRF_PERCALL_SETUP();
	results = (AnomResult *) funcctx->user_fctx;

	if (funcctx->call_cntr < funcctx->max_calls)
	{
		AnomResult *r = &results[funcctx->call_cntr];
		Datum		values[4];
		bool		nulls[4] = {false, false, false, false};
		HeapTuple	tuple;
		ItemPointer tidcopy = palloc(sizeof(ItemPointerData));

		*tidcopy = r->tid;
		values[0] = PointerGetDatum(tidcopy);
		values[1] = Float8GetDatum(r->score);
		values[2] = PointerGetDatum(cstring_to_text_with_len(r->rarest_term,
															 r->rarest_len));
		values[3] = Int32GetDatum(r->min_df);
		tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
		SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
	}
	SRF_RETURN_DONE(funcctx);
}
