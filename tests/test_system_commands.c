/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_system_commands.c
 * @brief 超越基本复位/出厂用例的 SystemCommand（索引 0x0002，Table B.9）
 *        覆盖范围：back-to-box、保留命令以及
 *        Data-Storage 访问锁路径。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/isdu.h"
#include "dll_access.h"
#include "iolinki/data_storage.h"
#include "iolinki/events.h"
#include "iolinki/protocol.h"
#include "iolinki/device_info.h"
#include "test_helpers.h"

static iolink_test_env_t g_test_env;

/* 本文件的 ISDU/DS 上下文都不携带应用实例：显式长期 NULL cell。 */
static iolink_app_t* IOLINK_NULLABLE g_null_cell = NULL;

/* 表项默认值超出自身范围：工厂复位写路径以 0x30 拒绝。 */
static uint8_t g_factory_fail_value;

#define FACTORY_HANDLER_IDX 0x0071U
static uint8_t g_factory_handler_value[4];
static uint8_t g_factory_handler_len;

static iolink_result_t factory_handler_read(iolink_app_t* IOLINK_NULLABLE self,
                                            const iolink_od_entry_t* entry, uint8_t* out,
                                            size_t cap)
{
    (void) self;
    (void) entry;
    const size_t n = (g_factory_handler_len < cap) ? g_factory_handler_len : cap;
    (void) memcpy(out, g_factory_handler_value, n);
    return iolink_result_ok((uint16_t) n);
}

static iolink_result_t factory_handler_write(iolink_app_t* IOLINK_NULLABLE self,
                                             const iolink_od_entry_t* entry, uint8_t subindex,
                                             const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    if (len > sizeof(g_factory_handler_value)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    (void) memcpy(g_factory_handler_value, data, len);
    g_factory_handler_len = (uint8_t) len;
    return iolink_result_ok(0U);
}

static const iolink_od_entry_t k_factory_fail_entries[] = {
    {.index = 0x0070U,
     .datatype = IOLINK_OD_DT_U8,
     .access = IOLINK_OD_ACCESS_RW,
     .write_semantics = IOLINK_OD_WRITE_STORE,
     .storage = IOLINK_OD_STORAGE_DS,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_STORAGE,
     .u.storage = {.value = &g_factory_fail_value, .str_len = NULL},
     .range_min = 5U,
     .range_max = 10U,
     .scalar_default = 1U,
     .name = "FailingDefault"},
    IOLINK_OD_HANDLER_BYTES(FACTORY_HANDLER_IDX, 0U, IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_DS,
                            sizeof(g_factory_handler_value), "FactoryHandler", factory_handler_read,
                            factory_handler_write, NULL, NULL),
};
static const iolink_od_app_t k_factory_fail_app = {
    .entries = k_factory_fail_entries,
    .count = sizeof(k_factory_fail_entries) / sizeof(k_factory_fail_entries[0]),
};

#include "conformance_test.h"

static int test_setup(void** state)
{
    (void) state;
    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    return 0;
}

static int test_teardown(void** state)
{
    (void) state;
    return 0;
}

static int send_system_command(iolink_isdu_ctx_t* ctx, uint8_t cmd)
{
    return isdu_send_write_request(ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U);
}

/* DS/Block 一致性用例（0078-0084、0143-0147、0321、
 * 0322、0327、0328、0330）的夹具。它使每个参数上下文与该文件中
 * 更早用例所用的旧式单例相互隔离。 */
typedef struct
{
    iolink_device_info_ctx_t info;
    iolink_test_params_t params;
    iolink_ds_ctx_t ds;
    iolink_events_ctx_t events;
} ds_block_fixture_t;

static void ds_block_fixture_init(ds_block_fixture_t* f)
{
    assert_int_equal(iolink_device_info_ctx_init(&f->info, iolink_test_identity()), 0);
    test_params_init(&f->params, &f->info);
    assert_int_equal(iolink_ds_init(&f->ds, &g_null_cell), 0);
    iolink_ds_bind_sources(&f->ds, test_params_od(&f->params));
    iolink_events_init(&f->events);
}

static void ds_block_set_tags(ds_block_fixture_t* f, const char* app, const char* fun,
                              const char* loc)
{
    assert_int_equal(test_params_write(&f->params, IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) app, strlen(app))
                         .code,
                     0);
    assert_int_equal(test_params_write(&f->params, IOLINK_IDX_FUNCTION_TAG, 0U,
                                       (const uint8_t*) fun, strlen(fun))
                         .code,
                     0);
    assert_int_equal(test_params_write(&f->params, IOLINK_IDX_LOCATION_TAG, 0U,
                                       (const uint8_t*) loc, strlen(loc))
                         .code,
                     0);
}

static int ds_block_write(ds_block_fixture_t* f, uint16_t index, uint8_t sub, const uint8_t* data,
                          uint8_t len, uint8_t* buf, size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    assert_int_equal(isdu_send_write_request(&ctx, index, sub, data, len), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static int ds_block_read(ds_block_fixture_t* f, uint16_t index, uint8_t sub, uint8_t* buf,
                         size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    assert_int_equal(isdu_send_read_request(&ctx, index, sub), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static int ds_block_command(ds_block_fixture_t* f, uint8_t cmd, uint8_t* buf, size_t cap)
{
    return ds_block_write(f, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, cap);
}

static int ds_block_ds_command(ds_block_fixture_t* f, uint8_t cmd, uint8_t* buf, size_t cap)
{
    return ds_block_write(f, IOLINK_IDX_DATA_STORAGE, 1U, &cmd, 1U, buf, cap);
}

static uint32_t ds_block_checksum(ds_block_fixture_t* f)
{
    uint8_t r[4] = {0U};
    assert_int_equal(ds_block_read(f, IOLINK_IDX_DATA_STORAGE, 4U, r, sizeof(r)), 4);
    return ((uint32_t) r[0] << 24) | ((uint32_t) r[1] << 16) | ((uint32_t) r[2] << 8) |
           (uint32_t) r[3];
}

static void ds_block_assert_tag(ds_block_fixture_t* f, uint16_t index, const char* expected)
{
    uint8_t buf[40] = {0U};
    const size_t expected_len = strlen(expected);
    const iolink_result_t read_result = test_params_read(&f->params, index, 0U, buf, sizeof(buf));
    assert_int_equal(read_result.code, 0);
    assert_int_equal(read_result.len, expected_len);
    assert_memory_equal(buf, expected, expected_len);
}

static void ds_block_write_tags(ds_block_fixture_t* f, const char* app, const char* fun,
                                const char* loc)
{
    uint8_t resp[2] = {0U};
    assert_int_equal(ds_block_write(f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) app,
                                    (uint8_t) strlen(app), resp, sizeof(resp)),
                     0);
    assert_int_equal(ds_block_write(f, IOLINK_IDX_FUNCTION_TAG, 0U, (const uint8_t*) fun,
                                    (uint8_t) strlen(fun), resp, sizeof(resp)),
                     0);
    assert_int_equal(ds_block_write(f, IOLINK_IDX_LOCATION_TAG, 0U, (const uint8_t*) loc,
                                    (uint8_t) strlen(loc), resp, sizeof(resp)),
                     0);
}

/* 0x83 Back-to-box 像 0x82 一样恢复出厂默认值。 */
static void test_back_to_box_restores_defaults(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0318");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    const uint8_t tag[] = "BoxTag";
    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       tag, sizeof(tag) - 1U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_BACK_TO_BOX), 1);
    iolink_isdu_process(&ctx);
    assert_true(ctx.back_to_box_pending);

    uint8_t resp[1];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    uint8_t readback[33];
    const iolink_result_t readback_result = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, readback, sizeof(readback));
    assert_int_equal(readback_result.code, 0);
    assert_int_equal(readback_result.len, 0);
}

/* Table 101：复位类 SystemCommand 会清除设备诊断与状态；
 * Application reset 则保持它们不变。 */
static void test_reset_commands_clear_diagnostics(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0316");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_dll_main_t dll;

    const uint8_t reset_commands[] = {IOLINK_CMD_DEVICE_RESET, IOLINK_CMD_RESTORE_FACTORY_SETTINGS,
                                      IOLINK_CMD_BACK_TO_BOX};
    for (size_t i = 0U; i < (sizeof(reset_commands) / sizeof(reset_commands[0])); i++) {
        (void) memset(&dll, 0, sizeof(dll));
        iolink_events_init(test_events_ctx(&dll));
        dll.crc_errors = 3U;
        test_set_timeout_errors(&dll, 2U);
        test_set_framing_errors(&dll, 1U);
        dll.timing_errors = 4U;
        iolink_event_trigger(test_events_ctx(&dll), 0x1000U, IOLINK_EVENT_TYPE_ERROR);

        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.dll_ctx = &dll;
        ctx.event_ctx = test_events_ctx(&dll);
        assert_int_equal(send_system_command(&ctx, reset_commands[i]), 1);
        iolink_isdu_process(&ctx);

        assert_int_equal(dll.crc_errors, 0U);
        assert_int_equal(test_timeout_errors(&dll), 0U);
        assert_int_equal(test_framing_errors(&dll), 0U);
        assert_int_equal(dll.timing_errors, 0U);
        if (reset_commands[i] == IOLINK_CMD_RESTORE_FACTORY_SETTINGS) {
            /* Table 101 的 "Clear"：已发布的 appear 保持不变，withdraw
               对立即被追加，DeviceStatus 随之下降。 */
            iolink_event_t event;
            assert_int_equal(test_events_ctx_const(&dll)->count, 2U);
            assert_true(iolink_events_flag(test_events_ctx(&dll)));
            assert_true(iolink_events_pop(test_events_ctx(&dll), &event));
            assert_int_equal(event.code, 0x1000U);
            assert_int_equal(event.mode, IOLINK_EVENT_MODE_APPEARS);
            assert_true(iolink_events_pop(test_events_ctx(&dll), &event));
            assert_int_equal(event.code, 0x1000U);
            assert_int_equal(event.mode, IOLINK_EVENT_MODE_DISAPPEARS);
            assert_int_equal(iolink_diag_device_status(test_events_ctx(&dll)), 0U);
            assert_int_equal(test_events_ctx_const(&dll)->count, 0U);
            assert_false(iolink_events_flag(test_events_ctx(&dll)));
        }
        else {
            assert_int_equal(test_events_ctx_const(&dll)->count, 0U);
            assert_false(iolink_events_flag(test_events_ctx(&dll)));
            assert_int_equal(iolink_diag_device_status(test_events_ctx(&dll)), 0U);
        }
    }

    /* Application reset (0x81)：Table 101 为 "No"。 */
    (void) memset(&dll, 0, sizeof(dll));
    iolink_events_init(test_events_ctx(&dll));
    dll.crc_errors = 5U;
    iolink_event_trigger(test_events_ctx(&dll), 0x2000U, IOLINK_EVENT_TYPE_ERROR);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.dll_ctx = &dll;
    ctx.event_ctx = test_events_ctx(&dll);
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_APPLICATION_RESET), 1);
    iolink_isdu_process(&ctx);

    assert_int_equal(dll.crc_errors, 5U);
    iolink_event_t ev;
    assert_true(iolink_events_peek(test_events_ctx(&dll), &ev));
    assert_int_equal(ev.code, 0x2000U); /* 原有诊断仍然保留 */
}

/* 保留命令（0x07..0x3F、0x84..0x9F）应答 FUNC_NOTAVAIL。 */
static void test_reserved_commands_rejected(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0104");
    (void) state;
    const uint8_t reserved[] = {0x07U, 0x3FU, 0x84U, 0x9FU};

    for (size_t i = 0U; i < sizeof(reserved); i++) {
        iolink_isdu_ctx_t ctx;
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);

        assert_int_equal(send_system_command(&ctx, reserved[i]), 1);
        iolink_isdu_process(&ctx);

        uint8_t resp[2];
        int n = isdu_collect_response(&ctx, resp, sizeof(resp));
        assert_int_equal(n, 2);
        assert_int_equal(resp[0], 0x80U);
        assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
    }
}

/* SystemCommand 是运行时能力。关闭能力位后，原本合法的命令
 * （0x80）与数据存储命令都必须回 FUNC_NOTAVAIL，而构建里仍有完整
 * 处理代码（不依赖构建矩阵）。 */
static void test_system_command_disabled_at_runtime(void** state)
{
    (void) state;
    const uint8_t commands[] = {IOLINK_CMD_DEVICE_RESET, IOLINK_CMD_PARAM_DOWNLOAD_START};

    for (size_t i = 0U; i < sizeof(commands); i++) {
        iolink_isdu_ctx_t ctx;
        iolink_caps_t caps = IOLINK_CAP_LOCKS_ALL; /* 除 SystemCommand 外全开 */
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        iolink_isdu_bind_caps(&ctx, &caps);

        assert_int_equal(send_system_command(&ctx, commands[i]), 1);
        iolink_isdu_process(&ctx);

        uint8_t resp[2];
        int n = isdu_collect_response(&ctx, resp, sizeof(resp));
        assert_int_equal(n, 2);
        assert_int_equal(resp[0], 0x80U);
        assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
    }

    /* 对照：位打开时 0x80 被接受（空应答，复位挂起）。 */
    iolink_isdu_ctx_t ctx;
    iolink_caps_t caps = IOLINK_CAP_LOCKS_ALL | IOLINK_CAP_SYSTEM_COMMAND;
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    iolink_isdu_bind_caps(&ctx, &caps);
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_DEVICE_RESET), 1);
    iolink_isdu_process(&ctx);
    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_true(ctx.reset_pending);
}

/* B.9：SystemCommand 的载荷是单个八位组。多字节请求不得执行其中任何
 * 命令（不复位、不请求 DS 上传），以 VAL_LEN_OVRRUN（0x33）拒绝。 */
static void test_multi_byte_system_command_rejected(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0104");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    const uint8_t payload[2] = {IOLINK_CMD_DEVICE_RESET, IOLINK_CMD_APPLICATION_RESET};
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, payload,
                                             (uint8_t) sizeof(payload)),
                     1);
    iolink_isdu_process(&ctx);

    uint8_t resp[4] = {0U};
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(resp[1], 0x33U);

    /* 无副作用：0x80/0x81 都没有被执行。 */
    assert_false(ctx.reset_pending);
    assert_false(ctx.app_reset_pending);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_false(ds.ds_upload_flag);
    assert_false(ds.upload_event_pending);
}

/* Table 101：0x80/0x81 中止活动的块下载并丢弃暂存；复位之后的
 * DownloadEnd 不得提交任何暂存参数。 */
static void test_reset_discards_staged_download(void** state)
{
    (void) state;
    const uint8_t resets[2] = {IOLINK_CMD_DEVICE_RESET, IOLINK_CMD_APPLICATION_RESET};

    for (size_t i = 0U; i < sizeof(resets); i++) {
        iolink_isdu_ctx_t ctx;
        iolink_ds_ctx_t ds;
        iolink_test_params_t* params = test_env_params(&g_test_env);
        assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
        ds.od_app = test_params_od(params);
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;

        assert_int_equal(
            test_params_write(params, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "OLD", 3U)
                .code,
            0);

        uint8_t resp[4] = {0U};
        assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
        assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U,
                                                 (const uint8_t*) "NEW", 3U),
                         1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

        /* 复位中止下载并丢弃暂存。 */
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        assert_int_equal(send_system_command(&ctx, resets[i]), 1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
        assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

        /* 之后的 DownloadEnd 不再提交：0x80 之后是意外命令，0x81 只清
         * 掉它自己请求的上传标志。 */
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
        iolink_isdu_process(&ctx);
        const int n = isdu_collect_response(&ctx, resp, sizeof(resp));
        if (resets[i] == IOLINK_CMD_DEVICE_RESET) {
            assert_int_equal(n, 2);
            assert_int_equal(resp[0], 0x80U);
            assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
        }
        else {
            assert_int_equal(n, 0);
        }

        uint8_t tag[8] = {0U};
        assert_int_equal(
            test_params_read(params, IOLINK_IDX_APPLICATION_TAG, 0U, tag, sizeof(tag)).len, 3);
        assert_memory_equal(tag, "OLD", 3);
    }
}

/* Table B.2.4 / B.10：Parameter 锁拒绝真实参数写；DS 锁拒绝全部
 * DS_Command，State_Property 报告 0b11（0x06）且不发布 DS_UPLOAD_REQ；
 * 解锁后 UploadStart 恢复。 */
static void test_access_locks_reject_isdu_paths(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0156");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    iolink_events_ctx_t events;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    iolink_events_init(&events);

    /* Parameter 锁：真实写参数以 0x8023 拒绝，值不变。 */
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), IOLINK_LOCK_PARAM);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    ctx.event_ctx = &events;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "NEW", 3U),
        1);
    iolink_isdu_process(&ctx);
    uint8_t resp[4] = {0U};
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    uint8_t tag[8] = {0U};
    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      tag, sizeof(tag))
                         .len,
                     0);

    /* DS 锁：四条 DS 命令全部 0x8023，状态仍为 Idle、State_Property=0x06。 */
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), IOLINK_LOCK_DS);
    const uint8_t commands[] = {IOLINK_CMD_PARAM_UPLOAD_START, IOLINK_CMD_PARAM_DOWNLOAD_START,
                                IOLINK_CMD_PARAM_DOWNLOAD_END, IOLINK_CMD_PARAM_BREAK};
    for (size_t i = 0U; i < sizeof(commands); i++) {
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        ctx.event_ctx = &events;
        assert_int_equal(send_system_command(&ctx, commands[i]), 1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
        assert_int_equal(resp[0], 0x80U);
        assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
        assert_int_equal(iolink_ds_state_property(&ds), 0x06U);
        assert_false(ds.upload_event_pending);
        assert_false(iolink_events_pending(&events));
    }

    /* 解锁：UploadStart 成功并进入上传。 */
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), 0U);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    ctx.event_ctx = &events;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
    assert_int_equal(iolink_ds_state_property(&ds), 0x02U);
}

/* DS 访问锁置位时，Data-Storage 下载会被拒绝。 */
static void test_ds_download_rejected_by_access_lock(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0156");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), IOLINK_LOCK_DS);
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);

    uint8_t resp[2];
    int n = isdu_collect_response(&ctx, resp, sizeof(resp));
    assert_int_equal(n, 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* DS 锁下上传同样被拒绝。 */
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* 解锁后上传恢复。 */
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), 0U);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
}

/* Table 101：0x82 在清除 DS_UPLOAD_FLAG 之前把 Access locks 恢复为交付值
 * （本用例未显式配置，所以是 0），State_Property 回到 Inactive。 */
static void test_restore_factory_settings_resets_access_locks(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), IOLINK_LOCK_DS);
    iolink_ds_apply_access_locks(&ds, IOLINK_LOCK_DS);
    assert_int_equal(iolink_ds_state_property(&ds), 0x06U);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2] = {0U};
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_RESTORE_FACTORY_SETTINGS), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)), 0U);
    assert_int_equal(ds.access_locks, 0U);
    assert_int_equal(iolink_ds_state_property(&ds), 0x00U);
}

/* Table 101：Device reset（0x80）不改变 Access locks。 */
static void test_device_reset_preserves_access_locks(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    const uint16_t locks = IOLINK_LOCK_DS | IOLINK_LOCK_PARAM;

    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), locks);
    iolink_ds_apply_access_locks(&ds, locks);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2] = {0U};
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_DEVICE_RESET), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_true(ctx.reset_pending);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)), locks);
    assert_int_equal(ds.access_locks, locks);
    assert_int_equal(iolink_ds_state_property(&ds), 0x06U);
}

/* Table 101：Application reset（0x81）把 Access locks 恢复为交付值；若交付
 * 值含 DS 锁，它触发的上传请求只扣住事件、不立即发布。 */
static void test_application_reset_restores_delivery_lock_and_holds_event(void** state)
{
    (void) state;
    iolink_device_info_t identity = *iolink_test_identity();
    iolink_device_info_ctx_t info;
    iolink_test_params_t params;
    iolink_ds_ctx_t ds;
    iolink_events_ctx_t events;
    iolink_isdu_ctx_t ctx;

    identity.access_locks = IOLINK_LOCK_DS;
    assert_int_equal(iolink_device_info_ctx_init(&info, &identity), 0);
    test_params_init(&params, &info);
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(&params));
    iolink_events_init(&events);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    ctx.od = test_params_od(&params);
    ctx.device_info = &info;
    ctx.ds_ctx = &ds;
    ctx.event_ctx = &events;

    /* 运行期锁为 0，交付值（configured）为 DS 锁。 */
    iolink_device_info_ctx_set_access_locks(&info, 0U);
    iolink_ds_apply_access_locks(&ds, 0U);

    uint8_t resp[2] = {0U};
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_APPLICATION_RESET), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_true(ctx.app_reset_pending);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(&info), IOLINK_LOCK_DS);
    assert_int_equal(ds.access_locks, IOLINK_LOCK_DS);
    assert_true(ds.ds_upload_flag);
    assert_true(ds.upload_held);
    assert_false(ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&ds), 0x86U);
    assert_false(iolink_events_pending(&events));
}

/* Table 101：0x82/0x83 在复位前丢弃活动块上传，不残留 UPLOAD_REQ/UPLOADING；
 * 同时清除 DS 标志/已排队事件并把 Access locks 恢复为交付值，后续参数写恢复。 */
static void test_factory_reset_discards_active_upload(void** state)
{
    (void) state;
    const uint8_t commands[] = {IOLINK_CMD_RESTORE_FACTORY_SETTINGS, IOLINK_CMD_BACK_TO_BOX};
    static const uint8_t lock_value[2] = {0x00U, (uint8_t) (IOLINK_LOCK_DS | IOLINK_LOCK_PARAM)};
    uint8_t resp[2] = {0U};

    setup_mock_phy();
    for (size_t i = 0U; i < sizeof(commands); i++) {
        iolink_test_device_t dev;
        will_return(mock_phy_init, 0);
        assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);

        iolink_isdu_ctx_t* isdu = test_dll_isdu(&dev.ctx);
        iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
        iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);
        assert_non_null(ds);
        assert_non_null(events);

        /* 活动上传：休眠在 UPLOAD_REQ。 */
        assert_int_equal(send_system_command(isdu, IOLINK_CMD_PARAM_UPLOAD_START), 1);
        iolink_isdu_process(isdu);
        assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);
        assert_int_equal(ds->state, IOLINK_DS_STATE_UPLOAD_REQ);

        /* 解锁态先制造真实 DS_UPLOAD_FLAG 与待发布事件。 */
        iolink_ds_request_upload(ds);
        assert_true(ds->ds_upload_flag);
        assert_true(ds->upload_event_pending);

        /* 上传期间加锁：待发布事件必须转回 upload_held。 */
        assert_int_equal(isdu_send_write_request(isdu, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U,
                                                 lock_value, sizeof(lock_value)),
                         1);
        iolink_isdu_process(isdu);
        assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);
        iolink_isdu_od_read(isdu, IOLINK_FLOWCTRL_IDLE, NULL, 0U);
        assert_false(ds->upload_event_pending);
        assert_true(ds->upload_held);
        assert_int_equal(iolink_ds_state_property(ds), 0x86U);

        assert_int_equal(send_system_command(isdu, commands[i]), 1);
        iolink_isdu_process(isdu);
        assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);
        iolink_isdu_od_read(isdu, IOLINK_FLOWCTRL_IDLE, NULL, 0U);

        assert_int_equal(ds->state, IOLINK_DS_STATE_IDLE);
        assert_int_equal(iolink_ds_state_property(ds), 0x00U);
        assert_false(ds->ds_upload_flag);
        assert_false(ds->upload_held);
        assert_false(ds->upload_event_pending);
        assert_int_equal(iolink_device_info_ctx_get_access_locks(&dev.ctx.device_info), 0U);

        /* 复位后设备泵不得再补发被丢弃的 DS_UPLOAD_REQ。 */
        iolink_device_process(&dev.ctx);
        assert_false(iolink_events_pending(events));

        /* 锁已回到交付值：普通参数写不再被 0x8023 拒绝。 */
        assert_int_equal(isdu_send_write_request(isdu, IOLINK_IDX_APPLICATION_TAG, 0U,
                                                 (const uint8_t*) "OK", 2U),
                         1);
        iolink_isdu_process(isdu);
        assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);
    }
}

/* Table 101：0x82/0x83 也丢弃活动下载：DOWNLOAD_REQ 与带暂存的
 * DOWNLOADING 都回到 IDLE，暂存长度被丢弃。 */
static void test_factory_reset_discards_active_download(void** state)
{
    (void) state;
    const uint8_t commands[] = {IOLINK_CMD_RESTORE_FACTORY_SETTINGS, IOLINK_CMD_BACK_TO_BOX};
    static const uint8_t staged[] = {'X'};
    uint8_t resp[2] = {0U};

    for (size_t i = 0U; i < sizeof(commands); i++) {
        iolink_isdu_ctx_t ctx;
        iolink_ds_ctx_t ds;
        iolink_events_ctx_t events;

        /* DOWNLOAD_REQ：主站校验和不匹配触发。 */
        assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
        iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
        iolink_events_init(&events);
        iolink_ds_refresh(&ds);
        iolink_ds_check(&ds, ds.current_checksum ^ 0xFFFFFFFFU);
        assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOAD_REQ);

        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        ctx.event_ctx = &events;
        assert_int_equal(send_system_command(&ctx, commands[i]), 1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
        assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

        /* DOWNLOADING + 暂存记录。 */
        assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
        iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
        assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U),
                         0);
        assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
        assert_int_equal(
            iolink_ds_stage_param(&ds, IOLINK_IDX_APPLICATION_TAG, 0U, staged, sizeof(staged)).code,
            0);
        assert_true(ds.image_len > 0U);

        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        ctx.event_ctx = &events;
        assert_int_equal(send_system_command(&ctx, commands[i]), 1);
        iolink_isdu_process(&ctx);
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
        assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
        /* 暂存被丢弃：被 stage 的标签没有落盘（回到默认的空值）。
         * 大小与校验和描述的是复位后的参数集，所以不再是 0。 */
        uint8_t tag[8] = {0U};
        assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG,
                                          0U, tag, sizeof(tag))
                             .len,
                         0);
        assert_true(ds.image_len > 0U);
        assert_false(ds.ds_upload_flag);
        assert_false(ds.upload_event_pending);
        assert_false(iolink_events_pending(&events));
    }
}

/** @brief 0x83 用的失败钩子：应用表复位不被接受。 */
static iolink_result_t back_to_box_failing_hook(iolink_app_t* IOLINK_NULLABLE self,
                                                const iolink_od_app_t* app)
{
    (void) self;
    (void) app;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
}

/**
 * @brief 0x83 的复位钩子失败时只回否定应答，**不**请求停信。
 *
 * 这条是安全语义而不是风格：`back_to_box_pending` 一旦在失败判定之前置位，
 * 设备会在复位失败后进入 `COMM_DISABLED`，主站永久失联且不可恢复。用例同时
 * 断言 ISDU 侧标志与 DLL 侧请求都没被置位。
 */
static void test_back_to_box_hook_failure_keeps_communication(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_dll_main_t dll;
    iolink_od_app_t app = {.entries = NULL, .count = 0U, .reset = back_to_box_failing_hook};
    uint8_t resp[2] = {0U};

    (void) memset(&dll, 0, sizeof(dll));
    iolink_events_init(test_events_ctx(&dll));

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    /* 本用例自己的表：它带一个会失败的 reset 钩子。 */
    ctx.od = &app;
    ctx.dll_ctx = &dll;
    ctx.event_ctx = test_events_ctx(&dll);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_BACK_TO_BOX), 1);
    iolink_isdu_process(&ctx);

    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);

    assert_false(ctx.back_to_box_pending);
    assert_false(dll.back_to_box_pending);
}

/* 工厂复位返回非 0 时，0x82 只回否定应答（0x36），不再继续复位流程。 */
static void test_restore_factory_settings_failure_returns_temp_unavailable(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    iolink_ds_bind_sources(&ds, &k_factory_fail_app);
    g_factory_fail_value = 3U;
    g_factory_handler_len = 2U;
    (void) memcpy(g_factory_handler_value, "AB", 2U);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2] = {0U};
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_RESTORE_FACTORY_SETTINGS), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
    assert_int_equal(g_factory_fail_value, 3U);
    assert_false(ctx.factory_reset_pending);
    assert_int_equal(g_factory_handler_len, 2U);
    assert_memory_equal(g_factory_handler_value, "AB", 2U);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0327：活动上传期间的第二次 UploadStart 会重启上传。 */
static void test_ds_command_busy(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0327");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
}

/* B.2.4：参数（写）访问锁不得阻塞 Data Storage
 * 下载（在 DS_DownloadStart 与 DS_DownloadEnd/Break 之间）。 */
static void test_param_lock_does_not_block_ds_download(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0156");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    iolink_device_info_ctx_set_access_locks(test_env_info(&g_test_env), IOLINK_LOCK_PARAM);
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);

    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
}

/* 10.3.2：块下载期间的参数写会被缓冲，仅在
 * ParamDownloadEnd 时被原子提交。 */
static void test_block_param_download_buffered(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0143");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "OLD", 3U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

    /* 标签写被暂存，不会立即生效。 */
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "NEW", 3U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    uint8_t buf[8];
    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     3);
    assert_memory_equal(buf, "OLD", 3);

    /* ParamDownloadEnd 提交缓冲的写。 */
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     3);
    assert_memory_equal(buf, "NEW", 3);
}

/* ParamBreak 取消块下载，且不应用任何缓冲的写。 */
static void test_block_param_download_break(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0144");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "OLD", 3U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "NEW", 3U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_BREAK), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    uint8_t buf[8];
    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     3);
    assert_memory_equal(buf, "OLD", 3);

    /* break 之后的 DownloadEnd 属于意外 -> 0x8036 (0324/0084)。 */
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* ParamDownloadStore 完成下载并触发 DS_UPLOAD_REQ (10.4.2)；通知由真实
 * 设备泵在 ISDU 传输空闲后发布。 */
static void test_param_download_store_raises_ds_upload_req(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0078");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0079");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0321");
    (void) state;
    iolink_test_device_t dev;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);

    iolink_isdu_ctx_t* isdu = test_dll_isdu(&dev.ctx);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);

    assert_int_equal(
        test_params_write(&dev.params, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "OLD", 3U)
            .code,
        0);

    uint8_t resp[2];
    assert_int_equal(send_system_command(isdu, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);

    assert_int_equal(
        isdu_send_write_request(isdu, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "NEW", 3U),
        1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);

    assert_int_equal(send_system_command(isdu, IOLINK_CMD_PARAM_DOWNLOAD_STORE), 1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);

    uint8_t buf[8];
    assert_int_equal(
        test_params_read(&dev.params, IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf)).len, 3);
    assert_memory_equal(buf, "NEW", 3);

    /* store 应答内不出现事件：DS_UPLOAD_FLAG 已置位，通知被推迟到
       ISDU 传输空闲。 */
    assert_true(ds->upload_event_pending);
    assert_false(iolink_events_pending(events));
    assert_int_equal(iolink_ds_state_property(ds) & 0x80U, 0x80U);

    /* 应答已被读出，主站随后用 FlowCTRL IDLE 把传输送回 Idle。 */
    iolink_isdu_od_read(isdu, IOLINK_FLOWCTRL_IDLE, NULL, 0U);
    assert_true(iolink_isdu_is_idle(isdu));
    iolink_device_process(&dev.ctx);
    assert_false(ds->upload_event_pending);

    iolink_event_t ev;
    assert_true(iolink_events_pop(events, &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
}

/* Table B.10：Parameter_Checksum 反映当前参数集。直接的
 * 参数写必须已体现在校验和中，而 ParamDownloadStore
 * 不得改变它（一致性 0078）。 */
static void test_ds_checksum_stable_across_store(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0078");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "DS-SET2", 7U)
                         .code,
                     0);

    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_DATA_STORAGE, 4U), 1);
    iolink_isdu_process(&ctx);
    uint8_t cks0[4];
    assert_int_equal(isdu_collect_response(&ctx, cks0, sizeof(cks0)), 4);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_STORE), 1);
    iolink_isdu_process(&ctx);
    uint8_t dummy[2];
    (void) isdu_collect_response(&ctx, dummy, sizeof(dummy));

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_DATA_STORAGE, 4U), 1);
    iolink_isdu_process(&ctx);
    uint8_t cks1[4];
    assert_int_equal(isdu_collect_response(&ctx, cks1, sizeof(cks1)), 4);

    assert_memory_equal(cks0, cks1, sizeof(cks0));
}

/* 0081：ParamBreak 在每个阶段中止上传，且不应用数据。 */
static void test_0081_upload_abort_points(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0081");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];

    /* 在 UploadStart 之后直接中止。 */
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_BREAK), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* 在上传活动期间中止。 */
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    iolink_ds_process(&ds);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_BREAK), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0324：Idle 中的意外结束命令 -> 0x8036。 */
static void test_0324_unexpected_end_in_idle(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0324");
    (void) state;
    const uint8_t cmds[] = {IOLINK_CMD_PARAM_UPLOAD_END, IOLINK_CMD_PARAM_BREAK,
                            IOLINK_CMD_PARAM_DOWNLOAD_END};
    for (size_t i = 0U; i < sizeof(cmds); i++) {
        iolink_isdu_ctx_t ctx;
        iolink_ds_ctx_t ds;
        assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
        ds.od_app = test_params_od(test_env_params(&g_test_env));
        assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
        test_isdu_bind_params(&ctx, &g_test_env);
        ctx.ds_ctx = &ds;
        assert_int_equal(send_system_command(&ctx, cmds[i]), 1);
        iolink_isdu_process(&ctx);
        uint8_t resp[2];
        assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
        assert_int_equal(resp[0], 0x80U);
        assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
        assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    }
}

/* 0325：活动上传期间参数写会被拒绝。 */
static void test_0325_write_during_upload(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0325");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    iolink_ds_process(&ds);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOADING);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "X", 1U), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0326：活动下载期间参数读会被拒绝，而
 * DataStorageIndex 仍可读。 */
static void test_0326_read_during_download(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0326");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_DATA_STORAGE, 0U), 1);
    iolink_isdu_process(&ctx);
    uint8_t ds_buf[32];
    assert_true(isdu_collect_response(&ctx, ds_buf, sizeof(ds_buf)) > 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0147：第二次 DownloadStart 会重启下载且不报错。 */
static void test_0147_double_download_start(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0147");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "SET1", 4U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "TMP", 3U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "SET2", 4U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    uint8_t buf[8];
    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     4);
    assert_memory_equal(buf, "SET2", 4);
}

/* 0328：启动相反动作会中断当前动作。 */
static void test_0328_switch_upload_download(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0328");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    iolink_ds_process(&ds);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
}

/* 0330：Download 期间的 UploadStart/UploadEnd 会丢弃已暂存的值。 */
static void test_0330_upload_discards_download(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0330");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];
    uint8_t buf[8];

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "SET1", 4U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "SET2", 4U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     4);
    assert_memory_equal(buf, "SET1", 4);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "SET2", 4U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_UPLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     4);
    assert_memory_equal(buf, "SET1", 4);
}

/* 0082：直接参数修改之后的下载。 */
static void test_0082_download_after_modification(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0082");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];
    uint8_t buf[8];

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "SET1", 4U)
                         .code,
                     0);
    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "MOD", 3U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "SET2", 4U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     4);
    assert_memory_equal(buf, "SET2", 4);
}

/* 0083：下载在恢复出厂设置后还原参数集。 */
static void test_0083_download_after_factory_reset(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0083");
    (void) state;
    iolink_isdu_ctx_t ctx;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &g_null_cell), 0);
    ds.od_app = test_params_od(test_env_params(&g_test_env));
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    uint8_t resp[2];
    uint8_t buf[8];

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "SET1", 4U)
                         .code,
                     0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_RESTORE_FACTORY_SETTINGS), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    const iolink_result_t cleared_result = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(cleared_result.code, 0);
    assert_int_equal(cleared_result.len, 0);

    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_START), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "SET1", 4U),
        1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_isdu_init(&ctx, &g_null_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &ds;
    assert_int_equal(send_system_command(&ctx, IOLINK_CMD_PARAM_DOWNLOAD_END), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                      buf, sizeof(buf))
                         .len,
                     4);
    assert_memory_equal(buf, "SET1", 4);
}

/* 0143：多参数集的完整 Config4/Block 下载，以原子方式
 * 提交；暂存值不得在 DownloadEnd 之前泄漏，校验和
 * 必须跟随已提交的集合。 */
static void test_0143_multi_parameter_block(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0143");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "OLD1", "OLD2", "OLD3");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;
    const uint32_t checksum_old = ds_block_checksum(&f);
    uint8_t resp[2] = {0U};

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
    ds_block_write_tags(&f, "NEW1", "NEW2", "NEW3");

    /* 块仍被缓冲时依然是旧集合。 */
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "OLD1");
    ds_block_assert_tag(&f, IOLINK_IDX_FUNCTION_TAG, "OLD2");
    ds_block_assert_tag(&f, IOLINK_IDX_LOCATION_TAG, "OLD3");
    assert_int_equal(ds_block_checksum(&f), checksum_old);

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "NEW1");
    ds_block_assert_tag(&f, IOLINK_IDX_FUNCTION_TAG, "NEW2");
    ds_block_assert_tag(&f, IOLINK_IDX_LOCATION_TAG, "NEW3");
    assert_int_not_equal(ds_block_checksum(&f), checksum_old);

    /* 单纯的块下载本身不会触发 DS_UPLOAD_REQ。 */
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
    assert_false(f.ds.upload_event_pending);
}

/* 0147：第二次 DownloadStart 重启下载；第一次尝试暂存的
 * 值被丢弃，第二次的集合被提交。 */
static void test_0147_double_download_start_full(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0147");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1A", "SET1B", "SET1C");
    iolink_ds_clear_upload(&f.ds);
    const uint32_t checksum_set1 = ds_block_checksum(&f);
    uint8_t resp[2] = {0U};

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
    ds_block_write_tags(&f, "TMP1", "TMP2", "TMP3");

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
    ds_block_write_tags(&f, "SET2A", "SET2B", "SET2C");
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)), 0);

    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET2A");
    ds_block_assert_tag(&f, IOLINK_IDX_FUNCTION_TAG, "SET2B");
    ds_block_assert_tag(&f, IOLINK_IDX_LOCATION_TAG, "SET2C");
    assert_int_not_equal(ds_block_checksum(&f), checksum_set1);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0321：单个参数写不得触发 DS_UPLOAD_REQ / 置位该标志；
 * 而 ParamDownloadStore 必须触发。 */
static void test_0321_single_write_no_upload(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0321");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "OLD", "OLD", "OLD");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;
    uint8_t resp[2] = {0U};

    /* a/b/c：单个参数写会改变校验和，但不得
       请求 Data Storage 或置位 DS_UPLOAD_FLAG。 */
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "ONE", 3U,
                                    resp, sizeof(resp)),
                     0);
    iolink_ds_process(&f.ds);
    assert_true(ds_block_checksum(&f) != 0U);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
    assert_false(f.ds.upload_event_pending);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);

    /* d/e/f/g：DSIdle_2 中的 ParamDownloadStore 触发请求与标志。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);
    assert_true(f.ds.upload_event_pending);
}

/* 0322：DS_UPLOAD_FLAG 必须在两次 store/upload
 * 与 download 循环中遵循 1/0/1/0 序列。 */
static void test_0322_upload_flag_four_step(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0322");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "A", "B", "C");
    iolink_ds_clear_upload(&f.ds);
    uint8_t resp[2] = {0U};

    /* a/b：ParamDownloadStore -> DSIdle_2，标志为 1。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);

    /* c/d：处于 DSIdle_2 时的 DS_UploadEnd -> 标志为 0。 */
    assert_int_equal(ds_block_ds_command(&f, 0x02U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);

    /* e/f：再一次 ParamDownloadStore -> 标志为 1。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);

    /* g/h：处于 DSIdle_2 时的 DS_DownloadEnd -> 标志为 0。 */
    assert_int_equal(ds_block_ds_command(&f, 0x04U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0327：上传期间的意外参数写会以 0x8022 被拒绝，
 * DownloadEnd 会丢弃上传，此后的一次写则成功。 */
static void test_0327_unexpected_in_upload(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0327");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    uint8_t resp[2] = {0U};

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "X", 1U,
                                    resp, sizeof(resp)),
                     2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* 第二次 UploadStart 会重启上传（无错误）。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "Y", 1U,
                                    resp, sizeof(resp)),
                     2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* DownloadEnd 终止上传；随后的写成功。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "Z", 1U,
                                    resp, sizeof(resp)),
                     0);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "Z");

    /* g/h/i/j：dataStorage=true。ParamDownloadStore 中止活动上传，
       触发 DS_UPLOAD_REQ 并置位 DS_UPLOAD_FLAG；DS_UploadEnd 清除它。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)), 0);
    assert_true(f.ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);
    assert_int_equal(ds_block_ds_command(&f, 0x02U, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0328：Upload -> Download -> Upload 的切换会中断每个活动动作，
 * 并保持新状态的参数访问锁。 */
static void test_0328_switch_states_full(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0328");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    uint8_t resp[2] = {0U};

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "A", 1U,
                                    resp, sizeof(resp)),
                     2);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* Upload -> Download。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(ds_block_read(&f, IOLINK_IDX_APPLICATION_TAG, 0U, resp, sizeof(resp)), 2);
    assert_int_equal(resp[0], 0x80U);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* Download -> Upload。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "B", 1U,
                                    resp, sizeof(resp)),
                     2);
    assert_int_equal(resp[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_END, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0330：Download 期间的 UploadStart/UploadEnd 会丢弃已暂存的值；
 * 原参数集在每一步都保持可读。 */
static void test_0330_upload_discards_download_full(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0330");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    uint8_t resp[2] = {0U};

    /* a：原始值。 */
    uint8_t buf[8] = {0U};
    assert_int_equal(ds_block_read(&f, IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf)), 4);
    assert_memory_equal(buf, "SET1", 4);

    /* b/c：Download + 暂存的集合 2。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    ds_block_write_tags(&f, "SET2", "SET2", "SET2");

    /* d/e：UploadStart 丢弃暂存的下载；读操作返回集合 1。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)), 0);
    assert_int_equal(ds_block_read(&f, IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf)), 4);
    assert_memory_equal(buf, "SET1", 4);

    /* f：UploadEnd 使集合保持完好。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_END, resp, sizeof(resp)), 0);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET1");

    /* g/h/i：第二次下载同样被 UploadEnd 丢弃。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    ds_block_write_tags(&f, "SET3", "SET3", "SET3");
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_UPLOAD_END, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET1");
    ds_block_assert_tag(&f, IOLINK_IDX_FUNCTION_TAG, "SET1");
    ds_block_assert_tag(&f, IOLINK_IDX_LOCATION_TAG, "SET1");
}

/* 0082：在直接（非块）修改之后，块下载会还原
 * 已存储的集合，而仅做修改并不会请求 DS 上传。 */
static void test_0082_restore_after_direct_change(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0082");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;
    const uint32_t checksum_set1 = ds_block_checksum(&f);
    uint8_t resp[2] = {0U};

    /* 块下载之外的直接修改。 */
    assert_int_equal(
        test_params_write(&f.params, IOLINK_IDX_APPLICATION_TAG, 0U, (const uint8_t*) "MOD", 3U)
            .code,
        0);
    iolink_ds_process(&f.ds);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
    assert_false(f.ds.upload_event_pending);

    /* 通过块下载路径还原集合 1。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    ds_block_write_tags(&f, "SET1", "SET1", "SET1");
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)), 0);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET1");
    assert_int_equal(ds_block_checksum(&f), checksum_set1);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0083：恢复出厂设置后再进行块下载，会还原
 * 已存储的集合及其校验和。 */
static void test_0083_restore_after_factory_reset(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0083");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "FACT", "FACT", "FACT");
    iolink_ds_clear_upload(&f.ds);
    const uint32_t checksum_factory = ds_block_checksum(&f);
    uint8_t resp[2] = {0U};
    const uint8_t factory_cmd = IOLINK_CMD_RESTORE_FACTORY_SETTINGS;

    assert_int_equal(
        ds_block_write(&f, IOLINK_IDX_SYSTEM_COMMAND, 0U, &factory_cmd, 1U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);

    /* 已存储的主站集合被再次下载。 */
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)), 0);
    ds_block_write_tags(&f, "FACT", "FACT", "FACT");
    assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)), 0);
    ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "FACT");
    ds_block_assert_tag(&f, IOLINK_IDX_FUNCTION_TAG, "FACT");
    ds_block_assert_tag(&f, IOLINK_IDX_LOCATION_TAG, "FACT");
    assert_int_equal(ds_block_checksum(&f), checksum_factory);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
}

/* 0084：ParamBreak 在三个时间点中止块下载且不改变
 * 活动集合；break 之后的 DownloadEnd 属于意外（0x8036）。 */
static void test_0084_download_abort_points(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0084");
    (void) state;
    ds_block_fixture_t f;
    ds_block_fixture_init(&f);
    ds_block_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    const uint32_t checksum_set1 = ds_block_checksum(&f);
    uint8_t resp[2] = {0U};

    for (int point = 0; point < 3; point++) {
        assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)),
                         0);
        assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
        if (point == 1) {
            assert_int_equal(ds_block_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U,
                                            (const uint8_t*) "TMP", 3U, resp, sizeof(resp)),
                             0);
        }
        else if (point == 2) {
            ds_block_write_tags(&f, "TMP", "TMP", "TMP");
        }
        assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_BREAK, resp, sizeof(resp)), 0);
        assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
        assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
        assert_int_equal(ds_block_checksum(&f), checksum_set1);
        ds_block_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET1");

        /* break 之后的 DownloadEnd -> 0x8036。 */
        assert_int_equal(ds_block_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_END, resp, sizeof(resp)),
                         2);
        assert_int_equal(resp[0], 0x80U);
        assert_int_equal(resp[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
        assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    }
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_back_to_box_restores_defaults, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_reset_commands_clear_diagnostics, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_reserved_commands_rejected, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_system_command_disabled_at_runtime, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_multi_byte_system_command_rejected, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_reset_discards_staged_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_access_locks_reject_isdu_paths, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_ds_download_rejected_by_access_lock, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_restore_factory_settings_resets_access_locks,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_device_reset_preserves_access_locks, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(
            test_application_reset_restores_delivery_lock_and_holds_event, test_setup,
            test_teardown),
        cmocka_unit_test_setup_teardown(test_factory_reset_discards_active_upload, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_factory_reset_discards_active_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(
            test_restore_factory_settings_failure_returns_temp_unavailable, test_setup,
            test_teardown),
        cmocka_unit_test_setup_teardown(test_back_to_box_hook_failure_keeps_communication,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_ds_command_busy, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_param_lock_does_not_block_ds_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_block_param_download_buffered, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_block_param_download_break, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_param_download_store_raises_ds_upload_req, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_ds_checksum_stable_across_store, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0081_upload_abort_points, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0324_unexpected_end_in_idle, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0325_write_during_upload, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0326_read_during_download, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0147_double_download_start, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0328_switch_upload_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0330_upload_discards_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0082_download_after_modification, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0083_download_after_factory_reset, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0143_multi_parameter_block, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0147_double_download_start_full, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0321_single_write_no_upload, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0322_upload_flag_four_step, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0327_unexpected_in_upload, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0328_switch_states_full, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0330_upload_discards_download_full, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0082_restore_after_direct_change, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0083_restore_after_factory_reset, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0084_download_abort_points, test_setup, test_teardown),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
