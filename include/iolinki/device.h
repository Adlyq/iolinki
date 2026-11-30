/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

#ifndef IOLINK_DEVICE_H
#define IOLINK_DEVICE_H

#include "iolinki/config.h"

#include "iolinki/application.h"
#include "iolinki/capability.h"
#include "iolinki/data_storage.h"
#include "iolinki/device_info.h"
#include "iolinki/internal/dll_ctx.h"
#include "iolinki/iolink.h"
#include "iolinki/od.h"
#include "iolinki/phy.h"
#include "iolinki/workspace.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iolinki/types.h"
IOLINK_ASSUME_NONNULL_BEGIN

/**
 * @file device.h
 * @brief IO-Link 设备应用层 API。
 *
 * IO-Link 设备的顶层入口点。它把物理层、数据链路层、
 * 设备标识、参数和应用回调整合在单个不透明上下文之后，
 * 并提供应用所使用的生命周期、过程数据及自省
 * （introspection）函数。
 */

/* -------------------------------------------------------------------------
 * 集成检查清单（双泵传输）
 *
 * 必需的调用：
 *  - iolink_device_init() 调用一次；应用拥有该上下文对象。
 *  - 按返回值驱动主泵：`iolink_device_process()` 返回 `IOLINK_PUMP_NOW`
 *    时立刻再调一次（排空），否则按返回值（相对毫秒）或外部唤醒决定
 *    何时再调。它必须是唯一的主上下文调用者（不允许第二个任务调用该 API）。
 *  - 从 PHY 数据中断中调用 iolink_device_process_isr()，并按它的返回值
 *    （true = 产生了主上下文工作）唤醒主泵任务。
 *  - 当 PHY 提供可选的 Timer A/Timer B 钩子时，将这些中断
 *    转发给 iolink_dll_on_rx_timeout() / iolink_dll_on_stack_tick()
 *    （在 dll.h 中声明）。Timer B 授权未到时 `iolink_device_process()`
 *    返回 `IOLINK_PUMP_FOREVER`：端口应在自己的 tick ISR 里唤醒任务。
 *
 * 由 iolink_device_process() 自动服务：
 *  - DLL 帧分发、ISDU 服务、时序监视和诊断；
 *  - ISDU 传输空闲时的 iolink_events_process() 和 iolink_ds_process()
 *    （device_service_events_and_ds()）。
 *
 * 仍由应用驱动：
 *  - iolink_ds_check()：它需要主站的 DS 校验和，协议栈
 *    无法自行获取。
 *
 * 普通应用只需要此头文件以及上面的两个 ISR 钩子；
 * dll.h 是高级/移植接口。
 * ------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * 所有权与生命周期约定
 *
 * 对象                       | 所有者          | 生命周期 / 访问规则
 * ---------------------------+-----------------+---------------------------------------------
 * iolink_device_config_t     | application     | 必须比上下文存活更久
 *  .phy (vtable)             | application/PHY | 指针；vtable 在 ctx 生命周期内有效；
 *                            |                 | 回调首个参数是 `app->self`
 *  .stack                    | application     | 指针；初始化时读入上下文，须存活更久
 *  .app                      | application     | trait（self + 回调）保持有效；
 *                            |                 | self 传给 time/log/OD/on_* 全部钩子
 *  .app->time_us             | application     | 单调递增、非阻塞、ISR 安全
 *  .app->log_write           | application     | 主服务上下文调用；启用
 *                            |                 | IOLINK_LOG_ENABLE_ISR 时须 ISR 安全
 *  .device_info              | application     | 指针，必须提供；静态标识数据
 * iolink_device_ctx_t        | application     | 每个链路一个实例；一个主上下文
 *                            |                 | 调用者加数据 ISR
 * PD data (pd_input_update)  | application     | 调用期间借用；内部复制到
 *                            |                 | 应答缓冲区
 * PD data (on_pd_input)      | application     | 借用已填充的缓冲区；返回值是
 *                            |                 | PD 有效标志（回调 profile）
 * PD buffer (pd_output_read) | caller          | 由调用填充；调用方拥有
 * rx_frame() return value    | PHY             | 借用至下一次 rx_frame()
 * tx_frame() data            | library         | 有效至传输完成
 * ------------------------------------------------------------------------- */

/**
 * @defgroup iolinki_device 设备应用层
 * @brief 顶层 IO-Link 设备上下文、生命周期和过程数据 API。
 * @{
 */

/**
 * @brief `iolink_device_process()` 返回值：现在就有可立即推进的工作。
 *
 * 调用方应立即再调用一次，不要睡眠。
 */
#define IOLINK_PUMP_NOW ((uint32_t) 0U)

/**
 * @brief `iolink_device_process()` 返回值：没有工作也没有软件截止时间。
 *
 * 可以阻塞到外部唤醒（数据中断、PHY 唤醒/故障中断、Timer B 节拍），
 * 或端口自行设定的轮询上限。
 */
#define IOLINK_PUMP_FOREVER ((uint32_t) 0xFFFFFFFFU)

/** @brief 返回以微秒为单位的单调时间戳的回调。
 *  @param self 应用上下文（`iolink_device_app_t::self`）。
 *  @return 当前时间，单位为微秒。
 *  @note 主循环和数据 ISR 都会调用它，因此它必须是非阻塞
 *        且 ISR 安全的。 */
typedef uint64_t (*iolink_device_time_us_fn)(iolink_app_t* IOLINK_NULLABLE self);

/**
 * @brief 初始化时提供的设备配置。
 *
 * 汇总 PHY 驱动、协议栈设置、应用钩子、设备标识、
 * 数据存储后端和平台集成回调。
 */
typedef struct
{
    const iolink_phy_api_t* IOLINK_NONNULL
        phy; /**< 物理层驱动 API，必须比上下文存活更久：帧处理期间仍读它。
   回调的首个参数是应用实例 `app->self`（设备早期初始化用 `config->app->self`，
   绑定后从 `shared.c_clock.self_ref` 读同一单元），vtable 本身不携带上下文。
   为 NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_NULL`。 */
    const iolink_stack_config_t* IOLINK_NONNULL stack; /**< 协议栈行为配置；必须比上下文存活更久。为
                                             NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_NULL`。 */
    const iolink_device_app_t* IOLINK_NONNULL
        app; /**< 应用 trait：实例指针与生命周期/PD/时钟/日志回调
   的唯一来源，必须比上下文存活更久（帧处理与
   应用回调期间仍读它）。`app` 为
   NULL 时初始化返回 `IOLINK_DEVICE_INIT_ERR_APP`；
   `app->time_us` 为 NULL 时返回
   `IOLINK_DEVICE_INIT_ERR_TIME`。 */
    const iolink_device_info_t* IOLINK_NONNULL
        device_info; /**< 静态设备标识数据，必须提供（设备没有默认身份）；
           为 NULL 时初始化返回
           `IOLINK_DEVICE_INIT_ERR_DEVICE_INFO`。 */
#if IOLINK_FEATURE_DATA_STORAGE
    iolink_ds_flag_persist_fn IOLINK_NULLABLE ds_flag_persist; /**< 持久化 DS_UPLOAD_FLAG（NULL =
                                                    RAM-only）； 回调收到 `app->self`。 */
#endif
    iolink_log_level_t log_level;                  /**< 运行时日志阈值；IOLINK_LOG_LEVEL_SILENT（0）
                                                        表示不输出。 */
    const iolink_od_app_t* IOLINK_NULLABLE od;     /**< 应用对象字典（可选；设备专用索引与参数值的
                                            唯一扩展入口）。 */
    iolink_workspace_t* IOLINK_NULLABLE workspace; /**< 可选的传输 scratch 工作区。NULL 表示使用
                                        上下文内嵌的 fallback 存储；当
                                        `IOLINK_WORKSPACE_EMBEDDED=0` 时必须提供。 */
} iolink_device_config_t;

/**
 * @brief 设备运行时上下文。
 *
 * 直接分配此对象，但只能通过 API 函数访问它。
 * 所有字段都是协议栈私有的状态。
 */
typedef struct
{
    /* 私有字段。直接分配此对象，但请使用 API 函数。 */
    iolink_dll_ctx_t dll;                 /**< 数据链路层上下文。 */
    iolink_device_info_ctx_t device_info; /**< 设备标识上下文。 */
    const iolink_device_config_t* IOLINK_NULLABLE
        config;                     /**< 配置指针；未初始化或上次初始化失败时为 NULL。 */
    bool master_lost_last;          /**< 上一次的主站丢失状态（回调边沿） */
    int phy_error;                  /**< 最近一次 PHY init 失败的原始驱动码
                                         （0 = 无失败；日志关闭时仍可读） */
    uint8_t direct_param_page2[16]; /**< Direct Parameter Page 2 存储。 */
} iolink_device_ctx_t;

/**
 * @brief iolink_device_init() 返回的结果代码。
 *
 * 负值表示初始化被拒绝。PHY 的 `init` 回调失败时统一返回
 * `IOLINK_DEVICE_INIT_ERR_PHY`，驱动自己的错误码不会混进本枚举的取值域，
 * 而是由 iolink_device_get_phy_error() 提供（默认日志是静默的）。
 */
typedef enum
{
    IOLINK_DEVICE_INIT_OK = 0,               /**< 初始化成功 */
    IOLINK_DEVICE_INIT_ERR_NULL = -1,        /**< ctx、config、phy 或 stack 为 NULL */
    IOLINK_DEVICE_INIT_ERR_MSEQ_TYPE = -2,   /**< m_seq_type 不是有效类型 */
    IOLINK_DEVICE_INIT_ERR_PD_IN_LEN = -3,   /**< pd_in_len 超出缓冲区 */
    IOLINK_DEVICE_INIT_ERR_PD_OUT_LEN = -4,  /**< pd_out_len 超出缓冲区 */
    IOLINK_DEVICE_INIT_ERR_OD_WIDTH = -5,    /**< od_width 不是 1/2/8/32 */
    IOLINK_DEVICE_INIT_ERR_OD_CAPACITY = -6, /**< od_width 超出 IOLINK_OD_MAX_SIZE */
    IOLINK_DEVICE_INIT_ERR_MSEQ_LAYOUT = -7, /**< PD/OD 长度与 M-sequence 类型不兼容 */
    IOLINK_DEVICE_INIT_ERR_TIME = -8,        /**< time_us 回调为 NULL */
    IOLINK_DEVICE_INIT_ERR_CRITICAL = -9,    /**< 平台临界区为弱默认实现 */
    IOLINK_DEVICE_INIT_ERR_PHY =
        -11, /**< PHY 能力组合不可满足（例如要求 ISR 发送却没有 `request_service`，
                  ISR/SMP 档有 TX 能力却没有 `request_service`，或构建承诺
                  `tx_busy` 却缺少该钩子），或 PHY `init` 失败
                  （原始驱动码见 iolink_device_get_phy_error()） */
    IOLINK_DEVICE_INIT_ERR_WORKSPACE = -12, /**< `IOLINK_WORKSPACE_EMBEDDED=0` 但没有提供工作区 */
    IOLINK_DEVICE_INIT_ERR_OD = -13,        /**< 应用对象字典表存在未定义/自相矛盾的配置 */
    IOLINK_DEVICE_INIT_ERR_APP = -14,       /**< 未提供应用 trait（`config->app == NULL`） */
    IOLINK_DEVICE_INIT_ERR_DEVICE_INFO =
        -15, /**< 未提供设备身份（`config->device_info == NULL`） */
    IOLINK_DEVICE_INIT_ERR_DEVICE_INFO_UNSUPPORTED =
        -16, /**< 设备身份含本构建不支持的字段：`IOLINK_FEATURE_ACCESS_LOCKS=0` 且
                  `device_info->access_locks != 0`（仅 `IOLINK_FEATURE_VALIDATE` 打开时检查，
                  因为该构建没有索引 0x000C，锁位无从修改） */
    IOLINK_DEVICE_INIT_ERR_PLAN =
        -17 /**< `IOLINK_REPLY_PLAN_SLOTS` 装不下该 M-sequence 配置的应答计划：
                 表被截断，部分状态没有应答计划（设备会停在 PREOPERATE） */
} iolink_device_init_result_t;

/**
 * @brief 根据配置初始化设备上下文。
 * @param ctx     要初始化的设备上下文。
 * @param config  要应用的配置（在 ctx 生命周期内必须保持有效）。
 * @return 成功时为 0；失败时为负的 ::iolink_device_init_result_t 值。
 *         PHY `init` 失败统一映射为 `IOLINK_DEVICE_INIT_ERR_PHY`；驱动
 *         自己的错误码用 iolink_device_get_phy_error() 读取。
 */
int iolink_device_init(iolink_device_ctx_t* ctx, const iolink_device_config_t* config);

/**
 * @brief 返回设备当前绑定的工作区。
 *
 * @param ctx 设备上下文。
 * @return 外部工作区指针；使用内嵌 fallback 存储或未初始化（含上次初始化
 *         失败）时返回 NULL。
 */
iolink_workspace_t* IOLINK_NULLABLE iolink_device_get_workspace(const iolink_device_ctx_t* ctx);

/**
 * @brief 返回最近一次 `iolink_device_init()` 中 PHY `init` 回调的原始错误码。
 *
 * 初始化失败时返回负的 `iolink_device_init_result_t`，PHY 驱动自己的负值
 * 不会混进那个枚举；需要区分"哪一步失败"时读这里（0 表示 PHY 未失败）。
 * @param ctx 设备上下文（初始化尝试用的那个）
 * @return 驱动返回的原始值，或 0
 */
int iolink_device_get_phy_error(const iolink_device_ctx_t* ctx);

/**
 * @brief 运行设备状态机的一次迭代。
 *
 * 驱动 DLL/PHY：处理待处理的帧、时序和应用事件。
 *
 * @param ctx 设备上下文
 * @return 下一次必须调用本函数的相对毫秒数：
 *         - `IOLINK_PUMP_NOW`（0）：仍有可立即推进的工作，应立即再调用一次；
 *         - `IOLINK_PUMP_FOREVER`：没有工作也没有软件截止时间，可阻塞到外部
 *           唤醒（数据中断、PHY 唤醒/故障中断、Timer B 节拍）；上下文未初始化
 *           （含上次初始化失败）时也返回此值；
 *         - 其它：向上取整的毫秒数，至少为 1。
 *
 * @note 返回值是**上限建议**而不是下限：提前唤醒并再次调用总是安全的，只是
 *       这一轮很可能又返回同一个值。端口无法提供某个中断时，可以自行把
 *       timeout 上限压到本地轮询间隔（`min(delay, poll)`），不需要库配置项。
 * @note 被 t_PD / T_WU / SIO 唤醒窗口挡住时返回**该窗口的剩余时间**，而不是
 *       `IOLINK_PUMP_NOW`（会自旋）或 `IOLINK_PUMP_FOREVER`（会睡过窗口）。
 */
uint32_t iolink_device_process(iolink_device_ctx_t* ctx);

/**
 * @brief 数据 ISR 的一次进入。
 *
 * 从 PHY 数据中断中调用：对进入的 M-sequence 进行组帧，并供给
 * 回复字节，将已完成的请求发布到由
 * iolink_device_process() 消费的邮箱。不运行任何协议逻辑。
 *
 * @param ctx 设备上下文
 * @return 本次是否产生了主上下文工作（帧完成、帧级长度拒绝、
 *         `rx_octet()` 错误，或此前 Timer A 到期尚未被取走）。端口应据此
 *         决定是否唤醒主泵任务（例如 `vTaskNotifyGiveFromISR()`）。
 *
 *         纯 TX 八位组推进、空泵、只发送主泵暂存的应答、未初始化与
 *         初始化窗口内返回 false：这些都没有需要主上下文处理的东西。
 *         该返回值是**唤醒提示**而不是"有积压"的判据——主泵是否还有活由
 *         `iolink_device_process()` 的返回值回答。
 * @note 标志是"取走即清"，因此 Timer A 在两次数据中断之间置的位不会在这里
 *       被吞掉；它由下一次调用（数据 ISR 或
 *       `iolink_device_process_isr_timeout()`）取走。
 */
bool iolink_device_process_isr(iolink_device_ctx_t* ctx);

/**
 * @brief Timer A（t_A 应答超时）中断的 ISR 侧入口。
 *
 * 转发 PHY 的应答超时定时器中断，并报告是否产生了主上下文工作。Timer A 是
 * 独立中断向量，因此需要自己的入口：如果只在数据 ISR 里取走标志，静默链路上
 * 的超时（正是 t_A 起作用的场景）就可能永远等不到下一个数据中断，主泵也就
 * 停在 `IOLINK_PUMP_FOREVER` 上。
 *
 * @param ctx 设备上下文
 * @return 已初始化上下文上恒为 true —— t_A 到期一定需要主泵消费
 *         （`timeout_errors`、COMM_TIMEOUT 诊断与响应定时器状态）；未初始化
 *         （含上次初始化失败）时返回 false。
 */
bool iolink_device_process_isr_timeout(iolink_device_ctx_t* ctx);

/**
 * @brief iolink_device_pd_input_update() 的运行期结果代码。
 *
 * 与 ::iolink_device_init_result_t 分离：这些值由发布过程产生，
 * 不表示初始化被拒绝。::IOLINK_DEVICE_PD_OK 为 0，其余为负值。
 */
typedef enum
{
    IOLINK_DEVICE_PD_OK = 0,        /**< PD 输入已发布 */
    IOLINK_DEVICE_PD_ERR_MODE = -1, /**< 回调路径已生效（`IOLINK_CAP_PD_IN_CALLBACK`） */
    IOLINK_DEVICE_PD_ERR_LEN = -2,  /**< `len` 与配置的 PD-in 长度不一致 */
    IOLINK_DEVICE_PD_ERR_BUSY = -3, /**< 没有空闲 PD-in 缓冲区（已计入 `pd_in_skips`） */
    IOLINK_DEVICE_PD_ERR_ARG = -4,  /**< 防御性兜底：ctx 或 data 为 NULL（调用方违约，不属于契约）；
                                     也用于上下文未初始化或配置已被撤销 */
} iolink_device_pd_result_t;

/**
 * @brief 更新输入过程数据（设备 -> 主站）。
 *
 * 轮询 API 与 `on_pd_input` 回调在同一次构建中共存，按应用是否
 * 提供回调在初始化时选择路径。已选择回调路径（能力位
 * `IOLINK_CAP_PD_IN_CALLBACK` 置位）时，本函数返回
 * `IOLINK_DEVICE_PD_ERR_MODE`，而不是静默覆盖回调的输出。
 *
 * @note PD 长度是初始化属性（`iolink_stack_config_t::pd_in_len`），运行期
 * 不可改变：DPP1 的 0x05/0x06 是只读通告，`@p len` 必须等于该配置长度，
 * 否则返回 `IOLINK_DEVICE_PD_ERR_LEN`。成功调用只更新缓冲区、有效性与活动索引，
 * 不修改 DPP1、MinCycleTime 或应答布局。
 *
 * @param ctx    设备上下文。
 * @param data   要发布的输入过程数据字节。
 * @param len    `@p data` 的长度（字节），必须等于配置的 PD-in 长度。
 * @param valid  过程数据当前是否有效。
 * @return ::iolink_device_pd_result_t 值。
 */
iolink_device_pd_result_t iolink_device_pd_input_update(iolink_device_ctx_t* ctx,
                                                        const uint8_t* data, size_t len,
                                                        bool valid);

/**
 * @brief 取本实例的能力位。
 * @param ctx 设备上下文。
 * @return 实例能力位掩码。
 */
iolink_caps_t iolink_device_capabilities(const iolink_device_ctx_t* ctx);

/**
 * @brief 读取最新的输出过程数据（主站 -> 设备）。
 * @param ctx        设备上下文。
 * @param[out] data  填充输出过程数据的缓冲区。
 * @param len        @p data 的大小（字节）。
 * @return 已复制的字节数（没有时为 0），出错时为负值。
 */
int iolink_device_pd_output_read(const iolink_device_ctx_t* ctx, uint8_t* data, size_t len);

#if IOLINK_FEATURE_EVENTS
/**
 * @brief 获取事件处理上下文。
 * @param ctx 设备上下文。
 * @return 指向设备事件上下文的指针；未初始化（含上次初始化失败）时为 NULL。
 */
iolink_events_ctx_t* IOLINK_NULLABLE iolink_device_get_events_ctx(iolink_device_ctx_t* ctx);
#endif

#if IOLINK_FEATURE_DATA_STORAGE
/**
 * @brief 获取数据存储上下文。
 * @param ctx 设备上下文。
 * @return 指向设备数据存储上下文的指针；未初始化（含上次初始化失败）时为 NULL。
 */
iolink_ds_ctx_t* IOLINK_NULLABLE iolink_device_get_ds_ctx(iolink_device_ctx_t* ctx);
#endif

/**
 * @brief 取得完整的对象字典值访问视图。
 *
 * 单一入口：调用方不再自行拼装 `iolink_od_ctx_t`（那需要知道应用表与实例
 * 单元分别来自哪里）。返回的是**引用视图**：`app` 指向配置里的应用表，
 * `self_ref` 指向设备唯一本体单元 `config->app->self`，不复制任何值，也不
 * 新增常驻副本。
 *
 * @param ctx 设备上下文（未初始化或已失败初始化的上下文没有可访问状态）。
 * @param[out] out 接收视图；失败时被清零，读不出看似有效的半绑定对象。
 * @return 0 成功；`IOLINK_RESULT_INVALID` 表示 @p ctx / @p out 为 NULL 或
 *         上下文尚未成功初始化（含失败后重新初始化失败）。
 *         `IOLINK_RESULT_NOT_HANDLED` 表示该设备没有应用对象字典
 *         （`config->od == NULL`），此时没有可复位的应用表项。
 */
int iolink_device_get_od_ctx(const iolink_device_ctx_t* ctx, iolink_od_ctx_t* out);

/**
 * @brief 读取一个 OD 对象的值（设备级入口）。
 *
 * 覆盖应用对象与标准内建对象，解析优先级与 ISDU 一致（唯一判定点是
 * `od_find_view()`）：规范固定索引的标准表行优先，设备专用索引与
 * 0x0018-0x001A 标签索引应用表优先。标准内建对象的字节由 ISDU 应答使用的
 * 同一取值实现产生，因此两条入口逐字节一致；线上格式为 IO-Link 大端。
 *
 * 这是主上下文（非 ISR）接口：标准内建对象的投影会读取 DLL/事件/DS 状态，
 * 并在有同步副作用时（DeviceAccessLocks 的 DS 锁缓存、DataStorage 记录的
 * 刷新）执行与 ISDU 相同的更新，不能在数据 ISR 中调用。
 *
 * 与 ISDU 的差别只在事务门控：DS 块上传/下载进行中的 `0x22` 保护的是主站
 * 事务，只作用于 ISDU 请求；本地读取是应用侧访问，不受该门控影响。
 *
 * 调用方不必先取得 OD 视图，也不必自行拼装上下文；内部使用设备唯一的
 * self 单元引用，不复制任何状态。
 *
 * @param ctx      设备上下文。
 * @param index    ISDU 索引。
 * @param subindex ISDU 子索引；超出表项 `max_subindex`（内建对象按其标准
 *                 子索引范围）时返回 0x12。
 * @param[out] out 接收线上字节的缓冲区。
 * @param cap      @p out 的容量。
 * @return 成功时 `len` 为实际输出字节数。`IOLINK_RESULT_INVALID` 表示
 *         @p ctx 为 NULL、尚未成功初始化、@p out 为 NULL，或标准内建对象的
 *         完整值长超过 @p cap（不静默截断）；`IOLINK_RESULT_NOT_HANDLED`
 *         表示该索引不在两张表里（没有应用 OD 时标准内建对象仍可读）。RO/WO 方向、子索引与
 *         长度/范围错误沿用共享值核心与 ISDU 的结果模型（0x23/0x12/0x11/0x33/0x30）。
 */
iolink_result_t iolink_device_od_read(const iolink_device_ctx_t* ctx, uint16_t index,
                                      uint8_t subindex, uint8_t* out, size_t cap);

/**
 * @brief 写入一个应用 OD 参数的值（设备级入口）。
 *
 * 只写应用表项（含应用拥有的标签项），与 ISDU 值写入共用同一核心。标准
 * 内建对象不在此代理：它们要么只读，要么可写但**是服务而不是值**——
 * SystemCommand、DataStorage、DeviceAccessLocks 与 DirectParameters_2 由各自
 * 的服务入口（ISDU 写请求或 `iolink_isdu_execute_system_command()`）执行，
 * 带有长度/子索引/锁等协议规则，不能当成一次值写入。因此标准索引在这里
 * 返回 `IOLINK_RESULT_NOT_HANDLED`，与“索引不存在”同一语义。
 *
 * 与 @ref iolink_device_od_read 相同的应用表查找与结果契约。本地写直接更新
 * 当前应用值，不因主站 Parameter 锁或 DS 块下载暂存状态被拒绝；方向、
 * `validate` 钩子与后端 `on_change` 照常执行。成功时 `len` 为 0，不把
 * 请求长度当作成功写返回长度。
 *
 * @param ctx      设备上下文。
 * @param index    ISDU 索引。
 * @param subindex ISDU 子索引。
 * @param data     线上字节。@p len 为 0 时可为 NULL（空值写入）；@p len 大于 0
 *                 时必须非 NULL，否则返回 `IOLINK_RESULT_INVALID`。
 * @param len      @p data 的字节数。
 * @return 成功时 `len` 为 0；失败语义同 @ref iolink_device_od_read 的说明。
 */
iolink_result_t iolink_device_od_write(const iolink_device_ctx_t* ctx, uint16_t index,
                                       uint8_t subindex, const uint8_t* IOLINK_NULLABLE data,
                                       size_t len);

/**
 * @brief 获取当前 DLL 状态。
 * @param ctx 设备上下文。
 * @return 当前数据链路层状态。
 */
iolink_dll_state_t iolink_device_get_state(const iolink_device_ctx_t* ctx);

/**
 * @brief 主站是否已静默达到配置的周期数。
 * @param ctx 设备上下文。
 * @return 在主站被视为丢失期间为 true（应用提示；DLL
 *         状态不会改变）。
 */
bool iolink_device_master_lost(const iolink_device_ctx_t* ctx);

/**
 * @brief 主泵被饿住了多少个 MasterCycle。
 *
 * 等于"ISR 已服务的周期数 − 主泵已记账的周期数"。RTOS 下用它判断任务是否
 * 被更高优先级任务或过长临界区挤掉：稳态应为 0，持续增长说明主泵没拿到
 * CPU，此时线上应答仍然正确（由 ISR 负责），但事件窗口、master-lost 判定
 * 与应用回调都会滞后。
 *
 * `i_isr_cycle_served` 是一次性标志，只能表达"至少服务过一个周期"，无法
 * 回答"饿住了多久"；因此另有 `i_isr_cycles_total` 自由计数（32 位，在
 * 0.4 ms 周期下约 19 天回绕）与主上下文自己的已消费值做无符号差值。
 *
 * @param ctx 设备上下文
 * @return 错过的周期数（0 表示主泵跟得上）
 */
uint32_t iolink_device_service_lag(const iolink_device_ctx_t* ctx);

/**
 * @brief 应用侧复位请求的动作选择。
 *
 * 与主站通过 SystemCommand 0x82/0x83 触发复位不同，本接口由**应用自己**调用
 * （本地按钮长按、上位机工具、`on_change` 里发现参数需要整体回退等），因此
 * 不经过 ISDU。
 *
 * @note 复位**不会立即执行**：它被登记为一个延迟动作，在累计 3 个被服务的
 *       MasterCycle（内部常量 `IOLINK_DEFERRED_CYCLES`）之后才生效。这与
 *       Back-to-box 的做法一致，也是必需的——请求可能来自 `on_change`，那时
 *       ISDU 应答还在传输途中，立刻改写会让主站读到半旧半新的参数集。
 * @note 推论：**链路没有主站时动作会一直待执行**。设备上电就要回到默认值的
 *       场景必须在初始化时直接写参数（或调用 `iolink_ds_factory_reset()`），
 *       不要指望本接口——那时还没有 MasterCycle 可计数。
 */
typedef enum
{
    /**
     * @brief 只复位参数值，不触碰 DS 上传标志与诊断。
     *
     * 用于"恢复到出厂默认值，但不需要主站重新下载"的场景（例如设备在
     * 出厂测试后清空试产参数）。
     */
    IOLINK_APP_RESET_VALUES = 0,

    /**
     * @brief 复位参数值并请求主站上传（置位 DS_UPLOAD_FLAG）。
     *
     * 用于"本地改了参数，需要主站把当前参数集备份起来"的场景（teach-in、
     * 本地示教按钮）。`IOLINK_LOCK_DS` 生效时只置位标志、不发布
     * DS_UPLOAD_REQ 事件（Table 100），解锁后由设备泵补发。
     *
     * @note 需要 Data Storage 引擎；`IOLINK_FEATURE_DATA_STORAGE=0` 的构建里
     *       标志不存在，登记会失败（-1）而不是静默成功。
     */
    IOLINK_APP_RESET_AND_REQUEST_UPLOAD = 1,

    /**
     * @brief 复位参数值、清除 DS_UPLOAD_FLAG，并复位诊断与错误计数。
     *
     * 语义上贴近 SystemCommand 0x83 的库侧动作，但**不会**停止通信
     * （0x83 的 Back-to-box 会进入 `COMM_DISABLED`），也**不**复位
     * `DeviceAccessLocks`（Table 101 的 "Access locks = Default" 只属于 0x82/
     * 0x83）。
     *
     * @note 同上：清除 DS_UPLOAD_FLAG 的部分需要 Data Storage 引擎，因此
     *       `IOLINK_FEATURE_DATA_STORAGE=0` 时登记失败；需要"只复位诊断"的
     *       裁剪构建请改用 `IOLINK_APP_RESET_VALUES` 加自己的诊断复位。
     */
    IOLINK_APP_RESET_FULL = 2
} iolink_app_reset_action_t;

/**
 * @brief 由应用主动请求把设备恢复到默认值（延迟执行）。
 *
 * 动作范围由 @p action 决定（见 @c iolink_app_reset_action_t ）。调用只做
 * **登记**：真正的复位在累计 3 个被服务的 MasterCycle 之后由
 * `iolink_device_process()` 执行，因此可以在
 * `on_change`、`on_reset` 等回调里安全调用——那时 ISDU 应答还在传输途中。
 *
 * 执行时动作顺序固定：
 *
 *  1. 丢弃在途的 DS 块传输；
 *  2. 复位 DS 集合中库知道默认值的表项（`iolink_ds_factory_reset()`）；
 *  3. 复位应用表里库能自己决定的 `VOLATILE` 表项，再调用应用 OD 表的
 *     `reset` 钩子处理 `HANDLER` 后端（默认值只存在于应用里）。内建处理器表项
 *     不在这一步的范围内；`IOLINK_APP_RESET_FULL` 时它们由第 4 步的诊断复位
 *     间接覆盖（ErrorCount、DeviceStatus）；
 *  4. 按 @p action 处理 DS_UPLOAD_FLAG 与诊断。
 *
 * 重复请求会覆盖前一个待执行动作（只保留最后一次），并**重新计时**——新的那次
 * 请求有它自己的应答刚刚（或即将）上线，攒不满自己的窗口就会让主站读到新动作的
 * 结果。注意：若应用在 `on_change` 里**无条件**重新登记，就会形成每 3 个被服务
 * 周期复位一次的节拍——那是调用方的意图问题，库不替它去重。
 *
 * 已经有一个待执行的 Back-to-box 时本请求仍会被登记：Back-to-box 的判定在
 * 帧消费之前、本动作在主泵末尾，两者不冲突；但 Back-to-box 停信之后本动作不会再
 * 被执行（主泵不再服务周期）。
 *
 * @param ctx    设备上下文
 * @param action 复位动作
 * @return 0 表示已登记；-1 表示拒绝登记：上下文为 NULL 或尚未初始化
 *         （没有东西会执行它）、@p action 越界，或在
 *         `IOLINK_FEATURE_DATA_STORAGE=0` 的构建里请求了只能由 DS 引擎完成
 *         的动作
 *
 * @note 登记是纯内存写：不做阻塞等待、不引入新的重入窗口，可以在任何主上下文
 *       回调里调用。
 * @note 本接口**不额外唤醒主泵**：延迟计数的推进点就是"服务了一个 MasterCycle"，
 *       而那一定伴随一次主泵运行（ISR 交接 `i_isr_cycle_served` 或主上下文自己
 *       处理的帧），执行点就在同一次运行的末尾。若在这里报"有活"，没有主站时
 *       主泵会每个调度周期空转一次而计数永远不前进。
 * @note 执行结果（某个表项复位失败）无处上报：调用方已返回。失败会记录到
 *       日志，并让设备停在"部分复位"状态——需要严格报告失败的场景请改用
 *       主站路径（0x82/0x83）或直接调用 `iolink_ds_factory_reset()`。
 * @note 不写参数 NVM：参数落盘仍由各表项的 `on_change` 钩子通知应用完成。
 *       但 `DS_UPLOAD_FLAG` 变化时会调用 `ds_flag_persist` 钩子（若配置了），
 *       由应用决定是否把它写进自己的 NVM。
 * @note 不停止通信：需要 0x83 的 Back-to-box 行为时用
 *       `iolink_dll_request_back_to_box()`。
 */
int iolink_device_request_defaults(iolink_device_ctx_t* ctx, iolink_app_reset_action_t action);

/**
 * @brief 获取当前 PHY 通信模式。
 * @param ctx 设备上下文。
 * @return 当前物理层模式。
 */
iolink_phy_mode_t iolink_device_get_phy_mode(const iolink_device_ctx_t* ctx);

/**
 * @brief 获取当前通信波特率。
 * @param ctx 设备上下文。
 * @return 活动波特率。
 */
iolink_baudrate_t iolink_device_get_baudrate(const iolink_device_ctx_t* ctx);

/**
 * @brief 复制 DLL 统计计数器。
 * @param ctx             设备上下文。
 * @param[out] out_stats  填充当前 DLL 统计信息。
 */
void iolink_device_get_dll_stats(const iolink_device_ctx_t* ctx, iolink_dll_stats_t* out_stats);

/**
 * @brief 获取协商后的 M-sequence 类型。
 * @param ctx 设备上下文。
 * @return 活动的 M-sequence 类型。
 */
iolink_m_seq_type_t iolink_device_get_m_seq_type(const iolink_device_ctx_t* ctx);

/**
 * @brief 获取输入过程数据长度。
 * @param ctx 设备上下文。
 * @return 输入过程数据长度（字节）。
 */
uint8_t iolink_device_get_pd_in_len(const iolink_device_ctx_t* ctx);

/**
 * @brief 获取输出过程数据长度。
 * @param ctx 设备上下文。
 * @return 输出过程数据长度（字节）。
 */
uint8_t iolink_device_get_pd_out_len(const iolink_device_ctx_t* ctx);

/** @} */ /* end of iolinki_device */

IOLINK_ASSUME_NONNULL_END
#endif  // IOLINK_DEVICE_H
