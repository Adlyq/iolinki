/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_pump_schedule.c
 * @brief `iolink_device_process()` 的返回值：现在有没有活、多久之后必须再来。
 *
 * 这是本次改造的核心契约。两类缺陷都致命：
 *
 *  - 报**非零但实际有活** → 睡死，协议停摆；
 *  - 报**零但推不动** → 100% CPU 自旋。
 *
 * 因此每个"有活"来源与每个门控分支都必须有用例。文件按来源分组，便于
 * 新增来源时一眼看出缺哪一组。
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
#include "iolinki/iolink.h"
#include "iolinki/protocol.h"
#include "pump_schedule_probe.h"

/* --- 最小设备 harness ---------------------------------------------------- */

static uint64_t s_now_us;
static uint8_t s_int_active;

static uint64_t test_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return s_now_us;
}

static IOLINK_MAYBE_UNUSED int mock_rx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data,
                                             uint8_t* status)
{
    (void) self;
    (void) data;
    *status = 0U;
    return 0;
}

static IOLINK_MAYBE_UNUSED int mock_tx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t data)
{
    (void) self;
    (void) data;
    return 0;
}

static IOLINK_MAYBE_UNUSED void mock_tx_done(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static uint8_t mock_int_active(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return s_int_active;
}

static void mock_request_service(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static iolink_phy_api_t s_phy;

/**
 * @brief 初始化一个真的有 PHY 的 DLL 上下文（不经过 `iolink_device_init`）。
 *
 * 用 DLL 直驱而不是设备层，是因为这些用例要精确构造"某一类工作存在/不存在"，
 * 设备层初始化会把大部分状态复位掉。设备层的返回值由
 * `device_pump_delay_ms()` 单独覆盖。
 */
static void init_ctx(iolink_device_ctx_t* dev)
{
    iolink_dll_ctx_t* dll = test_dll_ctx(dev);
    (void) memset(&s_phy, 0, sizeof(s_phy));
    s_phy.self = (iolink_app_t * IOLINK_NULLABLE) dll;
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE
    s_phy.rx_octet = mock_rx_octet;
#endif
    s_phy.int_active = mock_int_active;
    s_phy.request_service = mock_request_service;
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
    s_phy.tx_octet = mock_tx_octet;
    s_phy.tx_done = mock_tx_done;
#endif

    iolink_dll_init(&dll->main, &dll->isr, &s_phy);
    test_clock(test_dll_main(dll))->time_us = test_time_us;
    dll->main.phy_mode = IOLINK_PHY_MODE_SDCI;
    test_dll_set_state(test_dll_main(dll), IOLINK_DLL_STATE_OPERATE);
    test_set_m_seq_type(test_dll_main(dll), IOLINK_M_SEQ_TYPE_2_V);
    test_set_od_width(test_dll_main(dll), 1U);
    test_set_pd_out_len(test_dll_main(dll), 0U);
    test_set_pd_in_len(test_dll_main(dll), 0U);
    iolink_dll_publish_reply_plans(&dll->main);

    s_now_us = 1000000U;
    s_int_active = 0U;
}

/* =========================================================================
 * 判据 1：帧邮箱
 * ========================================================================= */

static void test_empty_mailbox_and_no_deadline_is_forever(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    /* 没有任何 timer、没有邮箱、没有一次性标志。 */
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/* =========================================================================
 * 判据 5：一次性交接标志（表驱动，逐个置位）
 * ========================================================================= */

typedef struct
{
    const char* name;
    void (*set)(iolink_dll_main_t* dll);
} one_shot_case_t;

static void set_master_activity(iolink_dll_main_t* dll)
{
    test_set_isr_master_activity(dll, 1U);
}
static void set_cycle_served(iolink_dll_main_t* dll)
{
    test_set_isr_cycle_served(dll, 1U);
}
static void set_dsio_clear(iolink_dll_main_t* dll)
{
    test_set_isr_dsio_clear(dll, 1U);
}
static void set_fallback_pending(iolink_dll_main_t* dll)
{
    test_set_isr_fallback_pending(dll, 1U);
}
static void set_fallback_clear(iolink_dll_main_t* dll)
{
    test_set_fallback_clear_request(dll, 1U);
}
static void set_startup_pending(iolink_dll_main_t* dll)
{
    test_set_isr_startup_pending(dll, 1U);
}
static void set_isdu_restart(iolink_dll_main_t* dll)
{
    test_set_isdu_restart_pending(dll, 1U);
}

static const one_shot_case_t s_one_shots[] = {
    {"master_activity", set_master_activity}, {"cycle_served", set_cycle_served},
    {"dsio_clear", set_dsio_clear},           {"fallback_pending", set_fallback_pending},
    {"fallback_clear", set_fallback_clear},   {"startup_pending", set_startup_pending},
    {"isdu_restart", set_isdu_restart},
};

static void test_each_one_shot_reports_now(void** state)
{
    (void) state;
    for (size_t i = 0U; i < sizeof(s_one_shots) / sizeof(s_one_shots[0]); i++) {
        iolink_device_ctx_t dev;
        init_ctx(&dev);
        s_one_shots[i].set(test_dll(&dev));
        const uint32_t delay = pump_probe_delay_ms(&dev);
        if (delay != IOLINK_PUMP_NOW) {
            print_message("one-shot did not report NOW: %s", s_one_shots[i].name);
        }
        assert_int_equal(delay, IOLINK_PUMP_NOW);
    }
}

/* =========================================================================
 * 判据 7：复位请求
 * ========================================================================= */

static void test_reset_requests_report_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    test_isdu_ctx(test_dll(&dev))->reset_pending = true;
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* =========================================================================
 * 判据 3：ISDU 读传输层复位
 * ========================================================================= */

static void test_isdu_read_reset_reports_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    test_set_isdu_read_reset(test_dll(&dev), 1U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* =========================================================================
 * 判据 4：CONSUME 帧代
 * ========================================================================= */

static void test_unconsumed_consume_seq_reports_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    /* ISR 已交接一代，主泵还没记账。 */
    test_set_isr_consumed_seq(test_dll(&dev), 1U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* =========================================================================
 * 判据 6：PD-out 新代号
 * ========================================================================= */

static void test_new_pd_out_generation_reports_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    const uint8_t payload[2] = {0x11U, 0x22U};
    test_pd_out_publish(test_dll(&dev), payload, 2U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* =========================================================================
 * 截止时间聚合：纳入规则的正反例
 * ========================================================================= */

/* T_REN / T_CYCLE / T_A 必须**不**参与聚合：否则每个 MasterCycle 都白醒一次。 */
static void test_window_timers_without_gate_do_not_wake(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_REN, s_now_us + 500U);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_CYCLE, s_now_us + 400U);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_A, s_now_us + 43U);

    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/* DEADLINE 类必须参与。 */
static void test_deadline_timer_participates(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_FBD, s_now_us + 250000U); /* 250 ms */
    assert_int_equal(pump_probe_delay_ms(&dev), 250U);
}

/* 多来源取最早。 */
static void test_earliest_deadline_wins(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_FBD, s_now_us + 500000U); /* 500 ms */
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_DSIO, s_now_us + 70000U); /* 70 ms */
    assert_int_equal(pump_probe_delay_ms(&dev), 70U);
}

/* 已到期（截止时间在过去）按 NOW 处理。 */
static void test_expired_deadline_reports_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_FBD, s_now_us - 1000U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* 亚毫秒：向上取整，最小 1（不能是 0，否则与 NOW 混淆）。 */
static void test_sub_millisecond_rounds_up_to_one(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    /* T_WU 是 80 µs 级的窗口：参与聚合时应当取整为 1 ms。 */
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_WU, s_now_us + 80U);
    assert_int_equal(pump_probe_delay_ms(&dev), 1U);
}

/* =========================================================================
 * 门控分支：既不 NOW 也不 FOREVER
 * ========================================================================= */

/**
 * @brief t_PD 窗口内邮箱有帧：必须返回窗口剩余时间。
 *
 * 这是初审发现的 Blocker：如果这里返回 `FOREVER`，主泵会睡过窗口，邮箱里的
 * 帧永远不被消费（T_PD 是 `WINDOW` 类，没有到期动作，没有任何 source 会在
 * 窗口结束时唤醒任务）。
 */
static void test_t_pd_gate_returns_window_not_forever(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_PD, s_now_us + 2000U); /* 2 ms */
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_T_PD;

    const uint32_t delay = pump_probe_delay_ms(&dev);
    assert_int_not_equal(delay, IOLINK_PUMP_NOW);
    assert_int_not_equal(delay, IOLINK_PUMP_FOREVER);
    assert_int_equal(delay, 2U);
}

/** @brief T_WU 窗口同 t_PD：返回剩余时间。 */
static void test_t_wu_gate_returns_window_not_forever(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_WU, s_now_us + 3000U);
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_T_WU;

    const uint32_t delay = pump_probe_delay_ms(&dev);
    assert_int_equal(delay, 3U);
}

/** @brief SIO 且没有 T_DSIO：靠端口唤醒中断，返回 FOREVER。 */
static void test_sio_without_dsio_is_forever(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_SIO;
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/** @brief SIO 且 T_DSIO 已装载：返回其剩余时间。 */
static void test_sio_with_dsio_returns_remaining(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_DSIO, s_now_us + 100000U); /* 100 ms */
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_SIO;

    assert_int_equal(pump_probe_delay_ms(&dev), 100U);
}

/** @brief 未初始化：不属于可执行工作。 */
static void test_uninit_is_forever(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_UNINIT;
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/* =========================================================================
 * 配置：idle / fault_poll 的默认值与显式开启
 * ========================================================================= */

/** @brief 默认（窗口为 0）不产生 1 Hz 唤醒。 */
static void test_idle_timeout_default_off(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    assert_int_equal(test_idle_timeout_ms(test_dll(&dev)), 0U);
    test_set_last_activity_ms(test_dll(&dev), 1000U);
    /* 主泵跑一轮：`dll_timer_sync_idle()` 不应装载 IDLE。 */
    iolink_dll_process(test_dll(&dev));
    assert_false(dll_timer_armed(test_dll(&dev), IOLINK_TIMER_IDLE));
}

/** @brief 显式开启后 IDLE 参与聚合。 */
static void test_idle_timeout_enabled_participates(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    test_set_idle_timeout_ms(test_dll(&dev), 1000U);
    test_set_last_activity_ms(test_dll(&dev), 1000U);
    iolink_dll_process(test_dll(&dev));
    assert_true(dll_timer_armed(test_dll(&dev), IOLINK_TIMER_IDLE));
    assert_int_not_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/** @brief `fault_poll_ms == 0` 时不产生采样截止时间。 */
static void test_fault_poll_default_off(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    assert_int_equal(test_fault_poll_ms(test_dll(&dev)), 0U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_empty_mailbox_and_no_deadline_is_forever),
        cmocka_unit_test(test_each_one_shot_reports_now),
        cmocka_unit_test(test_reset_requests_report_now),
        cmocka_unit_test(test_isdu_read_reset_reports_now),
        cmocka_unit_test(test_unconsumed_consume_seq_reports_now),
        cmocka_unit_test(test_new_pd_out_generation_reports_now),
        cmocka_unit_test(test_window_timers_without_gate_do_not_wake),
        cmocka_unit_test(test_deadline_timer_participates),
        cmocka_unit_test(test_earliest_deadline_wins),
        cmocka_unit_test(test_expired_deadline_reports_now),
        cmocka_unit_test(test_sub_millisecond_rounds_up_to_one),
        cmocka_unit_test(test_t_pd_gate_returns_window_not_forever),
        cmocka_unit_test(test_t_wu_gate_returns_window_not_forever),
        cmocka_unit_test(test_sio_without_dsio_is_forever),
        cmocka_unit_test(test_sio_with_dsio_returns_remaining),
        cmocka_unit_test(test_uninit_is_forever),
        cmocka_unit_test(test_idle_timeout_default_off),
        cmocka_unit_test(test_idle_timeout_enabled_participates),
        cmocka_unit_test(test_fault_poll_default_off),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
