# Feature trimming

`iolinki` has **two independent trimming layers**. Mixing them up is the usual
source of "why did my build not behave as configured" reports.

1. **Compile-time structural switches** change struct layout, ISR granularity,
   concurrency, statistics layout or whether a subsystem is linked at all.
   They cannot be changed at run time.
2. **Runtime capability bits** select behaviour (SystemCommand, wake-up
   detection, SIO C/Q, PD-input callback, ISR-TX-only, protocol compatibility,
   event timing, timing enforcement, access locks). They are resolved once per
   instance from three inputs:
   - `iolink_build_caps_t` — what the image was compiled with,
   - `iolink_stack_config_t` — per-instance overrides
     (`compat_flags`, `flags`, `timing_enforce`,
     `event_min_appear_ms`, `event_min_repeat_ms`, `idle_timeout_ms`,
     `fault_poll_ms`),
   - the bound PHY vtable — hardware facts.

   `iolink_caps_resolve()` is the single resolution point
   (`include/iolinki/capability.h`). Read the result with
   `iolink_device_capabilities()`. Capabilities are defined **once, at
   initialisation**: there is no runtime override, because the reply-plan table
   is compiled from them and never rebuilt. Ask for different switches through
   `iolink_stack_config_t` (`compat_flags`, `flags`) and re-initialise.
   The four DeviceAccessLocks bits have no per-instance trim entry: the library
   implements all four, and the 0x000C write path validates the reserved bits
   against the constant `IOLINK_ACCESS_LOCKS_IMPLEMENTED`. They are removed
   wholesale by the compile-time `IOLINK_FEATURE_ACCESS_LOCKS=0` (see below),
   which advertises none of them.
   Hardware bits (RX/TX, wake-up, SIO C/Q, `request_service`) come from the
   vtable only. A capability the image was not built with is masked out
   (the bit reads 0) instead of failing init; the reachable init checks are
   `REQUIRE_ISR_TX` without `request_service()`, a TX-capable PHY without
   `request_service()` under the `ISR`/`SMP` profiles, and TX-FRAME+TX_BUSY
   without the hook, all `IOLINK_DEVICE_INIT_ERR_PHY`.

## Compile-time switches (retained)

| Macro | Default | Trimmed to 0 |
| --- | --- | --- |
| `IOLINK_FEATURE_DATA_STORAGE` | 1 | `src/data_storage.c` is compiled to an empty object, so the `iolink_ds_*` symbols do not exist; the `ds` context field and the DS public types and declarations (`iolink_ds_state_t`, `iolink_ds_flag_persist_fn`, `iolink_ds_ctx_t`, every `iolink_ds_*` prototype) are removed with the feature. Index `0x0003` and the DS SystemCommands answer `FUNC_NOTAVAIL`/`IDX_NOTAVAIL`. A caller that still uses the API fails to compile; a stale object or hand-written `extern` reference fails at link time with a missing symbol. `tools/check_profile_abi.sh` proves the removal with compile-out probes |
| `IOLINK_FEATURE_EVENTS` | 1 | `src/events.c` is compiled to an empty object, so the event symbols do not exist (no queue, no classification) and the `events.h` declarations are removed; `0x0025` DetailedDeviceStatus answers `IDX_NOTAVAIL`. The event type cluster is removed from `events.h` / `diag.h` and `wiring.h` gates `iolink_events_set_window()`, so a caller that still uses the API fails to compile; a stale object or hand-written `extern` reference fails at link time with a missing symbol. `tools/check_profile_abi.sh` proves the removal with compile-out probes |
| `IOLINK_FEATURE_VALIDATE` | 1 | Compiles the init-time OD self-check (`od_validate_app`); `IOLINK_DEVICE_INIT_ERR_OD` is only produced when enabled. With the switch off `src/od_validate.c` is compiled to an empty object, so the `od_validate_app` symbol does not exist; the `validate_off` case in `tools/check_profile_abi.sh` proves it with a compile-out probe. The saving is still `.text`-level: the `IOLINK_DEVICE_INIT_ERR_OD` error code constant stays in the header, so the initialisation contract does not change shape |
| `IOLINK_WORKSPACE_EMBEDDED` | 1 | 0 removes the embedded ISDU/DS scratch; the application must provide a workspace, otherwise initialisation returns `IOLINK_DEVICE_INIT_ERR_WORKSPACE` |
| `IOLINK_ISR_RX_MODE` / `IOLINK_ISR_TX_MODE` | BYTE/BYTE | FRAME transports: different PHY vtable and ISR buffering |
| `IOLINK_PHY_FEATURE_TX_BUSY` | 0 | TX-FRAME line-state hook (two vs three PD-in slots, so the main pump still has a slot to fill) |
| `IOLINK_PHY_FEATURE_ISR_TX_ONLY` | 0 | 只提供 `IOLINK_STACK_FLAG_REQUIRE_ISR_TX` 的构建期默认值；实际作用点是该运行期位 |
| `IOLINK_FEATURE_SYSTEM_COMMAND` | 1 | 0 removes the whole command switch (`0x01`-`0x06`, `0x80`-`0x83`) and its helpers (`isdu_system_reset`, `isdu_system_ds`, the reset/DS-upload helpers); index `0x0002` then answers `FUNC_NOTAVAIL` for every value without side effects. The four pending-reset flags and everything that polls them (`device_dispatch_resets()`, the main-pump criterion) are removed with the switch. `IOLINK_CAP_BUILT_SYSTEM_COMMAND` is 0 in that image, so the instance capability bit `IOLINK_CAP_SYSTEM_COMMAND` is never set; the per-instance `IOLINK_STACK_FLAG_NO_SYSTEM_COMMAND` override only means something in an image built with the switch on |
| `IOLINK_FEATURE_ACCESS_LOCKS` | 1 | 0 removes index `0x000C` (table entry, reader/writer, reset-time lock restore) and every lock check reads 0, so no Parameter/DS/local lock can fire. `IOLINK_CAP_LOCK_*` is not advertised and an OD entry declaring `IOLINK_OD_ACCESS_LOCK_PARAM` fails to compile (the bundled examples select a lock-free token through `#if IOLINK_FEATURE_ACCESS_LOCKS`). **Non-conformant** (Table B.8 lists `0x000C`); Data Storage locks do not exist in that build. `iolink_device_info_ctx_get_access_locks()` / `_set_access_locks()` and the runtime lock field in `iolink_device_info_ctx_t` are removed with it, so `0x000C` does not exist in any form. A non-zero `device_info.access_locks` (the configured delivery value, which stays) is rejected at init with `IOLINK_DEVICE_INIT_ERR_DEVICE_INFO_UNSUPPORTED` when `IOLINK_FEATURE_VALIDATE` is on, instead of becoming a lock the master can neither see nor clear |
| `IOLINK_FEATURE_ERROR_COUNT` | 1 | 0 removes the optional ErrorCount (`0x0020`) and the vendor error statistics (`0x0040`, the same DLL counters); both answer `IDX_NOTAVAIL`. The DLL keeps counting and `iolink_dll_get_stats()` stays compiled and callable. **Conformant** (the spec marks `0x0020` optional). The probe's −504 B `.text` is not a general saving: most of it is `iolink_dll_get_stats()` losing its only in-image callers and being dropped by `--gc-sections`. With an application that calls `iolink_dll_get_stats()` itself the measured saving is −236 B `.text` / −140 B `.rodata` |
| `IOLINK_FEATURE_SIO` | 1 | 0 removes SIO entry and wake-up detection, the T_WU/T_DSIO/T_FBD timers, the FALLBACK T_FBD load and the `STATE_FALLBACK` transition. The FALLBACK Type-0 reply is kept. **Non-conformant**: the device cannot answer a wake-up and does not return to SIO |
| `IOLINK_CONCURRENCY` | ISR | SINGLE / SMP synchronisation primitives |
| `IOLINK_STATS_MODE` | `IOLINK_STATS_SHARED` | `IOLINK_STATS_SPLIT`: per-context counter sets. `iolink_dll_shared_t` grows by 12 B (three `uint32_t`), while `sizeof(iolink_device_ctx_t)` grows by 8 B because existing padding absorbs the rest (host and Cortex-M0+ layouts; see `tests/test_ctx_sizes.c`) |

The matrix uses seven structural configurations, defined once in
`tools/matrix_configs.sh`, one per axis that can break the library:

| # | Name | ISR | Concurrency/stats | Trim | Platform |
|---|---|---|---|---|---|
| C1 | `host_default` | BYTE/BYTE | ISR+COMPILER/SHARED | full | LINUX Debug |
| C2 | `host_frame` | FRAME/FRAME | ISR/SHARED | full | LINUX Debug |
| C3 | `host_smp_split` | BYTE/BYTE | SMP/SMP barrier/SPLIT | full | LINUX Debug |
| C4 | `host_trimmed` | BYTE/BYTE | ISR/SHARED | no DS, no events | LINUX Debug |
| C5 | `target_minimal` | BYTE/BYTE | SINGLE/SHARED | no DS, no events | BAREMETAL Release |
| C6 | `host_no_validate` | BYTE/BYTE | ISR/SHARED | no init self-check | LINUX Debug |
| C7 | `host_minimal` | BYTE/BYTE | SINGLE/SHARED | every trim switch off, minimum buffers | LINUX Debug |

C3 also builds with `IOLINK_LOG_ENABLE_ISR=1`: ISR logging freezes the log sink
at init, so it is exercised rather than only compiled.

The full unit suite runs on C1, C2, C3 and C6. C4 runs
`tests/test_trimmed_contract.c`, which asserts the replies a trimmed stack still
owes a master (missing DS index/commands, `0x0025` -> `IDX_NOTAVAIL`); C7 runs
`tests/test_minimal_profile.c`, which pins init, STARTUP->OPERATE, OD
round-trips, PD exchange and the `IDX_NOTAVAIL`/`FUNC_NOTAVAIL` answers of every
compiled-out object; C5 is compile-only and the remaining cross-combinations are
syntax-only probes. Trimming several subsystems in one configuration keeps the
row count down; the individual `IOLINK_FEATURE_*` switches are still compiled by
their probes. C7 is BAREMETAL because the host examples declare
`IOLINK_OD_ACCESS_LOCK_PARAM`; each example selects `0U`/`IOLINK_OD_ACCESS_RW`
through its own `#if IOLINK_FEATURE_ACCESS_LOCKS`, so the host examples stay in
the build instead of being skipped. Its reply-plan capacity is 40 slots, the
measured minimum for Type-1/2 (10 per state slice); below that, publish fails
and init returns `IOLINK_DEVICE_INIT_ERR_PLAN`.

## Runtime capability bits

| Capability | Resolved from | Override |
| --- | --- | --- |
| `IOLINK_CAP_SYSTEM_COMMAND` | build profile | `stack.flags` (init only) |
| `IOLINK_CAP_WAKEUP` | PHY vtable (`detect_wakeup`) | hardware bound |
| `IOLINK_CAP_SIO_CQ` | PHY vtable (`set_cq_line`) | hardware bound |
| `IOLINK_CAP_PD_IN_CALLBACK` | `app->on_pd_input` | application |
| `IOLINK_CAP_REQUIRE_ISR_TX` | build profile | `stack.flags` + `phy->request_service` |
| `IOLINK_CAP_COMPAT_V10_OP` | `compat_defaults` | `stack.compat_flags` |
| `IOLINK_CAP_COMPAT_T0_READ` | `compat_defaults` | `stack.compat_flags` |
| `IOLINK_CAP_DS_LEGACY_SUB0` | `compat_defaults` | `stack.compat_flags` |
| event timing | build profile | `stack.event_min_appear_ms` / `_repeat_ms` (0 = build default) |
| timing enforcement | build profile | `stack.timing_enforce` (`DEFAULT` = build profile) |
| access locks | build profile | all four are implemented; `IOLINK_FEATURE_ACCESS_LOCKS=0` removes the subsystem and advertises none |

All of them are resolved once per instance by `iolink_caps_resolve()`; no
compile-time switch selects a behaviour.

Two `iolink_stack_config_t` fields are not capability bits but schedule inputs;
both default to 0, which means "no periodic wake":

| Field | Default | Non-zero value |
| --- | --- | --- |
| `stack.idle_timeout_ms` | 0 = off | Arms `IOLINK_TIMER_IDLE` and re-arms it on every pump sync, i.e. a permanent 1 Hz wake, and gives `idle_timeouts` a value. While it is off the pump has no idle deadline and can actually return `IOLINK_PUMP_FOREVER` |
| `stack.fault_poll_ms` | 0 = sample only while the pump is awake | Caps the `get_faults()` polling interval, buying idle-period edge statistics at the cost of a periodic wake |

## CMake options

| Option | Effect |
| --- | --- |
| `-DIOLINK_FEATURE_DATA_STORAGE=OFF` | Structural removal of DS (link-time contract) |
| `-DIOLINK_FEATURE_EVENTS=OFF` | Structural removal of the event engine (link-time contract) |
| `-DIOLINK_FEATURE_SYSTEM_COMMAND=OFF` | Removes the SystemCommand switch body; `0x0002` answers `FUNC_NOTAVAIL` |
| `-DIOLINK_FEATURE_ACCESS_LOCKS=OFF` | Removes `0x000C` and all lock enforcement (non-conformant) |
| `-DIOLINK_FEATURE_ERROR_COUNT=OFF` | Removes `0x0020` and `0x0040`; the DLL keeps counting |
| `-DIOLINK_FEATURE_SIO=OFF` | Removes SIO entry, wake-up detection and the FALLBACK timing path (non-conformant) |
| `-DIOLINK_ISR_RX_MODE=...` / `-DIOLINK_ISR_TX_MODE=...` | Transport granularity (CMake cache variables; exported to consumers because they change struct layout) |
| `-DIOLINK_CONCURRENCY=...` | ISR / SINGLE / SMP |
| `-DIOLINK_STATS_MODE=...` | `IOLINK_STATS_SHARED` / `IOLINK_STATS_SPLIT` |
| `-DIOLINK_PHY_FEATURE_TX_BUSY=ON` | TX-FRAME `tx_busy()` hook |

## Capacity overrides

These are not feature switches; they size the static buffers and are validated by
`tests/test_config_trim.c`:

- `IOLINK_ISDU_BUFFER_SIZE` (default 256) — must hold the largest string plus
  framing margin: raw octet transport adds 6 bytes to a request and 3 bytes to
  a response. ISDU write requests reuse this buffer, so there is no separate
  segment cap.
- `IOLINK_EVENT_QUEUE_SIZE` (default 4)
- `IOLINK_EVENT_PENDING_MAX` (default 8) — concurrent event lifecycle records
- `IOLINK_PD_IN_MAX_SIZE` / `IOLINK_PD_OUT_MAX_SIZE` (default 32)
- `IOLINK_OD_MAX_SIZE` (default 32)
- `IOLINK_DS_IMAGE_MAX` (default 256)
- `IOLINK_MBX_SLOTS` (default 4; power of two in `[2, 128]`) — frames the data
  ISR may queue for the main pump; a full mailbox drops the frame and counts
  `isr_mailbox_drops`
- `IOLINK_REPLY_PLAN_SLOTS` (default 40; 30 is enough for a Type-0-only image) — reply-plan entries the main pump
  may publish to the ISR (four state slices share one table); overflow is
  counted in `reply_plan_overflows`

`IOLINK_TX_SLOTS` is derived (`IOLINK_TX_ISR_SLOT + 1`) and must not be
overridden on its own. The `capacity_overrides` probe in
`tools/matrix_configs.sh` compiles a build with the slot counts changed, so the
`#ifndef` guards are exercised outside the unit test too.

Since P8 the ISDU buffers live in `iolink_workspace_t` (1295 B at the default
256-byte buffer); lowering `IOLINK_ISDU_BUFFER_SIZE` shrinks the workspace, not
the context (see the Memory budget section in docs/PORTING.md).

## Caveats

- `DataStorageIndex` (index `0x0003`) is mandatory (Table B.8). Trimming Data
  Storage removes it, so the device is non-conformant. The DS set always
  contains the three standard tags; an empty `Index_List` is only available by
  omitting `IOLINK_FEATURE_DATA_STORAGE` entirely, which has the same
  non-conformance caveat.
- `SystemCommand` (index `0x0002`) is conditional (Table B.8, B.2.2) and is both
  a runtime capability and a compile-time switch. Disabling it — per instance
  through `stack.flags`, or per image through
  `IOLINK_FEATURE_SYSTEM_COMMAND=0` — is conformant only when no conveyed
  functionality requires it: block parameterization needs `0x01`-`0x06` (all or
  none), and a non-empty DS `Index_List` requires `0x05`
  (ParamDownloadStore). `Device reset` and `Restore factory settings` are
  optional and `Application reset` is highly recommended (H), not mandatory.
- `IOLINK_FEATURE_ACCESS_LOCKS=0` and `IOLINK_FEATURE_SIO=0` are non-conformant
  trims: Table B.8 lists `0x000C`, and a device that neither answers a wake-up
  nor returns to SIO does not implement the SDCI state machine of 1.1.5.
- `IOLINK_PHY_FEATURE_*` macros that became runtime bits are no-ops; the PHY
  vtable is the source of truth.
- Verification: structural configurations are built by
  `tools/build_matrix.sh`; the byte-exact differential gate
  (`tools/diff_matrix.sh`) compares `host_smp_split` against
  `host_default`; demoted switches are covered by expected-frame tests
  in the default suite (`tests/test_capability.c`,
  `tests/test_system_commands.c`, ...).
