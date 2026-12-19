/* libFuzzer harness: registry hive payload records.
 *
 * Input is the payload of a .hive file (what follows the 4096-byte header),
 * read from disk at boot. hive_parse_payload (src/kernel/registry_hive_parse.c)
 * is the registry's one reader of it: run first with no visitor, as the
 * validation pass, then with a visitor, as the load pass. Contract: no input
 * reads outside the buffer or recurses past HIVE_MAX_PARSE_DEPTH, the two
 * passes agree, and every name and value handed to the visitor is in bounds.
 * hive_payload_names_once finds one name twice in a key exactly where there is one.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "registry.h"
#include "kernel/nt/nls_cp.h"

static uint32_t g_values;

/* The names of a small input, each with its key and kind, compared pair by pair. */
#define NAMES 64
static struct { uintptr_t key; int kind; char name[REG_MAX_KEY_NAME + REG_MAX_VALUE_NAME + 1]; } g_name[NAMES];
static uint32_t g_names;
static uintptr_t g_keys;
static int g_twice;

static int same_name(const char *a, const char *b)
{
    uint32_t ca, cb;

    do {
        ca = nls_name_fold_next(&a);
        cb = nls_name_fold_next(&b);
    } while (ca == cb && ca != 0);
    return ca == cb;
}

static void note_name(const void *key, int kind, const char *name)
{
    uint32_t i;

    if (g_names >= NAMES)
        return;
    for (i = 0; i < g_names; i++)
        if (g_name[i].key == (uintptr_t)key && g_name[i].kind == kind && same_name(g_name[i].name, name))
            g_twice = 1;
    g_name[g_names].key = (uintptr_t)key;
    g_name[g_names].kind = kind;
    strcpy(g_name[g_names++].name, name);
}

static void *on_key(void *ctx, void *parent, const char *name)
{
    (void)ctx;
    if (strlen(name) > REG_MAX_KEY_NAME)
        abort();
    note_name(parent, 0, name);
    return (void *)++g_keys;
}

static int on_value(void *ctx, void *key, const char *name, uint32_t type,
                    const uint8_t *data, uint32_t size)
{
    static uint8_t sink[REG_MAX_VALUE_SIZE];

    (void)ctx; (void)type;
    if (strlen(name) > REG_MAX_VALUE_NAME || size > REG_MAX_VALUE_SIZE)
        abort();
    note_name(key, 1, name);
    memcpy(sink, data, size);   /* ASan: the span is inside the input */
    g_values++;
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint64_t slot[4u * NAMES];
    hive_visitor_t vis = { on_key, on_value, (void *)0 };
    uint32_t keys, values, keys2, values2;

    if (size > HIVE_MAX_DATA_SIZE)
        return 0;
    if (size >= sizeof(hive_header_t))
        (void)hive_header_fields_ok((const hive_header_t *)data);

    if (hive_parse_payload(data, (uint32_t)size, (void *)0, (const hive_visitor_t *)0,
                           &keys, &values) != 0)
        return 0;
    if (hive_validate_payload(data, (uint32_t)size, keys, values, (uint32_t *)0,
                              (uint32_t *)0) != 0)
        abort();
    g_values = g_names = 0;
    g_twice = 0;
    g_keys = 1;
    if (hive_parse_payload(data, (uint32_t)size, (void *)g_keys, &vis, &keys2, &values2) != 0 ||
        keys2 != keys || values2 != values || g_values != values)
        abort();
    /* The kernel's check by hashes finds what comparing every pair does. */
    memset(slot, 0, sizeof(slot));
    if (keys + values <= NAMES &&
        (hive_payload_names_once(data, (uint32_t)size, slot, 4u * NAMES) != 0) != g_twice)
        abort();
    return 0;
}
