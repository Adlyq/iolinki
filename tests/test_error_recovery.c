/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_error_recovery.c
 * @brief 错误检测与恢复的单元测试
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/device.h"
#include "iolinki/events.h"
#include "iolinki/dll.h"
#include "test_helpers.h"

static void test_crc_error_recovery(void** state)
{
    (void) state;
    iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V, .od_width = 2, .pd_in_len = 1, .pd_out_len = 1};

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);

    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);
    assert_false(iolink_events_pending(events));

    /* DLL 每累计 3 次 CRC 错误才发一次 0x1801。前两次必须一个事件都
       不产生，第三次必须恰好产生一个；批次边界本身是断言对象。 */
    for (int r = 0; r < 3; r++) {
        /* MC、CKT（校验和错误）、PD(1)、OD(2) = 5 字节。 */
        mock_phy_feed_byte(0x00);               /* MC（写） */
        mock_phy_feed_byte(IOLINK_MSEQ_TYPE_2); /* 校验和错误的 CKT */
        mock_phy_feed_byte(0x00);               /* PD-out */
        mock_phy_feed_byte(0x00);               /* OD0 */
        mock_phy_feed_byte(0x00);               /* OD1 */
        mock_phy_feed_chk();                    /* 结束帧 */

        test_io_cycle(&dev.ctx);

        if (r < 2) {
            assert_int_equal(events->count, 0U);
            assert_false(iolink_events_pending(events));
            assert_false(iolink_events_flag(events));
        }
        else {
            assert_int_equal(events->count, 1U);
            assert_true(iolink_events_pending(events));
            assert_true(iolink_events_flag(events));
        }
        assert_int_equal(iolink_events_get_dropped_count(events), 0U);
    }

    /* 第三次错误产生的唯一事件就是 COMM_CRC 的 appears，恢复后不再有
       额外事件（不切换 DL 模式）。 */
    iolink_event_t ev;
    assert_true(iolink_events_pop(events, &ev));
    assert_int_equal(ev.code, IOLINK_EVENT_COMM_CRC);
    assert_int_equal(ev.type, IOLINK_EVENT_TYPE_WARNING);
    assert_int_equal(ev.mode, IOLINK_EVENT_MODE_APPEARS);
    assert_false(iolink_events_pop(events, &ev));
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
}

static void test_communication_timeout(void** state)
{
    (void) state;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    iolink_test_device_init(&dev, NULL, NULL);

    /* 触发唤醒以从 SIO 进入 SDCI */
    iolink_phy_mock_set_wakeup(1);
    test_io_cycle(&dev.ctx);
    iolink_phy_mock_set_wakeup(0);

    /* 确保 SDCI 模式下没有可用数据 */
    mock_phy_feed_chk();
    test_io_cycle(&dev.ctx);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_crc_error_recovery),
        cmocka_unit_test(test_communication_timeout),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
