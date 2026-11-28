/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>

#include "iolinki/phy_tiol112.h"
#include "iolinki/port.h"
#include "test_null.h"

/* 板级适配器状态由板级代码定义；测试里这一份就是 `struct iolink_tiol112_board`。 */
struct iolink_tiol112_board
{
    bool enabled, tx_high, fault_high, wake, ready;
    int result, init_result, config_result;
    unsigned baud;
};
static int init_board(iolink_tiol112_board_t* p)
{
    p->ready = p->init_result == 0;
    return p->init_result;
}
static void enable(iolink_tiol112_board_t* p, bool v)
{
    assert_true(p->ready);
    p->enabled = v;
}
static void sio_tx(iolink_tiol112_board_t* p, bool v)
{
    p->tx_high = v;
}
static int configure(iolink_tiol112_board_t* p, uint32_t baud)
{
    p->baud = baud;
    return p->config_result;
}
static int transmit(iolink_tiol112_board_t* board, const uint8_t* b, size_t n)
{
    assert_true(board->enabled);
    assert_non_null(b);
    return board->result < 0 ? board->result : (int) n;
}
static int receive(iolink_tiol112_board_t* p, uint8_t* b)
{
    (void) p;
    (void) b;
    return 0;
}
static int consume_wake(iolink_tiol112_board_t* b)
{
    int v = b->wake;
    b->wake = false;
    return v;
}
static bool fault_high(iolink_tiol112_board_t* p)
{
    return p->fault_high;
}

static void test_driver_modes_and_turnaround(void** state)
{
    (void) state;
    struct iolink_tiol112_board board = {.fault_high = true};
    const iolink_tiol112_io_t io = {
        .board = &board,
        .init = init_board,
        .set_enable = enable,
        .set_sio_tx = sio_tx,
        .uart_configure = configure,
        .uart_send_complete = transmit,
        .uart_recv = receive,
        .consume_wakeup = consume_wake,
        .read_nfault = fault_high,
    };
    iolink_tiol112_ctx_t driver;
    assert_int_equal(iolink_phy_tiol112_init(&driver, &io), 0);
    assert_int_equal(iolink_phy_tiol112_initialize(&driver), 0);
    assert_false(board.enabled);
    iolink_phy_tiol112_set_mode(&driver, IOLINK_PHY_MODE_SIO);
    iolink_phy_tiol112_set_cq_line(&driver, 1);
    assert_true(board.enabled);
    assert_false(board.tx_high); /* TI 真值表：TX 为低时 CQ 为高 */
    iolink_phy_tiol112_set_cq_line(&driver, 0);
    assert_true(board.tx_high);
    iolink_phy_tiol112_set_mode(&driver, IOLINK_PHY_MODE_SDCI);
    assert_false(board.enabled);
    assert_int_equal(board.baud, IOLINK_COM_HZ);
    board.wake = true;
    assert_int_equal(iolink_phy_tiol112_detect_wakeup(&driver), 1);
    assert_int_equal(iolink_phy_tiol112_detect_wakeup(&driver), 0);
    assert_int_equal(iolink_phy_tiol112_fault(&driver), 0);
    board.fault_high = false;
    assert_int_equal(iolink_phy_tiol112_fault(&driver), 1);
    iolink_phy_tiol112_set_mode(&driver, IOLINK_PHY_MODE_INACTIVE);
    board.init_result = -3;
    assert_int_equal(iolink_phy_tiol112_initialize(&driver), -3);
    iolink_phy_tiol112_set_mode(&driver, IOLINK_PHY_MODE_SDCI);
    assert_false(board.enabled);
    board.init_result = 0;
    assert_int_equal(iolink_phy_tiol112_initialize(&driver), 0);
    board.config_result = -4;
    iolink_phy_tiol112_set_mode(&driver, IOLINK_PHY_MODE_SDCI);
    assert_false(board.enabled);
}

static void test_driver_rejects_incomplete_port(void** state)
{
    (void) state;
    iolink_tiol112_ctx_t driver;
    const iolink_tiol112_io_t io = {0};
    assert_int_equal(iolink_phy_tiol112_init(&driver, &io), -1);
    assert_int_equal(iolink_phy_tiol112_init(TEST_NULL(iolink_tiol112_ctx_t*), &io), -1);
    /* `fault` 的 ctx 参数是公共契约里的必需输入；实现里的 NULL 分支只是调用方
     * 出错时的兜底，不属于契约。这里用 TEST_NULL 显式注入违规值来覆盖它。 */
    assert_int_equal(iolink_phy_tiol112_fault(TEST_NULL(const iolink_tiol112_ctx_t*)), -1);
}

/* --- 应用实例传递：板级 vtable 适配器 -------------------------------------
 *
 * 驱动只是类型化状态：PHY 回调的首参是应用实例，适配器从它找到自己的
 * 应用组合对象，再把 driver 成员交给类型化操作。driver 刻意不放在偏移 0，
 * 因此"把应用实例强转成 driver"在这里会读到错误的字段。 */

struct iolink_app
{
    unsigned tag; /* 应用实例的其它成员，确保 driver 不在偏移 0 */
};

typedef struct
{
    struct iolink_app app; /* 适配器的组合对象以应用实例为首成员 */
    iolink_tiol112_ctx_t driver;
    struct iolink_tiol112_board board;
} tiolink_tiol112_app_t;

IOLINK_STATIC_ASSERT(offsetof(tiolink_tiol112_app_t, app) == 0U,
                     "application instance must be the first member");

static iolink_app_t* g_last_app_self;

static tiolink_tiol112_app_t* as_app(iolink_app_t* self)
{
    g_last_app_self = self;
    return (tiolink_tiol112_app_t*) self;
}

static int adapter_init(iolink_app_t* self)
{
    /* 需要实例；self == NULL 时显式拒绝，不回退默认对象。 */
    if (self == NULL) {
        return -1;
    }
    return iolink_phy_tiol112_initialize(&as_app(self)->driver);
}
static void adapter_set_mode(iolink_app_t* self, iolink_phy_mode_t mode)
{
    /* 需要实例；缺失时显式拒绝。 */
    if (self == NULL) {
        return;
    }
    iolink_phy_tiol112_set_mode(&as_app(self)->driver, mode);
}
static void adapter_set_cq(iolink_app_t* self, uint8_t state)
{
    /* 需要实例；缺失时显式拒绝。 */
    if (self == NULL) {
        return;
    }
    iolink_phy_tiol112_set_cq_line(&as_app(self)->driver, state);
}
static int adapter_wakeup(iolink_app_t* self)
{
    /* 需要实例；缺失时显式拒绝。 */
    if (self == NULL) {
        return -1;
    }
    return iolink_phy_tiol112_detect_wakeup(&as_app(self)->driver);
}
static uint8_t adapter_faults(iolink_app_t* self)
{
    /* 需要实例；缺失时显式拒绝。 */
    if (self == NULL) {
        return 0U;
    }
    return (iolink_phy_tiol112_fault(&as_app(self)->driver) > 0) ? IOLINK_PHY_FAULT_SHORT_CIRCUIT
                                                                 : 0U;
}

static const iolink_phy_api_t g_adapter_phy = {
    .init = adapter_init,
    .set_mode = adapter_set_mode,
    .set_cq_line = adapter_set_cq,
    .detect_wakeup = adapter_wakeup,
    .get_faults = adapter_faults,
};

static void make_app(tiolink_tiol112_app_t* tuple)
{
    (void) memset(tuple, 0, sizeof(*tuple));
    const iolink_tiol112_io_t io = {
        .board = &tuple->board,
        .init = init_board,
        .set_enable = enable,
        .set_sio_tx = sio_tx,
        .uart_configure = configure,
        .uart_send_complete = transmit,
        .uart_recv = receive,
        .consume_wakeup = consume_wake,
        .read_nfault = fault_high,
    };
    tuple->board.fault_high = true;
    assert_int_equal(iolink_phy_tiol112_init(&tuple->driver, &io), 0);
}

static void test_adapter_passes_application_self(void** state)
{
    (void) state;
    tiolink_tiol112_app_t tuple;
    make_app(&tuple);

    /* driver 不是组合对象的首成员：适配器必须凭应用实例找到它，
     * 不能把应用实例强转成 driver。 */
    assert_int_not_equal(offsetof(tiolink_tiol112_app_t, driver), 0U);

    iolink_app_t* const self = (iolink_app_t*) &tuple;
    g_last_app_self = NULL;
    assert_int_equal(g_adapter_phy.init(self), 0);
    assert_ptr_equal(g_last_app_self, self);
    assert_false(tuple.board.enabled);

    g_last_app_self = NULL;
    g_adapter_phy.set_mode(self, IOLINK_PHY_MODE_SIO);
    g_adapter_phy.set_cq_line(self, 1);
    assert_ptr_equal(g_last_app_self, self);
    assert_true(tuple.board.enabled);
    assert_false(tuple.board.tx_high); /* TI 真值表：TX 为低时 CQ 为高 */

    tuple.board.wake = true;
    assert_int_equal(g_adapter_phy.detect_wakeup(self), 1);
    assert_int_equal(g_adapter_phy.detect_wakeup(self), 0);
    assert_int_equal(g_adapter_phy.get_faults(self), 0U);
    tuple.board.fault_high = false;
    assert_int_equal(g_adapter_phy.get_faults(self), IOLINK_PHY_FAULT_SHORT_CIRCUIT);
}

/* 两个应用实例交错驱动：每次回调都必须落到被传入实例自己的 driver 上，
 * 状态（EN/TX/CQ/wake）互不串扰。 */
static void test_two_instances_do_not_cross(void** state)
{
    (void) state;
    tiolink_tiol112_app_t a;
    tiolink_tiol112_app_t b;
    make_app(&a);
    make_app(&b);

    iolink_app_t* const self_a = (iolink_app_t*) &a;
    iolink_app_t* const self_b = (iolink_app_t*) &b;

    assert_int_equal(g_adapter_phy.init(self_a), 0);
    assert_int_equal(g_adapter_phy.init(self_b), 0);
    assert_ptr_equal(g_last_app_self, self_b);
    assert_false(a.board.enabled);
    assert_false(b.board.enabled);

    g_adapter_phy.set_mode(self_a, IOLINK_PHY_MODE_SIO);
    g_adapter_phy.set_cq_line(self_a, 1);
    assert_true(a.board.enabled);
    assert_false(a.board.tx_high);
    assert_false(b.board.enabled);

    g_adapter_phy.set_mode(self_b, IOLINK_PHY_MODE_SIO);
    g_adapter_phy.set_cq_line(self_b, 0);
    assert_true(b.board.enabled);
    assert_true(b.board.tx_high);
    /* A 自己的电平没有被 B 的调用改写。 */
    assert_true(a.board.enabled);
    assert_false(a.board.tx_high);

    a.board.wake = true;
    assert_int_equal(g_adapter_phy.detect_wakeup(self_a), 1);
    /* B 的 wake 仍是 0：唤醒事件声明在各自的驱动状态里。 */
    assert_int_equal(g_adapter_phy.detect_wakeup(self_b), 0);
    assert_ptr_equal(g_last_app_self, self_b);

    /* 一个实例上声明的故障不影响另一个。 */
    a.board.fault_high = false;
    assert_int_equal(g_adapter_phy.get_faults(self_a), IOLINK_PHY_FAULT_SHORT_CIRCUIT);
    assert_int_equal(g_adapter_phy.get_faults(self_b), 0U);
}

/* 声明的"无实例"值必须被显式拒绝：init 返回负码，且不触碰任何板级状态。 */
static void test_adapter_rejects_null_self(void** state)
{
    (void) state;
    g_last_app_self = (iolink_app_t*) 0x1; /* 非 NULL 哨兵：被调用即失败 */

    assert_int_not_equal(offsetof(tiolink_tiol112_app_t, driver), 0U);
    assert_true(g_adapter_phy.init(TEST_NULL(iolink_app_t*)) < 0);
    assert_ptr_equal(g_last_app_self, (iolink_app_t*) 0x1);

    g_adapter_phy.set_mode(TEST_NULL(iolink_app_t*), IOLINK_PHY_MODE_SIO);
    g_adapter_phy.set_cq_line(TEST_NULL(iolink_app_t*), 1);
    assert_int_equal(g_adapter_phy.detect_wakeup(TEST_NULL(iolink_app_t*)), -1);
    assert_int_equal(g_adapter_phy.get_faults(TEST_NULL(iolink_app_t*)), 0U);
    assert_ptr_equal(g_last_app_self, (iolink_app_t*) 0x1);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_driver_modes_and_turnaround),
        cmocka_unit_test(test_driver_rejects_incomplete_port),
        cmocka_unit_test(test_adapter_passes_application_self),
        cmocka_unit_test(test_two_instances_do_not_cross),
        cmocka_unit_test(test_adapter_rejects_null_self),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
