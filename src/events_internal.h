/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_EVENTS_INTERNAL_H
#define IOLINK_EVENTS_INTERNAL_H

#include <stdint.h>

#include "iolinki/events.h"

/**
 * @file events_internal.h
 * @brief 库内部使用、不安装的事件引擎入口。
 */

IOLINK_ASSUME_NONNULL_BEGIN

#if IOLINK_FEATURE_EVENTS

/**
 * @brief 触发事件并声明其诊断来源。
 *
 * 与 iolink_event_trigger() 相同，但当 @p code 获得（或已持有）一个
 * pending[] 槽位时，把该槽位的 @c source 写成 @p src。来源标记与槽位
 * 分配在同一临界区内完成，调用方不需要在触发之后再次查找条件表。
 *
 * @param ctx 事件上下文
 * @param code 16 位 IO-Link EventCode
 * @param type 严重级别（注册表登记的代码会被规范化）
 * @param src iolink_diag_src_t 取值，或 IOLINK_DIAG_SRC_NONE 表示调用方
 *            不声明来源；Notification 没有 pending 槽位，该参数被忽略
 * @note 主上下文专属入口。
 */
void iolink_event_trigger_src(iolink_events_ctx_t* ctx, uint16_t code, iolink_event_type_t type,
                              uint8_t src);

/**
 * @brief 登记一次事件复位请求（ISR 侧的唯一写操作）。
 *
 * 只把 `reset_req` 与 `reset_applied` 区分开；事件引擎的其它字段全部归
 * 主上下文。主泵在投递状态回调之前应用复位，并把 `reset_applied` 追上。
 * 两者不等期间，事件标志与事件存储器对读侧表现为“无事件”。
 *
 * @param ctx 事件上下文
 * @note 可在中断上下文调用。
 */
void iolink_events_reset_request(iolink_events_ctx_t* ctx);

/**
 * @brief `iolink_events_next_delay_ms()` 的"没有定时工作"返回值。
 *
 * 不能与 0 混淆：0 表示"现在就有到期动作"，而本值表示"事件引擎不会因为
 * 时间流逝而产生任何工作"。
 */
#define IOLINK_EVENTS_NO_DELAY UINT32_MAX

/**
 * @brief 距离下一个事件引擎"有时间依赖的工作"还有多少毫秒。
 *
 * 由主泵调度聚合使用：主泵没有可立即推进的工作时，需要知道多久之后必须
 * 再调一次，否则事件窗口（延迟出现 / 延迟消失 / 槽位释放）与 PULSE 保持
 * 窗口会永远不被处理。
 *
 * 判据必须与 `iolink_events_process()` 逐条对应：
 *  - 延迟出现：`present && !reported`，等 `last_appears + min_repeat`；
 *    没有 `appears_valid` 时不等待（立即可发）。
 *  - 延迟消失：`!present && reported`，两个门取较晚——appears 门是
 *    `last_appears + min_appear`（代码不检查 `appears_valid`），disappears
 *    门是 `last_disappears + min_repeat`（仅在 `disappears_valid` 时参与）。
 *  - 槽位释放：`!present && !reported`，两个门都用 `min_repeat`
 *    （`event_appears_elapsed()` 用的就是 `min_repeat`）。
 *  - PULSE 保持：注册表 `PULSE`、`hold_ms != 0`、条件 `present` 时，
 *    等 `quiet_since_ms + hold_ms`。
 *
 * 排除：`hold_ms == 0`（不自动消失）、`Notification` 单次事件（无窗口）。
 * 已过窗口按 0 上报（`(int32_t)` 差值判定，因此 32 位毫秒回绕安全）。
 *
 * @param ctx 事件上下文（未绑定时钟时返回 `IOLINK_EVENTS_NO_DELAY`）
 * @return 相对毫秒数；没有定时工作返回 `IOLINK_EVENTS_NO_DELAY`
 * @note 主上下文专属；只读，不改变任何状态。
 */
uint32_t iolink_events_next_delay_ms(const iolink_events_ctx_t* ctx);

#endif /* IOLINK_FEATURE_EVENTS */

IOLINK_ASSUME_NONNULL_END

#endif /* IOLINK_EVENTS_INTERNAL_H */
