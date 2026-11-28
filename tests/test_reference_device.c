/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>
#include "reference_device.h"
#include "dll_access.h"
#include "test_helpers.h"
#include "crc_oracle.h"
#include "iolinki/protocol.h"

/* --- 应用实例 spy --------------------------------------------------------
 *
 * `reference_device_init()` 把 `app_self` 原样存进 trait，库只在 PHY 回调
 * 上把它转交给驱动。要证明"这个实参真的到达了库的调用点"，只能从被调的
 * 回调里看：本文件的 PHY vtable 因此记录每次调用收到的实例。
 *
 * 只记录"被调用了几次"和"收到的实参是什么"：
 *  - 次数 0 表示回调根本没跑（例如初始化被更早的校验拒绝）；
 *  - 次数 1 且实参 NULL 表示合法调用、合法无实例值。
 * 两者必须能分辨，否则"没调用"会被误读成"传了 NULL"。
 */
#define SPY_SET_MODE_MAX 4U

typedef struct
{
    unsigned init_calls;
    iolink_app_t* IOLINK_NULLABLE init_self;

    unsigned set_mode_calls;
    iolink_app_t* IOLINK_NULLABLE set_mode_self[SPY_SET_MODE_MAX];
    iolink_phy_mode_t set_mode_last;
} phy_spy_t;

static phy_spy_t g_spy;

static void spy_reset(void)
{
    (void) memset(&g_spy, 0, sizeof(g_spy));
    g_spy.set_mode_last = IOLINK_PHY_MODE_INACTIVE;
}

static int spy_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    g_spy.init_calls++;
    g_spy.init_self = self;
    return 0;
}

static void spy_phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    if (g_spy.set_mode_calls < SPY_SET_MODE_MAX) {
        g_spy.set_mode_self[g_spy.set_mode_calls] = self;
    }
    g_spy.set_mode_calls++;
    g_spy.set_mode_last = mode;
}

/* 提供唤醒检测让 DLL 走 SIO 起始路径；本用例只关心实参，不关心协议。 */
static int spy_phy_detect_wakeup(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static const iolink_phy_api_t g_spy_phy = {
    .init = spy_phy_init,
    .set_mode = spy_phy_set_mode,
    .detect_wakeup = spy_phy_detect_wakeup,
};

/* 显式独立哨兵：与 `reference_device_t app` 是两个不同的对象，因此任何
 * "忽略 app_self、回落到 app 地址（或自造实例）" 的实现都会在断言上现形。
 * `magic` 让"库写穿应用实例"也可观测——库从不访问实例字段。 */
#define SENTINEL_MAGIC 0x5E1F0001U

typedef struct
{
    uint32_t magic;
} app_self_sentinel_t;

static app_self_sentinel_t g_sentinel;

/** 断言库内部唯一权威实例单元仍指向 @p expected，且没有被库替换。 */
static void assert_self_cell(const reference_device_t* app, iolink_app_t* IOLINK_NULLABLE expected)
{
    const iolink_clock_t* const clock = test_clock_const(test_dll_const(&app->device));

    /* 单元地址固定为 `config->app->self`，内容等于调用方给的值。 */
    assert_ptr_equal((const void*) clock->self_ref, (const void*) &app->config.app->self);
    assert_ptr_equal((const void*) *clock->self_ref, (const void*) expected);
}

static void test_reference_device_payload(void** state)
{
    (void) state;
    reference_device_t app;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(
        reference_device_init(&app, (iolink_app_t*) &app, &g_phy_mock, iolink_test_time_us), 0);
    assert_int_equal(iolink_device_get_pd_in_len(&app.device), 3);
    assert_int_equal(iolink_device_get_pd_out_len(&app.device), 1);
    move_to_operate_ctx(&app.device);

    /* 应用先更新 PD（计数器 1、按钮按下），再运行唯一一次过程数据读：
     * 这样应答里的 PD 内容就是本次更新，而不是初始化值。 */
    assert_int_equal(reference_device_tick(&app, true), 0);
    assert_int_equal(app.counter, 1);
    assert_int_equal(app.input[0], 0x00);
    assert_int_equal(app.input[1], 0x01);
    assert_int_equal(app.input[2], 0x01);
    assert_false(app.led); /* 本次 tick 尚未收到 PD-out */
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&app.device);
    assert_true(iolink_events_pending(events));

    /* TYPE_2 过程通道 READ：MC + CKT + PD-out（OD 宽度 2 不参与读请求）。
       请求长度由配置决定，整帧传输下多送字节会被判为成帧错误。 */
    uint8_t frame[3] = {0x80, IOLINK_MSEQ_TYPE_2, 1};
    frame[1] |= test_expected_checksum6(frame, sizeof(frame));
    for (size_t i = 0; i < sizeof(frame); i++) {
        mock_phy_feed_byte(frame[i]);
    }
    mock_phy_feed_chk();
    test_io_cycle(&app.device);
    assert_tx_len(6);

    /* 应答 = OD 2 字节（0）+ PD-in 3 字节（{0,1,1}）+ CKS。按钮触发事件
     * 且应用发布的是有效 PD：CKS 的 Event 位为 1、PD-invalid 位为 0。 */
    size_t tx_len = 0U;
    const uint8_t* tx = mock_phy_tx(&tx_len);
    assert_int_equal(tx_len, 6U);
    const uint8_t reply[6] = {0x00U, 0x00U, 0x00U, 0x01U, 0x01U, 0x80U};
    assert_memory_equal(tx, reply, 5U);     /* OD + PD-in，CKS 单独校验 */
    assert_int_equal(tx[5] & 0x40U, 0x00U); /* PD valid */
    assert_int_equal(tx[5] & 0x80U, 0x80U); /* Event pending */
    assert_int_equal(tx[5], (uint8_t) (0x80U | test_expected_checksum6(reply, 6U)));

    /* 同一读周期携带的 PD-out 由应用的下一次 tick 消费。 */
    assert_int_equal(reference_device_tick(&app, false), 0);
    assert_true(app.led);
    assert_int_equal(app.counter, 2);
    assert_int_equal(app.input[0], 0x00);
    assert_int_equal(app.input[1], 0x02);
    assert_int_equal(app.input[2], 0x00);
    assert_true(iolink_events_pending(events));

    app.counter = 65535;
    assert_int_equal(reference_device_tick(&app, false), 0);
    assert_int_equal(app.counter, 0);
    assert_int_equal(app.input[0], 0x00);
    assert_int_equal(app.input[1], 0x00);
    assert_int_equal(app.input[2], 0x00);
}

/* app_self 是显式输入，不是参考链接可以挑一个的"两选一"。独立哨兵必须原样
 * 进入 trait 与库的唯一实例单元，并由 PHY 回调收到同一个地址——不是 app
 * 自身地址，也不是库自造的实例。 */
static void test_reference_device_init_forwards_explicit_app_self(void** state)
{
    (void) state;
    reference_device_t app;
    app_self_sentinel_t* const sentinel = &g_sentinel;

    spy_reset();
    g_sentinel.magic = SENTINEL_MAGIC;

    assert_int_equal(reference_device_init(&app, (iolink_app_t*) (void*) sentinel, &g_spy_phy,
                                           iolink_test_time_us),
                     0);

    /* trait 原样保存调用方的值。 */
    assert_ptr_equal((const void*) app.app_trait.self, (const void*) sentinel);
    assert_ptr_equal((const void*) app.config.app, (const void*) &app.app_trait);
    assert_self_cell(&app, (iolink_app_t*) (void*) sentinel);

    /* 库真的调用了 PHY init，且传入的正是同一个实例。 */
    assert_int_equal(g_spy.init_calls, 1U);
    assert_ptr_equal((const void*) g_spy.init_self, (const void*) sentinel);

    /* DLL 绑定时也会带实例调用 set_mode（本夹具报告唤醒检测能力，因此
     * 从 SIO 起始，与 DLL 的初始线路模式约定一致）。 */
    assert_true(g_spy.set_mode_calls >= 1U);
    for (unsigned i = 0U; (i < g_spy.set_mode_calls) && (i < SPY_SET_MODE_MAX); i++) {
        assert_ptr_equal((const void*) g_spy.set_mode_self[i], (const void*) sentinel);
    }
    assert_int_equal(g_spy.set_mode_last, IOLINK_PHY_MODE_SIO);

    /* 实例是应用的对象：库既没有改写它的内容，也没有动它的哨兵。 */
    assert_int_equal(g_sentinel.magic, SENTINEL_MAGIC);

    /* 初始化之后单元冻结：再一次运行入口只读它，不改写绑定。 */
    assert_int_equal(reference_device_tick(&app, false), 0);
    assert_ptr_equal((const void*) app.app_trait.self, (const void*) sentinel);
    assert_self_cell(&app, (iolink_app_t*) (void*) sentinel);
    assert_int_equal(g_sentinel.magic, SENTINEL_MAGIC);
}

/* NULL 是声明允许的"无实例"值，必须能成功初始化并原样透传。
 * 计数必须为 1 才能与"回调根本没被调用"区分开——那是完全不同的失败。 */
static void test_reference_device_accepts_null_app_self(void** state)
{
    (void) state;
    reference_device_t app;

    spy_reset();
    g_sentinel.magic = SENTINEL_MAGIC;

    assert_int_equal(reference_device_init(&app, NULL, &g_spy_phy, iolink_test_time_us), 0);

    assert_null(app.app_trait.self);
    assert_ptr_equal((const void*) app.config.app, (const void*) &app.app_trait);
    assert_self_cell(&app, NULL);

    /* 回调确实运行过，且收到的就是合法 NULL——不是"没跑"。 */
    assert_int_equal(g_spy.init_calls, 1U);
    assert_ptr_equal((const void*) g_spy.init_self, (const void*) NULL);
    assert_true(g_spy.set_mode_calls >= 1U);
    assert_ptr_equal((const void*) g_spy.set_mode_self[0], (const void*) NULL);

    /* 独立哨兵没有被当成兜底实例。 */
    assert_int_equal(g_sentinel.magic, SENTINEL_MAGIC);

    assert_int_equal(reference_device_tick(&app, false), 0);
    assert_null(app.app_trait.self);
    assert_self_cell(&app, NULL);
}

static void test_reference_device_rejects_missing_transport(void** state)
{
    (void) state;
    reference_device_t app;
    assert_int_equal(
        reference_device_init(NULL, (iolink_app_t*) &app, &g_phy_mock, iolink_test_time_us), -1);
    assert_int_equal(reference_device_init(&app, (iolink_app_t*) &app, NULL, iolink_test_time_us),
                     -1);
    assert_int_equal(reference_device_tick(NULL, false), -1);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_reference_device_payload),
        cmocka_unit_test(test_reference_device_init_forwards_explicit_app_self),
        cmocka_unit_test(test_reference_device_accepts_null_app_self),
        cmocka_unit_test(test_reference_device_rejects_missing_transport),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
