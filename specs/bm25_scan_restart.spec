# A ranked scan that a merge overtakes returns the rows of its snapshot, and does
# not start again: the merged segments' pages stay as they are for as long as its
# snapshot lives.
#
# Without stored positions a phrase is checked against the heap inside the scan,
# which evaluates the index expression.  sr_doc says so, and waits there for the
# merging session, so a scan that started again would say so twice.

setup
{
	CREATE EXTENSION IF NOT EXISTS pg_fts;
	CREATE TABLE sr (id int, body text);
	CREATE FUNCTION sr_doc(t text) RETURNS ftsdoc LANGUAGE plpgsql IMMUTABLE AS $$
	BEGIN
		IF current_setting('sr.wait', true) = 'on' THEN
			RAISE NOTICE 'reading "%"', t;
			PERFORM pg_advisory_lock_shared(120), pg_advisory_unlock_shared(120);
		END IF;
		RETURN public.to_ftsdoc('simple', t);
	END $$;
	INSERT INTO sr SELECT g, 'filler w' || g FROM generate_series(1, 300) g;
	INSERT INTO sr VALUES (1000, 'red green blue'), (1001, 'green then red');
	CREATE INDEX sr_ix ON sr USING fts (sr_doc(body));
}

teardown
{
	DROP TABLE sr;
	DROP FUNCTION sr_doc(text);
}

session r
setup			{ SET enable_seqscan = off; SET enable_bitmapscan = off; SET client_min_messages = notice; }
step r_wait		{ SET sr.wait = on; }
step r_ranked	{ SELECT id FROM sr WHERE sr_doc(body) @@@ '"red green"'::ftsquery ORDER BY sr_doc(body) <=> '"red green"'::ftsquery LIMIT 5; }

session w
step w_lock		{ SELECT pg_advisory_lock(120); }
# two directory changes: the flush of the new row, and the merge of both segments
step w_change	{ INSERT INTO sr VALUES (2000, 'red green later'); SELECT fts_merge('sr_ix'); }
step w_unlock	{ SELECT pg_advisory_unlock(120); }
step w_segments	{ SELECT ndocs FROM fts_index_segments('sr_ix'); }

permutation w_lock r_wait r_ranked w_change w_unlock w_segments
