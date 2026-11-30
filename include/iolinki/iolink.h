/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_H
#define IOLINK_H

#include <stdint.h>
#include <stdbool.h>
#include "iolinki/phy.h"

#include "iolinki/types.h"
IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file iolink.h
 * @brief 共享的 IO-Link 协议栈类型
 */

/**
 * @defgroup iolinki_core 核心类型与波特率
 * @brief 共享的 IO-Link 枚举、配置与回调类型。
 * @{
 */

/**
 * @brief IO-Link M 序列类型
 *
 * 定义通信周期的帧结构与能力。
 * 参见 IO-Link Interface and System Specification V1.1.2，第 7.3 节。
 */
typedef enum
{
    IOLINK_M_SEQ_TYPE_0 = 0U,   /**< Type 0：1 个 OD 八位组，无 PD。 */
    IOLINK_M_SEQ_TYPE_1_1 = 1U, /**< Type 1_1：2 个 PD 八位组，无 OD（仅旧版交错）。 */
    IOLINK_M_SEQ_TYPE_1_2 = 2U, /**< Type 1_2：2 个 OD 八位组，无 PD（A.7）。 */
    IOLINK_M_SEQ_TYPE_1_V = 3U, /**< Type 1_V：8 或 32 个 OD 八位组，无 PD（A.8）。 */
    IOLINK_M_SEQ_TYPE_2_1 = 4U, /**< Type 2_1：1 个 PD-in + 1 个 OD，无 PD-out（A.9）。 */
    IOLINK_M_SEQ_TYPE_2_2 = 5U, /**< Type 2_2：2 个 PD-in + 1 个 OD，无 PD-out（A.10）。 */
    IOLINK_M_SEQ_TYPE_2_V = 6U, /**< Type 2_V：0..32 个 PD 输入/输出 + 1/2/8/32 个 OD（A.14）。 */
    IOLINK_M_SEQ_TYPE_2_3 = 7U, /**< Type 2_3：1 个 PD-out + 1 个 OD，无 PD-in（A.11）。 */
    IOLINK_M_SEQ_TYPE_2_4 = 8U, /**< Type 2_4：2 个 PD-out + 1 个 OD，无 PD-in（A.12）。 */
    IOLINK_M_SEQ_TYPE_2_5 = 9U, /**< Type 2_5：1 个 PD-in + 1 个 PD-out + 1 个 OD（A.13）。 */
} iolink_m_seq_type_t;

/** @brief ::iolink_m_seq_type_t 的最大有效值（用于范围检查）。 */
#define IOLINK_M_SEQ_TYPE_MAX IOLINK_M_SEQ_TYPE_2_5

/**
 * @brief 将 Table B.3 的周期时间八位组解码为微秒。
 * @param value 周期时间八位组（位 7:6 为时基，位 5:0 为乘数）。
 * @return 周期时间，单位为微秒；保留时基返回 0。
 */
static inline uint32_t iolink_cycle_time_to_us(uint8_t value)
{
    switch (value >> 6) {
        case 0U:
            return (uint32_t) (value & 0x3FU) * 100U;
        case 1U:
            return 6400U + (uint32_t) (value & 0x3FU) * 400U;
        case 2U:
            return 32000U + (uint32_t) (value & 0x3FU) * 1600U;
        default:
            return 0U;
    }
}

/**
 * @brief 将以 0.1 ms 为单位的周期时间编码为 Table B.3 八位组。
 *
 * 时基为位 7:6，乘数为位 5:0，参见 Table B.3。值为 0 时
 * 编码为 0x00，B.1.3 将其定义为 "no MinCycleTime provided"；低于
 * 最小值 0.4 ms 的值被钳制到 0.4 ms；高于 132.8 ms 的值
 * 饱和于 132.8 ms（时基 10，乘数 63）。位于可表示步长
 * 之间的值向上取整，因此编码得到的最小值绝不会声称
 * 比请求更短的周期时间。
 * @param units100us 周期时间，单位为 100 us（0.1 ms）。
 * @return 按 Table B.3 编码的八位组。
 */
static inline uint8_t iolink_cycle_time_encode(uint16_t units100us)
{
    if (units100us == 0U) {
        return 0x00U; /* B.1.3：未提供 MinCycleTime。 */
    }
    if (units100us < 4U) {
        units100us = 4U; /* Table B.3 的最小值为 0.4 ms。 */
    }
    if (units100us <= 63U) {
        return (uint8_t) units100us; /* 0.1 ms × 乘数：0.4 .. 6.3 ms */
    }
    if (units100us <= 316U) {
        const uint16_t m = (uint16_t) ((units100us - 64U + 3U) / 4U); /* 向上取整到 0.4 ms 步长 */
        return (uint8_t) (0x40U | (uint8_t) m);
    }
    /* 32.0 ms + 1.6 ms × 乘数。317..320 均向上取整为乘数 0。 */
    const uint32_t excess = (units100us > 320U) ? ((uint32_t) units100us - 320U) : 0U;
    uint32_t m = (excess + 15U) / 16U; /* 向上取整到 1.6 ms 步长 */
    if (m > 63U) {
        m = 63U; /* 饱和于 132.8 ms */
    }
    return (uint8_t) (0x80U | (uint8_t) m);
}

/**
 * @brief M 序列类型的默认 OD 八位组数量 m（Table A.10）。
 *
 * 只作为应用选择合法 `stack.od_width` 的参考值：库不会用它推导配置，
 * `stack.od_width` 必须由应用显式给出。
 *
 * 返回 0 表示该类型没有 OD 八位组（TYPE_1_1 不得用于 V1.1.5 设备），
 * 不是可用的宽度。TYPE_2_V 的宽度随应用 PD/OD 配置变化，这里的 1 只是
 * Table A.10 的最小项，应用应按自己的对象字典选择。
 *
 * @param m_seq_type M 序列类型值。
 * @return 默认 OD 宽度，以字节计。
 */
static inline uint8_t iolink_mseq_default_od_width(uint8_t m_seq_type)
{
    switch (m_seq_type) {
        case IOLINK_M_SEQ_TYPE_1_1:
            return 0U;
        case IOLINK_M_SEQ_TYPE_1_2:
            return 2U;
        case IOLINK_M_SEQ_TYPE_1_V:
            return 8U;
        default:
            return 1U;
    }
}

/**
 * @brief 给定类型与 OD 宽度时，返回 OPERATE M 序列代码（Table A.10）。
 * @param m_seq_type M 序列类型值。
 * @param od_width OD 八位组数量 m。
 * @return OPERATE 代码 0..7。
 */
static inline uint8_t iolink_mseq_operate_code(uint8_t m_seq_type, uint8_t od_width)
{
    switch (m_seq_type) {
        case IOLINK_M_SEQ_TYPE_1_2:
            return 1U;
        case IOLINK_M_SEQ_TYPE_1_V:
            return (od_width >= 32U) ? 7U : 6U;
        case IOLINK_M_SEQ_TYPE_2_V:
            switch (od_width) {
                case 2U:
                    return 5U;
                case 8U:
                    return 6U;
                case 32U:
                    return 7U;
                default:
                    return 4U;
            }
        default:
            return 0U;
    }
}

/**
 * @name 协议兼容位（运行时能力）
 *
 * 这些位由 `iolink_stack_config_t::compat_flags` 提供。
 * 构建期 `-DIOLINK_COMPAT_*` / `-DIOLINK_DS_LEGACY_IMAGE_SUB0` 仍然有效，
 * 作为镜像的默认值（见 `iolink_caps_resolve()`）。
 * @{
 */
/** @brief 接受 V1.0 的 STARTUP -> OPERATE DeviceOperate（0x99）捷径。 */
#define IOLINK_STACK_COMPAT_V10_STARTUP_OPERATE 0x01U
/** @brief 在 OPERATE 激活时应答 TYPE_0 页读取。 */
#define IOLINK_STACK_COMPAT_TYPE0_PAGE_READ_OPERATE 0x02U
/** @brief 在 DataStorageIndex 子索引 0 上保留整镜像载荷。 */
#define IOLINK_STACK_COMPAT_DS_LEGACY_IMAGE_SUB0 0x04U
/** @} */

/**
 * @name 协议栈能力开关（运行时能力）
 * @{
 */
/** @brief 端口要求所有应答都由 ISR 发送；PHY 必须提供 request_service()。 */
#define IOLINK_STACK_FLAG_REQUIRE_ISR_TX 0x01U
/** @brief 运行时关闭 SystemCommand 处理（逐条命令回 FUNC_NOTAVAIL）。 */
#define IOLINK_STACK_FLAG_NO_SYSTEM_COMMAND 0x02U
/** @} */

/**
 * @name 时序强制默认值选择
 * @{
 */
/** @brief 使用构建档位的默认值（`IOLINK_TIMING_ENFORCE_DEFAULT`）。 */
#define IOLINK_STACK_TIMING_DEFAULT 0U
/** @brief 强制检查 T_REN 看门狗与 t_cycle。 */
#define IOLINK_STACK_TIMING_ENFORCE 1U
/** @brief 仅测量并计数，不强制。 */
#define IOLINK_STACK_TIMING_MEASURE 2U
/** @} */

/**
 * @brief IO-Link 协议栈配置
 *
 * 保存初始化协议栈行为所需的参数。
 */
typedef struct
{
    iolink_m_seq_type_t m_seq_type; /**< 设备支持的主 M 序列类型 */
    uint8_t min_cycle_time;         /**< 最小周期时间，单位为 0.1ms（例如 20 = 2.0ms） */
    uint8_t pd_in_len;              /**< 过程数据输入长度（设备到主站），以字节计 */
    uint8_t pd_out_len;             /**< 过程数据输出长度（主站到设备），以字节计 */
    uint32_t t_pd_us;               /**< 上电延迟（t_pd），单位为微秒 */
    uint8_t od_width;               /**< OD 八位组数（Table A.10），必须显式给出 1/2/8/32；
                                         0 视为配置错误（`IOLINK_DEVICE_INIT_ERR_OD_WIDTH`） */
    uint8_t master_lost_cycles;     /**< 触发 master_lost 前允许丢失的主站周期数；0 表示禁用 */

    /* --- 运行时能力 ---------------------------------------------------- */
    uint8_t compat_flags;         /**< IOLINK_STACK_COMPAT_* 位（构建期默认值按位或进来） */
    uint8_t flags;                /**< IOLINK_STACK_FLAG_* 位 */
    uint8_t timing_enforce;       /**< IOLINK_STACK_TIMING_*；DEFAULT = 构建档位默认值 */
    uint8_t reserved;             /**< 保留，必须为 0 */
    uint16_t event_min_appear_ms; /**< 事件最短出现间隔（ms）；0 = 构建默认 */
    uint16_t event_min_repeat_ms; /**< 同一事件重复上报间隔（ms）；0 = 构建默认 */
    uint16_t idle_timeout_ms;     /**< 1 s 静默链路诊断窗口（ms）。0（默认）= 关闭。
                                       关闭后 `IOLINK_TIMER_IDLE` 不装载，主泵在没有其它
                                       截止时间时才能真正返回 `IOLINK_PUMP_FOREVER`；
                                       该定时器每周期重装，等价于常驻 1 Hz 唤醒。 */
    uint16_t fault_poll_ms;       /**< PHY 故障位轮询上限间隔（ms）。0（默认）= 只在主泵
                                       已因其它原因运行时采样。`get_faults()` 是拉取接口，
                                       空闲期不采样会漏报瞬时故障边沿；电平式采样保证
                                       "主站回来时仍存在"的故障一定被报出。需要空闲期
                                       边沿统计的设备显式设值，并把该周期唤醒计入功耗。 */
} iolink_stack_config_t;

/**
 * @brief 传递给应用复位处理器的复位请求类型。
 */
typedef enum
{
    IOLINK_RESET_DEVICE = 0,      /**< System Command 0x80（设备复位） */
    IOLINK_RESET_APPLICATION = 1, /**< System Command 0x81（应用复位） */
    IOLINK_RESET_FACTORY = 2,     /**< System Command 0x82（恢复出厂设置） */
    IOLINK_RESET_BACK_TO_BOX = 3  /**< System Command 0x83（恢复交付状态） */
} iolink_reset_type_t;

/** @} */ /* end of iolinki_core */

IOLINK_ASSUME_NONNULL_END
#endif  // IOLINK_H
