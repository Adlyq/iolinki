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
static iolink_app_t* const s_dll_no_instance_cell = NULL;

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
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE
    s_phy.rx_octet = mock_rx_octet;
#endif
    s_phy.int_active = mock_int_active;
    s_phy.request_service = mock_request_service;
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
    s_phy.tx_octet = mock_tx_octet;
    s_phy.tx_done = mock_tx_done;
#endif

    const iolink_clock_t clock = {.time_us = test_time_us, .self_ref = &s_dll_no_instance_cell};
    assert_int_equal(iolink_dll_init(&dll->main, &dll->isr, &s_phy, &clock), IOLINK_DLL_INIT_OK);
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

static void set_device_startup_requested(iolink_dll_main_t* dll)
{
    test_set_isr_device_startup_requested(dll, 1U);
}

static const one_shot_case_t s_one_shots[] = {
    {"master_activity", set_master_activity}, {"cycle_served", set_cycle_served},
    {"dsio_clear", set_dsio_clear},           {"fallback_pending", set_fallback_pending},
    {"fallback_clear", set_fallback_clear},   {"startup_pending", set_startup_pending},
    {"isdu_restart", set_isdu_restart},       {"device_startup", set_device_startup_requested},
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

/**
 * @brief 待执行的延迟动作**不**单独报"有活"。
 *
 * 它的计数只由服务过的 MasterCycle 推进，而那些周期本身已经通过
 * `i_isr_cycle_served`（判据 5）唤醒主泵。若这里也报 NOW，没有主站时主泵会
 * 每毫秒自旋一次，而计数永远不会前进——动作既不会执行，又烧掉全部 CPU。
 * 与 Back-to-box 的既有做法一致。
 */
static void test_pending_deferred_action_does_not_report_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    test_set_deferred(test_dll(&dev), IOLINK_DEFERRED_RESET_VALUES);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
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

/* =========================================================================
 * 判据 2：ISDU 发布代未 ack（含 len == 0 的撤回代）
 * ========================================================================= */

/**
 * @brief 撤回代（`len == 0 && gen != ack`）必须报 NOW。
 *
 * `isdu_write_abort()` 发布一代没有内容的请求；它不是"已收齐的写"，所以
 * `isdu_request_pending()` 为假，但 `isdu_req_claim()` 仍须运行一次把
 * `req_ack_gen` 推上去，否则 `isdu_write_in_progress()` 永远为真、读路径
 * 永久回"无服务"。这是真实的睡死路径：主泵睡到 FOREVER，链路上再没有任何
 * 东西能让读恢复。
 */
static void test_withdrawn_isdu_generation_reports_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    /* 明确构造 "gen != ack" 的撤回代：len = 0、非 receiving，即 ISR 侧
     * `isdu_write_abort()` 发布的那一代。 */
    test_set_isdu_req_ack_gen(test_dll(&dev), 7U);
    test_set_isdu_req_pub(test_dll(&dev), IOLINK_ISDU_REQ_PUB_WORD(0U, 0U, 8U, 0U));

    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/**
 * @brief 正在累计（`RECEIVING`）的代**不**报 NOW。
 *
 * 那一代还没有可 ack 的内容：`isdu_req_claim()` 会直接返回 NULL 而不推进
 * ack。报"有活"只会让调度在这个窗口内自旋。
 */
static void test_receiving_isdu_generation_does_not_report_now(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    test_set_isdu_req_ack_gen(test_dll(&dev), 7U);
    test_set_isdu_req_pub(test_dll(&dev), IOLINK_ISDU_REQ_PUB_WORD(0U, 0U, 8U, 1U));

    assert_int_not_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);
}

/* =========================================================================
 * 判据 10 与截止时间：事件引擎
 * ========================================================================= */

/** @brief 事件槽位仍在冷却、无到期动作时不产生工作。 */
static void test_events_without_due_action_do_not_wake(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
}

/** @brief 延迟消失窗口到期前，聚合给出剩余时间。 */
static void test_events_pending_disappear_contributes_deadline(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    iolink_events_ctx_t* events = test_events_ctx(test_dll(&dev));
    /* 设备层在初始化时把事件引擎绑到共享时钟上；这里走 DLL 直驱，
     * 需要显式做同一件事，否则 `iolink_events_next_delay_ms()` 无从取时。 */
    events->clock = test_clock(test_dll(&dev));
    /* 造一个"已上报、条件已消失、正在等 min_appear / min_repeat 窗口"的槽位。 */
    events->pending[0].active = true;
    events->pending[0].code = 0x1000U;
    events->pending[0].present = false;
    events->pending[0].reported = true;
    events->pending[0].appears_valid = true;
    events->pending[0].last_appears_ms = (uint32_t) (s_now_us / 1000U);

    const uint32_t delay = pump_probe_delay_ms(&dev);
    assert_int_not_equal(delay, IOLINK_PUMP_FOREVER);
}

/* =========================================================================
 * 决策矩阵（特征化）：`last_blocked` × 单个 timer → 返回值
 *
 * 这组用例先于表驱动重构写定，逐格钉住当前实现的返回值：每格只装载一个
 * timer（截止时间 +2 ms），断言一个具体值而不是范围。重构可以改变代码形状，
 * 不允许改变任何一格的语义；某格变化说明引入了语义变化，应当回退实现而不是
 * 修改期望值。
 * ========================================================================= */

#define PM_FOREVER IOLINK_PUMP_FOREVER
#define PM_2MS 2U

/** @brief `last_blocked` 的每种取值（含未知值走 default 的格子）。 */
typedef struct
{
    uint8_t block;
    const char* name;
} pump_block_case_t;

#if IOLINK_FEATURE_SIO
static const pump_block_case_t s_pump_blocks[] = {
    {(uint8_t) IOLINK_DLL_BLOCK_NONE, "none"},     {(uint8_t) IOLINK_DLL_BLOCK_T_PD, "t_pd"},
    {(uint8_t) IOLINK_DLL_BLOCK_SIO, "sio"},       {(uint8_t) IOLINK_DLL_BLOCK_T_WU, "t_wu"},
    {(uint8_t) IOLINK_DLL_BLOCK_UNINIT, "uninit"}, {0xFFU, "unknown"},
};

/* 每行对应 s_pump_blocks[]，每列对应 IOLINK_TIMER_* 的枚举顺序。 */
static const uint32_t s_pump_matrix[][IOLINK_TIMER_COUNT] = {
    /* none */ {PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_FOREVER, PM_FOREVER,
                PM_FOREVER},
    /* t_pd */
    {PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_FOREVER, PM_FOREVER, PM_FOREVER},
    /* sio */
    {PM_FOREVER, PM_FOREVER, PM_2MS, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER,
     PM_FOREVER, PM_FOREVER},
    /* t_wu */
    {PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_FOREVER, PM_FOREVER, PM_FOREVER},
    /* uninit */
    {PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER, PM_FOREVER,
     PM_FOREVER, PM_FOREVER},
    /* unknown */
    {PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_2MS, PM_FOREVER, PM_FOREVER, PM_FOREVER},
};

static void test_last_blocked_timer_matrix(void** state)
{
    (void) state;
    for (size_t row = 0U; row < sizeof(s_pump_blocks) / sizeof(s_pump_blocks[0]); row++) {
        for (uint8_t id = 0U; id < (uint8_t) IOLINK_TIMER_COUNT; id++) {
            iolink_device_ctx_t dev;
            init_ctx(&dev);
            dll_timer_arm(test_dll(&dev), (iolink_timer_id_t) id, s_now_us + 2000U);
            test_dll(&dev)->last_blocked = s_pump_blocks[row].block;

            const uint32_t delay = pump_probe_delay_ms(&dev);
            if (delay != s_pump_matrix[row][id]) {
                print_message("matrix mismatch: block=%s timer=%u delay=%u expected=%u",
                              s_pump_blocks[row].name, (unsigned) id, (unsigned) delay,
                              (unsigned) s_pump_matrix[row][id]);
            }
            assert_int_equal(delay, s_pump_matrix[row][id]);
        }
    }
}
#endif /* IOLINK_FEATURE_SIO */

/** @brief 门控优先于积压；门控 timer 未装载时按各自语义回落。 */
static void test_gate_precedes_backlog(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;

    /* t_PD 窗口内即使有积压，也只报窗口剩余时间（不自旋、不睡死）。 */
    init_ctx(&dev);
    test_set_isr_master_activity(test_dll(&dev), 1U);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_T_PD, s_now_us + 2000U);
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_T_PD;
    assert_int_equal(pump_probe_delay_ms(&dev), PM_2MS);

    /* t_PD 未装载：门控不回落成 FOREVER，积压判据仍报 NOW。 */
    init_ctx(&dev);
    test_set_isr_master_activity(test_dll(&dev), 1U);
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_T_PD;
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_NOW);

#if IOLINK_FEATURE_SIO
    /* SIO 没有 T_DSIO 时靠端口唤醒：积压也不能报 NOW。 */
    init_ctx(&dev);
    test_set_isr_master_activity(test_dll(&dev), 1U);
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_SIO;
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);
#endif
}

/** @brief 微秒→毫秒的逐值边界：到期、亚毫秒、取整与精确毫秒。 */
static void test_delay_conversion_edges(void** state)
{
    (void) state;
    static const struct
    {
        int64_t delta_us;
        uint32_t expected;
    } cases[] = {
        {-1000, IOLINK_PUMP_NOW},
        {0, IOLINK_PUMP_NOW},
        {-1, IOLINK_PUMP_NOW},
        {1U, 1U},
        {999, 1U},
        {1000, 1U},
        {1001, 2U},
        {1999, 2U},
        {2000, 2U},
        {250000, 250U},
    };

    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        iolink_device_ctx_t dev;
        init_ctx(&dev);
        const uint64_t deadline = (uint64_t) ((int64_t) s_now_us + cases[i].delta_us);
        dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST, deadline);

        const uint32_t delay = pump_probe_delay_ms(&dev);
        if (delay != cases[i].expected) {
            print_message("conversion mismatch: delta_us=%lld delay=%u expected=%u",
                          (long long) cases[i].delta_us, (unsigned) delay,
                          (unsigned) cases[i].expected);
        }
        assert_int_equal(delay, cases[i].expected);
    }
}

/** @brief 上界饱和在 `IOLINK_PUMP_FOREVER / 2`，且该值本身不等于 FOREVER。 */
static void test_delay_saturation_boundary(void** state)
{
    (void) state;
    const uint64_t ceiling = (uint64_t) (IOLINK_PUMP_FOREVER / 2U);
    const uint64_t full = ceiling * 1000U;
    assert_int_not_equal((uint32_t) ceiling, IOLINK_PUMP_FOREVER);

    iolink_device_ctx_t dev;
    init_ctx(&dev);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST,
                  (uint64_t) ((int64_t) s_now_us + (int64_t) full - 1000));
    assert_int_equal(pump_probe_delay_ms(&dev), (uint32_t) ceiling - 1U);

    init_ctx(&dev);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST,
                  (uint64_t) ((int64_t) s_now_us + (int64_t) full - 999));
    assert_int_equal(pump_probe_delay_ms(&dev), (uint32_t) ceiling);

    init_ctx(&dev);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST,
                  (uint64_t) ((int64_t) s_now_us + (int64_t) full));
    assert_int_equal(pump_probe_delay_ms(&dev), (uint32_t) ceiling);
}

/** @brief PHY 故障采样上限：显式配置参与聚合，0 表示不参与。 */
static void test_fault_poll_ceiling_participates(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    test_set_fault_poll_ms(test_dll(&dev), 7U);
    assert_int_equal(pump_probe_delay_ms(&dev), 7U);

    init_ctx(&dev);
    test_set_fault_poll_ms(test_dll(&dev), 0U);
    assert_int_equal(pump_probe_delay_ms(&dev), IOLINK_PUMP_FOREVER);

    /* 参与取最小：timer 更早时用 timer，更晚时用采样上限。 */
    init_ctx(&dev);
    test_set_fault_poll_ms(test_dll(&dev), 5U);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST, s_now_us + 2000U);
    assert_int_equal(pump_probe_delay_ms(&dev), 2U);

    init_ctx(&dev);
    test_set_fault_poll_ms(test_dll(&dev), 5U);
    dll_timer_arm(test_dll(&dev), IOLINK_TIMER_MASTER_LOST, s_now_us + 20000U);
    assert_int_equal(pump_probe_delay_ms(&dev), 5U);
}

/* =========================================================================
 * 抗自旋保险
 * ========================================================================= */

/**
 * @brief 连续返回 NOW 且待办指纹未变 → 降级为 1 ms 并计 `pump_spins`。
 *
 * 这个保险存在的唯一目的是把"判据为真却推不动"从 100% CPU 变成可观测的
 * 限速，所以"非零 `pump_spins` 即缺陷"的契约必须被验证。
 */
static void test_spin_guard_downgrades_repeated_pending(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    /* 造一个主泵无法推进的待办：ISDU 撤回代，但把缓冲区解绑，使
     * `isdu_req_claim()` 走"显式丢弃"分支仍能推进——因此改用更纯粹的形式：
     * 直接反复调用 guard，指纹由同一个判据产生。 */
    test_set_isr_master_activity(test_dll(&dev), 1U);

    const uint32_t first = pump_probe_spin_guard(&dev, IOLINK_PUMP_NOW);
    const uint32_t second = pump_probe_spin_guard(&dev, IOLINK_PUMP_NOW);
    assert_int_equal(first, IOLINK_PUMP_NOW);
    assert_int_equal(second, 1U);
    assert_int_equal(test_dll(&dev)->pump_spins, 1U);
}

/** @brief 门控期间的 NOW 不计入 `pump_spins`（不该污染"非零即缺陷"契约）。 */
static void test_spin_guard_ignores_gate_expiry(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);
    test_set_isr_master_activity(test_dll(&dev), 1U);
    test_dll(&dev)->last_blocked = (uint8_t) IOLINK_DLL_BLOCK_T_PD;

    (void) pump_probe_spin_guard(&dev, IOLINK_PUMP_NOW);
    (void) pump_probe_spin_guard(&dev, IOLINK_PUMP_NOW);
    assert_int_equal(test_dll(&dev)->pump_spins, 0U);
}

/* =========================================================================
 * `iolink_device_service_lag()`
 * ========================================================================= */

/** @brief lag = ISR 已服务周期数 − 主泵已记账数。 */
static void test_service_lag_tracks_unconsumed_cycles(void** state)
{
    (void) state;
    iolink_device_ctx_t dev;
    init_ctx(&dev);

    test_set_isr_cycles_total(test_dll(&dev), 5U);
    test_set_isr_cycles_consumed(test_dll(&dev), 2U);
    assert_int_equal(iolink_device_service_lag(&dev), 3U);

    /* 主泵追平后归零。 */
    test_set_isr_cycles_consumed(test_dll(&dev), 5U);
    assert_int_equal(iolink_device_service_lag(&dev), 0U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_empty_mailbox_and_no_deadline_is_forever),
        cmocka_unit_test(test_each_one_shot_reports_now),
        cmocka_unit_test(test_reset_requests_report_now),
        cmocka_unit_test(test_pending_deferred_action_does_not_report_now),
        cmocka_unit_test(test_isdu_read_reset_reports_now),
        cmocka_unit_test(test_unconsumed_consume_seq_reports_now),
        cmocka_unit_test(test_new_pd_out_generation_reports_now),
        cmocka_unit_test(test_withdrawn_isdu_generation_reports_now),
        cmocka_unit_test(test_receiving_isdu_generation_does_not_report_now),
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
        cmocka_unit_test(test_events_without_due_action_do_not_wake),
        cmocka_unit_test(test_events_pending_disappear_contributes_deadline),
#if IOLINK_FEATURE_SIO
        cmocka_unit_test(test_last_blocked_timer_matrix),
#endif
        cmocka_unit_test(test_gate_precedes_backlog),
        cmocka_unit_test(test_delay_conversion_edges),
        cmocka_unit_test(test_delay_saturation_boundary),
        cmocka_unit_test(test_fault_poll_ceiling_participates),
        cmocka_unit_test(test_spin_guard_downgrades_repeated_pending),
        cmocka_unit_test(test_spin_guard_ignores_gate_expiry),
        cmocka_unit_test(test_service_lag_tracks_unconsumed_cycles),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
