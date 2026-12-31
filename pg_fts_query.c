/*-------------------------------------------------------------------------
 *
 * pg_fts_query.c
 *		Query-text parser and I/O for the ftsquery type.
 *
 * Stage-1 query grammar (recursive descent, no generator -- the grammar is
 * small and this keeps the extension self-contained):
 *
 *	  expr    := or_expr
 *	  or_expr := and_expr ( ('|' | 'OR') and_expr )*
 *	  and_expr:= proximity ( ('&' | 'AND')? proximity )* -- implicit AND
 *	  proximity := unary ( (('w/' | 'p/') distance | '<->' | '<N>') unary )*
 *	  unary   := ('!' | 'NOT' | '-') unary | primary
 *
 *	  '-' is negation only in PREFIX position; between two word characters it is part
 *	  of the word ('pkg-config'), as are '.' and '/'.  See is_term_infix_byte.
 *	  primary := '(' expr ')' | term
 *	  term    := run of token bytes, or a quoted 'literal'
 *
 * A word can stand for several stored terms, or none.  Once the query is parsed,
 * expand_words() replaces each word with what the document analyzer makes of it.
 *
 * The parser emits a postfix (RPN) item list, the same shape tsquery uses, so
 * evaluation is a simple stack machine.  Supported: AND, OR, NOT, parenthesised
 * grouping, phrase ("..."), NEAR, prefix (term*), fuzzy (term~k) and regex
 * (/re/); field scoping (field:term) and boosts remain future item kinds, which
 * the version field lets us add without breaking the on-disk format.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  pg_fts_query.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <limits.h>

#include "pg_fts.h"
#include "lib/stringinfo.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "tsearch/ts_type.h"
#include "utils/builtins.h"

/* An operand collected during the parse, before flattening to a varlena. */
typedef struct ParsedItem
{
	uint8		type;			/* FtsQueryItemType */
	uint8		op;				/* FtsQueryOp when type == FTS_QI_OPR */
	uint16		flags;			/* FTS_QF_* for VAL items */
	uint32		distance;		/* FTS_OP_PHRASE gap */
	char	   *term;			/* palloc'd term text when type == FTS_QI_VAL */
	int			termlen;
	bool		quoted;			/* written as a quoted 'literal' */
	bool		spans;			/* in a phrase or an operand of a proximity operator */
	bool		joined;			/* an operand, perhaps through ORs, of such an operator */
	bool		width;			/* a p/N counts the positions it takes */
} ParsedItem;

/* Token kinds returned by the lexer. */
typedef enum
{
	TOK_EOF,
	TOK_TERM,
	TOK_AND,
	TOK_OR,
	TOK_NOT,
	TOK_LPAREN,
	TOK_RPAREN,
	TOK_QUOTE,					/* " -- starts/ends a phrase */
	TOK_NEAR,					/* NEAR keyword (proximity) */
	TOK_PROX,					/* w/N, p/N, <-> or <N> */
	TOK_COMMA					/* , inside NEAR(...) */
} TokKind;

typedef struct Token
{
	TokKind		kind;
	char	   *term;			/* term text for TOK_TERM (see lex_text) */
	int			termlen;
	bool		prefix;			/* TOK_TERM followed by '*' */
	int			fuzzy_k;		/* TOK_TERM followed by ~k (0 = not fuzzy) */
	bool		regex;			/* TOK_TERM holds a regex (from /.../ ) */
	uint32		weightmask;		/* TOK_TERM followed by :ABCD -> label mask (0 = none) */
	uint32		distance;		/* TOK_PROX distance */
	uint8		op;				/* TOK_PROX operator */
	bool		quoted;			/* TOK_TERM was a quoted 'literal' */
} Token;

#define FTS_MAX_PROX_DISTANCE UINT32_MAX

typedef struct ParseState
{
	const char *buf;
	int			len;
	int			pos;
	Oid			cfgId;			/* text search configuration, or InvalidOid */
	ParsedItem *items;
	int			nitems;
	int			maxitems;
	bool		error;
	bool		no_literal;		/* no later ' can open a quoted term */
	bool		have_peeked;	/* is peeked valid? */
	Token		peeked;			/* one-token lookahead cache */
} ParseState;

static void parse_or(ParseState *st);
static void emit_dist(ParseState *st, uint8 type, uint8 op, char *term,
					  int termlen, uint16 flags, uint32 distance);

/* Accept a bounded decimal distance without overflowing an intermediate. */
static bool
parse_distance(const char *s, int len, uint32 *distance)
{
	uint32		n = 0;
	int			i;

	if (len == 0)
		return false;
	for (i = 0; i < len; i++)
	{
		if (s[i] < '0' || s[i] > '9' ||
			n > (FTS_MAX_PROX_DISTANCE - (s[i] - '0')) / 10)
			return false;
		n = n * 10 + (s[i] - '0');
	}
	*distance = n;
	return true;
}

/*
 * May this byte appear INSIDE a term, i.e. between two word characters?
 *
 * The set is not a guess: it is what the DOCUMENT analyzer joins, verified against
 * to_ftsdoc('simple', 'a-b c/d e.f g_h i+j'), which yields
 *   'a-b' 'a' 'b' 'c/d' 'e.f' 'g' 'h' 'i' 'j'
 * -- so '-', '/' and '.' are kept inside a token (PostgreSQL classifies them
 * asciihword / file / file) while '_' and '+' SPLIT.  The query lexer has to agree
 * with that or a token the user typed can never match the token we stored.  (A run
 * of '_' is lexed with the word all the same, see joiner_len().)  The
 * built-in analyzer does split there, so without a configuration expand_words()
 * splits the word again; lexing it whole keeps its '-' and '/' from being read as
 * operators, and its parts from being read as keywords.
 *
 * A trailing separator is deliberately not included by this rule, because it is not
 * between two word characters: `c++` and `notepad++` lex to 'c' / 'notepad', which is
 * what both PostgreSQL and our own document analyzer do.
 */
static inline bool
is_term_infix_byte(unsigned char c)
{
	return c == '-' || c == '.' || c == '/';
}

static inline bool
is_token_byte(unsigned char c)
{
	if (c >= 0x80)
		return true;
	return (c >= 'a' && c <= 'z') ||
		(c >= 'A' && c <= 'Z') ||
		(c >= '0' && c <= '9');
}

static void
emit(ParseState *st, uint8 type, uint8 op, char *term, int termlen,
	 uint16 flags)
{
	emit_dist(st, type, op, term, termlen, flags, 0);
}

static void
emit_dist(ParseState *st, uint8 type, uint8 op, char *term, int termlen,
		  uint16 flags, uint32 distance)
{
	if (st->nitems >= st->maxitems)
	{
		st->maxitems = st->maxitems ? st->maxitems * 2 : 16;
		if (st->items == NULL)
			st->items = (ParsedItem *) palloc(st->maxitems * sizeof(ParsedItem));
		else
			st->items = (ParsedItem *) repalloc(st->items,
												st->maxitems * sizeof(ParsedItem));
	}
	st->items[st->nitems].type = type;
	st->items[st->nitems].op = op;
	st->items[st->nitems].flags = flags;
	st->items[st->nitems].distance = distance;
	st->items[st->nitems].term = term;
	st->items[st->nitems].termlen = termlen;
	st->items[st->nitems].quoted = false;
	st->items[st->nitems].spans = false;
	st->items[st->nitems].joined = false;
	st->items[st->nitems].width = false;
	st->nitems++;
}

/*
 * The text of a term.  The built-in analyzer's folding is applied here.  With a
 * configuration the text is kept as written: its dictionaries do the folding, and
 * must see what they see in a document.
 */
static char *
lex_text(ParseState *st, const char *src, int len, int *outlen)
{
	if (!OidIsValid(st->cfgId))
		return fold_token(src, len, outlen);
	*outlen = len;
	return pnstrdup(src, len);
}

/*
 * Length of the '-', '.', '/' or run of '_' at p when a word character follows,
 * so that it joins the parts of a word, or 0.
 */
static int
joiner_len(ParseState *st, int p)
{
	int			end = p + 1;

	if (st->buf[p] == '_')
	{
		while (end < st->len && st->buf[end] == '_')
			end++;
	}
	else if (!is_term_infix_byte((unsigned char) st->buf[p]))
		return 0;
	return end < st->len && is_token_byte((unsigned char) st->buf[end]) ? end - p : 0;
}

/*
 * End of the word at st->pos.  The analyzer splits at '_', and expand_words() then
 * keeps the parts together, under a NOT or in a phrase.
 */
static int
word_end(ParseState *st)
{
	int			p = st->pos;

	while (p < st->len)
	{
		int			n = is_token_byte((unsigned char) st->buf[p]) ? 1 : joiner_len(st, p);

		if (n == 0)
			break;
		p += n;
	}
	return p;
}

/* Does the word go on at p, right after what looks like a weight? */
static bool
word_goes_on(ParseState *st, int p)
{
	return p < st->len &&
		(is_token_byte((unsigned char) st->buf[p]) || joiner_len(st, p) > 0 ||
		 (st->buf[p] == '@' && p + 1 < st->len &&
		  is_token_byte((unsigned char) st->buf[p + 1])));
}

/*
 * Length of the address (user@example.com or scheme://host/path) at st->pos, or 0
 * if there is none.  A text search configuration can store one as a single term,
 * so expand_words() has to see it whole.
 */
static int
address_len(ParseState *st)
{
	const char *s = st->buf;
	int			p = st->pos;
	bool		found = false;
	bool		scheme = false;

	while (p < st->len)
	{
		int			n = is_token_byte((unsigned char) s[p]) ? 1 : joiner_len(st, p);

		if (n > 0)
			p += n;
		else if (s[p] == '@' && p + 1 < st->len &&
				 is_token_byte((unsigned char) s[p + 1]))
		{
			found = true;
			p++;
		}
		else if (p + 3 < st->len && memcmp(s + p, "://", 3) == 0 &&
				 is_token_byte((unsigned char) s[p + 3]))
		{
			found = scheme = true;
			p += 3;
		}
		else
			break;
	}
	if (scheme && p < st->len && s[p] == '/' &&
		(p + 1 == st->len || s[p + 1] == ' ' || s[p + 1] == ')'))
		p++;
	return found ? p - st->pos : 0;
}

/* Suffixes are valid on both bare terms and quoted output terms. */
static void
lex_term_suffix(ParseState *st, Token *tok)
{
	while (st->pos < st->len)
	{
		char		c = st->buf[st->pos];

		if (c == '*' || c == '~')
		{
			if (tok->prefix || tok->fuzzy_k > 0)
			{
				st->error = true;
				return;
			}
			st->pos++;
			if (c == '*')
				tok->prefix = true;
			else
			{
				int			k = 0;
				bool		havedigit = false;

				while (st->pos < st->len &&
					   st->buf[st->pos] >= '0' && st->buf[st->pos] <= '9')
				{
					if (k > (INT_MAX - (st->buf[st->pos] - '0')) / 10)
					{
						st->error = true;
						return;
					}
					k = k * 10 + (st->buf[st->pos] - '0');
					havedigit = true;
					st->pos++;
				}
				tok->fuzzy_k = havedigit ? Max(k, 1) : 2;
			}
		}
		else if (c == ':')
		{
			int			p = st->pos + 1;
			uint32		mask = 0;
			bool		prefix = false;

			/* Also accept PostgreSQL's :*AB spelling. */
			if (p < st->len && st->buf[p] == '*')
			{
				prefix = true;
				p++;
			}
			while (p < st->len)
			{
				c = st->buf[p];
				if (c == 'A' || c == 'a')
					mask |= 1u << 3;
				else if (c == 'B' || c == 'b')
					mask |= 1u << 2;
				else if (c == 'C' || c == 'c')
					mask |= 1u << 1;
				else if (c == 'D' || c == 'd')
					mask |= 1u << 0;
				else
					break;
				p++;
			}
			/* `error:dead` and `status:bad-request` are two words, not a weight */
			if (word_goes_on(st, p))
			{
				mask = 0;
				p = st->pos + 2;
			}
			if (!prefix && mask == 0)
				return;
			if (tok->weightmask != 0 ||
				(prefix && (tok->prefix || tok->fuzzy_k > 0)))
			{
				st->error = true;
				return;
			}
			tok->weightmask = mask;
			tok->prefix |= prefix;
			st->pos = p;
		}
		else
			return;
	}
}

/*
 * Raw lexer.  Recognizes &, |, !, - and parentheses as punctuation; the
 * keywords AND/OR/NOT (case-insensitive) as operators; everything else is a
 * term.  A bare "and"/"or"/"not" is treated as an operator only when it stands
 * alone as a token, which is the standard, least-surprising behavior.
 *
 * Callers use next_token()/peek() rather than calling this directly, so that a
 * peeked token is lexed (and its term palloc'd) exactly once.
 */
static Token
lex_raw(ParseState *st)
{
	Token		tok = {TOK_EOF, NULL, 0, false, 0, false};
	int			start;
	int			flen;
	char	   *folded;

	CHECK_FOR_INTERRUPTS();

	/*
	 * A '-' or '/' that sits between two word characters belongs to the TERM, not to
	 * the operator/punctuation set, so hand it straight to the term scanner below.
	 *
	 * This mattered more than a mis-split: `to_ftsquery('pkg-config')` used to parse
	 * as ('pkg' & !'config'), and that NOT clause actively EXCLUDED the pkg-config
	 * documents being searched for -- `install-info` matched 1 row instead of 10.
	 * A silently different answer is a worse failure mode than a visible parse error.
	 * `foo/bar` was worse still: '/' opened a regex, so everything after it was
	 * swallowed and the query became just 'foo'.
	 *
	 * `a -b` still excludes b, and a standalone /regex/ still works: only a separator
	 * flanked by word characters is treated as literal.
	 */
	while (st->pos < st->len &&
		   !is_token_byte((unsigned char) st->buf[st->pos]))
	{
		char		c = st->buf[st->pos];

		if (is_term_infix_byte((unsigned char) c) && st->pos > 0 &&
			is_token_byte((unsigned char) st->buf[st->pos - 1]) &&
			st->pos + 1 < st->len &&
			is_token_byte((unsigned char) st->buf[st->pos + 1]))
			break;				/* intra-word separator: part of the term */

		switch (c)
		{
			case '&':
				st->pos++;
				tok.kind = TOK_AND;
				return tok;
			case '|':
				st->pos++;
				tok.kind = TOK_OR;
				return tok;
			case '!':
			case '-':
				st->pos++;
				tok.kind = TOK_NOT;
				return tok;
			case '(':
				st->pos++;
				tok.kind = TOK_LPAREN;
				return tok;
			case ')':
				st->pos++;
				tok.kind = TOK_RPAREN;
				return tok;
			case ',':
				st->pos++;
				tok.kind = TOK_COMMA;
				return tok;
			case '"':
				st->pos++;
				tok.kind = TOK_QUOTE;
				return tok;
			case '<':
				{
					int			dstart = ++st->pos;

					tok.kind = TOK_PROX;
					tok.op = FTS_OP_EXACT;
					if (st->pos + 1 < st->len && st->buf[st->pos] == '-' &&
						st->buf[st->pos + 1] == '>')
					{
						st->pos += 2;
						tok.distance = 1;
						return tok;
					}
					while (st->pos < st->len &&
						   st->buf[st->pos] >= '0' && st->buf[st->pos] <= '9')
						st->pos++;
					if (st->pos >= st->len || st->buf[st->pos] != '>' ||
						!parse_distance(st->buf + dstart, st->pos - dstart,
										&tok.distance))
						st->error = true;
					else
						st->pos++;
					return tok;
				}
			case '\'':
				{
					int			qstart = st->pos;
					char	   *literal;
					int			n = 0;
					bool		closed = false;

					/* An apostrophe inside a word remains a separator, as it
					 * was before display literals became input syntax. */
					if (st->no_literal ||
						(qstart > 0 && is_token_byte((unsigned char) st->buf[qstart - 1])))
					{
						st->pos++;
						break;
					}
					literal = (char *) palloc(st->len - st->pos);
					st->pos++;
					while (st->pos < st->len)
					{
						char		ch = st->buf[st->pos++];

						if (ch == '\'')
						{
							closed = true;
							break;
						}
						if (ch == '\\' && st->pos < st->len)
							ch = st->buf[st->pos++];
						literal[n++] = ch;
					}
					if (!closed)
					{
						/* This scan passed every later quote as an escaped one,
						 * so a scan from any of them would not close either. */
						st->no_literal = true;
						pfree(literal);
						st->pos = qstart + 1;
						break;
					}
					if (n == 0)
					{
						st->error = true;
						return tok;
					}
					tok.kind = TOK_TERM;
					tok.term = lex_text(st, literal, n, &tok.termlen);
					tok.quoted = true;
					lex_term_suffix(st, &tok);
					return tok;
				}
			case '/':
				{
					/* /regex/ : read until the closing slash (not folded) */
					int			rstart;
					int			rlen;
					char	   *rbuf;

					st->pos++;
					rstart = st->pos;
					while (st->pos < st->len && st->buf[st->pos] != '/')
						st->pos++;
					rlen = st->pos - rstart;
					if (st->pos < st->len)
						st->pos++;	/* consume closing slash */
					else
					{
						st->error = true;
						tok.kind = TOK_EOF;	/* unterminated regex */
						return tok;
					}
					rbuf = (char *) palloc(rlen);
					memcpy(rbuf, st->buf + rstart, rlen);
					tok.kind = TOK_TERM;
					tok.term = rbuf;
					tok.termlen = rlen;
					tok.regex = true;
					lex_term_suffix(st, &tok);
					return tok;
				}
			default:
				st->pos++;		/* ordinary separator */
				break;
		}
	}
	if (st->pos >= st->len)
		return tok;				/* TOK_EOF */

	/*
	 * A term: a run of token bytes, which may contain '-', '.' or '/' provided each
	 * one is flanked by token bytes (see is_term_infix_byte).  That keeps
	 * 'pkg-config', 'foo/bar' and 'python3.14' whole, while a trailing or leading
	 * separator still terminates the term.
	 */
	start = st->pos;
	if (OidIsValid(st->cfgId) && (flen = address_len(st)) > 0)
	{
		st->pos += flen;
		tok.kind = TOK_TERM;
		tok.term = lex_text(st, st->buf + start, flen, &tok.termlen);
		lex_term_suffix(st, &tok);
		return tok;
	}
	st->pos = word_end(st);
	flen = st->pos - start;

	/* fold for the keyword checks; the folded length may differ from the raw run
	 * under Unicode lowercasing, so they use flen after */
	tok.term = lex_text(st, st->buf + start, flen, &tok.termlen);
	folded = fold_token(st->buf + start, flen, &flen);
	if (flen >= 3 && (folded[0] == 'w' || folded[0] == 'p') &&
		folded[1] == '/' && folded[2] >= '0' && folded[2] <= '9')
	{
		int			k;

		for (k = 3; k < flen && folded[k] >= '0' && folded[k] <= '9'; k++)
			;
		if (k == flen)
		{
			tok.kind = TOK_PROX;
			tok.op = (folded[0] == 'w') ? FTS_OP_WITHIN : FTS_OP_PHRASE;
			tok.term = folded;
			tok.termlen = flen;
			return tok;
		}
	}
	tok.kind = TOK_TERM;
	lex_term_suffix(st, &tok);
	if (tok.prefix || tok.fuzzy_k > 0 || tok.weightmask != 0)
		return tok;

	/* keyword recognition (ASCII, case already folded).  Keyword tokens ALSO
	 * carry their folded text so a phrase/NEAR operand context can treat them as
	 * literal terms (a bare `and`/`or`/`not`/`near` inside "..." or NEAR(...) is a
	 * word, not an operator -- matching to_tsquery, which lexes them as lexemes). */
	if (flen == 3 && memcmp(folded, "and", 3) == 0)
	{
		tok.kind = TOK_AND;
		tok.term = folded;
		tok.termlen = flen;
	}
	else if (flen == 2 && memcmp(folded, "or", 2) == 0)
	{
		tok.kind = TOK_OR;
		tok.term = folded;
		tok.termlen = flen;
	}
	else if (flen == 3 && memcmp(folded, "not", 3) == 0)
	{
		tok.kind = TOK_NOT;
		tok.term = folded;
		tok.termlen = flen;
	}
	else if (flen == 4 && memcmp(folded, "near", 4) == 0)
	{
		tok.kind = TOK_NEAR;
		tok.term = folded;
		tok.termlen = flen;
	}
	return tok;
}

/*
 * next_token -- consume and return the next token, using the one-token
 * lookahead cache if a peek() filled it.
 */
static Token
next_token(ParseState *st)
{
	if (st->have_peeked)
	{
		st->have_peeked = false;
		return st->peeked;
	}
	return lex_raw(st);
}

/* peek -- return the next token without consuming it (lexed at most once) */
static Token
peek(ParseState *st)
{
	if (!st->have_peeked)
	{
		st->peeked = lex_raw(st);
		st->have_peeked = true;
	}
	return st->peeked;
}

/*
 * An edit distance takes time in the product of the two lengths and cannot be
 * cancelled.  No analyzer stores a word over MAXSTRLEN bytes, so refuse a fuzzy
 * term that is longer.
 */
static void
check_fuzzy_len(int termlen)
{
	if (termlen > MAXSTRLEN)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("fuzzy term in ftsquery is too long"),
				 errdetail("A fuzzy term can have at most %d bytes.", MAXSTRLEN)));
}

/* Keep modifiers identical for bare terms, phrase terms and NEAR terms. */
static void
emit_term(ParseState *st, const Token *tok)
{
	uint16		flags = 0;
	uint32		distance = 0;

	/* A fuzzy distance and weight mask share the same stored field. */
	if ((tok->fuzzy_k > 0 && tok->weightmask != 0) ||
		(tok->regex && (tok->prefix || tok->fuzzy_k > 0 || tok->weightmask != 0)))
	{
		st->error = true;
		return;
	}
	if (tok->fuzzy_k > 0)
		check_fuzzy_len(tok->termlen);
	if (tok->regex)
		flags = FTS_QF_REGEX;
	else if (tok->fuzzy_k > 0)
	{
		flags = FTS_QF_FUZZY;
		distance = (uint32) tok->fuzzy_k;
	}
	else if (tok->prefix)
		flags = FTS_QF_PREFIX;
	if (tok->weightmask != 0)
	{
		flags |= FTS_QF_WEIGHTED;
		distance = tok->weightmask;
	}
	emit_dist(st, FTS_QI_VAL, 0, tok->term, tok->termlen, flags, distance);
	st->items[st->nitems - 1].quoted = tok->quoted;
}

/* primary := '(' expr ')' | '"' term+ '"' | term */
static void
parse_primary(ParseState *st)
{
	Token		tok = next_token(st);

	if (tok.kind == TOK_LPAREN)
	{
		parse_or(st);
		tok = next_token(st);
		if (tok.kind != TOK_RPAREN)
			st->error = true;
	}
	else if (tok.kind == TOK_QUOTE)
	{
		/* Quoted phrases require exact adjacency, including stopword gaps. */
		int			nterms = 0;

		for (;;)
		{
			Token		p = next_token(st);

			if (p.kind == TOK_QUOTE)
			{
				/* Modifiers apply to individual terms, not to a whole phrase. */
				lex_term_suffix(st, &p);
				if (p.prefix || p.fuzzy_k > 0 || p.weightmask != 0)
					st->error = true;
				break;
			}
			/* inside "...", a bare and/or/not/near is a literal word, not an
			 * operator: accept keyword tokens (they carry their folded text). */
			if (p.kind != TOK_TERM && p.kind != TOK_AND && p.kind != TOK_OR &&
				p.kind != TOK_NOT && p.kind != TOK_NEAR && p.kind != TOK_PROX)
			{
				st->error = true;
				break;
			}
			if (p.term == NULL)	/* defensive: only real punctuation lacks text */
			{
				st->error = true;
				break;
			}
			emit_term(st, &p);
			if (st->error)
				return;
			st->items[st->nitems - 1].spans = true;
			if (nterms > 0)
				emit_dist(st, FTS_QI_OPR, FTS_OP_EXACT, NULL, 0, 0, 1);
			nterms++;
		}
		if (nterms == 0)
			st->error = true;	/* empty phrase "" */
	}
	else if (tok.kind == TOK_NEAR)
	{
		/* NEAR( term term ... , k ) : proximity within k tokens */
		int			nterms = 0;
		uint32		dist = 0;
		Token		p;

		p = next_token(st);
		if (p.kind != TOK_LPAREN)
		{
			st->error = true;
			return;
		}
		/* terms up to the comma */
		for (;;)
		{
			p = peek(st);
			if (p.kind == TOK_COMMA || p.kind == TOK_RPAREN ||
				p.kind == TOK_EOF)
				break;
			p = next_token(st);
			/* inside NEAR(...), and/or/not/near are literal words (they carry
			 * their folded text), not operators. */
			if ((p.kind != TOK_TERM && p.kind != TOK_AND && p.kind != TOK_OR &&
				 p.kind != TOK_NOT && p.kind != TOK_NEAR && p.kind != TOK_PROX) ||
				p.term == NULL)
			{
				st->error = true;
				return;
			}
			emit_term(st, &p);
			if (st->error)
				return;
			nterms++;
		}
		/* optional ", k" (k defaults to 10 like FTS5 when omitted) */
		p = next_token(st);
		if (p.kind == TOK_COMMA)
		{
			Token		kt = next_token(st);

			if (kt.kind != TOK_TERM ||
				!parse_distance(kt.term, kt.termlen, &dist))
			{
				st->error = true;
				return;
			}
			p = next_token(st);
		}
		else
			dist = 10;			/* NEAR default proximity */
		if (p.kind != TOK_RPAREN)
		{
			st->error = true;
			return;
		}
		if (nterms < 2 || dist < 1)
		{
			st->error = true;	/* NEAR needs >=2 terms and k>=1 */
			return;
		}
		/* join the nterms operands with PHRASE(dist): nterms-1 operators */
		{
			int			m;

			for (m = 1; m < nterms; m++)
				emit_dist(st, FTS_QI_OPR, FTS_OP_PHRASE, NULL, 0, 0, dist);
		}
	}
	else if (tok.kind == TOK_TERM)
		emit_term(st, &tok);
	else
	{
		st->error = true;
	}
}

/* unary := NOT unary | primary */
static void
parse_unary(ParseState *st)
{
	Token		tok = peek(st);

	check_stack_depth();
	if (tok.kind == TOK_NOT)
	{
		(void) next_token(st);
		parse_unary(st);
		emit(st, FTS_QI_OPR, FTS_OP_NOT, NULL, 0, 0);
	}
	else
		parse_primary(st);
}

/* Proximity binds tighter than AND and accepts grouped Boolean operands. */
static void
parse_proximity(ParseState *st)
{
	int			start = st->nitems;
	int			i;

	parse_unary(st);
	while (peek(st).kind == TOK_PROX)
	{
		Token		tok = next_token(st);

		if (tok.op != FTS_OP_EXACT &&
			(!parse_distance(tok.term + 2, tok.termlen - 2, &tok.distance) ||
			 tok.distance == 0))
		{
			st->error = true;
			return;
		}

		parse_unary(st);
		/* OR and proximity retain matching spans; AND/NOT do not. */
		for (i = start; i < st->nitems; i++)
		{
			if (st->items[i].type != FTS_QI_OPR)
				continue;
			if (st->items[i].op == FTS_OP_AND ||
				st->items[i].op == FTS_OP_NOT)
				st->error = true;
		}
		if (st->error)
			return;
		emit_dist(st, FTS_QI_OPR, tok.op, NULL, 0, 0, tok.distance);
		start = st->nitems;		/* earlier operands have already been checked */
	}
}

/* and_expr := proximity ( AND? proximity )* */
static void
parse_and(ParseState *st)
{
	parse_proximity(st);
	for (;;)
	{
		Token		tok = peek(st);

		if (tok.kind == TOK_AND)
		{
			(void) next_token(st);
			parse_proximity(st);
			emit(st, FTS_QI_OPR, FTS_OP_AND, NULL, 0, 0);
		}
		else if (tok.kind == TOK_TERM || tok.kind == TOK_NOT ||
				 tok.kind == TOK_LPAREN || tok.kind == TOK_QUOTE ||
				 tok.kind == TOK_NEAR)
		{
			/* implicit AND */
			parse_proximity(st);
			emit(st, FTS_QI_OPR, FTS_OP_AND, NULL, 0, 0);
		}
		else
			break;
	}
}

/* or_expr := and_expr ( OR and_expr )* */
static void
parse_or(ParseState *st)
{
	parse_and(st);
	for (;;)
	{
		Token		tok = peek(st);

		if (tok.kind == TOK_OR)
		{
			(void) next_token(st);
			parse_and(st);
			emit(st, FTS_QI_OPR, FTS_OP_OR, NULL, 0, 0);
		}
		else
			break;
	}
}

/*
 * Word expansion.
 *
 * A word of the query stands for the terms the document analyzer makes of it:
 * one, several ('pkg-config' is stored as 'pkg-config', 'pkg' and 'config'), or
 * none (a stopword).  As in plainto_tsquery(), terms at different positions are all
 * required and so are the terms of one variant of a word, while variants of the
 * same word are alternatives.  An operand of a proximity operator needs spans, so
 * there the terms become exact steps with the distances the document has.
 *
 * A word without terms can never match, so it must be ELIDED, not left as an
 * unsatisfiable term (which would silently zero an AND):
 *
 *   X & empty -> X      empty & X -> X       (AND drops the stopword side)
 *   X | empty -> X      empty | X -> X       (OR likewise; matches to_tsquery)
 *   !empty    -> empty                       (nothing to negate)
 *   X <-> empty / empty <-> X -> X           (carry the removed gap outward)
 *   empty (op) empty -> empty
 *
 * Exact phrase distances accumulate across removed stopwords, so
 * (X <-> empty) <-> Y becomes X <2> Y.  As in PostgreSQL, a retained Boolean
 * operator is a boundary for these adjustments, and so are p/N and w/N.
 *
 * A query that reduces entirely to empty yields a 0-item ftsquery, which
 * matches nothing -- consistent with to_tsquery('english','the') = '' @@ ... .
 *
 * The rewrite runs over the postfix list with a stack of operands, not over a
 * tree, because a long query is thousands of levels deep.
 */

/* What one word expands to; whole and parts differ only for an address. */
typedef struct Expansion
{
	bool		used;			/* false: the item stays a single term */
	FtsLexemes	whole;
	FtsLexemes	parts;
} Expansion;

/*
 * An operand of the rewritten query: a run of its postfix items.
 *
 * A word of several terms must reach as far as a word of one term would, so the
 * extra positions it takes are added to the distance of a p/N or w/N around it.
 * The arms of an OR can need different amounts.  Such an operand is several of
 * these, one per arm, and join_arms() writes the operator around it once for each.
 */
typedef struct Operand
{
	bool		empty;			/* elided, has no items */
	int			start;			/* first item */
	int			end;			/* one past the last */
	int			first;			/* a chain of exact steps: end of its first step;
								 * anything else: -1 */
	uint64		leftgap;		/* stopword positions removed before it */
	uint64		rightgap;		/* and after it */
	uint64		leftextra;		/* those of leftgap that are inside a word */
	uint64		rightextra;		/* and those of rightgap */
	uint64		width;			/* extra positions words take between its ends */
} Operand;

/* An operator is written once per arm only in a query of up to this many items,
 * and only while that adds no more items than this. */
#define FTS_MAX_ARM_ITEMS 1000
#define FTS_MAX_ARMS 16			/* arms one operator can leave */

static const ParsedItem or_operator = {.type = FTS_QI_OPR, .op = FTS_OP_OR};

/* Append the terms of a word, which share src's modifiers. */
static void
emit_lexemes(ParseState *out, const ParsedItem *src, const FtsLexemes *lx, Operand *o)
{
	uint8		all = src->spans ? FTS_OP_EXACT : FTS_OP_AND;
	uint32		lastpos = 0;
	int			i = 0;

	while (i < lx->n)
	{
		uint32		pos = lx->lex[i].pos;
		int			nvariants = 0;
		uint16		patterns = FTS_QF_PREFIX | FTS_QF_FUZZY;

		while (i < lx->n && lx->lex[i].pos == pos)
		{
			uint16		variant = lx->lex[i].variant;
			int			nterms = 0;

			for (; i < lx->n && lx->lex[i].pos == pos &&
				 lx->lex[i].variant == variant; i++)
			{
				/* a pattern mark applies to the end of the word */
				bool		plain = (src->flags & patterns) && i < lx->n - 1;

				emit_dist(out, FTS_QI_VAL, 0, lx->lex[i].term, lx->lex[i].len,
						  plain ? src->flags & ~patterns : src->flags,
						  plain && (src->flags & FTS_QF_FUZZY) ? 0 : src->distance);
				if (nterms++ > 0)
					emit(out, FTS_QI_OPR, all, NULL, 0, 0);	/* EXACT: same position */
			}
			if (nvariants++ > 0)
				emit(out, FTS_QI_OPR, FTS_OP_OR, NULL, 0, 0);
		}
		if (lastpos == 0)
			o->first = (src->spans && i < lx->n) ? out->nitems : -1;
		else
			emit_dist(out, FTS_QI_OPR, all, NULL, 0, 0, src->spans ? pos - lastpos : 0);
		lastpos = pos;
	}
	o->leftgap = o->leftextra = lx->lex[0].pos - 1;
	o->rightgap = o->rightextra = lx->npos - lastpos;
	o->width = src->width ? lastpos - lx->lex[0].pos : 0;
}

/*
 * Does a document that has all the terms in `parts` always have those in `whole`
 * too?  At the same positions, if that matters.
 */
static bool
lexemes_cover(const FtsLexemes *parts, const FtsLexemes *whole, bool positions)
{
	int			i,
				j;

	if (positions && parts->n != whole->n)
		return false;
	for (i = 0; i < whole->n; i++)
	{
		const FtsLexeme *w = &whole->lex[i];

		for (j = 0; j < parts->n; j++)
			if (parts->lex[j].len == w->len &&
				(!positions || parts->lex[j].pos == w->pos) &&
				memcmp(parts->lex[j].term, w->term, w->len) == 0)
				break;
		if (j == parts->n)
			return false;
	}
	return true;
}

/*
 * Join a and b, the last two runs in out, with a binary operator.  Neither is
 * empty.
 *
 * Where one distance has to serve two needs, p/N and w/N use the larger, so that no
 * match is lost: for a w/N, whose operands come in either order, and for the arms
 * of an OR that could not be kept apart.  An exact step has no larger distance to
 * use.  Next to such arms it ignores the stopwords at the ends of their words, and
 * can miss a match.
 */
static void
join_operands(ParseState *out, const ParsedItem *op, Operand *a, const Operand *b)
{
	uint64		between = a->rightextra + b->leftextra;
	uint64		distance = op->distance;

	if (op->op == FTS_OP_PHRASE)
	{
		/* p/N counts from the end of a to the end of b */
		distance += between + b->width;
		a->leftgap = a->leftextra;
		a->rightgap = a->rightextra = b->rightextra;
	}
	else if (op->op != FTS_OP_EXACT)
	{
		between = Max(between, b->rightextra + a->leftextra);
		if (op->op == FTS_OP_WITHIN)
			distance += between;
		a->leftgap = Min(a->leftextra, b->leftextra);
		a->rightgap = Min(a->rightextra, b->rightextra);
		a->leftextra = Max(a->leftextra, b->leftextra);
		a->rightextra = Max(a->rightextra, b->rightextra);
	}
	if (op->op != FTS_OP_EXACT)
	{
		emit_dist(out, FTS_QI_OPR, op->op, NULL, 0, 0,
				  (uint32) Min(distance, FTS_MAX_PROX_DISTANCE));
		a->width = op->op == FTS_OP_OR ? Max(a->width, b->width) :
			a->width + between + b->width;
		a->first = -1;
		return;
	}
	distance = op->distance + a->rightgap + b->leftgap;
	if (distance > FTS_MAX_PROX_DISTANCE)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("ftsquery phrase distance exceeds %u", FTS_MAX_PROX_DISTANCE)));
	emit_dist(out, FTS_QI_OPR, FTS_OP_EXACT, NULL, 0, 0, (uint32) distance);
	if (b->first >= 0)
	{
		/*
		 * Write a <d> (b <e> c) as (a <d> b) <e> c.  It means the same, since an
		 * exact distance runs from the end of the left match to the start of the
		 * right one, and the index's fast phrase evaluators take only
		 * left-deep chains.
		 */
		ParsedItem	last = out->items[out->nitems - 1];

		memmove(&out->items[b->first + 1], &out->items[b->first],
				(out->nitems - 1 - b->first) * sizeof(ParsedItem));
		out->items[b->first] = last;
	}
	if (a->first < 0)
		a->first = b->start;
	a->width += between + b->width;
	a->rightgap = b->rightgap;
	a->rightextra = b->rightextra;
}

/* Append what a word expands to, and return the number of arms. */
static int
emit_expansion(ParseState *out, const ParsedItem *src, const Expansion *e, Operand *o)
{
	bool		parts = e->parts.n > 0 &&
		!lexemes_cover(&e->parts, &e->whole, src->spans);

	if (parts)
		emit_lexemes(out, src, &e->parts, o);
	if (parts && e->whole.n > 0)
	{
		/* an address also matches a document that has its parts as words */
		Operand    *whole = o + 1;

		*whole = (Operand) {.start = out->nitems, .first = -1};
		o->end = out->nitems;
		emit_lexemes(out, src, &e->whole, whole);
		if (src->joined)
			return 2;
		join_operands(out, &or_operator, o, whole);
	}
	else if (e->whole.n > 0)
		emit_lexemes(out, src, &e->whole, o);
	if (out->nitems == o->start)
	{
		o->empty = true;
		o->leftgap = o->rightgap = Max(e->whole.npos, 1) - 1;
		o->leftextra = o->rightextra = o->leftgap;
	}
	return 1;
}

/* Do two arms need the same distances around them? */
static int
cmp_arms(const void *x, const void *y)
{
	const Operand *a = x;
	const Operand *b = y;

	if (a->leftextra != b->leftextra)
		return a->leftextra < b->leftextra ? -1 : 1;
	if (a->rightextra != b->rightextra)
		return a->rightextra < b->rightextra ? -1 : 1;
	return a->width < b->width ? -1 : a->width > b->width;
}

/* Order arms so that those with the same needs are neighbors; count the kinds. */
static int
sort_arms(Operand *arms, int n)
{
	int			kinds = 1;
	int			i;

	for (i = 1; i < n; i++)
		if (cmp_arms(&arms[0], &arms[i]) != 0)
			break;
	if (i == n)
		return 1;
	qsort(arms, n, sizeof(Operand), cmp_arms);
	for (i = 1; i < n; i++)
		kinds += cmp_arms(&arms[i - 1], &arms[i]) != 0;
	return kinds;
}

/*
 * Append arms[*i] and those after it that need the same (or all, if `merge`),
 * joined by OR, and move *i past them.  Their items are in `items`, which was
 * copied from out at `base`.
 */
static Operand
put_arms(ParseState *out, const ParsedItem *items, int base, const Operand *arms,
		 int n, int *i, bool merge)
{
	Operand		result;
	int			first = *i;

	do
	{
		Operand		arm = arms[*i];
		int			k;

		if (arm.first >= 0)
			arm.first += out->nitems - arm.start;
		arm.start = out->nitems;
		for (k = arms[*i].start; k < arms[*i].end; k++)
		{
			emit(out, 0, 0, NULL, 0, 0);
			out->items[out->nitems - 1] = items[k - base];
		}
		if (*i == first)
			result = arm;
		else
			join_operands(out, &or_operator, &result, &arm);
		(*i)++;
	} while (*i < n && (merge || cmp_arms(&arms[first], &arms[*i]) == 0));
	return result;
}

/*
 * Join operands of na and nb arms, the last ones in out, with a proximity
 * operator, and return the number of arms left at `a`.  The operator is written
 * once for each pair of arms that need different distances.
 */
static int
join_arms(ParseState *out, const ParsedItem *op, Operand *a, int na, int nb)
{
	int			base = a[0].start;
	int			nitems = out->nitems - base;
	int			total = na + nb;
	int			n = 0;
	int			akinds,
				bkinds;
	int			i,
				j;
	bool		merge;
	ParsedItem *items;
	Operand    *arms;

	if (total == 2)
	{
		join_operands(out, op, &a[0], &a[1]);
		return 1;
	}
	akinds = sort_arms(a, na);
	bkinds = sort_arms(a + na, nb);
	merge = akinds * (uint64) bkinds > FTS_MAX_ARMS ||
		(Max(akinds, bkinds) - 1) * (uint64) nitems > FTS_MAX_ARM_ITEMS;

	items = (ParsedItem *) palloc(nitems * sizeof(ParsedItem));
	memcpy(items, &out->items[base], nitems * sizeof(ParsedItem));
	arms = (Operand *) palloc(total * sizeof(Operand));
	memcpy(arms, a, total * sizeof(Operand));
	out->nitems = base;

	for (i = 0; i < na;)
	{
		int			next = i;

		for (j = na; j < total;)
		{
			Operand		left,
						right;

			next = i;
			left = put_arms(out, items, base, arms, na, &next, merge);
			right = put_arms(out, items, base, arms, total, &j, merge);
			join_operands(out, op, &left, &right);
			left.end = out->nitems;
			if (n > 0 && !op->joined)
				join_operands(out, &or_operator, &a[0], &left);
			else
				a[n++] = left;
		}
		i = next;
	}
	pfree(items);
	pfree(arms);
	return n;
}

/*
 * Join operands of na and nb arms, of which one or both are elided, and return
 * the number of arms left at `a`.
 */
static int
join_elided(const ParsedItem *op, Operand *a, int na, int nb)
{
	bool		exact = (op->op == FTS_OP_EXACT);
	Operand		left = a[0];
	Operand		right = a[na];
	int			i;

	if (left.empty && right.empty)
	{
		a->leftgap = exact ? left.leftgap + op->distance + right.leftgap :
			Max(left.leftgap, right.leftgap);
		a->leftextra = exact ? left.leftextra + right.leftextra :
			Max(left.leftextra, right.leftextra);
		a->rightgap = a->leftgap;
		a->rightextra = a->leftextra;
		return 1;
	}
	if (right.empty)
	{
		for (i = 0; exact && i < na; i++)
		{
			a[i].rightgap += op->distance + right.rightgap;
			a[i].rightextra += right.rightextra;
		}
		return na;
	}
	for (i = 0; i < nb; i++)
	{
		a[i] = a[na + i];
		if (exact)
		{
			a[i].leftgap += left.leftgap + op->distance;
			a[i].leftextra += left.leftextra;
		}
	}
	return nb;
}

/* Mark what the operators around each item of the parsed query need of it. */
static void
mark_operands(ParseState *st)
{
	ParsedItem *work = (ParsedItem *) palloc(sizeof(ParsedItem) * (st->nitems + 1));
	int			depth = 1;
	int			i;

	work[0] = (ParsedItem) {0};
	for (i = st->nitems; i-- > 0;)
	{
		ParsedItem *it = &st->items[i];
		ParsedItem	need = work[--depth];

		it->spans |= need.joined;
		it->joined = need.joined;
		it->width = need.width;
		if (it->type != FTS_QI_OPR)
			continue;
		if (it->op == FTS_OP_NOT || it->op == FTS_OP_AND)
			need.joined = need.width = false;
		else if (it->op != FTS_OP_OR)
			need.joined = true;
		if (it->op != FTS_OP_NOT)
			work[depth++] = need;
		need.width |= it->op == FTS_OP_PHRASE;	/* the right operand's */
		work[depth++] = need;
	}
	pfree(work);
}

/* Rewrite the parsed query with every word replaced by its terms. */
static void
rewrite_query(ParseState *st, const Expansion *exp)
{
	ParseState	out = *st;
	bool		keep_arms = st->nitems <= FTS_MAX_ARM_ITEMS;
	Operand    *arms = (Operand *)
		palloc(sizeof(Operand) * (st->nitems * (keep_arms ? FTS_MAX_ARMS : 1) + 1));
	int		   *narms = (int *) palloc(sizeof(int) * st->nitems);
	int			top = 0;		/* operands on the stack */
	int			used = 0;		/* and their arms */
	int			i;

	mark_operands(st);
	out.items = NULL;
	out.nitems = out.maxitems = 0;
	for (i = 0; i < st->nitems; i++)
	{
		ParsedItem *it = &st->items[i];
		int			na,
					nb;
		Operand    *a;

		CHECK_FOR_INTERRUPTS();
		it->joined &= keep_arms;
		if (it->type == FTS_QI_VAL)
		{
			a = &arms[used];
			*a = (Operand) {.start = out.nitems, .first = -1};
			narms[top] = 1;
			if (exp[i].used)
				narms[top] = emit_expansion(&out, it, &exp[i], a);
			else
				emit_dist(&out, it->type, 0, it->term, it->termlen, it->flags,
						  it->distance);
			used += narms[top++];
			arms[used - 1].end = out.nitems;
			continue;
		}
		if (it->op == FTS_OP_NOT)
		{
			if (!arms[used - 1].empty)
				emit(&out, FTS_QI_OPR, FTS_OP_NOT, NULL, 0, 0);
			arms[used - 1].first = -1;
			arms[used - 1].end = out.nitems;
			continue;
		}

		nb = narms[--top];
		na = narms[top - 1];
		used -= na + nb;
		a = &arms[used];
		if (a[0].empty || a[na].empty)
			na = join_elided(it, a, na, nb);
		else if (it->op == FTS_OP_OR && it->joined)
		{
			int			j;

			/* what a stopword left beside an arm does not reach past the OR */
			na += nb;
			for (j = 0; j < na; j++)
			{
				a[j].leftgap = a[j].leftextra;
				a[j].rightgap = a[j].rightextra;
			}
		}
		else
		{
			na = join_arms(&out, it, a, na, nb);
			a[na - 1].end = out.nitems;
		}
		narms[top - 1] = na;
		used += na;
	}
	pfree(arms);
	pfree(narms);
	st->items = out.items;
	st->nitems = out.nitems;
}

/* Append `more`, which follows `lx` in the text. */
static void
lexemes_append(FtsLexemes *lx, const FtsLexemes *more)
{
	int			i;

	if (more->n > 0)
	{
		Size		sz = (lx->n + more->n) * sizeof(FtsLexeme);

		lx->lex = lx->lex ? repalloc(lx->lex, sz) : palloc(sz);
	}
	for (i = 0; i < more->n; i++)
	{
		lx->lex[lx->n] = more->lex[i];
		lx->lex[lx->n++].pos += lx->npos;
	}
	lx->npos += more->npos;
}

/*
 * What the document analyzer makes of a word: the configuration's lexemes, or
 * without one the runs of token bytes.  With address set, the word is first cut
 * into the parts an address is made of.
 */
static FtsLexemes
word_lexemes(Oid cfgId, const char *s, int len, bool address)
{
	FtsLexemes	result = {NULL, 0, 0};
	int			i = 0;

	if (OidIsValid(cfgId) && !address)
		return fts_normalize_term(cfgId, s, len);
	while (i < len)
	{
		int			start = i;
		FtsLexemes	part;
		FtsLexeme	one;

		while (i < len && (is_token_byte((unsigned char) s[i]) ||
						   (address && is_term_infix_byte((unsigned char) s[i]) &&
							i > start)))
			i++;
		if (i > start)
		{
			if (address)
				part = fts_normalize_term(cfgId, s + start, i - start);
			else
			{
				one.term = pnstrdup(s + start, i - start);
				one.len = i - start;
				one.pos = 1;
				one.variant = 0;
				part.lex = &one;
				part.n = part.npos = 1;
			}
			lexemes_append(&result, &part);
		}
		else
			i++;
	}
	return result;
}

/*
 * The terms of a prefix or fuzzy word.  Its end is compared with the stored terms
 * as written, but for case.  Whatever stands before the last '_' or '@' is a word
 * of its own to the document analyzer.  A URL is stored without its scheme.
 */
static FtsLexemes
pattern_lexemes(Oid cfgId, const ParsedItem *it)
{
	FtsLexemes	result = {NULL, 0, 0};
	FtsLexeme	one = {.pos = 1};
	FtsLexemes	last = {&one, 1, 1};
	int			head = 0;
	int			tail = 0;
	int			i;

	for (i = 0; i < it->termlen && !it->quoted; i++)
	{
		if (it->term[i] == '_' || it->term[i] == '@')
		{
			head = i;
			tail = i + 1;
		}
		else if (i + 3 <= it->termlen && memcmp(it->term + i, "://", 3) == 0)
		{
			head = 0;
			tail = i + 3;
			break;
		}
	}
	if (head > 0)
		result = word_lexemes(cfgId, it->term, head, false);
	one.term = it->term + tail;
	one.len = it->termlen - tail;
	if (OidIsValid(cfgId))
		one.term = fts_dict_fold(one.term, one.len, &one.len);
	lexemes_append(&result, &last);
	return result;
}

/* Replace every word of the parsed query by its terms. */
static void
expand_words(ParseState *st)
{
	Expansion  *exp = (Expansion *) palloc0(sizeof(Expansion) * Max(st->nitems, 1));
	bool		any = false;
	int			i;

	for (i = 0; i < st->nitems; i++)
	{
		ParsedItem *it = &st->items[i];
		FtsLexemes	lx;

		CHECK_FOR_INTERRUPTS();
		if (it->type != FTS_QI_VAL || (it->flags & FTS_QF_REGEX))
			continue;
		/* without a configuration a quoted literal is one term, as ftsquery_out
		 * writes it */
		if (!OidIsValid(st->cfgId) && it->quoted)
			continue;

		if ((it->flags & FTS_QF_FUZZY) ||
			(OidIsValid(st->cfgId) && (it->flags & FTS_QF_PREFIX)))
			lx = pattern_lexemes(st->cfgId, it);
		else
			lx = word_lexemes(st->cfgId, it->term, it->termlen, false);
		if (OidIsValid(st->cfgId) && !it->quoted &&
			!(it->flags & (FTS_QF_PREFIX | FTS_QF_FUZZY)) &&
			(memchr(it->term, '@', it->termlen) || memchr(it->term, ':', it->termlen)))
			exp[i].parts = word_lexemes(st->cfgId, it->term, it->termlen, true);
		if (lx.n == 1 && lx.npos == 1 && exp[i].parts.n == 0)
		{
			it->term = lx.lex[0].term;
			it->termlen = lx.lex[0].len;
			continue;
		}
		exp[i].whole = lx;
		exp[i].used = any = true;
	}

	if (any)
		rewrite_query(st, exp);
	pfree(exp);
}

/*
 * fts_parse_query -- parse query text into an FtsQuery varlena.
 * Raises an error on malformed input.  An input with no terms yields a valid
 * empty query (matches nothing).
 *
 * If cfgId is a valid text-search config, each plain word is normalized through
 * that config (stemming, case, stopwords) so it matches the same lexemes the
 * document index stores.  Prefix (term*), fuzzy (term~k) and regex (/re/) terms
 * are left literal -- they are matched against raw stored lexemes, not stemmed.
 * With cfgId == InvalidOid words are split and folded as the built-in analyzer
 * does.
 */
FtsQuery
fts_parse_query_cfg(const char *str, int len, Oid cfgId)
{
	ParseState	st;
	FtsQuery	q;
	FtsQueryItem *items;
	char	   *textbase;
	Size		textbytes = 0;
	Size		total;
	uint32		off = 0;
	int			i;

	st.buf = str;
	st.len = len;
	st.pos = 0;
	st.cfgId = cfgId;
	st.items = NULL;
	st.nitems = 0;
	st.maxitems = 0;
	st.error = false;
	st.no_literal = false;
	st.have_peeked = false;

	/* Only parse if there is at least one token; else empty query. */
	if (peek(&st).kind != TOK_EOF)
	{
		parse_or(&st);
		if (!st.error && peek(&st).kind != TOK_EOF)
			st.error = true;	/* trailing garbage */
	}

	if (st.error)
	{
		/*
		 * Do NOT put the query text in the message: an ftsquery parse failure
		 * raises at ERROR, and with the server's default log_min_messages the
		 * message goes to the server log, so the input (a user's search words,
		 * which may be sensitive) would be written to the log and the physical
		 * backups that include it.  Report only the character position of the
		 * failure in DETAIL, which locates the problem without echoing the
		 * input.  st.pos is the parser cursor where the error was detected;
		 * clamp to a 1-based offset within the input.  (reported 2026-12-04.)
		 */
		int			errpos = st.pos;

		if (errpos < 0)
			errpos = 0;
		if (errpos > len)
			errpos = len;
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("syntax error in ftsquery"),
				 errdetail("Parse failed at character %d.", errpos + 1)));
	}

	expand_words(&st);

	for (i = 0; i < st.nitems; i++)
		if (st.items[i].type == FTS_QI_VAL)
			textbytes += st.items[i].termlen;

	total = FTS_QUERY_HDRSIZE +
		(Size) st.nitems * sizeof(FtsQueryItem) + textbytes;
	q = (FtsQuery) palloc0(total);
	SET_VARSIZE(q, total);
	q->version = FTS_QUERY_VERSION;
	q->flags = 0;
	q->nitems = st.nitems;

	items = q->items;
	textbase = FTS_QUERY_TEXTBASE(q);
	for (i = 0; i < st.nitems; i++)
	{
		items[i].type = st.items[i].type;
		items[i].op = st.items[i].op;
		items[i].flags = st.items[i].flags;
		items[i].distance = st.items[i].distance;
		if (st.items[i].type == FTS_QI_VAL)
		{
			items[i].termoff = off;
			items[i].termlen = st.items[i].termlen;
			memcpy(textbase + off, st.items[i].term, st.items[i].termlen);
			off += st.items[i].termlen;
		}
		else
		{
			items[i].termoff = 0;
			items[i].termlen = 0;
		}
	}

	return q;
}

/* raw parse (no config normalization) -- the simple analyzer / ftsquery_in path */
FtsQuery
fts_parse_query(const char *str, int len)
{
	return fts_parse_query_cfg(str, len, InvalidOid);
}

PG_FUNCTION_INFO_V1(ftsquery_in);
PG_FUNCTION_INFO_V1(ftsquery_out);
PG_FUNCTION_INFO_V1(ftsquery_recv);
PG_FUNCTION_INFO_V1(ftsquery_send);
PG_FUNCTION_INFO_V1(to_ftsquery);
PG_FUNCTION_INFO_V1(to_ftsquery_byid);

Datum
ftsquery_in(PG_FUNCTION_ARGS)
{
	char	   *in = PG_GETARG_CSTRING(0);

	PG_RETURN_FTSQUERY(fts_parse_query(in, strlen(in)));
}

Datum
to_ftsquery(PG_FUNCTION_ARGS)
{
	text	   *in = PG_GETARG_TEXT_PP(0);
	FtsQuery	q;

	q = fts_parse_query(VARDATA_ANY(in), VARSIZE_ANY_EXHDR(in));
	PG_FREE_IF_COPY(in, 0);
	PG_RETURN_FTSQUERY(q);
}

/* to_ftsquery(regconfig, text): parse and normalize terms through the config */
Datum
to_ftsquery_byid(PG_FUNCTION_ARGS)
{
	Oid			cfgId = PG_GETARG_OID(0);
	text	   *in = PG_GETARG_TEXT_PP(1);
	FtsQuery	q;

	q = fts_parse_query_cfg(VARDATA_ANY(in), VARSIZE_ANY_EXHDR(in), cfgId);
	PG_FREE_IF_COPY(in, 1);
	PG_RETURN_FTSQUERY(q);
}

/* Append one term operand as the query syntax spells it. */
static void
append_query_term(StringInfo s, FtsQuery q, FtsQueryItem *it)
{
	const char *t = FTS_QUERY_ITEMTEXT(q, it);
	uint32		j;

	if (it->flags & FTS_QF_REGEX)
	{
		appendStringInfoChar(s, '/');
		appendBinaryStringInfo(s, t, it->termlen);
		appendStringInfoChar(s, '/');
		return;
	}
	appendStringInfoChar(s, '\'');
	for (j = 0; j < it->termlen; j++)
	{
		if (t[j] == '\'' || t[j] == '\\')
			appendStringInfoChar(s, '\\');
		appendStringInfoChar(s, t[j]);
	}
	appendStringInfoChar(s, '\'');
	if (it->flags & FTS_QF_PREFIX)
		appendStringInfoChar(s, '*');
	else if (it->flags & FTS_QF_FUZZY)
		appendStringInfo(s, "~%u", it->distance);
	if (it->flags & FTS_QF_WEIGHTED)
	{
		/* render the weight mask as :A/B/C/D (high labels first) */
		appendStringInfoChar(s, ':');
		if (it->distance & (1u << 3)) appendStringInfoChar(s, 'A');
		if (it->distance & (1u << 2)) appendStringInfoChar(s, 'B');
		if (it->distance & (1u << 1)) appendStringInfoChar(s, 'C');
		if (it->distance & (1u << 0)) appendStringInfoChar(s, 'D');
	}
}

/* Append a binary operator, with spaces around it. */
static void
append_query_operator(StringInfo s, FtsQueryItem *it)
{
	if (it->op == FTS_OP_AND)
		appendStringInfoString(s, " & ");
	else if (it->op == FTS_OP_OR)
		appendStringInfoString(s, " | ");
	else if (it->op == FTS_OP_EXACT && it->distance == 1)
		appendStringInfoString(s, " <-> ");
	else if (it->op == FTS_OP_EXACT)
		appendStringInfo(s, " <%u> ", it->distance);
	else
		appendStringInfo(s, " %c/%u ", it->op == FTS_OP_WITHIN ? 'w' : 'p',
						 it->distance);
}

/*
 * Render an ftsquery as fully parenthesised infix for display/debugging.
 * Ordered and unordered proximity print with their exact distances so the
 * output can be parsed back without changing the query's meaning.
 *
 * Every piece of text is appended once, with the pending work on an explicit
 * stack: a long query is a deep left-leaning tree.
 */
Datum
ftsquery_out(PG_FUNCTION_ARGS)
{
	FtsQuery	q = PG_GETARG_FTSQUERY(0);
	enum {EXPR, OPERATOR, CLOSE};
	struct
	{
		uint32		item;
		int			what;
	}		   *work;
	uint32	   *left;			/* root of each binary operator's left operand */
	int			top = 0;
	uint32		i;
	StringInfoData s;

	initStringInfo(&s);
	if (q->nitems == 0)
		PG_RETURN_CSTRING(s.data);

	/* the operand roots, by running the RPN; the right one is always i - 1 */
	left = (uint32 *) palloc(q->nitems * sizeof(uint32));
	{
		uint32	   *roots = (uint32 *) palloc(q->nitems * sizeof(uint32));

		for (i = 0; i < q->nitems; i++)
		{
			if (q->items[i].type == FTS_QI_OPR && q->items[i].op != FTS_OP_NOT)
			{
				Assert(top >= 2);
				left[i] = roots[top - 2];
				top--;
			}
			else if (q->items[i].type == FTS_QI_VAL)
				top++;
			roots[top - 1] = i;
		}
		Assert(top == 1);
		pfree(roots);
	}

	/* an operator replaces one entry with four, and there are nitems / 2 */
	work = palloc((2 * (Size) q->nitems + 1) * sizeof(*work));
	top = 0;
	work[top].item = q->nitems - 1;
	work[top++].what = EXPR;
	while (top > 0)
	{
		FtsQueryItem *it;

		CHECK_FOR_INTERRUPTS();
		i = work[--top].item;
		it = &q->items[i];
		if (work[top].what == CLOSE)
			appendStringInfoChar(&s, ')');
		else if (work[top].what == OPERATOR)
			append_query_operator(&s, it);
		else if (it->type == FTS_QI_VAL)
			append_query_term(&s, q, it);
		else if (it->op == FTS_OP_NOT)
		{
			appendStringInfoChar(&s, '!');
			work[top].item = i - 1;
			work[top++].what = EXPR;
		}
		else
		{
			appendStringInfoChar(&s, '(');
			work[top].item = i;
			work[top++].what = CLOSE;
			work[top].item = i - 1;
			work[top++].what = EXPR;
			work[top].item = i;
			work[top++].what = OPERATOR;
			work[top].item = left[i];
			work[top++].what = EXPR;
		}
	}
	pfree(work);
	pfree(left);

	PG_FREE_IF_COPY(q, 0);
	PG_RETURN_CSTRING(s.data);
}

Datum
ftsquery_recv(PG_FUNCTION_ARGS)
{
	StringInfo	buf = (StringInfo) PG_GETARG_POINTER(0);
	uint16		version;
	uint32		nitems;
	FtsQuery	q;
	FtsQueryItem *items;
	char	   *textbase;
	uint8	   *types;
	uint8	   *ops;
	uint16	   *flags;
	uint32	   *dists;
	char	  **terms;
	int		   *lens;
	Size		textbytes = 0;
	uint32		off = 0;
	uint32		i;
	uint32		depth = 0;

	version = (uint16) pq_getmsgint(buf, 2);
	if (version != FTS_QUERY_VERSION)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
				 errmsg("unsupported ftsquery version number %u", version)));

	nitems = (uint32) pq_getmsgint(buf, 4);

	/*
	 * Guard against a hostile/corrupt binary message: each item is at least a
	 * few fixed bytes (type+op+flags+distance), so nitems cannot exceed the
	 * remaining bytes / 8.  Rejects absurd counts before palloc (overflow /
	 * OOM at a trust boundary).
	 */
	if (nitems > (uint32) (buf->len - buf->cursor) / 8)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
				 errmsg("invalid ftsquery: item count %u exceeds message size", nitems)));

	types = (uint8 *) palloc(nitems * sizeof(uint8));
	ops = (uint8 *) palloc(nitems * sizeof(uint8));
	flags = (uint16 *) palloc(nitems * sizeof(uint16));
	dists = (uint32 *) palloc(nitems * sizeof(uint32));
	terms = (char **) palloc(nitems * sizeof(char *));
	lens = (int *) palloc(nitems * sizeof(int));

	for (i = 0; i < nitems; i++)
	{
		types[i] = (uint8) pq_getmsgint(buf, 1);
		ops[i] = (uint8) pq_getmsgint(buf, 1);
		flags[i] = (uint16) pq_getmsgint(buf, 2);
		dists[i] = (uint32) pq_getmsgint(buf, 4);
		if (types[i] == FTS_QI_VAL)
		{
			const char *t;
			uint16		patterns = flags[i] &
				(FTS_QF_PREFIX | FTS_QF_FUZZY | FTS_QF_REGEX);

			/* Binary input must obey the same modifier rules as emit_term.
			 * Otherwise candidate generation and the span matcher can give
			 * different meanings to the same leaf (e.g. PREFIX | FUZZY). */
			if (ops[i] != 0 ||
				(flags[i] & ~(FTS_QF_PREFIX | FTS_QF_FUZZY |
							  FTS_QF_REGEX | FTS_QF_WEIGHTED)) != 0 ||
				(patterns & (patterns - 1)) != 0 ||
				((flags[i] & FTS_QF_WEIGHTED) &&
				 (patterns & (FTS_QF_FUZZY | FTS_QF_REGEX))))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery term modifiers")));
			if ((flags[i] & FTS_QF_WEIGHTED) ?
				(dists[i] == 0 || dists[i] > 15) :
				((flags[i] & FTS_QF_FUZZY) ?
				 (dists[i] == 0 || dists[i] > INT_MAX) : dists[i] != 0))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery term distance or weight mask")));

			lens[i] = pq_getmsgint(buf, 4);
			if (lens[i] < 0)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery term length")));
			if (flags[i] & FTS_QF_FUZZY)
				check_fuzzy_len(lens[i]);
			t = pq_getmsgbytes(buf, lens[i]);
			if (!pg_verifymbstr(t, lens[i], true))
				ereport(ERROR,
						(errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE),
						 errmsg("invalid ftsquery: term is not valid in the database encoding")));
			terms[i] = (char *) palloc(lens[i]);
			memcpy(terms[i], t, lens[i]);
			textbytes += lens[i];
			depth++;
		}
		else
		{
			if (types[i] != FTS_QI_OPR ||
				(ops[i] != FTS_OP_NOT && ops[i] != FTS_OP_AND &&
				 ops[i] != FTS_OP_OR && ops[i] != FTS_OP_PHRASE &&
				 ops[i] != FTS_OP_WITHIN && ops[i] != FTS_OP_EXACT))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery item")));
			/* Older tsquery casts wrote 1 in the unused AND/OR distance
			 * field. Accept that valid legacy representation and normalize it. */
			if ((ops[i] == FTS_OP_AND || ops[i] == FTS_OP_OR) && dists[i] == 1)
				dists[i] = 0;
			if (flags[i] != 0 ||
				((ops[i] == FTS_OP_NOT || ops[i] == FTS_OP_AND ||
				  ops[i] == FTS_OP_OR) && dists[i] != 0) ||
				(ops[i] == FTS_OP_WITHIN && dists[i] == 0))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery operator flags or distance")));
			/* Old tsquery casts of <0> emitted PHRASE(0). Preserve its
			 * historical always-false result, rather than reinterpret it as
			 * EXACT(0). The text parser still rejects p/0. */
			lens[i] = 0;
			terms[i] = NULL;
			if (depth < (ops[i] == FTS_OP_NOT ? 1u : 2u))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						 errmsg("invalid ftsquery operator operands")));
			if (ops[i] != FTS_OP_NOT)
				depth--;
		}
	}
	if (depth != (nitems == 0 ? 0u : 1u))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
				 errmsg("invalid ftsquery expression")));

	{
		Size		total = FTS_QUERY_HDRSIZE +
			(Size) nitems * sizeof(FtsQueryItem) + textbytes;

		q = (FtsQuery) palloc0(total);
		SET_VARSIZE(q, total);
		q->version = FTS_QUERY_VERSION;
		q->flags = 0;
		q->nitems = nitems;

		items = q->items;
		textbase = FTS_QUERY_TEXTBASE(q);
		for (i = 0; i < nitems; i++)
		{
			items[i].type = types[i];
			items[i].op = ops[i];
			items[i].flags = flags[i];
			items[i].distance = dists[i];
			if (types[i] == FTS_QI_VAL)
			{
				items[i].termoff = off;
				items[i].termlen = lens[i];
				memcpy(textbase + off, terms[i], lens[i]);
				off += lens[i];
			}
		}
	}

	PG_RETURN_FTSQUERY(q);
}

Datum
ftsquery_send(PG_FUNCTION_ARGS)
{
	FtsQuery	q = PG_GETARG_FTSQUERY(0);
	FtsQueryItem *items = q->items;
	StringInfoData buf;
	uint32		i;

	pq_begintypsend(&buf);
	pq_sendint16(&buf, q->version);
	pq_sendint32(&buf, q->nitems);
	for (i = 0; i < q->nitems; i++)
	{
		pq_sendint8(&buf, items[i].type);
		pq_sendint8(&buf, items[i].op);
		pq_sendint16(&buf, items[i].flags);
		pq_sendint32(&buf, items[i].distance);
		if (items[i].type == FTS_QI_VAL)
		{
			pq_sendint32(&buf, items[i].termlen);
			pq_sendbytes(&buf, FTS_QUERY_ITEMTEXT(q, &items[i]),
						 items[i].termlen);
		}
	}

	PG_FREE_IF_COPY(q, 0);
	PG_RETURN_BYTEA_P(pq_endtypsend(&buf));
}
