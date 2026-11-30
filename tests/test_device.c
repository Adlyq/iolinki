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
#include "od_internal.h"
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

static void test_device_init_hands_app_instance_to_phy(void** state)
{
    (void) state;
    static int app_cell;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_device_ctx_t ctx;
    iolink_stack_config_t stack;
    iolink_phy_api_t phy;
    iolink_device_config_t config = make_device_config(&stack, &phy);

    /* 早期 PHY 初始化还没有 DLL 时钟绑定，库必须把 config.app->self
     * （唯一权威应用实例）交给它；PHY vtable 不再有自己的 self。 */
    phy.init = record_phy_init;
    phy.set_mode = record_phy_set_mode;
    app.self = (iolink_app_t * IOLINK_NULLABLE) & app_cell;
    config.app = &app;
    g_phy_self_seen = NULL;
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_OK);
    assert_ptr_equal(g_phy_self_seen, (iolink_app_t * IOLINK_NULLABLE) & app_cell);
    assert_ptr_equal(g_phy_self_seen, app.self);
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

    /* 设备层必须把同一个实例单元引用交给时钟、ISDU 与 DS 的 OD 钩子；
       否则 OD HANDLER 会收到 NULL 并回 0x11。断言引用本身与其解引用值。 */
    assert_ptr_equal(test_clock_const(test_dll_const(&dev.ctx))->self_ref, &app.self);
    assert_ptr_equal(*test_clock_const(test_dll_const(&dev.ctx))->self_ref,
                     (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_ptr_equal(test_dll_isdu(&dev.ctx)->od_self_ref, &app.self);
    assert_ptr_equal(*test_dll_isdu(&dev.ctx)->od_self_ref,
                     (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_ptr_equal(test_dll(&dev.ctx)->ds.self_ref, &app.self);
    assert_ptr_equal(*test_dll(&dev.ctx)->ds.self_ref, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
#if IOLINK_FEATURE_DATA_STORAGE
    /* flag 通知复用同一个单元引用，不再保留第二份可漂移的副本。 */
    assert_null(test_dll(&dev.ctx)->ds.flag_persist);
#endif
#if IOLINK_FEATURE_EVENTS
    assert_ptr_equal(test_events_ctx_const(test_dll_const(&dev.ctx))->clock->self_ref, &app.self);
    assert_ptr_equal(*test_events_ctx_const(test_dll_const(&dev.ctx))->clock->self_ref,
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

/* -------------------------------------------------------------------------
 * S12：单一实例单元与 device_get_od_ctx 的真实读写行为
 * ------------------------------------------------------------------------- */

/* 一个带 validate/on_change 的应用表项：值落在应用变量里。 */
static uint16_t g_od_scalar;
static unsigned g_od_validate_calls;
static unsigned g_od_change_calls;
/* 钩子实际收到的实例单元：用来断言 self 没有被丢弃、替换或伪造。 */
static iolink_app_t* IOLINK_NULLABLE g_od_validate_self;
static iolink_app_t* IOLINK_NULLABLE g_od_change_self;

static iolink_result_t device_od_validate(iolink_app_t* IOLINK_NULLABLE self,
                                          const iolink_od_entry_t* entry, const uint8_t* data,
                                          size_t len)
{
    (void) entry;
    (void) data;
    g_od_validate_self = self;
    g_od_validate_calls++;
    return iolink_result_ok((uint16_t) len);
}

static void device_od_change(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                             const uint8_t* data, size_t len)
{
    (void) entry;
    (void) data;
    (void) len;
    g_od_change_self = self;
    g_od_change_calls++;
}

static const iolink_od_entry_t k_device_od_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(0x0200U, &g_od_scalar, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 7U, "DeviceOdScalar",
                             device_od_validate, device_od_change),
};

/* 成功后：访问器取得的视图能真实读写，并把钩子交给同一个应用实例单元。 */
static void test_device_get_od_ctx_reads_and_writes_through_hooks(void** state)
{
    (void) state;
    static int sentinel;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_od_app_t od = {.entries = k_device_od_entries,
                          .count = sizeof(k_device_od_entries) / sizeof(k_device_od_entries[0])};
    iolink_test_device_t dev;

    app.self = (iolink_app_t * IOLINK_NULLABLE) & sentinel;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    stack.pd_in_len = 0U;
    stack.pd_out_len = 0U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, &stack, &app, &od),
                     IOLINK_DEVICE_INIT_OK);

    iolink_od_ctx_t view = {0};
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);
    /* 引用指向设备的唯一本体单元，不是复制出来的值。 */
    assert_ptr_equal(view.app, &od);
    assert_ptr_equal(view.self_ref, &app.self);
    assert_ptr_equal(*view.self_ref, (iolink_app_t * IOLINK_NULLABLE) & sentinel);

    iolink_od_entry_t entry;
    assert_true(iolink_result_succeeded(iolink_od_find(&od, 0x0200U, 0U, &entry, NULL)));

    /* 真实读：默认值经表项编解码。 */
    uint8_t buf[2] = {0U};
    g_od_scalar = 7U;
    const iolink_result_t read = iolink_od_read_value(&view, &entry, 0U, buf, sizeof(buf));
    assert_true(iolink_result_succeeded(read));
    assert_int_equal(read.len, 2U);
    assert_int_equal((buf[0] << 8) | buf[1], 7U);

    /* 真实写：经 validate/on_change，值落到应用变量。 */
    const uint8_t wire[2] = {0x12U, 0x34U};
    g_od_validate_calls = 0U;
    g_od_change_calls = 0U;
    g_od_validate_self = NULL;
    g_od_change_self = NULL;
    assert_true(iolink_result_succeeded(iolink_od_write_value(&view, &entry, 0U, wire, 2U)));
    assert_int_equal(g_od_validate_calls, 1U);
    assert_int_equal(g_od_change_calls, 1U);
    assert_int_equal(g_od_scalar, 0x1234U);

    /* 钩子收到的是同一个应用实例单元（不是 NULL 也不是副本）：
     * 直接断言回调实参，而不是只看 view.self_ref 的地址。 */
    assert_ptr_equal(g_od_validate_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_ptr_equal(g_od_change_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);

    /* 钩子看到的是同一个应用实例单元（不是 NULL 也不是副本）。 */
    assert_ptr_equal(view.self_ref, &app.self);
}

/* 失败契约：参数错误、未初始化上下文、无应用 OD 都必须清空 out。 */
static void test_device_get_od_ctx_rejects_and_clears(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_od_ctx_t view;

    /* 参数错误。 */
    (void) memset(&ctx, 0, sizeof(ctx));
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&ctx, TEST_NULL(iolink_od_ctx_t*)),
                     IOLINK_RESULT_INVALID);
    /* ctx 为 NULL 的分支同样必须清空 out：立刻断言，后面的 memset 不能替它作证。 */
    assert_int_equal(iolink_device_get_od_ctx(TEST_NULL(const iolink_device_ctx_t*), &view),
                     IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);
    /* 未初始化（零初始化）上下文：可访问状态不存在。 */
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&ctx, &view), IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);

    /* 初始化成功但没有应用 OD：声明式 NOT_HANDLED，仍清空 out。 */
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_device_ctx_t bare;
    iolink_phy_api_t phy;
    iolink_device_config_t cfg = make_device_config(&stack, &phy);
    app.self = NULL;
    cfg.app = &app;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    cfg.od = NULL; /* 本题场景：设备没有应用对象字典 */
    will_return(mock_phy_init, 0);
    phy.init = mock_phy_init;
    assert_int_equal(iolink_device_init(&bare, &cfg), IOLINK_DEVICE_INIT_OK);
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&bare, &view), IOLINK_RESULT_NOT_HANDLED);
    assert_null(view.app);
    assert_null(view.self_ref);
}

/* 初始化失败（含成功后的失败重 init）必须撤销可访问状态。 */
static void test_device_failed_init_revokes_accessible_state(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_od_app_t od = {.entries = k_device_od_entries, .count = 1U};
    iolink_test_device_t dev;
    iolink_od_ctx_t view;

    app.self = NULL;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, &stack, &app, &od),
                     IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);

    /* 同一上下文上的失败重 init：错误配置被拒绝，旧可访问状态不得保留。 */
    dev.cfg.app = NULL;
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_ERR_APP);
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);
}

static void test_device_phy_failed_reinit_revokes_accessible_state(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_od_app_t od = {.entries = k_device_od_entries, .count = 1U};
    iolink_test_device_t dev;
    iolink_od_ctx_t view;
    iolink_phy_api_t failing_phy = g_phy_mock;

    app.self = NULL;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, &stack, &app, &od),
                     IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);

    failing_phy.init = failing_phy_init;
    dev.cfg.phy = &failing_phy;
    g_phy_init_calls = 0;
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_ERR_PHY);
    assert_int_equal(g_phy_init_calls, 1);

    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);
}

/* 合法 *cell == NULL：回调收到 NULL，不是初始化失败。 */
static void test_device_null_instance_cell_is_legal(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_od_app_t od = {.entries = k_device_od_entries, .count = 1U};
    iolink_test_device_t dev;
    iolink_od_ctx_t view;

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, &stack, &app, &od),
                     IOLINK_DEVICE_INIT_OK);

    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);
    /* 引用存在、目标为 NULL：明确的"无实例"，不是缺失绑定。 */
    assert_ptr_equal(view.self_ref, &app.self);
    assert_null(*view.self_ref);

    /* 同一情形下真实写入：钩子收到的是声明的 NULL 目标，而不是被丢弃的
     * self 或某个替代实例。 */
    iolink_od_entry_t entry;
    assert_true(iolink_result_succeeded(iolink_od_find(&od, 0x0200U, 0U, &entry, NULL)));
    const uint8_t wire[2] = {0xABU, 0xCDU};
    g_od_validate_calls = 0U;
    g_od_change_calls = 0U;
    g_od_validate_self = (iolink_app_t * IOLINK_NULLABLE) & entry;
    g_od_change_self = (iolink_app_t * IOLINK_NULLABLE) & entry;
    assert_true(iolink_result_succeeded(iolink_od_write_value(&view, &entry, 0U, wire, 2U)));
    assert_int_equal(g_od_validate_calls, 1U);
    assert_int_equal(g_od_change_calls, 1U);
    assert_null(g_od_validate_self);
    assert_null(g_od_change_self);
    assert_int_equal(g_od_scalar, 0xABCDU);
}

/* 两个设备实例各有自己的应用单元引用：clock 与 OD 钩子不得串用。 */
static uint16_t g_od_pair_a;
static uint16_t g_od_pair_b;
static iolink_app_t* IOLINK_NULLABLE g_od_hook_cell_a;
static iolink_app_t* IOLINK_NULLABLE g_od_hook_cell_b;

/* 每个实例自己的时钟钩子：记录收到的单元，并返回单调递增的时间。 */
static iolink_app_t* IOLINK_NULLABLE g_clock_cell_a;
static iolink_app_t* IOLINK_NULLABLE g_clock_cell_b;
static unsigned g_clock_calls_a;
static unsigned g_clock_calls_b;
static uint64_t g_clock_us;

static uint64_t pair_clock_a(iolink_app_t* IOLINK_NULLABLE self)
{
    g_clock_cell_a = self;
    g_clock_calls_a++;
    g_clock_us += 1000U;
    return g_clock_us;
}

static uint64_t pair_clock_b(iolink_app_t* IOLINK_NULLABLE self)
{
    g_clock_cell_b = self;
    g_clock_calls_b++;
    g_clock_us += 1000U;
    return g_clock_us;
}

static iolink_result_t pair_read_a(iolink_app_t* IOLINK_NULLABLE self,
                                   const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    g_od_hook_cell_a = self;
    return iolink_od_encode(entry, g_od_pair_a, out, cap);
}

static iolink_result_t pair_read_b(iolink_app_t* IOLINK_NULLABLE self,
                                   const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    g_od_hook_cell_b = self;
    return iolink_od_encode(entry, g_od_pair_b, out, cap);
}

static const iolink_od_entry_t k_pair_entries_a[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0210U, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "PairA", pair_read_a,
                             NULL, NULL, NULL),
};
static const iolink_od_entry_t k_pair_entries_b[] = {
    IOLINK_OD_HANDLER_SCALAR(0x0211U, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "PairB", pair_read_b,
                             NULL, NULL, NULL),
};

static void test_device_two_instances_do_not_cross(void** state)
{
    (void) state;
    static int cell_a;
    static int cell_b;
    static iolink_device_app_t app_a = {.time_us = iolink_test_time_us};
    static iolink_device_app_t app_b = {.time_us = iolink_test_time_us};
    iolink_od_app_t od_a = {.entries = k_pair_entries_a, .count = 1U};
    iolink_od_app_t od_b = {.entries = k_pair_entries_b, .count = 1U};
    iolink_stack_config_t stack_a = {0};
    iolink_stack_config_t stack_b = {0};
    iolink_test_device_t dev_a;
    iolink_test_device_t dev_b;

    app_a.self = (iolink_app_t * IOLINK_NULLABLE) & cell_a;
    app_b.self = (iolink_app_t * IOLINK_NULLABLE) & cell_b;
    app_a.time_us = pair_clock_a;
    app_b.time_us = pair_clock_b;
    stack_a.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack_a.od_width = 1U;
    stack_b.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack_b.od_width = 1U;

    g_clock_cell_a = NULL;
    g_clock_cell_b = NULL;
    g_clock_calls_a = 0U;
    g_clock_calls_b = 0U;
    g_clock_us = 1000000U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev_a, &stack_a, &app_a, &od_a),
                     IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_test_device_init_with_od(&dev_b, &stack_b, &app_b, &od_b),
                     IOLINK_DEVICE_INIT_OK);

    /* 每个实例的 clock 与 OD 引用指向各自的单元。 */
    assert_ptr_equal(test_clock_const(test_dll_const(&dev_a.ctx))->self_ref, &app_a.self);
    assert_ptr_equal(test_clock_const(test_dll_const(&dev_b.ctx))->self_ref, &app_b.self);
    assert_ptr_not_equal(test_clock_const(test_dll_const(&dev_a.ctx))->self_ref,
                         test_clock_const(test_dll_const(&dev_b.ctx))->self_ref);

    /* 真实触发两个 clock：初始化已调用过各自回调，这里再驱动一次主泵。 */
    assert_true(g_clock_calls_a > 0U);
    assert_true(g_clock_calls_b > 0U);
    assert_ptr_equal(g_clock_cell_a, (iolink_app_t * IOLINK_NULLABLE) & cell_a);
    assert_ptr_equal(g_clock_cell_b, (iolink_app_t * IOLINK_NULLABLE) & cell_b);

    const unsigned calls_a = g_clock_calls_a;
    const unsigned calls_b = g_clock_calls_b;
    (void) iolink_device_process(&dev_a.ctx);
    /* A 的主泵只经由 A 的钩子取时，B 的计数不动。 */
    assert_true(g_clock_calls_a > calls_a);
    assert_int_equal(g_clock_calls_b, calls_b);
    (void) iolink_device_process(&dev_b.ctx);
    assert_true(g_clock_calls_b > calls_b);
    assert_ptr_equal(g_clock_cell_a, (iolink_app_t * IOLINK_NULLABLE) & cell_a);
    assert_ptr_equal(g_clock_cell_b, (iolink_app_t * IOLINK_NULLABLE) & cell_b);

    /* 交错调用：钩子收到的实例必须是各自表所属的那个单元。 */
    g_od_pair_a = 0xAAAAU;
    g_od_pair_b = 0xBBBBU;
    g_od_hook_cell_a = NULL;
    g_od_hook_cell_b = NULL;
    iolink_od_ctx_t view_a = {0};
    iolink_od_ctx_t view_b = {0};
    uint8_t out_a[2] = {0U};
    uint8_t out_b[2] = {0U};
    assert_int_equal(iolink_device_get_od_ctx(&dev_a.ctx, &view_a), 0);
    assert_int_equal(iolink_device_get_od_ctx(&dev_b.ctx, &view_b), 0);

    iolink_od_entry_t entry_a;
    iolink_od_entry_t entry_b;
    assert_true(iolink_result_succeeded(iolink_od_find(&od_a, 0x0210U, 0U, &entry_a, NULL)));
    assert_true(iolink_result_succeeded(iolink_od_find(&od_b, 0x0211U, 0U, &entry_b, NULL)));

    /* 交替次序：A、B、A、B —— 任一次都不得读到对方的单元或值。 */
    assert_true(iolink_result_succeeded(iolink_od_read_value(&view_a, &entry_a, 0U, out_a, 2U)));
    assert_ptr_equal(g_od_hook_cell_a, (iolink_app_t * IOLINK_NULLABLE) & cell_a);
    assert_int_equal((out_a[0] << 8) | out_a[1], 0xAAAAU);

    assert_true(iolink_result_succeeded(iolink_od_read_value(&view_b, &entry_b, 0U, out_b, 2U)));
    assert_ptr_equal(g_od_hook_cell_b, (iolink_app_t * IOLINK_NULLABLE) & cell_b);
    assert_int_equal((out_b[0] << 8) | out_b[1], 0xBBBBU);

    g_od_pair_a = 0x1111U;
    g_od_pair_b = 0x2222U;
    assert_true(iolink_result_succeeded(iolink_od_read_value(&view_a, &entry_a, 0U, out_a, 2U)));
    assert_ptr_equal(g_od_hook_cell_a, (iolink_app_t * IOLINK_NULLABLE) & cell_a);
    assert_int_equal((out_a[0] << 8) | out_a[1], 0x1111U);

    assert_true(iolink_result_succeeded(iolink_od_read_value(&view_b, &entry_b, 0U, out_b, 2U)));
    assert_ptr_equal(g_od_hook_cell_b, (iolink_app_t * IOLINK_NULLABLE) & cell_b);
    assert_int_equal((out_b[0] << 8) | out_b[1], 0x2222U);
}

/* 公开入口的 config == NULL 也必须撤销上一次成功 init 的可访问状态：
 * 它不能因为"取不到 workspace"就提前 return 绕开内部撤销。 */
static void test_device_init_public_null_config_revokes_state(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_od_app_t od = {.entries = k_device_od_entries, .count = 1U};
    iolink_test_device_t dev;
    iolink_od_ctx_t view;

    app.self = NULL;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init_with_od(&dev, &stack, &app, &od),
                     IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);

    /* 公开入口、config 直接为 NULL。 */
    assert_int_equal(iolink_device_init(&dev.ctx, TEST_NULL(const iolink_device_config_t*)),
                     IOLINK_DEVICE_INIT_ERR_NULL);
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);
    /* 这既不是 PHY 失败也不是残留的旧驱动码。 */
    assert_int_equal(iolink_device_get_phy_error(&dev.ctx), 0);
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

#if IOLINK_FEATURE_DATA_STORAGE
/* config.ds_flag_persist 必须真的接到设备持有的 DS 引擎，并且回调收到的
 * self 是应用实例单元的同一个值（不是副本、也不是 NULL）。只看内部指针
 * 地址不够：这里经设备 DS 上下文触发真实的标志转换，直接断言回调实参。 */
static unsigned g_ds_flag_calls;
static bool g_ds_flag_last;
static iolink_app_t* IOLINK_NULLABLE g_ds_flag_self;

static void device_ds_flag_persist(iolink_app_t* IOLINK_NULLABLE self, bool flag)
{
    g_ds_flag_self = self;
    g_ds_flag_calls++;
    g_ds_flag_last = flag;
}

static void test_device_ds_flag_persist_uses_config_binding(void** state)
{
    (void) state;
    static int sentinel;
    static iolink_device_app_t app = {.time_us = iolink_test_time_us};
    iolink_stack_config_t stack = {0};
    iolink_test_device_t dev;

    app.self = (iolink_app_t * IOLINK_NULLABLE) & sentinel;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    stack.pd_in_len = 2U;
    stack.pd_out_len = 2U;

    (void) memset(&dev, 0, sizeof(dev));
    dev.cfg.phy = &g_phy_mock;
    dev.cfg.app = &app;
    dev.cfg.device_info = iolink_test_identity();
    dev.cfg.od = test_default_tag_od();
    dev.stack = stack;
    dev.cfg.stack = &dev.stack;
    dev.cfg.ds_flag_persist = device_ds_flag_persist;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_OK);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);
    /* 设备层确实把配置里的钩子装到了自己持有的 DS 上下文上。 */
    assert_ptr_equal(ds->flag_persist, device_ds_flag_persist);

    g_ds_flag_calls = 0U;
    g_ds_flag_last = false;
    g_ds_flag_self = NULL;

    /* 置位：回调收到 flag=true 与同一个 self 单元的值。 */
    iolink_ds_request_upload(ds);
    assert_int_equal(g_ds_flag_calls, 1U);
    assert_true(g_ds_flag_last);
    assert_ptr_equal(g_ds_flag_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_int_equal(iolink_ds_state_property(ds) & 0x80U, 0x80U);

    /* 清除：同一个 self，flag=false，恰好一次。 */
    iolink_ds_clear_upload(ds);
    assert_int_equal(g_ds_flag_calls, 2U);
    assert_false(g_ds_flag_last);
    assert_ptr_equal(g_ds_flag_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_int_equal(iolink_ds_state_property(ds) & 0x80U, 0U);

    /* 标志已是 0 时再次清除不产生多余通知。 */
    iolink_ds_clear_upload(ds);
    assert_int_equal(g_ds_flag_calls, 2U);
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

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

/* 成功初始化后失败重 init 必须撤销全部设备层入口可访问状态：config 是唯一
 * 门控来源，不新增字段。这里用一个能通过校验的配置先建立成功状态，再用
 * config=NULL 触发失败早退，然后逐一断言入口不再暴露旧数据。 */
static void test_device_failed_reinit_revokes_all_accessors(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    static iolink_workspace_t ws;
    iolink_stack_config_t stack = {0};
    iolink_od_ctx_t view;

    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.od_width = 1U;
    stack.pd_in_len = 2U;
    stack.pd_out_len = 2U;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &stack, NULL), IOLINK_DEVICE_INIT_OK);
    /* 绑定外部工作区，使阳性对照对 workspace 的断言有意义。 */
    dev.cfg.workspace = &ws;
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_OK);

    /* 阳性对照：成功状态下入口可用。 */
    assert_ptr_equal(iolink_device_get_workspace(&dev.ctx), &ws);
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), 0);
    uint8_t pd_buf[2] = {0x11U, 0x22U};
    assert_int_equal(iolink_device_pd_input_update(&dev.ctx, pd_buf, sizeof pd_buf, true),
                     IOLINK_DEVICE_PD_OK);
    assert_true(iolink_device_pd_output_read(&dev.ctx, pd_buf, sizeof pd_buf) >= 0);

    /* 失败重 init：负码，且 config 被清空。 */
    assert_true(iolink_device_init(&dev.ctx, TEST_NULL(const iolink_device_config_t*)) < 0);

    /* 所有受门控的入口都不得再暴露上次成功 init 的数据。 */
    assert_null(iolink_device_get_workspace(&dev.ctx));
    (void) memset(&view, 0xA5, sizeof(view));
    assert_int_equal(iolink_device_get_od_ctx(&dev.ctx, &view), IOLINK_RESULT_INVALID);
    assert_null(view.app);
    assert_null(view.self_ref);
#if IOLINK_FEATURE_EVENTS
    assert_null(iolink_device_get_events_ctx(&dev.ctx));
#endif
#if IOLINK_FEATURE_DATA_STORAGE
    /* DS getter 返回 NULL 即证明旧 self_ref / 镜像不再可达。 */
    assert_null(iolink_device_get_ds_ctx(&dev.ctx));
#endif
    assert_false(iolink_device_process_isr(&dev.ctx));
    assert_false(iolink_device_process_isr_timeout(&dev.ctx));
    assert_int_equal(iolink_device_process(&dev.ctx), IOLINK_PUMP_FOREVER);

    /* PD 入口同样不得读/写上次成功 init 留下的 PHY 能力与实际 PD 数据。 */
    assert_true(iolink_device_pd_input_update(&dev.ctx, pd_buf, sizeof pd_buf, true) !=
                IOLINK_DEVICE_PD_OK);
    assert_true(iolink_device_pd_output_read(&dev.ctx, pd_buf, sizeof pd_buf) < 0);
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
        cmocka_unit_test(test_device_init_hands_app_instance_to_phy),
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
#if IOLINK_FEATURE_DATA_STORAGE
        cmocka_unit_test(test_device_ds_flag_persist_uses_config_binding),
#endif
        cmocka_unit_test(test_device_process_pumps_events),
        cmocka_unit_test(test_device_get_od_ctx_reads_and_writes_through_hooks),
        cmocka_unit_test(test_device_get_od_ctx_rejects_and_clears),
        cmocka_unit_test(test_device_failed_init_revokes_accessible_state),
        cmocka_unit_test(test_device_phy_failed_reinit_revokes_accessible_state),
        cmocka_unit_test(test_device_null_instance_cell_is_legal),
        cmocka_unit_test(test_device_two_instances_do_not_cross),
        cmocka_unit_test(test_device_init_public_null_config_revokes_state),
        cmocka_unit_test(test_device_failed_reinit_revokes_all_accessors),
    };
    return cmocka_run_group_tests(tests, group_setup, group_teardown);
}
