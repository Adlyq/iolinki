/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DLL_ISR_H
#define IOLINK_DLL_ISR_H

#include "iolinki/dll.h"

#include "iolinki/types.h"
IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file dll_isr.h
 * @brief 数据 ISR 独占的 DLL 状态。
 *
 * 只有 dll_isr*.c（以及负责布局的容器头 dll_ctx.h）包含此文件。
 * 主上下文（src/dll*.c，dll_isr*.c 除外）不包含它，因此无法引用这些字段。
 */
struct iolink_dll_isr
{
    IOLINK_ATOMIC_UINT_T isr_isdu_adopted; /**< 由 ISR 采纳的字 */

    uint8_t isr_isdu_len; /**< 采纳的应答长度（0 = 无） */

    uint8_t isr_isdu_sel; /**< 采纳的应答缓冲区索引 */

    uint8_t isr_isdu_idx; /**< 下一个应答字节（由 ISR 推进） */

    uint8_t isr_isdu_seg_idx; /**< 最后服务的段偏移 */

    uint8_t isr_isdu_last_flowctrl; /**< 最后接受的 FlowCTRL（0xFF = 无） */

    /* 原始字节 ISR 泵状态（由库拥有，由 PHY 数据
     * 中断驱动）。ISR 上下文只触碰这些字段；应答
     * 暂存缓冲区与字节喂送由库拥有（PHY 只负责
     * SPI 电气访问）。 */
#if IOLINK_ISR_RX_MODE == IOLINK_ISR_RX_BYTE
    uint8_t isr_rx_buf[IOLINK_M_SEQ_MAX_LEN]; /**< 已累积的 RX 字节 */
    uint8_t isr_rx_cnt;                       /**< 本帧已累积的字节 */
    uint8_t isr_rx_acc;                       /**< 按 A.1.6 逐字节累积的校验和 */
    uint8_t isr_rx_expect;                    /**< 期望长度（0 = 未知） */
#endif

    volatile uint8_t stack_tick_pending; /**< Timer B 节拍已授权一个
                                              主上下文服务窗口 */

    volatile uint8_t isr_reentry_pending; /**< 一个抢占的泵调用
                                                已延后到外层调用 */

    const uint8_t* isr_tx_base; /**< 当前应答来源：
                                     长 PD 应答为 pd_in[active]，
                                     短应答/主上下文应答为
                                     m_isr_tx_payload */

    /* 流式应答的长度与 CKS 标志：只在 ISR 内写。主上下文暂存的元数据
     * （dll_shared.h 的 m_stage_len/m_stage_has_cks）在 b_isr_tx_pending 取走时
     * 一次读入这里，此后不再回读，因此在途帧不受后续暂存影响。 */
#if IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_BYTE
    volatile uint8_t tx_stream_len; /**< 当前流式应答的载荷字节数 */

    volatile uint8_t tx_stream_has_cks; /**< 1 = 载荷之后追加计算出的 CKS */
#endif

    volatile uint8_t isr_tx_flags; /**< CKS 状态标志 */

    volatile uint8_t isr_tx_acc; /**< 运行中的校验和累加器 */

    /**
     * @brief 本次 ISR 进入是否产生了主上下文工作（ISR 独占）。
     *
     * `dll_isr_entry()` 在入口清 0；帧完成、帧级长度拒绝、`rx_octet()` 错误与
     * Timer A 到期把它置 1。纯 TX 八位组推进、空泵与"只发送主泵暂存的应答"
     * 不置位。设备层用它决定 `iolink_device_process_isr()` 的返回值，端口据此
     * 决定是否唤醒主泵任务。
     */
    uint8_t isr_did_main_work;
};

IOLINK_ASSUME_NONNULL_END
#endif /* IOLINK_DLL_ISR_H */
