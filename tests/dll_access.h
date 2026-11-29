/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file dll_access.h
 * @brief 测试访问 DLL 内部状态的唯一边界。
 *
 * 行为/一致性测试应优先使用公开 API（`iolink_device_get_state()`、
 * `iolink_device_get_dll_stats()`、`iolink_device_get_events_ctx()` 等）。
 * 没有公开等价物的观测点（PD 缓冲布局、ISR 交接状态、应答计划表）通过
 * 本文件的访问器取得：设备上下文如何包含 DLL 只在 `test_dll()` 里表达
 * 一次，而不是散落在每个用例中。
 *
 * `iolinki/internal/dll_ctx.h` 只允许在本文件中直接包含（由
 * `tools/check_test_whitebox.sh` 校验）。内部接收入口在
 * `iolinki/internal/wiring.h`，同样从这里统一引入。
 *
 * @par 句柄约定
 * 共享区字段的访问器统一接受 `iolink_dll_main_t*`（共享区是它的首成员），
 * 因此三种测试句柄都能一次转换为它：
 * - 设备上下文：`test_dll(&dev.ctx)` 或 `test_dll_const(&dev.ctx)`；
 * - DLL 容器：`test_dll_main(&dll_ctx)` / `test_dll_main_const(&dll_ctx)`；
 * - 已有主上下文指针：直接传入。
 *
 * 读访问器接受 `const` 指针；只有少量明确的 setter 接受非 `const` 指针，
 * 并且只写单个字段：状态、ISR 交接标志、时钟、配置镜像、PHY 绑定、
 * 计数器、时间戳与应答暂存的标量元数据。内部容器（帧环、ISDU 上下文、
 * 事件上下文、计划表内容、PD 缓冲）只借出指针或只读视图，写语义仍由
 * 被测模块自己的 API 表达；例外只有计划表的切片计数
 * `test_set_reply_plan_cnt()`，测试需要它模拟"撤回一个切片"。
 */

#ifndef TEST_DLL_ACCESS_H_
#define TEST_DLL_ACCESS_H_

#include "iolinki/device.h"
#include "iolinki/internal/dll_ctx.h"
#include "iolinki/internal/wiring.h"

/** @brief 设备上下文内嵌的完整 DLL 上下文。 */
static inline iolink_dll_ctx_t* test_dll_ctx(iolink_device_ctx_t* ctx)
{
    return &ctx->dll;
}

/* =====================================================================
 * 夹具持有的无实例单元
 *
 * 声明"该用例没有应用实例"（目标为 NULL）。返回只读引用：共有 helper
 * 不提供任何改写入口，需要真实实例的用例自己声明长期 cell。设备路径
 * 永远使用 `config->app->self`，不经过这里。
 * ===================================================================== */

/** @brief 夹具的无实例单元引用（只读；目标为 NULL）。 */
static inline iolink_app_t* IOLINK_NULLABLE const * IOLINK_NULLABLE test_null_cell(void)
{
    static iolink_app_t* IOLINK_NULLABLE cell = NULL;

    return &cell;
}

/** @brief 设备上下文内嵌的 DLL 主上下文。 */
static inline iolink_dll_main_t* test_dll(iolink_device_ctx_t* ctx)
{
    return &ctx->dll.main;
}

/** @brief 只读版本的 @ref test_dll。 */
static inline const iolink_dll_main_t* test_dll_const(const iolink_device_ctx_t* ctx)
{
    return &ctx->dll.main;
}

/** @brief 独立 DLL 容器的主上下文（测试自己声明 `iolink_dll_ctx_t` 时使用）。 */
static inline iolink_dll_main_t* test_dll_main(iolink_dll_ctx_t* dll)
{
    return &dll->main;
}

/** @brief 只读版本的 @ref test_dll_main。 */
static inline const iolink_dll_main_t* test_dll_main_const(const iolink_dll_ctx_t* dll)
{
    return &dll->main;
}

/** @brief 主上下文的共享区指针（`IOLINK_STAT_ISR()` 等宏的入参）。
 *
 *  共享区是 `iolink_dll_main_t` 的首成员。除 `IOLINK_STAT_ISR()` 这类宏以外
 *  的 ISR 入口都有 `test_isr_*()` 包装，所以这里是唯一一个会把区域指针
 *  交到测试手里的地方：**不要把它存进变量**，只作为宏/函数的实参使用。
 */
static inline iolink_dll_shared_t* test_dll_main_shared(iolink_dll_main_t* dll)
{
    return &dll->shared;
}

/** @brief 内嵌的 ISDU 上下文。 */
static inline iolink_isdu_ctx_t* test_dll_isdu(iolink_device_ctx_t* ctx)
{
    return &ctx->dll.main.shared.b_isdu;
}

/* =====================================================================
 * 状态（b_state，最高热度）
 * ===================================================================== */

/** @brief DLL 当前状态。 */
static inline iolink_dll_state_t test_dll_state(const iolink_dll_main_t* dll)
{
    return dll->shared.b_state;
}

/** @brief 直接设定 DLL 状态（白盒前置条件，不触发任何迁移动作）。 */
static inline void test_dll_set_state(iolink_dll_main_t* dll, iolink_dll_state_t state)
{
    (void) dll_state_commit(&dll->shared, state, NULL, NULL);
    dll->main_seen_state = state;
}

/** @brief 模拟数据 ISR 单独迁移：只写共享区，不更新 main_seen_state。
 *
 *  该入口与 `dll_set_state_shared()` 一致，因此 STARTUP 迁移会置起主泵
 *  必须交付的一次性指示，而主泵的副作用仍要等下一次 `iolink_dll_process()`
 *  的 `dll_sync_isr_state_side_effects()`/flush 才会应用。
 */
void dll_set_state_shared(iolink_dll_shared_t* shared, iolink_dll_state_t new_state);

static inline void test_isr_set_state(iolink_dll_main_t* dll, iolink_dll_state_t state)
{
    dll_set_state_shared(&dll->shared, state);
}

/** @brief 当前状态迁移序号（自由计数）。 */
static inline uint16_t test_state_seq(const iolink_dll_main_t* dll)
{
    return dll->shared.b_state_seq;
}

/** @brief 覆盖状态迁移序号（白盒：构造旧邮箱帧/回绕前置条件）。 */
static inline void test_set_state_seq(iolink_dll_main_t* dll, uint16_t seq)
{
    dll->shared.b_state_seq = seq;
}

/* =====================================================================
 * PD-out ISR -> 主泵快照
 * ===================================================================== */

/** @brief 按数据 ISR 的方式发布一份 PD-out 快照（白盒：模拟 CONSUME 帧）。 */
static inline void test_pd_out_publish(iolink_dll_main_t* dll, const uint8_t* data, uint8_t len)
{
    dll_pd_out_publish(&dll->shared, data, len);
}

/** @brief 取走最新一代 PD-out 快照；返回拷贝长度（0 = 没有新一代）。 */
static inline uint8_t test_pd_out_take(iolink_dll_main_t* dll, uint8_t* out, uint8_t len)
{
    return dll_pd_out_take(&dll->shared, out, len);
}

/* =====================================================================
 * 初始化只读配置镜像（c_）
 *
 * 这些字段在 `iolink_dll_init()` 之后由主上下文与 ISR 只读；测试用 setter
 * 伪造一个初始化后配置，用来驱动特定 M-sequence/宽度组合。
 * ===================================================================== */

/** @brief 绑定 PHY（白盒：为不经过 `init` 的纯函数上下文提供绑定）。 */
static inline void test_set_phy(iolink_dll_main_t* dll, const iolink_phy_api_t* phy)
{
    dll->shared.c_phy = phy;
}

/** @brief OPERATE 的 OD 宽度 m（Table A.10）。 */
static inline uint8_t test_od_width(const iolink_dll_main_t* dll)
{
    return dll->shared.c_od_width;
}

/** @brief 覆盖 OD 宽度（白盒：只在 ISR 静止时使用）。 */
static inline void test_set_od_width(iolink_dll_main_t* dll, uint8_t width)
{
    dll->shared.c_od_width = width;
}

/** @brief 输入过程数据长度。 */
static inline uint8_t test_pd_in_len(const iolink_dll_main_t* dll)
{
    return dll->shared.c_pd_in_len;
}

/** @brief 覆盖输入过程数据长度（白盒：只在 ISR 静止时使用）。 */
static inline void test_set_pd_in_len(iolink_dll_main_t* dll, uint8_t len)
{
    dll->shared.c_pd_in_len = len;
}

/** @brief 覆盖 PD_Out 长度（白盒：只在 ISR 静止时使用）。 */
static inline void test_set_pd_out_len(iolink_dll_main_t* dll, uint8_t len)
{
    dll->shared.c_pd_out_len_current = len;
}

/** @brief 覆盖 M-sequence 类型（白盒：只在 ISR 静止时使用）。 */
static inline void test_set_m_seq_type(iolink_dll_main_t* dll, uint8_t type)
{
    dll->shared.c_m_seq_type = type;
}

/** @brief 覆盖周期时间的应用层下限。 */
static inline void test_set_min_cycle_time_app_us(iolink_dll_main_t* dll, uint32_t us)
{
    dll->shared.c_min_cycle_time_app_us = us;
}

/** @brief 实例能力位。 */
static inline iolink_caps_t test_caps(const iolink_dll_main_t* dll)
{
    return dll->shared.c_caps;
}

/** @brief 覆盖实例能力位（白盒：模拟另一个 PHY 能力组合）。 */
static inline void test_set_caps(iolink_dll_main_t* dll, iolink_caps_t caps)
{
    dll->shared.c_caps = caps;
}

/* =====================================================================
 * 时钟（c_clock）
 *
 * `iolink_dll_init()` 需要完整时钟描述符，`c_clock` 由它一次写入；
 * 用例若要换成自己的假时钟，直接给 `time_us` 赋值即可。这里只借出
 * 共享区内的实例，不改写任何字段：`self_ref` 缺失必须能被用例观察到。
 * ===================================================================== */

/** @brief DLL 使用中的应用时钟（返回共享区内的实例，可写）。 */
static inline iolink_clock_t* test_clock(iolink_dll_main_t* dll)
{
    return &dll->shared.c_clock;
}

/** @brief 只读版本的 @ref test_clock。 */
static inline const iolink_clock_t* test_clock_const(const iolink_dll_main_t* dll)
{
    return &dll->shared.c_clock;
}

/* =====================================================================
 * ISR 交接状态（b_isr_tx_*、i_in_isr、b_pd_in_captured）
 * ===================================================================== */

/** @brief 1 = ISR 正在排空一条应答。 */
static inline uint8_t test_isr_tx_active(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isr_tx_active;
}

/** @brief 设定 "ISR 正在排空" 标志（白盒：构造半帧状态）。 */
static inline void test_set_isr_tx_active(iolink_dll_main_t* dll, uint8_t active)
{
    dll->shared.b_isr_tx_active = active;
}

/** @brief 1 = 主上下文已暂存一条应答等待 ISR 发送。 */
static inline uint8_t test_isr_tx_pending(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isr_tx_pending;
}

/** @brief 设定 "应答已暂存" 标志（白盒：构造暂存/在途竞争）。 */
static inline void test_set_isr_tx_pending(iolink_dll_main_t* dll, uint8_t pending)
{
    dll->shared.b_isr_tx_pending = pending;
}

/** @brief ISR 的下一字节索引。 */
static inline uint8_t test_isr_tx_idx(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isr_tx_idx;
}

/** @brief 设定 ISR 的下一字节索引（白盒：构造半帧状态）。 */
static inline void test_set_isr_tx_idx(iolink_dll_main_t* dll, uint8_t idx)
{
    dll->shared.b_isr_tx_idx = idx;
}

/** @brief 1 = 当前正在数据 ISR 内运行。 */
static inline uint8_t test_isr_in_isr(const iolink_dll_main_t* dll)
{
    return dll->shared.i_in_isr;
}

/** @brief 模拟进入/离开 ISR 上下文（白盒：驱动 ISR 内的拒绝路径）。 */
static inline void test_set_isr_in_isr(iolink_dll_main_t* dll, uint8_t active)
{
    dll->shared.i_in_isr = active;
}

/** @brief ISR 正在流式发送的 PD-in 缓冲区索引（0xFF = 无）。 */
static inline uint8_t test_pd_in_captured(const iolink_dll_main_t* dll)
{
    return dll->shared.b_pd_in_captured;
}

/** @brief 设定 ISR 捕获的 PD-in 缓冲区索引。 */
static inline void test_set_pd_in_captured(iolink_dll_main_t* dll, uint8_t slot)
{
    dll->shared.b_pd_in_captured = slot;
}

/** @brief 因 ISR 无法发送而丢弃的应答数。 */
static inline uint8_t test_isr_tx_dropped(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isr_tx_dropped;
}

/** @brief 设定 "被丢弃的应答" 计数（白盒：验证统计镜像）。 */
static inline void test_set_isr_tx_dropped(iolink_dll_main_t* dll, uint8_t dropped)
{
    dll->shared.b_isr_tx_dropped = dropped;
}

/* =====================================================================
 * 邮箱环（i_isr_frame_ring）
 * ===================================================================== */

/** @brief 帧邮箱环（ISR -> 主上下文）。 */
static inline iolink_ring_t* test_in_frame_ring(iolink_dll_main_t* dll)
{
    return &dll->shared.i_isr_frame_ring;
}

/** @brief 只读版本的 @ref test_in_frame_ring。 */
static inline const iolink_ring_t* test_in_frame_ring_const(const iolink_dll_main_t* dll)
{
    return &dll->shared.i_isr_frame_ring;
}

/* =====================================================================
 * 应答计划表（c_reply_plan*）
 *
 * 计划内容只取决于 {M-sequence 类型, OD 宽度, 能力位}；访问器按状态切片
 * 暴露只读视图；计划内容只由 `iolink_dll_publish_reply_plans()` 写，
 * 测试唯一可写的是每切片的条目数（`test_set_reply_plan_cnt()`）。
 * ===================================================================== */

/** @brief 计划表内容（全部槽位）。 */
static inline const iolink_reply_plan_t* test_reply_plan(const iolink_dll_main_t* dll)
{
    return dll->shared.c_reply_plan;
}

/** @brief 第 @p index 个计划槽位。 */
static inline const iolink_reply_plan_t* test_reply_plan_at(const iolink_dll_main_t* dll,
                                                            uint8_t index)
{
    return &dll->shared.c_reply_plan[index];
}

/** @brief 状态切片 @p slot 的计划起始下标。 */
static inline uint8_t test_reply_plan_off(const iolink_dll_main_t* dll, uint8_t slot)
{
    return dll->shared.c_reply_plan_off[slot];
}

/** @brief 状态切片 @p slot 的计划条目数。 */
static inline uint8_t test_reply_plan_cnt(const iolink_dll_main_t* dll, uint8_t slot)
{
    return dll->shared.c_reply_plan_cnt[slot];
}

/** @brief 覆盖状态切片 @p slot 的计划条目数（白盒：模拟计划表撤回）。 */
static inline void test_set_reply_plan_cnt(iolink_dll_main_t* dll, uint8_t slot, uint8_t count)
{
    dll->shared.c_reply_plan_cnt[slot] = count;
}

/** @brief 计划表是否已完整发布（ISR 入口门控）。 */
static inline IOLINK_ATOMIC_UINT_T test_reply_plans_ready(const iolink_dll_main_t* dll)
{
    return iolink_atomic_load(&dll->shared.c_reply_plans_ready);
}

/** @brief 覆盖 "计划表已发布" 标志（白盒：验证 ISR 入口门控）。 */
static inline void test_set_reply_plans_ready(iolink_dll_main_t* dll, IOLINK_ATOMIC_UINT_T ready)
{
    iolink_atomic_store(&dll->shared.c_reply_plans_ready, ready);
}

/* =====================================================================
 * ISDU 快照（b_isdu、m_isr_isdu_pub）
 * ===================================================================== */

/** @brief 内嵌的 ISDU 上下文（共享区内）。 */
static inline iolink_isdu_ctx_t* test_isdu_ctx(iolink_dll_main_t* dll)
{
    return &dll->shared.b_isdu;
}

/** @brief 只读版本的 @ref test_isdu_ctx。 */
static inline const iolink_isdu_ctx_t* test_isdu_ctx_const(const iolink_dll_main_t* dll)
{
    return &dll->shared.b_isdu;
}

/** @brief 主泵发布给 ISR 的 ISDU 读视图字 `{len, busy, sel, gen}`。 */
static inline IOLINK_ATOMIC_UINT_T test_isdu_published(const iolink_dll_main_t* dll)
{
    return iolink_atomic_load(&dll->shared.m_isr_isdu_pub);
}

/** @brief 覆盖 ISDU 读视图字（白盒：模拟主泵发布一份应答）。 */
static inline void test_set_isdu_published(iolink_dll_main_t* dll, IOLINK_ATOMIC_UINT_T word)
{
    iolink_atomic_store(&dll->shared.m_isr_isdu_pub, word);
}

/** @brief ISDU 写请求发布字 `{len, sel, gen, receiving}`（ISR 单写）。 */
static inline IOLINK_ATOMIC_UINT_T test_isdu_req_pub(const iolink_dll_main_t* dll)
{
    return iolink_atomic_load(&dll->shared.b_isdu.req_pub);
}

/** @brief 覆盖 ISDU 写请求发布字（白盒：模拟 ISR 发布/撤回一代请求）。 */
static inline void test_set_isdu_req_pub(iolink_dll_main_t* dll, IOLINK_ATOMIC_UINT_T word)
{
    iolink_atomic_store(&dll->shared.b_isdu.req_pub, word);
}

/** @brief 主泵已 ack 到的写请求代号。 */
static inline uint16_t test_isdu_req_ack_gen(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isdu.req_ack_gen;
}

/** @brief 覆盖主泵已 ack 到的写请求代号（白盒：构造未 ack 的一代）。 */
static inline void test_set_isdu_req_ack_gen(iolink_dll_main_t* dll, uint16_t gen)
{
    dll->shared.b_isdu.req_ack_gen = gen;
}

/** @brief ISDU 写失效序号（ISR -> 主泵，原子加载）。 */
static inline IOLINK_ATOMIC_UINT_T test_isdu_write_gen(const iolink_dll_main_t* dll)
{
    return iolink_atomic_load(&dll->shared.i_isr_isdu_write_gen);
}

/** @brief 主泵已应用到的 ISDU 写序号。 */
static inline uint32_t test_isdu_write_gen_applied(const iolink_dll_main_t* dll)
{
    return dll->shared.m_isdu_write_gen_applied;
}

/** @brief ISDU 读传输层复位请求（ISR -> 主泵，一次性）。 */
static inline uint8_t test_isdu_read_reset(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_isdu_read_reset;
}

/** @brief 覆盖 "ISDU 重启待处理" 标志。 */
static inline void test_set_isdu_restart_pending(iolink_dll_main_t* dll, uint8_t pending)
{
    dll->shared.b_isdu_restart_pending = pending;
}

/** @brief ISR 触发的 ISDU 重启请求（ISR -> 主泵，一次性）。 */
static inline uint8_t test_isdu_restart_pending(const iolink_dll_main_t* dll)
{
    return dll->shared.b_isdu_restart_pending;
}

/* =====================================================================
 * 事件引擎与活动时间戳
 * ===================================================================== */

#if IOLINK_FEATURE_EVENTS
/** @brief 内嵌的事件引擎上下文。 */
static inline iolink_events_ctx_t* test_events_ctx(iolink_dll_main_t* dll)
{
    return &dll->shared.b_events;
}

/** @brief 只读版本的 @ref test_events_ctx。 */
static inline const iolink_events_ctx_t* test_events_ctx_const(const iolink_dll_main_t* dll)
{
    return &dll->shared.b_events;
}
#endif /* IOLINK_FEATURE_EVENTS */

/** @brief 最后收到字节的时间戳（毫秒）。 */
static inline uint32_t test_last_activity_ms(const iolink_dll_main_t* dll)
{
    return dll->shared.b_last_activity_ms;
}

/** @brief 设定最后活动时间戳（白盒：构造超时/回绕边界）。 */
static inline void test_set_last_activity_ms(iolink_dll_main_t* dll, uint32_t ms)
{
    dll->shared.b_last_activity_ms = ms;
}

/** @brief 最后字节时间戳的低 32 位（微秒）。 */
static inline uint32_t test_last_byte_us(const iolink_dll_main_t* dll)
{
    return dll->shared.b_last_byte_us;
}

/** @brief 设定最后字节时间戳（白盒：构造 t_byte 边界）。 */
static inline void test_set_last_byte_us(iolink_dll_main_t* dll, uint32_t us)
{
    dll->shared.b_last_byte_us = us;
}

/* =====================================================================
 * 主站写入的周期时间（m_master_cycle_time）
 * ===================================================================== */

/** @brief DPP1 0x01 的周期时间字节（0 = 主站尚未写入）。 */
static inline uint8_t test_master_cycle_time(const iolink_dll_main_t* dll)
{
    return dll->shared.m_master_cycle_time;
}

/** @brief 设定主站写入的周期时间字节。 */
static inline void test_set_master_cycle_time(iolink_dll_main_t* dll, uint8_t cycle_time)
{
    dll->shared.m_master_cycle_time = cycle_time;
}

/* =====================================================================
 * ISR -> 主泵的一次性握手标志（i_）
 * ===================================================================== */

/** @brief ISR 观察到帧结束；由主上下文清除。 */
static inline uint8_t test_isr_master_activity(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_master_activity;
}

/** @brief ISR 已接受 FALLBACK：由主上下文启动 T_FBD。 */
static inline uint8_t test_isr_fallback_pending(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_fallback_pending;
}

/** @brief ISR 收到的 0x97 DeviceStartup 待处理计数，主泵须逐个完成协议错误记账。 */
static inline uint16_t test_isr_device_startup_requested(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_device_startup_requested;
}

/** @brief 覆盖 0x97 DeviceStartup 待处理计数（白盒：驱动消费路径）。 */
static inline void test_set_isr_device_startup_requested(iolink_dll_main_t* dll, uint16_t count)
{
    dll->shared.i_isr_device_startup_requested = count;
}

/** @brief ISR 已处理启动探测：清除 T_DSIO。 */
static inline uint8_t test_isr_dsio_clear(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_dsio_clear;
}

/** @brief 覆盖 "ISR 已处理启动探测" 标志（白盒：驱动 T_DSIO 取消路径）。 */
static inline void test_set_isr_dsio_clear(iolink_dll_main_t* dll, uint8_t clear)
{
    dll->shared.i_isr_dsio_clear = clear;
}

/** @brief 覆盖 "ISR 已服务一个周期" 标志（白盒：驱动 Back-to-box 计数）。 */
static inline void test_set_isr_cycle_served(iolink_dll_main_t* dll, uint8_t served)
{
    dll->shared.i_isr_cycle_served = served;
}

/** @brief 覆盖 "ISR 接受 FALLBACK" 标志（白盒：驱动 T_FBD 装载）。 */
static inline void test_set_isr_fallback_pending(iolink_dll_main_t* dll, uint8_t pending)
{
    dll->shared.i_isr_fallback_pending = pending;
}

/** @brief 覆盖 "ISR 进入 STARTUP" 指示（白盒：驱动先交付 STARTUP 的路径）。 */
static inline void test_set_isr_startup_pending(iolink_dll_main_t* dll, uint8_t pending)
{
    dll->shared.i_isr_startup_pending = pending;
}

/** @brief 覆盖 "ISDU 读传输层复位请求"（白盒：驱动复位消费路径）。 */
static inline void test_set_isdu_read_reset(iolink_dll_main_t* dll, uint8_t reset)
{
    dll->shared.i_isr_isdu_read_reset = reset;
}

/** @brief 覆盖 "已应用非 FALLBACK 命令" 标志（白盒：驱动 T_FBD 取消）。 */
static inline void test_set_fallback_clear_request(iolink_dll_main_t* dll, uint8_t request)
{
    dll->shared.b_fallback_clear_request = request;
}

/** @brief 已应用非 FALLBACK 命令：清除 T_FBD。 */
static inline uint8_t test_fallback_clear_request(const iolink_dll_main_t* dll)
{
    return dll->shared.b_fallback_clear_request;
}

/* =====================================================================
 * ISR 消费帧的发布序号与时间戳（i_isr_consumed_*）
 * ===================================================================== */

/** @brief ISR 消费帧的发布序号（自由计数）。 */
static inline uint8_t test_isr_consumed_seq(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_consumed_seq;
}

/** @brief 覆盖消费序号（白盒：构造回绕边界）。 */
static inline void test_set_isr_consumed_seq(iolink_dll_main_t* dll, uint8_t seq)
{
    dll->shared.i_isr_consumed_seq = seq;
}

/** @brief ISR 消费帧的时间戳低 32 位。 */
static inline uint32_t test_isr_consumed_us(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_consumed_us;
}

/* =====================================================================
 * 帧与计划计数（b_ / i_）
 * ===================================================================== */

/** @brief 累计成帧错误数。 */
static inline uint32_t test_framing_errors(const iolink_dll_main_t* dll)
{
    return dll->shared.b_framing_errors;
}

/** @brief 主上下文的成帧错误计数槽（白盒：与 SPLIT 档的 ISR 槽位比较对象身份）。 */
static inline uint32_t* test_framing_errors_slot(iolink_dll_main_t* dll)
{
    return &dll->shared.b_framing_errors;
}

/** @brief 设定成帧错误计数（白盒：验证统计镜像）。 */
static inline void test_set_framing_errors(iolink_dll_main_t* dll, uint32_t errors)
{
    dll->shared.b_framing_errors = errors;
}

/** @brief 累计 t_A 超时数。 */
static inline uint32_t test_timeout_errors(const iolink_dll_main_t* dll)
{
    return dll->shared.b_timeout_errors;
}

/** @brief 设定 t_A 超时计数（白盒：验证统计镜像）。 */
static inline void test_set_timeout_errors(iolink_dll_main_t* dll, uint32_t errors)
{
    dll->shared.b_timeout_errors = errors;
}

/** @brief 因邮箱已满而丢弃的帧数。 */
static inline uint32_t test_isr_mailbox_drops(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_mailbox_drops;
}

/** @brief ISR 未命中应答计划而丢弃的合法帧数。 */
static inline uint32_t test_isr_plan_misses(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_plan_misses;
}

/** @brief 因长度门整帧丢弃的次数（RX FRAME 请求长度门 + RX BYTE 截断帧）。 */
static inline uint32_t test_len_gate_rejects(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_len_gate_rejects;
}

/** @brief 由 ISR 完全处理、不进入邮箱的帧数。 */
static inline uint32_t test_isr_frames_consumed(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_frames_consumed;
}

/** @brief 成功投递邮箱交给主泵的帧数。 */
static inline uint32_t test_isr_frames_handoff(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_frames_handoff;
}

/** @brief ISR 早期拒绝的帧数。 */
static inline uint32_t test_isr_eager_rejects(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_eager_rejects;
}

/* =====================================================================
 * 统计分档（b_isr_stat，仅 IOLINK_STATS_MODE=SPLIT）
 * ===================================================================== */

#if IOLINK_STATS_MODE == IOLINK_STATS_SPLIT
/** @brief SPLIT 档下 ISR 自有的计数集合（可直接写入以验证求和）。 */
static inline iolink_dll_isr_stats_t* test_isr_stats(iolink_dll_main_t* dll)
{
    return &dll->shared.b_isr_stat;
}

#endif /* IOLINK_STATS_MODE */

/* =====================================================================
 * PD-in 应答缓冲区（m_pd_in）
 * ===================================================================== */

/** @brief 第 @p slot 个 PD-in 应答缓冲区（布局 [OD][PD-in][CKS]）。 */
static inline uint8_t* test_pd_in_buf(iolink_dll_main_t* dll, uint8_t slot)
{
    return dll->shared.m_pd_in[slot];
}

/** @brief 只读版本的 @ref test_pd_in_buf。 */
static inline const uint8_t* test_pd_in_buf_const(const iolink_dll_main_t* dll, uint8_t slot)
{
    return dll->shared.m_pd_in[slot];
}

/** @brief 主上下文发布一次 PD-in（与 `device.c` 同一个发布字）。 */
static inline void test_pd_publish(iolink_dll_main_t* dll, uint8_t active, bool valid)
{
    dll_pd_publish(&dll->shared, active, valid);
}

/** @brief 当前一代的 active 索引。 */
static inline uint8_t test_pd_active(const iolink_dll_main_t* dll)
{
    return IOLINK_PD_PUB_ACTIVE(dll_pd_pub_load(&dll->shared));
}

/** @brief 保留当前 active 索引，只发布有效位。 */
static inline void test_pd_set_valid(iolink_dll_main_t* dll, bool valid)
{
    dll_pd_publish(&dll->shared, test_pd_active(dll), valid);
}

/** @brief 当前有效位（含数据 ISR 命令字的覆盖）。 */
static inline bool test_pd_valid(const iolink_dll_main_t* dll)
{
    return dll_pd_valid_at(&dll->shared, dll_pd_pub_load(&dll->shared));
}

/** @brief 覆盖 ISR 的 "主站有活动" 一次性标志（白盒：模拟一次 RX 活动）。 */
static inline void test_set_isr_master_activity(iolink_dll_main_t* dll, uint8_t activity)
{
    dll->shared.i_isr_master_activity = activity;
}

/** @brief ISR 内的 `i_in_isr` 标志地址（白盒：事件引擎绑定它的地址以判重入）。 */
static inline const volatile uint8_t* test_isr_in_isr_addr(const iolink_dll_main_t* dll)
{
    return &dll->shared.i_in_isr;
}

/** @brief 环满丢弃计数的可写槽（白盒：模拟 ISR 自增）。 */
static inline uint32_t* test_isr_mailbox_drops_slot(iolink_dll_main_t* dll)
{
    return &dll->shared.i_isr_mailbox_drops;
}

/* =====================================================================
 * ISR 入口
 *
 * 这三个函数只要共享区指针，而共享区是主上下文的首成员。测试不该为了
 * 调用它们就持有一个可解引用的区域指针（那会重新打开字段直达的门），
 * 所以这里提供以主上下文为参数的包装：转换点只有这一处。
 * ===================================================================== */

/** @brief 数据 ISR 的一次进入（`iolink_dll_process_isr`）。 */
static inline void test_isr_pump(iolink_dll_main_t* dll)
{
    iolink_dll_process_isr(&dll->shared);
}

/** @brief RX 超时 ISR（`iolink_dll_on_rx_timeout`）。 */
static inline void test_isr_rx_timeout(iolink_dll_main_t* dll)
{
    iolink_dll_on_rx_timeout(&dll->shared);
}

/** @brief 栈任务节拍 ISR（`iolink_dll_on_stack_tick`）。 */
static inline void test_isr_stack_tick(iolink_dll_main_t* dll)
{
    iolink_dll_on_stack_tick(&dll->shared);
}

/**
 * @brief 模拟"ISR 服务了一个 MasterCycle"，并让主泵消费它。
 *
 * `i_isr_cycle_served` 是 ISR 与主上下文之间的唯一交接点，`dll_count_served_cycle()`
 * 由主泵在消费该标志时调用。用例通过这两步走真实路径，而不是直接依赖内部
 * 计数函数的原型（那种做法会与 `src/dll_internal.h` 漂移）。
 */
static inline void test_count_served_cycle(iolink_dll_main_t* dll)
{
    test_set_isr_cycle_served(dll, 1U);
    iolink_dll_process(dll);
}

/** @brief 直接登记一个待执行的延迟动作（白盒：构造调度判据的前置状态）。 */
static inline void test_set_deferred(iolink_dll_main_t* dll, iolink_deferred_action_t action)
{
    dll->deferred = action;
}

/**
 * @brief 读走"本次 ISR 进入产生了主上下文工作"标志。
 *
 * 这是设备层 `iolink_device_process_isr()` 的返回值在 DLL 层的观测点：
 * 公开 API 只回 `bool`，而白盒测试需要在不经过设备层时也能看到同一信号。
 * `dll_isr_take_main_work()` 定义在 `src/dll_isr_internal.h`（库私有），
 * 测试不包含该头，因此这里直接读字段并清 0——语义与库内实现一致，
 * 且在本文件里是唯一的转换点。
 */
static inline bool test_isr_take_main_work(iolink_dll_main_t* dll)
{
    if (dll->shared.c_isr == NULL) {
        return false;
    }
    const bool worked = (dll->shared.c_isr->isr_did_main_work != 0U);
    dll->shared.c_isr->isr_did_main_work = 0U;
    return worked;
}

/** @brief ISR 累计服务的 MasterCycle 数（自由计数，永不清零）。 */
static inline uint32_t test_isr_cycles_total(const iolink_dll_main_t* dll)
{
    return dll->shared.i_isr_cycles_total;
}

/** @brief 覆盖 ISR 累计服务的周期数（白盒：构造饥饿差值）。 */
static inline void test_set_isr_cycles_total(iolink_dll_main_t* dll, uint32_t total)
{
    dll->shared.i_isr_cycles_total = total;
}

/** @brief 主泵已记账的 ISR 服务周期数（`service_lag` 的另一半）。 */
static inline uint32_t test_isr_cycles_consumed(const iolink_dll_main_t* dll)
{
    return dll->isr_cycles_consumed;
}

/** @brief 覆盖主泵已记账的周期数（白盒：构造饥饿差值）。 */
static inline void test_set_isr_cycles_consumed(iolink_dll_main_t* dll, uint32_t consumed)
{
    dll->isr_cycles_consumed = consumed;
}

/** @brief 空闲链路诊断窗口（ms）；0 = 关闭（构建默认）。 */
static inline uint16_t test_idle_timeout_ms(const iolink_dll_main_t* dll)
{
    return dll->shared.c_idle_timeout_ms;
}

/** @brief 覆盖空闲链路诊断窗口（白盒：驱动 timer 表分发用例）。 */
static inline void test_set_idle_timeout_ms(iolink_dll_main_t* dll, uint16_t ms)
{
    dll->shared.c_idle_timeout_ms = ms;
}

/** @brief PHY 故障位轮询上限间隔（ms）；0 = 只在主泵已运行时采样。 */
static inline uint16_t test_fault_poll_ms(const iolink_dll_main_t* dll)
{
    return dll->shared.c_fault_poll_ms;
}

/** @brief 覆盖 PHY 故障位轮询上限（白盒：驱动调度聚合用例）。 */
static inline void test_set_fault_poll_ms(iolink_dll_main_t* dll, uint16_t ms)
{
    dll->shared.c_fault_poll_ms = ms;
}

/* =====================================================================
 * 日志汇点（c_log）
 * ===================================================================== */

/** @brief 内嵌的日志汇点（可写：测试要验证设备层在 init 时的绑定）。 */
static inline iolink_log_sink_t* test_log_cfg(iolink_dll_main_t* dll)
{
    return &dll->shared.c_log;
}

/** @brief 只读版本的 @ref test_log_cfg。 */
static inline const iolink_log_sink_t* test_log_cfg_const(const iolink_dll_main_t* dll)
{
    return &dll->shared.c_log;
}

/* =====================================================================
 * 布局容量（sizeof 探针）
 *
 * 这些断言测的是"覆盖值是否真正进入结构体布局"，因此必须对结构体本身取
 * `sizeof`，不能用指针访问器表达。把字段名集中在这里，布局改动仍只动本文件。
 * ===================================================================== */

/** @brief 编译出的计划表槽位数。 */
static inline size_t test_reply_plan_slots(void)
{
    return sizeof(((const iolink_dll_main_t*) 0)->shared.c_reply_plan) /
           sizeof(((const iolink_dll_main_t*) 0)->shared.c_reply_plan[0]);
}

/** @brief 编译出的应答暂存槽位数。 */
static inline size_t test_tx_payload_slots(void)
{
    return sizeof(((const iolink_dll_main_t*) 0)->shared.m_isr_tx_payload) /
           sizeof(((const iolink_dll_main_t*) 0)->shared.m_isr_tx_payload[0]);
}

/** @brief 单个 PD-in 应答缓冲区的字节数。 */
static inline size_t test_pd_in_reply_size(void)
{
    return sizeof(((const iolink_dll_main_t*) 0)->shared.m_pd_in[0]);
}

/* =====================================================================
 * 应答暂存元数据（m_stage_*、m_isr_tx_pending_slot、m_isr_tx_payload）
 *
 * 主泵在发布 `b_isr_tx_pending` 之前写好这三个字段，数据 ISR 只在取走
 * 暂存时一次性读入自己独占的流式状态。测试通过这组访问器模拟"主泵写到
 * 一半"与"ISR 已取走"这两种交错；写语义仍由 `dll_send()` 表达。
 * ===================================================================== */

/** @brief 暂存载荷所在槽位。 */
static inline uint8_t test_stage_slot(const iolink_dll_main_t* dll)
{
    return dll->shared.m_isr_tx_pending_slot;
}

/** @brief 覆盖暂存槽位（白盒：模拟主泵发布前的中间状态）。 */
static inline void test_set_stage_slot(iolink_dll_main_t* dll, uint8_t slot)
{
    dll->shared.m_isr_tx_pending_slot = slot;
}

/** @brief 暂存载荷字节数。 */
static inline uint8_t test_stage_len(const iolink_dll_main_t* dll)
{
    return dll->shared.m_stage_len;
}

/** @brief 覆盖暂存长度（白盒：模拟主泵发布前的中间状态）。 */
static inline void test_set_stage_len(iolink_dll_main_t* dll, uint8_t len)
{
    dll->shared.m_stage_len = len;
}

/** @brief 1 = 发送时追加计算出的 CKS。 */
static inline uint8_t test_stage_has_cks(const iolink_dll_main_t* dll)
{
    return dll->shared.m_stage_has_cks;
}

/** @brief 覆盖暂存的 CKS 策略（白盒：模拟主泵发布前的中间状态）。 */
static inline void test_set_stage_has_cks(iolink_dll_main_t* dll, uint8_t has_cks)
{
    dll->shared.m_stage_has_cks = has_cks;
}

/** @brief 第 @p slot 个应答暂存缓冲区。 */
static inline uint8_t* test_tx_payload(iolink_dll_main_t* dll, uint8_t slot)
{
    return dll->shared.m_isr_tx_payload[slot];
}

/** @brief PD 有效位命令字 `{value, base_gen, valid}`（数据 ISR 写）。 */
static inline IOLINK_ATOMIC_UINT_T test_pd_valid_cmd(const iolink_dll_main_t* dll)
{
    return iolink_atomic_load(&dll->shared.b_pd_valid_cmd);
}

#endif /* TEST_DLL_ACCESS_H_ */
