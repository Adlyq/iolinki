/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>
#include "iolinki/diag.h"
#include "iolinki/events.h"
#include "iolinki/port.h"

/* Mock 计数器 */
static int g_enter_count = 0;
static int g_exit_count = 0;

/* 覆盖库中的弱符号 */
iolink_critical_state_t iolink_critical_enter(void)
{
    g_enter_count++;
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
    g_exit_count++;
}

static void test_event_locking(void** state)
{
    (void) state;
    iolink_events_ctx_t ctx;
    iolink_events_init(&ctx);

    g_enter_count = 0;
    g_exit_count = 0;

    /* 事件写路径不再取临界区：主上下文是唯一写者，ISR 只经发布索引
     * 读存储器。 */
    iolink_event_trigger(&ctx, 0x1800, IOLINK_EVENT_TYPE_NOTIFICATION);

    iolink_event_t ev;
    iolink_events_pop(&ctx, &ev);
    (void) iolink_events_peek(&ctx, &ev);

    /* 队列与 pending 表都归主上下文：读/clear 同样不需要与中断串行化。 */
    iolink_event_trigger(&ctx, 0x1000, IOLINK_EVENT_TYPE_ERROR);
    iolink_event_clear(&ctx, 0x1000);

    assert_int_equal(g_enter_count, 0);
    assert_int_equal(g_exit_count, 0);
}

/* 诊断来源随触发一起写入：一次 diag_raise 与普通事件触发的临界区次数
 * 完全相同，不存在“返回后再查一次 pending[]”的第二处。DeviceStatus 与
 * DDS 快照只读主上下文独占的 pending 表，同样不取临界区。 */
static void test_diag_paths_add_no_critical_section(void** state)
{
    (void) state;
    iolink_events_ctx_t ctx;
    iolink_events_init(&ctx);

    g_enter_count = 0;
    g_exit_count = 0;
    iolink_event_trigger(&ctx, 0x1000, IOLINK_EVENT_TYPE_ERROR);
    const int trigger_enters = g_enter_count;
    const int trigger_exits = g_exit_count;

    g_enter_count = 0;
    g_exit_count = 0;
    iolink_diag_pulse(&ctx, IOLINK_DIAG_SRC_COMM_CRC);

    assert_int_equal(g_enter_count, trigger_enters);
    assert_int_equal(g_exit_count, trigger_exits);

    g_enter_count = 0;
    g_exit_count = 0;
    (void) iolink_diag_device_status(&ctx);
    iolink_diag_dds_entry_t entries[IOLINK_EVENT_PENDING_MAX];
    (void) iolink_diag_dds_snapshot(&ctx, entries, IOLINK_EVENT_PENDING_MAX);

    assert_int_equal(g_enter_count, 0);
    assert_int_equal(g_exit_count, 0);
}

/* iolink_events_reset() 是唯一一处把整个诊断条件表清零的入口；ISR 可能
 * 同时写 `diag.isr_pulse[]`，所以它必须包一次临界区（与复位请求一起
 * 消费挂起的一次性脉冲）。 */
static void test_events_reset_takes_critical_section(void** state)
{
    (void) state;
    iolink_events_ctx_t ctx;
    iolink_events_init(&ctx);
    iolink_event_trigger(&ctx, 0x1000U, IOLINK_EVENT_TYPE_ERROR);
    iolink_diag_pulse_isr(&ctx, IOLINK_DIAG_SRC_COMM_CRC);
    assert_int_equal(ctx.diag.isr_pulse[IOLINK_DIAG_SRC_COMM_CRC], 1U);

    g_enter_count = 0;
    g_exit_count = 0;
    iolink_events_reset(&ctx);
#if IOLINK_NEED_CRITICAL
    assert_int_equal(g_enter_count, 1);
    assert_int_equal(g_exit_count, 1);
#else
    /* SINGLE 档不引用临界区符号。 */
    assert_int_equal(g_enter_count, 0);
    assert_int_equal(g_exit_count, 0);
#endif

    assert_false(iolink_events_flag(&ctx));
    assert_int_equal(ctx.count, 0U);
    assert_int_equal(ctx.pending_count, 0U);
    /* 复位在临界区内完成整表清零：挂起的 ISR 脉冲不会在复位后复活。 */
    assert_int_equal(ctx.diag.isr_pulse[IOLINK_DIAG_SRC_COMM_CRC], 0U);
    iolink_diag_service(&ctx, 0U);
    assert_int_equal(ctx.count, 0U);
    assert_int_equal(ctx.pending_count, 0U);
}

/* iolink_diag_service() 只在确实有待处理 ISR 脉冲时进入一次临界区完成
 * 读-清；空扫描不取临界区。 */
static void test_diag_service_pulse_takes_critical_section(void** state)
{
    (void) state;
    iolink_events_ctx_t ctx;
    iolink_events_init(&ctx);

    /* 空扫描：只读 volatile 字节，不进入临界区。 */
    g_enter_count = 0;
    g_exit_count = 0;
    iolink_diag_service(&ctx, 0U);
    assert_int_equal(g_enter_count, 0);
    assert_int_equal(g_exit_count, 0);

    iolink_diag_pulse_isr(&ctx, IOLINK_DIAG_SRC_COMM_CRC);
    g_enter_count = 0;
    g_exit_count = 0;
    iolink_diag_service(&ctx, 0U);
#if IOLINK_NEED_CRITICAL
    assert_int_equal(g_enter_count, 1);
    assert_int_equal(g_exit_count, 1);
#else
    assert_int_equal(g_enter_count, 0);
    assert_int_equal(g_exit_count, 0);
#endif

    /* 临界区内的读-清必须消费脉冲并产生唯一事件。 */
    assert_int_equal(ctx.diag.isr_pulse[IOLINK_DIAG_SRC_COMM_CRC], 0U);
    assert_int_equal(ctx.pending_count, 1U);
    assert_int_equal(ctx.count, 1U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_event_locking),
        cmocka_unit_test(test_diag_paths_add_no_critical_section),
        cmocka_unit_test(test_events_reset_takes_critical_section),
        cmocka_unit_test(test_diag_service_pulse_takes_critical_section),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
