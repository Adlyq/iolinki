# iolinki 单元测试二次查证事实报告

- 仓库：`/home/adlyq/CLionProjects/iolinki`
- 基线：`b900d106dba5d5fe796c3d137b8ecd64ba600cb1`
- 范围：CTest 注册的 85 个测试
- 首轮问题清单：`/tmp/opencode/iolinki-test-cr-round2.md`
- 二次查证中间记录：`/tmp/opencode/iolinki-test-cr-round2-partial.md`
- 结论：**VERIFIED FAIL**
- 工作区未修改；只有原有的未跟踪目录 `.opencode/memory/`

## 1. 统计

96 条重点问题，按二次查证及动态变异结果分级：

| 状态 | Blocker | Major | Minor | 合计 |
|---|---:|---:|---:|---:|
| CONFIRMED | 2 | 55 | 16 | 73 |
| PARTIAL | 0 | 9 | 9 | 18 |
| REFUTED | — | — | — | 5 |
| 合计 | 2 | 64 | 25 | 96 |

`B18` 与 `F11` 是同一 TX 排空无上限问题的两个位置，问题项计数时合并，ID 计数仍为两条。

## 2. 运行基线

| 配置 | 结果 |
|---|---|
| 默认 BYTE，85 个 CTest | 85/85 通过，13.30s |
| FRAME/FRAME，注册 82 项 | 81 通过、1 预期跳过、0 失败，CTest 3.15s |
| `test_phy_l6362a_raw` 完整顺序 | 12/12 通过 |
| `test_phy_l6362a_raw` 单跑 `test_rx_frame_wraps` | SIGSEGV，cmocka 退出 1 |

动态变异均在 `/tmp/opencode` 的隔离源码树中完成；当前仓库 HEAD 未变。

## 3. 逐条事实

### A. 核心报文、reply-plan、SystemCommand、ISDU

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| A1 | CONFIRMED Major | `tests/test_dll.c:146,245` | `deliver_type0_read()` 只返回 `tx[0]`，`read_dpp1_type2v()` 也只返回首字节；CKS 和状态位未断言。动态把 DPP1 Type-0 读 CKS bit0 翻转，`test_dll` 仍通过，trace 显示 220 帧中 121 帧被改变；再把状态位 bit6 翻转并重算 CKS，测试仍通过。 |
| A2 | PARTIAL Major | `tests/test_dll.c:871,980,1121` | 复位测试只断言 `state != OPERATE`；STARTUP 用例接受 `AWAITING_COMM || STARTUP`。错误状态也可能满足这些条件。未做动态变异。 |
| A3 | REFUTED | `tests/test_dll.c:1546` | DeviceID 原始值用于“拒绝覆盖并跨重启保持”的不变量基线；身份字节正确性另由 `tests/test_od_characterization.c:234` 的独立字面量向量覆盖。 |
| A4 | CONFIRMED Major | `tests/test_dll.c:542,577,612` | ISDU IDLE、诊断和 Event 用例只断言长度。IDLE 服务字节在其他测试有覆盖，但 DLL 线上诊断载荷、CKS Event 位仍未断言。 |
| A5 | CONFIRMED Major | `tests/test_dll.c:657` | PREOPERATE Type-0 OD 写只检查 ACK 长度和状态，未观察 `req_buf/req_idx/stage_state`。通用 Type-0 ISDU 写入口在 `test_isr_observability` 有覆盖，但不包含本用例的 `TYPE_1_2 + od_width=2` 配置。 |
| A6 | PARTIAL Minor | `tests/test_reply_plan.c:1050` | 新应答期望取自生产 `resp_store[PUB_SEL]`。动态选错发布槽的变异存活；但 `resp_store[0]` 与 `resp_store[1]` 当前都指向同一 `resp_frame`，实际字节未变。“不识别新应答”变异会被测试杀死。 |
| A7 | CONFIRMED Major | `tests/test_reply_plan.c:1057` | 已有 RESPONSE_READY 后发 ABORT，主泵后只比较写代数。动态变异保留旧 4 字节发布视图，测试仍 28/28 通过；GDB 显示变异后 `state=RESPONSE_READY`、`pub len=4`。 |
| A8 | CONFIRMED Major | `tests/test_reply_plan.c:1212` | 注释称“读 ABORT 后立即写 START”，实际发送的是 `IOLINK_FLOWCTRL_IDLE`，不走 ABORT 分支。 |
| A9 | CONFIRMED Major | `tests/test_reply_plan.c:482,530` | CKS-only ACK 只断言长度 1，不校验字节内容。 |
| A10 | CONFIRMED Major | `tests/test_reply_plan.c:708` | 重发风暴只检查 `req_idx==4`、`req_buf[1]`、`stage_state`。动态破坏 `req_buf[0]`、`req_buf[2]` 和 `req_total` 后，`test_reply_plan` 仍通过。 |
| A11 | PARTIAL Major | `tests/test_reply_plan.c:1511,1650` | gap/restart 后未运行主泵验证退休和恢复；底层 gap 由 `test_isdu_wire` 覆盖，restart 由 `test_isr_atomicity` 覆盖，缺 DLL 帧到主泵发布快照的集成路径。 |
| A12 | PARTIAL Major | `tests/test_system_commands.c:49` | 零长度 SystemCommand 已由 `test_od_characterization` 覆盖；多字节和无副作用未覆盖。动态让 2 字节 `{0x80,0x81}` SystemCommand 被接受并按首字节执行设备复位后，`test_system_commands` 仍 31/31 通过。 |
| A13 | CONFIRMED Major | `tests/test_system_commands.c:389` | Parameter 锁下只启动 DS 下载，没有实际写参数。动态让锁错误拒绝下载期间的参数写，目标用例仍通过。 |
| A14 | CONFIRMED Major | `tests/test_system_commands.c:580,1152` | Store 用例手工清 `upload_event_pending` 并直接触发事件；负例不检查事件队列。动态删除设备泵中真实 `DS_UPLOAD_REQ` 发布后，`test_system_commands` 仍 30/30 通过。 |
| A15 | REFUTED | `tests/test_system_commands.c:617` | 该用例验证 Store 前后 checksum 不变这一不变量；Store 空应答由同文件其他断言覆盖。 |
| A16 | CONFIRMED Major | `tests/test_system_commands.c:778` | DataStorageIndex 可读性用 `n>0`。动态注入两字节否定应答 `{0x80,0x20}` 后，原断言仍通过。 |
| A17 | PARTIAL Major | `tests/test_system_commands.c:375,819,1117` | DownloadStart 重启已有较强测试；UploadStart 重启只验证状态相同。动态让活动上传再次 UploadStart 不刷新/不重启后，测试仍 30/30 通过。 |
| A18 | CONFIRMED Major | `tests/test_system_commands.c:343` | 声称验证 DS 锁下允许上传，但第 355 行在上传前清除锁。动态保留 `IOLINK_LOCK_DS` 后测试仍通过；`test_ds` 直接调用 DS handler 层覆盖该行为，SystemCommand 端到端仍缺失。 |
| A19 | CONFIRMED Major | `tests/test_isdu.c:1454` | DPP1 SystemCommand 从新上下文开始，旧应答本来就是空，`response_len==0` 不能证明丢弃旧应答。动态删除末尾 `isdu_read_reset()` 后，`test_isdu` 仍通过。 |
| A20 | REFUTED | `tests/test_isdu.c:1381` | 生产 `is_idle` 已检查读状态和发布代/ack 代；在途写由 `test_isdu_stage` 与 `test_isdu_wire` 交叉覆盖。 |
| A21 | PARTIAL Minor | `tests/test_isdu.c:675,825,1097` | DS `image_len/current_checksum` 期望直接取自生产字段；身份字段已有独立字面量测试，故仅 DS oracle 缺口保留。 |

### B. ISR、时序、原子性、槽位

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| B1 | CONFIRMED Major | `tests/test_isr_observability.c:170,879` | `tx_observed_len()` 在没有新交付时返回旧 `tx_n`；分段写循环无 `tx_reset()`。动态漏发第 2 个分段写 ACK 后，`test_isdu_write_consumed_by_isr` 仍通过，`tx_n=1` 的上一段被当作新 ACK；漏发第 1 段会失败。 |
| B2 | CONFIRMED Major | `tests/test_isr_observability.c:424,453,812` | 多处只验长度或首字节；`type0_isdu_exchange()` 不验长度。 |
| B3 | CONFIRMED Major | `tests/test_isr_observability.c:1166` | Timer A/B 只验计数非零。动态改成 `B_start → A_stop` 后测试仍通过。 |
| B4 | CONFIRMED Major | `tests/test_isr_observability.c:846` | 坏 CRC 后未检查 TX pending/active/捕获长度，遗留字节可被下一用例清零。 |
| B5 | CONFIRMED Major | `tests/test_device_time_source.c:86` | init 后时钟未推进。动态让事件引擎冻结 init 快照后，测试仍 3/3 通过。 |
| B6 | PARTIAL Minor | `tests/test_stats_split.c:51,86` | 统计值由 setter/直接宏注入，未走真实 ISR 路由。动态让 SPLIT 的 ISR 统计误写主槽，`test_stats_split` 失败，说明槽身份断言能杀死该变异；真实 call-site 路由仍未被驱动。 |
| B7 | CONFIRMED Major | `tests/test_isr_observability.c:586` | 页读地址为 0，期望来自生产访问器；地址 0 固定为 0。 |
| B8 | CONFIRMED Major | `tests/test_device_requires_critical.c:55` | SINGLE/no-critical 分支没有可运行 CTest 配置；成功断言只排除 `ERR_CRITICAL`，其他错误也可通过。 |
| B9 | CONFIRMED Major | `tests/test_isr_stability.c:155,223` | 空闲到期递增 `idle_timeouts`，测试检查 `b_timeout_errors`。动态把 `idle_timeouts++` 改成 `b_timeout_errors++` 后，测试仍通过。 |
| B10 | CONFIRMED Major | `tests/test_isr_consumed_timing.c:424` | 交接时间戳没有在双读窗口注入发布。动态删除第二次序号复读后，测试仍通过。 |
| B11 | CONFIRMED Major | `tests/test_isr_atomicity.c:43,339,375,745` | 临界区只计数。动态把 busy 检查移到临界区外但保留 enter/exit 后，测试仍 12/12 通过。 |
| B12 | CONFIRMED Major | `tests/test_isr_atomicity.c:471` | 嵌套泵未制造需延迟工作。动态删除 `isr_reentry_pending=1` 后，测试仍 12/12 通过。 |
| B13 | CONFIRMED Blocker | `tests/test_isdu_slots.c:339,362` | busy 窗口由测试手工设置 `req_busy_sel`；真实 claim 后没有注入。动态删除 `src/isdu.c:858` 的 `req_busy_sel=sel` 后，`test_isdu_slots` 仍 5/5 通过。 |
| B14 | PARTIAL Minor | `tests/test_isdu_slots_small.c:124` | 先 pump A 再投递 B，没有双请求同时 pending。动态破坏第二槽切换后测试失败，说明槽切换本身有检测力；真实容量边界仍未覆盖。 |
| B15 | CONFIRMED Major | `tests/test_port_capabilities.c:60` | SINGLE 分支在矩阵中不可运行，`target_minimal` 设置 `BUILD_TESTING=no`。 |
| B16 | CONFIRMED Major | `tests/test_isr_isdu_snapshot.c:313` | Busy/No Service 通过 `test_set_isdu_published()` 直接注入，绕过主泵快照生产。动态把主泵 Busy 位清成 No Service 后，测试仍通过。 |
| B17 | PARTIAL Minor | `tests/test_isr_cutpoints.c:46,134` | 本地 helper 自己递增丢弃计数；生产邮箱丢弃路径已由 `test_isr_observability` 覆盖。 |
| B18 | CONFIRMED Minor | `tests/test_isr_atomicity.c:538,548,800` | TX 排空 `while` 无上限，CTest 未设 TIMEOUT。 |

### C. Data Storage、events/diag、conformance-gaps、生成器

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| C1 | CONFIRMED Major | `tests/test_ds.c:34,394,826,962` | checksum 测试只验确定性和改字节后变化，其他期望直接调用生产 `iolink_ds_calc_checksum()`。动态把 Fletcher-32 全套替换成错误 CRC-32 后，`test_ds` 与 `test_system_commands` 均通过。 |
| C2 | CONFIRMED Major | `tests/test_events.c:77` | 溢出只验丢弃计数和队列非空。动态让满队列丢弃 Error、保留 Notification 后，`test_events` 仍通过；探针显示 `error_queued=false`、4 条 Notification 保留。 |
| C3 | CONFIRMED Major | `tests/test_diag.c:316` | pending 耗尽只验触发数、丢弃一次和 `status>=2`。动态让第 9 个条件覆盖旧项后，`test_diag` 仍通过；探针显示原 8 项只剩 7 项。 |
| C4 | CONFIRMED Major | `tools/gen_dll_statemachine.py:81` | `parse_rows()` 扫描整个头文件，不比较块内 `X(` 数量。动态注入一条 clause 含转义引号的额外宏行后，`X(` 为 50、解析 49，`--check` 仍输出 OK 并返回 0。 |
| C5 | CONFIRMED Major | `tests/test_conformance_gaps.c:436,483,980` | 0070 只操作事件引擎；0072 只推进 2 ms 并调用事件处理；0073 只重新初始化局部上下文。三者未进入 PREOPERATE/OPERATE，未执行通信中断或完整掉电重连。 |
| C6 | REFUTED | `tests/test_conformance_gaps.c:408` | 输出缓冲已预填 `0xFF`，helper 按长度拷贝，测试已断言精确长度和每个返回字节为零。 |
| C7 | CONFIRMED Minor | `tests/test_conformance_gaps.c:207` | MasterCycleTime 期望在处理后从同一可变生产字段读取；未动态验证。 |
| C8 | CONFIRMED Minor | `tests/test_ds.c:918` | 0079 注释称 1 s 超时已到，但未安装/推进假时钟；DS handler 本身无时间字段。 |
| C9 | CONFIRMED Minor | `tests/test_events.c:361` | 运行时 `min_repeat_ms` 只验字段赋值。动态让事件引擎始终使用默认 repeat 值后，`test_events` 仍 28/28 通过。 |

### D. OD、spec constants、config、状态机/timer

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| D1 | CONFIRMED Major | `tests/test_od_app.c:142,866` | U16 写 1 字节期望 `0x8033`。V1.1.5 PDF 第 275/277 页规定长度不足为 `0x8034`。动态把实现改成 `0x34` 后，`test_od_app` 两处断言失败。 |
| D2 | CONFIRMED Major | `tests/test_od_app.c:625` | 截断请求用例设置 `ctx.od=NULL`，只断言否定应答标记。动态放宽解析拒绝后 `test_od_app` 仍 15/15 通过；3 个向量返回 `0x23` 而非 `0x11`。 |
| D3 | CONFIRMED Major | `tests/test_od_characterization.c:146` | 零长度 SystemCommand 期望 `0x8011`。V1.1.5 PDF 第 264 页规定长度为 1；第 277 页规定不足为 `0x8034`。动态把实现改成 `0x34` 后断言失败。 |
| D4 | CONFIRMED Major | `tests/test_conformance_untested.c:329` | SDCI_TC_0131 只重建局部 `events` 并手工重触发，未执行设备 Power OFF/ON 和重启后重新宣告。动态探针未回传。 |
| D5 | CONFIRMED Major | `tests/test_conformance_untested.c:531` | 0316 的 `before/after` 都是默认 Config1；power-cycle 夹具本身恢复默认值，不能证明非默认参数保持。 |
| D6 | PARTIAL Minor | `tests/test_conformance_untested.c:661,706` | 测试在断言前手工调用 factory-reset/back-to-box 完成钩子；DS 参数复位、标志清除和 0x83 停机另有测试覆盖，但端到端命令副作用仍被钩子掩盖。动态探针未回传。 |
| D7 | CONFIRMED Major | `tests/test_conformance_device.c:348` | 0146 只断言 DS 内部返回 `-4`。动态把线上映射从 `0x8041` 改成 `0x8040` 后，`test_conformance_device` 仍 7/7 通过。 |
| D8 | PARTIAL Minor | `tests/test_config_trim.c:54` | 裁剪宏只在测试 TU 生效，链接默认 `libiolinki.a` 和默认 helper。动态测得测试 TU `sizeof(iolink_dll_main_t)=2792`、默认库 `4848`；`iolink_isdu_ctx_t` 为 656 vs 1616。测试只验证 TU 内布局。 |
| D9 | CONFIRMED Minor | `tests/test_od_validate.c:51` | 校验失败路径只验错误码，无回调计数/存储哨兵。动态让运行时校验失败额外调用 `on_change`，`test_od_validate` 仍通过。 |
| D10 | CONFIRMED Minor | `tests/test_timer_table.c:117` | 64 位回绕只验比较函数和选表，未推进到真实分发。动态把回绕安全比较改成裸 `now < deadline` 后，`test_timer_table` 仍 10/10 通过。 |
| D11 | CONFIRMED Minor | `tests/test_spec_conformance.c:191` | 用首字节 `!=0x80` 判断非错误。动态给 ErrorCount 合法值 `0x8001` 后，原断言误判失败，实际响应 `{0x80,0x01}`。 |
| D12 | CONFIRMED Minor | `tests/test_ident_indices.c:147` | 写入值和回读期望都用 `IOLINK_ACCESS_LOCKS_IMPLEMENTED`；合掩码漏位会自洽通过。 |

### E. device/application、PD/capability、PHY

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| E1 | CONFIRMED Major | `tests/test_integration_full.c:79` | 事件集成只断言应答长度 1，不验 CKS Event 位。动态探针未回传。 |
| E2 | CONFIRMED Major | `tests/test_reference_device.c:29` | 唯一读周期在 `reference_device_tick()` 之前，之后只验示例字段。动态让 tick 发布 `{0xDE,0xAD,0xBE}` 或 `valid=false`，测试均通过。 |
| E3 | CONFIRMED Major | `tests/test_reentrant_device.c:25` | 只顺序初始化两个实例并读取配置/标签；没有交错运行 `process/process_isr`、PD 或回调。 |
| E4 | CONFIRMED Major | `tests/test_application.c:88` | OPERATE 和 PD 回调断言位于条件分支。动态阻止进入 OPERATE 后，`test_application` 仍 3/3 通过，`test_application.c:137-138` 执行次数为 0。 |
| E5 | CONFIRMED Major | `tests/test_app_pd_callback.c:67` | mock 恒返回 true。动态把实现改成忽略 false、固定发布 valid=true后，原测试仍通过；把 mock 改 false 并断言 false 后变异被杀死。 |
| E6 | CONFIRMED Major | `tests/test_pd_lease.c:80` | 租约恢复由 `test_set_pd_in_captured(...,0xFF)` 手工制造。动态删除 BYTE TX 帧末 `b_pd_in_captured=0xFF` 后，`test_pd_lease` 仍通过。 |
| E7 | CONFIRMED Major | `tests/test_pd_lease_frame.c:67` | BUSY 时只检查 captured 槽 `first`，不检查 active 槽 `second`。动态在返回 BUSY 前覆盖 active 槽后，`test_pd_lease_frame` 仍通过。 |
| E8 | CONFIRMED Major | `tests/test_phy_l6362a_raw.c:258` | `rx_dma_buffer()` 在 `boot()` 前读取 `DMA1_Channel1->CMAR`。`CMOCKA_TEST_FILTER=test_rx_frame_wraps` 单跑触发 SIGSEGV；带前序 `test_rx_frame` 运行通过。GDB 显示入口 `CMAR=0`、缓存指针 `0x555500000000`。 |
| E9 | CONFIRMED Major | `tests/test_phy_l6362a_raw.c:385` | 只检查第二帧最终状态。动态删除第一帧 `TxFrameComplete()` 后，测试仍 12/12 通过。 |
| E10 | CONFIRMED Major | `tests/test_phy_l6362a_raw.c:141` | 初始化未断言 `RTOR==1`。动态把 `RTOR` 改为 0 后，测试仍 12/12 通过。 |
| E11 | CONFIRMED Minor | `tests/test_phy_l6362a_raw.c:30,586` | BRR、gap ARR、时间期望复制生产公式；未动态验证。 |
| E12 | CONFIRMED Minor | `tests/test_switching_sensor.c:42` | 无效读数从 `active=false` 开始。动态删除无效读数清 `active` 后，测试仍通过。 |

### F. error/log/locking/master-lost、ISDU-wire/TX

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| F1 | CONFIRMED Blocker | `tests/test_master_lost.c:113` | 缺“丢失→离开 OPERATE→process→重入 OPERATE”。动态复现终态 `lost_calls=1/online_calls=0/internal_lost=0/state=OPERATE`；恢复后再 process 会重复 lost。 |
| F2 | CONFIRMED Minor | `tests/test_error_recovery.c:57` | 通信超时用例无行为断言、未推进时间；真实 T_DSIO 已由 `test_sio_fallback` 覆盖。 |
| F3 | CONFIRMED Major | `tests/test_error_recovery.c:40` | CRC 恢复只验最终 `events_pending`。动态把 CRC 诊断批次从 3 改为 1，使前两次也发事件后，测试仍通过。 |
| F4 | CONFIRMED Minor | `tests/test_timing.c:27` | 两个 `usleep` 用例验证测试辅助时钟，受宿主调度影响。 |
| F5 | REFUTED | `tests/test_log_compiled_out.c:46` | 该目标只验证测试 TU 的日志宏移除；整库关闭由 `size_matrix` 的 `logs_off` 配置覆盖。 |
| F6 | CONFIRMED Major | `tests/test_locking.c:33` | 未覆盖 `iolink_events_reset()` 和带 ISR pulse 的 `iolink_diag_service()`。动态删除 `events_reset` 临界区后，`test_locking` 仍通过。 |
| F7 | CONFIRMED Minor | `tests/test_isdu_wire.c:603` | 读 COUNT 回绕的 `wraps>=1` 由测试自身生成序列决定；真实 ISR 回绕在 `test_isr_observability` 有覆盖。 |
| F8 | CONFIRMED Minor | `tests/test_isdu_stage.c:74` | 读复位前未预置非默认读状态。动态把 `isdu_read_reset()` 改成空操作后，`test_isdu_stage` 仍通过；objdump 确认空操作进入二进制。 |
| F9 | CONFIRMED Major | `tests/test_tx_busy.c:66` | mock 丢弃 TX data/len，只统计调用次数。动态翻转即时 TX 应答 CKS bit0 后，`test_tx_busy` 仍 3/3 通过，覆盖率确认变异行执行 1 次。 |
| F10 | PARTIAL Minor | `tests/test_tx_busy.c:192` | 本文件只有静态双槽断言；`test_pd_lease_frame` 已运行期覆盖双槽切换、BUSY 和租约回收。 |
| F11 | CONFIRMED Minor | `tests/test_master_lost.c:183` | TX 排空 `while` 无上限，CTest 未设 TIMEOUT；与 B18 同根因。 |

### G. Python IODD/traceability/PTY

| ID | 结论/级别 | 位置 | 事实与复现/证据 |
|---|---|---|---|
| G1 | PARTIAL Major | `tools/conformance_device_master.py:809,869,955` | 0x82/0x83 后立即发送会改参数/计数的 `factoryreset/backtobox`。动态完整 no-op 0x82/0x83 会被 CTest 捕获；仅删除 0x82 诊断清除和 0x83 停通信效果后测试仍通过。探针显示 0x83 后仍为 OPERATE，0x82 后活动事件仍在。 |
| G2 | CONFIRMED Major | `tools/test_conformance_iodd_oracle.py:62` | 启动 type0，却使用 full profile 的 PD 3/1 期望，未校验 profile 一致。 |
| G3 | CONFIRMED Major | `tools/test_conformance_iodd_oracle.py:18,119` | 不读取实际 `device.xml`，参数期望来自 JSON/硬编码。动态把 Config1 XML 访问权限改成 `ro` 并重盖 CRC 后，oracle 仍 PASS。 |
| G4 | CONFIRMED Major | `tools/conformance_device_master.py:526,573` | 0072 只确认事件队列；0073 上电前基线已为空，`0x8C12` 未 clear，0373 使用受污染 baseline。 |
| G5 | PARTIAL Major | `tools/conformance_device_master.py:598` | 生产当前已有 sub0 冷读刷新，但测试先读 checksum 预热。动态删除冷读刷新后，master 与 oracle 均 PASS。 |
| G6 | CONFIRMED Major | `tools/conformance_device_master.py:272,428` | `require_ok()` 可把 No Service `b"\x00"` 当成功；ISDU 解码不验声明长度、I-Service、CHKPDU。 |
| G7 | PARTIAL Major | `tools/conformance_device_master.py:115,215` | 接收侧丢弃 CKS/CHKPDU；只按 1/2 字节读取，不拒绝尾随字节。 |
| G8 | PARTIAL Minor | `tests/test_od_iodd_export.py:33,66` | 生成器自洽测试和生成器共用 `parse_od_source()`。动态注入 datatype/access/name 错误后，完整 `test_od_iodd_export.py` 因 shipped XML 基准失败；单独 `test_generator_exports_table_variables` 仍通过。 |
| G9 | PARTIAL Major | `tools/test_iodd_cli.py:101` | 当前报 `unsafe filename`，不是文件不存在；删除路径防护后仍会因文件缺失失败，负例仍可能通过。 |
| G10 | PARTIAL Major | `tools/test_iodd_cli.py:116` | 当前报 `Unresolved datatypeId`；未重盖 CRC，删除引用检查后会因 CRC 失败继续通过。 |
| G11 | CONFIRMED Major | `tools/check_conformance_traceability.py:299` | 只比较 clause/symbol 集合。动态交换 `IOLINK_T1_MAX_BITS` 与 `IOLINK_T2_MAX_BITS` 的 clause 归属后，校验仍 PASS。 |
| G12 | CONFIRMED Minor | `tools/check_conformance_traceability.py:127` | `#else` 被当作增加 depth，`#elif` 未处理；当前仓库无 `#if 0`。 |
| G13 | CONFIRMED Major | `tools/conformance_device_master.py:98` | `close()` 不检查子进程退出码。动态包装器让设备正常结束后返回 23，两个 harness 仍输出 PASS 且退出 0。 |

## 4. 动态验证记录

| 对象 | 操作 | 观察到的事实 |
|---|---|---|
| F1 | 运行最小 master-lost 序列 | `lost_calls=1/online_calls=0/internal_lost=0`；恢复后再 process 变成 `2/0/1` |
| B13 | 删除 `req_busy_sel=sel` | `test_isdu_slots` 5/5 通过 |
| A1 | 翻转 DPP1 Type-0 CKS/状态位 | `test_dll` 通过；220 帧中 121 帧改变 |
| A6 | 发布选择器选错槽 | 测试通过；换“不识别新应答”后测试失败 |
| A7 | 保留 ABORT 前发布视图 | 测试 28/28 通过；GDB 见旧 4 字节视图 |
| A10 | 破坏 `req_buf[0]/[2]/req_total` | 测试通过 |
| A12 | 2 字节 SystemCommand 执行复位 | 测试 31/31 通过 |
| A13 | Parameter 锁拒绝 DS 下载写 | 测试通过 |
| A14 | 删除真实 `DS_UPLOAD_REQ` 发布 | 测试 30/30 通过 |
| A16 | 注入 `{0x80,0x20}` | `n>0` 断言通过 |
| A17 | UploadStart 不刷新/重启 | 测试 30/30 通过 |
| A18 | 保持 `IOLINK_LOCK_DS` | 测试通过 |
| A19 | 删除 SystemCommand 末尾 read reset | `test_isdu` 通过 |
| B1 | 漏发第 2 段写 ACK | 测试通过；第 1 段漏发才失败 |
| B3 | `B_start → A_stop` | 测试通过 |
| B5 | 冻结 init 时钟 | 测试 3/3 通过 |
| B6 | ISR 统计误写主槽 | 测试失败，变异被杀死 |
| B9 | `idle_timeouts++` 改 `b_timeout_errors++` | 测试通过 |
| B10 | 删除第二次 seq 复读 | 测试通过 |
| B11 | busy 检查移出临界区 | 测试 12/12 通过 |
| B12 | 删除 reentry pending | 测试 12/12 通过 |
| B14 | 第二槽切换破坏 | 测试失败，变异被杀死 |
| B16 | 主泵 Busy 位清成 No Service | 测试通过 |
| C1 | Fletcher-32 换成错误 CRC-32 | `test_ds`、`test_system_commands` 通过 |
| C2 | 满队列丢 Error | 测试通过 |
| C3 | 第 9 项覆盖旧 pending | 测试通过；原 8 项仅剩 7 |
| C4 | 额外不匹配宏行 | `X(`=50、解析 49、`--check` 返回 0 |
| C9 | 运行时 repeat 窗口失效 | 测试 28/28 通过 |
| D1/D3 | 修正为 `0x8034` | 两测试失败 |
| D2 | 放宽截断解析 | 测试 15/15 通过；3 个向量返回 `0x23` |
| D7 | `0x8041` 改 `0x8040` | 0146 通过 |
| D8 | 比较测试 TU 与默认库布局 | 2792 vs 4848；656 vs 1616 |
| D9 | 校验失败调用 `on_change` | 测试通过 |
| D10 | 回绕比较改裸比较 | 测试 10/10 通过 |
| D11 | ErrorCount `0x8001` | 原断言误判失败 |
| E2 | 错误 PD 内容/valid | 测试通过 |
| E4 | 阻止进入 OPERATE | 测试 3/3 通过，两条断言执行 0 次 |
| E5 | 忽略回调 false | 原测试通过；修正断言后变异被杀死 |
| E6 | 删除 BYTE 帧末租约释放 | 测试通过 |
| E7 | BUSY 前覆盖 active 槽 | 测试通过 |
| E8 | 单跑 `test_rx_frame_wraps` | SIGSEGV |
| E9 | 删除首帧 `TxFrameComplete()` | 测试 12/12 通过 |
| E10 | `RTOR=0` | 测试 12/12 通过 |
| E12 | 删除 active 清除 | 测试通过 |
| F3 | CRC 诊断批次 3→1 | 测试通过 |
| F6 | 删除 events_reset 临界区 | 测试通过 |
| F8 | read_reset 空操作 | 测试通过 |
| F9 | 翻转 TX CKS bit0 | 测试 3/3 通过 |
| G1 | 选择性删除 0x82/0x83 副作用 | 测试通过 |
| G3 | XML 访问权限改 ro | oracle PASS |
| G5 | 删除 sub0 冷读刷新 | master/oracle PASS |
| G8 | 注入解析字段错误 | 完整测试失败，生成器自洽测试通过 |
| G11 | 交换 clause 归属 | 校验 PASS |
| G13 | 设备结束返回 23 | harness PASS/退出 0 |

## 5. 已驳回项

| ID | 事实 |
|---|---|
| A3 | 身份正确性已有独立字面量测试；原 DeviceID 基线用于“拒绝覆盖并保持”的不变量。 |
| A15 | 该用例验证 Store 前后 checksum 稳定；Store 空应答已有其他断言。 |
| A20 | 生产 `is_idle` 已检查读状态和发布代；在途写有交叉覆盖。 |
| C6 | 输出缓冲已预填 `0xFF`，helper 按长度拷贝，零字节断言有效。 |
| F5 | 本目标只验证测试 TU 的日志宏移除；整库日志关闭由矩阵配置覆盖。 |

## 6. 未完成的动态探针

以下场景只有静态二次查证结论，动态探针未回传：

- D4：设备重启后重新宣告活动事件。
- C5：PREOPERATE 事件抑制/通信中断恢复的完整设备路径。
- D6：0x82 真实复位被禁用但保留手工完成钩子。
- E1：事件 CKS-only 应答漏置 Event 位。

## 7. 事实层面的总体判断

- 85 个注册测试在当前默认实现下全部通过。
- 默认 BYTE 和 FRAME 的套件通过不能证明测试有效：已有多项变异在完整套件中存活。
- 已确认两个 Blocker：F1 的真实恢复回调丢失，B13 的真实 busy claim 窗口无检测。
- 已确认规范错误码固化：D1/D3 的当前期望与 V1.1.5 PDF 不一致。
- 已确认多处测试只验证长度/计数/状态，或使用生产实现生成期望值。
- 已确认多处测试依赖前序用例状态、手工注入或测试夹具替代真实路径。
