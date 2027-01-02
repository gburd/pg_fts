# pg_fts -- standalone PGXS build
#
# Build against an installed PostgreSQL (>= 17):
#     make PG_CONFIG=/path/to/pg_config
#     make install PG_CONFIG=/path/to/pg_config
#     make installcheck PG_CONFIG=/path/to/pg_config   # regression + isolation
#
# PG_CONFIG defaults to whatever `pg_config` is on PATH.

MODULE_big = pg_fts
OBJS = \
	$(WIN32RES) \
	pg_fts_analyze.o \
	pg_fts_tsanalyze.o \
	pg_fts_doc.o \
	pg_fts_query.o \
	pg_fts_rank.o \
	pg_fts_am.o \
	pg_fts_customscan.o \
	pg_fts_aux.o \
	pg_fts_migrate.o \
	pg_fts_trgm.o \
	vendor/sm.o \
	pg_fts_match.o

EXTENSION = pg_fts
DATA = pg_fts--1.20.0.sql pg_fts--0.2.0--0.2.1.sql pg_fts--0.2.1--0.2.2.sql pg_fts--0.2.2--0.2.3.sql pg_fts--0.2.3--0.2.4.sql pg_fts--0.2.4--0.3.0.sql pg_fts--0.3.0--0.3.1.sql pg_fts--0.3.1--0.3.2.sql pg_fts--0.3.2--0.3.3.sql pg_fts--0.3.3--0.3.4.sql pg_fts--0.3.4--0.3.5.sql pg_fts--0.3.5--0.3.6.sql pg_fts--0.3.6--1.0.0.sql pg_fts--1.0.0--1.0.1.sql pg_fts--1.0.1--1.0.2.sql pg_fts--1.0.2--1.0.3.sql pg_fts--1.0.3--1.0.4.sql pg_fts--1.0.4--1.0.5.sql pg_fts--1.0.5--1.0.6.sql pg_fts--1.0.6--1.0.7.sql pg_fts--1.0.7--1.0.8.sql pg_fts--1.0.8--1.1.0.sql pg_fts--1.1.0--1.1.1.sql pg_fts--1.1.1--1.1.2.sql pg_fts--1.1.2--1.1.3.sql pg_fts--1.1.3--1.1.4.sql pg_fts--1.1.4--1.1.5.sql pg_fts--1.1.5--1.1.6.sql pg_fts--1.1.6--1.1.7.sql pg_fts--1.1.7--1.2.0.sql pg_fts--1.2.0--1.2.1.sql pg_fts--1.2.1--1.2.2.sql pg_fts--1.2.2--1.3.0.sql pg_fts--1.3.0--1.3.1.sql pg_fts--1.3.1--1.3.2.sql pg_fts--1.3.2--1.4.0.sql pg_fts--1.4.0--1.4.1.sql pg_fts--1.4.1--1.5.0.sql pg_fts--1.5.0--1.5.1.sql pg_fts--1.5.1--1.5.2.sql pg_fts--1.5.2--1.5.3.sql pg_fts--1.5.3--1.5.4.sql pg_fts--1.5.4--1.5.5.sql pg_fts--1.5.5--1.5.6.sql pg_fts--1.5.6--1.5.7.sql pg_fts--1.5.7--1.5.8.sql pg_fts--1.5.8--1.5.9.sql pg_fts--1.5.9--1.5.10.sql pg_fts--1.5.10--1.6.0.sql pg_fts--1.6.0--1.6.1.sql pg_fts--1.6.1--1.7.0.sql pg_fts--1.7.0--1.7.1.sql pg_fts--1.7.1--1.7.2.sql pg_fts--1.7.2--1.8.0.sql pg_fts--1.8.0--1.8.1.sql pg_fts--1.8.1--1.8.2.sql pg_fts--1.8.2--1.8.3.sql pg_fts--1.8.3--1.8.4.sql pg_fts--1.8.4--1.8.5.sql pg_fts--1.8.5--1.8.6.sql pg_fts--1.8.6--1.9.0.sql pg_fts--1.9.0--1.9.1.sql pg_fts--1.9.1--1.10.0.sql pg_fts--1.10.0--1.11.0.sql pg_fts--1.11.0--1.12.0.sql pg_fts--1.12.0--1.12.1.sql pg_fts--1.12.1--1.13.0.sql pg_fts--1.13.0--1.14.0.sql pg_fts--1.14.0--1.14.1.sql pg_fts--1.14.1--1.14.2.sql pg_fts--1.14.2--1.14.3.sql pg_fts--1.14.3--1.15.0.sql pg_fts--1.15.0--1.15.1.sql pg_fts--1.15.1--1.15.2.sql pg_fts--1.15.2--1.16.0.sql pg_fts--1.16.0--1.17.0.sql pg_fts--1.17.0--1.18.0.sql pg_fts--1.18.0--1.18.1.sql pg_fts--1.18.1--1.18.2.sql pg_fts--1.18.2--1.18.3.sql pg_fts--1.18.3--1.18.4.sql pg_fts--1.18.4--1.18.5.sql pg_fts--1.18.5--1.18.6.sql pg_fts--1.18.6--1.18.7.sql pg_fts--1.18.7--1.18.8.sql pg_fts--1.18.8--1.19.0.sql pg_fts--1.19.0--1.20.0.sql
PGFILEDESC = "pg_fts - full-text search with BM25 ranking"

REGRESS = pg_fts unicode_fold idx_scan_stats limit_hint doclen_slots score_reuse wand_last_block dense_score phrase_gate shared_doclen ranked_exact pending_delete pending_reuse dict_dir first_statement scan_keys legal_proximity pending_rank pending_flush planner_cost vacuum_parallel vacuum_mem planner_pending planner_indexes bm25_dfs index_df_pending planner_partial ranked_empty_and ranked_driven_and count_partial long_positions bmw_block_end ranked_tombstones corpus_stats wide_filter_mem ranked_plan_order ranked_any_plan ranked_sources ranked_visibility ranked_negation index_privileges pattern_scan rescan_mem heap_last_offset term_too_long maintenance_edges empty_docs parallel_build_merge doc_io query_words trgm_regex cancel_calls ranked_phrase_mem phrase_pos_budget ranked_segments insert_merges ranked_windows
ISOLATION = bm25_concurrency bm25_cic bm25_vacuum_growth bm25_cic_planner bm25_recently_dead bm25_stats_ddl bm25_scan_restart
TAP_TESTS = 1

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)

# pg_fts_am.c #includes these .c files; without this a change to one of them
# leaves a stale pg_fts_am.o and an incremental build silently runs old code.
pg_fts_am.o: pg_fts_am_scan.c pg_fts_lev.c pg_fts_trgm_index.c pg_fts_shdoclen.c pg_fts_am.h pg_fts.h pg_fts_for.h pg_fts_sm.h

# Vendored sparsemap uses C99 mixed declarations and its own /* FALLTHROUGH */
# comment convention (not recognized by -Wimplicit-fallthrough=5); suppress those
# warnings for it only (public symbols are namespaced to __pg_bm25_* via
# pg_fts_sm.h).
vendor/sm.o: CFLAGS += -Wno-declaration-after-statement -Wno-implicit-fallthrough

# --- Source distribution (PGXN release artifact) ---------------------------
# `make dist` produces pg_fts-$(DISTVERSION).zip in PGXN layout (all files under
# a pg_fts-$(DISTVERSION)/ prefix) straight from the committed tree via
# git archive, so it always matches the tag and never includes build artifacts.
# DISTVERSION is read from META.json (single source of truth).
DISTVERSION = $(shell grep -m1 '"version"' META.json | sed -E 's/.*"version": *"([^"]+)".*/\1/')
DISTNAME = pg_fts-$(DISTVERSION)

.PHONY: dist
dist:
	@test -n "$(DISTVERSION)" || { echo "could not read version from META.json" >&2; exit 1; }
	git archive --format=zip --prefix=$(DISTNAME)/ -o $(DISTNAME).zip HEAD
	@echo "created $(DISTNAME).zip"

# --- Pure-ASCII install SQL guard -------------------------------------------
# A non-ASCII byte anywhere in an install/upgrade .sql (e.g. a UTF-8 default
# like ellipsis '\u2026') makes CREATE EXTENSION FAIL on a non-UTF-8 server
# database (LATIN1, EUC_JP, ...) with "invalid byte sequence for encoding".
# This guard keeps the shipped SQL installable on every server encoding.  It
# also covers the C sources and isolation specs (AGENTS.md rule 22); the
# regression SQL under sql/ is exempt because it tests Unicode input.
# Run standalone (`make check-ascii`); also runnable in CI.
.PHONY: check-ascii
check-ascii:
	@bad=$$(grep -lP '[^\x00-\x7F]' pg_fts--*.sql pg_fts.control 2>/dev/null); \
	if [ -n "$$bad" ]; then \
		echo "ERROR: non-ASCII bytes in install SQL (breaks CREATE EXTENSION on non-UTF-8 servers):" >&2; \
		for f in $$bad; do echo "  $$f:"; grep -nP '[^\x00-\x7F]' "$$f" | head; done >&2; \
		exit 1; \
	fi; \
	bad=$$(grep -lP '[^\x00-\x7F]' *.c *.h vendor/*.c vendor/*.h test/fuzz/*.c test/hegel/*.c specs/*.spec 2>/dev/null); \
	if [ -n "$$bad" ]; then \
		echo "ERROR: non-ASCII bytes in C source or isolation specs (AGENTS.md rule 22):" >&2; \
		for f in $$bad; do echo "  $$f:"; grep -nP '[^\x00-\x7F]' "$$f" | head; done >&2; \
		exit 1; \
	fi; \
	echo "install SQL, C sources and specs are pure ASCII"

# Allocation-safety lint: flag any palloc/repalloc sized from a corpus/
# vocabulary-scale quantity that is not huge-safe (the class behind the
# 0.3.4/1.0.1/1.0.2/1.0.3 crashes).  Run standalone (`make check-alloc`); in CI.
.PHONY: check-alloc
check-alloc:
	@bash ci/check-alloc.sh

# --- Rendered HTML docs -----------------------------------------------------
# Render the DocBook fragment doc/pg_fts.sgml to standalone HTML in doc/html/.
# Needs xsltproc + a docbook-xsl-ns stylesheet (auto-detected; override with
# DOCBOOK_XSL=/path/to/html/docbook.xsl). Under Nix use `nix run .#docs-html`.
.PHONY: html
html:
	doc/build-html.sh
