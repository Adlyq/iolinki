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

const iolink_od_codec_t* IOLINK_NULLABLE iolink_od_codec(uint8_t datatype)
{
    if (datatype >= (uint8_t) IOLINK_OD_DT_COUNT) {
        return NULL;
    }
    return &k_od_codecs[datatype];
}

/**
 * @brief 合并命名空间的唯一判据：视图解析回入口本身。
 *
 * 标准行比较 `row` 指针，应用表项比较 `app` 指针。优先级规则只在
 * `od_find_view()` 里存在一份，枚举不另写判断。
 */
static bool od_view_is_self(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index,
                            uint8_t subindex, const iolink_od_entry_t* IOLINK_NULLABLE app_entry,
                            const od_table_row_t* IOLINK_NULLABLE row)
{
    od_entry_view_t view;

    if (!od_find_view(app, index, subindex, &view)) {
        return false;
    }
    if (app_entry != NULL) {
        return view.app == app_entry;
    }
    return view.row == row;
}

/**
 * @brief 遍历合并命名空间：返回入口总数，并可选取出第 @p wanted 个。
 *
 * 顺序固定：先标准表行序（subindex 传 0，标准行的 subindex 恒为 0），
 * 再应用表表序。不保证按索引排序。
 */
static size_t od_namespace_walk(const iolink_od_app_t* IOLINK_NULLABLE app, size_t wanted,
                                od_entry_view_t* IOLINK_NULLABLE out)
{
    size_t total = 0U;

    for (size_t i = 0U; i < od_table_count(); i++) {
        const od_table_row_t* row = NULL;
        if (!od_table_at_row(i, &row)) {
            continue;
        }
        if (!od_view_is_self(app, row->index, 0U, NULL, row)) {
            continue;
        }
        if ((out != NULL) && (total == wanted)) {
            out->app = NULL;
            out->row = row;
        }
        total++;
    }
    if ((app == NULL) || (app->entries == NULL)) {
        return total;
    }
    for (size_t i = 0U; i < app->count; i++) {
        const iolink_od_entry_t* entry = &app->entries[i];
        if (!od_view_is_self(app, entry->index, entry->subindex, entry, NULL)) {
            continue;
        }
        if ((out != NULL) && (total == wanted)) {
            out->app = entry;
            out->row = NULL;
        }
        total++;
    }
    return total;
}

size_t iolink_od_count(const iolink_od_app_t* IOLINK_NULLABLE app)
{
    return od_namespace_walk(app, 0U, NULL);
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

iolink_result_t iolink_od_at(const iolink_od_app_t* IOLINK_NULLABLE app, size_t i,
                             iolink_od_entry_t* out, iolink_od_source_t* IOLINK_NULLABLE source)
{
    od_entry_view_t view;

    if (out == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (i >= od_namespace_walk(app, i, &view)) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (view.app != NULL) {
        *out = *view.app;
        if (source != NULL) {
            *source = IOLINK_OD_SOURCE_APP;
        }
        return iolink_result_ok(0U);
    }
    /* 枚举不是热路径：标准行在此按索引物化。 */
    if (!od_table_find(view.row->index, 0U, out)) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (source != NULL) {
        *source = IOLINK_OD_SOURCE_STANDARD;
    }
    return iolink_result_ok(0U);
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
bool od_index_is_device_specific(uint16_t index)
{
    return ((index >= 0x0040U) && (index <= 0x00FEU)) || (index >= 0x0100U);
}

/** @brief 应用可提供的标准数据索引（三个标签 0x0018-0x001A）。 */
bool od_index_is_app_owned(uint16_t index)
{
    return (index >= IOLINK_IDX_APPLICATION_TAG) && (index <= IOLINK_IDX_LOCATION_TAG);
}

iolink_result_t iolink_od_find(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index,
                               uint8_t subindex, iolink_od_entry_t* out,
                               iolink_od_source_t* IOLINK_NULLABLE source)
{
    const iolink_od_entry_t* entry;

    if (out == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (od_index_is_device_specific(index) || od_index_is_app_owned(index)) {
        /* 设备专用索引由产品定义，标签数据也归应用：应用表优先，标准表里
         * 同索引的内建厂商扩展（如 0x0040 错误统计）只作回落。 */
        entry = iolink_od_find_app(app, index, subindex);
        if (entry == NULL) {
            if (!od_table_find(index, subindex, out)) {
                return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
            }
            if (source != NULL) {
                *source = IOLINK_OD_SOURCE_STANDARD;
            }
            return iolink_result_ok(0U);
        }
    }
    else {
        /* 规范固定索引不允许被应用表覆盖。 */
        if (od_table_find(index, subindex, out)) {
            if (source != NULL) {
                *source = IOLINK_OD_SOURCE_STANDARD;
            }
            return iolink_result_ok(0U);
        }
        entry = iolink_od_find_app(app, index, subindex);
        if (entry == NULL) {
            return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
        }
    }
    *out = *entry;
    if (source != NULL) {
        *source = IOLINK_OD_SOURCE_APP;
    }
    return iolink_result_ok(0U);
}

/**
 * @brief 请求子索引是否落在表项声明的元素范围内。
 *
 * 表项声明了显式非零 `subindex` 时，它描述的就是该元素本身：
 * `max_subindex == 0` 的语义是"没有额外元素"，不是"连自己都不可访问"。
 * 只有以 sub 0 为基的多元素表项才把 `0..max_subindex` 当作合法范围。
 */
bool od_subindex_in_range(uint8_t entry_subindex, uint8_t max_subindex, uint8_t subindex)
{
    if (subindex == entry_subindex) {
        return true;
    }
    return (entry_subindex == 0U) && (subindex <= max_subindex);
}

bool od_subindex_allowed(const iolink_od_entry_t* IOLINK_NULLABLE entry, uint8_t subindex)
{
    if (entry == NULL) {
        return false;
    }
    return od_subindex_in_range(entry->subindex, entry->max_subindex, subindex);
}

size_t iolink_od_ds_count(void)
{
    /* 紧凑行不携带 storage：标准对象在表示上就不可能是 DS 成员，因此标准
     * 表对 DS 参数集的贡献恒为 0。DS 项全部来自应用表（ds_count_app）。 */
    return 0U;
}

iolink_result_t iolink_od_ds_at(size_t i, iolink_od_entry_t* out)
{
    /* 同 iolink_od_ds_count()：标准表没有 DS 成员。 */
    (void) i;

    if (out == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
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
    /* DS 成员只来自应用表：标准表项恒为 VOLATILE，不含 DS 位。仍用与普通
     * 查表相同的应用表解析（精确子索引优先），避免"能读到"与"属于 DS"
     * 在同一索引上给出不同答案。 */
    const iolink_od_entry_t* entry = iolink_od_find_app(app, index, subindex);

    if (entry == NULL) {
        return false;
    }
    return ((entry->storage & IOLINK_OD_STORAGE_DS) != 0U) && (entry->subindex == subindex);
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
        iolink_result_t decoded;

        if (data == NULL) {
            /* 标量解码要求非空缓冲，即使长度为 0；这里显式给出与 decode
               对 NULL 相同的错误，避免把可空的入参传进非空契约。 */
            return iolink_result_error(IOLINK_RESULT_INVALID);
        }
        decoded = iolink_od_decode(entry, data, len, &ignored);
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

iolink_result_t od_value_read(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                              uint8_t subindex, uint8_t* out, size_t cap, od_value_access_t access)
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
    /* 方向检查必须留在共享核心里：设备级 API 与 ISDU 的外部调用同样经过
     * 这里。DS 内部路径（上传序列化）跳过方向，但保留子索引、codec/容量、
     * validate 与后端检查。ISDU 目前也会先查一次（`isdu_entry_allowed`），
     * 但两处对同一方向的拒绝码相同（0x23），只是双重保险，不产生分歧。 */
    if ((access == OD_VALUE_ACCESS_EXTERNAL) &&
        ((od_entry_access(entry) & IOLINK_OD_ACCESS_READ) == 0U)) {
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

iolink_result_t od_value_write(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                               uint8_t subindex, const uint8_t* data, size_t len,
                               od_value_access_t access)
{
    if ((ctx == NULL) || (ctx->self_ref == NULL) || (entry == NULL)) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    if (!od_subindex_allowed(entry, subindex)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    /* 方向检查必须留在共享核心里（见 `od_value_read`）。只写对象的写请求
     * 在这里仍然通过；只读对象的外部写请求由 ISDU 外层与这里各拒一次，
     * 两者都是 0x23。DS 内部写回（下载应用与出厂复位）跳过方向，但仍执行
     * 线长/范围/validate、后端写入与 on_change。 */
    if ((access == OD_VALUE_ACCESS_EXTERNAL) &&
        ((od_entry_access(entry) & IOLINK_OD_ACCESS_WRITE) == 0U)) {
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
