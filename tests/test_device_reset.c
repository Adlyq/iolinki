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
 *  - 执行时调用了应用 OD 的 `reset` 钩子。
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

static iolink_result_t app_reset_hook(iolink_app_t* IOLINK_NULLABLE self,
                                      const iolink_od_app_t* app)
{
    (void) self;
    (void) app;
    g_reset_calls++;
    return iolink_result_ok(0U);
}

static uint8_t g_scalar;
static uint8_t g_tag[8];
static uint8_t g_tag_len;
static iolink_od_entry_t g_entries[2];
static iolink_od_app_t g_od;

/**
 * @brief 建一个有 DS 标量表项 + 复位钩子的设备。
 *
 * 标量带 `IOLINK_OD_STORAGE_DS`，因此库的 `iolink_ds_factory_reset()` 会把它
 * 写回 `scalar_default`；钩子则负责库不管的那部分（这里只用来断言被调用）。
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
    g_scalar = 0x5AU; /* 非默认值，复位后应回到 scalar_default */
    g_tag_len = 0U;
    g_reset_calls = 0U;

    g_entries[0] = (iolink_od_entry_t) IOLINK_OD_SCALAR_STORAGE(
        0x0040U, IOLINK_OD_DT_U8, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS,
        1U, 200U, 7U, "VendorScalar", &g_scalar);
    g_entries[1] = (iolink_od_entry_t) IOLINK_OD_BYTES_STORAGE(
        0x0041U, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE, 8U,
        "VendorTag", g_tag, &g_tag_len);
    g_od.entries = g_entries;
    g_od.count = 2U;
    g_od.reset = app_reset_hook;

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

    assert_int_equal(g_scalar, 7U); /* 回到 scalar_default */
    assert_int_equal(g_reset_calls, 1U);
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

/** @brief 登记确实写进了调度器/执行点读的那个字段。 */
static void test_pending_request_keeps_pump_awake(void** state)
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

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_request_is_deferred),
        cmocka_unit_test(test_request_executes_after_cycles),
        cmocka_unit_test(test_repeat_request_coalesces),
        cmocka_unit_test(test_invalid_action_is_rejected),
        cmocka_unit_test(test_pending_request_keeps_pump_awake),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
