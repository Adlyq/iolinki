/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file device.c
 * @brief 设备应用层：协议栈顶层生命周期与 I/O。
 * @ingroup iolinki_device
 *
 * 将 DLL、ISDU、参数、设备信息与数据存储子上下文
 * 连接在一起，驱动每周期处理，并向应用暴露过程数据
 * 交换与状态访问接口。
 */

#include "iolinki/device.h"
#include "iolinki/port.h"
#include "iolinki/internal/device_wiring.h"
#include "iolinki/internal/wiring.h"
#include "dll_internal.h"
#include "dll_isr_internal.h"
#include "isdu_internal.h"
#include "od_internal.h"
#include "pump_schedule_internal.h"
#include <string.h>

/** @brief DLL 状态变化回调：分发到应用的 startup/preoperate/operate 钩子。 */
static void device_state_cb(void* user, iolink_dll_state_t state)
{
    iolink_device_ctx_t* ctx = (iolink_device_ctx_t*) user;

    if ((ctx == NULL) || (ctx->config == NULL)) {
        return;
    }

    if (ctx->config->app->on_state_change != NULL) {
        ctx->config->app->on_state_change(ctx->config->app->self, state);
    }

    switch (state) {
        case IOLINK_DLL_STATE_STARTUP:
            if (ctx->config->app->on_startup != NULL) {
                ctx->config->app->on_startup(ctx->config->app->self);
            }
            break;
        case IOLINK_DLL_STATE_PREOPERATE:
            if (ctx->config->app->on_preoperate != NULL) {
                ctx->config->app->on_preoperate(ctx->config->app->self);
            }
            break;
        case IOLINK_DLL_STATE_OPERATE:
            if (ctx->config->app->on_operate != NULL) {
                ctx->config->app->on_operate(ctx->config->app->self);
            }
            break;
        /* 这些状态没有对应的应用回调；枚举项全部列出，新增状态时
         * 必须在这里显式决定它走哪条路。 */
        case IOLINK_DLL_STATE_AWAITING_COMM:
        case IOLINK_DLL_STATE_ESTAB_COM:
        case IOLINK_DLL_STATE_FALLBACK:
        case IOLINK_DLL_STATE_COMM_DISABLED:
        case IOLINK_DLL_STATE_COUNT:
        default:
            break;
    }
}

/** @brief 将用户协议栈配置应用到 DLL 上下文，并推导长度/时序。
 *
 * 配置只有一个来源：调用者在初始化期间提供的
 * @ref iolink_device_config_t 结构。上下文不保留第二份副本。 */
static void device_apply_stack_config(iolink_device_ctx_t* ctx)
{
    const iolink_stack_config_t* stack = ctx->config->stack;

    ctx->dll.main.shared.c_m_seq_type = (uint8_t) stack->m_seq_type;
    ctx->dll.main.shared.c_pd_in_len = stack->pd_in_len;
    ctx->dll.main.shared.c_pd_out_len_current = stack->pd_out_len;
    ctx->dll.main.shared.c_min_cycle_time_app_us =
        (uint32_t) stack->min_cycle_time * IOLINK_CYCLE_TIME_UNIT_US;
    ctx->dll.main.master_lost_cycles = stack->master_lost_cycles;
    const uint32_t t_pd_us = stack->t_pd_us;
    if (t_pd_us > 0U) {
        /* 时钟已在上文绑定：直接装载 T_PD 表项，deadline 是唯一事实源。 */
        dll_timer_arm(&ctx->dll.main, IOLINK_TIMER_T_PD,
                      dll_time_us(&ctx->dll.main.shared) + (uint64_t) t_pd_us);
    }

    /* 双泵传输：ISR 组帧请求，并基于共享状态组装应答，因此 DLL 需要
     * OD 宽度来确定应答布局（Table A.10 的 OPERATE 编码跟随该宽度）。
     * 宽度由 config.od_width 显式给出（校验阶段已拒绝 0）。 */
    ctx->dll.main.shared.c_od_width = stack->od_width;

    /* 通告/实际提供的最小周期时间由实际的
     * M-sequence（PD/OD 长度与波特率）推导，并受应用下限约束。 */
    ctx->dll.main.min_cycle_time_us =
        (uint32_t) iolink_dll_compute_min_cycle_time(&ctx->dll.main) * IOLINK_CYCLE_TIME_UNIT_US;

    /* 空闲诊断与故障轮询窗口是主泵调度的一部分：0 = 关闭 / 只在泵运行时采样。
     * 两者都会引入周期唤醒，因此默认关闭，由应用显式开启。 */
    ctx->dll.main.shared.c_idle_timeout_ms = stack->idle_timeout_ms;
    ctx->dll.main.shared.c_fault_poll_ms = stack->fault_poll_ms;

    /* 时序强制的默认值来自构建档位，栈配置可以显式覆盖。 */
    if (stack->timing_enforce == IOLINK_STACK_TIMING_ENFORCE) {
        ctx->dll.main.enforce_timing = true;
    }
    else if (stack->timing_enforce == IOLINK_STACK_TIMING_MEASURE) {
        ctx->dll.main.enforce_timing = false;
    }
    else {
        /* DEFAULT：保留 iolink_dll_init() 从能力表取的值。 */
    }
    /* 以上赋值直接写共享区（m_seq_type / PD 长度 / od_width / 应用下限），
     * 因此在这里统一重建一次 DPP1 映像，保证首次 ISR 页读看到的是配置值。 */
    iolink_isdu_dp_page1_invalidate(&ctx->dll.main.shared.b_isdu);
}

/** @brief 一种固定的 Annex A 布局：PD 输入/输出与可接受的 OD 宽度。 */
typedef struct
{
    uint8_t mseq;
    uint8_t pd_in;
    uint8_t pd_out;
    uint8_t od;
    uint8_t od_alt; /* 第二个可接受的 OD 宽度，无则为 0（此处 od 永不为 0） */
} device_fixed_layout_t;

static const device_fixed_layout_t g_fixed_layouts[] = {
    {IOLINK_M_SEQ_TYPE_1_2, 0U, 0U, 2U, 0U}, {IOLINK_M_SEQ_TYPE_1_V, 0U, 0U, 8U, 32U},
    {IOLINK_M_SEQ_TYPE_2_1, 1U, 0U, 1U, 0U}, {IOLINK_M_SEQ_TYPE_2_2, 2U, 0U, 1U, 0U},
    {IOLINK_M_SEQ_TYPE_2_3, 0U, 1U, 1U, 0U}, {IOLINK_M_SEQ_TYPE_2_4, 0U, 2U, 1U, 0U},
    {IOLINK_M_SEQ_TYPE_2_5, 1U, 1U, 1U, 0U},
};

/** @brief 强制 Annex A 规定的按类型固定的 PD/OD 布局（ISR 传输）。
 *
 * Figure A.7-A.13 规定了每种 M-sequence
 * 类型的固定 PD 与 OD 字节数。通告其中某一类型的设备必须
 * 严格使用该布局，否则主站与设备对帧长度的理解不一致。
 * TYPE_1_1 仅为旧的交错模式，V1.1.5 设备不得
 * 实现它（Table A.10 NOTE 3），因此被拒绝。TYPE_0 与
 * 可变的 TYPE_2_V 保留现有的范围检查。
 */
static int device_validate_fixed_mseq(const iolink_stack_config_t* stack, uint8_t od)
{
    /* TYPE_1_1 仅为旧的交错模式，V1.1.5 设备不得
     * 实现它（Table A.10 NOTE 3）。 */
    if (stack->m_seq_type == IOLINK_M_SEQ_TYPE_1_1) {
        return IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE;
    }
    for (size_t i = 0U; i < sizeof(g_fixed_layouts) / sizeof(g_fixed_layouts[0]); i++) {
        const device_fixed_layout_t* layout = &g_fixed_layouts[i];
        if ((uint32_t) stack->m_seq_type != (uint32_t) layout->mseq) {
            continue;
        }
        const bool od_ok = (od == layout->od) || ((layout->od_alt != 0U) && (od == layout->od_alt));
        if ((stack->pd_in_len == layout->pd_in) && (stack->pd_out_len == layout->pd_out) && od_ok) {
            return IOLINK_DEVICE_INIT_OK;
        }
        return IOLINK_DEVICE_INIT_ERR_MSEQ_LAYOUT;
    }
    return IOLINK_DEVICE_INIT_OK; /* TYPE_0 与可变的 TYPE_2_V */
}

/** @brief 在触碰上下文或 PHY 之前校验协议栈配置。 */
static int device_config_validate(const iolink_device_config_t* config)
{
    const iolink_stack_config_t* stack;
    uint8_t od;

    if (config == NULL) {
        return IOLINK_DEVICE_INIT_ERR_NULL;
    }

    if ((config->phy == NULL) || (config->stack == NULL)) {
        return IOLINK_DEVICE_INIT_ERR_NULL;
    }
    stack = config->stack;
    if (config->device_info == NULL) {
        return IOLINK_DEVICE_INIT_ERR_DEVICE_INFO;
    }
    if (config->app->time_us == NULL) {
        return IOLINK_DEVICE_INIT_ERR_TIME;
    }

    if ((uint32_t) stack->m_seq_type > (uint32_t) IOLINK_M_SEQ_TYPE_MAX) {
        return IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE;
    }
    if ((uint32_t) stack->pd_in_len > (uint32_t) IOLINK_PD_IN_MAX_SIZE) {
        return IOLINK_DEVICE_INIT_ERR_PD_IN_LEN;
    }
    if ((uint32_t) stack->pd_out_len > (uint32_t) IOLINK_PD_OUT_MAX_SIZE) {
        return IOLINK_DEVICE_INIT_ERR_PD_OUT_LEN;
    }

    /* Table A.10 的 OD 宽度必须显式给出（1/2/8/32），没有推导。 */
    od = stack->od_width;
    if ((uint32_t) od > (uint32_t) IOLINK_OD_MAX_SIZE) {
        return IOLINK_DEVICE_INIT_ERR_OD_CAPACITY;
    }
    if ((od != 1U) && (od != 2U) && (od != 8U) && (od != 32U)) {
        return IOLINK_DEVICE_INIT_ERR_OD_WIDTH;
    }

    /* 宏只能校验常量交叉关系；指针与后端一致性在这里一次走表拒绝。 */
#if IOLINK_FEATURE_VALIDATE
    if (od_validate_app(config->od) != OD_VALIDATE_OK) {
        return IOLINK_DEVICE_INIT_ERR_OD;
    }
#if !IOLINK_FEATURE_ACCESS_LOCKS
    /* 本构建没有 DeviceAccessLocks（0x000C）：ISDU 层把锁位恒视为 0，
     * 而设备身份里的非零交付值无从修改。它只会变成一个主站看不见、
     * 也解不开的静态状态，因此在触碰上下文之前直接拒绝。 */
    if (config->device_info->access_locks != 0U) {
        return IOLINK_DEVICE_INIT_ERR_DEVICE_INFO_UNSUPPORTED;
    }
#endif
#endif

    {
        const int layout_err = device_validate_fixed_mseq(stack, od);
        if (layout_err != IOLINK_DEVICE_INIT_OK) {
            return layout_err;
        }
    }

#if IOLINK_NEED_CRITICAL && !IOLINK_PLATFORM_CRITICAL_READY
    /* 只有真正与中断串行化的 profile 才需要真正的临界区；SINGLE profile
     * 从不引用这些钩子，端口宏接管时（`IOLINK_PLATFORM_CRITICAL_READY`）
     * 也不需要探测弱默认实现。 */
    if (iolink_platform_critical_sections_ready() != 0) {
        return IOLINK_DEVICE_INIT_ERR_CRITICAL;
    }
#endif

    /* 能力的一致性校验。降级后的最大风险不是"位为开但没编译"
     * （resolve 只置位 built 支持的位，unbuilt 能力被静默屏蔽），而是
     * 运行时要求与 PHY 实际钩子不匹配：见下方 REQUIRE_ISR_TX 与 TX_BUSY。 */
    const iolink_caps_t caps = iolink_caps_resolve(config->phy, config->stack, config->app, NULL);

    if (iolink_caps_has(caps, IOLINK_CAP_REQUIRE_ISR_TX) &&
        !iolink_caps_has(caps, IOLINK_CAP_REQUEST_SERVICE)) {
        /* 端口要求所有应答由 ISR 发送，但 PHY 没有 request_service()：
         * ISR 无法被唤醒，应答会全部丢弃。 */
        return IOLINK_DEVICE_INIT_ERR_PHY;
    }

#if IOLINK_CONCURRENCY >= IOLINK_CONCURRENCY_ISR
    if (iolink_caps_has(caps, IOLINK_CAP_TX) &&
        !iolink_caps_has(caps, IOLINK_CAP_REQUEST_SERVICE) &&
        !iolink_caps_has(caps, IOLINK_CAP_REQUIRE_ISR_TX)) {
        /* ISR/SMP 档的应答只能由数据 ISR 发送；没有 request_service()
         * 的 PHY 无法唤醒 ISR，暂存的应答永远不会被发送。 */
        return IOLINK_DEVICE_INIT_ERR_PHY;
    }
#endif

    if ((IOLINK_ISR_TX_MODE == IOLINK_ISR_TX_FRAME) && IOLINK_PHY_FEATURE_TX_BUSY &&
        !iolink_caps_has(caps, IOLINK_CAP_TX_BUSY)) {
        /* 该构建承诺基于 tx_busy() 释放租约；NULL 钩子会
         * 退化为永不释放的 PD 输入租约。 */
        return IOLINK_DEVICE_INIT_ERR_PHY;
    }

    return IOLINK_DEVICE_INIT_OK;
}

/** @brief 初始化实现：工作区由 config 提供（见 iolink_device_init）。 */
static int device_init_with_workspace(iolink_device_ctx_t* ctx,
                                      const iolink_device_config_t* config,
                                      iolink_workspace_t* workspace)
{
    int err;

    if (ctx == NULL) {
        return IOLINK_DEVICE_INIT_ERR_NULL;
    }
    /* 早退路径（钩子缺失、工作区缺失、trait 缺失）同样返回其它码：
     * 先清掉上一次尝试留下的驱动码，getter 的 0 才明确表示"PHY init 没失败"。 */
    ctx->phy_error = 0;
    ctx->config = NULL;
    if (config == NULL) {
        return IOLINK_DEVICE_INIT_ERR_NULL;
    }
    if (config->app == NULL) {
        return IOLINK_DEVICE_INIT_ERR_APP;
    }

#if !IOLINK_WORKSPACE_EMBEDDED
    if (workspace == NULL) {
        return IOLINK_DEVICE_INIT_ERR_WORKSPACE;
    }
#endif

    err = device_config_validate(config);
    if (err != IOLINK_DEVICE_INIT_OK) {
        iolink_log_sink_t sink;
        const iolink_device_app_t* app = config->app;
        iolink_log_sink_init(&sink, app->log_write, &app->self, config->log_level);
        IOLINK_LOG_ERROR(&sink, "device init rejected: err=%d", err);
        return err;
    }

    (void) memset(ctx, 0, sizeof(*ctx));

    if (config->phy->init != NULL) {
        /* 设备早期初始化还没有 DLL 时钟绑定，实例来源只能是配置 trait；
         * 之后的主泵与 ISR 用的是同一个单元（见 dll_app_self）。 */
        err = config->phy->init(config->app->self);
        if (err != 0) {
            iolink_log_sink_t sink;
            /* sink 尚未绑定到各子系统（PHY init 在绑定之前运行）。 */
            (void) iolink_log_sink_init(&sink, config->app->log_write, &config->app->self,
                                        config->log_level);
            IOLINK_LOG_ERROR(&sink, "phy init failed: err=%d", err);
            /* 驱动错误码属于另一个域：对外统一为 PHY 失败，原始值留在
             * 上下文里（默认日志是静默的，不能只靠日志）。 */
            ctx->phy_error = err;
            ctx->config = NULL;
            return IOLINK_DEVICE_INIT_ERR_PHY;
        }
    }

    if (iolink_device_info_ctx_init(&ctx->device_info, config->device_info) != 0) {
        ctx->config = NULL;
        return IOLINK_DEVICE_INIT_ERR_DEVICE_INFO; /* 校验阶段已拦截，兜底不回落默认值 */
    }

    const iolink_clock_t clock = {.time_us = config->app->time_us, .self_ref = &config->app->self};
    err = iolink_dll_init(&ctx->dll.main, &ctx->dll.isr, config->phy, &clock);
    if (err != IOLINK_DLL_INIT_OK) {
        ctx->config = NULL;
        if (err == IOLINK_DLL_INIT_ERR_PLAN) {
            /* 默认（Type-0）计划已装不下：任何最终配置都装不下。 */
            return IOLINK_DEVICE_INIT_ERR_PLAN;
        }
        return (err == IOLINK_DLL_INIT_ERR_NULL) ? IOLINK_DEVICE_INIT_ERR_NULL
                                                 : IOLINK_DEVICE_INIT_ERR_PHY;
    }
    ctx->config = config;
    /* 实例能力在绑定 PHY 之后、任何 ISR 可能运行之前解析一次。 */
    ctx->dll.main.shared.c_caps =
        iolink_caps_resolve(config->phy, config->stack, config->app, NULL);
    /* ISDU 的传输缓冲：外部工作区或默认内嵌 fallback。 */
    iolink_isdu_bind_workspace(&ctx->dll.main.shared.b_isdu, workspace);
    /* ISDU 与事件引擎按实例能力位选运行时路径。 */
    iolink_isdu_bind_caps(&ctx->dll.main.shared.b_isdu, &ctx->dll.main.shared.c_caps);
    /* 时钟已由 iolink_dll_init() 一次性安装到共享区；事件引擎共享同一份绑定。 */
#if IOLINK_FEATURE_EVENTS
    ctx->dll.main.shared.b_events.clock = &ctx->dll.main.shared.c_clock;
    /* A.6.4 的两个窗口是运行时能力：栈配置非 0 时覆盖构建默认值。 */
    iolink_events_set_window(&ctx->dll.main.shared.b_events, config->stack->event_min_appear_ms,
                             config->stack->event_min_repeat_ms);
#endif
    /* iolink_dll_init() 在时钟绑定之前已采样了平台时钟。 */
    ctx->dll.main.master_last_activity_ms = dll_time_ms(&ctx->dll.main.shared);
    ctx->dll.main.shared.b_isdu.direct_param_page2 = ctx->direct_param_page2;
    ctx->dll.main.shared.b_isdu.device_info = &ctx->device_info;
    ctx->dll.main.shared.b_isdu.od = config->od;
    ctx->dll.main.shared.b_isdu.od_self_ref = &config->app->self;
    ctx->dll.main.state_cb = device_state_cb;
    ctx->dll.main.state_cb_user = ctx;
#if IOLINK_FEATURE_DATA_STORAGE
    iolink_ds_set_flag_persist(&ctx->dll.main.ds, config->ds_flag_persist);
    iolink_ds_bind_workspace(&ctx->dll.main.ds, workspace);
    ctx->dll.main.shared.b_isdu.ds_ctx = &ctx->dll.main.ds;
    /* DS 参数访问统一走 OD 表：标准标签经参数上下文，应用参数经表项
       后端。DS 成员由表项 storage 位掩码决定（标准表 + config->od）。 */
    iolink_ds_bind_sources(&ctx->dll.main.ds, config->od);
    /* 按当前参数集刷新 Size/Checksum，使 0x0003 在首次上传前有效。 */
    iolink_ds_refresh(&ctx->dll.main.ds);
#if IOLINK_FEATURE_ACCESS_LOCKS
    /* 开机锁来自设备身份（索引 0x000C 的交付值）。DS 引擎不自行读取
     * device_info，因此在绑定完成后显式同步一次，使首次 State_Property
     * 与锁下的事件扣留从启动起就使用同一份锁状态。 */
    iolink_ds_apply_access_locks(&ctx->dll.main.ds,
                                 iolink_device_info_ctx_get_access_locks(&ctx->device_info));
#endif
#else
    ctx->dll.main.shared.b_isdu.ds_ctx = NULL;
#endif
    /* 运行时日志 sink：一个配置被复制到所有会打印的子系统。
     * 必须在 iolink_dll_init()/iolink_ds_init() 之后绑定，因为这些
     * 初始化会清零各自的上下文；放在应用配置之前，使初始化期间的
     * 状态/波特率日志也能输出。 */
    iolink_device_set_log(ctx, config->app->log_write, config->log_level);

    device_apply_stack_config(ctx);
    ctx->master_lost_last = ctx->dll.main.master_lost;

    /* 应答计划是 {M-sequence 类型, OD 宽度, 能力位} 的纯函数。`iolink_dll_init()`
     * 已按仅 PHY 推导的能力位、默认 M-sequence 配置发布过一次；设备层随后用
     * 完整配置重解析了能力位与栈配置，因此在这里重编译一次，使表与最终配置
     * 一致。位置必须在 `on_startup` 之前：应用常在该钩子里使能数据中断，而
     * 重建要求数据 ISR 静止。此后不再重发布——能力位与 M-sequence 配置只能
     * 在初始化时定义。 */
    const int republished = iolink_dll_publish_reply_plans(&ctx->dll.main);
    if (republished != IOLINK_DLL_PUBLISH_OK) {
        /* 最终配置（M-sequence 类型 × OD 宽度 × 能力位）需要的计划比
         * `IOLINK_REPLY_PLAN_SLOTS` 多：表被截断会让某些状态没有应答计划，
         * 设备会停在 PREOPERATE。显式失败，不留下"能初始化但不通信"的上下文。 */
        ctx->config = NULL;
        return IOLINK_DEVICE_INIT_ERR_PLAN;
    }

    /* 编译进 ISR 日志时，汇点固定在配置里：此后 `iolink_device_set_log()`
     * 是空操作，数据 ISR 读到的 `write`/`self`/`level` 不会再被主上下文改写。
     * 必须在 `on_startup` 之前锁定——应用常在该钩子里使能数据中断。 */
#if IOLINK_LOG_ENABLE_ISR
    ctx->dll.main.log_locked = true;
#endif

    if (config->app->on_startup != NULL) {
        config->app->on_startup(config->app->self);
    }

    IOLINK_LOG_INFO(&ctx->dll.main.shared.c_log,
                    "device init: m_seq=%u pd_in=%u pd_out=%u od=%u com=%u",
                    (unsigned) config->stack->m_seq_type, (unsigned) config->stack->pd_in_len,
                    (unsigned) config->stack->pd_out_len,
                    (unsigned) ctx->dll.main.shared.c_od_width, (unsigned) IOLINK_COM);
    return 0;
}

int iolink_device_init(iolink_device_ctx_t* ctx, const iolink_device_config_t* config)
{
    /* config 缺失也要走到内部撤销：直接 return 会留下上一次成功 init 的
     * 可访问状态。workspace 只有 config 非 NULL 时才存在。 */
    return device_init_with_workspace(ctx, config, (config != NULL) ? config->workspace : NULL);
}

int iolink_device_get_phy_error(const iolink_device_ctx_t* ctx)
{
    return ctx->phy_error;
}

iolink_workspace_t* IOLINK_NULLABLE iolink_device_get_workspace(const iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 未初始化或上次初始化失败：没有已绑定的工作区。
         * 与 get_od_ctx 同源的门控，不暴露上次成功 init 留下的悬空指针。 */
        return NULL;
    }
    return ctx->dll.main.shared.b_isdu.workspace;
}

void iolink_device_set_log(iolink_device_ctx_t* ctx, iolink_log_write_fn IOLINK_NULLABLE write,
                           iolink_log_level_t level)
{
    /* 只有编译进 ISR 日志时，数据 ISR 才会读 `c_log`；此时初始化返回后的
     * 改绑必须被拒绝。默认构建里主上下文是唯一读者，运行期改绑是安全的。 */
#if IOLINK_LOG_ENABLE_ISR
    if (ctx->dll.main.log_locked) {
        return;
    }
#endif
    if (ctx->config == NULL) {
        /* 未初始化的上下文没有可绑定的实例单元：不写任何字段，也不
         * 假装绑定成功（调用方随后读到的仍是零初始化汇点，即静默）。 */
        return;
    }

    /* 一个 sink 服务全部模块：它们只保存指针，这里统一指向它。实例单元
     * 引用指向设备唯一本体单元，因此日志回调与 OD/DS 看到同一个值。 */
    (void) iolink_log_sink_init(&ctx->dll.main.shared.c_log, write, &ctx->config->app->self, level);
    ctx->dll.main.shared.b_isdu.log = &ctx->dll.main.shared.c_log;
#if IOLINK_FEATURE_DATA_STORAGE
    ctx->dll.main.ds.log = &ctx->dll.main.shared.c_log;
#endif
#if IOLINK_FEATURE_EVENTS
    ctx->dll.main.shared.b_events.log = &ctx->dll.main.shared.c_log;
#endif
}

/** 选择一个 ISR 未在流式发送且非活动的 PD 输入缓冲区。
 *
 * 进入时先回收已结束传输的租约（TX FRAME 且 PHY 提供 tx_busy()）：主站静默
 * 期间没有中断，租约只能由主上下文按"线路空闲"释放；没有 tx_busy() 的
 * PHY 无法观测传输结束，租约保留到下一次捕获，由 3 个缓冲区吸收。
 *
 * @return 缓冲区索引；当其他所有缓冲区仍被
 *         data ISR 租用时返回 0xFF。调用方随后必须保留当前 PD 输入，并在
 *         后续周期重试：写入已租用的缓冲区会破坏线上的应答。
 */
static uint8_t device_pd_in_free_index(iolink_dll_main_t* dll)
{
    dll_pd_lease_reclaim(&dll->shared);
    const uint8_t active = IOLINK_PD_PUB_ACTIVE(dll_pd_pub_load(&dll->shared));
    const uint8_t captured = dll->shared.b_pd_in_captured;
    for (uint8_t i = 0U; i < IOLINK_PD_IN_BUFFERS; i++) {
        if ((i != active) && (i != captured)) {
            return i;
        }
    }
    return 0xFFU;
}

/**
 * @brief ST 风格的时间分区：当平台提供 Timer B tick 钩子时，
 * 主服务窗口仅在某个 tick 授权之后才运行。
 */
static bool device_service_window_ready(iolink_device_ctx_t* ctx)
{
    if ((ctx->dll.main.shared.c_phy != NULL) &&
        (ctx->dll.main.shared.c_phy->stack_timer_start != NULL) &&
        (iolink_dll_take_service_window(&ctx->dll.main) == 0U)) {
        return false;
    }
    return true;
}

#if IOLINK_FEATURE_EVENTS
/** @brief 事件引擎是否仍有排队或延迟的工作。 */
static bool device_events_need_service(const iolink_events_ctx_t* events)
{
    if ((events->count > 0U) || (events->pending_count > 0U)) {
        return true;
    }
    /* 某个槽位可能仍持有延迟的消失或重复冷却，
       即使没有任何事件被置位或排队。 */
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        if (events->pending[i].active) {
            return true;
        }
    }
    return false;
}
#endif

/**
 * @brief 在主循环中服务事件与数据存储状态机。
 *
 * 它们会修改共享的 ISDU/事件状态，因此仅在 ISDU 传输
 * 空闲时运行：这可避免 Event 标志与 DS 状态在
 * ISDU 应答中途发生变化。
 */
static void device_service_events_and_ds(iolink_device_ctx_t* ctx)
{
    if (!iolink_isdu_is_idle(&ctx->dll.main.shared.b_isdu)) {
        return;
    }
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->dll.main.ds.state != IOLINK_DS_STATE_IDLE) {
        iolink_ds_process(&ctx->dll.main.ds);
    }
#endif
#if IOLINK_FEATURE_EVENTS
    if (device_events_need_service(&ctx->dll.main.shared.b_events)) {
        iolink_events_process(&ctx->dll.main.shared.b_events);
    }
#endif
#if IOLINK_FEATURE_DATA_STORAGE && IOLINK_FEATURE_EVENTS
    /* DS_UPLOAD_REQ 是通知。仅在 DS 命令的 ISDU
     * 应答被读取之后（ISDU 空闲）才发布它，这样主站不会在该
     * 应答中看到 Event 标志，也不会在 ISDU 传输
     * 进行中插入诊断读取。 */
    if (ctx->dll.main.ds.upload_event_pending) {
        ctx->dll.main.ds.upload_event_pending = false;
        iolink_diag_raise_code(&ctx->dll.main.shared.b_events, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
    }
#endif
}

/** @brief 向应用报告主站丢失/主站在线的边沿事件。 */
static void device_notify_master_lost(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        return;
    }
    if (dll_state_load(&ctx->dll.main.shared) != IOLINK_DLL_STATE_OPERATE) {
        /* 启动/预操作暂停不是丢失事件，但不得清除 master_lost_last：
         * 主站丢失后离开 OPERATE、再重入稳定 OPERATE 时，仍需补发
         * on_master_online 边沿。 */
        return;
    }
    const bool lost = ctx->dll.main.master_lost;
    if (lost == ctx->master_lost_last) {
        return;
    }
    ctx->master_lost_last = lost;
    if (lost) {
        if (ctx->config->app->on_master_lost != NULL) {
            ctx->config->app->on_master_lost(ctx->config->app->self);
        }
    }
    else if (ctx->config->app->on_master_online != NULL) {
        ctx->config->app->on_master_online(ctx->config->app->self);
    }
}

#if IOLINK_FEATURE_SYSTEM_COMMAND
/** @brief 将延迟的 ISDU 复位请求递交给应用。 */
static void device_dispatch_resets(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        return;
    }
    const iolink_device_app_t* app = ctx->config->app;

    if (ctx->dll.main.shared.b_isdu.reset_pending) {
        ctx->dll.main.shared.b_isdu.reset_pending = false;
        IOLINK_LOG_WARN(&ctx->dll.main.shared.c_log, "device reset requested by master");
        if (app->on_reset != NULL) {
            app->on_reset(app->self, IOLINK_RESET_DEVICE);
        }
    }
    if (ctx->dll.main.shared.b_isdu.app_reset_pending) {
        ctx->dll.main.shared.b_isdu.app_reset_pending = false;
        IOLINK_LOG_WARN(&ctx->dll.main.shared.c_log, "application reset requested by master");
        if (app->on_reset != NULL) {
            app->on_reset(app->self, IOLINK_RESET_APPLICATION);
        }
    }
    if (ctx->dll.main.shared.b_isdu.factory_reset_pending) {
        ctx->dll.main.shared.b_isdu.factory_reset_pending = false;
        IOLINK_LOG_WARN(&ctx->dll.main.shared.c_log, "factory reset requested by master");
        if (app->on_reset != NULL) {
            app->on_reset(app->self, IOLINK_RESET_FACTORY);
        }
    }
    if (ctx->dll.main.shared.b_isdu.back_to_box_pending) {
        ctx->dll.main.shared.b_isdu.back_to_box_pending = false;
        IOLINK_LOG_WARN(&ctx->dll.main.shared.c_log, "back-to-box requested by master");
        if (app->on_reset != NULL) {
            app->on_reset(app->self, IOLINK_RESET_BACK_TO_BOX);
        }
    }
}
#endif /* IOLINK_FEATURE_SYSTEM_COMMAND */

/** @brief 在 OPERATE 状态下运行应用过程数据回调。 */
static void device_run_app_callbacks(iolink_device_ctx_t* ctx)
{
    if ((ctx->config == NULL) ||
        (dll_state_load(&ctx->dll.main.shared) != IOLINK_DLL_STATE_OPERATE)) {
        return;
    }
    if (ctx->config->app->on_pd_output != NULL) {
        ctx->config->app->on_pd_output(ctx->config->app->self, ctx->dll.main.pd_out);
    }
    if (iolink_caps_has(ctx->dll.main.shared.c_caps, IOLINK_CAP_PD_IN_CALLBACK)) {
        /* 填写一个 ISR 未在流式发送的缓冲区，然后发布，使 ISR
         * 永远不会发送撕裂的 PD 输入。回调的返回值即 PD 有效标志。 */
        const uint8_t inactive = device_pd_in_free_index(&ctx->dll.main);
        if (inactive == 0xFFU) {
            ctx->dll.main.pd_in_skips++; /* 每个备用缓冲区都被租用 */
            return;                      /* 保留当前 PD 输入并在下一周期重试 */
        }
        /* 填写空闲缓冲区时 ISR 继续发送已捕获的副本；发布本身只是
         * 一次原子存储，没有临界区。回调长度取自配置的 `pd_in_len`。 */
        uint8_t* pd_in = &ctx->dll.main.shared.m_pd_in[inactive][ctx->dll.main.shared.c_od_width];
        const bool valid = ctx->config->app->on_pd_input(ctx->config->app->self, pd_in);

        dll_pd_publish(&ctx->dll.main.shared, inactive, valid);
    }
}

/** @brief 应用数据 ISR 交接的 PD-out 快照（latest wins）。
 *
 * 帧进入主泵时已在分发中写入 `pd_out`；这里再写一次同代数据是幂等的。被
 * 数据 ISR 完全消费（CONSUME）的帧不进邮箱，只有这条路径能让应用看到
 * 它们携带的 PD-out。快照按代号只在更新时拷贝，因此没有新帧时不动
 * `pd_out`。
 */
static void device_apply_isr_pd_out(iolink_device_ctx_t* ctx)
{
    const uint8_t len = ctx->dll.main.shared.c_pd_out_len_current;
    uint8_t snapshot[IOLINK_PD_OUT_MAX_SIZE];
    for (size_t i = 0U; i < sizeof snapshot; i++) {
        snapshot[i] = 0U;
    }

    if (len == 0U) {
        return;
    }
    const uint8_t taken = dll_pd_out_take(&ctx->dll.main.shared, snapshot, len);
    if (taken == 0U) {
        return;
    }
    (void) memcpy(ctx->dll.main.pd_out, snapshot, taken);
}

/** @brief 按动作处理 DS 上传标志与诊断（复位本身已由调用者完成）。
 *
 * 与复位分开，是因为两件事的失败语义不同：库侧复位失败时参数已经部分改变，
 * 而下面的标志描述的是"参数集是否与主站的备份一致"——它仍然需要按动作更新，
 * 否则主站会拿着一份已被改写的参数集继续认为"已同步"。
 *
 * 每个枚举项都显式列出。新增动作时 `-Wswitch-enum` 会让这里直接编译失败；
 * `default` 只是 gcc `-Wswitch-default` 的形态要求，不承担"兜底处理新动作"。
 */
static void device_apply_reset_action(iolink_dll_main_t* dll, iolink_deferred_action_t action)
{
    switch (action) {
        case IOLINK_DEFERRED_RESET_VALUES:
            return;
        case IOLINK_DEFERRED_RESET_AND_REQUEST_UPLOAD:
#if IOLINK_FEATURE_DATA_STORAGE
            iolink_ds_request_upload(&dll->ds);
#endif
            return;
        case IOLINK_DEFERRED_RESET_FULL:
#if IOLINK_FEATURE_DATA_STORAGE
            iolink_ds_clear_upload(&dll->ds);
#endif
            iolink_dll_reset_diagnostics(dll);
            return;
        case IOLINK_DEFERRED_NONE:
        default:
            return;
    }
}

/** @brief 到达延迟周期后执行登记的复位动作（主泵末尾调用）。
 *
 * 借助 `dll_count_served_cycle()` 推进的计数，与 Back-to-box 走同一个节拍：
 * 请求可能来自 `on_change`，那时 ISDU 应答还在传输途中。 */
static void device_run_deferred(iolink_device_ctx_t* ctx)
{
    iolink_dll_main_t* dll = &ctx->dll.main;

    if (dll->deferred == IOLINK_DEFERRED_NONE) {
        return;
    }
    if (dll->deferred_cycles < IOLINK_DEFERRED_CYCLES) {
        return;
    }
    const iolink_deferred_action_t action = dll->deferred;
    /* 先清标志：复位过程会调用应用 `on_change`，那里可能再次请求复位，
     * 清掉之后新的请求才不会被本次执行吞掉。 */
    dll->deferred = IOLINK_DEFERRED_NONE;
    dll->deferred_cycles = 0U;

    /* 默认值只有一份：DS 引擎的工厂复位同时写回应用默认值并刷新镜像，
     * 因此有 DS 上下文时不再另调 `iolink_od_reset_app()`（否则默认值回调
     * 会被调用两次）。没有 DS 上下文（裁剪构建或独立 OD）时由本层直接走
     * 复位入口。 */
    int rc = 0;
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->config->od == NULL) {
        rc = 0; /* 没有应用表：没有可复位的参量（与拆分前一致） */
    }
    else {
        rc = iolink_ds_factory_reset(&dll->ds);
    }
#else
    {
        const iolink_result_t applied =
            iolink_od_reset_app(ctx->config->od, ctx->config->app->self);
        if (!iolink_result_succeeded(applied)) {
            rc = (applied.code > 0) ? (int) applied.code : -1;
        }
    }
#endif
    if (rc != 0) {
        /* 调用方早已返回，失败只能记录。设备此时处于"部分复位"状态。 */
        IOLINK_LOG_ERROR(&dll->shared.c_log, "deferred reset failed: rc=%d", rc);
    }

    device_apply_reset_action(dll, action);
}

uint32_t iolink_device_process(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 未初始化或上次初始化失败：不让主泵在失效上下文上继续走设备层
         * 路径。返回 FOREVER（与 Timer B 未授权一致），不制造"已完成"假象。 */
        return IOLINK_PUMP_FOREVER;
    }
    if (!device_service_window_ready(ctx)) {
        /* Timer B 未授权：库不知道端口是否把该节拍接到了任务通知，所以不能给
         * 一个具体时间，也不能报积压（会把邮箱当成活导致自旋）。 */
        return IOLINK_PUMP_FOREVER;
    }
    iolink_dll_process(&ctx->dll.main);

    /* 必须在主泵处理完邮箱之后：帧内 PD-out 已经写过一次，这里补上被
     * ISR 消费的帧，latest-wins 顺序因此与线上顺序一致。 */
    device_apply_isr_pd_out(ctx);

    device_service_events_and_ds(ctx);

    device_notify_master_lost(ctx);
#if IOLINK_FEATURE_SYSTEM_COMMAND
    device_dispatch_resets(ctx);
#endif
    device_run_app_callbacks(ctx);

    /* 延迟动作放在最后：此时本轮邮箱已消费、应用回调已跑完，复位不会
     * 与正在处理的那一帧交错。 */
    device_run_deferred(ctx);

    /* 判据与延迟值同源：同一个聚合入口先看"有活"再看"最小截止时间"。
     * 两者分开写会出现"返回非零但实际有活"的睡死缺陷。 */
    return device_pump_spin_guard(ctx, device_pump_delay_ms(ctx));
}

iolink_device_pd_result_t iolink_device_pd_input_update(iolink_device_ctx_t* ctx,
                                                        const uint8_t* data, size_t len, bool valid)
{
    if ((ctx == NULL) || (data == NULL)) {
        return IOLINK_DEVICE_PD_ERR_ARG;
    }
    if (ctx->config == NULL) {
        /* 失败重初始化已撤销配置：不得再触碰旧 PHY 的 c_caps/c_pd_in_len
         * 或发布 PD 到上一次成功 init 留下的缓冲区。 */
        return IOLINK_DEVICE_PD_ERR_ARG;
    }
    /* 回调路径已选中时拒绝轮询调用：两条路径混用会让线上 PD 在
     * 回调输出与调用方数据之间跳变。 */
    if (iolink_caps_has(ctx->dll.main.shared.c_caps, IOLINK_CAP_PD_IN_CALLBACK)) {
        return IOLINK_DEVICE_PD_ERR_MODE;
    }
    /* PD 长度是初始化属性（`iolink_stack_config_t`）：DPP1 0x05/0x06 是只读
     * 通告，任何阶段都不改变。这里只接受与配置一致的载荷长度，避免应答
     * 布局偏离已通告的 IODD/DPP1。 */
    if (len != (size_t) ctx->dll.main.shared.c_pd_in_len) {
        return IOLINK_DEVICE_PD_ERR_LEN;
    }

    /* PD 输入位于应答缓冲区中 OD 头之后；填写一个
     * ISR 未在流式发送的缓冲区，然后发布。没有空闲
     * 缓冲区意味着 ISR 仍占用全部缓冲区：保留当前 PD 输入。 */
    const uint8_t inactive = device_pd_in_free_index(&ctx->dll.main);
    if (inactive == 0xFFU) {
        ctx->dll.main.pd_in_skips++; /* 每个备用缓冲区都被租用：稍后重试 */
        return IOLINK_DEVICE_PD_ERR_BUSY;
    }
    /* ISR 只会捕获已发布的索引，因此既非活动也未被捕获的缓冲区
     * 不会被它读取。填充在发布之前完成，发布是一次原子存储
     * （fence + store），不需要临界区；PD 长度在初始化后不再变化。 */
    (void) memcpy(&ctx->dll.main.shared.m_pd_in[inactive][ctx->dll.main.shared.c_od_width], data,
                  len);
    dll_pd_publish(&ctx->dll.main.shared, inactive, valid);

    return IOLINK_DEVICE_PD_OK;
}

bool iolink_device_process_isr(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 未初始化的上下文没有可服务的设备：不进入 DLL 层。 */
        return false;
    }
    iolink_dll_process_isr(&ctx->dll.main.shared);
    return dll_isr_take_main_work(&ctx->dll.main.shared);
}

bool iolink_device_process_isr_timeout(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 同上：失效上下文上不制造"有主泵工作"的唤醒提示。 */
        return false;
    }
    /* Timer A 是独立中断向量：它置的标志必须在这里取走，不能被下一次数据
     * 中断入口清掉。`iolink_dll_process_isr()` 不会在入口清零工作标志
     * （清零只发生在取走时），因此两条入口互不吞并。 */
    iolink_dll_on_rx_timeout(&ctx->dll.main.shared);
    return dll_isr_take_main_work(&ctx->dll.main.shared);
}

int iolink_device_pd_output_read(const iolink_device_ctx_t* ctx, uint8_t* data, size_t len)
{
    uint8_t read_len;

    if ((ctx == NULL) || (data == NULL)) {
        return -1;
    }
    if (ctx->config == NULL) {
        /* 未初始化/失败重 init：不返回上一次成功 init 留下的旧 PD-out。 */
        return -1;
    }

    /* pd_out 由同一（主）上下文中的帧分发写入，因此在
     * 单调用方约定下无需加锁。 */
    read_len = (len < ctx->dll.main.shared.c_pd_out_len_current)
                   ? (uint8_t) len
                   : ctx->dll.main.shared.c_pd_out_len_current;
    (void) memcpy(data, ctx->dll.main.pd_out, read_len);

    return (int) read_len;
}

#if IOLINK_FEATURE_EVENTS
iolink_events_ctx_t* iolink_device_get_events_ctx(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 未初始化：事件引擎内没有已建立的实例单元引用，返回 NULL 而不是
         * 让调用方拿到上次成功 init 留下的旧视图。 */
        return NULL;
    }
    return &ctx->dll.main.shared.b_events;
}
#endif
#if IOLINK_FEATURE_DATA_STORAGE
iolink_ds_ctx_t* iolink_device_get_ds_ctx(iolink_device_ctx_t* ctx)
{
    if (ctx->config == NULL) {
        /* 同上：不暴露上次成功 init 留下的 DS 镜像与 self_ref。 */
        return NULL;
    }
    return &ctx->dll.main.ds;
}
#endif

int iolink_device_get_od_ctx(const iolink_device_ctx_t* ctx, iolink_od_ctx_t* out)
{
    if (out == NULL) {
        /* 没有可写的视图：无从清零，只能显式失败。 */
        return IOLINK_RESULT_INVALID;
    }
    /* 失败时不留半绑定视图：先清空，再只在成功路径填写。ctx 为 NULL 时
     * 同样要清，否则调用方会拿到上一次 memset 留下的看似有效的对象。 */
    (void) memset(out, 0, sizeof(*out));
    if (ctx == NULL) {
        return IOLINK_RESULT_INVALID;
    }
    if (ctx->config == NULL) {
        /* 未初始化，或上次初始化（含重新初始化）失败：没有可访问的应用表
         * 与实例单元，不能把旧 `ctx->config` 或半初始化配置当成有效设备。 */
        return IOLINK_RESULT_INVALID;
    }
    if (ctx->config->od == NULL) {
        return IOLINK_RESULT_NOT_HANDLED;
    }
    out->app = ctx->config->od;
    out->self_ref = &ctx->config->app->self;
    return 0;
}

iolink_result_t iolink_device_od_read(const iolink_device_ctx_t* ctx, uint16_t index,
                                      uint8_t subindex, uint8_t* out, size_t cap)
{
    iolink_od_ctx_t od;
    od_entry_view_t view;
    const int status = iolink_device_get_od_ctx(ctx, &od);

    if (status == IOLINK_RESULT_INVALID) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    /* `IOLINK_RESULT_NOT_HANDLED` 表示设备没有应用表，而不是没有对象字典：
     * 标准内建对象仍然可读，此时 `od` 已被清零，应用表视为空表。 */
    if (!od_find_view((status == 0) ? od.app : NULL, index, subindex, &view)) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    if (view.app != NULL) {
        return iolink_od_read_value(&od, view.app, subindex, out, cap);
    }

    /* 标准内建对象：方向与子索引检查与值核心同序、同错误码，取值走 ISDU
     * 的同一个 producer，因此两条入口的字节与错误码不会分叉。 */
    if (out == NULL) {
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    /* 检查顺序与 isdu_entry_allowed() 一致（方向先于子索引）：同一请求在
     * 两条入口上得到同一错误码。 */
    if ((od_view_access(&view) & IOLINK_OD_ACCESS_READ) == 0U) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
    }
    if (!od_view_subindex_allowed(&view, subindex)) {
        return iolink_result_error((int16_t) IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    size_t written = 0U;
    const iolink_result_t result =
        isdu_builtin_read(&ctx->dll.main.shared.b_isdu, view.row, subindex, out, cap, &written);
    if (!iolink_result_succeeded(result)) {
        return result;
    }
    if ((size_t) result.len > cap) {
        /* 完整值放不下：显式失败，不静默截断。 */
        return iolink_result_error(IOLINK_RESULT_INVALID);
    }
    return result;
}

iolink_result_t iolink_device_od_write(const iolink_device_ctx_t* ctx, uint16_t index,
                                       uint8_t subindex, const uint8_t* data, size_t len)
{
    iolink_od_ctx_t od;
    const int view = iolink_device_get_od_ctx(ctx, &od);

    if (view != 0) {
        return iolink_result_error((int16_t) ((view == IOLINK_RESULT_NOT_HANDLED)
                                                  ? IOLINK_RESULT_NOT_HANDLED
                                                  : IOLINK_RESULT_INVALID));
    }
    const iolink_od_entry_t* entry = iolink_od_find_app(od.app, index, subindex);

    if (entry == NULL) {
        return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);
    }
    return iolink_od_write_value(&od, entry, subindex, data, len);
}

iolink_caps_t iolink_device_capabilities(const iolink_device_ctx_t* ctx)
{
    return ctx->dll.main.shared.c_caps;
}

bool iolink_device_master_lost(const iolink_device_ctx_t* ctx)
{
    return ctx->dll.main.master_lost;
}

uint32_t iolink_device_service_lag(const iolink_device_ctx_t* ctx)
{
    /* 32 位无符号差值：两边都是自由计数，主泵每轮把 consumed 追到当前值。 */
    return ctx->dll.main.shared.i_isr_cycles_total - ctx->dll.main.isr_cycles_consumed;
}

int iolink_device_request_defaults(iolink_device_ctx_t* ctx, iolink_app_reset_action_t action)
{
    if (ctx == NULL) {
        return -1;
    }
    if (ctx->config == NULL) {
        /* 未初始化的上下文：登记后没有任何东西会执行它，报"已登记"就是撒谎。 */
        return -1;
    }
    if ((action != IOLINK_APP_RESET_VALUES) && (action != IOLINK_APP_RESET_AND_REQUEST_UPLOAD) &&
        (action != IOLINK_APP_RESET_FULL)) {
        /* 枚举外的值：显式失败，不回落到某个默认动作（复位是有副作用的操作，
         * 猜错方向比失败更糟）。 */
        return -1;
    }

    iolink_dll_main_t* dll = &ctx->dll.main;

#if !IOLINK_FEATURE_DATA_STORAGE
    /* 这两个动作的核心是 DS_UPLOAD_FLAG；构建里没有 DS 引擎时它不存在，
     * 不能报"已登记"然后什么都不做。 */
    if (action != IOLINK_APP_RESET_VALUES) {
        return -1;
    }
#endif

    /* 只登记：真正执行要等累计够周期。请求可能来自 `on_change`，那时 ISDU
     * 应答还在传输途中，立刻改写会让主站读到半旧半新的参数集。
     *
     * 重复请求覆盖前一个动作，并**重新计时**：覆盖意味着新的那次请求有它自己的
     * 应答刚刚（或即将）上线，攒不满自己的窗口就会让主站读到新动作的结果。 */
    /* 公共动作与内部动作一一对应。每个枚举项都显式列出，`default` 只是兜底；
     * 新增动作必须同步改这里和 `device_apply_reset_action()`。 */
    iolink_deferred_action_t booked = IOLINK_DEFERRED_NONE;
    switch (action) {
        case IOLINK_APP_RESET_VALUES:
            booked = IOLINK_DEFERRED_RESET_VALUES;
            break;
        case IOLINK_APP_RESET_AND_REQUEST_UPLOAD:
            booked = IOLINK_DEFERRED_RESET_AND_REQUEST_UPLOAD;
            break;
        case IOLINK_APP_RESET_FULL:
            booked = IOLINK_DEFERRED_RESET_FULL;
            break;
        default:
            /* 上面的范围检查已排除；这里保守地不登记。 */
            return -1;
    }
    /* 动作确定后才写：中途返回不会留下"计数清零但没有动作"的残状态。 */
    dll->deferred_cycles = 0U;
    dll->deferred = booked;
    return 0;
}

iolink_dll_state_t iolink_device_get_state(const iolink_device_ctx_t* ctx)
{
    return dll_state_load(&ctx->dll.main.shared);
}

iolink_phy_mode_t iolink_device_get_phy_mode(const iolink_device_ctx_t* ctx)
{
    return iolink_dll_get_phy_mode(&ctx->dll.main);
}

iolink_baudrate_t iolink_device_get_baudrate(const iolink_device_ctx_t* ctx)
{
    (void) ctx;
    return iolink_dll_get_baudrate();
}

void iolink_device_get_dll_stats(const iolink_device_ctx_t* ctx, iolink_dll_stats_t* out_stats)
{
    iolink_dll_get_stats(&ctx->dll.main, out_stats);
}

iolink_m_seq_type_t iolink_device_get_m_seq_type(const iolink_device_ctx_t* ctx)
{
    return (iolink_m_seq_type_t) ctx->dll.main.shared.c_m_seq_type;
}

uint8_t iolink_device_get_pd_in_len(const iolink_device_ctx_t* ctx)
{
    uint8_t pd_in_len = 0U;

    iolink_dll_get_pd_length(&ctx->dll.main, &pd_in_len, NULL);
    return pd_in_len;
}

uint8_t iolink_device_get_pd_out_len(const iolink_device_ctx_t* ctx)
{
    uint8_t pd_out_len = 0U;

    iolink_dll_get_pd_length(&ctx->dll.main, NULL, &pd_out_len);
    return pd_out_len;
}
