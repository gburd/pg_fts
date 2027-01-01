/*-------------------------------------------------------------------------
 *
 * bound_exhaustive.c
 *		Exhaustive native companion to bound_harness.c: B1/B2 over EVERY
 *		posting and block shape within the bound, at many corpus shapes, in
 *		the machine's IEEE doubles.  CBMC proves the same properties with
 *		tf, |D| and the block symbolic but avgdl and idf fixed (a symbolic
 *		corpus did not finish in 90 minutes); this enumerates the integers
 *		instead and sweeps (avgdl, idf), so the two cover each other.
 *
 *	For each (avgdl, idf), every block max tf mtf <= TF_MAX, every scored
 *	posting (tf <= mtf, tf <= dl <= DL_MAX) and every effective minimum length
 *	the writer can store for a block containing it (floor(mtf * r) for the
 *	posting's own ratio r = dl/tf, the largest, so the tightest bound), on v3
 *	(exact lengths) and v4 (quantised) segments: score <= BMW bound and
 *	score <= best-first bound.  Compiled with -DTEETH_BMW_ORDER it uses the
 *	1.15.2 BMW expression and must report violations.
 *
 *	Then random blocks go through bm25_frontier_pack and bm25_frontier_find, and
 *	every posting's score is compared with the largest score of the pairs, as
 *	wand_frontier_bound computes it.  -DTEETH_FRONTIER_JOIN plants a joined pair
 *	that keeps the first length and must report violations.
 *
 *	cc -O2 bound_exhaustive.c -lm && ./a.out     (exit 0 = no violation)
 *
 * IDENTIFICATION
 *	  test/cbmc/bound_exhaustive.c
 *
 *-------------------------------------------------------------------------
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef TEETH_FRONTIER_JOIN
#define bm25_frontier_pack real_frontier_pack
#endif
#include "../../pg_fts_for.h"
#ifdef TEETH_FRONTIER_JOIN
#undef bm25_frontier_pack
/* mutant: one length too long for a posting of a lower frequency */
static int
bm25_frontier_pack(const uint64 *tfs, const uint64 *dls, int n, uint32 max_tf, unsigned char *buf)
{
	int			used = real_frontier_pack(tfs, dls, n, max_tf, buf);

	if (used == 5)
		buf[2] = (unsigned char) (buf[2] + 1);
	return used;
}
#endif

#ifndef TF_MAX
#define TF_MAX 16
#endif
#ifndef DL_MAX
#define DL_MAX 4096
#endif

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static double
urand(double lo, double hi)
{
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return lo + (hi - lo) * ((double) (rs >> 11) / 9007199254740992.0);
}

/* Random blocks: pairs stored and found again bound every posting. */
static long
check_frontier(long nblocks, long *checked)
{
	long		bad = 0,
				b;

	for (b = 0; b < nblocks; b++)
	{
		uint64		gaps[128] = {0},
					tfs[128],
					dls[128];
		unsigned char buf[3 * (1 + 128 * 8) + BM25_FRONTIER_BYTES];
		const unsigned char *pairs = NULL;
		double		avgdl = exp(urand(0.0, 14.0)),
					idf = urand(1e-6, 40.0);
		double		k1b_inv_avgdl = 1.2 * 0.75 / avgdl,
					k1_1mb = 1.2 * (1.0 - 0.75),
					idf_k1p1 = idf * (1.2 + 1.0);
		double		tfpow = urand(1.0, 8.0),
					dlmax = exp(urand(1.0, 21.0));
		int			tfmax = 1 + (int) urand(0.0, b % 3 ? 12.0 : 255.0);
		int			sidecar = b % 2,
					len,
					n,
					np,
					i,
					j;
		uint32		max_tf = 0;

		for (i = 0; i < 128; i++)
		{
			tfs[i] = 1 + (uint64) (pow(urand(0.0, 1.0), tfpow) * (tfmax - 1) + 0.5);
			dls[i] = tfs[i] + (uint64) (pow(urand(0.0, 1.0), 3.0) * dlmax);
			if (tfs[i] > max_tf)
				max_tf = (uint32) tfs[i];
		}
		len = bm25_for_pack(gaps, 128, buf);
		len += bm25_for_pack(tfs, 128, buf + len);
		if (!sidecar)
			len += bm25_for_pack(dls, 128, buf + len);
		n = bm25_frontier_pack(tfs, dls, 128, max_tf, buf + len + sidecar);
		if (n == 0)
			continue;			/* the header's pair is used: checked above */
		if (sidecar)
			buf[len++] = 0;
		np = bm25_frontier_find(buf, (uint64) (len + n), 128, &pairs);
		if (2 * np - 1 != n || pairs != buf + len)
		{
			printf("frontier not found again: %d bytes, %d pairs\n", n, np);
			return bad + 1;
		}
		for (i = 0; i < 128; i++)
		{
			int			exact;

			for (exact = 0; exact <= !sidecar; exact++)
			{
				uint32		dl = exact ? (uint32) dls[i] : fts_byte_to_doclen(fts_doclen_to_byte((uint32) dls[i]));
				double		t = (double) tfs[i],
							score = idf_k1p1 * t / (t + k1_1mb + k1b_inv_avgdl * (double) dl),
							most = 0.0;

				for (j = 0; j < np; j++)
				{
					double		tf = (double) (j == 0 ? max_tf : pairs[2 * j - 1]),
								l = (double) fts_byte_to_doclen(pairs[2 * j]),
								w = idf_k1p1 * tf / (tf + k1_1mb + k1b_inv_avgdl * l);

					if (w > most)
						most = w;
				}
				(*checked)++;
				if (score > most && bad++ < 3)
					printf("violation: avgdl=%.17g idf=%.17g sidecar=%d tf=%g dl=%u score=%.17g pairs=%.17g\n",
						   avgdl, idf, sidecar, t, dl, score, most);
			}
		}
	}
	return bad;
}

int
main(int argc, char **argv)
{
	int			ncorpus = argc > 1 ? atoi(argv[1]) : 400;
	const double k1 = 1.2,
				b = 0.75;
	long		checked = 0,
				bad = 0;
	int			ci;

	for (ci = 0; ci < ncorpus; ci++)
	{
		/* fixed extremes first, then random shapes */
		static const double fixed[][2] = {{2950.0268341933147, 3.106732490313113},
		{1.0, 1e-6}, {1.0, 40.0}, {1e6, 1e-6}, {1e6, 40.0}, {4.0, 18.0}};
		double		avgdl = ci < 6 ? fixed[ci][0] : urand(1.0, ci % 2 ? 5000.0 : 1e6);
		double		idf = ci < 6 ? fixed[ci][1] : urand(1e-6, 40.0);
		double		k1b_inv_avgdl = k1 * b / avgdl,
					k1_1mb = k1 * (1.0 - b),
					idf_k1p1 = idf * (k1 + 1.0);
		int			v4;

		/* 0: exact lengths, 1: rounded (sidecar), 2: stored exact, scored rounded */
		for (v4 = 0; v4 <= 2; v4++)
		{
			uint32		mtf,
						tf,
						dl;

			for (mtf = 1; mtf <= TF_MAX; mtf++)
				for (tf = 1; tf <= mtf; tf++)
					for (dl = tf; dl <= DL_MAX; dl++)
					{
						uint32		rounded = fts_byte_to_doclen(fts_doclen_to_byte(dl));
						uint32		wdl = v4 == 1 ? rounded : dl;	/* the writer's */
						uint32		sdl = v4 ? rounded : dl;	/* the scorer's */
						double		x = floor((double) mtf * ((double) wdl / (double) tf));
						uint32		stored = (uint32) x;
						/* wand_bound_doclen */
#ifdef TEETH_INLINE_ROUNDED
						double		mindl = (double) (v4 ? fts_byte_to_doclen(fts_doclen_to_byte(stored)) : stored);
#else
						double		mindl = v4 == 0 ? (double) stored :
							v4 == 2 ? (double) ((uint64) stored * 8 / 9) :
							(double) fts_byte_to_doclen(fts_doclen_to_byte(stored));
#endif
						double		m = (double) mtf;
						double		score = idf_k1p1 * tf / (tf + k1_1mb + k1b_inv_avgdl * sdl);
#ifdef TEETH_BMW_ORDER
						double		bmw = idf * m * (k1 + 1.0) / (m + k1_1mb + k1b_inv_avgdl * mindl);
#else
						double		bmw = idf_k1p1 * m / (m + k1_1mb + k1b_inv_avgdl * mindl);
#endif
						double		bf = idf_k1p1 * m / (m + k1_1mb + k1b_inv_avgdl * mindl);

						checked++;
						if (score > bmw || score > bf)
						{
							if (bad++ < 3)
								printf("violation: avgdl=%.17g idf=%.17g v4=%d mtf=%u tf=%u dl=%u score=%.17g bmw=%.17g bf=%.17g\n",
									   avgdl, idf, v4, mtf, tf, dl, score, bmw, bf);
						}
					}
		}
	}
	bad += check_frontier(1000L * ncorpus, &checked);
	printf("%ld (corpus, segment, block, posting) cases, %ld violations\n", checked, bad);
	return bad != 0;
}
