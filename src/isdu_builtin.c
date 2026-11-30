/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include "iolinki/isdu.h"
#include "iolinki/internal/dll_main.h"
#include "iolinki/iolink.h"
#include "iolinki/events.h"
#include "iolinki/device_info.h"
#include "iolinki/data_storage.h"
#include "iolinki/port.h"
#include "iolinki/internal/wiring.h"
#include <string.h>
#include <stdint.h>
#include "isdu_internal.h"

/**
 * @file isdu_builtin.c
 * @brief 标准内建对象的唯一取值实现（producer）。
 * @ingroup iolinki_isdu
 *
 * ISDU 应答与设备级 OD 读取都从这里取字节：本文件只把设备状态投影成线上
 * 字节，从不改写 ISDU 应答状态，因此同一次投影可以被两条入口复用而不产生
 * 第二份取值规则。
 */

/* -------------------------------------------------------------------------
 * 缓冲区写入辅助：永不越过调用方容量，长度由调用方单独报告
 * ------------------------------------------------------------------------- */

/** @brief 把 @p len 字节复制进 @p out，最多 @p cap 字节。 */
static void put_bytes(uint8_t* out, size_t cap, size_t pos, const void* src, size_t len)
{
    const size_t room = (pos < cap) ? (cap - pos) : 0U;
    const size_t n = (len < room) ? len : room;

    if (n > 0U) {
        (void) memcpy(&out[pos], src, n);
    }
}

static void put_u8(uint8_t* out, size_t cap, size_t pos, uint8_t value)
{
    if (pos < cap) {
        out[pos] = value;
    }
}

/**
 * @brief 记录“逻辑长度 + 实际写入量”的成功结果。
 *
 * 生产者报告对象的完整长度；调用方按 @p cap 只可能拿到前缀。ISDU 适配层
 * 按实际写入量发布应答，设备级读取在完整长度放不下时显式失败。
 */
static iolink_result_t read_ok(size_t logical, size_t cap, size_t* written)
{
    *written = (logical < cap) ? logical : cap;
    return iolink_result_ok((uint16_t) logical);
}

#if IOLINK_FEATURE_DATA_STORAGE
/** @brief 同上，但实际写入量由生产者自己给出（DS 索引表按整条目截断）。 */
static iolink_result_t read_ok_written(size_t logical, size_t written, size_t* written_out)
{
    *written_out = written;
    return iolink_result_ok((uint16_t) logical);
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

#if IOLINK_FEATURE_ERROR_COUNT || IOLINK_FEATURE_DATA_STORAGE
/** @brief 以大端序在 @p pos 处写 32 位值（DS 记录与错误统计共用）。 */
static void put_u32_be(uint8_t* out, size_t cap, size_t pos, uint32_t value)
{
    put_u8(out, cap, pos, (uint8_t) ((value >> 24) & 0xFFU));
    put_u8(out, cap, pos + 1U, (uint8_t) ((value >> 16) & 0xFFU));
    put_u8(out, cap, pos + 2U, (uint8_t) ((value >> 8) & 0xFFU));
    put_u8(out, cap, pos + 3U, (uint8_t) (value & 0xFFU));
}
#endif /* IOLINK_FEATURE_ERROR_COUNT || IOLINK_FEATURE_DATA_STORAGE */

/* -------------------------------------------------------------------------
 * Direct Parameter page 1：构建器是唯一实现（读路径与 ISR 快照共用）
 * ------------------------------------------------------------------------- */

/**
 * @brief 按 IO-Link V1.1.5 Figure B.5 编码过程数据长度（以字节计）。
 *
 * 不大于 2 字节时以位长度表示（BYTE=0）；更大时以字节表示（BYTE=1）。
 */
static uint8_t direct_param_encode_pd(uint8_t octets)
{
    if (octets == 0U) {
        return 0x00U;
    }
    if (octets <= 2U) {
        return (uint8_t) (octets * 8U); /* BYTE=0，长度以位计（8 或 16） */
    }
    return (uint8_t) (0x80U | (uint8_t) (octets - 1U)); /* BYTE=1，Length=octets-1 */
}

/**
 * @brief 构造 M-sequenceCapability 字节（Direct Parameter 地址 0x03，Figure B.3）。
 *
 * bit0 = 支持 ISDU，bits1-3 = OPERATE M-sequence 编码（Table A.10），
 * bits4-5 = PREOPERATE M-sequence 编码（Table A.8；此处 TYPE_0 = 0）。
 */
static uint8_t direct_param_mseq_capability(uint8_t m_seq_type, uint8_t od_width)
{
    uint8_t cap = 0x01U; /* 支持 ISDU */
    /* Table A.10 的 OPERATE 编码跟随已配置的 OD 宽度（1/2/8/32）。 */
    const uint8_t operate_code = iolink_mseq_operate_code(m_seq_type, od_width);
    cap |= (uint8_t) ((operate_code & 0x07U) << 1);
    /* 本协议栈的 PREOPERATE M-sequence 为 TYPE_0（编码 0）-> bits 4-5 = 0。 */
    return cap;
}

/** @brief 从设备信息与 DLL 状态填充 16 字节的 Direct Parameter page 1。 */
void isdu_build_direct_param_page1(const iolink_isdu_ctx_t* ctx, const iolink_device_info_t* info,
                                   uint8_t* page)
{
    uint8_t pd_in = 0U;
    uint8_t pd_out = 0U;
    uint8_t m_seq = 0U;
    uint8_t od_width = 0U;
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        iolink_dll_get_pd_length(dll, &pd_in, &pd_out);
        m_seq = dll->shared.c_m_seq_type;
        od_width = dll->shared.c_od_width;
    }

    (void) memset(page, 0, 16);
    /* 0x01 MasterCycleTime 是主站在启动期间写入的值。 */
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        page[0x01] = dll->shared.m_master_cycle_time;
    }
    {
        uint16_t min_cyc = (ctx->dll_ctx != NULL)
                               ? (uint16_t) iolink_dll_compute_min_cycle_time(ctx->dll_ctx)
                               : (uint16_t) info->min_cycle_time;
        /* 0x00 表示 "no MinCycleTime"；否则编码时间基准 | 乘数（Table B.3）。 */
        page[0x02] = (min_cyc == 0U) ? 0U : iolink_cycle_time_encode(min_cyc);
    }
    page[0x03] = direct_param_mseq_capability(m_seq, od_width); /* M-sequenceCapability */
    /* RevisionID 在 DPP1 0x04 中按一个八位组传输，MajorRev/MinorRev 各占半字节。 */
    page[0x04] = info->revision_id;
    page[0x05] = direct_param_encode_pd(pd_in);               /* ProcessDataIn */
    page[0x06] = direct_param_encode_pd(pd_out);              /* ProcessDataOut */
    page[0x07] = (uint8_t) (info->vendor_id >> 8);            /* VendorID 高字节 */
    page[0x08] = (uint8_t) (info->vendor_id & 0xFFU);         /* VendorID 低字节 */
    page[0x09] = (uint8_t) ((info->device_id >> 16) & 0xFFU); /* DeviceID 第 2 字节 */
    page[0x0A] = (uint8_t) ((info->device_id >> 8) & 0xFFU);  /* DeviceID 第 1 字节 */
    page[0x0B] = (uint8_t) (info->device_id & 0xFFU);         /* DeviceID 第 0 字节 */
    /* 0x0C-0x0E 保留（0）；0x0F SystemCommand（W）读出为 0。 */
}

/* -------------------------------------------------------------------------
 * 标识字符串
 * ------------------------------------------------------------------------- */

/** @brief 将标识索引映射到其设备信息字符串（无则 NULL）。 */
static const char* isdu_identification_string(const iolink_device_info_t* info, uint16_t index)
{
    switch (index) {
        case IOLINK_IDX_VENDOR_NAME:
            return info->vendor_name;
        case IOLINK_IDX_VENDOR_TEXT:
            return info->vendor_text;
        case IOLINK_IDX_PRODUCT_NAME:
            return info->product_name;
        case IOLINK_IDX_PRODUCT_ID:
            return info->product_id;
        case IOLINK_IDX_PRODUCT_TEXT:
            return info->product_text;
        case IOLINK_IDX_SERIAL_NUMBER:
            return info->serial_number;
        case IOLINK_IDX_HARDWARE_REVISION:
            return info->hardware_revision;
        case IOLINK_IDX_FIRMWARE_REVISION:
            return info->firmware_revision;
        case IOLINK_IDX_PRODUCT_URI:
            return info->product_uri;
        default:
            return NULL;
    }
}

/* -------------------------------------------------------------------------
 * Data Storage：记录与子索引状态
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_DATA_STORAGE

/**
 * @brief 把 DS 参数索引表写入 @p buf，分别报告逻辑长度与实际写入量。
 *
 * 逻辑长度按“全部成员 + 终止标记”计算，与 @p cap 无关；实际写入量只包含
 * 完整条目（以及放得下时的终止标记），因此 ISDU 应答永不发送半个条目，而
 * 设备级读取能据逻辑长度判断完整值放不下。
 *
 * @return 成功 true；索引表自身不一致返回 false（计数与访问器来自同一张表，
 *         出现即内部错误）。
 */
static bool ds_write_index_list(iolink_ds_ctx_t* ds, uint8_t* buf, size_t cap, size_t pos,
                                size_t* logical_out, size_t* written_out)
{
    const size_t n = iolink_ds_param_count(ds);
    iolink_od_entry_t entry;
    /* 写入量按缓冲区绝对位置统计：@p pos 之前是调用方已写好的前缀。 */
    size_t written = (pos < cap) ? pos : cap;

    for (size_t i = 0U; i < n; i++) {
        if (!iolink_result_succeeded(iolink_ds_param_entry(ds, i, &entry))) {
            return false;
        }
        const size_t at = pos + (i * 3U);
        put_u8(buf, cap, at, (uint8_t) (entry.index >> 8));
        put_u8(buf, cap, at + 1U, (uint8_t) (entry.index & 0xFFU));
        put_u8(buf, cap, at + 2U, entry.subindex);
        if ((at + 3U) <= cap) {
            written = at + 3U;
        }
    }
    const size_t end = pos + (n * 3U);
    put_u8(buf, cap, end, 0x00U); /* 终止标记 */
    put_u8(buf, cap, end + 1U, 0x00U);
    if ((end + 2U) <= cap) {
        written = end + 2U;
    }
    *logical_out = end + 2U;
    *written_out = written;
    return true;
}

/** @brief DS 读 subindex 0：拼接记录（或旧的整镜像）。 */
static iolink_result_t ds_read_record(const iolink_isdu_ctx_t* ctx, iolink_ds_ctx_t* ds,
                                      uint8_t* out, size_t cap, size_t* written_out)
{
    if (isdu_cap(ctx, IOLINK_CAP_DS_LEGACY_SUB0)) {
        /* 旧的整镜像备份读取：直接流式写入调用方缓冲，不常驻镜像。 */
        const int n = iolink_ds_serialize(ds, out, cap);
        if (n < 0) {
            return iolink_result_error(
                (int16_t) isdu_ds_result_error(n, IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL));
        }
        return read_ok((n > 0) ? (size_t) n : 0U, cap, written_out);
    }
    /* Table B.10/B.11（SDCI_TC_0107）：sub0 是拼接记录：
       DS_Command、State_Property、Data_Storage_Size、Parameter_Checksum 与
       Index_List。 */
    if (!iolink_ds_downloading(ds)) {
        iolink_ds_refresh(ds);
    }
    size_t pos = 0U;
    put_u8(out, cap, pos, 0x00U); /* DS_Command 读取：未规定 */
    put_u8(out, cap, pos + 1U, iolink_ds_state_property(ds));
    pos += 2U;
    put_u32_be(out, cap, pos, iolink_ds_size(ds));
    pos += 4U;
    put_u32_be(out, cap, pos, iolink_ds_checksum(ds));
    pos += 4U;
    size_t total = 0U;
    size_t written = 0U;
    if (!ds_write_index_list(ds, out, cap, pos, &total, &written)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    return read_ok_written(total, written, written_out);
}

/** @brief DS 读 subindex 1-5。 */
static iolink_result_t ds_read_subindex(iolink_ds_ctx_t* ds, uint8_t sub, uint8_t* out, size_t cap,
                                        size_t* written_out)
{
    switch (sub) {
        case 1U:
            /* DS_Command 读取返回未规定的值（Table B.10）。Test Spec
               0108 要求一个取值在 0..5 范围内的字节。 */
            put_u8(out, cap, 0U, 0x00U);
            return read_ok(1U, cap, written_out);
        case 2U:
            put_u8(out, cap, 0U, iolink_ds_state_property(ds));
            return read_ok(1U, cap, written_out);
        case 3U:
            put_u32_be(out, cap, 0U, iolink_ds_size(ds));
            return read_ok(4U, cap, written_out);
        case 4U:
            /* Table B.10：Parameter_Checksum 反映当前参数集。
               直接的（非下载）参数写入不会重建 DS
               镜像，因此在报告校验和之前刷新它；否则在
               ParamDownloadStore 之前读到的值会与之后的值
               不一致。 */
            if (!iolink_ds_downloading(ds)) {
                iolink_ds_refresh(ds);
            }
            put_u32_be(out, cap, 0U, iolink_ds_checksum(ds));
            return read_ok(4U, cap, written_out);
        case 5U: {
            /* Index_List（Table B.11）：[index(2) subindex(1)]*n + 0x0000。 */
            size_t total = 0U;
            size_t written = 0U;
            if (!ds_write_index_list(ds, out, cap, 0U, &total, &written)) {
                return iolink_result_error(IOLINK_RESULT_INVALID);
            }
            return read_ok_written(total, written, written_out);
        }
        default:
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
}

#endif /* IOLINK_FEATURE_DATA_STORAGE */

/* -------------------------------------------------------------------------
 * 逐对象的读投影
 * ------------------------------------------------------------------------- */

/** @brief Direct Parameter page 1 / page 2。 */
static iolink_result_t read_direct_parameters(const iolink_isdu_ctx_t* ctx,
                                              const od_table_row_t* row, uint8_t subindex,
                                              uint8_t* out, size_t cap, size_t* written)
{
    const bool page2 = (row->index == IOLINK_IDX_DIRECT_PARAMETERS_2);
    uint8_t page[16];

    if (page2) {
        const uint8_t* storage = ctx->direct_param_page2;
        if (storage == NULL) {
            /* 没有绑定 page 2 存储：该对象不可用。 */
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        }
        (void) memcpy(page, storage, sizeof(page));
    }
    else {
        const iolink_device_info_t* info = isdu_info(ctx);
        if (info == NULL) {
            /* 没有设备身份时 DPP1 不可用，不能退回臆造的 VendorID/RevisionID。 */
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        }
        isdu_build_direct_param_page1(ctx, info, page);
    }

    if (subindex == 0U) {
        put_bytes(out, cap, 0U, page, sizeof(page));
        return read_ok(sizeof(page), cap, written);
    }
    if (subindex <= 16U) {
        put_u8(out, cap, 0U, page[subindex - 1U]); /* 未实现的字节读出为 0 */
        return read_ok(1U, cap, written);
    }
    return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
}

/** @brief B.2.5：0x000D 是 UIntegerT16 的 ArrayT（此处为单元素）。 */
static iolink_result_t read_profile_characteristic(const iolink_isdu_ctx_t* ctx, uint8_t subindex,
                                                   uint8_t* out, size_t cap, size_t* written)
{
    const iolink_device_info_t* info = isdu_info(ctx);
    if (info == NULL) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
    if (info->profile_characteristic == 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
    if (subindex > 1U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    put_u8(out, cap, 0U, (uint8_t) (info->profile_characteristic >> 8));
    put_u8(out, cap, 1U, (uint8_t) (info->profile_characteristic & 0xFF));
    return read_ok(2U, cap, written);
}

/** @brief 标识字符串（Table B.8/B.2.8-B.2.19）。 */
static iolink_result_t read_identification_string(const iolink_isdu_ctx_t* ctx,
                                                  const od_table_row_t* row, uint8_t* out,
                                                  size_t cap, size_t* written)
{
    const iolink_device_info_t* info = isdu_info(ctx);
    if (info == NULL) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
    const char* str_data = isdu_identification_string(info, row->index);
    if (str_data == NULL) {
        /* Table B.8/B.2.19：ProductURI 可选，且以存在关联 Profile 为条件；
           其余标识字符串缺失同样是该对象不可用（Table C.1）。 */
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }

    /* Table B.8/B.2.8-B.2.19：StringT 的 fixedLength 由表项 block_len 给出
       （ProductURI 100、SerialNumber 16、其余 64）。 */
    size_t len_sz = strlen(str_data);
    if (len_sz > (size_t) row->block_len) {
        len_sz = (size_t) row->block_len;
    }
    put_bytes(out, cap, 0U, str_data, len_sz);
    return read_ok(len_sz, cap, written);
}

#if IOLINK_FEATURE_ERROR_COUNT
/** @brief Table B.8/B.2.20：自复位以来的 2 字节错误计数。 */
static iolink_result_t read_error_count(const iolink_isdu_ctx_t* ctx, uint8_t* out, size_t cap,
                                        size_t* written)
{
    uint32_t total = 0U;
    if (ctx->dll_ctx != NULL) {
        iolink_dll_stats_t stats;
        iolink_dll_get_stats(ctx->dll_ctx, &stats);
        uint64_t sum = (uint64_t) stats.crc_errors + (uint64_t) stats.framing_errors +
                       (uint64_t) stats.timeout_errors + (uint64_t) stats.timing_errors;
        total = (sum > 0xFFFFU) ? 0xFFFFU : (uint32_t) sum;
    }
    put_u8(out, cap, 0U, (uint8_t) (total >> 8));
    put_u8(out, cap, 1U, (uint8_t) (total & 0xFFU));
    return read_ok(2U, cap, written);
}

#endif /* IOLINK_FEATURE_ERROR_COUNT */

/** @brief Table B.8/B.2.21：由诊断注册表派生的 DeviceStatus。 */
static iolink_result_t read_device_status(const iolink_isdu_ctx_t* ctx, uint8_t* out, size_t cap,
                                          size_t* written)
{
#if IOLINK_FEATURE_EVENTS
    put_u8(out, cap, 0U, iolink_diag_device_status(ctx->event_ctx));
#else
    /* 没有事件引擎时 DeviceStatus 恒为 0；参数只为保持单一签名。 */
    (void) ctx;
    put_u8(out, cap, 0U, 0U);
#endif
    return read_ok(1U, cap, written);
}

/** @brief 处理 DetailedDeviceStatus（Table B.14）：3 字节条目的 ArrayT。 */
#if IOLINK_FEATURE_EVENTS
static iolink_result_t read_detailed_device_status(const iolink_isdu_ctx_t* ctx, uint8_t subindex,
                                                   uint8_t* out, size_t cap, size_t* written)
{
    if (ctx->event_ctx == NULL) {
        return read_ok(0U, cap, written);
    }

    iolink_events_ctx_t* event_ctx = ctx->event_ctx;

    /* 快照在临界区内完成；下面的格式化在锁外执行（输出缓冲归主上下文
       所有）。条目集合 = “Event appears 已上线、disappears 尚未发出”的
       非 Notification 条件（B.2.22）。 */
    iolink_diag_dds_entry_t entries[IOLINK_EVENT_PENDING_MAX];
    const uint8_t n = iolink_diag_dds_snapshot(event_ctx, entries, IOLINK_EVENT_PENDING_MAX);

    /* B.2.22：符合规范的读取方式是 subindex 0，它返回完整的
       3 字节条目列表（"Subindex access is not supported"）。通过
       subindex 1..n 的元素访问作为设备扩展保留。 */
    if ((subindex != 0U) && (subindex > n)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    const uint8_t start = (subindex == 0U) ? 0U : (uint8_t) (subindex - 1U);
    const uint8_t end = (subindex == 0U) ? n : (uint8_t) (start + 1U);
    uint8_t pos = 0U;
    for (uint8_t i = start; i < end; i++) {
        put_u8(out, cap, pos, entries[i].qualifier);
        put_u8(out, cap, pos + 1U, (uint8_t) (entries[i].code >> 8));
        put_u8(out, cap, pos + 2U, (uint8_t) (entries[i].code & 0xFFU));
        pos = (uint8_t) (pos + 3U);
    }
    return read_ok(pos, cap, written);
}

#endif /* IOLINK_FEATURE_EVENTS */

/** @brief Table B.8/B.2.23-B.2.24：最近一次有效的过程输入/输出数据。 */
static iolink_result_t read_process_data(const iolink_isdu_ctx_t* ctx, bool input, uint8_t* out,
                                         size_t cap, size_t* written)
{
    uint8_t len = 0U;
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        if (input) {
            /* B.2.23：该对象携带 PDin 通道的过程数据
               及其配置长度。PD 状态位（A.1.5）承载
               有效性；B.2.23 未定义其无效时的不同应答，
               因此按原样返回缓冲区（ST 参考实现行为）。 */
            len = dll->shared.c_pd_in_len;
            if (len > IOLINK_PD_IN_MAX_SIZE) {
                len = (uint8_t) IOLINK_PD_IN_MAX_SIZE;
            }
            if (len > 0U) {
                /* 与 ISR 捕获同一条规则：active 取自一次发布字加载。 */
                const uint8_t active = IOLINK_PD_PUB_ACTIVE(dll_pd_pub_load(&dll->shared));
                const uint8_t* pdi = &dll->shared.m_pd_in[active][dll->shared.c_od_width];
                put_bytes(out, cap, 0U, pdi, len);
            }
        }
        else {
            /* B.2.24：PDout 通道同理。在收到第一帧 PDout 之前，
               返回按配置长度零初始化的缓冲区。 */
            len = dll->shared.c_pd_out_len_current;
            if (len > sizeof(dll->pd_out)) {
                len = (uint8_t) sizeof(dll->pd_out);
            }
            if (len > 0U) {
                put_bytes(out, cap, 0U, dll->pd_out, len);
            }
        }
    }
    return read_ok(len, cap, written);
}

#if IOLINK_FEATURE_ERROR_COUNT
/** @brief 以四个大端 DLL 计数器形式返回厂商错误统计索引。 */
static iolink_result_t read_error_stats(const iolink_isdu_ctx_t* ctx, uint8_t subindex,
                                        uint8_t* out, size_t cap, size_t* written)
{
    if (subindex != 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    if (ctx->dll_ctx == NULL) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }

    iolink_dll_stats_t stats;
    iolink_dll_get_stats(ctx->dll_ctx, &stats);

    put_u32_be(out, cap, 0U, stats.crc_errors);
    put_u32_be(out, cap, 4U, stats.timeout_errors);
    put_u32_be(out, cap, 8U, stats.framing_errors);
    put_u32_be(out, cap, 12U, stats.timing_errors);
    return read_ok(16U, cap, written);
}

#endif /* IOLINK_FEATURE_ERROR_COUNT */

#if IOLINK_FEATURE_ACCESS_LOCKS
/** @brief B.2.4：DeviceAccessLocks（索引 0x000C）。 */
static iolink_result_t read_access_locks(const iolink_isdu_ctx_t* ctx, uint8_t subindex,
                                         uint8_t* out, size_t cap, size_t* written)
{
    if (subindex != 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    const uint16_t locks = isdu_access_locks(ctx);
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        iolink_ds_apply_access_locks(ctx->ds_ctx, locks);
    }
#endif
    put_u8(out, cap, 0U, (uint8_t) (locks >> 8));
    put_u8(out, cap, 1U, (uint8_t) (locks & 0xFF));
    return read_ok(2U, cap, written);
}

#endif /* IOLINK_FEATURE_ACCESS_LOCKS */

#if IOLINK_FEATURE_DATA_STORAGE
/** @brief DataStorageIndex（0x0003）的读投影。 */
static iolink_result_t read_data_storage(const iolink_isdu_ctx_t* ctx, uint8_t subindex,
                                         uint8_t* out, size_t cap, size_t* written)
{
    iolink_ds_ctx_t* ds = ctx->ds_ctx;

    if (ds == NULL) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
    /* State_Property 与 DS_Command 的锁判定使用同一份锁状态（Table 100）。 */
    iolink_ds_apply_access_locks(ds, isdu_access_locks(ctx));

    if (subindex == 0U) {
        return ds_read_record(ctx, ds, out, cap, written);
    }
    return ds_read_subindex(ds, subindex, out, cap, written);
}

#endif /* IOLINK_FEATURE_DATA_STORAGE */

iolink_result_t isdu_builtin_read(const iolink_isdu_ctx_t* ctx, const od_table_row_t* row,
                                  uint8_t subindex, uint8_t* out, size_t cap, size_t* written)
{
    if ((ctx == NULL) || (row == NULL) || (written == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    *written = 0U;

    switch ((iolink_od_handler_t) row->handler) {
        case IOLINK_OD_HANDLER_DIRECT_PARAM_1:
        case IOLINK_OD_HANDLER_DIRECT_PARAM_2:
            return read_direct_parameters(ctx, row, subindex, out, cap, written);

        case IOLINK_OD_HANDLER_SYSTEM_COMMAND:
            /* 读不是值：SystemCommand 是只写命令（B.2.3），方向检查已由
             * 表项访问位拒绝；这里给出同一错误码，供绕过 ISDU 外层的调用方。 */
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);

        case IOLINK_OD_HANDLER_DATA_STORAGE:
#if IOLINK_FEATURE_DATA_STORAGE
            return read_data_storage(ctx, subindex, out, cap, written);
#else
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif

        case IOLINK_OD_HANDLER_ACCESS_LOCKS:
#if IOLINK_FEATURE_ACCESS_LOCKS
            return read_access_locks(ctx, subindex, out, cap, written);
#else
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif

        case IOLINK_OD_HANDLER_PROFILE:
            return read_profile_characteristic(ctx, subindex, out, cap, written);

        case IOLINK_OD_HANDLER_IDENT_STRING:
            return read_identification_string(ctx, row, out, cap, written);

        case IOLINK_OD_HANDLER_ERROR_COUNT:
#if IOLINK_FEATURE_ERROR_COUNT
            return read_error_count(ctx, out, cap, written);
#else
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif

        case IOLINK_OD_HANDLER_DEVICE_STATUS:
            return read_device_status(ctx, out, cap, written);

        case IOLINK_OD_HANDLER_DETAILED_STATUS:
#if IOLINK_FEATURE_EVENTS
            return read_detailed_device_status(ctx, subindex, out, cap, written);
#else
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif

        case IOLINK_OD_HANDLER_PD_INPUT:
            return read_process_data(ctx, true, out, cap, written);

        case IOLINK_OD_HANDLER_PD_OUTPUT:
            return read_process_data(ctx, false, out, cap, written);

        case IOLINK_OD_HANDLER_ERROR_STATS:
#if IOLINK_FEATURE_ERROR_COUNT
            return read_error_stats(ctx, subindex, out, cap, written);
#else
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif

        case IOLINK_OD_HANDLER_NONE:
        default:
            return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
}
