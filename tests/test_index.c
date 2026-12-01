/*
 * The index of large objects, tested from the inside: hijson.c is compiled
 * into this file, to reach its hash function and the mark on an object.
 *
 * What cannot be seen from outside is whether an object has an index, and
 * what happens with keys chosen to share one slot of the table. The parser
 * must then leave the index out, and every lookup must still be right.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hijson.c"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                   \
    } while (0)

enum { KEY_SIZE = 16, MANY = 96 };      /* 96 pairs get a table of 256 slots */

/* Parse an object with the `n` keys at `keys`, member i having the value i. */
static json_val *object_of(char (*keys)[KEY_SIZE], size_t n)
{
    char *text = malloc(n * (KEY_SIZE + 16) + 3);
    size_t len = 0, i;
    json_val *root;

    text[len++] = '{';
    for (i = 0; i < n; i++)
        len += (size_t)sprintf(text + len, "%s\"%s\":%zu", i ? "," : "", keys[i], i);
    text[len++] = '}';
    root = json_parse(text, len, 0, NULL);
    free(text);
    return root;
}

/* Every key gives its own member, and a key that is not there gives none. */
static bool lookups_right(const json_val *obj, char (*keys)[KEY_SIZE], size_t n)
{
    char miss[KEY_SIZE + 2];
    size_t i;

    if (json_obj_size(obj) != n)
        return false;
    for (i = 0; i < n; i++) {
        if (json_obj_get(obj, keys[i]) != json_obj_val(obj, i))
            return false;
        sprintf(miss, "%s!", keys[i]);
        if (json_obj_get(obj, miss) != NULL)
            return false;
    }
    return json_obj_get(obj, "") == NULL;
}

/* Fill `keys` with `n` keys that all hash to slot 0 of a table of 256. */
static void keys_for_one_slot(char (*keys)[KEY_SIZE], size_t n, const char *prefix)
{
    size_t found = 0, i;

    for (i = 0; found < n; i++) {
        sprintf(keys[found], "%s%zu", prefix, i);
        if ((hash_key(keys[found], strlen(keys[found])) & 255) == 0)
            found++;
    }
}

int main(void)
{
    static const char *const families[] = {"%u", "k%u", "field_%04u", "user.name.%u", "%08x", "%ux"};
    static char keys[MANY][KEY_SIZE];
    json_val *root;
    char *bytes;
    size_t i, n, f;

    /* ordinary keys: an index from the first size above the limit */
    for (i = 0; i < MANY; i++)
        sprintf(keys[i], "key%zu", i);
    n = JSON_INDEX_MIN;
    root = object_of(keys, n);
    CHECK(!(root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, n));
    json_free(root);
    n = JSON_INDEX_MIN + 1;
    root = object_of(keys, n);
    CHECK((root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, n));
    json_free(root);
    root = object_of(keys, MANY);
    CHECK((root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, MANY));
    CHECK(index_slots(MANY) == 256);
    json_free(root);

    /* every key in the same slot: no index, and nothing else changes */
    keys_for_one_slot(keys, MANY, "c");
    root = object_of(keys, MANY);
    CHECK(!(root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, MANY));
    json_free(root);

    /* a quarter of them in the same slot is not enough to give up */
    keys_for_one_slot(keys, MANY / 4, "q");
    for (i = MANY / 4; i < MANY; i++)
        sprintf(keys[i], "key%zu", i);
    root = object_of(keys, MANY);
    CHECK((root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, MANY));
    json_free(root);

    /* a key that comes too often counts like keys that share a slot */
    for (i = 0; i < MANY; i++)
        strcpy(keys[i], "same");
    root = object_of(keys, MANY);
    CHECK(!(root->tag & JSON_TAG_INDEX) && json_obj_size(root) == MANY);
    CHECK(json_obj_get(root, "same") == json_obj_val(root, 0) && json_obj_get(root, "sam") == NULL);
    json_free(root);

    /* keys as programs name them must never be taken for an attack: every
     * family gets its index at every size */
    for (f = 0; f < sizeof(families) / sizeof(families[0]); f++) {
        for (n = JSON_INDEX_MIN + 1; n <= 60000; n = n * 3 + 1) {
            char (*many)[KEY_SIZE] = malloc(n * sizeof(*many));

            for (i = 0; i < n; i++)
                sprintf(many[i], families[f], (unsigned)(f == 4 ? i * 2654435761u : i));
            root = object_of(many, n);
            CHECK((root->tag & JSON_TAG_INDEX) && lookups_right(root, many, n));
            json_free(root);
            free(many);
        }
    }

    /* the hash reads the bytes of the key and no others: under ASan, a
     * read outside these exact allocations stops the test */
    for (n = 0; n <= 40; n++) {
        bytes = malloc(n ? n : 1);
        memset(bytes, 'a', n);
        (void)hash_key(bytes, n);
        if (n > 0) {
            uint32_t h = hash_key(bytes, n);

            bytes[n - 1] = 'b';
            CHECK(hash_key(bytes, n) != h);     /* the last byte counts */
            bytes[n - 1] = 'a';
            bytes[0] = 'b';
            CHECK(hash_key(bytes, n) != h);     /* and so does the first */
            CHECK(hash_key(bytes, n - 1) != hash_key(bytes, n));
        }
        free(bytes);
    }

    printf("%s\n", failures ? "FAILED" : "index of large objects ok");
    return failures != 0;
}
