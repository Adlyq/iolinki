/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Copyright (C) 2026 Andrii Shylenko
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_sio_trim.c
 * @brief 纯 SDCI 档（@c IOLINK_FEATURE_SIO=0）的线上合同。
 *
 * 0 档删除 SIO 进入路径、唤醒检测与 T_WU/T_DSIO/T_FBD 三个定时器。对主站
 * 可观测的差别只有一条：设备不再回到 SIO，链路从 SDCI 开始并一直留在
 * SDCI。FALLBACK MasterCommand 仍是普通的 Type-0 写：必须应答 CKS，但既
 * 不迁移到 `STATE_FALLBACK`，也不装载 T_FBD。
 *
 * 本文件由 `iolink_no_sio_fixture` 构建（`IOLINK_FEATURE_SIO=0`），
 * 因此这些断言描述的是 trim 档的真实行为，而不是预处理器的名义分支。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <stdio.h>

#include "iolinki/device.h"
#include "iolinki/phy.h"
#include "dll_access.h"
#include "crc_oracle.h"
#include "test_helpers.h"

/** @brief 喂入一整帧并让主泵服务它。 */
static void send_frame(iolink_device_ctx_t* ctx, const uint8_t* octets, size_t len)
{
    for (size_t i = 0U; i < len; i++) {
        mock_phy_feed_byte(octets[i]);
    }
    mock_phy_feed_chk();
    test_io_cycle(ctx);
}

/** @brief Type-0 帧（第二字节补上类型位与校验和）。 */
static void build_type0(uint8_t frame[3], uint8_t mc, uint8_t od)
{
    frame[0] = mc;
    frame[1] = IOLINK_MSEQ_TYPE_0; /* CK 八位组：位 0-5 必须已清零 */
    frame[2] = od;
    frame[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(frame, 3U));
}

static void test_starts_in_sdci_and_reaches_operate(void** state)
{
    (void) state;

    iolink_stack_config_t config = {
        .pd_in_len = 0, .pd_out_len = 0, .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1};
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    iolink_test_device_init(&dev, &config, NULL);

    /* 0 档没有 SIO 进入路径：链路从 SDCI 开始，公共 API 仍然可用。 */
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);
    assert_int_equal(iolink_dll_get_phy_mode(test_dll(&dev.ctx)), IOLINK_PHY_MODE_SDCI);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_STARTUP);

    /* STARTUP -> PREOPERATE：T1 Type-0 页读，应答 DPP1 字节 + CKS。 */
    uint8_t probe[2] = {(uint8_t) (IOLINK_MC_CHANNEL_PAGE | IOLINK_MC_RW_MASK | 0x02U), 0x00U};
    probe[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(probe, sizeof(probe)));
    send_frame(&dev.ctx, probe, sizeof(probe));
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_PREOPERATE);
    assert_tx_len(2);

    /* PREOPERATE -> ESTAB_COM：0x99 DeviceOperate 页写地址 0，仅 CKS。 */
    uint8_t operate[3];
    build_type0(operate, (uint8_t) IOLINK_MC_CHANNEL_PAGE, IOLINK_CMD_DEVICE_OPERATE);
    send_frame(&dev.ctx, operate, sizeof(operate));
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_ESTAB_COM);
    assert_tx_len(1);

    /* ESTAB_COM -> OPERATE：首个周期帧（这里用 Type-0 页写）。 */
    uint8_t cycle[3];
    build_type0(cycle, (uint8_t) (IOLINK_MC_CHANNEL_PAGE | 0x0AU), 0x00U);
    send_frame(&dev.ctx, cycle, sizeof(cycle));
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_tx_len(1);

    /* 全链路都没有离开 SDCI。 */
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);
}

static void test_fallback_command_is_answered_without_sio(void** state)
{
    (void) state;

    iolink_stack_config_t config = {.pd_in_len = 0,
                                    .pd_out_len = 0,
                                    .m_seq_type = IOLINK_M_SEQ_TYPE_0,
                                    .od_width = 1,
                                    .min_cycle_time = 10U};
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    iolink_test_device_init(&dev, &config, NULL);
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);

    /* 期望应答 = A.1.6 的 Type-0 校验和：种子 0x52 对空负载，PD 无效位置位
     * （本用例从未发布 PD-in）。用 crc_oracle 的独立实现计算，不复用库内
     * checksum。 */
    const uint8_t flags = 0x40U;
    const uint8_t expected_cks =
        (uint8_t) (flags | test_expected_checksum6_from_acc((uint8_t) (0x52U ^ 0x00U ^ flags)));

    /* 普通 Type-0 写（idle MC 0x00，A.1.6 的 2 字节型）：同一档位、同一
     * 状态下的应答就是上面这个字节。 */
    uint8_t idle[2] = {0x00U, IOLINK_MSEQ_TYPE_0};
    idle[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(idle, sizeof(idle)));
    send_frame(&dev.ctx, idle, sizeof(idle));
    assert_tx_frame(&expected_cks, 1U);

    /* FALLBACK MasterCommand（0x5A，Table B.2）是普通的 Type-0 写：应答与
     * 上面的普通写逐字节相同，没有专门的回退应答。 */
    uint8_t fallback[3];
    build_type0(fallback, (uint8_t) IOLINK_MC_CHANNEL_PAGE, IOLINK_CMD_FALLBACK);
    send_frame(&dev.ctx, fallback, sizeof(fallback));
    assert_tx_frame(&expected_cks, 1U);

    /* 不迁移状态、不装载 T_FBD、不回 SIO。 */
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_false(dll_timer_armed(test_dll(&dev.ctx), IOLINK_TIMER_T_FBD));
    assert_false(dll_timer_armed(test_dll(&dev.ctx), IOLINK_TIMER_T_DSIO));
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);

    /* 超过原 T_FBD 上限（500 ms）后链路仍停在 SDCI/OPERATE。 */
    test_clock_advance_ms(IOLINK_T_FBD_MAX_MS + 100U);
    test_io_cycle(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);
}

/** @brief 0 档没有唤醒检测：PHY 报唤醒也不改变模式/状态。 */
static void test_wakeup_is_ignored(void** state)
{
    (void) state;

    iolink_stack_config_t config = {
        .pd_in_len = 0, .pd_out_len = 0, .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1};
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    iolink_test_device_init(&dev, &config, NULL);

    iolink_phy_mock_set_wakeup(1);
    test_io_cycle(&dev.ctx);
    iolink_phy_mock_set_wakeup(0);

    /* 唤醒被忽略：没有 AWAITING_COMM 迁移，也没有 T_WU/T_DSIO。 */
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SDCI);
    assert_false(dll_timer_armed(test_dll(&dev.ctx), IOLINK_TIMER_T_WU));
    assert_false(dll_timer_armed(test_dll(&dev.ctx), IOLINK_TIMER_T_DSIO));
}

static int group_setup(void** state)
{
    (void) state;
    test_clock_install();
    return 0;
}

static int group_teardown(void** state)
{
    test_clock_uninstall();
    return test_tx_all_asserted(state);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_starts_in_sdci_and_reaches_operate),
        cmocka_unit_test(test_fallback_command_is_answered_without_sio),
        cmocka_unit_test(test_wakeup_is_ignored),
    };
    return cmocka_run_group_tests(tests, group_setup, group_teardown);
}
