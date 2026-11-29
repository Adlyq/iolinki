/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file od_table.c
 * @brief 标准对象表的唯一事实源（数据 + 只读访问器）。
 * @ingroup iolinki_od
 *
 * 表本身是常量数据；查表/优先级/枚举逻辑在 od.c。这里只提供两个访问器，
 * 使表数据与访问层分开，按索引取用也不依赖表在哪个翻译单元里。
 */

#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "od_internal.h"

/* -------------------------------------------------------------------------
 * 标准对象表：强制索引与厂商错误统计的唯一事实源
 * ------------------------------------------------------------------------- */

static const iolink_od_entry_t k_od_table[] = {
    /* 0x0000/0x0001：Direct Parameter page 1/2（16 字节映像，sub 0..16）。 */
    {.index = IOLINK_IDX_DIRECT_PARAMETERS_1,
     .subindex = 0U,
     .max_subindex = 16U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_DIRECT_PARAM_1,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 16U,
     .capacity = 0U,
     .name = "DirectParameters_1"},
    {.index = IOLINK_IDX_DIRECT_PARAMETERS_2,
     .subindex = 0U,
     .max_subindex = 16U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = OD_ACCESS_RW_LOCKED_IF_BUILT,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_DIRECT_PARAM_2,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 16U,
     .capacity = 0U,
     .name = "DirectParameters_2"},

    /* 0x0002：只写命令对象；写入是触发语义，值不保存。 */
    {.index = IOLINK_IDX_SYSTEM_COMMAND,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_U8,
     .access = IOLINK_OD_ACCESS_WO,
     .write_semantics = IOLINK_OD_WRITE_TRIGGER,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_SYSTEM_COMMAND,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .range_min = 0U,
     .range_max = 0xFFU,
     .scalar_default = 0U,
     .block_default = NULL,
     .name = "SystemCommand"},

    /* 0x0003：DataStorage 记录；子索引由处理器校验（0..5）。 */
    {.index = IOLINK_IDX_DATA_STORAGE,
     .subindex = 0U,
     .max_subindex = 0xFFU,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RW,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_DATA_STORAGE,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .name = "DataStorage"},

#if IOLINK_FEATURE_ACCESS_LOCKS
    /* 0x000C：访问锁本身不受 Parameter 锁保护。 */
    {.index = IOLINK_IDX_DEVICE_ACCESS_LOCKS,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_U16,
     .access = IOLINK_OD_ACCESS_RW,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_ACCESS_LOCKS,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .range_min = 0U,
     .range_max = 0xFFFFU,
     .scalar_default = 0U,
     .block_default = NULL,
     .name = "DeviceAccessLocks"},
#endif /* IOLINK_FEATURE_ACCESS_LOCKS */

    /* 0x000D：ProfileCharacteristic 为 UIntegerT16 的 ArrayT（sub 0/1）。
       子索引边界由处理器校验：未配置 Profile 时优先回答 IDX_NOT_AVAIL。 */
    {.index = IOLINK_IDX_PROFILE_CHARACTERISTIC,
     .subindex = 0U,
     .max_subindex = 0xFFU,
     .datatype = IOLINK_OD_DT_U16,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_PROFILE,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .range_max = 0xFFFFU,
     .name = "ProfileCharacteristic"},

    /* 0x0010-0x0017：只读标识字符串。 */
    {.index = IOLINK_IDX_VENDOR_NAME,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "VendorName"},
    {.index = IOLINK_IDX_VENDOR_TEXT,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "VendorText"},
    {.index = IOLINK_IDX_PRODUCT_NAME,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "ProductName"},
    {.index = IOLINK_IDX_PRODUCT_ID,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "ProductID"},
    {.index = IOLINK_IDX_PRODUCT_TEXT,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "ProductText"},
    {.index = IOLINK_IDX_SERIAL_NUMBER,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 16U,
     .capacity = 0U,
     .name = "SerialNumber"},
    {.index = IOLINK_IDX_HARDWARE_REVISION,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "HardwareRevision"},
    {.index = IOLINK_IDX_FIRMWARE_REVISION,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 64U,
     .capacity = 0U,
     .name = "FirmwareRevision"},

    /* 0x001B：ProductURI 可选，取决于 Profile。 */
    {.index = IOLINK_IDX_PRODUCT_URI,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_IDENT_STRING,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 100U,
     .capacity = 0U,
     .name = "ProductURI"},

#if IOLINK_FEATURE_ERROR_COUNT
    /* 0x0020：ErrorCount（自复位以来的错误计数，2 字节）。 */
    {.index = IOLINK_IDX_ERROR_COUNT,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_U16,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_ERROR_COUNT,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .range_min = 0U,
     .range_max = 0xFFFFU,
     .scalar_default = 0U,
     .block_default = NULL,
     .name = "ErrorCount"},
#endif /* IOLINK_FEATURE_ERROR_COUNT */

    /* 0x0024：DeviceStatus（单字节）。 */
    {.index = IOLINK_IDX_DEVICE_STATUS,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_U8,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_DEVICE_STATUS,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .range_min = 0U,
     .range_max = 0xFFU,
     .scalar_default = 0U,
     .block_default = NULL,
     .name = "DeviceStatus"},

    /* 0x0025：DetailedDeviceStatus（3 字节条目的 ArrayT，子索引由处理器校验）。 */
    {.index = IOLINK_IDX_DETAILED_DEVICE_STATUS,
     .subindex = 0U,
     .max_subindex = 0xFFU,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_DETAILED_STATUS,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 0U,
     .capacity = 0U,
     .name = "DetailedDeviceStatus"},

    /* 0x0028/0x0029：最近一次有效的过程数据快照。 */
    {.index = IOLINK_IDX_PROCESS_DATA_INPUT,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_PD_INPUT,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 32U,
     .capacity = 0U,
     .name = "ProcessDataInput"},
    {.index = IOLINK_IDX_PROCESS_DATA_OUTPUT,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_PD_OUTPUT,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 32U,
     .capacity = 0U,
     .name = "ProcessDataOutput"},

#if IOLINK_FEATURE_ERROR_COUNT
    /* 0x0040：厂商错误统计（4 个大端计数器，与 0x0020 同一套 DLL 计数）。 */
    {.index = IOLINK_IDX_ERROR_STATS,
     .subindex = 0U,
     .max_subindex = 0U,
     .datatype = IOLINK_OD_DT_OCTET_STRING,
     .access = IOLINK_OD_ACCESS_RO,
     .write_semantics = IOLINK_OD_WRITE_VOLATILE,
     .storage = IOLINK_OD_STORAGE_VOLATILE,
     .handler = IOLINK_OD_HANDLER_ERROR_STATS,
     .backend = IOLINK_OD_BACKEND_HANDLER,
     .block_len = 16U,
     .capacity = 0U,
     .name = "VendorErrorStatistics"},
#endif /* IOLINK_FEATURE_ERROR_COUNT */
};

size_t od_table_count(void)
{
    return (sizeof(k_od_table) / sizeof(k_od_table[0]));
}

const iolink_od_entry_t* od_table_find(uint16_t index, uint8_t subindex)
{
    const iolink_od_entry_t* fallback = NULL;

    for (size_t i = 0U; i < od_table_count(); i++) {
        const iolink_od_entry_t* const entry = &k_od_table[i];
        if (entry->index != index) {
            continue;
        }
        if (entry->subindex == subindex) {
            return entry;
        }
        if ((fallback == NULL) && (entry->subindex == 0U)) {
            fallback = entry;
        }
    }
    return fallback;
}

const iolink_od_entry_t* od_table_at(size_t i)
{
    if (i >= od_table_count()) {
        return NULL;
    }
    return &k_od_table[i];
}
