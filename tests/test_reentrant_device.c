/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <cmocka.h>

#include "iolinki/device.h"
#include "iolinki/events.h"
#include "iolinki/protocol.h"
#include "dll_access.h"
#include "test_helpers.h"

static int noop_user(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void test_device_context_api_initializes_two_configs(void** state)
{
    (void) state;
    iolink_device_ctx_t dev_a;
    iolink_device_ctx_t dev_b;
    static iolink_phy_api_t phy = {.init = noop_user};
    static const iolink_device_app_t app = {.time_us = iolink_test_time_us};
    static const iolink_stack_config_t stack_a = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
        .od_width = 2,
        .min_cycle_time = 10U,
        .pd_in_len = 1U,
        .pd_out_len = 0U,
        .t_pd_us = 0U,
    };
    static const iolink_stack_config_t stack_b = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
        .od_width = 2,
        .min_cycle_time = 10U,
        .pd_in_len = 2U,
        .pd_out_len = 2U,
        .t_pd_us = 0U,
    };
    iolink_device_config_t cfg_a = {
        .phy = &phy,
        .app = &app,
        .stack = &stack_a,
        .device_info = iolink_test_identity(),
    };
    iolink_device_config_t cfg_b = {
        .phy = &phy,
        .app = &app,
        .stack = &stack_b,
        .device_info = iolink_test_identity(),
    };

    assert_int_equal(iolink_device_init(&dev_a, &cfg_a), 0);
    assert_int_equal(iolink_device_init(&dev_b, &cfg_b), 0);
    assert_int_equal(iolink_device_get_pd_in_len(&dev_a), 1U);
    assert_int_equal(iolink_device_get_pd_out_len(&dev_a), 0U);
    assert_int_equal(iolink_device_get_pd_in_len(&dev_b), 2U);
    assert_int_equal(iolink_device_get_pd_out_len(&dev_b), 2U);
}

static void test_parameter_contexts_keep_writable_tags_isolated(void** state)
{
    (void) state;
    iolink_device_info_ctx_t info_a;
    iolink_device_info_ctx_t info_b;
    iolink_test_params_t params_a;
    iolink_test_params_t params_b;
    const uint8_t tag_a[] = "DeviceA";
    const uint8_t tag_b[] = "DeviceB";
    uint8_t out_a[32] = {0};
    uint8_t out_b[32] = {0};

    assert_int_equal(iolink_device_info_ctx_init(&info_a, iolink_test_identity()), 0);
    assert_int_equal(iolink_device_info_ctx_init(&info_b, iolink_test_identity()), 0);
    test_params_init(&params_a, &info_a);
    test_params_init(&params_b, &info_b);

    assert_int_equal(
        test_params_write(&params_a, IOLINK_IDX_APPLICATION_TAG, 0U, tag_a, sizeof(tag_a) - 1U)
            .code,
        0);
    assert_int_equal(
        test_params_write(&params_b, IOLINK_IDX_APPLICATION_TAG, 0U, tag_b, sizeof(tag_b) - 1U)
            .code,
        0);
    const iolink_result_t read_a =
        test_params_read(&params_a, IOLINK_IDX_APPLICATION_TAG, 0U, out_a, sizeof(out_a));
    const iolink_result_t read_b =
        test_params_read(&params_b, IOLINK_IDX_APPLICATION_TAG, 0U, out_b, sizeof(out_b));
    assert_int_equal(read_a.code, 0);
    assert_int_equal(read_a.len, sizeof(tag_a) - 1U);
    assert_int_equal(read_b.code, 0);
    assert_int_equal(read_b.len, sizeof(tag_b) - 1U);
    assert_memory_equal(out_a, tag_a, sizeof(tag_a) - 1U);
    assert_memory_equal(out_b, tag_b, sizeof(tag_b) - 1U);
}

/* E3：两个实例各自拥有应用 trait、PD 缓冲区与事件表。主泵、数据 ISR、
 * PD 发布与回调交错执行时，任何一项都不得串到另一个实例。 */
typedef struct
{
    uint8_t pattern;
    bool valid;
    unsigned pd_calls;
    unsigned pd_output_calls;
} isolated_app_t;

static uint64_t isolated_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 1000000ULL;
}

static bool isolated_pd_input(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data)
{
    isolated_app_t* app = (isolated_app_t*) (void*) self;
    app->pd_calls++;
    data[0] = app->pattern;
    data[1] = (uint8_t) (app->pattern ^ 0xFFU);
    return app->valid;
}

static void isolated_pd_output(iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data)
{
    isolated_app_t* app = (isolated_app_t*) (void*) self;
    (void) data;
    app->pd_output_calls++;
}

static void test_two_instances_interleaved_are_isolated(void** state)
{
    (void) state;
    iolink_device_ctx_t dev_a;
    iolink_device_ctx_t dev_b;
    isolated_app_t app_a = {.pattern = 0xA5U, .valid = true};
    isolated_app_t app_b = {.pattern = 0x00U, .valid = false};
    iolink_device_app_t trait_a = {
        .self = (iolink_app_t*) (void*) &app_a,
        .time_us = isolated_time_us,
        .on_pd_input = isolated_pd_input,
        .on_pd_output = isolated_pd_output,
    };
    iolink_device_app_t trait_b = {
        .self = (iolink_app_t*) (void*) &app_b,
        .time_us = isolated_time_us,
        .on_pd_output = isolated_pd_output,
    };
    static const iolink_stack_config_t stack_a = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
        .od_width = 2,
        .min_cycle_time = 10U,
        .pd_in_len = 2U,
        .pd_out_len = 0U,
    };
    static const iolink_stack_config_t stack_b = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
        .od_width = 2,
        .min_cycle_time = 10U,
        .pd_in_len = 2U,
        .pd_out_len = 0U,
    };
    iolink_device_config_t cfg_a = {
        .phy = &g_phy_mock,
        .app = &trait_a,
        .stack = &stack_a,
        .device_info = iolink_test_identity(),
    };
    iolink_device_config_t cfg_b = {
        .phy = &g_phy_mock,
        .app = &trait_b,
        .stack = &stack_b,
        .device_info = iolink_test_identity(),
    };

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&dev_a, &cfg_a), 0);
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&dev_b, &cfg_b), 0);
    move_to_operate_ctx(&dev_a);
    move_to_operate_ctx(&dev_b);
    assert_int_equal(iolink_device_get_state(&dev_a), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(iolink_device_get_state(&dev_b), IOLINK_DLL_STATE_OPERATE);

    /* 握手本身已包含一个 OPERATE 周期：后面的断言只看交错阶段的增量。 */
    const unsigned a_pd_baseline = app_a.pd_calls;
    const unsigned a_out_baseline = app_a.pd_output_calls;
    const unsigned b_out_baseline = app_b.pd_output_calls;

    const uint8_t b_data1[2] = {0x11U, 0x22U};
    const uint8_t b_data2[2] = {0x33U, 0x44U};
    assert_int_equal(iolink_device_pd_input_update(&dev_b, b_data1, sizeof(b_data1), true),
                     IOLINK_DEVICE_PD_OK);
    iolink_device_process(&dev_a);     /* A：回调路径发布 PD-in */
    iolink_device_process_isr(&dev_b); /* B：数据 ISR 不得影响 A */
    assert_int_equal(iolink_device_pd_input_update(&dev_b, b_data2, sizeof(b_data2), false),
                     IOLINK_DEVICE_PD_OK);
    iolink_device_process(&dev_b);     /* B：轮询路径发布 PD-in */
    iolink_device_process_isr(&dev_a); /* A：数据 ISR 不得影响 B */

    /* 回调只在拥有回调的实例上运行（能力位与 trait 都是按实例解析的）。 */
    assert_int_equal(app_a.pd_calls, a_pd_baseline + 1U);
    assert_int_equal(app_a.pd_output_calls, a_out_baseline + 1U);
    assert_int_equal(app_b.pd_calls, 0U);
    assert_int_equal(app_b.pd_output_calls, b_out_baseline + 1U);
    assert_int_equal(iolink_device_pd_input_update(&dev_a, b_data1, sizeof(b_data1), true),
                     IOLINK_DEVICE_PD_ERR_MODE);

    /* PD 发布字（有效位 + 缓冲区）各自独立。 */
    assert_true(test_pd_valid(test_dll(&dev_a)));
    assert_false(test_pd_valid(test_dll(&dev_b)));
    const iolink_dll_main_t* dll_a = test_dll_const(&dev_a);
    const iolink_dll_main_t* dll_b = test_dll_const(&dev_b);
    const uint8_t a_active = test_pd_active(dll_a);
    assert_int_equal(test_pd_in_buf_const(dll_a, a_active)[test_od_width(dll_a)], 0xA5U);
    assert_int_equal(test_pd_in_buf_const(dll_a, a_active)[test_od_width(dll_a) + 1U], 0x5AU);
    const uint8_t b_active = test_pd_active(dll_b);
    assert_int_equal(test_pd_in_buf_const(dll_b, b_active)[test_od_width(dll_b)], 0x33U);
    assert_int_equal(test_pd_in_buf_const(dll_b, b_active)[test_od_width(dll_b) + 1U], 0x44U);

    /* 事件表同样是实例私有的：A 的事件不会被 B 的泵看见或清掉。 */
    iolink_events_ctx_t* events_a = iolink_device_get_events_ctx(&dev_a);
    iolink_events_ctx_t* events_b = iolink_device_get_events_ctx(&dev_b);
    iolink_event_trigger(events_a, IOLINK_EVENTCODE_PV_RANGE_OVERRUN, IOLINK_EVENT_TYPE_WARNING);
    iolink_device_process(&dev_b);
    assert_true(iolink_events_pending(events_a));
    assert_false(iolink_events_pending(events_b));

    /* 一个实例离开 OPERATE 不改变另一个实例的运行时状态与回调节奏。 */
    const unsigned a_pd_calls = app_a.pd_calls;
    const unsigned b_pd_calls = app_b.pd_calls;
    test_dll_set_state(test_dll(&dev_b), IOLINK_DLL_STATE_PREOPERATE);
    iolink_device_process(&dev_a);
    iolink_device_process(&dev_b);
    assert_int_equal(iolink_device_get_state(&dev_a), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(iolink_device_get_state(&dev_b), IOLINK_DLL_STATE_PREOPERATE);
    assert_int_equal(app_a.pd_calls, a_pd_calls + 1U);
    assert_int_equal(app_b.pd_calls, b_pd_calls);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_device_context_api_initializes_two_configs),
        cmocka_unit_test(test_parameter_contexts_keep_writable_tags_isolated),
        cmocka_unit_test(test_two_instances_interleaved_are_isolated),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
