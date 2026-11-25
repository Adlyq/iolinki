/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_master_lost.c
 * @brief ST 风格的主站丢失计数器、可配置的周期倍数以及回调。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/device.h"
#include "iolinki/events.h"
#include "dll_access.h"
#include "test_helpers.h"

static uint32_t g_now_ms;
static uint32_t g_now_sub_us;

static uint64_t master_lost_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return (uint64_t) g_now_ms * 1000U + (uint64_t) g_now_sub_us;
}

static int lost_calls;
static int online_calls;
static iolink_app_t* IOLINK_NULLABLE g_expected_user;

static void on_lost(iolink_app_t* IOLINK_NULLABLE user)
{
    assert_ptr_equal(user, g_expected_user);
    lost_calls++;
}

static void on_online(iolink_app_t* IOLINK_NULLABLE user)
{
    assert_ptr_equal(user, g_expected_user);
    online_calls++;
}

static int test_setup(void** state)
{
    (void) state;
    g_iolink_test_time_us_override = master_lost_time_us;
    g_now_ms = 0U;
    g_now_sub_us = 0U;
    lost_calls = 0;
    online_calls = 0;
    return 0;
}

static int test_teardown(void** state)
{
    (void) state;
    g_iolink_test_time_us_override = NULL;
    return 0;
}

static void init_device(iolink_test_device_t* dev, uint8_t cycles, const iolink_device_app_t* app)
{
    iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_0,
        .od_width = 1,
        .min_cycle_time = 20U, /* 2 ms */
        .master_lost_cycles = cycles,
    };
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(dev, &config, app), 0);
}

static void test_master_lost_after_n_cycles(void** state)
{
    (void) state;
    static iolink_device_app_t app = {
        .time_us = iolink_test_time_us,
        .on_master_lost = on_lost,
        .on_master_online = on_online,
    };
    static int user_sentinel;
    iolink_test_device_t dev;
    g_expected_user = (iolink_app_t * IOLINK_NULLABLE) & user_sentinel;
    app.self = g_expected_user;
    init_device(&dev, 3U, &app);

    /* 启动/预操作阶段的间隔不得触发主站丢失。 */
    g_now_ms = 1000U;
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 0);

    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    g_now_ms = 1005U; /* 2 个完整 2 ms 周期 -> 尚未丢失（N=3） */
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 0);

    g_now_ms = 1006U; /* 3 个周期 -> 丢失 */
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 1);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    /* 一次帧结束活动会清零计数器（ST StartCallbackTimer）。 */
    test_set_isr_master_activity(test_dll(&dev.ctx), 1U);
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(online_calls, 1);

    /* 只要活动持续到达，就仍视为在线。 */
    test_set_isr_master_activity(test_dll(&dev.ctx), 1U);
    g_now_ms = 1007U;
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
}

/* F1：丢失后离开 OPERATE、处理一轮、再重入 OPERATE，必须补发 online。 */
static void test_master_lost_reentry_reports_online(void** state)
{
    (void) state;
    static iolink_device_app_t app = {
        .time_us = iolink_test_time_us,
        .on_master_lost = on_lost,
        .on_master_online = on_online,
    };
    static int user_sentinel;
    iolink_test_device_t dev;
    g_expected_user = (iolink_app_t * IOLINK_NULLABLE) & user_sentinel;
    app.self = g_expected_user;
    init_device(&dev, 3U, &app);

    g_now_ms = 1000U;
    iolink_device_process(&dev.ctx);
    move_to_operate_ctx(&dev.ctx);
    g_now_ms = 1006U;
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 1);
    assert_int_equal(online_calls, 0);

    /* 离开 OPERATE：丢失监控被撤销，但不得忘记已经上报的丢失边沿。 */
    test_dll_set_state(test_dll(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(online_calls, 0);

    /* 重入稳定 OPERATE 并由主站发来一帧：内部 master_lost 清零后，
     * 必须补发 online。 */
    test_dll_set_state(test_dll(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    test_set_isr_master_activity(test_dll(&dev.ctx), 1U);
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(online_calls, 1);

    /* 稳定后不得重复上报。 */
    iolink_device_process(&dev.ctx);
    assert_int_equal(online_calls, 1);
}

static void test_master_lost_uses_master_cycle_time(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, 3U, NULL);
    move_to_operate_ctx(&dev.ctx);

    /* DPP1 0x01 = 10 -> 10 * 100 us = 1 ms（而非 2 ms 的 MinCycleTime）。 */
    test_set_master_cycle_time(test_dll(&dev.ctx), 10U);
    g_now_ms = 4U;
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
}

/* 亚毫秒 MasterCycleTime 的窗口必须按 us 精确折算：活动后 1 us 不得丢失，
 * 到达 3 × 100 us 时必须丢失。 */
static void test_master_lost_sub_millisecond_cycle(void** state)
{
    (void) state;
    static iolink_device_app_t app = {
        .time_us = iolink_test_time_us,
        .on_master_lost = on_lost,
    };
    iolink_test_device_t dev;
    /* 回调只校验指针一致；app.self 保持 NULL，本测试只验证丢失边沿。 */
    g_expected_user = app.self;
    init_device(&dev, 3U, &app);
    g_now_ms = 10U;
    move_to_operate_ctx(&dev.ctx);
    test_set_master_cycle_time(test_dll(&dev.ctx), 4U); /* 4 ticks = 400 us */

    /* 活动时间 = 10 ms（进入 OPERATE 时刷新）；窗口 = 3 × 400 us。 */
    g_now_sub_us = 1U;
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(dll_timer_deadline(test_dll(&dev.ctx), IOLINK_TIMER_MASTER_LOST),
                     10U * 1000U + 1200U);

    g_now_sub_us = 1200U;
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 1);
}

static void test_master_lost_disabled(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, 0U, NULL);
    move_to_operate_ctx(&dev.ctx);

    g_now_ms = 1000U;
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
}

/* 主泵繁忙时由数据 ISR 应答的帧证明主站在轮询：较长的
 * 主窗口不得被计为一次丢失。 */
static void test_isr_frame_counts_as_master_activity(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    const iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_1,
        .od_width = 1,
        .min_cycle_time = 20U, /* 2 ms */
        .master_lost_cycles = 3U,
        .pd_in_len = 1U,
        .pd_out_len = 0U,
    };
    uint8_t frame[3] = {0x00U, IOLINK_MSEQ_TYPE_2, 0x11U};

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);

    g_now_ms = 1000U;
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    /* 一次周期性 Type-2 WRITE，仅由 ISR 完成组帧与应答。 */
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, sizeof(frame)));
    mock_phy_feed_byte(frame[0]);
    mock_phy_feed_byte(frame[1]);
    mock_phy_feed_byte(frame[2]);
    mock_phy_feed_chk();
    iolink_device_process_isr(&dev.ctx);
    while (test_isr_tx_active(test_dll(&dev.ctx)) != 0U) {
        iolink_device_process_isr(&dev.ctx);
    }
    assert_tx_len(2U); /* PD-in（1）+ CKS */

    /* ISR 侧的监控时间戳必须已经知道主站仍存活。
     * 否则丢失窗口会从主泵最后一次运行的时刻开始度量，繁忙的
     * 主窗口就会被误判为主站静默。 */
    assert_int_equal(test_isr_master_activity(test_dll(&dev.ctx)), 1U);

    g_now_ms += 10U;
    iolink_device_process(&dev.ctx);

    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 0);
    assert_int_equal(online_calls, 0);
}

/* 周期时间未知（DPP1 MasterCycleTime 与 MinCycleTime 都为 0）时不做主站丢失判定：
 * 没有可信的周期就没有可信的丢失窗口。等周期时间可知后恢复检测。 */
static void test_master_lost_waits_for_known_cycle_time(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, 3U, NULL);
    move_to_operate_ctx(&dev.ctx);

    test_set_master_cycle_time(test_dll(&dev.ctx), 0U);
    test_dll(&dev.ctx)->min_cycle_time_us = 0U;

    g_now_ms = 10U;
    iolink_device_process(&dev.ctx);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_false(dll_timer_armed(test_dll(&dev.ctx), IOLINK_TIMER_MASTER_LOST));

    /* 周期时间可知后重新武装：同一轮即可判定（此处已错过 5 个周期）。 */
    test_dll(&dev.ctx)->min_cycle_time_us = 2000U;
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
}

/* dll_sync_isr_state_side_effects：ISR 单独迁移到 OPERATE 时，主泵必须在
 * 下一轮补做 master-lost 簿记（活动时间戳刷新 + 丢失窗口重装），并让设备层
 * 看到 online 边沿，而不是依赖 main_seen_state 已被 test 辅助函数更新。 */
static void test_isr_state_operate_refreshes_master_activity(void** state)
{
    (void) state;
    static iolink_device_app_t app = {
        .time_us = iolink_test_time_us,
        .on_master_lost = on_lost,
        .on_master_online = on_online,
    };
    static int user_sentinel;
    iolink_test_device_t dev;
    g_expected_user = (iolink_app_t * IOLINK_NULLABLE) & user_sentinel;
    app.self = g_expected_user;
    init_device(&dev, 3U, &app);

    g_now_ms = 1000U;
    iolink_device_process(&dev.ctx);
    move_to_operate_ctx(&dev.ctx);

    g_now_ms = 1006U;
    iolink_device_process(&dev.ctx);
    assert_true(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(lost_calls, 1);

    /* 离开 OPERATE 也由 ISR 单独完成：主泵只撤销丢失监控，不上报 online。 */
    g_now_ms = 1010U;
    test_isr_set_state(test_dll(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    iolink_device_process(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(online_calls, 0);

    /* ISR 单独重入 OPERATE：主泵必须刷新活动时间戳、重装丢失窗口并补发 online。 */
    g_now_ms = 1012U;
    test_isr_set_state(test_dll(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(test_dll(&dev.ctx)->main_seen_state, IOLINK_DLL_STATE_STARTUP);
    iolink_device_process(&dev.ctx);

    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_false(iolink_device_master_lost(&dev.ctx));
    assert_int_equal(online_calls, 1);
    /* 活动时间戳 = 本轮采样，窗口 = 3 × 2 ms。 */
    assert_int_equal(dll_timer_deadline(test_dll(&dev.ctx), IOLINK_TIMER_MASTER_LOST),
                     1012U * 1000U + 6000U);
}

/* dll_sync_isr_state_side_effects：ISR 单独迁移到 STARTUP 时，主泵必须应用
 * 事件复位并作废在途 ISDU 传输层。 */
static void test_isr_state_startup_applies_main_side_effects(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, 3U, NULL);
    g_now_ms = 10U;
    move_to_operate_ctx(&dev.ctx);

    iolink_events_ctx_t* events = test_events_ctx(test_dll(&dev.ctx));
    iolink_event_trigger(events, 0x1000U, IOLINK_EVENT_TYPE_ERROR);
    assert_true(iolink_events_flag(events));

    test_isr_set_state(test_dll(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(test_isdu_restart_pending(test_dll(&dev.ctx)), 1U);

    iolink_device_process(&dev.ctx);

    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(events->reset_req, events->reset_applied);
    assert_int_equal(events->count, 0U);
    assert_int_equal(events->pending_count, 0U);
    assert_false(iolink_events_flag(events));
    assert_int_equal(test_isdu_restart_pending(test_dll(&dev.ctx)), 0U);
    assert_int_equal(test_dll(&dev.ctx)->main_seen_state, IOLINK_DLL_STATE_STARTUP);
}

/* 截断帧/坏帧不得推迟 MASTER_LOST 到期：只有合法帧才刷新活动。 */
static void test_truncated_frame_does_not_postpone_master_lost(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, 3U, NULL);

    g_now_ms = 1000U;
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    for (unsigned i = 0U; i < 3U; i++) {
        g_now_ms = 1002U + (i * 2U); /* 1002, 1004, 1006：3 个 2 ms 周期 */
        mock_phy_feed_byte((uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK));
        iolink_device_process_isr(&dev.ctx);
        test_isr_rx_timeout(test_dll(&dev.ctx));
        iolink_device_process(&dev.ctx);
        if (i < 2U) {
            assert_false(iolink_device_master_lost(&dev.ctx));
        }
    }

    assert_true(iolink_device_master_lost(&dev.ctx));
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_master_lost_after_n_cycles, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_master_lost_reentry_reports_online, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_master_lost_uses_master_cycle_time, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_master_lost_sub_millisecond_cycle, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_master_lost_disabled, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_master_lost_waits_for_known_cycle_time, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_isr_frame_counts_as_master_activity, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_isr_state_operate_refreshes_master_activity,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_isr_state_startup_applies_main_side_effects,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_truncated_frame_does_not_postpone_master_lost,
                                        test_setup, test_teardown),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
