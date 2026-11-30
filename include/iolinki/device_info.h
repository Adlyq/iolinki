/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DEVICE_INFO_H
#define IOLINK_DEVICE_INFO_H

#include <stdint.h>
#include "iolinki/config.h"
#include "iolinki/types.h"

IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file device_info.h
 * @brief 设备标识与强制 ISDU 索引
 *
 * 实现 IO-Link V1.1.5 规范所要求的强制索引。
 */

/**
 * @defgroup iolinki_device_info 设备标识
 * @brief 设备标识数据以及强制的身份 ISDU 索引。
 * @{
 */

/** @brief DPP1 0x04 RevisionID 的编码（Figure B.4）。 */
#define IOLINK_REVISION_ID_1_0 0x10U /**< MajorRev 1, MinorRev 0（协议版本 1.0）。 */
#define IOLINK_REVISION_ID_1_1 0x11U /**< MajorRev 1, MinorRev 1（协议版本 1.1）。 */

/**
 * @brief 设备标识结构。
 *
 * 为你的特定设备配置这些值。每个字段对应一个强制或
 * 可选的 IO-Link 身份 ISDU 索引。
 */
typedef struct
{
    /* 强制 ID 索引（0x0010-0x0018） */
    const char* vendor_name;                     /**< 厂商名称字符串（Index 0x0010）。 */
    const char* vendor_text;                     /**< 厂商文本字符串（Index 0x0011）。 */
    const char* product_name;                    /**< 产品名称字符串（Index 0x0012）。 */
    const char* product_id;                      /**< 产品 ID 字符串（Index 0x0013）。 */
    const char* product_text;                    /**< 产品文本字符串（Index 0x0014）。 */
    const char* serial_number;                   /**< 序列号字符串（Index 0x0015）。 */
    const char* hardware_revision;               /**< 硬件版本字符串（Index 0x0016）。 */
    const char* firmware_revision;               /**< 固件版本字符串（Index 0x0017）。 */
    const char* IOLINK_NULLABLE product_uri;     /**< ProductURI 字符串（Index 0x001B，
                                                      取决于 Profile；NULL = 未提供） */
    const char* IOLINK_NULLABLE application_tag; /**< 应用标签字符串（Index 0x0018；
                                                      NULL = 空标签，可由 DS 写入）。 */

    /* 设备 ID（Direct Parameter page 1，V1.1.5 Table B.1） */
    uint16_t vendor_id;              /**< Vendor ID（DPP1 0x07-0x08）。 */
    uint32_t device_id;              /**< Device ID（DPP1 0x09-0x0B，24 位）。 */
    uint16_t function_id;            /**< Function ID（ProfileCharacteristic 0x000D 的子字段）。 */
    uint16_t profile_characteristic; /**< Profile characteristic（Index 0x000D）。 */

    /* 系统信息 */
    uint8_t min_cycle_time;          /**< 最小周期时间（DPP1 0x02，Table B.3）。 */
    uint8_t revision_id;             /**< DPP1 0x04：高半字节 MajorRev，低半字节 MinorRev。 */
    uint8_t device_status;           /**< 设备状态（Index 0x0024）。 */
    uint16_t detailed_device_status; /**< 详细设备状态（Index 0x0025，可选）。 */

    /* 访问控制 */
    uint16_t access_locks; /**< 设备访问锁位掩码（Index 0x000C）。 */
} iolink_device_info_t;

/**
 * @brief 每设备的标识运行时上下文。
 *
 * 用可变的运行时值（应用标签、访问锁）和出厂默认值
 * 包装静态配置的身份。
 */
typedef struct iolink_device_info_ctx
{
    const iolink_device_info_t* configured; /**< 静态配置的身份。 */
    iolink_device_info_t defaults; /**< 配置身份的运行时快照（标签/访问锁指向本上下文）。 */
    char application_tag[33];      /**< 运行时应用标签（32 字节 + NUL）。 */
#if IOLINK_FEATURE_ACCESS_LOCKS
    uint16_t access_locks; /**< 运行时设备访问锁值（Index 0x000C）。 */
#endif
} iolink_device_info_ctx_t;

/**
 * @brief 初始化设备信息上下文。
 *
 * 没有默认身份：@p configured 必须由应用提供并保持有效。缺少身份时
 * 上下文被清零（没有任何标识数据）并返回负值，设备层会拒绝初始化。
 *
 * @param ctx         要初始化的上下文。
 * @param configured  要绑定的静态设备身份（必须保持有效，不得为 NULL）。
 * @return 成功时为 0，@p ctx 或 @p configured 为 NULL 时为 -1。
 */
int iolink_device_info_ctx_init(iolink_device_info_ctx_t* ctx,
                                const iolink_device_info_t* configured);

/**
 * @brief 从上下文获取有效的设备身份。
 * @param ctx 设备信息上下文。
 * @return 指向设备身份的指针；尚未绑定身份（或初始化失败）时返回 NULL。
 */
const iolink_device_info_t* IOLINK_NULLABLE
iolink_device_info_ctx_get(const iolink_device_info_ctx_t* ctx);

/**
 * @brief 在上下文上设置运行时应用标签（Index 0x0018）。
 * @param ctx  设备信息上下文。
 * @param tag  字符串数据（最多 32 字节）。
 * @param len  @p tag 的长度（字节）。
 * @return 成功时为 0，出错时为负值。
 */
int iolink_device_info_ctx_set_application_tag(iolink_device_info_ctx_t* ctx, const char* tag,
                                               uint8_t len);

#if IOLINK_FEATURE_ACCESS_LOCKS
/**
 * @brief 从上下文获取设备访问锁（Index 0x000C）。
 *
 * 0 档下索引 `0x000C` 不在表里，运行时锁状态没有主站可见的语义，因此本对
 * 访问器与上下文里的字段一并消失。
 *
 * @param ctx 设备信息上下文。
 * @return 16 位访问锁值。
 */
uint16_t iolink_device_info_ctx_get_access_locks(const iolink_device_info_ctx_t* ctx);

/**
 * @brief 在上下文上设置设备访问锁（Index 0x000C）。
 * @param ctx    设备信息上下文。
 * @param locks  16 位访问锁值。
 */
void iolink_device_info_ctx_set_access_locks(iolink_device_info_ctx_t* ctx, uint16_t locks);
#endif

/** @} */ /* end of iolinki_device_info */

IOLINK_ASSUME_NONNULL_END
#endif  // IOLINK_DEVICE_INFO_H
