/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_device_od.c
 * @brief 设备级应用 OD 入口（`iolink_device_od_read/_write`）的契约。
 *
 * 覆盖：
 *  - 门控：合法初始化前 / 失败重初始化撤销绑定返回 INVALID；未命中与
 *    空表返回 NOT_HANDLED；无应用 OD 时标准内建对象仍可读；
 *  - 路由：读覆盖应用值（含标签项）与标准内建对象（与 ISDU 应答逐字节
 *    一致），写只覆盖应用值，内建可写对象是服务；
 *  - 线上格式与长度：标量大端、精确线长、UNDRUN/OVRRUN、容量不足、范围、
 *    BOOL 值域、字节串协议上限与真实容量；
 *  - 方向：RO 写与 WO 读都拒绝且无副作用；
 *  - 钩子：validate 拒绝无更新无通知、后端失败不通知（失败表项同样挂
 *    on_change，断言不落空）、成功写通知一次且阶段顺序可观察（validate 见
 *    旧值、后端完成后才通知、通知时新值已可见）、TRIGGER 恰好一次且不存值、
 *    钩子原样收到应用实例单元（含声明允许的 NULL 实例）；
 *  - 主站 Parameter 锁与本地下发无关，本地写仍然成功；
 *  - 本地写不进 DS 下载暂存、不额外置上传请求。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/data_storage.h"
#include "iolinki/device.h"
#include "iolinki/device_info.h"
#include "iolinki/isdu.h"
#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "dll_access.h"
#include "isdu_internal.h"
#include "od_internal.h"
#include "test_helpers.h"
#include "test_null.h"

#define APP_U16_IDX 0x0200U
#define APP_U32_IDX 0x0201U
#define APP_BOOL_IDX 0x0202U
#define APP_BYTES_IDX 0x0203U
#define APP_RO_IDX 0x0204U
#define APP_WO_IDX 0x0205U
#define APP_TRIGGER_IDX 0x0206U
#define APP_LOCKED_IDX 0x0207U
#define APP_DS_IDX 0x0208U
#define APP_REJECT_IDX 0x0209U
#define APP_RANGED_IDX 0x020AU
#define APP_HANDLER_IDX 0x020BU
#define APP_HANDLER_FAIL_IDX 0x020CU

#define APP_BYTES_CAPACITY 8U
#define APP_TAG_CAPACITY 32U

/* 后端（HANDLER write）失败的返回值：用一个正值 ISDU ErrorCode，验证设备
 * 入口原样传递共享核心的结果模型。 */
#define HANDLER_WRITE_FAILURE ((int16_t) IOLINK_ISDU_ERROR_PARAM_SET_INVALID)

typedef struct
{
    uint16_t u16;
    uint32_t u32;
    uint8_t bool_value;
    uint8_t bytes[APP_BYTES_CAPACITY];
    uint8_t bytes_len;
    uint8_t ro;
    uint16_t wo;
    uint16_t trigger_value;
    uint16_t locked;
    uint16_t ds_value;
    uint16_t rejected;
    uint16_t ranged;
    uint16_t handler_value;
    uint16_t handler_fail_value;
    uint8_t tag[APP_TAG_CAPACITY];
    uint8_t tag_len;
} app_state_t;

static app_state_t g_state;

/* 钩子调用计数与实际收到的实例单元。 */
static unsigned g_validate_calls;
static unsigned g_change_calls;
static unsigned g_trigger_calls;
static unsigned g_handler_write_calls;
static unsigned g_handler_fail_calls;
static iolink_app_t* IOLINK_NULLABLE g_validate_self;
static iolink_app_t* IOLINK_NULLABLE g_change_self;
static iolink_app_t* IOLINK_NULLABLE g_trigger_self;
static iolink_app_t* IOLINK_NULLABLE g_handler_self;
static uint16_t g_trigger_value_seen;
static size_t g_trigger_len_seen;

/* 写路径的阶段日志：钩子按发生顺序各记一个字符，序列本身就能证明先后与
 * 次数，而不只是"某个回调被调用过"。 */
enum
{
    PHASE_VALIDATE = 'V',
    PHASE_BACKEND_WRITE = 'W',
    PHASE_CHANGE = 'C'
};

#define PHASE_LOG_CAPACITY 8U

static char g_phase_log[PHASE_LOG_CAPACITY];
static size_t g_phase_log_len;

/* 钩子执行时看到的值快照，用于证明 validate 在前、on_change 在后。 */
static uint16_t g_validate_u16_seen;
static uint16_t g_validate_handler_seen;
static uint16_t g_change_u16_seen;
static uint16_t g_change_handler_seen;
static unsigned g_change_handler_write_calls_seen;

static void phase_record(char phase)
{
    if (g_phase_log_len < PHASE_LOG_CAPACITY) {
        g_phase_log[g_phase_log_len] = phase;
    }
    g_phase_log_len++;
}

static void phase_reset(void)
{
    (void) memset(g_phase_log, 0, sizeof(g_phase_log));
    g_phase_log_len = 0U;
    g_validate_u16_seen = 0U;
    g_validate_handler_seen = 0U;
    g_change_u16_seen = 0U;
    g_change_handler_seen = 0U;
    g_change_handler_write_calls_seen = 0U;
}

static iolink_result_t validate_allow(iolink_app_t* IOLINK_NULLABLE self,
                                      const iolink_od_entry_t* entry, const uint8_t* data,
                                      size_t len)
{
    (void) entry;
    (void) data;
    (void) len;
    g_validate_self = self;
    g_validate_calls++;
    phase_record(PHASE_VALIDATE);
    g_validate_u16_seen = g_state.u16;
    g_validate_handler_seen = g_state.handler_value;
    return iolink_result_ok((uint16_t) len);
}

static iolink_result_t validate_reject(iolink_app_t* IOLINK_NULLABLE self,
                                       const iolink_od_entry_t* entry, const uint8_t* data,
                                       size_t len)
{
    (void) self;
    (void) entry;
    (void) data;
    (void) len;
    g_validate_calls++;
    phase_record(PHASE_VALIDATE);
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PARAM_SET_INVALID);
}

static void change_record(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                          const uint8_t* data, size_t len)
{
    (void) entry;
    (void) data;
    (void) len;
    g_change_self = self;
    g_change_calls++;
    phase_record(PHASE_CHANGE);
    g_change_u16_seen = g_state.u16;
    g_change_handler_seen = g_state.handler_value;
    g_change_handler_write_calls_seen = g_handler_write_calls;
}

static void trigger_action(iolink_app_t* IOLINK_NULLABLE self, const iolink_od_entry_t* entry,
                           const uint8_t* data, size_t len)
{
    (void) entry;
    g_trigger_self = self;
    g_trigger_calls++;
    g_trigger_len_seen = len;
    g_trigger_value_seen = (len == 2U) ? (uint16_t) (((uint16_t) data[0] << 8U) | data[1]) : 0U;
}

static iolink_result_t handler_read(iolink_app_t* IOLINK_NULLABLE self,
                                    const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    (void) self;
    (void) entry;
    if (cap < 2U) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    out[0] = (uint8_t) (g_state.handler_value >> 8U);
    out[1] = (uint8_t) (g_state.handler_value & 0xFFU);
    g_handler_self = self;
    return iolink_result_ok(2U);
}

static iolink_result_t handler_write(iolink_app_t* IOLINK_NULLABLE self,
                                     const iolink_od_entry_t* entry, uint8_t subindex,
                                     const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    g_handler_self = self;
    g_handler_write_calls++;
    g_state.handler_value = (uint16_t) (((uint16_t) data[0] << 8U) | data[1]);
    /* 后端写完成后才记阶段：on_change 看到的日志顺序因此能证明后端已落值。 */
    phase_record(PHASE_BACKEND_WRITE);
    (void) len;
    return iolink_result_ok(0U);
}

static iolink_result_t handler_write_fail(iolink_app_t* IOLINK_NULLABLE self,
                                          const iolink_od_entry_t* entry, uint8_t subindex,
                                          const uint8_t* data, size_t len)
{
    (void) self;
    (void) entry;
    (void) subindex;
    (void) data;
    (void) len;
    g_handler_fail_calls++;
    phase_record(PHASE_BACKEND_WRITE);
    return iolink_result_error(HANDLER_WRITE_FAILURE);
}

static const iolink_od_entry_t k_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(APP_U16_IDX, &g_state.u16, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU,
                             0x1111U, "AppU16", validate_allow, change_record),
    IOLINK_OD_STORAGE_SCALAR(APP_U32_IDX, &g_state.u32, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFFFFFU,
                             0x01020304U, "AppU32", NULL, NULL),
    IOLINK_OD_STORAGE_BOOL(APP_BOOL_IDX, &g_state.bool_value, IOLINK_OD_ACCESS_RW,
                           IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U,
                           "AppBool", NULL, NULL),
    IOLINK_OD_STORAGE_BYTES(APP_BYTES_IDX, g_state.bytes, APP_BYTES_CAPACITY, &g_state.bytes_len,
                            IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                            IOLINK_OD_STORAGE_VOLATILE, 4U, "AppBytes", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_RO_IDX, &g_state.ro, IOLINK_OD_ACCESS_RO, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFU, 5U, "AppReadOnly", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_WO_IDX, &g_state.wo, IOLINK_OD_ACCESS_WO, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "AppWriteOnly", NULL,
                             change_record),
    IOLINK_OD_STORAGE_SCALAR(APP_TRIGGER_IDX, &g_state.trigger_value, IOLINK_OD_ACCESS_WO,
                             IOLINK_OD_WRITE_TRIGGER, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U,
                             "AppTrigger", NULL, trigger_action),
    IOLINK_OD_STORAGE_SCALAR(APP_LOCKED_IDX, &g_state.locked, IOLINK_OD_ACCESS_RW_LOCKED,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "AppLockedParam", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_DS_IDX, &g_state.ds_value, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 0U, 0xFFFFU, 0U,
                             "AppDsParam", NULL, NULL),
    IOLINK_OD_STORAGE_SCALAR(APP_REJECT_IDX, &g_state.rejected, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "AppRejected", validate_reject, change_record),
    IOLINK_OD_STORAGE_SCALAR(APP_RANGED_IDX, &g_state.ranged, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 10U, 20U, 15U,
                             "AppRanged", NULL, NULL),
    IOLINK_OD_HANDLER_SCALAR(APP_HANDLER_IDX, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "AppHandler",
                             handler_read, handler_write, validate_allow, change_record),
    IOLINK_OD_HANDLER_SCALAR(APP_HANDLER_FAIL_IDX, IOLINK_OD_DT_U16, 0U, IOLINK_OD_WRITE_VOLATILE,
                             IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U, "AppHandlerFail", NULL,
                             handler_write_fail, NULL, change_record),
    IOLINK_OD_STORAGE_BYTES(IOLINK_IDX_APPLICATION_TAG, g_state.tag, APP_TAG_CAPACITY,
                            &g_state.tag_len, IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_STORE,
                            IOLINK_OD_STORAGE_DS, APP_TAG_CAPACITY, "ApplicationSpecificTag", NULL,
                            NULL),
};

static const iolink_od_app_t k_app_od = {
    .entries = k_entries,
    .count = sizeof(k_entries) / sizeof(k_entries[0]),
};

static const iolink_stack_config_t k_stack = {
    .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
    .od_width = 1U,
    .pd_in_len = 0U,
    .pd_out_len = 0U,
};

/* 设备身份的测试副本：只有访问锁由用例改写，其余字段沿用共享身份。 */
static iolink_device_info_t g_identity;

static void reset_state(void)
{
    (void) memset(&g_state, 0, sizeof(g_state));
    g_state.u16 = 0x1111U;
    g_state.u32 = 0x01020304U;
    g_state.ro = 5U;
    g_state.ranged = 15U;
    g_validate_calls = 0U;
    g_change_calls = 0U;
    g_trigger_calls = 0U;
    g_handler_write_calls = 0U;
    g_handler_fail_calls = 0U;
    g_validate_self = NULL;
    g_change_self = NULL;
    g_trigger_self = NULL;
    g_handler_self = NULL;
    g_trigger_value_seen = 0U;
    g_trigger_len_seen = 0U;
    phase_reset();
    g_identity = *iolink_test_identity();
}

/* 真实 init：应用 trait、应用表与设备身份都可控，PHY 仍是共享 mock。 */
static int init_device(iolink_test_device_t* dev, const iolink_device_app_t* app,
                       const iolink_od_app_t* od)
{
    (void) memset(dev, 0, sizeof(*dev));
    dev->cfg.phy = &g_phy_mock;
    dev->cfg.app = (app != NULL) ? app : iolink_test_default_app();
    dev->cfg.device_info = &g_identity;
    dev->cfg.od = od;
    dev->stack = k_stack;
    dev->cfg.stack = &dev->stack;
    setup_mock_phy();
    will_return(mock_phy_init, 0);
    return iolink_device_init(&dev->ctx, &dev->cfg);
}

/* u16 线上字节的大端读取器，供断言使用。 */
static uint16_t be16(uint8_t hi, uint8_t lo)
{
    return (uint16_t) (((uint16_t) hi << 8U) | lo);
}

static int isdu_write(iolink_device_ctx_t* ctx, uint16_t index, uint8_t subindex,
                      const uint8_t* data, size_t len, uint8_t* response, size_t response_size)
{
    iolink_isdu_ctx_t* isdu = test_dll_isdu(ctx);

    assert_int_equal(isdu_send_write_request(isdu, index, subindex, data, (uint8_t) len), 1);
    iolink_isdu_process(isdu);
    return isdu_collect_response(isdu, response, response_size);
}

/* 同一设备上下文上的 ISDU 读应答，用于对照设备级读取的字节。 */
static int isdu_read(iolink_device_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* response,
                     size_t response_size)
{
    iolink_isdu_ctx_t* isdu = test_dll_isdu(ctx);

    assert_int_equal(isdu_send_read_request(isdu, index, subindex), 1);
    iolink_isdu_process(isdu);
    return isdu_collect_response(isdu, response, response_size);
}

/* -------------------------------------------------------------------------
 * 门控：初始化前后、失败重初始化、无应用 OD、空表与内建索引
 * ------------------------------------------------------------------------- */

/* 合法初始化前状态：零初始化上下文。不得触碰应用变量或钩子。 */
static void test_gates_before_init(void** state)
{
    (void) state;
    iolink_device_ctx_t bare;
    uint8_t buf[4] = {0U};
    const uint8_t wire[2] = {0x00U, 0x01U};

    reset_state();
    (void) memset(&bare, 0, sizeof(bare));
    assert_int_equal(iolink_device_od_read(&bare, APP_U16_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_device_od_write(&bare, APP_U16_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_device_od_read(TEST_NULL(const iolink_device_ctx_t*), APP_U16_IDX, 0U,
                                           buf, sizeof(buf))
                         .code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(g_state.u16, 0x1111U);
    assert_int_equal(g_validate_calls, 0U);
    assert_int_equal(g_change_calls, 0U);
}

/* 设备没有应用 OD 表：没有可访问的应用对象。每个用例一次真实 init，
 * 使 setup_mock_phy() 的期望与本次 init 一一对应。 */
static void test_gates_missing_od(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t buf[4] = {0U};
    const uint8_t wire[2] = {0x00U, 0x01U};

    reset_state();
    assert_int_equal(init_device(&dev, NULL, NULL), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_NOT_HANDLED);
    /* 没有应用表不等于没有对象字典：标准内建对象仍然可读。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, IOLINK_IDX_DEVICE_STATUS, 0U, buf, 1U).code,
                     0);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_RESULT_NOT_HANDLED);
}

/* 空表（有表对象但没有表项）：与缺失表项同样是 NOT_HANDLED。 */
static void test_gates_empty_table(void** state)
{
    (void) state;
    iolink_od_app_t empty = {0};
    iolink_test_device_t dev;
    uint8_t buf[4] = {0U};

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &empty), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_NOT_HANDLED);
}

/* 设备级读取覆盖标准内建对象；写仍只限应用值，未知索引仍是 NOT_HANDLED。 */
static void test_builtin_objects_via_device_entry(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t buf[8] = {0U};
    uint8_t response[8] = {0U};
    const uint8_t wire[2] = {0x00U, 0x01U};
    iolink_result_t result;

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* 两张表都没有的索引：仍是 NOT_HANDLED。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, 0x00F0U, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_NOT_HANDLED);

    /* 0x000C DeviceAccessLocks：设备级读取成功，字节与 ISDU 读应答一致。 */
    const int locks_len =
        isdu_read(&dev.ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, response, sizeof(response));
    assert_int_equal(locks_len, 2);
    result = iolink_device_od_read(&dev.ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 2U);
    assert_memory_equal(buf, response, 2U);

    /* 0x0002 SystemCommand 是只写对象：读请求回 0x23。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, buf, 1U).code,
                     IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);

    /* 0x0024 DeviceStatus：设备级读取成功，字节与 ISDU 读应答一致。 */
    (void) memset(response, 0, sizeof(response));
    const int status_len =
        isdu_read(&dev.ctx, IOLINK_IDX_DEVICE_STATUS, 0U, response, sizeof(response));
    assert_int_equal(status_len, 1);
    result = iolink_device_od_read(&dev.ctx, IOLINK_IDX_DEVICE_STATUS, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 1U);
    assert_memory_equal(buf, response, 1U);

    /* 写仍只限应用值：标准可写对象是服务，不经过值写入。 */
    assert_int_equal(iolink_device_od_write(&dev.ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U, wire, 1U).code,
                     IOLINK_RESULT_NOT_HANDLED);

    /* 值层在读响应格式化用例里的守卫（NULL 输出缓冲）同样适用于设备入口。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, TEST_NULL(uint8_t*), 2U).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 1U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    assert_int_equal(g_validate_calls, 0U);
    assert_int_equal(g_change_calls, 0U);
}

/* 标准内建对象的设备级读取必须与同索引的 ISDU 读应答逐字节一致：
 * 两条入口共用 isdu_builtin_read()，这条断言就是“单一实现”的锚点。 */
static void assert_builtin_parity(iolink_device_ctx_t* ctx, uint16_t index, uint8_t subindex)
{
    uint8_t isdu_buf[64] = {0U};
    uint8_t dev_buf[64] = {0U};
    const int isdu_len = isdu_read(ctx, index, subindex, isdu_buf, sizeof(isdu_buf));
    const iolink_result_t result =
        iolink_device_od_read(ctx, index, subindex, dev_buf, sizeof(dev_buf));

    assert_true(isdu_len >= 0);
    if (test_dll_isdu(ctx)->response_negative) {
        /* 否定应答由引擎的显式标志给出（不能用载荷首字节判断：合法的
         * 请求数据也可能以 0x80 开头）。设备级入口回报同一错误码。 */
        assert_true(isdu_len >= 2);
        assert_int_equal(result.code, (int16_t) isdu_buf[1]);
        assert_int_equal(result.len, 0U);
        return;
    }
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, (uint16_t) isdu_len);
    if (isdu_len > 0) {
        assert_memory_equal(dev_buf, isdu_buf, (size_t) isdu_len);
    }
}

static void test_builtin_index_parity_with_isdu(void** state)
{
    (void) state;
    iolink_test_device_t dev;

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &k_app_od), IOLINK_DEVICE_INIT_OK);

    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DIRECT_PARAMETERS_1, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DIRECT_PARAMETERS_2, 0U);
#if IOLINK_FEATURE_ACCESS_LOCKS
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U);
#endif
    /* ProfileCharacteristic 在测试身份里为 0：两条入口同样回报 0x11。 */
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PROFILE_CHARACTERISTIC, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_VENDOR_NAME, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_VENDOR_TEXT, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PRODUCT_NAME, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PRODUCT_ID, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PRODUCT_TEXT, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_SERIAL_NUMBER, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_HARDWARE_REVISION, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_FIRMWARE_REVISION, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PRODUCT_URI, 0U);
#if IOLINK_FEATURE_ERROR_COUNT
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_ERROR_COUNT, 0U);
#endif
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DEVICE_STATUS, 0U);
#if IOLINK_FEATURE_EVENTS
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DETAILED_DEVICE_STATUS, 0U);
#endif
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PROCESS_DATA_INPUT, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_PROCESS_DATA_OUTPUT, 0U);
#if IOLINK_FEATURE_ERROR_COUNT
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_ERROR_STATS, 0U);
#endif
    /* 只写对象：读请求在两条入口都是 0x23。 */
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_SYSTEM_COMMAND, 0U);

    /* 完整值放不下时显式失败，不静默截断。 */
    uint8_t small[2] = {0U};
    const iolink_result_t truncated =
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_VENDOR_NAME, 0U, small, sizeof(small));
    assert_int_equal(truncated.code, IOLINK_RESULT_INVALID);
}

#if IOLINK_FEATURE_DATA_STORAGE
/* producer 合约：报告完整长度，只写入完整条目（ISDU 按写入量发布应答）。 */
static void test_builtin_ds_list_logical_vs_written(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t buf[8] = {0U};
    size_t written = 0U;

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &k_app_od), IOLINK_DEVICE_INIT_OK);

    const od_table_row_t* row = od_table_find_row(IOLINK_IDX_DATA_STORAGE);
    assert_non_null(row);
    /* 两个 DS 成员：逻辑长度 3*2 + 2 = 8；cap=4 只放得下一个完整成员。 */
    const iolink_result_t result =
        isdu_builtin_read(test_dll_isdu(&dev.ctx), row, 5U, buf, 4U, &written);
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 8U);
    assert_int_equal(written, 3U);
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

/* 方向检查先于子索引：同一请求在两条入口上得到同一错误码。 */
static void test_builtin_error_order_matches_isdu(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t response[8] = {0U};
    uint8_t buf[4] = {0U};

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* SystemCommand 是只写对象：子索引越界也不能把 0x23 换成 0x12。 */
    assert_int_equal(
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_SYSTEM_COMMAND, 1U, buf, sizeof(buf)).code,
        IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    assert_int_equal(isdu_read(&dev.ctx, IOLINK_IDX_SYSTEM_COMMAND, 1U, response, sizeof(response)),
                     2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
}

#if IOLINK_FEATURE_DATA_STORAGE
/* DS 读取按逻辑长度报告：缓冲放不下时设备级入口显式失败，不把截断值当成功。 */
static void test_builtin_ds_read_reports_full_length(void** state)
{
    (void) state;
    iolink_test_device_t dev;
    uint8_t small[4] = {0U};

    reset_state();
    assert_int_equal(init_device(&dev, NULL, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* sub5 = Index_List（至少一个成员 + 终止标记），sub0 = 12 字节固定字段 + 列表。 */
    assert_int_equal(
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_DATA_STORAGE, 5U, small, sizeof(small)).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_DATA_STORAGE, 0U, small, sizeof(small)).code,
        IOLINK_RESULT_INVALID);
    /* cap=12 恰好放下 sub0 的固定字段而不含列表：旧实现把它当作完整记录返回
       成功，这条断言锁住的就是那次静默截断。 */
    uint8_t fixed_only[12] = {0U};
    assert_int_equal(
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_DATA_STORAGE, 0U, fixed_only, sizeof(fixed_only))
            .code,
        IOLINK_RESULT_INVALID);

    /* 容量足够时与 ISDU 应答逐字节一致（含 Index_List 成员）。 */
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DATA_STORAGE, 0U);
    assert_builtin_parity(&dev.ctx, IOLINK_IDX_DATA_STORAGE, 5U);

    /* 主站块下载期间：ISDU 读被 0x22 拒绝，本地读取是应用侧访问，不受该门控。 */
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);
    const iolink_ds_state_t saved_state = ds->state;
    ds->state = IOLINK_DS_STATE_DOWNLOADING;
    uint8_t response[8] = {0U};
    assert_int_equal(isdu_read(&dev.ctx, IOLINK_IDX_VENDOR_NAME, 0U, response, sizeof(response)),
                     2);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);
    uint8_t buf[16] = {0U};
    const iolink_result_t local =
        iolink_device_od_read(&dev.ctx, IOLINK_IDX_VENDOR_NAME, 0U, buf, sizeof(buf));
    assert_int_equal(local.code, 0);
    assert_int_equal(local.len, (uint16_t) strlen("iolinki"));
    assert_memory_equal(buf, "iolinki", local.len);
    ds->state = saved_state;
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

static int failing_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return -1;
}

static void test_failed_reinit_revokes_binding(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_phy_api_t failing_phy;
    iolink_test_device_t dev;
    uint8_t buf[2] = {0U};
    const uint8_t wire[2] = {0x22U, 0x33U};

    reset_state();
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf)).len, 2U);

    /* 同一个上下文上重初始化失败：绑定撤销，不能继续访问旧表/旧实例。 */
    failing_phy = g_phy_mock;
    failing_phy.init = failing_phy_init;
    dev.cfg.phy = &failing_phy;
    assert_int_equal(iolink_device_init(&dev.ctx, &dev.cfg), IOLINK_DEVICE_INIT_ERR_PHY);

    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire, sizeof(wire)).code,
                     IOLINK_RESULT_INVALID);
    assert_int_equal(g_state.u16, 0x1111U);
    assert_int_equal(g_change_calls, 0U);
}

/* -------------------------------------------------------------------------
 * 标量：大端字节、精确线长、容量、长度与范围
 * ------------------------------------------------------------------------- */

static void test_scalar_be_and_length_errors(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    uint8_t buf[8] = {0U};
    uint8_t narrow[4] = {0U};
    iolink_result_t result;

    reset_state();
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* U16 默认值按大端输出，长度为 codec 的精确线长。 */
    result = iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 2U);
    assert_int_equal(buf[0], 0x11U);
    assert_int_equal(buf[1], 0x11U);

    /* U32 同样大端，4 字节。 */
    result = iolink_device_od_read(&dev.ctx, APP_U32_IDX, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 4U);
    assert_int_equal(buf[0], 0x01U);
    assert_int_equal(buf[1], 0x02U);
    assert_int_equal(buf[2], 0x03U);
    assert_int_equal(buf[3], 0x04U);

    /* 写：线上两字节 -> 原生值，成功返回长度为 0（不是请求长度）。 */
    const uint8_t wire[2] = {0xABU, 0xCDU};
    result = iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire, sizeof(wire));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 0U);
    assert_int_equal(g_state.u16, be16(0xABU, 0xCDU));
    assert_int_equal(g_validate_calls, 1U);
    assert_int_equal(g_change_calls, 1U);

    const uint8_t wire32[4] = {0xDEU, 0xADU, 0xBEU, 0xEFU};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U32_IDX, 0U, wire32, sizeof(wire32)).code,
                     0);
    assert_int_equal(g_state.u32, 0xDEADBEEFU);

    /* 输出容量小于线长 / 输出指针缺失：显式失败，不写超容量。独立哨兵缓冲
     * 证明库没有先复制一部分再报错。 */
    (void) memset(narrow, 0xA5, sizeof(narrow));
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, narrow, 1U).code,
                     IOLINK_RESULT_INVALID);
    for (size_t i = 0U; i < sizeof(narrow); i++) {
        assert_int_equal(narrow[i], 0xA5U);
    }
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, TEST_NULL(uint8_t*), 2U).code,
                     IOLINK_RESULT_INVALID);

    /* 线长不足 / 超长：各自的 ISDU 错误码，且不更新值、不通知。 */
    g_validate_calls = 0U;
    g_change_calls = 0U;
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire, 1U).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire32, 3U).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(g_state.u16, 0xABCDU);
    assert_int_equal(g_validate_calls, 0U);
    assert_int_equal(g_change_calls, 0U);

    /* 范围：低于下限/高于上限都拒绝；边界值接受。 */
    const uint8_t low[2] = {0x00U, 0x05U};
    const uint8_t high[2] = {0x00U, 0x15U};
    const uint8_t bound[2] = {0x00U, 0x14U};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RANGED_IDX, 0U, low, 2U).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RANGED_IDX, 0U, high, 2U).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(g_state.ranged, 15U);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RANGED_IDX, 0U, bound, 2U).code, 0);
    assert_int_equal(g_state.ranged, 20U);

    /* 子索引：表项只声明 sub0，请求 sub1 得 0x12。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 1U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 1U, wire, 2U).code,
                     IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
}

/* -------------------------------------------------------------------------
 * BOOL 与字节串：值域、协议上限、真实容量与应用标签
 * ------------------------------------------------------------------------- */

static void test_bool_and_bytes_bounds(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    uint8_t buf[APP_BYTES_CAPACITY] = {0U};
    iolink_result_t result;

    reset_state();
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* BOOL：一个八位组，值域 0/1。2 越界且不落值。 */
    result = iolink_device_od_read(&dev.ctx, APP_BOOL_IDX, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 1U);
    assert_int_equal(buf[0], 0U);

    const uint8_t bad_bool = 2U;
    const uint8_t good_bool = 1U;
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_BOOL_IDX, 0U, &bad_bool, 1U).code,
                     IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    assert_int_equal(g_state.bool_value, 0U);
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_BOOL_IDX, 0U, &good_bool, 1U).code, 0);
    assert_int_equal(g_state.bool_value, 1U);

    /* 字节串：协议上限 4、真实容量 8。边界 = 4 接受，5 拒绝且内容不变。 */
    const uint8_t four[4] = {'A', 'B', 'C', 'D'};
    const uint8_t five[5] = {'V', 'W', 'X', 'Y', 'Z'};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_BYTES_IDX, 0U, four, sizeof(four)).code,
                     0);
    assert_int_equal(g_state.bytes_len, 4U);
    assert_memory_equal(g_state.bytes, four, sizeof(four));
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_BYTES_IDX, 0U, five, sizeof(five)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    assert_int_equal(g_state.bytes_len, 4U);
    assert_memory_equal(g_state.bytes, four, sizeof(four));

    /* 读：完整返回当前长度；输出容量不足时拒绝而不是截断。 */
    result = iolink_device_od_read(&dev.ctx, APP_BYTES_IDX, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 4U);
    assert_memory_equal(buf, four, sizeof(four));
    uint8_t tight[3];
    (void) memset(tight, 0x6D, sizeof(tight));
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_BYTES_IDX, 0U, tight, sizeof(tight)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    for (size_t i = 0U; i < sizeof(tight); i++) {
        assert_int_equal(tight[i], 0x6DU);
    }

    /* 零长度写：data 在接口上可为 NULL，长度 0 的合法空串成功且长度为 0。 */
    result = iolink_device_od_write(&dev.ctx, APP_BYTES_IDX, 0U, TEST_NULL(const uint8_t*), 0U);
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 0U);
    assert_int_equal(g_state.bytes_len, 0U);

    /* 同一个 NULL 配非零长度是调用方误用：显式 INVALID，且不改当前长度。 */
    g_state.bytes_len = 3U;
    assert_int_equal(
        iolink_device_od_write(&dev.ctx, APP_BYTES_IDX, 0U, TEST_NULL(const uint8_t*), 1U).code,
        IOLINK_RESULT_INVALID);
    assert_int_equal(g_state.bytes_len, 3U);
    g_state.bytes_len = 0U;

    /* 当前长度超出真实容量：显式失败，不回到协议的 block_len 截断。 */
    g_state.bytes_len = APP_BYTES_CAPACITY + 1U;
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_BYTES_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    g_state.bytes_len = 0U;

    /* 应用标签是应用拥有的表项：设备入口按应用表解析，不落到内建表。 */
    const uint8_t tag[3] = {'T', 'A', 'G'};
    result = iolink_device_od_write(&dev.ctx, IOLINK_IDX_APPLICATION_TAG, 0U, tag, sizeof(tag));
    assert_int_equal(result.code, 0);
    assert_int_equal(g_state.tag_len, 3U);
    result = iolink_device_od_read(&dev.ctx, IOLINK_IDX_APPLICATION_TAG, 0U, buf, sizeof(buf));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 3U);
    assert_memory_equal(buf, tag, sizeof(tag));
}

/* -------------------------------------------------------------------------
 * 方向与写语义：RO/WO、validate、后端失败、HANDLER 与 TRIGGER
 * ------------------------------------------------------------------------- */

static void test_direction_validate_and_notifications(void** state)
{
    (void) state;
    static int sentinel;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    uint8_t buf[4] = {0U};

    reset_state();
    app.self = (iolink_app_t * IOLINK_NULLABLE) & sentinel;
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* RO 写：拒绝码 0x23，值不变，也不产生通知。 */
    const uint8_t one[2] = {0x00U, 0x09U};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_RO_IDX, 0U, one, 2U).code,
                     IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(g_state.ro, 5U);
    assert_int_equal(g_change_calls, 0U);

    /* WO 读：拒绝码 0x23，不调用任何读后端与钩子。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_WO_IDX, 0U, buf, sizeof(buf)).code,
                     IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    assert_int_equal(g_change_calls, 0U);

    /* WO 写成功，钩子收到同一个应用实例单元。 */
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_WO_IDX, 0U, one, 2U).code, 0);
    assert_int_equal(g_state.wo, 9U);
    assert_int_equal(g_change_calls, 1U);
    assert_ptr_equal(g_change_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);

    /* validate 拒绝：值不变、无后端动作、无 on_change；阶段日志停在
     * validate，说明拒绝发生在落值与通知之前。 */
    phase_reset();
    g_validate_calls = 0U;
    g_change_calls = 0U;
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_REJECT_IDX, 0U, one, 2U).code,
                     IOLINK_ISDU_ERROR_PARAM_SET_INVALID);
    assert_int_equal(g_validate_calls, 1U);
    assert_int_equal(g_state.rejected, 0U);
    assert_int_equal(g_change_calls, 0U);
    assert_int_equal(g_phase_log_len, 1U);
    assert_int_equal(g_phase_log[0], PHASE_VALIDATE);

    /* 后端失败：错误原样上送；失败表项同样挂了 on_change，因此"通知零次"
     * 是真实断言而不是空指针空检查。阶段日志只有一次后端写。 */
    phase_reset();
    g_change_calls = 0U;
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_HANDLER_FAIL_IDX, 0U, one, 2U).code,
                     HANDLER_WRITE_FAILURE);
    assert_int_equal(g_handler_fail_calls, 1U);
    assert_int_equal(g_change_calls, 0U);
    assert_int_equal(g_phase_log_len, 1U);
    assert_int_equal(g_phase_log[0], PHASE_BACKEND_WRITE);

    /* HANDLER 成功写：阶段顺序 validate -> 后端写完 -> on_change。validate
     * 快照到旧值，on_change 快照到新值，且通知时后端调用已完成一次。 */
    phase_reset();
    g_validate_calls = 0U;
    g_change_calls = 0U;
    const uint8_t handler_wire[2] = {0x55U, 0xAAU};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_HANDLER_IDX, 0U, handler_wire, 2U).code,
                     0);
    assert_int_equal(g_handler_write_calls, 1U);
    assert_ptr_equal(g_handler_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_int_equal(g_state.handler_value, 0x55AAU);
    assert_int_equal(g_validate_calls, 1U);
    assert_int_equal(g_change_calls, 1U);
    assert_int_equal(g_phase_log_len, 3U);
    assert_int_equal(g_phase_log[0], PHASE_VALIDATE);
    assert_int_equal(g_phase_log[1], PHASE_BACKEND_WRITE);
    assert_int_equal(g_phase_log[2], PHASE_CHANGE);
    assert_int_equal(g_validate_handler_seen, 0U);
    assert_int_equal(g_change_handler_seen, 0x55AAU);
    assert_int_equal(g_change_handler_write_calls_seen, 1U);

    /* HANDLER 读经表项回调，长度与 codec 一致。 */
    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_HANDLER_IDX, 0U, buf, sizeof(buf)).len,
                     2U);
    assert_int_equal(be16(buf[0], buf[1]), 0x55AAU);

    /* 成功 STORAGE 写：同样的顺序，只是后端换成存储落值。 */
    phase_reset();
    g_validate_calls = 0U;
    g_change_calls = 0U;
    const uint8_t validated[2] = {0x00U, 0x2AU};
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, validated, 2U).code, 0);
    assert_int_equal(g_validate_calls, 1U);
    assert_int_equal(g_change_calls, 1U);
    assert_ptr_equal(g_validate_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_int_equal(g_state.u16, 0x002AU);
    assert_int_equal(g_phase_log_len, 2U);
    assert_int_equal(g_phase_log[0], PHASE_VALIDATE);
    assert_int_equal(g_phase_log[1], PHASE_CHANGE);
    assert_int_equal(g_validate_u16_seen, 0x1111U);
    assert_int_equal(g_change_u16_seen, 0x002AU);
}

static void test_trigger_runs_action_once_without_storing(void** state)
{
    (void) state;
    static int sentinel;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;

    reset_state();
    app.self = (iolink_app_t * IOLINK_NULLABLE) & sentinel;
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* TRIGGER：恰好一次动作，收到请求字节，值不保存。 */
    const uint8_t wire[2] = {0x00U, 0x01U};
    const iolink_result_t result =
        iolink_device_od_write(&dev.ctx, APP_TRIGGER_IDX, 0U, wire, sizeof(wire));
    assert_int_equal(result.code, 0);
    assert_int_equal(result.len, 0U);
    assert_int_equal(g_trigger_calls, 1U);
    assert_int_equal(g_trigger_len_seen, 2U);
    assert_int_equal(g_trigger_value_seen, 1U);
    assert_ptr_equal(g_trigger_self, (iolink_app_t * IOLINK_NULLABLE) & sentinel);
    assert_int_equal(g_state.trigger_value, 0U);
    /* TRIGGER 不落值，因此没有第二份存储状态可读。 */
    assert_int_equal(g_change_calls, 0U);

    /* 再次触发仍是一次一份，不累积。 */
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_TRIGGER_IDX, 0U, wire, sizeof(wire)).code,
                     0);
    assert_int_equal(g_trigger_calls, 2U);
    assert_int_equal(g_state.trigger_value, 0U);
}

/* 声明允许的无实例值：目标为 NULL，回调原样收到 NULL。 */
static void test_null_instance_is_passed_through(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    uint8_t buf[2] = {0U};
    const uint8_t wire[2] = {0x00U, 0x07U};

    reset_state();
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    assert_int_equal(iolink_device_od_read(&dev.ctx, APP_U16_IDX, 0U, buf, sizeof(buf)).len, 2U);
    g_validate_calls = 0U;
    g_change_calls = 0U;
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_U16_IDX, 0U, wire, sizeof(wire)).code, 0);
    assert_int_equal(g_validate_calls, 1U);
    assert_int_equal(g_change_calls, 1U);
    assert_null(g_validate_self);
    assert_null(g_change_self);

    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_HANDLER_IDX, 0U, wire, sizeof(wire)).code,
                     0);
    assert_null(g_handler_self);
    assert_int_equal(g_state.handler_value, 7U);
}

/* -------------------------------------------------------------------------
 * 主站 Parameter 锁与 DS 下载态：本地写直接更新当前值
 * ------------------------------------------------------------------------- */

static void test_local_write_ignores_master_lock(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    uint8_t response[4] = {0U};
    const uint8_t wire[2] = {0x00U, 0x0BU};

    reset_state();
    g_identity.access_locks = IOLINK_LOCK_PARAM;
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);

    /* 同一 LOCK_PARAM 表项：ISDU 写被锁拒绝（0x23），线上值不变。 */
    assert_int_equal(
        isdu_write(&dev.ctx, APP_LOCKED_IDX, 0U, wire, sizeof(wire), response, sizeof(response)),
        2);
    assert_int_equal(response[0], 0x80U);
    assert_int_equal(response[1], IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    assert_int_equal(g_state.locked, 0U);

    /* 本地入口不因主站锁被拒：直接更新当前应用值。 */
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_LOCKED_IDX, 0U, wire, sizeof(wire)).code,
                     0);
    assert_int_equal(g_state.locked, 0x000BU);
}

static void test_local_write_bypasses_ds_staging(void** state)
{
    (void) state;
    static iolink_device_app_t app = {.self = NULL, .time_us = iolink_test_time_us};
    iolink_test_device_t dev;
    iolink_ds_ctx_t* ds;
    size_t image_len_before;
    const uint8_t wire[2] = {0x12U, 0x34U};

    reset_state();
    assert_int_equal(init_device(&dev, &app, &k_app_od), IOLINK_DEVICE_INIT_OK);
    ds = iolink_device_get_ds_ctx(&dev.ctx);
    assert_non_null(ds);

    /* 进入主站块下载：DS 参数经 ISDU 写会被暂存而不是生效。 */
    assert_int_equal(iolink_ds_handle_param_command(ds, IOLINK_CMD_PARAM_DOWNLOAD_START, 0U), 0);
    assert_true(iolink_ds_downloading(ds));
    image_len_before = ds->image_len;

    /* 本地写：当前值立即生效，暂存镜像不增长，也不额外置上传请求。 */
    assert_int_equal(iolink_device_od_write(&dev.ctx, APP_DS_IDX, 0U, wire, sizeof(wire)).code, 0);
    assert_int_equal(g_state.ds_value, 0x1234U);
    assert_int_equal(ds->image_len, image_len_before);
    assert_false(ds->ds_upload_flag);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_gates_before_init),
        cmocka_unit_test(test_gates_missing_od),
        cmocka_unit_test(test_gates_empty_table),
        cmocka_unit_test(test_builtin_objects_via_device_entry),
        cmocka_unit_test(test_builtin_index_parity_with_isdu),
        cmocka_unit_test(test_builtin_error_order_matches_isdu),
#if IOLINK_FEATURE_DATA_STORAGE
        cmocka_unit_test(test_builtin_ds_read_reports_full_length),
        cmocka_unit_test(test_builtin_ds_list_logical_vs_written),
#endif
        cmocka_unit_test(test_failed_reinit_revokes_binding),
        cmocka_unit_test(test_scalar_be_and_length_errors),
        cmocka_unit_test(test_bool_and_bytes_bounds),
        cmocka_unit_test(test_direction_validate_and_notifications),
        cmocka_unit_test(test_trigger_runs_action_once_without_storing),
        cmocka_unit_test(test_null_instance_is_passed_through),
        cmocka_unit_test(test_local_write_ignores_master_lock),
        cmocka_unit_test(test_local_write_bypasses_ds_staging),
    };

    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
