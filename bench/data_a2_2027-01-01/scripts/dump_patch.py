# adds fts_dump_postings(regclass, ftsquery, text) to a scratch copy of the tree: every posting of every query term, for the offline simulator
import sys
p=sys.argv[1]+'/pg_fts_am_scan.c'; s=open(p).read()
s+='''
PG_FUNCTION_INFO_V1(fts_dump_postings);
Datum
fts_dump_postings(PG_FUNCTION_ARGS)
{
	Relation	index = index_open(PG_GETARG_OID(0), AccessShareLock);
	FtsQuery	q = PG_GETARG_FTSQUERY(1);
	FILE	   *f = fopen(text_to_cstring(PG_GETARG_TEXT_PP(2)), "ab");
	BM25MetaPageData meta;
	FtsRankStats rs;
	BM25DoclenDirCache *dd;
	BM25DoclenResident *res;
	uint32		hdr[2];
	int			t;

	bm25_read_meta(index, &meta);
	bm25_rank_stats(index, q, &rs);
	dd = bm25_doclendir_cache(index, &meta);
	res = palloc0(sizeof(BM25DoclenResident) * meta.nsegments);
	hdr[0] = rs.nterms; hdr[1] = 0;
	fwrite(hdr, 8, 1, f);
	fwrite(&rs.avgdl, 8, 1, f);
	for (t = 0; t < rs.nterms; t++)
	{
		uint32		df, mtf, off;
		BlockNumber blk;
		BM25Posting *post = NULL;
		BM25DoclenCursor dc;
		int			n = 0, i;
		uint64		tot;

		if (bm25_lookup_dict(index, &meta.segs[0], rs.terms[t], rs.lens[t], &df, &mtf, &blk, &off, dd))
			n = bm25_decode_term(index, blk, off, df, &post, NULL, false, NULL, false, false);
		bm25_doclen_cursor_init(&dc, index, &meta.segs[0], dd, &res[0]);
		tot = n;
		fwrite(&rs.idf[t], 8, 1, f); fwrite(&tot, 8, 1, f);
		for (i = 0; i < n; i++)
		{
			uint64		d = bm25_tid_to_docid(&post[i].tid);
			uint32		v[2];

			v[0] = post[i].tf; v[1] = bm25_doclen_cursor_lookup(&dc, d);
			fwrite(&d, 8, 1, f); fwrite(v, 8, 1, f);
		}
		bm25_doclen_cursor_free(&dc);
	}
	fclose(f);
	index_close(index, AccessShareLock);
	PG_RETURN_VOID();
}
'''
open(p,'w').write(s)
