/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file main.c
 * @brief 事件驱动主泵调度示例（宿主侧，模拟 RTOS 任务通知与截止时间唤醒）。
 *
 * 这个示例展示 `iolink_device_process()` 返回值的两种用法，并**不**依赖任何
 * RTOS：
 *
 *  1. **事件驱动**：没有工作时任务阻塞在"通知或截止时间"上，由数据 ISR
 *     与端口自己的中断唤醒。这是本次改造的目标形态。
 *  2. **兜底轮询**：端口无法提供某个中断时，把 timeout 上限压到本地轮询
 *     间隔。提前唤醒永远安全，库的返回值只是**上限建议**。
 *
 * 宿主机没有真实中断，所以这里用 `nanosleep` 模拟"任务睡眠"，用显式的
 * `iolink_device_process_isr()` 调用模拟"数据中断到达"。真实的 RTOS 移植
 * 把这两处换成 `ulTaskNotifyTake()` 与 `vTaskNotifyGiveFromISR()` 即可，
 * 见 docs/PORTING.md 的 RTOS 集成一节。
 *
 * 本示例同时是 `iolink_device_service_lag()` 的引用出处：它证明"主泵被饿住
 * 多久"这个诊断在集成侧确实可用。
 */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "iolinki/device.h"
#include "iolinki/phy_virtual.h"
#include "iolinki/port.h"

/* --- 平台原语（宿主实现） ------------------------------------------------ */

iolink_critical_state_t iolink_critical_enter(void)
{
    /* 单线程宿主：没有异步上下文，临界区是空的。真实端口在这里返回
     * PRIMASK/BASEPRI 快照或 FreeRTOS 的 mask token。 */
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}

static uint64_t host_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return ((uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) ts.tv_nsec / 1000ULL);
}

/** @brief 模拟"任务阻塞直到超时或被唤醒"；真实 RTOS 换成 notify + timeout。 */
static void wait_for_event_or_timeout(uint32_t delay_ms)
{
    if (delay_ms == IOLINK_PUMP_FOREVER) {
        /* 真实实现：portMAX_DELAY。示例里给个有限上限，免得演示进程永不返回。 */
        delay_ms = 5U;
    }
    if (delay_ms == IOLINK_PUMP_NOW) {
        return; /* 有活：不睡 */
    }
    struct timespec ts;
    ts.tv_sec = (time_t) (delay_ms / 1000U);
    ts.tv_nsec = (long) (delay_ms % 1000U) * 1000000L;
    (void) nanosleep(&ts, NULL);
}

/* --- 应用钩子 ------------------------------------------------------------ */

typedef struct
{
    uint8_t pd_in[2];
} demo_app_t;

static demo_app_t g_app_state;

static void demo_on_operate(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    printf("[app] entered OPERATE\n");
}

static bool demo_on_pd_input(iolink_app_t* IOLINK_NULLABLE self, uint8_t* data)
{
    demo_app_t* app = (demo_app_t*) self;
    data[0] = app->pd_in[0];
    data[1] = app->pd_in[1];
    return true;
}

/* --- 主程序 -------------------------------------------------------------- */

static const iolink_device_info_t g_identity = {
    .vendor_id = 1234U,
    .device_id = 5678U,
    .min_cycle_time = 20U,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

int main(void)
{
    static iolink_device_ctx_t ctx;

    /* 虚拟 PHY 的端口路径由环境变量给出；没有就退出（不猜设备节点）。 */
    const char* port = getenv("IOLINK_VIRTUAL_PORT");
    if (port == NULL) {
        fprintf(stderr, "IOLINK_VIRTUAL_PORT is not set\n");
        return EXIT_FAILURE;
    }
    iolink_phy_virtual_set_port(port);

    static const iolink_device_app_t app = {
        .self = (iolink_app_t*) &g_app_state,
        .time_us = host_time_us,
        .on_operate = demo_on_operate,
        .on_pd_input = demo_on_pd_input,
    };
    static const iolink_stack_config_t stack = {
        .m_seq_type = IOLINK_M_SEQ_TYPE_2_V,
        .pd_in_len = 2U,
        .pd_out_len = 2U,
        .od_width = 1U,
        .min_cycle_time = 20U,
        /* 默认事件驱动：关闭空闲诊断窗口，主泵在无事可做时才能真正报告
         * IOLINK_PUMP_FOREVER。需要 1 s 静默诊断时给出非 0 窗口。 */
        .idle_timeout_ms = 0U,
        .fault_poll_ms = 0U,
    };
    const iolink_device_config_t config = {
        .phy = iolink_phy_virtual_get(),
        .stack = &stack,
        .app = &app,
        .device_info = &g_identity,
    };

    const int rc = iolink_device_init(&ctx, &config);
    if (rc != 0) {
        fprintf(stderr, "iolink_device_init failed: %d\n", rc);
        return EXIT_FAILURE;
    }

    for (unsigned iteration = 0U; iteration < 200U; iteration++) {
        /* 1. 排空：返回值是 NOW 说明还有活，立刻再来一轮，不要睡。 */
        uint32_t delay_ms;
        while ((delay_ms = iolink_device_process(&ctx)) == IOLINK_PUMP_NOW) {
            /* 真实实现里这里不需要 yield：这一轮本来就该连续跑完。 */
        }

        /* 2. 睡到"下一次必须调我"或外部中断。 */
        wait_for_event_or_timeout(delay_ms);

        /* 3. 模拟数据中断：真实端口在 USART IRQ 里做同样的事，并按返回值
         *    决定是否唤醒任务。 */
        if (iolink_device_process_isr(&ctx)) {
            /* 真实实现：vTaskNotifyGiveFromISR(task, &woken)。 */
        }

        /* 每 50 轮打印一次饿住指标：稳态应为 0。 */
        if ((iteration % 50U) == 0U) {
            const uint32_t lag = iolink_device_service_lag(&ctx);
            if (lag != 0U) {
                printf("[sched] main pump lag: %u cycle(s)\n", (unsigned) lag);
            }
        }
    }

    printf("[sched] demo finished, state=%d\n", (int) iolink_device_get_state(&ctx));
    return EXIT_SUCCESS;
}
