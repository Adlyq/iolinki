/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#include "iolinki/isdu.h"
#include "iolinki/internal/dll_main.h"
#include "od_internal.h"
#include "iolinki/iolink.h"
#include "iolinki/events.h"
#include "iolinki/device_info.h"
#include "iolinki/data_storage.h"
#include <string.h>
#include <stdint.h>
#include "isdu_internal.h"

/**
 * @file isdu_ds.c
 * @brief ISDU 数据存储与 OD 表项服务。
 *
 * 数据存储上传/下载索引、DS 访问权限判定，以及应用对象
 * 字典表项（标准或扩展索引）的读写应答。
 */

/* -------------------------------------------------------------------------
 * 数据存储服务
 * ------------------------------------------------------------------------- */

#if IOLINK_FEATURE_DATA_STORAGE
/** @brief DS 写 subindex 0：旧的镜像恢复，或按只读拒绝。 */
static void isdu_ds_write_sub0(iolink_isdu_ctx_t* ctx, iolink_ds_ctx_t* ds)
{
    if (isdu_cap(ctx, IOLINK_CAP_DS_LEGACY_SUB0)) {
        /* Table 100：Data Storage 锁生效时整镜像恢复同样被拒绝，
           不能绕过 DS_Command 的锁判定。 */
        if ((ds->access_locks & IOLINK_LOCK_DS) != 0U) {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
            return;
        }
        /* V1.1 之前的整镜像载荷（兼容位 IOLINK_CAP_DS_LEGACY_SUB0）。 */
        const int rc = iolink_ds_apply_image(ds, ctx->buffer, ctx->buffer_idx);
        if (rc != 0) {
            isdu_respond_error(ctx, (rc == -1) ? IOLINK_ISDU_ERROR_PARAM_SET_INVALID
                                               : IOLINK_ISDU_ERROR_PARAM_INCONSISTENT);
        }
        else {
            ctx->response_len = 0U; /* 写入已确认 */
        }
        return;
    }
    (void) ds;
    /* Table B.10：整条记录为只读；只有 DS_Command（subindex 1）
       可写。 */
    isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
}

/** @brief DS 写 subindex 1：DS_Command。 */
static void isdu_ds_write_command(iolink_isdu_ctx_t* ctx, iolink_ds_ctx_t* ds)
{
    if (ctx->buffer_idx == 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
        return;
    }
    const uint16_t locks = isdu_access_locks(ctx);
    const int ret = iolink_ds_handle_ds_command(ds, ctx->buffer[0], locks);
    if (ret == 0) {
        ctx->response_len = 0U;
    }
    else {
        isdu_respond_error(ctx, isdu_ds_result_error(ret, IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL));
    }
}

/** @brief 写数据存储索引（sub 0 旧镜像恢复 / sub 1 DS_Command）；读投影在 producer 里。 */
static void handle_data_storage(iolink_isdu_ctx_t* ctx)
{
    iolink_ds_ctx_t* ds = ctx->ds_ctx;
    const uint8_t sub = ctx->header.subindex;

    if (ds == NULL) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }

    /* State_Property 与 DS_Command 的锁判定使用同一份锁状态（Table 100）。 */
    iolink_ds_apply_access_locks(ds, isdu_access_locks(ctx));

    if (sub == 0U) {
        isdu_ds_write_sub0(ctx, ds);
    }
    else if (sub == 1U) {
        isdu_ds_write_command(ctx, ds);
    }
    else {
        /* Table B.10：subindex 02-05 为只读。 */
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
    }

    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

#endif /* IOLINK_FEATURE_DATA_STORAGE */

#if IOLINK_FEATURE_DATA_STORAGE
/**
 * @brief 10.6.11 / SDCI_TC_0325/0326：参数写入在活动的块上传期间
 * 被锁定，参数读取在活动的块下载期间被锁定。
 * SystemCommand 与 DataStorageIndex 仍可访问。
 *
 * @return 当已产生否定应答时返回 true。
 */
bool isdu_reject_ds_access(iolink_isdu_ctx_t* ctx)
{
    const uint16_t index = ctx->header.index;
    if ((ctx->ds_ctx == NULL) || (index == IOLINK_IDX_SYSTEM_COMMAND) ||
        (index == IOLINK_IDX_DATA_STORAGE) || (index == IOLINK_IDX_DIRECT_PARAMETERS_1) ||
        (index == IOLINK_IDX_DIRECT_PARAMETERS_2)) {
        return false;
    }
    const iolink_ds_ctx_t* ds = ctx->ds_ctx;
    const bool blocked = ((ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_WRITE) &&
                          (ds->state == IOLINK_DS_STATE_UPLOADING)) ||
                         ((ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_READ) &&
                          (ds->state == IOLINK_DS_STATE_DOWNLOADING));
    if (!blocked) {
        return false;
    }
    isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SERVICE_NOT_AVAIL_DEV_CTRL);
    return true;
}
#endif /* IOLINK_FEATURE_DATA_STORAGE */

/* -------------------------------------------------------------------------
 * 索引路由与标准分发
 * ------------------------------------------------------------------------- */

/** @brief SystemCommand 索引：只写的命令字节。
 *
 * 读请求由表项访问标志在 @ref isdu_entry_allowed 中拒绝，因此这里只
 * 处理写入。SystemCommand 是单八位组对象：零长度回 VAL_LEN_UNDRUN，
 * 多字节回 VAL_LEN_OVRRUN，都不执行任何命令（无副作用）。 */
static void isdu_handle_system_command_index(iolink_isdu_ctx_t* ctx)
{
    if (ctx->buffer_idx == 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_VAL_LEN_UNDRUN);
        return;
    }
    if (ctx->buffer_idx > 1U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN);
        return;
    }
    handle_system_command(ctx, ctx->buffer[0]);
}

/**
 * @brief 表项级访问控制：方向、访问锁与子索引上界。
 *
 * @return 允许继续处理时返回 true；否则已产生否定应答。
 */
static bool isdu_entry_allowed(iolink_isdu_ctx_t* ctx, const od_entry_view_t* view)
{
    /* 方向必须走视图访问器：应用 HANDLER 表项的 access 只承载锁策略，
       方向由 callbacks 推导，直接读 access 会把它们全部当成无方向而拒绝。 */
    const uint8_t access = od_view_access(view);

    if (ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_WRITE) {
        if ((access & IOLINK_OD_ACCESS_WRITE) == 0U) {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
            return false;
        }
        /* B.2.4：Parameter（写）访问锁保护所有标记了 LOCK_PARAM 的对象。 */
        if (((access & IOLINK_OD_ACCESS_LOCK_PARAM) != 0U) &&
            ((isdu_access_locks(ctx) & IOLINK_LOCK_PARAM) != 0U)) {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
            return false;
        }
    }
    /* 值核心（iolink_od_read_value/iolink_od_write_value）也会检查方向。
       两处都拒绝同一方向，且都用 0x23 应答：这是刻意的双重保险，不是
       冗余——ISDU 层还覆盖不经过值核心的内建处理器，值核心则保护非 ISDU
       的调用者。删除其中任一处都会缩小覆盖面。 */
    else if ((access & IOLINK_OD_ACCESS_READ) == 0U) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_NOT_ACCESSIBLE);
        return false;
    }

    if (!od_view_subindex_allowed(view, ctx->header.subindex)) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_SUBINDEX_NOT_AVAIL);
        return false;
    }
    return true;
}

/** @brief 通过表项读/写一个参数值（标签对象或应用后端）。 */
static void isdu_serve_od_value(iolink_isdu_ctx_t* ctx, const iolink_od_entry_t* entry)
{
    iolink_od_ctx_t od;
    od.app = ctx->od;
    od.self_ref = ctx->od_self_ref;

    if (ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_WRITE) {
#if IOLINK_FEATURE_DATA_STORAGE
        /* 块下载期间 DS 参数先暂存；ParamDownloadEnd 先对整份镜像做
           无副作用预校验，全部通过后再逐条写入并持久化（10.3.2）。
           这不是跨参数事务：NVM 写入失败仍可能留下已生效的前缀记录。 */
        if (((entry->storage & IOLINK_OD_STORAGE_DS) != 0U) && (ctx->ds_ctx != NULL) &&
            iolink_ds_downloading(ctx->ds_ctx)) {
            const iolink_result_t staged = iolink_ds_stage_param(
                ctx->ds_ctx, entry->index, ctx->header.subindex, ctx->buffer, ctx->buffer_idx);
            if (!iolink_result_succeeded(staged)) {
                isdu_respond_result(ctx, staged);
                return;
            }
            ctx->response_len = 0U;
            ctx->response_idx = 0U;
            ctx->state = ISDU_STATE_RESPONSE_READY;
            return;
        }
#endif
        const iolink_result_t result =
            iolink_od_write_value(&od, entry, ctx->header.subindex, ctx->buffer, ctx->buffer_idx);
        if (!iolink_result_succeeded(result)) {
            isdu_respond_result(ctx, result);
            return;
        }
        ctx->response_len = 0U;
    }
    else {
        const iolink_result_t result = iolink_od_read_value(&od, entry, ctx->header.subindex,
                                                            ctx->response_buf, ctx->response_size);
        if (!iolink_result_succeeded(result)) {
            isdu_respond_result(ctx, result);
            return;
        }
        ctx->response_len = (uint8_t) result.len;
    }
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

/** @brief 把内建 producer 的读结果发布为 ISDU 肯定应答。 */
static void isdu_serve_builtin(iolink_isdu_ctx_t* ctx, const od_table_row_t* row)
{
    const iolink_result_t result =
        isdu_builtin_read(ctx, row, ctx->header.subindex, ctx->response_buf, ctx->response_size);

    if (!iolink_result_succeeded(result)) {
        isdu_respond_result(ctx, result);
        return;
    }
    /* producer 报告对象的完整值长；应答缓冲放不下时按缓冲容量截断，与标识
       字符串/多元素数组在此容量下的既有行为一致。 */
    ctx->response_len = (result.len > ctx->response_size) ? ctx->response_size : result.len;
    ctx->response_idx = 0U;
    ctx->state = ISDU_STATE_RESPONSE_READY;
}

/**
 * @brief 索引服务入口：值走 OD 核心，标准内建对象的读走唯一 producer。
 *
 * 方向与子索引检查在 @ref isdu_entry_allowed 中先执行。`handler == NONE`
 * 的应用表项走 OD 值核心；其余都是标准行，读请求由
 * @ref isdu_builtin_read 统一投影，写请求仍交给各自的服务处理器——内建可写
 * 对象（SystemCommand、DataStorage、DeviceAccessLocks、DirectParameters_2）
 * 是服务而不是值，写逻辑不在 producer 里。
 */
void isdu_serve_entry(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex)
{
    od_entry_view_t view;

    if (!od_find_view(ctx->od, index, subindex, &view)) {
        isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
        return;
    }
    if (!isdu_entry_allowed(ctx, &view)) {
        return;
    }

    const iolink_od_handler_t handler = od_view_handler(&view);

    if (handler == IOLINK_OD_HANDLER_NONE) {
        /* 标准行恒带内建 handler，走到值核心的只可能是应用表项；表被
         * 破坏时（标准行缺 handler）显式报错，不解引用空指针。 */
        if (view.app == NULL) {
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
            return;
        }
        isdu_serve_od_value(ctx, view.app);
        return;
    }

    if (ctx->header.type == IOLINK_ISDU_SERVICE_TYPE_WRITE) {
        /* 写是服务而不是值：仍走各自的服务处理器，不复制写逻辑。 */
        if (handler == IOLINK_OD_HANDLER_DIRECT_PARAM_2) {
            handle_direct_parameters(ctx);
        }
        else if (handler == IOLINK_OD_HANDLER_SYSTEM_COMMAND) {
            isdu_handle_system_command_index(ctx);
        }
        else if (handler == IOLINK_OD_HANDLER_DATA_STORAGE) {
#if IOLINK_FEATURE_DATA_STORAGE
            handle_data_storage(ctx);
#else
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif
        }
        else if (handler == IOLINK_OD_HANDLER_ACCESS_LOCKS) {
#if IOLINK_FEATURE_ACCESS_LOCKS
            handle_access_locks(ctx);
#else
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
#endif
        }
        else {
            /* 只读内建对象的写请求已由 isdu_entry_allowed 以 0x23 拒绝。 */
            isdu_respond_error(ctx, IOLINK_ISDU_ERROR_WRITE_PROTECTED);
        }
        return;
    }

    isdu_serve_builtin(ctx, view.row);
}
