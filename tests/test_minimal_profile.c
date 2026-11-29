/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Copyright (C) 2026 Andrii Shylenko
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_minimal_profile.c
 * @brief 最小裁剪档的线上契约。
 *
 * 七个结构开关全部为 0、`IOLINK_CONCURRENCY=SINGLE`、缓冲取最小值时，完整
 * 套件无法运行（它断言这些子系统存在），但主站仍应看到一个完整设备：
 * 初始化成功、能从 STARTUP 走到 OPERATE、应用 OD 可读写、PD 双向交换，而
 * 被编译删除的对象必须以规范应答拒绝，而不是静默成功或返回任意值。
 *
 * 本文件由 `iolink_minimal_profile_fixture` 构建（见
 * `tests/CMakeLists.txt`）。文件顶部的 `#if` 断言夹具确实按最小档编译：
 * 漏传任一开关都会 `#error`，而不是在一个全量档上"通过"。
 *
 * PHY 是文件内自包含的 BYTE 模式 mock（`test_helpers.c` 无法在本档编译：
 * 它的标签表用 `IOLINK_OD_ACCESS_RW_LOCKED` 与 `IOLINK_OD_STORAGE_DS`，
 * 0 档按设计拒绝这两种表项）。
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <cmocka.h>

#include "crc_oracle.h"
#include "dll_access.h"
#include "iolinki/device.h"
#include "iolinki/dll.h"
#include "iolinki/iolink.h"
#include "iolinki/isdu.h"
#include "iolinki/od.h"
#include "iolinki/phy.h"
#include "iolinki/protocol.h"

/* --- 编译配置自检 -------------------------------------------------------
 *
 * 这些断言是夹具的一部分：它们让"最小档测试"在配置漂移时直接编译失败。
 */

#if IOLINK_FEATURE_DATA_STORAGE || IOLINK_FEATURE_EVENTS || IOLINK_FEATURE_VALIDATE ||    \
    IOLINK_FEATURE_SYSTEM_COMMAND || IOLINK_FEATURE_SIO || IOLINK_FEATURE_ACCESS_LOCKS || \
    IOLINK_FEATURE_ERROR_COUNT
#error "test_minimal_profile.c requires every IOLINK_FEATURE_* switch at 0"
#endif

#if IOLINK_CONCURRENCY != IOLINK_CONCURRENCY_SINGLE
#error "test_minimal_profile.c requires IOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE"
#endif

#if (IOLINK_ISDU_BUFFER_SIZE != 64) || (IOLINK_PD_IN_MAX_SIZE != 8) || \
    (IOLINK_PD_OUT_MAX_SIZE != 8) || (IOLINK_MBX_SLOTS != 2) || (IOLINK_REPLY_PLAN_SLOTS != 40)
#error "test_minimal_profile.c requires the minimal capacities 64/8/8/2/40"
#endif

#if (IOLINK_ISR_RX_MODE != IOLINK_ISR_RX_BYTE) || (IOLINK_ISR_TX_MODE != IOLINK_ISR_TX_BYTE)
#error "test_minimal_profile.c implements the BYTE PHY contract only"
#endif

/* --- 自包含的 BYTE 模式 PHY mock --------------------------------------- */

#define MIN_RXQ_CAP 32U
#define MIN_TX_CAP 32U

static struct
{
    uint8_t rx[MIN_RXQ_CAP];
    size_t rx_head;
    size_t rx_tail;
    size_t chk_pending;
    uint8_t tx[MIN_TX_CAP];
    size_t tx_len;
    bool tx_active;
    size_t tx_delivered;
    size_t tx_asserted;
} g_phy;

static int min_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void min_phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static int min_phy_detect_wakeup(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void min_phy_set_cq_line(iolink_app_t* IOLINK_NULLABLE self, uint8_t state)
{
    (void) self;
    (void) state;
}

static int min_phy_rx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data, uint8_t* status)
{
    (void) self;
    if (g_phy.rx_tail != g_phy.rx_head) {
        *data = g_phy.rx[g_phy.rx_tail++];
        *status = IOLINK_PHY_STATUS_DATA_READY;
        return 1;
    }
    if (g_phy.chk_pending != 0U) {
        g_phy.chk_pending--;
        *status = IOLINK_PHY_STATUS_CHK;
        return 0;
    }
    *status = 0U;
    return 0;
}

static int min_phy_tx_octet(iolink_app_t* IOLINK_NULLABLE self, uint8_t data)
{
    (void) self;
    if (!g_phy.tx_active) {
        g_phy.tx_len = 0U; /* 新应答的开始 */
        g_phy.tx_active = true;
    }
    if (g_phy.tx_len < MIN_TX_CAP) {
        g_phy.tx[g_phy.tx_len++] = data;
    }
    return 0;
}

static void min_phy_tx_done(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    if (!g_phy.tx_active) {
        return; /* CHK 路径复位，并非应答 */
    }
    g_phy.tx_active = false;
    g_phy.tx_delivered++;
}

static uint8_t min_phy_int_active(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    const bool rx_pending = (g_phy.rx_tail != g_phy.rx_head) || (g_phy.chk_pending != 0U);
    return (rx_pending || g_phy.tx_active) ? 1U : 0U;
}

/* 刻意不提供 request_service()：SINGLE 档没有数据 ISR，主上下文是唯一
 * 发送者（dll_send() 自己驱动 TX 钩子）。这条路径正是该档的契约。 */
static const iolink_phy_api_t g_phy_api = {
    .init = min_phy_init,
    .set_mode = min_phy_set_mode,
    .detect_wakeup = min_phy_detect_wakeup,
    .set_cq_line = min_phy_set_cq_line,
    .rx_octet = min_phy_rx_octet,
    .tx_octet = min_phy_tx_octet,
    .tx_done = min_phy_tx_done,
    .int_active = min_phy_int_active,
};

/* --- 设备夹具 ----------------------------------------------------------- */

static iolink_device_ctx_t g_dev;
static iolink_device_config_t g_config;
static uint64_t g_clock_us = 1000000U;

static uint64_t min_clock_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return g_clock_us;
}

static const iolink_device_app_t g_app = {.self = NULL, .time_us = min_clock_us};

static const iolink_device_info_t g_identity = {
    .vendor_id = 1U,
    .device_id = 2U,
    .min_cycle_time = 10U,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

/* 应用 OD：1 个标量 + 1 个字节串。两表项都不带锁位、不属于 DS——0 档
 * 对这两种属性都会在编译期拒绝。 */
#define TEST_SCALAR_INDEX 0x0060U
#define TEST_STRING_INDEX 0x0061U
#define TEST_STRING_CAPACITY 8U

static uint16_t g_scalar;
static uint8_t g_string[TEST_STRING_CAPACITY];
static uint8_t g_string_len;

static const iolink_od_entry_t g_app_entries[] = {
    IOLINK_OD_STORAGE_SCALAR(TEST_SCALAR_INDEX, &g_scalar, IOLINK_OD_ACCESS_RW,
                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFFFU, 0U,
                             "MinimalScalar", NULL, NULL),
    IOLINK_OD_STORAGE_BYTES(TEST_STRING_INDEX, g_string, sizeof(g_string), &g_string_len,
                            IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,
                            IOLINK_OD_STORAGE_VOLATILE, TEST_STRING_CAPACITY, "MinimalString", NULL,
                            NULL),
};

static const iolink_od_app_t g_app_od = {
    .entries = g_app_entries,
    .count = sizeof(g_app_entries) / sizeof(g_app_entries[0]),
    .reset = NULL,
};

/** @brief 用给定栈配置重新初始化设备；PHY mock 与时钟一并复位。 */
static int init_device(iolink_stack_config_t* stack, const iolink_od_app_t* IOLINK_NULLABLE od)
{
    (void) memset(&g_phy, 0, sizeof(g_phy));
    (void) memset(&g_config, 0, sizeof(g_config));
    g_clock_us = 1000000U;

    g_config.phy = &g_phy_api;
    g_config.stack = stack;
    g_config.app = &g_app;
    g_config.device_info = &g_identity;
    g_config.od = od;

    return iolink_device_init(&g_dev, &g_config);
}

/**
 * @brief 最小容量下应答计划表仍必须完整发布。
 *
 * 本档把 `IOLINK_REPLY_PLAN_SLOTS` 压到本文件两种 M-sequence 布局的结构
 * 下限 40：每种布局都要发布 10 条计划，四个状态切片各一份。Type-0 下
 * ESTAB_COM 与 OPERATE 内容相同，但计划表仍按切片各计 10 条（两切片共享
 * 同一偏移只是发布侧的复用一个实现细节，容量按四份计算）；Type-1/2 下首帧
 * 与循环帧的计划集不同，四个切片确实各 10 条。因此统一下限是 40，
 * 单一 Type-0 配置的实测下限是 30。
 *
 * 槽位不足时多余计划被丢弃并计入 `reply_plan_overflows`，对应切片变空，
 * 该状态下的请求按"计划未命中"被静默丢弃——设备会永远离不开 PREOPERATE
 * （实测 8 槽：溢出 22 条、PREOPERATE/ESTAB_COM/OPERATE 切片全空）。
 * 这条断言把容量与可观测行为钉在一起，而不是让主站超时。
 */
static void assert_plan_table_complete(void)
{
    iolink_dll_stats_t stats;

    iolink_dll_get_stats(test_dll(&g_dev), &stats);
    assert_int_equal(stats.reply_plan_overflows, 0U);
    for (size_t slot = 0U; slot < (size_t) IOLINK_PLAN_SLOT_COUNT; slot++) {
        assert_true(test_reply_plan_cnt(test_dll(&g_dev), (uint8_t) slot) > 0U);
    }
}

/* --- 传输驱动 ----------------------------------------------------------- */

/** @brief 把一个请求帧送进 RX 队列，并以 CHK 标记其结束。 */
static void feed(const uint8_t* octets, size_t len)
{
    for (size_t i = 0U; i < len; i++) {
        assert_true(g_phy.rx_head < MIN_RXQ_CAP);
        g_phy.rx[g_phy.rx_head++] = octets[i];
    }
    g_phy.chk_pending++;
}

/** @brief 驱动两个泵：ISR 完成组帧与发送，主泵运行协议。 */
static void io_cycle(void)
{
    (void) iolink_device_process_isr(&g_dev);
    while (test_isr_tx_active(test_dll(&g_dev)) != 0U) {
        (void) iolink_device_process_isr(&g_dev);
    }
    /* BYTE 传输按长度完成帧后仍留一个 CHK 标记：丢弃它，否则下一帧的
     * 起始会与上一帧的块边界混淆。 */
    g_phy.rx_head = 0U;
    g_phy.rx_tail = 0U;
    g_phy.chk_pending = 0U;

    (void) iolink_device_process(&g_dev);
    while ((test_isr_tx_pending(test_dll(&g_dev)) != 0U) ||
           (test_isr_tx_active(test_dll(&g_dev)) != 0U)) {
        (void) iolink_device_process_isr(&g_dev);
    }
}

/** @brief 断言上一次 io_cycle() 恰好交付一帧，且长度为 @p len。 */
static void assert_tx_len(size_t len)
{
    assert_int_equal(g_phy.tx_delivered - g_phy.tx_asserted, 1U);
    assert_int_equal(g_phy.tx_len, len);
    g_phy.tx_asserted = g_phy.tx_delivered;
}

/** @brief 断言上一次 io_cycle() 交付的帧逐字节等于 @p expected。 */
static void assert_tx_frame(const uint8_t* expected, size_t len)
{
    assert_int_equal(g_phy.tx_delivered - g_phy.tx_asserted, 1U);
    assert_int_equal(g_phy.tx_len, len);
    assert_memory_equal(g_phy.tx, expected, len);
    g_phy.tx_asserted = g_phy.tx_delivered;
}

/** @brief Type-0 帧：第二字节补上类型位与校验和。 */
static void build_type0(uint8_t frame[3], uint8_t mc, uint8_t od)
{
    frame[0] = mc;
    frame[1] = IOLINK_MSEQ_TYPE_0; /* CKT：位 0-5 必须已清零 */
    frame[2] = od;
    frame[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(frame, 3U));
}

/* --- ISDU 请求/应答（V1.1.5 交织格式） ---------------------------------- */

static uint8_t chkpdu(const uint8_t* octets, size_t len)
{
    uint8_t c = 0U;
    for (size_t i = 0U; i < len; i++) {
        c = (uint8_t) (c ^ octets[i]);
    }
    return c;
}

static int collect_response(iolink_isdu_ctx_t* ctx, uint8_t* out, size_t capacity)
{
    int n = 0;
    uint8_t byte = 0U;

    while (((size_t) n < capacity) && (iolink_isdu_get_response_byte(ctx, &byte) == 1)) {
        out[n++] = byte;
    }
    return n;
}

/** @brief 读一个对象，返回应答字节数（2 字节即否定应答）。 */
static int isdu_read(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* out,
                     size_t capacity)
{
    uint8_t request[6];
    size_t n = 0U;

    if (index > 0xFFU) {
        request[n++] = 0xB5U; /* I-Service 0xB，Length 0x5 */
        request[n++] = (uint8_t) (index >> 8U);
        request[n++] = (uint8_t) (index & 0xFFU);
        request[n++] = subindex;
    }
    else if (subindex != 0U) {
        request[n++] = 0xA4U; /* I-Service 0xA，Length 0x4 */
        request[n++] = (uint8_t) index;
        request[n++] = subindex;
    }
    else {
        request[n++] = 0x93U; /* I-Service 0x9，Length 0x3 */
        request[n++] = (uint8_t) index;
    }

    request[n] = 0U;
    request[n] = chkpdu(request, n + 1U);
    n++;

    iolink_isdu_od_write(ctx, IOLINK_FLOWCTRL_START, request, (uint8_t) n);
    iolink_isdu_process(ctx);
    return collect_response(ctx, out, capacity);
}

/** @brief 写一个对象，返回应答字节数（0 = 肯定应答）。 */
static int isdu_write(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, const uint8_t* data,
                      uint8_t data_len, uint8_t* out, size_t capacity)
{
    uint8_t request[IOLINK_ISDU_BUFFER_SIZE];
    size_t n = 0U;
    size_t base_total;
    uint8_t base;

    if (index > 0xFFU) {
        base = 0x30U;
        base_total = (size_t) data_len + 1U + 2U + 1U + 1U;
    }
    else if (subindex != 0U) {
        base = 0x20U;
        base_total = (size_t) data_len + 1U + 1U + 1U + 1U;
    }
    else {
        base = 0x10U;
        base_total = (size_t) data_len + 1U + 1U + 1U;
    }

    /* 长度 nibble 只有 4 位：更长的请求用 ExtLength 八位组。 */
    const bool ext = (base_total > 15U);
    const size_t total = ext ? (base_total + 1U) : base_total;
    request[n++] = (uint8_t) (base | (ext ? 0x01U : (uint8_t) total));
    if (ext) {
        request[n++] = (uint8_t) total;
    }
    if (index > 0xFFU) {
        request[n++] = (uint8_t) (index >> 8U);
        request[n++] = (uint8_t) (index & 0xFFU);
        request[n++] = subindex;
    }
    else {
        request[n++] = (uint8_t) index;
        if (subindex != 0U) {
            request[n++] = subindex;
        }
    }
    for (uint8_t i = 0U; i < data_len; i++) {
        request[n++] = data[i];
    }
    request[total - 1U] = 0U;
    request[total - 1U] = chkpdu(request, total);

    iolink_isdu_od_write(ctx, IOLINK_FLOWCTRL_START, request, (uint8_t) total);
    iolink_isdu_process(ctx);
    return collect_response(ctx, out, capacity);
}

/* --- 状态机 ------------------------------------------------------------- */

/** @brief STARTUP -> PREOPERATE -> ESTAB_COM -> OPERATE（SIO=0 档没有唤醒）。 */
static void drive_to_operate(void)
{
    /* T1：Type-0 页读，应答 DPP1 字节 + CKS。 */
    uint8_t probe[2] = {(uint8_t) (IOLINK_MC_CHANNEL_PAGE | IOLINK_MC_RW_MASK | 0x02U), 0x00U};
    probe[1] = (uint8_t) (IOLINK_MSEQ_TYPE_0 | test_expected_checksum6(probe, sizeof(probe)));
    feed(probe, sizeof(probe));
    io_cycle();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_PREOPERATE);
    assert_tx_len(2);

    /* 0x99 DeviceOperate 页写地址 0：仅 CKS。 */
    uint8_t operate[3];
    build_type0(operate, IOLINK_MC_CHANNEL_PAGE, IOLINK_CMD_DEVICE_OPERATE);
    feed(operate, sizeof(operate));
    io_cycle();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_ESTAB_COM);
    assert_tx_len(1);
}

/* --- 用例 --------------------------------------------------------------- */

/** @brief 七开关全 0 的构建仍须通过设备初始化（VALIDATE=0 时不做 OD 自检）。 */
static void test_device_init_succeeds(void** state)
{
    (void) state;
    iolink_stack_config_t stack = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1U, .min_cycle_time = 10U};

    assert_int_equal(init_device(&stack, &g_app_od), 0);
    assert_plan_table_complete();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_STARTUP);
    /* SIO=0：链路从 SDCI 开始，公共 API 仍可用。 */
    assert_int_equal(iolink_device_get_phy_mode(&g_dev), IOLINK_PHY_MODE_SDCI);
}

/** @brief STARTUP -> OPERATE 全程 SDCI；没有 SIO 回退路径。 */
static void test_state_machine_reaches_operate_in_sdci(void** state)
{
    (void) state;
    iolink_stack_config_t stack = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1U, .min_cycle_time = 10U};

    assert_int_equal(init_device(&stack, NULL), 0);
    assert_plan_table_complete();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_STARTUP);
    assert_int_equal(iolink_device_get_phy_mode(&g_dev), IOLINK_PHY_MODE_SDCI);

    drive_to_operate();

    /* ESTAB_COM -> OPERATE：该类型下的第一个周期帧。 */
    uint8_t cycle[3];
    build_type0(cycle, (uint8_t) (IOLINK_MC_CHANNEL_PAGE | 0x0AU), 0x00U);
    feed(cycle, sizeof(cycle));
    io_cycle();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_OPERATE);
    assert_tx_len(1);

    /* 没有 SIO 进入路径：链路留在 SDCI，即使超过原 T_FBD 上限。 */
    g_clock_us += (uint64_t) (IOLINK_T_FBD_MAX_MS + 100U) * 1000U;
    io_cycle();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_OPERATE);
    assert_int_equal(iolink_device_get_phy_mode(&g_dev), IOLINK_PHY_MODE_SDCI);
}

/** @brief 应用 OD 的标量与字节串经 ISDU 往返（无 shadow：写即改应用变量）。 */
static void test_app_od_roundtrips_through_isdu(void** state)
{
    (void) state;
    iolink_stack_config_t stack = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1U, .min_cycle_time = 10U};
    uint8_t out[16];

    assert_int_equal(init_device(&stack, &g_app_od), 0);
    iolink_isdu_ctx_t* const isdu = test_dll_isdu(&g_dev);

    /* 标量：写入直接落到应用变量。 */
    const uint8_t scalar_wire[2] = {0xABU, 0xCDU};
    assert_int_equal(isdu_write(isdu, TEST_SCALAR_INDEX, 0U, scalar_wire, 2U, out, sizeof(out)), 0);
    assert_int_equal(g_scalar, 0xABCDU);

    /* 应用本地改写后，主站读回的立即是新值。 */
    g_scalar = 0x0042U;
    assert_int_equal(isdu_read(isdu, TEST_SCALAR_INDEX, 0U, out, sizeof(out)), 2);
    assert_int_equal(out[0], 0x00U);
    assert_int_equal(out[1], 0x42U);

    /* 字节串：写入更新缓冲与长度，读回逐字节一致。 */
    const uint8_t text[3] = {'a', 'b', 'c'};
    assert_int_equal(isdu_write(isdu, TEST_STRING_INDEX, 0U, text, 3U, out, sizeof(out)), 0);
    assert_int_equal(g_string_len, 3U);
    assert_memory_equal(g_string, text, sizeof(text));

    assert_int_equal(isdu_read(isdu, TEST_STRING_INDEX, 0U, out, sizeof(out)), 3);
    assert_memory_equal(out, text, sizeof(text));
}

/** @brief 被编译删除的对象必须以规范错误应答，而不是静默或返回任意值。 */
static void test_compiled_out_objects_answer_spec_errors(void** state)
{
    (void) state;
    iolink_stack_config_t stack = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1U, .min_cycle_time = 10U};
    uint8_t out[8];

    assert_int_equal(init_device(&stack, &g_app_od), 0);
    iolink_isdu_ctx_t* const isdu = test_dll_isdu(&g_dev);

    /* 控制断言：ISDU 本身可用——DeviceStatus 仍能读到一个字节（没有事件
     * 引擎时为明确的 0），因此下面的失败不是"整个 ISDU 都坏了"。 */
    assert_int_equal(isdu_read(isdu, IOLINK_IDX_DEVICE_STATUS, 0U, out, sizeof(out)), 1);
    assert_int_equal(out[0], 0x00U);

    /* DeviceAccessLocks (0x000C) / ErrorCount (0x0020) / 厂商错误统计
     * (0x0040)：开关为 0 时表项不存在。 */
    const uint16_t unavailable[] = {0x000CU, IOLINK_IDX_ERROR_COUNT, IOLINK_IDX_ERROR_STATS};
    for (size_t i = 0U; i < (sizeof(unavailable) / sizeof(unavailable[0])); i++) {
        assert_int_equal(isdu_read(isdu, unavailable[i], 0U, out, sizeof(out)), 2);
        assert_int_equal(out[0], 0x80U);
        assert_int_equal(out[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }

    /* SystemCommand (0x0002)：命令体不存在，任何值（这里 0x80 Device reset）
     * 都统一回 FUNC_NOTAVAIL 且没有副作用。 */
    const uint8_t command = 0x80U;
    assert_int_equal(
        isdu_write(isdu, IOLINK_IDX_SYSTEM_COMMAND, 0U, &command, 1U, out, sizeof(out)), 2);
    assert_int_equal(out[0], 0x80U);
    assert_int_equal(out[1], IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
}

/** @brief 1 字节 PD-in / 1 字节 PD-out 在 TYPE_2_5 布局下双向交换。 */
static void test_pd_exchange_one_byte(void** state)
{
    (void) state;
    iolink_stack_config_t stack = {.m_seq_type = IOLINK_M_SEQ_TYPE_2_5,
                                   .pd_in_len = 1U,
                                   .pd_out_len = 1U,
                                   .od_width = 1U,
                                   .min_cycle_time = 10U};

    assert_int_equal(init_device(&stack, NULL), 0);
    assert_plan_table_complete();
    drive_to_operate();

    /* 首个周期帧（WRITE M 序列）：MC + CKT + PD-out + OD。 */
    uint8_t cycle[IOLINK_M_SEQ_HEADER_LEN + 1U + 1U] = {0x00U, IOLINK_MSEQ_TYPE_2, 0x00U, 0x00U};
    cycle[1] = (uint8_t) (IOLINK_MSEQ_TYPE_2 | test_expected_checksum6(cycle, sizeof(cycle)));
    feed(cycle, sizeof(cycle));
    io_cycle();
    assert_int_equal(iolink_device_get_state(&g_dev), IOLINK_DLL_STATE_OPERATE);
    assert_tx_len(2); /* PD-in 1 字节 + CKS */

    /* PD-in 与 PD-out 各 1 字节：周期帧携带 PD-out，应答携带 PD-in。 */
    const uint8_t pd_in = 0x5AU;
    const uint8_t pd_out = 0x3CU;
    assert_int_equal(iolink_device_pd_input_update(&g_dev, &pd_in, 1U, true), IOLINK_DEVICE_PD_OK);

    uint8_t write_frame[IOLINK_M_SEQ_HEADER_LEN + 1U + 1U] = {0x00U, IOLINK_MSEQ_TYPE_2, pd_out,
                                                              0x00U};
    write_frame[1] =
        (uint8_t) (IOLINK_MSEQ_TYPE_2 | test_expected_checksum6(write_frame, sizeof(write_frame)));
    feed(write_frame, sizeof(write_frame));
    io_cycle();

    uint8_t expected[2] = {pd_in, 0x00U};
    expected[1] = test_expected_checksum6(expected, 1U);
    assert_tx_frame(expected, sizeof(expected));

    uint8_t readback = 0U;
    assert_int_equal(iolink_device_pd_output_read(&g_dev, &readback, 1U), 1);
    assert_int_equal(readback, pd_out);
}

static int tx_all_asserted(void** state)
{
    (void) state;
    /* 每个交付的应答都必须被某个 assert_tx_* 消费：多一帧少一帧都是失败。 */
    assert_int_equal(g_phy.tx_delivered, g_phy.tx_asserted);
    return 0;
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_device_init_succeeds),
        cmocka_unit_test(test_state_machine_reaches_operate_in_sdci),
        cmocka_unit_test(test_app_od_roundtrips_through_isdu),
        cmocka_unit_test(test_compiled_out_objects_answer_spec_errors),
        cmocka_unit_test(test_pd_exchange_one_byte),
    };
    return cmocka_run_group_tests(tests, NULL, tx_all_asserted);
}
