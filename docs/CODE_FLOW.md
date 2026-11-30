# iolinki 代码流程、分层与通信周期说明

本文整理 `iolinki` IO-Link Device 协议栈的结构性事实：代码分层、上下文所有权、
ISR 双泵的分工、状态机与源码的对应关系，以及缓冲与并发边界。逐函数细节以 `src/`、
`include/iolinki/` 为准，本文只在需要界定"谁在什么上下文做什么"时点名符号。

> 本文描述 ISR 双泵路径；这是当前唯一的 transport（RX/TX 粒度仍有编译期开关，见第 7 节）。
> 事实来源：`include/iolinki/*.h`、`src/*.c` 与 `docs/IOL-Interface-Spec_10002_V1.1.5_Oct2025/`；
> 冲突时以规范 PDF 为准。初始化与 API 用法见 `docs/API_INTEGRATION.md`，持久化见
> `docs/STORAGE.md`，不在此重复。

## 目录

1. [先看结论](#1-先看结论)
2. [代码分层与文件职责](#2-代码分层与文件职责)
3. [上下文拓扑与所有权](#3-上下文拓扑与所有权)
4. [ISR 双泵模型与主循环](#4-isr-双泵模型与主循环)
5. [通信状态机与代码对应](#5-通信状态机与代码对应)
6. [缓冲区、并发与移交](#6-缓冲区并发与移交)
7. [编译期分流与集成注意](#7-编译期分流与集成注意)
8. [关键代码索引](#8-关键代码索引)

---

## 1. 先看结论

1. 传输是**双泵**：数据中断里的 `iolink_dll_process_isr()` 只做传输——收帧、校验、
   暂存 ISDU 写，然后**执行主泵编译好的应答计划**（查计划 → 取源字节 → 追加 CKS →
   喂字节）。请求内容语义只归主循环的 `iolink_dll_process()`：它运行 DLL 状态机、
   ISDU 服务、诊断与定时。入口分别是 `iolink_device_process()`（主循环）与
   `iolink_device_process_isr()`（数据中断）。
2. 数据按 **MC 通信通道**（Process / Page / Diagnosis / ISDU）分流，按 **CKT
   M-sequence 类型**决定 Type-0 与 Type-1/2 的帧长与应答布局。已校验帧经
   `dll_sm_classify()` 归类，再由 `DLL_SM_ROWS` 展开的 `g_dll_sm[state][event]`
   骨架表分发到动作函数。
3. 参数知识只有一份：`src/od.c` 的 const 对象字典描述索引、数据类型、访问权限、
   写语义、`storage` 位与默认值；ISDU 分发、DS 成员判定与内建处理器选择都从它派生。
4. ISDU 写与读是分离的：写请求由 ISR 按 FlowCTRL 位置去重累计到 `shared.b_isdu`
   的两个请求槽之一并发布 `{len,sel,gen}`，`iolink_isdu_process()` 在后续主循环锁外
   认领该槽、校验 CHKPDU、解析并执行；读请求从已发布的成帧应答视图读取。
5. Event 的 "appears" 立即入队并冻结事件内存、置 CKS bit7；"disappears" 由
   `iolink_device_process()` 在主泵运行且 ISDU 空闲时经 `iolink_events_process()` 发出。
6. 库不拥有 NVM：参数写入只改 RAM 并调用 `on_change`，DS 只维护 `DS_UPLOAD_FLAG`
   的 RAM 值并经 `config.ds_flag_persist` 通知落盘。`master_lost` 只是应用提示，
   **不改变 DLL 状态**。
7. 主泵由返回值驱动：`iolink_device_process()` 返回"多久之后必须再调一次"
   （`IOLINK_PUMP_NOW` / `IOLINK_PUMP_FOREVER` / 相对毫秒），数据 ISR 的
   `iolink_device_process_isr()` 返回"本次进入是否产生了主上下文工作"。

---

## 2. 代码分层与文件职责

四层，依赖只能向下：**应用层**（`device.h`/`application.h` 的生命周期与回调、`od.h`
的应用 OD 表、应用 NVM）→ **协议核心**（`src/*.c`）→ **PHY 抽象层**（`phy.h` 的
`iolink_phy_api_t`；`phy_virtual`/`phy_generic` 自己提供这张表，`phy_l6362a`/`phy_tiol112`
只提供类型化驱动操作、由板级适配器定义 vtable）→
**平台层**（`config.app->time_us`、`port.h`、`workspace.h`）。`od.h` 的表项经
`on_change` 回调应用层，`device.c` 绑定其余各层。

| 文件 | 职责 | 是否在设备运行数据路径 |
| :--- | :--- | :--- |
| `src/device.c` | `iolink_device_init/process`、PD API、应用回调、reset、能力位查询、DS 来源绑定 | 是 |
| `src/dll.c` | 主泵与上下文：截止时间表、状态入口、初始化、ISR 交接、定时器到期分发、`iolink_dll_process` | 是（主上下文） |
| `src/dll_frame.c` | 帧路径：M-sequence 类型判定、应答发送、MasterCommand/Fallback/页通道、OD 与 PD 处理、PHY 故障轮询 | 是（主上下文） |
| `src/dll_sm.c` | 状态机骨架 `g_dll_sm`、事件分类、校验失败处理与完整帧流水线 | 是（主上下文） |
| `src/dll_reply.c` | 应答计划编译/发布（初始化时一次写就）、ISDU 响应快照、主站活动与周期时间推算 | 是（主上下文） |
| `src/dll_api.c` | `iolink_dll_*` 查询与初始化配置入口（状态、波特率/PD 查询、统计、定时器契约） | 否（仅配置/查询） |
| `src/dll_isr.c` | ISR 传输：重入保护、计划查表/执行、ISDU 写暂存、暂存 TX 的字节喂送、ISR 入口 | 是（中断上下文） |
| `src/dll_isr_rx.c` | ISR 接收：帧长度/校验、逐帧完成决策、RX FRAME 与 RX BYTE 组装 | 是（中断上下文） |
| `src/pump_schedule.c` | 主泵调度聚合：`iolink_device_process()` 的返回值（有活判据 + 参与调度的截止时间）与抗自旋保险 | 是（主上下文） |
| `src/isdu.c` | ISDU 请求收集、头部解析、分段执行、OD 读写入口、索引分发与响应组帧 | 是 |
| `src/isdu_cmd.c` | 标准索引（设备信息/过程数据/状态/统计）、SystemCommand、Direct Parameter 页 | 是 |
| `src/isdu_ds.c` | 数据存储索引与访问权限、OD 表项读写应答 | 是（启用 DS 时） |
| `src/od.c` | 对象字典（内建 const 表 + 应用表）、datatype codec、值校验/编解码/读写、DS 集合判定 | 是（每次 ISDU 参数访问） |
| `src/data_storage.c` | DS 参数集流式序列化、下载暂存/应用、DS 状态与 DS_Command | 是（启用 DS 时） |
| `src/device_info.c` | VendorID/DeviceID/字符串身份、Access Locks | 是 |
| `src/events.c` | 事件队列、appears/disappears、Table 58 事件内存 | 是（启用事件时） |
| `src/diag.c` | 诊断源注册表、条件缓存、PULSE 保持窗口、DeviceStatus/DDS 派生 | 是（启用事件时） |
| `src/capability.c` | `iolink_build_caps_t` 单例与 `iolink_caps_resolve()` 唯一判定点 | 初始化期 |
| `src/profile.c` | 构建档位符号，供 `profile.h` 的链接期断言校验 | 否（链接期） |
| `src/crc.c` | A.1.6 XOR + 8→6 bit 压缩校验 | 是 |
| `include/iolinki/internal/dll_ctx.h` / `dll_main.h` / `dll_shared.h` / `dll_isr.h` | `iolink_dll_ctx_t` = `main` + `isr` 单次分配容器与布局断言；三段状态分区同时是可见性与类型边界（字段归属见 3.1 节） | 否（类型） |
| `include/iolinki/internal/dll_sm.h` | 状态机骨架表 `DLL_SM_ROWS`（7 状态 × 7 事件）唯一事实源 | 否（常量宏） |
| `include/iolinki/internal/ring.h` | ISR↔主上下文的无锁 SPSC 槽环 | 是（内联） |
| `include/iolinki/workspace.h` | ISDU scratch 与 DS 暂存缓冲 | 是 |
| `src/phy_*.c` | PHY 驱动：`phy_virtual`/`phy_generic` 提供 `iolink_phy_api_t`；`phy_l6362a`/`phy_tiol112` 只提供类型化驱动操作，vtable 由板级适配器定义 | 是（通过 vtable） |

---

## 3. 上下文拓扑与所有权

```mermaid
flowchart LR
    CFG["const iolink_device_config_t *<br/>必须比 ctx 活得久"] --> DEV["iolink_device_ctx_t"]
    DEV --> DLL["iolink_dll_ctx_t"]
    DEV --> DI["device_info ctx"]
    DEV --> RH["on_reset (app trait)"]
    DEV --> P2["direct_param_page2[16]"]

    DLL --> MAIN["dll.main<br/>iolink_dll_main_t"]
    DLL --> ISR["dll.isr<br/>iolink_dll_isr_t"]
    MAIN --> SH["main.shared<br/>iolink_dll_shared_t"]
    SH -->|"shared.c_isr"| ISR

    SH --> PHY["const iolink_phy_api_t *"]
    SH --> CAP["c_caps<br/>iolink_caps_t"]
    SH --> ISDU["isdu<br/>iolink_isdu_ctx_t"]
    SH --> EV["events<br/>iolink_events_ctx_t"]
    SH --> BUF["m_pd_in[] / m_isr_tx_payload"]
    SH --> RING["i_isr_frame_ring"]
    SH --> PLAN["c_reply_plan[] + c_reply_plans_ready"]
    MAIN --> DS["dll.main.ds<br/>iolink_ds_ctx_t"]
    MAIN --> FB["frame_buf / pd_out / req_len"]
    MAIN --> TMR["timers[] + next_deadline"]
    EV --> COND["diag<br/>iolink_conditions_t"]

    ISDU -->|ds_ctx| DS
    ISDU -->|event_ctx| EV
    ISDU -->|dll_ctx| MAIN
    ISDU -->|od| OD["const iolink_od_app_t *"]
    ISDU -->|device_info| DI
    ISDU -->|direct_param_page2| P2
    ISDU -->|workspace| WS["iolink_workspace_t"]
    DS -->|workspace| WS
    DS -->|"iolink_od_read_value / write_value"| OD
    OD -->|"on_change"| NVM["应用 NVM（应用自行落盘）"]
    DS -->|flag_persist| NVM
```

`iolink_dll_ctx_t` 只是 `{ iolink_dll_main_t main; iolink_dll_isr_t isr; }` 的单次分配容器
（`include/iolinki/internal/dll_ctx.h`）。两者是**兄弟结构**：`main.shared` 是
`iolink_dll_main_t` 的首成员，`shared.c_isr` 反向指向 `isr`，因此字段访问路径是
`ctx->dll.main.<field>` 与 `ctx->dll.main.shared.<field>`。类型边界同时是 ISR 的接口
边界（`tools/check_ownership.sh` 双向机械校验）：数据 ISR 的入口与全部内部泵只接收
`iolink_dll_shared_t*`；主上下文翻译单元（`src/dll*.c`，`dll_isr*.c` 除外）只包含
`dll_main.h`、看不到 ISR 独占字段，而 `src/dll_isr*.c` 不再包含 `dll_main.h`。

绑定分两处：`iolink_dll_init()` 接收完整时钟描述符（`time_us` + 指向实例单元的
`self_ref`），清空上下文后立即安装，并据此建立 ISDU ↔ DLL/事件的内部反向链接；PHY
回调的应用实例此后只从 `shared.c_clock.self_ref` 读取。`iolink_device_init()`
按 `config.workspace` 绑定工作区，并把 OD 表、`device_info`、`direct_param_page2`、
能力位（`iolink_caps_resolve()`）、`state_cb` 与 `ds_flag_persist` 绑到对应上下文。
`ds` 只绑定 OD 表：DS 集合成员（`storage` 含 `IOLINK_OD_STORAGE_DS` 的表项）与取值、
写回都经 `iolink_od_find()` + OD 值层完成，没有独立的参数访问器或存储后端。

应用必须保证生命周期的对象：`iolink_device_config_t`、`device_info`、`iolink_od_app_t`
（表、值后端与钩子）、`iolink_workspace_t`（提供时）、实例单元本身与 PHY/收发器状态，以及
`on_change`/`ds_flag_persist` 访问的应用 NVM。`iolink_dll_ctx_t` 只能原地初始化与使用：
按值拷贝会让 `main.shared.c_isr` 继续指向原对象，`dll_ctx.h` 用布局断言锁定了这一点。

### 3.1 字段所有权与读写归属

三段结构既是**可见性**边界，也是**写归属**边界：主上下文翻译单元看不到
`iolink_dll_isr_t` 的字段；数据 ISR 只能看到 `iolink_dll_shared_t`。共享区内部再按
`c_`（init 只读）/`m_`（main→ISR）/`i_`（ISR→main）/`b_`（双上下文）四块注释分区。
字段级归属的唯一权威出处是由 `tools/gen_docs.py` 从 `tools/shared_fields.csv` 生成的
表格：

<!-- BEGIN GENERATED: shared_ownership (tools/gen_docs.py) -->
| 字段 | 类别 | 写者 | 读者 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `iolink_dll_shared_t.c_isr` | `c_` | init | both | 组装箱绑定；init 写入后两个上下文只读该指针 |
| `iolink_dll_shared_t.b_state` | `b_` | both | both | 当前 DLL 状态；两个上下文都会迁移 |
| `iolink_dll_shared_t.b_state_seq` | `b_` | both | both | 状态迁移序号；每次 b_state 变化时在临界区内自增，帧邮箱记录携带快照用于拒绝旧帧状态写入 |
| `iolink_dll_shared_t.i_isr_isdu_write_gen` | `i_` | isr | main | ISR 发布已接受的写 START/ABORT 序号 |
| `iolink_dll_shared_t.c_phy` | `c_` | init | both | 已绑定的 PHY API；两个上下文只读 |
| `iolink_dll_shared_t.c_caps` | `c_` | init | both | 实例能力位；init 解析后只读 |
| `iolink_dll_shared_t.m_isdu_write_gen_applied` | `m_` | main | isr | 主泵已应用的 ISDU 写序号 |
| `iolink_dll_shared_t.c_clock` | `c_` | init | both | 应用时钟；两个上下文只读 |
| `iolink_dll_shared_t.b_last_activity_ms` | `b_` | both | both | 最后活动时间戳；ISR 收帧与主泵超时都会刷新 |
| `iolink_dll_shared_t.i_isr_master_activity` | `i_` | isr | main | ISR 观察到帧结束的一次性标志；主泵清除 |
| `iolink_dll_shared_t.i_isr_consumed_us` | `i_` | isr | main | ISR 完全消费帧的时间戳（先写） |
| `iolink_dll_shared_t.i_isr_consumed_seq` | `i_` | isr | main | 消费帧发布序号（后写） |
| `iolink_dll_shared_t.i_isr_dsio_clear` | `i_` | isr | main | 启动探测一次性握手；主泵清除 |
| `iolink_dll_shared_t.i_isr_fallback_pending` | `i_` | isr | main | ISR 接受 FALLBACK 的一次性请求；主泵清除 |
| `iolink_dll_shared_t.b_fallback_clear_request` | `b_` | both | main | 已应用非 FALLBACK 命令；主泵清 0 并取消 T_FBD |
| `iolink_dll_shared_t.i_isr_cycle_served` | `i_` | isr | main | ISR 已服务一个周期的交接标志；主泵清除 |
| `iolink_dll_shared_t.i_isr_cycles_total` | `i_` | isr | main | ISR 累计服务的 MasterCycle 数；自由计数、永不清零，主泵做差得到 service_lag |
| `iolink_dll_shared_t.b_isdu_restart_pending` | `b_` | both | main | 重启请求：ISR 进入 STARTUP 或主泵在旧帧路径上登记；主泵消费并清除 |
| `iolink_dll_shared_t.i_isr_startup_pending` | `i_` | isr | main | ISR 单独进入 STARTUP 的一次性指示；主泵先交付 STARTUP 再交付当前状态后清除 |
| `iolink_dll_shared_t.i_isr_device_startup_requested` | `i_` | isr | main | ISR 累计收到的 0x97 请求计数；主泵在临界区内取走并逐个完成协议错误记账与 STARTUP 迁移 |
| `iolink_dll_shared_t.c_m_seq_type` | `c_` | init | both | 支持的 M 序列类型 |
| `iolink_dll_shared_t.c_pd_in_len` | `c_` | init | both | 输入过程数据长度 |
| `iolink_dll_shared_t.c_od_width` | `c_` | init | both | OPERATE 的 OD 宽度 m |
| `iolink_dll_shared_t.c_min_cycle_time_app_us` | `c_` | init | both | 周期时间的应用层下限 |
| `iolink_dll_shared_t.c_idle_timeout_ms` | `c_` | init | both | 空闲链路诊断窗口（ms）；0 = 关闭 |
| `iolink_dll_shared_t.c_fault_poll_ms` | `c_` | init | both | PHY 故障位轮询上限间隔（ms）；0 = 只在主泵已运行时采样 |
| `iolink_dll_shared_t.m_master_cycle_time` | `m_` | main | isr | DPP1 MasterCycleTime 字节（Table B.1/B.3）；0 = 尚未写入 |
| `iolink_dll_shared_t.m_isr_isdu_pub` | `m_` | main | isr | ISDU 读视图发布字；ISR 采纳 |
| `iolink_dll_shared_t.i_isr_isdu_read_reset` | `i_` | isr | main | ISDU 读传输层复位请求；主泵清除 |
| `iolink_dll_shared_t.c_reply_plans_ready` | `c_` | init | isr | 计划表完整发布标志；ISR 入口只读 |
| `iolink_dll_shared_t.c_reply_plan_off` | `c_` | init | isr | 每状态切片起点；init 发布后只读 |
| `iolink_dll_shared_t.c_reply_plan_cnt` | `c_` | init | isr | 每状态切片长度；init 发布后只读 |
| `iolink_dll_shared_t.c_reply_plan` | `c_` | init | isr | 计划槽位；init 发布后只读 |
| `iolink_dll_shared_t.i_isr_frame_ring` | `i_` | isr | main | 帧邮箱；ISR 生产、主泵消费 |
| `iolink_dll_shared_t.i_isr_mailbox_drops` | `i_` | isr | main | 邮箱满而丢弃的帧数 |
| `iolink_dll_shared_t.i_isr_plan_misses` | `i_` | isr | main | 未命中应答计划的合法帧数 |
| `iolink_dll_shared_t.i_isr_eager_rejects` | `i_` | isr | main | ISR 早期拒绝的帧；主上下文只经统计读取 |
| `iolink_dll_shared_t.i_isr_frames_consumed` | `i_` | isr | main | ISR 完全处理的帧数 |
| `iolink_dll_shared_t.i_isr_frames_handoff` | `i_` | isr | main | 交给主泵的帧数 |
| `iolink_dll_shared_t.b_isr_stat` | `b_` | both | both | 仅 IOLINK_STATS_MODE=SPLIT：ISR 自增，主泵复位并求和读取 |
| `iolink_dll_shared_t.i_in_isr` | `i_` | isr | main | ISR 泵运行标志；主上下文只读 |
| `iolink_dll_shared_t.m_isr_tx_payload` | `m_` | main | isr | 槽 0/1 由主上下文暂存；槽 2 归 ISR 自用 |
| `iolink_dll_shared_t.m_isr_tx_pending_slot` | `m_` | main | isr | 暂存应答所在槽位 |
| `iolink_dll_shared_t.m_stage_len` | `m_` | main | isr | 暂存载荷字节数 |
| `iolink_dll_shared_t.m_stage_has_cks` | `m_` | main | isr | 暂存载荷是否追加 CKS |
| `iolink_dll_shared_t.b_isr_tx_idx` | `b_` | both | both | 流式字节索引；两个上下文都会复位或推进 |
| `iolink_dll_shared_t.b_isr_tx_active` | `b_` | both | both | 排空进行中标志；两个上下文都会置位或复位 |
| `iolink_dll_shared_t.b_isr_tx_pending` | `b_` | both | both | 主上下文暂存已发布；ISR 取走后清除 |
| `iolink_dll_shared_t.b_isr_tx_dropped` | `b_` | both | main | 丢弃的应答计数；两个上下文都会自增 |
| `iolink_dll_shared_t.c_pd_out_len_current` | `c_` | init | both | PD_Out 长度 |
| `iolink_dll_shared_t.b_last_byte_us` | `b_` | both | both | 最后字节时间戳；两个上下文都会刷新 |
| `iolink_dll_shared_t.m_pd_in` | `m_` | main | isr | PD-in 应答缓冲区；ISR 在捕获槽写 OD 头（指针介导） |
| `iolink_dll_shared_t.m_pd_pub` | `m_` | main | isr | PD-in 发布字；ISR 按代读取 |
| `iolink_dll_shared_t.b_pd_valid_cmd` | `b_` | both | both | PD 有效位命令字；两个上下文都会写 |
| `iolink_dll_shared_t.b_pd_in_captured` | `b_` | both | both | ISR 捕获并释放；主泵在模式切换的临界区内复位为 0xFF |
| `iolink_dll_shared_t.b_fallback_count` | `b_` | both | both | 连续 CRC 错误计数；两个上下文都会复位或推进 |
| `iolink_dll_shared_t.b_events` | `b_` | both | both | 诊断事件引擎；ISR 只发布脉冲，主泵处理 |
| `iolink_dll_shared_t.b_isdu` | `b_` | both | both | ISDU 引擎；ISR 走写入口与读范围 |
| `iolink_dll_shared_t.b_framing_errors` | `b_` | both | main | ISR 经统计宏自增；主泵复位并读取 |
| `iolink_dll_shared_t.b_timeout_errors` | `b_` | both | main | ISR 经统计宏自增；主泵复位并读取 |
| `iolink_dll_shared_t.c_log` | `c_` | init | both | 日志汇点；init 绑定后两个上下文只读 |
| `iolink_dll_shared_t.i_isr_len_gate_rejects` | `i_` | isr | main | 因请求长度与当前配置不符被整帧丢弃的次数（RX FRAME 长度门 / RX BYTE 截断帧） |
| `iolink_dll_shared_t.i_isr_len_gate_last` | `i_` | isr | main | 最近一次长度门拒绝的 {len/expected} 打包样本 |
| `iolink_dll_shared_t.m_pd_out_gen_applied` | `m_` | main | main | 主泵已应用的 PD-out 快照代号；只在出现更新快照时拷贝（ISR 不读） |
| `iolink_dll_shared_t.i_isr_pd_out` | `i_` | isr | main | PD-out latest-wins 双缓冲快照；ISR 每个携带 PD-out 的合法非 Type-0 帧覆盖未发布槽位 |
| `iolink_dll_shared_t.i_isr_pd_out_pub` | `i_` | isr | main | PD-out 快照发布字 {slot/ gen}；读到新代号的读者必读到对应字节 |
| `iolink_dll_shared_t.i_isdu_flowctrl_aborts` | `i_` | isr | main | ISDU 写因 FlowCTRL 缺口被中止的次数（Table 54 ISDUError） |
| `iolink_dll_isr_t.stack_tick_pending` | `i_` | isr | main | Timer B 授权标志；ISR 置位，主上下文在服务窗口消费并清除 |
| `iolink_dll_isr_t.isr_isdu_last_flowctrl` | `i_` | isr | isr | ISR 单写单读的 FlowCTRL 记忆；dll_isr_reset() 复位为 0xFF |
<!-- END GENERATED -->

表之外只剩几处**不能**用"主上下文独占"概括的归属：

- `master_last_activity_us`（以及 `master_last_activity_ms` 毫秒投影）、
  `master_lost_count`、`master_lost` 位于
  `iolink_dll_main_t`，刷新归**主上下文**：数据 ISR 只在 CRC/类型合法的帧完成路径与
  Timer A 超时入口置 `shared.i_isr_master_activity`，主泵在
  `dll_take_isr_master_activity()` 中消费并调用 `dll_mark_master_activity_ts()` 刷新这
  些字段。ISR 计划动作进入 OPERATE 时只调用 `dll_set_state_shared()`（写
  `shared.b_state`，不触碰簿记）。
- `invalid_frames` 与 `frame_index` 只由主上下文写：ISR 收到 0x97 DeviceStartup 时
  只置 `shared.i_isr_device_startup_requested`，主泵在 `dll_process_body()` 开头消费
  它并调用 `dll_protocol_error_to_startup()`。
- 其余 `iolink_dll_main_t` 字段（`timers`/`next_deadline`、`frame_buf`/`req_len`、
  `ds`、`last_notified_state`、`pd_out` 等）只在主上下文读写；`iolink_dll_isr_t` 只由
  数据 ISR 读写（`stack_tick_pending` 由主上下文在服务窗口消费）。对象级的移交机制
  与租约见 6.2 节。

---

## 4. ISR 双泵模型与主循环

### 4.1 ISR 侧流程

ISR 侧只做传输：收帧、校验、暂存 ISDU 写，并执行主泵发布的应答计划；它不解释请求
内容，也不执行 ISDU/参数/事件等应用逻辑。

```mermaid
flowchart TD
    A["PHY 数据中断"] --> B["iolink_device_process_isr(ctx)"]
    B --> C["iolink_dll_process_isr(&ctx->dll.main.shared)"]
    C --> D{"i_in_isr != 0?"}
    D -- 是 --> D1["isr_reentry_pending = 1<br/>延迟给外层调用"]
    D -- 否 --> E["i_in_isr = 1"]
    E --> F{"b_isr_tx_pending?"}
    F -- 是 --> F1{"dll_isr_tx_pending()<br/>取走暂存并开始发送?"}
    F1 -- "否（在途帧未完成）" --> G
    F1 -- 是 --> R
    F -- 否 --> G{"int_active()?"}
    G -- 否 --> R
    G -- 是 --> H["dll_isr_drain()<br/>防自旋上限 64 轮<br/>每轮最多一次服务事件"]
    H --> I{"TX BYTE 正在发应答?"}
    I -- 是 --> I1["dll_isr_tx_step()<br/>发一个八位组后 break"]
    I -- 否 --> J["RX FRAME: dll_isr_drain_rx_frame()<br/>RX BYTE: dll_isr_drain_rx_byte()"]
    J --> L["长度检查 + A.1.6 校验 + CKT 类型检查"]
    L --> M["dll_isr_complete_frame()"]
    M --> M1{"ISDU 写?"}
    M1 -- "是，校验失败" --> M0["丢弃 + isr_eager_rejects++"]
    M1 -- 是 --> M2["dll_isr_consume_isdu_write()<br/>按位置去重累计到 shared.b_isdu"]
    M1 -- 否 --> N
    M2 --> N{"合法帧且当前状态切片命中?"}
    N -- 是 --> N2{"计划带 DEFER?"}
    N2 -- 是 --> N3["以 eager=0 发布邮箱<br/>ISR 不应答"]
    N2 -- 否 --> N1["dll_isr_plan_execute()<br/>动作 → 取源 → 追加 CKS → 喂字节"]
    N -- 否 --> O["丢弃 + isr_plan_misses++<br/>不应答、不入邮箱"]
    N1 --> P{"执行成功且带 CONSUME<br/>且非 ESTAB_COM?"}
    P -- 是 --> P1["i_isr_consumed_us/seq 交接<br/>i_isr_cycle_served = 1<br/>本帧不再入邮箱"]
    P -- 否 --> Q["以 eager=1（成功）或 eager=0（失败）发布邮箱"]
    Q --> R
    N3 --> R
    O --> R["本轮服务结束"]
    P1 --> R
    M0 --> R
    I1 --> R
    R --> S{"isr_reentry_pending?"}
    S -- 是 --> E
    S -- 否 --> T["i_in_isr = 0"]
```

计划命中的应答来源由主泵编译：`IOLINK_REPLY_SRC_TEMPLATE`（静态模板）、
`IOLINK_REPLY_SRC_PAGE`（DPP1 字节）、`IOLINK_REPLY_SRC_EVENT_MEM`（Table 58 事件
内存）、`IOLINK_REPLY_SRC_ISDU_SEG`（已暂存的 ISDU 段），以及 `IOLINK_REPLY_FLAG_PD_TAIL`
表达的 PD-in 尾部。计划动作只有 `IOLINK_REPLY_ACT_*` 四种；ISR 执行动作时调用
`dll_set_state_shared()`，主上下文路径调用 `dll_set_state()`。图上省略的两步：
`dll_isr_process()` 先调 `dll_isr_retire_pd_cmd()` 撤回已过代的 PD 有效位命令，TX
FRAME 下再调 `dll_isr_release_pd_lease()` 按 `tx_busy()` 释放上一次应答占用的 PD-in
缓冲区。`dll_isr_drain()` 的 64 轮上限只是防自旋。

返回值：最外层入口先清 `iolink_dll_isr_t::isr_did_main_work`（重入轮次不清零，标志跨轮
累积），帧完成、帧级长度拒绝、`rx_octet()` 错误与 Timer A 到期这几条路径置位它；出口
`dll_isr_take_main_work()` 取走并作为 `iolink_device_process_isr()` 的布尔返回值。端口
据此唤醒主泵任务，纯 TX 八位组推进与空泵因此不会产生虚假唤醒。它是唤醒提示，主泵是否
还有活由 `iolink_device_process()` 的返回值回答（4.2 节）。

### 4.2 主循环侧流程

`iolink_device_process()` 返回**下一次必须调用它的相对毫秒数**，主循环由该返回值驱动
而不是由固定节拍驱动：`IOLINK_PUMP_NOW`（0）表示还有可立即推进的工作，立刻再调一次
（排空循环）；`IOLINK_PUMP_FOREVER`（0xFFFFFFFF）表示没有工作也没有软件截止时间，
可阻塞到外部唤醒；其余值是向上取整且最小为 1 的毫秒数，作为本轮等待上限。判据与等待
值同源（`src/pump_schedule.c` 的 `device_pump_delay_ms()`），避免"返回非零但实际有活"
的睡死缺陷。

`dll_process_body()` 内的固定顺序：

1. 有 `stack_timer_start` 的 PHY 先过 Timer B 授权门控；未授权时 `iolink_device_process()`
   直接返回 `IOLINK_PUMP_FOREVER`（库不知道端口是否把节拍接到了任务通知）。
2. 消费 ISR 活动/消费帧时间戳、应用 ISR 截止时间请求与 ISDU 重启请求。
3. `iolink_isdu_process()` 认领已收齐的写请求（锁外校验 CHKPDU、解析、执行），
   随后 `dll_isdu_sync_snapshot()` 发布 ISR 读视图。
4. `dll_poll_diagnostics()` + `dll_timers_dispatch(phase 0)`；t_pd 窗口或 SIO 唤醒
   命中即记下 `last_blocked` 并提前返回，否则执行 `dll_timers_dispatch(phase 1)`
   并在唤醒窗口内再次提前返回。只有这两处会跳过邮箱。
5. `dll_consume_isr_mailbox()` → `dll_process_complete_frame()`（校验与状态机表
   分发）→ `iolink_dll_flush_state_callbacks()`；随后设备层
   `device_apply_isr_pd_out()`（latest-wins 取走 PD-out 快照）→
   `device_service_events_and_ds()` → master-lost 边沿、reset 分发与
   `device_run_app_callbacks()`。

返回值的两个来源：

- **现在有活**（`pump_has_work()`）：帧邮箱非空、ISDU 写请求已收齐未接管、ISDU 读
  传输层复位请求、CONSUME 帧代未消费、一次性交接未消费、PD-out 新快照代号、复位
  请求未投递、DS 待发通知或待推进、事件/PULSE 截止已到期（仅 ISDU 空闲时计入）。
- **还要多久**（截止时间聚合）：被 `t_PD`/`T_WU`/SIO 门控挡住时返回**该窗口的剩余
  时间**（不报 `NOW` 会睡过窗口，报 `NOW` 会自旋）；否则取参与调度的 timer、事件
  截止与 `fault_poll_ms` 上限中的最小值。`DEADLINE` 类 timer 与拦邮箱的
  `t_PD`/`T_WU` 参与，`t_REN`/`t_CYCLE`/`t_A` 不参与（每帧装载、无到期动作、不拦
  邮箱；纳入会让每个 MasterCycle 白醒一次）。没有参与项时返回
  `IOLINK_PUMP_FOREVER`。

抗自旋保险 `device_pump_spin_guard()`：连续返回 `NOW` 而待办指纹（布尔判据，不含时间/
代号/计数器）未变时降级为 1 ms 并计入 `pump_spins`。触发说明存在"判据为真却推不动"的
真实缺陷，这里只把它变成可观测的限速，不掩盖原因。

主泵饥饿用 `iolink_device_service_lag()` 观测：`shared.i_isr_cycles_total`（ISR 自由
计数）减 `iolink_dll_main_t::isr_cycles_consumed`，稳态为 0；持续增长说明主泵没拿到
CPU。数据 ISR 的返回值（`iolink_device_process_isr()`）只回答"本次进入是否产生了
主上下文工作"，是端口的唤醒依据，不是积压判据。

### 4.3 关键约束

- **内容语义只归主泵，计划表初始化后不可变**：`iolink_dll_publish_reply_plans()` 一次
  编译出 **4 个状态切片**（STARTUP/AWAITING、PREOPERATE、ESTAB_COM、OPERATE），表内容
  是 `{M-sequence 类型, OD 宽度, 能力位}` 的纯函数，三项都只在初始化时定义、没有
  运行期覆盖入口。ISR 只扫描当前状态切片，因此状态迁移不需要重编译。发布只有一个
  就绪标志 `c_reply_plans_ready`：编译前撤下、整张表写完后置位，编译窗口内**开始**的
  帧完全不被处理。该标志只保护入口，已在泵内的 ISR 不受它保护——所以重建的前提是
  数据 ISR 静止，这也是查表不需要序号校验的原因。
- **计划未命中的合法帧：不应答、计 `isr_plan_misses` 并丢弃**，主泵不再接手。
  **计划命中但执行失败**（线路忙、ISDU 写尚未进入传输层）以 `eager=0` 发布到邮箱，
  由主泵兜底。`IOLINK_REPLY_FLAG_DEFER` 让 ISR 故意不应答。ESTAB_COM 的首帧即使
  计划带 `CONSUME` 也仍发布给主泵，由主泵完成到 OPERATE 的迁移。
- `ctx->shared.b_isdu` 的**写入口**（两个请求槽、`req_idx`/`req_total`、FlowCTRL
  水位、`stage_state`、发布字 `req_pub`）整体归数据 ISR；主泵只读发布字，认领发布字
  指向的槽（`req_busy_sel`）后在**锁外**校验 CHKPDU、解析与执行，完成后写
  `req_ack_gen` 并放开槽。主泵从不改写累计相位，因此接管不需要临界区。
- **ISDU 写按 FlowCTRL 位置推进**：只有"下一个期望段"写入；与上一段相同的重复段
  照常 ACK 但不修改缓冲；其余取值是 ISDU 结构违规（7.3.6.2），按 Table 54 的
  `ISDUError`/T15 中止服务（`isdu_write_abort()`），并计入 `isdu_flowctrl_aborts`。
  每接受一个 START/ABORT 自增 `i_isr_isdu_write_gen`；在它
  与 `m_isdu_write_gen_applied` 不等期间主泵发布 `len=0`、ISR 读路径回 `0x00`，因此
  "写后立刻读"不会读到旧值。
- **64 位截止时间只由主上下文写**。ISR 只置一次性标志（`i_isr_dsio_clear`、
  `i_isr_fallback_pending`、`i_isr_master_activity`、`i_isr_isdu_read_reset`、
  `i_isr_cycle_served`、`i_isr_startup_pending`），诊断侧只写
  `iolink_conditions_t::isr_pulse[]` 单字节 one-shot；这类标志由设置方置 1、只由
  主泵清 0，重复置位幂等。
- 顺序约束：即时应答在邮箱发布**之前**启动（t_A），记录随后连同 `eager` 标志入环；
  TX BYTE 每次中断只喂一个八位组后让出，TX FRAME 由 PHY 拥有整帧传输；重入用
  `i_in_isr` + `isr_reentry_pending` 延迟到外层调用，保证泵状态只有一个写入者。
- 状态通知是**电平式**的：`shared.b_state` 立即更新（单字节写，无临界区），
  `iolink_dll_flush_state_callbacks()` 只在"当前状态 ≠ 上次已交付状态"时调用一次
  回调。主上下文迁移立即投递；ISR 迁移由下一次主上下文 flush 投递。除 STARTUP
  外，两次 flush 之间进入又离开的中间状态被合并。ISR 单独进入 STARTUP 时置一次性
  `shared.i_isr_startup_pending`，flush 先交付 `DL_Mode.ind(STARTUP)` 再交付当前
  状态（Table 45 T11/T12），因此 `OPERATE -> STARTUP -> PREOPERATE` 不会丢掉
  STARTUP 指示。
- **邮箱旧帧不能倒退状态**：每次 `dll_state_commit()` 在临界区内自增
  `shared.b_state_seq`，ISR 入队的 `iolink_frame_rec_t` 携带当时的序号。主泵消费
  时把序号记入当前帧，`dll_set_state()` 在**同一个临界区**内比较序号并提交，因此
  单帧处理期间 ISR 再迁移也会让旧帧的状态写入被拒绝（计数/PD-out 等非状态副作用
  仍执行）。

---

## 5. 通信状态机与代码对应

下图只画常见路径，便于建立直觉；**完整迁移（含定时器、复位请求与 ISR 快路径）以
下面的表格为准**，表格由 `DLL_SM_ADMIN_ROWS` 生成。

```mermaid
stateDiagram-v2
    [*] --> STARTUP: iolink_dll_init()
    STARTUP --> AWAITING_COMM: SIO 下检测到唤醒脉冲
    STARTUP --> PREOPERATE: 无唤醒检测时首个有效帧
    AWAITING_COMM --> PREOPERATE: 首个 CRC/类型有效帧
    PREOPERATE --> ESTAB_COM: 0x99 DeviceOperate
    PREOPERATE --> OPERATE: 0x98 PDOperate
    ESTAB_COM --> OPERATE: 首个周期帧
    ESTAB_COM --> OPERATE: 0x98 / 0x99
    ESTAB_COM --> PREOPERATE: 0x9A DevicePreoperate
    OPERATE --> PREOPERATE: 0x9A DevicePreoperate
    OPERATE --> FALLBACK: 0x5A FALLBACK MasterCommand
    ESTAB_COM --> FALLBACK: 0x5A FALLBACK MasterCommand
    PREOPERATE --> FALLBACK: 0x5A FALLBACK MasterCommand
    FALLBACK --> STARTUP: T_FBD 到期 → SIO
    STARTUP --> STARTUP: 0x97 DeviceStartup / 协议错误
    OPERATE --> STARTUP: 0x97 DeviceStartup
    AWAITING_COMM --> STARTUP: T_DSIO 到期 → SIO
    OPERATE --> COMM_DISABLED: SystemCommand 0x83 Back-to-box 后服务至少 3 帧
    COMM_DISABLED --> COMM_DISABLED: 仅下次上电恢复
```

<!-- BEGIN GENERATED: admin transitions (tools/gen_dll_statemachine.py) -->
| 迁移 | 触发 | 代码 |
| :--- | :--- | :--- |
| 初始化 → STARTUP | `iolink_dll_init()` | `dll_set_state(STARTUP)` |
| STARTUP → AWAITING_COMM | SIO + `detect_wakeup()>0` | `dll_handle_sio_wakeup()` |
| STARTUP/AWAITING → PREOPERATE | 首个有效帧 | `g_dll_sm` 表项的 `enter_state` / `dll_isr_plan_action()`（ENTER_PREOPERATE） |
| PREOPERATE → ESTAB_COM | 0x99 DeviceOperate | `dll_sm_master_command()` → `dll_apply_master_command()` |
| PREOPERATE → OPERATE | 0x98 PDOperate | `dll_apply_master_command()` |
| ESTAB_COM → OPERATE | 首个周期帧（Type-1/2 或任一 Type-0 周期帧） | `g_dll_sm` 表项的 `enter_state` |
| → PREOPERATE | 0x9A DevicePreoperate | `dll_apply_master_command()` |
| → FALLBACK | 0x5A Fallback（需唤醒能力） | `dll_handle_fallback_command()` / `dll_isr_plan_action()` |
| FALLBACK/OPERATE/ESTAB/PREOP → STARTUP | T_FBD 到期，切 SIO（UART 速率不变） | `dll_timer_expire_fbd()` |
| AWAITING/STARTUP → STARTUP | T_DSIO 到期，切 SIO（UART 速率不变） | `dll_timer_expire_dsio()` |
| 任意 → STARTUP | 0x97 DeviceStartup 或非 OPERATE/ESTAB 的类型错误 | `dll_protocol_error_to_startup()` / `dll_handle_frame_error()` |
| 任意（Back-to-box 挂起后） → COMM_DISABLED | SystemCommand 0x83 之后又服务 ≥3 帧 | `dll_frame_drop_if_stopped()` |
| OPERATE → STARTUP | Type-0 页读且未开 IOLINK_CAP_COMPAT_T0_READ（复位请求） | `dll_sm_operate_page_read()` / `dll_isr_plan_action()`（RESET_STARTUP） |
<!-- END GENERATED -->

- 0x97 DeviceStartup：ISR 计划动作只置 `shared.i_isr_device_startup_requested` 并按
  计划确认该写；`dll_protocol_error_to_startup()`（`invalid_frames` 记账 + STARTUP
  迁移）由主泵在下一个 `iolink_dll_process()` 周期开头执行，因此迁移至多晚一个周期。
- 0x98/0x99/0x9A 的目标状态推导只有一份（`dll_master_command_target()`）：ISR 走
  `dll_apply_master_command(shared)` + `dll_set_state_shared()`，主上下文走
  `dll_apply_master_command_main()` + `dll_set_state()`。
- 迁移由 `include/iolinki/internal/dll_sm.h` 描述：帧事件用 `DLL_SM_ROWS`（7 状态 ×
  7 类事件，`src/dll_sm.c` 展开成 `g_dll_sm[state][event]`），定时器/管理类迁移（上表）
  用 `DLL_SM_ADMIN_ROWS`。`tools/gen_dll_statemachine.py` 解析这两份宏生成
  mermaid/CSV/覆盖测试与本节表格，`--check` 拒绝过期的表格。
- `master_lost` 只在 OPERATE 且 `master_lost_cycles != 0` 时计算，超过阈值只置提示位
  并触发 `on_master_lost`，**不改变状态**。窗口按微秒活动时间戳精确折算
  `master_lost_cycles × cycle_us`，因此子毫秒 MasterCycleTime 不会被向上取整到毫秒；
  到期判定前在临界区内再消费一次 ISR 的迟到活动标志，命中就按新时间戳重装窗口，
  避免把刚发生的活动误报为丢失再补发 online 的抖动。CRC 错误不会单独导致 STARTUP，
  类型非法在
  OPERATE/ESTAB 只计数并丢帧。`COMM_DISABLED` 把 PHY 置为 `INACTIVE`，直到重新上电。
  无 `detect_wakeup` 的 PHY 直接进入 SDCI，故没有 AWAITING_COMM/T_DSIO 路径；
  `IOLINK_CAP_COMPAT_V10_OP` 关闭时启动期的 0x98/0x99 页写被
  `dll_reject_startup_operate()` 按 Table 53（SDCI_TC_0035）拒绝。

---

## 6. 缓冲区、并发与移交

### 6.1 主上下文 / ISR 上下文契约

本节即 `src/dll_isr.c` 文件头引用的上下文约定表：下面是该文件的 ISR 分区唯一允许
调用的 ISR-only 与"双上下文安全"函数。ISR 入口与内部泵的参数都是
`iolink_dll_shared_t*`（主上下文传 `&ctx->shared`），因此该分区在编译期看不到
`iolink_dll_main_t`：

| 函数 | 上下文 | 说明 |
| :--- | :--- | :--- |
| `iolink_dll_process_isr(shared)` | ISR-only | 数据中断入口 |
| `iolink_dll_on_rx_timeout(shared)` / `iolink_dll_on_stack_tick(shared)` | ISR-only | Timer A 超时 / Timer B tick 入口 |
| `dll_isr_*()`（`dll_isr_start_staged_tx()` 除外） | ISR-only | 重入状态、RX 组装/校验、PD-in 租约回收、计划查表/取源/动作/执行、ISDU 快照读与写暂存、邮箱发布 |
| `dll_isr_start_staged_tx(shared)` | 双上下文 | SINGLE 档由 `dll_send()` 调用；ISR 路径由 `dll_isr_tx_pending()` 调用 |
| `dll_set_state_shared(shared)` | ISR-only | 只写共享区：`state`/`b_state_seq`、STARTUP 时的 `iolink_events_reset_request()`、`b_isdu_restart_pending` 与 `i_isr_startup_pending`；不 flush 回调 |
| `dll_set_state(main)` | 主上下文 | 共享区迁移 + master-lost 簿记 + 事件/ISDU 复位 + `iolink_dll_flush_state_callbacks()` |
| `dll_mark_master_activity_ts()`、`dll_count_served_cycle()`、`dll_send()` | 主上下文 | 刷新活动时间戳与 master_lost 提示 / 推进 `back_to_box_cycles` / 暂存应答（ISR 正在流式发送时拒绝并计 `b_isr_tx_dropped`） |
| `dll_apply_master_command(shared)` / `dll_apply_master_command_main(main)` | ISR / 主上下文 | 两侧共用 `dll_master_command_target()`；ISR 写 `b_pd_valid_cmd`，主上下文发布新一代 `m_pd_pub` |
| `dll_type_allowed(shared)`、`dll_pd_status_flags_at(shared)`、`dll_req_len_for(shared)`、`dll_expected_type_bits(shared)`、`dll_phy_has_*()`、`dll_service_window_take(shared)` | 双上下文安全 / 主上下文入口 | 只读共享区与应答发布字；`dll_service_window_take()` 是 `iolink_dll_take_service_window()` 的共享区实现，消费 `stack_tick_pending` |
| `dll_process_complete_frame()`、`dll_consume_isr_mailbox()`、`dll_frame_validate()`、`dll_timers_dispatch()`、`dll_timer_expire_*()`、`dll_check_*()` | 主上下文 | 主泵调度与定时监督 |
| `dll_isr_note_main_work()` / `dll_isr_take_main_work()` | ISR-only | 最外层入口先清 `iolink_dll_isr_t::isr_did_main_work`，产生主上下文工作的路径置位（重入轮次累积）；出口取走它作为 `iolink_device_process_isr()` 的返回值（端口的唤醒依据） |
| `iolink_diag_pulse_isr()`、`iolink_events_reset_request()` | ISR-only | 前者写 `isr_pulse[]` 单字节 one-shot；后者置起 `reset_req`，是 ISR 对事件引擎的唯一写 |
| `iolink_diag_service()`、`iolink_diag_set_level()`、`iolink_diag_device_status()`、`iolink_diag_dds_snapshot()` | 主上下文 | 条件表与派生视图只在主上下文读写 |

ISR 还允许调用只读/时序 helper：`dll_req_len_for()`、`iolink_checksum6_from_acc()`、
`iolink_isdu_direct_param_page1_octet()`、已绑定的时间源
（`iolink_device_app_t::time_us`）、`iolink_events_flag()`、`iolink_events_memory_read()`、
`iolink_events_reset_request()`、`iolink_ring_claim/publish`。禁止在 ISR 分区调用：
`iolink_isdu_process()`、事件写路径（`iolink_event_trigger()`、`iolink_events_process()`、
`iolink_event_clear()`、`iolink_events_reset()`、`iolink_events_memory_write()`、
`iolink_events_pop()`）、诊断服务/派生、`iolink_dll_flush_state_callbacks()`、应用回调。

`dll_set_state_shared(STARTUP)` 在 ISR 内只调用 `iolink_events_reset_request()`：它使
`reset_req != reset_applied`。主泵在诊断轮询与回调投递之前应用复位；两者不等期间
`iolink_events_flag()` 返回 `false`、`iolink_events_memory_read()` 返回 `0`，因此复位
前的内容不会经 CKS 位或 Table 58 泄漏。

### 6.2 异步原语分级与移交

并发原语的契约集中在 `include/iolinki/port.h`，由编译期档位 `IOLINK_CONCURRENCY`
推导出 `IOLINK_NEED_FENCE` / `IOLINK_NEED_CRITICAL`：

| 档位 | 场景 | 需要的能力 |
| :--- | :--- | :--- |
| `SINGLE` | host 仿真、协作式循环 | 无（屏障与临界区塌缩为空） |
| `ISR`（默认） | 数据 ISR 抢占主循环（双泵） | 原子宽度 ≥32 位 + `COMPILER` 屏障 + 临界区 |
| `SMP` | 泵与主循环在不同核 | 原子宽度 + `SMP` 屏障 + 临界区 |

三个档位都假设**一个主上下文调用者**；档位只描述数据 ISR 与它的关系，不描述多任务。
`src/` 只调用三个入口：`IOLINK_FENCE()`、`iolink_atomic_load/store()`、
`IOLINK_CRITICAL_ENTER/EXIT()`。临界区是 **token 形式**
（`iolink_critical_state_t crit = IOLINK_CRITICAL_ENTER(); ... IOLINK_CRITICAL_EXIT(crit);`）：
令牌随这一次进入走，因此嵌套与 ISR 内调用都成立；端口可用宏接管，此时
`IOLINK_PLATFORM_CRITICAL_READY` 为 1，初始化跳过 weak 默认探针。档位不需要临界区时
宏展开为空，库因此**不引用** `iolink_critical_*` 符号（`tools/build_matrix.sh` 用
`nm -u` 对 `SINGLE` 档校验）。
屏障等级 `IOLINK_FENCE_LEVEL` 由 port 声明（`COMPILER`/`DEVICE`/`SMP`），错配在
编译期 `#error`。

共享对象的**移交机制与租约**（字段级读写归属见 3.1 节）：

| 对象 | 写者（可写所有权） | 读者 | 移交机制 | 租约/回收 |
| :--- | :--- | :--- | :--- | :--- |
| `isr_frame_slot[IOLINK_MBX_SLOTS]` + `i_isr_frame_ring` | ISR | 主上下文 | 槽环 `in`/`out`（各单写者）；记录含 `len` / `eager` | 主上下文 `release` 后归还 |
| `m_isr_tx_payload[0..1]` + `m_isr_tx_pending_slot`/`m_stage_len`/`m_stage_has_cks` + 发布字 `b_isr_tx_pending` | 主上下文 | ISR | 槽索引 + `request_service()`；检查/槽位/载荷/发布与 ISR 的取走各在同一个短临界区内完成 | ISR 取走后清 pending；在途帧未完时丢弃并计 `b_isr_tx_dropped` |
| `b_isr_tx_idx`/`b_isr_tx_active` + `iolink_dll_isr_t::tx_stream_len`/`tx_stream_has_cks` | ISR | ISR | — | TX BYTE 帧末 `tx_done` 清 active；在途期间 `dll_send()` 拒绝暂存并计 `b_isr_tx_dropped` |
| `m_isr_tx_payload[IOLINK_TX_ISR_SLOT]`（ISR 专用槽） | ISR | ISR | 固定槽 | 帧末 `tx_done` |
| `m_pd_in[]` + `m_pd_pub` + `b_pd_valid_cmd` + `b_pd_in_captured` | 主上下文（填充、`m_pd_pub`）/ 数据 ISR（`b_pd_valid_cmd`、`b_pd_in_captured` 的置位与释放） | ISR（一次加载 `m_pd_pub` 捕获 active 与 valid）、主上下文（选空闲缓冲） | 发布字（fence + 单次原子存储）；命令字按 `gen` 匹配 | `b_pd_in_captured` 归 ISR 独占：TX BYTE 帧末释放，TX FRAME 在 ISR 下次进入时按 `tx_busy()` 释放；无该钩子时保持到下次捕获 |
| `isdu.resp_frame`（单一 `frame`）+ `m_isr_isdu_pub` | 主上下文（引擎） | ISR | 原子发布字 `{len,busy,sel,gen}` | 重建前发布 `{len=0,busy=1}` 租约；ISR 在 START 采纳新字 |
| `i_isr_isdu_write_gen` + `m_isdu_write_gen_applied` | ISR 自增 gen / 主泵写 applied | ISR 读 applied，主泵读 gen | 单调序号比较（无临界区） | 未追平期间主泵发布 `len=0`、ISR 读路径回 `0x00` |
| `shared.b_isdu` 写入口（双请求槽 + `req_idx`/`req_total`/`stage_state` + 发布字 `req_pub`） | 数据 ISR | 主上下文（只读发布字） | 原子发布字 `{len, sel, gen, receiving}`；无临界区 | 主泵认领槽（`req_busy_sel`）→ 解析 → `req_ack_gen = gen` → 放开槽；覆盖未接管请求计 `req_overruns` |
| `shared.b_isdu.dp_page1` + `dp_page1_seq` | 主上下文 | ISR | seqlock（奇数更新/失效、偶数稳定） | 主泵按 DPP1 输入变化重建；ISR 只做索引 + 双读 |
| `shared.c_reply_plan[]` + `c_reply_plan_off/cnt[4]` + `c_reply_plans_ready` | 初始化（主上下文） | ISR | 就绪标志（编译前撤下、完成后置位） | 表在初始化后不变；ISR 只扫描当前状态切片 |
| `shared.b_state` + `last_notified_state` + `b_state_seq` + `i_isr_startup_pending` | `shared.b_state`/`b_state_seq`/`i_isr_startup_pending` 双上下文；`last_notified_state` 主上下文 | 主上下文 | 电平比较 + 迁移序号 + STARTUP 一次性指示 | 每次 flush 记录已交付状态；其余中间状态可合并，STARTUP 指示单独交付 |
| `shared.b_isdu_restart_pending` | 双上下文（ISR 进入 STARTUP 时置起；主泵在旧帧路径上登记） | 主上下文 | 一次性请求位 | 主泵消费并清零，同时作废未收齐的写请求并复位读传输层 |
| `shared.i_isr_cycles_total` + `iolink_dll_main_t::isr_cycles_consumed` | ISR 自增（自由计数、永不清零）/ 主泵写已记账值 | 主泵（`iolink_device_service_lag()`） | 无符号差值（无临界区） | 稳态为 0；持续增长即主泵饥饿。0.4 ms 周期下约 19 天回绕 |
| `events.memory[2][19]` + `memory_pub` | 主上下文 | ISR（CKS 位、Table 58） | 双映像 + 发布索引（写后备、屏障、发布） | ISR 每次只读一个字节，后备映像可在下一次重建时被重写 |
| `events.reset_req` / `reset_applied` | ISR 置起 / 主泵追上 | ISR（读侧掩码）、主泵 | 请求/已应用握手 | 不等期间 flag/memory 报告"无事件" |
| `timers[]` + `next_deadline`、`master_last_activity_us`（+ 毫秒投影）+ `master_lost_count` + `master_lost`、`back_to_box_cycles`、`iolink_conditions_t` | 主上下文 | 主上下文、`iolink_device_master_lost()` | 一次性请求标志 / one-shot 字节；`back_to_box_cycles` 经 `i_isr_cycle_served` 交接 | ISR 只置标志（`i_isr_master_activity`、`i_isr_cycle_served`、`isr_pulse[]`），`iolink_diag_service()` 在临界区消费 |
| `shared.c_idle_timeout_ms` / `c_fault_poll_ms` | init（来自 `iolink_stack_config_t`） | 主上下文（调度聚合与 `dll_timer_sync_idle`） | 无（初始化时一次写入，之后只读） | 都允许为 0：`c_idle_timeout_ms == 0` 时不装载 `IOLINK_TIMER_IDLE`；`c_fault_poll_ms == 0` 时不产生故障采样截止时间 |
| 计数器 | 两个上下文 | 读侧 | — | `SHARED` 共享自增（可能丢一次更新）；`SPLIT` 分上下文求和 |

剩余临界区审计（每处都必须能归类，否则应在所有权表里补一行）：

| 位置 | 内容 | 归类 |
| :--- | :--- | :--- |
| `dll_send()`（`dll_frame.c`） | `m_isr_tx_payload` 暂存（≤`IOLINK_M_SEQ_MAX_LEN`） | 主→ISR 应答移交；检查 `b_isr_tx_active`、槽位推进、载荷复制与发布在同一短临界区内；`request_service()` 与 T_A 取消除外 |
| `iolink_dll_set_sio_mode()`（`dll_api.c`） | 清 `b_isr_tx_pending`/`b_isr_tx_active`/`b_isr_tx_idx`/`b_pd_in_captured` | 四个字段由 ISR 写，清理必须与中断互斥；被丢弃的应答计 `b_isr_tx_dropped`；`phy.set_mode` 在区外调用 |
| `iolink_dll_on_rx_timeout()`（`dll_isr.c`） | RX 组装状态 `isr_rx_cnt`/`isr_rx_expect` 的成对复位 | Timer A 与数据 ISR 的相位一致；向量优先级契约见 `docs/PORTING.md` |
| `iolink_dll_reset_error_counters()`（`dll_api.c`） | 清零 ISR 自有计数器 `b_isr_stat`（仅 SPLIT 档） | 该区归数据 ISR 单写，清零必须与增量互斥 |
| `iolink_diag_service()`（`diag.c`）+ `iolink_events_reset()`（`events.c`） | ISR one-shot `isr_pulse[]` 的读-清与整表清零 | 脉冲只允许被消费一次；除该字节外条件表归主上下文单写 |

不在表内的路径是刻意的：`iolink_event_clear()`、`iolink_events_peek()`、
`iolink_events_get_all()`、`iolink_diag_device_status()`、`iolink_diag_dds_snapshot()`
只访问主上下文独占的 `pending[]`/`queue[]`，数据 ISR 只读 `flag`、`count` 与已发布的
Table 58 映像；`dll_set_state_shared()` 只写单字节状态与 ISR 侧一次性标志，迁移本身经
`dll_state_commit()` 在临界区内完成比较/写入/序号自增；PD-in 发布走单写者发布字；
ISDU 写失效用序号比较。回调投递与计数器读取本身都不需要额外临界区。

### 6.3 缓冲所有权

缓冲级归属与租约见 6.2 的移交表，这里只补不能一行概括的部分：

- `m_pd_in[IOLINK_PD_IN_BUFFERS][IOLINK_PD_REPLY_MAX]` 布局为 `[OD...][PD-in...][CKS]`；
  写者选既非 `m_pd_pub.active` 也非 `b_pd_in_captured` 的槽，ISR 在应答开始时只加载
  `m_pd_pub` 一次并按同一代 `active` 零拷贝发送；无空闲槽时下个周期重试并计
  `pd_in_skips`。
- `pd_out[IOLINK_PD_OUT_MAX_SIZE]` 由 Type-1/2 帧处理从 `frame_buf` 复制，
  `iolink_device_pd_output_read()` 在同一主上下文直接复制，不取锁。
- `timers[IOLINK_TIMER_COUNT]` + `next_deadline` 每项只存绝对截止时间（微秒），装载/
  取消是边沿事件，时钟源唯一（`shared.c_clock.time_us`）。`IOLINK_TIMER_KIND_DEADLINE`
  表项由 `dll_timers_dispatch()` 分两相执行（`phase 0` 在 t_pd / SIO 唤醒门控之前，
  `phase 1` 在两者之后）；`IOLINK_TIMER_KIND_WINDOW` 表项不进 `next_deadline`，只由
  各自的边沿检查比较。
- `workspace`（可选）承载 `iolink_isdu_scratch_t` 的 request / payload / response /
  frame 与 `ds_stage`；`IOLINK_WORKSPACE_EMBEDDED=0` 时没有内嵌 fallback。

并发边界：`shared.b_isdu`、`shared.b_events`（含 `diag` 条件缓存）、`ds`、`timers` 的
主要状态由主循环修改；`c_reply_plan` 初始化后只读；应用参数变量、`on_change` 与
`ds_flag_persist` 只在主上下文被访问。大块数据全部走"单写者 + 发布字/槽环 + 显式
租约"，不需要关中断；临界区只包住标量与条件表的短操作。库不取线程锁（API 只有一个
主上下文调用者），但平台临界区必须真实实现：token 形式的 `iolink_critical_enter()` /
`iolink_critical_exit(state)` 若仍是默认 weak 空实现（`src/platform.c`），会被
`iolink_device_init()` 经 `iolink_platform_critical_sections_ready()` 拒绝为
`IOLINK_DEVICE_INIT_ERR_CRITICAL`；端口用宏接管 `IOLINK_CRITICAL_ENTER/EXIT` 时
`IOLINK_PLATFORM_CRITICAL_READY` 为 1，跳过该探针。上下文精确尺寸由
`tests/test_ctx_sizes.c` 断言，数值见 [PORTING 的 Memory budget](PORTING.md#memory-budget)。

---

## 7. 编译期分流与集成注意

| 开关 | 影响 |
| :--- | :--- |
| `IOLINK_ISR_RX_MODE` / `IOLINK_ISR_TX_MODE` | `RX BYTE`（`phy->rx_octet`，库成帧）或 `RX FRAME`（`phy->rx_frame`，PHY 交付整帧）/ `TX BYTE`（`tx_octet` + `tx_done`）或 `TX FRAME`（`tx_frame`）；TX 模式决定 `IOLINK_PD_IN_BUFFERS`（2/3） |
| `IOLINK_CONCURRENCY` / `IOLINK_FENCE_LEVEL` | `SINGLE`/`ISR`/`SMP`，决定 `IOLINK_NEED_*` 与是否需要临界区 / 屏障等级 `COMPILER`/`DEVICE`/`SMP`，由 port 声明，错配编译期报错 |
| `IOLINK_STATS_MODE` | `SHARED`（默认，共享计数）/`SPLIT`（分上下文计数，读取时求和） |
| `IOLINK_WORKSPACE_EMBEDDED` | 1=上下文内嵌 ISDU/DS scratch；0=只留指针，必须提供 `iolink_workspace_t` |
| `IOLINK_PHY_FEATURE_ISR_TX_ONLY` / `IOLINK_PHY_FEATURE_TX_BUSY` | 前者只提供 `IOLINK_STACK_FLAG_REQUIRE_ISR_TX` 的构建默认值（运行时判定点是 `IOLINK_CAP_REQUIRE_ISR_TX`）；后者决定 TX FRAME 下是否要求 `tx_busy()`（否则 PD-in 租约保持到下次捕获） |
| `IOLINK_FEATURE_DATA_STORAGE` / `IOLINK_FEATURE_SYSTEM_COMMAND` / `IOLINK_FEATURE_EVENTS` | 是否编译 DS 引擎与 ISDU 0x0003 / SystemCommand 处理 / 事件引擎、诊断注册表、DDS、CKS 事件标志与故障轮询 |
| `IOLINK_FEATURE_VALIDATE` | 1=初始化时走一遍应用 OD 表自检并返回 `IOLINK_DEVICE_INIT_ERR_OD`；0=省掉该自检 `.text`，表宏的编译期检查仍生效 |
| `IOLINK_PD_IN_MAX_SIZE` / `IOLINK_PD_OUT_MAX_SIZE` / `IOLINK_OD_MAX_SIZE` | PD/OD 缓冲上限（配置长度不得超过） |
| `IOLINK_MBX_SLOTS` / `IOLINK_REPLY_PLAN_SLOTS` | 帧邮箱深度（默认 4）/ 应答计划槽位（默认 40，按 4 个状态切片使用；纯 Type-0 可降到 30）；满时分别计 `isr_mailbox_drops` / `reply_plan_overflows` |
| `IOLINK_ISDU_BUFFER_SIZE` / `IOLINK_DS_IMAGE_MAX` | 单次 ISDU 事务上限（决定 `iolink_isdu_scratch_t` 各缓冲容量）/ 一次序列化与下载暂存的上限（决定 `ds_stage` 容量） |
| `IOLINK_EVENT_QUEUE_SIZE` / `IOLINK_EVENT_PENDING_MAX` | 事件队列深度 / 同时活动的条件数；DDS 快照容量取 `IOLINK_EVENT_PENDING_MAX`（编译期上限 64） |
| `IOLINK_EVENT_MIN_APPEAR_MS` / `IOLINK_EVENT_MIN_REPEAT_MS` / `IOLINK_DIAG_PULSE_HOLD_MS` | A.6.4 两个窗口的构建默认值（可被 `stack.event_min_*_ms` 覆盖）/ PULSE 诊断源的保持窗口 |
| `IOLINK_TIMING_ENFORCE_DEFAULT` | `iolink_build_caps_t::timing_enforce_default` 的初值 |

运行期能力位（没有对应的编译期开关）：

| 能力位 | 解析来源 |
| :--- | :--- |
| `IOLINK_CAP_WAKEUP` | `detect_wakeup` 是否为 NULL |
| `IOLINK_CAP_SIO_CQ` | `set_cq_line` 是否为 NULL |
| `IOLINK_CAP_PD_IN_CALLBACK` | `on_pd_input` 是否为 NULL（两条 PD-in 路径共存） |
| `IOLINK_CAP_COMPAT_*` | `iolink_stack_config_t::compat_flags` |

最小镜像直接关闭 `IOLINK_FEATURE_DATA_STORAGE` 与 `IOLINK_FEATURE_EVENTS`。

集成注意（按当前代码实际调用点）：

- 主上下文按 `iolink_device_process()` 的返回值驱动：`IOLINK_PUMP_NOW` 立刻再调一次，
  其余值决定本轮等待上限（`IOLINK_PUMP_FOREVER` 可阻塞到中断唤醒）。ISDU 写段与
  计划命中但执行失败的帧只在主泵运行时被搬运；应用阻塞（EEPROM/升级）不会产生窗口外应答。
- 当 `phy->stack_timer_start != NULL` 时，PHY 必须在 Timer B 到期时调用
  `iolink_dll_on_stack_tick()`，否则 `iolink_device_process()` 会被授权门控挡住并返回
  `IOLINK_PUMP_FOREVER`；Timer A 超时则应调用 `iolink_dll_on_rx_timeout()`。
  `iolink_device_process_isr()` 在 PHY 数据中断中调用，其返回值决定是否唤醒主泵任务；
  host 模拟可用主循环驱动，但真实设备不要与主循环并发进入。
- `TYPE_1_1` 在本路径初始化时被拒绝；固定 Annex A 类型必须使用匹配的 PD/OD 布局。
  `IOLINK_PHY_FEATURE_TX_BUSY=1` 的 TX FRAME 构建要求 PHY 提供 `tx_busy()`，否则返回
  `IOLINK_DEVICE_INIT_ERR_PHY`。本路径还要求临界区真实可用（token 形式的
  `iolink_critical_enter/exit` 弱符号，或端口用宏接管）；初始化会校验。`SINGLE` 档
  不需要临界区，库也不引用该符号。
- `src/dll*.c`（`dll_isr*.c` 除外）只包含 `dll_main.h`，看不到 ISR 独占字段；新增
  跨上下文访问必须走 `shared` 或既有 API，否则 `tools/check_ownership.sh` 失败。
  这条规则约束的是可见性，不是写权限（3.1 节）。

---

## 8. 关键代码索引

| 主题 | 入口 |
| :--- | :--- |
| 设备初始化/主循环 | `iolink_device_init()`、`iolink_device_process()` |
| 主泵调度返回值 | `device_pump_delay_ms()`、`device_pump_spin_guard()`、`iolink_device_service_lag()` |
| ISR 唤醒提示 | `iolink_device_process_isr()`、`dll_isr_note_main_work()` |
| 应用状态回调 | `device_state_cb()`、`device_run_app_callbacks()` |
| PD 更新/读取 | `iolink_device_pd_input_update()`、`iolink_device_pd_output_read()` |
| DLL 初始化/主处理 | `iolink_dll_init()`、`iolink_dll_process()` |
| 应答计划 | `iolink_dll_publish_reply_plans()`、`dll_isr_plan_lookup()`、`dll_isr_plan_execute()` |
| 状态迁移 | `dll_set_state()`、`DLL_SM_ROWS`、`iolink_dll_sm_cell()` |
| 完整帧校验/分流 | `dll_process_complete_frame()`、`dll_frame_validate()`、`dll_sm_classify()` |
| 通道分发与应答 | `dll_dispatch_od()`、`dll_handle_operate_type0()`、`dll_handle_type0_od_write()`、`dll_handle_operate_type1_2()`、`dll_send_od_reply()` |
| MasterCommand/Fallback | `dll_handle_master_command()`、`dll_handle_fallback_command()`、`dll_apply_master_command()` |
| 截止时间表 | `iolink_timer_id_t`、`iolink_dll_timer_contract()`、`dll_timers_dispatch()` |
| ISR 泵 | `iolink_dll_process_isr()`、`dll_isr_drain()` |
| ISR ISDU 快照读/写累计 | `dll_isr_isdu_od()`、`dll_isr_consume_isdu_write()`、`iolink_isdu_od_write()` |
| ISDU 写接管/读/组帧 | `iolink_isdu_process()`、`iolink_isdu_od_read()`、`isdu_decode_service()`、`isdu_frame_response()` |
| ISDU 索引分发 | `handle_standard_commands()`、`isdu_serve_entry()` |
| 对象字典 | `iolink_od_find()`、`iolink_od_find_app()`、`iolink_od_read_value()`、`iolink_od_write_value()` |
| SystemCommand | `handle_system_command()`、`iolink_isdu_execute_system_command()` |
| Data Storage 服务 | `handle_data_storage()`、`iolink_ds_serialize()`、`iolink_ds_stage_param()`、`iolink_ds_apply_image()` |
| DS 初始化/来源绑定 | `iolink_ds_init()`、`iolink_ds_bind_sources()` |
| 参数写入/持久化通知 | `iolink_od_write_value()`、表项 `validate`/`on_change` |
| DS_UPLOAD_FLAG 持久化 | `iolink_ds_request_upload()`、`iolink_ds_clear_upload()`、`iolink_ds_set_flag_persist()` |
| 事件 | `iolink_event_trigger()`、`iolink_events_process()`、`iolink_events_reset()`、`iolink_events_reset_request()`（ISR 侧） |
| 诊断派生视图 | `iolink_diag_set_level()`、`iolink_diag_service()`、`iolink_diag_device_status()`、`iolink_diag_dds_snapshot()` |
| 能力位/工作区/校验 | `iolink_caps_resolve()`、`iolink_caps_has()`、`iolink_isdu_bind_workspace()`、`iolink_ds_bind_workspace()`、`iolink_checksum6()` |
| 编译期开关 | `include/iolinki/config.h` |
