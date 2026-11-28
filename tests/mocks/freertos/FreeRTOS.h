/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file FreeRTOS.h
 * @brief `port_freertos.h` 测试用的最小 FreeRTOS 桩。
 *
 * 只为 `tests/test_port_freertos.c` 提供 `port_freertos.h` 需要的那几个符号；
 * 不是可用的 FreeRTOS 移植，也不进入任何产品构建。
 */

#ifndef TEST_MOCK_FREERTOS_H
#define TEST_MOCK_FREERTOS_H

#include <stdint.h>

typedef uint32_t TickType_t;
typedef uint32_t UBaseType_t;

#define portMAX_DELAY ((TickType_t) 0xFFFFFFFFU)

UBaseType_t portSET_INTERRUPT_MASK_FROM_ISR(void);
void portCLEAR_INTERRUPT_MASK_FROM_ISR(UBaseType_t state);

#endif
