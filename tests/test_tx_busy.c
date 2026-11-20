/* SPDX-License-Identifier: GPL-3.0-or-later */

/*
 * TX FRAME 线路状态钩子（tx_busy）：
 *  - 当 PHY 报告线路繁忙（前一帧仍在线路上）时，即时（eager）ISR 应答
 *    被推迟到主泵处理；
 *  - 数据 ISR 在下次进入时若发现 PHY 报告线路空闲，就释放 PD-in
 *    应答缓冲区租约，因此两个缓冲区就足够；
 *  - 带该钩子的 TX_FRAME 构建使用两个 PD-in 缓冲区。
 *
 * 针对库的 FRAME/FRAME 副本构建，并定义
 * IOLINK_PHY_FEATURE_TX_BUSY=1（见 tests/CMakeLists.txt）。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "crc_oracle.h"
#include "iolinki/device.h"
#include "dll_access.h"
#include "iolinki/iolink.h"
#include "iolinki/port.h"
#include "iolinki/protocol.h"

/* 库不再提供默认身份：这些 NO_HELPERS 用例只需要一个有效的身份对象。 */
static const iolink_device_info_t k_test_identity = {.revision_id = IOLINK_REVISION_ID_1_1};

static uint64_t now_us;

static uint64_t test_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return now_us;
}

static uint8_t g_frame[8];
static uint8_t g_frame_len;
static uint8_t g_frame_ready;
static unsigned g_tx_calls;
/* 交付给用例的应答数与用例已经查看过的应答数：group teardown 要求相等。 */
static uint64_t g_tx_delivered;
static uint64_t g_tx_asserted;
static uint64_t g_tx_leaked; /* 开始新捕获时仍未查看的交付 */
static uint8_t g_line_busy;

static const uint8_t* mock_rx_frame(iolink_app_t* IOLINK_NULLABLE self, uint8_t* status,
                                    uint8_t* len)
{
    (void) self;
    if (g_frame_ready == 0U) {
        *status = 0U;
        *len = 0U;
        return NULL;
    }
    g_frame_ready = 0U;
    *status = IOLINK_PHY_STATUS_DATA_READY;
    *len = g_frame_len;
    return g_frame;
}

static int mock_tx_frame(iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data, size_t len)
{
    (void) self;
    (void) data;
    (void) len;
    g_tx_calls++;
    g_tx_delivered++;
    return 0;
}

/* 开始新一次捕获。上一帧若还没被查看，说明用例漏了断言：记入泄漏。 */
static void tx_reset(void)
{
    if (g_tx_asserted != g_tx_delivered) {
        g_tx_leaked += g_tx_delivered - g_tx_asserted;
        g_tx_asserted = g_tx_delivered;
    }
    g_tx_calls = 0U;
}

/* 读取发送计数即算一次查看：每次读取消费一次尚未查看的交付，
 * group teardown 核对"交付 == 查看"。 */
static unsigned tx_calls(void)
{
    if (g_tx_asserted < g_tx_delivered) {
        g_tx_asserted++;
    }
    return g_tx_calls;
}

static uint8_t mock_tx_busy(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return g_line_busy;
}

static uint8_t mock_int_active(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return g_frame_ready;
}

static void mock_timer_start(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static void mock_timer_stop(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static void mock_request_service(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static iolink_phy_api_t g_phy = {
    .self = NULL,
    .rx_frame = mock_rx_frame,
    .tx_frame = mock_tx_frame,
    .tx_busy = mock_tx_busy,
    .int_active = mock_int_active,
    .response_timer_start = mock_timer_start,
    .response_timer_stop = mock_timer_stop,
    .request_service = mock_request_service,
};

/* OPERATE 下的 Type-2_V 过程数据读：MC + CKT（仅头部，PD-out = 0）。 */
static void feed_process_read(void)
{
    g_frame[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    g_frame[1] = IOLINK_MSEQ_TYPE_2;
    g_frame[1] = (uint8_t) (g_frame[1] | test_expected_checksum6(g_frame, 2U));
    g_frame_len = 2U;
    g_frame_ready = 1U;
}

static void init_ctx(iolink_dll_ctx_t* dll)
{
    g_phy.self = (iolink_app_t * IOLINK_NULLABLE) dll;
    iolink_dll_init(&dll->main, &dll->isr, &g_phy);
    test_clock(test_dll_main(dll))->time_us = test_time_us;
    dll->main.phy_mode = IOLINK_PHY_MODE_SDCI;
    test_dll_set_state(test_dll_main(dll), IOLINK_DLL_STATE_OPERATE);
    test_set_m_seq_type(test_dll_main(dll), IOLINK_M_SEQ_TYPE_2_V);
    test_set_od_width(test_dll_main(dll), 1U);
    test_set_pd_out_len(test_dll_main(dll), 0U);
    test_set_pd_in_len(test_dll_main(dll), 0U);
    test_pd_set_valid(&dll->main, true);
    /* 计划表只在初始化时编译；本用例在 init 之后改了类型/宽度，故显式重发。 */
    iolink_dll_publish_reply_plans(&dll->main);
    g_frame_ready = 0U;
    tx_reset();
    g_line_busy = 0U;
    now_us = 1000000U;
}

/* 繁忙的线路不得被覆盖：ISR 放弃处理，由主泵接管
 * 该帧，待线路空闲后再发送。 */
static void test_busy_defers_eager_reply(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;

    init_ctx(&dll);
    iolink_dll_main_t* const main = test_dll_main(&dll);
    g_line_busy = 1U;
    feed_process_read();

    iolink_dll_process_isr(test_dll_main_shared(main));
    assert_int_equal(tx_calls(), 0U);                /* 即时应答被放弃 */
    assert_int_equal(test_isr_tx_pending(main), 0U); /* ISR 未暂存任何内容 */
    assert_int_equal(test_pd_in_captured(main), 0xFFU);

    iolink_dll_process(&dll.main);                   /* 主泵应答该帧 */
    assert_int_equal(test_isr_tx_pending(main), 1U); /* 已暂存，等待 ISR */

    g_line_busy = 0U;
    iolink_dll_process_isr(test_dll_main_shared(main)); /* 排空已暂存的应答 */
    assert_int_equal(tx_calls(), 1U);
    assert_int_equal(test_isr_tx_pending(main), 0U);
}

/* 传输仍在线路上时，应答缓冲区的租约保持占用；主泵不再轮询
 * tx_busy()，租约由数据 ISR 在下次进入时发现线路空闲后释放。 */
static void test_lease_released_when_line_free(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;

    init_ctx(&dll);
    iolink_dll_main_t* const main = test_dll_main(&dll);
    feed_process_read();

    iolink_dll_process_isr(test_dll_main_shared(main)); /* 由 ISR 发出即时应答 */
    assert_int_equal(tx_calls(), 1U);
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    g_line_busy = 1U; /* 仍在线路上 */
    iolink_dll_process_isr(test_dll_main_shared(main));
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    /* 主泵周期不释放租约：释放路径只属于 ISR。 */
    g_line_busy = 0U; /* PHY 已观察到传输完成 */
    iolink_dll_process(&dll.main);
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    iolink_dll_process_isr(test_dll_main_shared(main)); /* 下次 ISR 进入时回收 */
    assert_int_equal(test_pd_in_captured(main), 0xFFU);
}

/* 没有该钩子时，库无法观测 TX FRAME 传输的结束，
 * 因此会保留第三个缓冲区。 */
IOLINK_STATIC_ASSERT(IOLINK_PD_IN_BUFFERS == 2U, "tx_busy build must use two PD-in buffers");

/* IOLINK_PHY_FEATURE_TX_BUSY=1 承诺通过 tx_busy() 释放租约；不带该钩子的 PHY
 * 必须在设备初始化时被拒绝，而不是静默地
 * 让 PD-in 缓冲区被永久占用。 */
void iolink_critical_enter(void)
{
}

void iolink_critical_exit(void)
{
}

static uint64_t device_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 1000000ULL;
}

static const iolink_device_app_t device_app = {
    .self = NULL,
    .time_us = device_time_us,
};

static void test_device_init_requires_tx_busy(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t cfg;

    static iolink_phy_api_t phy = {0};
    static iolink_stack_config_t stack;

    (void) memset(&cfg, 0, sizeof(cfg));
    (void) memset(&stack, 0, sizeof(stack));
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    stack.od_width = 1U;
    cfg.stack = &stack;
    phy = g_phy;
    phy.tx_busy = NULL;
    cfg.phy = &phy;
    cfg.app = &device_app;
    cfg.device_info = &k_test_identity;
    assert_int_equal(iolink_device_init(&ctx, &cfg), IOLINK_DEVICE_INIT_ERR_PHY);

    phy.tx_busy = mock_tx_busy;
    assert_int_equal(iolink_device_init(&ctx, &cfg), 0);
}

static int group_teardown(void** state)
{
    (void) state;
    if ((g_tx_asserted != g_tx_delivered) || (g_tx_leaked != 0U)) {
        print_message("test_tx_busy: %llu replies delivered, %llu asserted, %llu discarded\n",
                      (unsigned long long) g_tx_delivered, (unsigned long long) g_tx_asserted,
                      (unsigned long long) g_tx_leaked);
        exit(EXIT_FAILURE); /* cmocka keeps exit 0 after a failed group teardown */
    }
    return 0;
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_busy_defers_eager_reply),
        cmocka_unit_test(test_lease_released_when_line_free),
        cmocka_unit_test(test_device_init_requires_tx_busy),
    };
    return cmocka_run_group_tests(tests, NULL, group_teardown);
}
