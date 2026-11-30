/*
 * hijson - a small, clean JSON library for C.
 *
 * Reading: json_parse() returns the root of an immutable tree of values.
 *          Query it with json_get_xxx / json_arr_xxx / json_obj_xxx and
 *          release everything with a single json_free().
 * Writing: json_writer emits JSON text directly. No tree is built.
 *
 * Usage:   copy hijson.h and hijson.c into your project. Requires C99.
 *
 * Build-time options (define them when compiling hijson.c):
 *   JSON_MAX_DEPTH                          max nesting depth, default 512
 *   JSON_MALLOC / JSON_REALLOC / JSON_FREE  custom allocator
 */

#ifndef HIJSON_H
#define HIJSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HIJSON_VERSION "0.1.0"

#ifndef JSON_MAX_DEPTH
#define JSON_MAX_DEPTH 512
#endif

/* ------------------------------------------------------------------------
 * Errors
 * --------------------------------------------------------------------- */

enum {
    JSON_OK = 0,
    JSON_ERR_NOMEM,     /* out of memory */
    JSON_ERR_IO,        /* file read/write failed, see errno */
    JSON_ERR_SYNTAX,    /* invalid JSON text */
    JSON_ERR_UTF8,      /* invalid UTF-8 sequence */
    JSON_ERR_DEPTH,     /* nesting deeper than JSON_MAX_DEPTH */
    JSON_ERR_NUMBER,    /* number too large for a double, or NaN/Infinity
                           given to the writer */
    JSON_ERR_USAGE      /* writer: calls in an invalid order */
};

typedef struct json_err {
    int         code;   /* JSON_OK or JSON_ERR_xxx */
    size_t      pos;    /* byte offset of the error */
    size_t      line;   /* 1-based, 0 if not applicable */
    size_t      col;    /* 1-based, counted in bytes */
    const char *msg;    /* static string, never NULL */
} json_err;

/* ------------------------------------------------------------------------
 * Reading
 *
 * json_parse() returns the root value of the parsed text. The root owns
 * all memory: every value and every string reached from it stays valid
 * until json_free(root). Values are immutable.
 *
 * The root is the only pointer that is not const, which is what tells it
 * apart from the values found inside it: keep it as json_parse() returned
 * it and give it back to json_free().
 *
 * All query functions accept NULL and return false / 0 / NULL on NULL or
 * on a type mismatch, so lookups can be chained without checks:
 *
 *     json_get_int(json_obj_get(json_obj_get(root, "a"), "b"))
 * --------------------------------------------------------------------- */

typedef struct json_val json_val;

typedef enum json_type {
    JSON_TYPE_NULL,
    JSON_TYPE_BOOL,
    JSON_TYPE_NUM,
    JSON_TYPE_STR,
    JSON_TYPE_ARR,
    JSON_TYPE_OBJ
} json_type;

/* Parse flags */
#define JSON_PARSE_NUM_RAW  0x01    /* keep numbers as text: json_is_num() is
                                       true, read the text with json_get_str().
                                       No precision is lost. */

/*
 * Parse strict RFC 8259 JSON. The input must be valid UTF-8 and contain
 * exactly one value. `err` may be NULL. Returns the root value, or NULL on
 * error.
 *
 * json_parse()         copies the input, `data` is not needed afterwards.
 * json_parse_insitu()  parses in place without copying: `data` is modified
 *                      and must outlive the root.
 * json_parse_file()    reads and parses a whole file.
 */
json_val *json_parse(const char *data, size_t len, uint32_t flags, json_err *err);
json_val *json_parse_insitu(char *data, size_t len, uint32_t flags, json_err *err);
json_val *json_parse_file(const char *path, uint32_t flags, json_err *err);

/* Free a root and everything under it. NULL is allowed. A value that is
 * not a root is left alone. */
void json_free(json_val *root);

/* Type. json_get_type(NULL) returns JSON_TYPE_NULL, use json_is_null() to
 * tell a real null from a missing value. */
json_type json_get_type(const json_val *v);

bool json_is_null(const json_val *v);
bool json_is_bool(const json_val *v);
bool json_is_num(const json_val *v);    /* any number */
bool json_is_int(const json_val *v);    /* integer that fits in int64_t */
bool json_is_uint(const json_val *v);   /* integer that fits in uint64_t */
bool json_is_real(const json_val *v);   /* has fraction or exponent, or is an
                                           integer too large for 64 bits */
bool json_is_str(const json_val *v);
bool json_is_arr(const json_val *v);
bool json_is_obj(const json_val *v);

/* Scalars */
bool        json_get_bool(const json_val *v);
int64_t     json_get_int(const json_val *v);    /* 0 unless json_is_int() */
uint64_t    json_get_uint(const json_val *v);   /* 0 unless json_is_uint() */
double      json_get_real(const json_val *v);   /* any number, as double */
const char *json_get_str(const json_val *v);    /* NUL-terminated UTF-8 */
size_t      json_get_len(const json_val *v);    /* string length in bytes */

/* Arrays. Indexing is O(1). */
size_t          json_arr_size(const json_val *arr);
const json_val *json_arr_get(const json_val *arr, size_t idx);

/* Objects. Key order is preserved, lookup is linear, and the first match
 * wins when a key is duplicated. json_obj_key() returns a C string: a key
 * that contains \u0000 appears cut at that point. */
size_t          json_obj_size(const json_val *obj);
const json_val *json_obj_get(const json_val *obj, const char *key);
const json_val *json_obj_getn(const json_val *obj, const char *key, size_t len);
const char     *json_obj_key(const json_val *obj, size_t idx);
const json_val *json_obj_val(const json_val *obj, size_t idx);

/*
 * Iteration:
 *
 *     size_t i; const char *k; const json_val *v;
 *     json_arr_foreach(arr, i, v) { ... }
 *     json_obj_foreach(obj, i, k, v) { ... }
 */
#define json_arr_foreach(arr, i, v)                                         \
    for ((i) = 0;                                                           \
         (i) < json_arr_size(arr) && ((v) = json_arr_get(arr, i), 1);       \
         (i)++)

#define json_obj_foreach(obj, i, k, v)                                      \
    for ((i) = 0;                                                           \
         (i) < json_obj_size(obj) &&                                        \
         ((k) = json_obj_key(obj, i), (v) = json_obj_val(obj, i), 1);       \
         (i)++)

/* ------------------------------------------------------------------------
 * Writing
 *
 * A json_writer appends JSON text to an internal buffer and takes care of
 * commas, quoting, escaping and indentation. It produces one top-level
 * value; call json_writer_reset() to start another one.
 *
 * Errors are sticky: after the first error every call is a no-op, so only
 * the final result needs to be checked.
 *
 * json_put_xxx() writes one value: an item of an array, or the top-level
 * value. json_add_xxx() writes one member of an object, a key with its
 * value.
 *
 *     json_writer *w = json_writer_new(0);
 *     json_begin_obj(w);
 *         json_add_int(w, "id", 42);
 *         json_add_arr(w, "tags");
 *             json_put_str(w, "a");
 *             json_put_str(w, "b");
 *         json_end_arr(w);
 *     json_end_obj(w);
 *
 *     size_t len;
 *     const char *text = json_writer_data(w, &len);
 *     if (text == NULL) { handle json_writer_error(w); }
 *     json_writer_free(w);
 * --------------------------------------------------------------------- */

typedef struct json_writer json_writer;

/* Write flags */
#define JSON_WRITE_PRETTY          0x01     /* 4-space indent, one item per line */
#define JSON_WRITE_ESCAPE_UNICODE  0x02     /* output ASCII only, non-ASCII as \uXXXX */

json_writer *json_writer_new(uint32_t flags);       /* NULL if out of memory */
void         json_writer_reset(json_writer *w);     /* clear text and error, keep the buffer */
void         json_writer_free(json_writer *w);

void json_begin_obj(json_writer *w);
void json_end_obj(json_writer *w);
void json_begin_arr(json_writer *w);
void json_end_arr(json_writer *w);

/* Values. Use these in an array and at the top level. */
void json_put_null(json_writer *w);
void json_put_bool(json_writer *w, bool b);
void json_put_int(json_writer *w, int64_t n);
void json_put_uint(json_writer *w, uint64_t n);
void json_put_real(json_writer *w, double d);       /* reads back as the same double */
void json_put_str(json_writer *w, const char *s);   /* valid UTF-8, not NULL */
void json_put_strn(json_writer *w, const char *s, size_t len);

/* Append `len` bytes verbatim as one value, e.g. a decimal amount or an
 * already serialized fragment. The caller guarantees it is valid JSON. */
void json_put_raw(json_writer *w, const char *s, size_t len);

/* Append a parsed value, including its whole subtree. NULL is written as
 * null. */
void json_put_val(json_writer *w, const json_val *v);

/*
 * Members of an object: the key and its value in one call. Keys are not
 * checked for duplicates.
 *
 * json_add_obj() and json_add_arr() write the key and begin the container;
 * end it with json_end_obj() or json_end_arr() as usual.
 */
void json_add_null(json_writer *w, const char *key);
void json_add_bool(json_writer *w, const char *key, bool b);
void json_add_int(json_writer *w, const char *key, int64_t n);
void json_add_uint(json_writer *w, const char *key, uint64_t n);
void json_add_real(json_writer *w, const char *key, double d);
void json_add_str(json_writer *w, const char *key, const char *s);
void json_add_strn(json_writer *w, const char *key, const char *s, size_t len);
void json_add_raw(json_writer *w, const char *key, const char *s, size_t len);
void json_add_val(json_writer *w, const char *key, const json_val *v);
void json_add_obj(json_writer *w, const char *key);
void json_add_arr(json_writer *w, const char *key);

/* The key alone, for a key that is not NUL-terminated or a value written
 * in several steps. The next call must write its value. */
void json_put_key(json_writer *w, const char *key);
void json_put_keyn(json_writer *w, const char *key, size_t len);

/*
 * Result. json_writer_data() returns the NUL-terminated text and stores its
 * length in `len` (may be NULL). The pointer is owned by the writer and is
 * valid until the next call on it. Returns NULL if an error occurred. Asking
 * for the text of an unfinished value is itself an error (JSON_ERR_USAGE).
 *
 * json_writer_to_file() writes the same text to a file, replacing its
 * content. Returns 0 on success, -1 on error.
 */
const char *json_writer_data(json_writer *w, size_t *len);
int         json_writer_error(const json_writer *w);    /* JSON_OK or JSON_ERR_xxx */
int         json_writer_to_file(json_writer *w, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* HIJSON_H */
