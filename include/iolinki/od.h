/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_OD_H
#define IOLINK_OD_H

#include "iolinki/config.h"
#include "iolinki/result.h"
#include "iolinki/types.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file od.h
 * @brief IO-Link 对象字典（OD）：参数知识的唯一事实源。
 *
 * 一个参数的全部已知信息只描述一次：
 *  - `index`/`subindex` 与数组上界；
 *  - datatype codec ID（长度/字节序/范围/错误码唯一的实现）；
 *  - 访问权限与访问锁位；
 *  - 写语义（STORE/TRIGGER/VOLATILE）与 storage 标志（VOLATILE/DS/NVM）；
 *  - 默认值与可选的 validate/on_change 钩子。
 *
 * ISDU 分发、数据存储成员判定与 IODD 生成都从这张表派生，不再各自
 * 维护一份参数清单。
 *
 * 标准对象（0x0000-0x003F 以及厂商错误统计 0x0040）由协议栈内建的
 * const 表描述；应用参数通过 @ref iolink_od_app_t 绑定自己的 const 表
 * 和 get/set 后端。新增应用参数 = 增加一行表项 + 一个 get/set 分支。
 */

/**
 * @defgroup iolinki_od 对象字典（OD）
 * @brief const 对象字典表、datatype codec 与参数值访问层。
 * @{
 */

/**
 * @brief datatype codec ID。
 *
 * 每个 ID 在 @ref iolink_od_codec_t 表中恰好有一条记录，描述线长、
 * 字节序与原生取值范围。长度/范围错误码只在该处产生。
 */
typedef enum
{
    IOLINK_OD_DT_U8 = 0U,           /**< UIntegerT8，1 字节大端。 */
    IOLINK_OD_DT_U16 = 1U,          /**< UIntegerT16，2 字节大端。 */
    IOLINK_OD_DT_U32 = 2U,          /**< UIntegerT32，4 字节大端。 */
    IOLINK_OD_DT_BOOL = 3U,         /**< BooleanT，1 字节，取值 0/1。 */
    IOLINK_OD_DT_OCTET_STRING = 4U, /**< OctetStringT，变长（上限由表项给出）。 */
    IOLINK_OD_DT_COUNT = 5U         /**< codec 表条目数（非数据类型）。 */
} iolink_od_datatype_t;

/** 对象可读。 */
#define IOLINK_OD_ACCESS_READ 0x01U
/** 对象可写。 */
#define IOLINK_OD_ACCESS_WRITE 0x02U
/** 写操作受 DeviceAccessLocks 的 Parameter 位保护（B.2.4）。 */
#define IOLINK_OD_ACCESS_LOCK_PARAM 0x04U
/** 只读对象。 */
#define IOLINK_OD_ACCESS_RO (IOLINK_OD_ACCESS_READ)
/** 读写对象。 */
#define IOLINK_OD_ACCESS_RW (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE)
/** 读写对象，写操作受 Parameter 访问锁保护。 */
#define IOLINK_OD_ACCESS_RW_LOCKED (IOLINK_OD_ACCESS_RW | IOLINK_OD_ACCESS_LOCK_PARAM)
/** 只写对象。 */
#define IOLINK_OD_ACCESS_WO (IOLINK_OD_ACCESS_WRITE)
/** 只写对象，写操作受 Parameter 访问锁保护。 */
#define IOLINK_OD_ACCESS_WO_LOCKED (IOLINK_OD_ACCESS_WO | IOLINK_OD_ACCESS_LOCK_PARAM)

/** 写语义：写入落到后端；持久化由表项的 on_change 通知应用负责。 */
#define IOLINK_OD_WRITE_STORE 0U
/** 写语义：写入只改 RAM。 */
#define IOLINK_OD_WRITE_VOLATILE 1U
/** 写语义：写入是动作触发（如 teach），值本身不保存。 */
#define IOLINK_OD_WRITE_TRIGGER 2U

/** storage 位掩码：不属于 Data Storage 参数集。 */
#define IOLINK_OD_STORAGE_VOLATILE 0U
/** storage 位掩码：属于 Data Storage 参数集（10.3）。 */
#define IOLINK_OD_STORAGE_DS (1U << 0U)

/**
 * @brief 内建处理器 ID。
 *
 * 标准对象与厂商错误统计需要设备上下文（事件/DLL/标识/直接参数），
 * 由 ISDU 层内建处理器执行；表项只保存处理器 ID，因此表保持 const
 * 且不依赖任何上下文。应用参数使用 @ref IOLINK_OD_HANDLER_NONE ，并由
 * 表项自己的 @ref iolink_od_entry_t::backend 取值。
 */
typedef enum
{
    IOLINK_OD_HANDLER_NONE = 0U,            /**< 非内建：使用表项的应用后端。 */
    IOLINK_OD_HANDLER_SYSTEM_COMMAND = 2U,  /**< 0x0002 SystemCommand。 */
    IOLINK_OD_HANDLER_DATA_STORAGE = 3U,    /**< 0x0003 DataStorage。 */
    IOLINK_OD_HANDLER_ACCESS_LOCKS = 4U,    /**< 0x000C DeviceAccessLocks。 */
    IOLINK_OD_HANDLER_PROFILE = 5U,         /**< 0x000D ProfileCharacteristic。 */
    IOLINK_OD_HANDLER_IDENT_STRING = 6U,    /**< 0x0010-0x0017/0x001B 标识字符串。 */
    IOLINK_OD_HANDLER_ERROR_COUNT = 7U,     /**< 0x0020 ErrorCount。 */
    IOLINK_OD_HANDLER_DEVICE_STATUS = 8U,   /**< 0x0024 DeviceStatus。 */
    IOLINK_OD_HANDLER_DETAILED_STATUS = 9U, /**< 0x0025 DetailedDeviceStatus。 */
    IOLINK_OD_HANDLER_PD_INPUT = 10U,       /**< 0x0028 ProcessDataInput。 */
    IOLINK_OD_HANDLER_PD_OUTPUT = 11U,      /**< 0x0029 ProcessDataOutput。 */
    IOLINK_OD_HANDLER_ERROR_STATS = 12U,    /**< 0x0040 厂商错误统计。 */
    IOLINK_OD_HANDLER_DIRECT_PARAM_1 = 13U, /**< 0x0000 Direct Parameter page 1。 */
    IOLINK_OD_HANDLER_DIRECT_PARAM_2 = 14U  /**< 0x0001 Direct Parameter page 2。 */
} iolink_od_handler_t;

struct iolink_od_entry;
typedef struct iolink_od_entry iolink_od_entry_t;

struct iolink_od_app;
typedef struct iolink_od_app iolink_od_app_t;

/**
 * @brief 写值校验钩子：范围/交叉约束/长度例外。
 *
 * 钩子只看到表项，请求的子索引不在参数列表中。多元素对象的子索引
 * 校验由 @ref iolink_od_check_value() 与 ISDU 层的上界检查负责；需要
 * 区分元素的钩子应按 @ref iolink_od_entry_t::subindex 或
 * @ref iolink_od_entry_t::max_subindex 自行判定，而不能依赖请求值。
 *
 * @param self  应用上下文（`iolink_device_app_t::self`）；标准表项没有钩子，不使用它。
 * @param entry 被校验的表项。
 * @param data  待写入的线上字节；@p len 为 0 时可为 NULL。
 * @param len   @p data 的字节数。
 * @return 结果模型：0 接受；正方 ISDU ErrorCode 原样上送。
 */
typedef iolink_result_t (*iolink_od_validate_fn)(iolink_app_t* IOLINK_NULLABLE self,
                                                 const iolink_od_entry_t* entry,
                                                 const uint8_t* IOLINK_NULLABLE data, size_t len);

/**
 * @brief 写后通知钩子（TRIGGER 写语义的唯一动作，或 STORE/VOLATILE 写后通知）。
 *
 * 与 @ref iolink_od_validate_fn 一样只看到表项，不接收请求的子索引。
 * 钩子在值已经提交之后调用，只是通知；它不能否决写入，也不触发回滚。
 * 需要在写入前拒绝时使用 validate。
 *
 * @param self  应用上下文。
 * @param entry 被写入的表项。
 * @param data  已接受的线上字节；@p len 为 0 时可为 NULL。
 * @param len   @p data 的字节数。
 */
typedef void (*iolink_od_change_fn)(iolink_app_t* IOLINK_NULLABLE self,
                                    const iolink_od_entry_t* entry,
                                    const uint8_t* IOLINK_NULLABLE data, size_t len);

/**
 * @brief 读取一个参数值的后端（HANDLER 表项）。
 *
 * @param self  应用上下文（`iolink_device_app_t::self`）。
 * @param entry 命中的表项。
 * @param out   接收线上字节的缓冲区。
 * @param cap   @p out 的容量。
 * @return 结果模型：成功时 `len` 为写出的字节数。
 */
typedef iolink_result_t (*iolink_od_read_fn)(iolink_app_t* IOLINK_NULLABLE self,
                                             const iolink_od_entry_t* entry, uint8_t* out,
                                             size_t cap);

/**
 * @brief 写入一个参数值的后端（HANDLER 表项）。
 *
 * 输入已经通过线长/范围/validate 校验，后端只负责应用取值。
 *
 * @param self     应用上下文。
 * @param entry    命中的表项（其 @c subindex 是表项声明的元素，
 *                 不一定等于请求的子索引）。
 * @param subindex 请求的子索引；多元素对象用它区分元素。
 * @param data     已校验的线上字节；@p len 为 0 时可为 NULL。
 * @param len      @p data 的字节数。
 * @return 结果模型：成功时 `len` 为 0。
 */
typedef iolink_result_t (*iolink_od_write_fn)(iolink_app_t* IOLINK_NULLABLE self,
                                              const iolink_od_entry_t* entry, uint8_t subindex,
                                              const uint8_t* IOLINK_NULLABLE data, size_t len);

/**
 * @brief 应用表复位钩子（SystemCommand 0x82 / 0x83 与设备层复位）。
 *
 * 库先复位它自己能决定的表项（见 @ref iolink_od_reset_app 的分工：DS 集合归
 * `iolink_ds_factory_reset()`，`IOLINK_OD_STORAGE_VOLATILE` 参数归
 * `iolink_od_reset_app()`），**然后**调用本钩子。留给钩子的是默认值只存在于
 * 应用实现里的那部分：`HANDLER` 后端（计算型对象）与应用私有状态。
 * 内建处理器表项由 ISDU 层各自的复位逻辑处理（`isdu_reset_access_locks()`、
 * `isdu_reset_error_counters()`、`isdu_reset_diagnostics()` 等），不经过本钩子。
 *
 * 它是**唯一能报告"库不知道默认值那部分"失败**的位置：返回非零会让协议层回
 * 否定应答 `0x36`（FUNCTION_TEMP_UNAVAIL；具体错误码只进设备侧日志，主站看到
 * 的恒为 `0x36`），且 0x82/0x83 后续的 `DS_UPLOAD_FLAG` 清除、诊断复位与
 * `on_reset` 通知都不再执行，主站因此看到一个一致的"复位未完成"状态。
 * `on_reset` 是提交后的通知，无法否决。
 *
 * @param self 应用实例指针（`iolink_device_app_t::self`，可为 NULL）
 * @param app  本表（即包含本钩子的那个 `iolink_od_app_t`）
 * @return 0 表示成功；非零使 0x82/0x83 回 `0x36`，设备层复位接口则把它作为
 *         失败码返回。成功用 `iolink_result_ok(0U)`
 *
 * @note 回调在主上下文的 ISDU 服务过程中运行，不得阻塞或重入 `iolink_*`。
 */
typedef iolink_result_t (*iolink_od_reset_fn)(iolink_app_t* IOLINK_NULLABLE self,
                                              const iolink_od_app_t* app);

/**
 * @brief 应用默认值整块写入。
 *
 * 库只负责在正确时机调用；内容与长度由应用决定（通常是 `od_data_t` 整块赋值
 * 加定长对象的发布长度）。`notify == true` 表示这次默认值属于**复位事件**，
 * 应用应当持久化（例如置脏 NV）；`notify == false` 表示**初始化**，回调必须
 * 无副作用。
 *
 * 与 @ref iolink_od_reset_fn 的关系：`reset` 是逐项复位库能处理的表项之后再
 * 调用一次的旧钩子，`defaults` 是整块写入的新入口。当前阶段两者并存，库不会
 * 因为存在 `defaults` 而跳过 `reset`（见 `iolink_od_apply_defaults()`）。
 *
 * @param self   应用实例指针（声明允许为 NULL 的实现原样接收）。
 * @param notify 见上。
 * @return 成功 `IOLINK_RESULT_OK`；失败码原样透传给调用方。
 */
typedef iolink_result_t (*iolink_od_defaults_fn)(iolink_app_t* IOLINK_NULLABLE self, bool notify);

/**
 * @brief 应用表项的值后端。
 *
 * 每个应用表项恰好选择一种：
 *  - STORAGE：直接读写应用变量（零 shadow，单一事实源）；
 *  - HANDLER：调用表项自己的 read/write 函数指针（计算型对象）。
 *
 * 内建表项（@ref iolink_od_handler_t 非 NONE）不使用本字段。
 */
typedef enum
{
    IOLINK_OD_BACKEND_STORAGE = 0U, /**< 绑定应用变量。 */
    IOLINK_OD_BACKEND_HANDLER = 1U  /**< 逐表项函数指针。 */
} iolink_od_backend_t;

/**
 * @defgroup iolinki_od_detail 表项构造器的实现细节
 * @brief 只服务于 @ref IOLINK_OD_STORAGE_SCALAR 等构造器的展开；不是应用 API。
 * @{
 */

/**
 * @brief 可放进初始化器表达式的编译期断言（结果为 0）。
 *
 * 条件不成立时匿名位段宽度为负，编译立即失败；条件成立时整个表达式的值
 * 为 0，因此可以加在任一数值字段的初始化表达式里而不改变该字段的值。
 * 条件必须是整数常量表达式（C99）。指针关系（回调是否为 NULL）不是常量
 * 表达式，不在这一层检查，由初始化期自检负责。
 */
#define IOLINK_OD_DETAIL_ASSERT(condition_) \
    (0U * sizeof(struct { int iolink_od_check_ : ((condition_) ? 1 : -1); }))

/**
 * @brief 实参能否无损地放进目标窄类型（先证明再转换）。
 *
 * 统一在 `uint64_t` 域比较：左值是实参的自然提升，右值是实参截断到目标
 * 类型后再提升。两者相等当且仅当实参未发生截断。`uint64_t` 比所有目标
 * 窄类型都宽，因此不会出现"右值又被截断一次"的假通过。
 *
 * 有符号的负实参转换成 `uint64_t` 后是一个巨大的值，与截断结果不等，
 * 因此负值同样被拒绝——不需要额外的 `>= 0` 判断，也就不会产生
 * 无符号实参下恒真的无意义断言。
 */
#define IOLINK_OD_DETAIL_FITS_U8(value_) (((uint64_t) (value_)) == ((uint64_t) (uint8_t) (value_)))
#define IOLINK_OD_DETAIL_FITS_U16(value_) \
    (((uint64_t) (value_)) == ((uint64_t) (uint16_t) (value_)))
#define IOLINK_OD_DETAIL_FITS_U32(value_) \
    (((uint64_t) (value_)) == ((uint64_t) (uint32_t) (value_)))

/**
 * @brief 实参是否非负，且对无符号实参不产生恒真比较。
 *
 * 写 `(value_) >= 0` 或 `(value_) < 0` 会让 `-Wtype-limits` 对无符号实参
 * 报"恒真/恒假"，而 `-Werror` 下这会拒绝合法表项。改写成"等于 0 或大于 0"：
 * 两个比较对无符号实参都是有效的真值判断，对负值则都为假。
 */
#define IOLINK_OD_DETAIL_NONNEGATIVE(value_) (((value_) == 0) || ((value_) > 0))

/**
 * @brief 实参能否作为 `size_t` 容量：非负且未截断。
 *
 * 先在原类型域排除负值（见 @ref IOLINK_OD_DETAIL_NONNEGATIVE 宏），再做一次
 * `uintmax_t` 往返比较：`size_t` 与 `uintmax_t` 同为无符号域，转换是模运算，
 * 因此"往返相等"等价于"未截断"。这里不经过 `intmax_t`：当 `size_t` 与
 * `intmax_t` 同宽时（64 位宿主），超过 `INTMAX_MAX` 的合法容量会被有符号
 * 转换拒绝，那是假失败。
 */
#define IOLINK_OD_DETAIL_FITS_SIZE(value_)   \
    (IOLINK_OD_DETAIL_NONNEGATIVE(value_) && \
     ((uintmax_t) (value_) == (uintmax_t) (size_t) (value_)))

/**
 * @brief 应用表项可占用的索引：设备专用范围或三个标签（0x0018-0x001A）。
 *
 * 其余 0x0000-0x003F 归协议栈（含 0x0004-0x000B、0x001C-0x001F 这些
 * Table B.8 保留索引），应用表占用它们只会让表项不可达。
 */
#define IOLINK_OD_DETAIL_INDEX_OK(index_)                                         \
    ((((index_) >= 0x0040U) && ((index_) <= 0x00FEU)) || ((index_) >= 0x0100U) || \
     (((index_) >= 0x0018U) && ((index_) <= 0x001AU)))

/** @brief `write_semantics` 的完整取值集：STORE / VOLATILE / TRIGGER。 */
#define IOLINK_OD_DETAIL_SEMANTICS_ENUM_OK(semantics_)                                        \
    (((semantics_) == IOLINK_OD_WRITE_STORE) || ((semantics_) == IOLINK_OD_WRITE_VOLATILE) || \
     ((semantics_) == IOLINK_OD_WRITE_TRIGGER))

/** @brief `storage` 的完整取值集：不属于 DS 或属于 DS。 */
#define IOLINK_OD_DETAIL_STORAGE_ENUM_OK(storage_) \
    (((storage_) == IOLINK_OD_STORAGE_VOLATILE) || ((storage_) == IOLINK_OD_STORAGE_DS))

/**
 * @brief TRIGGER 只执行动作、不保存值，因此不能声明任何 storage 位。
 *
 * 枚举合法性单独由 @ref IOLINK_OD_DETAIL_SEMANTICS_ENUM_OK 与
 * @ref IOLINK_OD_DETAIL_STORAGE_ENUM_OK 保证；这里只查两者的交叉关系。
 */
#define IOLINK_OD_DETAIL_TRIGGER_STORAGE_OK(semantics_, storage_) \
    (((semantics_) != IOLINK_OD_WRITE_TRIGGER) || ((storage_) == IOLINK_OD_STORAGE_VOLATILE))

/**
 * @brief `write_semantics` 与 `storage` 的联合合法性（枚举 + 交叉关系）。
 */
#define IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_) \
    (IOLINK_OD_DETAIL_SEMANTICS_ENUM_OK(semantics_) &&      \
     IOLINK_OD_DETAIL_STORAGE_ENUM_OK(storage_) &&          \
     IOLINK_OD_DETAIL_TRIGGER_STORAGE_OK(semantics_, storage_))

/**
 * @brief STORAGE 表项的完整权限位掩码。
 *
 * 合法组合恰好是 RO(1) / WO(2) / RW(3) / WO_LOCKED(6) / RW_LOCKED(7)：
 * 方向至少一位、不含三位之外的位，且 LOCK_PARAM 必须与 WRITE 同现。
 * `READ|LOCK_PARAM`(5) 是"只读却带写锁"的死属性，与单独出现的
 * `LOCK_PARAM` 一起拒绝。这一集合与初始化期自检的规则必须完全一致，
 * 否则宏接受的表在 VALIDATE 构建里会被拒绝。
 */
#define IOLINK_OD_DETAIL_ACCESS_MASK_OK(access_)                                         \
    ((((access_) & (uint8_t) (IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE)) != 0U) && \
     (((access_) & (uint8_t) ~(IOLINK_OD_ACCESS_READ | IOLINK_OD_ACCESS_WRITE |          \
                               IOLINK_OD_ACCESS_LOCK_PARAM)) == 0U) &&                   \
     ((((access_) & (uint8_t) IOLINK_OD_ACCESS_LOCK_PARAM) == 0U) ||                     \
      (((access_) & (uint8_t) IOLINK_OD_ACCESS_WRITE) != 0U)))

/**
 * @brief HANDLER 表项的 access 只承载主站 Parameter 锁策略。
 *
 * 方向位由回调推导（不由 access 决定），所以这里只接受"不锁"或
 * "LOCK_PARAM"；携带 READ/WRITE 会被拒绝，而不是被静默忽略。
 */
#define IOLINK_OD_DETAIL_ACCESS_POLICY_OK(policy_) \
    (((policy_) == 0U) || ((policy_) == IOLINK_OD_ACCESS_LOCK_PARAM))

/**
 * @brief 锁策略位只在镜像编入 DeviceAccessLocks 时才有意义。
 *
 * `IOLINK_FEATURE_ACCESS_LOCKS=0` 时索引 `0x000C` 不在表里、锁位恒视为 0，
 * 因此带 @ref IOLINK_OD_ACCESS_LOCK_PARAM 的表项是死配置（永远放行）。
 * 这是构造期的错误，而不是运行期静默降级。
 */
#define IOLINK_OD_DETAIL_LOCK_IMPL_OK(access_) \
    ((((access_) & (uint8_t) IOLINK_OD_ACCESS_LOCK_PARAM) == 0U) || IOLINK_FEATURE_ACCESS_LOCKS)

/**
 * @brief HANDLER 标量的 datatype 必须是已知的标量类型（变长用 BYTES 构造器）。
 *
 * 下界检查不能省：无符号 `uint8_t` 与 `IOLINK_OD_DT_COUNT` 的比较在有符号
 * 实参下同样成立（`-256 < 5`），负值会截断成合法 codec。
 */
#define IOLINK_OD_DETAIL_HANDLER_DATATYPE_OK(datatype_)                                        \
    (((int64_t) (datatype_) >= 0) && ((int64_t) (datatype_) < (int64_t) IOLINK_OD_DT_COUNT) && \
     ((datatype_) != IOLINK_OD_DT_OCTET_STRING))

/**
 * @brief datatype 的取值上限：U8→255、U16→65535、U32→2^32-1、BOOL→1。
 *
 * 用 `uint64_t` 域比较，避免 `uint32_t` 上限 `0xFFFFFFFFU` 与有符号实参
 * 比较时的整型提升陷阱。
 */
#define IOLINK_OD_DETAIL_DT_MAX(datatype_)             \
    (((datatype_) == IOLINK_OD_DT_U8)    ? 0xFFU       \
     : ((datatype_) == IOLINK_OD_DT_U16) ? 0xFFFFU     \
     : ((datatype_) == IOLINK_OD_DT_U32) ? 0xFFFFFFFFU \
                                         : 1U)

/** @brief 范围上限不得超过 datatype 的原生最大值。 */
#define IOLINK_OD_DETAIL_DT_RANGE_OK(datatype_, high_) \
    (((uint64_t) (high_)) <= ((uint64_t) IOLINK_OD_DETAIL_DT_MAX(datatype_)))

/**
 * @brief 非 TRIGGER 项的默认值必须落在声明范围内。
 *
 * TRIGGER 项的值不参与存储，默认值只是"未被使用的占位"，因此不施加值域
 * 约束——否则会误拒 Teach 一类 `low = high = 1` 而默认值写 0 的合法描述。
 * 比较统一提升到 `int64_t`，避免 `uint32_t` 上限与有符号实参混比时的
 * 整型提升陷阱。
 */
#define IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK(semantics_, low_, high_, def_) \
    (((semantics_) == IOLINK_OD_WRITE_TRIGGER) ||                           \
     (((int64_t) (low_) <= (int64_t) (def_)) && ((int64_t) (def_) <= (int64_t) (high_))))

/** @brief 可写 STORAGE 字节串必须给出协议长度上限（否则写入越过应用缓冲）。 */
#define IOLINK_OD_DETAIL_BYTES_BOUND_OK(access_, block_len_) \
    (!(((access_) & IOLINK_OD_ACCESS_WRITE) != 0U) || ((block_len_) > 0U))

/** @brief 协议长度上限不得超过应用声明的真实缓冲容量。 */
#define IOLINK_OD_DETAIL_BYTES_FIT_OK(block_len_, capacity_) ((block_len_) <= (capacity_))

/**
 * @brief STORAGE 字节串必须声明真实容量。
 *
 * `capacity_ == 0` 只有"非 STORAGE 表项"才表示不适用；STORAGE 字节串拿不到
 * 容量就无法界定访问边界，因此这里拒绝 0，而不是让运行期把它当成无上限。
 * 空串（当前长度 0）是合法的，受限的是容量描述本身。
 */
#define IOLINK_OD_DETAIL_BYTES_CAPACITY_OK(capacity_) ((capacity_) > 0U)

/** @brief STORAGE 标量只支持 1/2/4 字节的所指对象。 */
#define IOLINK_OD_DETAIL_SCALAR_WIDTH_OK(ptr_) \
    ((sizeof(*(ptr_)) == 1U) || (sizeof(*(ptr_)) == 2U) || (sizeof(*(ptr_)) == 4U))

/** @brief 由所指对象宽度推导 datatype；其他宽度落到 COUNT 并由断言拒绝。 */
#define IOLINK_OD_DETAIL_DT_FROM_WIDTH(ptr_)      \
    ((sizeof(*(ptr_)) == 1U)   ? IOLINK_OD_DT_U8  \
     : (sizeof(*(ptr_)) == 2U) ? IOLINK_OD_DT_U16 \
     : (sizeof(*(ptr_)) == 4U) ? IOLINK_OD_DT_U32 \
                               : IOLINK_OD_DT_COUNT)

/**
 * @brief BooleanT 的合法取值：0 或 1。
 *
 * 用与 0/1 的相等比较表达值域约束：`value_` 为 `0` 或 `1` 时成立，其余取值
 * （包括负数与大于 1 的值）都不成立。
 */
#define IOLINK_OD_DETAIL_BOOL_VALUE_OK(value_) (((value_) == 0) || ((value_) == 1))

/** @brief BOOL 的常量值域：low 与 high 各自落在 0..1，且 low <= high。 */
#define IOLINK_OD_DETAIL_BOOL_RANGE_OK(low_, high_)                                   \
    (IOLINK_OD_DETAIL_BOOL_VALUE_OK(low_) && IOLINK_OD_DETAIL_BOOL_VALUE_OK(high_) && \
     ((low_) <= (high_)))

/**
 * @brief BOOL 的默认值约束：非 TRIGGER 项必须落在 0..1，TRIGGER 项不受限。
 *
 * TRIGGER 的值不参与存储，默认值只是占位，因此只要求能被 `uint32_t` 字段
 * 表示（由构造器的 `FITS_U32` 负责）；对它施加值域约束会误拒合法描述。
 */
#define IOLINK_OD_DETAIL_BOOL_DEFAULT_OK(semantics_, def_) \
    (((semantics_) == IOLINK_OD_WRITE_TRIGGER) || IOLINK_OD_DETAIL_BOOL_VALUE_OK(def_))

/** @brief BOOL 绑定一个单字节对象。 */
#define IOLINK_OD_DETAIL_BOOL_WIDTH_OK(ptr_) (sizeof(*(ptr_)) == 1U)

/**
 * @brief 每个构造器的常量检查集合（全部是 `0U` 相加，结果为常量 0）。
 *
 * 只在窄化转换**之前**对原始实参求值。无法被枚举/范围检查顺带覆盖的
 * 可表示性单独列出：`index_`（`0x10040` 会截断成合法的 `0x0040`）、
 * `access_`（`0x0101` 会截断成合法的 `RO`）、`block_len_`（`256` 会截断
 * 成 `0`，而 `0` 在协议语义里表示"无上限"）、`capacity_`。
 */
#define IOLINK_OD_DETAIL_CHECKS_STORAGE_SCALAR(index_, ptr_, access_, semantics_, storage_, low_, \
                                               high_, def_)                                       \
    (IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U16(index_)) +                                 \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_INDEX_OK(index_)) +                                 \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SCALAR_WIDTH_OK(ptr_)) +                            \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(access_)) +                                 \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_ACCESS_MASK_OK(access_)) +                          \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_LOCK_IMPL_OK(access_)) +                            \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_)) +               \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(low_)) +                                   \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(high_)) +                                  \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(def_)) +                                   \
     IOLINK_OD_DETAIL_ASSERT(                                                                     \
         IOLINK_OD_DETAIL_DT_RANGE_OK(IOLINK_OD_DETAIL_DT_FROM_WIDTH(ptr_), high_)) +             \
     IOLINK_OD_DETAIL_ASSERT(((int64_t) (low_) <= (int64_t) (high_))) +                           \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK(semantics_, low_, high_, def_)))

#define IOLINK_OD_DETAIL_CHECKS_STORAGE_BOOL(index_, ptr_, access_, semantics_, storage_, low_, \
                                             high_, def_)                                       \
    (IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U16(index_)) +                               \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_INDEX_OK(index_)) +                               \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BOOL_WIDTH_OK(ptr_)) +                            \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(access_)) +                               \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_ACCESS_MASK_OK(access_)) +                        \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_LOCK_IMPL_OK(access_)) +                          \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_)) +             \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BOOL_RANGE_OK(low_, high_)) +                     \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(def_)) +                                 \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BOOL_DEFAULT_OK(semantics_, def_)) +              \
     IOLINK_OD_DETAIL_ASSERT(                                                                   \
         IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK(semantics_, low_, high_, def_)) *                 \
         0U)

#define IOLINK_OD_DETAIL_CHECKS_STORAGE_BYTES(index_, access_, semantics_, storage_, block_len_, \
                                              capacity_)                                         \
    (IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U16(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_INDEX_OK(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(access_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_ACCESS_MASK_OK(access_)) +                         \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_LOCK_IMPL_OK(access_)) +                           \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_)) +              \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BYTES_BOUND_OK(access_, block_len_)) +             \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BYTES_CAPACITY_OK(capacity_)) +                    \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(block_len_)))

#define IOLINK_OD_DETAIL_CHECKS_HANDLER_SCALAR(index_, datatype_, policy_, semantics_, storage_, \
                                               low_, high_, def_)                                \
    (IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U16(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_INDEX_OK(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(policy_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_ACCESS_POLICY_OK(policy_)) +                       \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_LOCK_IMPL_OK(policy_)) +                           \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(datatype_)) +                              \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_HANDLER_DATATYPE_OK(datatype_)) +                  \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_)) +              \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(low_)) +                                  \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(high_)) +                                 \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U32(def_)) +                                  \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_DT_RANGE_OK(datatype_, high_)) +                   \
     IOLINK_OD_DETAIL_ASSERT(((int64_t) (low_) <= (int64_t) (high_))) +                          \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK(semantics_, low_, high_, def_)))

#define IOLINK_OD_DETAIL_CHECKS_HANDLER_BYTES(index_, policy_, semantics_, storage_, block_len_) \
    (IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U16(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_INDEX_OK(index_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(policy_)) +                                \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_ACCESS_POLICY_OK(policy_)) +                       \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_LOCK_IMPL_OK(policy_)) +                           \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_SEMANTICS_OK(semantics_, storage_)) +              \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BYTES_BOUND_OK(policy_, block_len_)) +             \
     IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_U8(block_len_)))

/** @} */ /* end of iolinki_od_detail */

/**
 * @brief 一个对象字典表项。
 *
 * 设计约束：表示静态知识的字段全部为值语义，使整张表可以是 `const`
 * 并放在 ROM。运行期取值由表项的 @ref iolink_od_entry_t::backend 或
 * 内建处理器完成；应用表项只有一种后端（STORAGE 或 HANDLER）。
 *
 * @note @ref iolink_od_entry_t::access 对两类表项含义不同：STORAGE 表项与
 *       标准内建表项保存**完整权限位掩码**（READ/WRITE + 可选的 LOCK_PARAM）；
 *       应用 HANDLER 表项只保存**锁策略**（0 或 @ref IOLINK_OD_ACCESS_LOCK_PARAM 这一位），
 *       读写方向由 callbacks 推导。权限已内部化，任何权限消费者都必须经库内部
 *       唯一的推导点读取，不得自行解释本字段。
 */
struct iolink_od_entry
{
    uint16_t index;          /**< ISDU 索引。 */
    uint8_t subindex;        /**< 表项描述的子索引（单元素对象为 0）。 */
    uint8_t max_subindex;    /**< 可接受的最大子索引（0 = 仅 sub 0）。 */
    uint8_t datatype;        /**< @ref iolink_od_datatype_t codec ID。 */
    uint8_t access;          /**< 权限掩码，或 HANDLER 的锁策略（见上方 @note）。 */
    uint8_t write_semantics; /**< IOLINK_OD_WRITE_*。 */
    uint8_t storage;         /**< IOLINK_OD_STORAGE_*。 */
    uint8_t handler;         /**< 内建处理器 ID；应用表项为 NONE。 */
    uint8_t backend;         /**< @ref iolink_od_backend_t （仅 handler == NONE）。 */
    uint8_t block_len;       /**< OctetString 协议长度上限/IODD fixedLength（标量为 0）。 */
    union
    {
        struct
        {
            uint8_t* IOLINK_NULLABLE
                value; /**< 应用变量地址（标量或字节串缓冲），按字节视图读写。 */
            uint8_t* IOLINK_NULLABLE str_len; /**< OctetString 当前长度（标量置 NULL）。 */
        } storage;
        struct
        {
            iolink_od_read_fn IOLINK_NULLABLE read;   /**< 读值函数（STORAGE 表项为 NULL）。 */
            iolink_od_write_fn IOLINK_NULLABLE write; /**< 写值函数（只读对象可为 NULL）。 */
        } handler;
    } u;
    size_t capacity;         /**< STORAGE 字节串缓冲的真实容量（标量/HANDLER 为 0）。 */
    uint32_t range_min;      /**< 标量下限（含）。 */
    uint32_t range_max;      /**< 标量上限（含）。 */
    uint32_t scalar_default; /**< 标量默认值。 */
    /**
     * @brief OctetString 默认值字节；可为 NULL（无默认内容）。
     *
     * 非 NULL 时**必须提供至少 @ref iolink_od_entry_t::block_len 个可读字节**：
     * 消费者按 `block_len` 取内容，字段本身不带长度。这条长度约定与
     * @ref iolink_od_reset_app 把字节串清成空串的分工无关——那是复位路径
     * 的选择，不是本字段的契约。
     */
    const uint8_t* IOLINK_NULLABLE block_default;
    const char* name;                               /**< 对象名称（IODD/文档）。 */
    iolink_od_validate_fn IOLINK_NULLABLE validate; /**< 写校验钩子（可为 NULL）。 */
    iolink_od_change_fn IOLINK_NULLABLE on_change;  /**< 写后/触发钩子（可为 NULL）。 */
};

/* --- 应用表项：唯一公共构造器 ---------------------------------------------
 *
 * 五个构造器覆盖全部应用表项形态。`validate`/`on_change` 总是显式传入，
 * 没有钩子时写 `NULL`：没有 `_EX` 变体，也没有"省略钩子"的第二入口。
 * 常量实参的交叉关系在展开时用 @ref IOLINK_OD_DETAIL_ASSERT 拒绝；
 * 指针关系（回调是否为 NULL）不是整数常量表达式，交给初始化期自检。
 * ------------------------------------------------------------------------ */

/**
 * @brief STORAGE 标量：直接绑定一个 `uint8_t`/`uint16_t`/`uint32_t` 变量。
 *
 * datatype 由 `sizeof(*ptr_)` 推导（1/2/4 字节 → U8/U16/U32），其他宽度在
 * 编译期拒绝。指针契约限定为这三种无符号整型的地址：signed、float 或任意
 * 同宽对象不是本构造器的契约，C99 也无法把它们与同宽的无符号类型区分开。
 *
 * 写入按 codec 解码后以原生宽度落到应用变量（零 shadow）；应用本地写同一个
 * 变量即可被主站读到。
 *
 * @param index_     ISDU 索引；必须是设备专用范围或标签 0x0018-0x001A。
 * @param ptr_       应用变量地址。
 * @param access_    完整权限位掩码（RO/RW/WO 及其 `_LOCKED` 变体）。
 * @param semantics_ @ref IOLINK_OD_WRITE_STORE / `_VOLATILE` / `_TRIGGER`。
 * @param storage_   @ref IOLINK_OD_STORAGE_VOLATILE 或 `_DS`。
 * @param low_       下限（含）。
 * @param high_      上限（含）。
 * @param def_       默认值。
 * @param name_      对象名称。
 * @param validate_  写校验钩子，无则 NULL。
 * @param change_    写后/触发钩子，无则 NULL。
 */
#define IOLINK_OD_STORAGE_SCALAR(index_, ptr_, access_, semantics_, storage_, low_, high_, def_,  \
                                 name_, validate_, change_)                                       \
    {.index = (index_),                                                                           \
     .subindex = 0U,                                                                              \
     .max_subindex = 0U,                                                                          \
     .datatype = (uint8_t) (IOLINK_OD_DETAIL_DT_FROM_WIDTH(ptr_) +                                \
                            IOLINK_OD_DETAIL_CHECKS_STORAGE_SCALAR(                               \
                                index_, ptr_, access_, semantics_, storage_, low_, high_, def_)), \
     .access = (access_),                                                                         \
     .write_semantics = (semantics_),                                                             \
     .storage = (storage_),                                                                       \
     .handler = IOLINK_OD_HANDLER_NONE,                                                           \
     .backend = IOLINK_OD_BACKEND_STORAGE,                                                        \
     .u.storage = {.value = (uint8_t*) (ptr_), .str_len = NULL},                                  \
     .block_len = 0U,                                                                             \
     .capacity = 0U,                                                                              \
     .range_min = (low_),                                                                         \
     .range_max = (high_),                                                                        \
     .scalar_default = (def_),                                                                    \
     .block_default = NULL,                                                                       \
     .name = (name_),                                                                             \
     .validate = (validate_),                                                                     \
     .on_change = (change_)}

/**
 * @brief STORAGE BOOL：绑定一个 `uint8_t` 对象，datatype 固定为 BooleanT。
 *
 * 显式构造器而不是"一字节即 BOOL"的猜测：BOOLEAN 的线上值域只有 0/1，
 * `low_`/`high_` 必须落在其中，常量越界在编译期拒绝。`def_` 只在写语义
 * 会保存值时（STORE/VOLATILE）受同一值域限制；@ref IOLINK_OD_WRITE_TRIGGER
 * 的默认值不参与值存储，只要求能被 `uint32_t` 字段表示。
 *
 * @param index_     ISDU 索引；必须是设备专用范围或标签 0x0018-0x001A。
 * @param ptr_       `uint8_t*` 应用变量地址。
 * @param access_    完整权限位掩码。
 * @param semantics_ `IOLINK_OD_WRITE_*`。
 * @param storage_   `IOLINK_OD_STORAGE_*`。
 * @param low_       下限（0 或 1）。
 * @param high_      上限（0 或 1）。
 * @param def_       默认值；非 TRIGGER 为 0 或 1，TRIGGER 只须能被 uint32_t 表示。
 * @param name_      对象名称。
 * @param validate_  写校验钩子，无则 NULL。
 * @param change_    写后/触发钩子，无则 NULL。
 */
#define IOLINK_OD_STORAGE_BOOL(index_, ptr_, access_, semantics_, storage_, low_, high_, def_,    \
                               name_, validate_, change_)                                         \
    {.index = (index_),                                                                           \
     .subindex = 0U,                                                                              \
     .max_subindex = 0U,                                                                          \
     .datatype = (uint8_t) (IOLINK_OD_DT_BOOL +                                                   \
                            IOLINK_OD_DETAIL_CHECKS_STORAGE_BOOL(                                 \
                                index_, ptr_, access_, semantics_, storage_, low_, high_, def_)), \
     .access = (access_),                                                                         \
     .write_semantics = (semantics_),                                                             \
     .storage = (storage_),                                                                       \
     .handler = IOLINK_OD_HANDLER_NONE,                                                           \
     .backend = IOLINK_OD_BACKEND_STORAGE,                                                        \
     .u.storage = {.value = (uint8_t*) (ptr_), .str_len = NULL},                                  \
     .block_len = 0U,                                                                             \
     .capacity = 0U,                                                                              \
     .range_min = (low_),                                                                         \
     .range_max = (high_),                                                                        \
     .scalar_default = (def_),                                                                    \
     .block_default = NULL,                                                                       \
     .name = (name_),                                                                             \
     .validate = (validate_),                                                                     \
     .on_change = (change_)}

/**
 * @brief STORAGE 字节串：绑定应用缓冲与一个当前长度变量。
 *
 * `block_len_` 是协议长度上限（IODD fixedLength），`capacity_` 是缓冲的真实
 * 容量。容量**不由 `sizeof(buffer)` 推导**：调用方可以传数组或指针，须对
 * `capacity_` 的准确性负责，`sizeof(pointer)` 不是容量证明。写入时
 * `block_len <= capacity` 在编译期拒绝，运行期再按当前可变长度检查边界。
 *
 * @param index_     ISDU 索引；必须是设备专用范围或标签 0x0018-0x001A。
 * @param buffer_    应用缓冲（数组或指向真实容量的指针）。
 * @param capacity_  @p buffer_ 的真实容量（字节）。
 * @param length_ptr_ 当前长度变量（`uint8_t*`），读写都经它。
 * @param access_    完整权限位掩码。
 * @param semantics_ `IOLINK_OD_WRITE_*`。
 * @param storage_   `IOLINK_OD_STORAGE_*`。
 * @param block_len_ 协议长度上限；可写时必须非 0。
 * @param name_      对象名称。
 * @param validate_  写校验钩子，无则 NULL。
 * @param change_    写后/触发钩子，无则 NULL。
 */
#define IOLINK_OD_STORAGE_BYTES(index_, buffer_, capacity_, length_ptr_, access_, semantics_,      \
                                storage_, block_len_, name_, validate_, change_)                   \
    {.index = (index_),                                                                            \
     .subindex = 0U,                                                                               \
     .max_subindex = 0U,                                                                           \
     .datatype = (uint8_t) (IOLINK_OD_DT_OCTET_STRING +                                            \
                            IOLINK_OD_DETAIL_CHECKS_STORAGE_BYTES(                                 \
                                index_, access_, semantics_, storage_, block_len_, capacity_)),    \
     .access = (access_),                                                                          \
     .write_semantics = (semantics_),                                                              \
     .storage = (storage_),                                                                        \
     .handler = IOLINK_OD_HANDLER_NONE,                                                            \
     .backend = IOLINK_OD_BACKEND_STORAGE,                                                         \
     .u.storage = {.value = (uint8_t*) (buffer_), .str_len = (length_ptr_)},                       \
     .block_len = (uint8_t) (block_len_),                                                          \
     .capacity =                                                                                   \
         (size_t) ((capacity_) + IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_FITS_SIZE(capacity_)) +  \
                   IOLINK_OD_DETAIL_ASSERT(IOLINK_OD_DETAIL_BYTES_FIT_OK(block_len_, capacity_))), \
     .range_min = 0U,                                                                              \
     .range_max = 0U,                                                                              \
     .scalar_default = 0U,                                                                         \
     .block_default = NULL,                                                                        \
     .name = (name_),                                                                              \
     .validate = (validate_),                                                                      \
     .on_change = (change_)}

/**
 * @brief HANDLER 标量：读写经表项自己的 callbacks，datatype 显式给出。
 *
 * callbacks 收发线上字节，没有应用值指针可用于推导 datatype，因此标量
 * HANDLER 必须显式声明 codec。
 *
 * `access_policy_` **只承载主站 Parameter 锁策略**：`0U` 或
 * @ref IOLINK_OD_ACCESS_LOCK_PARAM 这一位；带方向位会被编译期拒绝。有效方向由
 * callbacks 推导（不由 access 决定）：`read_` 非 NULL 给 READ，
 * STORE/VOLATILE 的 `write_` 非 NULL 给 WRITE，TRIGGER 的 `change_` 非 NULL
 * 给 WRITE。
 *
 * @param index_         ISDU 索引；必须是设备专用范围或标签 0x0018-0x001A。
 * @param datatype_      `iolink_od_datatype_t`（标量类型，非 OctetString）。
 * @param access_policy_ `0U` 或 `IOLINK_OD_ACCESS_LOCK_PARAM`。
 * @param semantics_     `IOLINK_OD_WRITE_*`。
 * @param storage_       `IOLINK_OD_STORAGE_*`。
 * @param low_           下限（含）。
 * @param high_          上限（含）。
 * @param def_           默认值。
 * @param name_          对象名称。
 * @param read_          读回调，无则 NULL。
 * @param write_         写回调，无则 NULL。
 * @param validate_      写校验钩子，无则 NULL。
 * @param change_        写后/触发钩子，无则 NULL。
 */
#define IOLINK_OD_HANDLER_SCALAR(index_, datatype_, access_policy_, semantics_, storage_, low_, \
                                 high_, def_, name_, read_, write_, validate_, change_)         \
    {.index = (index_),                                                                         \
     .subindex = 0U,                                                                            \
     .max_subindex = 0U,                                                                        \
     .datatype = (uint8_t) ((datatype_) + IOLINK_OD_DETAIL_CHECKS_HANDLER_SCALAR(               \
                                              index_, datatype_, access_policy_, semantics_,    \
                                              storage_, low_, high_, def_)),                    \
     .access = (access_policy_),                                                                \
     .write_semantics = (semantics_),                                                           \
     .storage = (storage_),                                                                     \
     .handler = IOLINK_OD_HANDLER_NONE,                                                         \
     .backend = IOLINK_OD_BACKEND_HANDLER,                                                      \
     .u.handler = {.read = (read_), .write = (write_)},                                         \
     .block_len = 0U,                                                                           \
     .capacity = 0U,                                                                            \
     .range_min = (low_),                                                                       \
     .range_max = (high_),                                                                      \
     .scalar_default = (def_),                                                                  \
     .block_default = NULL,                                                                     \
     .name = (name_),                                                                           \
     .validate = (validate_),                                                                   \
     .on_change = (change_)}

/**
 * @brief HANDLER 字节串：变长对象，读写经表项自己的 callbacks。
 *
 * @param index_         ISDU 索引；必须是设备专用范围或标签 0x0018-0x001A。
 * @param access_policy_ `0U` 或 `IOLINK_OD_ACCESS_LOCK_PARAM`。
 * @param semantics_     `IOLINK_OD_WRITE_*`。
 * @param storage_       `IOLINK_OD_STORAGE_*`。
 * @param block_len_     协议长度上限（IODD fixedLength）。
 * @param name_          对象名称。
 * @param read_          读回调，无则 NULL。
 * @param write_         写回调，无则 NULL。
 * @param validate_      写校验钩子，无则 NULL。
 * @param change_        写后/触发钩子，无则 NULL。
 */
#define IOLINK_OD_HANDLER_BYTES(index_, access_policy_, semantics_, storage_, block_len_, name_, \
                                read_, write_, validate_, change_)                               \
    {.index = (index_),                                                                          \
     .subindex = 0U,                                                                             \
     .max_subindex = 0U,                                                                         \
     .datatype = (uint8_t) (IOLINK_OD_DT_OCTET_STRING +                                          \
                            IOLINK_OD_DETAIL_CHECKS_HANDLER_BYTES(                               \
                                index_, access_policy_, semantics_, storage_, block_len_)),      \
     .access = (access_policy_),                                                                 \
     .write_semantics = (semantics_),                                                            \
     .storage = (storage_),                                                                      \
     .handler = IOLINK_OD_HANDLER_NONE,                                                          \
     .backend = IOLINK_OD_BACKEND_HANDLER,                                                       \
     .u.handler = {.read = (read_), .write = (write_)},                                          \
     .block_len = (uint8_t) (block_len_),                                                        \
     .capacity = 0U,                                                                             \
     .range_min = 0U,                                                                            \
     .range_max = 0U,                                                                            \
     .scalar_default = 0U,                                                                       \
     .block_default = NULL,                                                                      \
     .name = (name_),                                                                            \
     .validate = (validate_),                                                                    \
     .on_change = (change_)}

/**
 * @brief 应用对象字典：const 表。
 *
 * 表项自己携带值后端（STORAGE/HANDLER）；钩子与 HANDLER 函数指针
 * 收到的上下文来自设备实例（`iolink_od_ctx_t::self_ref`），因此同一张
 * 表可以被多个实例共享。
 */
struct iolink_od_app
{
    const iolink_od_entry_t* IOLINK_NULLABLE entries; /**< 应用表项数组（空表可为 NULL）。 */
    size_t count;                                     /**< 表项数量。 */

    /**
     * @brief 把应用表项恢复到出厂默认值（可选，见 @c iolink_od_reset_fn ）。
     *
     * NULL 表示应用没有需要额外复位的表项（库只做 DS 集合的复位）。
     *
     * 这是逐项复位的旧钩子；@ref defaults 是整块写入的新入口，两者当前并存。
     * 本包不改变 `reset` 的调用时机与错误语义。
     */
    iolink_od_reset_fn IOLINK_NULLABLE reset;

    /**
     * @brief 整块写入应用默认值（可选，见 @c iolink_od_defaults_fn ）。
     *
     * 由 @ref iolink_od_apply_defaults 调用；库不解释内容，也不逐项复位。
     * NULL 表示应用没有提供默认值入口，此时
     * @ref iolink_od_apply_defaults 返回 `IOLINK_RESULT_INVALID`（配置自相
     * 矛盾，不静默跳过）。
     */
    iolink_od_defaults_fn IOLINK_NULLABLE defaults;
};

/**
 * @brief 值访问上下文：应用表 + 实例单元引用。
 *
 * `self_ref` 指向设备唯一本体单元 `iolink_device_app_t::self`（或独立使用者
 * 自己的同构单元）。持久绑定只保存这个引用，不复制应用指针本身。
 *
 * 该单元在 **`init` 返回后冻结**：初始化完成、数据 ISR 启动之前写入一次，
 * 此后应用与库都不再改写它，因此两个上下文可以把它当作只读单元使用。
 * 引用本身必须覆盖整个使用期（比持有它的上下文存活更久）。
 *
 * 两级缺失语义不同：
 *  - `self_ref == NULL`：**缺失**。必需绑定未建立，读写与钩子在产生任何副作用
 *    之前显式失败（`IOLINK_RESULT_INVALID`）。
 *  - `*self_ref == NULL`：**声明允许的无实例值**。回调按各自契约收到 NULL，
 *    不是缺失。
 */
typedef struct
{
    const iolink_od_app_t* IOLINK_NULLABLE app; /**< 应用表与后端（可为 NULL）。 */
    iolink_app_t* IOLINK_NULLABLE const * IOLINK_NULLABLE
        self_ref; /**< 应用实例单元的引用；NULL = 缺失绑定，
                       目标 NULL = 声明无实例。 */
} iolink_od_ctx_t;

/**
 * @brief datatype codec 描述。
 *
 * IO-Link 线上字节序固定为大端（A.5），因此 codec 不保存字节序字段：
 * 编解码只有一份大端实现，避免出现不可达的小端分支。
 */
typedef struct
{
    uint8_t len;  /**< 定长字节数；0 表示变长（OctetString）。 */
    uint32_t max; /**< 该类型的原生上限。 */
} iolink_od_codec_t;

/** @brief 取 datatype 的 codec 描述；越界返回 NULL。 */
const iolink_od_codec_t* IOLINK_NULLABLE iolink_od_codec(uint8_t datatype);

/**
 * @brief 校验一个待写入值：线长、OctetString 长度上限、标量范围与
 *        表项 validate 钩子。
 *
 * `IOLINK_OD_DT_OCTET_STRING` 表项在 @ref iolink_od_entry_t::block_len
 * 非 0 时把 @p len 超过上限视为长度错误（0x33）；`block_len == 0`
 * 表示不限制（例如 0x0025 这类只读数组对象）。
 *
 * @param entry 表项
 * @param self  应用上下文
 * @param data  线上字节；@p len 为 0 时可为 NULL
 * @param len   @p data 字节数
 * @return 0 接受；0x33 长度不符；0x30 越界；负值为内部错误。
 */
iolink_result_t iolink_od_check_value(const iolink_od_entry_t* entry,
                                      iolink_app_t* IOLINK_NULLABLE self,
                                      const uint8_t* IOLINK_NULLABLE data, size_t len);

/**
 * @brief 把标量线上字节解码为原生值。
 *
 * @return 成功时 `len` 为消耗的字节数；非标量或长度不符时返回错误。
 */
iolink_result_t iolink_od_decode(const iolink_od_entry_t* entry, const uint8_t* data, size_t len,
                                 uint32_t* value);

/**
 * @brief 把标量原生值编码为线上字节（大端）。
 *
 * @return 成功时 `len` 为写入的字节数。
 */
iolink_result_t iolink_od_encode(const iolink_od_entry_t* entry, uint32_t value, uint8_t* out,
                                 size_t cap);

/**
 * @brief 读取表项默认值的线上字节。
 */
iolink_result_t iolink_od_default(const iolink_od_entry_t* entry, uint8_t* out, size_t cap);

/**
 * @brief 表项来自哪张表（`iolink_od_find` / `iolink_od_at` 的来源出参）。
 *
 * 这是“索引归属”的唯一判定结果：调用方不必再用 `handler != NONE`
 * 反推标准表行，来源与查表结果来自同一次解析。
 */
typedef enum
{
    IOLINK_OD_SOURCE_APP = 0,      /**< 应用对象字典（含标签数据与设备专用索引）。 */
    IOLINK_OD_SOURCE_STANDARD = 1, /**< 内建标准对象表。 */
} iolink_od_source_t;

/**
 * @brief 合并命名空间（标准表 + 应用表）中实际生效的入口数。
 *
 * 与 @ref iolink_od_find 使用同一条归属规则：一个入口只被计一次。
 * 见 @ref iolink_od_at 的枚举判据。
 *
 * @param app 应用对象字典；NULL 表示只有标准表。
 */
size_t iolink_od_count(const iolink_od_app_t* IOLINK_NULLABLE app);

/**
 * @brief 合并命名空间中第 @p i 个实际生效的入口。
 *
 * **枚举判据（唯一一条）**：一个入口出现在枚举里，当且仅当
 * `od_find_view(app, entry.index, entry.subindex)` 解析回该入口本身
 * （标准行比较 `row` 指针，应用表项比较 `app` 指针）。顺序固定：先按
 * 标准表行序，再按应用表表序；不保证按索引排序。
 *
 * 因此合并命名空间与 @ref iolink_od_find 不会给出互相矛盾的归属：
 * 被应用表覆盖的固定索引只有标准行，被应用表定义的设备专用索引只有应用
 * 项，两处都出现不了“枚举到但查不到”的入口。标准行在此物化到 @p out
 * （枚举不是热路径），应用表项以副本交出。
 *
 * @param app      应用对象字典；NULL 表示只有标准表。
 * @param i        序号，`0 <= i < iolink_od_count(app)`。
 * @param[out] out 接收表项（标准行在此物化）；NULL 返回
 *                 `IOLINK_RESULT_INVALID`。
 * @param[out] source 接收来源；NULL 表示调用方不关心。
 * @return 命中 `IOLINK_RESULT_OK`；@p i 越界 `IOLINK_RESULT_NOT_HANDLED`
 *         （此时不写 @p out，也不写 @p source）。
 */
iolink_result_t iolink_od_at(const iolink_od_app_t* IOLINK_NULLABLE app, size_t i,
                             iolink_od_entry_t* out, iolink_od_source_t* IOLINK_NULLABLE source);

/**
 * @brief 按索引查表项：先标准表，再应用表，命中的表项复制到 @p out。
 *
 * 标准对象的索引是规范固定值，不允许被应用表覆盖；应用参数使用
 * 设备专用索引范围（0x0040-0x00FE、0x0100+）。内建项在这里按需物化，
 * 应用项同样以副本交出；副本只描述表项本身，其中的值后端指针仍指向应用
 * 声明的存储。
 *
 * 本函数同时是“索引归属”的唯一判定点：@p source 回报命中的表。调用方
 * 不应再根据 `handler != IOLINK_OD_HANDLER_NONE` 或索引区间自行推断来源，
 * 那些写法与这里的优先级规则会在标准索引上给出不同答案。
 *
 * @param app      应用表（可为 NULL）
 * @param index    ISDU 索引
 * @param subindex ISDU 子索引（用于多元素对象的精确匹配）
 * @param out      接收表项的调用方对象；NULL 返回 `IOLINK_RESULT_INVALID`
 * @param[out] source 接收来源；NULL 表示调用方不关心。失败时不写。
 * @return 命中 `IOLINK_RESULT_OK`；未知索引 `IOLINK_RESULT_NOT_HANDLED`
 *         （此时不写 @p out）
 */
iolink_result_t iolink_od_find(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index,
                               uint8_t subindex, iolink_od_entry_t* out,
                               iolink_od_source_t* IOLINK_NULLABLE source);

/**
 * @brief 只在应用表中查找表项。
 *
 * ISDU 分发用它把"应用声明的设备专用索引"置于内建回落项之前。
 * 标准索引的分发不使用它：@ref iolink_od_find 保证标准表优先。
 */
const iolink_od_entry_t* IOLINK_NULLABLE
iolink_od_find_app(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index, uint8_t subindex);

/** @brief 标准表中 storage 为 DS 的表项数量。 */
size_t iolink_od_ds_count(void);

/** @brief 取第 @p i 个标准 DS 表项，物化到 @p out。 */
iolink_result_t iolink_od_ds_at(size_t i, iolink_od_entry_t* out);

/** @brief 应用表中 storage 为 DS 的表项数量；@p app 为 NULL 时返回 0。 */
size_t iolink_od_ds_count_app(const iolink_od_app_t* IOLINK_NULLABLE app);

/** @brief 取第 @p i 个应用 DS 表项；越界返回 NULL。 */
const iolink_od_entry_t* IOLINK_NULLABLE
iolink_od_ds_at_app(const iolink_od_app_t* IOLINK_NULLABLE app, size_t i);

/**
 * @brief index/subindex 是否属于 DS 参数集（标准表优先，其次应用表）。
 *
 * @param app      应用表（可为 NULL）
 * @param index    ISDU 索引
 * @param subindex ISDU 子索引
 */
bool iolink_od_is_ds(const iolink_od_app_t* IOLINK_NULLABLE app, uint16_t index, uint8_t subindex);

/**
 * @brief 把应用表能自己复位的表项写回默认值，再调用应用钩子。
 *
 * SystemCommand 0x82/0x83 与设备层复位共用。库能处理的是
 * `STORAGE` 后端、`handler == IOLINK_OD_HANDLER_NONE`、可写、且**不在 DS 集合**
 * 里的表项——即 `IOLINK_OD_STORAGE_VOLATILE` 参数：它们的默认值就写在表项里
 * （标量 `scalar_default`），但主站无法通过 DS 备份/恢复它们，因此没有别的
 * 路径会复位。标量按 codec 编码后写入；字节串只把长度置 0（空串）。
 *
 * **这里的"清空"是本函数的分工，不是默认值的通用长度约定。**
 * @ref iolink_od_entry_t::block_default 非 NULL 时仍须提供至少 `block_len`
 * 字节（见该字段的说明）；本函数只是选择不用它——`block_len` 是协议上限，
 * 库无从知道"默认内容有多长"。需要具体默认字节的应用在 `reset` 钩子里写。
 *
 * 跳过 `IOLINK_OD_WRITE_TRIGGER` 表项：该语义是"值不保存、动作由 `on_change`
 * 实现"，复位时写默认值会让工厂复位凭空执行一次动作。也跳过不可写
 * （`IOLINK_OD_ACCESS_RO`）表项：它们不是可复位的参量。
 *
 * 复位走统一写路径，所以每条的 `on_change` 都会触发（应用靠它落盘），但
 * **跳过应用自己的 `validate` 钩子**——默认值是构造期常量，不是主站送来的待审
 * 输入。datatype codec 的长度与范围检查仍然生效（与 `iolink_ds_factory_reset()`
 * 同一口径），因此默认值越界的表项会让复位失败。
 *
 * 跳过 `IOLINK_OD_STORAGE_DS` 表项是有意的分工：那部分由
 * `iolink_ds_factory_reset()` 负责（它还要收敛暂存镜像与校验和）。两边都处理
 * 会让同一条表项被写两次、`on_change` 触发两次。调用方按先 DS、后本函数的
 * 顺序组合即可。
 *
 * `HANDLER` 后端（计算型对象）不归库：默认值只存在于应用的实现里，交给
 * `app->reset`。内建处理器表项由 ISDU 层的复位步骤处理，不经过本函数与钩子。
 * 逐项继续——某个表项失败不回滚已生效的，也不阻止其后的表项；返回第一个错误。
 *
 * @param app  应用表（可为 NULL；为 NULL 时直接成功）
 * @param self 应用实例指针，原样传给写钩子与 `app->reset`
 * @return 0 全部成功；否则是第一个失败的编码/写入/钩子错误码（正值是 ISDU
 *         ErrorCode，负值是内部错误）
 * @note 只有 `app->reset` 能报告"库不知道默认值的那部分"的失败。调用方负责把
 *       返回值转成自己的失败形式（ISDU 否定应答，或设备层接口的返回码）。
 */
iolink_result_t iolink_od_reset_app(const iolink_od_app_t* IOLINK_NULLABLE app,
                                    iolink_app_t* IOLINK_NULLABLE self);

/**
 * @brief 应用默认值的唯一入口。
 *
 * 只调用 `app->defaults(self, notify)`；库不解释内容、不逐项复位、不跳过任何
 * 表项，也不做部分回滚。`notify == true` 时等同于一次复位事件。
 *
 * 只允许在主上下文调用（与 @ref iolink_od_reset_app 相同的并发前提）。
 *
 * @param app    应用对象字典；NULL 或 `app->defaults == NULL` 返回
 *               `IOLINK_RESULT_INVALID`（表项自相矛盾，不静默跳过）。
 * @param self   应用实例指针，原样传给回调。
 * @param notify 透传给回调。
 * @return 回调的返回值原样透传；参数错误返回 `IOLINK_RESULT_INVALID`。
 */
iolink_result_t iolink_od_apply_defaults(const iolink_od_app_t* IOLINK_NULLABLE app,
                                         iolink_app_t* IOLINK_NULLABLE self, bool notify);

/** @} */ /* end of iolinki_od */

IOLINK_ASSUME_NONNULL_END

#endif  // IOLINK_OD_H
