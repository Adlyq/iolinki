/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_PUMP_SCHEDULE_INTERNAL_H
#define IOLINK_PUMP_SCHEDULE_INTERNAL_H

/**
 * @file pump_schedule_internal.h
 * @brief 主泵调度聚合的库私有入口（仅供 src/ 使用）。
 *
 * `iolink_device_process()` 的返回值在这里计算；这些函数不进公开头，因为
 * 应用只应看到最终结果，而不是判据组合。
 */

#include <stdint.h>

#include "iolinki/types.h"

IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @brief 距离下一次必须调用主泵的相对毫秒数。
 *
 * @return `IOLINK_PUMP_NOW`（有活）/ `IOLINK_PUMP_FOREVER`（无事可做且无截止
 *         时间）/ 其余为向上取整且最小 1 的毫秒数
 * @note 只读，但会采样一次时钟；主上下文专属。
 */
uint32_t device_pump_delay_ms(iolink_device_ctx_t* ctx);

/**
 * @brief 抗自旋保险：把"连续返回 NOW 且待办没变"降级为 1 ms。
 *
 * @param ctx 设备上下文
 * @param delay_ms `device_pump_delay_ms()` 的结果
 * @return 可能被降级的延迟值
 */
uint32_t device_pump_spin_guard(iolink_device_ctx_t* ctx, uint32_t delay_ms);

IOLINK_ASSUME_NONNULL_END

#endif /* IOLINK_PUMP_SCHEDULE_INTERNAL_H */
