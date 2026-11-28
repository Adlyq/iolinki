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

/* F9：捕获交付的应答字节。TX FRAME 的帧尾 CKS 由库在 tx_frame() 返回之后
 * 才写入，因此内容在观察点（下一次 PHY 交互/读取）才结算。 */
static const uint8_t* g_tx_pending;
static size_t g_tx_pending_len;
static uint8_t g_tx_frame[16];
static size_t g_tx_frame_len;

static void tx_frame_sync(void)
{
    if (g_tx_pending == NULL) {
        return;
    }
    g_tx_frame_len =
        (g_tx_pending_len <= sizeof(g_tx_frame)) ? g_tx_pending_len : sizeof(g_tx_frame);
    (void) memcpy(g_tx_frame, g_tx_pending, g_tx_frame_len);
    g_tx_pending = NULL;
    g_tx_pending_len = 0U;
}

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
    /* 上一帧在本帧开始前已传输完毕。 */
    tx_frame_sync();
    g_tx_pending = data;
    g_tx_pending_len = len;
    g_tx_calls++;
    g_tx_delivered++;
    return 0;
}

/* 开始新一次捕获。上一帧若还没被查看，说明用例漏了断言：记入泄漏。 */
static void tx_reset(void)
{
    tx_frame_sync();
    if (g_tx_asserted != g_tx_delivered) {
        g_tx_leaked += g_tx_delivered - g_tx_asserted;
        g_tx_asserted = g_tx_delivered;
    }
    g_tx_calls = 0U;
    g_tx_frame_len = 0U;
}

/* 读取发送计数即算一次查看：每次读取消费一次尚未查看的交付，
 * group teardown 核对"交付 == 查看"。 */
static unsigned tx_calls(void)
{
    tx_frame_sync();
    if (g_tx_asserted < g_tx_delivered) {
        g_tx_asserted++;
    }
    return g_tx_calls;
}

/* R19：临界区 cutpoint 注入钩子。
 *
 * 单线程测试用"临界区之外立即执行、临界区之内推迟到退出"来建模数据
 * 中断：真实硬件上 ISR 无法在临界区中间运行，只能在重新开中断之后执行。
 * 因此注入动作会紧跟在 reclaim 的临界区之后发生。 */
static unsigned g_crit_depth;
static void (*g_crit_pending)(void);

static void crit_run_pending(void)
{
    void (*fn)(void) = g_crit_pending;
    if (fn != NULL) {
        g_crit_pending = NULL;
        fn();
    }
}

iolink_critical_state_t iolink_critical_enter(void)
{
    g_crit_depth++;
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
    if (g_crit_depth > 0U) {
        g_crit_depth--;
    }
    if (g_crit_depth == 0U) {
        crit_run_pending();
    }
}

/* 下一次 tx_busy() 读取时模拟"ISR 刚好捕获一个新的 PD-in 槽并开始发送"。
 * 在临界区内则推迟到退出（重新开中断）后再执行。 */
static void (*g_busy_inject)(void);

static uint8_t mock_tx_busy(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    /* 采样值必须在注入之前取得：注入建模的是"tx_busy() 判定为 0 之后、
     * 清除之前 ISR 抢进来"。 */
    const uint8_t busy = g_line_busy;
    void (*fn)(void) = g_busy_inject;
    if (fn != NULL) {
        g_busy_inject = NULL;
        if (g_crit_depth == 0U) {
            fn();
        }
        else {
            g_crit_pending = fn;
        }
    }
    return busy;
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

static void init_ctx(iolink_dll_ctx_t* dll, iolink_app_t* const * cell)
{
    g_phy.self = (iolink_app_t * IOLINK_NULLABLE) dll;
    const iolink_clock_t clock = {.time_us = test_time_us, .self_ref = cell};
    assert_int_equal(iolink_dll_init(&dll->main, &dll->isr, &g_phy, &clock), IOLINK_DLL_INIT_OK);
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

    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);
    iolink_dll_main_t* const main = test_dll_main(&dll);
    g_line_busy = 1U;
    feed_process_read();

    test_isr_pump(main);
    assert_int_equal(tx_calls(), 0U);                /* 即时应答被放弃 */
    assert_int_equal(test_isr_tx_pending(main), 0U); /* ISR 未暂存任何内容 */
    assert_int_equal(test_pd_in_captured(main), 0xFFU);

    iolink_dll_process(&dll.main);                   /* 主泵应答该帧 */
    assert_int_equal(test_isr_tx_pending(main), 1U); /* 已暂存，等待 ISR */

    g_line_busy = 0U;
    test_isr_pump(main); /* 排空已暂存的应答 */
    assert_int_equal(tx_calls(), 1U);
    assert_int_equal(test_isr_tx_pending(main), 0U);

    /* F9：整帧字节 [OD][CKS]，CKS 由独立的 A.1.6 实现校验。 */
    assert_int_equal(g_tx_frame_len, 2U);
    assert_int_equal(g_tx_frame[0], 0x00U);
    assert_int_equal(g_tx_frame[1], test_expected_checksum6(g_tx_frame, 1U));
}

/* 传输仍在线路上时，应答缓冲区的租约保持占用；纯 DLL 主泵周期不调用
 * reclaim，租约由数据 ISR 在下次进入时发现线路空闲后释放。设备层的主泵
 * 回收路径见 test_reclaim_cutpoint_keeps_new_capture 与
 * test_pd_lease_frame.c。 */
static void test_lease_released_when_line_free(void** state)
{
    (void) state;
    iolink_dll_ctx_t dll;

    iolink_app_t* dll_cell = (iolink_app_t*) &dll;
    init_ctx(&dll, &dll_cell);
    iolink_dll_main_t* const main = test_dll_main(&dll);
    feed_process_read();

    test_isr_pump(main); /* 由 ISR 发出即时应答 */
    assert_int_equal(tx_calls(), 1U);
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    g_line_busy = 1U; /* 仍在线路上 */
    test_isr_pump(main);
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    /* DLL 主泵周期本身不回收：释放路径属于 ISR 与设备层的 PD 发布。 */
    g_line_busy = 0U; /* PHY 已观察到传输完成 */
    iolink_dll_process(&dll.main);
    assert_int_not_equal(test_pd_in_captured(main), 0xFFU);

    test_isr_pump(main); /* 下次 ISR 进入时回收 */
    assert_int_equal(test_pd_in_captured(main), 0xFFU);
}

/* 没有该钩子时，库无法观测 TX FRAME 传输的结束，
 * 因此会保留第三个缓冲区。 */
IOLINK_STATIC_ASSERT(IOLINK_PD_IN_BUFFERS == 2U, "tx_busy build must use two PD-in buffers");

static uint64_t device_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 1000000ULL;
}

static const iolink_device_app_t device_app = {
    .self = NULL,
    .time_us = device_time_us,
};

/* R19 回归：主泵回收租约的临界区 cutpoint。
 *
 * dll_pd_lease_reclaim() 在同一个临界区内完成"读 tx_busy() -> 清
 * b_pd_in_captured"。数据 ISR 只能在临界区退出后运行，因此它在这段时间里
 * 新捕获的槽位必须保留。这里在 tx_busy() 内部注入那次捕获：
 *  - 有临界区：注入推迟到 critical_exit 之后，回收只清掉旧租约，
 *    新捕获保留，两个缓冲区都被占用 -> 更新返回 BUSY；
 *  - 没有临界区：注入在 tx_busy() 返回前完成，随后的清除会把新捕获一起
 *    抹掉，更新错误地成功。
 *
 * 场景使用设备层的 iolink_device_pd_input_update()，即真正调用 reclaim 的
 * 入口。 */
static iolink_dll_main_t* g_inject_main;
static uint8_t g_inject_slot;

static void inject_isr_capture(void)
{
    test_set_pd_in_captured(g_inject_main, g_inject_slot);
    g_line_busy = 1U; /* 新应答已上线 */
}

static void init_device_ctx(iolink_device_ctx_t* ctx, iolink_stack_config_t* stack)
{
    iolink_device_config_t cfg;

    (void) memset(&cfg, 0, sizeof(cfg));
    (void) memset(stack, 0, sizeof(*stack));
    stack->m_seq_type = IOLINK_M_SEQ_TYPE_2_2;
    stack->od_width = 1U;
    stack->pd_in_len = 2U;
    stack->pd_out_len = 0U;
    g_phy.self = (iolink_app_t * IOLINK_NULLABLE) ctx;
    cfg.stack = stack;
    cfg.phy = &g_phy;
    cfg.app = &device_app;
    cfg.device_info = &k_test_identity;
    assert_int_equal(iolink_device_init(ctx, &cfg), 0);
    test_dll_set_state(test_dll(ctx), IOLINK_DLL_STATE_OPERATE);
    test_pd_set_valid(test_dll(ctx), true);
}

static void test_reclaim_cutpoint_keeps_new_capture(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    const uint8_t input[2] = {0x5AU, 0xA5U};

    init_device_ctx(&ctx, &stack);
    g_line_busy = 0U;
    g_crit_depth = 0U;
    g_crit_pending = NULL;
    g_busy_inject = NULL;
    tx_reset();

    /* 真实帧建立一次租约（线路随后空闲，成为可回收的旧租约）。 */
    feed_process_read();
    iolink_device_process_isr(&ctx);
    const uint8_t active = test_pd_active(test_dll(&ctx));
    assert_int_equal(test_pd_in_captured(test_dll(&ctx)), active);
    assert_int_equal(tx_calls(), 1U);
    g_line_busy = 0U; /* 旧应答结束 */

    /* 下一次 PD 发布选择缓冲区时，注入"ISR 恰好捕获另一个槽"。
     * active 仍被占用，另一个槽是新租约，因此没有可写缓冲区。 */
    g_inject_main = test_dll(&ctx);
    g_inject_slot = (uint8_t) (active ^ 1U);
    g_busy_inject = inject_isr_capture;
    assert_int_equal(iolink_device_pd_input_update(&ctx, input, sizeof(input), true),
                     IOLINK_DEVICE_PD_ERR_BUSY);
    assert_int_equal(test_pd_in_captured(test_dll(&ctx)), g_inject_slot);

    /* 确保没有残留注入，并结算本用例的应答（F9：CKS 已在上方校验）。 */
    g_busy_inject = NULL;
    g_crit_pending = NULL;
    g_crit_depth = 0U;
}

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
        cmocka_unit_test(test_reclaim_cutpoint_keeps_new_capture),
        cmocka_unit_test(test_device_init_requires_tx_busy),
    };
    return cmocka_run_group_tests(tests, NULL, group_teardown);
}
