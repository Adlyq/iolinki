/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_plan_slots_minimum.c
 * @brief 计划槽位的每个 M-sequence 结构下限都必须是显式失败点。
 *
 * 本目标把 `IOLINK_REPLY_PLAN_SLOTS` 覆盖为 30（见 tests/CMakeLists.txt），
 * 即 Type-0 布局的实测下限：
 *  - Type-0 配置在同一镜像里初始化成功（三个状态切片各 10 条）；
 *  - Type-1/2 配置需要 40 个槽位，发布计划表必须返回
 *    `IOLINK_DLL_PUBLISH_ERR_PLAN_OVERFLOW`（`iolink_dll_init()` 经
 *    `IOLINK_DLL_INIT_ERR_PLAN` / `iolink_device_init()` 经
 *    `IOLINK_DEVICE_INIT_ERR_PLAN` 上抛），而不是给出一个计划表被截断、
 *    永远停在 PREOPERATE 的上下文。
 *
 * 这条断言是 `IOLINK_REPLY_PLAN_SLOTS` 默认值（40）与“纯 Type-0 可降到 30”
 * 这段文档的契约，默认值变化时必须一起移动。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>

#include "dll_access.h"
#include "iolinki/iolink.h"

/* 计划发布不经过 PHY vtable 的任何成员。 */
static const iolink_phy_api_t s_phy = {0};

static iolink_app_t* const s_no_instance_cell = NULL;

static uint64_t plan_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0U;
}

/* 30 个槽位覆盖 Type-0 的三个状态切片（每个 10 条）。 */
static void test_type0_fits_the_minimum(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    (void) memset(&ctx, 0, sizeof(ctx));
    const iolink_clock_t clock = {.time_us = plan_time_us, .self_ref = &s_no_instance_cell};

    assert_int_equal(IOLINK_REPLY_PLAN_SLOTS, 30U);
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &s_phy, &clock), 0);
}

/* Type-1/2 需要四个切片（40 条）：少 10 个槽位就必须显式失败。 */
static void test_type1_and_type2_need_forty(void** state)
{
    (void) state;
    const iolink_m_seq_type_t types[] = {IOLINK_M_SEQ_TYPE_1_V, IOLINK_M_SEQ_TYPE_2_V};

    for (size_t i = 0U; i < (sizeof(types) / sizeof(types[0])); i++) {
        iolink_dll_ctx_t ctx;
        (void) memset(&ctx, 0, sizeof(ctx));
        const iolink_clock_t clock = {.time_us = plan_time_us, .self_ref = &s_no_instance_cell};

        /* Type-0 的默认表先成功发布，作为这一轮的对照。 */
        assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &s_phy, &clock), 0);

        test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
        test_set_m_seq_type(test_dll_main(&ctx), (uint8_t) types[i]);
        test_set_od_width(test_dll_main(&ctx), 8U);
        assert_int_equal(iolink_dll_publish_reply_plans(&ctx.main),
                         IOLINK_DLL_PUBLISH_ERR_PLAN_OVERFLOW);
    }
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_type0_fits_the_minimum),
        cmocka_unit_test(test_type1_and_type2_need_forty),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
