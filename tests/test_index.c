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

/* A key that comes many times takes one slot, which the last of them ends
 * up with. Entered every time, these would use up the steps a table may
 * take to build, and the object would be left without its index. */
static void test_repeated_keys(void)
{
    enum { DISTINCT = 200, REPEATS = 3000 };
    char *text = malloc((DISTINCT + REPEATS) * 16 + 3);
    size_t len = 0, i, wrong = 0;
    json_val *root;
    char key[16];

    text[len++] = '{';
    for (i = 0; i < DISTINCT + REPEATS; i++)    /* k0 to k199, then k7 and k150 in turn */
        len += (size_t)sprintf(text + len, "%s\"k%zu\":%zu", i ? "," : "",
                               i < DISTINCT ? i : i % 2 ? 7 : (size_t)150, i);
    text[len++] = '}';
    root = json_parse(text, len, 0, NULL);
    CHECK(root != NULL && (root->tag & JSON_TAG_INDEX) && json_obj_size(root) == DISTINCT + REPEATS);
    for (i = 0; i < DISTINCT; i++) {
        /* k7 last comes at the last place, which is odd, and k150 before it */
        size_t last = i == 7 ? DISTINCT + REPEATS - 1 : i == 150 ? DISTINCT + REPEATS - 2 : i;

        sprintf(key, "k%zu", i);
        wrong += json_obj_get(root, key) != json_obj_val(root, last);
    }
    CHECK(wrong == 0 && json_obj_get(root, "k200") == NULL);
    json_free(root);
    free(text);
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

/* A number of many bits, for the check of the table of powers: 32 bits to
 * a limb, the lowest first. */
typedef struct big {
    uint32_t limb[40];
    int      n;
} big;

static void big_set(big *b, uint64_t hi, uint64_t lo)
{
    memset(b, 0, sizeof(*b));
    b->limb[0] = (uint32_t)lo, b->limb[1] = (uint32_t)(lo >> 32);
    b->limb[2] = (uint32_t)hi, b->limb[3] = (uint32_t)(hi >> 32);
    b->n = 4;
}

static void big_mul(big *b, uint32_t k)
{
    uint64_t carry = 0;
    int i;

    for (i = 0; i < b->n; i++) {
        carry += (uint64_t)b->limb[i] * k;
        b->limb[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry != 0)
        b->limb[b->n++] = (uint32_t)carry;
}

static int big_bits(const big *b)
{
    int i = b->n - 1, bits;
    uint32_t top;

    while (i > 0 && b->limb[i] == 0)
        i--;
    for (bits = 32 * i, top = b->limb[i]; top != 0; top >>= 1)
        bits++;
    return bits;
}

/* The 64 bits of `b` from bit `from` up; bits below bit 0 are zeros. */
static uint64_t big_get(const big *b, int from)
{
    uint64_t v = 0;
    int i;

    for (i = 0; i < 64; i++) {
        int bit = from + i;

        if (bit >= 0 && bit / 32 < b->n && (b->limb[bit / 32] >> (bit % 32) & 1))
            v |= (uint64_t)1 << i;
    }
    return v;
}

/* Every row of the table of powers of ten against what it is said to be:
 * the first 128 bits of 10^e, which are those of 5^e, rounded down. */
static void test_pow10_table(void)
{
    size_t wrong = 0;
    long e, i;

    for (e = POW10_FIRST; e <= POW10_LAST; e++) {
        const uint64_t *row = pow10_bits[e - POW10_FIRST];
        big low, high;
        int bits;

        if (e >= 0) {
            /* 5^e itself, and its first 128 bits */
            big_set(&low, 0, 1);
            for (i = 0; i < e; i++)
                big_mul(&low, 5);
            bits = big_bits(&low);
            wrong += row[0] != big_get(&low, bits - 64) || row[1] != big_get(&low, bits - 128);
        } else {
            /* t = floor(2^L / 5^-e) for the L that leaves it 128 bits:
             * t * 5^-e < 2^L <= (t + 1) * 5^-e, so the second product is
             * one bit longer than the first */
            big_set(&low, row[0], row[1]);
            big_set(&high, row[0], row[1] + 1);
            for (i = 0; i < -e; i++) {
                big_mul(&low, 5);
                big_mul(&high, 5);
            }
            wrong += big_bits(&high) != big_bits(&low) + 1;
        }
        wrong += !(row[0] >> 63);
        /* one is added to some rows where they are used: it never carries */
        wrong += row[1] == UINT64_MAX;
    }
    CHECK(wrong == 0);
}

/* decimal_to_double() against strtod(), for numbers of every length and
 * every power of ten that a double reaches, and a little beyond. */
static void test_decimal_to_double(void)
{
    uint64_t x = 88172645463325252ull;
    size_t i, wrong = 0, unknown = 0;
    char text[64];
    double d, want;

    for (i = 0; i < 300000; i++) {
        uint64_t w;
        long q;

        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        w = x >> (x >> 58);
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        q = (long)(x % 700) - 360;
        snprintf(text, sizeof(text), "%llue%ld", (unsigned long long)w, q);
        want = strtod(text, NULL);
        if (!decimal_to_double(w, q, &d))
            unknown++;
        else
            wrong += memcmp(&d, &want, sizeof(d)) != 0;
    }
    CHECK(wrong == 0);
    CHECK(unknown == 0);    /* it happens, but far less often than this */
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

    /* a key that comes again and again takes one slot: it costs nothing */
    for (i = 0; i < MANY; i++)
        strcpy(keys[i], "same");
    root = object_of(keys, MANY);
    CHECK((root->tag & JSON_TAG_INDEX) && json_obj_size(root) == MANY);
    CHECK(json_obj_get(root, "same") == json_obj_val(root, MANY - 1) && json_obj_get(root, "sam") == NULL);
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
    test_repeated_keys();
    test_words();
    test_utf8_len();
    test_pow10_table();
    test_decimal_to_double();

    printf("%s\n", failures ? "FAILED" : "index of large objects ok");
    return failures != 0;
}
