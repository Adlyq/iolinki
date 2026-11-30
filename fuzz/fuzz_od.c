/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file fuzz_od.c
 * @brief libFuzzer target: object-dictionary resolution and value codecs.
 *
 * The input is `index` (big endian), `subindex`, a length and value octets. The
 * harness resolves the entry against the standard table plus a small application
 * table, then runs the codec, default, read, write and restore paths on it.
 *
 * What the target asserts (in addition to the sanitizers):
 *  - a lookup either misses or returns an entry that is really in the merged
 *    namespace enumerated by `iolink_od_at(app, ...)`;
 *  - the enumeration is exact and closed under the lookup: `iolink_od_at()`
 *    fails exactly past `iolink_od_count(app)`, and every enumerated entry
 *    resolves back to itself with the same source;
 *  - codec and default output never exceed `IOLINK_OD_MAX_SIZE`;
 *  - the application storage is only touched through its declared width.
 *
 * Lookups materialise their result into a caller-owned object, so the harness
 * compares entry contents, never addresses.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "od_internal.h"

#define FUZZ_MAX_VALUE 12U
#define FUZZ_MAX_OUT IOLINK_OD_MAX_SIZE

static uint8_t g_scalar;
static uint8_t g_u16[2];
static uint8_t g_block[8];
static uint8_t g_block_len;

static const iolink_od_entry_t k_entries[] = {
    {
        .index = 0x0040U,
        .subindex = 0U,
        .max_subindex = 0U,
        .datatype = IOLINK_OD_DT_U8,
        .access = IOLINK_OD_ACCESS_RW,
        .write_semantics = IOLINK_OD_WRITE_VOLATILE,
        .storage = IOLINK_OD_STORAGE_VOLATILE,
        .handler = IOLINK_OD_HANDLER_NONE,
        .backend = IOLINK_OD_BACKEND_STORAGE,
        .u.storage = {.value = &g_scalar, .str_len = NULL},
        .range_min = 0U,
        .range_max = 255U,
        .scalar_default = 0U,
        .name = "fuzz.scalar",
    },
    {
        .index = 0x0041U,
        .subindex = 0U,
        .max_subindex = 0U,
        .datatype = IOLINK_OD_DT_U16,
        .access = IOLINK_OD_ACCESS_RW,
        .write_semantics = IOLINK_OD_WRITE_VOLATILE,
        .storage = IOLINK_OD_STORAGE_VOLATILE,
        .handler = IOLINK_OD_HANDLER_NONE,
        .backend = IOLINK_OD_BACKEND_STORAGE,
        .u.storage = {.value = g_u16, .str_len = NULL},
        .range_min = 0U,
        .range_max = 65535U,
        .scalar_default = 0U,
        .name = "fuzz.u16",
    },
    {
        .index = 0x0042U,
        .subindex = 0U,
        .max_subindex = 0U,
        .datatype = IOLINK_OD_DT_OCTET_STRING,
        .access = IOLINK_OD_ACCESS_RW,
        .write_semantics = IOLINK_OD_WRITE_VOLATILE,
        .storage = IOLINK_OD_STORAGE_VOLATILE,
        .handler = IOLINK_OD_HANDLER_NONE,
        .backend = IOLINK_OD_BACKEND_STORAGE,
        .u.storage = {.value = g_block, .str_len = &g_block_len},
        .block_len = sizeof(g_block),
        .capacity = sizeof(g_block),
        .name = "fuzz.block",
    },
};

/* Deliberately invalid capacity declaration: the protocol limit is larger than
 * the real buffer, so a non-empty write must be rejected instead of reaching
 * the copy. Kept out of the legal table so the legal entries stay writable. */
static const iolink_od_entry_t k_bad_capacity_entry[] = {
    {
        .index = 0x0043U,
        .subindex = 0U,
        .max_subindex = 0U,
        .datatype = IOLINK_OD_DT_OCTET_STRING,
        .access = IOLINK_OD_ACCESS_RW,
        .write_semantics = IOLINK_OD_WRITE_VOLATILE,
        .storage = IOLINK_OD_STORAGE_VOLATILE,
        .handler = IOLINK_OD_HANDLER_NONE,
        .backend = IOLINK_OD_BACKEND_STORAGE,
        .u.storage = {.value = g_block, .str_len = &g_block_len},
        .block_len = sizeof(g_block),
        .capacity = 2U,
        .name = "fuzz.bad-capacity",
    },
};

static const iolink_od_app_t k_app = {.entries = k_entries, .count = 3U};

/** @brief Is @p entry one of the effective entries of the merged namespace?
 *
 * A lookup no longer hands out a pointer into a table: the result is a copy
 * owned by the caller, so address identity is meaningless here. Both tables
 * are materialised with zeroed padding, so comparing whole objects is exact.
 */
static bool in_namespace(const iolink_od_app_t* app, const iolink_od_entry_t* entry)
{
    const size_t count = iolink_od_count(app);
    for (size_t i = 0U; i < count; i++) {
        iolink_od_entry_t candidate;
        iolink_od_source_t source;
        if (!iolink_result_succeeded(iolink_od_at(app, i, &candidate, &source))) {
            abort(); /* a numbered entry must be materialisable */
        }
        if (memcmp(&candidate, entry, sizeof(candidate)) == 0) {
            return true;
        }
    }
    return false;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 4U) {
        return 0;
    }

    /* Deterministic reproduction: the application storage is part of the state
     * a crash input depends on. */
    g_scalar = 0U;
    (void) memset(g_u16, 0, sizeof(g_u16));
    (void) memset(g_block, 0, sizeof(g_block));
    g_block_len = 0U;

    const uint16_t index = (uint16_t) (((uint16_t) data[0] << 8) | (uint16_t) data[1]);
    const uint8_t subindex = data[2];
    size_t len = data[3];
    if (len > FUZZ_MAX_VALUE) {
        len = FUZZ_MAX_VALUE;
    }
    if (len > (size - 4U)) {
        len = size - 4U;
    }
    const uint8_t* value = data + 4U;

    /* The merged namespace boundary is exact, and the enumeration is closed
     * under the lookup: every enumerated entry resolves back to itself with the
     * same source. */
    const size_t namespace_count = iolink_od_count(&k_app);
    iolink_od_entry_t last;
    if ((namespace_count > 0U) &&
        !iolink_result_succeeded(iolink_od_at(&k_app, namespace_count - 1U, &last, NULL))) {
        abort();
    }
    iolink_od_entry_t past_end;
    if (iolink_result_succeeded(iolink_od_at(&k_app, namespace_count, &past_end, NULL))) {
        abort();
    }
    for (size_t i = 0U; i < namespace_count; i++) {
        iolink_od_entry_t enumerated;
        iolink_od_entry_t resolved;
        iolink_od_source_t source;
        iolink_od_source_t resolved_source;
        if (!iolink_result_succeeded(iolink_od_at(&k_app, i, &enumerated, &source))) {
            abort();
        }
        if (!iolink_result_succeeded(iolink_od_find(&k_app, enumerated.index, enumerated.subindex,
                                                    &resolved, &resolved_source))) {
            abort();
        }
        if ((memcmp(&enumerated, &resolved, sizeof(enumerated)) != 0) ||
            (source != resolved_source)) {
            abort();
        }
    }

    iolink_od_entry_t found;
    const iolink_od_entry_t* entry = NULL;
    if (iolink_result_succeeded(iolink_od_find(&k_app, index, subindex, &found, NULL))) {
        entry = &found;
        if (!in_namespace(&k_app, entry)) {
            /* A lookup must never invent an entry. */
            abort();
        }
    }

    (void) iolink_od_is_ds(&k_app, index, subindex);
    (void) iolink_od_ds_count_app(&k_app);
    (void) iolink_od_ds_at_app(&k_app, (size_t) index);

    if (entry == NULL) {
        /* Most 16-bit indices miss both tables. Fall back to an application
         * entry — those are STORAGE-backed, so every input also drives the
         * read/write/restore paths (the standard table is handler-only and
         * would answer NOT_HANDLED there). */
        entry = &k_entries[(size_t) data[0] % k_app.count];
    }

    uint8_t out[FUZZ_MAX_OUT];
    uint32_t decoded = 0U;

    (void) iolink_od_check_value(entry, NULL, value, len);
    (void) iolink_od_decode(entry, value, len, &decoded);
    (void) iolink_od_encode(entry, decoded, out, sizeof(out));

    if (iolink_od_default(entry, out, sizeof(out)).len > (int) IOLINK_OD_MAX_SIZE) {
        abort();
    }

    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &k_app, .self_ref = &cell};
    const iolink_result_t written = iolink_od_write_value(&ctx, entry, subindex, value, len);
    /* The block entry is identified by index, not address: a lookup hit is a
     * caller-owned copy. */
    const bool block_entry = (entry->index == k_entries[2].index);

    if (iolink_result_succeeded(written)) {
        /* A successful write must be observable through the read path: the copy
         * is only reachable when the entry declares a real capacity. */
        uint8_t echo[FUZZ_MAX_OUT];
        const iolink_result_t read_back =
            iolink_od_read_value(&ctx, entry, subindex, echo, sizeof(echo));

        if (!iolink_result_succeeded(read_back)) {
            abort();
        }
        if (block_entry) {
            if (read_back.len != len) {
                abort();
            }
            if ((len > 0U) && (memcmp(echo, value, len) != 0)) {
                abort();
            }
            if (g_block_len != len) {
                abort();
            }
        }
    }

    const iolink_result_t restored = iolink_od_restore_value(&ctx, entry, subindex, value, len);

    /* The restore path writes the length metadata too, so check it here: the
     * bad-capacity case below clears the length on purpose and would hide a
     * restore that stored a wrong value. */
    if (g_block_len > sizeof(g_block)) {
        abort();
    }
    if (block_entry && iolink_result_succeeded(restored) && (g_block_len != len)) {
        abort();
    }

    /* 非法容量声明：非空输入必须被拒绝，且不更新长度元数据。 */
    iolink_od_ctx_t bad_ctx = {.app = &k_app, .self_ref = &cell};
    g_block_len = 0U;
    const iolink_result_t bad_written =
        iolink_od_write_value(&bad_ctx, &k_bad_capacity_entry[0], subindex, value, len);

    if ((len > k_bad_capacity_entry[0].capacity) && iolink_result_succeeded(bad_written)) {
        abort();
    }
    if ((len > k_bad_capacity_entry[0].capacity) && (g_block_len != 0U)) {
        abort();
    }

    if (g_block_len > sizeof(g_block)) {
        /* The OctetString length variable must never leave its buffer. */
        abort();
    }
    return 0;
}
