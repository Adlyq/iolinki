/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_PORT_H
#define IOLINK_PORT_H

#include <stdint.h>
#include <stddef.h>

#include "iolinki/config.h"
/* types.h 提供指针契约注解与它们需要的诊断配置（`__COUNTER__` 的
 * `-Wc2y-extensions` 抑制就装在那里），因此本头必须先包含它。 */
#include "iolinki/types.h"

/**
 * @file port.h
 * @brief 协议栈与端口之间关于并发原语的声明式约定。
 *
 * 协议栈只需要三类异步原语。
 * 每一类都按强度分级，因此端口只实现所选并发配置
 * 所要求的那一级，不多实现：
 *
 * - **原子宽度**（`IOLINK_ATOMIC_UINT_T`，默认 `uint32_t`）：自然
 *   对齐的值在一次访问中完成读写（单拷贝原子）。
 *   不假定存在读-改-写。
 * - **屏障**（`IOLINK_FENCE()`）：把数据写入排在发布字存储之前，
 *   并把发布字加载排在它所发布的数据之前。
 * - **互斥**（`IOLINK_CRITICAL_ENTER/EXIT()`）：排除数据中断，
 *   可嵌套，可从 ISR 调用，持续时间有界。
 *
 * 协议栈只有单一主上下文调用者，因此约定中不存在线程锁：
 * 上述 CPU 级临界区是库所获取的唯一互斥手段。端口若让
 * 临界区同时串行化任务（例如 RTOS 调度器锁），
 * 也不改变这一点：
 * API 仍必须从同一个任务进入。
 *
 * 并发配置（`IOLINK_CONCURRENCY`）选择需要哪些原语；
 * 库据此推导出 `IOLINK_NEED_*`，缺少某个原语
 * 会导致编译错误（对临界区而言，则是在设备初始化时返回
 * `IOLINK_DEVICE_INIT_ERR_CRITICAL`）。不需要临界区的配置
 * 完全不会引用临界区符号，
 * 因此裸机端口可以省略它们。
 *
 * 协议栈从不对共享状态使用读-改-写原子操作（比较交换、
 * 原子自增），因为若干受支持内核（ARMv6-M、
 * ARMv8-M Baseline、RV32I）没有原子 RMW 指令。共享状态
 * 改用单写者加发布字的方式。
 *
 * 完整约定与各平台映射参见 docs/PORTING.md。
 */

/**
 * @defgroup iolinki_port 并发原语
 * @brief 端口按需提供的分级异步原语。
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name 互斥
 *
 * 仅当 `IOLINK_NEED_CRITICAL` 非零时需要。实现
 * 必须可嵌套，并可从中断上下文调用；它应映射为
 * PRIMASK/BASEPRI 保存/恢复（Cortex-M）、IRQ 锁（RTOS）或等效手段。
 *
 * token 形式（`enter` 返回、`exit` 取回）而不是 `void(void)` 一对：平台上
 * 真正需要保存的东西是一个**值**（Cortex-M 的 PRIMASK/BASEPRI 快照、
 * FreeRTOS `portSET_INTERRUPT_MASK_FROM_ISR()` 的返回值、SMP 档的自旋锁
 * 句柄），它必须跟着这一次进入走，而不是放在全局嵌套深度变量里。
 * `void(void)` 形式对 FreeRTOS 只能靠 `xPortIsInsideInterrupt()` 在运行期
 * 猜测调用上下文，既不可移植，也无法在多核上表达"哪把锁"。
 *
 * 类型是 `uintptr_t` 而不是 `uint32_t`：SMP 档的端口可能返回指针宽度的锁
 * 句柄；同时它仍是单寄存器宽度，可单拷贝原子。
 * @{
 */
typedef uintptr_t iolink_critical_state_t;

iolink_critical_state_t iolink_critical_enter(void);
void iolink_critical_exit(iolink_critical_state_t state);

/**
 * @brief 探测平台是否提供了真正的临界区钩子。
 *
 * 调用一次 iolink_critical_enter()/iolink_critical_exit()，并报告是否
 * 使用了 src/platform.c 中的弱定义空实现默认值。iolink_device_init()
 * 仅在 `IOLINK_NEED_CRITICAL` 非零时查询此函数。
 *
 * @return 两个钩子都被覆盖时为 0，运行了弱定义默认实现时为 -1。
 */
int iolink_platform_critical_sections_ready(void);
/** @} */

#ifdef __cplusplus
}
#endif

/* -------------------------------------------------------------------------
 * 能力声明（端口在包含本文件之前，通过构建系统或
 * IOLINK_PORT_CONFIG_FILE 覆盖这些定义）
 * ------------------------------------------------------------------------- */

/**
 * @brief 可选的端口配置头文件，在默认值之前包含。
 *
 * 两个等价的启用方式，选一个即可：
 *
 *  - `-DIOLINK_PORT_CONFIG_FILE='"iolinki/port_freertos.h"'`：任意的端口配置头；
 *  - `-DIOLINK_PORT_FREERTOS=1`：内置的 FreeRTOS 端口头（等价于上面那条）。
 *
 * 用 `target_compile_definitions(... PUBLIC ...)` / `CMAKE_C_FLAGS` 这类**传播到
 * 整个构建**的方式给出，不要写在某个源文件里：宏接管是按翻译单元生效的，只覆盖
 * 应用而漏掉库的编译单元，会在同一个镜像里得到两套互斥（见
 * `IOLINK_CRITICAL_ENTER` 的说明）。
 */
#if defined(IOLINK_PORT_FREERTOS) && (IOLINK_PORT_FREERTOS != 0)
#ifndef IOLINK_PORT_CONFIG_FILE
#define IOLINK_PORT_CONFIG_FILE "iolinki/port_freertos.h"
#endif
#endif

#ifdef IOLINK_PORT_CONFIG_FILE
/* cppcheck 2.7 无法求值宏形式的 include，即使宏未定义也会报错；
   端口定义该宏时，此 include 是合法的。 */
// cppcheck-suppress preprocessorErrorDirective
#include IOLINK_PORT_CONFIG_FILE
#endif

/* 区域必须开在条件编译之外：否则未定义 IOLINK_PORT_CONFIG_FILE 的翻译单元
 * 会执行到文件末尾的 END 而没有 BEGIN。 */
IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @brief 自然原子的无符号整数类型（对齐时为单拷贝原子）。
 *
 * 默认为 `uint32_t`。8/16 位目标用最宽的自然原子
 * 无符号类型覆盖它。ISR 并发配置至少要求
 * 32 位；更窄的目标应保持 `SINGLE` 配置。
 */
#ifndef IOLINK_ATOMIC_UINT_T
#define IOLINK_ATOMIC_UINT_T uint32_t
#endif

/** @brief 屏障等级：仅编译器、设备/DMA 可见、SMP/系统范围。 */
#define IOLINK_FENCE_COMPILER 0
#define IOLINK_FENCE_DEVICE 1
#define IOLINK_FENCE_SMP 2

/**
 * @brief 端口声明的屏障等级。
 *
 * `COMPILER` 是可移植默认值：当两个上下文是同一内核上的
 * 主循环与 ISR，且没有其他总线主站读取已发布数据时，它已足够。
 * 端口的 PHY/DMA 若在 CPU 写入的同时读取已发布的缓冲区，
 * 则声明 `DEVICE` 并提供 `IOLINK_FENCE_DEVICE_IMPL()`。
 * 上下文为两个内核（或两个线程）的端口声明 `SMP`，
 * 并提供 `IOLINK_FENCE_SMP_IMPL()`。
 */
#ifndef IOLINK_FENCE_LEVEL
#define IOLINK_FENCE_LEVEL IOLINK_FENCE_COMPILER
#endif

/* -------------------------------------------------------------------------
 * 需求推导与校验
 * ------------------------------------------------------------------------- */

/* IOLINK_CONCURRENCY_SINGLE/_ISR/_SMP 的取值来自 config.h。 */
#if (IOLINK_CONCURRENCY < IOLINK_CONCURRENCY_SINGLE) || \
    (IOLINK_CONCURRENCY > IOLINK_CONCURRENCY_SMP)
#error "IOLINK_CONCURRENCY must be IOLINK_CONCURRENCY_SINGLE/ISR/SMP"
#endif

#if (IOLINK_STATS_MODE != IOLINK_STATS_SHARED) && (IOLINK_STATS_MODE != IOLINK_STATS_SPLIT)
#error "IOLINK_STATS_MODE must be IOLINK_STATS_SHARED or IOLINK_STATS_SPLIT"
#endif

/** @brief 上下文之间需要屏障时非零。 */
#define IOLINK_NEED_FENCE (IOLINK_CONCURRENCY >= IOLINK_CONCURRENCY_ISR)

/**
 * @brief 协议栈调用平台临界区时非零。
 *
 * 批量交接是无锁的（帧邮箱与暂存写环形缓冲区、
 * ISDU 应答发布字、PD-in 缓冲区租约以及应答暂存
 * 槽位）。平台临界区只包住标量与条件表的短操作：
 * 诊断条件表的 `isr_pulse` 消费与整表复位、
 * `SPLIT` 档或 `IOLINK_CONCURRENCY=SMP` 下的计数器清零、SIO 切换时的应答槽清理、读复位旗标
 * 与 ISR 的 RX 相位复位、状态迁移的"序号检查 → 比较 → 写入 → 自增"，以及
 * PD-in 捕获槽的"线路空闲 → 租约回收"判定。PD-in 发布不需要临界区：`m_pd_pub` 与
 * `b_pd_valid_cmd` 各有单写者，ISR 只做一次原子加载。`dll_send()` 的应答暂存用一个短临界区
 * 把“ISR 是否正在流式发送”的检查与槽位/载荷/发布合成一次操作（区内
 * 含一次不超过 `IOLINK_M_SEQ_MAX_LEN` 的载荷复制）；ISR/SMP 档的应答由数据 ISR
 * 驱动，主上下文不再触碰 TX 钩子。只有 `SINGLE` 在没有临界区的
 * 情况下运行。状态通知仍是电平式的，但状态提交本身与帧邮箱的序号快照都在
 * 临界区内完成；主泵在 `tx_busy()==0` 时回收 PD-in 租约，与 ISR 的捕获记录
 * 使用同一个临界区。
 *
 * `IOLINK_STATS_MODE=IOLINK_STATS_SPLIT` 消除了最后一处计数器竞争（两个
 * 上下文递增同一字段），但不改变上述要求。
 */
#define IOLINK_NEED_CRITICAL (IOLINK_CONCURRENCY >= IOLINK_CONCURRENCY_ISR)

#if (IOLINK_CONCURRENCY >= IOLINK_CONCURRENCY_SMP) && (IOLINK_FENCE_LEVEL < IOLINK_FENCE_SMP)
#error "IOLINK_CONCURRENCY=SMP requires IOLINK_FENCE_LEVEL=IOLINK_FENCE_SMP"
#endif

#if (IOLINK_FENCE_LEVEL < IOLINK_FENCE_COMPILER) || (IOLINK_FENCE_LEVEL > IOLINK_FENCE_SMP)
#error "IOLINK_FENCE_LEVEL must be COMPILER, DEVICE or SMP"
#endif

/* -------------------------------------------------------------------------
 * 屏障
 * ------------------------------------------------------------------------- */

/** @brief 阻止编译器跨越此点移动内存操作。 */
#if defined(__CC_ARM)
/* ARM Compiler 5 在 --gnu 模式下定义 __GNUC__，却没有 GCC 风格的内联
 * asm。__schedule_barrier() 阻止重排，__memory_changed()
 * 强制重新加载缓存的内存；两者合起来等价于 GNU 形式中
 * "memory" clobber 的效果。 */
#define IOLINK_COMPILER_BARRIER() \
    do {                          \
        __schedule_barrier();     \
        __memory_changed();       \
    } while (0)
#elif defined(__GNUC__) || defined(__clang__)
#define IOLINK_COMPILER_BARRIER() __asm__ __volatile__("" ::: "memory")
#else
#define IOLINK_COMPILER_BARRIER() ((void) 0)
#endif

#if IOLINK_NEED_FENCE
#if (IOLINK_FENCE_LEVEL == IOLINK_FENCE_COMPILER)
#define IOLINK_FENCE() IOLINK_COMPILER_BARRIER()
#elif (IOLINK_FENCE_LEVEL == IOLINK_FENCE_DEVICE)
#ifndef IOLINK_FENCE_DEVICE_IMPL
#error "IOLINK_FENCE_LEVEL=DEVICE requires the port to define IOLINK_FENCE_DEVICE_IMPL()"
#endif
#define IOLINK_FENCE() IOLINK_FENCE_DEVICE_IMPL()
#else
#ifndef IOLINK_FENCE_SMP_IMPL
#error "IOLINK_FENCE_LEVEL=SMP requires the port to define IOLINK_FENCE_SMP_IMPL()"
#endif
#define IOLINK_FENCE() IOLINK_FENCE_SMP_IMPL()
#endif
#else
#define IOLINK_FENCE() ((void) 0)
#endif

/* -------------------------------------------------------------------------
 * 发布字
 * ------------------------------------------------------------------------- */

/**
 * @brief 以获取语义读取发布字。
 *
 * 该字必须自然对齐（当结构体把它放在自身大小的整数倍处时，
 * `IOLINK_ATOMIC_UINT_T` 成员即满足）。每个上下文都是它
 * 所发布字的唯一写者；读者从不写入，因此
 * 一次普通加载加上已配置的屏障就足够。
 *
 * 端口可以定义 `IOLINK_ATOMIC_LOAD_IMPL(word)` 用真实的获取语义接管
 * （例如 `__atomic_load_n(word, __ATOMIC_ACQUIRE)`）；默认实现是
 * volatile 加载加 `IOLINK_FENCE()`。库只做单次加载/存储，从不使用
 * 读-改-写原子，因此借用 Cortex-M0 / RV32I 等没有原子 RMW 的内核。
 */
static inline IOLINK_ATOMIC_UINT_T iolink_atomic_load(const volatile IOLINK_ATOMIC_UINT_T* word)
{
#ifdef IOLINK_ATOMIC_LOAD_IMPL
    return IOLINK_ATOMIC_LOAD_IMPL(word);
#else
    const IOLINK_ATOMIC_UINT_T value = *word;
    IOLINK_FENCE();
    return value;
#endif
}

/**
 * @brief 以释放语义写入发布字。
 *
 * 该字所指的全部数据必须在此调用之前写完；
 * 屏障阻止编译器把这些写入下沉到发布之后。端口可定义
 * `IOLINK_ATOMIC_STORE_IMPL(word, value)` 用真实释放语义接管。
 */
static inline void iolink_atomic_store(volatile IOLINK_ATOMIC_UINT_T* word,
                                       IOLINK_ATOMIC_UINT_T value)
{
#ifdef IOLINK_ATOMIC_STORE_IMPL
    IOLINK_ATOMIC_STORE_IMPL(word, value);
#else
    IOLINK_FENCE();
    *word = value;
#endif
}

/**
 * @brief 与数据中断串行化（无需临界区时为空操作）。
 *
 * 配置需要时展开为平台钩子，否则展开为空，
 * 这样无锁或单上下文的配置完全不会
 * 引用这些符号。
 */
/**
 * @brief 进入/退出与数据中断互斥的临界区（token 形式）。
 *
 * 用法固定为一对声明：
 * @code
 * iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER();
 * ...
 * IOLINK_CRITICAL_EXIT(crit);
 * @endcode
 *
 * 端口可以用宏直接接管（SMP 档的自旋锁必须走这条，因为句柄不能塞进
 * 弱符号函数签名）：在端口配置头里定义 `IOLINK_CRITICAL_ENTER()` 为返回
 * token 的表达式、`IOLINK_CRITICAL_EXIT(state)` 为释放语句，**并把
 * `IOLINK_PORT_CRITICAL_IS_MACRO` 定义为 1**。未接管时回落到
 * `src/platform.c` 的弱符号。
 *
 * @warning 宏接管是**按翻译单元**生效的，而库有它自己的翻译单元。只在应用
 * 侧定义宏（例如应用头文件里 include 了 `port_freertos.h`）而库编译时没有
 * 定义，会得到一个构建里存在两套互斥：库走弱符号空实现，应用走真实屏蔽位，
 * 库的临界区因此完全挡不住数据中断。所以 `IOLINK_PORT_CRITICAL_IS_MACRO`
 * **必须通过编译选项对整个构建（库 + 应用）给出**，例如
 * `-DIOLINK_PORT_CRITICAL_IS_MACRO=1`，并与 `IOLINK_PORT_CONFIG_FILE`
 * 一起设置。
 *
 * 不需要临界区的档位（`SINGLE`）展开为空，并且完全不引用符号。
 */
#if IOLINK_NEED_CRITICAL
#ifndef IOLINK_CRITICAL_ENTER
#if defined(IOLINK_PORT_CRITICAL_IS_MACRO) && (IOLINK_PORT_CRITICAL_IS_MACRO != 0)
/* 构建声明"端口用宏接管"，但这个翻译单元没拿到宏：多半是
 * `IOLINK_PORT_CONFIG_FILE` 没覆盖到库的编译单元。静默回落会把两套互斥
 * 混进同一个构建，因此直接拒绝。 */
#error \
    "IOLINK_PORT_CRITICAL_IS_MACRO=1 but this translation unit has no IOLINK_CRITICAL_ENTER: make IOLINK_PORT_CONFIG_FILE apply to the whole build (library included)"
#endif
#define IOLINK_CRITICAL_ENTER() iolink_critical_enter()
#endif
#ifndef IOLINK_CRITICAL_EXIT
#if defined(IOLINK_PORT_CRITICAL_IS_MACRO) && (IOLINK_PORT_CRITICAL_IS_MACRO != 0)
#error \
    "IOLINK_PORT_CRITICAL_IS_MACRO=1 but this translation unit has no IOLINK_CRITICAL_EXIT: make IOLINK_PORT_CONFIG_FILE apply to the whole build (library included)"
#endif
#define IOLINK_CRITICAL_EXIT(state) iolink_critical_exit(state)
#endif
#if defined(IOLINK_PORT_CRITICAL_IS_MACRO) && (IOLINK_PORT_CRITICAL_IS_MACRO != 0)
#define IOLINK_PLATFORM_CRITICAL_READY 1
#else
#define IOLINK_PLATFORM_CRITICAL_READY 0
#endif
#else
#define IOLINK_CRITICAL_ENTER() ((iolink_critical_state_t) 0)
#define IOLINK_CRITICAL_EXIT(state) ((void) (state))
#define IOLINK_PLATFORM_CRITICAL_READY 1
#endif

/**
 * @brief 标记"可能未被任何配置使用"的内部函数/变量。
 *
 * 某些运行时能力只在特定结构配置下被调用（例如 DS 兼容位只在
 * Data Storage 打开时存在），但定义本身与配置无关。用它避免
 * `-Wunused-function` 把合法定义变成构建错误。
 */
#if defined(__GNUC__) || defined(__clang__) || defined(__CC_ARM)
#define IOLINK_MAYBE_UNUSED __attribute__((unused))
#else
#define IOLINK_MAYBE_UNUSED
#endif

/**
 * @brief 禁止内联（用于必须只保留一份副本的内部函数）。
 *
 * ARM Compiler 5 用 `__declspec(noinline)`，GCC/Clang 用属性；两者都
 * 已在本头文件的其它编译器差异里照顾到。
 */
#if defined(__CC_ARM)
#define IOLINK_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define IOLINK_NOINLINE __attribute__((noinline))
#else
#define IOLINK_NOINLINE
#endif

/**
 * @brief 同样适用于 C99 模式的编译期断言。
 *
 * C99 下 `-Wpedantic` 会拒绝 C11 的 `_Static_assert`，而交付
 * 矩阵使用的正是 C99，因此回退为数组大小惯用法。
 */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define IOLINK_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#else
#define IOLINK_STATIC_ASSERT_JOIN_(a, b) a##b
#define IOLINK_STATIC_ASSERT_JOIN(a, b) IOLINK_STATIC_ASSERT_JOIN_(a, b)
#if defined(__COUNTER__)
/* 唯一计数器：同一 TU 内头文件与调用方撞在同一行号时也不会重名。 */
#define IOLINK_STATIC_ASSERT(cond, msg) \
    typedef char IOLINK_STATIC_ASSERT_JOIN(iolink_static_assert_, __COUNTER__)[(cond) ? 1 : -1]
#else
#define IOLINK_STATIC_ASSERT(cond, msg) \
    typedef char IOLINK_STATIC_ASSERT_JOIN(iolink_static_assert_, __LINE__)[(cond) ? 1 : -1]
#endif
#endif

#if IOLINK_CONCURRENCY >= IOLINK_CONCURRENCY_ISR
IOLINK_STATIC_ASSERT(sizeof(IOLINK_ATOMIC_UINT_T) >= 4,
                     "the ISR concurrency profile needs a 32-bit naturally atomic type");
#endif

/** @} */ /* end of iolinki_port */

IOLINK_ASSUME_NONNULL_END
#endif  // IOLINK_PORT_H
