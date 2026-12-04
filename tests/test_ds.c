/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_ds.c
 * @brief 数据存储（DS）的单元测试
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/data_storage.h"
#include "iolinki/internal/wiring.h"
#include "iolinki/device_info.h"
#include "iolinki/events.h"
#include "iolinki/isdu.h"
#include "iolinki/protocol.h"
#include "dll_access.h"
#include "test_helpers.h"

static iolink_test_env_t g_test_env;

static iolink_app_t* const s_no_instance_cell = NULL;

#include "conformance_test.h"

/** @brief 测试侧独立 Fletcher-32（Table B.10 的 Parameter_Checksum 口径）。 */
static uint32_t test_fletcher32(const uint8_t* data, size_t len)
{
    uint32_t sum1 = 0U;
    uint32_t sum2 = 0U;
    for (size_t i = 0U; i < len; i++) {
        sum1 = (sum1 + (uint32_t) data[i]) % 65535U;
        sum2 = (sum2 + sum1) % 65535U;
    }
    return (sum2 << 16U) | sum1;
}

static void test_ds_checksum(void** state)
{
    (void) state;
    /* 固定向量：0x0014000A 由 {01,02,03,04} 的 Fletcher-32 定义，
     * 不从生产实现推导期望值。 */
    uint8_t data[] = {0x01, 0x02, 0x03, 0x04};
    assert_int_equal(test_fletcher32(data, sizeof(data)), 0x0014000AU);
    assert_int_equal(iolink_ds_calc_checksum(data, sizeof(data)), 0x0014000AU);

    /* 重复计算稳定，且与测试侧独立实现一致。 */
    uint32_t cs1 = iolink_ds_calc_checksum(data, sizeof(data));
    uint32_t cs2 = iolink_ds_calc_checksum(data, sizeof(data));
    assert_int_equal(cs1, cs2);
    assert_int_equal(cs1, test_fletcher32(data, sizeof(data)));

    data[0] = 0xAA;
    uint32_t cs3 = iolink_ds_calc_checksum(data, sizeof(data));
    assert_int_equal(test_fletcher32(data, sizeof(data)), 0x02B800B3U);
    assert_int_equal(cs3, 0x02B800B3U);
    assert_int_not_equal(cs1, cs3);
}

static void test_ds_state_transitions(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0077");
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 1. 触发 Download（主站数据更新） */
    iolink_ds_check(&ds, 0xABCD);
    iolink_ds_process(&ds); /* Req -> Downloading */
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
    iolink_ds_process(&ds); /* 保持 Downloading 直到 DownloadEnd */
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* 2. 触发 Upload（主站为 0x0000——空） */
    iolink_ds_check(&ds, 0x0000);
    iolink_ds_process(&ds); /* Req -> Uploading */
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOADING);
    iolink_ds_process(&ds); /* 保持 Uploading 直到 UploadEnd */
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_END, 0), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/* 当 ISDU 传输空闲时，设备泵会服务 DS 状态机：
 * 无需手动调用 iolink_ds_process()。 */
static void test_ds_auto_processed_by_device_pump(void** state)
{
    (void) state;
    iolink_test_device_t dev;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);

    /* 繁忙的 ISDU 传输会阻塞 DS 服务。HEADER_INITIAL 是
     * iolink_isdu_process() 不会改变的状态，因此它在
     * 泵调用期间保持繁忙。 */
    assert_int_equal(iolink_ds_handle_param_command(iolink_device_get_ds_ctx(&dev.ctx),
                                                    IOLINK_CMD_PARAM_UPLOAD_START, 0U),
                     0);
    test_dll_isdu(&dev.ctx)->state = ISDU_STATE_HEADER_INITIAL;
    iolink_device_process(&dev.ctx);
    assert_int_equal(iolink_device_get_ds_ctx(&dev.ctx)->state, IOLINK_DS_STATE_UPLOAD_REQ);

    /* ISDU 空闲后，泵会推进 DS 状态机。 */
    test_dll_isdu(&dev.ctx)->state = ISDU_STATE_IDLE;
    iolink_device_process(&dev.ctx);
    assert_int_equal(iolink_device_get_ds_ctx(&dev.ctx)->state, IOLINK_DS_STATE_UPLOADING);
}

/* iolink_device_init() 把设备身份里的 access_locks 同步到 DS 引擎：开机
 * DS 锁生效时 State_Property 为 0x06，request_upload 只置位 DS_UPLOAD_FLAG
 * 并扣住事件；解锁后由设备泵补发一次。 */
static void test_ds_boot_lock_holds_upload_event(void** state)
{
    (void) state;
    iolink_device_info_t identity = *iolink_test_identity();
    iolink_device_info_ctx_t info_ctx;
    iolink_test_device_t dev;
    iolink_event_t ev;

    identity.access_locks = IOLINK_LOCK_DS;
    assert_int_equal(iolink_device_info_ctx_init(&info_ctx, &identity), 0);

    (void) memset(&dev, 0, sizeof(dev));
    dev.cfg.phy = &g_phy_mock;
    dev.cfg.app = iolink_test_default_app();
    dev.cfg.device_info = &identity;
    test_params_init(&dev.params, &info_ctx);
    dev.cfg.od = test_params_od(&dev.params);
    dev.stack.m_seq_type = IOLINK_M_SEQ_TYPE_0;
    dev.stack.min_cycle_time = 0U;
    dev.stack.od_width = 1U;
    dev.cfg.stack = &dev.stack;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), 0);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);
    assert_non_null(ds);
    assert_non_null(events);
    assert_int_equal(ds->access_locks, IOLINK_LOCK_DS);
    assert_int_equal(iolink_ds_state_property(ds), 0x06U);

    iolink_ds_request_upload(ds);
    assert_int_equal(iolink_ds_state_property(ds), 0x86U);
    assert_true(ds->upload_held);
    assert_false(ds->upload_event_pending);
    iolink_device_process(&dev.ctx);
    assert_false(ds->upload_event_pending);
    assert_false(iolink_events_pending(events));

    /* 通过真实 ISDU 写 0x000C = 0x0000 解锁，补发被扣住的 DS_UPLOAD_REQ。 */
    iolink_isdu_ctx_t* isdu = test_dll_isdu(&dev.ctx);
    static const uint8_t zero_locks[2] = {0x00U, 0x00U};
    uint8_t resp[2] = {0U};
    assert_int_equal(isdu_send_write_request(isdu, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, zero_locks,
                                             sizeof(zero_locks)),
                     1);
    iolink_isdu_process(isdu);
    assert_int_equal(isdu_collect_response(isdu, resp, sizeof(resp)), 0);
    iolink_isdu_od_read(isdu, IOLINK_FLOWCTRL_IDLE, NULL, 0U);
    assert_int_equal(ds->access_locks, 0U);
    assert_false(ds->upload_held);
    assert_true(ds->upload_event_pending);
    iolink_device_process(&dev.ctx);
    assert_true(iolink_events_pop(events, &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
    assert_int_equal(iolink_ds_state_property(ds) & 0x06U, 0U);
}

/* 加锁方向同样收敛：本地请求上传后、事件尚未发布时加 DS 锁，必须把它
 * 转回 upload_held，锁下 process 不发 DS_UPLOAD_REQ；解锁后才补发。 */
static void test_ds_lock_holds_pending_upload_event(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_event_t ev;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);
    assert_non_null(ds);
    assert_non_null(events);

    /* NULL 上下文是文档化的无操作。 */
    iolink_ds_apply_access_locks(NULL, IOLINK_LOCK_DS);

    iolink_ds_request_upload(ds);
    assert_true(ds->upload_event_pending);
    assert_false(ds->upload_held);

    iolink_ds_apply_access_locks(ds, IOLINK_LOCK_DS);
    assert_false(ds->upload_event_pending);
    assert_true(ds->upload_held);
    assert_int_equal(iolink_ds_state_property(ds), 0x86U);
    iolink_device_process(&dev.ctx);
    assert_false(iolink_events_pending(events));

    iolink_ds_apply_access_locks(ds, 0U);
    assert_false(ds->upload_held);
    assert_true(ds->upload_event_pending);
    iolink_device_process(&dev.ctx);
    assert_true(iolink_events_pop(events, &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
}

/* 同一个挂起事件只投递一次：连续两次设备泵调用不会重复产生
 * DS_UPLOAD_REQ。 */
static void test_ds_upload_req_delivered_once(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    iolink_event_t ev;

    setup_mock_phy();
    will_return(mock_phy_init, 0);
    assert_int_equal(iolink_test_device_init(&dev, NULL, NULL), 0);

    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    iolink_events_ctx_t* events = iolink_device_get_events_ctx(&dev.ctx);
    assert_non_null(ds);
    assert_non_null(events);

    iolink_ds_request_upload(ds);
    assert_true(ds->upload_event_pending);

    iolink_device_process(&dev.ctx);
    assert_false(ds->upload_event_pending);
    assert_true(iolink_events_pop(events, &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
    assert_false(iolink_events_pending(events));

    iolink_device_process(&dev.ctx);
    assert_false(iolink_events_pop(events, &ev));
}

static void test_ds_commands_locked(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0156");
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 1. 在锁定状态下尝试 Download Start（写） */
    int ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, IOLINK_LOCK_DS);
    assert_int_equal(ret, -2); /* 访问被拒绝 */
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* 2. Table 100：DSLocked 下任何 DS_Command 都回 0x8023，上传也不例外。 */
    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_START, IOLINK_LOCK_DS);
    assert_int_equal(ret, -2);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_END, IOLINK_LOCK_DS);
    assert_int_equal(ret, -2);
    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, IOLINK_LOCK_DS);
    assert_int_equal(ret, -2);
    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_BREAK, IOLINK_LOCK_DS);
    assert_int_equal(ret, -2);

    /* Table B.10：锁定时 State_Property 位 1-2 = 0b11。 */
    assert_int_equal(iolink_ds_state_property(&ds), 0x06U);
    assert_false(ds.upload_event_pending);

    /* 解锁后恢复正常的 DS 命令处理。 */
    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_START, 0U);
    assert_int_equal(ret, 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
    assert_int_equal(iolink_ds_state_property(&ds), 0x02U);
}

static void test_ds_commands_unlocked(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 1. Download Start（写）未锁定 */
    int ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0);
    assert_int_equal(ret, 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);

    /* 2. 结束 Download */
    ret = iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0);
    assert_int_equal(ret, 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

static void test_ds_download_end_clears_flag_during_upload(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* DS_UPLOAD_FLAG 置位后进入活动上传。 */
    iolink_ds_request_upload(&ds);
    assert_true(ds.ds_upload_flag);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_START, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
    iolink_ds_process(&ds);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_int_equal(iolink_ds_state_property(&ds) & 0x80U, 0x80U);

    /* Table 100：上传期间收到 DownloadEnd 结束交换并清除标志。 */
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_false(ds.ds_upload_flag);
    assert_false(ds.upload_held);
    assert_false(ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&ds), 0x00U);
}

static void test_ds_param_round_trip(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 配置已知的参数值。 */
    const char* app = "APP-TAG-1";
    const char* fun = "FLOW";
    const char* loc = "TANK-7";
    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) app, strlen(app))
                         .code,
                     0);
    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_FUNCTION_TAG, 0U,
                                       (const uint8_t*) fun, strlen(fun))
                         .code,
                     0);
    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_LOCATION_TAG, 0U,
                                       (const uint8_t*) loc, strlen(loc))
                         .code,
                     0);

    /* 上传：将当前参数序列化到 DS 镜像中（备份）。 */
    int n = iolink_ds_build_image(&ds);
    assert_true(n > 0);
    size_t backup_len = 0U;
    const uint8_t* img = iolink_ds_get_image(&ds, &backup_len);
    assert_non_null(img);
    assert_int_equal((int) backup_len, n);
    uint8_t backup[IOLINK_DS_IMAGE_MAX];
    memcpy(backup, img, backup_len);
    uint32_t backup_cs = ds.current_checksum;
    assert_int_not_equal(backup_cs, 0);

    /* 清除设备参数。 */
    test_params_factory_reset(test_env_params(&g_test_env));
    uint8_t buf[40];
    const iolink_result_t cleared_app = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf));
    const iolink_result_t cleared_fun = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_FUNCTION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(cleared_app.code, 0);
    assert_int_equal(cleared_app.len, 0);
    assert_int_equal(cleared_fun.code, 0);
    assert_int_equal(cleared_fun.len, 0);

    /* 下载：应用备份镜像（恢复）。 */
    assert_int_equal(iolink_ds_apply_image(&ds, backup, backup_len), 0);
    assert_int_equal(ds.current_checksum, backup_cs);

    /* 参数被逐字节恢复。 */
    const iolink_result_t app_read = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(app_read.code, 0);
    assert_int_equal(app_read.len, strlen(app));
    assert_memory_equal(buf, app, strlen(app));
    const iolink_result_t fun_read = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_FUNCTION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(fun_read.code, 0);
    assert_int_equal(fun_read.len, strlen(fun));
    assert_memory_equal(buf, fun, strlen(fun));
    const iolink_result_t loc_read = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_LOCATION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(loc_read.code, 0);
    assert_int_equal(loc_read.len, strlen(loc));
    assert_memory_equal(buf, loc, strlen(loc));
}

static void test_ds_bound_params_restore_device_context_only(void** state)
{
    (void) state;
    iolink_device_info_ctx_t info_a;
    iolink_device_info_ctx_t info_b;
    iolink_test_params_t params_a;
    iolink_test_params_t params_b;
    iolink_ds_ctx_t ds_a;
    iolink_ds_ctx_t ds_b;
    static const uint8_t tag_a[] = "CtxA";
    static const uint8_t tag_b[] = "CtxB";
    uint8_t backup[IOLINK_DS_IMAGE_MAX];
    uint8_t out[16] = {0U};

    assert_int_equal(iolink_device_info_ctx_init(&info_a, iolink_test_identity()), 0);
    assert_int_equal(iolink_device_info_ctx_init(&info_b, iolink_test_identity()), 0);
    test_params_init(&params_a, &info_a);
    test_params_init(&params_b, &info_b);
    assert_int_equal(iolink_ds_init(&ds_a, &s_no_instance_cell), 0);
    assert_int_equal(iolink_ds_init(&ds_b, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds_a, test_params_od(&params_a));
    iolink_ds_bind_sources(&ds_b, test_params_od(&params_b));

    assert_int_equal(
        test_params_write(&params_a, IOLINK_IDX_APPLICATION_TAG, 0U, tag_a, sizeof(tag_a) - 1U)
            .code,
        0);
    assert_int_equal(
        test_params_write(&params_b, IOLINK_IDX_APPLICATION_TAG, 0U, tag_b, sizeof(tag_b) - 1U)
            .code,
        0);

    assert_true(iolink_ds_build_image(&ds_a) > 0);
    assert_true(ds_a.image_len <= sizeof(backup));
    memcpy(backup, ds_a.image, ds_a.image_len);

    test_params_factory_reset(&params_a);
    assert_int_equal(iolink_ds_apply_image(&ds_a, backup, ds_a.image_len), 0);

    const iolink_result_t read_a =
        test_params_read(&params_a, IOLINK_IDX_APPLICATION_TAG, 0U, out, sizeof(out));
    assert_int_equal(read_a.code, 0);
    assert_int_equal(read_a.len, sizeof(tag_a) - 1U);
    assert_memory_equal(out, tag_a, sizeof(tag_a) - 1U);

    memset(out, 0, sizeof(out));
    const iolink_result_t read_b =
        test_params_read(&params_b, IOLINK_IDX_APPLICATION_TAG, 0U, out, sizeof(out));
    assert_int_equal(read_b.code, 0);
    assert_int_equal(read_b.len, sizeof(tag_b) - 1U);
    assert_memory_equal(out, tag_b, sizeof(tag_b) - 1U);
}

static void test_ds_apply_rejects_truncated(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    /* 头部声称有 5 字节值，但后面只有 2 个数据字节 -> 被拒绝。 */
    uint8_t bad[] = {0x00, 0x18, 0x00, 0x05, 0xAA, 0xBB};
    assert_int_equal(iolink_ds_apply_image(&ds, bad, sizeof(bad)), -1);
}

/* 由静态缓冲区支撑的厂商参数（0x0050）：进入 DS 集合的路径是表项的
 * storage 标志，值由应用 OD 后端提供。 */
#define VENDOR_PARAM_IDX 0x0050U
static uint8_t g_vendor_param[8];
static size_t g_vendor_param_len;

static iolink_result_t vendor_od_read(iolink_app_t* IOLINK_NULLABLE self,
                                      const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    if (entry->index != VENDOR_PARAM_IDX) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    const size_t n = (g_vendor_param_len < cap) ? g_vendor_param_len : cap;
    (void) memcpy(out, g_vendor_param, n);
    return iolink_result_ok((uint16_t) n);
}

static iolink_result_t vendor_od_write(iolink_app_t* IOLINK_NULLABLE self,
                                       const iolink_od_entry_t* entry, uint8_t subindex,
                                       const uint8_t* data, size_t len)
{
    (void) self;
    (void) subindex;
    if (entry->index != VENDOR_PARAM_IDX) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (len > sizeof(g_vendor_param)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    (void) memcpy(g_vendor_param, data, len);
    g_vendor_param_len = len;
    return iolink_result_ok(0U);
}

static const iolink_od_entry_t k_vendor_entries[] = {
    IOLINK_OD_HANDLER_BYTES(VENDOR_PARAM_IDX, 0U, IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_DS,
                            8U, "VendorParam", vendor_od_read, vendor_od_write, NULL, NULL),
};

static iolink_od_app_t k_vendor_app = {
    .entries = k_vendor_entries,
    .count = sizeof(k_vendor_entries) / sizeof(k_vendor_entries[0]),
};

/* 表项默认值超出自身范围：写路径以 PAR_VALOUTOFRNG（0x30）拒绝。
 * 用于验证工厂复位不会在该表项上停住，后续表项仍被复位。 */
#define FACTORY_FAIL_IDX 0x0060U
#define FACTORY_OK_IDX 0x0061U
static uint8_t g_factory_fail_value;
static uint8_t g_factory_ok_value;

static const iolink_od_entry_t k_factory_continue_entries[] = {
    {.index = FACTORY_FAIL_IDX,
     .datatype = IOLINK_OD_DT_U8,
     .access = IOLINK_OD_ACCESS_RW,
     .write_semantics = IOLINK_OD_WRITE_STORE,
     .storage = IOLINK_OD_STORAGE_DS,
     .handler = IOLINK_OD_HANDLER_NONE,
     .backend = IOLINK_OD_BACKEND_STORAGE,
     .u.storage = {.value = &g_factory_fail_value, .str_len = NULL},
     .range_min = 5U,
     .range_max = 10U,
     .name = "FailingDefault"},
    IOLINK_OD_STORAGE_SCALAR(FACTORY_OK_IDX, &g_factory_ok_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 100U, "ResetOk", NULL,
                             NULL),
};

/* 应用默认值入口：复位由它整块写回，库不再逐项读表项里的初始值。 */
static iolink_result_t factory_continue_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    (void) notify;
    g_factory_fail_value = 200U; /* 越界：表项 range_max = 10 */
    g_factory_ok_value = 7U;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
}

static const iolink_od_app_t k_factory_continue_app = {
    .entries = k_factory_continue_entries,
    .count = sizeof(k_factory_continue_entries) / sizeof(k_factory_continue_entries[0]),
    .defaults = factory_continue_defaults,
};

/* 默认值合法的 DS 标量：复位必然成功，用来观察"复位后校验和是否刷新"。 */
#define FACTORY_PLAIN_IDX 0x0062U
/* 复位后仍超过 IOLINK_DS_STREAM_CHUNK（32）字节的 DS 字节串。只统计的序列化
 * 按 32 字节分块读值，超长参数会被截断成 0 长度记录，于是与上传镜像的校验和
 * 分叉——这条表项就是那个差异的观察点。 */
#define FACTORY_LONG_IDX 0x0063U
#define FACTORY_LONG_DEFAULT_LEN 48U
static uint8_t g_factory_plain_value;
static uint8_t g_factory_long_value[64];
static uint8_t g_factory_long_len;
static const uint8_t k_factory_long_default[FACTORY_LONG_DEFAULT_LEN] = {
    0xA5U, 0x5AU, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U, 0x0AU,
    0x0BU, 0x0CU, 0x0DU, 0x0EU, 0x0FU, 0x10U, 0x11U, 0x12U, 0x13U, 0x14U, 0x15U, 0x16U,
    0x17U, 0x18U, 0x19U, 0x1AU, 0x1BU, 0x1CU, 0x1DU, 0x1EU, 0x1FU, 0x20U, 0x21U, 0x22U,
    0x23U, 0x24U, 0x25U, 0x26U, 0x27U, 0x28U, 0x29U, 0x2AU, 0x2BU, 0x2CU, 0x2DU, 0x2EU,
};

static iolink_od_entry_t g_factory_plain_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(FACTORY_PLAIN_IDX, &g_factory_plain_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 100U, "PlainReset",
                             NULL, NULL),
    IOLINK_OD_STORAGE_BYTES(FACTORY_LONG_IDX, g_factory_long_value, sizeof(g_factory_long_value),
                            &g_factory_long_len, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
                            IOLINK_OD_STORAGE_DS, FACTORY_LONG_DEFAULT_LEN, "LongResetBytes", NULL,
                            NULL),
};

static iolink_result_t factory_plain_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    (void) notify;
    g_factory_plain_value = 7U;
    (void) memcpy(g_factory_long_value, k_factory_long_default, FACTORY_LONG_DEFAULT_LEN);
    g_factory_long_len = FACTORY_LONG_DEFAULT_LEN;
    return iolink_result_ok(0U);
}

static const iolink_od_app_t k_factory_plain_app = {
    .entries = g_factory_plain_entries,
    .count = sizeof(g_factory_plain_entries) / sizeof(g_factory_plain_entries[0]),
    .defaults = factory_plain_defaults,
};

/* 没有默认值回调时复位显式失败：库不再逐项猜默认值，也不静默跳过。 */
static void test_ds_factory_reset_without_defaults_fails(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    static const uint8_t value[] = {0x11U, 0x22U, 0x33U};

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, &k_vendor_app);
    g_vendor_param_len = sizeof(value);
    (void) memcpy(g_vendor_param, value, sizeof(value));

    assert_int_equal(iolink_ds_factory_reset(&ds), -1);
    assert_int_equal(g_vendor_param_len, sizeof(value));
    assert_memory_equal(g_vendor_param, value, sizeof(value));
}

/* 回调的失败码原样上抛；库不回滚回调已经写下的值（整块回调由应用负责）。 */
static void test_ds_factory_reset_reports_defaults_failure(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, &k_factory_continue_app);
    g_factory_fail_value = 3U;
    g_factory_ok_value = 42U;

    assert_int_equal(iolink_ds_factory_reset(&ds), IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(g_factory_fail_value, 200U);
    assert_int_equal(g_factory_ok_value, 7U);
}

/**
 * @brief 上传进行中调用复位：状态收敛到 IDLE。
 *
 * Table 101 的 "Block Parameter transfer = Discard" 对上传同样成立。0x82/0x83
 * 在调用复位前会自行 abort，但直接调用 `iolink_ds_factory_reset()` 的路径
 * （设备层延迟复位）没有那一步。
 */
/* 复位入口：恢复成测试参数的初始值。 */
static iolink_result_t reset_params_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    (void) notify;
    test_params_factory_reset(test_env_params(&g_test_env));
    return iolink_result_ok(0U);
}

static void test_ds_factory_reset_discards_active_upload(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_od_app_t app = *test_params_od(test_env_params(&g_test_env));
    app.defaults = reset_params_defaults;
    iolink_ds_bind_sources(&ds, &app);

    /* 只摆状态：`ds_upload_flag` 归调用方按命令语义处理，复位本身不动它。 */
    ds.state = IOLINK_DS_STATE_UPLOADING;
    assert_int_equal(iolink_ds_factory_reset(&ds), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
}

/**
 * @brief 复位重建大小与校验和，并让复位后的参数集与上传镜像同源。
 *
 * `0x0003` 子索引 3（Data_Storage_Size）直接读 `image_len`、子索引 4 读
 * `current_checksum`，两者必须描述**复位后**的参数集：不刷新，主站就会读到
 * 复位前的值并据此认为已同步；只统计的序列化又会把超过 32 字节的参数截断成
 * 0 长度记录，使校验和与上传镜像分叉。表里那条 48 字节的字节串就是为后一种
 * 缺陷准备的观察点。
 */
static void test_ds_factory_reset_rebuilds_size_and_checksum(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_entry_t merged_storage[64];
    iolink_od_app_t merged;
    static const uint8_t staged[] = {0xAAU}; /* U8 表项：1 字节 */

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    /* 默认值由 `factory_plain_defaults` 整块写入（含那条 48 字节字节串）：
     * 表项不再携带初始值，复位路径只调用应用回调。 */

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    merged = test_od_with_tags(&k_factory_plain_app, test_params_od(test_env_params(&g_test_env)),
                               merged_storage, 64U);
    iolink_ds_bind_sources(&ds, &merged);

    /* 复位前持有非默认值，并记下"复位前"的校验和。 */
    g_factory_plain_value = 42U;
    g_factory_long_len = 0U;
    assert_true(iolink_ds_serialize(&ds, NULL, 0U) >= 0);
    const uint32_t before = iolink_ds_checksum(&ds);

    /* 下载暂存里有未提交的内容，复位必须丢弃它。 */
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(iolink_ds_stage_param(&ds, FACTORY_PLAIN_IDX, 0U, staged, sizeof(staged)).code,
                     0);
    assert_true(ds.image_len > 0U);

    assert_int_equal(iolink_ds_factory_reset(&ds), 0);
    assert_int_equal(g_factory_plain_value, 7U);
    /* 默认内容确实写回去了，且长度超过 32 字节（见文件头说明）。 */
    assert_int_equal(g_factory_long_len, FACTORY_LONG_DEFAULT_LEN);
    /* IOLINK_DS_STREAM_CHUNK 是库内部常量；这里只断言长度确实超过它。 */
    assert_true((size_t) g_factory_long_len > 32U);
    assert_memory_equal(g_factory_long_value, k_factory_long_default, FACTORY_LONG_DEFAULT_LEN);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    /* 大小与校验和描述复位后的参数集：既不是暂存字节数，也不是 0。 */
    const uint32_t after_reset = iolink_ds_checksum(&ds);
    assert_int_not_equal(after_reset, before);
    assert_true(ds.image_len > 0U);

    /* 与上传镜像同源的绑定缓冲路径必须给出同一个校验和与同一个大小。
     * 若尾部退回"只统计"的序列化，48 字节参数会被截断，这两条断言都会红。
     * 大小先取下来再重建：`build_image()` 会改写 `image_len`，之后再比就是自比。 */
    const size_t size_after_reset = ds.image_len;
    const int built = iolink_ds_build_image(&ds);
    assert_true(built > 0);
    assert_int_equal(size_after_reset, (size_t) built);
    assert_int_equal(iolink_ds_checksum(&ds), after_reset);
}

static void test_ds_vendor_param_set_round_trip(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_entry_t merged_storage[64];
    iolink_od_app_t merged;
    static const uint8_t vend[] = {0xDEU, 0xADU, 0xBEU, 0xEFU};

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    merged = test_od_with_tags(&k_vendor_app, test_params_od(test_env_params(&g_test_env)),
                               merged_storage, 64U);
    iolink_ds_bind_sources(&ds, &merged);

    assert_int_equal(test_params_write(test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U,
                                       (const uint8_t*) "TAG", 3U)
                         .code,
                     0);
    g_vendor_param_len = sizeof(vend);
    (void) memcpy(g_vendor_param, vend, sizeof(vend));

    /* 上传：镜像现在必须同时包含标准标签与厂商记录。 */
    assert_true(iolink_ds_build_image(&ds) > 0);
    size_t len = 0U;
    const uint8_t* img = iolink_ds_get_image(&ds, &len);
    assert_non_null(img);
    uint8_t backup[IOLINK_DS_IMAGE_MAX];
    assert_true(len <= sizeof(backup));
    (void) memcpy(backup, img, len);

    /* 清除两个来源并从镜像恢复。 */
    g_vendor_param_len = 0U;
    (void) memset(g_vendor_param, 0, sizeof(g_vendor_param));
    test_params_factory_reset(test_env_params(&g_test_env));
    assert_int_equal(iolink_ds_apply_image(&ds, backup, len), 0);

    assert_int_equal(g_vendor_param_len, sizeof(vend));
    assert_memory_equal(g_vendor_param, vend, sizeof(vend));
    uint8_t tag[8] = {0U};
    const iolink_result_t tag_read = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, tag, sizeof(tag));
    assert_int_equal(tag_read.code, 0);
    assert_int_equal(tag_read.len, 3);
    assert_memory_equal(tag, "TAG", 3U);
}

static void test_ds_download_recovery(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 构造一个镜像，包含已知参数（ApplicationTag 0x18 = "X"）以及
       设备无法存储的未知索引（0x9999）。 */
    uint8_t img[16];
    size_t p = 0U;
    img[p++] = 0x00;
    img[p++] = 0x18;
    img[p++] = 0x00;
    img[p++] = 0x01;
    img[p++] = 'X';
    img[p++] = 0x99;
    img[p++] = 0x99;
    img[p++] = 0x00;
    img[p++] = 0x01;
    img[p++] = 0xAB;
    uint32_t downloaded_cs = test_fletcher32(img, p);

    assert_int_equal(iolink_ds_apply_image(&ds, img, p), 0);

    /* 已知参数已被应用。 */
    uint8_t buf[8];
    const iolink_result_t applied = test_params_read(
        test_env_params(&g_test_env), IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(applied.code, 0);
    assert_int_equal(applied.len, 1);
    assert_int_equal(buf[0], 'X');

    /* 设备校验和反映实际状态（未知索引被丢弃），因此
       它与主站下载镜像的校验和不同。 */
    assert_int_not_equal(ds.current_checksum, downloaded_cs);

    /* 针对过时主站校验和的一致性检查会重新请求下载。 */
    iolink_ds_check(&ds, downloaded_cs);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOAD_REQ);
}

static iolink_result_t rejecting_od_write(iolink_app_t* IOLINK_NULLABLE self,
                                          const iolink_od_entry_t* entry, uint8_t subindex,
                                          const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    (void) data;
    (void) len;
    return iolink_result_error(IOLINK_RESULT_INVALID);
}

static const iolink_od_entry_t k_reject_entries[] = {
    IOLINK_OD_HANDLER_BYTES(VENDOR_PARAM_IDX, 0U, IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_DS,
                            8U, "Rejected", NULL, rejecting_od_write, NULL, NULL),
};

static iolink_od_app_t k_reject_app = {
    .entries = k_reject_entries,
    .count = sizeof(k_reject_entries) / sizeof(k_reject_entries[0]),
};

/* ParamDownloadEnd 将格式错误的镜像（PAR_SETINVALID 0x8040）与
 * 设备拒绝的已知参数（PAR_SETINCONSIST 0x8041）区分开。 */
static void test_ds_download_end_error_classification(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_entry_t merged_storage[64];
    iolink_od_app_t merged;

    /* 格式错误的暂存镜像 -> -1 -> PAR_SETINVALID。 */
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    uint8_t bad[] = {0x00U, 0x18U, 0x00U, 0x05U, 0xAAU}; /* 声称 5 字节，实际为 1 */
    (void) memcpy(ds.image, bad, sizeof(bad));
    ds.image_len = sizeof(bad);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), -5);

    /* 已知参数被拒绝 -> -2 -> PAR_SETINCONSIST。 */
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    merged = test_od_with_tags(&k_reject_app, test_params_od(test_env_params(&g_test_env)),
                               merged_storage, 64U);
    iolink_ds_bind_sources(&ds, &merged);
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    uint8_t img[] = {0x00U, 0x50U, 0x00U, 0x03U, 'A', 'B', 'C'};
    (void) memcpy(ds.image, img, sizeof(img));
    ds.image_len = sizeof(img);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), -4);
}

/* image_len 也由 measure-only 序列化（out == NULL）写入，并且是
 * DataStorageIndex 上报的参数集大小，所以 "len > 0" 不能证明存在暂存缓冲。
 * 外部工作区构建（IOLINK_WORKSPACE_EMBEDDED=0）且未绑定时就是这个状态：
 * DownloadEnd 必须显式失败，而不是把 NULL 交给 apply_image() 并报告成
 * "镜像格式错误"，也不能顺手把上报长度清零。 */
static void test_ds_download_end_without_staging_buffer(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    ds.image = NULL;
    ds.image_len = 7U; /* 只有测量长度，没有缓冲 */

    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), -4);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_false(ds.download_invalid);         /* 走的是新分支，不是"暂存被拒" */
    assert_int_equal(iolink_ds_size(&ds), 7U); /* 上报长度不被这次失败污染 */
}

/* 暂存被拒（`download_invalid`）与"没有暂存缓冲"是两个分支，但共用同一条
 * 长度规则：只有绑定了缓冲时 image_len 才是暂存长度，没有缓冲时它是
 * `DataStorage_Size`，失败路径不能把它清零。 */
static void test_ds_download_end_invalid_without_staging_buffer(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    ds.image = NULL;
    ds.image_len = 7U;
    ds.download_invalid = true;

    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_END, 0U), -4);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_false(ds.download_invalid);
    assert_int_equal(iolink_ds_size(&ds), 7U);
}

/* 其余"丢弃暂存"的转换（abort、UploadEnd、DownloadStart）共用同一条规则：
 * 没有缓冲时 image_len 是上报的参数集大小，不能被当成暂存长度丢掉。 */
static void test_ds_discard_keeps_reported_size_without_buffer(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(test_env_params(&g_test_env)));

    /* 中止活动操作（ParamBreak、Store-in-upload、出厂复位都走这里）。 */
    ds.image = NULL;
    ds.image_len = 7U;
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    assert_int_equal(iolink_ds_abort(&ds), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_size(&ds), 7U);

    /* UploadEnd 在下载期间丢弃暂存。 */
    ds.image_len = 7U;
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_END, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_size(&ds), 7U);

    /* DownloadStart 重置暂存。 */
    ds.image_len = 7U;
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(iolink_ds_size(&ds), 7U);
}

/* 表项的 block_len 限制存入镜像的值。 */
/* 每条 U8 记录占 5 字节（4 字节头 + 1 字节值）：52 条 = 260 > IOLINK_DS_IMAGE_MAX。 */
#define TOO_MANY_COUNT 52U
static uint8_t g_too_many_values[TOO_MANY_COUNT];
static iolink_od_entry_t g_too_many_entries[TOO_MANY_COUNT];

/**
 * @brief 参数集放不进镜像时显式失败，且**不**把校验和写成 0。
 *
 * Fletcher-32 的空集值也是 0，所以"失败时留 0"与"参数集为空"不可区分——
 * 项目规则要求这种情形显式失败。用例先把 `current_checksum` 设成哨兵值，
 * 断言失败后它没被改写。
 */
static iolink_result_t too_many_defaults(iolink_app_t* IOLINK_NULLABLE self, bool notify)
{
    (void) self;
    (void) notify;
    for (size_t i = 0U; i < TOO_MANY_COUNT; i++) {
        g_too_many_values[i] = 0U;
    }
    return iolink_result_ok(0U);
}

static void test_ds_factory_reset_fails_when_image_overflows(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_app_t app = {
        .entries = g_too_many_entries, .count = TOO_MANY_COUNT, .defaults = too_many_defaults};

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    for (size_t i = 0U; i < TOO_MANY_COUNT; i++) {
        g_too_many_values[i] = (uint8_t) i;
        g_too_many_entries[i] =
            (iolink_od_entry_t){.index = (uint16_t) (0x0100U + i),
                                .datatype = IOLINK_OD_DT_U8,
                                .access = IOLINK_OD_ACCESS_RW,
                                .write_semantics = IOLINK_OD_WRITE_STORE,
                                .storage = IOLINK_OD_STORAGE_DS,
                                .handler = IOLINK_OD_HANDLER_NONE,
                                .backend = IOLINK_OD_BACKEND_STORAGE,
                                .u.storage = {.value = &g_too_many_values[i], .str_len = NULL},
                                .range_min = 0U,
                                .range_max = 200U,
                                .name = "TooMany"};
    }

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, &app);
    ds.current_checksum = 0x12345678U;

    assert_int_equal(iolink_ds_factory_reset(&ds), -1);
    /* 显式失败，不是"校验和 0"。 */
    assert_int_equal(ds.current_checksum, 0x12345678U);
}

static void test_ds_entry_block_len_bounds_value(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_entry_t merged_storage[64];
    iolink_od_app_t merged;
    static const iolink_od_entry_t bounded_entries[] = {
        IOLINK_OD_HANDLER_BYTES(VENDOR_PARAM_IDX, 0U, IOLINK_OD_WRITE_VOLATILE,
                                IOLINK_OD_STORAGE_DS, 4U, "Bounded", vendor_od_read,
                                vendor_od_write, NULL, NULL),
    };
    static iolink_od_app_t bounded_app = {
        .entries = bounded_entries,
        .count = sizeof(bounded_entries) / sizeof(bounded_entries[0]),
    };

    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    merged = test_od_with_tags(&bounded_app, test_params_od(test_env_params(&g_test_env)),
                               merged_storage, 64U);
    iolink_ds_bind_sources(&ds, &merged);
    g_vendor_param_len = 8U;
    (void) memcpy(g_vendor_param, "ABCDEFGH", 8U);

    assert_true(iolink_ds_build_image(&ds) > 0);
    size_t len = 0U;
    const uint8_t* img = iolink_ds_get_image(&ds, &len);
    assert_non_null(img);

    /* 集合里标准标签在前：定位厂商记录，不假设固定偏移。 */
    size_t pos = 0U;
    bool found = false;
    while ((pos + 4U) <= len) {
        const uint16_t index = (uint16_t) (((uint16_t) img[pos] << 8) | (uint16_t) img[pos + 1U]);
        const size_t record_len = (size_t) img[pos + 3U];
        if (index == VENDOR_PARAM_IDX) {
            assert_int_equal(img[pos + 3U], 4U); /* 长度字节被限制为 block_len */
            assert_memory_equal(&img[pos + 4U], "ABCD", 4U);
            found = true;
            break;
        }
        pos += 4U + record_len;
    }
    assert_true(found);
}

/* ------------------------------------------------------------------------- */
/* 数据存储一致性用例 0077-0081 的共享 fixture。                             */
/* ------------------------------------------------------------------------- */

typedef struct
{
    iolink_device_info_ctx_t info;
    iolink_test_params_t params;
    iolink_ds_ctx_t ds;
    iolink_events_ctx_t events;
} ds_fixture_t;

static void ds_fixture_init(ds_fixture_t* f)
{
    assert_int_equal(iolink_device_info_ctx_init(&f->info, iolink_test_identity()), 0);
    test_params_init(&f->params, &f->info);
    assert_int_equal(iolink_ds_init(&f->ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&f->ds, test_params_od(&f->params));
    iolink_events_init(&f->events);
}

static void ds_fixture_set_tags(ds_fixture_t* f, const char* app, const char* fun, const char* loc)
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

static int ds_fixture_isdu_read(ds_fixture_t* f, uint16_t index, uint8_t sub, uint8_t* buf,
                                size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    assert_int_equal(isdu_send_read_request(&ctx, index, sub), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static int ds_fixture_isdu_write(ds_fixture_t* f, uint16_t index, uint8_t sub, const uint8_t* data,
                                 uint8_t len, uint8_t* buf, size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    assert_int_equal(isdu_send_write_request(&ctx, index, sub, data, len), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static int ds_fixture_command(ds_fixture_t* f, uint8_t cmd, uint8_t* buf, size_t cap)
{
    return ds_fixture_isdu_write(f, IOLINK_IDX_SYSTEM_COMMAND, 0U, &cmd, 1U, buf, cap);
}

static int ds_fixture_ds_command(ds_fixture_t* f, uint8_t cmd, uint8_t* buf, size_t cap)
{
    return ds_fixture_isdu_write(f, IOLINK_IDX_DATA_STORAGE, 1U, &cmd, 1U, buf, cap);
}

static uint32_t ds_fixture_read_u32(ds_fixture_t* f, uint8_t sub)
{
    uint8_t r[4] = {0U};
    assert_int_equal(ds_fixture_isdu_read(f, IOLINK_IDX_DATA_STORAGE, sub, r, sizeof(r)), 4);
    return ((uint32_t) r[0] << 24) | ((uint32_t) r[1] << 16) | ((uint32_t) r[2] << 8) |
           (uint32_t) r[3];
}

static void ds_fixture_assert_tag(ds_fixture_t* f, uint16_t index, const char* expected)
{
    uint8_t buf[40] = {0U};
    const size_t expected_len = strlen(expected);
    const iolink_result_t read_result = test_params_read(&f->params, index, 0U, buf, sizeof(buf));
    assert_int_equal(read_result.code, 0);
    assert_int_equal(read_result.len, expected_len);
    assert_memory_equal(buf, expected, expected_len);
}

static bool ds_image_find(const uint8_t* img, size_t len, uint16_t index, uint8_t sub,
                          const uint8_t** value, size_t* value_len)
{
    size_t pos = 0U;
    while ((pos + 4U) <= len) {
        const uint16_t idx = (uint16_t) (((uint16_t) img[pos] << 8) | (uint16_t) img[pos + 1U]);
        const uint8_t s = img[pos + 2U];
        const size_t rlen = (size_t) img[pos + 3U];
        if ((pos + 4U + rlen) > len) {
            return false;
        }
        if ((idx == index) && (s == sub)) {
            *value = &img[pos + 4U];
            *value_len = rlen;
            return true;
        }
        pos += 4U + rlen;
    }
    return false;
}

static void ds_assert_image_record(const uint8_t* img, size_t len, uint16_t index,
                                   const char* expected)
{
    const uint8_t* value = NULL;
    size_t value_len = 0U;
    assert_true(ds_image_find(img, len, index, 0U, &value, &value_len));
    assert_int_equal((int) value_len, (int) strlen(expected));
    assert_memory_equal(value, expected, strlen(expected));
}

/* A17：上传处于活动状态时再次 UploadStart 会重建镜像，Data_Storage_Size
 * 与 Parameter_Checksum 必须反映最新参数集合，而不是第一次上传时的集合。 */
static void test_upload_start_restart_refreshes_current_set(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_test_params_t* params;

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    params = test_env_params(&g_test_env);
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_bind_sources(&ds, test_params_od(params));

    assert_int_equal(
        test_params_write(params, IOLINK_IDX_LOCATION_TAG, 0U, (const uint8_t*) "AAAA", 4U).code,
        0);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_START, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);

    const uint32_t first_size = iolink_ds_size(&ds);
    const uint32_t first_checksum = ds.current_checksum;
    assert_true(first_size > 0U);
    ds_assert_image_record(ds.image, ds.image_len, IOLINK_IDX_LOCATION_TAG, "AAAA");

    /* 上传仍活动：本地参数集变长，再次 UploadStart 重建镜像。 */
    assert_int_equal(
        test_params_write(params, IOLINK_IDX_LOCATION_TAG, 0U, (const uint8_t*) "BBBBBBB", 7U).code,
        0);
    assert_int_equal(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_UPLOAD_START, 0U), 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_UPLOAD_REQ);

    assert_int_equal(iolink_ds_size(&ds), first_size + 3U);
    assert_int_not_equal(ds.current_checksum, first_checksum);
    ds_assert_image_record(ds.image, ds.image_len, IOLINK_IDX_LOCATION_TAG, "BBBBBBB");
}

static int ds_fixture_read_sub0_with_caps(ds_fixture_t* f, const iolink_caps_t* caps, uint8_t* buf,
                                          size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    iolink_isdu_bind_caps(&ctx, caps);
    assert_int_equal(isdu_send_read_request(&ctx, IOLINK_IDX_DATA_STORAGE, 0U), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static int ds_fixture_write_sub0_with_caps(ds_fixture_t* f, const iolink_caps_t* caps,
                                           const uint8_t* data, uint8_t len, uint8_t* buf,
                                           size_t cap)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    ctx.ds_ctx = &f->ds;
    ctx.od = test_params_od(&f->params);
    ctx.device_info = &f->info;
    ctx.event_ctx = &f->events;
    iolink_isdu_bind_caps(&ctx, caps);
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_DATA_STORAGE, 0U, data, len), 1);
    iolink_isdu_process(&ctx);
    return isdu_collect_response(&ctx, buf, cap);
}

static void test_ds_legacy_sub0_is_runtime_compat(void** state)
{
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "APP1", "FLOW", "TANK");
    assert_true(iolink_ds_build_image(&f.ds) > 0);
    assert_true(f.ds.image_len > 0U);

    /* 严格 V1.1：sub0 读是拼接记录，写被写保护拒绝。 */
    iolink_caps_t strict = IOLINK_CAP_SYSTEM_COMMAND;
    uint8_t record[256] = {0U};
    const int record_len = ds_fixture_read_sub0_with_caps(&f, &strict, record, sizeof(record));
    assert_true(record_len > 10);
    assert_int_equal(record[0], 0x00U); /* DS_Command 读取 */
    assert_true(record_len != (int) f.ds.image_len);

    uint8_t err[2] = {0U};
    const int err_len = ds_fixture_write_sub0_with_caps(&f, &strict, f.ds.image,
                                                        (uint8_t) f.ds.image_len, err, sizeof(err));
    assert_int_equal(err_len, 2);
    assert_int_equal(err[0], 0x80U);
    assert_int_equal(err[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);

    /* 兼容位打开：读回整镜像字节，写被接受（空应答）。 */
    iolink_caps_t legacy = IOLINK_CAP_SYSTEM_COMMAND | IOLINK_CAP_DS_LEGACY_SUB0;
    uint8_t image[256] = {0U};
    const int image_len = ds_fixture_read_sub0_with_caps(&f, &legacy, image, sizeof(image));
    assert_int_equal(image_len, (int) f.ds.image_len);
    assert_memory_equal(image, f.ds.image, f.ds.image_len);

    uint8_t ack[2] = {0U};
    assert_int_equal(ds_fixture_write_sub0_with_caps(&f, &legacy, f.ds.image,
                                                     (uint8_t) f.ds.image_len, ack, sizeof(ack)),
                     0);

    /* Table 100：DS 锁同样拒绝旧式整镜像恢复，且不会部分覆盖参数。 */
    uint8_t tampered[256];
    assert_true(f.ds.image_len <= sizeof(tampered));
    (void) memcpy(tampered, f.ds.image, f.ds.image_len);
    const uint8_t* tag_rec = NULL;
    size_t tag_rec_len = 0U;
    assert_true(ds_image_find(tampered, f.ds.image_len, IOLINK_IDX_APPLICATION_TAG, 0U, &tag_rec,
                              &tag_rec_len));
    assert_true(tag_rec_len > 0U);
    ((uint8_t*) tag_rec)[0] = 'Z';

    iolink_device_info_ctx_set_access_locks(&f.info, IOLINK_LOCK_DS);
    const int locked_len = ds_fixture_write_sub0_with_caps(
        &f, &legacy, tampered, (uint8_t) f.ds.image_len, ack, sizeof(ack));
    assert_int_equal(locked_len, 2);
    assert_int_equal(ack[0], 0x80U);
    assert_int_equal(ack[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "APP1");
}

/* 兼容位打开时的整镜像上传也会遇到非法当前长度：序列化失败必须变成
 * 0x20 错误应答，而不是 0 长度的"成功"镜像；长度恢复后上传照常。 */
static void test_ds_legacy_sub0_rejects_inconsistent_length(void** state)
{
    (void) state;
    ds_fixture_t f;
    iolink_od_entry_t storage[64];
    static uint8_t block[8];
    static uint8_t block_len;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_BYTES(0x0187U, block, sizeof(block), &block_len, IOLINK_OD_ACCESS_RW,
                                IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 4U, "LegacyLenBound",
                                NULL, NULL),
    };
    iolink_od_app_t app = {.entries = entries, .count = 1U};

    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "APP1", "FLOW", "TANK");
    const iolink_od_app_t merged = test_od_with_tags(&app, test_params_od(&f.params), storage, 64U);
    iolink_ds_bind_sources(&f.ds, &merged);

    block_len = 2U;
    assert_true(iolink_ds_build_image(&f.ds) > 0);
    const iolink_caps_t legacy = IOLINK_CAP_SYSTEM_COMMAND | IOLINK_CAP_DS_LEGACY_SUB0;

    uint8_t image[256] = {0U};
    const int image_len = ds_fixture_read_sub0_with_caps(&f, &legacy, image, sizeof(image));
    assert_int_equal(image_len, (int) f.ds.image_len);

    /* 当前长度超过 block_len（4）：读 sub0 返回 0x20，而不是 0 长度成功。 */
    block_len = 5U;
    uint8_t err[4] = {0U};
    assert_int_equal(ds_fixture_read_sub0_with_caps(&f, &legacy, err, sizeof(err)), 2);
    assert_int_equal(err[0], 0x80U);
    assert_int_equal(err[1], IOLINK_ISDU_ERROR_SERVICE_TEMP_NOT_AVAIL);

    /* 长度恢复合法：整镜像上传重新成功，记录内容与当前值一致。 */
    block_len = 3U;
    (void) memset(image, 0, sizeof(image));
    const int fixed = ds_fixture_read_sub0_with_caps(&f, &legacy, image, sizeof(image));
    assert_int_equal(fixed, (int) f.ds.image_len);
    const uint8_t* value = NULL;
    size_t value_len = 0U;
    assert_true(ds_image_find(image, (size_t) fixed, 0x0187U, 0U, &value, &value_len));
    assert_int_equal(value_len, 3U);
}

/* 0077：通过 Data Storage Index（Index_List）完成完整上传，校验
 * 大小、校验和与序列化记录。 */
static void test_ds_0077_full_upload_via_index_list(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0077");
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "APP1", "FLOW", "TANK");
    iolink_ds_clear_upload(&f.ds);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);

    uint8_t resp[2] = {0U};
    assert_int_equal(ds_fixture_ds_command(&f, 0x01U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);

    /* Index_List 枚举完整的 DS 集合以及 0x0000 终止符。 */
    uint8_t list[32] = {0U};
    const int list_len = ds_fixture_isdu_read(&f, IOLINK_IDX_DATA_STORAGE, 5U, list, sizeof(list));
    assert_int_equal(list_len, 11);
    static const uint8_t expected_list[] = {0x00U, 0x18U, 0x00U, 0x00U, 0x19U, 0x00U,
                                            0x00U, 0x1AU, 0x00U, 0x00U, 0x00U};
    assert_memory_equal(list, expected_list, sizeof(expected_list));

    /* 子索引 0 是拼接的 DataStorageIndex 记录：
       DS_Command(1) + State_Property(1) + Size(4) + Checksum(4) + Index_List。 */
    uint8_t record[64] = {0U};
    const int record_len =
        ds_fixture_isdu_read(&f, IOLINK_IDX_DATA_STORAGE, 0U, record, sizeof(record));
    assert_int_equal(record_len, 10 + list_len);
    assert_int_equal(record[0], 0x00U); /* DS_Command 读取：未指定 */
    assert_int_equal(record[1], 0x02U); /* State_Property：上传 */
    const uint32_t size = ((uint32_t) record[2] << 24) | ((uint32_t) record[3] << 16) |
                          ((uint32_t) record[4] << 8) | (uint32_t) record[5];
    const uint32_t checksum = ((uint32_t) record[6] << 24) | ((uint32_t) record[7] << 16) |
                              ((uint32_t) record[8] << 8) | (uint32_t) record[9];
    assert_int_equal(size, f.ds.image_len);
    assert_int_equal(checksum, test_fletcher32(f.ds.image, f.ds.image_len));
    assert_memory_equal(&record[10], expected_list, sizeof(expected_list));
    assert_int_equal(ds_fixture_read_u32(&f, 3U), size);
    assert_int_equal(ds_fixture_read_u32(&f, 4U), checksum);

    /* 遍历每个 Index_List 条目，将实时值与其记录比较。 */
    for (int i = 0; i < (list_len - 2); i += 3) {
        const uint16_t index = (uint16_t) (((uint16_t) list[i] << 8) | (uint16_t) list[i + 1]);
        const uint8_t sub = list[i + 2];
        uint8_t value[33] = {0U};
        const int value_len = ds_fixture_isdu_read(&f, index, sub, value, sizeof(value));
        assert_true(value_len >= 0);
        const uint8_t* rec = NULL;
        size_t rec_len = 0U;
        assert_true(ds_image_find(f.ds.image, f.ds.image_len, index, sub, &rec, &rec_len));
        assert_int_equal((int) rec_len, value_len);
        assert_memory_equal(rec, value, (size_t) value_len);
    }
    ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "APP1");

    const uint32_t checksum_before_end = ds_fixture_read_u32(&f, 4U);
    assert_int_equal(ds_fixture_ds_command(&f, 0x02U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
    assert_int_equal(ds_fixture_read_u32(&f, 4U), checksum_before_end);
}

/* 0078：通过 ParamDownloadStore 从集合 1 切换到集合 2，然后上传集合 2 并验证
 * Parameter_Checksum 随之改变。 */
static void test_ds_0078_upload_set2_after_store(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0078");
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "S1A", "S1B", "S1C");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;
    const uint32_t checksum_set1 = ds_fixture_read_u32(&f, 4U);

    uint8_t resp[2] = {0U};
    assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)),
                     0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(ds_fixture_isdu_write(&f, IOLINK_IDX_APPLICATION_TAG, 0U,
                                           (const uint8_t*) "S2A", 3U, resp, sizeof(resp)),
                     0);
    assert_int_equal(ds_fixture_isdu_write(&f, IOLINK_IDX_FUNCTION_TAG, 0U, (const uint8_t*) "S2B",
                                           3U, resp, sizeof(resp)),
                     0);
    assert_int_equal(ds_fixture_isdu_write(&f, IOLINK_IDX_LOCATION_TAG, 0U, (const uint8_t*) "S2C",
                                           3U, resp, sizeof(resp)),
                     0);
    /* 块写入被暂存；在存储之前集合 1 保持生效。 */
    ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "S1A");
    assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)),
                     0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_true(f.ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);
    ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "S2A");
    const uint32_t checksum_set2 = ds_fixture_read_u32(&f, 4U);
    assert_int_not_equal(checksum_set2, checksum_set1);

    /* 上传集合 2 并验证镜像现在携带它。 */
    assert_int_equal(ds_fixture_ds_command(&f, 0x01U, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_true(f.ds.image_len > 0U);
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_APPLICATION_TAG, "S2A");
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_FUNCTION_TAG, "S2B");
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_LOCATION_TAG, "S2C");
    assert_int_equal(ds_fixture_read_u32(&f, 3U), (uint32_t) f.ds.image_len);
    assert_int_equal(ds_fixture_read_u32(&f, 4U), checksum_set2);
    assert_int_equal(ds_fixture_ds_command(&f, 0x02U, resp, sizeof(resp)), 0);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0079：普通参数变更不得置起 DS_UPLOAD_REQ（无写入/
 * 超时路径），而未写入任何参数的 ParamDownloadStore 仍会置起。 */
static void test_ds_0079_no_write_store_timeout(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0079");
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "OLD", "OLD", "OLD");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;

    /* 在块下载之外写入集合 2。DS 状态必须保持空闲，且
       不得有上传通知挂起（1 s 超时已到）。 */
    ds_fixture_set_tags(&f, "NEW", "NEW", "NEW");
    iolink_ds_process(&f.ds);
    assert_false(f.ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);

    /* 不写入任何参数的 ParamDownloadStart + ParamDownloadStore。 */
    uint8_t resp[2] = {0U};
    assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_START, resp, sizeof(resp)),
                     0);
    assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_DOWNLOAD_STORE, resp, sizeof(resp)),
                     0);
    assert_true(f.ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);
    ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "NEW");
}

/* 0080：本地参数变更（等价于示教/菜单操作）加上库的
 * 钩子必须请求并完成新集合的 DS 上传。 */
static void test_ds_0080_local_change_upload(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0080");
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "OLD", "OLD", "OLD");
    iolink_ds_clear_upload(&f.ds);
    f.ds.upload_event_pending = false;

    ds_fixture_set_tags(&f, "LOCAL", "TEACH", "PANEL");
    iolink_ds_request_upload(&f.ds);
    assert_true(f.ds.upload_event_pending);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0x80U);

    uint8_t resp[2] = {0U};
    assert_int_equal(ds_fixture_ds_command(&f, 0x01U, resp, sizeof(resp)), 0);
    iolink_ds_process(&f.ds);
    assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
    assert_true(f.ds.image_len > 0U);
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_APPLICATION_TAG, "LOCAL");
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_FUNCTION_TAG, "TEACH");
    ds_assert_image_record(f.ds.image, f.ds.image_len, IOLINK_IDX_LOCATION_TAG, "PANEL");
    assert_int_equal(ds_fixture_read_u32(&f, 4U), test_fletcher32(f.ds.image, f.ds.image_len));
    assert_int_equal(ds_fixture_ds_command(&f, 0x02U, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
}

/* 0081：ParamBreak 在三个不同时间点中止上传，且不应用
 * 数据、不改变参数校验和。 */
static void test_ds_0081_upload_abort_points(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0081");
    (void) state;
    ds_fixture_t f;
    ds_fixture_init(&f);
    ds_fixture_set_tags(&f, "SET1", "SET1", "SET1");
    iolink_ds_clear_upload(&f.ds);
    const uint32_t checksum = ds_fixture_read_u32(&f, 4U);
    uint8_t resp[2] = {0U};
    uint8_t img[IOLINK_DS_IMAGE_MAX] = {0U};

    for (int point = 0; point < 3; point++) {
        assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_UPLOAD_START, resp, sizeof(resp)),
                         0);
        if (point >= 1) {
            iolink_ds_process(&f.ds);
            assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOADING);
        }
        else {
            assert_int_equal(f.ds.state, IOLINK_DS_STATE_UPLOAD_REQ);
        }
        if (point == 2) {
            /* 在上传数据被读取一次之后中止。 */
            assert_true(ds_fixture_isdu_read(&f, IOLINK_IDX_DATA_STORAGE, 0U, img, sizeof(img)) >
                        0);
        }
        assert_int_equal(ds_fixture_command(&f, IOLINK_CMD_PARAM_BREAK, resp, sizeof(resp)), 0);
        assert_int_equal(f.ds.state, IOLINK_DS_STATE_IDLE);
        assert_int_equal(iolink_ds_state_property(&f.ds) & 0x80U, 0U);
        assert_int_equal(ds_fixture_read_u32(&f, 4U), checksum);
        ds_fixture_assert_tag(&f, IOLINK_IDX_APPLICATION_TAG, "SET1");
    }
}

static iolink_app_t* IOLINK_NULLABLE g_validate_user;

static iolink_result_t reject_validate(iolink_app_t* IOLINK_NULLABLE self,
                                       const iolink_od_entry_t* entry, const uint8_t* data,
                                       size_t len)
{
    g_validate_user = self;
    (void) entry;
    (void) data;
    (void) len;
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
}

/* 恢复预校验复用表项 validate：第一条合法记录也必须在写入前被拦下。 */
static void test_ds_apply_precheck_rejects_before_write(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    iolink_od_entry_t merged_storage[64];
    iolink_od_app_t merged;
    static int marker;
    static uint16_t value;
    static const iolink_od_entry_t entries[] = {
        IOLINK_OD_STORAGE_SCALAR(0x01B0U, &value, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                                 IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU, "Checked", reject_validate,
                                 NULL),
    };
    static const iolink_od_app_t app = {
        .entries = entries,
        .count = sizeof(entries) / sizeof(entries[0]),
    };
    /* 合法 FunctionTag 在前，被 validate 拒绝的 0x01B0 在后。 */
    const uint8_t image[] = {0x00U, 0x19U, 0x00U, 0x01U, 'X',  0x01U,
                             0xB0U, 0x00U, 0x02U, 0x12U, 0x34U};

    test_env_init(&g_test_env, NULL);
    test_env_reset_params(&g_test_env);
    iolink_app_t* marker_cell = (iolink_app_t*) &marker;
    assert_int_equal(iolink_ds_init(&ds, &marker_cell), 0);
    merged =
        test_od_with_tags(&app, test_params_od(test_env_params(&g_test_env)), merged_storage, 64U);
    iolink_ds_bind_sources(&ds, &merged);

    g_validate_user = NULL;
    assert_int_equal(iolink_ds_apply_image(&ds, image, sizeof(image)), -2);
    assert_int_equal(value, 0U);
    assert_ptr_equal(g_validate_user, &marker);
    /* 预校验在写入任何参数之前：前面的合法记录也不得生效。 */
    uint8_t out[4] = {0U};
    assert_int_equal(test_params_read(test_env_params(&g_test_env), IOLINK_IDX_FUNCTION_TAG, 0U,
                                      out, sizeof(out))
                         .len,
                     0U);
}

static int g_flag_persist_calls;
static bool g_flag_persist_last;
static iolink_app_t* IOLINK_NULLABLE g_flag_persist_self;

static void flag_persist_cb(iolink_app_t* IOLINK_NULLABLE self, bool flag)
{
    g_flag_persist_self = self;
    g_flag_persist_calls++;
    g_flag_persist_last = flag;
}

static void test_ds_flag_persist_callback(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_set_flag_persist(&ds, flag_persist_cb);
    g_flag_persist_calls = 0;
    g_flag_persist_last = false;

    iolink_ds_request_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 1);
    assert_true(g_flag_persist_last);

    iolink_ds_clear_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 2);
    assert_false(g_flag_persist_last);

    /* 已经是 0 时再次清除不重复通知。 */
    iolink_ds_clear_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 2);
}

/* flag_persist 回调必须看到 init 时绑定的同一实例单元，而不是 NULL 或
 * 另一个上下文的单元：这里用局部哨兵在 init 时绑定一次，随后两次标志变化
 * 的回调都收到精确指针。 */
static void test_ds_flag_persist_receives_bound_instance(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    int sentinel = 0;
    iolink_app_t* const bound = (iolink_app_t*) &sentinel;
    iolink_app_t* cell = bound;

    assert_int_equal(iolink_ds_init(&ds, &cell), 0);
    iolink_ds_set_flag_persist(&ds, flag_persist_cb);
    g_flag_persist_calls = 0;
    g_flag_persist_last = false;
    g_flag_persist_self = NULL;

    iolink_ds_request_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 1);
    assert_true(g_flag_persist_last);
    assert_ptr_equal(g_flag_persist_self, bound);

    iolink_ds_clear_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 2);
    assert_false(g_flag_persist_last);
    assert_ptr_equal(g_flag_persist_self, bound);
}

/* DS_UPLOAD_FLAG 由应用持久化：库只通知变化，应用把保存的值写回新上下文。 */
static void test_ds_0374_upload_flag_non_volatile(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0374");
    (void) state;
    iolink_ds_ctx_t ds;
    assert_int_equal(iolink_ds_init(&ds, &s_no_instance_cell), 0);
    iolink_ds_set_flag_persist(&ds, flag_persist_cb);
    g_flag_persist_calls = 0;
    g_flag_persist_last = false;

    assert_int_equal(iolink_ds_state_property(&ds) & 0x80U, 0U);
    iolink_ds_request_upload(&ds);
    assert_int_equal(g_flag_persist_calls, 1);
    assert_true(g_flag_persist_last);
    assert_int_equal(iolink_ds_state_property(&ds) & 0x80U, 0x80U);

    /* 掉电：库不拥有 NVM，应用把保存的值写回新上下文。 */
    iolink_ds_ctx_t restored;
    assert_int_equal(iolink_ds_init(&restored, &s_no_instance_cell), 0);
    iolink_ds_set_flag_persist(&restored, flag_persist_cb);
    assert_int_equal(iolink_ds_state_property(&restored) & 0x80U, 0U);
    restored.ds_upload_flag = g_flag_persist_last;
    assert_int_equal(iolink_ds_state_property(&restored) & 0x80U, 0x80U);

    /* 恢复后的上传结束时，库再次通知应用清除持久化值。 */
    g_flag_persist_calls = 0;
    iolink_ds_clear_upload(&restored);
    assert_int_equal(g_flag_persist_calls, 1);
    assert_false(g_flag_persist_last);
    assert_int_equal(iolink_ds_state_property(&restored) & 0x80U, 0U);
}

/* 未绑定（self_ref == NULL）的上下文不是"空参数集"：所有有副作用的入口
 * 都必须显式拒绝，且不能改动镜像元数据或状态机。 */
static void test_ds_unbound_context_rejects_without_side_effects(void** state)
{
    (void) state;
    iolink_ds_ctx_t ds;
    (void) memset(&ds, 0, sizeof ds);

    uint8_t buf[64];
    ds.image_len = 0xA5A5U;
    ds.current_checksum = 0x5A5AU;
    assert_true(iolink_ds_serialize(&ds, buf, sizeof buf) < 0);
    assert_int_equal(ds.image_len, 0xA5A5U);
    assert_int_equal(ds.current_checksum, 0x5A5AU);

    ds.state = IOLINK_DS_STATE_IDLE;
    ds.download_invalid = true;
    assert_true(iolink_ds_handle_param_command(&ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0) < 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);
    assert_true(ds.download_invalid);

    /* 公开 check/process 路径同样不得写元数据或推进状态机。 */
    ds.master_checksum = 0x12345678U;
    ds.current_checksum = 0x87654321U;
    iolink_ds_check(&ds, 0U);
    assert_int_equal(ds.master_checksum, 0x12345678U);
    assert_int_equal(ds.state, IOLINK_DS_STATE_IDLE);

    ds.state = IOLINK_DS_STATE_DOWNLOAD_REQ;
    iolink_ds_process(&ds);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOAD_REQ);

    /* abort 不得写 state / 暂存长度 / download_invalid。 */
    ds.state = IOLINK_DS_STATE_DOWNLOADING;
    ds.image_len = 0xA5A5U;
    ds.download_invalid = true;
    assert_true(iolink_ds_abort(&ds) < 0);
    assert_int_equal(ds.state, IOLINK_DS_STATE_DOWNLOADING);
    assert_int_equal(ds.image_len, 0xA5A5U);
    assert_true(ds.download_invalid);

    /* access locks 入口（头文件里的 inline）同样不得写锁/上传事件状态。 */
    ds.access_locks = 0x1234U;
    ds.upload_event_pending = true;
    ds.upload_held = false;
    iolink_ds_apply_access_locks(&ds, 0xFFFFU);
    assert_int_equal(ds.access_locks, 0x1234U);
    assert_true(ds.upload_event_pending);
    assert_false(ds.upload_held);

    /* 暂存参数不是"未进入下载"而是"未绑定"：返回非成功。 */
    static const uint8_t staged[2] = {0xAAU, 0x55U};
    assert_false(iolink_result_succeeded(
        iolink_ds_stage_param(&ds, IOLINK_IDX_APPLICATION_TAG, 0U, staged, sizeof staged)));
    assert_int_equal(ds.image_len, 0xA5A5U);

    /* 借用视图不得暴露。 */
    size_t len = 123U;
    assert_null(iolink_ds_get_image(&ds, &len));
    assert_int_equal(len, 0U);

    /* 集合枚举在未绑定时为空。 */
    assert_int_equal(iolink_ds_param_count(&ds), 0U);
    iolink_od_entry_t param;
    assert_int_equal(iolink_ds_param_entry(&ds, 0U, &param).code, IOLINK_RESULT_INVALID);

    /* 复位/建镜像/刷新在写 image_valid 之前就被拒绝。 */
    ds.image_valid = true;
    assert_true(iolink_ds_factory_reset(&ds) < 0);
    assert_true(ds.image_valid);
    assert_true(iolink_ds_build_image(&ds) < 0);
    assert_true(ds.image_valid);
    iolink_ds_refresh(&ds);
    assert_true(ds.image_valid);
    assert_int_equal(ds.image_len, 0xA5A5U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_ds_checksum),
        cmocka_unit_test(test_ds_unbound_context_rejects_without_side_effects),
        cmocka_unit_test(test_ds_state_transitions),
        cmocka_unit_test(test_ds_auto_processed_by_device_pump),
        cmocka_unit_test(test_ds_boot_lock_holds_upload_event),
        cmocka_unit_test(test_ds_lock_holds_pending_upload_event),
        cmocka_unit_test(test_ds_upload_req_delivered_once),
        cmocka_unit_test(test_ds_commands_locked),
        cmocka_unit_test(test_ds_commands_unlocked),
        cmocka_unit_test(test_ds_download_end_clears_flag_during_upload),
        cmocka_unit_test(test_ds_param_round_trip),
        cmocka_unit_test(test_ds_bound_params_restore_device_context_only),
        cmocka_unit_test(test_ds_apply_rejects_truncated),
        cmocka_unit_test(test_ds_vendor_param_set_round_trip),
        cmocka_unit_test(test_ds_factory_reset_without_defaults_fails),
        cmocka_unit_test(test_ds_factory_reset_reports_defaults_failure),
        cmocka_unit_test(test_ds_factory_reset_rebuilds_size_and_checksum),
        cmocka_unit_test(test_ds_factory_reset_discards_active_upload),
        cmocka_unit_test(test_ds_factory_reset_fails_when_image_overflows),
        cmocka_unit_test(test_ds_entry_block_len_bounds_value),
        cmocka_unit_test(test_ds_download_end_error_classification),
        cmocka_unit_test(test_ds_download_end_without_staging_buffer),
        cmocka_unit_test(test_ds_download_end_invalid_without_staging_buffer),
        cmocka_unit_test(test_ds_discard_keeps_reported_size_without_buffer),
        cmocka_unit_test(test_ds_download_recovery),
        cmocka_unit_test(test_ds_apply_precheck_rejects_before_write),
        cmocka_unit_test(test_ds_legacy_sub0_is_runtime_compat),
        cmocka_unit_test(test_ds_legacy_sub0_rejects_inconsistent_length),
        cmocka_unit_test(test_upload_start_restart_refreshes_current_set),
        cmocka_unit_test(test_ds_0077_full_upload_via_index_list),
        cmocka_unit_test(test_ds_0078_upload_set2_after_store),
        cmocka_unit_test(test_ds_0079_no_write_store_timeout),
        cmocka_unit_test(test_ds_0080_local_change_upload),
        cmocka_unit_test(test_ds_0081_upload_abort_points),
        cmocka_unit_test(test_ds_flag_persist_callback),
        cmocka_unit_test(test_ds_flag_persist_receives_bound_instance),
        cmocka_unit_test(test_ds_0374_upload_flag_non_volatile),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
