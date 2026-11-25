/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_pd_lease_frame.c
 * @brief TX FRAME + tx_busy()：PD-in 租约的建立、保持与两处回收点。
 *
 * 租约由数据 ISR 在启动长应答时建立，帧末没有库回调，因此只能在
 * 观测到线路空闲时回收：
 *  - 主泵在选缓冲区前回收（R20：主站静默期间没有中断，主泵按
 *    tx_busy()==0 释放，下一次更新恢复正常）；
 *  - 数据 ISR 在下一次进入时回收（线路完成中断之后）。
 *
 * 线路仍忙时两个缓冲区都被占用：更新必须返回 BUSY、计入 pd_in_skips，
 * 且不得改写活动槽或 ISR 正在发送的槽。释放走真实帧末（PHY 报告 DMA
 * 完成），不手工清 b_pd_in_captured。
 *
 * 针对 TX FRAME + IOLINK_PHY_FEATURE_TX_BUSY=1 构建
 * （tests/CMakeLists.txt 的 iolink_tx_busy_fixture）。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/device.h"
#include "dll_access.h"
#include "test_helpers.h"

/* OPERATE 下的 Type-2_V 过程读：MC + CKT（PD-out = 0）。 */
static void feed_process_read(void)
{
    uint8_t frame[2];
    frame[0] = (uint8_t) (IOLINK_MC_CHANNEL_PROCESS | IOLINK_MC_RW_MASK);
    frame[1] = IOLINK_MSEQ_TYPE_2;
    frame[1] = (uint8_t) (frame[1] | test_expected_checksum6(frame, sizeof(frame)));
    for (size_t i = 0U; i < sizeof(frame); i++) {
        mock_phy_feed_byte(frame[i]);
    }
    mock_phy_feed_chk();
}

static void test_line_busy_holds_lease(void** state)
{
    (void) state;
    const iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_2, .od_width = 1, .pd_in_len = 2, .pd_out_len = 0};
    iolink_test_device_t dev;
    const uint8_t first[2] = {0x11U, 0x22U};
    const uint8_t second[2] = {0x33U, 0x44U};
    const uint8_t third[2] = {0x55U, 0x66U};

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
    assert_int_equal(IOLINK_PD_IN_BUFFERS, 2U);
    move_to_operate_ctx(&dev.ctx);

    /* 首次发布：存在空闲缓冲区，未跳过。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, first, sizeof(first), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 0U);
    const uint8_t active_first = test_pd_active(test_dll(&dev.ctx));

    /* 真实请求进入 ISR：它捕获活动缓冲区并启动帧发送。PHY 尚未报告
     * 帧结束（DMA 仍在跑），tx_busy() == 1，租约保持。 */
    feed_process_read();
    iolink_device_process_isr(&dev.ctx);
    assert_int_equal(test_pd_in_captured(test_dll(&dev.ctx)), active_first);

    /* 静默期第一次更新：另一个缓冲区仍可填，租约不阻塞它。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, second, sizeof(second), true),
                     IOLINK_DEVICE_PD_OK);
    const uint8_t active_second = test_pd_active(test_dll(&dev.ctx));
    assert_int_not_equal(active_second, active_first);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 0U);

    /* 静默期第二次更新：线路仍忙，两个缓冲区都被占用。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, third, sizeof(third), true),
                     IOLINK_DEVICE_PD_ERR_BUSY);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 1U);
    /* E7：BUSY 时活动槽内容仍是上一次成功发布的 second。 */
    assert_memory_equal(
        test_pd_in_buf_const(test_dll(&dev.ctx), active_second) + test_od_width(test_dll(&dev.ctx)),
        second, sizeof(second));
    /* 在途数据保持不变。 */
    assert_memory_equal(
        test_pd_in_buf_const(test_dll(&dev.ctx), active_first) + test_od_width(test_dll(&dev.ctx)),
        first, sizeof(first));

    /* 主泵周期本身不写 PD 缓冲区；线路仍忙，租约保持。 */
    iolink_device_process(&dev.ctx);
    assert_int_equal(test_pd_in_captured(test_dll(&dev.ctx)), active_first);

    /* 真实帧末：PHY 报告 DMA 完成（交付整帧）。数据 ISR 在下一次进入时
     * 观测线路空闲并回收租约——不使用任何手工 setter。 */
    (void) mock_phy_tx(NULL);
    iolink_device_process_isr(&dev.ctx);
    assert_int_equal(test_pd_in_captured(test_dll(&dev.ctx)), 0xFFU);
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, third, sizeof(third), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 1U);
    assert_memory_equal(
        test_pd_in_buf_const(test_dll(&dev.ctx), test_pd_active(test_dll(&dev.ctx))) +
            test_od_width(test_dll(&dev.ctx)),
        third, sizeof(third));

    /* 排空/核对上面那次真实应答（B2：完整字节与 CKS）。 */
    uint8_t expected[4] = {0x00U, first[0], first[1], 0x00U};
    expected[3] = test_expected_checksum6(expected, 3U);
    assert_tx_frame(expected, sizeof(expected));
}

/* R20：主站静默、没有数据中断时，主泵自己按 tx_busy()==0 回收租约，
 * 因此连续更新不需要等下一次 ISR 进入。 */
static void test_main_pump_reclaims_idle_lease(void** state)
{
    (void) state;
    const iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_2, .od_width = 1, .pd_in_len = 2, .pd_out_len = 0};
    iolink_test_device_t dev;
    const uint8_t first[2] = {0x01U, 0x02U};
    const uint8_t second[2] = {0x03U, 0x04U};

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
    move_to_operate_ctx(&dev.ctx);

    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, first, sizeof(first), true),
                     IOLINK_DEVICE_PD_OK);

    /* 启动应答后立即结算帧末（PHY 已报告 DMA 完成），线路空闲。 */
    feed_process_read();
    iolink_device_process_isr(&dev.ctx);
    const uint8_t busy_slot = test_pd_in_captured(test_dll(&dev.ctx));
    assert_int_not_equal(busy_slot, 0xFFU);
    (void) mock_phy_tx(NULL); /* 观察点：结算待交付的应答 -> 帧末 */
    mock_phy_ignore_tx();

    /* 没有 ISR 进入：主泵在选缓冲区前看到线路空闲，回收后发布成功。 */
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, second, sizeof(second), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_pd_in_captured(test_dll(&dev.ctx)), 0xFFU);
    assert_int_equal(test_dll(&dev.ctx)->pd_in_skips, 0U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_line_busy_holds_lease),
        cmocka_unit_test(test_main_pump_reclaims_idle_lease),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
