/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_port_freertos.c
 * @brief 可选 `include/iolinki/port_freertos.h` 的契约。
 *
 * 这个头文件只负责两件事：把临界区换成 FreeRTOS 的 token 形式，以及给发布字
 * 提供真实的获取/释放语义。毫秒→tick 换算**不在这里**——那是调用方的调度
 * 策略，参考写法见 docs/PORTING.md。
 *
 * 本文件用一份最小的 FreeRTOS 桩驱动它，不引入 FreeRTOS 依赖。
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
    /* `port_freertos.h` 必须声明"本构建用宏接管"。`port.h` 靠这一位判断
     * `IOLINK_PLATFORM_CRITICAL_READY`，也靠它拒绝对未拿到宏的翻译单元
     * 静默回落到弱符号——那会在同一个构建里混进两套互斥。 */
    assert_int_equal(IOLINK_PORT_CRITICAL_IS_MACRO, 1);
}

/** @brief 端口的 token 实现必须把 enter 拿到的屏蔽状态原样交回 exit。 */
static void test_critical_section_token_roundtrip(void** state)
{
    (void) state;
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

/** @brief 嵌套：每个 token 各自记住进入时的屏蔽状态，退出时写回自己的快照。 */
static void test_critical_section_token_nests(void** state)
{
    (void) state;
    g_mask_value = 0x1U;

    const iolink_critical_state_t outer = IOLINK_CRITICAL_ENTER();
    assert_int_equal(outer, (iolink_critical_state_t) 0x1U);

    /* 内层看到的是外层屏蔽后的状态，它自己的快照因此不同。 */
    g_mask_value = 0x2U;
    const iolink_critical_state_t inner = IOLINK_CRITICAL_ENTER();
    assert_int_equal(inner, (iolink_critical_state_t) 0x2U);

    IOLINK_CRITICAL_EXIT(inner);
    assert_int_equal(g_mask_value, (UBaseType_t) 0x2U);
    IOLINK_CRITICAL_EXIT(outer);
    assert_int_equal(g_mask_value, (UBaseType_t) 0x1U);
}

/** @brief 发布字宏建立在 `__atomic_*` 上，读写往返必须保序保值。 */
static void test_publish_word_roundtrip(void** state)
{
    (void) state;
    volatile IOLINK_ATOMIC_UINT_T word = 0U;

    iolink_atomic_store(&word, (IOLINK_ATOMIC_UINT_T) 0x5AU);
    assert_int_equal(iolink_atomic_load(&word), (IOLINK_ATOMIC_UINT_T) 0x5AU);

    iolink_atomic_store(&word, (IOLINK_ATOMIC_UINT_T) 0xA5U);
    assert_int_equal(iolink_atomic_load(&word), (IOLINK_ATOMIC_UINT_T) 0xA5U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_port_config_seam_took_over),
        cmocka_unit_test(test_critical_section_token_roundtrip),
        cmocka_unit_test(test_critical_section_token_nests),
        cmocka_unit_test(test_publish_word_roundtrip),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
