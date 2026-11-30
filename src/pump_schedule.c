/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file pump_schedule.c
 * @brief 主泵调度：这次有没有活、下次什么时候必须再来。
 *
 * `iolink_device_process()` 的返回值由这里回答。两条判据必须**同源**：
 *
 *  - "现在有活"（§has_work）决定返回 `IOLINK_PUMP_NOW`；
 *  - "还要多久"（§延迟聚合）决定其余返回值。
 *
 * 两者分开写会出现"返回非零但实际有活"的睡死缺陷，因此它们都由
 * `pump_delay_ms()` 一个入口计算。
 *
 * 延迟聚合的纳入规则（重要）：
 *
 *  - `DEADLINE` 类 timer 有到期动作，参与；
 *  - `t_PD` / `T_WU` 会拦住邮箱推进（它们在 `dll_consume_isr_mailbox()`
 *    之前提前返回），因此**也必须参与**——否则主泵会睡过窗口，邮箱里的帧
 *    永远不被消费；
 *  - `t_REN` / `t_CYCLE` / `t_A` 每帧装载、没有到期动作、也不拦邮箱，
 *    **不参与**：纳入它们会让每个 MasterCycle 都白醒一次，正好抵消本改造。
 */

#include "iolinki/device.h"
#include "iolinki/port.h"
#include "iolinki/internal/wiring.h"
#include "dll_internal.h"
#include "dll_isr_internal.h"
#include "pump_schedule_internal.h"
#include "events_internal.h"
#include "isdu_internal.h"
#include <string.h>

/** @brief 把相对微秒合并进 @p best_us（取最小）。 */
static void pump_merge_us(uint64_t* best_us, uint64_t candidate_us)
{
    if (candidate_us < *best_us) {
        *best_us = candidate_us;
    }
}

/**
 * @brief 相对微秒换算成相对毫秒：向上取整，且最小为 1。
 *
 * 0 被 `IOLINK_PUMP_NOW` 占用（表示"还有活"），因此"还要等一会儿但不足 1 ms"
 * 必须报 1，否则会退化成忙等。
 *
 * 上界饱和到 `IOLINK_PUMP_FOREVER / 2`：`FOREVER - 1` 只差 1 ms，调用方几乎
 * 无法与"永久阻塞"区分；取一半仍远大于任何真实截止时间，同时保留可辨识的
 * 区分度。
 *
 * 取整本身用 @ref dll_us_to_ms ：ceil(x/1000) = floor((x-1)/1000) + 1（x >= 1），
 * 与原来的 `(x + 999) / 1000` 逐值相同，但不必进入 64 位除法。
 */
static uint32_t pump_us_to_ms_ceil(uint64_t delay_us)
{
    const uint64_t ceiling = (uint64_t) (IOLINK_PUMP_FOREVER / 2U);
    /* (d + 999) / 1000 >= ceiling  <=>  d >= ceiling * 1000 - 999。 */
    if (delay_us >= (ceiling * 1000U) - 999U) {
        return (uint32_t) ceiling;
    }
    if (delay_us == 0U) {
        return 1U;
    }
    return dll_us_to_ms(delay_us - 1U) + 1U;
}

/**
 * @brief 把一个绝对微秒截止时间折算成"相对现在"并合并。
 *
 * 已到期按 0 处理：用有符号差值判定，因此跨 64 位回绕仍然安全。
 */
static void pump_merge_deadline(iolink_dll_main_t* dll, iolink_timer_id_t id, uint64_t now_us,
                                uint64_t* best_us)
{
    if (!dll_timer_armed(dll, id)) {
        return;
    }
    const uint64_t deadline = dll_timer_deadline(dll, id);
    const int64_t rel = (int64_t) (deadline - now_us);
    pump_merge_us(best_us, (rel <= 0) ? 0U : (uint64_t) rel);
}

/**
 * @brief 这个 timer 是否参与调度聚合。
 *
 * 见文件头的纳入规则。`T_PD`/`T_WU` 属于 `WINDOW` 类却必须参与，因为它们是
 * 邮箱消费的门控；`T_REN`/`T_CYCLE`/`T_A` 不参与。
 */
static bool pump_timer_participates(iolink_timer_id_t id)
{
    switch (id) {
        case IOLINK_TIMER_MASTER_LOST:
        case IOLINK_TIMER_IDLE:
        case IOLINK_TIMER_T_BYTE:
            return true; /* DEADLINE 类：有到期动作 */
        case IOLINK_TIMER_T_PD:
            return true; /* WINDOW 类，但拦住邮箱推进 */
#if IOLINK_FEATURE_SIO
        case IOLINK_TIMER_T_DSIO:
        case IOLINK_TIMER_T_FBD:
            return true; /* DEADLINE 类：有到期动作 */
        case IOLINK_TIMER_T_WU:
            return true; /* WINDOW 类，但拦住邮箱推进 */
#endif
        case IOLINK_TIMER_T_REN:
        case IOLINK_TIMER_T_CYCLE:
        case IOLINK_TIMER_T_A:
        case IOLINK_TIMER_COUNT:
        default:
            return false; /* 每帧装载、无到期动作、不拦邮箱 */
    }
}

/** @brief 现在是否有可立即推进的主上下文工作（不含时间到期）。 */
static bool pump_has_work(iolink_device_ctx_t* ctx)
{
    iolink_dll_main_t* dll = &ctx->dll.main;

    /* 1. 帧邮箱非空。 */
    if (!iolink_ring_is_empty(&dll->shared.i_isr_frame_ring)) {
        return true;
    }
    /* 2. ISDU 发布代尚未被 ack。
     *
     * 不能用 `isdu_request_pending()`：它只认"已收齐、内容非空"的请求，会
     * 漏掉 `isdu_write_abort()` 发布的 `len == 0` 撤回代。那一代没有内容可
     * 解析，但 `isdu_req_claim()` 必须运行一次才能把 `req_ack_gen` 推上去，
     * 否则 `isdu_write_in_progress()` 永远为真、读路径永久回"无服务"。
     * `isdu_ack_pending()` 同时排除"正在累计"（那时主泵无事可做）。 */
    if (isdu_ack_pending(&dll->shared.b_isdu)) {
        return true;
    }
    /* 3. ISDU 读传输层复位请求。 */
    if (dll->shared.i_isr_isdu_read_reset != 0U) {
        return true;
    }
    /* 4. CONSUME 帧代未消费（一轮内可能有两代）。 */
    if (dll->shared.i_isr_consumed_seq != dll->isr_consumed_seq_seen) {
        return true;
    }
    /* 5. 一次性交接未消费。 */
    if ((dll->shared.i_isr_master_activity != 0U) || (dll->shared.i_isr_cycle_served != 0U) ||
#if IOLINK_FEATURE_SIO
        (dll->shared.i_isr_dsio_clear != 0U) || (dll->shared.i_isr_fallback_pending != 0U) ||
#endif
        (dll->shared.b_fallback_clear_request != 0U) || (dll->shared.i_isr_startup_pending != 0U) ||
        (dll->shared.b_isdu_restart_pending != 0U) ||
        (dll->shared.i_isr_device_startup_requested != 0U)) {
        return true;
    }
    /* 6. PD-out 新快照代号。 */
    if (IOLINK_PD_OUT_PUB_GEN(iolink_atomic_load(&dll->shared.i_isr_pd_out_pub)) !=
        (uint8_t) dll->shared.m_pd_out_gen_applied) {
        return true;
    }
#if IOLINK_FEATURE_SYSTEM_COMMAND
    /* 7. 复位请求未投递。 */
    if (dll->shared.b_isdu.reset_pending || dll->shared.b_isdu.app_reset_pending ||
        dll->shared.b_isdu.factory_reset_pending || dll->shared.b_isdu.back_to_box_pending) {
        return true;
    }
#endif
    /* 待执行的延迟动作**不**在这里报"有活"：它的计数只由服务过的
     * MasterCycle 推进，而那一定伴随 `i_isr_cycle_served`（判据 5）或主上下文
     * 自己处理的帧。在这里报 NOW 会让没有主站时每 1 ms 自旋一次，且计数永远
     * 不前进——与 Back-to-box 的既有做法一致。 */
#if IOLINK_FEATURE_DATA_STORAGE
    /* 8. DS 待发通知。 */
    if (dll->ds.upload_event_pending) {
        return true;
    }
    /* 9. DS 状态机待推进。 */
    if ((dll->ds.state == IOLINK_DS_STATE_UPLOAD_REQ) ||
        (dll->ds.state == IOLINK_DS_STATE_DOWNLOAD_REQ)) {
        return true;
    }
#endif
    /* 10. 事件/PULSE 已到期（仅在 ISDU 空闲时计入——事件引擎的写入口与
     * ISDU 传输互斥，传输期间的事件截止时间由传输完成后的 ISR 唤醒处理）。 */
#if IOLINK_FEATURE_EVENTS
    if (iolink_isdu_is_idle(&dll->shared.b_isdu)) {
        const uint32_t ev_delay = iolink_events_next_delay_ms(&dll->shared.b_events);
        if (ev_delay == 0U) {
            return true;
        }
    }
#endif
    return false;
}

/**
 * @brief 距离下一次必须调用主泵的相对毫秒数。
 *
 * @return `IOLINK_PUMP_NOW` 表示有活；`IOLINK_PUMP_FOREVER` 表示没有工作也没有
 *         软件截止时间；其余向上取整且最小为 1。
 */
uint32_t device_pump_delay_ms(iolink_device_ctx_t* ctx)
{
    iolink_dll_main_t* dll = &ctx->dll.main;

    /* 门控优先于积压判据：被 t_PD/T_WU/SIO 拦住时邮箱里可能仍有帧，
     * 但不能报"现在有活"（会自旋），也不能报 `FOREVER`（会睡过窗口）。
     * 返回该门控的剩余时间，由窗口结束或中断唤醒。 */
    const uint64_t now_us = dll_time_us(&dll->shared);
    switch ((iolink_dll_block_t) dll->last_blocked) {
        case IOLINK_DLL_BLOCK_T_PD:
            if (dll_timer_armed(dll, IOLINK_TIMER_T_PD)) {
                const int64_t rel = (int64_t) (dll_timer_deadline(dll, IOLINK_TIMER_T_PD) - now_us);
                return (rel <= 0) ? IOLINK_PUMP_NOW : pump_us_to_ms_ceil((uint64_t) rel);
            }
            break;
#if IOLINK_FEATURE_SIO
        case IOLINK_DLL_BLOCK_T_WU:
            if (dll_timer_armed(dll, IOLINK_TIMER_T_WU)) {
                const int64_t rel = (int64_t) (dll_timer_deadline(dll, IOLINK_TIMER_T_WU) - now_us);
                return (rel <= 0) ? IOLINK_PUMP_NOW : pump_us_to_ms_ceil((uint64_t) rel);
            }
            break;
        case IOLINK_DLL_BLOCK_SIO:
            /* SIO 等待 C/Q 唤醒：靠端口唤醒中断；T_DSIO 到期会回到 SIO。 */
            if (dll_timer_armed(dll, IOLINK_TIMER_T_DSIO)) {
                const int64_t rel =
                    (int64_t) (dll_timer_deadline(dll, IOLINK_TIMER_T_DSIO) - now_us);
                return (rel <= 0) ? IOLINK_PUMP_NOW : pump_us_to_ms_ceil((uint64_t) rel);
            }
            return IOLINK_PUMP_FOREVER;
#endif
        case IOLINK_DLL_BLOCK_UNINIT:
            return IOLINK_PUMP_FOREVER;
        case IOLINK_DLL_BLOCK_NONE:
        default:
            break;
    }

    if (pump_has_work(ctx)) {
        return IOLINK_PUMP_NOW;
    }

    /* 事件/PULSE 的截止时间（ISDU 空闲时才参与）。 */
    uint64_t best_us = UINT64_MAX;
#if IOLINK_FEATURE_EVENTS
    if (iolink_isdu_is_idle(&dll->shared.b_isdu)) {
        const uint32_t ev_delay_ms = iolink_events_next_delay_ms(&dll->shared.b_events);
        if (ev_delay_ms != IOLINK_EVENTS_NO_DELAY) {
            pump_merge_us(&best_us, dll_ms_to_us(ev_delay_ms));
        }
    }
#endif

    /* DLL 截止时间表：只取参与调度的表项。 */
    for (uint8_t i = 0U; i < (uint8_t) IOLINK_TIMER_COUNT; i++) {
        const iolink_timer_id_t id = (iolink_timer_id_t) i;
        if (pump_timer_participates(id)) {
            pump_merge_deadline(dll, id, now_us, &best_us);
        }
    }

    /* PHY 故障采样上限（显式配置才参与）。 */
    if (dll->shared.c_fault_poll_ms != 0U) {
        pump_merge_us(&best_us, dll_ms_to_us(dll->shared.c_fault_poll_ms));
    }

    if (best_us == UINT64_MAX) {
        return IOLINK_PUMP_FOREVER;
    }
    if (best_us == 0U) {
        /* 已到期：必须报 NOW（否则主泵会等 1 ms 才处理，且与"还有活"混淆
         * 的边界会变得不可判定）。 */
        return IOLINK_PUMP_NOW;
    }
    return pump_us_to_ms_ceil(best_us);
}

/**
 * @brief 抗自旋：连续两次"有活"而待办指纹未变时降级为 1 ms。
 *
 * 指纹只由布尔判据构成，不含时间/代号/计数器。触发说明存在"判据为真但主泵
 * 推不动"的真实缺陷，这里只把它变成可观测的限速，不掩盖原因。
 */
uint32_t device_pump_spin_guard(iolink_device_ctx_t* ctx, uint32_t delay_ms)
{
    iolink_dll_main_t* dll = &ctx->dll.main;
    if (delay_ms != IOLINK_PUMP_NOW) {
        dll->pump_fingerprint = 0U;
        return delay_ms;
    }
    /* 门控到期时返回 NOW 是正常路径：上一轮被 t_PD/T_WU/SIO 挡住，这一轮
     * 窗口刚过、尾部还没跑。把它计入 `pump_spins` 会让"非零即缺陷"的契约
     * 失真，因此门控为真时不参与指纹。 */
    if ((iolink_dll_block_t) dll->last_blocked != IOLINK_DLL_BLOCK_NONE) {
        dll->pump_fingerprint = 0U;
        return delay_ms;
    }
    const uint32_t fingerprint =
        (pump_has_work(ctx) ? 0x01U : 0x00U) |
        (iolink_ring_is_empty(&dll->shared.i_isr_frame_ring) ? 0x00U : 0x02U) |
        (isdu_ack_pending(&dll->shared.b_isdu) ? 0x04U : 0x00U);
    if ((fingerprint != 0U) && (fingerprint == dll->pump_fingerprint)) {
        dll->pump_spins++;
        return 1U;
    }
    dll->pump_fingerprint = fingerprint;
    return delay_ms;
}
