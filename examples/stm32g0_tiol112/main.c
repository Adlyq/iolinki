/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "board.h"
#include "reference_device.h"
static reference_device_t app;
static iolink_tiol112_ctx_t tiol112;
volatile int board_phy_fault;

static uint64_t board_time_us_callback(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return board_time_us();
}

/* 本端口没有可阻塞的唤醒原语：协议字节靠主泵轮询 RX 队列搬运，停下来就会
 * 让 127 字节队列溢出。因此把库给出的等待上限压到本地轮询间隔，这是端口
 * 的显式兜底，不是库的默认行为。 */
#define BOARD_PUMP_POLL_US 1000U

int main(void)
{
    board_init();
    if (iolink_phy_tiol112_init(&tiol112, board_tiol112_io()) != 0 ||
        reference_device_init(&app, iolink_phy_tiol112_get(&tiol112), board_time_us_callback) !=
            0) {
        for (;;) {
        } /* EN remains low on initialization failure */
    }
    uint64_t next_sample = board_time_us();
    uint64_t next_pump = board_time_us();
    for (;;) {
        const uint64_t now = board_time_us();
        if (now >= next_pump) {
            /* 返回值是"多久后必须再来"：NOW 表示还有活，立即重跑；FOREVER
             * 表示本可阻塞，但本端口必须回到轮询上限。 */
            const uint32_t delay_ms = iolink_device_process(&app.device);
            uint64_t wait_us = BOARD_PUMP_POLL_US;
            if (delay_ms == IOLINK_PUMP_NOW) {
                wait_us = 0U;
            }
            else if (delay_ms != IOLINK_PUMP_FOREVER) {
                const uint64_t suggested_us = (uint64_t) delay_ms * 1000U;
                if (suggested_us < wait_us) {
                    wait_us = suggested_us;
                }
            }
            next_pump = now + wait_us;
        }
        if (now >= next_sample) {
            reference_device_tick(&app, board_button());
            board_led(app.led);
            board_phy_fault = iolink_phy_tiol112_fault(&tiol112);
            next_sample += 10000U; /* 10ms app cadence; never delay protocol RX */
            if (next_sample <= now) next_sample = now + 10000U;
        }
    }
}
