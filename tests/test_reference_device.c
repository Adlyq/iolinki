/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include "reference_device.h"
#include "test_helpers.h"
#include "crc_oracle.h"
#include "iolinki/protocol.h"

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
        cmocka_unit_test(test_reference_device_rejects_missing_transport),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
