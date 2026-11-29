/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file od_validate.c
 * @brief 应用对象字典表的初始化期自检（库内部）。
 * @ingroup iolinki_od
 */

#include "iolinki/od.h"
#include "od_internal.h"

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
        /* STORAGE 的 access 是完整权限掩码。这里只判定"位是否合法"与
         * "锁是否与写同现"；完全没有方向的项（access == 0）留给下面的
         * 通用无方向检查报告 OD_VALIDATE_ERR_ACCESS，而不是抢先报成
         * 非法位——后者会让"没有任何方向"换一个错误码。 */
        const uint8_t known = (uint8_t) (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE |
                                         IOLINK_OD_ACCESS_LOCK_PARAM);

        if ((entry->access & (uint8_t) ~known) != 0U) {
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
        {
            /* 范围上限必须能被该 datatype 的 codec 表示。手工构造（绕过宏的
             * 编译期检查）的表同样适用：超上限的表在写能接受、读/编码失败。 */
            const iolink_od_codec_t* codec = iolink_od_codec(entry->datatype);

            if ((codec != NULL) && (entry->range_max > codec->max)) {
                return OD_VALIDATE_ERR_RANGE;
            }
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
        if (trigger && (entry->on_change == NULL)) {
            /* TRIGGER 的值不保存，动作只来自 on_change；STORAGE 后端同样不能
             * 缺动作。放在存储结构检查之后，保持既有错误的优先级。 */
            return OD_VALIDATE_ERR_TRIGGER_ACTION;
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
