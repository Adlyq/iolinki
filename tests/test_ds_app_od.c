/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_ds_app_od.c
 * @brief 应用 OD 表参与数据存储（DS）集合的端到端契约。
 *
 * 覆盖：
 *  - `config->od` 被设备层绑定到 DS，`IOLINK_OD_STORAGE_DS` 应用项进入
 *    集合（标准表在前、应用表按表序）；
 *  - 下载态写入应用 DS 参数被暂存，ParamDownloadEnd 后才生效；
 *  - `iolink_ds_serialize()` 输出应用项，VOLATILE 项不进入 DS；
 *  - `iolink_ds_apply_image()` 能恢复应用参数；
 *  - 恢复前的整份预校验：非法记录让整次恢复失败，先前记录不生效。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/data_storage.h"
#include "iolinki/device.h"
#include "iolinki/isdu.h"
#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "dll_access.h"
#include "test_helpers.h"
#include "test_null.h"

#define APP_DS_IDX 0x0180U
#define APP_VOLATILE_IDX 0x0181U

typedef struct
{
    uint16_t ds_value;
    uint16_t volatile_value;
    uint16_t override_value;
} app_state_t;

static app_state_t g_app_state;
/* 设备配置保存的是指针：应用表必须比设备上下文存活更久。 */
static iolink_od_app_t g_app_od;
/* 设备还内置三个标签（0x0018-0x001A），由测试 shim 提供；合并表在设备
 * 初始化前填入，同样必须比设备上下文存活更久。 */
static iolink_od_entry_t g_app_od_storage[64];
static iolink_od_app_t g_merged_od;

/* 0x0180 属于 DS；0x0181 只是普通可写参数。值直接绑定应用变量。 */
static const iolink_od_entry_t k_app_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(APP_DS_IDX, &g_app_state.ds_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU,
                             "AppStoredParameter", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_VOLATILE_IDX, &g_app_state.volatile_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU,
                             "AppVolatileParameter", NULL, NULL),
};

/* 默认值入口：把本文件的应用参数恢复成初始值。 */
static iolink_result_t app_values_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify);

static void app_od_init(iolink_od_app_t* app)
{
    app->entries = k_app_entries;
    app->count = sizeof(k_app_entries) / sizeof(k_app_entries[0]);
    app->defaults = app_values_defaults;
}

static int ds_app_setup(void** state)
{
    (void) state;
    return 0;
}

static int ds_app_teardown(void** state)
{
    (void) state;
    return 0;
}

/** @brief 通过 ISDU 写一个参数并返回应答体长度（成功时为 0）。 */
static int app_write_object(iolink_device_ctx_t* ctx, uint16_t index, const uint8_t* data,
                            uint8_t len, uint8_t* out, size_t out_size)
{
    iolink_isdu_ctx_t* isdu = test_dll_isdu(ctx);

    assert_int_equal(isdu_send_write_request(isdu, index, 0U, data, len), 1);
    iolink_isdu_process(isdu);
    return isdu_collect_response(isdu, out, out_size);
}

/** @brief 通过 ISDU 读一个参数并返回数据长度。 */
static int app_read_object(iolink_device_ctx_t* ctx, uint16_t index, uint8_t* out, size_t out_size)
{
    iolink_isdu_ctx_t* isdu = test_dll_isdu(ctx);

    assert_int_equal(isdu_send_read_request(isdu, index, 0U), 1);
    iolink_isdu_process(isdu);
    return isdu_collect_response(isdu, out, out_size);
}

/** @brief 在序列化映像中定位一个记录。 */
static bool image_find_record(const uint8_t* image, size_t len, uint16_t index, uint8_t subindex,
                              const uint8_t** data, size_t* data_len)
{
    size_t pos = 0U;

    while (pos + 4U <= len) {
        const uint16_t rec_index = (uint16_t) (((uint16_t) image[pos] << 8) | image[pos + 1U]);
        const uint8_t rec_sub = image[pos + 2U];
        const size_t rec_len = image[pos + 3U];
        if (pos + 4U + rec_len > len) {
            return false;
        }
        if ((rec_index == index) && (rec_sub == subindex)) {
            if (data != NULL) {
                *data = &image[pos + 4U];
            }
            if (data_len != NULL) {
                *data_len = rec_len;
            }
            return true;
        }
        pos += 4U + rec_len;
    }
    return false;
}

static void init_device_with_app(iolink_test_device_t* dev)
{
    (void) memset(&g_app_state, 0, sizeof(g_app_state));
    g_app_state.ds_value = 0x1111U;
    g_app_state.volatile_value = 0x2222U;
    app_od_init(&g_app_od);
    g_merged_od = test_od_with_tags(&g_app_od, NULL, g_app_od_storage, 64U);

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(dev, NULL, NULL, &g_merged_od), 0);
}

/* 应用 DS 项进入集合，VOLATILE 项不进入。 */
static void test_app_ds_membership(void** state)
{
    (void) state;
    iolink_test_device_t dev;

    init_device_with_app(&dev);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);
    assert_int_equal(iolink_od_ds_count(), 0U);
    assert_int_equal(iolink_od_ds_count_app(&g_merged_od), 4U);
    assert_int_equal(iolink_ds_param_count(ds), 4U);

    /* 应用表按表序：应用 DS 项在前，三个标签由测试 shim 追加。 */
    iolink_od_entry_t entry;
    assert_true(iolink_result_succeeded(iolink_ds_param_entry(ds, 0U, &entry)));
    assert_int_equal(entry.index, APP_DS_IDX);
    assert_true(iolink_result_succeeded(iolink_ds_param_entry(ds, 3U, &entry)));
    assert_int_equal(entry.index, IOLINK_IDX_LOCATION_TAG);
    assert_int_equal(entry.subindex, 0U);
    assert_int_equal(iolink_ds_param_entry(ds, 4U, &entry).code, IOLINK_RESULT_NOT_HANDLED);
    assert_int_equal(iolink_ds_param_entry(ds, 0U, TEST_NULL(iolink_od_entry_t*)).code,
                     IOLINK_RESULT_INVALID);

    assert_true(iolink_od_is_ds(&g_app_od, APP_DS_IDX, 0U));
    assert_false(iolink_od_is_ds(&g_app_od, APP_VOLATILE_IDX, 0U));
}

/* 下载态写入被暂存；VOLATILE 参数立即生效且不进镜像。 */
static void test_app_ds_download_stages_then_commits(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t resp[8] = {0U};

    init_device_with_app(&dev);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    assert_int_equal(iolink_ds_handle_param_command(ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U), 0);
    assert_true(iolink_ds_downloading(ds));
    const size_t staged_before = ds->image_len;

    const uint8_t stored[2] = {0xABU, 0xCDU};
    assert_int_equal(app_write_object(&dev.ctx, APP_DS_IDX, stored, 2U, resp, sizeof(resp)), 0);
    /* 暂存期间参数值不变，但镜像已增长。 */
    assert_int_equal(g_app_state.ds_value, 0x1111U);
    assert_true(ds->image_len > staged_before);

    const uint8_t volatile_value[2] = {0x33U, 0x44U};
    const size_t image_after_ds = ds->image_len;
    assert_int_equal(
        app_write_object(&dev.ctx, APP_VOLATILE_IDX, volatile_value, 2U, resp, sizeof(resp)), 0);
    assert_int_equal(g_app_state.volatile_value, 0x3344U);
    assert_int_equal(ds->image_len, image_after_ds);

    assert_int_equal(iolink_ds_handle_param_command(ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), 0);
    assert_int_equal(g_app_state.ds_value, 0xABCDU);

    /* 序列化映像包含应用 DS 记录，且不包含 VOLATILE 参数。 */
    uint8_t image[IOLINK_DS_IMAGE_MAX];
    const int serialized = iolink_ds_serialize(ds, image, sizeof(image));
    assert_true(serialized > 0);
    const uint8_t* data = NULL;
    size_t data_len = 0U;
    assert_true(image_find_record(image, (size_t) serialized, APP_DS_IDX, 0U, &data, &data_len));
    assert_int_equal(data_len, 2U);
    assert_memory_equal(data, stored, 2U);
    assert_false(image_find_record(image, (size_t) serialized, APP_VOLATILE_IDX, 0U, NULL, NULL));
}

/* apply_image 能恢复应用 DS 参数。 */
static void test_app_ds_apply_image_restores(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t backup[IOLINK_DS_IMAGE_MAX];
    size_t backup_len = 0U;

    init_device_with_app(&dev);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    g_app_state.ds_value = 0xABCDU;
    assert_true(iolink_ds_build_image(ds) > 0);
    const uint8_t* image = iolink_ds_get_image(ds, &backup_len);
    assert_non_null(image);
    assert_true(backup_len <= sizeof(backup));
    (void) memcpy(backup, image, backup_len);

    g_app_state.ds_value = 0x0001U;
    assert_int_equal(iolink_ds_apply_image(ds, backup, backup_len), 0);
    assert_int_equal(g_app_state.ds_value, 0xABCDU);
}

/* 非法记录让整次恢复失败，且先前记录不生效。 */
static void test_app_ds_rejects_whole_image(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t resp[8] = {0U};

    init_device_with_app(&dev);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    const uint8_t old_tag[3] = {'O', 'L', 'D'};
    assert_int_equal(
        app_write_object(&dev.ctx, IOLINK_IDX_FUNCTION_TAG, old_tag, 3U, resp, sizeof(resp)), 0);

    /* 第一条合法（FunctionTag = "OK"），第二条 ApplicationTag 超过 32 字节。
       预校验必须在写入任何参数之前拒绝整份镜像。 */
    uint8_t bad[4U + 2U + 4U + 40U];
    size_t pos = 0U;
    bad[pos++] = 0x00U;
    bad[pos++] = 0x19U; /* FunctionTag */
    bad[pos++] = 0x00U;
    bad[pos++] = 0x02U;
    bad[pos++] = 'O';
    bad[pos++] = 'K';
    bad[pos++] = 0x00U;
    bad[pos++] = 0x18U; /* ApplicationTag */
    bad[pos++] = 0x00U;
    bad[pos++] = 40U;
    (void) memset(&bad[pos], 'A', 40U);
    pos += 40U;

    uint8_t tag[40] = {0U};
    uint8_t before_app_tag[40] = {0U};
    const size_t before_app_cap = sizeof(before_app_tag);
    const int before_app_len =
        app_read_object(&dev.ctx, IOLINK_IDX_APPLICATION_TAG, before_app_tag, before_app_cap);
    assert_true(before_app_len > 0);

    assert_int_equal(iolink_ds_apply_image(ds, bad, pos), IOLINK_RESULT_INVALID);

    const int kept_fun = app_read_object(&dev.ctx, IOLINK_IDX_FUNCTION_TAG, tag, sizeof(tag));
    assert_int_equal(kept_fun, 3);
    assert_memory_equal(tag, "OLD", 3U);
    (void) memset(tag, 0, sizeof(tag));
    const int kept_app = app_read_object(&dev.ctx, IOLINK_IDX_APPLICATION_TAG, tag, sizeof(tag));
    assert_int_equal(kept_app, before_app_len);
    assert_memory_equal(tag, before_app_tag, (size_t) before_app_len);

    /* 合法镜像仍能完整恢复。 */
    const uint8_t new_tag[3] = {'N', 'E', 'W'};
    assert_int_equal(
        app_write_object(&dev.ctx, IOLINK_IDX_FUNCTION_TAG, new_tag, 3U, resp, sizeof(resp)), 0);
    assert_true(iolink_ds_build_image(ds) > 0);
    size_t image_len = 0U;
    const uint8_t* image = iolink_ds_get_image(ds, &image_len);
    assert_non_null(image);
    uint8_t backup[IOLINK_DS_IMAGE_MAX];
    assert_true(image_len <= sizeof(backup));
    (void) memcpy(backup, image, image_len);

    const uint8_t reset_tag[3] = {'O', 'L', 'D'};
    assert_int_equal(
        app_write_object(&dev.ctx, IOLINK_IDX_FUNCTION_TAG, reset_tag, 3U, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_apply_image(ds, backup, image_len), 0);
    (void) memset(tag, 0, sizeof(tag));
    const int restored_fun = app_read_object(&dev.ctx, IOLINK_IDX_FUNCTION_TAG, tag, sizeof(tag));
    assert_int_equal(restored_fun, 3);
    assert_memory_equal(tag, "NEW", 3U);
}

/* -------------------------------------------------------------------------
 * 单向 STORAGE DS 参数：镜像内部读写不按外部方向过滤
 * ------------------------------------------------------------------------- */

#define APP_RO_DS_IDX 0x0182U
#define APP_WO_DS_IDX 0x0183U

static uint16_t g_ro_ds_value;
static uint16_t g_wo_ds_value;

/* 只读/只写的 STORAGE 参数同样属于 DS 集合：备份、恢复和出厂复位的目标是
 * 整个参数集，不代表主站对这些对象有对应方向的外部访问权。 */
static const iolink_od_entry_t k_directional_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(APP_RO_DS_IDX, &g_ro_ds_value, IOLINK_OD_ACCESS_RO,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU,
                             "ReadOnlyStored", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_WO_DS_IDX, &g_wo_ds_value, IOLINK_OD_ACCESS_WO,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU,
                             "WriteOnlyStored", NULL, NULL),
};

static void init_device_with_table(iolink_test_device_t* dev, const iolink_od_app_t* app)
{
    g_merged_od = test_od_with_tags(app, NULL, g_app_od_storage, 64U);
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(dev, NULL, NULL, &g_merged_od), 0);
}

/** @brief 追加一条 2 字节标量记录，返回新的写入位置。 */
static size_t image_put_u16(uint8_t* image, size_t pos, uint16_t index, uint16_t value)
{
    image[pos++] = (uint8_t) (index >> 8);
    image[pos++] = (uint8_t) (index & 0xFFU);
    image[pos++] = 0U;
    image[pos++] = 2U;
    image[pos++] = (uint8_t) (value >> 8);
    image[pos++] = (uint8_t) (value & 0xFFU);
    return pos;
}

/* 上传、下载与出厂复位都走 DS 内部访问：只读项能被读取和写回，只写项也能
 * 被上传。外部设备 API 与 ISDU 仍按表项方向拒绝。 */
static void test_app_ds_single_direction_internal_access(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_od_app_t app = {
        .entries = k_directional_entries, .count = 2U, .defaults = app_values_defaults};
    uint8_t resp[8] = {0U};
    uint8_t buf[8] = {0U};

    g_ro_ds_value = 0x1234U;
    g_wo_ds_value = 0x5678U;
    init_device_with_table(&dev, &app);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    /* 上传：两条单向项都进入镜像并携带真实值。 */
    assert_true(iolink_ds_build_image(ds) > 0);
    size_t image_len = 0U;
    const uint8_t* image = iolink_ds_get_image(ds, &image_len);
    assert_non_null(image);
    const uint8_t* data = NULL;
    size_t data_len = 0U;
    assert_true(image_find_record(image, image_len, APP_RO_DS_IDX, 0U, &data, &data_len));
    assert_int_equal(data_len, 2U);
    assert_int_equal(data[0], 0x12U);
    assert_int_equal(data[1], 0x34U);
    assert_true(image_find_record(image, image_len, APP_WO_DS_IDX, 0U, &data, &data_len));
    assert_int_equal(data_len, 2U);
    assert_int_equal(data[0], 0x56U);
    assert_int_equal(data[1], 0x78U);

    /* 外部方向：只写项不可读、只读项不可写，设备 API 与 ISDU 同为 0x23。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_WO_DS_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    const uint8_t wire[2] = {0xAAU, 0xBBU};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RO_DS_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    assert_int_equal(app_read_object(&dev.ctx, APP_WO_DS_IDX, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    assert_int_equal(
        app_write_object(&dev.ctx, APP_RO_DS_IDX, wire, sizeof(wire), resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    /* 下载/恢复：内部写回不受外部方向限制。 */
    uint8_t img[12];
    size_t pos = image_put_u16(img, 0U, APP_RO_DS_IDX, 0xCAFEU);
    pos = image_put_u16(img, pos, APP_WO_DS_IDX, 0xBEEFU);
    assert_int_equal(iolink_ds_apply_image(ds, img, pos), 0);
    assert_int_equal(g_ro_ds_value, 0xCAFEU);
    assert_int_equal(g_wo_ds_value, 0xBEEFU);

    /* 写回后再次上传仍读到内部真实值。 */
    assert_true(iolink_ds_build_image(ds) > 0);
    image = iolink_ds_get_image(ds, &image_len);
    assert_non_null(image);
    assert_true(image_find_record(image, image_len, APP_RO_DS_IDX, 0U, &data, &data_len));
    assert_int_equal(data_len, 2U);
    assert_int_equal(data[0], 0xCAU);
    assert_int_equal(data[1], 0xFEU);
}

/* 出厂复位同样走普通写核心的 DS 模式：只读/只写 STORAGE 项都恢复默认值。 */
static void test_app_ds_single_direction_factory_reset(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_od_app_t app = {
        .entries = k_directional_entries, .count = 2U, .defaults = app_values_defaults};

    g_ro_ds_value = 0x1234U;
    g_wo_ds_value = 0x5678U;
    init_device_with_table(&dev, &app);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    assert_int_equal(iolink_ds_factory_reset(ds), 0);
    assert_int_equal(g_ro_ds_value, 0U);
    assert_int_equal(g_wo_ds_value, 0U);

    /* 复位是内部写回，不改变外部方向：只读项的主站写仍被拒绝。 */
    const uint8_t wire[2] = {0x00U, 0x01U};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RO_DS_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(g_ro_ds_value, 0U);
}

/* -------------------------------------------------------------------------
 * DS 内部模式：validate/on_change 仍执行，外部方向不因内部模式放宽
 * ------------------------------------------------------------------------- */

#define APP_HOOK_DS_IDX 0x0184U

static uint8_t g_hook_block[8];
static uint8_t g_hook_len;

/* 旧行为由表项默认值承担；现在由这里整块恢复。 */
static iolink_result_t app_values_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    (void) notify;
    g_ro_ds_value = 0U;
    g_wo_ds_value = 0U;
    g_hook_len = 0U;
    return iolink_result_ok(0U);
}
static int g_hook_validate_calls;
static int g_hook_change_calls;
static uint8_t g_hook_last_len;
static bool g_hook_reject;

static iolink_result_t hook_validate(iolink_app_t* IOLINK_NULLABLE self,
                                     const iolink_od_entry_t* entry, const uint8_t* data,
                                     size_t len)
{
    (void) self;
    (void) entry;
    g_hook_validate_calls++;
    if (g_hook_reject && (len > 0U) && (data[0] == 0xEEU)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    }
    return iolink_result_ok(0U);
}

static void hook_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                        const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    g_hook_change_calls++;
    g_hook_last_len = (uint8_t) len;
}

static const iolink_od_entry_t k_hook_entries[] = {
    IOLINK_OD_STORAGE_BYTES(APP_HOOK_DS_IDX, g_hook_block, sizeof(g_hook_block), &g_hook_len,
                            IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS,
                            sizeof(g_hook_block), "HookedStored", hook_validate, hook_change),
};

static void hook_counters_reset(void)
{
    g_hook_validate_calls = 0;
    g_hook_change_calls = 0;
    g_hook_last_len = 0xFFU;
}

/* DS 内部访问只跳过方向：apply_image 的预校验与提交各执行一次 validate，
 * on_change 只在提交成功后通知一次；validate 拒绝时值/长度/通知都不变。
 * factory reset 没有预校验阶段，只执行一次 validate + 一次 on_change。 */
static void test_app_ds_internal_mode_keeps_hooks(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_od_app_t app = {.entries = k_hook_entries, .count = 1U, .defaults = app_values_defaults};
    static const uint8_t seed[2] = {0x11U, 0x22U};

    g_hook_len = sizeof(seed);
    (void) memcpy(g_hook_block, seed, sizeof(seed));
    init_device_with_table(&dev, &app);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    /* 预校验拒绝：不写入、不改长度、不通知。 */
    g_hook_reject = true;
    hook_counters_reset();
    const uint8_t rejected[7] = {0x01U, 0x84U, 0x00U, 0x03U, 0xEEU, 0x01U, 0x02U};
    assert_int_equal(iolink_ds_apply_image(ds, rejected, sizeof(rejected)), -2);
    assert_int_equal(g_hook_validate_calls, 1);
    assert_int_equal(g_hook_change_calls, 0);
    assert_int_equal(g_hook_len, sizeof(seed));
    assert_memory_equal(g_hook_block, seed, sizeof(seed));

    /* 合法镜像：预校验 + 提交各一次 validate，提交后通知一次并已落值。 */
    g_hook_reject = false;
    hook_counters_reset();
    const uint8_t accepted[7] = {0x01U, 0x84U, 0x00U, 0x03U, 0x33U, 0x44U, 0x55U};
    assert_int_equal(iolink_ds_apply_image(ds, accepted, sizeof(accepted)), 0);
    assert_int_equal(g_hook_validate_calls, 2);
    assert_int_equal(g_hook_change_calls, 1);
    assert_int_equal(g_hook_last_len, 3U);
    assert_int_equal(g_hook_len, 3U);
    assert_memory_equal(g_hook_block, &accepted[4], 3U);

    /* 出厂复位只调用应用默认值回调；库不再逐条写值，因此 validate 与
     * on_change 都不触发，值由回调自己恢复。 */
    hook_counters_reset();
    assert_int_equal(iolink_ds_factory_reset(ds), 0);
    assert_int_equal(g_hook_validate_calls, 0);
    assert_int_equal(g_hook_change_calls, 0);
    assert_int_equal(g_hook_len, 0U);
}

/* DOWNLOAD_START 只打开暂存，不放宽 ISDU/设备入口的方向：单向项的反方向
 * 请求仍 0x23，且不会向暂存镜像追加记录。 */
static void test_app_ds_download_start_keeps_external_direction(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_od_app_t app = {
        .entries = k_directional_entries, .count = 2U, .defaults = app_values_defaults};
    uint8_t resp[8] = {0U};
    uint8_t buf[8] = {0U};

    g_ro_ds_value = 0x1234U;
    g_wo_ds_value = 0x5678U;
    init_device_with_table(&dev, &app);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    assert_int_equal(iolink_ds_handle_param_command(ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U), 0);
    assert_true(iolink_ds_downloading(ds));
    const size_t image_before = ds->image_len;

    /* 只写项：设备 API 直接按表项方向拒绝；ISDU 在下载期间先被协议层的
     * "参数读取锁定"拒绝（0x22，Table B.10），方向并未因内部模式放宽。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_WO_DS_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    assert_int_equal(app_read_object(&dev.ctx, APP_WO_DS_IDX, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* 只读项：外部写在暂存前就被方向检查拒绝。 */
    const uint8_t wire[2] = {0xAAU, 0xBBU};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RO_DS_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(
        app_write_object(&dev.ctx, APP_RO_DS_IDX, wire, sizeof(wire), resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    assert_int_equal(ds->image_len, image_before);
    assert_int_equal(g_ro_ds_value, 0x1234U);
    assert_int_equal(g_wo_ds_value, 0x5678U);

    /* 结束传输后，只写项的读取门槛回到方向检查本身（0x23）。 */
    iolink_ds_abort(ds);
    assert_int_equal(app_read_object(&dev.ctx, APP_WO_DS_IDX, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
}

/* -------------------------------------------------------------------------
 * 非法当前长度的序列化中止
 * ------------------------------------------------------------------------- */

#define APP_BLOCK_LEN_DS_IDX 0x0185U
#define APP_CAPACITY_DS_IDX 0x0186U

static uint8_t g_block_len_bytes[8];
static uint8_t g_block_len_current;
static uint8_t g_capacity_bytes[4];
static uint8_t g_capacity_current;

/* 两个表项在 init 时都合法；测试只改运行期的当前长度。 */
static const iolink_od_entry_t k_block_len_entry[] = {
    IOLINK_OD_STORAGE_BYTES(APP_BLOCK_LEN_DS_IDX, g_block_len_bytes, sizeof(g_block_len_bytes),
                            &g_block_len_current, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
                            IOLINK_OD_STORAGE_DS, 4U, "BlockLenBound", NULL, NULL),
};

static const iolink_od_entry_t k_capacity_entry[] = {
    IOLINK_OD_STORAGE_BYTES(APP_CAPACITY_DS_IDX, g_capacity_bytes, sizeof(g_capacity_bytes),
                            &g_capacity_current, IOLINK_OD_ACCESS_RO, IOLINK_OD_WRITE_STORE,
                            IOLINK_OD_STORAGE_DS, 0U, "CapacityBound", NULL, NULL),
};

/* 序列化前当前长度越过 block_len/capacity：写镜像与只统计都显式中止，
 * 不写记录、不改镜像元数据；长度恢复后重新序列化成功。 */
static void check_inconsistent_length_rejected(iolink_od_app_t* app, uint8_t* current_len)
{
    iolink_test_device_t dev;
    static uint8_t image[IOLINK_DS_IMAGE_MAX];
    const uint16_t index = app->entries[0].index;

    *current_len = 2U;
    init_device_with_table(&dev, app);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    (void) memset(image, 0xA5, sizeof(image));
    const int good = iolink_ds_serialize(ds, image, sizeof(image));
    assert_true(good > 0);
    const size_t good_len = ds->image_len;
    const uint32_t good_checksum = ds->current_checksum;

    *current_len = 5U;
    (void) memset(image, 0xA5, sizeof(image));
    assert_int_equal(iolink_ds_serialize(ds, image, sizeof(image)), -1);
    assert_int_equal(ds->image_len, good_len);
    assert_int_equal(ds->current_checksum, good_checksum);
    for (size_t i = 0U; i < sizeof(image); i++) {
        assert_int_equal(image[i], 0xA5U);
    }
    assert_false(image_find_record(image, sizeof(image), index, 0U, NULL, NULL));

    assert_int_equal(iolink_ds_serialize(ds, NULL, 0U), -1);
    assert_int_equal(ds->image_len, good_len);
    assert_int_equal(ds->current_checksum, good_checksum);

    *current_len = 3U;
    (void) memset(image, 0, sizeof(image));
    const int fixed = iolink_ds_serialize(ds, image, sizeof(image));
    assert_true(fixed > 0);
    assert_int_equal(ds->image_len, (size_t) fixed);
    const uint8_t* data = NULL;
    size_t data_len = 0U;
    assert_true(image_find_record(image, (size_t) fixed, index, 0U, &data, &data_len));
    assert_int_equal(data_len, 3U);
}

static void test_app_ds_serialize_rejects_block_len_overflow(void** state)
{
    (void) state;
    iolink_od_app_t app = {.entries = k_block_len_entry, .count = 1U};

    check_inconsistent_length_rejected(&app, &g_block_len_current);
}

static void test_app_ds_serialize_rejects_capacity_overflow(void** state)
{
    (void) state;
    iolink_od_app_t app = {.entries = k_capacity_entry, .count = 1U};

    check_inconsistent_length_rejected(&app, &g_capacity_current);
}

/* 0x0040 是设备专用索引：应用表优先于内建错误统计。DS 成员判断必须基于
 * 与普通查表相同的解析结果，而不是另按标准表优先重查。 */
static const iolink_od_entry_t k_override_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(IOLINK_IDX_ERROR_STATS, &g_app_state.override_value,
                             IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U,
                             0xFFFFU, "OverrideErrorStats", NULL, NULL),
};

static void test_app_ds_builtin_override_resolves_same_entry(void** state)
{
    (void) state;
    iolink_od_app_t app = {.entries = k_override_entries,
                           .count = sizeof(k_override_entries) / sizeof(k_override_entries[0])};

    /* 内建 0x0040 错误统计仍然存在，但应用项覆盖了同一索引。 */
    iolink_od_entry_t builtin;
    iolink_od_entry_t resolved;
    const iolink_od_entry_t* app_entry = iolink_od_find_app(&app, IOLINK_IDX_ERROR_STATS, 0U);

    assert_true(
        iolink_result_succeeded(iolink_od_find(NULL, IOLINK_IDX_ERROR_STATS, 0U, &builtin, NULL)));
    assert_true(
        iolink_result_succeeded(iolink_od_find(&app, IOLINK_IDX_ERROR_STATS, 0U, &resolved, NULL)));

    assert_int_equal(builtin.index, IOLINK_IDX_ERROR_STATS);
    assert_int_equal(builtin.handler, IOLINK_OD_HANDLER_ERROR_STATS);
    assert_non_null(app_entry);
    /* 普通查表、应用查表与 is_ds 的输入解析必须是同一项。查表不再返回
     * 表内稳定指针，因此按内容比较：整结构复制，静态表 padding 为 0。 */
    assert_memory_equal(&resolved, app_entry, sizeof(resolved));
    assert_memory_equal(&resolved, &k_override_entries[0], sizeof(resolved));
    assert_memory_not_equal(&resolved, &builtin, sizeof(resolved));
    assert_false((builtin.storage & IOLINK_OD_STORAGE_DS) != 0U);

    assert_true(iolink_od_is_ds(&app, IOLINK_IDX_ERROR_STATS, 0U));
    assert_false(iolink_od_is_ds(NULL, IOLINK_IDX_ERROR_STATS, 0U));
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_app_ds_membership, ds_app_setup, ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_builtin_override_resolves_same_entry,
                                        ds_app_setup, ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_download_stages_then_commits, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_apply_image_restores, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_rejects_whole_image, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_single_direction_internal_access, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_single_direction_factory_reset, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_internal_mode_keeps_hooks, ds_app_setup,
                                        ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_download_start_keeps_external_direction,
                                        ds_app_setup, ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_serialize_rejects_block_len_overflow,
                                        ds_app_setup, ds_app_teardown),
        cmocka_unit_test_setup_teardown(test_app_ds_serialize_rejects_capacity_overflow,
                                        ds_app_setup, ds_app_teardown),
    };

    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
