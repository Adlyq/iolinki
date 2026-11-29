/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_OD_INTERNAL_H
#define IOLINK_OD_INTERNAL_H

#include "iolinki/od.h"

/**
 * @file od_internal.h
 * @brief 对象字典的内部接口（库内部，不对外承诺）。
 *
 * 这里集中声明"库自己用、但不在公共 API 里承诺稳定性"的 OD 函数。
 * 表项宏只能校验常量之间的交叉关系；指针关系（`on_change`/`validate`/
 * `read`/`write` 是否为 NULL）在 C 里不是整数常量表达式，宏里查不了。
 * 设备初始化在应用表生效之前，用本文件的一次走表把这类未定义配置拒绝掉。
 */

/**
 * @brief 恢复一个值：执行 codec 的长度/范围检查，跳过 validate 与 on_change。
 *
 * 供参数镜像加载与出厂复位使用。与普通写路径的差异是**有意保留**的：
 *  - 不做访问方向检查（恢复不是主站访问，写只读对象的默认值不违背权限）；
 *  - 不调用应用 `validate`（值在写入时已经校验并持久化）；
 *  - 不调用 `on_change`（没有需要通知的新写入）。
 *
 * 但它**不是**容量或指针检查的旁路：STORAGE 字节串仍受 `block_len` 与
 * `capacity` 约束，标量仍走 `iolink_od_decode()` 的线长与范围检查。
 *
 * @param ctx      值访问上下文（`ctx`/`ctx->self_ref` 缺失时返回
 *                 `IOLINK_RESULT_INVALID`，不产生任何副作用）
 * @param entry    表项
 * @param subindex 请求的子索引；超出 `max_subindex` 时返回 0x12
 * @param data     线上字节
 * @param len      @p data 的字节数
 */
iolink_result_t iolink_od_restore_value(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                                        uint8_t subindex, const uint8_t* data, size_t len);

#if IOLINK_FEATURE_VALIDATE

/**
 * @brief 应用表自检结果。
 *
 * 0 表示通过，负值是第一个命中的问题（`file:line` 定位由构建期断言负责，
 * 运行期只回报类别）。
 */
typedef enum
{
    OD_VALIDATE_OK = 0,
    OD_VALIDATE_ERR_TABLE = -1,           /**< entries 为 NULL 但 count 非 0。 */
    OD_VALIDATE_ERR_HANDLER_NONE = -2,    /**< 应用表项 handler 非 NONE。 */
    OD_VALIDATE_ERR_DATATYPE = -3,        /**< datatype 越界。 */
    OD_VALIDATE_ERR_ACCESS = -4,          /**< 既不可读也不可写。 */
    OD_VALIDATE_ERR_SEMANTICS = -5,       /**< write_semantics 取值非法。 */
    OD_VALIDATE_ERR_STORAGE_BITS = -6,    /**< storage 含未知位。 */
    OD_VALIDATE_ERR_TRIGGER_STORAGE = -7, /**< TRIGGER 带了 storage 位。 */
    OD_VALIDATE_ERR_BYTES_UNBOUNDED = -8, /**< 可写字节串未给长度上限。 */
    OD_VALIDATE_ERR_RO_HOOK = -9,         /**< 只读项带写钩子（永不触发）。 */
    OD_VALIDATE_ERR_RANGE = -10,          /**< range_min > range_max。 */
    OD_VALIDATE_ERR_DEFAULT_RANGE = -11,  /**< 默认值越界。 */
    OD_VALIDATE_ERR_BACKEND = -12,        /**< backend 取值非法。 */
    OD_VALIDATE_ERR_STORAGE_NULL = -13,   /**< STORAGE 后端缺变量/长度指针。 */
    OD_VALIDATE_ERR_HANDLER_READ = -14,   /**< 可读 HANDLER 缺 read。 */
    OD_VALIDATE_ERR_HANDLER_WRITE = -15,  /**< 可写 HANDLER 缺 write。 */
    OD_VALIDATE_ERR_DUPLICATE = -16,      /**< 重复 index/subindex。 */
    OD_VALIDATE_ERR_STD_INDEX = -17,      /**< 应用表占用标准索引（< 0x40）。 */
    OD_VALIDATE_ERR_TRIGGER_WRITE = -18,  /**< TRIGGER 项绑定了写后端（动作在 on_change）。 */
    OD_VALIDATE_ERR_TRIGGER_ACTION = -19, /**< TRIGGER 项没有 on_change，动作缺失。 */
    OD_VALIDATE_ERR_SUBINDEX = -20,       /**< STORAGE 项声明了无法区分的多子索引。 */
    OD_VALIDATE_ERR_DS_SUBINDEX = -21,    /**< DS 项声明了镜像不覆盖的多子索引。 */
    OD_VALIDATE_ERR_ACCESS_BITS = -22,    /**< access 含该后端不接受的位。 */
    OD_VALIDATE_ERR_LOCK_BITS = -23,      /**< LOCK_PARAM 未与 WRITE 同现。 */
    OD_VALIDATE_ERR_BOOL_RANGE = -24,     /**< BOOL 范围/默认值超过 codec 上限 1。 */
    OD_VALIDATE_ERR_RESERVED_INDEX = -25  /**< 表项占用 Table B.8 保留索引。 */
} od_validate_result_t;

/**
 * @brief 校验一张应用对象字典表。
 *
 * @param app 应用表；NULL 视为合法（设备没有应用参数）。
 * @return ::OD_VALIDATE_OK 或第一个命中的负值错误。
 */
int od_validate_app(const iolink_od_app_t* app);

#endif /* IOLINK_FEATURE_VALIDATE */

#endif  // IOLINK_OD_INTERNAL_H
