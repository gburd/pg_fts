-- lat.sql: server-side timing of each query's top-10; prints set;idx;band;ids md5;median ms (of :reps after one warm-up)
SET client_min_messages=warning; SET enable_seqscan=off; SET enable_bitmapscan=off; SET max_parallel_workers_per_gather=0;
CREATE TEMP TABLE tq(i int, band text, q text);
\copy tq from '/nvme/bench/curq.tsv'
CREATE FUNCTION pg_temp.lat(tab text, reps int) RETURNS TABLE(i int, band text, m text, med float8) LANGUAGE plpgsql AS $$
DECLARE r record; t0 timestamptz; a float8[]; fq ftsquery; s text; j int; sm text;
BEGIN
  FOR r IN SELECT * FROM tq ORDER BY tq.i LOOP
    fq := to_ftsquery('english', r.q); a := '{}';
    s := format('SELECT md5(string_agg(id::text, '','')) FROM (SELECT id FROM %I WHERE d @@@ %L::ftsquery ORDER BY d <=> %L::ftsquery LIMIT 10) x', tab, fq, fq);
    IF fq::text = '' THEN CONTINUE; END IF;
    FOR j IN 0..reps LOOP
      t0 := clock_timestamp(); EXECUTE s INTO sm;
      IF j > 0 THEN a := a || (extract(epoch FROM clock_timestamp()-t0)*1000)::float8; END IF;
    END LOOP;
    i := r.i; band := r.band; m := sm; med := (SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY x) FROM unnest(a) x); RETURN NEXT;
  END LOOP;
END $$;
SELECT :'tab', i, band, m, round(med::numeric,4) FROM pg_temp.lat(:'tab', :reps);
