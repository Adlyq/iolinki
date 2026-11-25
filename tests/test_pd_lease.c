/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_pd_lease.c
 * @brief PD-in 缓冲区借用：跳过计数与节流水位。
 *
 * TX BYTE 在 ISR 内部结束应答（帧末 tx_done），因此记录下来的
 * PD-in 捕获已不再被流式发送。在帧中途卡住的收发器
 * 不得让 PD-in 更新在本次会话剩余时间内
 * 冻结。
 *
 * "无空闲缓冲区"只在 TX BYTE 的两缓冲区布局可达：TX FRAME 里 PHY 用
 * tx_busy() 报告帧结束，数据 ISR 因此能在下次进入时释放租约
 * （见 test_pd_lease_frame.c）；没有该钩子时第三个缓冲区吸收更新。
 *
 * E6：释放走真实的帧末（ISR 排空应答后的 tx_done），不使用
 * test_set_pd_in_captured() 手工清租约。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/device.h"
#include "iolinki/protocol.h"
#include "crc_oracle.h"
#include "dll_access.h"
#include "test_helpers.h"

static void test_lease_recovery_and_skip_counter(void** state)
{
    (void) state;
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    /* 该场景手工占用"活动缓冲区之外的唯一缓冲区"，只在两缓冲区的 TX BYTE
     * 布局可达。TX FRAME 下 PHY 通过 tx_busy() 报告帧结束（mock 随即报告
     * 线路空闲），数据 ISR 在下次进入时释放租约；三缓冲区布局又总有一个
     * 可写槽位。 */
    skip();
#endif
    const iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_2, .od_width = 1, .pd_in_len = 2, .pd_out_len = 0};
    iolink_test_device_t dev;
    const uint8_t data[2] = {0x11U, 0x22U};

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
    move_to_operate_ctx(&dev.ctx);

    /* 首次发布：存在空闲缓冲区，未跳过。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, data, sizeof(data), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 0U);
    const uint8_t active = test_pd_active(test_dll(&dev.ctx));

    /* 模拟在应答中途卡住的收发器：尽管没有应答在传输中，ISR 的捕获
     * 仍被记录。 */
    test_set_pd_in_captured(test_dll(&dev.ctx), (uint8_t) (active ^ 1U));
    test_set_isr_tx_active(test_dll(&dev.ctx), 0U);

    /* 无空闲缓冲区：每次更新都被跳过并计数，绝不静默。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, data, sizeof(data), true),
                     IOLINK_DEVICE_PD_ERR_BUSY);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 1U);
    /* E7：BUSY 时活动槽内容不得被改写。 */
    assert_memory_equal(
        test_pd_in_buf_const(test_dll(&dev.ctx), active) + test_od_width(test_dll(&dev.ctx)), data,
        sizeof(data));
    iolink_device_process(&dev.ctx);
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, data, sizeof(data), true),
                     IOLINK_DEVICE_PD_ERR_BUSY);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 2U);

    /* 跳过次数随统计快照上报，应用无需访问内部结构。 */
    iolink_dll_stats_t stats;
    iolink_device_get_dll_stats(&dev.ctx, &stats);
    assert_int_equal(stats.pd_in_skips, 2U);

    /* 在无法证明传输已失效时（卡住的 PHY 必须复位），库有意保留借用；
     * 释放只在真实帧末发生：让数据 ISR 完整应答一个过程读请求，帧末的
     * tx_done 会清掉 ISR 的捕获（E6，不使用手工 setter）。 */
    uint8_t frame[2];
    frame[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    frame[1] = IOLINK_MSEQ_TYPE_2;
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, sizeof(frame)));
    for (size_t i = 0U; i < sizeof(frame); i++) {
        mock_phy_feed_byte(frame[i]);
    }
    mock_phy_feed_chk();
    test_io_cycle(&dev.ctx);
    assert_int_equal(test_pd_in_captured(test_dll(&dev.ctx)), 0xFFU);

    /* 完整应答字节 + CKS：[OD][PD-in(2)][CKS]。 */
    uint8_t expected[4] = {0x00U, data[0], data[1], 0x00U};
    expected[3] = test_expected_checksum6(expected, 3U);
    assert_tx_frame(expected, sizeof(expected));

    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, data, sizeof(data), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 2U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_lease_recovery_and_skip_counter),
    };
    const int rc = cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME
    /* 本文件只有两缓冲区 TX BYTE 才可达的场景；让 ctest 报告 Skipped
     * （CMake 侧 SKIP_RETURN_CODE 77）而不是一个什么都没断言的 Passed。 */
    return (rc == 0) ? 77 : rc;
#else
    return rc;
#endif
}
