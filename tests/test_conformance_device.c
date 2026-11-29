/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "conformance_device.h"
#include "conformance_profiles.h"
#include "dll_access.h"
#include "iolinki/data_storage.h"
#include "iolinki/isdu.h"
#include "iolinki/protocol.h"
#include "conformance_test.h"
#include "test_helpers.h"

static int noop_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void noop_phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static const iolink_phy_api_t k_noop_phy = {
    .init = noop_phy_init,
    .set_mode = noop_phy_set_mode,
};

static iolink_app_t* const s_no_instance_cell = NULL;

static int test_setup(void** state)
{
    (void) state;
    return 0;
}

static int test_teardown(void** state)
{
    (void) state;
    return 0;
}

static void make_isdu_ctx(conformance_device_t* app, iolink_isdu_ctx_t* ctx,
                          iolink_app_t* const * self_ref)
{
    assert_int_equal(iolink_isdu_init(ctx, self_ref), 0);
    ctx->event_ctx = iolink_device_get_events_ctx(&app->device);
    ctx->ds_ctx = iolink_device_get_ds_ctx(&app->device);
    ctx->dll_ctx = test_dll(&app->device);
    ctx->device_info = &app->device.device_info;
    ctx->od = app->config.od;
    ctx->direct_param_page2 = app->device.direct_param_page2;
}

static int read_object(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* out,
                       size_t out_len)
{
    if (isdu_send_read_request(ctx, index, subindex) != 1) {
        return -1;
    }
    iolink_isdu_process(ctx);
    return isdu_collect_response(ctx, out, out_len);
}

/* 设备 API 的 NOT_HANDLED 只表示"缺索引"，wrapper 负责把它迁回 0x11；
 * 已存在对象上的其它正码必须原样返回，不能被压成同一个码。 */
static void test_conformance_param_wrapper_error_codes(void** state)
{
    (void) state;
    conformance_device_t app;
    uint8_t buf[8] = {0U};
    size_t len = sizeof(buf);
    const uint16_t missing_index = 0x7FFFU;

    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);

    /* 不存在的索引：迁移前契约是 IDX_NOT_AVAIL（0x11）。 */
    assert_int_equal(conformance_device_read_param(&app, missing_index, 0U, buf, &len),
                     IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    assert_int_equal(conformance_device_write_param(&app, missing_index, 0U, buf, 1U),
                     IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);

    /* 已存在对象的越界子索引：0x12，不是 0x11。 */
    len = sizeof(buf);
    const int sub_result =
        conformance_device_read_param(&app, CONFORMANCE_CONFIG2_INDEX, 1U, buf, &len);
    assert_int_equal(sub_result, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    assert_int_not_equal(sub_result, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);

    /* 已存在对象的长度错误：0x34，同样不被误映射。 */
    const int len_result =
        conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, buf, 0U);
    assert_int_equal(len_result, IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
    assert_int_not_equal(len_result, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
}

/* 0155/0316/0317/0318：应用层复位观测钩子。 */
static void test_conformance_reset_observation(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0316");
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);

    const conformance_reset_observation_t* obs = conformance_device_reset_observation(&app);
    assert_non_null(obs);
    assert_int_equal(obs->startup_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_POWER_ON);
    assert_true(conformance_device_is_default_state(&app));

    uint8_t value[CONFORMANCE_CONFIG1_MAX];
    (void) memset(value, 0x5A, sizeof(value));
    assert_int_equal(
        conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, value, sizeof(value)),
        0);
    assert_false(conformance_device_is_default_state(&app));

    /* 0x80 Device Reset 保留参数并记录原因。 */
    iolink_isdu_execute_system_command(test_dll_isdu(&app.device), IOLINK_CMD_DEVICE_RESET);
    conformance_device_process(&app);
    assert_int_equal(obs->device_reset_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_DEVICE);
    assert_false(conformance_device_is_default_state(&app));

    /* 0x81 Application Reset 恢复应用默认值。 */
    iolink_isdu_execute_system_command(test_dll_isdu(&app.device), IOLINK_CMD_APPLICATION_RESET);
    conformance_device_process(&app);
    assert_int_equal(obs->application_reset_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_APPLICATION);
    assert_true(conformance_device_is_default_state(&app));

    /* 真实 0x82 通知由 on_reset 记录；紧随其后的 host 钩子只消费该通知，
     * 不重复计数。 */
    iolink_isdu_execute_system_command(test_dll_isdu(&app.device),
                                       IOLINK_CMD_RESTORE_FACTORY_SETTINGS);
    conformance_device_process(&app);
    assert_int_equal(obs->factory_reset_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_FACTORY);
    conformance_device_note_factory_reset(&app);
    assert_int_equal(obs->factory_reset_count, 1U);
    assert_true(conformance_device_is_default_state(&app));

    /* 连续的 CLI factoryreset 每次都计数。 */
    conformance_device_note_factory_reset(&app);
    assert_int_equal(obs->factory_reset_count, 2U);
    assert_true(conformance_device_is_default_state(&app));

    conformance_device_note_back_to_box(&app);
    assert_int_equal(obs->back_to_box_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_BACK_TO_BOX);
    assert_true(conformance_device_is_default_state(&app));

    conformance_device_note_back_to_box(&app);
    assert_int_equal(obs->back_to_box_count, 2U);
    assert_true(conformance_device_is_default_state(&app));

    assert_int_equal(conformance_device_power_cycle(&app, &k_noop_phy, NULL), 0);
    assert_int_equal(obs->startup_count, 2U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_POWER_ON);
    assert_int_equal(obs->device_reset_count, 1U);
    assert_int_equal(obs->application_reset_count, 1U);

    conformance_device_close(&app);
}

/* 0080：本地 teach-in 修改参数并请求一次 DS 上传。 */
static void test_conformance_local_change(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0080");
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);

    const uint16_t before = app.config2;
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&app.device);
    assert_non_null(ds);
    const uint32_t checksum_before = iolink_ds_checksum(ds);

    assert_int_equal(conformance_device_local_change(&app), 0);
    assert_int_equal(app.config2, (uint16_t) (before + 1U));
    assert_int_equal(app.local_change_count, 1U);
    assert_int_equal(iolink_ds_state_property(ds) & 0x80U, 0x80U);
    assert_true(ds->upload_event_pending);
    assert_int_not_equal(iolink_ds_checksum(ds), checksum_before);

    conformance_device_close(&app);
}

/* 0373：事件前后 DeviceStatus / DetailedDeviceStatus 的联动。 */
static void test_conformance_event_device_status(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0373");
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);

    /* 事件窗口由假时钟推进；设备其余时间戳仍用应用时钟。 */
    static const iolink_clock_t test_clock = {.time_us = iolink_test_time_us,
                                              .self_ref = &s_no_instance_cell};
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&app.device);
    events->clock = &test_clock;

    iolink_isdu_ctx_t ctx;
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t response[64];

    assert_int_equal(read_object(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, response, sizeof(response)),
                     1);
    assert_int_equal(response[0], IOLINK_DEVICE_STATUS_OK);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    int len = read_object(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, response, sizeof(response));
    assert_int_equal(len, 0);

    assert_int_equal(conformance_device_inject_event(&app, 0x8C10U, IOLINK_EVENT_TYPE_WARNING), 0);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(read_object(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, response, sizeof(response)),
                     1);
    assert_int_equal(response[0], IOLINK_DEVICE_STATUS_OUT_OF_SPEC);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    len = read_object(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, response, sizeof(response));
    assert_int_equal(len, 3);
    assert_int_equal(response[1], 0x8CU);
    assert_int_equal(response[2], 0x10U);

    iolink_events_memory_write(events, 0U, 0U);
    assert_int_equal(conformance_device_clear_event(&app, 0x8C10U), 0);
    test_clock_advance_ms(120U);
    iolink_events_process(events);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    len = read_object(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, response, sizeof(response));
    assert_int_equal(len, 0);
    iolink_events_memory_write(events, 0U, 0U);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(read_object(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, response, sizeof(response)),
                     1);
    assert_int_equal(response[0], IOLINK_DEVICE_STATUS_OK);

    conformance_device_close(&app);
}

static void test_conformance_full_profile(void** state)
{
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);

    assert_int_equal(iolink_device_get_pd_in_len(&app.device), 3U);
    assert_int_equal(iolink_device_get_pd_out_len(&app.device), 1U);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&app.device);
    assert_non_null(ds);
    assert_int_equal(iolink_ds_param_count(ds), 10U);

    uint8_t buf[256];
    size_t len = sizeof(buf);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, buf, &len),
                     0);
    assert_int_equal(len, CONFORMANCE_CONFIG1_MAX);
    assert_int_equal(buf[0], 0x49U);

    uint8_t too_short[63];
    (void) memset(too_short, 0x11, sizeof(too_short));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, too_short,
                                                    sizeof(too_short)),
                     IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);

    uint8_t too_long[65];
    (void) memset(too_long, 0x22, sizeof(too_long));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, too_long,
                                                    sizeof(too_long)),
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);

    uint8_t config1[CONFORMANCE_CONFIG1_MAX];
    (void) memset(config1, 0x5A, sizeof(config1));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, config1,
                                                    sizeof(config1)),
                     0);
    len = sizeof(buf);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, buf, &len),
                     0);
    assert_int_equal(len, sizeof(config1));
    assert_memory_equal(buf, config1, sizeof(config1));

    const uint8_t config2[2] = {0x12U, 0x34U};
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG2_INDEX, 0U, config2,
                                                    sizeof(config2)),
                     0);
    len = sizeof(buf);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG2_INDEX, 0U, buf, &len),
                     0);
    assert_int_equal(len, 2U);
    assert_memory_equal(buf, config2, 2U);

    uint8_t config3[CONFORMANCE_CONFIG3_MAX];
    for (size_t i = 0U; i < sizeof(config3); i++) {
        config3[i] = (uint8_t) i;
    }
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG3_INDEX, 0U, config3,
                                                    sizeof(config3)),
                     0);
    len = sizeof(buf);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG3_INDEX, 0U, buf, &len),
                     0);
    assert_int_equal(len, sizeof(config3));
    assert_memory_equal(buf, config3, sizeof(config3));

    uint8_t block[CONFORMANCE_CONFIG4_SIZE];
    (void) memset(block, 0xA5, sizeof(block));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG4_INDEX0 + 2U, 0U,
                                                    block, sizeof(block)),
                     0);
    len = sizeof(buf);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG4_INDEX0 + 2U, 0U, buf, &len), 0);
    assert_int_equal(len, sizeof(block));
    assert_memory_equal(buf, block, sizeof(block));

    assert_int_equal(conformance_device_inject_event(&app, 0x8C00U, IOLINK_EVENT_TYPE_WARNING), 0);
    assert_true(iolink_events_pending(iolink_device_get_events_ctx(&app.device)));
    assert_int_equal(conformance_device_local_change(&app), 0);
    assert_int_equal(iolink_ds_state_property(iolink_device_get_ds_ctx(&app.device)) & 0x80U,
                     0x80U);

    assert_int_equal(conformance_device_tick(&app, true), 0);
    assert_int_equal(app.counter, 1U);
    assert_int_equal(app.output[0], 0U);

    conformance_device_close(&app);
}

/* 0146：Download 期间的非法参数结构会毒化传输；
 * DownloadEnd 返回 PAR_SETINCONSIST 并保留旧值。 */
static void test_conformance_0146_illegal_download(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0146");
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_FULL),
                                &k_noop_phy, NULL),
        0);
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&app.device);
    assert_non_null(ds);

    uint8_t original[CONFORMANCE_CONFIG1_MAX];
    size_t original_len = sizeof(original);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, original, &original_len),
        0);
    assert_int_equal(original_len, sizeof(original));

    iolink_isdu_ctx_t ctx;
    uint8_t response[8];

    /* 全流程走线上 ISDU：DownloadStart -> 合法参数（暂存）-> 非法结构
       （0x8033，毒化传输）-> DownloadEnd。结束命令的错误必须在线路上
       表现为 0x8041，而不只是内部返回值 -4。 */
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    const uint8_t start = IOLINK_CMD_PARAM_DOWNLOAD_START;
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &start, 1U), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, response, sizeof(response)), 0);
    assert_int_equal(ds->state, IOLINK_DS_STATE_DOWNLOADING);

    uint8_t valid[CONFORMANCE_CONFIG1_MAX];
    (void) memset(valid, 0x5A, sizeof(valid));
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_send_write_request(&ctx, CONFORMANCE_CONFIG1_INDEX, 0U, valid,
                                             (uint8_t) sizeof(valid)),
                     1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, response, sizeof(response)), 0);

    uint8_t illegal[CONFORMANCE_CONFIG1_MAX + 1U];
    (void) memset(illegal, 0x6B, sizeof(illegal));
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_send_write_request(&ctx, CONFORMANCE_CONFIG1_INDEX, 0U, illegal,
                                             (uint8_t) sizeof(illegal)),
                     1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, response, sizeof(response)), 2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    const uint8_t end = IOLINK_CMD_PARAM_DOWNLOAD_END;
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, &end, 1U), 1);
    iolink_isdu_process(&ctx);
    uint8_t end_response[8] = {0U};
    assert_int_equal(isdu_collect_response(&ctx, end_response, sizeof(end_response)), 2);
    assert_int_equal(end_response[0], 0x80U);
    assert_int_equal(end_response[1], IOLINK_ISDU_ERROR_PARAM_INCONSISTENT); /* 0x41 */
    assert_int_equal(ds->state, IOLINK_DS_STATE_IDLE);

    uint8_t readback[CONFORMANCE_CONFIG1_MAX];
    size_t readback_len = sizeof(readback);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, readback, &readback_len),
        0);
    assert_int_equal(readback_len, sizeof(original));
    assert_memory_equal(readback, original, sizeof(original));

    conformance_device_close(&app);
}

static void test_conformance_pdout_only_profile(void** state)
{
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_PDOUT_ONLY),
                                &k_noop_phy, NULL),
        0);
    assert_int_equal(iolink_device_get_pd_in_len(&app.device), 0U);
    assert_int_equal(iolink_device_get_pd_out_len(&app.device), 1U);
    assert_int_equal(conformance_device_tick(&app, false), 0);
    conformance_device_close(&app);
}

static void test_conformance_minimal_profile(void** state)
{
    (void) state;
    conformance_device_t app;
    assert_int_equal(
        conformance_device_init(&app, conformance_profile_get(CONFORMANCE_PROFILE_MINIMAL),
                                &k_noop_phy, NULL),
        0);
    assert_int_equal(iolink_device_get_pd_in_len(&app.device), 0U);
    assert_int_equal(iolink_device_get_pd_out_len(&app.device), 0U);
    conformance_device_close(&app);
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
        cmocka_unit_test_setup_teardown(test_conformance_full_profile, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_param_wrapper_error_codes, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_0146_illegal_download, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_pdout_only_profile, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_minimal_profile, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_reset_observation, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_local_change, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_conformance_event_device_status, test_setup,
                                        test_teardown),
    };
    return cmocka_run_group_tests(tests, group_setup, group_teardown);
}
