/*
 * hijson - a small, clean JSON library for C.
 * See hijson.h for the API.
 */

#include "hijson.h"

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

/* ------------------------------------------------------------------------
 * Values
 *
 * A value is 16 bytes: a tag and a payload. The tag keeps the json_type in
 * bits 0-2, the kind of number in bits 3-4, the mark of a root in bit 5,
 * and a length in bits 8-63: string bytes, array items or object pairs.
 *
 * The children of a container are stored contiguously. An array of n items
 * has n children, an object of n pairs has 2n: key, value, key, value ...
 * --------------------------------------------------------------------- */

#define TYPE_MASK   0x07
#define KIND_MASK   0x1f
#define ROOT_FLAG   0x20
#define LEN_SHIFT   8

#define KIND_SINT   (JSON_TYPE_NUM | 0 << 3)    /* negative integer, in u.i */
#define KIND_UINT   (JSON_TYPE_NUM | 1 << 3)    /* non-negative integer, in u.u */
#define KIND_REAL   (JSON_TYPE_NUM | 2 << 3)    /* double, in u.d */
#define KIND_RAW    (JSON_TYPE_NUM | 3 << 3)    /* unconverted text, in u.str */

struct json_val {
    uint64_t tag;
    union {
        int64_t         i;
        uint64_t        u;      /* also holds a bool */
        double          d;
        const char     *str;
        const json_val *kids;
        size_t          ofs;    /* index of the first child, while parsing */
    } u;
};

/* What json_parse() returns is the `root` member of one of these. */
typedef struct json_doc {
    json_val  root;     /* must stay first, json_free() casts it back */
    json_val *vals;     /* the children of every container */
    char     *text;     /* owned text the strings point into, or NULL */
} json_doc;

static json_type type_of(const json_val *v)
{
    return (json_type)(v->tag & TYPE_MASK);
}

static unsigned kind_of(const json_val *v)
{
    return (unsigned)(v->tag & KIND_MASK);
}

static size_t len_of(const json_val *v)
{
    return (size_t)(v->tag >> LEN_SHIFT);
}

static uint64_t make_tag(unsigned kind, size_t len)
{
    return kind | (uint64_t)len << LEN_SHIFT;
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
 * Decode the multi-byte UTF-8 sequence at `s`. Returns its length (2 to 4)
 * and stores the code point in `cp` unless it is NULL. Returns 0 if the
 * sequence is truncated, overlong, a surrogate or above U+10FFFF.
 */
static int utf8_decode(const char *s, const char *end, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    uint32_t c = p[0];
    int i, n;

    if (c < 0xc2)
        return 0;
    else if (c < 0xe0)
        n = 2, c &= 0x1f;
    else if (c < 0xf0)
        n = 3, c &= 0x0f;
    else if (c < 0xf5)
        n = 4, c &= 0x07;
    else
        return 0;

    if (end - s < n)
        return 0;
    for (i = 1; i < n; i++) {
        if ((p[i] & 0xc0) != 0x80)
            return 0;
        c = c << 6 | (p[i] & 0x3f);
    }
    if ((n == 3 && c < 0x800) || (n == 4 && c < 0x10000) || c > 0x10ffff ||
        (c >= 0xd800 && c <= 0xdfff))
        return 0;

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
 * Finished values are pushed on a stack. When a container closes, its
 * children are moved from the stack to the arena, where they stay together.
 * Both arrays may be reallocated while parsing, so a container refers to
 * its children by index until the end, see doc_new().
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
    size_t      stack_len;
    size_t      stack_cap;
    json_val   *arena;
    size_t      arena_len;
    size_t      arena_cap;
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

/* The current character, or 0 at the end of input. */
static char peek(const parser *ps)
{
    return ps->cur < ps->end ? *ps->cur : '\0';
}

static void skip_ws_slow(parser *ps)
{
    char *p = ps->cur;
    char *end = ps->end;

    for (;;) {
        while (end - p >= 8 && memcmp(p, "        ", 8) == 0)
            p += 8;     /* indentation */
        while (p < end && *p == ' ')
            p++;
        if (p == end) {
            break;
        } else if (*p == '\n') {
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

/* Skip whitespace. Most calls find none, and those are kept short. */
static inline void skip_ws(parser *ps)
{
    if (ps->cur < ps->end && (unsigned char)*ps->cur <= ' ')
        skip_ws_slow(ps);
}

static bool reserve(parser *ps, json_val **vals, size_t *cap, size_t need)
{
    size_t n = *cap ? *cap : 32;
    json_val *p;

    if (need <= *cap)
        return true;
    while (n < need)
        n *= 2;
    p = JSON_REALLOC(*vals, n * sizeof(json_val));
    if (p == NULL)
        return fail(ps, JSON_ERR_NOMEM, "out of memory");
    *vals = p;
    *cap = n;
    return true;
}

static inline bool push(parser *ps, const json_val *v)
{
    if (ps->stack_len == ps->stack_cap &&
        !reserve(ps, &ps->stack, &ps->stack_cap, ps->stack_len + 1))
        return false;
    ps->stack[ps->stack_len++] = *v;
    return true;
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

static bool parse_string(parser *ps, json_val *out)
{
    char *start = ps->cur + 1;      /* skip the opening quote */
    char *p = start;
    char *d = NULL;                 /* write position, set by the first escape */

    for (;;) {
        char *run = p;
        unsigned char c;
        int n;

        while (p < ps->end && !special[(unsigned char)*p])
            p++;
        if (d != NULL) {
            memmove(d, run, (size_t)(p - run));
            d += p - run;
        }
        if (p == ps->end)
            return fail_at(ps, p, JSON_ERR_SYNTAX, "unterminated string");

        c = (unsigned char)*p;
        if (c == '"') {
            break;
        } else if (c == '\\') {
            if (d == NULL)
                d = p;
            p = parse_escape(ps, p, &d);
            if (p == NULL)
                return false;
        } else if (c < 0x20) {
            return fail_at(ps, p, JSON_ERR_SYNTAX, "control character in string");
        } else {
            n = utf8_decode(p, ps->end, NULL);
            if (n == 0)
                return fail_at(ps, p, JSON_ERR_UTF8, "invalid UTF-8");
            if (d != NULL) {
                memmove(d, p, (size_t)n);
                d += n;
            }
            p += n;
        }
    }

    if (d == NULL)
        d = p;
    *d = '\0';      /* overwrites the closing quote or something before it */
    out->tag = make_tag(JSON_TYPE_STR, (size_t)(d - start));
    out->u.str = start;
    ps->cur = p + 1;
    return true;
}

/* Convert the number text [s, s + n) with strtod(). */
static bool parse_real_slow(parser *ps, const char *s, size_t n, double *out)
{
    char tmp[64];
    char *buf = tmp;
    char *dot;

    if (n >= sizeof(tmp)) {
        buf = JSON_MALLOC(n + 1);
        if (buf == NULL)
            return fail(ps, JSON_ERR_NOMEM, "out of memory");
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    dot = memchr(buf, '.', n);
    if (dot != NULL)
        *dot = *localeconv()->decimal_point;    /* strtod() follows the locale */
    *out = strtod(buf, NULL);
    if (buf != tmp)
        JSON_FREE(buf);
    return true;
}

static bool parse_number(parser *ps, json_val *out)
{
    char *start = ps->cur;
    char *p = start;
    char *end = ps->end;
    bool neg = false;
    bool integer = true;
    bool exact = true;      /* `mant` holds every digit seen so far */
    uint64_t mant = 0;
    int scale = 0;          /* the number is mant * 10^scale */
    double d;

#define ADD_DIGIT(c)                                                        \
    do {                                                                    \
        unsigned digit_ = (unsigned)((c) - '0');                            \
        if (mant < UINT64_MAX / 10 ||                                       \
            (mant == UINT64_MAX / 10 && digit_ <= UINT64_MAX % 10))         \
            mant = mant * 10 + digit_;                                      \
        else                                                                \
            exact = false;                                                  \
    } while (0)

    if (*p == '-') {
        neg = true;
        p++;
    }
    if (p == end || !is_digit(*p))
        return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
    if (*p == '0') {
        p++;
        if (p < end && is_digit(*p))
            return fail_at(ps, p, JSON_ERR_SYNTAX, "leading zero in number");
    } else {
        for (; p < end && is_digit(*p); p++)
            ADD_DIGIT(*p);
    }
    if (p < end && *p == '.') {
        integer = false;
        p++;
        if (p == end || !is_digit(*p))
            return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
        for (; p < end && is_digit(*p); p++) {
            ADD_DIGIT(*p);
            scale--;
        }
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        bool exp_neg = false;
        int exp = 0;

        integer = false;
        p++;
        if (p < end && (*p == '+' || *p == '-'))
            exp_neg = *p++ == '-';
        if (p == end || !is_digit(*p))
            return fail_at(ps, p, JSON_ERR_SYNTAX, "invalid number");
        for (; p < end && is_digit(*p); p++) {
            if (exp < 100000)
                exp = exp * 10 + (*p - '0');
        }
        scale += exp_neg ? -exp : exp;
    }
#undef ADD_DIGIT

    ps->cur = p;

    if (ps->flags & JSON_PARSE_NUM_RAW) {
        out->tag = make_tag(KIND_RAW, (size_t)(p - start));
        out->u.str = start;
        ps->term = p;
        return true;
    }

    if (integer && exact) {
        if (!neg || mant == 0) {
            out->tag = KIND_UINT;
            out->u.u = mant;
            return true;
        }
        if (mant <= (uint64_t)INT64_MAX + 1) {
            out->tag = KIND_SINT;
            out->u.i = mant > INT64_MAX ? INT64_MIN : -(int64_t)mant;
            return true;
        }
    }

    /*
     * When the digits fit in 53 bits and the power of ten is itself an exact
     * double, one multiplication or division gives the correctly rounded
     * result. Everything else goes through strtod().
     */
    if (FLT_EVAL_METHOD == 0 && exact && mant <= (uint64_t)EXACT_INT_MAX &&
        scale >= -22 && scale <= 22) {
        d = (double)mant;
        d = scale < 0 ? d / powers_of_ten[-scale] : d * powers_of_ten[scale];
        if (neg)
            d = -d;
    } else {
        if (!parse_real_slow(ps, start, (size_t)(p - start), &d))
            return false;
        if (!isfinite(d))
            return fail_at(ps, start, JSON_ERR_NUMBER, "number out of range");
    }
    out->tag = KIND_REAL;
    out->u.d = d;
    return true;
}

/* Move the children pushed since `base` to the arena and build the container. */
static bool close_container(parser *ps, size_t base, json_type type, json_val *out)
{
    size_t n = ps->stack_len - base;

    if (!reserve(ps, &ps->arena, &ps->arena_cap, ps->arena_len + n))
        return false;
    if (n > 0)
        memcpy(ps->arena + ps->arena_len, ps->stack + base, n * sizeof(json_val));
    out->tag = make_tag(type, type == JSON_TYPE_OBJ ? n / 2 : n);
    out->u.ofs = ps->arena_len;
    ps->arena_len += n;
    ps->stack_len = base;
    ps->depth--;
    return true;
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
        if (!parse_value(ps, &v) || !push(ps, &v))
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
        if (!parse_value(ps, &v) || !push(ps, &v))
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

/* Build the document once the whole text has been parsed. */
static json_doc *doc_new(parser *ps, const json_val *root, char *text, bool own)
{
    json_doc *doc = JSON_MALLOC(sizeof(*doc));
    json_val *v;
    size_t i;

    if (doc == NULL) {
        fail(ps, JSON_ERR_NOMEM, "out of memory");
        return NULL;
    }
    doc->root = *root;
    doc->root.tag |= ROOT_FLAG;
    doc->vals = ps->arena;
    doc->text = own ? text : NULL;

    /* A raw number at the top level has no delimiter after it. An owned
     * text always has one spare byte at the end; an in-situ buffer filled
     * to its last byte has not, so the number is copied. */
    if (ps->term != NULL) {
        if (ps->term < ps->end || own) {
            *ps->term = '\0';
        } else {
            size_t n = len_of(root);
            doc->text = JSON_MALLOC(n + 1);
            if (doc->text == NULL) {
                JSON_FREE(doc);
                fail(ps, JSON_ERR_NOMEM, "out of memory");
                return NULL;
            }
            memcpy(doc->text, root->u.str, n);
            doc->text[n] = '\0';
            doc->root.u.str = doc->text;
        }
    }

    /* The arena no longer moves: turn child indexes into pointers. */
    for (i = 0; i <= ps->arena_len; i++) {
        v = i < ps->arena_len ? &ps->arena[i] : &doc->root;
        if (type_of(v) == JSON_TYPE_ARR || type_of(v) == JSON_TYPE_OBJ)
            v->u.kids = ps->arena + v->u.ofs;
    }
    return doc;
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
 * Parse `len` bytes at `text`, modifying them. If `own` is set the text was
 * allocated with JSON_MALLOC, has one spare byte after `len`, and is freed
 * here on failure or by json_free() later.
 */
static json_val *doc_parse(char *text, size_t len, uint32_t flags, json_err *err, bool own)
{
    parser ps;
    json_val root;
    json_doc *doc = NULL;

    memset(&ps, 0, sizeof(ps));
    ps.cur = ps.begin = ps.line_start = text;
    ps.end = text + len;
    ps.line = 1;
    ps.flags = flags;

    skip_ws(&ps);
    if (parse_value(&ps, &root)) {
        skip_ws(&ps);
        if (ps.cur == ps.end)
            doc = doc_new(&ps, &root, text, own);
        else
            fail(&ps, JSON_ERR_SYNTAX, "unexpected content after the value");
    }

    JSON_FREE(ps.stack);
    if (doc == NULL) {
        set_err(err, ps.code, ps.msg, (size_t)(ps.cur - ps.begin), ps.line,
                (size_t)(ps.cur - ps.line_start) + 1);
        JSON_FREE(ps.arena);
        if (own)
            JSON_FREE(text);
        return NULL;
    }
    set_err(err, JSON_OK, "ok", 0, 0, 0);
    return &doc->root;
}

json_val *json_parse(const char *data, size_t len, uint32_t flags, json_err *err)
{
    char *text = JSON_MALLOC(len + 1);

    if (text == NULL) {
        set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
        return NULL;
    }
    if (len > 0)
        memcpy(text, data, len);
    return doc_parse(text, len, flags, err, true);
}

json_val *json_parse_insitu(char *data, size_t len, uint32_t flags, json_err *err)
{
    return doc_parse(data, len, flags, err, false);
}

json_val *json_parse_file(const char *path, uint32_t flags, json_err *err)
{
    FILE *fp = path != NULL ? fopen(path, "rb") : NULL;
    char *text = NULL;
    size_t len = 0;
    size_t cap = 0;
    size_t n;

    if (fp == NULL) {
        set_err(err, JSON_ERR_IO, "cannot open file", 0, 0, 0);
        return NULL;
    }
    do {
        if (cap - len < 2) {    /* always keep one spare byte */
            char *p;

            cap = cap ? cap * 2 : 4096;
            p = JSON_REALLOC(text, cap);
            if (p == NULL) {
                set_err(err, JSON_ERR_NOMEM, "out of memory", 0, 0, 0);
                goto fail;
            }
            text = p;
        }
        n = fread(text + len, 1, cap - len - 1, fp);
        len += n;
    } while (n > 0);
    if (ferror(fp)) {
        set_err(err, JSON_ERR_IO, "cannot read file", 0, 0, 0);
        goto fail;
    }
    fclose(fp);
    return doc_parse(text, len, flags, err, true);

fail:
    JSON_FREE(text);
    fclose(fp);
    return NULL;
}

void json_free(json_val *root)
{
    json_doc *doc = (json_doc *)root;

    if (root != NULL && (root->tag & ROOT_FLAG)) {
        JSON_FREE(doc->vals);
        JSON_FREE(doc->text);
        JSON_FREE(doc);
    }
}

/* ------------------------------------------------------------------------
 * Queries
 * --------------------------------------------------------------------- */

json_type json_get_type(const json_val *v)
{
    return v != NULL ? type_of(v) : JSON_TYPE_NULL;
}

bool json_is_null(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_NULL;
}

bool json_is_bool(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_BOOL;
}

bool json_is_num(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_NUM;
}

bool json_is_int(const json_val *v)
{
    if (v == NULL)
        return false;
    return kind_of(v) == KIND_SINT || (kind_of(v) == KIND_UINT && v->u.u <= INT64_MAX);
}

bool json_is_uint(const json_val *v)
{
    return v != NULL && kind_of(v) == KIND_UINT;
}

bool json_is_real(const json_val *v)
{
    return v != NULL && kind_of(v) == KIND_REAL;
}

bool json_is_str(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_STR;
}

bool json_is_arr(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_ARR;
}

bool json_is_obj(const json_val *v)
{
    return v != NULL && type_of(v) == JSON_TYPE_OBJ;
}

bool json_get_bool(const json_val *v)
{
    return json_is_bool(v) && v->u.u != 0;
}

int64_t json_get_int(const json_val *v)
{
    return json_is_int(v) ? v->u.i : 0;
}

uint64_t json_get_uint(const json_val *v)
{
    return json_is_uint(v) ? v->u.u : 0;
}

double json_get_real(const json_val *v)
{
    if (v == NULL)
        return 0;
    switch (kind_of(v)) {
    case KIND_SINT: return (double)v->u.i;
    case KIND_UINT: return (double)v->u.u;
    case KIND_REAL: return v->u.d;
    default:        return 0;
    }
}

/* Strings and raw numbers both carry text. */
static bool has_text(const json_val *v)
{
    return v != NULL && (type_of(v) == JSON_TYPE_STR || kind_of(v) == KIND_RAW);
}

const char *json_get_str(const json_val *v)
{
    return has_text(v) ? v->u.str : NULL;
}

size_t json_get_len(const json_val *v)
{
    return has_text(v) ? len_of(v) : 0;
}

size_t json_arr_size(const json_val *arr)
{
    return json_is_arr(arr) ? len_of(arr) : 0;
}

const json_val *json_arr_get(const json_val *arr, size_t idx)
{
    return idx < json_arr_size(arr) ? &arr->u.kids[idx] : NULL;
}

size_t json_obj_size(const json_val *obj)
{
    return json_is_obj(obj) ? len_of(obj) : 0;
}

const json_val *json_obj_getn(const json_val *obj, const char *key, size_t len)
{
    size_t n = json_obj_size(obj);
    const json_val *kv;
    size_t i;

    if (key == NULL)
        return NULL;
    for (i = 0, kv = n ? obj->u.kids : NULL; i < n; i++, kv += 2) {
        if (len_of(kv) == len && memcmp(kv->u.str, key, len) == 0)
            return kv + 1;
    }
    return NULL;
}

const json_val *json_obj_get(const json_val *obj, const char *key)
{
    return key != NULL ? json_obj_getn(obj, key, strlen(key)) : NULL;
}

const char *json_obj_key(const json_val *obj, size_t idx)
{
    return idx < json_obj_size(obj) ? obj->u.kids[idx * 2].u.str : NULL;
}

const json_val *json_obj_val(const json_val *obj, size_t idx)
{
    return idx < json_obj_size(obj) ? &obj->u.kids[idx * 2 + 1] : NULL;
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

struct json_writer {
    char    *buf;
    size_t   len;
    size_t   cap;
    uint32_t flags;
    int      err;
    int      depth;
    uint8_t  state[JSON_MAX_DEPTH + 1];
};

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
static bool w_grow(json_writer *w, size_t need)
{
    size_t cap = w->cap ? w->cap : 256;
    char *p;

    while (cap < need)
        cap *= 2;
    p = JSON_REALLOC(w->buf, cap);
    if (p == NULL)
        return w_fail(w, JSON_ERR_NOMEM);
    w->buf = p;
    w->cap = cap;
    return true;
}

/* Make room for `n` more bytes and a NUL. */
static inline bool w_reserve(json_writer *w, size_t n)
{
    size_t need = w->len + n + 1;

    return need <= w->cap || w_grow(w, need);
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

/* Write `n` bytes at `s` as a quoted, escaped string. */
static void w_string(json_writer *w, const char *s, size_t n)
{
    const char *end = s + n;
    const char *p = s;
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

static void w_integer(json_writer *w, uint64_t n, bool neg)
{
    char tmp[24];
    char *end = tmp + sizeof(tmp);
    char *p = end;

    do {
        *--p = (char)('0' + n % 10);
        n /= 10;
    } while (n > 0);
    if (neg)
        *--p = '-';
    w_append(w, p, (size_t)(end - p));
}

json_writer *json_writer_new(uint32_t flags)
{
    json_writer *w = JSON_MALLOC(sizeof(*w));

    if (w != NULL) {
        w->buf = NULL;
        w->cap = 0;
        w->flags = flags;
        json_writer_reset(w);
    }
    return w;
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

void json_writer_free(json_writer *w)
{
    if (w != NULL) {
        JSON_FREE(w->buf);
        JSON_FREE(w);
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

void json_put_keyn(json_writer *w, const char *key, size_t len)
{
    uint8_t *st;

    if (w == NULL || w->err != JSON_OK)
        return;
    st = &w->state[w->depth];
    if (!(*st & ST_OBJ) || (*st & ST_KEY) || key == NULL) {
        w_fail(w, JSON_ERR_USAGE);
        return;
    }
    if (*st & ST_ITEMS)
        w_putc(w, ',');
    w_newline(w, w->depth);
    w_string(w, key, len);
    if (w->flags & JSON_WRITE_PRETTY)
        w_append(w, ": ", 2);
    else
        w_putc(w, ':');
    *st |= ST_ITEMS | ST_KEY;
}

void json_put_key(json_writer *w, const char *key)
{
    json_put_keyn(w, key, key != NULL ? strlen(key) : 0);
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
 */
static bool w_real_plain(json_writer *w, double a, bool neg)
{
    char tmp[48];
    char *end = tmp + sizeof(tmp);
    char *p = end;
    uint64_t m = 0;
    int k, i;

    for (k = 0; ; k++) {
        double t;

        if (k > 22 || (t = a * powers_of_ten[k]) >= EXACT_INT_MAX)
            return false;
        m = (uint64_t)t;
        if (t - (double)m >= 0.5)
            m++;
        if ((double)m / powers_of_ten[k] == a)
            break;
    }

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

void json_put_real(json_writer *w, double d)
{
    char tmp[40];
    char *p;
    double a = d < 0 ? -d : d;
    int prec = 15;

    if (!w_begin_value(w))
        return;
    if (!isfinite(d)) {
        w_fail(w, JSON_ERR_NUMBER);
        return;
    }
    if (FLT_EVAL_METHOD == 0 && (a == 0 || (a >= 1e-5 && a < EXACT_INT_MAX))) {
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
    p = strchr(tmp, *localeconv()->decimal_point);  /* snprintf() follows the locale */
    if (p != NULL)
        *p = '.';
    if (strpbrk(tmp, ".e") == NULL)
        strcat(tmp, ".0");      /* keep it a real when read back */
    w_append(w, tmp, strlen(tmp));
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
    json_put_strn(w, s, s != NULL ? strlen(s) : 0);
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

void json_put_val(json_writer *w, const json_val *v)
{
    size_t n, i;

    switch (json_get_type(v)) {
    case JSON_TYPE_NULL:
        json_put_null(w);
        break;
    case JSON_TYPE_BOOL:
        json_put_bool(w, v->u.u != 0);
        break;
    case JSON_TYPE_NUM:
        if (kind_of(v) == KIND_SINT)
            json_put_int(w, v->u.i);
        else if (kind_of(v) == KIND_UINT)
            json_put_uint(w, v->u.u);
        else if (kind_of(v) == KIND_REAL)
            json_put_real(w, v->u.d);
        else
            json_put_raw(w, v->u.str, len_of(v));
        break;
    case JSON_TYPE_STR:
        json_put_strn(w, v->u.str, len_of(v));
        break;
    case JSON_TYPE_ARR:
        json_begin_arr(w);
        for (i = 0, n = len_of(v); i < n; i++)
            json_put_val(w, &v->u.kids[i]);
        json_end_arr(w);
        break;
    case JSON_TYPE_OBJ:
        json_begin_obj(w);
        for (i = 0, n = len_of(v); i < n; i++) {
            const json_val *kv = &v->u.kids[i * 2];
            json_put_keyn(w, kv->u.str, len_of(kv));
            json_put_val(w, kv + 1);
        }
        json_end_obj(w);
        break;
    }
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
    return w != NULL ? w->err : JSON_ERR_NOMEM;
}

int json_writer_to_file(json_writer *w, const char *path)
{
    size_t len;
    const char *text = json_writer_data(w, &len);
    FILE *fp;
    bool ok;

    if (text == NULL || path == NULL)
        return -1;
    fp = fopen(path, "wb");
    if (fp == NULL)
        return -1;
    ok = fwrite(text, 1, len, fp) == len;
    ok = fclose(fp) == 0 && ok;
    return ok ? 0 : -1;
}
