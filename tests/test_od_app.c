/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_od_app.c
 * @brief 对象字典的应用侧契约：一行表项即可新增参数。
 *
 * 这里用两个应用表验证 OD 扩展路径：
 *  - switching_sensor 的 4 个参数（真实示例）；
 *  - 一个只存在于本测试的单项表，证明"新增参数 = 一行表项"，不需要
 *    改动 src/isdu.c 或 src/od.c。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/isdu.h"
#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "od_internal.h"
#include "dll_access.h"
#include "switching_sensor.h"
#include "test_helpers.h"
#include "test_null.h"

static iolink_test_env_t g_od_env;

static iolink_app_t* const s_od_no_instance_cell = NULL;

static int od_setup(void** state)
{
    (void) state;
    return 0;
}

static int od_teardown(void** state)
{
    (void) state;
    return 0;
}

/** @brief 发送读请求并收集应答体。 */
static int od_read(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* buf,
                   size_t cap)
{
    assert_int_equal(isdu_send_read_request(ctx, index, subindex), 1);
    iolink_isdu_process(ctx);
    return isdu_collect_response(ctx, buf, cap);
}

/** @brief 发送写请求并收集应答体。 */
static int od_write(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, const uint8_t* data,
                    uint8_t len, uint8_t* buf, size_t cap)
{
    assert_int_equal(isdu_send_write_request(ctx, index, subindex, data, len), 1);
    iolink_isdu_process(ctx);
    return isdu_collect_response(ctx, buf, cap);
}

/* -------------------------------------------------------------------------
 * 单项应用表：新增参数的全部代价
 * ------------------------------------------------------------------------- */

typedef struct
{
    uint16_t value;
} single_cell_t;

static iolink_result_t single_read(iolink_app_t* IOLINK_NULLABLE self,
                                   const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    const single_cell_t* cell = (const single_cell_t*) self;

    return iolink_od_encode(entry, cell->value, out, cap);
}

static iolink_result_t single_write(iolink_app_t* IOLINK_NULLABLE self,
                                    const iolink_od_entry_t* entry, uint8_t subindex,
                                    const uint8_t* data, size_t len)
{
    single_cell_t* cell = (single_cell_t*) self;
    uint32_t value = 0U;
    const iolink_result_t decoded = iolink_od_decode(entry, data, len, &value);

    (void) subindex;
    if (!iolink_result_succeeded(decoded)) {
        return decoded;
    }
    cell->value = (uint16_t) value;
    return iolink_result_ok(0U);
}

/* 一行表项新增一个 ISDU 参数 0x0200。 */
static const iolink_od_entry_t k_single_entry[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0200U, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 42U, "TestOnlyParameter",
                             single_read, single_write, NULL, NULL),
};

static void test_od_single_entry_parameter(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app;
    single_cell_t cell = {.value = 42U};
    uint8_t buf[8] = {0U};
    iolink_app_t* app_cell = (iolink_app_t*) &cell;

    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    assert_int_equal(iolink_isdu_init(&ctx, &app_cell), 0);
    test_isdu_bind_params(&ctx, &g_od_env);

    app.entries = k_single_entry;
    app.count = sizeof(k_single_entry) / sizeof(k_single_entry[0]);
    iolink_isdu_bind_od(&ctx, &app);

    /* 表项默认值经 od_default 解析，与应用初值一致；应用后端读出同一值。 */
    assert_int_equal(cell.value, 42U);
    assert_int_equal(iolink_od_default(&k_single_entry[0], buf, sizeof(buf)).len, 2U);
    assert_int_equal(buf[0], 0x00U);
    assert_int_equal(buf[1], 0x2AU);
    assert_int_equal(od_read(&ctx, 0x0200U, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x00U);
    assert_int_equal(buf[1], 0x2AU);

    /* 写后立即读回。 */
    const uint8_t value[2] = {0x12U, 0x34U};
    assert_int_equal(od_write(&ctx, 0x0200U, 0U, value, 2U, buf, sizeof(buf)), 0);
    assert_int_equal(od_read(&ctx, 0x0200U, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x12U);
    assert_int_equal(buf[1], 0x34U);
    assert_int_equal(cell.value, 0x1234U);

    /* 长度不足由 codec 统一拒绝（VAL_LEN_UNDRUN）。 */
    assert_int_equal(od_write(&ctx, 0x0200U, 0U, value, 1U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x80U);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);

    /* 未声明的索引仍返回 IDX_NOT_AVAIL。 */
    assert_int_equal(od_read(&ctx, 0x0201U, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
}

/* -------------------------------------------------------------------------
 * switching_sensor：4 个参数经 OD 表走 ISDU
 * ------------------------------------------------------------------------- */

static void test_od_switching_sensor(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app;
    switching_sensor_t sensor;
    uint8_t buf[8] = {0U};

    switching_sensor_init(&sensor);
    iolink_app_t* sensor_cell = (iolink_app_t*) &sensor;
    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    assert_int_equal(iolink_isdu_init(&ctx, &sensor_cell), 0);
    test_isdu_bind_params(&ctx, &g_od_env);
    switching_sensor_od_init(&app);
    iolink_isdu_bind_od(&ctx, &app);

    /* 表项默认值与应用初值一致，并据此读出。 */
    iolink_od_entry_t threshold_entry;
    assert_true(iolink_result_succeeded(
        iolink_od_find(&app, SWITCHING_SENSOR_IDX_THRESHOLD, 0U, &threshold_entry, NULL)));
    assert_int_equal(iolink_od_default(&threshold_entry, buf, sizeof(buf)).len, 2U);
    assert_int_equal((buf[0] << 8) | buf[1], 5000);
    assert_int_equal(od_read(&ctx, SWITCHING_SENSOR_IDX_THRESHOLD, 0U, buf, sizeof(buf)), 2);
    assert_int_equal((buf[0] << 8) | buf[1], 5000);
    assert_int_equal(od_read(&ctx, SWITCHING_SENSOR_IDX_HYSTERESIS, 0U, buf, sizeof(buf)), 2);
    assert_int_equal((buf[0] << 8) | buf[1], 200);
    assert_int_equal(od_read(&ctx, SWITCHING_SENSOR_IDX_INVERSION, 0U, buf, sizeof(buf)), 1);
    assert_int_equal(buf[0], 0x00U);

    /* 写入 SP1 并读回。 */
    const uint8_t sp1[2] = {0x13U, 0x88U}; /* 5000 */
    assert_int_equal(od_write(&ctx, SWITCHING_SENSOR_IDX_THRESHOLD, 0U, sp1, 2U, buf, sizeof(buf)),
                     0);
    assert_int_equal(sensor.threshold, 5000U);

    /* 交叉约束：迟滞大于 SP1 被拒绝（0x30）。 */
    const uint8_t big[2] = {0x27U, 0x10U}; /* 10000 */
    assert_int_equal(od_write(&ctx, SWITCHING_SENSOR_IDX_HYSTERESIS, 0U, big, 2U, buf, sizeof(buf)),
                     2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(sensor.hysteresis, 200U);

    /* 只写对象：读返回 NOT_ACCESSIBLE。 */
    assert_int_equal(od_read(&ctx, SWITCHING_SENSOR_IDX_TEACH, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);

    /* teach（TRIGGER + on_change）把当前测量值写成 SP1。 */
    assert_true(switching_sensor_sample(&sensor, 5432U, true));
    const uint8_t one = 1U;
    assert_int_equal(od_write(&ctx, SWITCHING_SENSOR_IDX_TEACH, 0U, &one, 1U, buf, sizeof(buf)), 0);
    assert_int_equal(sensor.threshold, 5432U);

    /* 无效测量值时 teach 被拒绝。 */
    (void) switching_sensor_sample(&sensor, 0U, false);
    assert_int_equal(od_write(&ctx, SWITCHING_SENSOR_IDX_TEACH, 0U, &one, 1U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);

    /* 子索引越界。 */
    assert_int_equal(od_read(&ctx, SWITCHING_SENSOR_IDX_THRESHOLD, 1U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);

    /* OD 层自己也守住 max_subindex：直接调用值层（不经 ISDU）同样拒绝。 */
    iolink_od_entry_t threshold;
    iolink_app_t* od_cell = (iolink_app_t * IOLINK_NULLABLE) & sensor;
    iolink_od_ctx_t od = {.app = &app, .self_ref = &od_cell};
    assert_true(iolink_result_succeeded(
        iolink_od_find(&app, SWITCHING_SENSOR_IDX_THRESHOLD, 0U, &threshold, NULL)));
    assert_int_equal(iolink_od_read_value(&od, &threshold, 1U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    assert_int_equal(iolink_od_write_value(&od, &threshold, 1U, buf, 2U).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
}

/* -------------------------------------------------------------------------
 * codec 与值层的错误/边界路径
 * ------------------------------------------------------------------------- */

/* 带默认值块的字节串表项（用于 iolink_od_default 的拷贝与容量不足分支）。 */
static const uint8_t k_block_default[] = {'A', 'B', 'C', 'D'};
static const iolink_od_entry_t k_octet_entry[] = {
    {.index = 0x0300U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = 0U,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 4U,
     .block_default = k_block_default,
     .name = "OctetParameter"},
};

/* 触发语义但没有 on_change：表项没有写方向，写入被拒绝。 */
static const iolink_od_entry_t k_trigger_no_hook[] = {
    {.index = 0x0301U,
     .datatype = IOLINK_OD_DT_U8,
     .access = 0U,
     .write_semantics = IOLINK_OD_WRITE_TRIGGER,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .range_max = 1U,
     .name = "TriggerWithoutHook"},
};

/* 0..1 的小范围，用于验证 codec 的越界错误码。 */
static const iolink_od_entry_t k_range_entry[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0302U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "RangeOnly", NULL, NULL, NULL,
                             NULL),
};

static const iolink_od_entry_t k_no_read_entry[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0305U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "NoRead", NULL, single_write,
                             NULL, NULL),
};

static int g_od_change_calls;

static void track_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                         const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_od_change_calls++;
}

/* STORE/VOLATILE 写后仍要执行 on_change。 */
static const iolink_od_entry_t k_change_entry[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0303U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "WriteWithHook", single_read,
                             single_write, NULL, track_change),
};

static iolink_result_t failing_read(iolink_app_t* IOLINK_NULLABLE self,
                                    const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    (void) out;
    (void) cap;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SERVICE_TEMP_NOT_AVAIL);
}

/* 标量只返回 1 字节：与表项 codec 的 2 字节不一致。 */
static iolink_result_t short_read(iolink_app_t* IOLINK_NULLABLE self,
                                  const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    (void) out;
    (void) cap;
    return iolink_result_ok(1U);
}

/* 字节串返回超过调用方容量的长度。 */
static iolink_result_t long_read(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                                 uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    (void) out;
    return iolink_result_ok((uint16_t) (cap + 1U));
}

static void test_od_codec_edges(void** state)
{
    (void) state;
    uint8_t buf[8] = {0U};
    const iolink_od_entry_t* scalar = &k_single_entry[0];
    const iolink_od_entry_t* octet = &k_octet_entry[0];
    const iolink_od_entry_t* range = &k_range_entry[0];
    uint32_t value = 0U;

    /* 未知 datatype / 表尾索引。 */
    assert_null(iolink_od_codec((uint8_t) IOLINK_OD_DT_COUNT));
    assert_null(iolink_od_codec(0xFFU));
    /* 内建标准表规模契约：新增内建项时同步更新此处。NULL 应用表时合并
       命名空间就是标准表。 */
    assert_int_equal(iolink_od_count(NULL), 21U);
    iolink_od_entry_t entry;
    assert_true(iolink_result_succeeded(iolink_od_at(NULL, 0U, &entry, NULL)));
    assert_true(
        iolink_result_succeeded(iolink_od_at(NULL, iolink_od_count(NULL) - 1U, &entry, NULL)));
    /* 越界不写 out，NULL out 是显式错误而不是静默成功。 */
    entry.index = 0xA5A5U;
    assert_int_equal(iolink_od_at(NULL, iolink_od_count(NULL), &entry, NULL).code,
                     IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(entry.index, 0xA5A5U);
    assert_int_equal(iolink_od_at(NULL, 0U, TEST_NULL(iolink_od_entry_t*), NULL).code,
                     IOLINK_RESULT_INVALID);

    /* decode：空参数、非标量、范围越界。 */
    assert_int_equal(iolink_od_decode(TEST_NULL(const iolink_od_entry_t*), buf, 1U, &value).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_decode(scalar, buf, 1U, TEST_NULL(uint32_t*)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_decode(octet, buf, 4U, &value).code, IOLINK_RESULT_INVALID);
    const uint8_t too_big[1] = {2U};
    assert_int_equal(iolink_od_decode(range, too_big, 1U, &value).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);

    /* encode：空参数、非标量、超范围与容量不足。 */
    assert_int_equal(
        iolink_od_encode(TEST_NULL(const iolink_od_entry_t*), 0U, buf, sizeof(buf)).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_encode(scalar, 0U, TEST_NULL(uint8_t*), sizeof(buf)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_encode(octet, 0U, buf, sizeof(buf)).code, IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_od_encode(range, 0x100U, buf, sizeof(buf)).code, IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_encode(scalar, 0U, buf, 1U).code, IOLINK_RESULT_INVALID);

    /* check_value：空表项、空数据但声明了长度。 */
    assert_int_equal(iolink_od_check_value(TEST_NULL(const iolink_od_entry_t*),
                                           TEST_NULL(iolink_app_t * IOLINK_NULLABLE), buf, 1U)
                         .code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_check_value(scalar, TEST_NULL(iolink_app_t * IOLINK_NULLABLE),
                                           TEST_NULL(const uint8_t*), 1U)
                         .code,
                     IOLINK_RESULT_INVALID);
    assert_true(iolink_result_succeeded(iolink_od_check_value(
        octet, TEST_NULL(iolink_app_t * IOLINK_NULLABLE), TEST_NULL(const uint8_t*), 0U)));
    /* OctetString 的 block_len 是写上限；block_len == 0 才表示不限制。 */
    const uint8_t block_ok[4] = {0U};
    const uint8_t block_too_long[5] = {0U};
    assert_true(iolink_result_succeeded(iolink_od_check_value(octet, NULL, block_ok, 4U)));
    assert_int_equal(iolink_od_check_value(octet, NULL, block_too_long, 5U).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    const iolink_od_entry_t* detailed_entry = NULL;
    iolink_od_entry_t detailed;
    assert_true(iolink_result_succeeded(
        iolink_od_find(NULL, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, &detailed, NULL)));
    detailed_entry = &detailed;
    assert_int_equal(detailed.block_len, 0U);
    assert_true(iolink_result_succeeded(iolink_od_check_value(detailed_entry, NULL, buf, 8U)));
}

static void test_od_lookup_edges(void** state)
{
    (void) state;
    iolink_od_app_t empty = {0};

    /* 空应用表与空指针都返回失败，而不是解引用。 */
    iolink_od_entry_t entry;
    assert_null(iolink_od_find_app(NULL, 0x0100U, 0U));
    assert_null(iolink_od_find_app(&empty, 0x0100U, 0U));
    assert_int_equal(iolink_od_find(&empty, 0x0004U, 0U, &entry, NULL).code,
                     IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_od_find(&empty, 0x0004U, 0U, TEST_NULL(iolink_od_entry_t*), NULL).code,
                     IOLINK_RESULT_INVALID);

    /* 标准表不含 DS 项；DS 成员全部来自应用的标签表。 */
    assert_int_equal(iolink_od_ds_count(), 0U);
    assert_int_equal(iolink_od_ds_at(0U, &entry).code, IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_od_ds_at(0U, TEST_NULL(iolink_od_entry_t*)).code,
                     IOLINK_RESULT_INVALID);
    const iolink_od_app_t* tags = test_default_tag_od();
    assert_int_equal(iolink_od_ds_count_app(tags), 3U);
    assert_null(iolink_od_ds_at_app(tags, iolink_od_ds_count_app(tags)));
    assert_non_null(iolink_od_ds_at_app(tags, iolink_od_ds_count_app(tags) - 1U));

    /* 应用侧 DS 查询的空表边界。 */
    assert_int_equal(iolink_od_ds_count_app(NULL), 0U);
    assert_null(iolink_od_ds_at_app(NULL, 0U));
    assert_null(iolink_od_ds_at_app(&empty, 0U));
    assert_false(iolink_od_is_ds(&empty, 0x0300U, 0U));
}

static void test_od_value_layer_edges(void** state)
{
    (void) state;
    uint8_t buf[8] = {0U};
    const uint8_t one = 1U;
    const iolink_od_entry_t* scalar = &k_single_entry[0];
    const iolink_od_entry_t* octet = &k_octet_entry[0];

    /* default：空参数、块默认值拷贝与容量不足。容量不足用独立哨兵缓冲，
     * 并断言库没有先复制一部分再报错。 */
    uint8_t short_out[8];
    (void) memset(short_out, 0xA5, sizeof(short_out));
    assert_int_equal(iolink_od_default(TEST_NULL(const iolink_od_entry_t*), buf, sizeof(buf)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_default(octet, buf, sizeof(buf)).len, 4);
    assert_memory_equal(buf, k_block_default, sizeof(k_block_default));
    assert_int_equal(iolink_od_default(octet, short_out, 3U).code, IOLINK_RESULT_INVALID);
    for (size_t i = 0U; i < sizeof(short_out); i++) {
        assert_int_equal(short_out[i], 0xA5U);
    }

    /* read_value：空参数、缺应用表、缺 read、后端失败、线长不符、超出容量。 */
    iolink_app_t* no_cell = (iolink_app_t * IOLINK_NULLABLE) NULL;
    iolink_od_ctx_t ctx = {.self_ref = &no_cell};
    assert_int_equal(
        iolink_od_read_value(TEST_NULL(const iolink_od_ctx_t*), scalar, 0U, buf, sizeof(buf)).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_read_value(&ctx, scalar, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_NOT_HANDLED); /* HANDLER 但 app == NULL */
    single_cell_t read_cell = {.value = 0U};
    iolink_od_ctx_t handler_ctx = {.self_ref = &no_cell};
    iolink_od_app_t app_cell = {.entries = k_single_entry, .count = 1U};
    iolink_app_t* read_cell_ref = (iolink_app_t * IOLINK_NULLABLE) & read_cell;
    handler_ctx.app = &app_cell;
    handler_ctx.self_ref = &read_cell_ref;
    /* read == NULL 的 HANDLER 没有读方向：方向检查先于后端分发拒绝。 */
    assert_int_equal(
        iolink_od_read_value(&handler_ctx, &k_no_read_entry[0], 0U, buf, sizeof(buf)).code,
        IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    /* 标量线长 2 > 容量 1：独立哨兵缓冲必须整体保持原值。 */
    uint8_t narrow[4];
    (void) memset(narrow, 0x5A, sizeof(narrow));
    assert_int_equal(iolink_od_read_value(&handler_ctx, scalar, 0U, narrow, 1U).code,
                     IOLINK_RESULT_INVALID);
    for (size_t i = 0U; i < sizeof(narrow); i++) {
        assert_int_equal(narrow[i], 0x5AU);
    }

    iolink_od_entry_t failing_entry = k_single_entry[0];
    failing_entry.u.handler.read = failing_read;
    assert_int_equal(iolink_od_read_value(&handler_ctx, &failing_entry, 0U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_SERVICE_TEMP_NOT_AVAIL);

    iolink_od_entry_t short_entry = k_single_entry[0];
    short_entry.u.handler.read = short_read;
    assert_int_equal(iolink_od_read_value(&handler_ctx, &short_entry, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_INVALID);

    iolink_od_entry_t long_entry = k_octet_entry[0];
    long_entry.u.handler.read = long_read;
    /* 后端声明的长度 cap+1 超过容量：拒绝，且没有字节落进哨兵缓冲。 */
    uint8_t over_len[4];
    (void) memset(over_len, 0x3C, sizeof(over_len));
    assert_int_equal(
        iolink_od_read_value(&handler_ctx, &long_entry, 0U, over_len, sizeof(over_len)).code,
        IOLINK_RESULT_INVALID);
    for (size_t i = 0U; i < sizeof(over_len); i++) {
        assert_int_equal(over_len[i], 0x3CU);
    }

    /* write_value：空参数、TRIGGER 无钩子、无 app、写后钩子。 */
    assert_int_equal(iolink_od_write_value(TEST_NULL(iolink_od_ctx_t*), scalar, 0U, &one, 1U).code,
                     IOLINK_RESULT_INVALID);
    /* 没有 on_change 的 TRIGGER 没有写方向：写请求按未授权拒绝。 */
    assert_int_equal(iolink_od_write_value(&ctx, &k_trigger_no_hook[0], 0U, &one, 1U).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    iolink_od_ctx_t no_app = {.self_ref = &no_cell};
    const uint8_t two_bytes[2] = {0U, 1U};
    assert_int_equal(iolink_od_write_value(&no_app, scalar, 0U, two_bytes, 2U).code,
                     IOLINK_RESULT_NOT_HANDLED);

    single_cell_t cell = {.value = 0U};
    iolink_od_app_t app = {0};
    app.entries = k_change_entry;
    app.count = 1U;
    iolink_app_t* change_cell = (iolink_app_t * IOLINK_NULLABLE) & cell;
    iolink_od_ctx_t change_ctx = {.app = &app, .self_ref = &change_cell};
    g_od_change_calls = 0;
    assert_true(iolink_result_succeeded(
        iolink_od_write_value(&change_ctx, &k_change_entry[0], 0U, &one, 1U)));
    assert_int_equal(g_od_change_calls, 1);
}

static void test_od_value_layer_missing_self_ref(void** state)
{
    (void) state;
    static uint16_t value = 1U;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0230U, &value, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "MissingSelfRef",
                                 NULL, track_change),
    };
    const iolink_od_app_t app = {.entries = entries, .count = 1U};
    const iolink_od_ctx_t ctx = {.app = &app, .self_ref = NULL};
    const uint8_t wire[2] = {0x00U, 0x02U};
    uint8_t out[2] = {0xA5U, 0x5AU};

    g_od_change_calls = 0;
    assert_int_equal(iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_write_value(&ctx, &entries[0], 0U, wire, sizeof(wire)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_restore_value(&ctx, &entries[0], 0U, wire, sizeof(wire)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(out[0], 0xA5U);
    assert_int_equal(out[1], 0x5AU);
    assert_int_equal(value, 1U);
    assert_int_equal(g_od_change_calls, 0);
}

static void test_od_value_layer_null_cell(void** state)
{
    (void) state;
    static uint16_t value = 0U;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0231U, &value, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "NullSelfStorage",
                                 NULL, track_change),
    };
    const iolink_od_app_t app = {.entries = entries, .count = 1U};
    iolink_app_t* cell = NULL;
    const iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    const uint8_t wire[2] = {0x00U, 0x07U};
    uint8_t out[2] = {0U};

    g_od_change_calls = 0;
    assert_true(
        iolink_result_succeeded(iolink_od_write_value(&ctx, &entries[0], 0U, wire, sizeof(wire))));
    assert_int_equal(value, 7U);
    assert_int_equal(g_od_change_calls, 1);
    assert_true(
        iolink_result_succeeded(iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out))));
    assert_memory_equal(out, wire, sizeof(wire));
    value = 0x1234U;
    assert_true(iolink_result_succeeded(
        iolink_od_restore_value(&ctx, &entries[0], 0U, wire, sizeof(wire))));
    assert_int_equal(value, 7U);
}

/* -------------------------------------------------------------------------
 * 表自身的契约：DS 成员、codec 错误码与默认值
 * ------------------------------------------------------------------------- */

static void test_od_table_contract(void** state)
{
    (void) state;
    uint8_t buf[8] = {0U};

    /* DS 成员只由 storage 标志决定：标准表无 DS 项，标签归应用表。 */
    assert_int_equal(iolink_od_ds_count(), 0U);
    const iolink_od_app_t* tags = test_default_tag_od();
    assert_int_equal(iolink_od_ds_count_app(tags), 3U);
    assert_true(iolink_od_is_ds(tags, IOLINK_IDX_APPLICATION_TAG, 0U));
    assert_true(iolink_od_is_ds(tags, IOLINK_IDX_FUNCTION_TAG, 0U));
    assert_true(iolink_od_is_ds(tags, IOLINK_IDX_LOCATION_TAG, 0U));
    assert_false(iolink_od_is_ds(tags, IOLINK_IDX_VENDOR_NAME, 0U));
    assert_false(iolink_od_is_ds(tags, SWITCHING_SENSOR_IDX_THRESHOLD, 0U));

    /* 强制索引与厂商错误统计都在标准表内。 */
    const uint16_t present[] = {IOLINK_IDX_DIRECT_PARAMETERS_1,
                                IOLINK_IDX_DIRECT_PARAMETERS_2,
                                IOLINK_IDX_SYSTEM_COMMAND,
                                IOLINK_IDX_DATA_STORAGE,
                                IOLINK_IDX_DEVICE_ACCESS_LOCKS,
                                IOLINK_IDX_PROFILE_CHARACTERISTIC,
                                IOLINK_IDX_VENDOR_NAME,
                                IOLINK_IDX_PRODUCT_URI,
                                IOLINK_IDX_ERROR_COUNT,
                                IOLINK_IDX_DEVICE_STATUS,
                                IOLINK_IDX_DETAILED_DEVICE_STATUS,
                                IOLINK_IDX_PROCESS_DATA_INPUT,
                                IOLINK_IDX_PROCESS_DATA_OUTPUT,
                                IOLINK_IDX_ERROR_STATS};
    for (size_t i = 0U; i < (sizeof(present) / sizeof(present[0])); i++) {
        iolink_od_entry_t entry;
        assert_true(iolink_result_succeeded(iolink_od_find(NULL, present[i], 0U, &entry, NULL)));
        assert_int_equal(entry.index, present[i]);
    }
    iolink_od_entry_t entry;
    assert_int_equal(iolink_od_find(NULL, 0x0004U, 0U, &entry, NULL).code,
                     IOLINK_RESULT_NOT_HANDLED); /* Table B.8 保留 */
    assert_int_equal(iolink_od_find(NULL, 0x001CU, 0U, &entry, NULL).code,
                     IOLINK_RESULT_NOT_HANDLED);

    /* codec：长度不足/超长分别映射 0x34/0x33，范围错误码唯一。 */
    iolink_od_entry_t status_entry;
    assert_true(iolink_result_succeeded(
        iolink_od_find(NULL, IOLINK_IDX_DEVICE_STATUS, 0U, &status_entry, NULL)));
    uint32_t value = 0U;
    assert_int_equal(iolink_od_decode(&status_entry, buf, 0U, &value).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
    assert_int_equal(iolink_od_decode(&status_entry, buf, 2U, &value).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);

    iolink_od_entry_t app_tag;
    assert_true(iolink_result_succeeded(
        iolink_od_find(tags, IOLINK_IDX_APPLICATION_TAG, 0U, &app_tag, NULL)));
    assert_int_equal(iolink_od_default(&app_tag, buf, sizeof(buf)).len, 0);
    assert_int_equal(iolink_od_default(&k_single_entry[0], buf, sizeof(buf)).len, 2);
    assert_int_equal(buf[1], 0x2AU);
}

/* -------------------------------------------------------------------------
 * 合并命名空间枚举：空应用表、设备专用索引、固定索引不被覆盖、find 一致
 * ------------------------------------------------------------------------- */

static uint16_t g_ns_device_value;
static uint16_t g_ns_shadow_value;

static const iolink_od_entry_t k_ns_device_entry[] = {
    IOLINK_OD_STORAGE_SCALAR(0x0200U, &g_ns_device_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "NsDeviceSpecific", NULL, NULL),
};

static const iolink_od_app_t k_ns_device_app = {.entries = k_ns_device_entry, .count = 1U};

/* 与标准索引同号的固定索引应用项：规范固定索引不允许被应用表覆盖。
 * 应用构造器拒绝标准索引，所以这一条裸构造。 */
static const iolink_od_entry_t k_ns_shadow_entry[] = {
    {.index = IOLINK_IDX_VENDOR_NAME,
     .datatype = IOLINK_OD_DT_U16,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_STORAGE,
     .u.storage = {.value = (uint8_t*) &g_ns_shadow_value, .str_len = NULL},
     .range_max = 0xFFFFU,
     .name = "NsShadowVendorName"},
};

static const iolink_od_app_t k_ns_shadow_app = {.entries = k_ns_shadow_entry, .count = 1U};

/* 标准表必须按 index 严格升序：`od_table_find_row()` 的二分以此为前提。 */
static void test_od_table_sorted(void** state)
{
    (void) state;
    const size_t count = iolink_od_count(NULL);
    uint16_t previous = 0U;

    assert_true(count > 0U);
    for (size_t i = 0U; i < count; i++) {
        iolink_od_entry_t entry;
        assert_true(iolink_result_succeeded(iolink_od_at(NULL, i, &entry, NULL)));
        if (i > 0U) {
            assert_true(entry.index > previous);
        }
        previous = entry.index;
    }
}

/* 空应用表（NULL 与零初始化表等价）时枚举数等于标准表数，来源全是 STANDARD。 */
static void test_od_namespace_empty_app(void** state)
{
    (void) state;
    const iolink_od_app_t empty = {0};
    const size_t standard = iolink_od_count(NULL);

    assert_int_equal(standard, 21U);
    assert_int_equal(iolink_od_count(&empty), standard);
    for (size_t i = 0U; i < standard; i++) {
        iolink_od_entry_t entry;
        iolink_od_source_t source = IOLINK_OD_SOURCE_APP;
        assert_true(iolink_result_succeeded(iolink_od_at(&empty, i, &entry, &source)));
        assert_int_equal(source, IOLINK_OD_SOURCE_STANDARD);
    }

    /* 边界：越界不写 out、NULL out 是显式错误。 */
    iolink_od_entry_t past_end;
    past_end.index = 0xA5A5U;
    assert_int_equal(iolink_od_at(NULL, standard, &past_end, NULL).code, IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(past_end.index, 0xA5A5U);
    assert_int_equal(iolink_od_at(NULL, 0U, TEST_NULL(iolink_od_entry_t*), NULL).code,
                     IOLINK_RESULT_INVALID);
}

/* 设备专用索引只出现一次，来源是应用表。 */
static void test_od_namespace_device_specific_index(void** state)
{
    (void) state;
    const size_t total = iolink_od_count(&k_ns_device_app);
    size_t hits = 0U;

    assert_int_equal(total, iolink_od_count(NULL) + 1U);
    for (size_t i = 0U; i < total; i++) {
        iolink_od_entry_t entry;
        iolink_od_source_t source = IOLINK_OD_SOURCE_STANDARD;
        assert_true(iolink_result_succeeded(iolink_od_at(&k_ns_device_app, i, &entry, &source)));
        if (entry.index == 0x0200U) {
            hits++;
            assert_int_equal(source, IOLINK_OD_SOURCE_APP);
            assert_string_equal(entry.name, "NsDeviceSpecific");
        }
    }
    assert_int_equal(hits, 1U);
}

/* 规范固定索引（0x0010）只有标准行，应用表同号项不出现在枚举里。 */
static void test_od_namespace_fixed_index_not_overridden(void** state)
{
    (void) state;
    const size_t total = iolink_od_count(&k_ns_shadow_app);
    size_t vendor_hits = 0U;

    /* 被遮蔽的应用项不占枚举位。 */
    assert_int_equal(total, iolink_od_count(NULL));
    for (size_t i = 0U; i < total; i++) {
        iolink_od_entry_t entry;
        iolink_od_source_t source = IOLINK_OD_SOURCE_APP;
        assert_true(iolink_result_succeeded(iolink_od_at(&k_ns_shadow_app, i, &entry, &source)));
        assert_true((entry.name == NULL) || (strcmp(entry.name, "NsShadowVendorName") != 0));
        if (entry.index == IOLINK_IDX_VENDOR_NAME) {
            vendor_hits++;
            assert_int_equal(source, IOLINK_OD_SOURCE_STANDARD);
            assert_string_equal(entry.name, "VendorName");
        }
    }
    assert_int_equal(vendor_hits, 1U);
}

/* 枚举与 find 互相一致：每个入口都能解析回自身，来源也相同。 */
static void assert_namespace_matches_find(const iolink_od_app_t* app)
{
    const size_t total = iolink_od_count(app);

    for (size_t i = 0U; i < total; i++) {
        iolink_od_entry_t entry;
        iolink_od_entry_t found;
        iolink_od_source_t source = IOLINK_OD_SOURCE_APP;
        iolink_od_source_t found_source = IOLINK_OD_SOURCE_APP;

        assert_true(iolink_result_succeeded(iolink_od_at(app, i, &entry, &source)));
        assert_true(iolink_result_succeeded(
            iolink_od_find(app, entry.index, entry.subindex, &found, &found_source)));
        assert_memory_equal(&entry, &found, sizeof(entry));
        assert_int_equal(source, found_source);
    }
}

static void test_od_namespace_matches_find(void** state)
{
    (void) state;

    assert_namespace_matches_find(NULL);
    assert_namespace_matches_find(&k_ns_device_app);
    assert_namespace_matches_find(&k_ns_shadow_app);
    assert_namespace_matches_find(test_default_tag_od());
}

/* -------------------------------------------------------------------------
 * 索引域路由：规范索引不可遮蔽，设备专用索引回落到内建表
 * ------------------------------------------------------------------------- */

static iolink_result_t shadow_read(iolink_app_t* IOLINK_NULLABLE self,
                                   const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    if (cap < 1U) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    out[0] = 0x5AU;
    return iolink_result_ok(1U);
}

/* 应用表刻意声明规范固定的 0x0024 与设备专用 0x0040：应用构造器拒绝
 * 规范索引，所以这一条裸构造，用来验证分发仍走内建处理器。 */
static const iolink_od_entry_t k_shadow_entries[] = {
    {.index = 0x0024U,
     .datatype = IOLINK_OD_DT_U8,
     .access = 0U,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .u.handler = {.read = shadow_read, .write = NULL},
     .range_max = 0xFFU,
     .name = "ShadowDeviceStatus"},
    IOLINK_OD_HANDLER_SCALAR(0x0040U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFU, 0U, "DeviceSpecificParam",
                             shadow_read, NULL, NULL, NULL),
};

static void test_od_index_domain_routing(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_device_ctx_t dev;
    iolink_od_app_t app = {0};
    uint8_t buf[16] = {0U};

    (void) memset(&dev, 0, sizeof(dev));
    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    assert_int_equal(iolink_isdu_init(&ctx, &s_od_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_od_env);
    ctx.dll_ctx = test_dll(&dev);

    app.entries = k_shadow_entries;
    app.count = sizeof(k_shadow_entries) / sizeof(k_shadow_entries[0]);
    iolink_isdu_bind_od(&ctx, &app);

    /* 规范索引 0x0024 由标准表提供，应用表不能遮蔽。 */
    assert_int_equal(od_read(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, buf, sizeof(buf)), 1);
    assert_int_not_equal(buf[0], 0x5AU);

    /* 0x0040 属于设备专用索引：应用表优先于内建错误统计。 */
    assert_int_equal(od_read(&ctx, IOLINK_IDX_ERROR_STATS, 0U, buf, sizeof(buf)), 1);
    assert_int_equal(buf[0], 0x5AU);

    /* 未声明的设备专用索引与保留值都返回 0x11。 */
    const uint16_t unavailable[] = {0x0080U, 0x003FU, 0x00FFU, 0x00E4U};
    for (size_t i = 0U; i < (sizeof(unavailable) / sizeof(unavailable[0])); i++) {
        assert_int_equal(od_read(&ctx, unavailable[i], 0U, buf, sizeof(buf)), 2);
        assert_int_equal(buf[0], 0x80U);
        assert_int_equal(buf[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
}

static void test_od_device_specific_fallback(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_device_ctx_t dev;
    uint8_t buf[16] = {0U};

    (void) memset(&dev, 0, sizeof(dev));
    test_dll(&dev)->crc_errors = 0x11223344U;
    test_set_timeout_errors(test_dll(&dev), 0xAABBCCDDU);
    test_set_framing_errors(test_dll(&dev), 0x01020304U);
    test_dll(&dev)->timing_errors = 0x05060708U;

    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    assert_int_equal(iolink_isdu_init(&ctx, &s_od_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_od_env);
    ctx.dll_ctx = test_dll(&dev);

    /* 没有应用表时 0x0040 回落到标准表里的内建错误统计对象。 */
    assert_int_equal(od_read(&ctx, IOLINK_IDX_ERROR_STATS, 0U, buf, sizeof(buf)), 16);
    const uint8_t expected[16] = {0x11U, 0x22U, 0x33U, 0x44U, 0xAAU, 0xBBU, 0xCCU, 0xDDU,
                                  0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U};
    assert_memory_equal(buf, expected, sizeof(expected));

    /* 表外设备专用索引没有可回落的处理器。 */
    assert_int_equal(od_read(&ctx, 0x0080U, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
}

/* 截断的请求在真实解析路径上被拒绝：解析层给出错误码，且不执行任何表项
   （无 on_change、无后端写入）。 */
static int g_truncated_changes;

static void truncated_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                             const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_truncated_changes++;
}

static void test_od_truncated_requests_never_execute(void** state)
{
    (void) state;
    static uint16_t target = 0x1234U;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0200U, &target, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "TruncatedTarget",
                                 NULL, truncated_change),
    };
    /* 每条向量都以自身的长度 nibble 声明帧长，末字节是合法 CHKPDU（异或为 0），
       因此只有 index/subindex 缺失，解析层必须拒绝。 */
    const uint8_t requests[][4] = {
        {0x34, 0x01, 0x35, 0x00},                           /* 16 位写缺子索引。 */
        {0xB4, 0x01, 0xB5, 0x00},                           /* 16 位读缺子索引。 */
        {0x33, 0x01, 0x32, 0x00},                           /* 16 位写只剩一个索引字节。 */
        {0xB3, 0x01, 0xB2, 0x00}, {0x23, 0x01, 0x22, 0x00}, /* 8 位写缺子索引。 */
        {0xA3, 0x01, 0xA2, 0x00}, {0x12, 0x12, 0x00, 0x00}, /* 8 位写缺索引。 */
        {0x92, 0x92, 0x00, 0x00}, {0x32, 0x32, 0x00, 0x00}, /* 16 位写缺索引。 */
        {0xB2, 0xB2, 0x00, 0x00},
    };
    const uint8_t expected[] = {
        IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL, /* 0x34 */
        IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL, /* 0xB4 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0x33 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0xB3 */
        IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL, /* 0x23 */
        IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL, /* 0xA3 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0x12 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0x92 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0x32 */
        IOLINK_ISDU_ERROR_IDX_NOT_AVAIL,      /* 0xB2 */
    };
    const size_t vectors = sizeof(requests) / sizeof(requests[0]);

    assert_int_equal(vectors, sizeof(expected) / sizeof(expected[0]));
    g_truncated_changes = 0;

    for (size_t vector = 0; vector < vectors; vector++) {
        iolink_isdu_ctx_t ctx;
        iolink_od_app_t app = {.entries = entries, .count = 1U};
        iolink_app_t* target_cell = (iolink_app_t*) &target;
        test_env_init(&g_od_env, NULL);
        test_env_reset_params(&g_od_env);
        assert_int_equal(iolink_isdu_init(&ctx, &target_cell), 0);
        test_isdu_bind_params(&ctx, &g_od_env);
        iolink_isdu_bind_od(&ctx, &app);

        const size_t length = (size_t) (requests[vector][0] & 0x0FU);
        for (size_t i = 0; i < length; i++) {
            iolink_isdu_od_write(&ctx, i == 0 ? IOLINK_FLOWCTRL_START : (uint8_t) i,
                                 requests[vector] + i, 1);
        }
        iolink_isdu_process(&ctx);
        assert_true(ctx.response_negative);
        assert_int_equal(ctx.response_len, 2);
        assert_int_equal(ctx.response_buf[0], 0x80U);
        assert_int_equal(ctx.response_buf[1], expected[vector]);
    }

    /* 无副作用：表项从未被执行，目标值未变。 */
    assert_int_equal(g_truncated_changes, 0);
    assert_int_equal(target, 0x1234U);

    /* 正控制：同一绑定下完整请求确实执行（证明上面的“无副作用”不是因为
       请求根本没到达表项）。 */
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app = {.entries = entries, .count = 1U};
    uint8_t buf[4] = {0U};
    const uint8_t wire[2] = {0x00U, 0x07U};
    iolink_app_t* target_cell = (iolink_app_t*) &target;
    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    assert_int_equal(iolink_isdu_init(&ctx, &target_cell), 0);
    test_isdu_bind_params(&ctx, &g_od_env);
    iolink_isdu_bind_od(&ctx, &app);
    assert_int_equal(od_write(&ctx, 0x0200U, 0U, wire, 2U, buf, sizeof(buf)), 0);
    assert_int_equal(target, 0x0007U);
    assert_int_equal(g_truncated_changes, 1);
}

/* STORAGE 标量：读写同一块应用变量，应用本地改值立即可见。 */
static void test_od_storage_scalar_round_trip(void** state)
{
    (void) state;
    static uint16_t value = 0x1111U;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0200U, &value, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "StorageScalar", NULL,
                                 NULL),
    };
    iolink_od_app_t app = {.entries = entries, .count = 1U};
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    const uint8_t wire[2] = {0x12U, 0x34U};
    uint8_t out[2] = {0U};

    const iolink_result_t written = iolink_od_write_value(&ctx, &entries[0], 0U, wire, 2U);
    assert_int_equal(written.code, 0);
    assert_int_equal(written.len, 0U);
    assert_int_equal(value, 0x1234U);

    const iolink_result_t read = iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out));
    assert_int_equal(read.code, 0);
    assert_int_equal(read.len, 2U);
    assert_memory_equal(out, wire, sizeof(wire));

    /* 单一事实源：应用本地改值，主站下一次读取即为新值。 */
    value = 0xBEEFU;
    assert_true(
        iolink_result_succeeded(iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out))));
    assert_int_equal(out[0], 0xBEU);
    assert_int_equal(out[1], 0xEFU);
}

/* STORAGE 字节串：写入更新缓冲与长度；超过 block_len 返回 0x33。 */
static void test_od_storage_string_round_trip(void** state)
{
    (void) state;
    static uint8_t buffer[8];
    static uint8_t length;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_BYTES(0x0201U, buffer, sizeof(buffer), &length, IOLINK_OD_ACCESS_RW,
                                IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 8U,
                                "StorageString", NULL, NULL),
    };
    iolink_od_app_t app = {.entries = entries, .count = 1U};
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    const uint8_t wire[3] = {'A', 'B', 'C'};
    uint8_t out[8] = {0U};

    const iolink_result_t written = iolink_od_write_value(&ctx, &entries[0], 0U, wire, 3U);
    assert_int_equal(written.code, 0);
    assert_int_equal(written.len, 0U);
    assert_int_equal(length, 3U);
    assert_memory_equal(buffer, wire, sizeof(wire));

    const iolink_result_t read = iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out));
    assert_int_equal(read.code, 0);
    assert_int_equal(read.len, 3U);
    assert_memory_equal(out, wire, sizeof(wire));

    const uint8_t too_long[9] = {0U};
    assert_int_equal(iolink_od_write_value(&ctx, &entries[0], 0U, too_long, sizeof(too_long)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(length, 3U);
}

/* validate 是唯一拒绝点：拒绝时不写后端，也不调用 on_change。 */
static int g_write_hook_calls;
static int g_write_validate_calls;

static iolink_result_t rejecting_write_validate(iolink_app_t* IOLINK_NULLABLE self,
                                                const iolink_od_entry_t* entry, const uint8_t* data,
                                                size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_write_validate_calls++;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
}

static iolink_result_t accepting_write_validate(iolink_app_t* IOLINK_NULLABLE self,
                                                const iolink_od_entry_t* entry, const uint8_t* data,
                                                size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_write_validate_calls++;
    return iolink_result_ok(0U);
}

static void counting_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                            const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_write_hook_calls++;
}

static void test_od_write_hook_semantics(void** state)
{
    (void) state;
    static uint16_t rejected_value = 5U;
    static uint16_t accepted_value = 0U;
    static uint8_t trigger_value = 7U;
    static const iolink_od_entry_t reject_entry[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0202U, &rejected_value, IOLINK_OD_ACCESS_RW,
                                 IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU,
                                 0U, "RejectedByValidate", rejecting_write_validate,
                                 counting_change),
    };
    static const iolink_od_entry_t accept_entry[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0203U, &accepted_value, IOLINK_OD_ACCESS_RW,
                                 IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU,
                                 0U, "AcceptedByValidate", accepting_write_validate,
                                 counting_change),
    };
    static const iolink_od_entry_t trigger_entry[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0204U, &trigger_value, IOLINK_OD_ACCESS_WO,
                                 IOLINK_OD_WRITE_TRIGGER, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U,
                                 "TriggerOnlyHook", NULL, counting_change),
    };
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.self_ref = &cell};
    const uint8_t wire[2] = {0x00U, 0x07U};
    const uint8_t one = 1U;

    g_write_hook_calls = 0;
    g_write_validate_calls = 0;
    assert_int_equal(iolink_od_write_value(&ctx, &reject_entry[0], 0U, wire, 2U).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(rejected_value, 5U);
    assert_int_equal(g_write_validate_calls, 1);
    assert_int_equal(g_write_hook_calls, 0);

    assert_true(
        iolink_result_succeeded(iolink_od_write_value(&ctx, &accept_entry[0], 0U, wire, 2U)));
    assert_int_equal(accepted_value, 7U);
    assert_int_equal(g_write_validate_calls, 2);
    assert_int_equal(g_write_hook_calls, 1);

    g_write_hook_calls = 0;
    assert_true(
        iolink_result_succeeded(iolink_od_write_value(&ctx, &trigger_entry[0], 0U, &one, 1U)));
    assert_int_equal(trigger_value, 7U);
    assert_int_equal(g_write_hook_calls, 1);
}

/* 恢复路径绕过 validate/on_change，只写后端。 */
static int g_restore_hooks;

static iolink_result_t restore_validate(iolink_app_t* IOLINK_NULLABLE self,
                                        const iolink_od_entry_t* entry, const uint8_t* data,
                                        size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_restore_hooks++;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
}

static void restore_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                           const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_restore_hooks++;
}

static iolink_result_t restore_handler_write(iolink_app_t* IOLINK_NULLABLE self,
                                             const iolink_od_entry_t* entry, uint8_t subindex,
                                             const uint8_t* data, size_t len)
{
    uint16_t* value = (uint16_t*) self;
    uint32_t raw = 0U;
    const iolink_result_t decoded = iolink_od_decode(entry, data, len, &raw);

    (void) subindex;
    if (!iolink_result_succeeded(decoded)) {
        return decoded;
    }
    *value = (uint16_t) raw;
    return iolink_result_ok(0U);
}

static void test_od_restore_value_paths(void** state)
{
    (void) state;
    static uint16_t storage_value;
    static uint16_t handler_value;
    static uint8_t string_buffer[8];
    static uint8_t string_length;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0210U, &storage_value, IOLINK_OD_ACCESS_RW,
                                 IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                                 "RestoreStorage", restore_validate, restore_change),
        IOLINK_OD_HANDLER_SCALAR(0x0211U, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_STORE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "RestoreHandler",
                                 NULL, restore_handler_write, NULL, NULL),
        IOLINK_OD_HANDLER_SCALAR(0x0213U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "NoWriter", NULL, NULL,
                                 NULL, NULL),
        IOLINK_OD_STORAGE_BYTES(0x0214U, string_buffer, sizeof(string_buffer), &string_length,
                                IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                IOLINK_OD_STORAGE_VOLATILE, 4U, "RestoreBytes", NULL, NULL),
    };
    test_env_init(&g_od_env, NULL);
    test_env_reset_params(&g_od_env);
    iolink_od_app_t app = {.entries = entries, .count = 4U};
    iolink_app_t* handler_cell = (iolink_app_t * IOLINK_NULLABLE) & handler_value;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &handler_cell};
    const uint8_t wire[2] = {0x12U, 0x34U};
    const uint8_t too_long[5] = {0U};
    uint8_t tag_out[4] = {0U};

    assert_int_equal(
        iolink_od_restore_value(TEST_NULL(iolink_od_ctx_t*), &entries[0], 0U, wire, 2U).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(
        iolink_od_restore_value(&ctx, TEST_NULL(const iolink_od_entry_t*), 0U, wire, 2U).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_restore_value(&ctx, &entries[0], 1U, wire, 2U).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);

    g_restore_hooks = 0;
    assert_true(iolink_result_succeeded(iolink_od_restore_value(&ctx, &entries[0], 0U, wire, 2U)));
    assert_int_equal(storage_value, 0x1234U);
    assert_true(iolink_result_succeeded(iolink_od_restore_value(&ctx, &entries[1], 0U, wire, 2U)));
    assert_int_equal(handler_value, 0x1234U);
    assert_int_equal(g_restore_hooks, 0U); /* 钩子不参与恢复 */

    assert_int_equal(iolink_od_restore_value(&ctx, &entries[2], 0U, wire, 2U).code,
                     IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(
        iolink_od_restore_value(&ctx, &entries[3], 0U, too_long, sizeof(too_long)).code,
        IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(iolink_od_restore_value(&ctx, &entries[0], 0U, wire, 1U).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);

    /* WO 的内建表项：普通读被方向检查拒绝，恢复路径不处理内建处理器。 */
    iolink_od_entry_t builtin;
    assert_true(iolink_result_succeeded(
        iolink_od_find(NULL, IOLINK_IDX_SYSTEM_COMMAND, 0U, &builtin, NULL)));
    assert_int_equal(iolink_od_restore_value(&ctx, &builtin, 0U, wire, 1U).code,
                     IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(
        iolink_od_read_value(&ctx, &builtin, 0U, string_buffer, sizeof(string_buffer)).code,
        IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);

    /* TAG 恢复走标签存储，不经过 hook。 */
    iolink_od_entry_t tag;
    assert_true(iolink_result_succeeded(iolink_od_find(
        test_params_od(test_env_params(&g_od_env)), IOLINK_IDX_APPLICATION_TAG, 0U, &tag, NULL)));
    assert_true(iolink_result_succeeded(iolink_od_restore_value(&ctx, &tag, 0U, wire, 2U)));
    const iolink_result_t tag_read = test_params_read(
        test_env_params(&g_od_env), IOLINK_IDX_APPLICATION_TAG, 0U, tag_out, sizeof(tag_out));
    assert_int_equal(tag_read.len, 2U);
    assert_memory_equal(tag_out, wire, sizeof(wire));
    assert_int_equal(g_restore_hooks, 0U);
}

/* STORAGE 后端的防御分支：空指针、缺失长度、当前长度超界、无效 datatype。 */
static void test_od_storage_backend_edges(void** state)
{
    (void) state;
    static uint8_t block[4] = {1U, 2U, 3U, 4U};
    static uint8_t block_len = 8U;
    static const iolink_od_entry_t entries[] = {
        {.index = 0x0220U,
         .datatype = IOLINK_OD_DT_U8,
         .access = IOLINK_OD_ACCESS_RW,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = NULL, .str_len = NULL},
         .range_max = 0xFFU,
         .name = "NoValue"},
        {.index = 0x0221U,
         .datatype = IOLINK_OD_DT_OCTET_STRING,
         .access = IOLINK_OD_ACCESS_RW,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = block, .str_len = NULL},
         .block_len = sizeof(block),
         .capacity = sizeof(block),
         .name = "NoLength"},
        {.index = 0x0222U,
         .datatype = IOLINK_OD_DT_OCTET_STRING,
         .access = IOLINK_OD_ACCESS_RW,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = block, .str_len = &block_len},
         .block_len = sizeof(block),
         .capacity = sizeof(block),
         .name = "CurrentLen"},
        {.index = 0x0223U,
         .datatype = 0xFFU,
         .access = IOLINK_OD_ACCESS_RW,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = block, .str_len = &block_len},
         .name = "BadCodec"},
    };
    iolink_od_app_t app = {.entries = entries, .count = 4U};
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    uint8_t out[8] = {0U};
    const uint8_t wire[2] = {0x00U, 0x07U};

    assert_int_equal(iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_write_value(&ctx, &entries[0], 0U, wire, 1U).code,
                     IOLINK_RESULT_INVALID);

    assert_int_equal(iolink_od_read_value(&ctx, &entries[1], 0U, out, sizeof(out)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_restore_value(&ctx, &entries[1], 0U, wire, 1U).code,
                     IOLINK_RESULT_INVALID);

    /* 当前长度 8 超过 block_len 与 capacity：读取显式失败，不截断、不写输出、
     * 不改长度元数据。 */
    block_len = 8U;
    (void) memset(out, 0xA5, sizeof(out));
    assert_int_equal(iolink_od_read_value(&ctx, &entries[2], 0U, out, sizeof(out)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    for (size_t i = 0U; i < sizeof(out); i++) {
        assert_int_equal(out[i], 0xA5U);
    }
    assert_int_equal(block_len, 8U);

    /* 长度合法后读边界：容量足够成功，输出不足拒绝。 */
    block_len = (uint8_t) sizeof(block);
    const iolink_result_t full = iolink_od_read_value(&ctx, &entries[2], 0U, out, sizeof(out));
    assert_int_equal(full.code, 0);
    assert_int_equal(full.len, 4U);
    assert_memory_equal(out, block, sizeof(block));
    uint8_t tight[2];
    (void) memset(tight, 0x6D, sizeof(tight));
    assert_int_equal(iolink_od_read_value(&ctx, &entries[2], 0U, tight, sizeof(tight)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    for (size_t i = 0U; i < sizeof(tight); i++) {
        assert_int_equal(tight[i], 0x6DU);
    }

    /* 输入超过 capacity 或 block_len：写入与恢复都不越过缓冲。 */
    const uint8_t too_long[5] = {0x11U, 0x22U, 0x33U, 0x44U, 0x55U};
    const uint8_t block_before[4] = {1U, 2U, 3U, 4U};
    assert_int_equal(
        iolink_od_restore_value(&ctx, &entries[2], 0U, too_long, sizeof(too_long)).code,
        IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(iolink_od_write_value(&ctx, &entries[2], 0U, too_long, sizeof(too_long)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_memory_equal(block, block_before, sizeof(block_before));
    assert_int_equal(block_len, (uint8_t) sizeof(block));

    /* 空串：capacity 与 block_len 都非零时写入长度为 0 合法。 */
    const iolink_result_t empty =
        iolink_od_write_value(&ctx, &entries[2], 0U, TEST_NULL(const uint8_t*), 0U);
    assert_int_equal(empty.code, 0);
    assert_int_equal(block_len, 0U);

    /* len 超过 capacity 但仍不超过 block_len：手工构造的描述同样不被接受，
     * 且不更新缓冲、不更新长度、不触发 on_change。 */
    block_len = 0U;
    (void) memcpy(block, block_before, sizeof(block));
    iolink_od_entry_t oversized = entries[2];
    oversized.block_len = 8U;
    oversized.capacity = sizeof(block);
    oversized.on_change = counting_change;
    iolink_od_app_t oversized_app = {.entries = &oversized, .count = 1U};
    iolink_od_ctx_t oversized_ctx = {.app = &oversized_app, .self_ref = &cell};
    const uint8_t six[6] = {0xA1U, 0xA2U, 0xA3U, 0xA4U, 0xA5U, 0xA6U};

    g_write_hook_calls = 0;
    assert_int_equal(iolink_od_write_value(&oversized_ctx, &oversized, 0U, six, sizeof(six)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(iolink_od_restore_value(&oversized_ctx, &oversized, 0U, six, sizeof(six)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_memory_equal(block, block_before, sizeof(block_before));
    assert_int_equal(block_len, 0U);
    assert_int_equal(g_write_hook_calls, 0);

    /* 无效 datatype：读取与恢复都拒绝。 */
    assert_int_equal(iolink_od_read_value(&ctx, &entries[3], 0U, out, sizeof(out)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_restore_value(&ctx, &entries[3], 0U, wire, 1U).code,
                     IOLINK_RESULT_INVALID);
}

/* --- DS 内部访问模式：只跳过方向，其余边界不变 ---------------------- */

/** @brief DS 镜像内部读写绕过表项方向，但缺后端、容量与子索引仍显式失败。 */
static void test_od_ds_access_mode(void** state)
{
    (void) state;
    uint8_t out[8] = {0U};
    iolink_app_t* no_cell = (iolink_app_t * IOLINK_NULLABLE) NULL;
    iolink_app_t* cell_ref = no_cell;
    iolink_od_app_t app_cell = {.entries = k_no_read_entry, .count = 1U};
    iolink_od_ctx_t ctx = {.app = &app_cell, .self_ref = &cell_ref};

    /* 只写 HANDLER 没有读后端：跳过方向后仍不能凭空读出值。 */
    assert_int_equal(
        od_value_read(&ctx, &k_no_read_entry[0], 0U, out, sizeof(out), OD_VALUE_ACCESS_DS).code,
        IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_od_read_value(&ctx, &k_no_read_entry[0], 0U, out, sizeof(out)).code,
                     IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);

    /* 只读 HANDLER 没有写后端：DS 模式同样不会伪造写入成功。 */
    iolink_od_entry_t read_only = k_single_entry[0];
    read_only.u.handler.write = NULL;
    const uint8_t wire[2] = {0x12U, 0x34U};
    assert_int_equal(
        od_value_write(&ctx, &read_only, 0U, wire, sizeof(wire), OD_VALUE_ACCESS_DS).code,
        IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_od_write_value(&ctx, &read_only, 0U, wire, sizeof(wire)).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    /* STORAGE 字节串：容量与子索引在 DS 模式下仍是硬边界。 */
    static uint8_t block[4] = {1U, 2U, 3U, 4U};
    static uint8_t block_len = 4U;
    iolink_od_entry_t bytes = {.index = 0x0306U,
                               .datatype = IOLINK_OD_DT_OCTET_STRING,
                               .access = IOLINK_OD_ACCESS_RO,
                               .write_semantics = IOLINK_OD_WRITE_STORE,
                               .storage = IOLINK_OD_STORAGE_VOLATILE,
                               .handler = IOLINK_OD_HANDLER_NONE,
                               .backend = IOLINK_OD_BACKEND_STORAGE,
                               .u.storage = {.value = block, .str_len = &block_len},
                               .block_len = sizeof(block),
                               .capacity = sizeof(block),
                               .name = "DsBytes"};
    iolink_od_app_t bytes_app = {.entries = &bytes, .count = 1U};
    ctx.app = &bytes_app;

    assert_int_equal(od_value_read(&ctx, &bytes, 0U, out, 2U, OD_VALUE_ACCESS_DS).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(od_value_read(&ctx, &bytes, 1U, out, sizeof(out), OD_VALUE_ACCESS_DS).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    const uint8_t oversize[5] = {0xA1U, 0xA2U, 0xA3U, 0xA4U, 0xA5U};
    assert_int_equal(
        od_value_write(&ctx, &bytes, 0U, oversize, sizeof(oversize), OD_VALUE_ACCESS_DS).code,
        IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(block_len, 4U);
}

/* --- 容量上限与协议上限各自独立生效 -------------------------------- */

/** @brief 当前长度分别只越过 capacity 或只越过 block_len 时都显式失败。 */
static void test_od_bytes_capacity_and_block_len_are_independent(void** state)
{
    (void) state;
    static uint8_t roomy[8] = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};
    static uint8_t over_capacity_len = 5U;
    static uint8_t over_block_len_len = 5U;
    static const iolink_od_entry_t entries[] = {
        /* 只读、无协议上限，物理缓冲够大，但声明容量 4 < 当前长度 5。 */
        {.index = 0x0224U,
         .datatype = IOLINK_OD_DT_OCTET_STRING,
         .access = IOLINK_OD_ACCESS_RO,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = roomy, .str_len = &over_capacity_len},
         .block_len = 0U,
         .capacity = 4U,
         .name = "OverCapacityOnly"},
        /* 容量 8 够大，但协议上限 4 < 当前长度 5。 */
        {.index = 0x0225U,
         .datatype = IOLINK_OD_DT_OCTET_STRING,
         .access = IOLINK_OD_ACCESS_RW,
         .write_semantics = IOLINK_OD_WRITE_VOLATILE,
         .storage = IOLINK_OD_STORAGE_VOLATILE,
         .handler = IOLINK_OD_HANDLER_NONE,
         .backend = IOLINK_OD_BACKEND_STORAGE,
         .u.storage = {.value = roomy, .str_len = &over_block_len_len},
         .block_len = 4U,
         .capacity = sizeof(roomy),
         .name = "OverBlockLenOnly"},
    };
    iolink_od_app_t app = {.entries = entries, .count = 2U};
    iolink_app_t* cell = NULL;
    iolink_od_ctx_t ctx = {.app = &app, .self_ref = &cell};
    uint8_t out[8];

    (void) memset(out, 0xA5, sizeof(out));
    assert_int_equal(iolink_od_read_value(&ctx, &entries[0], 0U, out, sizeof(out)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    for (size_t i = 0U; i < sizeof(out); i++) {
        assert_int_equal(out[i], 0xA5U);
    }
    assert_int_equal(over_capacity_len, 5U);

    (void) memset(out, 0xA5, sizeof(out));
    assert_int_equal(iolink_od_read_value(&ctx, &entries[1], 0U, out, sizeof(out)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    for (size_t i = 0U; i < sizeof(out); i++) {
        assert_int_equal(out[i], 0xA5U);
    }
    assert_int_equal(over_block_len_len, 5U);
}

/* --- 五构造器的字段契约 ------------------------------------------------ */

static uint8_t g_field_u8 = 0x11U;
static uint16_t g_field_u16 = 0x2222U;
static uint32_t g_field_u32 = 0x33333333U;
static uint8_t g_field_bool = 1U;
static uint8_t g_field_bytes[6];
static uint8_t g_field_bytes_len;

/** @brief 五个构造器展开后落到表项字段的实际值（编译脚本只验证接受/拒绝）。 */
static void test_od_constructor_fields(void** state)
{
    (void) state;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x0300U, &g_field_u8, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
                                 IOLINK_OD_STORAGE_VOLATILE, 1U, 200U, 7U, "FieldU8",
                                 accepting_write_validate, counting_change),
        IOLINK_OD_STORAGE_SCALAR(0x0301U, &g_field_u16, IOLINK_OD_ACCESS_RW,
                                 IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU, 9U,
                                 "FieldU16", NULL, NULL),
        IOLINK_OD_STORAGE_SCALAR(0x0302U, &g_field_u32, IOLINK_OD_ACCESS_RO,
                                 IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U,
                                 0xFFFFFFFFU, 0U, "FieldU32", NULL, NULL),
        IOLINK_OD_STORAGE_BOOL(0x0303U, &g_field_bool, IOLINK_OD_ACCESS_RW,
                               IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U,
                               "FieldBool", NULL, counting_change),
        IOLINK_OD_STORAGE_BYTES(0x0304U, g_field_bytes, sizeof(g_field_bytes), &g_field_bytes_len,
                                IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                IOLINK_OD_STORAGE_VOLATILE, 5U, "FieldBytes", NULL, NULL),
        IOLINK_OD_HANDLER_SCALAR(0x0305U, IOLINK_OD_DT_U16, IOLINK_OD_ACCESS_LOCK_PARAM,
                                 IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU, 3U,
                                 "FieldHandler", single_read, single_write,
                                 accepting_write_validate, counting_change),
    };

    /* STORAGE 标量：datatype 由所指对象宽度推导，存储指针与范围随实参落地。 */
    assert_int_equal(entries[0].datatype, IOLINK_OD_DT_U8);
    assert_int_equal(entries[0].backend, IOLINK_OD_BACKEND_STORAGE);
    assert_ptr_equal(entries[0].u.storage.value, &g_field_u8);
    assert_null(entries[0].u.storage.str_len);
    assert_int_equal(entries[0].block_len, 0U);
    assert_int_equal(entries[0].capacity, 0U);
    assert_int_equal(entries[0].range_min, 1U);
    assert_int_equal(entries[0].range_max, 200U);
    assert_int_equal(entries[0].scalar_default, 7U);
    assert_ptr_equal(entries[0].validate, accepting_write_validate);
    assert_ptr_equal(entries[0].on_change, counting_change);
    assert_string_equal(entries[0].name, "FieldU8");

    assert_int_equal(entries[1].datatype, IOLINK_OD_DT_U16);
    assert_ptr_equal(entries[1].u.storage.value, &g_field_u16);
    assert_int_equal(entries[1].range_max, 0xFFFFU);
    assert_int_equal(entries[1].storage, IOLINK_OD_STORAGE_DS);
    assert_int_equal(entries[1].write_semantics, IOLINK_OD_WRITE_VOLATILE);
    assert_null(entries[1].validate);
    assert_null(entries[1].on_change);

    assert_int_equal(entries[2].datatype, IOLINK_OD_DT_U32);
    assert_ptr_equal(entries[2].u.storage.value, &g_field_u32);
    assert_int_equal(entries[2].access, IOLINK_OD_ACCESS_RO);
    assert_int_equal(entries[2].range_max, 0xFFFFFFFFU);

    /* BOOL 是显式构造器：datatype 固定 BooleanT，值域上限 1。 */
    assert_int_equal(entries[3].datatype, IOLINK_OD_DT_BOOL);
    assert_ptr_equal(entries[3].u.storage.value, &g_field_bool);
    assert_int_equal(entries[3].range_max, 1U);
    assert_ptr_equal(entries[3].on_change, counting_change);

    /* STORAGE 字节串：capacity 与 block_len 是两个独立字段，缓冲与长度指针原样保存。 */
    assert_int_equal(entries[4].datatype, IOLINK_OD_DT_OCTET_STRING);
    assert_ptr_equal(entries[4].u.storage.value, g_field_bytes);
    assert_ptr_equal(entries[4].u.storage.str_len, &g_field_bytes_len);
    assert_int_equal(entries[4].capacity, sizeof(g_field_bytes));
    assert_int_equal(entries[4].block_len, 5U);

    /* HANDLER 标量：datatype 显式，access 只承载锁策略，方向由回调推导。 */
    assert_int_equal(entries[5].datatype, IOLINK_OD_DT_U16);
    assert_int_equal(entries[5].backend, IOLINK_OD_BACKEND_HANDLER);
    assert_int_equal(entries[5].access, IOLINK_OD_ACCESS_LOCK_PARAM);
    assert_int_equal(od_entry_access(&entries[5]),
                     IOLINK_OD_ACCESS_LOCK_PARAM | IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE);
    assert_ptr_equal(entries[5].u.handler.read, single_read);
    assert_ptr_equal(entries[5].u.handler.write, single_write);
    assert_ptr_equal(entries[5].validate, accepting_write_validate);
    assert_ptr_equal(entries[5].on_change, counting_change);
}

/* --- HANDLER 字节串：锁策略、callbacks、独立协议上限 ------------------- */

static uint8_t g_handler_bytes[6];

static iolink_result_t handler_bytes_read(iolink_app_t* IOLINK_NULLABLE self,
                                          const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    if (cap < 1U) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    out[0] = g_handler_bytes[0];
    return iolink_result_ok(1U);
}

static iolink_result_t handler_bytes_write(iolink_app_t* IOLINK_NULLABLE self,
                                           const iolink_od_entry_t* entry, uint8_t subindex,
                                           const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    if (len > sizeof(g_handler_bytes)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    (void) memcpy(g_handler_bytes, data, len);
    return iolink_result_ok(0U);
}

static void test_od_handler_bytes_fields(void** state)
{
    (void) state;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_HANDLER_BYTES(0x0306U, IOLINK_OD_ACCESS_LOCK_PARAM, IOLINK_OD_WRITE_VOLATILE,
                                IOLINK_OD_STORAGE_VOLATILE, 5U, "FieldHandlerBytes",
                                handler_bytes_read, handler_bytes_write, accepting_write_validate,
                                counting_change),
    };

    assert_int_equal(entries[0].datatype, IOLINK_OD_DT_OCTET_STRING);
    assert_int_equal(entries[0].backend, IOLINK_OD_BACKEND_HANDLER);
    assert_int_equal(entries[0].access, IOLINK_OD_ACCESS_LOCK_PARAM);
    assert_int_equal(entries[0].block_len, 5U);
    assert_int_equal(entries[0].capacity, 0U);
    assert_ptr_equal(entries[0].u.handler.read, handler_bytes_read);
    assert_ptr_equal(entries[0].u.handler.write, handler_bytes_write);
    assert_ptr_equal(entries[0].validate, accepting_write_validate);
    assert_ptr_equal(entries[0].on_change, counting_change);
    assert_int_equal(od_entry_access(&entries[0]),
                     IOLINK_OD_ACCESS_LOCK_PARAM | IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE);
    assert_string_equal(entries[0].name, "FieldHandlerBytes");
}

/* --- 应用表复位钩子（SystemCommand 0x82 / 0x83） ------------------------- */

/** @brief 记录钩子收到的参数，并可选择返回一个错误。 */
typedef struct
{
    unsigned calls;
    uint8_t scalar_at_call; /* 钩子被调用时 VOLATILE 标量已是什么值 */
    iolink_app_t* last_self;
    const iolink_od_app_t* last_app;
    iolink_result_t result;
} od_reset_probe_t;

static uint8_t g_reset_vol_scalar;

static od_reset_probe_t g_reset_probe;

static iolink_result_t od_reset_hook(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_app_t* app)
{
    g_reset_probe.calls++;
    g_reset_probe.scalar_at_call = g_reset_vol_scalar;
    g_reset_probe.last_self = self;
    g_reset_probe.last_app = app;
    return g_reset_probe.result;
}

/**
 * @brief 没有钩子时 0x82 仍然成功（库只复位 DS 集合）。
 *
 * 应用没有额外表项要处理时不必提供钩子；复位不应因此失败。
 */
static void test_od_reset_without_hook_succeeds(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app = {.entries = NULL, .count = 0U, .reset = NULL};
    uint8_t buf[8] = {0U};

    test_env_init(&g_od_env, NULL);
    assert_int_equal(iolink_isdu_init(&ctx, &s_od_no_instance_cell), 0);
    ctx.od = &app;
    ctx.device_info = test_env_info(&g_od_env);

    const uint8_t cmd = (uint8_t) IOLINK_CMD_RESTORE_FACTORY_SETTINGS;
    assert_int_equal(od_write(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, sizeof(buf)), 0);
}

/**
 * @brief 钩子收到 `self` 与表本身（通过真实的 0x82 分发）。
 *
 * 返回非零是唯一能报告复位失败的路径；这里只验证成功时 `self`/`app` 的传递，
 * 失败路径由下一条用例覆盖。
 */
static void test_od_reset_hook_receives_self_and_table(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app = {.entries = NULL, .count = 0U, .reset = od_reset_hook};
    uint8_t buf[8] = {0U};
    int app_state = 0;

    (void) memset(&g_reset_probe, 0, sizeof(g_reset_probe));
    g_reset_probe.result = iolink_result_ok(0U);
    iolink_app_t* state_cell = (iolink_app_t*) &app_state;

    test_env_init(&g_od_env, NULL);
    assert_int_equal(iolink_isdu_init(&ctx, &state_cell), 0);
    ctx.od = &app;
    ctx.device_info = test_env_info(&g_od_env);

    const uint8_t cmd = (uint8_t) IOLINK_CMD_RESTORE_FACTORY_SETTINGS;
    assert_int_equal(od_write(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, sizeof(buf)), 0);
    assert_int_equal(g_reset_probe.calls, 1U);
    assert_ptr_equal(g_reset_probe.last_self, (iolink_app_t*) &app_state);
    assert_ptr_equal(g_reset_probe.last_app, &app);
}

/**
 * @brief 0x82 会把应用钩子的失败报告成否定应答。
 *
 * 这条用例走真实的 ISDU 命令分发，确认钩子确实被接进了复位流程，而不是
 * 只在本模块里可调用。
 */
static void test_od_reset_hook_failure_rejects_factory_reset(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app = {.entries = NULL, .count = 0U, .reset = od_reset_hook};
    uint8_t buf[8] = {0U};

    (void) memset(&g_reset_probe, 0, sizeof(g_reset_probe));
    g_reset_probe.result = iolink_result_error((int16_t) IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);

    test_env_init(&g_od_env, NULL);
    assert_int_equal(iolink_isdu_init(&ctx, &s_od_no_instance_cell), 0);
    /* 用本用例自己的表（带钩子），不用环境里那张。 */
    ctx.od = &app;
    ctx.device_info = test_env_info(&g_od_env);

    const uint8_t cmd = (uint8_t) IOLINK_CMD_RESTORE_FACTORY_SETTINGS;
    /* 否定应答是 2 字节：0x80 + ErrorCode（没有中间的 0x81）。 */
    assert_int_equal(od_write(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x80U);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
    assert_int_equal(g_reset_probe.calls, 1U);
}

/** @brief 钩子成功时 0x82 回肯定应答，且只调用一次。 */
static void test_od_reset_hook_success_accepts_factory_reset(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_od_app_t app = {.entries = NULL, .count = 0U, .reset = od_reset_hook};
    uint8_t buf[8] = {0U};

    (void) memset(&g_reset_probe, 0, sizeof(g_reset_probe));
    g_reset_probe.result = iolink_result_ok(0U);

    test_env_init(&g_od_env, NULL);
    assert_int_equal(iolink_isdu_init(&ctx, &s_od_no_instance_cell), 0);
    ctx.od = &app;
    ctx.device_info = test_env_info(&g_od_env);

    const uint8_t cmd = (uint8_t) IOLINK_CMD_RESTORE_FACTORY_SETTINGS;
    /* 无载荷的成功应答是 0 字节（不是 1 字节的 0x00）。 */
    assert_int_equal(od_write(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, sizeof(buf)), 0);
    assert_int_equal(g_reset_probe.calls, 1U);
}

/* --- `iolink_od_reset_app()` 自己复位的表项 ------------------------------ */

/** @brief 库自己复位的两类表项：VOLATILE 标量与 VOLATILE 字节串。 */
#define RESET_VOL_SCALAR_IDX 0x0070U
#define RESET_VOL_BYTES_IDX 0x0071U
#define RESET_DS_SCALAR_IDX 0x0072U
#define RESET_HANDLER_IDX 0x0073U
#define RESET_TRIGGER_IDX 0x0074U
#define RESET_RO_IDX 0x0075U
#define RESET_VOL_BYTES_CAP 8U
#define RESET_VOL_BYTES_DEFAULT_LEN 3U

static uint8_t g_reset_vol_bytes[RESET_VOL_BYTES_CAP];
static uint8_t g_reset_vol_bytes_len;
static uint8_t g_reset_ds_scalar;
static unsigned g_reset_on_change_calls;
static unsigned g_reset_validate_calls;

/** @brief 记录 `on_change` 被触发的次数（应用靠它落盘）。 */
static void reset_on_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                            const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_reset_on_change_calls++;
}

/** @brief 复位不应经过 validate：默认值是构造期常量，不是待审输入。 */
static iolink_result_t reset_validate(iolink_app_t* IOLINK_NULLABLE self,
                                      const iolink_od_entry_t* entry, const uint8_t* data,
                                      size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_reset_validate_calls++;
    return iolink_result_ok(0U);
}

/** @brief HANDLER 后端的读回调：库不知道它的默认值，只做占位。 */
static iolink_result_t reset_handler_read(iolink_app_t* IOLINK_NULLABLE self,
                                          const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    (void) out;
    (void) cap;
    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
}

/** @brief HANDLER 后端的复位钩子：库不知道它的默认值。 */
static iolink_result_t reset_handler_write(iolink_app_t* IOLINK_NULLABLE self,
                                           const iolink_od_entry_t* entry, uint8_t subindex,
                                           const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    (void) data;
    (void) len;
    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
}

static uint8_t g_reset_handler_value;
static uint8_t g_reset_trigger_value;
static uint8_t g_reset_ro_value;

static unsigned g_reset_trigger_actions;

/** @brief TRIGGER 表项的动作钩子：复位时**不**应被执行。 */
static void reset_trigger_action(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                                 const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_reset_trigger_actions++;
}

static iolink_od_entry_t g_reset_entries[6];
static iolink_od_app_t g_reset_app;
static const uint8_t k_reset_bytes_default[RESET_VOL_BYTES_DEFAULT_LEN] = {0x11U, 0x22U, 0x33U};

/** @brief 建一张含四类表项的表：VOLATILE 标量/字节串、DS 标量、HANDLER。 */
static int reset_setup(void** state)
{
    (void) state;
    g_reset_vol_scalar = 0x5AU;
    g_reset_vol_bytes_len = RESET_VOL_BYTES_CAP;
    (void) memset(g_reset_vol_bytes, 0xEE, sizeof(g_reset_vol_bytes));
    g_reset_ds_scalar = 0x5AU;
    g_reset_handler_value = 0x5AU;
    g_reset_trigger_value = 0x5AU;
    g_reset_ro_value = 0x5AU;
    g_reset_trigger_actions = 0U;
    g_reset_on_change_calls = 0U;
    g_reset_validate_calls = 0U;

    g_reset_entries[0] = (iolink_od_entry_t) IOLINK_OD_STORAGE_SCALAR(
        RESET_VOL_SCALAR_IDX, &g_reset_vol_scalar, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
        IOLINK_OD_STORAGE_VOLATILE, 0U, 200U, 7U, "VolScalar", reset_validate, reset_on_change);
    g_reset_entries[1] = (iolink_od_entry_t) IOLINK_OD_STORAGE_BYTES(
        RESET_VOL_BYTES_IDX, g_reset_vol_bytes, RESET_VOL_BYTES_CAP, &g_reset_vol_bytes_len,
        IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE, RESET_VOL_BYTES_CAP,
        "VolBytes", NULL, reset_on_change);
    /* 带上 `block_default` 需要结构体赋值，宏不暴露这个字段。 */
    g_reset_entries[1].block_default = k_reset_bytes_default;
    g_reset_entries[2] = (iolink_od_entry_t) IOLINK_OD_STORAGE_SCALAR(
        RESET_DS_SCALAR_IDX, &g_reset_ds_scalar, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
        IOLINK_OD_STORAGE_DS, 0U, 200U, 9U, "DsScalar", NULL, reset_on_change);
    g_reset_entries[3] = (iolink_od_entry_t) IOLINK_OD_HANDLER_SCALAR(
        RESET_HANDLER_IDX, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE,
        0U, 200U, 3U, "HandlerScalar", reset_handler_read, reset_handler_write, NULL, NULL);
    /* TRIGGER：值不保存、动作由 on_change 实现。工厂复位不应凭空执行它。 */
    g_reset_entries[4] = (iolink_od_entry_t) IOLINK_OD_STORAGE_SCALAR(
        RESET_TRIGGER_IDX, &g_reset_trigger_value, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_TRIGGER,
        IOLINK_OD_STORAGE_VOLATILE, 0U, 200U, 7U, "TriggerScalar", NULL, reset_trigger_action);
    /* 只读 STORAGE：主站也写不了它，不是"可复位的参量"。 */
    g_reset_entries[5] = (iolink_od_entry_t) IOLINK_OD_STORAGE_SCALAR(
        RESET_RO_IDX, &g_reset_ro_value, IOLINK_OD_ACCESS_RO, IOLINK_OD_WRITE_STORE,
        IOLINK_OD_STORAGE_VOLATILE, 0U, 200U, 7U, "RoScalar", NULL, NULL);
    (void) g_reset_handler_value;

    g_reset_app.entries = g_reset_entries;
    g_reset_app.count = 6U;
    g_reset_app.reset = od_reset_hook;
    (void) memset(&g_reset_probe, 0, sizeof(g_reset_probe));
    g_reset_probe.result = iolink_result_ok(0U);
    return 0;
}

/**
 * @brief VOLATILE 标量写回 `scalar_default`，且不经过 validate。
 *
 * 默认值是构造期常量，不是主站送来的待审输入；跑 `validate` 只会让"表项自己
 * 声明的默认值"被应用逻辑否决。
 */
static void test_od_reset_restores_volatile_scalar(void** state)
{
    (void) state;
    assert_int_equal(g_reset_vol_scalar, 0x5AU);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    assert_int_equal(g_reset_vol_scalar, 7U);
    assert_int_equal(g_reset_validate_calls, 0U);
}

/**
 * @brief VOLATILE 字节串把长度置 0（空串），不写 `block_default`。
 *
 * `block_len` 是容量上限，不是默认值长度——库无从知道默认内容多长。需要恢复
 * 具体默认字节的应用在 `reset` 钩子里做。
 */
static void test_od_reset_restores_volatile_bytes(void** state)
{
    (void) state;
    assert_int_equal(g_reset_vol_bytes_len, RESET_VOL_BYTES_CAP);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));
    assert_int_equal(g_reset_vol_bytes_len, 0U);

    /* 表项已经声明了 block_default（见 reset_setup），长度照样归 0：库不猜
     * 默认内容的长度。 */
    assert_memory_equal(g_reset_entries[1].block_default, k_reset_bytes_default,
                        RESET_VOL_BYTES_DEFAULT_LEN);
    assert_int_equal(g_reset_vol_bytes_len, 0U);
}

/**
 * @brief DS 集合的表项**不**由本函数复位（归 `iolink_ds_factory_reset()`）。
 *
 * 两边都处理会让同一条表项被写两次、`on_change` 触发两次。
 */
static void test_od_reset_skips_ds_entries(void** state)
{
    (void) state;
    assert_int_equal(g_reset_ds_scalar, 0x5AU);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    assert_int_equal(g_reset_ds_scalar, 0x5AU);
}

/** @brief `on_change` 对每条被库复位的表项各触发一次，应用据此落盘。 */
static void test_od_reset_notifies_on_change_per_entry(void** state)
{
    (void) state;
    assert_int_equal(g_reset_on_change_calls, 0U);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    /* 标量 + 字节串；DS 与 HANDLER 表项不参与。 */
    assert_int_equal(g_reset_on_change_calls, 2U);
}

/**
 * @brief `IOLINK_OD_WRITE_TRIGGER` 表项不被复位：值不保存，动作也不执行。
 *
 * TRIGGER 的语义是"写只触发动作、不保存值"（示教/学习一类）。工厂复位时写
 * 默认值会让 0x82 凭空执行一次动作，这是可观测量（应用会重新标定）。
 */
static void test_od_reset_skips_trigger_entries(void** state)
{
    (void) state;
    assert_int_equal(g_reset_trigger_value, 0x5AU);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    assert_int_equal(g_reset_trigger_value, 0x5AU);
    assert_int_equal(g_reset_trigger_actions, 0U);
}

/** @brief 只读 STORAGE 表项不被复位：主站写不了它，它也不是参量。 */
static void test_od_reset_skips_read_only_entries(void** state)
{
    (void) state;
    assert_int_equal(g_reset_ro_value, 0x5AU);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    assert_int_equal(g_reset_ro_value, 0x5AU);
}

/**
 * @brief `scalar_default` 越界时复位失败，而不是"不判范围"地硬写。
 *
 * 复位跳过应用自己的 `validate`，但 datatype codec 的长度/范围检查仍然生效
 * （与 `iolink_ds_factory_reset()` 同一口径）。默认值越界说明表项自相矛盾，
 * 此时失败是正确结果。这里用裸表项绕开初始化自检（`IOLINK_FEATURE_VALIDATE`
 * 开启时它会被 `OD_VALIDATE_ERR_DEFAULT_RANGE` 拒绝）。
 */
static void test_od_reset_reports_out_of_range_default(void** state)
{
    (void) state;
    uint8_t value = 0x5AU;
    iolink_od_entry_t entry = {.index = RESET_VOL_SCALAR_IDX,
                               .datatype = IOLINK_OD_DT_U8,
                               .access = IOLINK_OD_ACCESS_RW,
                               .write_semantics = IOLINK_OD_WRITE_STORE,
                               .storage = IOLINK_OD_STORAGE_VOLATILE,
                               .handler = IOLINK_OD_HANDLER_NONE,
                               .backend = IOLINK_OD_BACKEND_STORAGE,
                               .u.storage = {.value = &value, .str_len = NULL},
                               .range_min = 0U,
                               .range_max = 10U,
                               .scalar_default = 200U,
                               .name = "BadDefault"};
    iolink_od_app_t app = {.entries = &entry, .count = 1U, .reset = NULL};

    const iolink_result_t failed = iolink_od_reset_app(&app, NULL);

    assert_false(iolink_result_succeeded(failed));
    assert_int_equal(failed.code, IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    /* 越界值没有被硬写进去。 */
    assert_int_equal(value, 0x5AU);
}

/**
 * @brief `entries == NULL && count > 0` 是畸形表：显式失败，不解引用空指针。
 *
 * 初始化自检只在 `IOLINK_FEATURE_VALIDATE=1` 时跑，OD-only 集成方与裁剪构建
 * 都可能把畸形表送到这里。
 */
static void test_od_reset_rejects_entries_null_with_count(void** state)
{
    (void) state;
    const iolink_od_app_t app = {.entries = NULL, .count = 3U, .reset = od_reset_hook};

    const iolink_result_t failed = iolink_od_reset_app(&app, NULL);

    assert_false(iolink_result_succeeded(failed));
    assert_int_equal(failed.code, IOLINK_RESULT_INVALID);
    assert_int_equal(g_reset_probe.calls, 0U);
}

/**
 * @brief 钩子在库侧复位**之后**被调用一次。
 *
 * 顺序是契约的一部分：钩子负责应用私有状态，它看到 VOLATILE 参量时那些参量
 * 必须已经是默认值，否则钩子会基于旧值做判断。只断言 `calls == 1` 无法区分
 * "先钩子后表项"。
 */
static void test_od_reset_calls_hook_after_entries(void** state)
{
    (void) state;
    assert_int_equal(g_reset_probe.calls, 0U);

    assert_true(iolink_result_succeeded(iolink_od_reset_app(&g_reset_app, NULL)));

    assert_int_equal(g_reset_probe.calls, 1U);
    assert_ptr_equal(g_reset_probe.last_app, &g_reset_app);
    assert_int_equal(g_reset_probe.scalar_at_call, 7U);
}

/** @brief 库侧成功但钩子失败：整体失败，错误来自钩子。 */
static void test_od_reset_reports_hook_failure(void** state)
{
    (void) state;
    g_reset_probe.result = iolink_result_error((int16_t) IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);

    const iolink_result_t failed = iolink_od_reset_app(&g_reset_app, NULL);

    assert_false(iolink_result_succeeded(failed));
    assert_int_equal(failed.code, IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
    /* 库侧仍然生效了：失败不回滚已复位的表项。 */
    assert_int_equal(g_reset_vol_scalar, 7U);
}

/** @brief NULL 表：直接成功，不解引用任何东西。 */
static void test_od_reset_null_table_succeeds(void** state)
{
    (void) state;
    assert_true(iolink_result_succeeded(iolink_od_reset_app(NULL, NULL)));
}

/* -------------------------------------------------------------------------
 * 显式非零 subindex：表项自己就是该元素，max_subindex == 0 只表示没有
 * 额外元素。ISDU 与设备级入口必须读写同一元素，且元素之间互不影响。
 * ------------------------------------------------------------------------- */

#define SUBINDEX_IDX 0x0130U

static uint16_t g_subindex_values[2];
static iolink_od_entry_t k_subindex_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(SUBINDEX_IDX, &g_subindex_values[0], IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "SubindexOne", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(SUBINDEX_IDX, &g_subindex_values[1], IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "SubindexTwo", NULL, NULL),
};

/* -------------------------------------------------------------------------
 * 默认值入口：唯一回调、参数透传与错误透传
 * ------------------------------------------------------------------------- */

typedef struct
{
    unsigned calls;                          /**< 回调被调用次数 */
    unsigned reset_calls;                    /**< 旧 `reset` 钩子被调用次数 */
    iolink_result_t result;                  /**< 回调返回值 */
    iolink_app_t* IOLINK_NULLABLE last_self; /**< 回调收到的实例指针 */
    bool last_notify;                        /**< 回调收到的 notify */
} od_defaults_probe_t;

static od_defaults_probe_t g_defaults_probe;

static iolink_result_t defaults_hook(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    g_defaults_probe.calls++;
    g_defaults_probe.last_self = self;
    g_defaults_probe.last_notify = notify;
    return g_defaults_probe.result;
}

static iolink_result_t defaults_reset_hook(iolink_app_t* IOLINK_NULLABLE self,
                                           const iolink_od_app_t* app)
{
    (void) self;
    (void) app;
    g_defaults_probe.reset_calls++;
    return iolink_result_ok(0U);
}

/* 参数错误必须显式失败，且不得退化为调用旧 `reset` 钩子。 */
static void test_od_apply_defaults_rejects_missing_hook(void** state)
{
    (void) state;
    const iolink_od_app_t no_defaults = {
        .entries = k_change_entry, .count = 1U, .reset = defaults_reset_hook};

    (void) memset(&g_defaults_probe, 0, sizeof(g_defaults_probe));
    g_defaults_probe.result = iolink_result_ok(0U);
    g_od_change_calls = 0;

    assert_int_equal(iolink_od_apply_defaults(NULL, NULL, true).code, IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_apply_defaults(&no_defaults, NULL, true).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(g_defaults_probe.calls, 0U);
    assert_int_equal(g_defaults_probe.reset_calls, 0U);
    /* 表项上的 on_change 同样不得触发。 */
    assert_int_equal(g_od_change_calls, 0);
}

/* notify 与 self 原样到达回调；成功时返回 0。 */
static void test_od_apply_defaults_passes_arguments(void** state)
{
    (void) state;
    static int sentinel;
    iolink_od_app_t app = {.entries = k_change_entry, .count = 1U, .reset = defaults_reset_hook};
    app.defaults = defaults_hook;

    (void) memset(&g_defaults_probe, 0, sizeof(g_defaults_probe));
    g_defaults_probe.result = iolink_result_ok(0U);
    g_od_change_calls = 0;

    /* 复位事件：notify = true，声明允许的 NULL 实例原样透传。 */
    iolink_result_t result = iolink_od_apply_defaults(&app, NULL, true);
    assert_int_equal(result.code, 0);
    assert_int_equal(g_defaults_probe.calls, 1U);
    assert_true(g_defaults_probe.last_notify);
    assert_null(g_defaults_probe.last_self);

    /* 初始化：notify = false，非 NULL 实例原样透传。 */
    result = iolink_od_apply_defaults(&app, (iolink_app_t*) &sentinel, false);
    assert_int_equal(result.code, 0);
    assert_int_equal(g_defaults_probe.calls, 2U);
    assert_false(g_defaults_probe.last_notify);
    assert_ptr_equal(g_defaults_probe.last_self, (iolink_app_t*) &sentinel);

    /* 整块入口不碰表项：不调用旧 reset，也不触发 on_change。 */
    assert_int_equal(g_defaults_probe.reset_calls, 0U);
    assert_int_equal(g_od_change_calls, 0);
}

/* 回调的失败码原样透传（负值内部错误与正值 ISDU ErrorCode）。 */
static void test_od_apply_defaults_propagates_errors(void** state)
{
    (void) state;
    iolink_od_app_t app = {.entries = NULL, .count = 0U};
    app.defaults = defaults_hook;

    (void) memset(&g_defaults_probe, 0, sizeof(g_defaults_probe));

    g_defaults_probe.result = iolink_result_error(IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_od_apply_defaults(&app, NULL, false).code, IOLINK_RESULT_INVALID);

    g_defaults_probe.result = iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PARAM_SET_INVALID);
    assert_int_equal(iolink_od_apply_defaults(&app, NULL, true).code,
                     IOLINK_ISDU_ERROR_PARAM_SET_INVALID);
    assert_int_equal(g_defaults_probe.calls, 2U);
}

static void test_od_non_zero_subindex_entries(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_od_app_t app = {.entries = k_subindex_entries,
                           .count = sizeof(k_subindex_entries) / sizeof(k_subindex_entries[0])};
    iolink_od_entry_t merged[8];
    iolink_od_app_t with_tags;
    iolink_isdu_ctx_t* isdu;
    uint8_t buf[8] = {0U};
    const uint8_t wire_one[2] = {0x00U, 0x01U};
    const uint8_t wire_two[2] = {0x00U, 0x02U};
    const uint8_t wire_local[2] = {0x33U, 0x44U};
    iolink_result_t result;

    /* 表项在构造器里固定为 sub 0，这里显式声明它们各自的元素。 */
    k_subindex_entries[0].subindex = 1U;
    k_subindex_entries[1].subindex = 2U;
    g_subindex_values[0] = 0U;
    g_subindex_values[1] = 0U;

    with_tags = test_od_with_tags(&app, NULL, merged, 8U);
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, NULL, NULL, &with_tags), 0);

    isdu = test_dll_isdu(&dev.ctx);

    /* ISDU 按子索引分别写入两个元素。 */
    assert_int_equal(isdu_send_write_request(isdu, SUBINDEX_IDX, 1U, wire_one, 2U), 1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, buf, sizeof(buf)), 0);
    assert_int_equal(g_subindex_values[0], 0x0001U);

    assert_int_equal(isdu_send_write_request(isdu, SUBINDEX_IDX, 2U, wire_two, 2U), 1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, buf, sizeof(buf)), 0);
    assert_int_equal(g_subindex_values[1], 0x0002U);
    assert_int_equal(g_subindex_values[0], 0x0001U);

    /* ISDU 读回各自的值，仍不串扰。 */
    assert_int_equal(od_read(isdu, SUBINDEX_IDX, 1U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x00U);
    assert_int_equal(buf[1], 0x01U);
    assert_int_equal(od_read(isdu, SUBINDEX_IDX, 2U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[0], 0x00U);
    assert_int_equal(buf[1], 0x02U);

    /* 设备级入口写 sub 1：只更新该元素。 */
    result = iolink_device_od_write(&dev.ctx, SUBINDEX_IDX, 1U, wire_local, sizeof(wire_local));
    assert_int_equal(result.code, 0);
    assert_int_equal(g_subindex_values[0], 0x3344U);
    assert_int_equal(g_subindex_values[1], 0x0002U);

    result = iolink_device_od_read(&dev.ctx, SUBINDEX_IDX, 1U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 2U);
    assert_int_equal(buf[0], 0x33U);
    assert_int_equal(buf[1], 0x44U);
    result = iolink_device_od_read(&dev.ctx, SUBINDEX_IDX, 2U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 2U);
    assert_int_equal(buf[0], 0x00U);
    assert_int_equal(buf[1], 0x02U);

    /* sub 0 没有任何表项：ISDU 报索引不可用，设备级入口不代理。 */
    assert_int_equal(od_read(isdu, SUBINDEX_IDX, 0U, buf, sizeof(buf)), 2);
    assert_int_equal(buf[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    result = iolink_device_od_read(&dev.ctx, SUBINDEX_IDX, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, IOLINK_RESULT_NOT_HANDLED);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_od_single_entry_parameter, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_switching_sensor, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_table_contract, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_codec_edges, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_table_sorted, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_namespace_empty_app, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_namespace_device_specific_index, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_namespace_fixed_index_not_overridden, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_namespace_matches_find, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_lookup_edges, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_value_layer_edges, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_value_layer_missing_self_ref, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_value_layer_null_cell, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_storage_scalar_round_trip, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_storage_string_round_trip, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_write_hook_semantics, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_restore_value_paths, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_storage_backend_edges, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_ds_access_mode, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_constructor_fields, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_handler_bytes_fields, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_bytes_capacity_and_block_len_are_independent,
                                        od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_index_domain_routing, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_device_specific_fallback, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_truncated_requests_never_execute, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_without_hook_succeeds, od_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_hook_receives_self_and_table, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_hook_failure_rejects_factory_reset, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_hook_success_accepts_factory_reset, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_restores_volatile_scalar, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_restores_volatile_bytes, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_skips_ds_entries, reset_setup, od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_notifies_on_change_per_entry, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_skips_trigger_entries, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_skips_read_only_entries, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_reports_out_of_range_default, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_rejects_entries_null_with_count, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_calls_hook_after_entries, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_reports_hook_failure, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_reset_null_table_succeeds, reset_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_apply_defaults_rejects_missing_hook, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_apply_defaults_passes_arguments, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_apply_defaults_propagates_errors, od_setup,
                                        od_teardown),
        cmocka_unit_test_setup_teardown(test_od_non_zero_subindex_entries, od_setup, od_teardown),
    };

    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
