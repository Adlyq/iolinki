/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/*
 * Runtime log sink contract tests.
 *
 * The library owns the print points but not the output: each context carries
 * an iolink_log_sink_t holding a callback, an opaque user pointer and the
 * runtime threshold. These tests pin down the sink semantics: zero sink is
 * silent, the threshold filters by level, arguments are only evaluated when a
 * line is emitted, ISR print points need IOLINK_LOG_ENABLE_ISR, and the device
 * setter propagates the sink to every subsystem.
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>
#include <stdio.h>
#include <string.h>

#include "iolinki/device.h"
#include "iolinki/internal/device_wiring.h"
#include "iolinki/log.h"
#include "iolinki/port.h"
#include "dll_access.h"

/* 库不再提供默认身份：这些 NO_HELPERS 用例只需要一个有效的身份对象。 */
static const iolink_device_info_t k_test_identity = {.revision_id = IOLINK_REVISION_ID_1_1};

#if IOLINK_NEED_CRITICAL
/* Strong replacements for the weak no-op defaults: iolink_device_init()
 * rejects builds that still use the defaults, and the integration test below
 * initializes a real device. */
iolink_critical_state_t iolink_critical_enter(void)
{
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}
#endif

int g_calls;
iolink_log_level_t g_last_level;
char g_last_msg[128];
void* g_last_user;

/* Shared with test_log_isr_on.c, which compiles IOLINK_LOG_ENABLE_ISR=1. */
void log_capture(iolink_app_t* IOLINK_NULLABLE self, iolink_log_level_t level, const char* format,
                 ...)
{
    va_list args;
    va_start(args, format);
    (void) vsnprintf(g_last_msg, sizeof(g_last_msg), format, args);
    va_end(args);
    g_last_level = level;
    g_last_user = self;
    g_calls++;
}

static void reset_capture(void)
{
    g_calls = 0;
    g_last_level = IOLINK_LOG_LEVEL_SILENT;
    g_last_msg[0] = '\0';
    g_last_user = NULL;
}

static int g_side_effects;

static int side_effect(void)
{
    g_side_effects++;
    return 1;
}

void test_log_isr_on_run(void);

/* --- Real device initialization ------------------------------------------
 * The setter test above drives the sink propagation directly. These helpers
 * exercise the production path: iolink_device_init() must bind the config
 * sink after the submodules are zero-initialized, and the early failure path
 * must still log through the config (the context is not usable yet).
 */

static uint64_t fake_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 1000U;
}

static void make_minimal_config(iolink_device_config_t* config, iolink_device_app_t* app)
{
    /* config 只存指针，故用 static 存储。 */
    static iolink_stack_config_t stack;
    static iolink_phy_api_t phy;

    (void) memset(app, 0, sizeof(*app));
    app->time_us = fake_time_us;
    (void) memset(config, 0, sizeof(*config));
    (void) memset(&stack, 0, sizeof(stack));
    (void) memset(&phy, 0, sizeof(phy));
    config->phy = &phy;
    stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    stack.pd_in_len = 2U;
    stack.pd_out_len = 2U;
    stack.od_width = 1U;
    config->stack = &stack;
    config->app = app;
    config->device_info = &k_test_identity;
}

static void test_device_init_binds_config_sink(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t config;
    iolink_device_app_t app;
    int token;

    make_minimal_config(&config, &app);
    app.self = (iolink_app_t * IOLINK_NULLABLE) & token;
    app.log_write = log_capture;
    config.log_level = IOLINK_LOG_LEVEL_INFO;

    reset_capture();
    assert_int_equal(iolink_device_init(&ctx, &config), 0);

    /* The init summary is emitted through the config sink, with app->self. */
    assert_true(g_calls >= 1);
    assert_int_equal(g_last_level, IOLINK_LOG_LEVEL_INFO);
    assert_ptr_equal(g_last_user, &token);
    assert_non_null(strstr(g_last_msg, "device init"));

    assert_true(test_log_cfg_const(test_dll_const(&ctx))->write == log_capture);
    assert_ptr_equal(*test_log_cfg_const(test_dll_const(&ctx))->self_ref, &token);
    assert_int_equal(test_log_cfg_const(test_dll_const(&ctx))->level, IOLINK_LOG_LEVEL_INFO);
    assert_true(test_dll_isdu(&ctx)->log->write == log_capture);
#if IOLINK_FEATURE_DATA_STORAGE
    assert_true(iolink_device_get_ds_ctx(&ctx)->log->write == log_capture);
#endif
#if IOLINK_FEATURE_EVENTS
    assert_true(iolink_device_get_events_ctx(&ctx)->log->write == log_capture);
#endif

    /* 初始化之后汇点由配置固定（仅 IOLINK_LOG_ENABLE_ISR 构建需要：
     * 数据 ISR 会读 c_log；默认构建允许主上下文运行期改绑）。 */
    iolink_device_set_log(&ctx, NULL, IOLINK_LOG_LEVEL_SILENT);
#if IOLINK_LOG_ENABLE_ISR
    assert_true(test_log_cfg_const(test_dll_const(&ctx))->write == log_capture);
    assert_int_equal(test_log_cfg_const(test_dll_const(&ctx))->level, IOLINK_LOG_LEVEL_INFO);
    assert_true(test_dll_isdu(&ctx)->log->write == log_capture);
#else
    assert_true(test_log_cfg_const(test_dll_const(&ctx))->write == NULL);
    assert_int_equal(test_log_cfg_const(test_dll_const(&ctx))->level, IOLINK_LOG_LEVEL_SILENT);
    assert_ptr_equal(test_dll_isdu(&ctx)->log, test_log_cfg(test_dll(&ctx)));
#endif
}

static void test_device_init_failure_logs_through_config(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t config;
    iolink_device_app_t app;
    int token;

    make_minimal_config(&config, &app);
    app.time_us = NULL; /* rejected before the context is initialized */
    app.self = (iolink_app_t * IOLINK_NULLABLE) & token;
    app.log_write = log_capture;
    config.log_level = IOLINK_LOG_LEVEL_DEBUG;

    reset_capture();
    assert_int_equal(iolink_device_init(&ctx, &config), IOLINK_DEVICE_INIT_ERR_TIME);
    assert_int_equal(g_calls, 1);
    assert_int_equal(g_last_level, IOLINK_LOG_LEVEL_ERROR);
    assert_ptr_equal(g_last_user, &token);
    assert_non_null(strstr(g_last_msg, "init rejected"));
}

static void test_zero_sink_is_silent(void** state)
{
    (void) state;
    iolink_log_sink_t sink;

    (void) memset(&sink, 0, sizeof(sink));
    reset_capture();
    IOLINK_LOG_ERROR(&sink, "never %d", 1);
    IOLINK_LOG_WARN(&sink, "never %d", 2);
    assert_int_equal(g_calls, 0);

    /* A missing sink is equally harmless. */
    IOLINK_LOG_INFO(NULL, "never %d", 3);
    assert_int_equal(g_calls, 0);
}

static void test_level_filter(void** state)
{
    (void) state;
    iolink_log_sink_t sink;
    iolink_app_t* cell = NULL;
    assert_int_equal(iolink_log_sink_init(&sink, log_capture, &cell, IOLINK_LOG_LEVEL_WARN), 0);

    reset_capture();
    IOLINK_LOG_ERROR(&sink, "error");
    IOLINK_LOG_WARN(&sink, "warn");
    IOLINK_LOG_INFO(&sink, "info");
    IOLINK_LOG_DEBUG(&sink, "debug");
    assert_int_equal(g_calls, 2);
    assert_int_equal(g_last_level, IOLINK_LOG_LEVEL_WARN);
    assert_string_equal(g_last_msg, "warn");

    sink.level = IOLINK_LOG_LEVEL_DEBUG;
    reset_capture();
    IOLINK_LOG_DEBUG(&sink, "debug %lu", 7UL);
    assert_int_equal(g_calls, 1);
    assert_int_equal(g_last_level, IOLINK_LOG_LEVEL_DEBUG);
    assert_string_equal(g_last_msg, "debug 7");

    /* SILENT is the runtime off switch, even with a live callback. */
    sink.level = IOLINK_LOG_LEVEL_SILENT;
    reset_capture();
    IOLINK_LOG_ERROR(&sink, "error");
    assert_int_equal(g_calls, 0);
}

static void test_active_sink_requires_self_ref(void** state)
{
    (void) state;
    iolink_log_sink_t sink;
    iolink_app_t* original_cell = NULL;
    iolink_app_t* const * original_ref = &original_cell;
    iolink_log_write_fn original_write;
    iolink_log_level_t original_level = IOLINK_LOG_LEVEL_INFO;

    assert_int_equal(iolink_log_sink_init(&sink, log_capture, original_ref, original_level), 0);
    original_write = sink.write;
    original_ref = sink.self_ref;
    original_level = sink.level;

    assert_int_equal(iolink_log_sink_init(&sink, log_capture, NULL, IOLINK_LOG_LEVEL_DEBUG),
                     IOLINK_RESULT_INVALID);
    assert_true(sink.write == original_write);
    assert_ptr_equal(sink.self_ref, original_ref);
    assert_int_equal(sink.level, original_level);
}

static void test_forwarding_and_user(void** state)
{
    (void) state;
    iolink_log_sink_t sink;
    int token;
    iolink_app_t* token_cell = (iolink_app_t*) &token;

    assert_int_equal(iolink_log_sink_init(&sink, log_capture, &token_cell, IOLINK_LOG_LEVEL_DEBUG),
                     0);
    reset_capture();
    IOLINK_LOG_INFO(&sink, "idx=0x%04X sub=%u", 0x0042U, 3U);
    assert_int_equal(g_calls, 1);
    assert_int_equal(g_last_level, IOLINK_LOG_LEVEL_INFO);
    assert_ptr_equal(g_last_user, &token);
    assert_string_equal(g_last_msg, "idx=0x0042 sub=3");
}

static void test_arguments_not_evaluated_when_filtered(void** state)
{
    (void) state;
    iolink_log_sink_t sink;
    iolink_app_t* cell = NULL;
    assert_int_equal(iolink_log_sink_init(&sink, log_capture, &cell, IOLINK_LOG_LEVEL_ERROR), 0);

    g_side_effects = 0;
    reset_capture();
    IOLINK_LOG_DEBUG(&sink, "filtered %d", side_effect());
    IOLINK_LOG_INFO(&sink, "filtered %d", side_effect());
    assert_int_equal(g_calls, 0);
    assert_int_equal(g_side_effects, 0);

    IOLINK_LOG_ERROR(&sink, "kept %d", side_effect());
    assert_int_equal(g_calls, 1);
    assert_int_equal(g_side_effects, 1);
}

#if !IOLINK_LOG_ENABLE_ISR
static void test_isr_family_is_off_by_default(void** state)
{
    (void) state;
    iolink_log_sink_t sink;
    iolink_app_t* cell = NULL;
    assert_int_equal(iolink_log_sink_init(&sink, log_capture, &cell, IOLINK_LOG_LEVEL_DEBUG), 0);

    reset_capture();
    IOLINK_LOG_ISR_ERROR(&sink, "isr %d", 1);
    IOLINK_LOG_ISR_WARN(&sink, "isr %d", 2);
    IOLINK_LOG_ISR_INFO(&sink, "isr %d", 3);
    IOLINK_LOG_ISR_DEBUG(&sink, "isr %d", 4);
    assert_int_equal(g_calls, 0);
}
#endif

static void test_isr_family_on(void** state)
{
    (void) state;
    /* The enabled translation unit reaches the same callback. */
    reset_capture();
    test_log_isr_on_run();
    assert_int_equal(g_calls, 1);
    assert_string_equal(g_last_msg, "isr on 7");
}

static void test_device_setter_propagates(void** state)
{
    (void) state;
    iolink_device_ctx_t ctx;
    iolink_device_config_t config;
    iolink_device_app_t app;
    int token;

    (void) memset(&ctx, 0, sizeof(ctx));
    (void) memset(&config, 0, sizeof(config));
    (void) memset(&app, 0, sizeof(app));
    app.self = (iolink_app_t * IOLINK_NULLABLE) & token;
    config.app = &app;
    ctx.config = &config;

    iolink_device_set_log(&ctx, log_capture, IOLINK_LOG_LEVEL_INFO);

    assert_true(test_log_cfg_const(test_dll_const(&ctx))->write == log_capture);
    assert_ptr_equal(*test_log_cfg_const(test_dll_const(&ctx))->self_ref, &token);
    assert_int_equal(test_log_cfg_const(test_dll_const(&ctx))->level, IOLINK_LOG_LEVEL_INFO);
    assert_true(test_dll_isdu(&ctx)->log->write == log_capture);
    assert_ptr_equal(*test_dll_isdu(&ctx)->log->self_ref, &token);
#if IOLINK_FEATURE_DATA_STORAGE
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&ctx);
    assert_true(ds->log->write == log_capture);
    assert_ptr_equal(*ds->log->self_ref, &token);
#endif
#if IOLINK_FEATURE_EVENTS
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&ctx);
    assert_true(events->log->write == log_capture);
    assert_ptr_equal(*events->log->self_ref, &token);
#endif

    /* Logging through a propagated subsystem sink works. */
    reset_capture();
    IOLINK_LOG_INFO(test_dll_isdu(&ctx)->log, "from isdu");
    assert_true((g_calls == 1) && (strcmp(g_last_msg, "from isdu") == 0));

    iolink_device_set_log(&ctx, NULL, IOLINK_LOG_LEVEL_SILENT);
    assert_true(test_log_cfg_const(test_dll_const(&ctx))->write == NULL);
    assert_int_equal(test_log_cfg_const(test_dll_const(&ctx))->level, IOLINK_LOG_LEVEL_SILENT);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_zero_sink_is_silent),
        cmocka_unit_test(test_level_filter),
        cmocka_unit_test(test_active_sink_requires_self_ref),
        cmocka_unit_test(test_forwarding_and_user),
        cmocka_unit_test(test_arguments_not_evaluated_when_filtered),
#if !IOLINK_LOG_ENABLE_ISR
        cmocka_unit_test(test_isr_family_is_off_by_default),
#endif
        cmocka_unit_test(test_isr_family_on),
        cmocka_unit_test(test_device_setter_propagates),
        cmocka_unit_test(test_device_init_binds_config_sink),
        cmocka_unit_test(test_device_init_failure_logs_through_config),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
