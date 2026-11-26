/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_PORT_FREERTOS_H
#define IOLINK_PORT_FREERTOS_H

/**
 * @file port_freertos.h
 * @brief 可选的 FreeRTOS 端口配置（不进入默认构建）。
 *
 * 用法：在构建系统中把它作为端口配置头启用
 *
 * @code
 * -DIOLINK_PORT_CONFIG_FILE='"iolinki/port_freertos.h"'
 * @endcode
 *
 * 或在自己工程的端口配置头里 `#include "iolinki/port_freertos.h"`。
 *
 * 本文件**不包含任何 FreeRTOS 头文件**：`FreeRTOS.h` / `task.h` 必须由应用
 * 在它之前包含。这样库仓库本身不引入 FreeRTOS 依赖，而应用仍然得到原生
 * 实现，而不是一份需要自己抄的示例。
 *
 * 它只提供三样东西：
 *
 *  1. `IOLINK_CRITICAL_ENTER/EXIT`：token 形式的 IRQ 屏蔽，取代
 *     `src/platform.c` 的弱默认实现。token 来自
 *     `portSET_INTERRUPT_MASK_FROM_ISR()`，因此**同一个**实现可以同时从任务
 *     与中断里调用，不需要在运行期猜测上下文（没有
 *     `xPortIsInsideInterrupt()`，它在部分 port 上不存在）。
 *  2. `IOLINK_ATOMIC_LOAD/STORE_IMPL`：真实的获取/释放语义，取代
 *     `volatile` + 全屏障。库仍然只用单次加载/存储，不引入读-改-写原子。
 *  3. `iolink_ms_to_ticks_ceil()`：向上取整的毫秒→tick 换算。
 *
 * @par 中断优先级前提
 *
 * 数据中断**必须**位于 `configMAX_SYSCALL_INTERRUPT_PRIORITY` 这一级（或其
 * 下，即数值更大），否则 `portSET_INTERRUPT_MASK_FROM_ISR()` 屏蔽不到它，
 * 库的临界区就失去意义，`dll_state_commit()` 的序号协议与 `dll_send()` 的
 * 应答发布都会撕裂。同一前提让数据 ISR 里可以合法调用
 * `vTaskNotifyGiveFromISR()`，端口在同一个 handler 里做 notify 即可。
 *
 * 代价在任务侧：任何 `taskENTER_CRITICAL()` 都会推后数据中断，必须保证最坏
 * 情况仍满足 t_A（COM3 约 43 µs）。
 *
 * @par 编译器要求
 *
 * 发布字的获取/释放语义用 `__atomic_load_n` / `__atomic_store_n`，它们是
 * GCC/Clang 内建；**ARM Compiler 5（AC5）不提供**。AC5 端口请改用
 * `IOLINK_FENCE_LEVEL` 分级 + 默认 `volatile` 实现，不要定义
 * `IOLINK_ATOMIC_*_IMPL`。
 *
 * @par 为什么不用 `pdMS_TO_TICKS()`
 *
 * `pdMS_TO_TICKS()` 向下取整：`configTICK_RATE_HZ < 1000` 时
 * `pdMS_TO_TICKS(1) == 0`，`ulTaskNotifyTake(pdTRUE, 0)` 会立即返回，
 * 把"按截止时间睡眠"退化成忙等；`pdMS_TO_TICKS(0xFFFFFFFF)` 还会在乘法处
 * 溢出。所以这里自带 ceil 版本，并且先把 `IOLINK_PUMP_FOREVER` 摘出去。
 */

#include "iolinki/port.h"

#include "FreeRTOS.h"
#include "task.h"

/* -------------------------------------------------------------------------
 * 临界区：token 形式
 *
 * 这是**覆盖**头：port.h 已经按 profile 定义了默认宏，这里显式撤下再换成
 * FreeRTOS 原生实现，因此 `#undef` 是有意的，不是绕过保护。
 * ------------------------------------------------------------------------- */

#undef IOLINK_CRITICAL_ENTER
#undef IOLINK_CRITICAL_EXIT

/**
 * @brief 进入临界区，返回需要保存的中断屏蔽状态。
 *
 * `portSET_INTERRUPT_MASK_FROM_ISR()` 语义上就是"保存并屏蔽"，它的返回值必须
 * 原样交回 `portCLEAR_INTERRUPT_MASK_FROM_ISR()`，因此直接作为 token。
 * 该 API 在任务上下文同样可用（FreeRTOS 文档允许），所以不需要按上下文分流。
 */
#define IOLINK_CRITICAL_ENTER() ((iolink_critical_state_t) portSET_INTERRUPT_MASK_FROM_ISR())

/** @brief 退出临界区，恢复 @p state 捕获的屏蔽状态。 */
#define IOLINK_CRITICAL_EXIT(state) portCLEAR_INTERRUPT_MASK_FROM_ISR((UBaseType_t) (state))

/* 宏已接管：初始化不需要探测 platform.c 的弱默认实现。 */
#undef IOLINK_PLATFORM_CRITICAL_READY
#define IOLINK_PLATFORM_CRITICAL_READY 1

/* -------------------------------------------------------------------------
 * 发布字：真实的获取/释放语义
 *
 * 库只做单次加载/存储，不做读-改-写，因此这里不需要也不应该引入
 * `__atomic_fetch_*`：Cortex-M0 / RV32I 都没有原子 RMW 指令。
 * ------------------------------------------------------------------------- */

/** @brief 以获取语义读取发布字。 */
#define IOLINK_ATOMIC_LOAD_IMPL(word) __atomic_load_n((word), __ATOMIC_ACQUIRE)

/** @brief 以释放语义写入发布字（此前的数据写入必须先完成）。 */
#define IOLINK_ATOMIC_STORE_IMPL(word, value) __atomic_store_n((word), (value), __ATOMIC_RELEASE)

/* -------------------------------------------------------------------------
 * 毫秒 → tick：向上取整
 * ------------------------------------------------------------------------- */

/**
 * @brief 把"还有多少毫秒就该再调一次主泵"换算成 tick 数。
 *
 * @param delay_ms `iolink_device_process()` 的返回值：`IOLINK_PUMP_NOW`（0）、
 *                 相对毫秒数，或 `IOLINK_PUMP_FOREVER`。
 * @return 传给 `ulTaskNotifyTake()` / `xTaskNotifyWait()` 的 timeout。
 *         `IOLINK_PUMP_FOREVER` 映射为 `portMAX_DELAY`；其余按 tick 向上取整，
 *         且最小为 1，避免 0 tick 变成忙等。
 *
 * @note 这个函数是纯计算，不读时钟，可以在任何上下文调用。
 */
static inline TickType_t iolink_ms_to_ticks_ceil(uint32_t delay_ms)
{
    if (delay_ms == 0U) {
        return (TickType_t) 0U;
    }
    if (delay_ms == 0xFFFFFFFFU) {
        return portMAX_DELAY;
    }

    const uint32_t hz = (uint32_t) configTICK_RATE_HZ;
    /* 先拆成整秒与余数，避免 delay_ms * hz 在 32 位乘法处溢出。 */
    uint64_t ticks = ((uint64_t) (delay_ms / 1000U)) * (uint64_t) hz;
    const uint32_t rest_ms = delay_ms % 1000U;
    if (rest_ms != 0U) {
        ticks += ((uint64_t) rest_ms * (uint64_t) hz + 999U) / 1000U;
    }
    if (ticks == 0U) {
        return (TickType_t) 1U;
    }
    if (ticks >= (uint64_t) portMAX_DELAY) {
        return portMAX_DELAY;
    }
    return (TickType_t) ticks;
}

#endif /* IOLINK_PORT_FREERTOS_H */
