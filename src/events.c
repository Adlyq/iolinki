/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file events.c
 * @brief IO-Link 事件处理
 * @ingroup iolinki_events
 *
 * 实现设备事件队列（入队/弹出/窥视）、严重级别排序以及
 * 用于向主站上报诊断的事件码分类。
 */

#include "iolinki/events.h"
#include "iolinki/port.h"
#include "iolinki/utils.h"
#include "iolinki/internal/wiring.h"
#include "dll_shared_internal.h"
#include "events_internal.h"
#include <string.h>

#if IOLINK_FEATURE_EVENTS

void iolink_events_init(iolink_events_ctx_t* ctx)
{
    if (!iolink_ctx_zero(ctx, sizeof(iolink_events_ctx_t))) {
        return;
    }
    /* 清空诊断来源的 RAM 缓存；注册表是 const，无需初始化。 */
    iolink_diag_init(ctx);
    ctx->min_appear_ms = (uint16_t) IOLINK_EVENT_MIN_APPEAR_MS;
    ctx->min_repeat_ms = (uint16_t) IOLINK_EVENT_MIN_REPEAT_MS;
}

void iolink_events_set_window(iolink_events_ctx_t* ctx, uint16_t min_appear_ms,
                              uint16_t min_repeat_ms)
{
    if (ctx == NULL) {
        return;
    }
    if (min_appear_ms != 0U) {
        ctx->min_appear_ms = min_appear_ms;
    }
    if (min_repeat_ms != 0U) {
        ctx->min_repeat_ms = min_repeat_ms;
    }
}

/** @brief 最短“出现”窗口；未显式配置时回落到构建默认值。 */
static uint16_t events_min_appear_ms(const iolink_events_ctx_t* ctx)
{
    return (ctx->min_appear_ms != 0U) ? ctx->min_appear_ms : (uint16_t) IOLINK_EVENT_MIN_APPEAR_MS;
}

/** @brief 同一 EventCode 的重复上报间隔；未显式配置时回落到构建默认值。 */
static uint16_t events_min_repeat_ms(const iolink_events_ctx_t* ctx)
{
    return (ctx->min_repeat_ms != 0U) ? ctx->min_repeat_ms : (uint16_t) IOLINK_EVENT_MIN_REPEAT_MS;
}

/** @brief 来自已绑定应用时钟的当前时间（毫秒）。 */
static uint32_t events_now_ms(const iolink_events_ctx_t* ctx)
{
    if ((ctx->clock == NULL) || (ctx->clock->time_us == NULL) || (ctx->clock->self_ref == NULL)) {
        return 0U;
    }
    return dll_us_to_ms(ctx->clock->time_us(*ctx->clock->self_ref));
}

/** @brief 由事件类型和 MODE 生成 EventQualifier（A.6.4，Figure A.24）。
 *
 * Table 58 事件存储器与 DetailedDeviceStatus 共用本函数。 */
uint8_t iolink_event_qualifier(uint16_t code, iolink_event_type_t type, iolink_event_mode_t mode)
{
    (void) code; /* 预留给按代码选择 INSTANCE/SOURCE 的扩展。 */
    uint8_t q;
    switch (mode) {
        case IOLINK_EVENT_MODE_DISAPPEARS:
            q = 0x80U; /* MODE = 事件消失（0b10） */
            break;
        case IOLINK_EVENT_MODE_SINGLE_SHOT:
            q = 0x40U; /* MODE = 事件单次触发（0b01） */
            break;
        case IOLINK_EVENT_MODE_APPEARS:
        default:
            q = 0xC0U; /* MODE = 事件出现（0b11）；default 兜住越界值 */
            break;
    }
    switch (type) {
        case IOLINK_EVENT_TYPE_NOTIFICATION:
            q |= (0x01U << 4);
            break;
        case IOLINK_EVENT_TYPE_WARNING:
            q |= (0x02U << 4);
            break;
        case IOLINK_EVENT_TYPE_ERROR:
            q |= (0x03U << 4);
            break;
        default:
            break;
    }
    q |= 0x04U; /* SOURCE = 设备（bit 3 = 0），INSTANCE = Application（Table A.17） */
    return q;
}

/** @brief 主上下文专属入口的准入判据。
 *
 * 事件引擎的写状态（队列、pending 表、两个存储器映像）只有主上下文一个
 * 写者。DLL 把自身的 ISR 深度标志绑定到 `isr_active`，因此误从数据 ISR
 * 调用写入口时会在此被拒绝，而不是与主泵竞争。独立使用事件引擎时
 * `isr_active` 为 NULL：那种配置没有 ISR 写者。 */
static bool events_main_context(const iolink_events_ctx_t* ctx)
{
    return (ctx->isr_active == NULL) || (*ctx->isr_active == 0U);
}

/** @brief 正在重建的（未发布的）映像。 */
static uint8_t* event_memory_scratch(iolink_events_ctx_t* ctx)
{
    return ctx->memory[1U - ctx->memory_pub];
}

/** @brief 发布刚写完的映像。
 *
 * 主上下文是唯一写者：发布之后旧映像不再被写，读者经 `memory_pub` 取到
 * 的永远是完整的一代。 */
static void event_memory_publish(iolink_events_ctx_t* ctx)
{
    IOLINK_FENCE();
    ctx->memory_pub = (uint8_t) (1U - ctx->memory_pub);
}

/** @brief 发布一个空映像（队列已无事件）。 */
static void event_memory_clear(iolink_events_ctx_t* ctx)
{
    (void) memset(event_memory_scratch(ctx), 0, sizeof(ctx->memory[0]));
    event_memory_publish(ctx);
}

/** @brief 用队列中最旧的事件重建 Table 58 事件存储器。
 *
 * 最多填充六个槽位；StatusCode 为每个活动槽位携带一位。
 * 映像写在后备缓冲中，写完才发布索引。返回写入的槽位数量。 */
static uint8_t event_memory_rebuild(iolink_events_ctx_t* ctx)
{
    uint8_t* memory = event_memory_scratch(ctx);
    (void) memset(memory, 0, sizeof(ctx->memory[0]));
    uint8_t slots = ctx->count;
    if (slots > 6U) {
        slots = 6U;
    }
    for (uint8_t i = 0U; i < slots; i++) {
        const iolink_event_t* ev = &ctx->queue[i];
        memory[1U + i * 3U] = iolink_event_qualifier(ev->code, ev->type, ev->mode);
        memory[2U + i * 3U] = (uint8_t) (ev->code >> 8);
        memory[3U + i * 3U] = (uint8_t) (ev->code & 0xFFU);
    }
    /* StatusCode type 2：Event Details = 1，bits 0-5 每个活动槽位一位
       （Figure A.22/A.23：bit 0 为 Event 1，bit 1 为 Event 2，...）。 */
    uint8_t active = 0U;
    for (uint8_t i = 0U; i < slots; i++) {
        active |= (uint8_t) (1U << i);
    }
    memory[0] = (uint8_t) (0x80U | active);
    ctx->frozen_count = slots;
    for (uint8_t i = 0U; i < slots; i++) {
        ctx->frozen_events[i] = ctx->queue[i];
    }
    event_memory_publish(ctx);
    return slots;
}

/** @brief 按严重级别顺序将事件插入队列（错误在前）。 */
static void event_queue_insert(iolink_events_ctx_t* ctx, uint16_t code, iolink_event_type_t type,
                               iolink_event_mode_t mode)
{
    uint8_t pos = 0U;
    while ((pos < ctx->count) && (ctx->queue[pos].type >= type)) {
        pos++;
    }
    if (ctx->count >= IOLINK_EVENT_QUEUE_SIZE) {
        /* 队列中保存的是更严重的事件，或者最不严重的条目会在下面被
           覆盖。无论哪种情况都会丢失一个事件，因此让它像 pending[]
           溢出一样可观测。 */
        ctx->dropped_count++;
        if (pos >= IOLINK_EVENT_QUEUE_SIZE) {
            return; /* 队列保存的是更严重的事件：丢弃新的这个。 */
        }
        ctx->count = (uint8_t) (IOLINK_EVENT_QUEUE_SIZE - 1U);
    }
    for (uint8_t i = ctx->count; i > pos; i--) {
        ctx->queue[i] = ctx->queue[i - 1U];
    }
    ctx->queue[pos].code = code;
    ctx->queue[pos].type = type;
    ctx->queue[pos].mode = mode;
    ctx->count++;
}

static iolink_event_pending_t* pending_find(iolink_events_ctx_t* ctx, uint16_t code)
{
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        if (ctx->pending[i].active && (ctx->pending[i].code == code)) {
            return &ctx->pending[i];
        }
    }
    return NULL;
}

/** @brief 分配生命周期槽位，优先复用已结束重复冷却的槽位。 */
static iolink_event_pending_t* pending_alloc(iolink_events_ctx_t* ctx, uint32_t now)
{
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        if (!ctx->pending[i].active) {
            (void) memset(&ctx->pending[i], 0, sizeof(ctx->pending[i]));
            ctx->pending[i].active = true;
            ctx->pending[i].source = IOLINK_DIAG_SRC_NONE;
            return &ctx->pending[i];
        }
    }
    /* 仅在两个 1 s 窗口都结束后才复用已冷却的槽位。提前复用会丢弃
       最近的出现/消失时间戳，使同一个 EventCode 在 10.10.2 窗口内
       被上报两次。 */
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        iolink_event_pending_t* p = &ctx->pending[i];
        const bool appears_free = !p->appears_valid || ((uint32_t) (now - p->last_appears_ms) >=
                                                        events_min_repeat_ms(ctx));
        const bool disappears_free =
            !p->disappears_valid ||
            ((uint32_t) (now - p->last_disappears_ms) >= events_min_repeat_ms(ctx));
        if (!p->present && !p->reported && appears_free && disappears_free) {
            (void) memset(p, 0, sizeof(*p));
            p->active = true;
            p->source = IOLINK_DIAG_SRC_NONE;
            return p;
        }
    }
    return NULL;
}

/** @brief 1 s 间隔是否允许新的“事件出现”。 */
static bool event_appears_elapsed(const iolink_events_ctx_t* ctx, const iolink_event_pending_t* p,
                                  uint32_t now)
{
    return !p->appears_valid ||
           ((uint32_t) (now - p->last_appears_ms) >= events_min_repeat_ms(ctx));
}

/** @brief 1 s 间隔是否允许新的“事件消失”。 */
static bool event_disappears_elapsed(const iolink_events_ctx_t* ctx,
                                     const iolink_event_pending_t* p, uint32_t now)
{
    return !p->disappears_valid ||
           ((uint32_t) (now - p->last_disappears_ms) >= events_min_repeat_ms(ctx));
}

/** @brief 将“事件出现”入队并启动最短出现窗口。 */
static void pending_emit_appears(iolink_events_ctx_t* ctx, iolink_event_pending_t* p, uint32_t now)
{
    event_queue_insert(ctx, p->code, p->type, IOLINK_EVENT_MODE_APPEARS);
    p->last_appears_ms = now;
    p->appears_valid = true;
    p->reported = true;
}

/** @brief 为已上报的事件将“事件消失”入队。 */
static void pending_emit_disappears(iolink_events_ctx_t* ctx, iolink_event_pending_t* p,
                                    uint32_t now)
{
    event_queue_insert(ctx, p->code, p->type, IOLINK_EVENT_MODE_DISAPPEARS);
    p->last_disappears_ms = now;
    p->disappears_valid = true;
    p->reported = false;
}

/** @brief 冻结存储器并置位标志（Table 60 T3）。
 *
 * 队列为空时绝不能置位该标志：置位的标志会告诉主站
 * 读取诊断通道，而那里若队列为空，就会产生
 * 读取/确认循环。 */
static void event_publish(iolink_events_ctx_t* ctx)
{
    if (!ctx->frozen && (ctx->count > 0U)) {
        ctx->frozen_slots = event_memory_rebuild(ctx);
        ctx->frozen = true;
    }
    ctx->flag = (ctx->count > 0U);
}

/** @brief @p code 是否已入队（任意 MODE）。 */
static bool event_code_queued(const iolink_events_ctx_t* ctx, uint16_t code)
{
    for (uint8_t i = 0U; i < ctx->count; i++) {
        if (ctx->queue[i].code == code) {
            return true;
        }
    }
    return false;
}

void iolink_event_trigger_src(iolink_events_ctx_t* ctx, uint16_t code, iolink_event_type_t type,
                              uint8_t src)
{
    if ((ctx == NULL) || !events_main_context(ctx)) {
        return;
    }

    IOLINK_LOG_DEBUG(ctx->log, "event trigger code=0x%04X type=%u", (unsigned) code,
                     (unsigned) type);

    /* 时钟回调属于应用代码，必须在关中断之前采样；本次触发只使用这一个
       时间戳。 */
    const uint32_t now = events_now_ms(ctx);

    /* 注册表登记的代码使用规范 EventType；未登记（厂商/应用）代码
     * 保留调用方输入，应用事件的自定义类型因此不受影响。 */
    type = iolink_diag_type_for(code, type);

    if (type == IOLINK_EVENT_TYPE_NOTIFICATION) {
        /* 通知是单次触发的。在前一个实例仍未确认时，不要再次
           将同一 code 入队：重试中的主站不得把重复的请求变成
           事件风暴。 */
        if (!event_code_queued(ctx, code)) {
            event_queue_insert(ctx, code, type, IOLINK_EVENT_MODE_SINGLE_SHOT);
        }
        event_publish(ctx);
        return;
    }

    iolink_event_pending_t* p = pending_find(ctx, code);
    if ((p != NULL) && p->present) {
        /* 已置位：10.10.2 忽略同一根因的后续事件，因此不会将
           第二个“事件出现”入队。 */
        return;
    }

    bool allocated = false;
    if (p == NULL) {
        p = pending_alloc(ctx, now);
        if (p == NULL) {
            /* 所有生命周期槽位都保存着活动事件：让丢失可观测，
               而不是静默丢弃该原因。 */
            ctx->dropped_count++;
            return;
        }
        p->code = code;
        allocated = true;
    }

    p->present = true;
    if (allocated) {
        /* 10.10.2：同一 Event 的生命周期内 mode/type/instance 保持静态。
           重触发不得改写已上报 appears 的类型。 */
        p->type = type;
    }
    if (src != IOLINK_DIAG_SRC_NONE) {
        /* 调用方声明了来源：随槽位一起写入，避免触发之后再查一次条件表。 */
        p->source = src;
    }
    ctx->pending_count++;

    if (!p->reported && event_appears_elapsed(ctx, p, now)) {
        /* 首次出现，或该 code 上一次“事件出现”之后超过 1 s 的
           新事件（10.10.2）。 */
        pending_emit_appears(ctx, p, now);
    }
    /* 否则该出现要么已经在线上（此前有待处理的撤销，现已取消），
       要么因为相同的 EventQualifier 在不到 1 s 前被上报过而被推迟到
       iolink_events_process() 处理。 */

    event_publish(ctx);
}

void iolink_event_trigger(iolink_events_ctx_t* ctx, uint16_t code, iolink_event_type_t type)
{
    iolink_event_trigger_src(ctx, code, type, IOLINK_DIAG_SRC_NONE);
}

void iolink_event_clear(iolink_events_ctx_t* ctx, uint16_t code)
{
    if ((ctx == NULL) || !events_main_context(ctx)) {
        return;
    }

    /* `pending[]` 只有主上下文读写：数据 ISR 读的是 `flag` 与已发布的
     * Table 58 映像，不读 pending 表，因此这里不需要与中断串行化。 */
    iolink_event_pending_t* p = pending_find(ctx, code);
    if ((p == NULL) || !p->present) {
        return;
    }
    p->present = false; /* 由 iolink_events_process() 发出 */
    if (ctx->pending_count > 0U) {
        ctx->pending_count--;
    }
    IOLINK_LOG_DEBUG(ctx->log, "event clear code=0x%04X", (unsigned) code);
}

void iolink_events_process(iolink_events_ctx_t* ctx)
{
    if ((ctx == NULL) || !events_main_context(ctx)) {
        return;
    }

    /* 时钟回调属于应用代码，必须在关中断之前采样；本轮处理只使用这一个
       时间戳。 */
    const uint32_t now = events_now_ms(ctx);

    bool queued = false;
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        iolink_event_pending_t* p = &ctx->pending[i];
        if (!p->active) {
            continue;
        }
        if (p->present && !p->reported) {
            /* 推迟的出现：1 s 间隔已过。 */
            if (event_appears_elapsed(ctx, p, now)) {
                pending_emit_appears(ctx, p, now);
                queued = true;
            }
            continue;
        }
        if (!p->present && p->reported) {
            /* A.6.4：“出现”后不到 50 ms 不得有“消失”；10.10.2：
               1 s 窗口内不得重复“消失”。 */
            if (((uint32_t) (now - p->last_appears_ms) >= events_min_appear_ms(ctx)) &&
                event_disappears_elapsed(ctx, p, now)) {
                pending_emit_disappears(ctx, p, now);
                queued = true;
            }
        }
        if (!p->present && !p->reported && event_appears_elapsed(ctx, p, now) &&
            event_disappears_elapsed(ctx, p, now)) {
            /* 事件已消失且其 1 s 冷却已过：释放槽位。 */
            (void) memset(p, 0, sizeof(*p));
        }
    }
    if (queued) {
        event_publish(ctx);
    }
}

void iolink_events_clear_diagnosis(iolink_events_ctx_t* ctx)
{
    if ((ctx == NULL) || !events_main_context(ctx)) {
        return;
    }

    /* 时钟回调属于应用代码，必须在关中断之前采样；本次清理只使用这一个
       时间戳。 */
    const uint32_t now = events_now_ms(ctx);

    /* Table 101 “Clear”：队列中的通知不携带诊断信息，在仍未确认时
       会被丢弃。 */
    uint8_t kept = 0U;
    for (uint8_t i = 0U; i < ctx->count; i++) {
        if (ctx->queue[i].type == IOLINK_EVENT_TYPE_NOTIFICATION) {
            continue;
        }
        ctx->queue[kept] = ctx->queue[i];
        kept++;
    }
    ctx->count = kept;

    /* 撤销所有已置位的错误/警告。复位是刻意的，因此“事件消失”会
       立即入队，而不等待常规的 A.6.4/10.10.2 间隔；DeviceStatus 随
       复位一并清除。 */
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        iolink_event_pending_t* p = &ctx->pending[i];
        if (!p->active || !p->present) {
            continue;
        }
        p->present = false;
        if (ctx->pending_count > 0U) {
            ctx->pending_count--;
        }
        if (p->reported) {
            pending_emit_disappears(ctx, p, now);
        }
    }

    if (ctx->count == 0U) {
        ctx->frozen = false;
        ctx->frozen_count = 0U;
        event_memory_clear(ctx);
    }
    event_publish(ctx);
}

void iolink_events_reset(iolink_events_ctx_t* ctx)
{
    if ((ctx == NULL) || !events_main_context(ctx)) {
        return;
    }

    ctx->count = 0U;
    ctx->pending_count = 0U;
    ctx->dropped_count = 0U;
    (void) memset(ctx->pending, 0, sizeof(ctx->pending));
    ctx->frozen = false;
    ctx->flag = false;
    ctx->frozen_slots = 0U;
    ctx->frozen_count = 0U;
    (void) memset(ctx->frozen_events, 0, sizeof(ctx->frozen_events));
    event_memory_clear(ctx);
    /* 条件表含 ISR 单字节写的 `isr_pulse[]`：整表清零必须与中断互斥，
     * 否则复位窗口内到达的一次脉冲会被 memset 覆盖而丢失（对应 EventCode
     * 不再上报）。其余字段由主上下文单写，不需要锁。 */
    const iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
    iolink_diag_reset(ctx);
    IOLINK_CRITICAL_EXIT(crit);
    /* 本次复位消费所有已登记的 ISR 请求：读侧掩码从此刻起解除。 */
    ctx->reset_applied = ctx->reset_req;
}

void iolink_events_reset_request(iolink_events_ctx_t* ctx)
{
    if (ctx == NULL) {
        return;
    }
    /* ISR 唯一允许的写：只把“有一次复位待应用”登记为 req != applied，
       不碰事件引擎的其它字段。挂起期间重复登记是等价的，因此不需要计数
       到回绕——两者在主泵应用之前不可能重新相等。 */
    if (ctx->reset_req == ctx->reset_applied) {
        ctx->reset_req = (uint8_t) (ctx->reset_applied + 1U);
    }
}

bool iolink_events_flag(const iolink_events_ctx_t* ctx)
{
    if (ctx == NULL) {
        return false;
    }
    /* 存在尚未应用的 ISR 复位请求：复位前的内容一律不可见（CKS 第 7 位
       不能把复位前的旧事件带出去）。 */
    if (ctx->reset_req != ctx->reset_applied) {
        return false;
    }
    /* 绝不在队列为空时通告事件标志。各设置函数保持
       flag == (count > 0)；此保护也覆盖并发的 ISR 读取。 */
    return ctx->flag && (ctx->count > 0U);
}

uint32_t iolink_events_get_dropped_count(const iolink_events_ctx_t* ctx)
{
    return (ctx != NULL) ? ctx->dropped_count : 0U;
}

uint8_t iolink_events_memory_read(iolink_events_ctx_t* ctx, uint8_t addr)
{
    if ((ctx == NULL) || (addr >= sizeof(ctx->memory[0]))) {
        return 0U;
    }
    /* 复位请求未应用时不得暴露复位前的映像（Table 58 只能读到“空”）。 */
    if (ctx->reset_req != ctx->reset_applied) {
        return 0U;
    }
    /* 取发布索引 → 屏障 → 取一个字节：主上下文发布新的一代之后不再写
       旧映像，因此该字节必然来自完整的一代。 */
    const uint8_t pub = ctx->memory_pub;
    IOLINK_FENCE();
    return ctx->memory[pub][addr];
}

static void event_queue_remove(iolink_events_ctx_t* ctx, uint16_t code, iolink_event_mode_t mode)
{
    for (uint8_t i = 0U; i < ctx->count; i++) {
        if ((ctx->queue[i].code == code) && (ctx->queue[i].mode == mode)) {
            for (uint8_t j = i; (uint8_t) (j + 1U) < ctx->count; j++) {
                ctx->queue[j] = ctx->queue[j + 1U];
            }
            ctx->count--;
            return;
        }
    }
}

void iolink_events_memory_write(iolink_events_ctx_t* ctx, uint8_t addr, uint8_t value)
{
    (void) value;
    if ((ctx == NULL) || (addr != 0U) || !events_main_context(ctx)) {
        return;
    }

    /* Table 60 T5：确认会释放存储器并清除标志。仅确认实际呈现过的
       槽位（frozen_slots）；冻结期间入队的事件会在下面重建并再次
       可见。 */
    ctx->frozen = false;
    ctx->flag = false;
    if (ctx->frozen_slots > 0U) {
        /* 只确认冻结存储器中实际呈现的事件；冻结之后入队的更高
           严重级别事件必须保留。 */
        const uint8_t acked =
            (ctx->frozen_count < ctx->frozen_slots) ? ctx->frozen_count : ctx->frozen_slots;
        for (uint8_t i = 0U; i < acked; i++) {
            event_queue_remove(ctx, ctx->frozen_events[i].code, ctx->frozen_events[i].mode);
        }
    }
    else {
        uint8_t acked = ctx->count;
        if (acked > 6U) {
            acked = 6U;
        }
        for (uint8_t i = 0U; i < acked; i++) {
            if (ctx->count > 0U) {
                for (uint8_t j = 0U; (uint8_t) (j + 1U) < ctx->count; j++) {
                    ctx->queue[j] = ctx->queue[j + 1U];
                }
                ctx->count--;
            }
        }
    }
    ctx->frozen_slots = 0U;
    ctx->frozen_count = 0U;
    if (ctx->count > 0U) {
        ctx->frozen_slots = event_memory_rebuild(ctx);
        ctx->frozen = true;
        ctx->flag = true;
    }
    else {
        event_memory_clear(ctx);
        ctx->flag = false;
    }
}

bool iolink_events_pending(const iolink_events_ctx_t* ctx)
{
    /* 单字节读取通常是原子的，为性能避免加锁 */
    return ((ctx != NULL) && (ctx->count > 0U));
}

bool iolink_events_pop(iolink_events_ctx_t* ctx, iolink_event_t* event)
{
    if ((ctx == NULL) || (event == NULL) || !events_main_context(ctx)) {
        return false;
    }

    bool ret = false;
    if (ctx->count > 0U) {
        *event = ctx->queue[0];
        for (uint8_t i = 1U; i < ctx->count; i++) {
            ctx->queue[i - 1U] = ctx->queue[i];
        }
        ctx->count--;
        if (ctx->count == 0U) {
            /* 即使应用通过 pop() 排空队列而不是确认事件存储器，
               也保持 flag == (count > 0)。 */
            /* 无锁：队列、`flag` 与映像都由主上下文写；数据 ISR 只读
               `flag`/`count` 与已发布的映像。因此顺序固定为“先归零计数 →
               再落 flag → 最后发布一张空映像”：ISR 的 `flag && count > 0`
               判据只会得到“无事件”，绝不会看到“有事件但槽位已空”，也不会
               读到半清映像。顺序颠倒会让 ISR 在两级之间读到旧一代。 */
            ctx->flag = false;
            ctx->frozen = false;
            ctx->frozen_slots = 0U;
            event_memory_clear(ctx);
        }
        ret = true;
    }

    return ret;
}

bool iolink_events_peek(const iolink_events_ctx_t* ctx, iolink_event_t* event)
{
    if ((ctx == NULL) || (event == NULL)) {
        return false;
    }

    /* 队列只有主上下文读写（数据 ISR 只读 flag 与事件存储器），
     * 因此不需要临界区。 */
    bool ret = false;
    if (ctx->count > 0U) {
        *event = ctx->queue[0];
        ret = true;
    }
    return ret;
}

uint8_t iolink_events_get_all(iolink_events_ctx_t* ctx, iolink_event_t* out_events,
                              uint8_t max_count)
{
    if ((ctx == NULL) || (out_events == NULL) || (max_count == 0U)) {
        return 0U;
    }

    /* 同 peek：队列归主上下文，ISR 不读它。 */
    uint8_t copied = 0U;
    uint8_t count = ctx->count;
    uint8_t to_copy = (count < max_count) ? count : max_count;

    for (uint8_t i = 0U; i < to_copy; i++) {
        out_events[i] = ctx->queue[i];
        copied++;
    }
    return copied;
}

/* -------------------------------------------------------------------------
 * 下一截止时间（供主泵调度聚合）
 * ------------------------------------------------------------------------- */

/** @brief 把"相对当前 @p now 的等待毫秒"合并进 @p best（取最小）。 */
static void events_merge_after(uint32_t* best, uint32_t now, uint32_t at_ms)
{
    /* 32 位无符号差值处理毫秒回绕：已过窗口则为 0。 */
    const uint32_t elapsed = now - at_ms;
    const bool due = (int32_t) (elapsed) >= 0;
    const uint32_t rel = due ? 0U : (uint32_t) (0U - elapsed);
    if (rel < *best) {
        *best = rel;
    }
}

uint32_t iolink_events_next_delay_ms(const iolink_events_ctx_t* ctx)
{
    if ((ctx == NULL) || (ctx->clock == NULL)) {
        return IOLINK_EVENTS_NO_DELAY;
    }
    const uint32_t now = events_now_ms(ctx);
    const uint32_t min_repeat = events_min_repeat_ms(ctx);
    const uint32_t min_appear = events_min_appear_ms(ctx);
    uint32_t best = IOLINK_EVENTS_NO_DELAY;

    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        const iolink_event_pending_t* p = &ctx->pending[i];

        if (p->active && p->present && !p->reported) {
            /* 延迟出现：等 min_repeat 窗口打开。没有时间戳时立即可发。 */
            if (p->appears_valid) {
                events_merge_after(&best, now, p->last_appears_ms + min_repeat);
            }
            else {
                best = 0U;
            }
            continue;
        }
        if (p->active && !p->present && p->reported) {
            /* 延迟消失：两个门都要过，取较晚的那个。
             * 代码里的 appears 门是无条件读 last_appears_ms 的（不检查
             * appears_valid），这里保持同一判据。 */
            uint32_t at_ms = p->last_appears_ms + min_appear;
            if (p->disappears_valid) {
                const uint32_t dis = p->last_disappears_ms + min_repeat;
                if ((int32_t) (dis - at_ms) > 0) {
                    at_ms = dis;
                }
            }
            events_merge_after(&best, now, at_ms);
            continue;
        }
        if (p->active && !p->present && !p->reported) {
            /* 纯槽位释放：两个门都用 min_repeat（`event_appears_elapsed()`
             * 用的就是 min_repeat，不是 min_appear）。 */
            const uint32_t appears_at = p->appears_valid ? (p->last_appears_ms + min_repeat) : now;
            const uint32_t disappears_at =
                p->disappears_valid ? (p->last_disappears_ms + min_repeat) : now;
            const uint32_t at_ms =
                ((int32_t) (disappears_at - appears_at) > 0) ? disappears_at : appears_at;
            events_merge_after(&best, now, at_ms);
        }
    }

    /* PULSE 保持窗口：条件仍成立时，最后一次发生 + hold_ms 之后才撤销。 */
    for (uint8_t i = 0U; i < (uint8_t) IOLINK_DIAG_SRC_COUNT; i++) {
        const iolink_diag_desc_t* desc = iolink_diag_src_desc((iolink_diag_src_t) i);
        if ((desc == NULL) || ((desc->flags & IOLINK_DIAG_F_PULSE) == 0U) ||
            (desc->hold_ms == 0U)) {
            continue;
        }
        const iolink_event_pending_t* p = NULL;
        for (uint8_t k = 0U; k < IOLINK_EVENT_PENDING_MAX; k++) {
            if (ctx->pending[k].active && (ctx->pending[k].code == desc->code)) {
                p = &ctx->pending[k];
                break;
            }
        }
        if ((p == NULL) || !p->present) {
            continue;
        }
        events_merge_after(&best, now, ctx->diag.quiet_since_ms[i] + desc->hold_ms);
    }
    return best;
}

#endif /* IOLINK_FEATURE_EVENTS */
