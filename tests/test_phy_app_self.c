/* SPDX-License-Identifier: GPL-3.0-or-later */

/**
 * @file test_phy_app_self.c
 * @brief PHY 回调收到的应用实例：库边界上的双实例交错验证。
 *
 * 两个长期有效的应用实例共用同一张 PHY vtable（vtable 没有上下文）。每个
 * 实例按"应用组合对象"定义：`iolink_app` 是首成员，协议状态后面跟它自己的
 * 收发队列。每次真实库操作前测试侧设置期望实例，钩子里的归属检查要求 self
 * 精确等于该实例；传错实例、传 NULL 或回调之间漂移到另一个实例都会让测试
 * 明确失败，不会靠直接调用驱动来"证明"，也不会对非法指针写入。
 *
 * 覆盖的是库实际执行的路径与上下文，而不是 typed driver 调用本身：
 *  - `iolink_device_init()`：PHY `init` 与 DLL 绑定后的初始 `set_mode`；
 *  - 主泵：SIO 唤醒检测 `detect_wakeup` → `set_mode(SDCI)`，以及 `get_faults`
 *    的电平采样；
 *  - 数据 ISR 入口：`int_active`、`rx_octet`/`rx_frame`、`tx_octet`/`tx_frame`、
 *    `tx_done`/`tx_busy`、`request_service`、`response_timer_start/stop`、
 *    `stack_timer_start`。
 *
 * 实例单元在初始化之后不再修改（冻结契约）：交错只发生在两个独立的、各自
 * 长期有效的实例之间。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

#include <cmocka.h>

#include "iolinki/device.h"
#include "iolinki/iolink.h"
#include "iolinki/port.h"
#include "iolinki/protocol.h"
#include "crc_oracle.h"
#include "dll_access.h"

#define RX_MAX 16U
#define TX_MAX 16U

/* 库把这个类型当前置声明，应用自己定义内容。 */
struct iolink_app
{
    uint32_t tag;
};

typedef enum
{
    HOOK_INIT = 0,
    HOOK_SET_MODE,
    HOOK_SET_CQ,
    HOOK_RX,
    HOOK_TX,
    HOOK_TX_DONE,
    HOOK_TX_BUSY,
    HOOK_INT_ACTIVE,
    HOOK_REQUEST_SERVICE,
    HOOK_RSP_TIMER_START,
    HOOK_RSP_TIMER_STOP,
    HOOK_STACK_TIMER,
    HOOK_DETECT_WAKEUP,
    HOOK_GET_FAULTS,
    HOOK_COUNT
} hook_id_t;

typedef struct
{
    struct iolink_app app; /* 首成员：库拿到的实例就是本对象地址 */

    iolink_device_ctx_t device;
    iolink_device_config_t config;
    iolink_device_app_t app_trait;
    iolink_stack_config_t stack;
    uint32_t tag;

    uint64_t now_us;
    uint8_t rx[RX_MAX];
    size_t rx_n;
    size_t rx_i;
    uint8_t chk_pending;
    uint8_t tx[TX_MAX];
    size_t tx_n;
    uint8_t tx_active;
    uint8_t busy;
    uint8_t wakeup;
    uint8_t faults;

    unsigned hits[HOOK_COUNT];
} phy_app_t;

IOLINK_STATIC_ASSERT(offsetof(phy_app_t, app) == 0U, "application instance must lead the object");

static phy_app_t g_apps[2];
static unsigned g_bad_self;

/* 当前这次库操作所期望的实例：测试侧在执行每个真实库调用之前显式设置。
 * app_of 不只检查"属于 A 或 B 之一"，而是精确检查等于本次 expected。 */
static phy_app_t* g_expected;

static void set_expected(phy_app_t* app)
{
    g_expected = app;
}

static phy_app_t* app_of(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = (phy_app_t*) (void*) self;
    if (app != g_expected) {
        /* 非法指针（含 NULL）只让测试明确失败，绝不对它解引用写入。 */
        g_bad_self++;
        fail_msg("PHY callback got unexpected self pointer (expected %p, got %p)",
                 (void*) g_expected, (void*) self);
        return NULL;
    }
    return app;
}

static void hit(iolink_app_t* IOLINK_NULLABLE self, hook_id_t id)
{
    phy_app_t* app = app_of(self);
    if (app != NULL) {
        app->hits[id]++;
    }
}

/* --- 库调用的 PHY 钩子 ---------------------------------------------------- */

static int phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    hit(self, HOOK_INIT);
    return 0;
}

static void phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) mode;
    hit(self, HOOK_SET_MODE);
}

static void phy_set_cq(iolink_app_t* IOLINK_NULLABLE self, uint8_t state)
{
    (void) state;
    hit(self, HOOK_SET_CQ);
}

#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
static const uint8_t* phy_rx_frame(iolink_app_t* IOLINK_NULLABLE self, uint8_t* status,
                                   uint8_t* len)
{
    phy_app_t* app = app_of(self);
    *status = 0U;
    *len = 0U;
    if ((app == NULL) || (app->rx_n == 0U)) {
        return NULL;
    }
    app->hits[HOOK_RX]++;
    *len = (uint8_t) app->rx_n;
    *status = (uint8_t) (IOLINK_PHY_STATUS_DATA_READY | IOLINK_PHY_STATUS_CHK);
    app->rx_n = 0U;
    return app->rx;
}
#else
static int phy_rx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data, uint8_t* status)
{
    phy_app_t* app = app_of(self);
    *status = 0U;
    if (app == NULL) {
        return 0;
    }
    app->hits[HOOK_RX]++;
    if (app->rx_i < app->rx_n) {
        *data = app->rx[app->rx_i++];
        *status = IOLINK_PHY_STATUS_DATA_READY;
        return 1;
    }
    if (app->chk_pending != 0U) {
        app->chk_pending = 0U;
        *status = IOLINK_PHY_STATUS_CHK;
    }
    return 0;
}
#endif

#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
static int phy_tx_frame(iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data, size_t len)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return -1;
    }
    app->hits[HOOK_TX]++;
    if (len > sizeof(app->tx)) {
        return -1;
    }
    (void) memcpy(app->tx, data, len);
    app->tx_n = len;
    return 0;
}

static uint8_t phy_tx_busy(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return 0U;
    }
    app->hits[HOOK_TX_BUSY]++;
    return app->busy;
}
#else
static int phy_tx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t data)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return -1;
    }
    app->hits[HOOK_TX]++;
    if (app->tx_n < sizeof(app->tx)) {
        app->tx[app->tx_n++] = data;
    }
    app->tx_active = 1U;
    return 0;
}

static void phy_tx_done(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app != NULL) {
        app->hits[HOOK_TX_DONE]++;
        app->tx_active = 0U;
    }
}
#endif

static uint8_t phy_int_active(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return 0U;
    }
    app->hits[HOOK_INT_ACTIVE]++;
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    return (app->rx_n != 0U) ? 1U : 0U;
#else
    if ((app->rx_i < app->rx_n) || (app->chk_pending != 0U)) {
        return 1U;
    }
    return app->tx_active;
#endif
}

static void phy_request_service(iolink_app_t* IOLINK_NULLABLE self)
{
    hit(self, HOOK_REQUEST_SERVICE);
}

static void phy_rsp_timer_start(iolink_app_t* IOLINK_NULLABLE self)
{
    hit(self, HOOK_RSP_TIMER_START);
}

static void phy_rsp_timer_stop(iolink_app_t* IOLINK_NULLABLE self)
{
    hit(self, HOOK_RSP_TIMER_STOP);
}

static void phy_stack_timer(iolink_app_t* IOLINK_NULLABLE self)
{
    hit(self, HOOK_STACK_TIMER);
}

static int phy_detect_wakeup(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return 0;
    }
    app->hits[HOOK_DETECT_WAKEUP]++;
    const uint8_t seen = app->wakeup;
    app->wakeup = 0U;
    return seen;
}

static uint8_t phy_get_faults(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return 0U;
    }
    app->hits[HOOK_GET_FAULTS]++;
    return app->faults;
}

static const iolink_phy_api_t g_phy = {
    .init = phy_init,
    .set_mode = phy_set_mode,
    .set_cq_line = phy_set_cq,
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_FRAME
    .rx_frame = phy_rx_frame,
#else
    .rx_octet = phy_rx_octet,
#endif
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    .tx_frame = phy_tx_frame,
    .tx_busy = phy_tx_busy,
#else
    .tx_octet = phy_tx_octet,
    .tx_done = phy_tx_done,
#endif
    .int_active = phy_int_active,
    .request_service = phy_request_service,
    .response_timer_start = phy_rsp_timer_start,
    .response_timer_stop = phy_rsp_timer_stop,
    .stack_timer_start = phy_stack_timer,
    .detect_wakeup = phy_detect_wakeup,
    .get_faults = phy_get_faults,
};

/* --- 测试环境 ------------------------------------------------------------- */

iolink_critical_state_t iolink_critical_enter(void)
{
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}

static const iolink_device_info_t g_identity = {
    .vendor_name = "self",
    .product_name = "self",
    .product_id = "self",
    .serial_number = "1",
    .hardware_revision = "1",
    .firmware_revision = "1",
    .vendor_id = 1234U,
    .device_id = 5678U,
    .min_cycle_time = 10U,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

static uint64_t app_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    phy_app_t* app = app_of(self);
    if (app == NULL) {
        return 0U;
    }
    app->now_us += 100U;
    return app->now_us;
}

static unsigned hits_of(const phy_app_t* app, hook_id_t id)
{
    return app->hits[id];
}

typedef struct
{
    unsigned hits[HOOK_COUNT];
} hits_snapshot_t;

static hits_snapshot_t snapshot_hits(const phy_app_t* app)
{
    hits_snapshot_t snap;
    (void) memcpy(snap.hits, app->hits, sizeof(snap.hits));
    return snap;
}

static void assert_hits_unchanged(const phy_app_t* app, const hits_snapshot_t* snap,
                                  const char* where)
{
    for (unsigned id = 0U; id < HOOK_COUNT; id++) {
        if (app->hits[id] != snap->hits[id]) {
            fail_msg("%s: unrelated instance hook %u changed %u -> %u", where, id, snap->hits[id],
                     app->hits[id]);
        }
    }
}

static void reset_apps(void)
{
    (void) memset(g_apps, 0, sizeof(g_apps));
    g_bad_self = 0U;
    g_expected = NULL;
    for (size_t i = 0U; i < 2U; i++) {
        g_apps[i].tag = (uint32_t) (0xA0U + i);
        g_apps[i].now_us = 1000000U;
        g_apps[i].config.phy = &g_phy;
        g_apps[i].config.stack = &g_apps[i].stack;
        g_apps[i].config.app = &g_apps[i].app_trait;
        g_apps[i].config.device_info = &g_identity;
        g_apps[i].config.log_level = IOLINK_LOG_LEVEL_SILENT;
        g_apps[i].app_trait.self = (iolink_app_t*) &g_apps[i];
        g_apps[i].app_trait.time_us = app_time_us;
        g_apps[i].stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
        g_apps[i].stack.od_width = 1U;
        g_apps[i].stack.pd_in_len = 0U;
        g_apps[i].stack.pd_out_len = 0U;
    }
}

static void init_both(void)
{
    set_expected(&g_apps[0]);
    assert_int_equal(iolink_device_init(&g_apps[0].device, &g_apps[0].config),
                     IOLINK_DEVICE_INIT_OK);
    set_expected(&g_apps[1]);
    assert_int_equal(iolink_device_init(&g_apps[1].device, &g_apps[1].config),
                     IOLINK_DEVICE_INIT_OK);
}

/** 一次被授权的主泵通过。
 *
 * 本夹具按真实端口接线提供了 `stack_timer_start`（Timer B），因此设备的
 * `device_service_window_ready()` 要求先有该节拍授权；未授权时
 * `iolink_device_process()` 按契约直接返回，根本不进泵体。这里用库自己的
 * 节拍入口授权，然后跑一次主泵，模拟端口的 Timer B 中断 + 任务唤醒。
 */
static uint32_t pump_once(phy_app_t* app)
{
    set_expected(app);
    iolink_dll_on_stack_tick(test_dll_main_shared(test_dll(&app->device)));
    set_expected(app);
    return iolink_device_process(&app->device);
}

/** 把一帧主站请求交给实例的接收侧。 */
static void feed(phy_app_t* app, const uint8_t* frame, size_t len)
{
    assert_true(len <= RX_MAX);
    (void) memcpy(app->rx, frame, len);
    app->rx_n = len;
    app->rx_i = 0U;
#if IOLINK_ISR_RX_MODE != IOLINK_ISR_RX_FRAME
    app->chk_pending = 1U;
#endif
}

/** 反复进入数据 ISR 直到该实例没有待发送的应答。
 *
 * guard 耗尽是测试失败（不是正常返回）：说明应答永远没完成。有效完成条件
 * 与构建模式相关——BYTE 看 `tx_active` 归零，FRAME 在单次 ISR 后退出。
 */
static void drain_isr(phy_app_t* app)
{
    unsigned guard;
    for (guard = 0U; guard < 32U; guard++) {
        set_expected(app);
        (void) iolink_device_process_isr(&app->device);
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
        break;
#else
        if (app->tx_active == 0U) {
            break;
        }
#endif
    }
    if (guard == 32U) {
        fail_msg("ISR did not quiesce after 32 passes (tx_active=%u)", app->tx_active);
    }
#if IOLINK_ISR_TX_MODE != IOLINK_ISR_TX_FRAME
    /* BYTE：最终状态必须已释放发送租约；tx_done 必须真的被库调用过。 */
    assert_int_equal(app->tx_active, 0U);
    assert_true(hits_of(app, HOOK_TX_DONE) > 0U);
#endif
}

static void type0_page_read(uint8_t mc, uint8_t out[2])
{
    out[0] = mc;
    out[1] = IOLINK_MSEQ_TYPE_0;
    out[1] = (uint8_t) (out[1] | test_expected_checksum6(out, 2U));
}

/* --- 用例 ---------------------------------------------------------------- */

/** init 与 DLL 绑定后的初始 set_mode 都收到本实例。 */
static void test_init_and_bind_receive_own_instance(void** state)
{
    (void) state;
    reset_apps();
    init_both();

    for (size_t i = 0U; i < 2U; i++) {
        assert_int_equal(hits_of(&g_apps[i], HOOK_INIT), 1U);
        assert_true(hits_of(&g_apps[i], HOOK_SET_MODE) >= 1U);
    }
    /* 实例能力含 detect_wakeup，因此 DLL 初始进入 SIO 并调用 set_mode。 */
    assert_int_equal(g_bad_self, 0U);
}

/** 主泵：SIO 唤醒 → set_mode(SDCI)，只触碰被泵的那个实例。 */
static void test_main_pump_wakeup_touches_one_instance(void** state)
{
    (void) state;
    reset_apps();
    init_both();

    const unsigned mode_a = hits_of(&g_apps[0], HOOK_SET_MODE);
    const unsigned wake_b = hits_of(&g_apps[1], HOOK_DETECT_WAKEUP);

    /* 前提证明：本夹具的 PHY 提供 stack_timer_start（Timer B），因此没有
     * 节拍授权时主泵按契约直接返回、不进泵体——PHY 钩子一次都不会被调用。
     * 这不是"多跑几次总会过"，而是门控本身可观测。 */
    g_apps[0].wakeup = 1U;
    set_expected(&g_apps[0]);
    assert_int_equal(iolink_device_process(&g_apps[0].device), IOLINK_PUMP_FOREVER);
    assert_int_equal(hits_of(&g_apps[0], HOOK_DETECT_WAKEUP), 0U);
    assert_int_equal(iolink_device_get_state(&g_apps[0].device), IOLINK_DLL_STATE_STARTUP);

    /* 授权一次 Timer B 窗口后，同一次调用走完主泵的 SIO 唤醒路径。 */
    (void) pump_once(&g_apps[0]);

    assert_int_equal(hits_of(&g_apps[0], HOOK_DETECT_WAKEUP), 1U);
    assert_int_equal(hits_of(&g_apps[0], HOOK_SET_MODE), mode_a + 1U);
    assert_int_equal(iolink_device_get_state(&g_apps[0].device), IOLINK_DLL_STATE_AWAITING_COMM);
    /* 另一实例完全没有被这条路径碰到。 */
    assert_int_equal(hits_of(&g_apps[1], HOOK_DETECT_WAKEUP), wake_b);
    assert_int_equal(iolink_device_get_state(&g_apps[1].device), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(g_bad_self, 0U);
}

/** 数据 ISR：接收、计时器、应答与请求服务都收到本实例。 */
static void test_isr_path_receives_own_instance(void** state)
{
    (void) state;
    reset_apps();
    init_both();

    for (size_t i = 0U; i < 2U; i++) {
        g_apps[i].wakeup = 1U;
        (void) pump_once(&g_apps[i]);
        assert_int_equal(iolink_device_get_state(&g_apps[i].device),
                         IOLINK_DLL_STATE_AWAITING_COMM);
    }

    uint8_t frame[2];
    /* T1：Type-0 页读（DPP1 0x00），ISR 负责应答并关闭 t_A。 */
    type0_page_read((uint8_t) (IOLINK_MC_CHANNEL_PAGE | IOLINK_MC_RW_MASK | 0x02U), frame);

    /* 交错基线：对 A 操作前先快照 B 的整个 hits[]，操作后逐项比对不变。 */
    hits_snapshot_t b_before_a = snapshot_hits(&g_apps[1]);
    feed(&g_apps[0], frame, sizeof(frame));
    drain_isr(&g_apps[0]);
    (void) pump_once(&g_apps[0]);
    assert_hits_unchanged(&g_apps[1], &b_before_a, "while operating A");

    assert_true(hits_of(&g_apps[0], HOOK_INT_ACTIVE) > 0U);
    assert_true(hits_of(&g_apps[0], HOOK_RX) > 0U);
    assert_true(hits_of(&g_apps[0], HOOK_TX) > 0U);
    assert_true(hits_of(&g_apps[0], HOOK_RSP_TIMER_START) > 0U);
    assert_true(hits_of(&g_apps[0], HOOK_RSP_TIMER_STOP) > 0U);
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
    /* BYTE：栈节拍计时器与 tx_done 是真实要求，缺一则失败。 */
    assert_true(hits_of(&g_apps[0], HOOK_STACK_TIMER) > 0U);
    assert_true(hits_of(&g_apps[0], HOOK_TX_DONE) > 0U);
#else
    /* FRAME：不要求"没有回调"，也不宣称 tx_busy 租约被测；检查实际 TX frame
     * 命中、帧输出非空，以及库已有的可观察完成（状态已推进到 PREOPERATE）。
     */
    assert_true(hits_of(&g_apps[0], HOOK_TX) > 0U);
    assert_true(g_apps[0].tx_n > 0U);
#endif
    assert_int_equal(iolink_device_get_state(&g_apps[0].device), IOLINK_DLL_STATE_PREOPERATE);

    /* B 未参与：它的 ISR 钩子计数一个都没动。 */
    assert_int_equal(hits_of(&g_apps[1], HOOK_INT_ACTIVE), b_before_a.hits[HOOK_INT_ACTIVE]);
    assert_int_equal(hits_of(&g_apps[1], HOOK_RX), b_before_a.hits[HOOK_RX]);
    assert_int_equal(hits_of(&g_apps[1], HOOK_TX), b_before_a.hits[HOOK_TX]);

    /* 交错：同型请求交给 B。对 B 操作前快照 A 的完整 hits[]，之后逐项比对
     * 不变——B 的操作绝不能误触 A。 */
    hits_snapshot_t a_before_b = snapshot_hits(&g_apps[0]);
    feed(&g_apps[1], frame, sizeof(frame));
    drain_isr(&g_apps[1]);
    (void) pump_once(&g_apps[1]);
    assert_hits_unchanged(&g_apps[0], &a_before_b, "while operating B");

    assert_true(hits_of(&g_apps[1], HOOK_RX) > 0U);
    assert_true(hits_of(&g_apps[1], HOOK_TX) > 0U);
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    assert_true(g_apps[1].tx_n > 0U);
#endif
    assert_int_equal(iolink_device_get_state(&g_apps[1].device), IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(g_bad_self, 0U);
}

/** 主泵的故障采样走 `get_faults`，同样只带本实例。 */
static void test_fault_poll_receives_own_instance(void** state)
{
    (void) state;
#if !IOLINK_FEATURE_EVENTS
    skip();
#else
    reset_apps();
    for (size_t i = 0U; i < 2U; i++) {
        g_apps[i].stack.fault_poll_ms = 1U;
        g_apps[i].faults = (i == 0U) ? IOLINK_PHY_FAULT_UNDERVOLTAGE : 0U;
    }
    init_both();

    (void) pump_once(&g_apps[0]);
    assert_true(hits_of(&g_apps[0], HOOK_GET_FAULTS) > 0U);
    assert_int_equal(hits_of(&g_apps[1], HOOK_GET_FAULTS), 0U);

    (void) pump_once(&g_apps[1]);
    assert_true(hits_of(&g_apps[1], HOOK_GET_FAULTS) > 0U);
    assert_int_equal(g_bad_self, 0U);
#endif
}

/** 主泵暂存路径：STARTUP/AWAITING 切片里 3 字节页写地址 0 是 DEFER 计划，
 *  ISR 投邮箱不即时应答；主泵消费邮箱→dll_handle_master_command→dll_send→
 *  request_service。0x99/0x98 会被 dll_reject_startup_operate 拒，故选 0x9A。 */
static void test_startup_page_write_reaches_request_service(void** state)
{
    (void) state;
    reset_apps();
    init_both();

    g_apps[0].wakeup = 1U;
    (void) pump_once(&g_apps[0]);
    assert_int_equal(iolink_device_get_state(&g_apps[0].device), IOLINK_DLL_STATE_AWAITING_COMM);

    hits_snapshot_t b_before = snapshot_hits(&g_apps[1]);

    uint8_t frame[3];
    frame[0] = (uint8_t) IOLINK_MC_CHANNEL_PAGE; /* 0x20 页写地址 0 */
    frame[1] = IOLINK_MSEQ_TYPE_0;
    frame[2] = (uint8_t) IOLINK_CMD_DEVICE_PREOPERATE; /* 0x9A */
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, 3U));

    feed(&g_apps[0], frame, sizeof(frame));
    set_expected(&g_apps[0]);
    (void) iolink_device_process_isr(&g_apps[0].device); /* DEFER → 邮箱 */

    (void) pump_once(&g_apps[0]); /* 主泵消费邮箱 → dll_send */

    assert_int_equal(iolink_device_get_state(&g_apps[0].device), IOLINK_DLL_STATE_PREOPERATE);
    assert_true(hits_of(&g_apps[0], HOOK_REQUEST_SERVICE) >= 1U);
    assert_hits_unchanged(&g_apps[1], &b_before, "while operating A");
    assert_int_equal(g_bad_self, 0U);
}

#if IOLINK_PHY_FEATURE_TX_BUSY
/** FRAME + tx_busy：PD-in 租约捕获→线路忙保持→空闲回收；tx_busy 收到本实例。 */
static void test_frame_tx_busy_pd_lease_hold_and_reclaim(void** state)
{
    (void) state;
    reset_apps();
    /* init 前改配置：TYPE_2_2 + PD-in=2，计划表在 init 时编译 */
    g_apps[0].stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_2;
    g_apps[0].stack.pd_in_len = 2U;
    g_apps[0].stack.pd_out_len = 0U;
    g_apps[0].stack.od_width = 1U;
    init_both();

    test_dll_set_state(test_dll(&g_apps[0].device), IOLINK_DLL_STATE_OPERATE);
    test_dll(&g_apps[0].device)->phy_mode = IOLINK_PHY_MODE_SDCI;
    test_pd_set_valid(test_dll(&g_apps[0].device), true);

    const uint8_t active = test_pd_active(test_dll(&g_apps[0].device));
    assert_int_equal(test_pd_in_captured(test_dll(&g_apps[0].device)), 0xFFU);

    /* A. 捕获：Type-2 过程读（pd_out=0 → 2 字节）触发 PD_TAIL */
    uint8_t frame[2];
    frame[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    frame[1] = IOLINK_MSEQ_TYPE_2;
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, 2U));
    feed(&g_apps[0], frame, sizeof(frame));
    set_expected(&g_apps[0]);
    (void) iolink_device_process_isr(&g_apps[0].device);
    assert_int_equal(test_pd_in_captured(test_dll(&g_apps[0].device)), active);

    /* B. 线路忙：空 rx 进 ISR 只做入口回收，tx_busy()!=0 故保持 */
    g_apps[0].busy = 1U;
    set_expected(&g_apps[0]);
    (void) iolink_device_process_isr(&g_apps[0].device);
    assert_int_equal(test_pd_in_captured(test_dll(&g_apps[0].device)), active);

    /* C. 线路空闲：下一次 ISR 进入回收 */
    g_apps[0].busy = 0U;
    set_expected(&g_apps[0]);
    (void) iolink_device_process_isr(&g_apps[0].device);
    assert_int_equal(test_pd_in_captured(test_dll(&g_apps[0].device)), 0xFFU);

    assert_true(hits_of(&g_apps[0], HOOK_TX_BUSY) > 0U);
    assert_int_equal(hits_of(&g_apps[1], HOOK_TX_BUSY), 0U);
    assert_int_equal(g_bad_self, 0U);
}
#endif /* IOLINK_PHY_FEATURE_TX_BUSY */

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_init_and_bind_receive_own_instance),
        cmocka_unit_test(test_main_pump_wakeup_touches_one_instance),
        cmocka_unit_test(test_isr_path_receives_own_instance),
        cmocka_unit_test(test_fault_poll_receives_own_instance),
        cmocka_unit_test(test_startup_page_write_reaches_request_service),
#if IOLINK_PHY_FEATURE_TX_BUSY
        cmocka_unit_test(test_frame_tx_busy_pd_lease_hold_and_reclaim),
#endif
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
