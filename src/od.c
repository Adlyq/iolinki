/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file od.c
 * @brief 对象字典表、datatype codec 与参数值访问层。
 * @ingroup iolinki_od
 */

#include "iolinki/od.h"
#include "iolinki/protocol.h"
#include "od_internal.h"

#include <string.h>

/* -------------------------------------------------------------------------
 * datatype codec 表：长度/字节序/原生范围的唯一实现
 * ------------------------------------------------------------------------- */

static const iolink_od_codec_t k_od_codecs[IOLINK_OD_DT_COUNT] = {
    {1U, 0xFFU},       /* U8 */
    {2U, 0xFFFFU},     /* U16 */
    {4U, 0xFFFFFFFFU}, /* U32 */
    {1U, 0x01U},       /* Bool */
    {0U, 0xFFFFFFFFU}, /* OctetString（变长） */
};

/* -------------------------------------------------------------------------
 * 标准对象表：强制索引与厂商错误统计的唯一事实源
 *
 * 表项顺序即 DS 参数集的序列化顺序（标签在前，与既有镜像一致）。
 * 0x0004-0x000B、0x001C-0x001F 为 Table B.8 保留索引，不建表项，
 * 因此读/写自然落到 IDX_NOT_AVAIL。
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
     .access = IOLINK_OD_ACCESS_RW_LOCKED,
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

    /* 0x0040：厂商错误统计（4 个大端计数器）。 */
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
};

#define OD_TABLE_COUNT (sizeof(k_od_table) / sizeof(k_od_table[0]))

const iolink_od_codec_t* IOLINK_NULLABLE iolink_od_codec(uint8_t datatype)
{
    if (datatype >= (uint8_t) IOLINK_OD_DT_COUNT) {
        return NULL;
    }
    return &k_od_codecs[datatype];
}

size_t iolink_od_count(void)
{
    return OD_TABLE_COUNT;
}

uint8_t od_entry_access(const iolink_od_entry_t* entry)
{
    if (entry == NULL) {
        return 0U;
    }
    /* STORAGE 与内建项保存完整权限掩码（内建项的 backend 字段不参与判定，
     * 它们由 handler 标识）。 */
    if ((entry->handler != (uint8_t) IOLINK_OD_HANDLER_NONE) ||
        (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE)) {
        return entry->access;
    }
    /* 应用 HANDLER 项：access 只承载锁策略，方向由 callbacks 推导。 */
    uint8_t access = (uint8_t) (entry->access & IOLINK_OD_ACCESS_LOCK_PARAM);

    if (entry->u.handler.read != NULL) {
        access |= IOLINK_OD_ACCESS_READ;
    }
    if (entry->write_semantics == (uint8_t) IOLINK_OD_WRITE_TRIGGER) {
        /* TRIGGER 的动作就是 on_change；write 后端不参与（矛盾描述由自检拒绝）。 */
        if (entry->on_change != NULL) {
            access |= IOLINK_OD_ACCESS_WRITE;
        }
    }
    else if (entry->u.handler.write != NULL) {
        access |= IOLINK_OD_ACCESS_WRITE;
    }
    return access;
}

const iolink_od_entry_t* IOLINK_NULLABLE iolink_od_at(size_t i)
{
    return (i < OD_TABLE_COUNT) ? &k_od_table[i] : NULL;
}

/** @brief 在给定表中查找表项：精确子索引优先，否则 sub 0 表项兜底。 */
static const iolink_od_entry_t* od_find_in(const iolink_od_entry_t* entries, size_t count,
                                           uint16_t index, uint8_t subindex)
{
    const iolink_od_entry_t* fallback = NULL;

    if (entries == NULL) {
        return NULL;
    }
    for (size_t i = 0U; i < count; i++) {
        if (entries[i].index != index) {
            continue;
        }
        if (entries[i].subindex == subindex) {
            return &entries[i];
        }
        if ((entries[i].subindex == 0U) && (fallback == NULL)) {
            fallback = &entries[i];
        }
    }
    return fallback;
}

const iolink_od_entry_t* IOLINK_NULLABLE
iolink_od_find_app(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index, uint8_t subindex)
{
    return (app != NULL) ? od_find_in(app->entries, app->count, index, subindex) : NULL;
}

/** @brief 索引是否属于设备专用范围（B.2.27 Preferred / Extended Index）。 */
static bool od_index_is_device_specific(uint16_t index)
{
    return ((index >= 0x0040U) && (index <= 0x00FEU)) || (index >= 0x0100U);
}

/** @brief 应用可提供的标准数据索引（三个标签 0x0018-0x001A）。 */
static bool od_index_is_app_owned(uint16_t index)
{
    return (index >= IOLINK_IDX_APPLICATION_TAG) && (index <= IOLINK_IDX_LOCATION_TAG);
}

const iolink_od_entry_t* IOLINK_NULLABLE iolink_od_find(const iolink_od_app_t* IOLINK_NULLABLE app,
                                                        uint16_t index, uint8_t subindex)
{
    const iolink_od_entry_t* entry;

    if (od_index_is_device_specific(index) || od_index_is_app_owned(index)) {
        /* 设备专用索引由产品定义，标签数据也归应用：应用表优先，标准表里
         * 同索引的内建厂商扩展（如 0x0040 错误统计）只作回落。 */
        entry = iolink_od_find_app(app, index, subindex);
        if (entry == NULL) {
            entry = od_find_in(k_od_table, OD_TABLE_COUNT, index, subindex);
        }
    }
    else {
        /* 规范固定索引不允许被应用表覆盖。 */
        entry = od_find_in(k_od_table, OD_TABLE_COUNT, index, subindex);
        if (entry == NULL) {
            entry = iolink_od_find_app(app, index, subindex);
        }
    }
    return entry;
}

/**
 * @brief 请求子索引是否落在表项声明的元素范围内。
 *
 * 表项声明了显式非零 `subindex` 时，它描述的就是该元素本身：
 * `max_subindex == 0` 的语义是"没有额外元素"，不是"连自己都不可访问"。
 * 只有以 sub 0 为基的多元素表项才把 `0..max_subindex` 当作合法范围。
 */
bool od_subindex_allowed(const iolink_od_entry_t* IOLINK_NULLABLE entry, uint8_t subindex)
{
    if (entry == NULL) {
        return false;
    }
    if (subindex == entry->subindex) {
        return true;
    }
    return (entry->subindex == 0U) && (subindex <= entry->max_subindex);
}

size_t iolink_od_ds_count(void)
{
    size_t n = 0U;

    for (size_t i = 0U; i < OD_TABLE_COUNT; i++) {
        if ((k_od_table[i].storage & IOLINK_OD_STORAGE_DS) != 0U) {
            n++;
        }
    }
    return n;
}

const iolink_od_entry_t* IOLINK_NULLABLE iolink_od_ds_at(size_t i)
{
    size_t seen = 0U;

    for (size_t j = 0U; j < OD_TABLE_COUNT; j++) {
        if ((k_od_table[j].storage & IOLINK_OD_STORAGE_DS) == 0U) {
            continue;
        }
        if (seen == i) {
            return &k_od_table[j];
        }
        seen++;
    }
    return NULL;
}

size_t iolink_od_ds_count_app(const iolink_od_app_t* IOLINK_NULLABLE app)
{
    if (app == NULL) {
        return 0U;
    }
    size_t n = 0U;

    for (size_t i = 0U; i < app->count; i++) {
        if ((app->entries[i].storage & IOLINK_OD_STORAGE_DS) != 0U) {
            n++;
        }
    }
    return n;
}

const iolink_od_entry_t* IOLINK_NULLABLE
iolink_od_ds_at_app(const iolink_od_app_t* IOLINK_NULLABLE app, size_t i)
{
    size_t seen = 0U;

    if (app == NULL) {
        return NULL;
    }
    for (size_t j = 0U; j < app->count; j++) {
        if ((app->entries[j].storage & IOLINK_OD_STORAGE_DS) == 0U) {
            continue;
        }
        if (seen == i) {
            return &app->entries[j];
        }
        seen++;
    }
    return NULL;
}

bool iolink_od_is_ds(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index, uint8_t subindex)
{
    /* DS 成员判断用与普通查表完全相同的解析：两套优先级会让"能读到"
     * 与"属于 DS"在同一索引上给出不同答案。 */
    const iolink_od_entry_t* entry = iolink_od_find(app, index, subindex);

    return (entry != NULL) && ((entry->storage & IOLINK_OD_STORAGE_DS) != 0U) &&
           (entry->subindex == subindex);
}

iolink_result_t iolink_od_decode(const iolink_od_entry_t* entry, const uint8_t* data, size_t len,
                                 uint32_t* value)
{
    const iolink_od_codec_t* codec;

    if ((entry == NULL) || (value == NULL) || (data == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    codec = iolink_od_codec(entry->datatype);
    if ((codec == NULL) || (codec->len == 0U)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (len < (size_t) codec->len) {
        /* 长度不足与超长是两个不同的错误码（Table C.1）。 */
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
    }
    if (len > (size_t) codec->len) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    }

    uint32_t decoded = 0U;
    for (size_t i = 0U; i < len; i++) {
        decoded = (decoded << 8U) | (uint32_t) data[i];
    }
    if ((decoded < entry->range_min) || (decoded > entry->range_max)) {
        /* 唯一的范围错误码来源。 */
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
    }
    *value = decoded;
    return iolink_result_ok(codec->len);
}

iolink_result_t iolink_od_encode(const iolink_od_entry_t* entry, uint32_t value, uint8_t* out,
                                 size_t cap)
{
    const iolink_od_codec_t* codec;

    if ((entry == NULL) || (out == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    codec = iolink_od_codec(entry->datatype);
    if ((codec == NULL) || (codec->len == 0U)) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if ((cap < (size_t) codec->len) || (value > codec->max)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    for (uint8_t i = 0U; i < codec->len; i++) {
        out[i] = (uint8_t) (value >> (8U * (uint32_t) ((codec->len - 1U) - i)));
    }
    return iolink_result_ok(codec->len);
}

iolink_result_t iolink_od_check_value(const iolink_od_entry_t* entry,
                                      iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data,
                                      size_t len)
{
    if (entry == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if ((data == NULL) && (len > 0U)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }

    if (entry->datatype != (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        uint32_t ignored = 0U;
        const iolink_result_t decoded = iolink_od_decode(entry, data, len, &ignored);
        if (!iolink_result_succeeded(decoded)) {
            return decoded;
        }
    }
    else if ((entry->block_len > 0U) && (len > (size_t) entry->block_len)) {
        /* 块长度上限：与 DS 下载路径的 max_len 判定保持同一错误码。
           block_len == 0 表示变长且无上限（只读数组对象）。 */
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
    }
    if (entry->validate != NULL) {
        return entry->validate(self, entry, data, len);
    }
    return iolink_result_ok((uint16_t) len);
}

iolink_result_t iolink_od_default(const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    if ((entry == NULL) || (out == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        if (entry->block_default == NULL) {
            return iolink_result_ok(0U);
        }
        if (cap < (size_t) entry->block_len) {
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
        (void) memcpy(out, entry->block_default, entry->block_len);
        return iolink_result_ok(entry->block_len);
    }
    return iolink_od_encode(entry, entry->scalar_default, out, cap);
}

/**
 * @brief STORAGE 字节串的长度是否在协议上限与真实容量之内。
 *
 * 两个上界互相独立，都适用：
 *  - `block_len > 0`：协议长度上限（`0` = 只读数组对象，无协议上限）；
 *  - `capacity`：应用声明的缓冲真实容量。它**必须**由应用给出：`0` 不是
 *    "无限制"，而是缺失容量描述，调用方先按配置错误拒绝。
 *
 * 比较统一在 `size_t` 上做，避免 `uint8_t` 提升后被截断。这些是可变长度
 * 的运行期检查，与 `IOLINK_FEATURE_VALIDATE` 无关。
 */
static bool od_bytes_len_ok(const iolink_od_entry_t* entry, size_t len)
{
    if ((entry->block_len > 0U) && (len > (size_t) entry->block_len)) {
        return false;
    }
    return len <= entry->capacity;
}

/** @brief 从 STORAGE 表项的应用变量复制线上字节。 */
static iolink_result_t od_storage_read(const iolink_od_entry_t* entry, uint8_t* out, size_t cap)
{
    const uint8_t* value = entry->u.storage.value;

    if (value == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        if (entry->u.storage.str_len == NULL) {
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
        const size_t n = (size_t) *entry->u.storage.str_len;
        if (!od_bytes_len_ok(entry, n)) {
            /* 当前长度是可变状态：超界即显式失败，不截断成 block_len。 */
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
        }
        if (n > cap) {
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
        }
        if (n > 0U) {
            (void) memcpy(out, value, n);
        }
        return iolink_result_ok((uint16_t) n);
    }
    const iolink_od_codec_t* codec = iolink_od_codec(entry->datatype);
    if ((codec == NULL) || (cap < (size_t) codec->len)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    uint32_t raw = 0U;
    (void) memcpy(&raw, value, codec->len);
    return iolink_od_encode(entry, raw, out, cap);
}

/** @brief 把已校验的线上字节写入 STORAGE 表项的应用变量。 */
static iolink_result_t od_storage_apply(const iolink_od_entry_t* entry, const uint8_t* data,
                                        size_t len)
{
    if (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        if (entry->u.storage.str_len == NULL) {
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
        if (!od_bytes_len_ok(entry, len) || (len > (size_t) UINT8_MAX)) {
            /* 长度必须在写缓冲之前就通过全部边界检查：否则既越界写又
             * 在把 len 落到 `uint8_t` 长度字段时截断。 */
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
        }
        if (len > 0U) {
            (void) memcpy(entry->u.storage.value, data, len);
        }
        *entry->u.storage.str_len = (uint8_t) len;
        return iolink_result_ok(0U);
    }
    uint32_t raw = 0U;
    const iolink_result_t decoded = iolink_od_decode(entry, data, len, &raw);
    if (!iolink_result_succeeded(decoded)) {
        return decoded;
    }
    const iolink_od_codec_t* codec = iolink_od_codec(entry->datatype);
    if (codec == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    (void) memcpy(entry->u.storage.value, &raw, codec->len);
    return iolink_result_ok(0U);
}

/**
 * @brief 写入 STORAGE 表项，成功后通知 on_change。
 *
 * 写入一经应用即生效；on_change 只是提交后通知，不参与写入结果。
 */
static iolink_result_t od_storage_write(const iolink_od_entry_t* entry,
                                        iolink_app_t* IOLINK_NULLABLE self, const uint8_t* data,
                                        size_t len)
{
    if (entry->u.storage.value == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        if (entry->u.storage.str_len == NULL) {
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
    }
    else if (iolink_od_codec(entry->datatype) == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }

    const iolink_result_t result = od_storage_apply(entry, data, len);
    if (!iolink_result_succeeded(result)) {
        return result;
    }
    if (entry->on_change != NULL) {
        entry->on_change(self, entry, data, len);
    }
    return iolink_result_ok(0U);
}

iolink_result_t iolink_od_read_value(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                                     uint8_t subindex, uint8_t* out, size_t cap)
{
    /* 必需绑定缺失在触碰任何应用变量/钩子之前显式失败。目标为 NULL 是
     * 声明允许的无实例值，不是缺失。 */
    if ((ctx == NULL) || (ctx->self_ref == NULL) || (entry == NULL) || (out == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    /* 子索引契约由 OD 层自己保证：调用方不必先查 max_subindex。 */
    if (!od_subindex_allowed(entry, subindex)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    /* 方向检查必须留在共享核心里：设备级 API 与 DS 直接复用本函数，不再
     * 经过 ISDU 的外层判定。ISDU 目前也会先查一次（`isdu_entry_allowed`），
     * 但两处对同一方向的拒绝码相同（0x23），只是双重保险，不产生分歧。 */
    if ((od_entry_access(entry) & IOLINK_OD_ACCESS_READ) == 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    }
    iolink_app_t* IOLINK_NULLABLE self = *ctx->self_ref;

    iolink_result_t result;
    if (entry->handler == (uint8_t) IOLINK_OD_HANDLER_NONE) {
        if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) {
            result = od_storage_read(entry, out, cap);
        }
        else if ((entry->backend == (uint8_t) IOLINK_OD_BACKEND_HANDLER) && (ctx->app != NULL) &&
                 (entry->u.handler.read != NULL)) {
            result = entry->u.handler.read(self, entry, out, cap);
        }
        else {
            return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
        }
    }
    else {
        /* 内建处理器（事件/诊断/标识/直接参数）由 ISDU 层执行。 */
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (!iolink_result_succeeded(result)) {
        return result;
    }
    if (entry->datatype != (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        const iolink_od_codec_t* codec = iolink_od_codec(entry->datatype);
        if ((codec == NULL) || (result.len != codec->len)) {
            /* 后端返回的线长必须与表项 codec 一致。 */
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
    }
    else if (result.len > cap) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    return result;
}

iolink_result_t iolink_od_write_value(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                                      uint8_t subindex, const uint8_t* data, size_t len)
{
    if ((ctx == NULL) || (ctx->self_ref == NULL) || (entry == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (!od_subindex_allowed(entry, subindex)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    /* 方向检查必须留在共享核心里（见 `iolink_od_read_value`）。只写对象
     * 的写请求在这里仍然通过；只读对象的写请求由 ISDU 外层与这里各拒一次，
     * 两者都是 0x23。 */
    if ((od_entry_access(entry) & IOLINK_OD_ACCESS_WRITE) == 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    }

    iolink_app_t* IOLINK_NULLABLE self = *ctx->self_ref;
    iolink_result_t result = iolink_od_check_value(entry, self, data, len);

    if (!iolink_result_succeeded(result)) {
        return result;
    }

    if (entry->write_semantics == (uint8_t) IOLINK_OD_WRITE_TRIGGER) {
        /* 触发语义：值不保存，动作本身由 on_change 实现。 */
        if (entry->on_change == NULL) {
            return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
        }
        entry->on_change(self, entry, data, len);
        return iolink_result_ok(0U);
    }

    if (entry->handler == (uint8_t) IOLINK_OD_HANDLER_NONE) {
        if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) {
            return od_storage_write(entry, self, data, len);
        }
        if ((entry->backend != (uint8_t) IOLINK_OD_BACKEND_HANDLER) || (ctx->app == NULL) ||
            (entry->u.handler.write == NULL)) {
            return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
        }
        result = entry->u.handler.write(self, entry, subindex, data, len);
    }
    else {
        /* 内建处理器（SystemCommand/DataStorage/事件/诊断）由 ISDU 层执行。 */
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (!iolink_result_succeeded(result)) {
        return result;
    }
    if (entry->on_change != NULL) {
        entry->on_change(self, entry, data, len);
    }
    return iolink_result_ok(0U);
}

iolink_result_t iolink_od_restore_value(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                                        uint8_t subindex, const uint8_t* data, size_t len)
{
    if ((ctx == NULL) || (ctx->self_ref == NULL) || (entry == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (!od_subindex_allowed(entry, subindex)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    if (entry->handler != (uint8_t) IOLINK_OD_HANDLER_NONE) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) {
        return od_storage_apply(entry, data, len);
    }
    if ((entry->backend == (uint8_t) IOLINK_OD_BACKEND_HANDLER) && (ctx->app != NULL) &&
        (entry->u.handler.write != NULL)) {
        return entry->u.handler.write(*ctx->self_ref, entry, subindex, data, len);
    }
    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
}

/**
 * @brief 把一条 STORAGE 表项写回它的出厂默认值。
 *
 * 复位不是"主站写一个值"：默认值来自表项自己声明的 `scalar_default`，是构造时
 * 就确定的常量，所以**跳过应用自己的 `validate` 钩子**（它存在的意义是审查
 * 主站送来的值）。但 datatype codec 的长度与范围检查仍然生效——`od_storage_write`
 * 走 `iolink_od_decode()`，与 `iolink_ds_factory_reset()` 同一口径。默认值越界
 * 意味着表项自相矛盾，此时复位失败是正确结果（`IOLINK_FEATURE_VALIDATE` 开启时
 * 初始化自检本就会用 `OD_VALIDATE_ERR_DEFAULT_RANGE` 拒绝它）。
 *
 * `OctetString` 只把长度置 0（空串），**不**写 `block_default`：表项里的
 * `block_len` 是容量上限而不是默认值长度，库无从知道"默认内容有多长"；需要
 * 恢复具体默认字节的应用在 `reset` 钩子里做。
 */
static iolink_result_t od_reset_entry_to_default(const iolink_od_ctx_t* ctx,
                                                 const iolink_od_entry_t* entry)
{
    iolink_app_t* IOLINK_NULLABLE self = *ctx->self_ref;

    if (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        /* 空串：长度置 0，缓冲区内容保持原样（OD 的约定是"长度即有效字节数"，
         * 不给调用方一个必须清零的缓冲区）。 */
        return od_storage_write(entry, self, NULL, 0U);
    }

    uint8_t wire[4] = {0U};
    const iolink_result_t encoded =
        iolink_od_encode(entry, entry->scalar_default, wire, sizeof(wire));
    if (!iolink_result_succeeded(encoded)) {
        return encoded;
    }
    return od_storage_write(entry, self, wire, encoded.len);
}

iolink_result_t iolink_od_reset_app(const iolink_od_app_t* IOLINK_NULLABLE app,
                                    iolink_app_t* IOLINK_NULLABLE self)
{
    if (app == NULL) {
        return iolink_result_ok(0U);
    }
    if ((app->entries == NULL) && (app->count > 0U)) {
        /* 畸形表：与 `od_find_in()` 等入口一致，显式失败而不是解引用空指针。 */
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }

    const iolink_od_ctx_t ctx = {.app = app, .self_ref = &self};
    iolink_result_t first_error = iolink_result_ok(0U);

    /* 库能复位的是 STORAGE 后端且**不属于 DS 集合**的表项——也就是
     * `IOLINK_OD_STORAGE_VOLATILE` 参数：它们的默认值写在表项里，但主站无法
     * 通过 DS 备份/恢复它们。DS 集合（`IOLINK_OD_STORAGE_DS`）由
     * `iolink_ds_factory_reset()` 负责，此处跳过——否则同一条表项会被写两次、
     * `on_change` 触发两次。
     *
     * 另外两类即使满足上面的形状也不碰：
     *  - `IOLINK_OD_WRITE_TRIGGER`：该语义是"值不保存、动作由 `on_change`
     *    实现"（例如示教）。复位时写默认值会让工厂复位凭空执行一次动作。
     *  - 不可写的表项（`IOLINK_OD_ACCESS_RO`）：主站也无法写它，它不是"可复位
     *    的参量"，复位成默认值只会破坏应用维护的内容。
     *
     * `HANDLER` 后端（计算型对象）不归库：默认值只存在于应用的实现里，交给
     * `reset` 钩子；内建处理器表项由 ISDU 层的复位步骤处理，不经过这里。
     *
     * 逐项继续：某个表项失败不回滚已生效的，也不阻止其余表项复位；返回第一个
     * 错误（与 `iolink_ds_factory_reset()` 同一取舍）。 */
    for (size_t i = 0U; i < app->count; i++) {
        const iolink_od_entry_t* entry = &app->entries[i];
        if ((entry->storage & IOLINK_OD_STORAGE_DS) != 0U) {
            continue;
        }
        if ((entry->backend != (uint8_t) IOLINK_OD_BACKEND_STORAGE) ||
            (entry->handler != (uint8_t) IOLINK_OD_HANDLER_NONE)) {
            continue;
        }
        if (entry->write_semantics == (uint8_t) IOLINK_OD_WRITE_TRIGGER) {
            continue;
        }
        if ((od_entry_access(entry) & IOLINK_OD_ACCESS_WRITE) == 0U) {
            continue;
        }
        const iolink_result_t written = od_reset_entry_to_default(&ctx, entry);
        if (!iolink_result_succeeded(written) && (first_error.code == 0)) {
            first_error = written;
        }
    }

    if (app->reset == NULL) {
        /* 没有需要钩子复位的表项。 */
        return first_error;
    }
    const iolink_result_t hooked = app->reset(self, app);
    if (!iolink_result_succeeded(hooked) && (first_error.code == 0)) {
        first_error = hooked;
    }
    return first_error;
}

/* -------------------------------------------------------------------------
 * 应用表自检：宏只能查常量交叉关系，指针关系在这里一次走表检查
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_VALIDATE

/**
 * @brief Table B.8 的保留索引区间与保留值。
 *
 * 标准表不为它们建表项，应用表占用只会让表项不可达；显式判断是为了给出
 * 明确的诊断，而不是依赖查表落空后在运行期返回 `IDX_NOT_AVAIL`。
 */
static bool od_index_is_reserved(uint16_t index)
{
    return ((index >= 0x0004U) && (index <= 0x000BU)) ||
           ((index >= 0x001CU) && (index <= 0x001FU)) || (index == 0x00FFU);
}

/** @brief 单个应用表项的自检；返回 0 或第一个问题。 */
static int od_validate_entry(const iolink_od_entry_t* entry)
{
    const uint8_t access = od_entry_access(entry);
    const bool writable = (access & IOLINK_OD_ACCESS_WRITE) != 0U;
    const bool trigger = (entry->write_semantics == (uint8_t) IOLINK_OD_WRITE_TRIGGER);

    if (entry->handler != (uint8_t) IOLINK_OD_HANDLER_NONE) {
        /* 应用表项只能使用自己的后端，不能复用内建处理器。 */
        return OD_VALIDATE_ERR_HANDLER_NONE;
    }
    if (entry->datatype >= (uint8_t) IOLINK_OD_DT_COUNT) {
        return OD_VALIDATE_ERR_DATATYPE;
    }
    if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) {
        /* STORAGE 的 access 是完整权限掩码，合法集与
         * IOLINK_OD_DETAIL_ACCESS_MASK_OK 完全相同：1/2/3/6/7。 */
        const uint8_t direction =
            (uint8_t) (entry->access & (uint8_t) (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE));
        const uint8_t known = (uint8_t) (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE |
                                         IOLINK_OD_ACCESS_LOCK_PARAM);

        if ((entry->access & (uint8_t) ~known) != 0U) {
            return OD_VALIDATE_ERR_ACCESS_BITS;
        }
        if ((direction != (uint8_t) IOLINK_OD_ACCESS_READ) &&
            (direction != (uint8_t) IOLINK_OD_ACCESS_WRITE) &&
            (direction != (uint8_t) IOLINK_OD_ACCESS_RW)) {
            return OD_VALIDATE_ERR_ACCESS_BITS;
        }
        if (((entry->access & IOLINK_OD_ACCESS_LOCK_PARAM) != 0U) &&
            ((entry->access & IOLINK_OD_ACCESS_WRITE) == 0U)) {
            /* Table B.2.4 的锁保护的是写访问；只读对象上加锁是死属性。 */
            return OD_VALIDATE_ERR_LOCK_BITS;
        }
    }
    else if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_HANDLER) {
        /* 应用 HANDLER 的 access 只承载锁策略，方向由 callbacks 推导。 */
        if ((entry->access & (uint8_t) ~IOLINK_OD_ACCESS_LOCK_PARAM) != 0U) {
            return OD_VALIDATE_ERR_ACCESS_BITS;
        }
        if (trigger) {
            /* TRIGGER 的动作由 on_change 提供，写后端不参与：绑定了永不执行的
             * write 是矛盾描述，而不是"多配了一层"。这里先于通用的无方向
             * 检查，让"TRIGGER 缺动作"得到比 ACCESS 更具体的原因。 */
            if (entry->u.handler.write != NULL) {
                return OD_VALIDATE_ERR_TRIGGER_WRITE;
            }
            if (entry->on_change == NULL) {
                return OD_VALIDATE_ERR_TRIGGER_ACTION;
            }
        }
    }
    if ((access & (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE)) == 0U) {
        /* 推导后没有任何有效方向（STORAGE 的 access 为空，或 HANDLER 既无
         * read 也无 write；TRIGGER 的缺动作已由上面更具体的码报告）。
         * 这条保持既有语义与既有错误码。 */
        return OD_VALIDATE_ERR_ACCESS;
    }
    if ((entry->write_semantics != (uint8_t) IOLINK_OD_WRITE_STORE) &&
        (entry->write_semantics != (uint8_t) IOLINK_OD_WRITE_VOLATILE) &&
        (entry->write_semantics != (uint8_t) IOLINK_OD_WRITE_TRIGGER)) {
        return OD_VALIDATE_ERR_SEMANTICS;
    }
    if ((entry->storage & (uint8_t) (~IOLINK_OD_STORAGE_DS)) != 0U) {
        return OD_VALIDATE_ERR_STORAGE_BITS;
    }
    if (trigger && (entry->storage != 0U)) {
        return OD_VALIDATE_ERR_TRIGGER_STORAGE;
    }
    /* DS 镜像与 Index_List 只覆盖表项自己声明的 `subindex`，不会枚举 sub1..n；
     * 声明多子索引会让下载期才暴露 0x11、备份也不完整。这条与后端无关，
     * 因此先于 STORAGE 的多子索引规则报告。 */
    if (((entry->storage & IOLINK_OD_STORAGE_DS) != 0U) && (entry->max_subindex > 0U)) {
        return OD_VALIDATE_ERR_DS_SUBINDEX;
    }
    if ((entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) && (entry->max_subindex > 0U)) {
        /* STORAGE 不区分元素：多个子索引会映射到同一个变量。 */
        return OD_VALIDATE_ERR_SUBINDEX;
    }
    if (writable && (entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) &&
        (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) && (entry->block_len == 0U)) {
        /* STORAGE 字节串的写入直接落到应用缓冲，没有上限会越界。 */
        return OD_VALIDATE_ERR_BYTES_UNBOUNDED;
    }
    if (!writable && ((entry->on_change != NULL) || (entry->validate != NULL))) {
        /* 只读对象永远走不到写路径，钩子是死配置。 */
        return OD_VALIDATE_ERR_RO_HOOK;
    }
    if (entry->datatype != (uint8_t) IOLINK_OD_DT_OCTET_STRING) {
        if (entry->range_min > entry->range_max) {
            return OD_VALIDATE_ERR_RANGE;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_BOOL) &&
            (entry->range_min > 1U || entry->range_max > 1U)) {
            /* BooleanT 的 codec 上限是 1：再宽的范围会让写接受、读/复位失败。 */
            return OD_VALIDATE_ERR_BOOL_RANGE;
        }
        /* TRIGGER 的默认值不参与值存储，只要求能被 uint32_t 字段表示；
         * 对它施加值域约束会误拒 Teach 一类 low = high = 1 而默认 0 的描述。 */
        if (!trigger && (entry->scalar_default < entry->range_min)) {
            return OD_VALIDATE_ERR_DEFAULT_RANGE;
        }
        if (!trigger && (entry->scalar_default > entry->range_max)) {
            return OD_VALIDATE_ERR_DEFAULT_RANGE;
        }
    }
    if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_STORAGE) {
        if (entry->u.storage.value == NULL) {
            return OD_VALIDATE_ERR_STORAGE_NULL;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) &&
            (entry->u.storage.str_len == NULL)) {
            return OD_VALIDATE_ERR_STORAGE_NULL;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) && (entry->capacity == 0U)) {
            /* 容量是字节串访问的硬上界，运行期不能把 0 当作"无限"外推。 */
            return OD_VALIDATE_ERR_CAPACITY;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) && (entry->block_len > 0U) &&
            ((size_t) entry->block_len > entry->capacity)) {
            /* 协议上限超过真实容量：合法写入会越过应用缓冲。 */
            return OD_VALIDATE_ERR_CAPACITY;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) &&
            (entry->u.storage.str_len != NULL) &&
            ((size_t) *entry->u.storage.str_len > entry->capacity)) {
            /* 初始当前长度是固化数据的一部分：超界说明表项自相矛盾。 */
            return OD_VALIDATE_ERR_INITIAL_LEN;
        }
        if ((entry->datatype == (uint8_t) IOLINK_OD_DT_OCTET_STRING) &&
            (entry->u.storage.str_len != NULL) && (entry->block_len > 0U) &&
            ((size_t) *entry->u.storage.str_len > (size_t) entry->block_len)) {
            return OD_VALIDATE_ERR_INITIAL_LEN;
        }
    }
    else if (entry->backend == (uint8_t) IOLINK_OD_BACKEND_HANDLER) {
        if (((access & IOLINK_OD_ACCESS_READ) != 0U) && (entry->u.handler.read == NULL)) {
            return OD_VALIDATE_ERR_HANDLER_READ;
        }
        if (!trigger && writable && (entry->u.handler.write == NULL)) {
            /* STORE/VOLATILE 的写权限就来自 write 后端；TRIGGER 不看它。 */
            return OD_VALIDATE_ERR_HANDLER_WRITE;
        }
    }
    else {
        return OD_VALIDATE_ERR_BACKEND;
    }
    return OD_VALIDATE_OK;
}

int od_validate_app(const iolink_od_app_t* app)
{
    if (app == NULL) {
        return OD_VALIDATE_OK;
    }
    if ((app->entries == NULL) && (app->count > 0U)) {
        return OD_VALIDATE_ERR_TABLE;
    }
    for (size_t i = 0U; i < app->count; i++) {
        const iolink_od_entry_t* entry = &app->entries[i];
        const int rc = od_validate_entry(entry);

        if (od_index_is_reserved(entry->index)) {
            /* Table B.8 保留区：先于一般标准索引判定，给出明确原因。 */
            return OD_VALIDATE_ERR_RESERVED_INDEX;
        }
        if ((entry->index < 0x0040U) && !od_index_is_app_owned(entry->index)) {
            /* 规范固定索引不允许被应用表占用；应用项在那里不可达。
               例外：三个标签（0x0018-0x001A）的数据归应用。 */
            return OD_VALIDATE_ERR_STD_INDEX;
        }
        if (rc != OD_VALIDATE_OK) {
            return rc;
        }
        for (size_t j = 0U; j < i; j++) {
            if ((app->entries[j].index == entry->index) &&
                (app->entries[j].subindex == entry->subindex)) {
                return OD_VALIDATE_ERR_DUPLICATE;
            }
        }
    }
    return OD_VALIDATE_OK;
}

#endif /* IOLINK_FEATURE_VALIDATE */
