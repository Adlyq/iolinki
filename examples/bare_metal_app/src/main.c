/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include "iolinki/device.h"
#include "iolinki/phy_virtual.h"
#include "iolinki/port.h"

iolink_critical_state_t iolink_critical_enter(void)
{
    return (iolink_critical_state_t) 0;
}

void iolink_critical_exit(iolink_critical_state_t state)
{
    (void) state;
}

static volatile uint32_t g_tick_ms;

/* Demo-only clock: a 1 ms tick is too coarse for t_A/t_ren timing. A real
 * device must feed the application trait's time_us from a microsecond timer
 * (or expand the tick counter with the timer's free-running counter). */
static uint64_t baremetal_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return (uint64_t) g_tick_ms * 1000ULL;
}

static void sys_tick_handler(void)
{
    g_tick_ms++;
}

/* 这个示例没有真实数据中断，也没有可阻塞的等待原语：用推进模拟 tick 来
 * "睡"到库给出的截止时间。这是端口无法提供中断时的显式兜底，不是库的
 * 默认行为。 */
#define BARE_METAL_POLL_TICK_MS 1U

/**
 * @brief 按库给出的上限推进模拟时间。
 *
 * 调用点只会在返回值不是 `IOLINK_PUMP_NOW` 时进来：NOW 由主循环的排空 while
 * 直接消费，不推进时间。模拟时钟只随循环推进，所以本示例的退出条件要求每次
 * 迭代至少走一个 tick；真实端口在这段时间 `__WFI()` 等中断。
 */
static void baremetal_wait(uint32_t delay_ms)
{
    if ((delay_ms == IOLINK_PUMP_FOREVER) || (delay_ms > BARE_METAL_POLL_TICK_MS)) {
        /* 提前唤醒总是安全：只是这一轮很可能又返回同一个上限。 */
        delay_ms = BARE_METAL_POLL_TICK_MS;
    }
    for (uint32_t elapsed = 0U; elapsed < delay_ms; elapsed++) {
        sys_tick_handler();
    }
}

/* 设备身份：库没有默认身份，每个设备都必须自己提供。 */
static const iolink_device_info_t g_identity = {
    .vendor_name = "iolinki example",
    .vendor_text = "Example identity; replace before shipping",
    .product_name = "Simple IO-Link Device",
    .product_id = "simple-device",
    .product_text = "Minimal example",
    .serial_number = "EXAMPLE-001",
    .hardware_revision = "simulation",
    .firmware_revision = "1",
    .vendor_id = 1234U,
    .device_id = 5678U,
    .min_cycle_time = 10U,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

int main(void)
{
    /* Initialize stack with virtual PHY (simplified for bare metal, typically uses UART/SPI) */
    iolink_phy_virtual_set_port("/dev/null");
    const iolink_phy_api_t* phy = iolink_phy_virtual_get();
    static const iolink_device_app_t app = {.self = NULL, .time_us = baremetal_time_us};
    static const iolink_stack_config_t stack = {.m_seq_type = IOLINK_M_SEQ_TYPE_0, .od_width = 1U};
    iolink_device_ctx_t ctx;
    iolink_device_config_t dev_config = {
        .phy = phy,
        .stack = &stack,
        .app = &app,
        .device_info = &g_identity,
    };

    if (iolink_device_init(&ctx, &dev_config) != 0) {
        return -1;
    }

    /* Main Super-Loop */
    while (1) {
        /* Process Stack；返回值是本次迭代之后还要等多久。 */
        uint32_t delay_ms;
        while ((delay_ms = iolink_device_process(&ctx)) == IOLINK_PUMP_NOW) {
            /* 有活：这一轮连续跑完，不睡也不推进时间。 */
        }
        /* 模拟数据中断：默认 ISR 档的应答由泵发送（本示例的虚拟 PHY 提供
         * request_service()，但不会自己产生中断）。 */
        iolink_device_process_isr(&ctx);

        /* Simulate Time Passage until the pump must run again. */
        baremetal_wait(delay_ms);

        /* Exit for automated testing once the simulated clock has advanced far
         * enough; a real device stays in this loop forever. */
        if (g_tick_ms > 100) {
            break; /* Exit for test success */
        }
    }

    return 0;
}
