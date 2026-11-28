/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * 可选 ISR 泵的并发回归：
 *   - 即使应用不提供任何锁，主上下文的应答暂存也与数据 ISR
 *     串行化（平台临界区回退）；
 *   - 被更高优先级向量抢占的泵调用会被推迟，
 *     而不是重入单写者的状态；
 *   - 报告线路繁忙（tx_frame() < 0）的 PHY 不会丢失
 *     帧：主泵保持所有权并自行暂存应答。
 *
 * 该测试用最小 PHY 直接驱动 DLL，因此检验的是
 * 公开的 DLL 约定，而不是板级驱动。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "crc_oracle.h"
#include "dll_access.h"
#include "iolinki/iolink.h"
#include "iolinki/internal/wiring.h"
#include "iolinki/port.h"
#include "iolinki/protocol.h"

/* 主上下文应答暂存的内部入口（B11 cutpoint 直接驱动它）。 */
void dll_send(iolink_dll_main_t* ctx, const uint8_t* data, size_t len);
bool dll_frame_drop_if_stopped(iolink_dll_main_t* ctx);
bool dll_apply_master_command_main(iolink_dll_main_t* ctx, uint8_t cmd);

static iolink_dll_ctx_t s_ctx;

static iolink_app_t* const s_no_instance_cell = NULL;

static uint64_t atomicity_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0U;
}

/** @brief @ref s_ctx 的主上下文视图（共享区访问器与 ISR 入口的句柄）。 */
static iolink_dll_main_t* s_dll_main(void)
{
    return test_dll_main(&s_ctx);
}

/* 平台临界区观测（覆盖默认的弱空实现）。 */
static bool s_in_critical;
static uint32_t s_crit_enters;
static uint32_t s_crit_exits;
/* 临界区入口 cutpoint：一次性回调，用来在“检查 → 发布”之间注入 ISR
 * 可见的状态变化（B11）。 */
static void (*s_crit_enter_hook)(void);

/* 状态提交 cutpoint 注入的“更新的 ISR 迁移”。 */
static iolink_dll_state_t s_stale_isr_state;

static void stale_migration_hook(void)
{
    /* 与数据 ISR 走同一入口：只写共享区，不更新 main_seen_state。 */
    test_isr_set_state(s_dll_main(), s_stale_isr_state);
}

iolink_critical_state_t iolink_critical_enter(void)
{
    void (*hook)(void) = s_crit_enter_hook;

    s_crit_enters++;
    s_in_critical = true;
    if (hook != NULL) {
        s_crit_enter_hook = NULL;
        hook();
    }
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
    s_crit_exits++;
    s_in_critical = false;
}

#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
static uint8_t s_frame[IOLINK_M_SEQ_MAX_LEN];
static uint8_t s_frame_len;
static bool s_frame_pending;
static uint32_t s_rx_calls;

static const uint8_t* phy_rx_frame(iolink_app_t* IOLINK_NULLABLE self, uint8_t* status,
                                   uint8_t* len)
{
    (void) self;
    s_rx_calls++;
    if (!s_frame_pending) {
        return NULL;
    }
    s_frame_pending = false;
    if (status != NULL) {
        *status = IOLINK_PHY_STATUS_DATA_READY;
    }
    if (len != NULL) {
        *len = s_frame_len;
    }
    return s_frame;
}
#else
static uint8_t s_rxq[IOLINK_M_SEQ_MAX_LEN];
static uint8_t s_rxq_len;
static uint8_t s_rxq_pos;
static bool s_chk_pending;
static uint32_t s_rx_calls;

static int phy_rx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data, uint8_t* status)
{
    (void) self;
    s_rx_calls++;
    if (s_rxq_pos < s_rxq_len) {
        *data = s_rxq[s_rxq_pos++];
        *status = IOLINK_PHY_STATUS_DATA_READY;
        return 1;
    }
    if (s_chk_pending) {
        s_chk_pending = false;
        *status = IOLINK_PHY_STATUS_CHK;
        return 0;
    }
    *status = 0U;
    return 0;
}
#endif

#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
/* 在途应答标志：TX BYTE 每步请求一次服务，int_active 据此复用同一条
 * 中断入口。定义在 int_active 之前，记录缓冲在发送钩子旁。 */
static bool s_streaming;
#endif

static uint8_t phy_int_active(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    return s_frame_pending ? 1U : 0U;
#else
    /* 在途应答与接收一样会让收发器请求服务（TX BYTE 每步一个八位组）。 */
    return ((s_rxq_pos < s_rxq_len) || s_chk_pending || s_streaming) ? 1U : 0U;
#endif
}

static uint32_t s_service_calls;
static bool s_service_in_critical;
static void (*s_timer_start_hook)(void);
static uint32_t s_mode_calls;
static bool s_mode_in_critical;

#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
/* 只由 FRAME 传输的"线路繁忙"用例读取：BYTE 传输没有
 * tx_frame 返回值语义，计数器在那里无人读。 */
static int s_tx_calls;
static int s_tx_rc;
static int phy_tx_frame(iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data, size_t len)
{
    (void) self;
    (void) data;
    (void) len;
    s_tx_calls++;
    return s_tx_rc;
}
#else
/* TX BYTE 观测：库逐字节喂送，帧结束由 tx_done 标记。
 * 记录八位组使长度/CKS 成为可断言的对象。 */
static uint8_t s_octets[IOLINK_M_SEQ_MAX_LEN];
static uint8_t s_octet_n;
static uint32_t s_frames_done;

static int phy_tx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t data)
{
    (void) self;
    s_streaming = true;
    if (s_octet_n < (uint8_t) sizeof(s_octets)) {
        s_octets[s_octet_n++] = data;
    }
    return 0;
}

static void phy_tx_done(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    if (s_streaming) {
        s_streaming = false;
        s_frames_done++;
    }
}
#endif

static void phy_timer_start(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    if (s_timer_start_hook != NULL) {
        s_timer_start_hook();
    }
}

static void phy_timer_stop(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
}

static void phy_request_service(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    s_service_calls++;
    s_service_in_critical = s_in_critical;
}

static int phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
    s_mode_in_critical = s_in_critical;
    s_mode_calls++;
}

static int phy_detect_wakeup(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static const iolink_phy_api_t s_phy = {
    .self = NULL,
    .init = phy_init,
    .set_mode = phy_set_mode,
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    .rx_frame = phy_rx_frame,
#else
    .rx_octet = phy_rx_octet,
#endif
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    .tx_frame = phy_tx_frame,
#else
    .tx_octet = phy_tx_octet,
    .tx_done = phy_tx_done,
#endif
    .int_active = phy_int_active,
    .response_timer_start = phy_timer_start,
    .response_timer_stop = phy_timer_stop,
    .request_service = phy_request_service,
    .detect_wakeup = phy_detect_wakeup,
};

/* DPP1 需要绑定的设备身份：DLL 层没有默认身份，页读依赖它。 */
static iolink_device_info_ctx_t s_identity_ctx;

static void bind_test_identity(iolink_dll_main_t* main)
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

static void reset_ctx(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    memset(s_frame, 0, sizeof(s_frame));
    s_frame_len = 0U;
    s_frame_pending = false;
#else
    memset(s_rxq, 0, sizeof(s_rxq));
    s_rxq_len = 0U;
    s_rxq_pos = 0U;
    s_chk_pending = false;
#endif
    s_rx_calls = 0U;
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    s_tx_calls = 0;
    s_tx_rc = 0;
#else
    memset(s_octets, 0, sizeof(s_octets));
    s_octet_n = 0U;
    s_frames_done = 0U;
    s_streaming = false;
#endif
    s_service_calls = 0U;
    s_service_in_critical = false;
    s_timer_start_hook = NULL;
    s_mode_calls = 0U;
    s_mode_in_critical = false;
    s_crit_enters = 0U;
    s_crit_exits = 0U;
    s_in_critical = false;
    s_crit_enter_hook = NULL;

    const iolink_clock_t clock = {.time_us = atomicity_time_us, .self_ref = &s_no_instance_cell};
    assert_int_equal(iolink_dll_init(&s_ctx.main, &s_ctx.isr, &s_phy, &clock), IOLINK_DLL_INIT_OK);
    bind_test_identity(&s_ctx.main);
    /* 直接驱动共享的帧处理器：OPERATE、SDCI、不强制时序。 */
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_OPERATE);
    s_ctx.main.phy_mode = IOLINK_PHY_MODE_SDCI;
    s_ctx.main.enforce_timing = false;
    test_set_m_seq_type(s_dll_main(), IOLINK_M_SEQ_TYPE_0);
    test_set_od_width(s_dll_main(), 1U);
    test_set_pd_in_len(s_dll_main(), 0U);
    test_set_pd_out_len(s_dll_main(), 0U);
    test_pd_set_valid(&s_ctx.main, true);
    /* 应答计划只在初始化时编译；本用例在 init 之后改了类型/宽度，因此
     * 在这里显式重发一次（ISR 尚未运行）。 */
    iolink_dll_publish_reply_plans(&s_ctx.main);
}

/* 补全一个 M 序列：CKT 八位组承载其类型位 + A.1.6 CKS。 */
static void make_frame(uint8_t* frame, uint8_t len)
{
    frame[1] = (uint8_t) (frame[1] & IOLINK_MSEQ_TYPE_MASK);
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, len));
}

static void feed_frame(const uint8_t* frame, uint8_t len)
{
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    memcpy(s_frame, frame, len);
    s_frame_len = len;
    s_frame_pending = true;
#else
    memcpy(s_rxq, frame, len);
    s_rxq_len = len;
    s_rxq_pos = 0U;
    s_chk_pending = true;
#endif
}

/* 无锁设备仍须原子地暂存主上下文应答，但
 * PHY 服务钩子在有中断使能的情况下运行：它属于端口代码，可能
 * 很慢，而此时已暂存的应答已经发布。 */
static void test_reply_staging_pokes_phy_outside_critical(void** state)
{
    (void) state;
    /* STARTUP 的 MasterCommand 页写带 DEFER 计划：ISR 不解析命令字节，
     * 帧交主泵判定，由主泵通过 dll_send() 应答。 */
    uint8_t frame[3] = {(uint8_t) IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0,
                        IOLINK_CMD_DEVICE_PREOPERATE};

    reset_ctx();
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    make_frame(frame, sizeof(frame));
    feed_frame(frame, sizeof(frame));

    test_isr_pump(s_dll_main());

    /* dll_send() 用一次短临界区把“ISR 是否正在流式发送”的检查、
     * 槽位推进、载荷复制与 {长度, CKS, pending} 的发布合成一次操作；
     * request_service() 钩子必须留在区外（端口钩子可能很慢）。
     * 通过在应答该 DEFER 帧（STARTUP 的 MasterCommand 页写）前后
     * 统计进入次数来固定这一点。
     * 这一趟有三次临界区：读取当前帧的状态序号快照、STARTUP -> PREOPERATE
     * 的状态提交，以及暂存应答。
     * mock PHY 没有诊断钩子，DEFER 帧由主泵应用命令，时序强制关闭
     * （不产生 t_CYCLE 事件），且无 0x97 请求时取走路径不取锁。
     * 本套件在 BYTE/BYTE 配置下运行该测试；FRAME 粒度仅做编译验证。 */
#if IOLINK_NEED_CRITICAL
    const uint32_t crit_before = s_crit_enters;
#endif
    iolink_dll_process(&s_ctx.main);

    assert_int_equal(s_service_calls, 1U);
#if IOLINK_NEED_CRITICAL
    assert_int_equal(s_crit_enters, crit_before + 3U);
    assert_false(s_service_in_critical);
#endif
    assert_int_equal(s_crit_enters, s_crit_exits);
    assert_true(test_isr_tx_pending(s_dll_main()) != 0U);
}

/* SIO 切换丢弃 ISR TX 状态：清理必须与数据中断互斥、PHY 调用留在锁外，
 * 且被丢弃的暂存/在途应答可观测（TX BYTE 下否则就是一个 tx_done 永不
 * 调用的半帧）。 */
static void test_sio_switch_clears_isr_tx_state(void** state)
{
    (void) state;
    reset_ctx();

    /* 没有暂存/在途应答时，切换不计数。 */
    const uint32_t mode_before = s_mode_calls;
    assert_int_equal(iolink_dll_set_sio_mode(&s_ctx.main), 0);
    assert_int_equal(s_ctx.main.phy_mode, IOLINK_PHY_MODE_SIO);
    assert_int_equal(s_mode_calls, mode_before + 1U);
    assert_false(s_mode_in_critical);
    assert_int_equal(IOLINK_STAT_TOTAL(&s_ctx.main, b_isr_tx_dropped, isr_tx_dropped), 0U);

    /* 一条已暂存应答 + 一条在途帧（TX BYTE 的半帧状态）。 */
    test_set_isr_tx_pending(s_dll_main(), 1U);
    test_set_isr_tx_active(s_dll_main(), 1U);
    test_set_isr_tx_idx(s_dll_main(), 3U);
    test_set_pd_in_captured(s_dll_main(), 0U);

#if IOLINK_NEED_CRITICAL
    const uint32_t crit_before = s_crit_enters;
#endif
    assert_int_equal(iolink_dll_set_sio_mode(&s_ctx.main), 0);

    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
    assert_int_equal(test_isr_tx_active(s_dll_main()), 0U);
    assert_int_equal(test_isr_tx_idx(s_dll_main()), 0U);
    assert_int_equal(test_pd_in_captured(s_dll_main()), 0xFFU);
    assert_int_equal(IOLINK_STAT_TOTAL(&s_ctx.main, b_isr_tx_dropped, isr_tx_dropped), 1U);
#if IOLINK_NEED_CRITICAL
    assert_int_equal(s_crit_enters, crit_before + 1U);
#endif
    assert_int_equal(s_crit_enters, s_crit_exits);
    assert_false(s_mode_in_critical); /* PHY 调用留在临界区之外 */
}

/* 事件引擎的单写者判据必须真的绑定到 ISR 深度标志：删掉绑定后，ISR 内
 * 误写事件引擎将不再被拒绝，而其它用例都不会失败。 */
static void test_events_are_bound_to_the_isr_depth_flag(void** state)
{
    (void) state;
    reset_ctx();
#if IOLINK_FEATURE_EVENTS
    iolink_events_ctx_t* events = test_events_ctx(s_dll_main());
    assert_ptr_equal(events->isr_active, test_isr_in_isr_addr(s_dll_main()));

    iolink_event_trigger(events, 0x1800U, IOLINK_EVENT_TYPE_NOTIFICATION);
    const uint8_t count = events->count;
    assert_true(count > 0U);

    test_set_isr_in_isr(s_dll_main(), 1U);
    iolink_event_trigger(events, 0x1801U, IOLINK_EVENT_TYPE_NOTIFICATION);
    assert_int_equal(events->count, count);
    test_set_isr_in_isr(s_dll_main(), 0U);
#endif
}

/* ISR 取走暂存时若仍有帧在流式发送（主泵抢在检查之后发布，SMP 下可达），
 * 必须丢弃并计数，而不是从 0 重发、把在途帧从中间截断。
 * TX FRAME 没有逐字节流式状态，因此只在 TX BYTE 下成立。 */
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
static void test_isr_drops_a_staged_reply_while_a_frame_is_streaming(void** state)
{
    (void) state;
    uint8_t probe[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};
    reset_ctx();
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);

    make_frame(probe, sizeof(probe));
    feed_frame(probe, sizeof(probe));
    test_isr_pump(s_dll_main());
    assert_int_equal(test_isr_tx_active(s_dll_main()), 1U);

    const uint32_t dropped = IOLINK_STAT_TOTAL(&s_ctx.main, b_isr_tx_dropped, isr_tx_dropped);
    const uint32_t octets = s_octet_n;

    /* 白盒：模拟主泵在“检查 active”之后才发布暂存。 */
    test_set_stage_slot(s_dll_main(), 0U);
    test_set_stage_len(s_dll_main(), 1U);
    test_set_stage_has_cks(s_dll_main(), 0U);
    test_set_isr_tx_pending(s_dll_main(), 1U);

    test_isr_pump(s_dll_main());

    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
    assert_int_equal(IOLINK_STAT_TOTAL(&s_ctx.main, b_isr_tx_dropped, isr_tx_dropped),
                     dropped + 1U);
    /* 丢弃之后同一中断继续推进在途帧（边沿触发的 PHY 不保证再请求服务）。 */
    assert_int_equal(s_octet_n, octets + 1U);
    for (uint8_t i = 0U; (i < 8U) && (test_isr_tx_active(s_dll_main()) != 0U); i++) {
        test_isr_pump(s_dll_main());
    }
    assert_int_equal(test_isr_tx_active(s_dll_main()), 0U);
    assert_int_equal(s_frames_done, 1U);
}
#endif

/* 通信重启必须让未收齐的写请求退休，否则读路径与事件/DS 门控会永久停在
 * “写未完成”。这里固定的是 dll_process_body() 的消费点，而不只是函数本身。 */
static void test_isdu_restart_retires_an_unfinished_write(void** state)
{
    (void) state;
    reset_ctx();
    iolink_isdu_ctx_t* isdu = test_isdu_ctx(s_dll_main());
    const uint8_t first = 0x36U;
    iolink_isdu_od_write(isdu, IOLINK_FLOWCTRL_START, &first, 1U);
    assert_false(iolink_isdu_is_idle(isdu));

    test_set_isdu_restart_pending(s_dll_main(), 1U);
    iolink_dll_process(&s_ctx.main);

    assert_true(iolink_isdu_is_idle(isdu));
}

/* “ISR 在临界区入口抢占”的 cutpoint：把在途应答标志从 0 翻成 1。
 * busy 检查若在临界区内，检查会看到 1 并拒绝暂存；若被移到临界区外，
 * 检查先看到 0，随后发布覆盖在途帧。 */
static void tx_busy_cutpoint(void)
{
    test_set_isr_tx_active(s_dll_main(), 1U);
}

/* B11：dll_send() 的“ISR 正在发送”检查与暂存发布必须同属一个临界区。
 * 在临界区入口注入在途帧，检查在区内则拒绝，移到区外则接受。 */
static void test_tx_busy_check_and_publish_share_one_critical(void** state)
{
    (void) state;
#if IOLINK_NEED_CRITICAL
    uint8_t payload[1] = {0x5AU};

    reset_ctx();
    test_set_isr_tx_active(s_dll_main(), 0U);
    const uint32_t dropped = test_isr_tx_dropped(s_dll_main());
    const uint8_t slot_before = s_ctx.main.isr_tx_next;

    s_crit_enter_hook = tx_busy_cutpoint;
    dll_send(s_dll_main(), payload, sizeof(payload));

    /* 检查在临界区内：cutpoint 翻起的 active 被看到，暂存被拒绝。 */
    assert_int_equal(test_isr_tx_dropped(s_dll_main()), dropped + 1U);
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
    assert_int_equal(s_ctx.main.isr_tx_next, slot_before);
    assert_null(s_crit_enter_hook); /* cutpoint 确实在临界区内执行过 */
    assert_int_equal(s_crit_enters, s_crit_exits);
#else
    (void) state;
#endif
}

static uint32_t s_nested_calls;
static uint8_t s_nested_rx_before;
static uint8_t s_nested_rx_after;
static uint8_t s_nested_pending_after;
static uint8_t s_nested_in_isr_after;

static void nested_pump_hook(void)
{
    s_nested_calls++;
    s_nested_rx_before = (uint8_t) s_rx_calls;
    /* 模拟更高优先级的向量在帧中途调用泵。 */
    test_isr_pump(s_dll_main());
    s_nested_rx_after = (uint8_t) s_rx_calls;
    /* 只有外层调用可以做实际工作；嵌套调用必须只登记 pending。 */
    s_nested_pending_after = s_ctx.isr.isr_reentry_pending;
    s_nested_in_isr_after = test_isr_in_isr(s_dll_main());
}

/* B12：抢占式的泵调用必须真正让位于外层调用（置 pending 并立即返回），
 * 而不是重入单写者的 RX/TX 暂存状态；外层随后消费该 pending。 */
static void test_nested_pump_is_deferred(void** state)
{
    (void) state;
    /* OPERATE 下的 Type-0 page 读：由 ISR 即时应答。 */
    uint8_t frame[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};

    reset_ctx();
    make_frame(frame, sizeof(frame));
    feed_frame(frame, sizeof(frame));
    s_nested_calls = 0U;
    s_nested_rx_before = 0U;
    s_nested_rx_after = 0U;
    s_nested_pending_after = 0U;
    s_nested_in_isr_after = 0U;
    s_timer_start_hook = nested_pump_hook;

    test_isr_pump(s_dll_main());

    assert_int_equal(s_nested_calls, 1U);
    /* 嵌套入口没有运行泵：它只登记 pending，外层仍是 ISR 所有者。 */
    assert_int_equal(s_nested_pending_after, 1U);
    assert_int_equal(s_nested_in_isr_after, 1U);
    assert_int_equal(s_nested_rx_after, s_nested_rx_before);
    /* 外层返回前消费了 pending，最终状态干净。 */
    assert_int_equal(s_ctx.isr.isr_reentry_pending, 0U);
    assert_int_equal(test_isr_in_isr(s_dll_main()), 0U);
    /* 只有外层调用消费了该请求。 */
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    assert_int_equal(s_rx_calls, 1U);
#else
    assert_int_equal(s_rx_calls, 2U);
#endif
}

static iolink_dll_state_t s_states[8];
static uint8_t s_state_count;
static bool s_cb_in_isr;

static void state_cb(void* user, iolink_dll_state_t state)
{
    (void) user;
    s_cb_in_isr = (test_isr_in_isr(s_dll_main()) != 0U);
    if (s_state_count < (uint8_t) (sizeof(s_states) / sizeof(s_states[0]))) {
        s_states[s_state_count++] = state;
    }
}

/* 电平式通知：主窗口之前发生的两次 ISR 侧状态迁移
 * 会合并为当前状态，且回调绝不在
 * ISR 中运行。状态未变的第二次 flush 不会投递任何内容。 */
static void test_state_notification_is_level_based(void** state)
{
    (void) state;
    uint8_t probe[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};
    uint8_t operate[3] = {IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0, IOLINK_CMD_DEVICE_OPERATE};

    reset_ctx();
    s_ctx.main.state_cb = state_cb;
    s_ctx.main.state_cb_user = NULL;
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    s_state_count = 0U;
    s_cb_in_isr = false;

    /* 启动探测（T1）：STARTUP -> PREOPERATE，由 ISR 应答。 */
    make_frame(probe, sizeof(probe));
    feed_frame(probe, sizeof(probe));
    test_isr_pump(s_dll_main());
    while (test_isr_tx_active(s_dll_main()) != 0U) {
        test_isr_pump(s_dll_main());
    }
    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(s_state_count, 0U); /* 推迟到主窗口 */

    /* 0x99 DeviceOperate：PREOPERATE -> ESTAB_COM，发生在主泵运行之前。 */
    make_frame(operate, sizeof(operate));
    feed_frame(operate, sizeof(operate));
    test_isr_pump(s_dll_main());
    while (test_isr_tx_active(s_dll_main()) != 0U) {
        test_isr_pump(s_dll_main());
    }
    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_ESTAB_COM);
    assert_int_equal(s_state_count, 0U);

    iolink_dll_flush_state_callbacks(&s_ctx.main);

    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_ESTAB_COM);
    assert_false(s_cb_in_isr);

    /* 自上次投递以来没有状态变化：不会重复报告。 */
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
}

/* R01：通知是纯电平。两次交付之间经过 STARTUP 并离开时，只交付最终
 * 状态；应用最后收到的状态必须等于 b_state。 */
static void test_state_notification_merges_intermediate_states(void** state)
{
    (void) state;
    reset_ctx();
    s_ctx.main.state_cb = state_cb;
    s_ctx.main.state_cb_user = NULL;
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_OPERATE);
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_OPERATE;
    s_state_count = 0U;
    s_cb_in_isr = false;

    /* 模拟 ISR 在两次 flush 之间完成 OPERATE -> STARTUP -> PREOPERATE。 */
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_PREOPERATE);

    iolink_dll_flush_state_callbacks(&s_ctx.main);

    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_PREOPERATE);
    assert_false(s_cb_in_isr);
    assert_int_equal(s_ctx.main.last_notified_state, test_dll_state(s_dll_main()));
}

/* R01：STARTUP -> PREOPERATE -> STARTUP 的稳态最终一致。 */
static void test_state_notification_reaches_final_state(void** state)
{
    (void) state;
    reset_ctx();
    s_ctx.main.state_cb = state_cb;
    s_ctx.main.state_cb_user = NULL;
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_STARTUP;
    s_state_count = 0U;

    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_PREOPERATE);
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_PREOPERATE);

    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 2U);
    assert_int_equal(s_states[1], IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(s_ctx.main.last_notified_state, test_dll_state(s_dll_main()));

    /* 没有新迁移：不重复交付。 */
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 2U);
}

static iolink_dll_state_t s_cb_next_state;
static void migrating_state_cb(void* user, iolink_dll_state_t state)
{
    (void) user;
    if (s_state_count < (uint8_t) (sizeof(s_states) / sizeof(s_states[0]))) {
        s_states[s_state_count++] = state;
    }
    if (s_cb_next_state != IOLINK_DLL_STATE_COUNT) {
        const iolink_dll_state_t next = s_cb_next_state;
        s_cb_next_state = IOLINK_DLL_STATE_COUNT;
        test_dll_set_state(s_dll_main(), next);
    }
}

/* R01：回调期间发生的迁移不在同一轮内强行补齐；下一次 flush/process
 * 后仍必须收敛到 b_state。 */
static void test_state_notification_migration_during_callback(void** state)
{
    (void) state;
    reset_ctx();
    s_ctx.main.state_cb = migrating_state_cb;
    s_ctx.main.state_cb_user = NULL;
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_STARTUP;
    s_state_count = 0U;
    s_cb_next_state = IOLINK_DLL_STATE_PREOPERATE;

    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_ESTAB_COM);
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_ESTAB_COM);
    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_PREOPERATE);

    /* 下一轮：交付回调期间完成的迁移。 */
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 2U);
    assert_int_equal(s_states[1], IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(s_ctx.main.last_notified_state, test_dll_state(s_dll_main()));
}

/* R01：未绑定回调期间发生的迁移不留在 last_notified_state；晚绑定后的
 * 第一次 flush 交付当前状态。 */
static void test_state_notification_late_binding_delivers_current(void** state)
{
    (void) state;
    reset_ctx();
    s_ctx.main.state_cb = NULL;
    s_ctx.main.state_cb_user = NULL;
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_STARTUP;
    s_state_count = 0U;

    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_OPERATE);
    iolink_dll_flush_state_callbacks(&s_ctx.main); /* 无回调：不交付 */
    assert_int_equal(s_state_count, 0U);

    s_ctx.main.state_cb = state_cb;
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(s_ctx.main.last_notified_state, test_dll_state(s_dll_main()));
}

/* T11/T12：ISR 单独完成 OPERATE -> STARTUP -> PREOPERATE 时，主泵的 flush
 * 必须先交付 STARTUP，再交付当前 PREOPERATE；两次 flush 之间重复的 STARTUP
 * 不能因为最终状态相同而被吞掉。 */
static void test_isr_startup_indication_precedes_current_state(void** state)
{
    (void) state;
    reset_ctx();
    s_ctx.main.state_cb = state_cb;
    s_ctx.main.state_cb_user = NULL;
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_OPERATE;
    s_state_count = 0U;
    s_cb_in_isr = false;

    /* ISR 单独完成两次迁移，不更新 main_seen_state。 */
    test_isr_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    test_isr_set_state(s_dll_main(), IOLINK_DLL_STATE_PREOPERATE);
    iolink_dll_flush_state_callbacks(&s_ctx.main);

    assert_int_equal(s_state_count, 2U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(s_states[1], IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(s_ctx.main.last_notified_state, IOLINK_DLL_STATE_PREOPERATE);
    assert_false(s_cb_in_isr);

    /* 下一轮再次由 ISR 进入 STARTUP 并离开：新的指示必须再次交付。 */
    s_state_count = 0U;
    test_isr_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_STARTUP);

    s_state_count = 0U;
    test_isr_set_state(s_dll_main(), IOLINK_DLL_STATE_PREOPERATE);
    iolink_dll_flush_state_callbacks(&s_ctx.main);
    assert_int_equal(s_state_count, 1U);
    assert_int_equal(s_states[0], IOLINK_DLL_STATE_PREOPERATE);
}

#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
/* 繁忙的 PHY（前一应答仍在线路上）不得吞掉该帧：
 * 即时应答被放弃，由主泵在下一个窗口暂存它。 */
static void test_busy_tx_frame_keeps_frame_for_main(void** state)
{
    (void) state;
    /* Type-2_1 过程数据写：MC + CKT + PD-out + OD。 */
    uint8_t frame[4] = {IOLINK_MC_CHANNEL_PROCESS, (uint8_t) IOLINK_MSEQ_TYPE_2, 0xAAU, 0x55U};

    reset_ctx();
    test_set_m_seq_type(s_dll_main(), IOLINK_M_SEQ_TYPE_2_1);
    test_set_od_width(s_dll_main(), 1U);
    test_set_pd_out_len(s_dll_main(), 1U);
    test_set_pd_in_len(s_dll_main(), 1U);
    /* 计划表按配置发布：改了 PD/OD 宽度后必须重发，否则请求长度
     * 与计划里的 req_len 不一致，帧会按"计划未命中"丢弃。 */
    iolink_dll_publish_reply_plans(&s_ctx.main);
    make_frame(frame, sizeof(frame));
    feed_frame(frame, sizeof(frame));

    s_tx_rc = -1; /* 线路繁忙 */
    test_isr_pump(s_dll_main());

    assert_int_equal(s_tx_calls, 1);
    /* 应答失败（线路繁忙），因此该记录携带 eager = 0，
     * 由主泵拥有该帧。 */
    assert_int_equal(iolink_ring_count(test_in_frame_ring(s_dll_main())), 1U);
    const iolink_frame_rec_t* rec =
        (const iolink_frame_rec_t*) iolink_ring_peek(test_in_frame_ring(s_dll_main()));
    assert_non_null(rec);
    assert_int_equal(rec->eager, 0U);

    s_tx_rc = 0;
    iolink_dll_process(&s_ctx.main);
    assert_true(s_service_calls > 0U);
    assert_true(test_isr_tx_pending(s_dll_main()) != 0U);

    /* 下一次 ISR pass 会发送已暂存的应答。 */
    test_isr_pump(s_dll_main());
    assert_int_equal(s_tx_calls, 2);
}
#endif

#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
/* 排空 ISR 正在流式发送的应答；测试 PHY 在流式期间保持 int_active。 */
static void drain_isr_stream(void)
{
    for (uint8_t i = 0U; (i < 16U) && (test_isr_tx_active(s_dll_main()) != 0U); i++) {
        test_isr_pump(s_dll_main());
    }
    assert_int_equal(test_isr_tx_active(s_dll_main()), 0U);
}

/* 主泵暂存的 {槽位, 长度, CKS 标志} 只在 ISR 取走时一次性搬进流式状态：
 * 取走之后主泵改写暂存元数据（例如为下一帧暂存）不得改变在途帧的
 * 长度，也不得凭空追加或跳过 CKS。 */
static void test_staged_reply_keeps_own_length_and_cks(void** state)
{
    (void) state;
    /* STARTUP 的 MasterCommand 页写按 DEFER 计划交给主泵应答。 */
    uint8_t frame[3] = {(uint8_t) IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0,
                        IOLINK_CMD_DEVICE_PREOPERATE};

    reset_ctx();
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);
    make_frame(frame, sizeof(frame));
    feed_frame(frame, sizeof(frame));

    test_isr_pump(s_dll_main());
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);

    /* 主泵生成应答（载荷自带 CKS）并暂存。 */
    iolink_dll_process(&s_ctx.main);
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 1U);
    assert_int_equal(test_stage_len(s_dll_main()), 1U);
    assert_int_equal(test_stage_has_cks(s_dll_main()), 0U);
    const uint8_t staged = test_tx_payload(s_dll_main(), test_stage_slot(s_dll_main()))[0];

    /* ISR 取走暂存并发出第一个八位组。 */
    test_isr_pump(s_dll_main());
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
    assert_int_equal(test_isr_tx_active(s_dll_main()), 1U);
    assert_int_equal(s_octet_n, 1U);
    assert_int_equal(s_octets[0], staged);

    /* 模拟主泵为下一帧改写暂存元数据：在途帧只读 ISR 自己的副本。 */
    test_set_stage_len(s_dll_main(), 3U);
    test_set_stage_has_cks(s_dll_main(), 1U);
    test_set_stage_slot(s_dll_main(), IOLINK_TX_ISR_SLOT);

    drain_isr_stream();

    assert_int_equal(s_octet_n, 1U);
    assert_int_equal(s_octets[0], staged);
    assert_int_equal(s_frames_done, 1U);
}

/* b_isr_tx_active 期间 dll_send() 必须拒绝暂存并计数：接受它会改写
 * 流式长度/CKS，使在途帧提前 tx_done（丢掉 CKS、提前释放 PD-in 租约）。 */
static void test_staging_rejected_while_reply_streaming(void** state)
{
    (void) state;
    uint8_t deferred[3] = {(uint8_t) IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0,
                           IOLINK_CMD_DEVICE_PREOPERATE};
    /* OPERATE/STARTUP 的 Type-0 页读：ISR 应答 OD + CKS 两个八位组。 */
    uint8_t probe[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};

    reset_ctx();
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_STARTUP);

    /* 只有主泵处理的帧先入邮箱。 */
    make_frame(deferred, sizeof(deferred));
    feed_frame(deferred, sizeof(deferred));
    test_isr_pump(s_dll_main());
    assert_int_equal(iolink_ring_count(test_in_frame_ring(s_dll_main())), 1U);

    /* ISR 自己的计划应答开始流式发送（第一个八位组已发出）。 */
    make_frame(probe, sizeof(probe));
    feed_frame(probe, sizeof(probe));
    test_isr_pump(s_dll_main());
    assert_int_equal(test_isr_tx_active(s_dll_main()), 1U);
    assert_int_equal(s_octet_n, 1U);

    /* 主泵此刻消费页写并调用 dll_send()：暂存被拒绝并计数。 */
    const uint32_t dropped_before = test_isr_tx_dropped(s_dll_main());
    const uint8_t next_before = s_ctx.main.isr_tx_next;
    iolink_dll_process(&s_ctx.main);
    assert_int_equal(test_isr_tx_dropped(s_dll_main()), dropped_before + 1U);
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
    /* 被拒的暂存不得推进主上下文槽位：否则下一次被拒会转回在途槽。 */
    assert_int_equal(s_ctx.main.isr_tx_next, next_before);

    /* 在途帧仍按自己的长度和 CKS 完成，没有被截断成新暂存应答。 */
    drain_isr_stream();
    assert_int_equal(s_octet_n, 2U);
    assert_int_equal(s_frames_done, 1U);
    assert_int_equal(test_isr_tx_pending(s_dll_main()), 0U);
}
#endif /* IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE */

#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE
/* Timer A 入口复位 RX 组装状态：两个字段必须作为一个相位清掉，
 * 不能被数据中断在中间重新播种半帧。 */
static void test_rx_timeout_resets_assembly_in_one_phase(void** state)
{
    (void) state;
    reset_ctx();
    /* 半帧：两个头部字节已累积，期望长度已知。 */
    s_ctx.isr.isr_rx_cnt = 2U;
    s_ctx.isr.isr_rx_expect = 3U;
#if IOLINK_NEED_CRITICAL
    const uint32_t crit_before = s_crit_enters;
#endif

    test_isr_rx_timeout(s_dll_main());

    assert_int_equal(s_ctx.isr.isr_rx_cnt, 0U);
    assert_int_equal(s_ctx.isr.isr_rx_expect, 0U);
#if IOLINK_NEED_CRITICAL
    assert_int_equal(s_crit_enters, crit_before + 1U);
#endif
    assert_int_equal(s_crit_enters, s_crit_exits);
}
#endif /* IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE */

/* ISR 内的 STARTUP 迁移不得写事件引擎：它只登记复位请求，并且在那一帧上
 * 事件标志/事件存储器已经报告“无事件”；主泵在投递状态回调之前应用复位。 */
static bool s_cb_saw_applied_reset;

static void reset_order_cb(void* user, iolink_dll_state_t state)
{
    (void) user;
    (void) state;
    const iolink_events_ctx_t* events = test_events_ctx(s_dll_main());
    s_cb_saw_applied_reset = (events->reset_req == events->reset_applied) && (events->count == 0U);
}

static void test_isr_startup_defers_event_reset_to_main(void** state)
{
    (void) state;
    uint8_t frame[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};
    iolink_events_ctx_t* events = test_events_ctx(s_dll_main());

    reset_ctx();
    /* Type-1/2 配置才有 Tables 57/67 的 OPERATE 复位行；Type-0 配置的
       OPERATE 与 ESTAB 共享切片，页读按普通读取应答。 */
    test_set_m_seq_type(s_dll_main(), IOLINK_M_SEQ_TYPE_2_1);
    test_set_od_width(s_dll_main(), 1U);
    test_set_pd_out_len(s_dll_main(), 1U);
    test_set_pd_in_len(s_dll_main(), 1U);
    iolink_dll_publish_reply_plans(&s_ctx.main);
    iolink_event_trigger(events, 0x1000U, IOLINK_EVENT_TYPE_ERROR);
    assert_true(iolink_events_flag(events));
    assert_int_equal(iolink_events_memory_read(events, 0x00U), 0x81U);

    /* 应用已看到 OPERATE，因此 ISR 侧进入 STARTUP 是一个新边沿。 */
    s_ctx.main.state_cb = reset_order_cb;
    s_ctx.main.state_cb_user = NULL;
    s_ctx.main.last_notified_state = IOLINK_DLL_STATE_OPERATE;
    s_cb_saw_applied_reset = false;

    /* OPERATE 中的 Type-0 页读：ISR 复位到 STARTUP，不应答。 */
    make_frame(frame, sizeof(frame));
    feed_frame(frame, sizeof(frame));
    test_isr_pump(s_dll_main());
    while (test_isr_tx_active(s_dll_main()) != 0U) {
        test_isr_pump(s_dll_main());
    }

    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_STARTUP);
    /* ISR 只登记了请求：事件引擎的其余状态仍等主泵处置。 */
    assert_int_not_equal(events->reset_req, events->reset_applied);
    assert_int_equal(events->count, 1U);
    assert_false(iolink_events_flag(events));
    assert_int_equal(iolink_events_memory_read(events, 0x00U), 0x00U);

    /* 主泵消费：复位先被应用，再投递 STARTUP。 */
    iolink_dll_process(&s_ctx.main);

    assert_int_equal(events->reset_req, events->reset_applied);
    assert_int_equal(events->count, 0U);
    assert_int_equal(events->pending_count, 0U);
    assert_false(iolink_events_flag(events));
    assert_int_equal(iolink_events_memory_read(events, 0x00U), 0x00U);
    assert_true(s_cb_saw_applied_reset);
}

/** @brief 按数据 ISR 的方式发布一条带状态序号快照的邮箱记录。 */
static void publish_frame_record(iolink_dll_main_t* main, const uint8_t* frame, uint8_t len,
                                 uint16_t state_seq, uint8_t eager)
{
    iolink_frame_rec_t* rec = (iolink_frame_rec_t*) iolink_ring_claim(test_in_frame_ring(main));
    assert_non_null(rec);
    rec->len = len;
    rec->eager = eager;
    rec->state_seq = state_seq;
    (void) memcpy(rec->data, frame, len);
    iolink_ring_publish(test_in_frame_ring(main));
}

/* R02：入队后 ISR 已推进状态时，旧邮箱帧只能保留非状态副作用，
 * 不得把链路写回入队时的目标状态。 */
static void test_stale_mailbox_frame_cannot_rewind_state(void** state)
{
    (void) state;
    uint8_t frame[3] = {IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0, IOLINK_CMD_DEVICE_PREOPERATE};

    reset_ctx();
    make_frame(frame, sizeof(frame));
    test_dll_set_state(s_dll_main(), IOLINK_DLL_STATE_ESTAB_COM);
    /* 该帧入队于序号 6；当前已前进到 7（模拟 ISR 后续迁移）。 */
    test_set_state_seq(s_dll_main(), 7U);
    publish_frame_record(s_dll_main(), frame, sizeof(frame), 6U, 1U);

    iolink_dll_process(&s_ctx.main);

    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_ESTAB_COM);
    assert_int_equal(test_state_seq(s_dll_main()), 7U);
    /* 非状态副作用仍执行：旧帧仍然清除 T_FBD 的待处理请求。 */
    assert_int_equal(test_fallback_clear_request(s_dll_main()), 1U);
}

/* R02（单帧处理期间再迁移）：序号检查必须在状态提交的临界区内完成。
 * 用临界区入口 cutpoint 模拟 ISR 在“检查之后、写入之前”完成更新迁移，
 * 旧帧不得把链路写回它入队时的目标状态。 */
static void test_stale_frame_rechecks_seq_inside_commit(void** state)
{
    (void) state;
    iolink_dll_main_t* dll = s_dll_main();

    reset_ctx();
    test_dll_set_state(dll, IOLINK_DLL_STATE_ESTAB_COM);
    const uint16_t enqueue_seq = test_state_seq(dll);

    /* 模拟已消费的邮箱帧：入队序号等于当前值。 */
    dll->frame_state_seq = enqueue_seq;
    dll->frame_state_active = true;

    /* 检查通过后、提交进入临界区时 ISR 迁移到 PREOPERATE。 */
    s_stale_isr_state = IOLINK_DLL_STATE_PREOPERATE;
    s_crit_enter_hook = stale_migration_hook;

    assert_true(dll_apply_master_command_main(dll, IOLINK_CMD_DEVICE_OPERATE));

    assert_null(s_crit_enter_hook); /* cutpoint 已消费 */
    assert_int_equal(test_dll_state(dll), IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(test_state_seq(dll), (uint16_t) (enqueue_seq + 1U));
    dll->frame_state_active = false;
}

/* Back-to-box 的停止判定：旧邮箱帧被 ISR 的更新迁移取代时，状态没有提交为
 * COMM_DISABLED，因此不得把 PHY 切到 INACTIVE，也不得丢掉 pending。 */
static void test_stale_back_to_box_frame_keeps_phy_active(void** state)
{
    (void) state;
    iolink_dll_main_t* dll = s_dll_main();

    reset_ctx();
    dll->back_to_box_pending = true;
    dll->back_to_box_cycles = 3U;
    dll->frame_state_active = true;
    dll->frame_state_seq = (uint16_t) (test_state_seq(dll) + 1U); /* 序号不符 */
    const uint32_t mode_before = s_mode_calls;

    assert_true(dll_frame_drop_if_stopped(dll));
    assert_int_equal(test_dll_state(dll), IOLINK_DLL_STATE_OPERATE);
    assert_true(dll->back_to_box_pending);
    assert_int_equal(s_mode_calls, mode_before);

    /* 序号对齐后同一判定真正提交 COMM_DISABLED 并禁用 PHY。 */
    dll->frame_state_seq = test_state_seq(dll);
    assert_true(dll_frame_drop_if_stopped(dll));
    assert_int_equal(test_dll_state(dll), IOLINK_DLL_STATE_COMM_DISABLED);
    assert_false(dll->back_to_box_pending);
    assert_int_equal(s_mode_calls, mode_before + 1U);
    dll->frame_state_active = false;
}

/* OPERATE 中的 Type-0 页读复位请求落在旧邮箱帧上时，状态写入被序号拒绝，
 * 但请求本身不得被静默丢弃：组帧错误仍在计数，事件复位与 ISDU 重启语义保留。 */
static void test_stale_operate_page_reset_preserves_request(void** state)
{
    (void) state;
    uint8_t frame[2] = {(uint8_t) (IOLINK_MC_RW_MASK | IOLINK_MC_CHANNEL_PAGE | 0x02U), 0x00U};
    iolink_dll_main_t* dll = s_dll_main();

    reset_ctx();
    test_set_m_seq_type(dll, IOLINK_M_SEQ_TYPE_2_1);
    test_dll_set_state(dll, IOLINK_DLL_STATE_OPERATE);
    make_frame(frame, sizeof(frame));
    const uint32_t framing_before = test_framing_errors(dll);
    test_set_isdu_restart_pending(dll, 0U);

    /* 帧入队于 6，当前序号已前进到 7（模拟 ISR 后续迁移）。 */
    test_set_state_seq(dll, 7U);
    publish_frame_record(dll, frame, sizeof(frame), 6U, 1U);

    iolink_dll_process(&s_ctx.main);

    assert_int_equal(test_dll_state(dll), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(test_state_seq(dll), 7U);
    assert_int_equal(test_framing_errors(dll), framing_before + 1U);
    assert_int_equal(test_isdu_restart_pending(dll), 1U);
}

/* R14：连续两个 0x97 必须各计一次协议错误，而不是合并成一个请求。 */
static void test_two_device_startup_requests_count_twice(void** state)
{
    (void) state;
    uint8_t frame[3] = {IOLINK_MC_CHANNEL_PAGE, IOLINK_MSEQ_TYPE_0, IOLINK_CMD_DEVICE_STARTUP};

    reset_ctx();
    make_frame(frame, sizeof(frame));

    for (uint8_t i = 0U; i < 2U; i++) {
        feed_frame(frame, sizeof(frame));
        test_isr_pump(s_dll_main());
        while (test_isr_tx_active(s_dll_main()) != 0U) {
            test_isr_pump(s_dll_main());
        }
    }
    assert_int_equal(test_isr_device_startup_requested(s_dll_main()), 2U);

    const uint32_t invalid_before = s_ctx.main.invalid_frames;
    iolink_dll_process(&s_ctx.main);

    assert_int_equal(s_ctx.main.invalid_frames, invalid_before + 2U);
    assert_int_equal(test_isr_device_startup_requested(s_dll_main()), 0U);
    assert_int_equal(test_dll_state(s_dll_main()), IOLINK_DLL_STATE_STARTUP);
}

/* R11：初始化后的第一代 PD 发布必须是 valid=false，直到应用真正发布。 */
static void test_init_publishes_invalid_pd(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;

    (void) memset(&ctx, 0, sizeof(ctx));
    const iolink_clock_t clock = {.time_us = atomicity_time_us, .self_ref = &s_no_instance_cell};
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &s_phy, &clock), IOLINK_DLL_INIT_OK);

    assert_false(test_pd_valid(&ctx.main));
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_reply_staging_pokes_phy_outside_critical),
        cmocka_unit_test(test_sio_switch_clears_isr_tx_state),
        cmocka_unit_test(test_tx_busy_check_and_publish_share_one_critical),
        cmocka_unit_test(test_nested_pump_is_deferred),
        cmocka_unit_test(test_events_are_bound_to_the_isr_depth_flag),
        cmocka_unit_test(test_isdu_restart_retires_an_unfinished_write),
        cmocka_unit_test(test_state_notification_is_level_based),
        cmocka_unit_test(test_state_notification_merges_intermediate_states),
        cmocka_unit_test(test_state_notification_reaches_final_state),
        cmocka_unit_test(test_state_notification_migration_during_callback),
        cmocka_unit_test(test_state_notification_late_binding_delivers_current),
        cmocka_unit_test(test_isr_startup_indication_precedes_current_state),
        cmocka_unit_test(test_stale_mailbox_frame_cannot_rewind_state),
        cmocka_unit_test(test_stale_frame_rechecks_seq_inside_commit),
        cmocka_unit_test(test_stale_back_to_box_frame_keeps_phy_active),
        cmocka_unit_test(test_stale_operate_page_reset_preserves_request),
        cmocka_unit_test(test_two_device_startup_requests_count_twice),
        cmocka_unit_test(test_init_publishes_invalid_pd),
        cmocka_unit_test(test_isr_startup_defers_event_reset_to_main),
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
        cmocka_unit_test(test_busy_tx_frame_keeps_frame_for_main),
#else
        cmocka_unit_test(test_staged_reply_keeps_own_length_and_cks),
        cmocka_unit_test(test_staging_rejected_while_reply_streaming),
        cmocka_unit_test(test_isr_drops_a_staged_reply_while_a_frame_is_streaming),
#endif
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE
        cmocka_unit_test(test_rx_timeout_resets_assembly_in_one_phase),
#endif
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
