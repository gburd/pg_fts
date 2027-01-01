/*-------------------------------------------------------------------------
 *
 * pg_fts_for.h
 *		Frame-of-reference (FOR) integer bit-packing codec for pg_fts.
 *
 * The compression core of the bm25 posting blocks, extracted here as pure
 * standalone C (no PostgreSQL includes) so it can be exercised by standalone
 * property tests (test/hegel/) while remaining the single source of truth --
 * pg_fts_am.c #includes this header rather than carrying its own copy.
 *
 * When included from a PostgreSQL backend TU, postgres.h has already defined
 * uint64/uint32; the guards below keep this header from redefining them.  When
 * included from a standalone test, it provides them from <stdint.h>.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  pg_fts_for.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PG_FTS_FOR_H
#define PG_FTS_FOR_H

#include <stdint.h>
#include <string.h>
#ifdef _MSC_VER
#include <intrin.h>				/* _BitScanReverse */
#endif

/*
 * PostgreSQL's c.h defines uint64/uint32 and UINT64CONST; only supply them when
 * we are compiled outside the backend (postgres.h not included).  PG guards its
 * own typedefs with HAVE_UINT64 etc., so we key off UINT64CONST, which is only
 * defined by c.h.
 */
#ifndef UINT64CONST
typedef uint64_t uint64;
typedef uint32_t uint32;
typedef uint8_t uint8;
#define UINT64CONST(x) ((uint64) x##ULL)
#endif

/*
 * FOR (frame-of-reference) bit-packing of a block's three columns (docid gaps,
 * tfs, doclens) as Structure-of-Arrays.  Each column is [u8 bitwidth][packed
 * little-endian bitstream of `n` values].  Small, uniform values (the common
 * case for delta-coded docids and tf/doclen) pack to a few bits each instead of
 * a whole varint byte -- this both shrinks the index and cuts decode cost.
 * Width 0 means every value is 0 (no bits stored).
 */
static inline int
bm25_bitwidth(uint64 maxval)
{
	int			w = 0;

	while (maxval)
	{
		w++;
		maxval >>= 1;
	}
	return w;				/* 0 if maxval==0 */
}

/* pack n values at `width` bits each into buf starting at bit offset 0; returns
 * bytes written (including the leading width byte). */
static inline int
bm25_for_pack(const uint64 *vals, int n, unsigned char *buf)
{
	uint64		maxv = 0;
	int			width;
	int			i;
	int			bitpos;
	int			nbytes;

	for (i = 0; i < n; i++)
		if (vals[i] > maxv)
			maxv = vals[i];
	width = bm25_bitwidth(maxv);
	buf[0] = (unsigned char) width;
	if (width == 0)
		return 1;
	nbytes = 1 + (n * width + 7) / 8;
	memset(buf + 1, 0, nbytes - 1);
	bitpos = 0;
	for (i = 0; i < n; i++)
	{
		/*
		 * OR the value's bits in a byte at a time: the same little-endian bit
		 * order as the old per-bit loop (bit b of value i at stream bit
		 * bitpos + b), so the byte stream is identical.  The per-bit loop was
		 * over half of a merge (1.11.0).  vals[i] < 2^width by construction
		 * (width is the bit width of the column maximum).
		 */
		uint64		v = vals[i];
		int			abs = bitpos;
		int			left = width;

		while (left > 0)
		{
			int			sh = abs & 7;
			int			take = (8 - sh < left) ? 8 - sh : left;

			buf[1 + (abs >> 3)] |= (unsigned char) ((v & ((1u << take) - 1)) << sh);
			v >>= take;
			abs += take;
			left -= take;
		}
		bitpos += width;
	}
	return nbytes;
}

/* unpack n values at the width stored in buf[0]; returns bytes consumed. */
static inline int
bm25_for_unpack(const unsigned char *buf, int n, uint64 *out)
{
	int			width = buf[0];
	int			i;
	int			bitpos;
	const unsigned char *bits;
	uint64		mask;

	if (width == 0)
	{
		for (i = 0; i < n; i++)
			out[i] = 0;
		return 1;
	}

	bits = buf + 1;
	mask = (width >= 64) ? ~UINT64CONST(0) : (((uint64) 1 << width) - 1);
	bitpos = 0;

	/*
	 * Fast path (1.9.0): for width <= 56 every value fits in one 8-byte window
	 * starting at its first byte (shift <= 7, so shift + width <= 63), so one
	 * unaligned little-endian load replaces the byte-assembly loop below, which
	 * was ~30% of a common-term ranked query (perf, 2026-10-01).  The window may
	 * extend past this column's last byte, so take it only while 8 bytes remain
	 * inside the column's own extent [bits, bits + colbytes) -- never reading
	 * past what the encoder wrote -- and finish with the exact loop.  Same bits,
	 * same result, on any architecture: memcpy into a uint64, byte-swapped on a
	 * big-endian host (the stream is little-endian by definition).
	 */
	if (width <= 56)
	{
		int			colbytes = (n * width + 7) / 8;

		for (i = 0; i < n; i++)
		{
			int			byte = bitpos >> 3;
			uint64		w;

			if (byte + 8 > colbytes)
				break;
			memcpy(&w, bits + byte, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
			w = __builtin_bswap64(w);
#elif !defined(__BYTE_ORDER__)
			/* byte order unknown at compile time (non-GCC/Clang): assemble
			 * little-endian explicitly -- correct everywhere, just slower */
			{
				int			kk;

				w = 0;
				for (kk = 0; kk < 8; kk++)
					w |= (uint64) bits[byte + kk] << (kk * 8);
			}
#endif
			out[i] = (w >> (bitpos & 7)) & mask;
			bitpos += width;
		}
	}
	else
		i = 0;
	for (; i < n; i++)
	{
		int			byte = bitpos >> 3;
		int			shift = bitpos & 7;
		uint64		v;

		/*
		 * A value spans at most width+7 bits, so a single unaligned load of
		 * the covering bytes at `byte` plus shift/mask extracts it when
		 * shift+width <= 64.  For the rare wide case (shift+width > 64)
		 * assemble across a 9-byte window.  Replaces the per-bit inner loop
		 * that dominated posting decode.
		 */
		if (shift + width <= 64)
		{
			uint64		w = 0;
			int			nb = (shift + width + 7) >> 3;
			int			k;

			for (k = 0; k < nb; k++)
				w |= (uint64) bits[byte + k] << (k * 8);
			v = (w >> shift) & mask;
		}
		else
		{
			uint64		lo = 0,
						hi;
			int			k;

			for (k = 0; k < 8; k++)
				lo |= (uint64) bits[byte + k] << (k * 8);
			hi = bits[byte + 8];
			/*
			 * shift is in [0,7]; (64 - shift) == 64 only when shift == 0, which
			 * reaches this wide branch solely for a corrupt width > 64 (a valid
			 * width <= 64 gives shift >= 1 here).  A 64-bit shift is undefined in
			 * C, so when shift == 0 the high word contributes nothing -- take lo
			 * directly.  Keeps every valid-width result identical while making a
			 * corrupt on-disk width byte safe rather than UB.
			 */
			if (shift == 0)
				v = lo & mask;
			else
				v = ((lo >> shift) | (hi << (64 - shift))) & mask;
		}
		out[i] = v;
		bitpos += width;
	}
	return 1 + (n * width + 7) / 8;
}

/* Byte length of a FOR column of n values, given its leading width byte -- used
 * to skip a column (e.g. tf/doclen) without unpacking any value. */
static inline int
bm25_for_bytelen(const unsigned char *buf, int n)
{
	int			width = buf[0];

	return (width == 0) ? 1 : 1 + (n * width + 7) / 8;
}

/*
 * Do `ncols` consecutive FOR columns of n values each fit in the first `len`
 * bytes of buf?  Each column's size comes from its own width byte, which is
 * on-disk data: a reader that has checked only a block's declared length must
 * call this before bm25_for_unpack / bm25_for_get, or a corrupt width byte
 * reads past the block (found by test/cbmc ondisk_harness, CHANGELOG
 * 1.16.0).  A width above 64 is never written, so it is rejected.  Every
 * width byte is read only after the bytes before it are proved to fit.  Sets
 * *used (if given) to the bytes the columns occupy.
 */
static inline int
bm25_for_cols_fit(const unsigned char *buf, uint64 len, int n, int ncols,
				  uint64 *used)
{
	uint64		off = 0;
	int			c;

	for (c = 0; c < ncols; c++)
	{
		unsigned int w;

		if (off >= len)
			return 0;			/* no room for this column's width byte */
		w = buf[off];
		if (w > 64)
			return 0;
		off += (w == 0) ? 1 : 1 + ((uint64) n * w + 7) / 8;
		if (off > len)
			return 0;
	}
	if (used)
		*used = off;
	return 1;
}

/* Random-access one value at index i from a FOR column (buf[0] = width).
 * O(width), no full-column unpack -- lets the WAND hot path decode a posting's
 * tf/doclen only when it is actually scored, skipping pruned blocks entirely. */
static inline uint64
bm25_for_get(const unsigned char *buf, int i)
{
	int			width = buf[0];
	const unsigned char *bits;
	int			bitpos;
	int			byte;
	int			shift;
	uint64		mask;

	if (width == 0)
		return 0;
	bits = buf + 1;
	bitpos = i * width;
	byte = bitpos >> 3;
	shift = bitpos & 7;
	mask = (width >= 64) ? ~UINT64CONST(0) : (((uint64) 1 << width) - 1);

	/*
	 * Same word-load/shift/mask extraction bm25_for_unpack() uses, rather than
	 * the per-bit loop this function used to run.  A value spans at most
	 * width+7 bits, so the covering bytes give it in one pass when
	 * shift+width <= 64; the wide case assembles across a 9-byte window.
	 *
	 * This is on the per-posting hot path twice over: wand_contrib_cur() reads
	 * `tf` through it for EVERY scored posting, and the v3 inline-doclen path
	 * reads |D| through it too.  The per-bit version cost `width` branches per
	 * call (profiled 2026-09-06).
	 */
	if (shift + width <= 64)
	{
		uint64		w = 0;
		int			nb = (shift + width + 7) >> 3;
		int			k;

		for (k = 0; k < nb; k++)
			w |= (uint64) bits[byte + k] << (k * 8);
		return (w >> shift) & mask;
	}
	else
	{
		uint64		lo = 0;
		int			k;

		for (k = 0; k < 8; k++)
			lo |= (uint64) bits[byte + k] << (k * 8);
		/*
		 * shift == 0 here only for a corrupt width > 64 (a valid width <= 64
		 * gives shift >= 1 in this branch); a 64-bit shift is UB, and the high
		 * word contributes nothing in that case.  Mirrors bm25_for_unpack().
		 */
		if (shift == 0)
			return lo & mask;
		return ((lo >> shift) | ((uint64) bits[byte + 8] << (64 - shift))) & mask;
	}
}

/*
 * doclen quantization (Lucene/Tantivy "fieldnorm"): map an integer document
 * length to a single byte and back.  Used by the per-segment doclen sidecar
 * (format v4) so BM25 length-normalization is a byte, not a per-posting uint32.
 *
 * Encoding is a mini 8-bit float: a 5-bit exponent and a 3-bit mantissa
 * (SmallFloat.intToByte4 / byte4ToInt).  It is monotonic (a longer doc never
 * encodes to a smaller byte after decode), exact for the smallest lengths, and
 * increasingly coarse for large lengths -- exactly right for BM25, where length
 * enters only through the normalization denominator, so a few-percent error on a
 * long document is invisible in the score ORDERING.  avgdl stays EXACT (from
 * BM25SegMeta.sumdoclen/ndocs); only the per-doc denominator is quantized.
 *
 * Decode is total (every one of the 256 bytes maps to a length), so a scorer
 * can precompute a 256-entry length-norm factor table and index it by the byte.
 */
static inline uint8
fts_doclen_to_byte(uint32 len)
{
	uint32		exp;
	uint32		mant;
	uint32		e;
	uint32		hb;

	if (len == 0)
		return 0;
	if (len <= 7)
		return (uint8) len;		/* 0..7 exact (exponent field 0) */
#ifdef _MSC_VER
	{
		unsigned long idx;

		_BitScanReverse(&idx, len);	/* MSVC has no __builtin_clz; len > 7 so a bit is set */
		hb = (uint32) idx;
	}
#else
	hb = 31 - (uint32) __builtin_clz(len);	/* highest set bit */
#endif
	exp = hb - 3;						/* keep 4 significant bits: 1 + 3 mantissa */
	mant = (len >> exp) & 0x07;
	e = exp + 1;						/* exponent field (>=1 for len>=8) */
	if (e > 31)
	{
		e = 31;
		mant = 7;
	}
	return (uint8) ((e << 3) | mant);
}

static inline uint32
fts_byte_to_doclen(uint8 b)
{
	uint32		mant = b & 0x07;
	uint32		e = (b >> 3) & 0x1F;

	if (e == 0)
		return mant;					/* 0..7 exact */
	return (0x08u | mant) << (e - 1);	/* implicit leading 1, shift back */
}

/*
 * Every length that encodes to `b` lies in [fts_byte_to_doclen(b),
 * fts_byte_to_doclen(b) + fts_byte_doclen_width(b)]: the dropped low bits.  0
 * for the exact codes (lengths 0..15).  Lets a caller bound a sum of lengths it
 * only has bytes for (CHANGELOG 1.17.0: the corpus total after deletes).
 */
static inline uint32
fts_byte_doclen_width(uint8 b)
{
	uint32		e = (b >> 3) & 0x1F;

	return e >= 2 ? (1u << (e - 1)) - 1 : 0;
}

/*
 * Score frontier of a posting block.
 *
 * A block header bounds the block's scores by one (term frequency, length) pair.
 * It is loose when the highest frequency and the shortest document belong to
 * different postings.  A full block with more than one undominated pair
 * therefore also stores up to BM25_FRONTIER_MAX pairs (tf, len) such that every
 * posting has a pair with
 *
 *		posting.tf <= tf   and   posting.len / posting.tf >= len / tf
 *
 * and so scores at most as much as that pair, for any average length and idf.
 *
 * On disk the pairs follow the block's three FOR columns and count as part of
 * its bytelen, which readers that do not know them skip.  A block of a segment
 * with a length sidecar has no third column, so a column of width 0, one zero
 * byte, comes before the pairs there.  Such readers decode it as lengths of 0,
 * which is also what they use for a block without that column.
 *
 * The first pair's tf is the header's max_tf and is not repeated:
 *		len1 [tf2 len2 [tf3 len3]]
 * one byte each, the lengths encoded by fts_doclen_to_byte().
 */
#define BM25_FRONTIER_MAX	3
#define BM25_FRONTIER_BYTES	(2 * BM25_FRONTIER_MAX - 1)

/*
 * Compute the pairs of a block of n postings whose highest frequency is max_tf,
 * into buf (BM25_FRONTIER_BYTES).  Returns the bytes used, or 0 if the header's
 * pair is as good or max_tf does not fit a byte.
 *
 * All of this is integer arithmetic on rounded lengths, and every step rounds a
 * length down, so the pairs are valid whether a posting is scored with its
 * exact or its rounded length.
 */
static inline int
bm25_frontier_pack(const uint64 *tfs, const uint64 *dls, int n, uint32 max_tf,
				   unsigned char *buf)
{
	uint32		shortest[256];	/* by tf: the smallest length */
	uint64		tf[256];
	uint64		len[256];
	uint64		total = 0;
	double		avg;
	int			np = 0;
	int			i;
	uint32		t;

	if (max_tf == 0 || max_tf > 255)
		return 0;
	memset(shortest, 255, (max_tf + 1) * sizeof(shortest[0]));
	for (i = 0; i < n; i++)
	{
		uint32		dl = (uint32) dls[i];
		uint32		least = shortest[tfs[i]];

		shortest[tfs[i]] = dl < least ? dl : least;
		total += dl;
	}
	avg = (double) total / n;
	/* a pair counts if no posting of the same or a higher tf is as short */
	for (t = max_tf; t > 0; t--)
	{
		uint32		rounded;

		if (shortest[t] == UINT32_MAX)
			continue;
		rounded = fts_byte_to_doclen(fts_doclen_to_byte(shortest[t]));
		if (np == 0 || rounded < len[np - 1])
		{
			tf[np] = t;
			len[np++] = rounded;
		}
	}
	if (np < 2)
		return 0;

	/*
	 * Join neighbours until they fit.  The joined pair has the higher tf and the
	 * largest length that still covers both.  Join the two that give the lowest
	 * score, taking the block's own average length for the corpus's.
	 */
	while (np > BM25_FRONTIER_MAX)
	{
		double		lowest = 0.0;
		uint64		joined = 0;
		int			at = -1;

		for (i = 0; i + 1 < np; i++)
		{
			uint64		l = tf[i] * len[i + 1] / tf[i + 1];
			double		w;

			if (l > len[i])
				l = len[i];
			w = (double) tf[i] / ((double) tf[i] + 0.3 + 0.9 * (double) l / (avg + 1.0));
			if (at < 0 || w < lowest)
			{
				lowest = w;
				joined = l;
				at = i;
			}
		}
		len[at] = joined;
		np--;
		for (i = at + 1; i < np; i++)
		{
			tf[i] = tf[i + 1];
			len[i] = len[i + 1];
		}
	}
	buf[0] = fts_doclen_to_byte((uint32) len[0]);
	for (i = 1; i < np; i++)
	{
		buf[2 * i - 1] = (unsigned char) tf[i];
		buf[2 * i] = fts_doclen_to_byte((uint32) len[i]);
	}
	return 2 * np - 1;
}

/*
 * The number of pairs stored in a block of n postings whose columns start at
 * buf, and where they are; 0 if it has none.  This runs for every block of a
 * query's terms.  Only blocks of 128 have pairs, whose columns take
 * 1 + 16 * width bytes each.
 */
static inline int
bm25_frontier_find(const unsigned char *buf, uint64 bytelen, int n,
				   const unsigned char **pairs)
{
	uint64		used = 0;
	uint64		extra;
	int			c;

	if (n != 128)
		return 0;
	for (c = 0; c < 3; c++)
	{
		if (used >= bytelen || buf[used] > 64)
			return 0;
		used += 1 + 16 * (uint64) buf[used];
	}
	extra = bytelen - used;		/* wraps if the columns do not fit */
	if (extra < 3 || extra > BM25_FRONTIER_BYTES || extra % 2 == 0)
		return 0;
	*pairs = buf + used;
	return (int) (extra + 1) / 2;
}

#endif							/* PG_FTS_FOR_H */
