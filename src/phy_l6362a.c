/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "iolinki/phy_l6362a.h"
#include <limits.h>
#include <string.h>
static void enable(iolink_l6362a_ctx_t* d, bool on)
{
    d->io.set_enable(d->io.board, on);
    d->enabled = on;
}
int iolink_phy_l6362a_initialize(iolink_l6362a_ctx_t* d)
{
    if (d->initialized) enable(d, false);
    d->error = d->io.init(d->io.board);
    d->initialized = d->error == 0;
    d->mode = IOLINK_PHY_MODE_INACTIVE;
    if (d->initialized) enable(d, false);
    return d->error;
}
void iolink_phy_l6362a_set_mode(iolink_l6362a_ctx_t* d, iolink_phy_mode_t m)
{
    if (!d->initialized) return;
    enable(d, false);
    d->mode = m;
    if (m == IOLINK_PHY_MODE_SIO) {
        d->io.set_in2(d->io.board, d->cq);
        if (d->error == 0) enable(d, true);
    }
    else if (m == IOLINK_PHY_MODE_SDCI)
        d->error = d->io.uart_configure(d->io.board, d->baud);
    else if (m != IOLINK_PHY_MODE_INACTIVE)
        d->error = -1;
}
int iolink_phy_l6362a_detect_wakeup(iolink_l6362a_ctx_t* d)
{
    return d->initialized ? d->io.consume_wakeup(d->io.board) : 0;
}

void iolink_phy_l6362a_set_cq_line(iolink_l6362a_ctx_t* d, uint8_t b)
{
    d->cq = b != 0;
    if (d->initialized && !d->error && d->mode == IOLINK_PHY_MODE_SIO) {
        /* IN1=GND：table 14 中 CQ=IN2。IN2 跳变具有死区保护。 */
        d->io.set_in2(d->io.board, d->cq);
        enable(d, true);
    }
}

int iolink_phy_l6362a_init(iolink_l6362a_ctx_t* d, const iolink_l6362a_io_t* io)
{
    if (!d || !io || !io->init || !io->set_enable || !io->set_in2 || !io->uart_configure ||
        !io->uart_send_complete || !io->uart_recv || !io->consume_wakeup)
        return -1;
    memset(d, 0, sizeof(*d));
    d->io = *io;
    d->baud = IOLINK_COM_HZ;
    return 0;
}
int iolink_phy_l6362a_fault(const iolink_l6362a_ctx_t* d)
{
    if (!d || !d->initialized || !d->enabled || !d->io.read_diag) return -1;
    return d->io.read_diag(d->io.board) ? 0 : 1;
}
int iolink_phy_l6362a_overload(const iolink_l6362a_ctx_t* d)
{
    if (!d || !d->initialized || !d->io.read_ol) return -1;
    return d->io.read_ol(d->io.board) ? 0 : 1;
}
