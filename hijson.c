/*
 * hijson - a small, clean JSON library for C.
 * See hijson.h for the API.
 */

#include "hijson.h"

#include <errno.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef JSON_MALLOC
#define JSON_MALLOC  malloc
#define JSON_REALLOC realloc
#define JSON_FREE    free
#endif

/*
 * What is not in C99, in one place. Each of these has a form in plain C
 * that does the same, used where the other is not to be had, and
 * everywhere when JSON_PLAIN_C is defined: the code is then the same, only
 * slower.
 *
 * JSON_NOINLINE keeps a rarely used path out of the function that calls it,
 * so that the common path stays short; JSON_INLINE puts a few short
 * functions into it for certain, which a compiler does not always do by
 * itself; LIKELY and UNLIKELY say which way a test mostly goes, so that the
 * common way is laid out straight.
 *
 * COUNT_ZEROS says that the compiler can count the zero bits at either end
 * of a number. SSE2, which every x86-64 has, looks at sixteen bytes at
 * once. LOW_BYTE_FIRST says that the bytes of a number are in memory lowest
 * first: several bytes of text loaded as one number can then be taken apart
 * with arithmetic, which is done for digits and for UTF-8.
 */
#if defined(__GNUC__) && !defined(JSON_PLAIN_C)
#define JSON_NOINLINE __attribute__((noinline))
#define JSON_INLINE   static inline __attribute__((always_inline))
#define LIKELY(x)     __builtin_expect(!!(x), 1)
#define UNLIKELY(x)   __builtin_expect(!!(x), 0)
#define COUNT_ZEROS   1
#if defined(__SSE2__)
#include <emmintrin.h>
#define SSE2          1
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define LOW_BYTE_FIRST 1
#endif
#else
#define JSON_NOINLINE
#define JSON_INLINE   static inline
#define LIKELY(x)     (x)
#define UNLIKELY(x)   (x)
#endif

/* ------------------------------------------------------------------------
 * Values
 *
 * struct json_val and its tag are described in hijson.h.
 * --------------------------------------------------------------------- */

/* The children of all containers live in a list of blocks. A block never
 * moves, so a container can point at its children as soon as it is closed. */
typedef struct json_block {
    struct json_block *next;
    size_t             cap;
    json_val           vals[];
} json_block;

/*
 * What json_parse() returns is the `root` member of one of these. The same
 * allocation holds, after the structure, the text when it belongs to the
 * library, and after the text the first block of values: a small text is
 * parsed with one call to malloc().
 */
typedef struct json_doc {
    json_val    root;       /* must stay first, json_free() casts it back */
    json_block *blocks;     /* the newest first; the last is the one that came with the document */
} json_doc;

/* The bytes that `n` bytes take when what follows them is aligned. */
#define ALIGNED(n) (((n) + 7) & ~(size_t)7)

/*
 * The size of the first block for a text of `len` bytes, of which `text`
 * bytes are in the allocation of the document. A text has about one value
 * for each eight bytes. The block gets no more than a small text needs, and
 * is cut where that keeps the whole allocation within 1032 bytes, which is
 * what the per-thread cache of glibc's malloc() serves.
 */
static size_t first_cap(size_t len, size_t text)
{
    const size_t cached = 1032 - sizeof(json_doc) - sizeof(json_block);
    size_t n = len / 8 + 4;

    if (n > 61)
        n = 61;
    if (text < cached && (cached - text) / sizeof(json_val) >= 8 && n > (cached - text) / sizeof(json_val))
        n = (cached - text) / sizeof(json_val);
    return n;
}

/* The size of a document with `text` bytes of text in it, a multiple of 8,
 * and a first block of `cap` values. */
static size_t doc_size(size_t text, size_t cap)
{
    return sizeof(json_doc) + text + sizeof(json_block) + cap * sizeof(json_val);
}

/* Set up the first block of `doc`, behind `text` bytes of text. */
static void doc_init(json_doc *doc, size_t text, size_t cap)
{
    doc->blocks = (json_block *)(void *)((char *)(doc + 1) + text);
    doc->blocks->next = NULL;
    doc->blocks->cap = cap;
}

/* Free the blocks from `b` on, but for the last one, which belongs to the
 * allocation of the document. */
static void free_blocks(json_block *b)
{
    while (b->next != NULL) {
        json_block *next = b->next;
        JSON_FREE(b);
        b = next;
    }
}

static unsigned kind_of(const json_val *v)
{
    return (unsigned)(v->tag & JSON_TAG_KIND);
}

JSON_INLINE size_t len_of(const json_val *v)
{
    return (size_t)(v->tag >> JSON_TAG_LEN_SHIFT);
}

JSON_INLINE uint64_t make_tag(unsigned kind, size_t len)
{
    return kind | (uint64_t)len << JSON_TAG_LEN_SHIFT;
}

/* ------------------------------------------------------------------------
 * Text helpers shared by the parser and the writer
 * --------------------------------------------------------------------- */

/* Bytes that end a run of plain characters inside a string: control
 * characters, '"', '\\' and everything outside ASCII. */
static const unsigned char special[256] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x00 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x10 */
    0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x20, '"' */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x30 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x40 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,     /* 0x50, '\\' */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x60 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,     /* 0x70 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,     /* 0x80 */
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
};

/*
 * Whether one of the eight bytes of `w` is special, found without looking
 * at them one by one. Each term sets the high bit of a byte that is outside
 * ASCII, below 0x20, a '"' or a '\\'. A borrow may also set it in the byte
 * above such a one, which does not change the answer.
 */
JSON_INLINE bool word_has_special(uint64_t w)
{
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t quote = w ^ 0x2222222222222222ull;     /* a zero byte where a '"' was */
    uint64_t slash = w ^ 0x5c5c5c5c5c5c5c5cull;

    return ((w | ((w & ~high) - 0x2020202020202020ull) |
             ((quote - ones) & ~quote) | ((slash - ones) & ~slash)) & high) != 0;
}

JSON_INLINE bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/* The powers of ten that a double represents exactly. */
static const double powers_of_ten[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

/* 2^53: every integer up to here is an exact double. */
#define EXACT_INT_MAX 9007199254740992.0

/*
 * The short ways to read and to write a real count on arithmetic that is
 * done in the precision of a double and exactly as it is written. It is
 * not where intermediate results are wider (x87), nor under -ffast-math.
 * There every real goes through strtod() and snprintf(), which is slower
 * and as correct.
 */
#ifdef __FAST_MATH__
#define EXACT_MATH 0
#else
#define EXACT_MATH (FLT_EVAL_METHOD == 0)
#endif

/* isfinite() read from the bits, because -ffast-math lets a compiler take
 * the answer for granted. */
static bool is_finite(double d)
{
    uint64_t bits;

    memcpy(&bits, &d, sizeof(bits));
    return (bits >> 52 & 0x7ff) != 0x7ff;
}

/*
 * Decode the multi-byte UTF-8 sequence at `s`. Returns its length (2 to 4)
 * and stores the code point in `cp` unless it is NULL. Returns 0 if the
 * sequence is truncated, overlong, a surrogate or above U+10FFFF.
 *
 * A continuation byte is 10xxxxxx, so after ^ 0x80 it is below 0x40.
 */
static inline int utf8_decode(const char *s, const char *end, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t left = (size_t)(end - s);
    uint32_t c = p[0];
    uint32_t b1, b2, b3;
    int n;

    if (c >= 0xe0 && c < 0xf0 && left >= 3) {
        b1 = p[1] ^ 0x80, b2 = p[2] ^ 0x80;
        c = (c & 0x0f) << 12 | b1 << 6 | b2;
        if ((b1 | b2) >= 0x40 || c < 0x800 || (c >= 0xd800 && c <= 0xdfff))
            return 0;
        n = 3;
    } else if (c >= 0xc2 && c < 0xe0 && left >= 2) {
        b1 = p[1] ^ 0x80;
        c = (c & 0x1f) << 6 | b1;
        if (b1 >= 0x40)
            return 0;
        n = 2;
    } else if (c >= 0xf0 && c < 0xf5 && left >= 4) {
        b1 = p[1] ^ 0x80, b2 = p[2] ^ 0x80, b3 = p[3] ^ 0x80;
        c = (c & 0x07) << 18 | b1 << 12 | b2 << 6 | b3;
        if ((b1 | b2 | b3) >= 0x40 || c < 0x10000 || c > 0x10ffff)
            return 0;
        n = 4;
    } else {
        return 0;
    }

    if (cp != NULL)
        *cp = c;
    return n;
}

/*
 * The length of the character at `s`, or 0 if it is not valid UTF-8: what
 * utf8_decode() returns, without the code point. Most text outside ASCII is
 * made of characters of two and three bytes, and for those four bytes are
 * loaded as one number and tested together. For three bytes, 1110xxxx
 * 10xxxxxx 10xxxxxx: the bits that say so must be as they are here; the
 * four low bits of the first byte and bit 5 of the second must not all be
 * zero, which would be a character that fits in two bytes; and they must not
 * be 1101 and 1, which is a surrogate. For two bytes, 110xxxxx 10xxxxxx,
 * with a first byte of at least 0xc2.
 */
JSON_INLINE int utf8_len(const char *s, const char *end)
{
#ifdef LOW_BYTE_FIRST
    if (end - s >= 4) {
        uint32_t v;

        memcpy(&v, s, 4);
        if ((v & 0x00c0c0f0) == 0x008080e0 && (v & 0x200f) != 0 && (v & 0x200f) != 0x200d)
            return 3;
        if ((v & 0xc0e0) == 0x80c0 && (v & 0x1e) != 0)
            return 2;
    }
#endif
    return utf8_decode(s, end, NULL);
}

/* Encode `cp` as UTF-8 at `d`. Returns the number of bytes written. */
static int utf8_encode(char *d, uint32_t cp)
{
    if (cp < 0x80) {
        d[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        d[0] = (char)(0xc0 | cp >> 6);
        d[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    } else if (cp < 0x10000) {
        d[0] = (char)(0xe0 | cp >> 12);
        d[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        d[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    } else {
        d[0] = (char)(0xf0 | cp >> 18);
        d[1] = (char)(0x80 | (cp >> 12 & 0x3f));
        d[2] = (char)(0x80 | (cp >> 6 & 0x3f));
        d[3] = (char)(0x80 | (cp & 0x3f));
        return 4;
    }
}

/* ------------------------------------------------------------------------
 * Parser
 *
 * The text is modified in place: strings are unescaped and NUL-terminated
 * where they stand, so a string value is just a pointer into the text.
 *
 * The byte after the text is always NUL: json_parse() puts it there and
 * json_parse_inplace() requires it. The grammar accepts a NUL nowhere, so
 * the loops that scan the text stop there by themselves and do not compare
 * against the end. `end` only tells the end of the input from a NUL inside
 * it, and bounds the few places that look several bytes ahead.
 *
 * Finished values are pushed on a stack. When a container closes, its
 * children are moved from the stack to a block, where they stay together
 * for good.
 *
 * One function, parse_text(), reads everything that is common: it keeps the
 * position in the text and on the stack in variables of its own, and calls
 * nothing for a short string, a short integer or a container. What is rare
 * or long is done by the functions before it.
 * --------------------------------------------------------------------- */

typedef struct parser {
    char       *end;
    char       *begin;
    char       *line_start;
    size_t      line;
    uint32_t    flags;
    char       *term;       /* where the NUL of the last raw number belongs */
    json_val   *stack;
    json_val   *stack_first;    /* where the stack started, not to be freed */
    json_val   *stack_end;      /* the end of its room */
    json_block *block;      /* the block being filled, head of the list */
    size_t      block_len;  /* values used in it */
    size_t      block_cap;  /* size of the last block of regular size */
    char       *pos;        /* where the error is */
    int         code;
    const char *msg;
} parser;

/* Record an error at `pos`. Always returns false. */
static bool fail_at(parser *ps, char *pos, int code, const char *msg)
{
    ps->pos = pos;
    ps->code = code;
    ps->msg = msg;
    return false;
}

/* Fail because the character at `pos` is not what the grammar wants. */
static bool fail_unexpected(parser *ps, char *pos, const char *msg)
{
    return fail_at(ps, pos, JSON_ERR_SYNTAX, pos == ps->end ? "unexpected end of input" : msg);
}

/* Whitespace that is more than one space. Returns where it ends. */
static char *skip_ws_slow(parser *ps, char *p)
{
    for (;;) {
#ifdef SSE2
        /* indentation: the spaces among the next sixteen bytes, at once */
        while (ps->end - p >= 16) {
            unsigned other = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(
                _mm_loadu_si128((const __m128i *)(const void *)p), _mm_set1_epi8(' '))) ^ 0xffff;

            if (other != 0) {
                p += __builtin_ctz(other);
                break;
            }
            p += 16;
        }
#else
        while (ps->end - p >= 8 && memcmp(p, "        ", 8) == 0)
            p += 8;     /* indentation */
#endif
        while (*p == ' ')
            p++;
        if (*p == '\n') {
            ps->line++;
            ps->line_start = ++p;
        } else if (*p == '\t' || *p == '\r') {
            p++;
        } else {
            break;
        }
    }
    return p;
}

/* Skip whitespace. Most places have none, or the one space that many texts
 * have after a ':' and a ',', and those are passed without a call. */
#define SKIP_WS(cur)                                        \
    do {                                                    \
        if (*(cur) == ' ')                                  \
            (cur)++;                                        \
        if ((unsigned char)*(cur) <= ' ')                   \
            (cur) = skip_ws_slow(ps, (cur));                \
    } while (0)

/* The stack starts in a buffer of doc_parse() and moves to the heap when
 * that is full. `*sp`, a place on it, moves with it. `pos` is where the
 * text has been read to, for the error. */
static bool grow_stack(parser *ps, json_val **sp, char *pos)
{
    size_t len = (size_t)(*sp - ps->stack);
    size_t cap = (size_t)(ps->stack_end - ps->stack) * 2;
    json_val *p = NULL;

    if (cap <= SIZE_MAX / sizeof(json_val))     /* the size in bytes fits */
        p = JSON_MALLOC(cap * sizeof(json_val));
    if (p == NULL)
        return fail_at(ps, pos, JSON_ERR_NOMEM, "out of memory");
    memcpy(p, ps->stack, len * sizeof(json_val));
    if (ps->stack != ps->stack_first)
        JSON_FREE(ps->stack);
    ps->stack = p;
    ps->stack_end = p + cap;
    *sp = p + len;
    return true;
}

/*
 * Room for `n` values that stay together. When the block that came with the
 * document is full, the next one takes 1 KB with its header, which is small
 * enough for the per-thread cache of glibc's malloc(), and each new block
 * is twice as large as the last one. A container too large even for that
 * gets a block of its own size, which does not count in the doubling.
 */
static json_val *alloc_vals(parser *ps, size_t n)
{
    enum { FIRST = (1024 - sizeof(json_block)) / sizeof(json_val) };
    json_block *b = ps->block;
    json_val *vals;

    if (b->cap - ps->block_len < n) {
        size_t cap = ps->block_cap ? ps->block_cap * 2 : FIRST;

        if (n > cap)
            cap = n;
        else
            ps->block_cap = cap;
        b = NULL;
        if (cap <= (SIZE_MAX - sizeof(*b)) / sizeof(json_val))
            b = JSON_MALLOC(sizeof(*b) + cap * sizeof(json_val));
        if (b == NULL)
            return NULL;
        b->next = ps->block;
        b->cap = cap;
        ps->block = b;
        ps->block_len = 0;
    }
    vals = b->vals + ps->block_len;
    ps->block_len += n;
    return vals;
}

/* A raw number is terminated by overwriting the byte that follows it, which
 * is only safe once the parser has moved past that byte. */
static void terminate_raw(parser *ps)
{
    if (ps->term != NULL) {
        *ps->term = '\0';
        ps->term = NULL;
    }
}

/*
 * The first special byte from `p` on. Sixteen bytes are looked at one after
 * the other, without the bookkeeping of a loop: most keys and many strings
 * end there, and nothing is faster for those. A string that goes on is
 * taken sixteen bytes at a time where the processor has an instruction for
 * it (SSE2, which every x86-64 has), and eight at a time elsewhere.
 * Nothing is read past the NUL that ends the text, which is special: one
 * byte is read only after those before it, and more only where `end` allows.
 */
JSON_INLINE char *scan_plain(char *p, const char *end)
{
#define AT(i) if (special[(unsigned char)p[i]]) return p + (i);
    AT(0) AT(1) AT(2) AT(3) AT(4) AT(5) AT(6) AT(7)
    AT(8) AT(9) AT(10) AT(11) AT(12) AT(13) AT(14) AT(15)
#undef AT
    p += 16;
#ifdef SSE2
    {
        const __m128i quote = _mm_set1_epi8('"'), slash = _mm_set1_epi8('\\'), space = _mm_set1_epi8(' ');

        for (; end - p >= 16; p += 16) {
            /* as signed bytes, those below a space are the control characters
             * and everything outside ASCII */
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
            __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, quote), _mm_cmpeq_epi8(v, slash)),
                                       _mm_cmplt_epi8(v, space));

            if (_mm_movemask_epi8(bad) != 0)
                break;
        }
    }
#else
    for (; end - p >= 8; p += 8) {
        uint64_t word;

        memcpy(&word, p, 8);
        if (word_has_special(word))
            break;
    }
#endif
    while (!special[(unsigned char)*p])
        p++;
    return p;
}

/* Read 4 hex digits. */
static bool parse_hex4(const char *p, const char *end, uint32_t *out)
{
    uint32_t v = 0;
    int i;

    if (end - p < 4)
        return false;
    for (i = 0; i < 4; i++) {
        char c = p[i];
        if (is_digit(c))
            v = v << 4 | (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v = v << 4 | (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v = v << 4 | (uint32_t)(c - 'A' + 10);
        else
            return false;
    }
    *out = v;
    return true;
}

/* What a backslash and this character stand for, or 0 for the characters
 * that do not make an escape of two. */
static const char escaped[256] = {
    ['"'] = '"', ['\\'] = '\\', ['/'] = '/', ['b'] = '\b', ['f'] = '\f', ['n'] = '\n', ['r'] = '\r',
    ['t'] = '\t',
};

/*
 * Decode the \u escape at `p` (which points to the backslash) to `*dst` and
 * advance `*dst`. Returns the position after the sequence, or NULL on
 * error, which a backslash before anything else is. The output is never
 * longer than the input.
 */
static char *parse_escape(parser *ps, char *p, char **dst)
{
    uint32_t cp, lo;

    if (ps->end - p < 2) {
        fail_at(ps, ps->end, JSON_ERR_SYNTAX, "unterminated string");
        return NULL;
    }
    if (p[1] != 'u') {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid escape");
        return NULL;
    }
    if (!parse_hex4(p + 2, ps->end, &cp)) {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid \\u escape");
        return NULL;
    }
    if (cp >= 0xd800 && cp <= 0xdbff) {
        /* a high surrogate must be followed by a low one */
        if (ps->end - p < 12 || p[6] != '\\' || p[7] != 'u' ||
            !parse_hex4(p + 8, ps->end, &lo) || lo < 0xdc00 || lo > 0xdfff) {
            fail_at(ps, p, JSON_ERR_SYNTAX, "invalid surrogate pair");
            return NULL;
        }
        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
        p += 6;
    } else if (cp >= 0xdc00 && cp <= 0xdfff) {
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid surrogate pair");
        return NULL;
    }
    *dst += utf8_encode(*dst, cp);
    return p + 6;
}

/* A string that is not plain ASCII up to its closing quote: `start` is its
 * first byte and `p` the first that is not plain. Returns the position
 * after the closing quote, or NULL. */
JSON_NOINLINE
static char *parse_string_slow(parser *ps, char *start, char *p, json_val *out)
{
    char *d = NULL;     /* write position, set by the first escape */

    for (;;) {
        char *run = p;  /* a stretch of text that is kept as it is */
        int n;

        /* Plain ASCII and whole characters outside ASCII belong to the
         * stretch. It ends at a quote, a backslash or a byte that is wrong. */
        for (;;) {
            p = scan_plain(p, ps->end);
            if ((unsigned char)*p < 0x80)
                break;
            do {
                n = utf8_len(p, ps->end);
                if (n == 0) {
                    fail_at(ps, p, JSON_ERR_UTF8, "invalid UTF-8");
                    return NULL;
                }
                p += n;
            } while ((unsigned char)*p >= 0x80);
        }
        if (d != NULL) {
            /* The stretch moves down to where the last escape left room.
             * Between escapes it is mostly short, and is moved here. */
            size_t len = (size_t)(p - run);

            if (len <= 16) {
                size_t i;

                for (i = 0; i < len; i++)
                    d[i] = run[i];
            } else {
                memmove(d, run, len);
            }
            d += len;
        }

        if (*p == '"')
            break;
        if (*p != '\\') {
            fail_at(ps, p, JSON_ERR_SYNTAX, p == ps->end ? "unterminated string" :
                                           "control character in string");
            return NULL;
        }
        if (d == NULL)
            d = p;
        /* p[1] is there to read: at the worst it is the NUL after the text */
        if (escaped[(unsigned char)p[1]] != 0) {
            *d++ = escaped[(unsigned char)p[1]];
            p += 2;
        } else {
            p = parse_escape(ps, p, &d);
            if (p == NULL)
                return NULL;
        }
    }

    if (d == NULL) {
        d = p;
        out->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(d - start));
    } else {
        out->tag = make_tag(JSON_TYPE_STR, (size_t)(d - start));
    }
    *d = '\0';      /* overwrites the closing quote or something before it */
    out->u.str = start;
    return p + 1;
}

/*
 * Convert the number text [s, s + n) with strtod(). It follows the locale,
 * so the '.' is replaced by the decimal point of the locale, which is one
 * byte in most and more than one in some.
 */
static bool parse_real_slow(parser *ps, char *s, size_t n, double *out)
{
    const char *point = localeconv()->decimal_point;
    size_t plen = strlen(point);
    const char *dot = memchr(s, '.', n);
    size_t head = dot != NULL ? (size_t)(dot - s) : n;
    char tmp[64];
    char *buf = tmp;
    char *end;

    if (n + plen >= sizeof(tmp)) {
        buf = JSON_MALLOC(n + plen + 1);
        if (buf == NULL)
            return fail_at(ps, s + n, JSON_ERR_NOMEM, "out of memory");
    }
    memcpy(buf, s, head);
    if (dot != NULL) {
        memcpy(buf + head, point, plen);
        memcpy(buf + head + plen, dot + 1, n - head - 1);
        n = n - 1 + plen;
    }
    buf[n] = '\0';
    *out = strtod(buf, &end);
    if (end != buf + n)     /* a wrong value must not pass for a number */
        fail_at(ps, s, JSON_ERR_NUMBER, "number cannot be converted");
    if (buf != tmp)
        JSON_FREE(buf);
    return ps->code == JSON_OK;
}

/*
 * Eight digits at once: the bytes are loaded as one integer, checked to be
 * digits with two additions, and their value is worked out with three
 * multiplications. The arithmetic counts on the first digit being in the
 * lowest byte, so it is left out where bytes are in the other order, and
 * the digits are then read one by one.
 */
#ifdef LOW_BYTE_FIRST
JSON_INLINE bool eight_digits(const char *p, uint64_t *out)
{
    uint64_t v;

    memcpy(&v, p, 8);
    if (((v + 0x4646464646464646ull) | (v - 0x3030303030303030ull)) & 0x8080808080808080ull)
        return false;
    v -= 0x3030303030303030ull;
    v = v * 10 + (v >> 8);      /* pairs of digits, in every other byte */
    v = ((v & 0x000000ff000000ffull) * 0x000f424000000064ull +
         (v >> 16 & 0x000000ff000000ffull) * 0x0000271000000001ull) >> 32;
    *out = (uint32_t)v;
    return true;
}
#endif

/* Accumulate the digits of the number text [s, end) into `mant`, watching
 * for overflow. Returns false if they do not fit in 64 bits. */
static bool digits_fit(const char *s, const char *end, uint64_t *mant)
{
    uint64_t m = 0;

    for (; s < end; s++) {
        unsigned digit = (unsigned)(*s - '0');
        if (*s == '.')
            continue;
        if (m > (UINT64_MAX - digit) / 10)
            return false;
        m = m * 10 + digit;
    }
    *mant = m;
    return true;
}

/*
 * A number that is not just an integer of a few digits. `start` is its
 * first character; parse_text() has read the digits before the point, up to
 * `p`, into `mant`. Returns the position after the number, or NULL.
 */
JSON_NOINLINE
static char *parse_number_tail(parser *ps, char *start, char *p, uint64_t mant, json_val *out)
{
    bool neg = *start == '-';
    char *digits = start + neg;     /* the first digit */
    char *frac = NULL;      /* the first digit after the point */
    bool integer = true;
    bool exact = true;      /* `mant` and `scale` say all there is to the number */
    size_t ndigits;
    long scale = 0;         /* the number is mant * 10^scale */
    double d;

    if (p == digits || (*digits == '0' && is_digit(*p))) {
        fail_at(ps, p, JSON_ERR_SYNTAX, p == digits ? "invalid number" : "leading zero in number");
        return NULL;
    }
    ndigits = (size_t)(p - digits);
    if (*p == '.') {
        integer = false;
        frac = ++p;
        if (!is_digit(*p))
            goto invalid;
        for (; is_digit(*p); p++)
            mant = mant * 10 + (unsigned)(*p - '0');
        ndigits += (size_t)(p - frac);
        if (p - frac < 100000)
            scale = -(long)(p - frac);
        else
            exact = false;      /* too many to count here: strtod() will */
    }
    /* Nineteen digits always fit in 64 bits, so the loops above did not
     * check. With more digits, go over them again. */
    if (ndigits > 19 && !digits_fit(digits, p, &mant))
        exact = false;
    if (*p == 'e' || *p == 'E') {
        bool exp_neg = false;
        long exp = 0;

        integer = false;
        p++;
        if (*p == '+' || *p == '-')
            exp_neg = *p++ == '-';
        if (!is_digit(*p))
            goto invalid;
        for (; is_digit(*p); p++) {
            if (exp < 100000)
                exp = exp * 10 + (*p - '0');
            else
                exact = false;  /* the same for an exponent this long */
        }
        scale += exp_neg ? -exp : exp;
    }

    if (ps->flags & JSON_PARSE_NUM_RAW) {
        out->tag = make_tag(JSON_KIND_RAW, (size_t)(p - start));
        out->u.str = start;
        ps->term = p;
        return p;
    }

    if (integer && exact) {
        if (!neg || mant == 0) {
            out->tag = JSON_KIND_UINT;
            out->u.u = mant;
            return p;
        }
        if (mant <= (uint64_t)INT64_MAX + 1) {
            out->tag = JSON_KIND_SINT;
            out->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            return p;
        }
    }

    /*
     * When the digits fit in 53 bits and the power of ten is itself an exact
     * double, one multiplication or division gives the correctly rounded
     * result. Everything else goes through strtod().
     */
    if (EXACT_MATH && exact && mant <= (uint64_t)EXACT_INT_MAX && scale >= -22 && scale <= 22) {
        d = (double)mant;
        d = scale < 0 ? d / powers_of_ten[-scale] : d * powers_of_ten[scale];
        if (neg)
            d = -d;
    } else {
        if (!parse_real_slow(ps, start, (size_t)(p - start), &d))
            return NULL;
        if (!is_finite(d)) {
            fail_at(ps, start, JSON_ERR_NUMBER, "number out of range");
            return NULL;
        }
    }
    out->tag = JSON_KIND_REAL;
    out->u.d = d;
    return p;

invalid:
    fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
    return NULL;
}

/* ------------------------------------------------------------------------
 * The index of a large object
 *
 * A lookup compares the key with the keys of the object one after the
 * other. Up to a dozen keys nothing is faster, and for a few dozen it is
 * still good. An object with more than JSON_INDEX_MIN pairs gets a hash
 * table when it is closed, so that a lookup takes the same time whatever
 * the size. The table follows the children in their block: the number of
 * slots less one, to mask a hash with, and then the slots, all of 32 bits.
 * A slot holds the number of a pair plus one, or 0 while it is free. The
 * number never needs the bits above the mask, so those keep what the hash
 * of the key has there: a lookup passes over nearly every key that is not
 * its own without looking at the key.
 * A key takes the first free slot from the one its hash names. A key that
 * comes a second time ends up behind the first, which is therefore the one
 * a lookup meets, as in a small object.
 *
 * The hash is no secret, so a text can be made of keys that all want the
 * same slot. Building the table gives up once the keys have cost more
 * than a few steps each, and the object is then searched like a small one.
 * Such a text gains nothing over what it could do without the index.
 * --------------------------------------------------------------------- */

#ifndef JSON_INDEX_MIN
#define JSON_INDEX_MIN 64
#endif
#define INDEX_MAX (UINT32_MAX / 4)  /* pairs; more than any memory holds */

static uint32_t hash_key(const char *s, size_t n)
{
    const uint64_t mul = 0xD6E8FEB86659FD93ull;
    uint64_t h = (uint64_t)n * 0x9E3779B97F4A7C15ull;
    uint64_t w = 0;
    uint32_t lo, hi;

    for (; n > 8; s += 8, n -= 8) {
        memcpy(&w, s, 8);
        h = (h ^ w) * mul;
        h ^= h >> 32;
    }
    w = 0;
    if (n >= 4) {           /* 4 to 8 bytes are left: two halves that may overlap */
        memcpy(&lo, s, 4);
        memcpy(&hi, s + n - 4, 4);
        w = (uint64_t)hi << 32 | lo;
    } else if (n > 0) {     /* 1 to 3: the first, the middle and the last */
        w = (uint64_t)(unsigned char)s[0] | (uint64_t)(unsigned char)s[n >> 1] << 8 |
            (uint64_t)(unsigned char)s[n - 1] << 16;
    }
    h = (h ^ w) * mul;
    h ^= h >> 32;
    return (uint32_t)(h * mul >> 32);
}

/* The slots for `pairs` pairs: a power of two, at most two thirds in use.
 * No more than 2^31 while INDEX_MAX is respected. */
static size_t index_slots(size_t pairs)
{
    size_t slots = 8;

    while (slots < pairs + pairs / 2)
        slots *= 2;
    return slots;
}

/* Build the table behind the `pairs` pairs at `kids`. Returns false if the
 * keys hash too badly to be worth it. */
static bool index_build(json_val *kids, size_t pairs)
{
    size_t mask = index_slots(pairs) - 1;
    size_t steps = pairs * 8;       /* a table that works takes about one a key */
    /* Room behind the children that nothing reads as values: it only ever
     * holds these numbers, and values are aligned for them. */
    uint32_t *table = (uint32_t *)(void *)(kids + pairs * 2);
    uint32_t *slots = table + 1;
    size_t i, at;

    table[0] = (uint32_t)mask;      /* kept, so that a lookup need not work it out */
    memset(slots, 0, (mask + 1) * sizeof(*slots));
    for (i = 0; i < pairs; i++) {
        const json_val *key = &kids[i * 2];
        uint32_t hash = hash_key(key->u.str, len_of(key));

        for (at = hash & mask; slots[at] != 0; at = (at + 1) & mask) {
            if (steps-- == 0)
                return false;
        }
        slots[at] = (hash & ~(uint32_t)mask) | (uint32_t)(i + 1);
    }
    return true;
}

static const json_val *index_find(const json_val *kids, size_t pairs, const char *key, size_t len)
{
    const uint32_t *table = (const uint32_t *)(const void *)(kids + pairs * 2);
    const uint32_t *slots = table + 1;
    uint32_t mask = table[0];
    uint32_t hash = hash_key(key, len);
    size_t at;

    for (at = hash & mask; slots[at] != 0; at = (at + 1) & mask) {
        const json_val *kv;

        if (((slots[at] ^ hash) & ~mask) != 0)
            continue;       /* another key, told by its hash alone */
        kv = &kids[(size_t)((slots[at] & mask) - 1) * 2];
        if (len_of(kv) == len && memcmp(kv->u.str, key, len) == 0)
            return kv + 1;
    }
    return NULL;
}

/* Move the `n` values at `first`, the children of a container that closes,
 * from the stack to a block, and make the container at `*out`, which may be
 * `first`. A large object gets room for its index behind them. */
static bool close_container(parser *ps, const json_val *first, size_t n, bool obj, json_val *out)
{
    size_t pairs = obj ? n / 2 : 0;
    size_t room = 0;        /* values taken by the index */
    json_val *kids = NULL;
    unsigned mark = 0;

    if (pairs > JSON_INDEX_MIN && pairs <= INDEX_MAX)
        room = ((index_slots(pairs) + 1) * sizeof(uint32_t) + sizeof(json_val) - 1) / sizeof(json_val);
    if (n > 0) {
        kids = alloc_vals(ps, n + room);
        if (kids == NULL)
            return false;
        memcpy(kids, first, n * sizeof(json_val));
        if (room > 0 && index_build(kids, pairs))
            mark = JSON_TAG_INDEX;
    }
    out->tag = make_tag((unsigned)(obj ? JSON_TYPE_OBJ : JSON_TYPE_ARR) | mark, obj ? pairs : n);
    out->u.kids = kids;
    return true;
}

/* The string at `cur`, which is at its opening quote, into `*(v)`. Most are
 * plain ASCII up to the closing quote, and are done here. */
#define STRING(v)                                                               \
    do {                                                                        \
        char *start_ = cur + 1;                                                 \
        char *p_ = scan_plain(start_, ps->end);                                 \
                                                                                \
        if (LIKELY(*p_ == '"')) {                                               \
            *p_ = '\0';                                                         \
            (v)->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(p_ - start_)); \
            (v)->u.str = start_;                                                \
            cur = p_ + 1;                                                       \
        } else if ((cur = parse_string_slow(ps, start_, p_, (v))) == NULL) {    \
            return false;                                                       \
        }                                                                       \
    } while (0)

/*
 * Parse the text from `cur` into `*root`. There is no recursion: `open`
 * remembers, for each container that is open, where its children begin on
 * the stack and what kind of container is around it.
 *
 * Whitespace is looked for where it is common, as the one space after a ':'
 * or a ','. Elsewhere the character that the grammar wants is tried first,
 * and whitespace is skipped only when it is not there, so that a compact
 * text pays nothing for it.
 */
static bool parse_text(parser *ps, char *cur, json_val *root)
{
    size_t open[JSON_MAX_DEPTH];    /* twice the place on the stack, plus 1 inside an object */
    int depth = 0;
    bool obj = false;               /* the innermost open container is an object */
    const bool raw = (ps->flags & JSON_PARSE_NUM_RAW) != 0;
    json_val *sp = ps->stack;       /* where the next value goes */
    /* Past this there is no room for a key and a value. It is looked at
     * after each value and before a container is opened, which is before
     * every key and every first value. */
    json_val *full = ps->stack_end - 2;

    goto value;

key:
    if (UNLIKELY(*cur != '"')) {
        SKIP_WS(cur);
        if (*cur != '"')
            return fail_unexpected(ps, cur, "expected a string key");
    }
    STRING(sp);
    sp++;
    if (UNLIKELY(*cur != ':')) {
        SKIP_WS(cur);
        if (*cur != ':')
            return fail_unexpected(ps, cur, "expected ':'");
    }
    cur++;
    if (*cur == ' ')
        cur++;

value:
    if (*cur == '"') {
        STRING(sp);
    } else if (is_digit(*cur) || *cur == '-') {
        /* An integer of at most 19 digits is read here. Anything more, and
         * every error, is left to parse_number_tail(). */
        char *start = cur;
        bool neg = *cur == '-';
        char *p = cur + neg;
        char *digits = p;
        uint64_t mant = 0;

        if (*p == '0') {
            p++;
        } else {
#ifdef LOW_BYTE_FIRST
            uint64_t eight;

            /* a long number, as a time in milliseconds or a large id is */
            while (ps->end - p >= 8 && is_digit(p[7]) && eight_digits(p, &eight)) {
                mant = mant * 100000000 + eight;
                p += 8;
            }
#endif
            for (; is_digit(*p); p++)
                mant = mant * 10 + (unsigned)(*p - '0');
        }
        if (UNLIKELY(p == digits || p - digits > 19 || *p == '.' || *p == 'e' || *p == 'E' ||
                     is_digit(*p) || raw || (neg && mant > (uint64_t)INT64_MAX + 1))) {
            cur = parse_number_tail(ps, start, p, mant, sp);
            if (cur == NULL)
                return false;
        } else {
            if (!neg || mant == 0) {
                sp->tag = JSON_KIND_UINT;
                sp->u.u = mant;
            } else {
                sp->tag = JSON_KIND_SINT;
                sp->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            }
            cur = p;
        }
    } else if ((unsigned char)*cur <= ' ') {
        char *next = skip_ws_slow(ps, cur);

        if (next == cur)
            return fail_unexpected(ps, cur, "unexpected character");
        cur = next;
        goto value;
    } else if (*cur == '{' || *cur == '[') {
        if (depth == JSON_MAX_DEPTH)
            return fail_at(ps, cur, JSON_ERR_DEPTH, "nesting too deep");
        /* The key of this container, if it has one, is on the stack and no
         * value has followed it: there may be room for one value only. */
        if (UNLIKELY(sp > full)) {
            if (!grow_stack(ps, &sp, cur))
                return false;
            full = ps->stack_end - 2;
        }
        open[depth++] = (size_t)(sp - ps->stack) << 1 | obj;
        obj = *cur == '{';
        cur++;
        if (!obj) {
            if (*cur != ']')
                goto value;     /* which skips whitespace, and may find the ']' after it */
            cur++;
            goto close;
        }
        if (*cur != '"') {
            SKIP_WS(cur);
            if (*cur == '}') {
                cur++;
                goto close;
            }
        }
        goto key;
    } else if (*cur == 't' && ps->end - cur >= 4 && memcmp(cur, "true", 4) == 0) {
        sp->tag = JSON_TYPE_BOOL;
        sp->u.u = true;
        cur += 4;
    } else if (*cur == 'f' && ps->end - cur >= 5 && memcmp(cur, "false", 5) == 0) {
        sp->tag = JSON_TYPE_BOOL;
        sp->u.u = false;
        cur += 5;
    } else if (*cur == 'n' && ps->end - cur >= 4 && memcmp(cur, "null", 4) == 0) {
        sp->tag = JSON_TYPE_NULL;
        sp->u.u = 0;
        cur += 4;
    } else if (*cur == ']' && depth > 0 && !obj && sp == ps->stack + (open[depth - 1] >> 1)) {
        cur++;      /* an array with nothing but whitespace in it */
        goto close;
    } else if (*cur == 't' || *cur == 'f' || *cur == 'n') {
        return fail_at(ps, cur, JSON_ERR_SYNTAX, "invalid literal");
    } else {
        return fail_unexpected(ps, cur, "unexpected character");
    }
    sp++;

after:      /* a value is complete */
    if (UNLIKELY(depth == 0)) {
        SKIP_WS(cur);
        if (cur != ps->end)
            return fail_at(ps, cur, JSON_ERR_SYNTAX, "unexpected content after the value");
        *root = ps->stack[0];
        return true;
    }
    if (UNLIKELY(sp > full)) {
        if (!grow_stack(ps, &sp, cur))
            return false;
        full = ps->stack_end - 2;
    }
    if (*cur != ',' && *cur != (obj ? '}' : ']'))
        SKIP_WS(cur);
    if (*cur == ',') {
        cur++;
        if (UNLIKELY(raw))
            terminate_raw(ps);
        if (*cur == ' ')
            cur++;
        if (obj)
            goto key;
        goto value;
    }
    if (*cur != (obj ? '}' : ']'))
        return fail_unexpected(ps, cur, obj ? "expected ',' or '}'" : "expected ',' or ']'");
    cur++;
    if (UNLIKELY(raw))
        terminate_raw(ps);

close:
    {
        json_val *first = ps->stack + (open[--depth] >> 1);

        if (!close_container(ps, first, (size_t)(sp - first), obj, first))
            return fail_at(ps, cur, JSON_ERR_NOMEM, "out of memory");
        obj = open[depth] & 1;
        sp = first + 1;
        goto after;
    }
}

static void set_err(json_err *err, int code, const char *msg, size_t pos, size_t line,
                    size_t col)
{
    if (err != NULL) {
        err->code = code;
        err->msg = msg;
        err->pos = pos;
        err->line = line;
        err->col = col;
    }
}

/*
 * Parse `len` bytes at `text`, modifying them, into `doc`. text[len] must
 * be NUL. `doc` was allocated and set up by the caller, and is freed here
 * on failure.
 */
static json_val *doc_parse(json_doc *doc, char *text, size_t len, uint32_t flags, json_err *err)
{
    parser ps;
    json_val first[64];     /* enough for most texts, and not on the heap */
    bool ok;

    memset(&ps, 0, sizeof(ps));
    ps.stack = ps.stack_first = first;
    ps.stack_end = first + sizeof(first) / sizeof(first[0]);
    ps.begin = ps.line_start = text;
    ps.end = text + len;
    ps.line = 1;
    ps.flags = flags;
    ps.block = doc->blocks;

    ok = parse_text(&ps, text, &doc->root);
    if (ps.stack != first)
        JSON_FREE(ps.stack);
    if (!ok) {
        set_err(err, ps.code, ps.msg, (size_t)(ps.pos - ps.begin), ps.line,
                (size_t)(ps.pos - ps.line_start) + 1);
        free_blocks(ps.block);
        JSON_FREE(doc);
        return NULL;
    }

    /* A raw number at the top level is followed by whitespace, where its
     * NUL goes now, or by the NUL that ends the text. */
    if (ps.term != NULL && ps.term < ps.end)
        *ps.term = '\0';
    doc->root.tag |= JSON_TAG_ROOT;
    doc->blocks = ps.block;
    set_err(err, JSON_OK, "ok", 0, 0, 0);
    return &doc->root;
}

json_val *json_parse(const char *data, size_t len, uint32_t flags, json_err *err)
{
    json_doc *doc = NULL;
    size_t room = 0;        /* for the text, in the allocation */
    size_t cap = 0;         /* of the first block */
    char *text;

    if (data == NULL && len > 0) {
        set_err(err, JSON_ERR_USAGE, "the text is NULL", 0, 0, 0);
        return NULL;
    }
    if (len < SIZE_MAX - 4096) {    /* the sizes below cannot wrap */
        room = ALIGNED(len + 1);
        cap = first_cap(len, room);
        doc = JSON_MALLOC(doc_size(room, cap));
    }
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    doc_init(doc, room, cap);
    text = (char *)(doc + 1);
    if (len > 0)
        memcpy(text, data, len);
    text[len] = '\0';
    return doc_parse(doc, text, len, flags, err);
}

json_val *json_parse_inplace(char *data, size_t len, uint32_t flags, json_err *err)
{
    json_doc *doc;

    if (data == NULL || data[len] != '\0') {
        set_err(err, JSON_ERR_USAGE, "the buffer must end with a NUL at data[len]", 0, 0, 0);
        return NULL;
    }
    doc = JSON_MALLOC(doc_size(0, first_cap(len, 0)));
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    doc_init(doc, 0, first_cap(len, 0));
    return doc_parse(doc, data, len, flags, err);
}

json_val *json_parse_file(const char *path, uint32_t flags, json_err *err)
{
    FILE *fp = path != NULL ? fopen(path, "rb") : NULL;
    json_doc *doc = NULL;   /* the text is read to just after it */
    json_doc *sized = NULL;
    char *text;
    size_t len = 0;
    size_t cap = 0;
    size_t n;
    int saved;

    if (fp == NULL) {
        set_err(err, JSON_ERR_IO, "cannot open file", 0, 0, 0);
        return NULL;
    }
    do {
        if (cap - len < 2) {    /* always keep room for the NUL */
            json_doc *p = NULL;

            if (cap <= (SIZE_MAX - sizeof(*doc)) / 2) {
                cap = cap ? cap * 2 : 4096;
                p = JSON_REALLOC(doc, sizeof(*doc) + cap);
            }
            if (p == NULL) {
                set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
                goto fail;
            }
            doc = p;
        }
        text = (char *)(doc + 1);
        n = fread(text + len, 1, cap - len - 1, fp);
        len += n;
    } while (n > 0);
    if (ferror(fp)) {
        set_err(err, JSON_ERR_IO, "cannot read file", 0, 0, 0);
        goto fail;
    }
    fclose(fp);
    fp = NULL;
    /* The buffer grew by doubling. Now that the length is known, make it
     * what the text and the first block need, which is mostly less. */
    if (len < SIZE_MAX - 4096)
        sized = JSON_REALLOC(doc, doc_size(ALIGNED(len + 1), first_cap(len, ALIGNED(len + 1))));
    if (sized == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        goto fail;
    }
    doc = sized;
    doc_init(doc, ALIGNED(len + 1), first_cap(len, ALIGNED(len + 1)));
    text = (char *)(doc + 1);
    text[len] = '\0';
    return doc_parse(doc, text, len, flags, err);

fail:
    saved = errno;      /* the caller may look at it, and fclose() may change it */
    JSON_FREE(doc);
    if (fp != NULL)
        fclose(fp);
    errno = saved;
    return NULL;
}

void json_free(json_val *root)
{
    json_doc *doc = (json_doc *)root;

    if (root != NULL && (root->tag & JSON_TAG_ROOT)) {
        free_blocks(doc->blocks);
        JSON_FREE(doc);
    }
}

/* ------------------------------------------------------------------------
 * Queries
 *
 * They are inline in hijson.h, all but the search of an object that has an
 * index.
 * --------------------------------------------------------------------- */

const json_val *json_obj_index_get_(const json_val *obj, const char *key, size_t len)
{
    return index_find(obj->u.kids, len_of(obj), key, len);
}

/* ------------------------------------------------------------------------
 * Writer
 *
 * The writer keeps one state byte per open container, which is enough to
 * place commas and to reject calls in the wrong order. Level 0 is the top
 * level, which takes exactly one value.
 * --------------------------------------------------------------------- */

#define ST_OBJ    0x01      /* this level is an object */
#define ST_ITEMS  0x02      /* something was written at this level */
#define ST_KEY    0x04      /* a key was written and waits for its value */

/* Record the first error. Always returns false. */
static bool w_fail(json_writer *w, int code)
{
    if (w->err == JSON_OK)
        w->err = code;
    return false;
}

/*
 * The three functions after w_grow() run for every token that is written,
 * so they are inline and only call out when the buffer has to grow.
 */
static bool w_grow(json_writer *w, size_t n)
{
    size_t cap = w->cap ? w->cap : 1024;    /* the first buffer holds most messages */
    size_t need;
    char *p;

    if (w->fixed)
        return w_fail(w, JSON_ERR_NOSPACE);
    if (n >= SIZE_MAX / 2 - w->len)
        return w_fail(w, JSON_ERR_NOMEM);   /* the sizes below would wrap around */
    need = w->len + n + 1;
    while (cap < need)
        cap *= 2;
    p = JSON_REALLOC(w->buf, cap);
    if (p == NULL)
        return w_fail(w, JSON_ERR_NOMEM);
    w->buf = p;
    w->cap = cap;
    return true;
}

/* Make room for `n` more bytes and a NUL. `len` is never above `cap`, so
 * the room that is left can be compared with any `n`. */
static inline bool w_reserve(json_writer *w, size_t n)
{
    return n < w->cap - w->len || w_grow(w, n);
}

static inline void w_append(json_writer *w, const char *s, size_t n)
{
    if (w_reserve(w, n)) {
        memcpy(w->buf + w->len, s, n);
        w->len += n;
    }
}

static inline void w_putc(json_writer *w, char c)
{
    if (w_reserve(w, 1))
        w->buf[w->len++] = c;
}

static void w_newline_pretty(json_writer *w, int depth)
{
    size_t n = 1 + 4 * (size_t)depth;

    if (w_reserve(w, n)) {
        w->buf[w->len] = '\n';
        memset(w->buf + w->len + 1, ' ', n - 1);
        w->len += n;
    }
}

/* In pretty mode, start a new line indented for `depth`. Inline, so that
 * compact output does not pay for a call. */
static inline void w_newline(json_writer *w, int depth)
{
    if (w->flags & JSON_WRITE_PRETTY)
        w_newline_pretty(w, depth);
}

/* Called before every value: checks that a value may be written here and
 * writes the separator. */
static inline bool w_begin_value(json_writer *w)
{
    uint8_t *st;

    if (w == NULL || w->err != JSON_OK)
        return false;
    st = &w->state[w->depth];
    if (*st & ST_OBJ) {
        if (!(*st & ST_KEY))
            return w_fail(w, JSON_ERR_USAGE);
        *st &= (uint8_t)~ST_KEY;    /* json_put_key() wrote the separator */
        return true;
    }
    if (w->depth == 0) {
        if (*st & ST_ITEMS)
            return w_fail(w, JSON_ERR_USAGE);
    } else {
        if (*st & ST_ITEMS)
            w_putc(w, ',');
        w_newline(w, w->depth);
    }
    *st |= ST_ITEMS;
    return w->err == JSON_OK;
}

/* Open a container where a value may be written. */
static void w_push(json_writer *w, char bracket, uint8_t state)
{
    if (w->depth == JSON_MAX_DEPTH) {
        w_fail(w, JSON_ERR_DEPTH);
        return;
    }
    w_putc(w, bracket);
    w->state[++w->depth] = state;
}

static void w_open(json_writer *w, char bracket, uint8_t state)
{
    if (w_begin_value(w))
        w_push(w, bracket, state);
}

static void w_close(json_writer *w, char bracket, uint8_t type)
{
    uint8_t st;

    if (w == NULL || w->err != JSON_OK)
        return;
    st = w->state[w->depth];
    if (w->depth == 0 || (st & ST_OBJ) != type || (st & ST_KEY)) {
        w_fail(w, JSON_ERR_USAGE);
        return;
    }
    w->depth--;
    if (st & ST_ITEMS)
        w_newline(w, w->depth);
    w_putc(w, bracket);
}

static void w_escape_unicode(json_writer *w, uint32_t cp)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t units[2];
    char tmp[12];
    int i, n = 0;

    if (cp < 0x10000) {
        units[n++] = cp;
    } else {
        units[n++] = 0xd800 + ((cp - 0x10000) >> 10);
        units[n++] = 0xdc00 + ((cp - 0x10000) & 0x3ff);
    }
    for (i = 0; i < n; i++) {
        char *p = tmp + i * 6;
        p[0] = '\\';
        p[1] = 'u';
        p[2] = hex[units[i] >> 12 & 0xf];
        p[3] = hex[units[i] >> 8 & 0xf];
        p[4] = hex[units[i] >> 4 & 0xf];
        p[5] = hex[units[i] & 0xf];
    }
    w_append(w, tmp, (size_t)n * 6);
}

/*
 * Write the string at `s` whose first `plain` bytes need no escaping, and
 * whose next byte does.
 */
JSON_NOINLINE
static void w_string_slow(json_writer *w, const char *s, size_t n, size_t plain)
{
    const char *end = s + n;
    const char *p = s + plain;
    const char *run = s;    /* start of the bytes that can be copied as they are */

    w_putc(w, '"');
    for (;;) {
        unsigned char c;
        uint32_t cp;
        int k;

        while (p < end && !special[(unsigned char)*p])
            p++;
        if (p == end)
            break;

        c = (unsigned char)*p;
        if (c >= 0x80) {
            if (!(w->flags & JSON_WRITE_ESCAPE_UNICODE)) {
                k = utf8_len(p, end);
                if (k == 0) {
                    w_fail(w, JSON_ERR_UTF8);
                    return;
                }
                p += k;     /* stays part of the run */
                continue;
            }
            k = utf8_decode(p, end, &cp);
            if (k == 0) {
                w_fail(w, JSON_ERR_UTF8);
                return;
            }
            w_append(w, run, (size_t)(p - run));
            w_escape_unicode(w, cp);
        } else {
            k = 1;
            w_append(w, run, (size_t)(p - run));
            switch (c) {
            case '"':  w_append(w, "\\\"", 2); break;
            case '\\': w_append(w, "\\\\", 2); break;
            case '\b': w_append(w, "\\b", 2);  break;
            case '\f': w_append(w, "\\f", 2);  break;
            case '\n': w_append(w, "\\n", 2);  break;
            case '\r': w_append(w, "\\r", 2);  break;
            case '\t': w_append(w, "\\t", 2);  break;
            default:   w_escape_unicode(w, c); break;
            }
        }
        p += k;
        run = p;
    }
    w_append(w, run, (size_t)(p - run));
    w_putc(w, '"');
}

/* Write `n` bytes at `s` as a quoted, escaped string. */
static void w_string(json_writer *w, const char *s, size_t n)
{
    size_t i = 0;
    char *d;

    /* Whatever the string holds, it takes at least this much room. A
     * length that cannot be is refused before 2 is added to it. */
    if (!w_reserve(w, n) || !w_reserve(w, n + 2))
        return;
    d = w->buf + w->len + 1;
    if (n < 32) {
        /* short: copy while checking, without a call to memcpy() */
        for (; i < n && !special[(unsigned char)s[i]]; i++)
            d[i] = s[i];
    } else {
        /* long: checked eight bytes at a time, then copied at once */
        uint64_t word;

        for (; n - i >= 8; i += 8) {
            memcpy(&word, s + i, 8);
            if (word_has_special(word))
                break;
        }
        while (i < n && !special[(unsigned char)s[i]])
            i++;
        if (i == n)
            memcpy(d, s, n);
    }
    if (i < n) {
        w_string_slow(w, s, n, i);      /* starts again, nothing is kept */
        return;
    }
    d[-1] = '"';
    d[n] = '"';
    w->len += n + 2;
}

/*
 * Copy the plain bytes at `s` to `d`, 32 at most, and return how many: up to
 * the first byte that is special, as the NUL at the end of a string is. The
 * bytes are taken one after the other without the bookkeeping of a loop,
 * which for the keys and short strings of a message is the fastest way.
 * There is always a byte to read at s[i]: no NUL came before it.
 */
enum { SHORT = 32 };

JSON_INLINE size_t copy_plain(char *d, const char *s)
{
#define AT(i) if (special[(unsigned char)s[i]]) return i; d[i] = s[i];
    AT(0) AT(1) AT(2) AT(3) AT(4) AT(5) AT(6) AT(7)
    AT(8) AT(9) AT(10) AT(11) AT(12) AT(13) AT(14) AT(15)
    AT(16) AT(17) AT(18) AT(19) AT(20) AT(21) AT(22) AT(23)
    AT(24) AT(25) AT(26) AT(27) AT(28) AT(29) AT(30) AT(31)
#undef AT
    return SHORT;
}

/*
 * Write the NUL-terminated string `s` as a quoted string. When there is
 * room, a short plain string is copied while its end is looked for, in one
 * pass. Any other string goes to w_string() with its length.
 */
static void w_cstring(json_writer *w, const char *s)
{
    if (LIKELY(w->cap - w->len >= SHORT + 3)) {     /* two quotes and the NUL */
        char *d = w->buf + w->len;
        size_t i = copy_plain(d + 1, s);

        if (LIKELY(s[i] == '\0')) {
            d[0] = '"';
            d[i + 1] = '"';
            w->len += i + 2;
            return;
        }
    }
    w_string(w, s, strlen(s));
}

/*
 * Write a string that came from the parser. One that is marked plain is
 * valid UTF-8 and had nothing to unescape, so it has nothing to escape
 * either, and is copied as it is. This holds for a buffer parsed in place
 * as well, which its owner leaves alone until json_free().
 */
static void w_parsed_string(json_writer *w, const json_val *v)
{
    size_t n = len_of(v);
    char *d;

    if (!(v->tag & JSON_TAG_PLAIN) || (w->flags & JSON_WRITE_ESCAPE_UNICODE)) {
        w_string(w, v->u.str, n);
    } else if (w_reserve(w, n + 2)) {
        d = w->buf + w->len;
        d[0] = '"';
        memcpy(d + 1, v->u.str, n);
        d[n + 1] = '"';
        w->len += n + 2;
    }
}

static const char digit_pairs[] =   /* "00" to "99": two digits for one division */
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* The number of decimal digits of `n`. Where the compiler can count the
 * leading zero bits, this takes a multiplication and one look at a table;
 * elsewhere, a division for every four digits. */
JSON_INLINE unsigned count_digits(uint64_t n)
{
#ifdef COUNT_ZEROS
    static const uint64_t powers[] = {
        1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u, 10000000u, 100000000u, 1000000000u,
        10000000000u, 100000000000u, 1000000000000u, 10000000000000u, 100000000000000u,
        1000000000000000u, 10000000000000000u, 100000000000000000u, 1000000000000000000u,
        10000000000000000000u };
    /* log10(2) is about 1233 / 4096: this is the number of digits of the
     * smallest number with as many bits, and one comparison settles the rest */
    uint64_t x = n | 1;     /* 0 has one digit, and n | 1 never has more digits than n */
    unsigned t = (unsigned)(64 - __builtin_clzll(x)) * 1233 >> 12;

    return t + (x >= powers[t]);
#else
    unsigned d = 1;

    for (;;) {
        if (n < 10) return d;
        if (n < 100) return d + 1;
        if (n < 1000) return d + 2;
        if (n < 10000) return d + 3;
        n /= 10000;
        d += 4;
    }
#endif
}

/* Write the digits of `n` so that they end just before `end`, two at a
 * time. Once the number fits in 32 bits it is divided as one, which costs
 * less. */
JSON_INLINE void put_digits(char *end, uint64_t n)
{
    uint32_t m;

    while (n > UINT32_MAX) {
        end -= 2;
        memcpy(end, digit_pairs + n % 100 * 2, 2);
        n /= 100;
    }
    m = (uint32_t)n;
    while (m >= 100) {
        end -= 2;
        memcpy(end, digit_pairs + m % 100 * 2, 2);
        m /= 100;
    }
    if (m >= 10) {
        end -= 2;
        memcpy(end, digit_pairs + m * 2, 2);
    } else {
        *--end = (char)('0' + m);
    }
}

/* The digits are counted first, so that they are written where they belong:
 * there is no buffer in between, and no call to memcpy(). */
static void w_integer(json_writer *w, uint64_t n, bool neg)
{
    size_t len = count_digits(n) + (neg ? 1 : 0);
    char *p;

    if (!w_reserve(w, len))
        return;
    p = w->buf + w->len;
    if (neg)
        *p = '-';
    put_digits(p + len, n);
    w->len += len;
}

void json_writer_init_buf(json_writer *w, char *buf, size_t size, uint32_t flags)
{
    if (w != NULL) {
        w->buf = buf;
        w->cap = buf != NULL ? size : 0;
        w->fixed = true;
        w->flags = flags;
        json_writer_reset(w);
    }
}

void json_writer_init(json_writer *w, uint32_t flags)
{
    json_writer_init_buf(w, NULL, 0, flags);
    if (w != NULL)
        w->fixed = false;
}

void json_writer_clear(json_writer *w)
{
    if (w == NULL)
        return;
    if (w->fixed) {
        json_writer_reset(w);       /* nothing to free, and `buf` stays */
    } else {
        JSON_FREE(w->buf);
        json_writer_init(w, w->flags);
    }
}

void json_writer_reset(json_writer *w)
{
    if (w != NULL) {
        w->len = 0;
        w->err = JSON_OK;
        w->depth = 0;
        w->state[0] = 0;
    }
}

void json_begin_obj(json_writer *w)
{
    w_open(w, '{', ST_OBJ);
}

void json_end_obj(json_writer *w)
{
    w_close(w, '}', ST_OBJ);
}

void json_begin_arr(json_writer *w)
{
    w_open(w, '[', 0);
}

void json_end_arr(json_writer *w)
{
    w_close(w, ']', 0);
}

/* Called before a key: checks that a key may be written here and writes
 * the separator. */
static bool w_begin_key(json_writer *w, const char *key)
{
    uint8_t st;

    if (w == NULL || w->err != JSON_OK)
        return false;
    st = w->state[w->depth];
    if (!(st & ST_OBJ) || (st & ST_KEY) || key == NULL)
        return w_fail(w, JSON_ERR_USAGE);
    if (st & ST_ITEMS)
        w_putc(w, ',');
    w_newline(w, w->depth);
    return true;
}

static void w_end_key(json_writer *w)
{
    if (w->flags & JSON_WRITE_PRETTY)
        w_append(w, ": ", 2);
    else
        w_putc(w, ':');
    w->state[w->depth] |= ST_ITEMS | ST_KEY;
}

void json_put_keyn(json_writer *w, const char *key, size_t len)
{
    if (w_begin_key(w, key)) {
        w_string(w, key, len);
        w_end_key(w);
    }
}

void json_put_key(json_writer *w, const char *key)
{
    if (w_begin_key(w, key)) {
        w_cstring(w, key);
        w_end_key(w);
    }
}

/*
 * Begin a member of the open object for one of the json_add functions: the
 * comma, the key and the colon. The value is written right after, so the
 * state is left as it is after a value. A short key in compact output, which
 * is nearly every key, takes a single check for room.
 */
static bool w_member(json_writer *w, const char *key)
{
    uint8_t *st;

    if (UNLIKELY(w == NULL || w->err != JSON_OK))
        return false;
    st = &w->state[w->depth];
    if (UNLIKELY((*st & (ST_OBJ | ST_KEY)) != ST_OBJ || key == NULL))
        return w_fail(w, JSON_ERR_USAGE);
    if (LIKELY(!(w->flags & JSON_WRITE_PRETTY) && w->cap - w->len >= SHORT + 5)) {
        /* room for a comma, the key in quotes, the colon and the NUL */
        char *d = w->buf + w->len;
        size_t i;

        *d = ',';
        d += (*st & ST_ITEMS) != 0;     /* the comma stays only after another member */
        i = copy_plain(d + 1, key);
        if (LIKELY(key[i] == '\0')) {
            d[0] = '"';
            d[i + 1] = '"';
            d[i + 2] = ':';
            w->len = (size_t)(d - w->buf) + i + 3;
            *st |= ST_ITEMS;
            return true;
        }
    }
    if (*st & ST_ITEMS)
        w_putc(w, ',');
    *st |= ST_ITEMS;
    w_newline(w, w->depth);
    w_cstring(w, key);
    w_append(w, ": ", w->flags & JSON_WRITE_PRETTY ? 2 : 1);
    return w->err == JSON_OK;
}

void json_put_null(json_writer *w)
{
    if (w_begin_value(w))
        w_append(w, "null", 4);
}

void json_put_bool(json_writer *w, bool b)
{
    if (w_begin_value(w))
        w_append(w, b ? "true" : "false", b ? 4 : 5);
}

void json_put_int(json_writer *w, int64_t n)
{
    if (w_begin_value(w))
        w_integer(w, n < 0 ? 0 - (uint64_t)n : (uint64_t)n, n < 0);
}

void json_put_uint(json_writer *w, uint64_t n)
{
    if (w_begin_value(w))
        w_integer(w, n, false);
}

/*
 * Write the non-negative double `a` in plain notation with the fewest
 * digits that read back as `a`, if 53 bits of digits are enough.
 *
 * This looks for the smallest k such that a * 10^k is, to within rounding,
 * an integer m. Since m and 10^k are exact doubles, m / 10^k is correctly
 * rounded, which is what a parser computes for the text "m e-k". So when
 * the division gives back `a`, the text is proven right.
 *
 * The search starts at eight places when `a` is below 10^7 and not whole,
 * which finds most decimals met in practice at the first try. Nothing is
 * missed: if fewer places are enough, m * 10^k has at most 15 digits at
 * k = 8, where the product still rounds to the same digits followed by
 * zeros. The zeros are dropped afterwards.
 */
static bool w_real_plain(json_writer *w, double a, bool neg)
{
    char tmp[48];
    char *end = tmp + sizeof(tmp);
    char *p = end;
    uint64_t m = 0;
    int k, i;

    for (k = a < 1e7 && a != (double)(uint64_t)a ? 8 : 0; ; k++) {
        double t;

        if (k > 22 || (t = a * powers_of_ten[k]) >= EXACT_INT_MAX)
            return false;
        m = (uint64_t)t;
        if (t - (double)m >= 0.5)
            m++;
        if ((double)m / powers_of_ten[k] == a)
            break;
    }
    for (; k > 0 && m % 10 == 0; k--)
        m /= 10;

    /* the digits of m, with a point before the last k of them */
    if (k == 0)
        *--p = '0';     /* keep it a real when read back: "12.0" */
    for (i = 0; i <= k || m > 0; i++) {
        if (i == k)
            *--p = '.';
        *--p = (char)('0' + m % 10);
        m /= 10;
    }
    if (neg)
        *--p = '-';
    w_append(w, p, (size_t)(end - p));
    return true;
}

static void w_real(json_writer *w, double d)
{
    char tmp[64];
    const char *point;
    char *p;
    double a = d < 0 ? -d : d;
    int prec = 15;

    if (!is_finite(d)) {
        w_fail(w, JSON_ERR_NUMBER);
        return;
    }
    if (EXACT_MATH && (a == 0 || (a >= 1e-5 && a < EXACT_INT_MAX))) {
        if (w_real_plain(w, a, signbit(d) != 0))
            return;
        prec = 16;      /* 15 digits would have been found above */
    }
    /* 17 digits always round-trip. Fewer usually do, and read better. */
    for (; prec <= 17; prec++) {
        snprintf(tmp, sizeof(tmp), "%.*g", prec, d);
        if (prec == 17 || strtod(tmp, NULL) == d)
            break;
    }
    /* snprintf() follows the locale: its decimal point becomes a '.', and
     * what came after it moves up when the point was more than one byte. */
    point = localeconv()->decimal_point;
    p = *point != '\0' ? strstr(tmp, point) : NULL;
    if (p != NULL) {
        *p = '.';
        memmove(p + 1, p + strlen(point), strlen(p + strlen(point)) + 1);
    }
    if (strpbrk(tmp, ".e") == NULL)
        strcat(tmp, ".0");      /* keep it a real when read back */
    w_append(w, tmp, strlen(tmp));
}

void json_put_real(json_writer *w, double d)
{
    if (w_begin_value(w))
        w_real(w, d);
}

void json_put_strn(json_writer *w, const char *s, size_t len)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_string(w, s, len);
}

void json_put_str(json_writer *w, const char *s)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_cstring(w, s);
}

void json_put_raw(json_writer *w, const char *s, size_t len)
{
    if (!w_begin_value(w))
        return;
    if (s == NULL || len == 0)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_append(w, s, len);
}

static void w_tree(json_writer *w, const json_val *v);

/*
 * The `n` children of a container as compact text, keys counted. Most
 * members are a key that needs no escaping and a value that is short or of
 * a known length: for those the room is asked for once, and comma, key,
 * colon and value are written one after the other. The room asked for is
 * more than a member takes, so near the end of a buffer that cannot grow
 * the member is written piece by piece: what fits exactly still fits.
 */
static void w_kids_compact(json_writer *w, const json_val *kids, size_t n, bool obj)
{
    size_t i;

    for (i = 0; i < n && w->err == JSON_OK; i++) {
        const json_val *key = obj ? &kids[i++] : NULL, *v = &kids[i];
        bool str = (v->tag & (7 | JSON_TAG_PLAIN)) == (JSON_TYPE_STR | JSON_TAG_PLAIN);
        bool whole = key == NULL || (key->tag & JSON_TAG_PLAIN);
        /* A comma, the quotes of the key, a colon and the longest integer
         * are 24 bytes. A string takes its length and two quotes instead. */
        size_t room = 24 + (key != NULL ? len_of(key) : 0) + (str ? len_of(v) : 0);
        size_t len;
        uint64_t m;
        char *d;

        if (whole && room >= w->cap - w->len) {
            if (w->fixed)
                whole = false;
            else if (!w_grow(w, room))
                return;
        }
        if (!whole) {
            if (i > (size_t)obj)
                w_putc(w, ',');
            if (key != NULL) {
                w_parsed_string(w, key);
                w_putc(w, ':');
            }
            w_tree(w, v);
            continue;
        }
        d = w->buf + w->len;
        *d = ',';
        d += i > (size_t)obj;
        if (key != NULL) {
            len = len_of(key);
            *d++ = '"';
            memcpy(d, key->u.str, len);
            d += len;
            *d++ = '"';
            *d++ = ':';
        }
        if (str) {
            len = len_of(v);
            *d++ = '"';
            memcpy(d, v->u.str, len);
            d += len;
            *d++ = '"';
        } else if (kind_of(v) == JSON_KIND_UINT || kind_of(v) == JSON_KIND_SINT) {
            m = v->u.u;
            if (kind_of(v) == JSON_KIND_SINT) {
                *d++ = '-';
                m = 0 - (uint64_t)v->u.i;
            }
            len = count_digits(m);
            put_digits(d + len, m);
            d += len;
        } else if (json_get_type(v) == JSON_TYPE_NULL) {
            memcpy(d, "null", 4);
            d += 4;
        } else if (json_get_type(v) == JSON_TYPE_BOOL) {
            len = v->u.u ? 4 : 5;
            memcpy(d, v->u.u ? "true" : "false", len);
            d += len;
        } else {
            /* a container, a real, or a string to look at: after the key */
            w->len = (size_t)(d - w->buf);
            w_tree(w, v);
            continue;
        }
        w->len = (size_t)(d - w->buf);
    }
}

/*
 * Write `v` with everything under it. The caller has placed the value.
 * What is inside a parsed value is in order by construction, so its commas
 * and colons are written here, without the state that guards the calls of
 * a program.
 */
static void w_tree(json_writer *w, const json_val *v)
{
    bool obj = json_get_type(v) == JSON_TYPE_OBJ;
    size_t n, i;

    switch (json_get_type(v)) {
    case JSON_TYPE_NULL:
        w_append(w, "null", 4);
        return;
    case JSON_TYPE_BOOL:
        w_append(w, v->u.u ? "true" : "false", v->u.u ? 4 : 5);
        return;
    case JSON_TYPE_NUM:
        if (kind_of(v) == JSON_KIND_SINT)
            w_integer(w, 0 - (uint64_t)v->u.i, true);
        else if (kind_of(v) == JSON_KIND_UINT)
            w_integer(w, v->u.u, false);
        else if (kind_of(v) == JSON_KIND_REAL)
            w_real(w, v->u.d);
        else
            w_append(w, v->u.str, len_of(v));
        return;
    case JSON_TYPE_STR:
        w_parsed_string(w, v);
        return;
    default:
        break;
    }

    if (w->depth == JSON_MAX_DEPTH) {
        w_fail(w, JSON_ERR_DEPTH);
        return;
    }
    w_putc(w, obj ? '{' : '[');
    w->depth++;
    n = obj ? 2 * len_of(v) : len_of(v);    /* children; none means no pointer to them */
    if (n > 0 && !(w->flags & (JSON_WRITE_PRETTY | JSON_WRITE_ESCAPE_UNICODE))) {
        w_kids_compact(w, v->u.kids, n, obj);
        n = 0;
    }
    for (i = 0; i < n && w->err == JSON_OK; i++) {
        if (i > 0)
            w_putc(w, ',');
        w_newline(w, w->depth);
        if (obj) {
            w_parsed_string(w, &v->u.kids[i++]);
            if (w->flags & JSON_WRITE_PRETTY)
                w_append(w, ": ", 2);
            else
                w_putc(w, ':');
        }
        w_tree(w, &v->u.kids[i]);
    }
    w->depth--;
    if (w->err != JSON_OK)
        return;
    if (len_of(v) > 0)
        w_newline(w, w->depth);
    w_putc(w, obj ? '}' : ']');
}

void json_put_val(json_writer *w, const json_val *v)
{
    if (w_begin_value(w))
        w_tree(w, v);
}

/* A member in one call does what json_put_key() and the function for the
 * value do, with the state looked at once: see w_member(). */
void json_add_null(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_append(w, "null", 4);
}

void json_add_bool(json_writer *w, const char *key, bool b)
{
    if (w_member(w, key))
        w_append(w, b ? "true" : "false", b ? 4 : 5);
}

void json_add_int(json_writer *w, const char *key, int64_t n)
{
    if (w_member(w, key))
        w_integer(w, n < 0 ? 0 - (uint64_t)n : (uint64_t)n, n < 0);
}

void json_add_uint(json_writer *w, const char *key, uint64_t n)
{
    if (w_member(w, key))
        w_integer(w, n, false);
}

void json_add_real(json_writer *w, const char *key, double d)
{
    if (w_member(w, key))
        w_real(w, d);
}

void json_add_str(json_writer *w, const char *key, const char *s)
{
    if (!w_member(w, key))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_cstring(w, s);
}

void json_add_strn(json_writer *w, const char *key, const char *s, size_t len)
{
    if (!w_member(w, key))
        return;
    if (s == NULL)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_string(w, s, len);
}

void json_add_raw(json_writer *w, const char *key, const char *s, size_t len)
{
    if (!w_member(w, key))
        return;
    if (s == NULL || len == 0)
        w_fail(w, JSON_ERR_USAGE);
    else
        w_append(w, s, len);
}

void json_add_val(json_writer *w, const char *key, const json_val *v)
{
    if (w_member(w, key))
        w_tree(w, v);
}

void json_add_obj(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_push(w, '{', ST_OBJ);
}

void json_add_arr(json_writer *w, const char *key)
{
    if (w_member(w, key))
        w_push(w, '[', 0);
}

const char *json_writer_data(json_writer *w, size_t *len)
{
    if (w == NULL)
        return NULL;
    if (w->depth != 0 || !(w->state[0] & ST_ITEMS))
        w_fail(w, JSON_ERR_USAGE);      /* nothing written, or a container is open */
    if (w->err != JSON_OK)
        return NULL;
    w->buf[w->len] = '\0';
    if (len != NULL)
        *len = w->len;
    return w->buf;
}

int json_writer_error(const json_writer *w)
{
    return w != NULL ? w->err : JSON_ERR_USAGE;
}

int json_writer_to_file(json_writer *w, const char *path)
{
    size_t len;
    const char *text = json_writer_data(w, &len);
    FILE *fp;
    int saved;

    if (text == NULL || path == NULL)
        return -1;
    fp = fopen(path, "wb");
    if (fp == NULL)
        return -1;
    if (fwrite(text, 1, len, fp) != len) {
        saved = errno;      /* the caller may look at it, and fclose() may change it */
        fclose(fp);
        errno = saved;
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}
