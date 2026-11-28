/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>

#include "iolinki/phy_l6362a.h"
#include "iolinki/port.h"
#include "test_null.h"
static bool en, in2, ol = true, diag = true;
static int tx_result = 1, config_result;
static uint32_t baud;
static void reset_board(void)
{
    en = false;
    in2 = false;
    ol = true;
    diag = true;
    tx_result = 1;
    config_result = 0;
    baud = 0U;
}
static int start(iolink_l6362a_board_t* u)
{
    (void) u;
    en = false;
    return 0;
}
static void enable(iolink_l6362a_board_t* u, bool b)
{
    (void) u;
    en = b;
}
static void level(iolink_l6362a_board_t* u, bool b)
{
    (void) u;
    in2 = b;
}
static int config(iolink_l6362a_board_t* u, uint32_t b)
{
    (void) u;
    assert_false(en);
    baud = b;
    return config_result;
}
static int send_bytes(iolink_l6362a_board_t* u, const uint8_t* b, size_t n)
{
    (void) u;
    (void) b;
    (void) n;
    assert_true(en);
    return tx_result;
}
static int recv_byte(iolink_l6362a_board_t* u, uint8_t* b)
{
    (void) u;
    *b = 0xa5;
    return 1;
}
static int wake(iolink_l6362a_board_t* u)
{
    (void) u;
    return 1;
}
static bool read_ol(iolink_l6362a_board_t* u)
{
    (void) u;
    return ol;
}
static bool read_diag(iolink_l6362a_board_t* u)
{
    (void) u;
    return diag;
}
static const iolink_l6362a_io_t g_io = {NULL,       start,     enable, level,   config,
                                        send_bytes, recv_byte, wake,   read_ol, read_diag};

static void init_driver(iolink_l6362a_ctx_t* d)
{
    reset_board();
    assert_int_equal(iolink_phy_l6362a_init(d, &g_io), 0);
    assert_int_equal(iolink_phy_l6362a_initialize(d), 0);
}

static void test_line_polarity_and_baudrate(void** state)
{
    (void) state;
    iolink_l6362a_ctx_t d;
    init_driver(&d);

    assert_false(en);
    iolink_phy_l6362a_set_cq_line(&d, 1);
    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SIO);
    assert_true(en);
    assert_true(in2); /* L6362A 的 IN1=0 为同相，与 TIOL112 不同。 */
    iolink_phy_l6362a_set_cq_line(&d, 0);
    assert_true(en);
    assert_false(in2);
    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SDCI);
    assert_false(en);
    assert_int_equal(baud, IOLINK_COM_HZ);
}

static void test_diagnostics_overload_and_wakeup(void** state)
{
    (void) state;
    iolink_l6362a_ctx_t d;
    init_driver(&d);

    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SIO);
    assert_true(en);
    diag = false;
    assert_int_equal(iolink_phy_l6362a_fault(&d), 1);
    diag = true;
    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SDCI);
    assert_int_equal(iolink_phy_l6362a_fault(&d), -1);
    ol = false;
    assert_int_equal(iolink_phy_l6362a_overload(&d), 1);
    assert_int_equal(iolink_phy_l6362a_detect_wakeup(&d), 1);
}

static void test_line_disabled_on_config_failure(void** state)
{
    (void) state;
    iolink_l6362a_ctx_t d;
    init_driver(&d);

    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SIO);
    assert_true(en);
    config_result = -1;
    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_SDCI);
    assert_false(en);
    iolink_phy_l6362a_set_mode(&d, IOLINK_PHY_MODE_INACTIVE);
    assert_false(en);
}

static void test_init_rejects_null_driver(void** state)
{
    (void) state;
    reset_board();
    assert_int_equal(iolink_phy_l6362a_init(TEST_NULL(iolink_l6362a_ctx_t*), &g_io), -1);
}

/* --- 应用实例传递：板级 vtable 适配器 -------------------------------------
 *
 * 驱动只是类型化状态：PHY 回调首参是应用实例，适配器从它找到自己的应用
 * 组合对象，再把 driver 成员交给类型化操作。driver 刻意不放在偏移 0，
 * 因此"把应用实例强转成 driver"在这里会读到错误的字段。 */

struct iolink_app
{
    unsigned tag;
};

typedef struct
{
    struct iolink_app app; /* 首成员：应用实例 */
    unsigned padding;
    iolink_l6362a_ctx_t driver;
} l6362a_app_t;

IOLINK_STATIC_ASSERT(offsetof(l6362a_app_t, app) == 0U,
                     "application instance must be the first member");

static iolink_app_t* g_last_app_self;

static l6362a_app_t* as_app(iolink_app_t* self)
{
    g_last_app_self = self;
    return (l6362a_app_t*) self;
}

static int adapter_init(iolink_app_t* self)
{
    return iolink_phy_l6362a_initialize(&as_app(self)->driver);
}
static void adapter_set_mode(iolink_app_t* self, iolink_phy_mode_t mode)
{
    iolink_phy_l6362a_set_mode(&as_app(self)->driver, mode);
}
static void adapter_set_cq(iolink_app_t* self, uint8_t state)
{
    iolink_phy_l6362a_set_cq_line(&as_app(self)->driver, state);
}
static int adapter_wakeup(iolink_app_t* self)
{
    return iolink_phy_l6362a_detect_wakeup(&as_app(self)->driver);
}
static uint8_t adapter_faults(iolink_app_t* self)
{
    return (iolink_phy_l6362a_overload(&as_app(self)->driver) > 0) ? IOLINK_PHY_FAULT_SHORT_CIRCUIT
                                                                   : 0U;
}

static const iolink_phy_api_t g_adapter_phy = {
    .init = adapter_init,
    .set_mode = adapter_set_mode,
    .set_cq_line = adapter_set_cq,
    .detect_wakeup = adapter_wakeup,
    .get_faults = adapter_faults,
};

static void make_app(l6362a_app_t* tuple)
{
    (void) memset(tuple, 0, sizeof(*tuple));
    reset_board();
    assert_int_equal(iolink_phy_l6362a_init(&tuple->driver, &g_io), 0);
}

static void test_adapter_passes_application_self(void** state)
{
    (void) state;
    l6362a_app_t tuple;
    make_app(&tuple);

    assert_int_not_equal(offsetof(l6362a_app_t, driver), 0U);

    iolink_app_t* const self = (iolink_app_t*) &tuple;
    g_last_app_self = NULL;
    assert_int_equal(g_adapter_phy.init(self), 0);
    assert_ptr_equal(g_last_app_self, self);
    assert_false(en);

    g_last_app_self = NULL;
    g_adapter_phy.set_cq_line(self, 1);
    g_adapter_phy.set_mode(self, IOLINK_PHY_MODE_SIO);
    assert_ptr_equal(g_last_app_self, self);
    assert_true(en);
    assert_true(in2);

    g_adapter_phy.set_cq_line(self, 0);
    assert_true(en);
    assert_false(in2);

    g_adapter_phy.set_mode(self, IOLINK_PHY_MODE_SDCI);
    assert_false(en);
    assert_int_equal(baud, IOLINK_COM_HZ);

    assert_int_equal(g_adapter_phy.detect_wakeup(self), 1);
    ol = false;
    assert_int_equal(g_adapter_phy.get_faults(self), IOLINK_PHY_FAULT_SHORT_CIRCUIT);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_line_polarity_and_baudrate),
        cmocka_unit_test(test_diagnostics_overload_and_wakeup),
        cmocka_unit_test(test_line_disabled_on_config_failure),
        cmocka_unit_test(test_init_rejects_null_driver),
        cmocka_unit_test(test_adapter_passes_application_self),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
