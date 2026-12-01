/*
 * The index of large objects, tested from the inside: hijson.c is compiled
 * into this file, to reach its hash function and the mark on an object.
 *
 * What cannot be seen from outside is whether an object has an index, and
 * what happens with keys chosen to share one slot of the table. The parser
 * must then leave the index out, and every lookup must still be right.
 *
 * Also from the inside: the test on eight bytes of a string at a time must
 * say what the table says of each byte.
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

static int by_hash(const void *a, const void *b)
{
    uint32_t x = hash_key(a, strlen(a)), y = hash_key(b, strlen(b));

    return x < y ? -1 : x > y;
}

/* Two keys with the same hash share the slot they start from and the bits a
 * slot keeps of a hash. Only the keys themselves tell them apart. */
static void test_same_hash(void)
{
    enum { N = 300000 };
    static char keys[MANY][KEY_SIZE];
    char (*many)[KEY_SIZE] = malloc(N * sizeof(*many));
    json_val *root;
    size_t i, pairs = 0;

    for (i = 0; i < N; i++)
        sprintf(many[i], "h%zu", i);
    qsort(many, N, sizeof(*many), by_hash);
    for (i = 0; i + 1 < N && pairs < MANY / 4; i++) {
        if (hash_key(many[i], strlen(many[i])) == hash_key(many[i + 1], strlen(many[i + 1]))) {
            strcpy(keys[pairs * 2], many[i]);
            strcpy(keys[pairs * 2 + 1], many[i + 1]);
            pairs++;
            i++;
        }
    }
    CHECK(pairs >= 2);      /* or this test tests nothing */
    for (i = pairs * 2; i < MANY; i++)
        sprintf(keys[i], "key%zu", i);
    root = object_of(keys, MANY);
    CHECK((root->tag & JSON_TAG_INDEX) && lookups_right(root, keys, MANY));
    json_free(root);
    free(many);
}

/* word_has_special() against the table: every byte value at every place
 * among plain bytes, two of them together, and words of any bytes. */
static void test_words(void)
{
    uint64_t state = 88172645463325252u, w;
    unsigned char b[8];
    unsigned c, c2;
    size_t at, at2, i, wrong = 0;

    for (c = 0; c < 256; c++) {
        for (at = 0; at < 8; at++) {
            memset(b, 'a' + (int)at, 8);
            b[at] = (unsigned char)c;
            memcpy(&w, b, 8);
            wrong += word_has_special(w) != (special[c] != 0);
            for (c2 = 0; c2 < 256; c2 += 3) {
                at2 = (at + 1 + c2 % 7) % 8;
                b[at2] = (unsigned char)c2;
                memcpy(&w, b, 8);
                wrong += word_has_special(w) != (special[c] || special[c2]);
                b[at2] = 'z';
            }
        }
    }
    for (i = 0; i < 2000000; i++) {
        bool any = false;

        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        w = i % 3 ? state & 0x7f7f7f7f7f7f7f7fu : state;    /* mostly ASCII, to meet plain words */
        w = i % 5 ? w | 0x2020202020202020u : w;
        memcpy(b, &w, 8);
        for (at = 0; at < 8; at++)
            any = any || special[b[at]];
        wrong += word_has_special(w) != any;
    }
    CHECK(wrong == 0);
    memcpy(&w, "plain 78", 8);
    CHECK(!word_has_special(w));
    memcpy(&w, "\x7f~ !#[]{", 8);
    CHECK(!word_has_special(w));    /* the neighbours of what is special */
}

/* utf8_len() against utf8_decode(), which is tested from outside: every
 * first, second and third byte, with a few fourth ones, where there is room
 * to look at four bytes at once and where there is not. */
static void test_utf8_len(void)
{
    static const unsigned char last[] = {0x00, 0x7f, 0x80, 0xa9, 0xbf, 0xc3, 0xff};
    unsigned char s[8];
    unsigned b0, b1, b2, k;
    size_t wrong = 0;

    memset(s, 'a', sizeof(s));
    for (b0 = 0x80; b0 < 0x100; b0++) {
        for (b1 = 0; b1 < 0x100; b1++) {
            for (b2 = 0; b2 < 0x100; b2 += (b2 >= 0x7e && b2 < 0xc2) ? 1 : 5) {
                s[0] = (unsigned char)b0, s[1] = (unsigned char)b1, s[2] = (unsigned char)b2;
                for (k = 0; k < sizeof(last); k++) {
                    s[3] = last[k];
                    wrong += utf8_len((char *)s, (char *)s + 4) != utf8_decode((char *)s, (char *)s + 4, NULL);
                }
                wrong += utf8_len((char *)s, (char *)s + 3) != utf8_decode((char *)s, (char *)s + 3, NULL);
                wrong += utf8_len((char *)s, (char *)s + 2) != utf8_decode((char *)s, (char *)s + 2, NULL);
                wrong += utf8_len((char *)s, (char *)s + 1) != 0;
            }
        }
    }
    CHECK(wrong == 0);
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

    test_same_hash();
    test_words();
    test_utf8_len();

    printf("%s\n", failures ? "FAILED" : "index of large objects ok");
    return failures != 0;
}
