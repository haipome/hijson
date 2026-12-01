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

/* Keeps a rarely used path out of the function that calls it, so that the
 * common path stays short. Without it the code is the same, only slower. */
#if defined(__GNUC__)
#define JSON_NOINLINE __attribute__((noinline))
#else
#define JSON_NOINLINE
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
 * What json_parse() returns is the `root` member of one of these. A text
 * that belongs to the library follows the structure in the same allocation.
 */
typedef struct json_doc {
    json_val    root;       /* must stay first, json_free() casts it back */
    json_block *blocks;
} json_doc;

static void free_blocks(json_block *b)
{
    while (b != NULL) {
        json_block *next = b->next;
        JSON_FREE(b);
        b = next;
    }
}

static unsigned kind_of(const json_val *v)
{
    return (unsigned)(v->tag & JSON_TAG_KIND);
}

static size_t len_of(const json_val *v)
{
    return (size_t)(v->tag >> JSON_TAG_LEN_SHIFT);
}

static uint64_t make_tag(unsigned kind, size_t len)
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
static inline bool word_has_special(uint64_t w)
{
    const uint64_t ones = 0x0101010101010101ull, high = 0x8080808080808080ull;
    uint64_t quote = w ^ 0x2222222222222222ull;     /* a zero byte where a '"' was */
    uint64_t slash = w ^ 0x5c5c5c5c5c5c5c5cull;

    return ((w | ((w & ~high) - 0x2020202020202020ull) |
             ((quote - ones) & ~quote) | ((slash - ones) & ~slash)) & high) != 0;
}

static bool is_digit(char c)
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
 * A recursive descent parser. The text is modified in place: strings are
 * unescaped and NUL-terminated where they stand, so a string value is just
 * a pointer into the text.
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
 * --------------------------------------------------------------------- */

typedef struct parser {
    char       *cur;
    char       *end;
    char       *begin;
    char       *line_start;
    size_t      line;
    uint32_t    flags;
    int         depth;
    char       *term;       /* where the NUL of the last raw number belongs */
    json_val   *stack;
    json_val   *stack_first;    /* where the stack started, not to be freed */
    size_t      stack_len;
    size_t      stack_cap;
    json_block *block;      /* the block being filled, head of the list */
    size_t      block_len;  /* values used in it */
    size_t      block_cap;  /* size of the last block of regular size */
    int         code;
    const char *msg;
} parser;

static bool parse_value(parser *ps, json_val *out);

/* Record an error at the current position. Always returns false. */
static bool fail(parser *ps, int code, const char *msg)
{
    ps->code = code;
    ps->msg = msg;
    return false;
}

static bool fail_at(parser *ps, char *pos, int code, const char *msg)
{
    ps->cur = pos;
    return fail(ps, code, msg);
}

/* Fail because the current character is not what the grammar wants. */
static bool fail_unexpected(parser *ps, const char *msg)
{
    if (ps->cur == ps->end)
        msg = "unexpected end of input";
    return fail(ps, JSON_ERR_SYNTAX, msg);
}

/* The current character. At the end of input it is the terminating NUL. */
static char peek(const parser *ps)
{
    return *ps->cur;
}

static void skip_ws_slow(parser *ps)
{
    char *p = ps->cur;

    for (;;) {
        while (ps->end - p >= 8 && memcmp(p, "        ", 8) == 0)
            p += 8;     /* indentation */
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
    ps->cur = p;
}

/* Skip whitespace. Most calls find none, or the one space that many texts
 * have after a ':' and a ',', and those are kept short. */
static inline void skip_ws(parser *ps)
{
    if (*ps->cur == ' ')
        ps->cur++;
    if ((unsigned char)*ps->cur <= ' ')
        skip_ws_slow(ps);
}

/* The stack starts in a buffer of doc_parse() and moves to the heap when
 * that is full. */
static bool grow_stack(parser *ps)
{
    size_t cap = ps->stack_cap * 2;
    json_val *p = NULL;

    if (cap <= SIZE_MAX / sizeof(json_val))     /* the size in bytes fits */
        p = JSON_MALLOC(cap * sizeof(json_val));
    if (p == NULL)
        return fail(ps, JSON_ERR_NOMEM, "out of memory");
    memcpy(p, ps->stack, ps->stack_len * sizeof(json_val));
    if (ps->stack != ps->stack_first)
        JSON_FREE(ps->stack);
    ps->stack = p;
    ps->stack_cap = cap;
    return true;
}

static inline bool push(parser *ps, const json_val *v)
{
    if (ps->stack_len == ps->stack_cap && !grow_stack(ps))
        return false;
    ps->stack[ps->stack_len++] = *v;
    return true;
}

/*
 * Room for `n` values that stay together. The first block takes 1 KB with
 * its header, which is small enough for the per-thread cache of glibc's
 * malloc(), and each new block is twice as large as the last one. A
 * container too large even for that gets a block of its own size, which
 * does not count in the doubling.
 */
static json_val *alloc_vals(parser *ps, size_t n)
{
    enum { FIRST = (1024 - sizeof(json_block)) / sizeof(json_val) };
    json_block *b = ps->block;
    json_val *vals;

    if (b == NULL || b->cap - ps->block_len < n) {
        size_t cap = ps->block_cap ? ps->block_cap * 2 : FIRST;

        if (n > cap)
            cap = n;
        else
            ps->block_cap = cap;
        b = NULL;
        if (cap <= (SIZE_MAX - sizeof(*b)) / sizeof(json_val))
            b = JSON_MALLOC(sizeof(*b) + cap * sizeof(json_val));
        if (b == NULL) {
            fail(ps, JSON_ERR_NOMEM, "out of memory");
            return NULL;
        }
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

static bool parse_literal(parser *ps, const char *word, unsigned kind, bool value,
                          json_val *out)
{
    size_t n = strlen(word);

    if ((size_t)(ps->end - ps->cur) < n || memcmp(ps->cur, word, n) != 0)
        return fail(ps, JSON_ERR_SYNTAX, "invalid literal");
    ps->cur += n;
    out->tag = kind;
    out->u.u = value;
    return true;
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

/*
 * Decode the escape sequence at `p` (which points to the backslash) to
 * `*dst` and advance `*dst`. Returns the position after the sequence, or
 * NULL on error. The output is never longer than the input.
 */
static char *parse_escape(parser *ps, char *p, char **dst)
{
    char *d = *dst;
    uint32_t cp, lo;

    if (ps->end - p < 2) {
        fail_at(ps, ps->end, JSON_ERR_SYNTAX, "unterminated string");
        return NULL;
    }
    switch (p[1]) {
    case '"':  *d++ = '"';  break;
    case '\\': *d++ = '\\'; break;
    case '/':  *d++ = '/';  break;
    case 'b':  *d++ = '\b'; break;
    case 'f':  *d++ = '\f'; break;
    case 'n':  *d++ = '\n'; break;
    case 'r':  *d++ = '\r'; break;
    case 't':  *d++ = '\t'; break;
    case 'u':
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
        *dst = d + utf8_encode(d, cp);
        return p + 6;
    default:
        fail_at(ps, p, JSON_ERR_SYNTAX, "invalid escape");
        return NULL;
    }
    *dst = d;
    return p + 2;
}

/* The general case: `p` is at the first byte that is not plain. */
JSON_NOINLINE
static bool parse_string_slow(parser *ps, char *start, char *p, json_val *out)
{
    char *d = NULL;     /* write position, set by the first escape */

    for (;;) {
        char *run = p;  /* a stretch of text that is kept as it is */
        int n;

        /* Plain ASCII and whole characters outside ASCII belong to the
         * stretch. It ends at a quote, a backslash or a byte that is wrong. */
        for (;;) {
            while (!special[(unsigned char)*p])
                p++;
            if ((unsigned char)*p < 0x80)
                break;
            do {
                n = utf8_decode(p, ps->end, NULL);
                if (n == 0)
                    return fail_at(ps, p, JSON_ERR_UTF8, "invalid UTF-8");
                p += n;
            } while ((unsigned char)*p >= 0x80);
        }
        if (d != NULL) {
            memmove(d, run, (size_t)(p - run));
            d += p - run;
        }

        if (*p == '"')
            break;
        if (p == ps->end)
            return fail_at(ps, p, JSON_ERR_SYNTAX, "unterminated string");
        if (*p != '\\')
            return fail_at(ps, p, JSON_ERR_SYNTAX, "control character in string");
        if (d == NULL)
            d = p;
        p = parse_escape(ps, p, &d);
        if (p == NULL)
            return false;
    }

    if (d == NULL) {
        d = p;
        out->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(d - start));
    } else {
        out->tag = make_tag(JSON_TYPE_STR, (size_t)(d - start));
    }
    *d = '\0';      /* overwrites the closing quote or something before it */
    out->u.str = start;
    ps->cur = p + 1;
    return true;
}

static bool parse_string(parser *ps, json_val *out)
{
    char *start = ps->cur + 1;      /* skip the opening quote */
    char *p = start;

    /* Most strings are plain ASCII up to the closing quote. */
    while (!special[(unsigned char)*p])
        p++;
    if (*p != '"')
        return parse_string_slow(ps, start, p, out);
    *p = '\0';
    out->tag = make_tag(JSON_TYPE_STR | JSON_TAG_PLAIN, (size_t)(p - start));
    out->u.str = start;
    ps->cur = p + 1;
    return true;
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
            return fail(ps, JSON_ERR_NOMEM, "out of memory");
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

static bool parse_number(parser *ps, json_val *out)
{
    char *start = ps->cur;
    char *p = start;
    char *digits;           /* the first digit */
    char *frac = NULL;      /* the first digit after the point */
    bool neg = false;
    bool integer = true;
    bool exact = true;      /* `mant` and `scale` say all there is to the number */
    uint64_t mant = 0;
    size_t ndigits;
    long scale = 0;         /* the number is mant * 10^scale */
    double d;

    if (*p == '-') {
        neg = true;
        p++;
    }
    digits = p;
    if (!is_digit(*p))
        return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
    if (*p == '0') {
        p++;
        if (is_digit(*p))
            return fail_at(ps, p, JSON_ERR_SYNTAX, "leading zero in number");
    } else {
        for (; is_digit(*p); p++)
            mant = mant * 10 + (unsigned)(*p - '0');
    }
    ndigits = (size_t)(p - digits);
    if (*p == '.') {
        integer = false;
        frac = ++p;
        if (!is_digit(*p))
            return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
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
            return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
        for (; is_digit(*p); p++) {
            if (exp < 100000)
                exp = exp * 10 + (*p - '0');
            else
                exact = false;  /* the same for an exponent this long */
        }
        scale += exp_neg ? -exp : exp;
    }

    ps->cur = p;

    if (ps->flags & JSON_PARSE_NUM_RAW) {
        out->tag = make_tag(JSON_KIND_RAW, (size_t)(p - start));
        out->u.str = start;
        ps->term = p;
        return true;
    }

    if (integer && exact) {
        if (!neg || mant == 0) {
            out->tag = JSON_KIND_UINT;
            out->u.u = mant;
            return true;
        }
        if (mant <= (uint64_t)INT64_MAX + 1) {
            out->tag = JSON_KIND_SINT;
            out->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            return true;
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
            return false;
        if (!is_finite(d))
            return fail_at(ps, start, JSON_ERR_NUMBER, "number out of range");
    }
    out->tag = JSON_KIND_REAL;
    out->u.d = d;
    return true;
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

/* Kept out of json_obj_getn(), whose short path is the one for small objects. */
JSON_NOINLINE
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

/* Move the children pushed since `base` to a block and build the container.
 * A large object gets room for its index behind them. */
static bool close_container(parser *ps, size_t base, json_type type, json_val *out)
{
    size_t n = ps->stack_len - base;
    size_t pairs = type == JSON_TYPE_OBJ ? n / 2 : 0;
    size_t room = 0;        /* values taken by the index */
    json_val *kids = NULL;
    unsigned mark = 0;

    if (pairs > JSON_INDEX_MIN && pairs <= INDEX_MAX)
        room = ((index_slots(pairs) + 1) * sizeof(uint32_t) + sizeof(json_val) - 1) / sizeof(json_val);
    if (n > 0) {
        kids = alloc_vals(ps, n + room);
        if (kids == NULL)
            return false;
        memcpy(kids, ps->stack + base, n * sizeof(json_val));
        if (room > 0 && index_build(kids, pairs))
            mark = JSON_TAG_INDEX;
    }
    out->tag = make_tag((unsigned)type | mark, type == JSON_TYPE_OBJ ? pairs : n);
    out->u.kids = kids;
    ps->stack_len = base;
    ps->depth--;
    return true;
}

/* A value inside a container. Most are strings, which skip the switch. */
static inline bool parse_item(parser *ps, json_val *out)
{
    return peek(ps) == '"' ? parse_string(ps, out) : parse_value(ps, out);
}

static bool parse_array(parser *ps, json_val *out)
{
    size_t base = ps->stack_len;
    json_val v;
    char c;

    if (++ps->depth > JSON_MAX_DEPTH)
        return fail(ps, JSON_ERR_DEPTH, "nesting too deep");
    ps->cur++;      /* '[' */
    skip_ws(ps);
    if (peek(ps) == ']') {
        ps->cur++;
        return close_container(ps, base, JSON_TYPE_ARR, out);
    }
    for (;;) {
        if (!parse_item(ps, &v) || !push(ps, &v))
            return false;
        skip_ws(ps);
        c = peek(ps);
        if (c != ',' && c != ']')
            return fail_unexpected(ps, "expected ',' or ']'");
        ps->cur++;
        terminate_raw(ps);
        if (c == ']')
            break;
        skip_ws(ps);
    }
    return close_container(ps, base, JSON_TYPE_ARR, out);
}

static bool parse_object(parser *ps, json_val *out)
{
    size_t base = ps->stack_len;
    json_val v;
    char c;

    if (++ps->depth > JSON_MAX_DEPTH)
        return fail(ps, JSON_ERR_DEPTH, "nesting too deep");
    ps->cur++;      /* '{' */
    skip_ws(ps);
    if (peek(ps) == '}') {
        ps->cur++;
        return close_container(ps, base, JSON_TYPE_OBJ, out);
    }
    for (;;) {
        if (peek(ps) != '"')
            return fail_unexpected(ps, "expected a string key");
        if (!parse_string(ps, &v) || !push(ps, &v))
            return false;
        skip_ws(ps);
        if (peek(ps) != ':')
            return fail_unexpected(ps, "expected ':'");
        ps->cur++;
        skip_ws(ps);
        if (!parse_item(ps, &v) || !push(ps, &v))
            return false;
        skip_ws(ps);
        c = peek(ps);
        if (c != ',' && c != '}')
            return fail_unexpected(ps, "expected ',' or '}'");
        ps->cur++;
        terminate_raw(ps);
        if (c == '}')
            break;
        skip_ws(ps);
    }
    return close_container(ps, base, JSON_TYPE_OBJ, out);
}

static bool parse_value(parser *ps, json_val *out)
{
    switch (peek(ps)) {
    case '{':
        return parse_object(ps, out);
    case '[':
        return parse_array(ps, out);
    case '"':
        return parse_string(ps, out);
    case 't':
        return parse_literal(ps, "true", JSON_TYPE_BOOL, true, out);
    case 'f':
        return parse_literal(ps, "false", JSON_TYPE_BOOL, false, out);
    case 'n':
        return parse_literal(ps, "null", JSON_TYPE_NULL, false, out);
    case '-': case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8': case '9':
        return parse_number(ps, out);
    default:
        return fail_unexpected(ps, "unexpected character");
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
 * be NUL. `doc` was allocated by the caller and is freed here on failure.
 */
static json_val *doc_parse(json_doc *doc, char *text, size_t len, uint32_t flags, json_err *err)
{
    parser ps;
    json_val first[64];     /* enough for most texts, and not on the heap */
    bool ok;

    memset(&ps, 0, sizeof(ps));
    ps.stack = ps.stack_first = first;
    ps.stack_cap = sizeof(first) / sizeof(first[0]);
    ps.cur = ps.begin = ps.line_start = text;
    ps.end = text + len;
    ps.line = 1;
    ps.flags = flags;

    skip_ws(&ps);
    ok = parse_value(&ps, &doc->root);
    if (ok) {
        skip_ws(&ps);
        if (ps.cur != ps.end)
            ok = fail(&ps, JSON_ERR_SYNTAX, "unexpected content after the value");
    }

    if (ps.stack != first)
        JSON_FREE(ps.stack);
    if (!ok) {
        set_err(err, ps.code, ps.msg, (size_t)(ps.cur - ps.begin), ps.line,
                (size_t)(ps.cur - ps.line_start) + 1);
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
    char *text;

    if (data == NULL && len > 0) {
        set_err(err, JSON_ERR_USAGE, "the text is NULL", 0, 0, 0);
        return NULL;
    }
    if (len < SIZE_MAX - sizeof(*doc))
        doc = JSON_MALLOC(sizeof(*doc) + len + 1);
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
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
    doc = JSON_MALLOC(sizeof(*doc));
    if (doc == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    return doc_parse(doc, data, len, flags, err);
}

json_val *json_parse_file(const char *path, uint32_t flags, json_err *err)
{
    FILE *fp = path != NULL ? fopen(path, "rb") : NULL;
    json_doc *doc = NULL;   /* the text is read to just after it */
    json_doc *trimmed;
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
    /* The buffer grew by doubling. Give back what the file did not fill; if
     * that cannot be done, the larger buffer serves as well. */
    trimmed = JSON_REALLOC(doc, sizeof(*doc) + len + 1);
    if (trimmed != NULL)
        doc = trimmed;
    text = (char *)(doc + 1);
    text[len] = '\0';
    return doc_parse(doc, text, len, flags, err);

fail:
    saved = errno;      /* the caller may look at it, and fclose() may change it */
    JSON_FREE(doc);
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
 * All but this one are inline in hijson.h.
 * --------------------------------------------------------------------- */

const json_val *json_obj_getn(const json_val *obj, const char *key, size_t len)
{
    size_t n = json_obj_size(obj);
    const json_val *kv;
    size_t i;

    if (key == NULL)
        return NULL;
    if (n > 0 && (obj->tag & JSON_TAG_INDEX))
        return index_find(obj->u.kids, n, key, len);
    for (i = 0, kv = n ? obj->u.kids : NULL; i < n; i++, kv += 2) {
        if (len_of(kv) != len)
            continue;
        /* Keys of one length are common, as in "bid_1" to "bid_9". Their two
         * ends tell most of them apart without a call to memcmp(). */
        if (len == 0 || (kv->u.str[0] == key[0] && kv->u.str[len - 1] == key[len - 1] &&
                         memcmp(kv->u.str, key, len) == 0))
            return kv + 1;
    }
    return NULL;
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

/* In pretty mode, start a new line indented for `depth`. */
static void w_newline(json_writer *w, int depth)
{
    size_t n = 1 + 4 * (size_t)depth;

    if ((w->flags & JSON_WRITE_PRETTY) && w_reserve(w, n)) {
        w->buf[w->len] = '\n';
        memset(w->buf + w->len + 1, ' ', n - 1);
        w->len += n;
    }
}

/* Called before every value: checks that a value may be written here and
 * writes the separator. */
static bool w_begin_value(json_writer *w)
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

static void w_open(json_writer *w, char bracket, uint8_t state)
{
    if (!w_begin_value(w))
        return;
    if (w->depth == JSON_MAX_DEPTH) {
        w_fail(w, JSON_ERR_DEPTH);
        return;
    }
    w_putc(w, bracket);
    w->state[++w->depth] = state;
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
            k = utf8_decode(p, end, &cp);
            if (k == 0) {
                w_fail(w, JSON_ERR_UTF8);
                return;
            }
            if (!(w->flags & JSON_WRITE_ESCAPE_UNICODE)) {
                p += k;     /* stays part of the run */
                continue;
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
 * Write the NUL-terminated string `s` as a quoted string. When there is
 * room, a short plain string is copied while its end is looked for, in one
 * pass. Any other string goes to w_string() with its length.
 */
static void w_cstring(json_writer *w, const char *s)
{
    enum { SHORT = 32 };
    size_t i;
    char *d;

    if (w->cap - w->len >= SHORT + 3) {     /* two quotes and the NUL */
        d = w->buf + w->len + 1;
        for (i = 0; i < SHORT && !special[(unsigned char)s[i]]; i++)
            d[i] = s[i];
        if (s[i] == '\0') {         /* no NUL before s[i], so s[i] is there to read */
            d[-1] = '"';
            d[i] = '"';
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

static void w_integer(json_writer *w, uint64_t n, bool neg)
{
    static const char pairs[] =     /* "00" to "99": two digits for one division */
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char tmp[24];
    char *end = tmp + sizeof(tmp);
    char *p = end;

    for (; n >= 100; n /= 100) {
        *--p = pairs[n % 100 * 2 + 1];
        *--p = pairs[n % 100 * 2];
    }
    if (n >= 10)
        *--p = pairs[n * 2 + 1];
    *--p = n >= 10 ? pairs[n * 2] : (char)('0' + n);
    if (neg)
        *--p = '-';
    w_append(w, p, (size_t)(end - p));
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

void json_add_null(json_writer *w, const char *key)
{
    json_put_key(w, key);
    json_put_null(w);
}

void json_add_bool(json_writer *w, const char *key, bool b)
{
    json_put_key(w, key);
    json_put_bool(w, b);
}

void json_add_int(json_writer *w, const char *key, int64_t n)
{
    json_put_key(w, key);
    json_put_int(w, n);
}

void json_add_uint(json_writer *w, const char *key, uint64_t n)
{
    json_put_key(w, key);
    json_put_uint(w, n);
}

void json_add_real(json_writer *w, const char *key, double d)
{
    json_put_key(w, key);
    json_put_real(w, d);
}

void json_add_str(json_writer *w, const char *key, const char *s)
{
    json_put_key(w, key);
    json_put_str(w, s);
}

void json_add_strn(json_writer *w, const char *key, const char *s, size_t len)
{
    json_put_key(w, key);
    json_put_strn(w, s, len);
}

void json_add_raw(json_writer *w, const char *key, const char *s, size_t len)
{
    json_put_key(w, key);
    json_put_raw(w, s, len);
}

void json_add_val(json_writer *w, const char *key, const json_val *v)
{
    json_put_key(w, key);
    json_put_val(w, v);
}

void json_add_obj(json_writer *w, const char *key)
{
    json_put_key(w, key);
    json_begin_obj(w);
}

void json_add_arr(json_writer *w, const char *key)
{
    json_put_key(w, key);
    json_begin_arr(w);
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
