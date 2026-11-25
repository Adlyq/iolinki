/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_device.c
 * @brief 顶层设备 API（device.h）的单元测试：过程数据边界、
 *        PD-valid 标志、复位投递与内省。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/device.h"
#include "iolinki/events.h"
#include "iolinki/isdu.h"
#include "dll_access.h"
#include "test_helpers.h"
#include "test_null.h"

static int g_reset_count;
static iolink_reset_type_t g_last_reset;
static int g_reset_sentinel;
static iolink_app_t* IOLINK_NULLABLE g_reset_self;

static void device_reset_handler(iolink_app_t* IOLINK_NULLABLE self, iolink_reset_type_t type)
{
    g_reset_self = self;
    g_reset_count++;
    g_last_reset = type;
}

static iolink_app_t* IOLINK_NULLABLE g_phy_self_seen;

static int g_record_init_calls;

static int record_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    g_phy_self_seen = self;
    g_record_init_calls++;
    return 0;
}

static void record_phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static iolink_device_config_t make_device_config(iolink_stack_config_t* stack,
                                                 iolink_phy_api_t* phy)
{
    iolink_device_config_t config;

    (void) memset(&config, 0, sizeof(config));
    (void) memset(stack, 0, sizeof(*stack));
    (void) memset(phy, 0, sizeof(*phy));
    config.phy = phy;
    config.app = iolink_test_default_app();
    config.device_info = iolink_test_identity();
    stack->m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack->pd_in_len = 2U;
    stack->pd_out_len = 2U;
    stack->od_width = 1U;
    config.stack = stack;
    return config;
}

static void init_device(iolink_test_device_t* dev, iolink_m_seq_type_t type, uint8_t pd_in,
                        uint8_t pd_out)
{
    iolink_stack_config_t config = {0};
    config.m_seq_type = type;
    config.pd_in_len = pd_in;
    config.pd_out_len = pd_out;
    /* 设备必须显式给出 OD 宽度；这里沿用旧库内推导的值
     * （TYPE_1_2 → 2、TYPE_1_V → 8、TYPE_2_V → 2、其余 → 1）。 */
    switch (type) {
        case IOLINK_M_SEQ_TYPE_1_2:
            config.od_width = 2U;
            break;
        case IOLINK_M_SEQ_TYPE_1_V:
            config.od_width = 8U;
            break;
        case IOLINK_M_SEQ_TYPE_2_V:
            config.od_width = 2U;
            break;
        default:
            config.od_width = 1U;
            break;
    }

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(dev, &config, NULL), 0);
}

static void test_device_init_rejects_null(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t config;
    (void) memset(&config, 0, sizeof(config));

    assert_int_equal(iolink_device_init(TEST_NULL(iolink_device_ctx_t*), &config),
                     IOLINK_DEVICE_INIT_ERR_NULL);
    assert_int_equal(iolink_device_init(&ctx, TEST_NULL(const iolink_device_config_t*)),
                     IOLINK_DEVICE_INIT_ERR_NULL);
}

static void test_device_init_requires_device_info(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    phy.init = record_phy_init;
    phy.set_mode = record_phy_set_mode;
    g_record_init_calls = 0;

    /* 设备没有默认身份：缺 device_info 就是配置错误，不能退回臆造的标识，
     * 也不能先驱动 PHY。 */
    config.device_info = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_DEVICE_INFO);
    assert_int_equal(iolink_device_get_phy_error(&ctx), 0);
    assert_int_equal(g_record_init_calls, 0);

    config = make_device_config(&stack, &phy);
    phy.init = record_phy_init;
    phy.set_mode = record_phy_set_mode;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
    /* 阳性对照：被接受的配置确实驱动了一次 PHY init。 */
    assert_int_equal(g_record_init_calls, 1);
}

static void test_device_init_rejects_null_phy_and_stack(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* phy/stack 是指针后，缺一个就必须在解引用之前拒绝。 */
    config.phy = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_NULL);

    config = make_device_config(&stack, &phy);
    config.stack = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_NULL);
}

static void test_device_init_rejects_invalid_config(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t config;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;

    (void) memset(&ctx, 0, sizeof(ctx));

    config = make_device_config(&stack, &phy);
    stack.m_seq_type = (iolink_m_seq_type_t) 10; /* > IOLINK_M_SEQ_TYPE_MAX */
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE);

    config = make_device_config(&stack, &phy);
    stack.pd_in_len = IOLINK_PD_IN_MAX_SIZE + 1U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_PD_IN_LEN);

    config = make_device_config(&stack, &phy);
    stack.pd_out_len = IOLINK_PD_OUT_MAX_SIZE + 1U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_PD_OUT_LEN);

    config = make_device_config(&stack, &phy);
    stack.od_width = 3U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_OD_WIDTH);

    config = make_device_config(&stack, &phy);
    stack.od_width = IOLINK_OD_MAX_SIZE + 1U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_OD_CAPACITY);
}

static int g_phy_init_calls;

static int failing_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    g_phy_init_calls++;
    return -7; /* 驱动私有错误码 */
}

static void test_device_init_maps_phy_error(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    phy.init = failing_phy_init;
    g_phy_init_calls = 0;

    /* 驱动错误不得冒充配置错误：对外统一映射。 */
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_PHY);
    assert_int_equal(g_phy_init_calls, 1);
    /* 默认日志是静默的，原始码必须能从上下文取回。 */
    assert_int_equal(iolink_device_get_phy_error(&ctx), -7);
}

static void test_device_init_clears_stale_phy_error(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 上一次尝试留下的驱动码不得被读成这一次的结果。 */
    (void) memset(&ctx, 0xFF, sizeof(ctx));
    config.app = iolink_test_app_without_clock(); /* 校验阶段失败，未触及 PHY */
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_TIME);
    assert_int_equal(iolink_device_get_phy_error(&ctx), 0);
}

static void test_device_forwards_phy_self(void** state)
{
    (void) state;
    static int phy_ctx;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 库必须把 config.phy.self 原样交给 PHY 回调，而不是换成 app->self。 */
    phy.init = record_phy_init;
    phy.set_mode = record_phy_set_mode;
    phy.self = (iolink_app_t * IOLINK_NULLABLE) & phy_ctx;

    g_phy_self_seen = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
    assert_ptr_equal(g_phy_self_seen, (iolink_app_t * IOLINK_NULLABLE) & phy_ctx);
    assert_ptr_not_equal(g_phy_self_seen, config.app->self);
}

static void test_device_binds_instance_context(void** state)
{
    (void) state;
    static int sentinel;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_test_device_t dev;

    app.self = (iolink_app_t * IOLINK_NULLABLE) & sentinel;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, &app), IOLINK_DEVICE_INIT_OK);

    /* 设备层必须把同一个实例指针交给时钟、ISDU 与 DS 的 OD 钩子；
       否则 OD HANDLER 会收到 NULL 并回 0x11。 */
    assert_ptr_equal(test_clock_const(test_dll_const(&dev.ctx))->self,
                     (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_ptr_equal(test_dll_isdu(&dev.ctx)->od_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_ptr_equal(test_dll(&dev.ctx)->ds.self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
#if IOLINK_FEATURE_DATA_STORAGE
    assert_ptr_equal(test_dll(&dev.ctx)->ds.flag_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
#endif
#if IOLINK_FEATURE_EVENTS
    assert_ptr_equal(test_events_ctx_const(test_dll_const(&dev.ctx))->clock->self,
                     (iolink_app_t * IOLINK_NULLABLE) & sentinel);
#endif
}

static void test_device_init_rejection_clears_stale_phy_error(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 上一次尝试留下的驱动码不得被读成这一次的结果（ERR_APP 早退同样如此）。 */
    (void) memset(&ctx, 0xFF, sizeof(ctx));
    config.app = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_APP);
    assert_int_equal(iolink_device_get_phy_error(&ctx), 0);
}

static void test_device_init_validates_config_not_context(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 未初始化上下文中的值不得参与校验：只有
     * 调用者提供的配置才是权威来源。 */
    (void) memset(&ctx, 0, sizeof(ctx));
    test_set_m_seq_type(test_dll(&ctx), 7U);
    test_set_pd_in_len(test_dll(&ctx), IOLINK_PD_IN_MAX_SIZE + 1U);
    test_set_pd_out_len(test_dll(&ctx), IOLINK_PD_OUT_MAX_SIZE + 1U);
    test_set_od_width(test_dll(&ctx), 3U);

    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
}

static void test_device_init_accepts_valid_config(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_stack_config_t stack = {0};

    setup_mock_phy();

    /* Type 2_V 的 PD 上限，配合应用侧的 1 字节 OD。 */
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.pd_in_len = IOLINK_PD_IN_MAX_SIZE;
    stack.pd_out_len = IOLINK_PD_OUT_MAX_SIZE;
    stack.od_width = 1U;

    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, NULL), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_get_pd_in_len(&dev.ctx), IOLINK_PD_IN_MAX_SIZE);
    assert_int_equal(iolink_device_get_pd_out_len(&dev.ctx), IOLINK_PD_OUT_MAX_SIZE);

#if (IOLINK_PD_IN_MAX_SIZE >= 28U) && (IOLINK_PD_OUT_MAX_SIZE >= 2U)
    /* 不对称的 PD 尺寸必须能被独立接受。 */
    stack = (iolink_stack_config_t){0};
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.pd_in_len = 28U;
    stack.pd_out_len = 2U;
    stack.od_width = 1U;

    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, NULL), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_get_pd_in_len(&dev.ctx), 28U);
    assert_int_equal(iolink_device_get_pd_out_len(&dev.ctx), 2U);
#endif
}

static void test_device_pd_input_bounds(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_2, 2U, 0U);

    const uint8_t data[IOLINK_PD_IN_MAX_SIZE + 1U] = {0};

    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, TEST_NULL(const uint8_t*), 2U, true),
                     IOLINK_DEVICE_PD_ERR_ARG);
    assert_int_equal(iolink_device_pd_input_update(TEST_NULL(iolink_device_ctx_t*), data, 2U, true),
                     IOLINK_DEVICE_PD_ERR_ARG);
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, data, sizeof(data), true),
                     IOLINK_DEVICE_PD_ERR_LEN);

    const uint8_t pd[2] = {0x11U, 0x22U};
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, pd, sizeof(pd), true),
                     IOLINK_DEVICE_PD_OK);
    assert_int_equal(test_pd_in_len(test_dll(&dev.ctx)), 2U);
    assert_memory_equal(
        test_pd_in_buf_const(test_dll(&dev.ctx), test_pd_active(test_dll(&dev.ctx))) +
            test_od_width(test_dll(&dev.ctx)),
        pd, sizeof(pd));
}

static void test_device_pd_valid_flag(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_2, 2U, 0U);

    const uint8_t pd[2] = {0xAAU, 0xBBU};
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, pd, sizeof(pd), false), 0);
    assert_false(test_pd_valid(test_dll(&dev.ctx)));

    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, pd, sizeof(pd), true), 0);
    assert_true(test_pd_valid(test_dll(&dev.ctx)));
}

static void test_device_pd_output_read(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_V, 2U, 3U);

    test_dll(&dev.ctx)->pd_out[0] = 0x01U;
    test_dll(&dev.ctx)->pd_out[1] = 0x02U;
    test_dll(&dev.ctx)->pd_out[2] = 0x03U;

    uint8_t out[4] = {0};
    assert_int_equal(iolink_device_pd_output_read(&dev.ctx, out, 2U), 2);
    assert_int_equal(out[0], 0x01U);
    assert_int_equal(out[1], 0x02U);

    (void) memset(out, 0, sizeof(out));
    assert_int_equal(iolink_device_pd_output_read(&dev.ctx, out, sizeof(out)), 3);
    assert_memory_equal(out, test_dll_const(&dev.ctx)->pd_out, 3U);

    assert_int_equal(iolink_device_pd_output_read(&dev.ctx, TEST_NULL(uint8_t*), 1U), -1);
}

static void test_device_applies_isr_pd_out_handoff(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_V, 2U, 2U);
    const uint8_t published[2] = {0xC1U, 0xD2U};

    /* ISR 完全消费（CONSUME）的帧不会进入邮箱：PD-out 只经快照交接。
     * 模拟 ISR 发布快照后，主泵必须把它应用为设备可见的 pd_out。 */
    test_pd_out_publish(test_dll(&dev.ctx), published, sizeof(published));
    iolink_device_process(&dev.ctx);

    uint8_t out[2] = {0U, 0U};
    assert_int_equal(iolink_device_pd_output_read(&dev.ctx, out, sizeof(out)), 2);
    assert_memory_equal(out, published, sizeof(published));
    assert_memory_equal(test_dll_const(&dev.ctx)->pd_out, published, sizeof(published));
}

/* 调用方只请求前 len 个字节时必须只拷贝 len，且成功返回一次；同一代不会
 * 被重复应用。 */
static void test_pd_out_take_partial_length(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_V, 2U, 2U);
    const uint8_t published[4] = {0x10U, 0x20U, 0x30U, 0x40U};
    uint8_t out[4] = {0xEEU, 0xEEU, 0xEEU, 0xEEU};

    test_pd_out_publish(test_dll(&dev.ctx), published, sizeof(published));
    assert_int_equal(test_pd_out_take(test_dll(&dev.ctx), out, 2U), 2U);
    assert_int_equal(out[0], published[0]);
    assert_int_equal(out[1], published[1]);
    assert_int_equal(out[2], 0xEEU);
    assert_int_equal(out[3], 0xEEU);

    /* 同一代已应用：不重复拷贝。 */
    assert_int_equal(test_pd_out_take(test_dll(&dev.ctx), out, 2U), 0U);
    assert_int_equal(out[0], published[0]);
}

/* 两帧都未消费时，后一帧覆盖前一帧的未发布槽位：主泵只看到最新 PD-out。 */
static void test_pd_out_take_latest_wins(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_V, 2U, 2U);
    iolink_dll_main_t* dll = test_dll(&dev.ctx);
    const uint8_t first[2] = {0x01U, 0x02U};
    const uint8_t second[2] = {0xA1U, 0xA2U};

    test_pd_out_publish(dll, first, sizeof(first));
    test_pd_out_publish(dll, second, sizeof(second));
    iolink_device_process(&dev.ctx);

    uint8_t out[2] = {0U, 0U};
    assert_int_equal(iolink_device_pd_output_read(&dev.ctx, out, sizeof(out)), 2);
    assert_memory_equal(out, second, sizeof(second));
}

static void test_device_process_without_config_is_safe(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_stack_config_t stack = {0};
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, &app), 0);

    /* A zeroed context whose configuration was never bound must not make the
     * main pump dereference config through the reset path. */
    dev.ctx.config = NULL;
    test_dll_isdu(&dev.ctx)->reset_pending = true;
    iolink_device_process(&dev.ctx);
    assert_true(test_dll_isdu(&dev.ctx)->reset_pending);
}

static void test_device_reset_without_handler(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_stack_config_t stack = {0};
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, &app), 0);

    /* No on_reset in the trait: the request is consumed and nothing runs. */
    test_dll_isdu(&dev.ctx)->reset_pending = true;
    test_dll_isdu(&dev.ctx)->app_reset_pending = true;
    iolink_device_process(&dev.ctx);
    assert_false(test_dll_isdu(&dev.ctx)->reset_pending);
    assert_false(test_dll_isdu(&dev.ctx)->app_reset_pending);
}

static void test_device_reset_handler(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_stack_config_t stack = {0};
    static iolink_device_app_t app = {
        .time_us = iolink_test_time_us,
        .on_reset = device_reset_handler,
    };

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    app.self = (iolink_app_t * IOLINK_NULLABLE) & g_reset_sentinel;
    assert_int_equal(iolink_test_device_init(&dev, &stack, &app), 0);

    g_reset_count = 0;
    g_reset_self = NULL;
    g_last_reset = IOLINK_RESET_APPLICATION;
    test_dll_isdu(&dev.ctx)->reset_pending = true;
    iolink_device_process(&dev.ctx);
    assert_int_equal(g_reset_count, 1);
    assert_int_equal(g_last_reset, IOLINK_RESET_DEVICE);
    assert_ptr_equal(g_reset_self, (iolink_app_t * IOLINK_NULLABLE) & g_reset_sentinel);

    test_dll_isdu(&dev.ctx)->app_reset_pending = true;
    iolink_device_process(&dev.ctx);
    assert_int_equal(g_reset_count, 2);
    assert_int_equal(g_last_reset, IOLINK_RESET_APPLICATION);
    assert_ptr_equal(g_reset_self, (iolink_app_t * IOLINK_NULLABLE) & g_reset_sentinel);
}

static void test_device_introspection(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_2_V, 2U, 3U);

    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(iolink_device_get_m_seq_type(&dev.ctx), IOLINK_M_SEQ_TYPE_2_V);
#if IOLINK_COM == 1
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM1);
#elif IOLINK_COM == 2
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM2);
#else
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM3);
#endif
    assert_int_equal(iolink_device_get_pd_in_len(&dev.ctx), 2U);
    assert_int_equal(iolink_device_get_pd_out_len(&dev.ctx), 3U);
    assert_int_equal(iolink_device_get_phy_mode(&dev.ctx), IOLINK_PHY_MODE_SIO);
    assert_non_null(iolink_device_get_events_ctx(&dev.ctx));
    assert_non_null(iolink_device_get_ds_ctx(&dev.ctx));
}

/* COM 是编译期常量：设备 getter 返回 IOLINK_COM，配置侧没有覆盖入口。 */
static void test_device_baudrate_is_compiled(void** state)
{
    (void) state;
    iolink_stack_config_t config = {0};
    config.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    config.od_width = 2U;
    config.pd_in_len = 2U;
    config.pd_out_len = 2U;

    iolink_test_device_t dev;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
#if IOLINK_COM == 1
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM1);
#elif IOLINK_COM == 2
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM2);
#else
    assert_int_equal(iolink_device_get_baudrate(&dev.ctx), IOLINK_BAUDRATE_COM3);
#endif
}

/* 初始化时即建立 DS 镜像和校验和，即使没有已持久化的镜像也是如此，
 * 因此 Data_Storage_Size (0x0003/3) 与
 * Parameter_Checksum (0x0003/4) 在首次上传之前就已有效。 */
static void test_device_init_builds_ds_image(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_stack_config_t stack = {0};
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.pd_in_len = 2U;
    stack.pd_out_len = 2U;
    stack.od_width = 1U;

    setup_mock_phy();
    will_return(mock_phy_init, 0);

    (void) memset(&dev, 0, sizeof(dev));
    dev.cfg.phy = &g_phy_mock;
    dev.cfg.app = iolink_test_default_app();
    dev.cfg.device_info = iolink_test_identity();
    dev.stack = stack;
    dev.cfg.stack = &dev.stack;
    dev.cfg.od = test_default_tag_od();
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_OK);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);
    assert_true(ds->image_len > 0U);
}

/* 当 ISDU 传输空闲时，iolink_device_process() 会驱动事件状态机，
 * 无需应用调用 iolink_events_process()。 */
static void test_device_process_pumps_events(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    init_device(&dev, IOLINK_M_SEQ_TYPE_0, 0U, 0U);

    iolink_events_ctx_t* evt = iolink_device_get_events_ctx(&dev.ctx);
    iolink_event_trigger(evt, 0x1000U, IOLINK_EVENT_TYPE_ERROR);
    iolink_event_clear(evt, 0x1000U);

    /* 在 50 ms 的最短出现窗口内，消失仍保持推迟；
       泵只输出 "appears" 条目。 */
    iolink_device_process(&dev.ctx);
    iolink_event_t ev;
    assert_true(iolink_events_pop(evt, &ev));
    assert_int_equal(ev.mode, IOLINK_EVENT_MODE_APPEARS);
    assert_false(iolink_events_pop(evt, &ev));

    /* 窗口之后，泵会自行输出消失事件。 */
    test_clock_advance_ms(60U);
    iolink_device_process(&dev.ctx);
    assert_true(iolink_events_pop(evt, &ev));
    assert_int_equal(ev.mode, IOLINK_EVENT_MODE_DISAPPEARS);
}

/* od_width 没有推导：0 在初始化阶段被拒绝，显式给出的宽度原样进入
 * DLL 布局（DPP1 的 M-sequenceCapability 也按它编码）。 */
static void test_device_od_width_required(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 没有由 M-sequence 类型推导的路径：缺 od_width 就是配置错误。 */
    stack.od_width = 0U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_OD_WIDTH);

    /* 显式给出的宽度原样进入 DLL 布局（TYPE_1_2 固定为 0/0 PD、2 OD）。 */
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_1_2;
    stack.od_width = 2U;
    stack.pd_in_len = 0U;
    stack.pd_out_len = 0U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(test_od_width(test_dll(&ctx)), 2U);

    /* TYPE_2_V 是可变的：应用选 8 字节就按 8 字节布线，
     * DPP1 的 M-sequenceCapability 也随之编码 OPERATE code 6。 */
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 8U;
    stack.pd_in_len = 2U;
    stack.pd_out_len = 2U;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(test_od_width(test_dll(&ctx)), 8U);
    /* 0x01 = 支持 ISDU，bits1-3 = code 6（TYPE_2_V / 8 字节 OD）。 */
    assert_int_equal(iolink_isdu_direct_param_page1_octet(test_dll_isdu(&ctx), 0x03U), 0x0DU);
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
        cmocka_unit_test(test_device_init_rejects_null),
        cmocka_unit_test(test_device_init_requires_device_info),
        cmocka_unit_test(test_device_init_rejects_null_phy_and_stack),
        cmocka_unit_test(test_device_init_rejects_invalid_config),
        cmocka_unit_test(test_device_init_maps_phy_error),
        cmocka_unit_test(test_device_init_clears_stale_phy_error),
        cmocka_unit_test(test_device_init_rejection_clears_stale_phy_error),
        cmocka_unit_test(test_device_init_validates_config_not_context),
        cmocka_unit_test(test_device_forwards_phy_self),
        cmocka_unit_test(test_device_binds_instance_context),
        cmocka_unit_test(test_device_init_accepts_valid_config),
        cmocka_unit_test(test_device_pd_input_bounds),
        cmocka_unit_test(test_device_pd_valid_flag),
        cmocka_unit_test(test_device_pd_output_read),
        cmocka_unit_test(test_device_applies_isr_pd_out_handoff),
        cmocka_unit_test(test_pd_out_take_partial_length),
        cmocka_unit_test(test_pd_out_take_latest_wins),
        cmocka_unit_test(test_device_process_without_config_is_safe),
        cmocka_unit_test(test_device_reset_without_handler),
        cmocka_unit_test(test_device_reset_handler),
        cmocka_unit_test(test_device_introspection),
        cmocka_unit_test(test_device_baudrate_is_compiled),
        cmocka_unit_test(test_device_od_width_required),
        cmocka_unit_test(test_device_init_builds_ds_image),
        cmocka_unit_test(test_device_process_pumps_events),
    };
    return cmocka_run_group_tests(tests, group_setup, group_teardown);
}
