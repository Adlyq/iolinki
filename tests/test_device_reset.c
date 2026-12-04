/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_device_reset.c
 * @brief 应用侧复位请求（`iolink_device_request_defaults()`）的延迟语义。
 *
 * 复位会改写线上可见的参数集，而请求可能来自 `on_change` —— 那时 ISDU 应答
 * 还在传输途中。因此 `iolink_device_request_defaults()` 只**登记**动作，真正
 * 执行要等累计够被服务的 MasterCycle（与 Back-to-box 同一套节拍）。
 *
 * 本文件钉住三件事：
 *  - 登记之后立刻复位是不允许的（否则主站会读到半旧半新的参数集）；
 *  - 攒够周期之后确实执行了；
 *  - 执行时调用了应用 OD 的 `defaults` 回调（`notify = true`）。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

#include <cmocka.h>

#include "dll_access.h"
#include "iolinki/device.h"
#include "iolinki/port.h"
#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "pump_schedule_probe.h"

/* --- 夹具 ---------------------------------------------------------------- */

static uint64_t g_now_us;

/** @brief 本地临界区实现：单线程用例需要它让初始化探针通过。 */
iolink_critical_state_t iolink_critical_enter(void)
{
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}

static uint64_t test_clock_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return g_now_us;
}

static unsigned g_reset_calls;
static bool g_reset_notify;

static uint8_t g_scalar;
static uint8_t g_tag[8];
static uint8_t g_tag_len;
static iolink_od_entry_t g_entries[2];
static iolink_od_app_t g_od;

/* 默认值只存在于应用侧：复位入口调用本回调，由它整块写回默认值。 */
static iolink_result_t app_defaults_hook(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    g_reset_calls++;
    g_reset_notify = notify;
    g_scalar = 7U;
    g_tag_len = 0U;
    return iolink_result_ok(0U);
}

/**
 * @brief 建一个有 DS 标量表项 + 复位钩子的设备。
 *
 * 标量带 `IOLINK_OD_STORAGE_DS`，默认值由应用的 `defaults` 回调整块写回；
 * 这里只用来断言回调被调用一次且 `notify == true`。
 */
static void init_device(iolink_device_ctx_t* dev, const iolink_device_app_t* app)
{
    static iolink_phy_api_t phy;
    static iolink_stack_config_t stack;
    static iolink_device_config_t config;
    static const iolink_device_info_t identity = {
        .vendor_id = 1234U,
        .device_id = 5678U,
        .min_cycle_time = 10U,
        .revision_id = IOLINK_REVISION_ID_1_1,
    };
    (void) memset(&phy, 0, sizeof(phy));
    (void) memset(&stack, 0, sizeof(stack));
    (void) memset(&config, 0, sizeof(config));

    g_now_us = 1000000U;
    g_scalar = 0x5AU; /* 非默认值，复位后应回到回调写入的默认值 */
    g_tag_len = 0U;
    g_reset_calls = 0U;
    g_reset_notify = false;

    g_entries[0] = (iolink_od_entry_t) IOLINK_OD_STORAGE_SCALAR(
        0x0040U, &g_scalar, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 1U,
        200U, "VendorScalar", NULL, NULL);
    g_entries[1] = (iolink_od_entry_t) IOLINK_OD_STORAGE_BYTES(
        0x0041U, g_tag, sizeof(g_tag), &g_tag_len, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
        IOLINK_OD_STORAGE_VOLATILE, 8U, "VendorTag", NULL, NULL);
    g_od.entries = g_entries;
    g_od.count = 2U;
    g_od.defaults = app_defaults_hook;

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    stack.pd_in_len = 0U;
    stack.pd_out_len = 0U;

    config.phy = &phy;
    config.stack = &stack;
    config.app = app;
    config.device_info = &identity;
    config.od = &g_od;

    assert_int_equal(iolink_device_init(dev, &config), 0);
}

/* --- 用例 ---------------------------------------------------------------- */

/** @brief 登记后立刻：参数未变、钩子未调用。 */
static void test_request_is_deferred(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(g_scalar, 0x5AU);

    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), 0);
    /* 只登记：不写参数、不调钩子。 */
    assert_int_equal(g_scalar, 0x5AU);
    assert_int_equal(g_reset_calls, 0U);
}

/**
 * @brief 攒够 `IOLINK_DEFERRED_CYCLES` 个被服务周期后执行。
 *
 * 计数由 `dll_count_served_cycle()` 推进，与 Back-to-box 同一个节拍。这里直接
 * 调内部推进点，因为宿主没有真实主站来产生 MasterCycle。
 */
static void test_request_executes_after_cycles(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), 0);

    iolink_dll_main_t* dll = test_dll(&dev);
    /* 少一个周期：还没执行。 */
    for (uint8_t i = 0U; i < (uint8_t) (IOLINK_DEFERRED_CYCLES - 1U); i++) {
        test_count_served_cycle(dll);
    }
    assert_int_equal(g_scalar, 0x5AU);
    assert_int_equal(g_reset_calls, 0U);

    /* 补够最后一个周期，并让主泵跑一轮触发执行。 */
    test_count_served_cycle(dll);
    (void) iolink_device_process(&dev);

    assert_int_equal(g_scalar, 7U); /* 回到回调写入的默认值 */
    assert_int_equal(g_reset_calls, 1U);
    assert_true(g_reset_notify);
}

/** @brief 重复请求覆盖前一个动作，并为自己重新计时。 */
static void test_repeat_request_coalesces(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), 0);

    /* 第一次请求已经攒了两个周期，此时第二次请求到来。 */
    iolink_dll_main_t* dll = test_dll(&dev);
    for (uint8_t i = 0U; i < 2U; i++) {
        test_count_served_cycle(dll);
    }
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_FULL), 0);

    /* 计数从零重新开始：补一个周期还不够。 */
    test_count_served_cycle(dll);
    (void) iolink_device_process(&dev);
    assert_int_equal(g_reset_calls, 0U);
    assert_int_equal(g_scalar, 0x5AU);

    /* 补满窗口后只执行一次（后登记的动作）。 */
    for (uint8_t i = 0U; i < 2U; i++) {
        test_count_served_cycle(dll);
    }
    (void) iolink_device_process(&dev);
    assert_int_equal(g_reset_calls, 1U);
    assert_int_equal(g_scalar, 7U);
}

/** @brief 枚举外的动作显式失败，不登记任何东西。 */
static void test_invalid_action_is_rejected(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(iolink_device_request_defaults(&dev, (iolink_app_reset_action_t) 99), -1);

    iolink_dll_main_t* dll = test_dll(&dev);
    for (uint8_t i = 0U; i < 8U; i++) {
        test_count_served_cycle(dll);
    }
    (void) iolink_device_process(&dev);
    assert_int_equal(g_reset_calls, 0U);
    assert_int_equal(g_scalar, 0x5AU);
}

/** @brief 登记确实写进了执行点读的那个字段（本接口**不**唤醒主泵）。 */
static void test_request_books_into_scheduler_state(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), 0);

    /* 调度判据本身（不单独报 NOW）由 `test_pump_schedule.c` 覆盖；这里只钉住
     * "登记写进了执行点读的字段"，避免两处对字段名的理解漂移。 */
    assert_true(pump_probe_has_deferred(test_dll(&dev)));
}

/**
 * @brief 动作 2 置位 DS_UPLOAD_FLAG：请主站把当前参数集备份起来。
 *
 * 这是 §4.7 的头号用例（本地示教后请主站备份）。把
 * `iolink_ds_request_upload()` 换成 `iolink_ds_clear_upload()` 时，其余用例
 * 全都仍然通过——所以副作用必须单独断言。
 */
static void test_request_upload_action_sets_ds_flag(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    iolink_dll_main_t* dll = test_dll(&dev);
    iolink_ds_clear_upload(&dll->ds);
    assert_false(dll->ds.ds_upload_flag);

    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_AND_REQUEST_UPLOAD), 0);
    assert_false(dll->ds.ds_upload_flag); /* 仍然只是登记 */

    for (uint8_t i = 0U; i < (uint8_t) IOLINK_DEFERRED_CYCLES; i++) {
        test_count_served_cycle(dll);
    }
    (void) iolink_device_process(&dev);

    assert_true(dll->ds.ds_upload_flag);
}

/**
 * @brief 动作 3 清除 DS_UPLOAD_FLAG 并复位诊断计数。
 *
 * 两个副作用分别属于 DS 与诊断，任何一半被删掉其余用例都发现不了。
 */
static void test_full_action_clears_ds_flag_and_diagnostics(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    iolink_dll_main_t* dll = test_dll(&dev);
    iolink_ds_request_upload(&dll->ds);
    dll->crc_errors = 5U;
    assert_true(dll->ds.ds_upload_flag);
    assert_int_equal(dll->crc_errors, 5U);

    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_FULL), 0);
    assert_true(dll->ds.ds_upload_flag); /* 仍然只是登记 */

    for (uint8_t i = 0U; i < (uint8_t) IOLINK_DEFERRED_CYCLES; i++) {
        test_count_served_cycle(dll);
    }
    (void) iolink_device_process(&dev);

    assert_false(dll->ds.ds_upload_flag);
    assert_int_equal(dll->crc_errors, 0U);
}

/**
 * @brief 没有被服务的 MasterCycle 时，动作永远不执行。
 *
 * 这是"不唤醒主泵"主动换来的代价，也是最容易被人顺手"修正"掉的一半：
 * 往 `pump_has_work()` 里加一行、或按主泵调用次数计时，都会让这里变成
 * "跑几轮就复位"。用例钉住相反的行为。
 */
static void test_without_served_cycles_action_never_runs(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    static const iolink_device_app_t app = {.time_us = test_clock_us};

    init_device(&dev, &app);
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), 0);

    /* 反复跑主泵，但不产生任何被服务的 MasterCycle。 */
    for (uint8_t i = 0U; i < 20U; i++) {
        (void) iolink_device_process(&dev);
    }

    assert_int_equal(g_scalar, 0x5AU);
    assert_int_equal(g_reset_calls, 0U);
}

/** @brief 未初始化的上下文显式拒绝：登记了也没有东西会执行它。 */
static void test_uninitialized_ctx_is_rejected(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;

    (void) memset(&dev, 0, sizeof(dev));
    assert_int_equal(iolink_device_request_defaults(&dev, IOLINK_APP_RESET_VALUES), -1);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_request_is_deferred),
        cmocka_unit_test(test_request_executes_after_cycles),
        cmocka_unit_test(test_repeat_request_coalesces),
        cmocka_unit_test(test_invalid_action_is_rejected),
        cmocka_unit_test(test_request_books_into_scheduler_state),
        cmocka_unit_test(test_request_upload_action_sets_ds_flag),
        cmocka_unit_test(test_full_action_clears_ds_flag_and_diagnostics),
        cmocka_unit_test(test_without_served_cycles_action_never_runs),
        cmocka_unit_test(test_uninitialized_ctx_is_rejected),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
