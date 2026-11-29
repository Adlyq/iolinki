/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_plan_slots_overflow.c
 * @brief 计划槽位耗尽必须是显式失败，而不是静默截断。
 *
 * 本目标把 `IOLINK_REPLY_PLAN_SLOTS` 覆盖为 1（见 tests/CMakeLists.txt），
 * 因此连默认的 Type-0 计划集合（30 条）都装不下：
 *  - `iolink_dll_init()` 直接返回 `IOLINK_DLL_INIT_ERR_PLAN`，不会给出
 *    "能初始化但永远停在 PREOPERATE"的上下文；
 *  - 发布路径仍如实记录被丢弃的条数（`reply_plan_overflows`），并通过
 *    `IOLINK_DLL_PUBLISH_ERR_PLAN_OVERFLOW` 上抛，两者都不允许退化为静默返回。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>

#include "dll_access.h"
#include "iolinki/iolink.h"

static const iolink_phy_api_t s_phy = {0};

static iolink_app_t* const s_no_instance_cell = NULL;

static uint64_t plan_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0U;
}

static void test_plan_slot_overflow_is_counted(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    (void) memset(&ctx, 0, sizeof(ctx));
    const iolink_clock_t clock = {.time_us = plan_time_us, .self_ref = &s_no_instance_cell};

    /* 默认（Type-0）计划已装不下：初始化必须显式失败。 */
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &s_phy, &clock),
                     IOLINK_DLL_INIT_ERR_PLAN);

    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    test_set_m_seq_type(test_dll_main(&ctx), IOLINK_M_SEQ_TYPE_2_V);
    test_set_od_width(test_dll_main(&ctx), 2U);
    /* 直接重建一次：表被截断，发布必须报错而不是返回 OK。 */
    assert_int_equal(iolink_dll_publish_reply_plans(&ctx.main),
                     IOLINK_DLL_PUBLISH_ERR_PLAN_OVERFLOW);

    /* 计划表只容得下一条；按状态切片构建的其余计划必须被计数。 */
    assert_int_equal(test_reply_plan_cnt(test_dll_main_const(&ctx), IOLINK_PLAN_SLOT_STARTUP), 1U);
    assert_int_equal(test_reply_plan_cnt(test_dll_main_const(&ctx), IOLINK_PLAN_SLOT_PREOPERATE),
                     0U);
    assert_int_equal(test_reply_plan_cnt(test_dll_main_const(&ctx), IOLINK_PLAN_SLOT_OPERATE), 0U);
    /* Type-1/2 配置共 40 条切片行（STARTUP 10 + PREOPERATE 10 + ESTAB 10 +
     * OPERATE 10），只容下 1 条，其余 39 条必须逐条计数。计数描述当前这张
     * 表，因此一次发布的结果是绝对值而不是累计值。 */
    assert_int_equal(ctx.main.reply_plan_overflows, 39U);
    assert_int_equal(test_reply_plan_cnt(test_dll_main_const(&ctx), IOLINK_PLAN_SLOT_ESTAB_COM),
                     0U);

    iolink_dll_stats_t stats;
    (void) memset(&stats, 0, sizeof(stats));
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.reply_plan_overflows, ctx.main.reply_plan_overflows);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_plan_slot_overflow_is_counted),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
