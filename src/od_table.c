/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file od_table.c
 * @brief 标准对象表的唯一事实源（紧凑行 + 物化访问器）。
 * @ingroup iolinki_od
 *
 * 表里只放标准对象真正需要的数据：内建项都是 handler 表项、存储语义恒为
 * VOLATILE、容量与默认值恒为零，因此完整 `iolink_od_entry_t`（52 B）在这里
 * 是浪费。查表时把紧凑行物化到调用方对象，`od.c` 的查表/优先级/枚举逻辑
 * 不需要知道表怎么存。
 *
 * 标量的 `range_max` 由 datatype 的原生上限推导（内建表的 5 个标量都用原生
 * 上限），`range_min`、`scalar_default`、`block_default`、`capacity` 恒为 0，
 * `subindex` 恒为 0。
 */

#include "iolinki/od.h"
#include "iolinki/port.h"
#include "iolinki/protocol.h"
#include "od_internal.h"

#include <string.h>

/* 表项顺序即 DS 参数集序列化顺序（标签在前）；0x0004-0x000B、0x001C-0x001F
 * 是 Table B.8 的保留索引，不建表项，读写自然落到 IDX_NOT_AVAIL。 */
static const od_table_row_t k_od_rows[] = {
    {IOLINK_IDX_DIRECT_PARAMETERS_1, 16U, 16U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_DIRECT_PARAM_1, "DirectParameters_1"},
    {IOLINK_IDX_DIRECT_PARAMETERS_2, 16U, 16U, IOLINK_OD_DT_OCTET_STRING,
     OD_ACCESS_RW_LOCKED_IF_BUILT, IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_DIRECT_PARAM_2,
     "DirectParameters_2"},
    {IOLINK_IDX_SYSTEM_COMMAND, 0U, 0U, IOLINK_OD_DT_U8, IOLINK_OD_ACCESS_WO,
     IOLINK_OD_WRITE_TRIGGER, IOLINK_OD_HANDLER_SYSTEM_COMMAND, "SystemCommand"},
    {IOLINK_IDX_DATA_STORAGE, 0xFFU, 0U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RW,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_DATA_STORAGE, "DataStorage"},
#if IOLINK_FEATURE_ACCESS_LOCKS
    /* 0x000C：访问锁本身不受 Parameter 锁保护。 */
    {IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, 0U, IOLINK_OD_DT_U16, IOLINK_OD_ACCESS_RW,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_ACCESS_LOCKS, "DeviceAccessLocks"},
#endif /* IOLINK_FEATURE_ACCESS_LOCKS */
    {IOLINK_IDX_PROFILE_CHARACTERISTIC, 0xFFU, 0U, IOLINK_OD_DT_U16, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_PROFILE, "ProfileCharacteristic"},
    {IOLINK_IDX_VENDOR_NAME, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "VendorName"},
    {IOLINK_IDX_VENDOR_TEXT, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "VendorText"},
    {IOLINK_IDX_PRODUCT_NAME, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "ProductName"},
    {IOLINK_IDX_PRODUCT_ID, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "ProductID"},
    {IOLINK_IDX_PRODUCT_TEXT, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "ProductText"},
    {IOLINK_IDX_SERIAL_NUMBER, 0U, 16U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "SerialNumber"},
    {IOLINK_IDX_HARDWARE_REVISION, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "HardwareRevision"},
    {IOLINK_IDX_FIRMWARE_REVISION, 0U, 64U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "FirmwareRevision"},
    {IOLINK_IDX_PRODUCT_URI, 0U, 100U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_IDENT_STRING, "ProductURI"},
#if IOLINK_FEATURE_ERROR_COUNT
    /* 0x0020：可选对象，与 0x0040 共用同一套 DLL 计数。 */
    {IOLINK_IDX_ERROR_COUNT, 0U, 0U, IOLINK_OD_DT_U16, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_ERROR_COUNT, "ErrorCount"},
#endif /* IOLINK_FEATURE_ERROR_COUNT */
    {IOLINK_IDX_DEVICE_STATUS, 0U, 0U, IOLINK_OD_DT_U8, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_DEVICE_STATUS, "DeviceStatus"},
    {IOLINK_IDX_DETAILED_DEVICE_STATUS, 0xFFU, 0U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_DETAILED_STATUS, "DetailedDeviceStatus"},
    {IOLINK_IDX_PROCESS_DATA_INPUT, 0U, 32U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_PD_INPUT, "ProcessDataInput"},
    {IOLINK_IDX_PROCESS_DATA_OUTPUT, 0U, 32U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_PD_OUTPUT, "ProcessDataOutput"},
#if IOLINK_FEATURE_ERROR_COUNT
    {IOLINK_IDX_ERROR_STATS, 0U, 16U, IOLINK_OD_DT_OCTET_STRING, IOLINK_OD_ACCESS_RO,
     IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_HANDLER_ERROR_STATS, "VendorErrorStatistics"},
#endif /* IOLINK_FEATURE_ERROR_COUNT */
};

/** @brief 把紧凑行物化成完整表项（调用方持有对象）。 */
void od_table_materialize(const od_table_row_t* row, iolink_od_entry_t* out)
{
    /* 显式 memset：clang 会把聚合零初始化降成 __aeabi_memclr4，而
     * -nostdlib 的 size 探针只带 compiler-rt builtins，没有该符号。 */
    (void) memset(out, 0, sizeof(*out));
    out->index = row->index;
    out->max_subindex = row->max_subindex;
    out->block_len = row->block_len;
    out->datatype = row->datatype;
    out->access = row->access;
    out->write_semantics = row->write_semantics;
    out->storage = IOLINK_OD_STORAGE_VOLATILE;
    out->handler = row->handler;
    out->backend = IOLINK_OD_BACKEND_HANDLER;
    out->name = row->name;

    const iolink_od_codec_t* const codec = iolink_od_codec(row->datatype);
    if ((codec != NULL) && (codec->len != 0U)) {
        out->range_max = codec->max;
    }
}

size_t od_table_count(void)
{
    return (sizeof(k_od_rows) / sizeof(k_od_rows[0]));
}

bool od_table_at(size_t i, iolink_od_entry_t* out)
{
    if ((out == NULL) || (i >= od_table_count())) {
        return false;
    }
    od_table_materialize(&k_od_rows[i], out);
    return true;
}

bool od_table_at_row(size_t i, const od_table_row_t** out)
{
    if ((out == NULL) || (i >= od_table_count())) {
        return false;
    }
    *out = &k_od_rows[i];
    return true;
}

IOLINK_NOINLINE const od_table_row_t* od_table_find_row(uint16_t index)
{
    /* 内建表每个索引只有一行，且该行的 subindex 恒为 0：任何请求子索引都
     * 落到这一行，子索引上界由 od_subindex_allowed() 判定（与拆分前一致）。
     *
     * 表按 index 严格升序（`tests/test_od_app.c` 有回归）；二分因此不需要
     * 生成索引表，也不需要重排或兜底路径。 */
    size_t lo = 0U;
    size_t hi = od_table_count();

    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) / 2U);
        const uint16_t mid_index = k_od_rows[mid].index;
        if (mid_index == index) {
            return &k_od_rows[mid];
        }
        if (mid_index < index) {
            lo = mid + 1U;
        }
        else {
            hi = mid;
        }
    }
    return NULL;
}

bool od_table_find(uint16_t index, uint8_t subindex, iolink_od_entry_t* out)
{
    (void) subindex;

    if (out == NULL) {
        return false;
    }
    const od_table_row_t* row = od_table_find_row(index);
    if (row == NULL) {
        return false;
    }
    od_table_materialize(row, out);
    return true;
}
