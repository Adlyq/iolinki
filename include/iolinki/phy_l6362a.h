/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef IOLINK_PHY_L6362A_H
#define IOLINK_PHY_L6362A_H
#include "iolinki/phy.h"

#include "iolinki/types.h"
IOLINK_ASSUME_NONNULL_BEGIN
/* IN1 必须硬连线为低：CQ=IN2，RX=OUTI/Q（ST 表 14/15）。
 * EN 必须通过板上串联电阻驱动；DIAG 采样其 IC 侧。
 * init 将 EN 保持为低。uart_send_complete 抑制回显并等待最后一个
 * 停止位，带有限截止时间。consume_wakeup 消费 OL 下降沿 IRQ。
 * OL 是过载/电流限制，不是专用唤醒输出。 */
/**
 * @brief 板级适配器状态（不透明）。
 *
 * 板级代码在自己的翻译单元里定义 `struct iolink_l6362a_board`，把引脚、
 * UART 句柄等放进去；驱动只保存并原样透传这个指针，从不访问其字段。
 */
typedef struct iolink_l6362a_board iolink_l6362a_board_t;

typedef struct
{
    iolink_l6362a_board_t* IOLINK_NULLABLE board; /**< 板级状态；单例适配器可留 NULL */
    int (*init)(iolink_l6362a_board_t* IOLINK_NULLABLE);
    void (*set_enable)(iolink_l6362a_board_t* IOLINK_NULLABLE, bool);
    void (*set_in2)(iolink_l6362a_board_t* IOLINK_NULLABLE, bool);
    int (*uart_configure)(iolink_l6362a_board_t* IOLINK_NULLABLE, uint32_t);
    int (*uart_send_complete)(iolink_l6362a_board_t* IOLINK_NULLABLE, const uint8_t*, size_t);
    int (*uart_recv)(iolink_l6362a_board_t* IOLINK_NULLABLE, uint8_t*);
    int (*consume_wakeup)(iolink_l6362a_board_t* IOLINK_NULLABLE);
    bool (*IOLINK_NULLABLE read_ol)(iolink_l6362a_board_t* IOLINK_NULLABLE);
    bool (*IOLINK_NULLABLE read_diag)(iolink_l6362a_board_t* IOLINK_NULLABLE);
} iolink_l6362a_io_t;

/**
 * @brief L6362A 驱动的类型化状态。
 *
 * 驱动不实现 `iolink_phy_api_t`：PHY 回调的 `self` 是应用实例，驱动无法
 * 从中还原自己的状态，也不得强转。板级适配器把本结构作为**应用组合对象
 * 的一个成员**（偏移任意），在自己的 vtable 回调里从应用实例找到组合对象，
 * 再把本结构的地址交给下面的类型化操作。
 */
typedef struct
{
    iolink_l6362a_io_t io;
    iolink_phy_mode_t mode;
    uint32_t baud;
    int error;
    bool initialized, enabled, cq;
} iolink_l6362a_ctx_t;

/* 初始化：只为类型化操作准备状态，不写任何 vtable。 */
int iolink_phy_l6362a_init(iolink_l6362a_ctx_t*, const iolink_l6362a_io_t*);

/* 类型化驱动操作。板级适配器的 PHY 回调按需调用其中之一：
 * - initialize / set_mode / set_cq_line / detect_wakeup 与 vtable 钩子一一对应；
 * - 传输钩子（rx/tx/int_active/...）由适配器自己实现，驱动不参与。 */
int iolink_phy_l6362a_initialize(iolink_l6362a_ctx_t*);
void iolink_phy_l6362a_set_mode(iolink_l6362a_ctx_t*, iolink_phy_mode_t);
void iolink_phy_l6362a_set_cq_line(iolink_l6362a_ctx_t*, uint8_t);
int iolink_phy_l6362a_detect_wakeup(iolink_l6362a_ctx_t*);

/* 1=过载有效；0=无故障；-1=不可用。不推断短路/热故障原因。 */
int iolink_phy_l6362a_overload(const iolink_l6362a_ctx_t*);
/* DIAG 故障仅在 EN 请求为高时才有意义；否则为 -1。
 * 有效时聚合截止/UVLO/过温；无法识别具体原因。 */
int iolink_phy_l6362a_fault(const iolink_l6362a_ctx_t*);

IOLINK_ASSUME_NONNULL_END
#endif
