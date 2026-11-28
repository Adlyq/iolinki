/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stddef.h>

#include "board.h"
#include "iolinki/phy_tiol112.h"
#include "iolinki/port.h"
#include "reference_device.h"

/* This board's application object. `reference_device_t` is the first member so
 * the application instance address handed to the library and the reference app
 * address are the same; that layout is asserted below instead of assumed. The
 * TIOL112 driver state is a plain member at whatever offset it lands on and is
 * reached only through the typed driver calls in the adapter callbacks. */
typedef struct
{
    reference_device_t app;
    iolink_tiol112_ctx_t tiol112;
} board_device_t;

IOLINK_STATIC_ASSERT(offsetof(board_device_t, app) == 0U,
                     "the application instance must lead the board object");

static board_device_t g_board;
volatile int board_phy_fault;

/* PHY vtable adapter: every callback receives the application instance, which
 * this board defines as its own composite object, and forwards to the typed
 * TIOL112 driver operations. The vtable itself carries no context. */
static board_device_t* board_of(iolink_app_t* IOLINK_NULLABLE self)
{
    return (self != NULL) ? (board_device_t*) self : NULL;
}

static int board_phy_init(iolink_app_t* IOLINK_NULLABLE self)
{
    /* 需要实例；self == NULL 时显式拒绝，不回退默认板对象。 */
    board_device_t* board = board_of(self);
    if (board == NULL) {
        return -1;
    }
    return iolink_phy_tiol112_initialize(&board->tiol112);
}

static void board_phy_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    /* 需要实例；缺失时显式拒绝，不回退默认板对象。 */
    board_device_t* board = board_of(self);
    if (board == NULL) {
        return;
    }
    iolink_phy_tiol112_set_mode(&board->tiol112, mode);
}

static void board_phy_set_sio_tx(iolink_app_t* IOLINK_NULLABLE self, uint8_t state)
{
    /* 需要实例；缺失时显式拒绝，不回退默认板对象。 */
    board_device_t* board = board_of(self);
    if (board == NULL) {
        return;
    }
    iolink_phy_tiol112_set_cq_line(&board->tiol112, state);
}

static int board_phy_detect_wakeup(iolink_app_t* IOLINK_NULLABLE self)
{
    /* 需要实例；缺失时显式拒绝，不回退默认板对象。 */
    board_device_t* board = board_of(self);
    if (board == NULL) {
        return -1;
    }
    return iolink_phy_tiol112_detect_wakeup(&board->tiol112);
}

static const iolink_phy_api_t g_board_phy = {
    .init = board_phy_init,
    .set_mode = board_phy_set_mode,
    .set_cq_line = board_phy_set_sio_tx,
    .detect_wakeup = board_phy_detect_wakeup,
};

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
    if (iolink_phy_tiol112_init(&g_board.tiol112, board_tiol112_io()) != 0 ||
        reference_device_init(&g_board.app, (iolink_app_t*) &g_board, &g_board_phy,
                              board_time_us_callback) != 0) {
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
            const uint32_t delay_ms = iolink_device_process(&g_board.app.device);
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
            reference_device_tick(&g_board.app, board_button());
            board_led(g_board.app.led);
            board_phy_fault = iolink_phy_tiol112_fault(&g_board.tiol112);
            next_sample += 10000U; /* 10ms app cadence; never delay protocol RX */
            if (next_sample <= now) next_sample = now + 10000U;
        }
    }
}
