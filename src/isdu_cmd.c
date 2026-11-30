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
/** @brief 写 DeviceAccessLocks 参数（索引 0x000C）；读投影在 producer 里。 */
void handle_access_locks(iolink_isdu_ctx_t* ctx)
{
    /* B.2.4：仅允许通过 Subindex 0 访问 DeviceAccessLocks。 */
    if (ctx->header.subindex != 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        return;
    }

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
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
#endif /* IOLINK_FEATURE_ACCESS_LOCKS */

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
    isdu_build_direct_param_page1(ctx, info, page);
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

/** @brief 写 Direct Parameter page 2（设备专用）；读投影在 producer 里。 */
void handle_direct_parameters(iolink_isdu_ctx_t* ctx)
{
    const bool page2 = (ctx->header.index == IOLINK_IDX_DIRECT_PARAMETERS_2);
    const uint8_t sub = ctx->header.subindex;
    uint8_t* page2_storage = ctx->direct_param_page2;

    if ((page2_storage == NULL) && page2) {
        /* 没有绑定 page 2 存储：该对象不可用（写入不再改任何状态）。 */
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }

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
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}
