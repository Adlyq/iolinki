/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_LOG_H
#define IOLINK_LOG_H

#include <stddef.h>
#include <stdint.h>
#include "iolinki/result.h"
#include "iolinki/types.h"

IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file log.h
 * @brief 协议栈日志打印点与运行时 sink。
 *
 * 库在设备、DLL、ISDU、数据存储和事件路径上提供打印点，但不实现
 * 输出：每条日志都经过上下文中的一个 `iolink_log_sink_t` 汇点，其
 * 回调由应用提供，负责格式化（`vsnprintf`）、级别过滤后的输出以及
 * 时间戳等策略；库只做运行时级别比较和参数转发，不引入 stdio。
 *
 * sink 默认全零（静默）：`write == NULL` 或 `level == SILENT` 时
 * 不产生任何调用。应用通过 `iolink_device_app_t::log_write` /
 * `config.log_level` 在初始化时配置；编译进 ISR 日志时汇点在初始化后锁定，
 * 默认构建允许主上下文运行期改绑。
 */

/**
 * @defgroup iolinki_log 日志
 * @brief 打印点与运行时级别比较。
 * @{
 */

/** @brief 日志级别；数值越大越详细。 */
typedef enum
{
    IOLINK_LOG_LEVEL_SILENT = 0, /**< 关闭输出 */
    IOLINK_LOG_LEVEL_ERROR = 1,  /**< 不可恢复或链路级故障 */
    IOLINK_LOG_LEVEL_WARN = 2,   /**< 可疑但可恢复的状态 */
    IOLINK_LOG_LEVEL_INFO = 3,   /**< 状态迁移与生命周期事件 */
    IOLINK_LOG_LEVEL_DEBUG = 4   /**< 协议细节（索引、长度、计数器） */
} iolink_log_level_t;

#if defined(__GNUC__) || defined(__clang__)
/** @brief 让编译器按 printf 规则校验日志格式串（GCC/Clang）。 */
#define IOLINK_LOG_PRINTF_FORMAT(fmt_index, arg_index) \
    __attribute__((format(printf, fmt_index, arg_index)))
#else
#define IOLINK_LOG_PRINTF_FORMAT(fmt_index, arg_index)
#endif

/**
 * @brief 日志输出回调。
 *
 * @param self  应用上下文（`iolink_device_app_t::self`，或直接 DLL 用户的
 *               `iolink_log_sink_t::self_ref` 指向的实例单元）。
 * @param level 该条日志的级别，已通过 sink 的运行时阈值。
 * @param format printf 风格格式串；在 GCC/Clang 下由编译器校验。
 *
 * 回调应自行格式化并输出。它在主服务上下文中被调用，必须非阻塞；
 * 启用 IOLINK_LOG_ENABLE_ISR 后它也会从数据 ISR 调用，此时必须
 * 满足 ISR 安全要求。
 */
typedef void (*iolink_log_write_fn)(iolink_app_t* IOLINK_NULLABLE self, iolink_log_level_t level,
                                    const char* format, ...) IOLINK_LOG_PRINTF_FORMAT(3, 4);

/**
 * @brief 每个上下文携带的日志汇点。
 *
 * 全零表示静默。`level` 是运行时阈值：只转发级别数值不大于它的
 * 日志。结构体按值嵌入 DLL/ISDU/DS/事件上下文，由设备层在初始化
 * 时一次性写入（数据 ISR 静止期），此后只读。
 *
 * 两级缺失语义：`write == NULL` 是**声明允许的静默汇点**；而 `write != NULL`
 * 时 `self_ref` 必须存在——活动绑定的实例单元缺失是配置错误，
 * `iolink_log_sink_init()` 会显式拒绝，不会静默当成静默汇点。
 */
typedef struct
{
    iolink_log_write_fn IOLINK_NULLABLE write; /**< 输出回调；NULL 表示静默 */
    iolink_app_t* IOLINK_NULLABLE const * IOLINK_NULLABLE
        self_ref;             /**< 传给 @ref write 的实例单元引用；NULL = 缺失绑定 */
    iolink_log_level_t level; /**< 运行时阈值（0 = 静默） */
} iolink_log_sink_t;

/**
 * @brief 初始化一个日志汇点。
 *
 * 供直接使用 DLL/ISDU 等子上下文（不经由 iolink_device_init()）的
 * 集成代码使用；设备层会自动完成同样的绑定。
 *
 * `write == NULL` 是合法的静默汇点（`self_ref` 可以是 NULL）。`write != NULL`
 * 却缺少 `self_ref` 是活动绑定缺失，属于配置错误，本函数不写任何字段并返回
 * 负值，而不是静默降级为静默汇点。
 *
 * @param sink     要初始化的汇点
 * @param write    输出回调；NULL 表示静默
 * @param self_ref 实例单元引用；回调为 NULL 时可为 NULL
 * @param level    运行时阈值
 * @return 0 成功；`IOLINK_RESULT_INVALID` 表示 @p sink 为 NULL，或
 *         @p write 非 NULL 而 @p self_ref 为 NULL。
 */
static inline int iolink_log_sink_init(
    iolink_log_sink_t* sink, iolink_log_write_fn IOLINK_NULLABLE write,
    iolink_app_t* IOLINK_NULLABLE const * IOLINK_NULLABLE self_ref, iolink_log_level_t level)
{
    if ((sink == NULL) || ((write != NULL) && (self_ref == NULL))) {
        return IOLINK_RESULT_INVALID;
    }
    sink->write = write;
    sink->self_ref = self_ref;
    sink->level = level;
    return 0;
}

/**
 * @brief 低级转发宏：运行时检查 sink 与阈值后调用回调。
 *
 * 传参表达式只会在实际输出时求值；`sink` 可以为 NULL。实例单元缺失
 * （`self_ref == NULL`）时不调用回调，避免把缺失当成无实例静默转发。
 */
#define IOLINK_LOG_WRITE(sink, lvl, ...)                                                  \
    do {                                                                                  \
        const iolink_log_sink_t* iolink_log_sink_ = (sink);                               \
        if ((iolink_log_sink_ != NULL) && (iolink_log_sink_->write != NULL) &&            \
            (iolink_log_sink_->self_ref != NULL) && ((lvl) <= iolink_log_sink_->level)) { \
            iolink_log_sink_->write(*iolink_log_sink_->self_ref, (lvl), __VA_ARGS__);     \
        }                                                                                 \
    } while (0)

/**
 * @name 编译期日志级别
 *
 * 与运行时的 `iolink_log_level_t` 是两件事：运行时级别只缩小输出量，格式
 * 字符串仍然留在镜像里；这里把高于所选级别的消息**整条**编译掉（连同它的
 * 格式字符串）。默认 @c IOLINK_LOG_COMPILE_DEBUG（全部保留，行为与不带该
 * 宏时相同）。
 *
 * ROM 预算只按无日志构建衡量（`tools/size_matrix.py` 以 0 编译），因此诊断
 * 信息的体积不受 size 门禁限制；需要精简镜像的应用可以自己调低这个值。
 *
 * 取值必须是数字或下面的 `IOLINK_LOG_COMPILE_*` 宏：**不能**用运行时枚举
 * `IOLINK_LOG_LEVEL_*`，那些标识符对预处理器不可见，会被当成 0 从而静默
 * 关闭全部日志（`-Wundef` 会提示）。
 * @{
 */
#define IOLINK_LOG_COMPILE_SILENT 0 /**< 不编译任何日志消息。 */
#define IOLINK_LOG_COMPILE_ERROR 1  /**< 只保留 ERROR。 */
#define IOLINK_LOG_COMPILE_WARN 2   /**< ERROR + WARN。 */
#define IOLINK_LOG_COMPILE_INFO 3   /**< ERROR + WARN + INFO。 */
#define IOLINK_LOG_COMPILE_DEBUG 4  /**< 全部（默认）。 */
#ifndef IOLINK_LOG_COMPILE_LEVEL
#define IOLINK_LOG_COMPILE_LEVEL IOLINK_LOG_COMPILE_DEBUG
#endif
#if (IOLINK_LOG_COMPILE_LEVEL < IOLINK_LOG_COMPILE_SILENT) || \
    (IOLINK_LOG_COMPILE_LEVEL > IOLINK_LOG_COMPILE_DEBUG)
#error "IOLINK_LOG_COMPILE_LEVEL must be 0..4 (IOLINK_LOG_COMPILE_SILENT..DEBUG)"
#endif
/** @} */

/** @brief 输出 ERROR 级日志。 */
#if IOLINK_LOG_COMPILE_LEVEL >= IOLINK_LOG_COMPILE_ERROR
#define IOLINK_LOG_ERROR(sink, ...) IOLINK_LOG_WRITE((sink), IOLINK_LOG_LEVEL_ERROR, __VA_ARGS__)
#else
#define IOLINK_LOG_ERROR(sink, ...) ((void) (sink))
#endif
/** @brief 输出 WARN 级日志。 */
#if IOLINK_LOG_COMPILE_LEVEL >= IOLINK_LOG_COMPILE_WARN
#define IOLINK_LOG_WARN(sink, ...) IOLINK_LOG_WRITE((sink), IOLINK_LOG_LEVEL_WARN, __VA_ARGS__)
#else
#define IOLINK_LOG_WARN(sink, ...) ((void) (sink))
#endif
/** @brief 输出 INFO 级日志。 */
#if IOLINK_LOG_COMPILE_LEVEL >= IOLINK_LOG_COMPILE_INFO
#define IOLINK_LOG_INFO(sink, ...) IOLINK_LOG_WRITE((sink), IOLINK_LOG_LEVEL_INFO, __VA_ARGS__)
#else
#define IOLINK_LOG_INFO(sink, ...) ((void) (sink))
#endif
/** @brief 输出 DEBUG 级日志。 */
#if IOLINK_LOG_COMPILE_LEVEL >= IOLINK_LOG_COMPILE_DEBUG
#define IOLINK_LOG_DEBUG(sink, ...) IOLINK_LOG_WRITE((sink), IOLINK_LOG_LEVEL_DEBUG, __VA_ARGS__)
#else
#define IOLINK_LOG_DEBUG(sink, ...) ((void) (sink))
#endif

/**
 * @brief 启用数据 ISR 路径上的日志（默认 0）。
 *
 * ISR 打印点使用独立的 IOLINK_LOG_ISR_* 系列：即使主宏已配置，它们
 * 也只在置 1 时转发。这样可以在不改变主服务日志的前提下单独评估
 * ISR 日志的时序影响。
 */
#ifndef IOLINK_LOG_ENABLE_ISR
#define IOLINK_LOG_ENABLE_ISR 0
#endif

#if IOLINK_LOG_ENABLE_ISR
#define IOLINK_LOG_ISR_ERROR(sink, ...) IOLINK_LOG_ERROR((sink), __VA_ARGS__)
#define IOLINK_LOG_ISR_WARN(sink, ...) IOLINK_LOG_WARN((sink), __VA_ARGS__)
#define IOLINK_LOG_ISR_INFO(sink, ...) IOLINK_LOG_INFO((sink), __VA_ARGS__)
#define IOLINK_LOG_ISR_DEBUG(sink, ...) IOLINK_LOG_DEBUG((sink), __VA_ARGS__)
#else
#define IOLINK_LOG_ISR_ERROR(sink, ...) ((void) 0)
#define IOLINK_LOG_ISR_WARN(sink, ...) ((void) 0)
#define IOLINK_LOG_ISR_INFO(sink, ...) ((void) 0)
#define IOLINK_LOG_ISR_DEBUG(sink, ...) ((void) 0)
#endif

/** @} */ /* iolinki_log 结束 */

IOLINK_ASSUME_NONNULL_END
#endif /* IOLINK_LOG_H */
