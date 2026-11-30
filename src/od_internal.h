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
 * @brief 只在内建表里使用的 RW 权限：Parameter 锁位仅在编入 DeviceAccessLocks 时存在。
 *
 * `IOLINK_FEATURE_ACCESS_LOCKS=0` 的镜像没有索引 0x000C，锁位永不匹配，表项
 * 里留下它就是死配置。这是一个整数常量表达式，编译期折叠（不用 `#if` 是为了
 * 让 `src/od.c` 的表体保持一行一个字段）。
 */
#define OD_ACCESS_RW_LOCKED_IF_BUILT \
    (IOLINK_OD_ACCESS_RW | (IOLINK_FEATURE_ACCESS_LOCKS ? IOLINK_OD_ACCESS_LOCK_PARAM : 0U))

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
 * @brief 表项的有效访问权限。
 *
 * 这是**唯一的权限推导点**：ISDU 路由、普通值访问、复位筛选、初始化期
 * 校验以及其他所有权限消费者都必须调用它，不得各自解释
 * @ref iolink_od_entry_t::access 字段。
 *
 * 规则按后端区分：
 *  - STORAGE 表项与标准内建表项（`handler != NONE`，或
 *    `backend == IOLINK_OD_BACKEND_STORAGE`）：直接返回
 *    @ref iolink_od_entry_t::access 字段 —— 它已经是完整权限位掩码。
 *  - 应用 HANDLER 表项：方向从 callbacks 推导——`read != NULL` 提供
 *    @ref IOLINK_OD_ACCESS_READ 方向；STORE/VOLATILE 的 `write != NULL` 与
 *    TRIGGER 的 `on_change != NULL` 提供 @ref IOLINK_OD_ACCESS_WRITE 方向。锁位恒取
 *    `access & IOLINK_OD_ACCESS_LOCK_PARAM`，因此 HANDLER 的 @c access 只
 *    需要携带锁策略。
 *
 * @param entry 表项；为 NULL 时返回 0（没有表项可推导）。
 * @return 有效访问位掩码（`IOLINK_OD_ACCESS_READ` / `IOLINK_OD_ACCESS_WRITE` /
 *         `IOLINK_OD_ACCESS_LOCK_PARAM` 的组合，可能为 0 —— 该表项没有任何方向）。
 */
uint8_t od_entry_access(const iolink_od_entry_t* IOLINK_NULLABLE entry);

/**
 * @brief 标准对象表的一行（紧凑常量数据）。
 *
 * 内建项都是 handler 表项、存储语义恒为 VOLATILE、容量与默认值恒为零，
 * 因此只需要这些字段；完整 @ref iolink_od_entry_t 由
 * `od_table_at()`/`od_table_find()` 按需物化。
 */
typedef struct
{
    uint16_t index;          /**< ISDU 索引。 */
    uint8_t max_subindex;    /**< 可接受的最大子索引。 */
    uint8_t block_len;       /**< OctetString 协议长度上限（标量为 0）。 */
    uint8_t datatype;        /**< codec ID。 */
    uint8_t access;          /**< 权限位掩码。 */
    uint8_t write_semantics; /**< IOLINK_OD_WRITE_*。 */
    uint8_t handler;         /**< 内建处理器 ID。 */
    const char* name;        /**< 对象名称（IODD/文档）。 */
} od_table_row_t;

/**
 * @brief 标准对象表的只读访问器（表数据在 `src/od_table.c`）。
 *
 * `od_table_at_row()`/`od_table_find_row()` 返回表内稳定行指针，不物化；
 * `od_table_at()`/`od_table_find()` 把命中的行复制到调用方对象。
 */
size_t od_table_count(void);
bool od_table_at(size_t i, iolink_od_entry_t* IOLINK_NONNULL out);
/** @brief 把一行紧凑表器物化到调用方对象（枚举/查表共用）。 */
void od_table_materialize(const od_table_row_t* IOLINK_NONNULL row,
                          iolink_od_entry_t* IOLINK_NONNULL out);
bool od_table_find(uint16_t index, uint8_t subindex, iolink_od_entry_t* IOLINK_NONNULL out);

bool od_table_at_row(size_t i, const od_table_row_t * IOLINK_NONNULL * IOLINK_NONNULL out);
const od_table_row_t* IOLINK_NULLABLE od_table_find_row(uint16_t index);
bool od_index_is_device_specific(uint16_t index);
/**
 * @brief 索引是否属于应用可提供的标准数据索引（三个标签 0x0018-0x001A）。
 *
 * 普通查表与初始化期自检共用同一判定，避免两处各写一份归属规则。
 *
 * @param index ISDU 索引。
 * @return 该索引的数据归应用时为 true。
 */
bool od_index_is_app_owned(uint16_t index);
/**
 * @brief ISDU/DS 查表结果的二选一视图：应用表项或标准表行。
 *
 * `app != NULL` 时 `app` 有效；否则 `row` 有效。视图只保存两个指针，
 * 热路径不再为每次查表物化 52 B 的完整表项。
 */
typedef struct
{
    const iolink_od_entry_t* IOLINK_NULLABLE app; /**< 应用表项；标准对象为 NULL。 */
    const od_table_row_t* IOLINK_NULLABLE row;    /**< 标准表行；应用对象为 NULL。 */
} od_entry_view_t;

/**
 * @brief 解析 (index, subindex) 到“应用表项或标准行”的视图（唯一优先级点）。
 *
 * 内联：它只在 ISDU 请求路径上被调用，保持为独立函数会给每条请求增加一个
 * 栈帧（`tools/stack_report.py` 按路径帧求和）。
 */
static inline bool od_find_view(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index,
                                uint8_t subindex, od_entry_view_t* IOLINK_NONNULL out)
{
    if (out == NULL) {
        return false;
    }
    if (od_index_is_device_specific(index) || od_index_is_app_owned(index)) {
        /* 设备专用索引由产品定义，标签数据也归应用：应用表优先，标准表里
         * 同索引的内建厂商扩展（如 0x0040 错误统计）只作回落。 */
        const iolink_od_entry_t* entry = iolink_od_find_app(app, index, subindex);
        if (entry != NULL) {
            out->app = entry;
            out->row = NULL;
            return true;
        }
        out->app = NULL;
        out->row = od_table_find_row(index);
        return out->row != NULL;
    }
    /* 规范固定索引不允许被应用表覆盖。 */
    out->row = od_table_find_row(index);
    if (out->row != NULL) {
        out->app = NULL;
        return true;
    }
    out->app = iolink_od_find_app(app, index, subindex);
    return out->app != NULL;
}

/**
 * @brief 解析一个 ISDU 索引为应用表项或标准表行（与 iolink_od_find 同优先级）。
 *
 * 设备专用索引与标签索引应用优先、标准表回落；规范固定索引标准表优先、
 * 应用表回落。`out` 不收 NULL。
 *
 * @return 找到时返回 true，否则返回 false 且 @p out 内容未定义。
 */
/**
 * @brief 值访问的权限模式（库内部）。
 *
 * 外部访问执行表项的有效方向检查。DS 内部访问跳过方向：DS 镜像描述的是
 * 整个参数集，上传读取与下载/复位写回都不代表主站对单个对象的外部访问
 * 权限（例如只读参数仍会被备份和复位）。两种模式共用同一核心，子索引、
 * codec/容量、validate、后端与 on_change 检查全部保留。
 */
typedef enum
{
    OD_VALUE_ACCESS_EXTERNAL = 0, /**< 外部访问：执行有效方向检查。 */
    OD_VALUE_ACCESS_DS = 1        /**< DS 内部访问：跳过有效方向检查。 */
} od_value_access_t;

/**
 * @brief 通过表项读取一个值（库内部读写核心）。
 *
 * 普通 entry-based 读写核心，供设备级 API、ISDU 与 DS 提交路径共用。
 * 方向（仅外部访问）、请求子索引、输入长度与 validate 都在这里统一执行；
 * ISDU 只在其外层另加主站锁与协议状态规则。
 *
 * @param ctx      值访问上下文；`ctx` 或 `ctx->self_ref` 缺失时返回
 *                 `IOLINK_RESULT_INVALID`，不调用任何钩子。
 * @param entry    表项；为 NULL 时返回 `IOLINK_RESULT_INVALID`。
 * @param subindex 请求的子索引；超出 `max_subindex` 时返回 0x12。
 * @param out      接收线上字节的缓冲区；为 NULL 时返回 `IOLINK_RESULT_INVALID`。
 * @param cap      @p out 的容量。
 * @param access   ::OD_VALUE_ACCESS_EXTERNAL 执行方向检查；
 *                 ::OD_VALUE_ACCESS_DS 供 DS 内部路径使用。
 * @return 结果模型；成功时 `len` 为实际输出字节数。
 */
iolink_result_t od_value_read(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                              uint8_t subindex, uint8_t* out, size_t cap, od_value_access_t access);

/** @brief 外部访问的读入口；等价于以 ::OD_VALUE_ACCESS_EXTERNAL 调用核心。 */
static inline iolink_result_t iolink_od_read_value(const iolink_od_ctx_t* ctx,
                                                   const iolink_od_entry_t* entry, uint8_t subindex,
                                                   uint8_t* out, size_t cap)
{
    return od_value_read(ctx, entry, subindex, out, cap, OD_VALUE_ACCESS_EXTERNAL);
}

/**
 * @brief 通过表项写入一个值（库内部读写核心）。
 *
 * 顺序固定为：方向（仅外部访问）与子索引检查 -> 线长/范围/validate ->
 * 语义动作 -> on_change。TRIGGER 不写后端，只执行一次 on_change。方向检查
 * 在外部模式的核心里，因此绕过 ISDU 的调用方同样得到 RO/WO 强制；DS 内部
 * 路径跳过方向，但仍执行其余全部检查。主站 Parameter 锁只在 ISDU 外层判定。
 *
 * @param ctx      值访问上下文；缺失绑定时在任何写入或钩子之前失败。
 * @param entry    表项；为 NULL 时返回 `IOLINK_RESULT_INVALID`。
 * @param subindex 请求的子索引；超出 `max_subindex` 时返回 0x12。
 * @param data     线上字节；`len > 0` 时不得为 NULL。
 * @param len      @p data 的字节数。
 * @param access   ::OD_VALUE_ACCESS_EXTERNAL 执行方向检查；
 *                 ::OD_VALUE_ACCESS_DS 供 DS 内部路径使用。
 * @return 结果模型；成功时 `len` 为 0。
 */
iolink_result_t od_value_write(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                               uint8_t subindex, const uint8_t* IOLINK_NULLABLE data, size_t len,
                               od_value_access_t access);

/** @brief 外部访问的写入口；等价于以 ::OD_VALUE_ACCESS_EXTERNAL 调用核心。 */
static inline iolink_result_t iolink_od_write_value(const iolink_od_ctx_t* ctx,
                                                    const iolink_od_entry_t* entry,
                                                    uint8_t subindex,
                                                    const uint8_t* IOLINK_NULLABLE data, size_t len)
{
    return od_value_write(ctx, entry, subindex, data, len, OD_VALUE_ACCESS_EXTERNAL);
}

/**
 * @brief 请求子索引是否落在表项声明的元素范围内（库内部）。
 *
 * 表项声明了显式非零 `subindex` 时，它描述的就是该元素本身：
 * `max_subindex == 0` 的语义是"没有额外元素"，不是"连自己都不可访问"。
 * 只有以 sub 0 为基的多元素表项才把 `0..max_subindex` 当作合法范围。
 *
 * 值核心与 ISDU 外层必须共用这一个判定：两处各写一份会让"核心接受、
 * 外层拒绝"或反之，成为一个只在特定调用路径上出现的偏差。
 *
 * @param entry    表项；NULL 返回 false。
 * @param subindex 请求的子索引。
 * @return 该子索引是否可被访问。
 */
bool od_subindex_allowed(const iolink_od_entry_t* IOLINK_NULLABLE entry, uint8_t subindex);

/**
 * @brief 子索引范围判定的原始形式（表项与紧凑行共用）。
 *
 * @param entry_subindex 表项描述的子索引。
 * @param max_subindex   表项声明的最大子索引。
 * @param subindex       请求的子索引。
 * @return 该子索引是否落在范围内。
 */
bool od_subindex_in_range(uint8_t entry_subindex, uint8_t max_subindex, uint8_t subindex);

/** @name 视图字段访问器（`app != NULL` 取应用表项，否则取标准行） */
/** @{ */
static inline uint16_t od_view_index(const od_entry_view_t* IOLINK_NONNULL view)
{
    return (view->app != NULL) ? view->app->index : view->row->index;
}

static inline iolink_od_handler_t od_view_handler(const od_entry_view_t* IOLINK_NONNULL view)
{
    const uint8_t handler = (view->app != NULL) ? view->app->handler : view->row->handler;
    return (iolink_od_handler_t) handler;
}

static inline uint8_t od_view_datatype(const od_entry_view_t* IOLINK_NONNULL view)
{
    return (view->app != NULL) ? view->app->datatype : view->row->datatype;
}

static inline uint8_t od_view_block_len(const od_entry_view_t* IOLINK_NONNULL view)
{
    return (view->app != NULL) ? view->app->block_len : view->row->block_len;
}

static inline uint8_t od_view_access(const od_entry_view_t* IOLINK_NONNULL view)
{
    return (view->app != NULL) ? od_entry_access(view->app) : view->row->access;
}

static inline bool od_view_subindex_allowed(const od_entry_view_t* IOLINK_NONNULL view,
                                            uint8_t subindex)
{
    if (view->app != NULL) {
        return od_subindex_in_range(view->app->subindex, view->app->max_subindex, subindex);
    }
    /* 标准行的 subindex 恒为 0。 */
    return od_subindex_in_range(0U, view->row->max_subindex, subindex);
}
/** @} */

/**
 * @brief 恢复一个值：执行 codec 的长度/范围检查，跳过 validate 与 on_change。
 *
 * 供调用方在已知值合法的前提下恢复参数（例如参数镜像加载）。当前库内
 * 没有调用者，单元测试直接覆盖其契约。与普通写路径的差异是**有意保留**的：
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
 * @param data     线上字节；@p len 为 0 时可为 NULL
 * @param len      @p data 的字节数
 */
iolink_result_t iolink_od_restore_value(const iolink_od_ctx_t* ctx, const iolink_od_entry_t* entry,
                                        uint8_t subindex, const uint8_t* IOLINK_NULLABLE data,
                                        size_t len);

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
    OD_VALIDATE_ERR_RESERVED_INDEX = -25, /**< 表项占用 Table B.8 保留索引。 */
    OD_VALIDATE_ERR_CAPACITY = -26,       /**< 字节串容量缺失或容不下协议上限。 */
    OD_VALIDATE_ERR_INITIAL_LEN = -27     /**< 字节串初始当前长度超出容量/上限。 */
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
