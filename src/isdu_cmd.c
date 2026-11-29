/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include "iolinki/isdu.h"
#include "iolinki/internal/dll_main.h"
#include "iolinki/iolink.h"
#include "iolinki/events.h"
#include "iolinki/device_info.h"
#include "iolinki/data_storage.h"
#include "iolinki/port.h"
#include "iolinki/internal/wiring.h"
#include <string.h>
#include <stdint.h>
#include "isdu_internal.h"

/**
 * @file isdu_cmd.c
 * @brief ISDU 标准索引、系统命令与直接参数页。
 *
 * 处理 B.2 固定索引（设备信息、过程数据、状态、统计）、
 * SystemCommand 及其子索引，以及 Direct Parameter 页。
 */

/* -------------------------------------------------------------------------
 * 强制索引
 * ------------------------------------------------------------------------- */

/** @brief B.2.5：0x000D 是 UIntegerT16 的 ArrayT（此处为单元素）。 */
void isdu_read_profile_characteristic(iolink_isdu_ctx_t* ctx, const iolink_device_info_t* info)
{
    if (info->profile_characteristic == 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }
    if (ctx->header.subindex > 1U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        return;
    }
    ctx->response_buf[0] = (uint8_t) (info->profile_characteristic >> 8);
    ctx->response_buf[1] = (uint8_t) (info->profile_characteristic & 0xFF);
    ctx->response_len = 2U;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

#if IOLINK_FEATURE_ERROR_COUNT
/** @brief Table B.8/B.2.20：自复位以来的 2 字节错误计数。 */
void isdu_read_error_count(iolink_isdu_ctx_t* ctx)
{
    uint32_t total = 0U;
    if (ctx->dll_ctx != NULL) {
        iolink_dll_stats_t stats;
        iolink_dll_get_stats(ctx->dll_ctx, &stats);
        uint64_t sum = (uint64_t) stats.crc_errors + (uint64_t) stats.framing_errors +
                       (uint64_t) stats.timeout_errors + (uint64_t) stats.timing_errors;
        total = (sum > 0xFFFFU) ? 0xFFFFU : (uint32_t) sum;
    }
    ctx->response_buf[0] = (uint8_t) (total >> 8);
    ctx->response_buf[1] = (uint8_t) (total & 0xFFU);
    ctx->response_len = 2U;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
#endif /* IOLINK_FEATURE_ERROR_COUNT */

/** @brief 将标识索引映射到其设备信息字符串（无则 NULL）。 */
static const char* isdu_identification_string(const iolink_device_info_t* info, uint16_t index)
{
    switch (index) {
        case IOLINK_IDX_VENDOR_NAME:
            return info->vendor_name;
        case IOLINK_IDX_VENDOR_TEXT:
            return info->vendor_text;
        case IOLINK_IDX_PRODUCT_NAME:
            return info->product_name;
        case IOLINK_IDX_PRODUCT_ID:
            return info->product_id;
        case IOLINK_IDX_PRODUCT_TEXT:
            return info->product_text;
        case IOLINK_IDX_SERIAL_NUMBER:
            return info->serial_number;
        case IOLINK_IDX_HARDWARE_REVISION:
            return info->hardware_revision;
        case IOLINK_IDX_FIRMWARE_REVISION:
            return info->firmware_revision;
        case IOLINK_IDX_PRODUCT_URI:
            return info->product_uri;
        default:
            return NULL;
    }
}

/**
 * @brief 将标识字符串读入应答缓冲区。
 *
 * @return 当对象没有字符串且未产生任何应答时
 *         返回 false（传输状态保持不变）。
 */
bool isdu_read_identification_string(iolink_isdu_ctx_t* ctx, const iolink_device_info_t* info,
                                     const iolink_od_entry_t* entry)
{
    const uint16_t index = entry->index;
    const char* str_data = isdu_identification_string(info, index);
    if (index == IOLINK_IDX_PRODUCT_URI && str_data == NULL) {
        /* Table B.8/B.2.19：可选，且以存在关联 Profile 为条件；
           没有 URI 时该对象不可用（Table C.1）。 */
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return true;
    }
    if (str_data == NULL) {
        return false;
    }

    /* Table B.8/B.2.8-B.2.19：StringT 的 fixedLength 由表项 block_len 给出
       （ProductURI 100、SerialNumber 16、其余 64）。 */
    size_t limit = (size_t) entry->block_len;
    size_t len_sz = strlen(str_data);
    if (len_sz > limit) {
        len_sz = limit;
    }
    if (len_sz > ctx->response_size) {
        len_sz = ctx->response_size;
    }
    (void) memcpy(ctx->response_buf, str_data, len_sz);
    ctx->response_len = (uint8_t) len_sz;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
    return true;
}

/** @brief Table B.8/B.2.23-B.2.24：最近一次有效的过程输入/输出数据。 */
void isdu_read_process_data(iolink_isdu_ctx_t* ctx, bool input)
{
    uint8_t len = 0U;
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        if (input) {
            /* B.2.23：该对象携带 PDin 通道的过程数据
               及其配置长度。PD 状态位（A.1.5）承载
               有效性；B.2.23 未定义其无效时的不同应答，
               因此按原样返回缓冲区（ST 参考实现行为）。 */
            len = dll->shared.c_pd_in_len;
            if (len > IOLINK_PD_IN_MAX_SIZE) {
                len = (uint8_t) IOLINK_PD_IN_MAX_SIZE;
            }
            if (len > 0U) {
                /* 与 ISR 捕获同一条规则：active 取自一次发布字加载。 */
                const uint8_t active = IOLINK_PD_PUB_ACTIVE(dll_pd_pub_load(&dll->shared));
                const uint8_t* pdi = &dll->shared.m_pd_in[active][dll->shared.c_od_width];
                (void) memcpy(ctx->response_buf, pdi, len);
            }
        }
        else {
            /* B.2.24：PDout 通道同理。在收到第一帧 PDout 之前，
               返回按配置长度零初始化的缓冲区。 */
            len = dll->shared.c_pd_out_len_current;
            if (len > sizeof(dll->pd_out)) {
                len = (uint8_t) sizeof(dll->pd_out);
            }
            if (len > 0U) {
                (void) memcpy(ctx->response_buf, dll->pd_out, len);
            }
        }
    }
    ctx->response_len = len;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

/** @brief Table B.8/B.2.21：由诊断注册表派生的 DeviceStatus。 */
void isdu_read_device_status(iolink_isdu_ctx_t* ctx)
{
#if IOLINK_FEATURE_EVENTS
    ctx->response_buf[0] = iolink_diag_device_status(ctx->event_ctx);
#else
    ctx->response_buf[0] = 0U;
#endif
    ctx->response_len = 1U;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

/* -------------------------------------------------------------------------
 * 数据存储返回码映射（SystemCommand 与 0x0003 子索引共用）
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_DATA_STORAGE
/** @brief 将 iolink_ds_* 返回码映射为 ISDU 错误（Table C.1）。 */
uint8_t isdu_ds_result_error(int ret, uint8_t fallback)
{
    switch (ret) {
        case -1:
            return IOLINK_ISDU_ERROR_SERVICE_TEMP_NOT_AVAIL; /* 0x20 */
        case -2:
            return IOLINK_ISDU_ERROR_WRITE_PROTECTED; /* 0x23 */
        case -4:
            return IOLINK_ISDU_ERROR_PARAM_INCONSISTENT; /* 0x41 */
        case -5:
            return IOLINK_ISDU_ERROR_PARAM_SET_INVALID; /* 0x40 */
        case -6:
            return IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL; /* 0x36 */
        default:
            return fallback;
    }
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

/* -------------------------------------------------------------------------
 * SystemCommand 辅助函数
 *
 * IOLINK_FEATURE_SYSTEM_COMMAND=0 时整段编译期消失：这些函数只服务于
 * handle_system_command() 的 switch 主体，入口退化为只回 FUNC_NOTAVAIL 的存根。
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_SYSTEM_COMMAND

/** @brief 当复位恢复了出厂参数集时清除 DS_UPLOAD_FLAG。 */
static void isdu_clear_ds_upload_req(iolink_isdu_ctx_t* ctx)
{
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        iolink_ds_clear_upload(ctx->ds_ctx);
    }
#else
    (void) ctx;
#endif
}

/** @brief 当某命令在设备本地改变了数据存储参数集时，
 * 触发 DS_UPLOAD_REQ 事件（10.4.2）。 */
static void isdu_trigger_ds_upload_req(iolink_isdu_ctx_t* ctx)
{
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        /* Table 100：锁状态必须先同步，DS 锁下只置位标志、扣住事件。 */
        iolink_ds_apply_access_locks(ctx->ds_ctx, isdu_access_locks(ctx));
        /* 10.4.2：立即置位 DS_UPLOAD_FLAG（State_Property 位 7）。
           对应的通知由设备泵在
           当前 ISDU 应答被完整读取后发布，因此 Event 标志不会
           出现在 DS 命令应答中，也不会使主站在 ISDU 传输
           进行中插入诊断读取。 */
        iolink_ds_request_upload(ctx->ds_ctx);
        return;
    }
#endif
#if IOLINK_FEATURE_EVENTS
    if (ctx->event_ctx != NULL) {
        iolink_diag_raise_code(ctx->event_ctx, IOLINK_EVENTCODE_DS_UPLOAD_REQUEST);
    }
#else
    (void) ctx;
#endif
}

/** @brief Table 101：在复位命令中清除设备诊断/状态。 */
static void isdu_reset_diagnostics(iolink_isdu_ctx_t* ctx)
{
    if (ctx->dll_ctx != NULL) {
        iolink_dll_reset_diagnostics(ctx->dll_ctx);
    }
}

/** @brief Table 101：复位 ErrorCount 而不触碰事件引擎。 */
static void isdu_reset_error_counters(iolink_isdu_ctx_t* ctx)
{
    if (ctx->dll_ctx != NULL) {
        iolink_dll_reset_error_counters(ctx->dll_ctx);
    }
}

/** @brief Table 101：中止活动的 DS 操作并丢弃其暂存值。 */
static void isdu_ds_abort_active(iolink_isdu_ctx_t* ctx)
{
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        (void) iolink_ds_abort(ctx->ds_ctx);
    }
#else
    (void) ctx;
#endif
}

/** @brief 恢复出厂设置；返回第一个失败的编码/写入结果（见 DS API）。
 *
 * 两段复位各在自己的 TU 里：DS 集合归 `data_storage.c`，应用表归 `od.c`。
 * 这里只做编排——先复位库知道默认值的 DS 表项，再让应用复位它自己那部分。
 * 库侧失败时不调用应用钩子：它无法撤销库已写入的部分复位。
 */
static int isdu_ds_factory_reset(iolink_isdu_ctx_t* ctx)
{
    int first_error = 0;
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        first_error = iolink_ds_factory_reset(ctx->ds_ctx);
    }
#endif
    if (first_error == 0) {
        iolink_app_t* IOLINK_NULLABLE reset_self =
            (ctx->od_self_ref != NULL) ? *ctx->od_self_ref : NULL;
        const iolink_result_t applied = iolink_od_reset_app(ctx->od, reset_self);
        if (!iolink_result_succeeded(applied)) {
            first_error = (applied.code > 0) ? (int) applied.code : -1;
        }
    }
    return first_error;
}

#if IOLINK_FEATURE_ACCESS_LOCKS
/** @brief Table 101 "Default"：把 DeviceAccessLocks 恢复为交付值。
 *
 * `Default` 指“复位到交付给客户时的初始值”，即设备身份里配置的
 * access_locks；未显式配置时该字段为 0。先写回设备信息，再同步 DS
 * 引擎的锁缓存，使随后的 DS_UPLOAD_FLAG/Clear 与 State_Property 使用
 * 同一份锁状态。
 */
static void isdu_reset_access_locks(iolink_isdu_ctx_t* ctx)
{
    iolink_device_info_ctx_t* info_ctx = ctx->device_info;
    const iolink_device_info_t* configured = (info_ctx != NULL) ? info_ctx->configured : NULL;
    const uint16_t locks = (configured != NULL) ? configured->access_locks : 0U;

    if (info_ctx != NULL) {
        iolink_device_info_ctx_set_access_locks(info_ctx, locks);
    }
#if IOLINK_FEATURE_DATA_STORAGE
    if (ctx->ds_ctx != NULL) {
        iolink_ds_apply_access_locks(ctx->ds_ctx, locks);
    }
#endif
}
#endif /* IOLINK_FEATURE_ACCESS_LOCKS */

/** @brief 0x80-0x83：设备/应用复位、恢复出厂、back-to-box。
 *
 * @return 已产生否定应答时返回 true。
 */
static bool isdu_system_reset(iolink_isdu_ctx_t* ctx, uint8_t cmd)
{
    switch (cmd) {
        case IOLINK_CMD_DEVICE_RESET: /* 0x80 */
            /* Table 101：Block Parameter transfer = Discard。 */
            isdu_ds_abort_active(ctx);
            /* Table 101：设备复位将 Diagnosis 与状态置为 "0"。 */
            isdu_reset_diagnostics(ctx);
            /* Table 101：Device reset 不改变 Access locks。 */
            /* 置位复位标志，交由应用处理 */
            ctx->reset_pending = true;
            break;

        case IOLINK_CMD_APPLICATION_RESET: /* 0x81 */
            /* Table 101：应用复位不改变诊断信息，Block Parameter
               transfer 丢弃；Access locks = Default，且 DS behavior =
               DS_UPLOAD_REQ。锁先回到交付值，再决定上传事件是否被扣住。 */
            isdu_ds_abort_active(ctx);
#if IOLINK_FEATURE_ACCESS_LOCKS
            isdu_reset_access_locks(ctx);
#endif
            ctx->app_reset_pending = true;
            isdu_trigger_ds_upload_req(ctx);
            break;

        case IOLINK_CMD_RESTORE_FACTORY_SETTINGS: /* 0x82 */
            /* 将所有参数复位为出厂默认值。Table 177 要求
               DS_UPLOAD_FLAG = 0：主站保留其存储的参数集
               并重新下载，因此此处不请求上传。Table 101 的
               "Clear"：ErrorCount 被复位，且每个活动的 Error/Warning
               都以 "event disappears" 撤销，使主站可将其
               从诊断中移除。失败时只回否定应答：已按 Table 101 丢弃的块传输
               与已生效表项不回滚；locks/DS_UPLOAD_FLAG 不变，也不置位
               factory_reset_pending（不通知应用）。 */
            /* Table 101：Block Parameter transfer = Discard，上传/下载
               都要丢弃，不能只处理 downloading。 */
            isdu_ds_abort_active(ctx);
            {
                const int rc = isdu_ds_factory_reset(ctx);
                if (rc != 0) {
                    isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
                    return true;
                }
            }
#if IOLINK_FEATURE_ACCESS_LOCKS
            /* Table 101：Access locks = Default，先于 DS_UPLOAD_FLAG 清除。 */
            isdu_reset_access_locks(ctx);
#endif
            isdu_clear_ds_upload_req(ctx);
            isdu_reset_error_counters(ctx);
            /* 参数已回到出厂默认值；通知应用以默认值重建自身状态。 */
            ctx->factory_reset_pending = true;
#if IOLINK_FEATURE_EVENTS
            if (ctx->event_ctx != NULL) {
                iolink_events_clear_diagnosis(ctx->event_ctx);
            }
            else if (ctx->dll_ctx != NULL) {
                iolink_events_clear_diagnosis(&(ctx->dll_ctx)->shared.b_events);
            }
#endif
            break;

        case IOLINK_CMD_BACK_TO_BOX: /* 0x83 */
            /* 恢复交付值，然后在应答之后停止并禁用
               通信（10.7.5）。Table 178 还要求
               DS_UPLOAD_FLAG = 0；Table 101 将诊断与状态置为
               "0"。 */
            /* Table 101：Block Parameter transfer = Discard，上传/下载
               都要丢弃。 */
            isdu_ds_abort_active(ctx);
            {
                const int rc = isdu_ds_factory_reset(ctx);
                if (rc != 0) {
                    isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
                    return true;
                }
            }
#if IOLINK_FEATURE_ACCESS_LOCKS
            /* Table 101：Access locks = Default，先于 DS_UPLOAD_FLAG 清除。 */
            isdu_reset_access_locks(ctx);
#endif
            isdu_clear_ds_upload_req(ctx);
            /* 交付值已恢复；通知应用恢复交付默认值。 */
            ctx->back_to_box_pending = true;
            if (ctx->dll_ctx != NULL) {
                iolink_dll_request_back_to_box(ctx->dll_ctx);
            }
            isdu_reset_diagnostics(ctx);
            break;

        default:
            break; /* 分发器只会将这四个命令路由到这里 */
    }
    return false;
}

#if IOLINK_FEATURE_DATA_STORAGE
/**
 * @brief 0x01-0x06 数据存储命令。
 *
 * @return 当已产生错误应答时返回 true。
 */
static bool isdu_system_ds(iolink_isdu_ctx_t* ctx, uint8_t cmd)
{
    if (ctx->ds_ctx == NULL) {
        return false; /* 无事可做：成功（空应答） */
    }
    iolink_ds_ctx_t* ds = ctx->ds_ctx;
    const uint16_t locks = isdu_access_locks(ctx);

    /* Table 100：DS 锁生效时任何 DS_Command 都回 0x8023，包括
       Upload/Download/Store/Break。锁状态同时同步给 DS 引擎。 */
    iolink_ds_apply_access_locks(ds, locks);
    if ((locks & IOLINK_LOCK_DS) != 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        return true;
    }

    if (cmd == IOLINK_CMD_PARAM_BREAK) { /* 0x06 */
        /* 空闲状态下没有可中止的操作，因此这是一个意外命令
           （0324）。 */
        if (ds->state == IOLINK_DS_STATE_IDLE) {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_TEMP_UNAVAIL);
            return true;
        }
        (void) iolink_ds_abort(ds);
        return false;
    }

    /* ParamDownloadStore 像 DownloadEnd 一样完成收尾，并额外触发
       DS_UPLOAD_REQ（10.4.2）。 */
    const bool store = (cmd == IOLINK_CMD_PARAM_DOWNLOAD_STORE);
    int ret = 0;
    if (store) {
        /* 0321/0322/0327：ParamDownloadStore 在 DSIdle_2 中有效。结束
           活动的下载，中止活动的上传，并始终请求
           后续的上传。 */
        if ((ds->state == IOLINK_DS_STATE_DOWNLOADING) ||
            (ds->state == IOLINK_DS_STATE_DOWNLOAD_REQ)) {
            ret = iolink_ds_handle_param_command(ds, IOLINK_CMD_PARAM_DOWNLOAD_END, locks);
        }
        else if ((ds->state == IOLINK_DS_STATE_UPLOADING) ||
                 (ds->state == IOLINK_DS_STATE_UPLOAD_REQ)) {
            (void) iolink_ds_abort(ds);
        }
    }
    else {
        ret = iolink_ds_handle_param_command(ds, cmd, locks);
    }

    if (ret != 0) {
        isdu_respond_error(ctx, isdu_ds_result_error(ret, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL));
        return true;
    }
    if (store) {
        isdu_trigger_ds_upload_req(ctx);
    }
    return false;
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

#endif /* IOLINK_FEATURE_SYSTEM_COMMAND */

void handle_system_command(iolink_isdu_ctx_t* ctx, uint8_t cmd)
{
#if IOLINK_FEATURE_SYSTEM_COMMAND
    IOLINK_LOG_INFO(ctx->log, "system command 0x%02X", (unsigned) cmd);
    /* 能力位关闭时，所有命令统一回 FUNC_NOTAVAIL。该拒绝分支与 switch 主体
     * 一起常驻，因此实例级 `IOLINK_STACK_FLAG_NO_SYSTEM_COMMAND` 仍是运行时
     * 决定。 */
    if (!isdu_cap_default_on(ctx, IOLINK_CAP_SYSTEM_COMMAND)) {
        (void) cmd;
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
        return;
    }

    switch (cmd) {
        case IOLINK_CMD_DEVICE_RESET:             /* 0x80 */
        case IOLINK_CMD_APPLICATION_RESET:        /* 0x81 */
        case IOLINK_CMD_RESTORE_FACTORY_SETTINGS: /* 0x82 */
        case IOLINK_CMD_BACK_TO_BOX:              /* 0x83 */
            if (isdu_system_reset(ctx, cmd)) {
                return; /* 已产生否定应答 */
            }
            break;

            /* Table B.9：0x84-0x9F 为保留值（没有 SetCommunicationMode 命令）。 */

#if IOLINK_FEATURE_DATA_STORAGE
        /* 标准数据存储命令（0x01-0x06）。 */
        case IOLINK_CMD_PARAM_DOWNLOAD_START:
        case IOLINK_CMD_PARAM_DOWNLOAD_END:
        case IOLINK_CMD_PARAM_UPLOAD_START:
        case IOLINK_CMD_PARAM_UPLOAD_END:
        case IOLINK_CMD_PARAM_DOWNLOAD_STORE:
        case IOLINK_CMD_PARAM_BREAK: /* 0x06 */
            if (isdu_system_ds(ctx, cmd)) {
                return;
            }
            break;
#endif /* IOLINK_FEATURE_DATA_STORAGE */

        default:
            /* 不支持的命令值：FUNC_NOTAVAIL（Table C.1 / C.2.14）。 */
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
            return;
    }

    /* 成功：空应答 */
    ctx->response_len = 0U;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
#else
    /* 构建期删除：switch 主体与其辅助函数都不在镜像里，所有命令统一回
     * FUNC_NOTAVAIL，不产生任何副作用。 */
    (void) cmd;
    isdu_respond_error(ctx, IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
#endif /* IOLINK_FEATURE_SYSTEM_COMMAND */
}

void iolink_isdu_execute_system_command(iolink_isdu_ctx_t* ctx, uint8_t cmd)
{
    if (ctx == NULL) {
        return;
    }
    handle_system_command(ctx, cmd);
    /* Direct Parameter page 1 上的 SystemCommand 不产生肯定或
       否定应答（7.3.5.3）；丢弃主泵为 ISDU 处理器暂存的任何应答。
       写入口与发布字归数据 ISR，这里不碰。 */
    isdu_read_reset(ctx);
}

/* -------------------------------------------------------------------------
 * 访问锁、详细状态、错误统计与直接参数
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_ACCESS_LOCKS
/** @brief 读或写 DeviceAccessLocks 参数（索引 0x000C）。 */
void handle_access_locks(iolink_isdu_ctx_t* ctx)
{
    /* B.2.4：仅允许通过 Subindex 0 访问 DeviceAccessLocks。 */
    if (ctx->header.subindex != 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        return;
    }

    if (ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_READ) {
        uint16_t locks = isdu_access_locks(ctx);
#if IOLINK_FEATURE_DATA_STORAGE
        if (ctx->ds_ctx != NULL) {
            iolink_ds_apply_access_locks(ctx->ds_ctx, locks);
        }
#endif
        ctx->response_buf[0] = (uint8_t) (locks >> 8);
        ctx->response_buf[1] = (uint8_t) (locks & 0xFF);
        ctx->response_len = 2U;
    }
    else {
        /* 写：更新访问锁。位 4..15 为保留位，应以 PAR_VALOUTOFRNG 拒绝
           （B.2.4 / SDCI_TC_0110）。可写掩码是本构建实现的全四位
           （IOLINK_ACCESS_LOCKS_IMPLEMENTED）：访问锁没有实例级裁剪入口，
           因此这里不再按能力位逐位推导（原 isdu_locks_implemented() 已删除）。 */
        if (ctx->buffer_idx >= 2U) {
            uint16_t new_locks =
                (uint16_t) (((uint16_t) ctx->buffer[0] << 8) | (uint16_t) ctx->buffer[1]);
            if ((new_locks & (uint16_t) ~IOLINK_ACCESS_LOCKS_IMPLEMENTED) != 0U) {
                isdu_respond_error(ctx, IOLINK_ISDU_ERROR_PAR_VAL_OUT_OF_RNG);
                return;
            }
            iolink_device_info_ctx_t* info_ctx = isdu_info_ctx(ctx);
            if (info_ctx != NULL) {
                iolink_device_info_ctx_set_access_locks(info_ctx, new_locks);
            }
#if IOLINK_FEATURE_DATA_STORAGE
            /* 解锁时补发被 DS 锁扣住的 DS_UPLOAD_REQ（Table 100）。 */
            if (ctx->ds_ctx != NULL) {
                iolink_ds_apply_access_locks(ctx->ds_ctx, new_locks);
            }
#endif
        }
        ctx->response_len = 0U;
    }
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
#endif /* IOLINK_FEATURE_ACCESS_LOCKS */

#if IOLINK_FEATURE_EVENTS
/** @brief 处理 DetailedDeviceStatus（Table B.14）：3 字节条目的 ArrayT。
 *
 * 条目集合与 EventQualifier 都来自诊断注册表的单一派生点
 * （iolink_diag_dds_snapshot + iolink_event_qualifier），与 DeviceStatus
 * 使用同一条件过滤集。 */
void handle_detailed_device_status(iolink_isdu_ctx_t* ctx)
{
    if (ctx->header.type != IOLINK_ISDU_SERVICE_TYPE_READ) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        return;
    }

    if (ctx->event_ctx == NULL) {
        ctx->response_len = 0U;
        ctx->response_idx = 0U;
        ctx->state = ISDU_STATE_RESPONSE_READY;
        return;
    }

    iolink_events_ctx_t* event_ctx = ctx->event_ctx;

    /* 快照在临界区内完成；下面的格式化在锁外执行（应答缓冲区归主上下文
       所有）。条目集合 = “Event appears 已上线、disappears 尚未发出”的
       非 Notification 条件（B.2.22）。 */
    iolink_diag_dds_entry_t entries[IOLINK_EVENT_PENDING_MAX];
    const uint8_t n = iolink_diag_dds_snapshot(event_ctx, entries, IOLINK_EVENT_PENDING_MAX);

    /* B.2.22：符合规范的读取方式是 subindex 0，它返回完整的
       3 字节条目列表（"Subindex access is not supported"）。通过
       subindex 1..n 的元素访问作为设备扩展保留。 */
    const uint8_t sub = ctx->header.subindex;
    if ((sub == 0U) || (sub <= n)) {
        const uint8_t start = (sub == 0U) ? 0U : (uint8_t) (sub - 1U);
        const uint8_t end = (sub == 0U) ? n : (uint8_t) (start + 1U);
        uint8_t pos = 0U;
        for (uint8_t i = start; i < end; i++) {
            ctx->response_buf[pos++] = entries[i].qualifier;
            ctx->response_buf[pos++] = (uint8_t) (entries[i].code >> 8);
            ctx->response_buf[pos++] = (uint8_t) (entries[i].code & 0xFFU);
        }
        ctx->response_len = pos;
    }
    else {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
    }
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

#endif /* IOLINK_FEATURE_EVENTS */

/** @brief 以大端序将 32 位值追加到缓冲区，并推进索引。 */
void isdu_write_u32_be(uint8_t* buf, size_t* idx, uint32_t value)
{
    buf[(*idx)++] = (uint8_t) ((value >> 24) & 0xFFU);
    buf[(*idx)++] = (uint8_t) ((value >> 16) & 0xFFU);
    buf[(*idx)++] = (uint8_t) ((value >> 8) & 0xFFU);
    buf[(*idx)++] = (uint8_t) (value & 0xFFU);
}

#if IOLINK_FEATURE_ERROR_COUNT
/** @brief 以四个大端 DLL 计数器形式返回厂商错误统计索引。 */
void handle_error_stats(iolink_isdu_ctx_t* ctx)
{
    if (ctx->header.type != IOLINK_ISDU_SERVICE_TYPE_READ) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        return;
    }

    if (ctx->header.subindex != 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        return;
    }

    if (ctx->dll_ctx == NULL) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }

    iolink_dll_stats_t stats;
    iolink_dll_get_stats(ctx->dll_ctx, &stats);

    size_t idx = 0U;
    isdu_write_u32_be(ctx->response_buf, &idx, stats.crc_errors);
    isdu_write_u32_be(ctx->response_buf, &idx, stats.timeout_errors);
    isdu_write_u32_be(ctx->response_buf, &idx, stats.framing_errors);
    isdu_write_u32_be(ctx->response_buf, &idx, stats.timing_errors);
    ctx->response_len = (uint8_t) idx;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
#endif /* IOLINK_FEATURE_ERROR_COUNT */

/** @brief 返回 Direct Parameter page 2 存储（设备专用，地址 0x10-0x1F）。
 *
 * 没有绑定时返回 NULL：page 2 属于设备，不能退回共享的臆造缓冲。
 */
static uint8_t* direct_param_page2(iolink_isdu_ctx_t* ctx)
{
    return (ctx != NULL) ? ctx->direct_param_page2 : NULL;
}

/**
 * @brief 按 IO-Link V1.1.5 Figure B.5 编码过程数据长度（以字节计）。
 *
 * 不大于 2 字节时以位长度表示（BYTE=0）；更大时以字节表示（BYTE=1）。
 */
static uint8_t direct_param_encode_pd(uint8_t octets)
{
    if (octets == 0U) {
        return 0x00U;
    }
    if (octets <= 2U) {
        return (uint8_t) (octets * 8U); /* BYTE=0，长度以位计（8 或 16） */
    }
    return (uint8_t) (0x80U | (uint8_t) (octets - 1U)); /* BYTE=1，Length=octets-1 */
}

/**
 * @brief 构造 M-sequenceCapability 字节（Direct Parameter 地址 0x03，Figure B.3）。
 *
 * bit0 = 支持 ISDU，bits1-3 = OPERATE M-sequence 编码（Table A.10），
 * bits4-5 = PREOPERATE M-sequence 编码（Table A.8；此处 TYPE_0 = 0）。
 */
static uint8_t direct_param_mseq_capability(uint8_t m_seq_type, uint8_t od_width)
{
    uint8_t cap = 0x01U; /* 支持 ISDU */
    /* Table A.10 的 OPERATE 编码跟随已配置的 OD 宽度（1/2/8/32）。 */
    const uint8_t operate_code = iolink_mseq_operate_code(m_seq_type, od_width);
    cap |= (uint8_t) ((operate_code & 0x07U) << 1);
    /* 本协议栈的 PREOPERATE M-sequence 为 TYPE_0（编码 0）-> bits 4-5 = 0。 */
    return cap;
}

/** @brief 从设备信息与 DLL 状态填充 16 字节的 Direct Parameter page 1。
 *
 * @p info 由调用方保证非 NULL：没有身份就没有 Direct Parameter page 1。
 */
static void build_direct_param_page1(iolink_isdu_ctx_t* ctx, const iolink_device_info_t* info,
                                     uint8_t* page)
{
    uint8_t pd_in = 0U;
    uint8_t pd_out = 0U;
    uint8_t m_seq = 0U;
    uint8_t od_width = 0U;
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        iolink_dll_get_pd_length(dll, &pd_in, &pd_out);
        m_seq = dll->shared.c_m_seq_type;
        od_width = dll->shared.c_od_width;
    }

    (void) memset(page, 0, 16);
    /* 0x01 MasterCycleTime 是主站在启动期间写入的值。 */
    if (ctx->dll_ctx != NULL) {
        const iolink_dll_main_t* dll = ctx->dll_ctx;
        page[0x01] = dll->shared.m_master_cycle_time;
    }
    {
        uint16_t min_cyc = (ctx->dll_ctx != NULL)
                               ? (uint16_t) iolink_dll_compute_min_cycle_time(ctx->dll_ctx)
                               : (uint16_t) info->min_cycle_time;
        /* 0x00 表示 "no MinCycleTime"；否则编码时间基准 | 乘数（Table B.3）。 */
        page[0x02] = (min_cyc == 0U) ? 0U : iolink_cycle_time_encode(min_cyc);
    }
    page[0x03] = direct_param_mseq_capability(m_seq, od_width); /* M-sequenceCapability */
    /* RevisionID 在 DPP1 0x04 中按一个八位组传输，MajorRev/MinorRev 各占半字节。 */
    page[0x04] = info->revision_id;
    page[0x05] = direct_param_encode_pd(pd_in);               /* ProcessDataIn */
    page[0x06] = direct_param_encode_pd(pd_out);              /* ProcessDataOut */
    page[0x07] = (uint8_t) (info->vendor_id >> 8);            /* VendorID 高字节 */
    page[0x08] = (uint8_t) (info->vendor_id & 0xFFU);         /* VendorID 低字节 */
    page[0x09] = (uint8_t) ((info->device_id >> 16) & 0xFFU); /* DeviceID 第 2 字节 */
    page[0x0A] = (uint8_t) ((info->device_id >> 8) & 0xFFU);  /* DeviceID 第 1 字节 */
    page[0x0B] = (uint8_t) (info->device_id & 0xFFU);         /* DeviceID 第 0 字节 */
    /* 0x0C-0x0E 保留（0）；0x0F SystemCommand（W）读出为 0。 */
}

/** @brief 当前调用是否处于可安全重建 DPP1 映像的主泵上下文。
 *
 * 数据 ISR 在 `iolink_dll_shared_t::i_in_isr` 置位期间运行；独立引擎
 * （未绑定 DLL）没有 ISR 读者。重建因此只发生在主泵侧，ISR 侧永远
 * 只读稳定副本。
 */
bool dp_page1_main_context(const iolink_isdu_ctx_t* ctx)
{
    const iolink_dll_main_t* dll = ctx->dll_ctx;
    return (dll == NULL) || (dll->shared.i_in_isr == 0U);
}

/** @brief 重建 DPP1 映像并按 seqlock 发布（主泵单写者）。
 *
 * 先在本地 16 字节缓冲上完成构建，再在序号奇数窗口内覆盖共享映像，
 * 最后置偶数表示稳定。ISR 只会看到完整的旧映像或完整的新映像；
 * 整个路径不使用动态内存。
 */
static void dp_page1_refresh(iolink_isdu_ctx_t* ctx)
{
    uint8_t page[16];
    const iolink_device_info_t* info = isdu_info(ctx);

    if (info == NULL) {
        return; /* 没有身份就不生成映像；ISDU 读路径已用错误应答拒绝 */
    }
    build_direct_param_page1(ctx, info, page);
    ctx->dp_page1_seq = (uint8_t) (ctx->dp_page1_seq | 1U);
    IOLINK_FENCE(); /* 先标记"更新中"，再写映像 */
    (void) memcpy(ctx->dp_page1, page, sizeof(page));
    ctx->dp_page1_src = ctx->dll_ctx;
    ctx->dp_page1_info = ctx->device_info;
    IOLINK_FENCE(); /* 映像写完后才发布为稳定 */
    ctx->dp_page1_seq = (uint8_t) (ctx->dp_page1_seq + 1U);
}

/** @brief 主泵侧：映像失效时重建。
 *
 * 失效标记（@ref iolink_isdu_dp_page1_invalidate 、初始化）总是触发重建。
 * MasterCycleTime 是主站运行期唯一可写的 DPP1 输入，这里额外比较一次
 * 该字节，使主泵读路径不依赖每个写入点都记得加失效标记；其余输入
 * （PD 长度、M-sequence 配置、设备标识）由失效标记覆盖。
 */
void dp_page1_ensure(iolink_isdu_ctx_t* ctx)
{
    const iolink_dll_main_t* dll = ctx->dll_ctx;
    bool stale = ((ctx->dp_page1_seq & 1U) != 0U);

    if (isdu_info(ctx) == NULL) {
        return; /* 未绑定身份（或绑定未初始化）：没有可发布的映像 */
    }
    if ((ctx->dp_page1_src != ctx->dll_ctx) || (ctx->dp_page1_info != ctx->device_info)) {
        stale = true; /* 绑定/重绑上下文：映像必须按新上下文重建 */
    }
    if ((dll != NULL) && (ctx->dp_page1[0x01] != dll->shared.m_master_cycle_time)) {
        stale = true;
    }
    if (stale) {
        dp_page1_refresh(ctx);
    }
}

void iolink_isdu_dp_page1_invalidate(iolink_isdu_ctx_t* ctx)
{
    if (ctx == NULL) {
        return;
    }
    /* 主泵上下文立即重建，保证下一次 ISR 页读看到一致的新映像；
     * ISR 侧（理论上不会调用本函数）只标记失效，绝不重建整页。 */
    if (dp_page1_main_context(ctx)) {
        dp_page1_refresh(ctx);
    }
    else {
        ctx->dp_page1_seq = (uint8_t) (ctx->dp_page1_seq | 1U);
    }
}

uint8_t iolink_isdu_direct_param_page1_octet(iolink_isdu_ctx_t* ctx, uint8_t addr)
{
    if ((ctx == NULL) || (addr >= sizeof(ctx->dp_page1))) {
        return 0U;
    }

    /* 主泵侧按需刷新映像；ISR 侧绝不重建整页。 */
    if (dp_page1_main_context(ctx)) {
        dp_page1_ensure(ctx);
    }

    /* seqlock 读：读序号 → 取字节 → 再读序号校验；最多 3 次。
     * 序号加载与映像读取之间、映像读取与序号复读之间各有一个屏障：
     * 映像字节不会被重排到序号检查之外，复读也不会读到旧序号。 */
    const volatile uint8_t* image = ctx->dp_page1;
    for (uint8_t attempt = 0U; attempt < 3U; attempt++) {
        const uint8_t seq = ctx->dp_page1_seq;
        IOLINK_FENCE();
        if ((seq & 1U) != 0U) {
            continue; /* 主泵正在更新，或映像已失效 */
        }
        const uint8_t value = image[addr];
        IOLINK_FENCE();
        if (ctx->dp_page1_seq == seq) {
            return value;
        }
    }
    return 0U;
}

bool iolink_isdu_dp_page1_read_range(iolink_isdu_ctx_t* ctx, uint8_t addr, uint8_t* out,
                                     uint8_t len)
{
    if ((ctx == NULL) || (out == NULL)) {
        return false;
    }
    if (len == 0U) {
        return true;
    }
    /* 主泵侧按需刷新；ISR 侧绝不重建整页。 */
    if (dp_page1_main_context(ctx)) {
        dp_page1_ensure(ctx);
    }

    const volatile uint8_t* image = ctx->dp_page1;
    for (uint8_t attempt = 0U; attempt < 3U; attempt++) {
        const uint8_t seq = ctx->dp_page1_seq;
        IOLINK_FENCE();
        if ((seq & 1U) != 0U) {
            continue; /* 主泵正在更新，或映像已失效 */
        }
        for (uint8_t i = 0U; i < len; i++) {
            const uint16_t a = (uint16_t) addr + (uint16_t) i;
            out[i] = (a < (uint16_t) sizeof(ctx->dp_page1)) ? image[a] : 0U;
        }
        IOLINK_FENCE();
        if (ctx->dp_page1_seq == seq) {
            return true; /* 整段来自同一代 */
        }
    }
    for (uint8_t i = 0U; i < len; i++) {
        out[i] = 0U;
    }
    return false;
}

/** @brief 读/写 Direct Parameter page 1（只读）与 page 2（设备专用）。 */
void handle_direct_parameters(iolink_isdu_ctx_t* ctx)
{
    bool page2 = (ctx->header.index == IOLINK_IDX_DIRECT_PARAMETERS_2);
    uint8_t sub = ctx->header.subindex;
    uint8_t* page2_storage = direct_param_page2(ctx);

    if ((page2_storage == NULL) && page2) {
        /* 没有绑定 page 2 存储：该对象不可用（写入不再改任何状态）。 */
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }

    if (ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_WRITE) {
        if (!page2) {
            /* Page 1 为只读。 */
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        }
        else if ((isdu_access_locks(ctx) & IOLINK_LOCK_PARAM) != 0U) {
            /* Table B.2.4：Parameter 访问锁禁止对 page 2 的写。 */
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        }
        else if (sub == 0U) {
            size_t n = ctx->buffer_idx;
            if (n > 16U) {
                n = 16U;
            }
            (void) memcpy(page2_storage, ctx->buffer, n);
            ctx->response_len = 0U;
        }
        else if ((sub <= 16U) && (ctx->buffer_idx >= 1U)) {
            page2_storage[sub - 1U] = ctx->buffer[0];
            ctx->response_len = 0U;
        }
        else {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        }
    }
    else {
        uint8_t page[16];
        if (page2) {
            (void) memcpy(page, page2_storage, sizeof(page));
        }
        else {
            const iolink_device_info_t* info = isdu_info(ctx);
            if (info == NULL) {
                /* 没有设备身份时 DPP1 不可用（其余标识索引同样如此），
                 * 不能退回臆造的 VendorID/RevisionID。 */
                isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
                return;
            }
            /* 主泵路径直接用同一个构建器（单一口径）；RAM 映像只服务
             * 数据 ISR 的页读快路径。 */
            build_direct_param_page1(ctx, info, page);
        }

        if (sub == 0U) {
            (void) memcpy(ctx->response_buf, page, sizeof(page));
            ctx->response_len = sizeof(page);
        }
        else if (sub <= 16U) {
            ctx->response_buf[0] = page[sub - 1U]; /* 未实现的字节读出为 0 */
            ctx->response_len = 1U;
        }
        else {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        }
    }
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
