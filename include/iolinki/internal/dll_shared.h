/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DLL_SHARED_H
#define IOLINK_DLL_SHARED_H

#include "iolinki/capability.h"
#include "iolinki/dll.h"
#include "iolinki/events.h"
#include "iolinki/isdu.h"
#include "iolinki/types.h"

IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file dll_shared.h
 * @brief DLL 中由主上下文与数据 ISR 共同访问的状态。
 *
 * 这里集中存放两个上下文都会引用的字段（帧环、应答发送快照、
 * 配置镜像、子模块上下文）。主上下文与 ISR 翻译单元都包含此头文件；
 * ISR 独占的字段在 dll_isr.h 中，主上下文独占的字段在 dll_main.h 中。
 */

/**
 * @brief 需要延迟执行的动作（等若干 MasterCycle）。
 *
 * 这类动作都会改写线上可见的状态，而请求可能来自 `on_change` —— 那时 ISDU
 * 应答还在传输途中。等几个周期让主站先拿到应答，再执行动作。
 *
 * @note Back-to-box 不在这个枚举里（它与既有字段绑定），见
 *       `iolink_dll_main_t::deferred` 的说明。
 */
typedef enum
{
    IOLINK_DEFERRED_NONE = 0U,                     /**< 无待执行动作 */
    IOLINK_DEFERRED_RESET_VALUES = 1U,             /**< 复位参数值 */
    IOLINK_DEFERRED_RESET_AND_REQUEST_UPLOAD = 2U, /**< 复位并请求主站备份 */
    IOLINK_DEFERRED_RESET_FULL = 3U                /**< 复位、清标志、复位诊断 */
} iolink_deferred_action_t;

/**
 * @brief 延迟动作要等多少个被服务的 MasterCycle 才执行。
 *
 * 与 Back-to-box 同为 3：主站在拿到应答后至少还能正常完成几个周期，设备不会
 * 在应答还在路上时改变自己报告的内容。
 */
#define IOLINK_DEFERRED_CYCLES 3U

/** @brief 计划槽位的状态切片：ISR 只扫描当前状态的连续切片。 */
typedef enum
{
    IOLINK_PLAN_SLOT_STARTUP = 0,    /**< STARTUP 与 AWAITING_COMM 共用 */
    IOLINK_PLAN_SLOT_PREOPERATE = 1, /**< PREOPERATE */
    IOLINK_PLAN_SLOT_ESTAB_COM = 2,  /**< 与 OPERATE 共用内容（首帧仍交主泵） */
    IOLINK_PLAN_SLOT_OPERATE = 3,    /**< OPERATE */
    IOLINK_PLAN_SLOT_COUNT = 4
} iolink_reply_plan_slot_t;

/**
 * @brief 共享区（主上下文内嵌，ISR 入口只看它）。
 *
 * 数据 ISR 的入口与内部泵只接受本类型，
 * 因此 ISR 翻译单元在编译期看不到 @ref iolink_dll_main_t 的字段。
 */
struct iolink_dll_shared
{
    /* =====================================================================
     * 区域 1：init 只读（c_）
     *
     * 初始化闭合（iolink_dll_init / iolink_device_init /
     * iolink_dll_publish_reply_plans）写入，此后主上下文与数据 ISR 都只读。
     * ===================================================================== */

    iolink_dll_isr_t* c_isr; /**< 组装箱绑定：ISR 独占状态（不透明指针，主上下文无法解引用） */

    const iolink_phy_api_t* c_phy; /**< 已绑定的 PHY API 实现 */

    /* 实例能力位。iolink_caps_resolve() 在 init 时一次性解析；
     * 主上下文与 ISR 都只读它（位掩码是自然对齐的单字加载）。 */
    iolink_caps_t c_caps;

    /* 应用时钟，来自 iolink_device_app_t::time_us。DLL 与
     * 事件引擎的每个时间戳都使用它。数据 ISR 会读取它，因此
     * 该回调必须是单调的且 ISR 安全的。未绑定时钟的裸 DLL
     * 上下文读取到的时间为 0。 */
    iolink_clock_t c_clock;

    uint8_t c_m_seq_type; /**< 支持的 M 序列类型 */

    uint8_t c_pd_in_len; /**< 输入过程数据长度（初始化时固定） */

    uint8_t c_od_width; /**< OPERATE 的 OD 宽度 m（Table A.10）。某帧
                           是否携带 OD 由每帧的 MC R/W 位决定
                           （Figure A.14）：WRITE 请求在 PD-out 之后
                           携带 OD，READ 应答在 PD-in 之前携带 OD，
                           反方向则不携带。 */

    uint8_t c_pd_out_len_current; /**< 初始化时固定的 PD_Out 长度 */

    uint32_t c_min_cycle_time_app_us; /**< 周期时间的应用层下限 */

    uint16_t c_idle_timeout_ms; /**< 空闲链路诊断窗口（ms）；0 = 关闭（默认）。
                                     每周期重装，因此开启即常驻周期唤醒。 */

    uint16_t c_fault_poll_ms; /**< PHY 故障位轮询上限间隔（ms）；0 = 只在主泵已运行时
                                   采样（默认）。 */

    /**
     * @name 应答计划表（初始化时单次写入 / ISR 只读）
     *
     * 计划内容是 {M-sequence 类型, OD 宽度, 能力位} 的纯函数，三项都只在
     * 初始化期间定义。`c_reply_plans_ready` 由 `iolink_dll_publish_reply_plans()`
     * 在整张表写完后置 1、写入前清 0：ISR 入口只在它为 1 时进入传输泵，
     * 初始化窗口内到达的帧因此完全不被处理。该标志只保护入口，重建仍要求
     * 数据 ISR 静止（初始化或重新初始化）：没有运行期并发协议，查表也就不
     * 需要序号校验。
     * @{
     */
    volatile IOLINK_ATOMIC_UINT_T c_reply_plans_ready;         /**< 计划表已完整发布 */
    uint8_t c_reply_plan_off[IOLINK_PLAN_SLOT_COUNT];          /**< 每状态切片起点 */
    uint8_t c_reply_plan_cnt[IOLINK_PLAN_SLOT_COUNT];          /**< 每状态切片长度 */
    iolink_reply_plan_t c_reply_plan[IOLINK_REPLY_PLAN_SLOTS]; /**< 计划槽位 */
    /** @} */

    iolink_log_sink_t c_log; /**< 日志汇点（默认静默；设备层绑定） */

    /* =====================================================================
     * 区域 2：main -> ISR（m_）
     *
     * 主上下文写、数据 ISR 读。ISR 不得回写这些字段；需要回执时使用
     * 区域 3 的一次性标志。例外见 tools/shared_fields.csv：ISR 自用的
     * 应答槽 2 与捕获的 PD-in 槽是由指针传入后写入的，静态门禁看不到。
     * ===================================================================== */

    /** @brief 主泵已应用的 ISDU 写序号（与 `i_isr_isdu_write_gen` 配对）。 */
    volatile uint32_t m_isdu_write_gen_applied;

    /* ISR ISDU 读取视图。主泵将 {length, busy, buffer} 作为一个
     * 原子字发布，使 ISR 绝不会观察到半更新的元组；ISR 拥有
     * FlowCTRL 段索引，并在 START 处采纳新的字。 */
    volatile IOLINK_ATOMIC_UINT_T m_isr_isdu_pub; /**< len | busy<<8 | sel<<9 | gen<<10 */

    /* 应答发送，每次数据请求喂送一个字节。主泵
     * 在槽位 0/1 之间交替，使在途的 TX-FRAME DMA 缓冲区在
     * 准备下一个应答期间保持稳定；槽位 2 保留给
     * 数据 ISR 自行生成的应答，因此两个上下文之间不共享
     * 槽位计数器（PHY 会对传输进行串行化）。 */
    uint8_t m_isr_tx_payload[IOLINK_TX_SLOTS][IOLINK_M_SEQ_MAX_LEN];

    /* 主上下文独占的暂存元数据：主泵在 b_isr_tx_pending 发布之前写好，
     * 数据 ISR 只在取走暂存时一次性读入自己独占的流式状态
     * （iolink_dll_isr_t::tx_stream_len / tx_stream_has_cks）。 */
    volatile uint8_t m_isr_tx_pending_slot; /**< 暂存的主上下文应答所在槽位 */

    volatile uint8_t m_stage_len; /**< 暂存载荷字节数 */

    volatile uint8_t m_stage_has_cks; /**< 1 = 发送时追加计算出的 CKS */

    /* 过程数据缓冲区。PD-in 缓冲区同时用作应答发送缓冲区：
     * 布局为 [OD][PD-in][CKS]。主上下文填充一个既非活动
     * 也未被 ISR 持有的缓冲区，然后发布 `m_pd_pub`；ISR 在应答
     * 开始时捕获同一代的 active 与 valid 并流式发送（零拷贝）。缓冲区数量
     * 取决于 TX 模式（见 IOLINK_PD_IN_BUFFERS）：若无空闲缓冲区，
     * 主上下文保留当前 PD-in 并在下一个周期重试。 */
    uint8_t m_pd_in[IOLINK_PD_IN_BUFFERS][IOLINK_PD_REPLY_MAX]; /**< [OD][PD-in][CKS] 应答缓冲区 */

    volatile IOLINK_ATOMIC_UINT_T m_pd_pub; /**< PD-in 发布字 `{active, valid, gen}`
                                              （主上下文单写） */

    /**
     * @brief 主泵已应用的 PD-out 快照代号（主泵单写）。
     *
     * 与本区其它字段方向相反：ISR 不读它，它只记录主泵处理到哪一代
     * @ref iolink_dll_shared_t::i_isr_pd_out_pub ，使
     * @c dll_pd_out_take 只在出现新快照时拷贝。归在主泵写的区域，是因为
     * "谁写"决定并发规则，而写者只有主泵。
     */
    volatile IOLINK_ATOMIC_UINT_T m_pd_out_gen_applied;

    uint8_t m_master_cycle_time; /**< DPP1 0x01，由主站写入的周期时间字节
                                    （Table B.1/B.3）；0 = 尚未写入 */

    /* =====================================================================
     * 区域 3：ISR -> main（i_）
     *
     * 数据 ISR 写、主上下文读。主上下文只允许写字面量 0 作为消费/清除；
     * 其余写操作属于 ISR。
     * ===================================================================== */

    /**
     * @brief ISDU 写失效序号（ISR 单写、自由计数）。
     *
     * ISR 每接受一个有效的写 START/ABORT 就自增一次（先发布写入口相位，
     * 再发布本序号）。主泵在把该写应用或中止、并发布新读视图之后，把
     * `m_isdu_write_gen_applied` 追到同一个值。两者不等期间 ISR 读路径一律
     * 回 0x00，"写后立刻读"因此不会读到旧应答；主站最多多看到一次
     * "无服务"。序号宽度必须容纳主泵可能错过的全部写实例，不能用 8 位。
     */
    volatile IOLINK_ATOMIC_UINT_T i_isr_isdu_write_gen;

    volatile uint8_t i_isr_master_activity; /**< ISR 观察到帧结束；由主上下文清除 */

    /**
     * @brief ISR 完全消费（CONSUME 计划）的帧结束时间戳（ISR -> 主泵）。
     *
     * 这类帧不进邮箱，主泵因此看不到它们；但 T_CYCLE/T_REN 记账与
     * `last_response_us` 仍须覆盖每一个 MasterCycle。ISR 先写
     * `i_isr_consumed_us`（32 位微秒，单字对齐存储），穿过 `IOLINK_FENCE()`
     * 后再自增 `i_isr_consumed_seq` 作为发布（release）边沿。主泵按
     * seq -> `IOLINK_FENCE()` -> us -> `IOLINK_FENCE()` -> seq 的顺序做双读
     * 校验（acquire），两次 seq 相同才采纳该时间戳，并在
     * `iolink_dll_main_t::isr_consumed_seq_seen` 记录已消费的序号。
     *
     * 原子性：release/acquire 保证读到新序号的主泵一定读到对应的新时间戳，
     * `IOLINK_CONCURRENCY=SMP` 下（两个内核或两个线程）因此不再依赖"写者
     * 在中断返回后对读者可见"这一单核假设。双读的作用是检测"读取期间 ISR
     * 又交接了一帧"（seq 变化即重试）。8 位序号是自由计数、永不清零；主泵
     * 两次运行之间恰好消费 256 帧时会漏掉一次更新，只影响一次 T_CYCLE 检查。
     */
    volatile uint32_t i_isr_consumed_us; /**< ISR 消费帧的时间戳低 32 位 */

    volatile uint8_t i_isr_consumed_seq; /**< 消费帧发布序号（自由计数） */

    /* 一次性握手标志，由任一上下文置位、由主泵消费；
     * 64 位截止时间始终由主上下文拥有。每个标志由任一上下文置 1，
     * 且只能由主泵清 0；与消费竞争的一次置位是幂等的
     * （请求在本次或下一次处理中被应用）。
     * 诊断来源的 ISR 脉冲位于 iolink_conditions_t::isr_pulse。 */
    volatile uint8_t i_isr_dsio_clear; /**< ISR 已处理启动探测：清除 T_DSIO */

    volatile uint8_t i_isr_fallback_pending; /**< ISR 已接受 FALLBACK：由主上下文启动 T_FBD */

    /**
     * @brief ISR 已完全服务一个 MasterCycle（ISR -> 主泵，一次性）。
     *
     * CONSUME 帧不进邮箱，主泵看不到它们；但 10.7.5 的 Back-to-box 判定
     * 必须覆盖每一个服务过的周期。`back_to_box_cycles` 归主上下文独占，
     * ISR 不对它做读改写，只置本标志。主泵在
     * `dll_apply_isr_deadline_requests()` 中消费：标志为 1 时清 0，并在
     * `back_to_box_pending` 为真时推进一次。一个主泵周期因此最多推进一次
     * （ISR 在此期间消费多帧时计数偏保守：只会晚停，绝不早停）。
     */
    volatile uint8_t i_isr_cycle_served;

    /**
     * @brief ISR 累计服务的 MasterCycle 数（自由计数，ISR 单写、永不清零）。
     *
     * `i_isr_cycle_served` 是一次性标志：ISR 在主泵两次进入之间服务多个周期时，
     * 主泵只能看到一次推进。这是设计上的保守（Back-to-box 只会晚停），但也让
     * "主泵被饿住了多久"不可观测。本计数只增不减，主泵用无符号差值与自己的
     * 已消费值比较，得到 `iolink_device_service_lag()`。
     *
     * 判定点与 `i_isr_cycle_served` **完全相同**（CONSUME 计划命中、非
     * ESTAB_COM）：DEFER 交主泵、计划命中但执行失败、ESTAB_COM 首帧都不计入。
     * 因此它是"ISR 独立服务完成"的周期数，而不是"线上发生过的全部周期数"
     * ——后者主泵自己能数。
     *
     * 宽度必须容纳主泵可能错过的全部周期数：32 位在 0.4 ms 周期下约 19 天回绕，
     * 而主泵只要运行一次就会把差值拉回 0，因此回绕只影响"连续 19 天没运行"
     * 的退化场景。
     */
    volatile uint32_t i_isr_cycles_total;

    /**
     * @brief 重启请求（双向一次性）。
     *
     * ISR 侧在 `dll_set_state_shared()` 提交 STARTUP 后置 1；主泵侧在"旧邮箱帧
     * 的状态写入被序号检查拒绝"时补登记（`dll_sm_operate_page_read()`），
     * 保住复位请求的非状态语义。主泵在 `dll_process_body()` 消费并清 0。
     */
    volatile uint8_t b_isdu_restart_pending;

    /**
     * @brief ISR 已完成一次进入 STARTUP 的迁移（一次性指示）。
     *
     * Table 45 T11/T12 要求 DL_Mode.ind(STARTUP) 到达状态机。数据 ISR 在
     * `dll_set_state_shared()` 成功提交 STARTUP 后置 1；主泵在
     * `iolink_dll_flush_state_callbacks()` 中先交付 STARTUP、再交付当前状态，
     * 然后清 0。与其它 ISR -> main 的一次性标志相同：ISR 只置位，主泵只清 0；
     * 清除前再次置位是幂等的（本轮的 STARTUP 指示已经交付）。
     */
    volatile uint8_t i_isr_startup_pending;

    /**
     * @brief ISR 收到的 0x97 DeviceStartup 待处理计数（ISR -> 主泵）。
     *
     * ISR 每收到一次 DeviceStartup 就自增一次，主泵在临界区内取走并清零，
     * 因此同一轮内到达的多个 0x97 不会被合并成一个通知。计数为零表示没有
     * 待处理请求。
     */
    volatile uint16_t i_isr_device_startup_requested;

    /**
     * @brief ISDU 读传输层复位请求（ISR -> 主泵，一次性）。
     *
     * ISR 在 ISDU 读的 FlowCTRL 为 IDLE/IDLE2/ABORT（0x11..0x1F）时仍回
     * 0x00（无服务），并置 1 请求主泵复位读传输层。Type-0 下这类读由
     * CONSUME 计划完全消费，主泵看不到该帧，复位只能经此标志传达。
     * 与 i_isr_dsio_clear 相同的一次性握手：ISR 置位幂等，只有主泵清 0。
     */
    volatile uint8_t i_isr_isdu_read_reset;

    volatile uint8_t i_in_isr; /**< ISR 正在运行泵 */

    iolink_ring_t i_isr_frame_ring; /**< 帧邮箱（ISR -> 主上下文） */

    uint32_t i_isr_mailbox_drops; /**< 因邮箱已满而丢弃的帧 */

    uint32_t i_isr_plan_misses; /**< ISR 未命中应答计划而丢弃的合法帧 */

    uint32_t i_isr_eager_rejects; /**< ISR 早期拒绝的帧（校验失败的 ISDU 写，以及带
                                     TX 能力的 PHY 上非 Type-0 形状的校验失败帧）；
                                     主上下文只经 iolink_dll_get_stats() 读取 */

    uint32_t i_isr_frames_consumed; /**< 由 ISR 完全处理、不再进入邮箱的帧
                                      （含按规范有意不应答的转换/复位帧） */

    uint32_t i_isr_frames_handoff; /**< 成功投递邮箱交给主泵的帧 */

    /**
     * @brief 长度门整帧丢弃的次数（RX FRAME 的请求长度门 + RX BYTE 的截断帧）。
     *
     * 与 @ref i_isr_len_gate_last 一起回答"这一帧是不是因为长度不对被丢"：
     * `framing_errors` 还会被 CRC/类型错误与启动期拒绝抬高，只有这里能
     * 区分"整帧长度不合配置"。主上下文只经 `iolink_dll_get_stats()` 读取。
     */
    uint32_t i_isr_len_gate_rejects;

    /** @brief 最近一次长度门拒绝的 `{len, expected}` 打包样本（ISR 写、主泵读）。 */
    uint32_t i_isr_len_gate_last;

    /**
     * @name PD-out latest-wins 快照（ISR 写、主泵读）
     *
     * 数据 ISR 对每个携带 PD-out 的合法非 Type-0 帧更新本快照，因此被 ISR
     * 完全消费（CONSUME）的帧也不会让主站写下的 PD-out 丢失。ISR 总是覆盖
     * 当前未被发布的那一槽，然后一次原子存储发布 `{slot, gen}`；主泵经
     * @c dll_pd_out_take 取走最新一代并写入主上下文的 `pd_out`。双缓冲
     * 意味着 ISR 从不需要等待主泵：尚未取走的旧快照被下一帧直接覆盖
     * （latest wins）。
     *
     * 纯 DLL 用户（不经 device 层）没有消费方：快照会一直滚动，应用必须
     * 自己调用 @c dll_pd_out_take ，否则 `pd_out` 只在帧进入主泵的路径上更新。
     * @{
     */
    uint8_t i_isr_pd_out[2][IOLINK_PD_OUT_MAX_SIZE]; /**< 两份 PD-out 快照 */
    volatile IOLINK_ATOMIC_UINT_T i_isr_pd_out_pub;  /**< `slot[0] | gen[15:8]` */
    /** @} */

    /**
     * @brief ISDU 写请求因 FlowCTRL 缺口被中止的次数（Table 54 `ISDUError`/T15）。
     *
     * 主站跳过了一段（例如主站 DL 停摆后继续发下一段）时加一：本次 ISDU
     * 事务因此作废，主站读到的（或读不到的）应答不会详细说明原因，本计数
     * 是唯一能区分"偶发丢段"与"链路/主站问题"的观察点。
     */
    uint32_t i_isdu_flowctrl_aborts;

#if IOLINK_STATS_MODE == IOLINK_STATS_SPLIT
    /* SPLIT 专用：ISR 自增、主泵读取/清零，因此按 b_ 归类。 */
    iolink_dll_isr_stats_t b_isr_stat;
#endif

    /* =====================================================================
     * 区域 4：双上下文（b_）
     *
     * 两个上下文都读、都写；写操作必须是单字存储或由文档化的临界区/序号
     * 协议保护。
     * ===================================================================== */

    volatile iolink_dll_state_t b_state; /**< 当前 DLL 状态 */

    /**
     * @brief 状态迁移序号（自由计数，两个上下文都在临界区内更新）。
     *
     * 每次 `b_state` 实际变化时与它一起自增；帧邮箱记录携带入队时的快照，
     * 主泵据此判断该帧的状态副作用是否已经被更新的迁移取代。比较、写入与
     * 自增必须在同一个临界区内完成（见 @c dll_state_commit ）。
     */
    volatile uint16_t b_state_seq;

    volatile uint32_t b_last_activity_ms; /**< 最后收到字节的时间戳 */

    volatile uint32_t b_last_byte_us; /**< 最后字节时间戳的低 32 位；两个
                                         上下文都以抗回绕的无符号差值
                                         比较它（t_byte 至多为毫秒级） */

    volatile uint8_t b_isr_tx_idx; /**< 下一个字节索引（ISR 流式状态） */

    volatile uint8_t b_isr_tx_active; /**< 排空期间为 1（ISR 流式状态） */

    volatile uint8_t b_isr_tx_pending; /**< 1 = 主上下文处理器暂存了
                                          一个原样应答；
                                          ISR 必须发送它 */

    volatile uint8_t b_isr_tx_dropped; /**< 因仅 ISR 的 PHY 缺少
                                          request_service()，或暂存与在途
                                          应答冲突而丢弃的应答 */

    volatile IOLINK_ATOMIC_UINT_T
        b_pd_valid_cmd; /**< PD 有效位命令字
                          `{value, base_gen, valid}`（ISR 写；主上下文仅在初始化时清 0） */

    volatile uint8_t b_pd_in_captured; /**< ISR 正在流式发送的缓冲区（0xFF = 无）；
                                          TX BYTE 帧末释放，TX FRAME 由 ISR 在下次
                                          进入时按 tx_busy() 释放；SIO 切换时主
                                          上下文在临界区内清 0xFF */

    volatile uint8_t b_fallback_count; /**< 连续 CRC 错误计数（诊断脉冲节流） */

    volatile uint8_t b_fallback_clear_request; /**< 已应用非 FALLBACK 命令：清除 T_FBD */

    iolink_isdu_ctx_t b_isdu; /**< ISDU 服务引擎 */

    uint32_t b_framing_errors; /**< 累计成帧错误数（ISR 在 SHARED 统计模式下直接自增） */

    uint32_t b_timeout_errors; /**< 累计 t_A 超时数（ISR 在 SHARED 统计模式下直接自增） */

    /* 子模块 */
#if IOLINK_FEATURE_EVENTS
    iolink_events_ctx_t b_events; /**< 诊断事件引擎 */
#endif
};

/**
 * @brief 原子读取当前 DLL 状态（单字节对齐访问）。
 *
 * `b_state` 是自然对齐的单字节枚举，读写本身不会撕裂；所有**迁移**仍必须
 * 通过 @c dll_state_commit 在临界区内完成“比较 → 写入 → 序号自增”。
 */
static inline iolink_dll_state_t dll_state_load(const iolink_dll_shared_t* shared)
{
    return (iolink_dll_state_t) shared->b_state;
}

/**
 * @brief 在临界区内读取状态迁移序号。
 *
 * 序号与 `b_state` 在同一个临界区内更新。SMP 下，ISR 入队快照与主泵的
 * "旧帧是否被取代"判断都必须成对读取该序号，否则两边可能看到互相矛盾的
 * 迁移顺序。读取只有一次 16 位加载，短且不调用任何回调。
 */
static inline uint16_t dll_state_seq_load(const iolink_dll_shared_t* shared)
{
    uint16_t sequence;

    const iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
    /* 获取屏障：读到新序号即保证读到该代提交的 `b_state`。 */
    IOLINK_FENCE();
    sequence = shared->b_state_seq;
    IOLINK_CRITICAL_EXIT(crit);
    return sequence;
}

/**
 * @brief 在临界区内提交一次状态迁移。
 *
 * 比较 `b_state`、写入新值并自增 @ref iolink_dll_shared_t::b_state_seq 是
 * 一个不可分割的操作：数据 ISR 与主泵都通过本函数迁移，因此帧邮箱里的
 * 序号快照能可靠地判断“该帧是否已被更新的迁移取代”。
 *
 * @param shared   共享区
 * @param new_state 目标状态
 * @param[out] old_state 迁移前的状态（可为 NULL）
 * @param[out] new_seq 迁移后的序号（可为 NULL）
 * @return 状态确实改变时返回 true
 */
static inline bool dll_state_commit(iolink_dll_shared_t* shared, iolink_dll_state_t new_state,
                                    iolink_dll_state_t* IOLINK_NULLABLE old_state,
                                    uint16_t* IOLINK_NULLABLE new_seq)
{
    iolink_dll_state_t previous;
    bool changed = false;
    uint16_t sequence;

    const iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
    previous = (iolink_dll_state_t) shared->b_state;
    if (previous != new_state) {
        shared->b_state = new_state;
        shared->b_state_seq = (uint16_t) (shared->b_state_seq + 1U);
        changed = true;
    }
    /* SMP：临界区只排除中断/自旋锁范围内的读者；另一核的 ISR 入队路径读到的
     * 状态与序号必须是同一代。释放屏障把上面的两次写入排在序号读者之前，
     * 获取屏障（dll_state_seq_load）负责另一半。 */
    IOLINK_FENCE();
    sequence = shared->b_state_seq;
    IOLINK_CRITICAL_EXIT(crit);
    if (old_state != NULL) {
        *old_state = previous;
    }
    if (new_seq != NULL) {
        *new_seq = sequence;
    }
    return changed;
}

/**
 * @brief 仅当状态序号仍是 @p expected_seq 时提交一次迁移。
 *
 * 把"序号检查"与"比较/写入/自增"放进同一个临界区，使消费邮箱帧的主泵不会
 * 在检查之后、写入之前被 ISR 的新迁移抢先。序号不符时返回 false 且不改状态
 * （旧帧的状态写入被丢弃），序号相符但状态相同时也返回 false（无事可做）。
 *
 * @param shared       共享区
 * @param expected_seq 主泵为当前帧记录的序号快照
 * @param new_state    目标状态
 * @param[out] old_state 迁移前的状态（可为 NULL）
 * @param[out] new_seq 临界区内的当前序号（可为 NULL）
 * @return 状态确实改变时返回 true
 */
static inline bool dll_state_commit_if_seq(iolink_dll_shared_t* shared, uint16_t expected_seq,
                                           iolink_dll_state_t new_state,
                                           iolink_dll_state_t* IOLINK_NULLABLE old_state,
                                           uint16_t* IOLINK_NULLABLE new_seq)
{
    iolink_dll_state_t previous;
    bool changed = false;
    uint16_t sequence;

    const iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
    previous = (iolink_dll_state_t) shared->b_state;
    sequence = shared->b_state_seq;
    if (sequence == expected_seq) {
        if (previous != new_state) {
            shared->b_state = new_state;
            shared->b_state_seq = (uint16_t) (shared->b_state_seq + 1U);
            IOLINK_FENCE();
            sequence = shared->b_state_seq;
            changed = true;
        }
    }
    IOLINK_CRITICAL_EXIT(crit);
    if (old_state != NULL) {
        *old_state = previous;
    }
    if (new_seq != NULL) {
        *new_seq = sequence;
    }
    return changed;
}

/**
 * @name PD-in 发布字
 *
 * 主上下文是 @ref iolink_dll_shared_t::m_pd_pub 的唯一写者：填完应答缓冲区后
 * 一次原子存储发布 `{active, valid, gen}`（release 屏障在 `iolink_atomic_store()`
 * 内）。数据 ISR 只做一次加载，因此它捕获的 active 与随后上报的 valid 取自
 * 同一代；每次发布把 `gen` 前进一格。
 *
 * 位布局：`active[7:0] | valid[8] | gen[23:16]`。
 * @{
 */
#define IOLINK_PD_PUB_ACTIVE(word) ((uint8_t) ((word) & 0xFFU))
#define IOLINK_PD_PUB_VALID(word) ((uint8_t) (((word) >> 8) & 0x01U))
#define IOLINK_PD_PUB_GEN(word) ((uint8_t) (((word) >> 16) & 0xFFU))
#define IOLINK_PD_PUB_WORD(active, valid, gen)           \
    ((IOLINK_ATOMIC_UINT_T) (uint8_t) (active) |         \
     ((IOLINK_ATOMIC_UINT_T) ((valid) ? 1U : 0U) << 8) | \
     ((IOLINK_ATOMIC_UINT_T) (uint8_t) (gen) << 16))
/** @} */

/**
 * @name PD 有效位命令字
 *
 * 数据 ISR 是 @ref iolink_dll_shared_t::b_pd_valid_cmd 的唯一写者：执行
 * 0x98 `PROCESS_DATA_OPERATE` / 0x99 `DEVICE_OPERATE` 时记录命令值与当时
 * @ref iolink_dll_shared_t::m_pd_pub 的 `gen`。读侧只在 `base_gen` 仍等于当前
 * gen 时采用命令值，因此该覆盖只影响命令所在的那一代：主上下文下一次发布
 * 即恢复应用给出的有效位。失效的命令由 ISR 自己撤回（见 dll_isr.c）。
 *
 * 位布局：`value[0] | base_gen[15:8] | valid[16]`。
 * @{
 */
#define IOLINK_PD_CMD_VALUE(word) ((uint8_t) ((word) & 0x01U))
#define IOLINK_PD_CMD_BASE_GEN(word) ((uint8_t) (((word) >> 8) & 0xFFU))
#define IOLINK_PD_CMD_VALID(word) ((uint8_t) (((word) >> 16) & 0x01U))
#define IOLINK_PD_CMD_WORD(value, base_gen)       \
    ((IOLINK_ATOMIC_UINT_T) ((value) ? 1U : 0U) | \
     ((IOLINK_ATOMIC_UINT_T) (uint8_t) (base_gen) << 8) | ((IOLINK_ATOMIC_UINT_T) 1U << 16))
/** @} */

/** @brief 读取当前一代的 PD-in 发布字（active 与 valid 同代）。 */
static inline IOLINK_ATOMIC_UINT_T dll_pd_pub_load(const iolink_dll_shared_t* shared)
{
    return iolink_atomic_load(&shared->m_pd_pub);
}

/**
 * @brief @p pub 这一代的有效位：命令字覆盖它记录的那一代，其余情况取应用值。
 *
 * 两个字段各自单写者，因此读侧不需要 RMW：先加载发布字、再加载命令字，
 * 命令字只有在代号仍然对得上时才生效。
 */
static inline bool dll_pd_valid_at(const iolink_dll_shared_t* shared, IOLINK_ATOMIC_UINT_T pub)
{
    const IOLINK_ATOMIC_UINT_T cmd = iolink_atomic_load(&shared->b_pd_valid_cmd);
    if ((IOLINK_PD_CMD_VALID(cmd) != 0U) &&
        (IOLINK_PD_CMD_BASE_GEN(cmd) == IOLINK_PD_PUB_GEN(pub))) {
        return IOLINK_PD_CMD_VALUE(cmd) != 0U;
    }
    return IOLINK_PD_PUB_VALID(pub) != 0U;
}

/**
 * @brief 发布一次 PD-in（主上下文单写），`gen` 自动前进一格。
 *
 * 调用方必须在应答缓冲区填完之后调用；屏障由 `iolink_atomic_store()` 提供。
 */
static inline void dll_pd_publish(iolink_dll_shared_t* shared, uint8_t active, bool valid)
{
    const uint8_t gen = (uint8_t) (IOLINK_PD_PUB_GEN(shared->m_pd_pub) + 1U);
    iolink_atomic_store(&shared->m_pd_pub, IOLINK_PD_PUB_WORD(active, valid, gen));
}

/**
 * @name PD-out 快照发布字
 *
 * `slot[0] | gen[15:8]`。`gen == 0` 表示还没有人发布过快照。数据 ISR 是
 * @ref iolink_dll_shared_t::i_isr_pd_out_pub 的唯一写者；主泵只读它。
 * @{
 */
#define IOLINK_PD_OUT_PUB_SLOT(word) ((uint8_t) ((word) & 0x01U))
#define IOLINK_PD_OUT_PUB_GEN(word) ((uint8_t) (((word) >> 8) & 0xFFU))
#define IOLINK_PD_OUT_PUB_WORD(slot, gen)                \
    ((IOLINK_ATOMIC_UINT_T) (uint8_t) ((slot) & 0x01U) | \
     ((IOLINK_ATOMIC_UINT_T) (uint8_t) (gen) << 8))
/** @} */

/**
 * @brief 发布一份 PD-out 快照（数据 ISR 单写）。
 *
 * ISR 覆盖当前未被发布的槽位，再以一次原子存储发布 `{slot, gen}`：屏障
 * 由 `iolink_atomic_store()` 提供，读到新代号的读者一定读到对应的字节。
 * 未被主泵取走的旧快照因此被下一帧直接覆盖（latest wins）。
 */
static inline void dll_pd_out_publish(iolink_dll_shared_t* shared, const uint8_t* data, uint8_t len)
{
    const IOLINK_ATOMIC_UINT_T pub = iolink_atomic_load(&shared->i_isr_pd_out_pub);
    const uint8_t slot = (uint8_t) ((IOLINK_PD_OUT_PUB_SLOT(pub) ^ 1U) & 0x01U);
    uint8_t* dst = shared->i_isr_pd_out[slot];

    if (len > (uint8_t) IOLINK_PD_OUT_MAX_SIZE) {
        len = (uint8_t) IOLINK_PD_OUT_MAX_SIZE;
    }
    for (uint8_t i = 0U; i < len; i++) {
        dst[i] = data[i];
    }
    iolink_atomic_store(&shared->i_isr_pd_out_pub,
                        IOLINK_PD_OUT_PUB_WORD(slot, (uint8_t) (IOLINK_PD_OUT_PUB_GEN(pub) + 1U)));
}

/**
 * @brief 取走最新的 PD-out 快照（主上下文调用）。
 *
 * 只拷贝比上次应用更新的那一代，因此同一快照不会被重复应用；代号相同
 * 表示没有新帧，返回 0 且 @p out 不变。成功时只拷贝 @p len 个字节并返回
 * 实际拷贝长度（即 @p len），因此允许调用方只取前几个字节。
 *
 * 拷贝不需要临界区：写者只会写"当前未被发布"的槽位，所以只要拷贝前后
 * 的发布字不变，被拷贝的槽位在整段拷贝期间都不是写者的目标；发布字变了
 * 就重试一次（第二次仍不稳定则放弃，下一轮再取）。8 位代号是自由计数，
 * 主泵每轮都调用，回绕需要连续 256 帧不被消费才会漏掉一代。
 */
static inline uint8_t dll_pd_out_take(iolink_dll_shared_t* shared, uint8_t* out, uint8_t len)
{
    if (len > (uint8_t) IOLINK_PD_OUT_MAX_SIZE) {
        len = (uint8_t) IOLINK_PD_OUT_MAX_SIZE;
    }
    if (len == 0U) {
        return 0U;
    }
    for (uint8_t attempt = 0U; attempt < 2U; attempt++) {
        const IOLINK_ATOMIC_UINT_T pub = iolink_atomic_load(&shared->i_isr_pd_out_pub);
        const uint8_t gen = IOLINK_PD_OUT_PUB_GEN(pub);
        if (gen == (uint8_t) shared->m_pd_out_gen_applied) {
            return 0U; /* 没有新一代 */
        }
        const uint8_t* src = shared->i_isr_pd_out[IOLINK_PD_OUT_PUB_SLOT(pub)];
        for (uint8_t i = 0U; i < len; i++) {
            out[i] = src[i];
        }
        if (iolink_atomic_load(&shared->i_isr_pd_out_pub) == pub) {
            shared->m_pd_out_gen_applied = gen;
            return len;
        }
    }
    return 0U;
}

/**
 * @brief PHY 传输能力辅助函数。
 *
 * 本库只有一条传输路径（ISR 分发泵）。PHY 的实际能力在 init 时由
 * `iolink_caps_resolve()` 解析成 `ctx->c_caps`（见 capability.h），这里
 * 只做薄委托：能力判定点唯一，且本文件不再出现 vtable 形状相关的
 * `#if`。
 */
/**
 * @brief PHY 回调的应用实例实参：唯一权威单元的解引用。
 *
 * PHY vtable 不自带 `self`，每个回调的第一个参数就是应用实例。初始化之后
 * 该值只来自 `c_clock.self_ref` 指向的那一个单元，因此主泵与数据 ISR 看到
 * 同一个指针，不再有第二份可漂移的副本；也不调用时钟、不做任何缓存。
 *
 * 绑定缺失在 `iolink_dll_init()` 已被拒绝，`*self_ref == NULL` 是声明允许
 * 的"无实例"值，原样返回（回调按自己的契约处理 NULL）。因此这里只判 shared
 * 本身；self_ref 缺失在 init 边界已被拒绝，不在每个内联点重复判定。
 */
static inline iolink_app_t* IOLINK_NULLABLE dll_app_self(const iolink_dll_shared_t* shared)
{
    if (shared == NULL) {
        return NULL;
    }
    return *shared->c_clock.self_ref;
}

static inline bool dll_phy_has_rx(const iolink_dll_shared_t* ctx)
{
    return (ctx != NULL) && iolink_caps_has(ctx->c_caps, IOLINK_CAP_RX);
}

static inline bool dll_phy_has_tx(const iolink_dll_shared_t* ctx)
{
    return (ctx != NULL) && iolink_caps_has(ctx->c_caps, IOLINK_CAP_TX);
}

static inline bool dll_phy_has_wakeup(const iolink_dll_shared_t* ctx)
{
    return (ctx != NULL) && iolink_caps_has(ctx->c_caps, IOLINK_CAP_WAKEUP);
}

static inline int dll_phy_detect_wakeup(iolink_dll_shared_t* ctx)
{
    if (!dll_phy_has_wakeup(ctx)) {
        return 0;
    }
    return ctx->c_phy->detect_wakeup(dll_app_self(ctx));
}

IOLINK_ASSUME_NONNULL_END
#endif /* IOLINK_DLL_SHARED_H */
