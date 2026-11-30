/*
 * A tour of hijson: answer a request, keep numbers as text, use files.
 *
 *     make example
 *     ./build/example
 */

#include "hijson.h"

#include <stdio.h>
#include <string.h>

static void print(json_writer *w)
{
    const char *text = json_writer_data(w, NULL);

    if (text != NULL)
        puts(text);
    else
        printf("writer error %d\n", json_writer_error(w));
}

/*
 * Reading and writing together: answer one JSON-RPC style request that
 * asks for the sum of its params. The reply is left in `w`.
 */
static void handle_request(json_writer *w, const char *text)
{
    json_err err;
    json_doc *doc = json_parse(text, strlen(text), 0, &err);
    const json_val *root = json_doc_root(doc);
    const json_val *params = json_obj_get(root, "params");
    const char *method = json_get_str(json_obj_get(root, "method"));
    const char *problem = NULL;
    const json_val *v;
    double sum = 0;
    size_t i;

    /* Every query accepts NULL and answers NULL, 0 or false for a value
     * that is missing or of another type. So the lookups above were safe
     * even if parsing failed, and only what matters is checked here. */
    if (doc == NULL) {
        problem = err.msg;
    } else if (method == NULL || strcmp(method, "sum") != 0) {
        problem = "unknown method";
    } else if (!json_is_arr(params)) {
        problem = "params must be an array";
    } else {
        json_arr_foreach(params, i, v) {
            if (!json_is_num(v))
                problem = "params must be numbers";
            sum += json_get_real(v);
        }
    }

    json_writer_reset(w);
    json_begin_obj(w);
    json_put_key(w, "id");
    json_put_val(w, json_obj_get(root, "id"));  /* copied as it is, null if there is none */
    if (problem == NULL) {
        json_put_key(w, "result");
        json_put_real(w, sum);
    } else {
        json_put_key(w, "error");
        json_begin_obj(w);
        json_put_key(w, "message");
        json_put_str(w, problem);
        if (doc == NULL) {
            json_put_key(w, "line");
            json_put_uint(w, err.line);
            json_put_key(w, "col");
            json_put_uint(w, err.col);
        }
        json_end_obj(w);
    }
    json_end_obj(w);

    /* Frees every value and string of the document. The reply holds its
     * own copy of the id. */
    json_doc_free(doc);
}

/*
 * Numbers as text: with JSON_PARSE_NUM_RAW nothing is converted, so
 * nothing is rounded on the way through.
 */
static void raw_numbers(json_writer *w)
{
    const char *text = "{\"price\": 1.10, \"volume\": 123456789012345678901234567890}";
    json_doc *doc = json_parse(text, strlen(text), JSON_PARSE_NUM_RAW, NULL);
    const json_val *root = json_doc_root(doc);

    printf("price as text: %s\n", json_get_str(json_obj_get(root, "price")));

    json_writer_reset(w);
    json_put_val(w, root);
    print(w);
    json_doc_free(doc);
}

static const char *type_name(const json_val *v)
{
    switch (json_get_type(v)) {
    case JSON_TYPE_NULL: return "null";
    case JSON_TYPE_BOOL: return "bool";
    case JSON_TYPE_NUM:  return json_is_real(v) ? "real" : "integer";
    case JSON_TYPE_STR:  return "string";
    case JSON_TYPE_ARR:  return "array";
    case JSON_TYPE_OBJ:  return "object";
    }
    return "?";
}

/* Files: save a configuration, load it again and walk through it. */
static void config_file(const char *path)
{
    json_writer *w = json_writer_new(JSON_WRITE_PRETTY);
    json_err err;
    json_doc *doc;
    const json_val *root, *v;
    const char *key;
    size_t i;

    json_begin_obj(w);
    json_put_key(w, "listen");
    json_put_str(w, "0.0.0.0:8080");
    json_put_key(w, "workers");
    json_put_int(w, 4);
    json_put_key(w, "timeout");
    json_put_real(w, 1.5);
    json_put_key(w, "debug");
    json_put_bool(w, false);
    json_put_key(w, "peers");
    json_begin_arr(w);
    json_put_str(w, "10.0.0.1");
    json_put_str(w, "10.0.0.2");
    json_end_arr(w);
    json_end_obj(w);

    /* One check covers every call above: errors stick to the writer. */
    if (json_writer_to_file(w, path) != 0) {
        printf("cannot write %s (writer error %d)\n", path, json_writer_error(w));
        json_writer_free(w);
        return;
    }
    print(w);
    json_writer_free(w);

    doc = json_parse_file(path, 0, &err);
    if (doc == NULL) {
        printf("%s:%zu:%zu: %s\n", path, err.line, err.col, err.msg);
        return;
    }
    root = json_doc_root(doc);
    printf("workers = %lld, second peer = %s\n",
           (long long)json_get_int(json_obj_get(root, "workers")),
           json_get_str(json_arr_get(json_obj_get(root, "peers"), 1)));
    json_obj_foreach(root, i, key, v)
        printf("  %-8s %s\n", key, type_name(v));
    json_doc_free(doc);
    remove(path);
}

int main(void)
{
    json_writer *w = json_writer_new(0);

    handle_request(w, "{\"id\": 1, \"method\": \"sum\", \"params\": [1, 2.5, 4]}");
    print(w);
    handle_request(w, "{\"id\": \"abc\", \"method\": \"sum\", \"params\": [1, \"two\"]}");
    print(w);
    handle_request(w, "{\"id\": 3, \"method\": \"sum\", \"params\": [1, 2,}");
    print(w);

    raw_numbers(w);
    json_writer_free(w);

    config_file("/tmp/hijson_example.json");
    return 0;
}
