# MEMORY

## m-mwutkzc87m iolinki：离开 OPERATE 后 on_master_online 丢失（已修复）
tags: iolink, iolinki, master-lost, callback, fixed
updated: 2026-11-26

### 问题（历史）

`on_master_lost` 已投递后离开 OPERATE，期间调用过 `iolink_device_process()`，内部 `master_lost` 与 Device 层 `master_lost_last` 都被清为 false，但不再产生 `on_master_online`；重入稳定 OPERATE 后仍为 false，不再产生恢复边沿。

### 修复（2026-11-26，b357cab0）

- `device_notify_master_lost()` 不再在非 OPERATE 分支清除 `master_lost_last`：离开 OPERATE 只暂停边沿，不遗忘已上报的丢失。
- 新增 `dll_sync_isr_state_side_effects()`：ISR 单独完成迁移到 OPERATE 时补做 master-lost 记账（清计数、刷新活动时间戳），保证重入后第一轮即产生 online 边沿；迁移到 STARTUP 时补做事件复位与 ISDU 作废。
- 回归：`tests/test_master_lost.c` 的 `test_master_lost_reentry_reports_online`（lost → STARTUP → process → OPERATE + 合法帧 → `online_calls==1`，且稳定后不重复上报），以及 `test_isr_state_operate_refreshes_master_activity`。

### 当前状态

已修复，BYTE/FRAME 全量通过。原复现脚本（`lost_calls=1 online_calls=0 internal_lost=0 state=OPERATE`）不再成立。

## m-mwveg265dc iolinki 回调审计（不可自愈类）：已全部修复，仅 0x83 state=6 受构建限制
tags: iolink, iolinki, callback, audit, fixed, verified
updated: 2026-11-26

### 结论

2026-11-26 已在 own_dev 上全部修复并提交（65702c5d..7373bb6c，8 个 commit），BYTE 87/87、FRAME 83/83、gates quick/build/test/gcc 与 build_matrix 全 PASS。原 15 项逐条状态：

1. ISR STARTUP 边沿丢失 —— 已修：删除旧单 bit pending，改为 `i_isr_startup_pending` 一次性指示，flush 先交付 STARTUP 再交付当前状态；其余中间状态仍按稳态最终一致合并（Table 45 T11/T12 仍满足）。
2. 主上下文旧迁移覆盖 ISR 新状态 —— 已修：`i_state_seq` + `dll_state_commit_if_seq()`，序号检查/比较/写入/自增同临界区；邮箱记录携带 `state_seq` 快照，读侧走 `dll_state_seq_load()`。
3. SMP 状态通知缺屏障 —— 已修：状态提交与序号读取均进临界区。
4. RX BYTE/FRAME 坏帧活动不一致 —— 已修：两条路径统一为“CRC+类型合法”才置 `i_isr_master_activity`；`iolink_dll_on_rx_timeout` 不再无条件保活。
5. 长 PD 应答不刷新活动 —— 已修：PD_TAIL 成功后调用 `dll_isr_touch_activity()`。
6. 0x80/0x81 不丢弃块传输 —— 已修；2026-11-26 追加：0x82/0x83 也丢弃（b0f97b54）。
7. DS 上传 flag/pending 残留 —— 已修：`ds_clear_upload_flag()` 同清 `upload_event_pending`/`upload_held`。
8. 应用复位事件早于 on_reset —— 已修：`on_reset(FACTORY/BACK_TO_BOX)` 通知、设备泵顺序与锁态扣留。
9. 出厂复位吞失败 —— 已修：返回首个错误，0x82/0x83 失败回 0x36。
10. DS 访问锁不符规范 —— 已修：锁定时 State_Property=0x06、所有 DS_Command（含 legacy sub0）0x8023、锁下不发 DS_UPLOAD_REQ、解锁补发。
11. 首帧全零有效 PD-in —— 已修：`iolink_dll_init` 发布 valid=false。
12. TX FRAME 失败丢旧租约 —— 已修：启动失败回滚 `b_pd_in_captured`。
13. HANDLER 写入成功后 on_change 失败不回滚 —— 已取消问题：`on_change` 改为 void 提交后通知，`validate` 是唯一拒绝点（65702c5d）。
14. 0x97 请求合并/竞态 —— 已修：改自由计数，主泵临界区取走并逐个记账。
15. 离开 OPERATE 后 on_master_online 丢失 —— 已修，见 `m-mwutkzc87m`。

### 仍遗留（已知限制，非回归）

- 0x83 Back-to-box 在 ISR/BYTE 构建下 `COMM_DISABLED` 只能经主泵路径到达（`dll_frame_drop_if_stopped()` 只在 `dll_process_complete_frame()` 调用）；conformance 断言改为实际可达的“继续应答 ≥3 个 MasterCycle”，未伪造 state=6。
- B10：`dll_take_isr_consumed_frame` 双读窗口内无可注入点，宿主单测无法覆盖；需要新增 fence fixture 才能补。

## m-mwveg266tp iolinki 回调审计（高频自愈类）：已全部修复
tags: iolink, iolinki, callback, audit, fixed, verified
updated: 2026-11-26

### 结论

2026-11-26 全部修复（65702c5d..7373bb6c），BYTE 87/87、FRAME 83/83、gates 与 build_matrix PASS。逐条：

1. 亚毫秒周期假丢失 —— 已修：master-lost 活动时间戳改微秒，`missed = elapsed_us / cycle_us`，deadline 不再向上取整到毫秒；补 400 µs 周期回归。
2. 邮箱满时 PD-out 连续丢失 —— 已修：PD-out latest-wins 双缓冲 + 原子发布字（`i_isr_pd_out`/`i_isr_pd_out_pub`），ISR 每帧更新、主泵经 `dll_pd_out_take()` 消费；补 CONSUME→pd_out、partial length、两帧 latest-wins 测试。
3. 到期检查与 ISR 活动交接竞态 —— 已修：`dll_timer_expire_master_lost()` 判定前在临界区再消费一次 `i_isr_master_activity`，有新活动则重装。
4. Timer B 授权 read-clear 竞态 —— 已修：`dll_service_window_take()` 读+清进临界区。
5. on_pd_input 租约争用连续跳过 —— 已修：主泵在 `tx_busy()==0` 时于临界区内回收租约（`dll_pd_lease_reclaim()`），无 tx_busy 时保持 3 缓冲。

### 说明

`tx_busy` 现在被数据 ISR 与主泵租约回收路径共同调用，契约要求只读、非阻塞、不得取锁或回调（见 `docs/API_INTEGRATION.md` 与 `include/iolinki/phy.h`）。

## m-mwveg266dh iolinki 回调审计（低频自愈类）：两项均未修，按设计暂缓
tags: iolink, iolinki, callback, audit, deferred
updated: 2026-11-26

### 结论

2026-11-26 复审后确认这两项仍存在，且均为“一周期后自愈”的低频边界，本轮按计划暂缓（不属于 Blocker/Major 修复范围）。

1. **PD valid 命令 8 位代号回绕**：`IOLINK_PD_CMD_BASE_GEN()` 与 `IOLINK_PD_PUB_GEN()` 仍是 8 位；需要连续 256 次 PD 发布且期间无 ISR 入口，之后旧命令可能命中一次，下一次发布即恢复。相关：`include/iolinki/internal/dll_shared.h` 的 `b_pd_valid_cmd`、`dll_isr.c` 的撤回路径。
2. **运行期修改 MasterCycleTime 后截止时间晚一拍**：仅在运行期写 DPP1 0x01 时出现，下一轮 `dll_process_body()` 的 timer sync 后恢复。相关：`dll_frame.c` 的 DPP1 写入、`dll_timer_sync_master_lost()`。

两项都无回归测试；若将来要修，建议把 gen 扩到 16 位并在 DPP1 写入点立即同步 timer。

## m-mwvmbsimeb iolinki 单测 CR（b900d106）：所有 2 Blocker + Major 已修复并复审，进入 7373bb6c
tags: iolink, iolinki, unit-test, cr, mutation-testing, fixed, 7373bb6c
updated: 2026-11-26

### 结论

2026-11-25 对 HEAD b900d106 的 85 项 CTest 二次查证为 VERIFIED FAIL（96 条重点问题：73 Confirmed / 18 Partial / 5 Refuted；2 Blocker）。2026-11-26 已按 10 个工作包全部修复并拆分提交（65702c5d..7373bb6c，8 个 commit），并完成分模块 CR。

### 最终验证基线（2026-11-26）

- BYTE 全量：87/87 passed
- FRAME 全量：83/83 passed（1 项预期跳过 `test_pd_lease`）
- `./tools/gates.sh quick build test gcc`：PASS，gcc `-fanalyzer` clean
- `./tools/build_matrix.sh`：PASS（17 jobs，5 个结构配置）
- conformance master / IODD oracle / iodd_cli / traceability / generator：全 PASS

### 两个 Blocker

- F1（master_lost 重入 OPERATE 丢 online）—— 已修，`test_master_lost_reentry_reports_online`；并扩展为 ISR 单独迁移的侧效应测试。
- B13（ISDU busy claim 窗口）—— 已修，`test_isr_avoids_the_slot_claimed_by_process` 用真实 `iolink_isdu_process()` claim；删除 `src/isdu.c` 的 `req_busy_sel=sel` 可被杀死。

### 关键实现变更（供后续查阅）

- `on_change` 改为 void 提交后通知，`validate` 唯一拒绝点（65702c5d）。
- 状态回调：ISR STARTUP 一次性指示先交付，其余中间状态合并、稳态最终一致；`state_seq` 拒绝旧邮箱帧回退（b357cab0/67b7e9ca）。
- master-lost 改微秒计时 + 到期前临界区复查（b357cab0）。
- ISR 保活仅 CRC/类型合法帧；`on_rx_timeout` 不再保活（b357cab0）。
- PD-out latest-wins 快照、TX FRAME 失败回滚租约、Timer B 临界区、主泵租约回收（b357cab0）。
- DS：锁 + 0x8023 + State_Property 0x06 + 锁下扣事件，0x80-0x83 丢弃块传输，0x82/0x83 新增 `on_reset(FACTORY/BACK_TO_BOX)`（51a8cd60/b0f97b54/7373bb6c）。
- OD 长度错误：短写 0x8034、超长 0x8033（65702c5d 范围）。
- 工具链：严格 ISDU/CKS/CHKPDU、子进程退出码、0x82/0x83 非零默认断言、IODD 读 XML、traceability 映射（2318f43f）。

### 仍遗留

- B10（`dll_take_isr_consumed_frame` 双读窗口注入）无宿主注入点，未覆盖。
- B18（examples/stm32g0_l6362a_raw TX 排空硬上限）未加，仅 deadline + CTest TIMEOUT。
- 0x83 后 `COMM_DISABLED` 在 ISR/BYTE 构建不可达（仅主泵路径），conformance 断言实际可达行为。
- Minor：SMP 下 `i_isr_startup_pending` 置位未与 commit 同临界区（可能重复一次 STARTUP 交付）；`dll_pd_out_take` 部分长度消费会推进整代。

### 历史事实报告

原始清单与动态变异记录（b900d106 状态）：`/tmp/opencode/iolinki-test-cr-round2.md`、`/tmp/opencode/iolinki-unit-test-cr-final-report.md`。

## m-mwwya0ifl6 iolinki 审查修复已落地：65702c5d 起 8 个 commit 的审查范围与验收口径
tags: iolink, iolinki, cr, commit, verification, 65702c5d
updated: 2026-11-26

### 提交序列（own_dev，基于 b900d106）

```
7373bb6c test(ds): make reset-time upload/download regressions non-vacuous
6886b867 fix(dll): restore tx_busy contract and truncated-frame regression
b0f97b54 fix(ds): discard active transfers on all resets and close lock gaps
67b7e9ca fix(dll): serialize state sequence reads and document STARTUP delivery
2318f43f test(tools): tighten conformance and IODD assertions
b357cab0 fix(dll)!: harden state callbacks, master monitoring and ISR handoff
51a8cd60 fix(ds)!: enforce data-storage locks and reset notification
65702c5d refactor(od)!: make on_change a post-commit notification
```

按模块拆分，单一目的；未 squash，未 push。

### 验收基线（可复用）

```bash
./tools/gates.sh quick build test gcc   # PASS，gcc -fanalyzer clean
./tools/build_matrix.sh                 # 17 jobs / 5 结构配置 PASS
ctest --test-dir build                  # BYTE 87/87
# FRAME：-DIOLINK_TEST_TRANSPORT=FRAME -DIOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME
#        -DIOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME   -> 83/83（test_pd_lease skip）
```

### 拆分提交的注意点

- `on_change` 变 void 与 OD 长度错误码在同一 commit：两者都改 `src/od.c`，分开会产生无法编译的中间态。
- 共享区字段（`i_state_seq`、PD-out 快照）必须先于使用方提交；ctx 尺寸断言 `tests/test_ctx_sizes.c` 与 `tools/shared_fields.csv` 必须同 commit 更新，否则 `gates.sh quick` 的 ownership/dead-field 会失败。
- SINGLE fixture 用 `-UIOLINK_CONCURRENCY -DIOLINK_CONCURRENCY=...` 覆盖矩阵全局定义；顺序依赖 CMake 把 COMPILE_DEFINITIONS 排在 COMPILE_OPTIONS 之前，改动 `tests/CMakeLists.txt` 时需保留该顺序。
- `clang-format` 固定 23.1.1；系统 23.1.5 会报若干差异，需用 pip 版 `clang_format/data/bin/clang-format` 验证。

### 复审遗留（下一轮优先）

- B10：`dll_take_isr_consumed_frame` 双读窗口无宿主注入点，需新增 `IOLINK_FENCE_DEVICE_IMPL` fixture 才能覆盖。
- B18：`examples/stm32g0_l6362a_raw/phy_l6362a_raw.c` 的 TX 排空循环无硬迭代上限。
- SMP：`i_isr_startup_pending` 的置位仍在 commit 临界区之外，理论上会重复交付一次 STARTUP。
- `dll_pd_out_take` 部分长度消费会推进整代，未拷贝尾部永久丢失该代数据。

## m-mx07ykoq0n iolinki self 统一：单点单元 + 引用，PHY 也用应用实例（P-A）
tags: iolink, iolinki, self, refactor, phy, design-decision
updated: 2026-11-28

### 决策（用户已确认）

全局只保留**一个** `iolink_app_t*` 存储单元 = `iolink_device_app_t::self`（应用所有）。
其余各层保存的是**该单元的地址**（`iolink_app_t* const*`），而不是各自的副本，也不是拷贝值。
可借鉴 `iolink_events_ctx_t::isr_active`（`const volatile uint8_t*`，指向唯一单元）的既有模式。

### 要收敛的字段

- `iolink_isdu_ctx_t::od` + `::od_self` → 一个 `iolink_od_ctx_t od`（`{app, self*}`）
- `iolink_ds_ctx_t::od_app` + `::self` + `::flag_self`（第三份副本）→ 一个 `iolink_od_ctx_t od`；`flag_self` 删除
- `iolink_od_ctx_t::self` → 引用单元
- `c_clock.self`、`c_log.self`（上一轮勘察漏掉的第四份）→ 同一单元引用
- **`iolink_phy_api_t::self` 删除**：PHY 回调改为收到应用实例（P-A）

### PHY 采用 P-A 的代价（已接受）

PHY 驱动若要有状态，必须**偏移 0 嵌入**应用对象（`phy.h` 里现在是可选建议，要变强制）；
`src/phy_tiol112.c`/`src/phy_l6362a.c` 不能再把自己的 ctx 当 self；
`examples/stm32g0_l6362a_raw` 的模块静态状态需重构；端口契约与 `docs/API_INTEGRATION.md` 的 PHY 段要重写。

### 其他已定的点

- 不考虑向后兼容：直接删旧字段/改签名，不留别名。
- 不减 RAM（尺寸预期不变：isdu 1616、ds 352、dll 5128、device 5312），因此不为省空间做取舍。
- 新增 `iolink_device_get_od_ctx()` 按值返回已绑定的一份，消灭"手拼 `iolink_od_ctx_t` 漏 `.self`"（实测 NPE 的根因）。
- 不加"表有钩子但 self 为 NULL 就 init 失败"的校验：抓到本次事故的是统一载体 + 访问器，不是校验。
- 落地后用 `tests/test_device.c::test_device_binds_instance_context` 把断言从"同值"升级为"同址"。
