/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_pump_request.c
 * @brief `iolink_device_process_isr()` 的返回值：本次进入有没有产生主上下文工作。
 *
 * 这个返回值是端口的唤醒依据：true 时端口调 `vTaskNotifyGiveFromISR()`。
 * 因此它必须在**所有**产生主上下文工作的路径上为 true，在纯 TX 推进与空泵
 * 上为 false。漏一个 true 就是睡死，多一个 false 只是多一次唤醒。
 *
 * 本文件用最小的 DLL 直驱 harness（与 test_isr_observability 同构），
 * 目标是用例可读而不是覆盖全部帧类型。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

#include <cmocka.h>

#include "crc_oracle.h"
#include "dll_access.h"
#include "iolinki/device.h"
#include "iolinki/iolink.h"
#include "iolinki/protocol.h"

static uint64_t s_now_us;

static uint64_t test_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return s_now_us;
}

/** @brief 设备层用例用的最小应用 trait（只有必需的时间源）。 */
static const iolink_device_app_t s_app = {.self = NULL, .time_us = test_time_us};

/**
 * @brief 本地临界区实现，让 `iolink_device_init()` 的弱默认探针通过。
 *
 * 这个文件用 `NO_HELPERS` 构建，没有 `test_helpers.c` 里的那份；`ISR` 档初始
 * 化会拒绝仍在用 `src/platform.c` 弱默认实现的构建。单线程测试用空实现。
 */
iolink_critical_state_t iolink_critical_enter(void)
{
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}

/* --- 最小 PHY mock ------------------------------------------------------- */

#define RX_MAX 16U

static uint8_t s_rx[RX_MAX];
static size_t s_rx_n;
static size_t s_rx_i;
static uint8_t s_int_active;
static uint8_t s_chk_pending;

static int mock_rx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data, uint8_t* status)
{
    (void) self;
    *status = 0U;
    /* CHK 表示"帧结束"：必须等 payload 字节都交付完才置起，否则引擎在第一个
     * 字节上就判 gap（`isr_rx_cnt == 0`，不算截断帧）。 */
    if (s_rx_i >= s_rx_n) {
        if (s_chk_pending != 0U) {
            s_chk_pending = 0U;
            *status = IOLINK_PHY_STATUS_CHK;
        }
        return 0;
    }
    *data = s_rx[s_rx_i];
    s_rx_i++;
    *status = IOLINK_PHY_STATUS_DATA_READY;
    return 1;
}

static int mock_tx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t data)
{
    (void) self;
    (void) data;
    return 0;
}

static void mock_tx_done(iolink_app_t* IOLINK_NULLABLE self)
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

static iolink_device_info_ctx_t s_identity_ctx;

static void bind_identity(iolink_dll_main_t* main)
{
    static const iolink_device_info_t identity = {
        .vendor_id = 1234U,
        .device_id = 5678U,
        .min_cycle_time = 10U,
        .revision_id = IOLINK_REVISION_ID_1_1,
    };
    assert_int_equal(iolink_device_info_ctx_init(&s_identity_ctx, &identity), 0);
    test_isdu_ctx(main)->device_info = &s_identity_ctx;
}

/**
 * @brief 建一个 OPERATE、Type-2_V、PD 长度为 0 的 DLL 上下文。
 *
 * PD 取 0 让请求长度可预测（MC + CKT + OD），用例只需要关心"这一帧有没有
 * 产生主上下文工作"。
 */
static void init_ctx(iolink_dll_ctx_t* dll, iolink_app_t* const * cell)
{
    iolink_dll_main_t* const main = test_dll_main(dll);
    (void) memset(&s_phy, 0, sizeof(s_phy));
    s_phy.self = (iolink_app_t * IOLINK_NULLABLE) dll;
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    /* 本文件只驱动 RX BYTE 形状的逐字节路径以避免两套 mock；FRAME 构建下
     * 该成员为 NULL，用例在 main() 里跳过（见 test_only_byte_rx_build）。 */
#else
    s_phy.rx_octet = mock_rx_octet;
#endif
    s_phy.int_active = mock_int_active;
    s_phy.request_service = mock_request_service;
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    /* 纯 TX 用例需要一条能"开始"的发送路径；这里不覆盖，见下面的跳过条件。 */
#else
    s_phy.tx_octet = mock_tx_octet;
    s_phy.tx_done = mock_tx_done;
#endif

    const iolink_clock_t clock = {.time_us = test_time_us, .self_ref = cell};
    assert_int_equal(iolink_dll_init(&dll->main, &dll->isr, &s_phy, &clock), IOLINK_DLL_INIT_OK);
    bind_identity(&dll->main);
    dll->main.phy_mode = IOLINK_PHY_MODE_SDCI;
    test_dll_set_state(main, IOLINK_DLL_STATE_OPERATE);
    test_set_m_seq_type(main, IOLINK_M_SEQ_TYPE_2_V);
    test_set_od_width(main, 1U);
    test_set_pd_out_len(main, 0U);
    test_set_pd_in_len(main, 0U);
    test_pd_set_valid(main, true);
    iolink_dll_publish_reply_plans(&dll->main);

    s_now_us = 1000000U;
    s_rx_n = 0U;
    s_rx_i = 0U;
    s_int_active = 0U;
    s_chk_pending = 0U;
}

/** @brief 送入一帧 Type-2_V 过程通道读请求（MC + CKT + OD）。 */
static void feed_process_read(size_t od_len)
{
    const size_t len = IOLINK_M_SEQ_HEADER_LEN + od_len;
    assert_true(len <= RX_MAX);
    s_rx[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK); /* READ */
    s_rx[1] = IOLINK_MSEQ_TYPE_2;
    for (size_t i = IOLINK_M_SEQ_HEADER_LEN; i < len; i++) {
        s_rx[i] = 0U;
    }
    s_rx[1] = (uint8_t) (s_rx[1] | test_expected_checksum6(s_rx, len));
    s_rx_n = len;
    s_rx_i = 0U;
}

static void feed_raw(const uint8_t* frame, size_t len)
{
    assert_true(len <= RX_MAX);
    (void) memcpy(s_rx, frame, len);
    s_rx_n = len;
    s_rx_i = 0U;
}

/* --- 用例 ---------------------------------------------------------------- */

/* 空泵：int_active 为 0，没有任何 RX/TX 事务。 */
static void test_empty_pump_reports_no_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);
    s_int_active = 0U;

    test_isr_pump(&dll.main);
    assert_false(test_isr_take_main_work(&dll.main));
}

/* 未初始化（计划表未发布）：什么都不做，也不报工作。 */
static void test_uninitialised_pump_reports_no_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    (void) memset(&dll, 0, sizeof(dll));
    /* 没有 iolink_dll_init()：c_reply_plans_ready 为 0。 */
    test_isr_pump(&dll.main);
    assert_false(test_isr_take_main_work(&dll.main));
}

/* 有效帧完成：ISR 即时应答 + 邮箱/PD-out 快照，必然有主上下文工作。 */
static void test_valid_frame_reports_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);
    s_int_active = 1U;
    feed_process_read(1U);

    test_isr_pump(&dll.main);
    assert_true(test_isr_take_main_work(&dll.main));
}

/* 校验和错误：ISR 签发到邮箱，主泵要做错误/回退处理，因此也是工作。 */
static void test_corrupt_frame_reports_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    uint8_t frame[3] = {0U, 0U, 0U};
    frame[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    frame[1] = IOLINK_MSEQ_TYPE_2; /* 故意不带正确的 CKS */
    frame[2] = 0x00U;
    feed_raw(frame, sizeof(frame));
    s_int_active = 1U;

    test_isr_pump(&dll.main);
    assert_true(test_isr_take_main_work(&dll.main));
}

/* 长度门拒绝：该帧在组帧阶段被丢弃，主泵仍需消费成帧诊断与长度样本。
 *
 * 期望长度 = MC + CKT + PD-out + OD(写方向才有)。这里用写方向的 Type-2
 * 请求（OD 宽度 1），但只送 MC + CKT 两字节后以 gap 结束：`isr_rx_cnt`(2)
 * 已达到头长但小于 `isr_rx_expect`(3)，`dll_isr_rx_byte_gap()` 判定截断并走
 * `dll_isr_note_len_reject()`，不经过 `dll_isr_complete_frame()`。
 * 断言目标计数器本身，避免用例"通过但走错分支"。 */
static void test_len_reject_reports_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    /* 写方向（RW 位为 0）的过程通道：期望 3 字节（含 1 字节 OD）。 */
    uint8_t frame[2] = {IOLINK_MC_CHANNEL_PROCESS, IOLINK_MSEQ_TYPE_2};
    feed_raw(frame, sizeof(frame));
    s_chk_pending = 1U;
    s_int_active = 1U;

    /* 每次进入只消费一个八位组（`dll_isr_drain` 的 RX BYTE 分支喂一个就
     * break），所以需要连续进入：2 字节 + 1 次 CHK 收尾。 */
    bool worked = false;
    for (uint8_t i = 0U; (i < 4U) && s_int_active; i++) {
        worked = test_isr_take_main_work(&dll.main) || worked;
        test_isr_pump(&dll.main);
    }
    worked = test_isr_take_main_work(&dll.main) || worked;
    assert_int_equal(test_len_gate_rejects(test_dll_main_const(&dll)), 1U);
    assert_true(worked);
}

/* 一次进入里只做了"计划未命中丢弃"也要报工作：主泵要消费 plan_misses 计数。
 *
 * 直接清空 OPERATE 切片的计划条目，再送一条完全合法的 Type-2 过程通道读帧：
 * `dll_isr_plan_lookup()` 找不到匹配项，`i_isr_plan_misses++` 并丢弃。
 * 拉掉切片条目比构造"形状合法但未登记"的帧更直接，也不依赖类型位的细节。 */
static void test_plan_miss_reports_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    /* 清空当前状态切片：合法帧将无处可匹配。 */
    const uint8_t slot = (uint8_t) IOLINK_PLAN_SLOT_OPERATE;
    test_set_reply_plan_cnt(test_dll_main(&dll), slot, (uint8_t) 0U);

    const size_t len = IOLINK_M_SEQ_HEADER_LEN;
    s_rx[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    s_rx[1] = IOLINK_MSEQ_TYPE_2;
    s_rx[1] = (uint8_t) (s_rx[1] | test_expected_checksum6(s_rx, len));
    s_rx_n = len;
    s_rx_i = 0U;
    s_chk_pending = 1U;
    s_int_active = 1U;

    const uint32_t misses_before = test_isr_plan_misses(test_dll_main_const(&dll));
    bool worked = false;
    for (uint8_t i = 0U; i < 4U; i++) {
        test_isr_pump(&dll.main);
        worked = test_isr_take_main_work(&dll.main) || worked;
    }
    assert_int_equal(test_isr_plan_misses(test_dll_main_const(&dll)), misses_before + 1U);
    assert_true(worked);
}

/* Timer A 到期：主泵要消费超时诊断并停止响应定时器。 */
static void test_rx_timeout_reports_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    iolink_dll_on_rx_timeout(test_dll_main_shared(&dll.main));
    assert_true(test_isr_take_main_work(&dll.main));
}

/**
 * @brief Timer A 的置位必须在**下一次数据中断入口**之后仍然可见。
 *
 * 这是"入口不清标志"的回归：如果 `iolink_dll_process_isr()` 在入口清 0，
 * Timer A 在两次数据中断之间置的位就会被吞掉，端口永远不唤醒主泵——而静默
 * 链路正是 t_A 起作用的场景，此时没有"下一次数据中断"来兜底。
 */
static void test_rx_timeout_survives_next_data_isr(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    /* Timer A 置位，随后一次空的数据 ISR 进入。 */
    iolink_dll_on_rx_timeout(test_dll_main_shared(&dll.main));
    s_int_active = 0U;
    test_isr_pump(&dll.main);

    /* 标志仍在：这一次数据 ISR 把它取走并报给端口。 */
    assert_true(test_isr_take_main_work(&dll.main));
}

/**
 * @brief `iolink_device_process_isr_timeout()` 从公开入口报 true。
 *
 * 设备层的超时入口是端口应该使用的那个：它转发 Timer A 并取走工作标志。
 * 这里走真实设备上下文，验证整条公开路径。
 */
static void test_device_timeout_entry_reports_work(void** state)
{
    (void) state;
    static iolink_stack_config_t stack;
    static iolink_phy_api_t phy;
    static iolink_device_config_t config;
    static iolink_device_info_ctx_t info_ctx;
    static const iolink_device_info_t identity = {
        .vendor_id = 1234U,
        .device_id = 5678U,
        .min_cycle_time = 10U,
        .revision_id = IOLINK_REVISION_ID_1_1,
    };
    iolink_device_ctx_t dev;

    (void) memset(&dev, 0, sizeof(dev));
    (void) memset(&stack, 0, sizeof(stack));
    (void) memset(&phy, 0, sizeof(phy));
    (void) memset(&config, 0, sizeof(config));
    (void) iolink_device_info_ctx_init(&info_ctx, &identity);
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    config.stack = &stack;
    config.phy = &phy;
    config.app = &s_app;
    config.device_info = &identity;
    assert_int_equal(iolink_device_init(&dev, &config), 0);

    assert_true(iolink_device_process_isr_timeout(&dev));
}

/**
 * @brief 第二次进入必须重新判断，不能沿用上一次的结果。
 *
 * 这是"标志在入口清零"的回归：若忘记清零，一次真实工作之后的每一次
 * 空泵都会报 true，端口就会持续唤醒任务。
 */
static void test_flag_is_cleared_per_entry(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    s_int_active = 1U;
    feed_process_read(1U);
    test_isr_pump(&dll.main);
    assert_true(test_isr_take_main_work(&dll.main));

    /* 空泵：标志必须已回到 0。 */
    s_int_active = 0U;
    s_rx_n = 0U;
    s_rx_i = 0U;
    test_isr_pump(&dll.main);
    assert_false(test_isr_take_main_work(&dll.main));
}

/**
 * @brief 纯 TX 八位组推进不得报工作。
 *
 * TX BYTE 下每个应答八位组都是一次独立中断。若这些进入也报 true，230.4 kbit/s
 * 的链路上会在发送一帧期间每秒唤醒任务上万次——正好抵消本次改造的目的。
 */
static void test_tx_octet_step_reports_no_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    /* 先让 ISR 进入"正在流式发送一个应答"的状态。 */
    test_set_isr_tx_active(&dll.main, 1U);
    s_int_active = 1U;
    s_rx_n = 0U;
    s_rx_i = 0U;

    test_isr_pump(&dll.main);
    /* 一次进入只喂一个八位组（dll_isr_drain 的 TX 分支会 break），
     * 这属于"只在推进发送"，不产生主上下文工作。 */
    assert_false(test_isr_take_main_work(&dll.main));
}

/**
 * @brief 只发送主泵暂存的应答不得报工作。
 *
 * 主泵暂存应答后由 ISR 发出，此时主上下文没有新工作：唤醒任务只会得到
 * 一次空转。
 */
static void test_staged_reply_reports_no_work(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;
    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);

    /* 伪造一份主泵暂存的应答（3 字节，无 CKS 追加）。 */
    uint8_t* slot = test_tx_payload(&dll.main, IOLINK_TX_ISR_SLOT);
    slot[0] = 0xA5U;
    slot[1] = 0x5AU;
    slot[2] = 0x00U;
    test_set_stage_slot(&dll.main, IOLINK_TX_ISR_SLOT);
    test_set_stage_len(&dll.main, 3U);
    test_set_stage_has_cks(&dll.main, 0U);
    test_set_isr_tx_pending(&dll.main, 1U);
    test_set_isr_tx_active(&dll.main, 0U);
    s_int_active = 0U;

    test_isr_pump(&dll.main);
    assert_false(test_isr_take_main_work(&dll.main));
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_empty_pump_reports_no_work),
        cmocka_unit_test(test_uninitialised_pump_reports_no_work),
        cmocka_unit_test(test_valid_frame_reports_work),
        cmocka_unit_test(test_corrupt_frame_reports_work),
        cmocka_unit_test(test_len_reject_reports_work),
        cmocka_unit_test(test_plan_miss_reports_work),
        cmocka_unit_test(test_rx_timeout_reports_work),
        cmocka_unit_test(test_rx_timeout_survives_next_data_isr),
        cmocka_unit_test(test_device_timeout_entry_reports_work),
        cmocka_unit_test(test_flag_is_cleared_per_entry),
        cmocka_unit_test(test_tx_octet_step_reports_no_work),
        cmocka_unit_test(test_staged_reply_reports_no_work),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
