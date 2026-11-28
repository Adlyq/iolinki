/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file pump_schedule_probe.h
 * @brief 测试侧对 `device_pump_delay_ms()` 的薄包装。
 *
 * 该函数属于库私有（`src/pump_schedule_internal.h`），测试只通过
 * `tests/dll_access.h` 触及内部布局。本头把"设备上下文 → 调度结果"的转换
 * 收在一处。
 *
 * 为什么不用公开的 `iolink_device_process()`：那个入口会**执行**一轮主泵
 * （消费邮箱、清标志），而调度用例需要的是"给定当前状态，返回值是多少"。
 * 直接调聚合函数才能把"判据"与"副作用"分开测。
 */

#ifndef TEST_PUMP_SCHEDULE_PROBE_H_
#define TEST_PUMP_SCHEDULE_PROBE_H_

#include <stdint.h>

#include "iolinki/device.h"

#include "pump_schedule_internal.h"

/**
 * @brief 计算当前状态下主泵应当在多少毫秒后再运行。
 *
 * @return `IOLINK_PUMP_NOW` / `IOLINK_PUMP_FOREVER` / 相对毫秒数
 * @note 不推进状态机、不清任何标志，但**会采样一次时钟**（判据与截止时间
 *       都以同一时刻为基准）。
 */
static inline uint32_t pump_probe_delay_ms(iolink_device_ctx_t* ctx)
{
    return device_pump_delay_ms(ctx);
}

/**
 * @brief 直接驱动抗自旋保险（`iolink_device_process()` 内部会调用它）。
 *
 * @param ctx 设备上下文
 * @param delay_ms `pump_probe_delay_ms()` 的结果
 * @return 可能被降级为 1 ms 的延迟值
 */
static inline uint32_t pump_probe_spin_guard(iolink_device_ctx_t* ctx, uint32_t delay_ms)
{
    return device_pump_spin_guard(ctx, delay_ms);
}

/** @brief 是否有待执行的延迟动作（复位等）。 */
static inline bool pump_probe_has_deferred(const iolink_dll_main_t* dll)
{
    return dll->deferred != IOLINK_DEFERRED_NONE;
}

#endif /* TEST_PUMP_SCHEDULE_PROBE_H_ */
