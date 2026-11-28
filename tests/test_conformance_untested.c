/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * 覆盖 387 项审计中仍列为未测试的 Test Spec 用例。
 * 需要真实断电重启的用例，通过在库边界重新初始化设备/参数上下文
 * 来执行；物理 OFF/ON 仍是外部 HIL 步骤。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "conformance_device.h"
#include "conformance_profiles.h"
#include "iolinki/data_storage.h"
#include "iolinki/device.h"
#include "iolinki/device_info.h"
#include "dll_access.h"
#include "iolinki/events.h"
#include "iolinki/isdu.h"
#include "iolinki/protocol.h"
#include "conformance_test.h"
#include "test_helpers.h"

static iolink_test_env_t g_test_env;

static iolink_app_t* const s_no_instance_cell = NULL;

#define TEST_NVM_SLOTS 8U
static char g_test_nvm[TEST_NVM_SLOTS][64];
static size_t g_test_nvm_count;

static void cleanup_test_nvm(void)
{
    for (size_t i = 0U; i < g_test_nvm_count; i++) {
        (void) remove(g_test_nvm[i]);
    }
}

/* 每个进程与 tag 一个 NVM 文件：并行的 ctest 运行 / 构建树不得
   共用同一个持久化文件。 */
static const char* unique_nvm_path(const char* tag)
{
    static int registered = 0;
    if (registered == 0) {
        (void) atexit(cleanup_test_nvm);
        registered = 1;
    }
    if (g_test_nvm_count >= TEST_NVM_SLOTS) {
        return g_test_nvm[TEST_NVM_SLOTS - 1U]; /* 不会发生：每个用例只有一个路径 */
    }
    char* path = g_test_nvm[g_test_nvm_count];
    (void) snprintf(path, sizeof(g_test_nvm[0]), "/tmp/iolink-untested-%s-%ld.nvm", tag,
                    (long) getpid());
    (void) remove(path);
    g_test_nvm_count++;
    return path;
}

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

static int noop_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void noop_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static const iolink_phy_api_t k_noop_phy = {
    .init = noop_init,
    .set_mode = noop_set_mode,
};

static void make_isdu_ctx(conformance_device_t* app, iolink_isdu_ctx_t* ctx,
                          iolink_app_t* const * self_ref)
{
    assert_int_equal(iolink_isdu_init(ctx, self_ref), 0);
    test_isdu_bind_params(ctx, &g_test_env);
    ctx->event_ctx = iolink_device_get_events_ctx(&app->device);
    ctx->ds_ctx = iolink_device_get_ds_ctx(&app->device);
    ctx->dll_ctx = test_dll(&app->device);
    ctx->od = app->config.od;
    ctx->direct_param_page2 = app->device.direct_param_page2;
}

/* 调用方负责准备上下文（make_isdu_ctx() 或显式 init）；不要
   在此重新初始化，否则已绑定的 device/OD/DS 指针会丢失。 */
static int isdu_read(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* out,
                     size_t out_len)
{
    assert_int_equal(isdu_send_read_request(ctx, index, subindex), 1);
    iolink_isdu_process(ctx);
    return isdu_collect_response(ctx, out, out_len);
}

static int isdu_write(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, const uint8_t* data,
                      uint8_t data_len, uint8_t* out, size_t out_len)
{
    assert_int_equal(isdu_send_write_request(ctx, index, subindex, data, data_len), 1);
    iolink_isdu_process(ctx);
    return isdu_collect_response(ctx, out, out_len);
}

/* 通过绑定到活动设备的 ISDU 上下文读取 ErrorCount。 */
static uint16_t device_error_count(iolink_device_ctx_t* device)
{
    /* ErrorCount 由已绑定的 DLL 计数器推导，因此在新建上下文上
       绑定它们（iolink_isdu_init() 会清除指针字段）。 */
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.dll_ctx = test_dll(device);
    uint8_t data[2] = {0U};
    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_ERROR_COUNT, 0U), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, data, sizeof(data)), 2);
    return (uint16_t) (((uint16_t) data[0] << 8) | data[1]);
}

/* ------------------------------------------------------------------------- */
/* SDCI_TC_0063 / 0064：长度错误必须使 Config1 保持不变                       */
/* ------------------------------------------------------------------------- */

static void test_0063_0064_length_errors_preserve_config1(void** state)
{
    (void) state;
    const char* nvm = unique_nvm_path("0063");
    (void) remove(nvm);

    conformance_device_t app;
    assert_int_equal(conformance_device_init(
                         &app, conformance_profile_get(CONFORMANCE_PROFILE_FULL), &k_noop_phy, nvm),
                     0);

    uint8_t before[CONFORMANCE_CONFIG1_MAX];
    size_t before_len = sizeof(before);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, before, &before_len), 0);
    assert_int_equal(before_len, CONFORMANCE_CONFIG1_MAX);

    /* 0063：70 字节超过固定的 64 字节长度。 */
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0063");
    uint8_t too_long[70];
    (void) memset(too_long, 0xA5, sizeof(too_long));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, too_long,
                                                    sizeof(too_long)),
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    uint8_t after_overrun[CONFORMANCE_CONFIG1_MAX];
    size_t after_overrun_len = sizeof(after_overrun);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U,
                                                   after_overrun, &after_overrun_len),
                     0);
    assert_int_equal(after_overrun_len, CONFORMANCE_CONFIG1_MAX);
    assert_memory_equal(after_overrun, before, sizeof(before));

    /* 0064：63 字节少了一个字节。 */
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0064");
    uint8_t too_short[63];
    (void) memset(too_short, 0x5A, sizeof(too_short));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, too_short,
                                                    sizeof(too_short)),
                     IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
    uint8_t after_underrun[CONFORMANCE_CONFIG1_MAX];
    size_t after_underrun_len = sizeof(after_underrun);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U,
                                                   after_underrun, &after_underrun_len),
                     0);
    assert_int_equal(after_underrun_len, CONFORMANCE_CONFIG1_MAX);
    assert_memory_equal(after_underrun, before, sizeof(before));

    conformance_device_close(&app);
    (void) remove(nvm);
}

/* ------------------------------------------------------------------------- */
/* SDCI_TC_0122 / 0123：OPERATE 状态下的 ApplicationSpecificTag               */
/* ------------------------------------------------------------------------- */

static void test_0123_application_tag_overlong_preserves_value(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0123");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0122");
    (void) state;
    const char* nvm = unique_nvm_path("0123");
    (void) remove(nvm);

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    conformance_device_t app;
    assert_int_equal(conformance_device_init(
                         &app, conformance_profile_get(CONFORMANCE_PROFILE_FULL), &g_phy_mock, nvm),
                     0);
    move_to_operate_ctx(&app.device);
    assert_int_equal(iolink_device_get_state(&app.device), IOLINK_DLL_STATE_OPERATE);

    const uint8_t tag[] = "KEEP-ME";
    iolink_isdu_ctx_t ctx;
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t response[4] = {0U};
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, tag,
                                (uint8_t) (sizeof(tag) - 1U), response, sizeof(response)),
                     0);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t before[33] = {0U};
    const int before_len = isdu_read(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, before, sizeof(before));
    assert_int_equal(before_len, (int) (sizeof(tag) - 1U));
    assert_memory_equal(before, tag, sizeof(tag) - 1U);

    uint8_t too_long[33];
    (void) memset(too_long, 'B', sizeof(too_long));
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, too_long,
                                (uint8_t) sizeof(too_long), response, sizeof(response)),
                     2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t after[33] = {0U};
    const int after_len = isdu_read(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, after, sizeof(after));
    assert_int_equal(after_len, before_len);
    assert_memory_equal(after, before, (size_t) before_len);

    conformance_device_close(&app);
    (void) remove(nvm);
}

/* ------------------------------------------------------------------------- */
/* SDCI_TC_0128：OPERATE 状态下的 DeviceStatus                                */
/* ------------------------------------------------------------------------- */

static void test_0128_device_status_in_operate(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0128");
    (void) state;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    uint8_t status = 0xFFU;
    assert_int_equal(isdu_read(test_dll_isdu(&dev.ctx), IOLINK_IDX_DEVICE_STATUS, 0U, &status, 1U),
                     1);
    assert_true(status <= 4U);
}

/* ------------------------------------------------------------------------- */
/* SDCI_TC_0124：ErrorCount 递增一次并在上电时复位                            */
/* ------------------------------------------------------------------------- */

static void test_0124_error_count_increment_and_reset(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0124");
    (void) state;
    iolink_stack_config_t config = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V, .od_width = 2, .pd_in_len = 1, .pd_out_len = 1};
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    iolink_test_device_t dev;
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);

    assert_int_equal(device_error_count(&dev.ctx), 0U);

    /* 制造恰好一个计入 ErrorCount 的错误：RX 超时在 DLL 中
       只计一次。 */
    test_isr_rx_timeout(test_dll(&dev.ctx));
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(device_error_count(&dev.ctx), 1U);

    /* 断电/上电：计数器复位并重新建立通信。 */
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, &config, NULL), 0);
    move_to_operate_ctx(&dev.ctx);
    assert_int_equal(iolink_device_get_state(&dev.ctx), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(device_error_count(&dev.ctx), 0U);
}

/* ------------------------------------------------------------------------- */
/* SDCI_TC_0131：活动事件在重启后仍然可见                                     */
/* ------------------------------------------------------------------------- */

static void test_0131_detailed_device_status_active_after_restart(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0131");
    (void) state;
    const char* nvm = unique_nvm_path("0131");
    (void) remove(nvm);

    conformance_device_t app;
    assert_int_equal(conformance_device_init(
                         &app, conformance_profile_get(CONFORMANCE_PROFILE_FULL), &k_noop_phy, nvm),
                     0);

    iolink_isdu_ctx_t ctx;
    uint8_t before[64] = {0U};
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, before, sizeof(before)),
                     0);

    /* 真实实例上刺激一次事件，再从 DetailedDeviceStatus 读回。 */
    assert_int_equal(conformance_device_inject_event(&app, 0x8C10U, IOLINK_EVENT_TYPE_WARNING), 0);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    const int before_len =
        isdu_read(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, before, sizeof(before));
    assert_int_equal(before_len, 3);
    assert_int_equal(before[0], 0xE4U); /* appears | warning | application */
    assert_int_equal(before[1], 0x8CU);
    assert_int_equal(before[2], 0x10U);

    /* 真实断电/上电：易失的事件存储器被重新初始化，DDS 变空。 */
    assert_int_equal(conformance_device_power_cycle(&app, &k_noop_phy, nvm), 0);
    uint8_t after_restart[64] = {0U};
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, after_restart,
                               sizeof(after_restart)),
                     0);

    /* 应用重新宣告仍处于活动状态的事件：重启后的记录与重启前一致。 */
    assert_int_equal(conformance_device_inject_event(&app, 0x8C10U, IOLINK_EVENT_TYPE_WARNING), 0);
    uint8_t after[64] = {0U};
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    const int after_len =
        isdu_read(&ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U, after, sizeof(after));
    assert_int_equal(after_len, before_len);
    assert_memory_equal(after, before, (size_t) before_len);

    conformance_device_close(&app);
    (void) remove(nvm);
}

/* ------------------------------------------------------------------------- */
/* 块参数 / Data Storage 复位用例 (0145, 0329)                                */
/* ------------------------------------------------------------------------- */

typedef struct
{
    iolink_device_info_ctx_t info;
    iolink_test_params_t params;
    iolink_ds_ctx_t ds;
} reset_fixture_t;

static void reset_fixture_init(reset_fixture_t* f)
{
    assert_int_equal(iolink_device_info_ctx_init(&f->info, iolink_test_identity()), 0);
    test_params_init(&f->params, &f->info);
    assert_int_equal(iolink_ds_init(&f->ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&f->ds, test_params_od(&f->params));
}

static void reset_fixture_power_cycle(reset_fixture_t* f)
{
    assert_int_equal(iolink_ds_init(&f->ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&f->ds, test_params_od(&f->params));
}

static int reset_fixture_isdu(reset_fixture_t* f, bool write, uint16_t index, uint8_t sub,
                              const uint8_t* data, uint8_t len, uint8_t* out, size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    if (write) {
        assert_int_equal(isdu_send_write_request(&ctx, index, sub, data, len), 1);
    }
    else {
        assert_int_equal(isdu_send_read_request(&ctx, index, sub), 1);
    }
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, out, cap);
}

static int reset_fixture_tag(reset_fixture_t* f, uint8_t* out, size_t cap)
{
    return reset_fixture_isdu(f, false, IOLINK_IDX_APPLICATION_TAG, 0U, NULL, 0U, out, cap);
}

static void test_0145_download_break_by_reset(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0145");
    (void) state;
    reset_fixture_t f;
    reset_fixture_init(&f);

    const uint8_t value1[] = "VALUE1";
    assert_int_equal(
        test_params_write(&f.params, IOLINK_IDX_APPLICATION_TAG, 0U, value1, sizeof(value1) - 1U)
            .code,
        0);
    uint8_t readback[16] = {0U};
    assert_int_equal(reset_fixture_tag(&f, readback, sizeof(readback)),
                     (int) (sizeof(value1) - 1U));

    uint8_t response[4] = {0U};
    const uint8_t start = IOLINK_CMD_PARAM_DOWNLOAD_START;
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_SYSTEM_COMMAND, 0U, &start, 1U,
                                        response, sizeof(response)),
                     0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);

    const uint8_t value2[] = "VALUE2";
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_APPLICATION_TAG, 0U, value2,
                                        sizeof(value2) - 1U, response, sizeof(response)),
                     0);

    /* 块下载期间复位：暂存的值被丢弃。 */
    reset_fixture_power_cycle(&f);
    (void) memset(readback, 0, sizeof(readback));
    assert_int_equal(reset_fixture_tag(&f, readback, sizeof(readback)),
                     (int) (sizeof(value1) - 1U));
    assert_memory_equal(readback, value1, sizeof(value1) - 1U);

    /* 复位后在 Idle 状态下出现 DownloadEnd 属于意外：FUNC_TEMP_UNAVAIL。 */
    const uint8_t end = IOLINK_CMD_PARAM_DOWNLOAD_END;
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_SYSTEM_COMMAND, 0U, &end, 1U, response,
                                        sizeof(response)),
                     2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);

    (void) memset(readback, 0, sizeof(readback));
    assert_int_equal(reset_fixture_tag(&f, readback, sizeof(readback)),
                     (int) (sizeof(value1) - 1U));
    assert_memory_equal(readback, value1, sizeof(value1) - 1U);
}

static void test_0329_upload_break_by_reset(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0329");
    (void) state;
    reset_fixture_t f;
    reset_fixture_init(&f);

    const uint8_t value1[] = "VALUE1";
    assert_int_equal(
        test_params_write(&f.params, IOLINK_IDX_APPLICATION_TAG, 0U, value1, sizeof(value1) - 1U)
            .code,
        0);

    uint8_t response[4] = {0U};
    const uint8_t upload_start = IOLINK_CMD_PARAM_UPLOAD_START;
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_SYSTEM_COMMAND, 0U, &upload_start, 1U,
                                        response, sizeof(response)),
                     0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);

    /* 活动 Upload 期间的参数写入会被拒绝，返回 0x8022。 */
    const uint8_t value2[] = "VALUE2";
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_APPLICATION_TAG, 0U, value2,
                                        sizeof(value2) - 1U, response, sizeof(response)),
                     2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);

    /* 复位会中止上传；之后写入会被接受。 */
    reset_fixture_power_cycle(&f);
    (void) memset(response, 0, sizeof(response));
    assert_int_equal(reset_fixture_isdu(&f, true, IOLINK_IDX_APPLICATION_TAG, 0U, value2,
                                        sizeof(value2) - 1U, response, sizeof(response)),
                     0);

    uint8_t readback[16] = {0U};
    assert_int_equal(reset_fixture_tag(&f, readback, sizeof(readback)),
                     (int) (sizeof(value2) - 1U));
    assert_memory_equal(readback, value2, sizeof(value2) - 1U);
}

/* ------------------------------------------------------------------------- */
/* IODD 复位/恢复序列 (0155, 0316, 0317, 0318)                                */
/* ------------------------------------------------------------------------- */

static void conformance_open(conformance_device_t* app, const char* nvm,
                             const iolink_phy_api_t* phy)
{
    (void) remove(nvm);
    assert_int_equal(
        conformance_device_init(app, conformance_profile_get(CONFORMANCE_PROFILE_FULL), phy, nvm),
        0);
}

static void conformance_send_system_command(conformance_device_t* app, uint8_t cmd)
{
    /* 在设备自有的 ISDU 上下文上运行，使 reset_pending/标志能到达
       设备泵，与 DLL 传输的行为完全一致。 */
    iolink_isdu_execute_system_command(test_dll_isdu(&app->device), cmd);
    conformance_device_process(app);
}

static uint8_t conformance_ds_flag(conformance_device_t* app)
{
    iolink_isdu_ctx_t ctx;
    make_isdu_ctx(app, &ctx, &app->config.app->self);
    /* 子索引 2 为 State_Property（DS_UPLOAD_FLAG 是位 7）。 */
    uint8_t state = 0xFFU;
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_DATA_STORAGE, 2U, &state, 1U), 1);
    return state;
}

static void test_0316_device_reset_sequence(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0316");
    (void) state;
    const char* nvm = unique_nvm_path("0316");
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    conformance_device_t app;
    conformance_open(&app, nvm, &g_phy_mock);
    move_to_operate_ctx(&app.device);
    assert_int_equal(iolink_device_get_state(&app.device), IOLINK_DLL_STATE_OPERATE);

    const conformance_reset_observation_t* obs = conformance_device_reset_observation(&app);
    const uint32_t startup_before = obs->startup_count;

    uint8_t default_config1[CONFORMANCE_CONFIG1_MAX];
    size_t default_len = sizeof(default_config1);
    assert_int_equal(conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U,
                                                   default_config1, &default_len),
                     0);
    assert_int_equal(default_len, CONFORMANCE_CONFIG1_MAX);
    assert_int_equal(default_config1[0], 0x49U); /* 独立字面量：默认镜像 */

    /* 写一个非默认 Config1；复位与电源循环都必须保留它，而不是回到
       默认镜像（仅比较“前后相等”会让默认值掩盖丢失）。 */
    uint8_t custom[CONFORMANCE_CONFIG1_MAX];
    (void) memset(custom, 0x6C, sizeof(custom));
    assert_int_equal(
        conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, custom, sizeof(custom)),
        0);
    uint8_t written[CONFORMANCE_CONFIG1_MAX];
    size_t written_len = sizeof(written);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, written, &written_len),
        0);
    assert_memory_equal(written, custom, sizeof(custom));
    assert_false(conformance_device_is_default_state(&app));

    const uint16_t vendor_id = app.profile->identity->vendor_id;
    const uint32_t device_id = app.profile->identity->device_id;
    const uint8_t revision_id = app.profile->identity->revision_id;

    conformance_send_system_command(&app, IOLINK_CMD_DEVICE_RESET);
    iolink_isdu_ctx_t ctx;
    assert_int_equal(obs->device_reset_count, 1U);
    assert_int_equal(obs->last_reset_reason, CONFORMANCE_RESET_DEVICE);

    /* DeviceReset 保留参数：非默认值在复位后仍然可读。 */
    uint8_t retained[CONFORMANCE_CONFIG1_MAX];
    size_t retained_len = sizeof(retained);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, retained, &retained_len),
        0);
    assert_memory_equal(retained, custom, sizeof(custom));

    /* 电源循环落在库边界：应用的参数存储（本例的 app->config1）充当
       NVM，跨上电保留。conformance_device_power_cycle() 会 memset 整个
       应用对象（该 fixture 没有 NVM 后端），无法表达掉电保留。 */
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&app.device, &app.config), 0);
    assert_int_equal(iolink_device_get_state(&app.device), IOLINK_DLL_STATE_STARTUP);

    uint8_t after[CONFORMANCE_CONFIG1_MAX];
    size_t after_len = sizeof(after);
    assert_int_equal(
        conformance_device_read_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, after, &after_len), 0);
    assert_int_equal(after_len, CONFORMANCE_CONFIG1_MAX);
    assert_memory_equal(after, custom, sizeof(custom));

    /* RID、DID 保持不变；重连后经 ISDU 仍读到同一个非默认 Config1。 */
    assert_int_equal(app.profile->identity->vendor_id, vendor_id);
    assert_int_equal(app.profile->identity->device_id, device_id);
    assert_int_equal(app.profile->identity->revision_id, revision_id);

    move_to_operate_ctx(&app.device);
    assert_int_equal(iolink_device_get_state(&app.device), IOLINK_DLL_STATE_OPERATE);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t isdu_config1[CONFORMANCE_CONFIG1_MAX] = {0U};
    assert_int_equal(
        isdu_read(&ctx, CONFORMANCE_CONFIG1_INDEX, 0U, isdu_config1, sizeof(isdu_config1)),
        (int) sizeof(isdu_config1));
    assert_memory_equal(isdu_config1, custom, sizeof(custom));

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t status = 0xFFU;
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, &status, 1U), 1);
    assert_int_equal(status, 0U);

    /* 复位之后的通信启动序列仍恰好一次（fixture 观测计数）。 */
    will_return(mock_phy_init, 0);
    assert_int_equal(conformance_device_power_cycle(&app, &g_phy_mock, nvm), 0);
    assert_int_equal(obs->startup_count, startup_before + 1U);

    conformance_device_close(&app);
    (void) remove(nvm);
}

static void test_0317_application_reset_sequence(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0317");
    (void) state;
    const char* nvm = unique_nvm_path("0317");
    conformance_device_t app;
    conformance_open(&app, nvm, &k_noop_phy);
    const conformance_reset_observation_t* obs = conformance_device_reset_observation(&app);
    const uint32_t startup_before = obs->startup_count;

    iolink_isdu_ctx_t ctx;
    uint8_t response[4] = {0U};
    const uint8_t app_tag[] = "APP";
    const uint8_t fun_tag[] = "FUN";
    const uint8_t loc_tag[] = "LOC";
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, app_tag,
                                (uint8_t) (sizeof(app_tag) - 1U), response, sizeof(response)),
                     0);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_FUNCTION_TAG, 0U, fun_tag,
                                (uint8_t) (sizeof(fun_tag) - 1U), response, sizeof(response)),
                     0);
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_LOCATION_TAG, 0U, loc_tag,
                                (uint8_t) (sizeof(loc_tag) - 1U), response, sizeof(response)),
                     0);

    uint8_t changed[CONFORMANCE_CONFIG1_MAX];
    (void) memset(changed, 0x7E, sizeof(changed));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, changed,
                                                    sizeof(changed)),
                     0);
    assert_false(conformance_device_is_default_state(&app));

    const uint16_t vendor_id = app.profile->identity->vendor_id;
    const uint32_t device_id = app.profile->identity->device_id;
    const uint8_t revision_id = app.profile->identity->revision_id;

    conformance_send_system_command(&app, IOLINK_CMD_APPLICATION_RESET);
    assert_int_equal(obs->application_reset_count, 1U);
    /* 应用复位不会产生通信启动序列。 */
    assert_int_equal(obs->startup_count, startup_before);
    assert_true(conformance_device_is_default_state(&app));

    /* 标识信息和可写 tag 均被保留。 */
    assert_int_equal(app.profile->identity->vendor_id, vendor_id);
    assert_int_equal(app.profile->identity->device_id, device_id);
    assert_int_equal(app.profile->identity->revision_id, revision_id);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t tag_read[33] = {0U};
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, tag_read, sizeof(tag_read)),
                     (int) (sizeof(app_tag) - 1U));
    assert_memory_equal(tag_read, app_tag, sizeof(app_tag) - 1U);

    /* 置起 DS_UPLOAD_REQ 事件与 DS_UPLOAD_FLAG。 */
    iolink_event_t event;
    assert_true(iolink_events_pop(iolink_device_get_events_ctx(&app.device), &event));
    assert_int_equal(event.code, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
    assert_int_equal((conformance_ds_flag(&app) & 0x80U), 0x80U);

    conformance_device_close(&app);
    (void) remove(nvm);
}

static void test_0155_factory_settings_sequence(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0155");
    (void) state;
    const char* nvm = unique_nvm_path("0155");
    conformance_device_t app;
    conformance_open(&app, nvm, &k_noop_phy);
    const conformance_reset_observation_t* obs = conformance_device_reset_observation(&app);
    const uint32_t startup_before = obs->startup_count;

    uint8_t changed[CONFORMANCE_CONFIG1_MAX];
    (void) memset(changed, 0x6C, sizeof(changed));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, changed,
                                                    sizeof(changed)),
                     0);
    const uint8_t tag[] = "TAG-VALUE";
    iolink_isdu_ctx_t ctx;
    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t response[4] = {0U};
    assert_int_equal(isdu_write(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, tag,
                                (uint8_t) (sizeof(tag) - 1U), response, sizeof(response)),
                     0);

    conformance_send_system_command(&app, IOLINK_CMD_PARAM_DOWNLOAD_STORE);
    assert_int_equal((conformance_ds_flag(&app) & 0x80U), 0x80U);

    conformance_send_system_command(&app, IOLINK_CMD_RESTORE_FACTORY_SETTINGS);
    assert_int_equal(obs->factory_reset_count, 1U);
    /* 没有启动序列，或恰好一次。 */
    assert_true(obs->startup_count == startup_before || obs->startup_count == startup_before + 1U);
    /* 默认值与标识信息。 */
    assert_true(conformance_device_is_default_state(&app));
    assert_int_equal(app.profile->identity->revision_id, IOLINK_REVISION_ID_1_1);
    assert_int_equal(app.profile->identity->vendor_id, 1234U);
    assert_int_equal(app.profile->identity->device_id, 5680U);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t tag_read[33] = {0U};
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_APPLICATION_TAG, 0U, tag_read, sizeof(tag_read)),
                     0);

    make_isdu_ctx(&app, &ctx, &app.config.app->self);
    uint8_t status = 0xFFU;
    assert_int_equal(isdu_read(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, &status, 1U), 1);
    assert_int_equal(status, 0U);

    assert_int_equal((conformance_ds_flag(&app) & 0x80U), 0U);
    conformance_device_close(&app);
    (void) remove(nvm);
}

static void test_0318_back_to_box_sequence(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0318");
    (void) state;
    const char* nvm = unique_nvm_path("0318");
    conformance_device_t app;
    conformance_open(&app, nvm, &k_noop_phy);
    const conformance_reset_observation_t* obs = conformance_device_reset_observation(&app);

    uint8_t changed[CONFORMANCE_CONFIG1_MAX];
    (void) memset(changed, 0x5B, sizeof(changed));
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG1_INDEX, 0U, changed,
                                                    sizeof(changed)),
                     0);
    const uint8_t box_tag[] = "BOX";
    assert_int_equal(conformance_device_write_param(&app, IOLINK_IDX_APPLICATION_TAG, 0U, box_tag,
                                                    sizeof(box_tag) - 1U),
                     0);
    const uint8_t box_config2[] = {0x99U, 0xAAU};
    assert_int_equal(conformance_device_write_param(&app, CONFORMANCE_CONFIG2_INDEX, 0U,
                                                    box_config2, sizeof(box_config2)),
                     0);
    assert_false(conformance_device_is_default_state(&app));
    conformance_send_system_command(&app, IOLINK_CMD_PARAM_DOWNLOAD_STORE);
    assert_int_equal((conformance_ds_flag(&app) & 0x80U), 0x80U);

    const uint32_t startups_before = obs->startup_count;
    conformance_send_system_command(&app, IOLINK_CMD_BACK_TO_BOX);
    assert_int_equal(obs->back_to_box_count, 1U);
    assert_true(conformance_device_is_default_state(&app));
    uint8_t tag_read[33] = {0U};
    size_t tag_len = sizeof(tag_read);
    assert_int_equal(
        conformance_device_read_param(&app, IOLINK_IDX_APPLICATION_TAG, 0U, tag_read, &tag_len), 0);
    assert_int_equal(tag_len, 0U);

    /* Back-to-box 之后的断电重启恰好执行一次启动序列。 */
    assert_int_equal(conformance_device_power_cycle(&app, &k_noop_phy, nvm), 0);
    assert_int_equal(obs->startup_count, startups_before + 1U);
    assert_true(conformance_device_is_default_state(&app));
    tag_len = sizeof(tag_read);
    assert_int_equal(
        conformance_device_read_param(&app, IOLINK_IDX_APPLICATION_TAG, 0U, tag_read, &tag_len), 0);
    assert_int_equal(tag_len, 0U);
    assert_int_equal(app.profile->identity->revision_id, IOLINK_REVISION_ID_1_1);
    assert_int_equal(app.profile->identity->vendor_id, 1234U);
    assert_int_equal(app.profile->identity->device_id, 5680U);

    assert_int_equal((conformance_ds_flag(&app) & 0x80U), 0U);
    conformance_device_close(&app);
    (void) remove(nvm);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_0063_0064_length_errors_preserve_config1, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0123_application_tag_overlong_preserves_value,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0128_device_status_in_operate, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0124_error_count_increment_and_reset, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0131_detailed_device_status_active_after_restart,
                                        test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0145_download_break_by_reset, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0329_upload_break_by_reset, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0316_device_reset_sequence, test_setup, test_teardown),
        cmocka_unit_test_setup_teardown(test_0317_application_reset_sequence, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0155_factory_settings_sequence, test_setup,
                                        test_teardown),
        cmocka_unit_test_setup_teardown(test_0318_back_to_box_sequence, test_setup, test_teardown),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
