#!/bin/bash
# teeth2.sh: ranked_windows against planted bugs and older code; each must fail.  Uses the 18 (-O2) server and expected/ from the synced tree
S=/nvme/a/src/pg_fts; B=/nvme/a/build18; P=/nvme/a/pg18/bin
run(){ rsync -a --delete $S/ /nvme/bench/src_teeth/; cd /nvme/bench/src_teeth; python3 - "$2" "$3" "$4" <<'PY' || { echo "TEETH $1: edit failed"; return; }
import sys
f,a,b=sys.argv[1:4]
if a:
    s=open(f).read(); assert s.count(a)==1,(s.count(a),a); open(f,'w').write(s.replace(a,b))
PY
 make -s -j16 with_llvm=no PG_CONFIG=$P/pg_config >/tmp/teeth.log 2>&1 || { echo "TEETH $1: build failed"; return; }
 L=$($P/pg_config --pkglibdir)/pg_fts.so; ~/dev.sh a 18 stop >/dev/null 2>&1; cp pg_fts.so $L; cmp -s pg_fts.so $L || { echo "not installed"; return; }
 echo "== $1: $(DIFFN=400 ~/dev.sh a 18 check pg_fts ranked_windows | grep -E "^not ok|^pg18|^\+ +[0-9a-z]|^ERROR" | tr '\n' ';' | cut -c1-260)"; }
run none pg_fts_for.h "" ""
run no_frontier_write pg_fts_am.c "		if (bcount == BM25_BLOCK_SIZE)
		{
			unsigned char pairs" "		if (false)
		{
			unsigned char pairs"
run no_frontier_read pg_fts_am_scan.c "	return Min(most, bound);" "	return bound;"
run ordered pg_fts_am_scan.c "	ws.top.unordered = true;" "	ws.top.unordered = false;"
run no_tomb pg_fts_am_scan.c "		window_tombstoned(c, d))
		return;" "		false)
		return;"
run excluded_wrong pg_fts_am_scan.c "q->items[m].op != FTS_OP_OR)" "false)"
run low_bound pg_fts_am_scan.c "	return Min(most, bound);" "	return Min(most, bound) * 0.9;"
