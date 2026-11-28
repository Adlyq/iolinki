/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_timer_table.c
 * @brief 截止时间表：契约完整性、装载/取消、回绕单点、同刻优先级。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "dll_access.h"
#include "crc_oracle.h"
#include "iolinki/port.h"

#if IOLINK_NEED_CRITICAL
/* 临界区入口 cutpoint：在生产代码进入临界区时注入一次"ISR 刚记录活动"。
 * R18 用例用它把活动压在同步与到期判定之间。 */
static void (*s_crit_enter_hook)(void);
static uint32_t s_crit_enter_count;
static uint32_t s_late_activity_hits;
static iolink_dll_main_t* s_late_activity_ctx;
/* 仅在 master-lost timer 已被到期路径取消后命中，避免 cutpoint 在无关的
 * 临界区里被提前消费。 */
static bool s_crit_hook_needs_master_lost_disarmed;

iolink_critical_state_t iolink_critical_enter(void)
{
    s_crit_enter_count++;
    if (s_crit_enter_hook != NULL) {
        const bool ready = !s_crit_hook_needs_master_lost_disarmed ||
                           !dll_timer_armed(s_late_activity_ctx, IOLINK_TIMER_MASTER_LOST);
        if (ready) {
            void (*hook)(void) = s_crit_enter_hook;
            s_crit_enter_hook = NULL;
            s_late_activity_hits++;
            hook();
        }
    }
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}
#endif

static uint64_t g_now;
static iolink_app_t* const s_dll_no_instance_cell = NULL;

static uint64_t test_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return g_now;
}

static void init_ctx(iolink_dll_ctx_t* ctx)
{
    static const iolink_phy_api_t phy = {0};
    const iolink_clock_t clock = {.time_us = test_time_us, .self_ref = &s_dll_no_instance_cell};
    assert_int_equal(iolink_dll_init(&ctx->main, &ctx->isr, &phy, &clock), IOLINK_DLL_INIT_OK);
    ctx->main.enforce_timing = true;
    /* 这些用例验证 DLL 的截止时间表分发本身，与"应用层是否开启空闲诊断"
     * 无关；窗口默认关闭（`stack.idle_timeout_ms == 0`）由设备层配置，
     * 这里直接给出 1 s 窗口以保持原测试意图。 */
    test_set_idle_timeout_ms(test_dll_main(ctx), 1000U);
    g_now = 1000000U;
}

/* 契约表必须覆盖全部 timer，且索引即同刻优先级。 */
static void test_contract_table(void** state)
{
    (void) state;
    uint8_t count = 0U;
    const iolink_timer_contract_t* contract = iolink_dll_timer_contract(&count);
    assert_non_null(contract);
    assert_int_equal(count, (uint8_t) IOLINK_TIMER_COUNT);
    for (uint8_t i = 0U; i < count; i++) {
        assert_int_equal(contract[i].id, (iolink_timer_id_t) i);
        assert_non_null(contract[i].name);
        assert_non_null(contract[i].clause);
        assert_true(contract[i].name[0] != '\0');
        assert_true(contract[i].clause[0] != '\0');
        assert_true((contract[i].kind == IOLINK_TIMER_KIND_DEADLINE) ||
                    (contract[i].kind == IOLINK_TIMER_KIND_WINDOW));
        assert_true(contract[i].phase <= 1U);
    }
    /* 边沿窗口不进 next_deadline；其余为到期分发项。 */
    assert_int_equal(contract[IOLINK_TIMER_T_REN].kind, IOLINK_TIMER_KIND_WINDOW);
    assert_int_equal(contract[IOLINK_TIMER_T_CYCLE].kind, IOLINK_TIMER_KIND_WINDOW);
    assert_int_equal(contract[IOLINK_TIMER_T_PD].kind, IOLINK_TIMER_KIND_WINDOW);
    assert_int_equal(contract[IOLINK_TIMER_T_WU].kind, IOLINK_TIMER_KIND_WINDOW);
    assert_int_equal(contract[IOLINK_TIMER_T_A].kind, IOLINK_TIMER_KIND_WINDOW);
    assert_int_equal(contract[IOLINK_TIMER_T_DSIO].kind, IOLINK_TIMER_KIND_DEADLINE);
    /* 分发阶段划分与 dll_process_body 的门控顺序一致。 */
    assert_int_equal(contract[IOLINK_TIMER_MASTER_LOST].phase, 0U);
    assert_int_equal(contract[IOLINK_TIMER_T_FBD].phase, 0U);
    assert_int_equal(contract[IOLINK_TIMER_T_BYTE].phase, 1U);
}

/* next_deadline 始终是最早的 DEADLINE 项；WINDOW 项不影响它。 */
static void test_next_deadline_is_minimum(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);

    assert_int_equal(ctx.main.next_deadline, 0U);
    dll_timer_arm(&ctx.main, IOLINK_TIMER_IDLE, 5000U);
    assert_int_equal(ctx.main.next_deadline, 5000U);
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_DSIO, 3000U);
    assert_int_equal(ctx.main.next_deadline, 3000U);
    /* 将表头推后需要重算。 */
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_DSIO, 7000U);
    assert_int_equal(ctx.main.next_deadline, 5000U);
    dll_timer_cancel(&ctx.main, IOLINK_TIMER_IDLE);
    assert_int_equal(ctx.main.next_deadline, 7000U);
    dll_timer_cancel(&ctx.main, IOLINK_TIMER_T_DSIO);
    assert_int_equal(ctx.main.next_deadline, 0U);

    /* WINDOW 类（t_REN / T_CYCLE）只由边沿检查，不参与主循环轮询。 */
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_REN, 1U);
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_CYCLE, 2U);
    assert_int_equal(ctx.main.next_deadline, 0U);
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_REN));
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_CYCLE));
}

/* 所有跨回绕比较只有一处实现。 */
static void test_rollover_single_point(void** state)
{
    (void) state;
    assert_false(dll_time_reached(100U, 200U));
    assert_true(dll_time_reached(200U, 200U));
    assert_false(dll_time_reached(199U, 200U));
    assert_false(dll_time_passed(200U, 200U));
    assert_true(dll_time_passed(201U, 200U));

    /* 64 位回绕：deadline 已越过 UINT64_MAX。 */
    assert_false(dll_time_reached(0xFFFFFFFFFFFFFF00ULL, 0x100ULL));
    assert_true(dll_time_reached(0x100ULL, 0xFFFFFFFFFFFFFF00ULL));
    assert_true(dll_time_passed(0x101ULL, 0xFFFFFFFFFFFFFF00ULL));
}

/* 最早截止时间必须用回绕安全判定：跨 2^63 的绝对时间不能按裸 < 比较。 */
static void test_next_deadline_wrap_safe(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);

    /* near = 2^64 - 256；small = 0x100 = 256。按回绕关系 small 落在 near 之后
     * （相差 512 us），裸 `<` 会错选 small 作为最早项。 */
    const uint64_t near = 0xFFFFFFFFFFFFFF00ULL;
    const uint64_t small = 0x100ULL;

    dll_timer_arm(&ctx.main, IOLINK_TIMER_IDLE, near);
    assert_int_equal(ctx.main.next_deadline, near);
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_DSIO, small);
    assert_int_equal(ctx.main.next_deadline, near);

    /* 与到期判定一致：在 near 时刻表头已到达，而 small 尚未到达。 */
    assert_true(dll_time_reached(near, ctx.main.next_deadline));
    assert_false(dll_time_reached(near, small));

    /* 重算路径（取消表头）同样回绕安全：near + 10 才是新的最早项。 */
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_FBD, (uint64_t) (small + 100U));
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_DSIO, (uint64_t) (near + 10U));
    assert_int_equal(ctx.main.next_deadline, near);
    dll_timer_cancel(&ctx.main, IOLINK_TIMER_IDLE);
    assert_int_equal(ctx.main.next_deadline, (uint64_t) (near + 10U));
    assert_true(dll_time_reached((uint64_t) (near + 20U), ctx.main.next_deadline));
    assert_false(dll_time_reached((uint64_t) (near + 20U), (uint64_t) (small + 100U)));

    /* deadline == 0 仍表示未装载：不参与比较，也不算"最早"。 */
    dll_timer_cancel(&ctx.main, IOLINK_TIMER_T_DSIO);
    dll_timer_cancel(&ctx.main, IOLINK_TIMER_T_FBD);
    assert_int_equal(ctx.main.next_deadline, 0U);
}

/* 同刻到期：按表序执行，且一次主循环内全部服务完。 */
static void test_same_instant_priority(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    g_now = 4000000U;
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.master_lost_cycles = 3U;
    ctx.main.min_cycle_time_us = 1000U;
    test_set_master_cycle_time(test_dll_main(&ctx), 0U);
    /* MASTER_LOST 截止时间 = last_activity + 3 × cycle = g_now。 */
    ctx.main.master_last_activity_us = (uint32_t) (g_now - 3000U);
    test_set_last_activity_ms(test_dll_main(&ctx), 1000U);

    /* 三个 DEADLINE 项同刻（g_now）到期，t_PD 处于过去（门控关闭）。 */
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_FBD, g_now);
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_PD, g_now - 1U);

    iolink_dll_process(&ctx.main);

    /* 表序 = 原检查顺序：MASTER_LOST -> IDLE -> T_FBD。 */
    assert_true(ctx.main.master_lost);
    assert_int_equal(ctx.main.idle_timeouts, 1U);
    assert_int_equal(test_dll_state(test_dll_main_const(&ctx)), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(ctx.main.phy_mode, IOLINK_PHY_MODE_SIO);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_MASTER_LOST));
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_IDLE));
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_FBD));
    /* 门控窗口不参与轮询：t_PD 已过期（关闭），但仍保留其绝对时间。 */
    assert_int_equal(ctx.main.next_deadline, 0U);
}

/* t_byte 是边沿可重装项：每个字节推进截止时间，帧结束取消。 */
static void test_t_byte_rearm_and_cancel(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.frame_index = 1U;
    ctx.main.t_byte_limit_us = 1000U;
    test_set_last_byte_us(test_dll_main(&ctx), (uint32_t) g_now);

    iolink_dll_process(&ctx.main);
    const uint64_t deadline = dll_timer_deadline(&ctx.main, IOLINK_TIMER_T_BYTE);
    assert_int_equal(deadline, g_now + 1001U); /* 严格 > limit */

    /* 新字节：截止时间随 last_byte 推进（同一 limit）。 */
    g_now += 400U;
    test_set_last_byte_us(test_dll_main(&ctx), (uint32_t) g_now);
    iolink_dll_process(&ctx.main);
    const uint64_t advanced = dll_timer_deadline(&ctx.main, IOLINK_TIMER_T_BYTE);
    assert_int_equal(advanced, g_now + 1001U);
    assert_true(advanced > deadline);

    g_now = advanced - 1U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_byte_violations, 0U);
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_BYTE));

    g_now = advanced;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_byte_violations, 1U);
    assert_int_equal(ctx.main.frame_index, 0U);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_BYTE));

    /* 帧结束后重新开始组装：再次装载。 */
    ctx.main.frame_index = 1U;
    test_set_last_byte_us(test_dll_main(&ctx), (uint32_t) g_now);
    iolink_dll_process(&ctx.main);
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_BYTE));

    /* 帧结束（frame_index = 0）取消。 */
    ctx.main.frame_index = 0U;
    iolink_dll_process(&ctx.main);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_T_BYTE));
}

/* The configured window is at least 12 T_BIT (Table 47): a floored
 * multiplication (48 us at COM3) would fail this bound. */
static void test_t_byte_window_matches_table47(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.frame_index = 1U;
    test_set_last_byte_us(test_dll_main(&ctx), (uint32_t) g_now);
    iolink_dll_process(&ctx.main);

    assert_true((uint64_t) ctx.main.t_byte_limit_us * IOLINK_COM_HZ >=
                (uint64_t) IOLINK_T_BYTE_WINDOW_BITS * 1000000U);

    /* Strictly greater than the limit: exactly the limit is still accepted. */
    g_now = (uint64_t) test_last_byte_us(test_dll_main_const(&ctx)) + ctx.main.t_byte_limit_us;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_byte_violations, 0U);

    g_now = (uint64_t) test_last_byte_us(test_dll_main_const(&ctx)) + ctx.main.t_byte_limit_us + 1U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_byte_violations, 1U);
}

/* t_PD 保护窗口：窗口内到达的帧被丢弃并计入 t_pd_violations，
 * 窗口结束后同一帧被正常处理。 */
static void test_t_pd_window_drops_frames(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    dll_timer_arm(&ctx.main, IOLINK_TIMER_T_PD, g_now + 500U);

    iolink_frame_rec_t* rec =
        (iolink_frame_rec_t*) iolink_ring_claim(test_in_frame_ring(test_dll_main(&ctx)));
    assert_non_null(rec);
    rec->len = 3U;
    rec->eager = 0U;
    rec->state_seq = test_state_seq(test_dll_main(&ctx));
    rec->data[0] = 0x40U;
    rec->data[1] = 0x40U;
    rec->data[2] = 0x00U;
    iolink_ring_publish(test_in_frame_ring(test_dll_main(&ctx)));

    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_pd_violations, 1U);
    assert_true(iolink_ring_is_empty(test_in_frame_ring(test_dll_main(&ctx))));

    /* 窗口结束：送入一条校验和正确的 Type-0 页写（地址 0，命令
     * PDOperate 0x98）。它必须被真正处理：状态保持 OPERATE、PD 标记为
     * 有效并发出应答，而不只是"违规计数不变"。 */
    g_now += 500U;
    uint8_t frame[3] = {IOLINK_MC_CHANNEL_PAGE, 0x00U, IOLINK_CMD_PROCESS_DATA_OPERATE};
    frame[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(frame, sizeof(frame)));
    rec = (iolink_frame_rec_t*) iolink_ring_claim(test_in_frame_ring(test_dll_main(&ctx)));
    assert_non_null(rec);
    rec->len = (uint8_t) sizeof(frame);
    rec->eager = 0U;
    rec->state_seq = test_state_seq(test_dll_main(&ctx));
    (void) memcpy(rec->data, frame, sizeof(frame));
    iolink_ring_publish(test_in_frame_ring(test_dll_main(&ctx)));

    test_pd_set_valid(&ctx.main, false);
    const uint32_t framing_before = test_framing_errors(test_dll_main_const(&ctx));
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.t_pd_violations, 1U);
    assert_int_equal(test_framing_errors(test_dll_main_const(&ctx)), framing_before);
    assert_int_equal(test_dll_state(test_dll_main_const(&ctx)), IOLINK_DLL_STATE_OPERATE);
    assert_true(test_pd_valid(&ctx.main));
    assert_int_equal(ctx.main.last_response_us, g_now);
}

/* 时钟跨 2^32 单位回绕后，32 位毫秒（idle）与低 32 位微秒（活动）差值
 * 判定都不得误触发。 */
static void test_millisecond_wrap(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.min_cycle_time_us = 1000U;
    test_set_master_cycle_time(test_dll_main(&ctx), 0U);
    ctx.main.master_lost_cycles = 2U;

    /* 现在 = 2^32 ms + 5 s；截断后的毫秒值是 5000，低 32 位微秒值也已回绕。 */
    g_now = ((uint64_t) 0x100000000ULL + 5000ULL) * 1000ULL;
    test_set_last_activity_ms(test_dll_main(&ctx), (uint32_t) (g_now / 1000U) - 200U);
    ctx.main.master_last_activity_us = (uint32_t) g_now;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.idle_timeouts, 0U);
    assert_false(ctx.main.master_lost);

    /* 1.2 s 静默：空闲诊断触发一次；主站丢失（2 ms 窗口）提示。 */
    g_now += 1000000U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.idle_timeouts, 1U);
    assert_true(ctx.main.master_lost);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_MASTER_LOST));
}

/* 1 s 空闲诊断的 1 ms 边界：elapsed == 1000 差 1 ms，1001 立即到期。 */
static void test_idle_deadline_boundary(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    g_now = 4000000U;
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.master_lost_cycles = 0U;

    test_set_last_activity_ms(test_dll_main(&ctx), (uint32_t) (g_now / 1000U) - 1000U);
    iolink_dll_process(&ctx.main);
    assert_int_equal(dll_timer_deadline(&ctx.main, IOLINK_TIMER_IDLE), g_now + 1000U);
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_IDLE));
    assert_int_equal(ctx.main.idle_timeouts, 0U);

    g_now += 1000U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.idle_timeouts, 1U);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_IDLE));

    /* 更长的静默（2 s）同样必须判为过期；把截止时间算成"未来"的实现
     * 会在这里漏掉。 */
    test_set_last_activity_ms(test_dll_main(&ctx), (uint32_t) (g_now / 1000U) - 2000U);
    iolink_dll_process(&ctx.main);
    assert_int_equal(ctx.main.idle_timeouts, 2U);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_IDLE));
}

/* MASTER_LOST 到期必须精确落在 last_activity + cycles × cycle_us：亚毫秒
 * 周期不得向上取整到毫秒，截止前 1 us 也不得提前判定。 */
static void test_master_lost_deadline_is_microsecond_exact(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    g_now = 4000000U;
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.min_cycle_time_us = 1000U;
    test_set_master_cycle_time(test_dll_main(&ctx), 4U); /* 4 ticks = 400 us */
    ctx.main.master_lost_cycles = 3U;
    ctx.main.master_last_activity_us = (uint32_t) g_now;
    ctx.main.master_last_activity_ms = (uint32_t) (g_now / 1000U);
    test_set_last_activity_ms(test_dll_main(&ctx), (uint32_t) (g_now / 1000U));

    iolink_dll_process(&ctx.main);
    assert_int_equal(dll_timer_deadline(&ctx.main, IOLINK_TIMER_MASTER_LOST), g_now + 1200U);

    g_now += 1199U;
    iolink_dll_process(&ctx.main);
    assert_false(ctx.main.master_lost);
    assert_true(dll_timer_armed(&ctx.main, IOLINK_TIMER_MASTER_LOST));

    g_now += 1U; /* 正好 1200 us = 3 × 400 us */
    iolink_dll_process(&ctx.main);
    assert_true(ctx.main.master_lost);
    assert_int_equal(ctx.main.master_lost_count, 3U);
    assert_false(dll_timer_armed(&ctx.main, IOLINK_TIMER_MASTER_LOST));
}

#if IOLINK_NEED_CRITICAL
/* 临界区入口注入一次 ISR 活动登记：模拟活动恰好落在同步与到期判定之间。 */
static void master_activity_cutpoint(void)
{
    test_set_isr_master_activity(s_late_activity_ctx, 1U);
}
#endif

/* R18：同步之后、到期判定之前到达的 ISR 活动必须在临界区内被消费。
 * 否则刚发生的活动会被当成静默：先报 lost，再由下一轮补发 online。 */
static void test_master_lost_expiry_consumes_late_activity(void** state)
{
    (void) state;
#if IOLINK_NEED_CRITICAL
    iolink_dll_ctx_t ctx;
    init_ctx(&ctx);
    g_now = 4000000U;
    test_dll_set_state(test_dll_main(&ctx), IOLINK_DLL_STATE_OPERATE);
    ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    ctx.main.min_cycle_time_us = 1000U;
    test_set_master_cycle_time(test_dll_main(&ctx), 0U);
    ctx.main.master_lost_cycles = 3U;
    /* 上次活动正好在窗口起点：没有迟到活动时本次到期必然判丢失。 */
    ctx.main.master_last_activity_us = (uint32_t) (g_now - 3000U);
    test_set_last_activity_ms(test_dll_main(&ctx), (uint32_t) (g_now / 1000U));

    s_late_activity_ctx = test_dll_main(&ctx);
    /* 先装载一个到期时间：在同步重新武装它之前，无关临界区不会看到
     * "timer 未装载"，cutpoint 因此只会在到期路径 cancel 之后命中。 */
    dll_timer_arm(&ctx.main, IOLINK_TIMER_MASTER_LOST, g_now);
    s_crit_enter_count = 0U;
    s_late_activity_hits = 0U;
    s_crit_hook_needs_master_lost_disarmed = true;
    s_crit_enter_hook = master_activity_cutpoint;
    iolink_dll_process(&ctx.main);

    assert_null(s_crit_enter_hook); /* cutpoint 已在到期路径内执行 */
    assert_int_equal(s_late_activity_hits, 1U);
    assert_true(s_crit_enter_count >= 1U);
    assert_int_equal(test_isr_master_activity(test_dll_main(&ctx)), 0U);
    assert_false(ctx.main.master_lost);
    assert_int_equal(ctx.main.master_lost_count, 0U);
    /* 新活动在 g_now：窗口按新时间戳重装到 g_now + 3 × 1000 us。 */
    assert_int_equal(dll_timer_deadline(&ctx.main, IOLINK_TIMER_MASTER_LOST), g_now + 3000U);
#endif
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_contract_table),
        cmocka_unit_test(test_next_deadline_is_minimum),
        cmocka_unit_test(test_rollover_single_point),
        cmocka_unit_test(test_next_deadline_wrap_safe),
        cmocka_unit_test(test_same_instant_priority),
        cmocka_unit_test(test_t_byte_rearm_and_cancel),
        cmocka_unit_test(test_t_byte_window_matches_table47),
        cmocka_unit_test(test_t_pd_window_drops_frames),
        cmocka_unit_test(test_master_lost_deadline_is_microsecond_exact),
        cmocka_unit_test(test_master_lost_expiry_consumes_late_activity),
        cmocka_unit_test(test_millisecond_wrap),
        cmocka_unit_test(test_idle_deadline_boundary),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
