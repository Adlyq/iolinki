#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <string.h>

#include "iolinki/iolink.h"
#include "dll_access.h"
#include "iolinki/phy.h"

/* Mock PHY 函数（UART 速率由 PHY 自己的 init 配置，库不再回调）。 */
static int mock_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}
static void mock_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}
static const iolink_phy_api_t mock_phy = {.init = mock_init, .set_mode = mock_set_mode};

static iolink_app_t* const s_baudrate_no_instance_cell = NULL;

static uint64_t baudrate_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0U;
}

/* COM 是编译期常量：init 后 getter 返回 IOLINK_COM，位时间/字节超时折叠。 */
static void test_baudrate_is_compiled_in(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;

    const iolink_clock_t clock = {.time_us = baudrate_time_us,
                                  .self_ref = &s_baudrate_no_instance_cell};
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy, &clock), IOLINK_DLL_INIT_OK);

#if IOLINK_COM == 1
    assert_int_equal(iolink_dll_get_baudrate(), IOLINK_BAUDRATE_COM1);
#elif IOLINK_COM == 2
    assert_int_equal(iolink_dll_get_baudrate(), IOLINK_BAUDRATE_COM2);
#else
    assert_int_equal(iolink_dll_get_baudrate(), IOLINK_BAUDRATE_COM3);
#endif
#if IOLINK_COM == 1
    assert_int_equal(ctx.main.t_byte_limit_us, 2500U);
#elif IOLINK_COM == 2
    assert_int_equal(ctx.main.t_byte_limit_us, 313U);
#else
    assert_int_equal(ctx.main.t_byte_limit_us, 53U);
#endif
}

/* MinCycleTime 随编译期 COM 折叠；PD/OD 长度是 init 常量。 */
static void test_baudrate_min_cycle_time(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;

    const iolink_clock_t clock = {.time_us = baudrate_time_us,
                                  .self_ref = &s_baudrate_no_instance_cell};
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy, &clock), IOLINK_DLL_INIT_OK);
    test_set_pd_in_len(test_dll_main(&ctx), 28U);
    test_set_pd_out_len(test_dll_main(&ctx), 28U);
    test_set_od_width(test_dll_main(&ctx), 1U);

#if IOLINK_COM == 3
    assert_int_equal(iolink_dll_compute_min_cycle_time(&ctx.main), 35U);
#elif IOLINK_COM == 2
    assert_int_equal(iolink_dll_compute_min_cycle_time(&ctx.main), 205U);
#else
    /* COM1 需要约 163 ms，被钳制到 0.1 ms 字节的 255 单位上限。 */
    assert_int_equal(iolink_dll_compute_min_cycle_time(&ctx.main), 255U);
#endif
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_baudrate_is_compiled_in),
        cmocka_unit_test(test_baudrate_min_cycle_time),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
