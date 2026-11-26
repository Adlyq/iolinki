/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DLL_ISR_INTERNAL_H
#define IOLINK_DLL_ISR_INTERNAL_H

/**
 * @file dll_isr_internal.h
 * @brief DLL ISR 侧跨文件声明（仅供 src/ 使用）。
 *
 * `src/dll_isr.c` 与 `src/dll_isr_rx.c` 之间的库私有入口；
 * 两者都只在数据 ISR 上下文运行，不属于公共 iolink_ API。
 * 参数是共享区：本头文件不引入主上下文类型。
 */

#include "iolinki/internal/dll_shared.h"

bool dll_isr_is_isdu_write(const uint8_t* frame);
bool dll_isr_consume_isdu_write(iolink_dll_shared_t* shared, const uint8_t* frame, uint8_t len);
bool dll_isr_plan_lookup(const iolink_dll_shared_t* shared, const uint8_t* frame, uint8_t len,
                         iolink_reply_plan_t* out);
bool dll_isr_plan_execute(iolink_dll_shared_t* shared, const iolink_reply_plan_t* plan,
                          const uint8_t* frame, uint8_t len, bool staged);
void dll_isr_drain(iolink_dll_shared_t* shared);
void dll_isr_tx_step(iolink_dll_shared_t* shared);

/**
 * @brief 登记"本次 ISR 进入产生了主上下文工作"。
 *
 * 帧完成、帧级长度拒绝、`rx_octet()` 错误与 Timer A 到期调用它；
 * 纯 TX 八位组推进、空泵与只发送主泵暂存的应答不调用。标志由
 * `iolink_dll_process_isr()` 在最外层入口清零，reentry 循环内跨轮累积。
 *
 * @param shared DLL 共享区（`c_isr` 必须已绑定）
 */
static inline void dll_isr_note_main_work(iolink_dll_shared_t* shared)
{
    if ((shared != NULL) && (shared->c_isr != NULL)) {
        shared->c_isr->isr_did_main_work = 1U;
    }
}

/**
 * @brief 读走"本次 ISR 进入产生了主上下文工作"标志。
 *
 * 只由设备层的 `iolink_device_process_isr()` 在 `iolink_dll_process_isr()`
 * 返回后调用；ISR 内的其它路径不得读它（会与下一次进入的入口清零竞争）。
 *
 * @param shared DLL 共享区
 * @return 本次进入产生了主上下文工作时返回 true
 */
static inline bool dll_isr_take_main_work(iolink_dll_shared_t* shared)
{
    if ((shared == NULL) || (shared->c_isr == NULL)) {
        return false;
    }
    const bool worked = (shared->c_isr->isr_did_main_work != 0U);
    shared->c_isr->isr_did_main_work = 0U;
    return worked;
}

/**
 * @brief 主上下文回收 PD-in 发送租约（TX FRAME）。
 *
 * `b_pd_in_captured` 的捕获与释放共用临界区：ISR 在启动长应答前于临界区内
 * 记录捕获槽，主上下文只有在线路空闲时才在同一边界内清回 0xFF。没有
 * `tx_busy()` 的 PHY 无法观测传输结束，租约保持到下一次捕获，由 3 个
 * PD-in 缓冲区吸收（见 `IOLINK_PD_IN_BUFFERS`）。
 */
void dll_pd_lease_reclaim(iolink_dll_shared_t* shared);

#endif /* IOLINK_DLL_ISR_INTERNAL_H */
