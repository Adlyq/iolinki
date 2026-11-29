/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_od_validate.c
 * @brief 应用对象字典表初始化期自检（od_validate_app）的单元测试。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include "iolinki/protocol.h"
#include "od_internal.h"

/* --- 合法的应用值与后端 ------------------------------------------------ */

static uint16_t g_scalar;
static uint8_t g_buf[16];
static uint8_t g_len;

static iolink_result_t h_read(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                              uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    if (cap < 1U) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    out[0] = 0U;
    return iolink_result_ok(1U);
}

static iolink_result_t h_write(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                               uint8_t subindex, const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    (void) data;
    (void) len;
    return iolink_result_ok(0U);
}

/* validate 返回结果，on_change 只是提交后通知（void）。 */
static iolink_result_t h_hook(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                              const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    return iolink_result_ok(0U);
}

static void h_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                     const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
}

enum
{
    IDX_SCALAR = 0,
    IDX_BYTES = 1,
    IDX_HANDLER = 2,
    VALID_COUNT = 3
};

static const iolink_od_entry_t k_valid_table[] = {
    IOLINK_OD_STORAGE_SCALAR(0x0100U, &g_scalar, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "ValidScalar", NULL,
                             NULL),
    IOLINK_OD_STORAGE_BYTES(0x0101U, g_buf, sizeof(g_buf), &g_len, IOLINK_OD_ACCESS_RW,
                            IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 16U, "ValidBytes",
                            NULL, NULL),
    IOLINK_OD_HANDLER_SCALAR(0x0102U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFU, 0U, "ValidHandler", h_read,
                             h_write, NULL, NULL),
};

/** @brief 单表项应用表。 */
static int validate_one(const iolink_od_entry_t* entry)
{
    iolink_od_app_t app;

    app.entries = entry;
    app.count = 1U;
    return od_validate_app(&app);
}

static void test_null_and_empty(void** state)
{
    (void) state;
    iolink_od_app_t app;

    assert_int_equal(od_validate_app(NULL), OD_VALIDATE_OK);

    app.entries = NULL;
    app.count = 0U;
    assert_int_equal(od_validate_app(&app), OD_VALIDATE_OK);
}

static void test_table_malformed(void** state)
{
    (void) state;
    iolink_od_app_t app;

    app.entries = NULL;
    app.count = 1U;
    assert_int_equal(od_validate_app(&app), OD_VALIDATE_ERR_TABLE);
}

static void test_valid_table(void** state)
{
    (void) state;
    iolink_od_app_t app;

    for (size_t i = 0U; i < (size_t) VALID_COUNT; i++) {
        assert_int_equal(validate_one(&k_valid_table[i]), OD_VALIDATE_OK);
    }

    app.entries = k_valid_table;
    app.count = (size_t) VALID_COUNT;
    assert_int_equal(od_validate_app(&app), OD_VALIDATE_OK);
}

static void test_handler_none(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.handler = (uint8_t) IOLINK_OD_HANDLER_SYSTEM_COMMAND;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_HANDLER_NONE);
}

static void test_datatype(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.datatype = (uint8_t) IOLINK_OD_DT_COUNT;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_DATATYPE);
}

static void test_access(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.access = 0U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_ACCESS);
}

static void test_semantics(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.write_semantics = 99U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_SEMANTICS);
}

static void test_storage_bits(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.storage = 0x04U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_STORAGE_BITS);
}

static void test_trigger_storage(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.write_semantics = (uint8_t) IOLINK_OD_WRITE_TRIGGER;
    entry.storage = (uint8_t) IOLINK_OD_STORAGE_DS;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_TRIGGER_STORAGE);
}

static void test_bytes_unbounded(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_BYTES];

    entry.block_len = 0U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_BYTES_UNBOUNDED);
}

static void test_ro_hooks(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.access = (uint8_t) IOLINK_OD_ACCESS_RO;
    entry.on_change = h_change;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_RO_HOOK);

    entry.on_change = NULL;
    entry.validate = h_hook;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_RO_HOOK);
}

static void test_range(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.range_min = 10U;
    entry.range_max = 5U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_RANGE);

    entry.range_min = 0U;
    entry.range_max = 10U;
    entry.scalar_default = 11U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_DEFAULT_RANGE);
}

static void test_backend(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.backend = 2U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_BACKEND);
}

static void test_storage_null(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.u.storage.value = NULL;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_STORAGE_NULL);

    entry = k_valid_table[IDX_BYTES];
    entry.u.storage.str_len = NULL;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_STORAGE_NULL);
}

static void test_handler_functions(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_HANDLER];

    /* 方向由回调推导：缺一条回调只是少一个方向，不是畸形表。 */
    entry.u.handler.read = NULL;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_OK);

    entry = k_valid_table[IDX_HANDLER];
    entry.u.handler.write = NULL;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_OK);

    /* 两条都缺：没有任何有效方向。 */
    entry.u.handler.read = NULL;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_ACCESS);
}

static void test_duplicate(void** state)
{
    (void) state;
    iolink_od_entry_t entries[2];
    iolink_od_app_t app;

    entries[0] = k_valid_table[IDX_SCALAR];
    entries[1] = k_valid_table[IDX_SCALAR];
    app.entries = entries;
    app.count = 2U;
    assert_int_equal(od_validate_app(&app), OD_VALIDATE_ERR_DUPLICATE);
}

static void test_std_index(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_SCALAR];

    entry.index = 0x0024U;
    assert_int_equal(validate_one(&entry), OD_VALIDATE_ERR_STD_INDEX);
}

/* --- 运行期写入：validate 是唯一拒绝点 --------------------------------- */

static uint16_t g_runtime_value;
static unsigned g_runtime_validates;
static unsigned g_runtime_changes;

/** @brief 只接受 <= 0x00FF 的写入；其余按范围错误拒绝。 */
static iolink_result_t runtime_validate(iolink_app_t* IOLINK_NULLABLE self,
                                        const iolink_od_entry_t* entry, const uint8_t* data,
                                        size_t len)
{
    (void) self;
    (void) entry;
    g_runtime_validates++;
    if ((len == 2U) && (data[0] == 0U)) {
        return iolink_result_ok(0U);
    }
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
}

static void runtime_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                           const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_runtime_changes++;
}

static void test_reject_has_no_side_effects(void** state)
{
    (void) state;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0103U, &g_runtime_value, IOLINK_OD_ACCESS_RW,
                                 IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU,
                                 0U, "RuntimeReject", runtime_validate, runtime_change),
    };
    iolink_od_app_t app = {.entries = entries, .count = 1U};
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    const uint8_t rejected_wire[2] = {0x12U, 0x34U};
    const uint8_t accepted_wire[2] = {0x00U, 0x07U};

    g_runtime_value = 0x1111U;
    g_runtime_validates = 0U;
    g_runtime_changes = 0U;

    /* validate 拒绝：不写后端，也不调用 on_change。 */
    assert_int_equal(iolink_od_write_value(&ctx, &entries[0], 0U, rejected_wire, 2U).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(g_runtime_validates, 1U);
    assert_int_equal(g_runtime_changes, 0U);
    assert_int_equal(g_runtime_value, 0x1111U);

    /* 正控制：同一表项接受写入并通知一次，证明上面的哨兵确实会被修改。 */
    assert_true(
        iolink_result_succeeded(iolink_od_write_value(&ctx, &entries[0], 0U, accepted_wire, 2U)));
    assert_int_equal(g_runtime_validates, 2U);
    assert_int_equal(g_runtime_changes, 1U);
    assert_int_equal(g_runtime_value, 0x0007U);
}

/* --- 方向推导、容量与索引归属的自检边界 -------------------------------- */

/* TRIGGER 的动作来自 on_change：默认值不参与值存储，因此不受动作取值范围约束。 */
static void test_trigger_accepts_out_of_range_default(void** state)
{
    (void) state;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_HANDLER_SCALAR(0x0110U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_TRIGGER,
                                 IOLINK_OD_STORAGE_VOLATILE, 1U, 1U, 0U, "Teach", NULL, NULL, NULL,
                                 h_change),
    };

    assert_int_equal(validate_one(&entries[0]), OD_VALIDATE_OK);
}

/* TRIGGER 绑定了永不执行的写后端是矛盾描述；缺动作则是无方向项。 */
static void test_trigger_rejects_write_and_missing_action(void** state)
{
    (void) state;
    static const iolink_od_entry_t bound_write[] = {
        IOLINK_OD_HANDLER_SCALAR(0x0111U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_TRIGGER,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "TeachWrite", h_read,
                                 h_write, NULL, h_change),
    };
    static const iolink_od_entry_t no_action[] = {
        IOLINK_OD_HANDLER_SCALAR(0x0112U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_TRIGGER,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "TeachNoAction", h_read,
                                 NULL, NULL, NULL),
    };

    assert_int_equal(validate_one(&bound_write[0]), OD_VALIDATE_ERR_TRIGGER_WRITE);
    assert_int_equal(validate_one(&no_action[0]), OD_VALIDATE_ERR_TRIGGER_ACTION);
}

/* 范围上限必须能被该 datatype 的 codec 表示。宏构造器在编译期拒绝超上限，
 * 这里用裸表项覆盖绕过宏的手工表；合法上限保持接受。 */
static void test_codec_range_upper_bound(void** state)
{
    (void) state;
    static uint8_t u8_value;
    static uint16_t u16_value;
    iolink_od_entry_t u8 = {.index = 0x0123U,
                            .datatype = IOLINK_OD_DT_U8,
                            .access = IOLINK_OD_ACCESS_RW,
                            .write_semantics = IOLINK_OD_WRITE_VOLATILE,
                            .storage = IOLINK_OD_STORAGE_VOLATILE,
                            .handler = IOLINK_OD_HANDLER_NONE,
                            .backend = IOLINK_OD_BACKEND_STORAGE,
                            .u.storage = {.value = &u8_value, .str_len = NULL},
                            .range_min = 0U,
                            .range_max = 256U,
                            .scalar_default = 0U,
                            .name = "U8OverCodec"};
    iolink_od_entry_t u16 = {.index = 0x0124U,
                             .datatype = IOLINK_OD_DT_U16,
                             .access = IOLINK_OD_ACCESS_RW,
                             .write_semantics = IOLINK_OD_WRITE_VOLATILE,
                             .storage = IOLINK_OD_STORAGE_VOLATILE,
                             .handler = IOLINK_OD_HANDLER_NONE,
                             .backend = IOLINK_OD_BACKEND_STORAGE,
                             .u.storage = {.value = (uint8_t*) &u16_value, .str_len = NULL},
                             .range_min = 0U,
                             .range_max = 65536U,
                             .scalar_default = 0U,
                             .name = "U16OverCodec"};

    assert_int_equal(validate_one(&u8), OD_VALIDATE_ERR_RANGE);
    assert_int_equal(validate_one(&u16), OD_VALIDATE_ERR_RANGE);

    u8.range_max = 255U;
    u16.range_max = 65535U;
    assert_int_equal(validate_one(&u8), OD_VALIDATE_OK);
    assert_int_equal(validate_one(&u16), OD_VALIDATE_OK);
}

/* STORAGE 后端同样以 on_change 作为 TRIGGER 的动作：缺动作是非法表项；
 * 补上动作后合法，值不写入后端。 */
static void test_storage_trigger_requires_action(void** state)
{
    (void) state;
    static uint8_t trigger_value;
    iolink_od_entry_t trigger = {.index = 0x0125U,
                                 .datatype = IOLINK_OD_DT_U8,
                                 .access = IOLINK_OD_ACCESS_RW,
                                 .write_semantics = IOLINK_OD_WRITE_TRIGGER,
                                 .storage = IOLINK_OD_STORAGE_VOLATILE,
                                 .handler = IOLINK_OD_HANDLER_NONE,
                                 .backend = IOLINK_OD_BACKEND_STORAGE,
                                 .u.storage = {.value = &trigger_value, .str_len = NULL},
                                 .range_min = 0U,
                                 .range_max = 255U,
                                 .scalar_default = 0U,
                                 .name = "StorageTeach"};

    assert_int_equal(validate_one(&trigger), OD_VALIDATE_ERR_TRIGGER_ACTION);

    trigger.on_change = h_change;
    assert_int_equal(validate_one(&trigger), OD_VALIDATE_OK);
}

/* HANDLER 的 access 只承载锁策略：锁定只读对象是合法组合，方向由回调推导。 */
static void test_handler_read_only_lock_is_legal(void** state)
{
    (void) state;
    iolink_od_entry_t entry = k_valid_table[IDX_HANDLER];

    entry.access = (uint8_t) IOLINK_OD_ACCESS_LOCK_PARAM;
    entry.u.handler.write = NULL;

    assert_int_equal(validate_one(&entry), OD_VALIDATE_OK);
}

/* BOOL 的 codec 上限是 1：范围越界与默认值越界各报一个原因。 */
static void test_bool_bounds(void** state)
{
    (void) state;
    static uint8_t bool_value;
    const iolink_od_entry_t range_bad = {.index = 0x0113U,
                                         .datatype = IOLINK_OD_DT_BOOL,
                                         .access = IOLINK_OD_ACCESS_RW,
                                         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
                                         .storage = IOLINK_OD_STORAGE_VOLATILE,
                                         .handler = IOLINK_OD_HANDLER_NONE,
                                         .backend = IOLINK_OD_BACKEND_STORAGE,
                                         .u.storage = {.value = &bool_value, .str_len = NULL},
                                         .range_min = 0U,
                                         .range_max = 2U,
                                         .name = "BoolRange"};
    iolink_od_entry_t default_bad = range_bad;

    default_bad.range_max = 1U;
    default_bad.scalar_default = 2U;

    assert_int_equal(validate_one(&range_bad), OD_VALIDATE_ERR_BOOL_RANGE);
    assert_int_equal(validate_one(&default_bad), OD_VALIDATE_ERR_DEFAULT_RANGE);
}

/* 字节串容量：缺容量、协议上限超出容量、初始长度超出两者之一都不接受。 */
static void test_bytes_capacity_bounds(void** state)
{
    (void) state;
    static uint8_t buffer[8];
    static uint8_t length;
    const iolink_od_entry_t no_capacity = {.index = 0x0114U,
                                           .datatype = IOLINK_OD_DT_OCTET_STRING,
                                           .access = IOLINK_OD_ACCESS_RW,
                                           .write_semantics = IOLINK_OD_WRITE_VOLATILE,
                                           .storage = IOLINK_OD_STORAGE_VOLATILE,
                                           .handler = IOLINK_OD_HANDLER_NONE,
                                           .backend = IOLINK_OD_BACKEND_STORAGE,
                                           .u.storage = {.value = buffer, .str_len = &length},
                                           .block_len = 4U,
                                           .name = "NoCapacity"};
    iolink_od_entry_t block_over_capacity = no_capacity;
    /* 初始长度只越过 capacity（无协议上限），与下面的"只越过 block_len"分开。 */
    iolink_od_entry_t initial_len_over_capacity = no_capacity;
    /* 初始长度只越过 block_len：物理缓冲与声明容量都够 5 字节。 */
    iolink_od_entry_t initial_len_over_block = no_capacity;

    block_over_capacity.capacity = 2U;
    /* 只读且不声明协议上限，容量 4 < 初始长度 5：只有容量这一条越界。 */
    initial_len_over_capacity.access = IOLINK_OD_ACCESS_RO;
    initial_len_over_capacity.block_len = 0U;
    initial_len_over_capacity.capacity = 4U;
    initial_len_over_block.block_len = 4U;
    initial_len_over_block.capacity = sizeof(buffer);
    length = 5U;

    assert_int_equal(validate_one(&no_capacity), OD_VALIDATE_ERR_CAPACITY);
    assert_int_equal(validate_one(&block_over_capacity), OD_VALIDATE_ERR_CAPACITY);
    assert_int_equal(validate_one(&initial_len_over_capacity), OD_VALIDATE_ERR_INITIAL_LEN);
    assert_int_equal(validate_one(&initial_len_over_block), OD_VALIDATE_ERR_INITIAL_LEN);

    length = 4U;
    assert_int_equal(validate_one(&initial_len_over_capacity), OD_VALIDATE_OK);
    assert_int_equal(validate_one(&initial_len_over_block), OD_VALIDATE_OK);
}

/* 非法 access：未知位、只读带锁、HANDLER 携带方向位都按 ACCESS_BITS 拒绝。 */
static void test_access_bits(void** state)
{
    (void) state;
    iolink_od_entry_t storage_unknown = k_valid_table[IDX_SCALAR];
    iolink_od_entry_t storage_ro_locked = k_valid_table[IDX_SCALAR];
    iolink_od_entry_t handler_direction = k_valid_table[IDX_HANDLER];

    storage_unknown.access = (uint8_t) (IOLINK_OD_ACCESS_RW | 0x08U);
    assert_int_equal(validate_one(&storage_unknown), OD_VALIDATE_ERR_ACCESS_BITS);

    storage_ro_locked.access = (uint8_t) (IOLINK_OD_ACCESS_RO | IOLINK_OD_ACCESS_LOCK_PARAM);
    assert_int_equal(validate_one(&storage_ro_locked), OD_VALIDATE_ERR_LOCK_BITS);

    handler_direction.access = (uint8_t) (IOLINK_OD_ACCESS_LOCK_PARAM | IOLINK_OD_ACCESS_WRITE);
    assert_int_equal(validate_one(&handler_direction), OD_VALIDATE_ERR_ACCESS_BITS);
}

/* 保留索引与 DS 多子索引：应用表不接受的声明必须在自检里报明确原因。 */
static void test_reserved_and_ds_subindex(void** state)
{
    (void) state;
    static uint8_t storage_value;
    static uint8_t storage_len;
    static const iolink_od_entry_t reserved[] = {
        IOLINK_OD_HANDLER_SCALAR(0x0103U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFU, 0U, "Reserved", h_read,
                                 h_write, NULL, NULL),
    };
    iolink_od_entry_t reserved_entry = reserved[0];
    iolink_od_entry_t ds_multi = reserved[0];
    iolink_od_entry_t storage_multi = {.index = 0x0121U,
                                       .max_subindex = 1U,
                                       .datatype = IOLINK_OD_DT_U8,
                                       .access = IOLINK_OD_ACCESS_RW,
                                       .write_semantics = IOLINK_OD_WRITE_VOLATILE,
                                       .storage = IOLINK_OD_STORAGE_VOLATILE,
                                       .handler = IOLINK_OD_HANDLER_NONE,
                                       .backend = IOLINK_OD_BACKEND_STORAGE,
                                       .u.storage = {.value = &storage_value, .str_len = NULL},
                                       .range_max = 0xFFU,
                                       .name = "StorageMulti"};
    iolink_od_entry_t non_zero_subindex = reserved[0];

    /* 0x0008 落在 Table B.8 的保留区。 */
    reserved_entry.index = 0x0008U;
    assert_int_equal(validate_one(&reserved_entry), OD_VALIDATE_ERR_RESERVED_INDEX);

    /* DS 镜像不会枚举 sub1..n：声明多子索引拒绝。 */
    ds_multi.index = 0x0120U;
    ds_multi.storage = IOLINK_OD_STORAGE_DS;
    ds_multi.max_subindex = 1U;
    assert_int_equal(validate_one(&ds_multi), OD_VALIDATE_ERR_DS_SUBINDEX);

    /* STORAGE 不区分元素：多个子索引会映射到同一变量。 */
    (void) storage_len;
    assert_int_equal(validate_one(&storage_multi), OD_VALIDATE_ERR_SUBINDEX);

    /* 显式声明的非零 subindex 单元素：合法（HANDLER 自己区分元素）。 */
    non_zero_subindex.index = 0x0122U;
    non_zero_subindex.subindex = 1U;
    non_zero_subindex.max_subindex = 1U;
    assert_int_equal(validate_one(&non_zero_subindex), OD_VALIDATE_OK);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_null_and_empty),
        cmocka_unit_test(test_table_malformed),
        cmocka_unit_test(test_valid_table),
        cmocka_unit_test(test_handler_none),
        cmocka_unit_test(test_datatype),
        cmocka_unit_test(test_access),
        cmocka_unit_test(test_semantics),
        cmocka_unit_test(test_storage_bits),
        cmocka_unit_test(test_trigger_storage),
        cmocka_unit_test(test_bytes_unbounded),
        cmocka_unit_test(test_ro_hooks),
        cmocka_unit_test(test_range),
        cmocka_unit_test(test_backend),
        cmocka_unit_test(test_storage_null),
        cmocka_unit_test(test_handler_functions),
        cmocka_unit_test(test_duplicate),
        cmocka_unit_test(test_std_index),
        cmocka_unit_test(test_reject_has_no_side_effects),
        cmocka_unit_test(test_trigger_accepts_out_of_range_default),
        cmocka_unit_test(test_trigger_rejects_write_and_missing_action),
        cmocka_unit_test(test_storage_trigger_requires_action),
        cmocka_unit_test(test_codec_range_upper_bound),
        cmocka_unit_test(test_bool_bounds),
        cmocka_unit_test(test_bytes_capacity_bounds),
        cmocka_unit_test(test_access_bits),
        cmocka_unit_test(test_handler_read_only_lock_is_legal),
        cmocka_unit_test(test_reserved_and_ds_subindex),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
