/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_pump_hooks_ceil.c
 * @brief `iolink_ms_to_ticks_ceil()` 的换算边界。
 *
 * 这个 helper 只有在启用 `include/iolinki/port_freertos.h` 的 FreeRTOS 端口里
 * 才会被用到；它必须对 `IOLINK_PUMP_NOW` / `IOLINK_PUMP_FOREVER` 和
 * `configTICK_RATE_HZ` 不是 1000 整数倍的情况都给出正确结果，否则
 * "按截止时间睡眠"会退化成忙等或睡过头。
 *
 * 本文件用一份最小的 FreeRTOS 桩来驱动它，不引入 FreeRTOS 依赖。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>

/* --- 最小 FreeRTOS 桩（只覆盖 port_freertos.h 用到的那几个符号） ---------
 *
 * 桩头在 tests/mocks/freertos/ 下，由 tests/CMakeLists.txt 加进 include 路径。
 * 这里只提供实现。 */

#include "FreeRTOS.h"

/* 通过真实的 `IOLINK_PORT_CONFIG_FILE` seam 启用端口配置头。这正是应用集成
 * 时的用法：应用先包含 FreeRTOS，再由 `port.h` 在解析默认值之前把
 * `port_freertos.h` 拉进来。
 *
 * 顺序很重要：`iolinki/port.h` 必须先于任何会间接包含它的头（例如
 * `iolinki/device.h`）被引入，否则 `IOLINK_PORT_H` 保护宏已置位，这一行
 * 就变成空操作、"seam 被编译到"的断言也就成了假的。下面的用例断言
 * `IOLINK_PLATFORM_CRITICAL_READY == 1`，即端口宏确实接管了。 */
#define IOLINK_PORT_CONFIG_FILE "iolinki/port_freertos.h"
#include "iolinki/port.h"

#include "iolinki/device.h"

static UBaseType_t g_mask_set_count;
static UBaseType_t g_mask_clear_count;
static UBaseType_t g_mask_value;

UBaseType_t portSET_INTERRUPT_MASK_FROM_ISR(void)
{
    g_mask_set_count++;
    return g_mask_value;
}

void portCLEAR_INTERRUPT_MASK_FROM_ISR(UBaseType_t state)
{
    g_mask_clear_count++;
    g_mask_value = state;
}

/* port.h 经 IOLINK_PORT_CONFIG_FILE 已经引入 port_freertos.h，这里再 include
 * 一次是幂等的（保护宏），同时保证"直接 include"这条用法也被编译到。 */
#include "iolinki/port_freertos.h"

/* --- 用例 ---------------------------------------------------------------- */

/**
 * @brief `IOLINK_PORT_CONFIG_FILE` seam 确实生效：端口宏接管了临界区。
 *
 * 这条断言是"seam 路径被真正编译到"的证据。若 include 顺序退回成"先
 * `device.h` 再 seam"，本用例会失败，而不是像之前那样静默地什么都没测。
 */
static void test_port_config_seam_took_over(void** state)
{
    (void) state;
    assert_int_equal(IOLINK_PLATFORM_CRITICAL_READY, 1);
}

static void test_now_maps_to_zero(void** state)
{
    (void) state;
    /* 0 = 立即再调一次主泵：0 tick 让 ulTaskNotifyTake 马上返回。 */
    assert_int_equal(iolink_ms_to_ticks_ceil(IOLINK_PUMP_NOW), (TickType_t) 0);
}

static void test_forever_maps_to_max_delay(void** state)
{
    (void) state;
    /* 必须先判 FOREVER：pdMS_TO_TICKS(0xFFFFFFFF) 会在乘法处溢出。 */
    assert_int_equal(iolink_ms_to_ticks_ceil(IOLINK_PUMP_FOREVER), portMAX_DELAY);
}

static void test_ceil_never_rounds_to_zero(void** state)
{
    (void) state;
    /* 1 ms 在 1024 Hz 下是 1.024 tick：向下取整会得到 0（忙等），
     * 向上取整必须是 2。 */
    assert_int_equal(iolink_ms_to_ticks_ceil(1U), (TickType_t) 2);
}

static void test_exact_multiple_is_not_inflated(void** state)
{
    (void) state;
    /* 1000 ms @1024 Hz = 1024 tick，没有余数，不得多给一个 tick。 */
    assert_int_equal(iolink_ms_to_ticks_ceil(1000U), (TickType_t) 1024);
}

static void test_large_delay_saturates_instead_of_overflowing(void** state)
{
    (void) state;
    /* 0xFFFFFFFE ms 换算后会超过 portMAX_DELAY：必须饱和，不能回绕成小值。 */
    assert_int_equal(iolink_ms_to_ticks_ceil(0xFFFFFFFEU), portMAX_DELAY);
}

static void test_critical_section_token_roundtrip(void** state)
{
    (void) state;
    /* 端口的 token 实现必须把 enter 拿到的屏蔽状态原样交回 exit。 */
    g_mask_set_count = 0U;
    g_mask_clear_count = 0U;
    g_mask_value = 0x3U;

    const iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
    assert_int_equal(crit, (iolink_critical_state_t) 0x3U);
    IOLINK_CRITICAL_EXIT(crit);

    assert_int_equal(g_mask_set_count, 1U);
    assert_int_equal(g_mask_clear_count, 1U);
    assert_int_equal(g_mask_value, (UBaseType_t) 0x3U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_port_config_seam_took_over),
        cmocka_unit_test(test_now_maps_to_zero),
        cmocka_unit_test(test_forever_maps_to_max_delay),
        cmocka_unit_test(test_ceil_never_rounds_to_zero),
        cmocka_unit_test(test_exact_multiple_is_not_inflated),
        cmocka_unit_test(test_large_delay_saturates_instead_of_overflowing),
        cmocka_unit_test(test_critical_section_token_roundtrip),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
