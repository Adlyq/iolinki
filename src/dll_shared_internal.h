/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DLL_SHARED_INTERNAL_H
#define IOLINK_DLL_SHARED_INTERNAL_H

/**
 * @file dll_shared_internal.h
 * @brief 主上下文与数据 ISR 都能包含的内部定义。
 *
 * 本文件只依赖 @ref iolink_dll_shared_t ：数据 ISR 翻译单元（dll_isr*.c）
 * 包含它，因此这里不得出现 `iolink_dll_main_t` 的字段访问或主上下文
 * 专属入口。主上下文专属声明在 dll_internal.h 的其余部分。
 */

#include <stdint.h>

#include "iolinki/internal/dll_shared.h"
#include "iolinki/protocol.h"
#include "iolinki/crc.h"

/**
 * @brief DPP1 是否可读：绑定了设备身份，且该身份上下文确实已初始化。
 *
 * 只判指针非 NULL 不够——调用方可能绑定一个从未 `iolink_device_info_ctx_init()`
 * 的上下文，那样页映像仍是全零。
 */
static inline bool dll_dp_page1_available(const iolink_dll_shared_t* shared)
{
    const iolink_device_info_ctx_t* info = shared->b_isdu.device_info;
    return (info != NULL) && (info->configured != NULL);
}

/**
 * @name 内部时钟辅助函数
 *
 * 时间戳来自设备初始化时绑定的应用时钟
 * （iolink_device_app_t::time_us）。缺少时钟时返回 0：设备层会拒绝它，
 * 但裸 DLL 上下文在绑定之前仍可被检查。
 *
 * c_clock 只在 iolink_dll_init() 中安装一次，且安装前已校验 self_ref 非 NULL
 * （早于 c_phy 安装），因此本函数运行期不存在 self_ref 为 NULL 的情形。
 * @{
 */
static inline uint64_t dll_time_us(const iolink_dll_shared_t* shared)
{
    if ((shared == NULL) || (shared->c_clock.time_us == NULL)) {
        return 0U;
    }
    return shared->c_clock.time_us(*shared->c_clock.self_ref);
}

/**
 * @brief 微秒 -> 毫秒投影：@c us/1000 的精确商取低 32 位。
 *
 * 唯一实现（`dll.c`）。本库的毫秒戳全部是 32 位并按无符号差值比较
 * （跨 49 天毫秒回绕仍成立），因此调用方要的正是"真商 mod 2^32"。
 *
 * @par 等价性
 * 设 @c us = H·2^32 + L。@c H == 0 时直接 32 位除法，与 64 位除法同值。
 * 否则按 16 位基长除法逐段求商：余数 @c rem < 1000，段值
 * @c cur = rem·2^16 + chunk < 1000·2^16 + 2^16 < 2^26，在 uint32 内精确；
 * 商的累加 @c q = (q << 16) + cur/1000 只用到移位（即乘 2^16）与加法，
 * 二者在模 2^32 环上都是同态，所以逐段累加得到的正是真商 mod 2^32。
 * 单段商最大约 65600（> 0xFFFF），进位由普通加法承载，不做 16 位截断。
 *
 * @par 有效域
 * 整个 uint64 输入域精确：返回值与 `(uint32_t) (us / 1000U)` 逐位相同。
 * 未经截断使用的绝对毫秒值只在 @c us/1000 < 2^32（≈136 年）时成立，
 * 与库内 32 位毫秒戳的既有上限一致。
 */
uint32_t dll_us_to_ms(uint64_t us);

/**
 * @brief 毫秒 -> 微秒。
 *
 * 唯一实现（`dll.c`）。1000 不是 2 的幂，直接写 `ms * 1000U` 会让 32 位
 * 毫秒数进入 64 位乘法（libgcc `__aeabi_lmul` / `__muldi3`）；把乘数拆成
 * 高低 16 位两段相乘再拼回 64 位，只用 32 位乘法即可：
 * `ms = H·2^16 + L`，`ms·1000 = (H·1000)·2^16 + L·1000`，两段乘积都
 * < 2^26，在 uint32 内精确，拼接无进位丢失。
 *
 * 对全部 uint32 输入精确（结果 < 2^42，64 位域内无溢出）。
 */
uint64_t dll_ms_to_us(uint32_t ms);

/**
 * @brief 绝对截止时间：@p now_ms 加 @p delta_ms 后换算成微秒。
 *
 * 两项各自换算后在 64 位域相加，而不是先把毫秒相加再换算：32 位毫秒
 * 回绕边界上（@c now_ms + delta 越过 2^32）结果与原来在 64 位域里算的
 * `(now_ms + delta) * 1000` 逐位相同。有效域同 @ref dll_ms_to_us 。
 */
static inline uint64_t dll_abs_deadline_us(uint32_t now_ms, uint32_t delta_ms)
{
    return dll_ms_to_us(now_ms) + dll_ms_to_us(delta_ms);
}

static inline uint32_t dll_time_ms(const iolink_dll_shared_t* shared)
{
    return dll_us_to_ms(dll_time_us(shared));
}
/** @} */

/** @name 长度门拒绝样本
 *  @ref iolink_dll_shared_t::i_isr_len_gate_last 的打包格式：低字节是实际
 *  长度，次低字节是期望长度。两个值必须同一代读出，因此打包成一个
 *  自然原子字而不是两个字段。
 *  @{
 */
#define IOLINK_RX_LEN_SAMPLE(len, expected) ((uint32_t) (len) | ((uint32_t) (expected) << 8))
#define IOLINK_RX_LEN_SAMPLE_LEN(word) ((uint32_t) ((word) & 0xFFU))
#define IOLINK_RX_LEN_SAMPLE_EXPECTED(word) ((uint32_t) (((word) >> 8) & 0xFFU))
/** @} */

/**
 * @brief 请求校验和八位组：CKT 的低 6 位（A.1.6）。
 *
 * 主泵与两条 ISR 校验路径共用，避免三份"取 CKS"同时漂移。
 */
static inline uint8_t dll_rx_expected_cks(const uint8_t* frame)
{
    return (uint8_t) (frame[1] & IOLINK_MSEQ_CHECKSUM_MASK);
}

/** @brief 这个 CKT 八位组声明的 M-sequence 类型是否为 Type-0（A.1.6 类型位）。 */
static inline bool dll_ckt_is_type0(uint8_t ckt)
{
    return (ckt & IOLINK_MSEQ_TYPE_MASK) == IOLINK_MSEQ_TYPE_0;
}

/**
 * @brief MC 是否为 Type-0 的 OD 写（Figure A.5）。
 *
 * Type-0 写只携带一个 OD 八位组（参数/诊断/ISDU 通道 + 写访问），与 OPERATE
 * 配置的 OD 宽度无关。成帧长度推导按这一条判定；ISDU 写暂存先按 CKT 判形状，
 * 只在 Type-0 帧上才取这一个 OD 八位组。
 */
static inline bool dll_mc_is_type0_od_write(uint8_t mc)
{
    const uint8_t channel = (uint8_t) (mc & IOLINK_MC_COMM_CHANNEL_MASK);
    return ((mc & IOLINK_MC_RW_MASK) == 0U) &&
           ((channel == IOLINK_MC_CHANNEL_PAGE) || (channel == IOLINK_MC_CHANNEL_DIAGNOSIS) ||
            (channel == IOLINK_MC_CHANNEL_ISDU));
}

/**
 * @brief 应答 CKS 八位组：@c flags | checksum6(acc ^ flags)。
 *
 * @p acc 是已经含 A.1.6 种子的负载累加器。BYTE 泵在发送过程中累加、
 * FRAME 路径在交出缓冲区前后整帧累加，收尾公式只有这一份。
 */
static inline uint8_t dll_reply_cks(uint8_t acc, uint8_t flags)
{
    return (uint8_t) (flags | iolink_checksum6_from_acc((uint8_t) (acc ^ flags)));
}

#define IOLINK_M_SEQ_TYPE1_LEN(pd_len)                         \
    (4 + (pd_len)) /* MC(8) + CKT(8) + PD(var) + OD(8) + CK(8) \
                    */
#define IOLINK_M_SEQ_TYPE2_LEN(pd_len, od_len) \
    (3 + (pd_len) + (od_len)) /* MC(8) + CKT(8) + PD(var) + OD(var) + CK(8) */

/** @brief 解码后的 2 八位组 Type-0 M-sequence（主站命令 + 校验和）。 */
typedef struct
{
    uint8_t master_command; /**< 主站命令八位组（MC）。 */
    uint8_t ck;             /**< 校验和八位组（CK）。 */
} iolink_m_seq_type0_t;

/** @brief 携带有效性标志的按请求数据（OD）八位组。 */
typedef struct
{
    uint8_t od_data; /**< 按请求数据八位组。 */
    uint8_t valid;   /**< 当 @ref od_data 持有有效值时非零。 */
} iolink_od_req_t;

/* 事件引擎是 DLL/ISDU 的内部实现。当它被编译排除时，
 * 下面的辅助函数折叠为常量，以便不引用任何被禁用的接口。 */
#if IOLINK_FEATURE_EVENTS
#define DLL_EVENTS_INIT(ctx) iolink_events_init(ctx)
#define DLL_EVENTS_FLAG(ctx) iolink_events_flag(ctx)
#define DLL_EVENTS_MEMORY_READ(ctx, addr) iolink_events_memory_read((ctx), (addr))
#define DLL_EVENTS_MEMORY_WRITE(ctx, addr, value) iolink_events_memory_write((ctx), (addr), (value))
#define DLL_DIAG_PULSE(ctx, src) iolink_diag_pulse((ctx), (src))
#define DLL_DIAG_PULSE_ISR(ctx, src) iolink_diag_pulse_isr((ctx), (src))
#define DLL_DIAG_SERVICE(ctx, now_ms) iolink_diag_service((ctx), (now_ms))
#define DLL_DIAG_SET_LEVEL(ctx, src, level) iolink_diag_set_level((ctx), (src), (level))
#else
#define DLL_EVENTS_INIT(ctx) ((void) 0)
#define DLL_EVENTS_FLAG(ctx) false
#define DLL_EVENTS_MEMORY_READ(ctx, addr) 0U
#define DLL_EVENTS_MEMORY_WRITE(ctx, addr, value) ((void) 0)
#define DLL_DIAG_PULSE(ctx, src) ((void) 0)
#define DLL_DIAG_PULSE_ISR(ctx, src) ((void) 0)
#define DLL_DIAG_SERVICE(ctx, now_ms) ((void) 0)
#define DLL_DIAG_SET_LEVEL(ctx, src, level) false
#endif

/**
 * @name 两个上下文共享的跨 TU 入口
 *
 * 参数一律是 @ref iolink_dll_shared_t ：数据 ISR 只能看到共享区，主上下文
 * 以 `&ctx->shared` 传入。均为库私有，不属于公共 iolink_ API。
 * @{
 */
void dll_set_state_shared(iolink_dll_shared_t* shared, iolink_dll_state_t new_state);
bool dll_apply_master_command(iolink_dll_shared_t* shared, uint8_t cmd);
bool dll_type_allowed(const iolink_dll_shared_t* shared, const uint8_t* frame);
uint8_t dll_pd_status_flags_at(const iolink_dll_shared_t* shared, IOLINK_ATOMIC_UINT_T pub);
uint8_t dll_expected_type_bits(const iolink_dll_shared_t* shared);
uint8_t dll_req_len_for(const iolink_dll_shared_t* shared, uint8_t mc, uint8_t ckt);
void dll_isr_start_staged_tx(iolink_dll_shared_t* shared, uint8_t slot, uint8_t len,
                             uint8_t has_cks);
/** @brief 消费 Timer B 授权（主上下文调用；ISR 状态不向主上下文暴露）。 */
uint8_t dll_service_window_take(iolink_dll_shared_t* shared);
/** @} */

/** @brief 清零 ISR 独占状态（由 iolink_dll_init 调用）。 */
bool dll_isr_reset(iolink_dll_isr_t* isr);

#endif /* IOLINK_DLL_SHARED_INTERNAL_H */
