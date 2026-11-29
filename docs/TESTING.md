# Testing & Quality Assurance

This document describes the testing strategy, quality standards, and CI/CD workflow for the `iolinki` project.

## 🏆 Philosophy
We adhere to **Strict Coding Standards** to ensure safety, portability, and reliability in embedded environments.
- **Zero Warnings**: Code must compile with
  `-Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow`.
- **Static Analysis**: `cppcheck` (warning, style, performance, portability)
  must pass. MISRA C:2012 is a code-level guideline here, not a gate.
- **Portable C**: C99, context-based API, no dynamic memory, no global state.
- **Automated Verification**: every push and PR runs the quality gate, unit
  tests and the compile matrix.

## 🛠️ Local Testing

### 1. Run All Tests
Runs the Linux build and the bare-metal library build.
```bash
./test_all.sh
```

### 2. Quality gates

`tools/gates.sh` is the single gate entry point. It runs only the groups you
name, prints each group's wall time, and stops at the first failure
(`--keep-going` runs the rest and summarises):

| Group | Checks |
| --- | --- |
| `quick` | clang-format, per-file size (800 code lines, comments excluded), shellcheck, DLL ownership isolation, nullability regions (`check_nullability.sh`), test conventions (`check_test_whitebox.sh`, `check_test_gates.sh`), documentation references (`check_docs_refs.py`), dead fields (`check_dead_fields.py`) and the public-API surface (`check_public_api.py`); the three tree-wide checks run concurrently so the group stays at a few seconds |
| `build` | strict `-Werror` compilation with clang, Debug (`-O0`) and Release (`-O3`) |
| `context` | field ownership between the ISR and main contexts: the call graph of `src/` built from the clang AST and classified against `tools/shared_fields.csv` (`check_context.py`, ~3 s) |
| `test` | strict Debug build plus `ctest` |
| `gcc` | the gcc-only strict diagnostics (`-DIOLINK_STRICT_GCC=ON`, library target) and `gcc -fanalyzer` as a report-only step |
| `sanitize` | the unit suite under AddressSanitizer, UndefinedBehaviorSanitizer and `implicit-conversion` (clang only; a sanitizer report fails the run) |
| `memcheck` | the unit binaries under valgrind memcheck (uninitialised reads, invalid accesses); the PTY conformance examples are covered by `test` |
| `analyzer` | the clang static analyzer over `src/` (`clang --analyze`); a finding fails the group |
| `static` | cppcheck (warning, style, performance, portability) |
| `docs` | the generated documentation blocks (`gen_docs.py --check`: error codes, stats fields, public API, field ownership, spec constants, conformance counts and the direct-case index), the committed `tests/gen/spec_constants_table.h` (`gen_spec_constants.py --check`), the selftests of both generators and of `check_conformance_traceability.py`, and Doxygen warnings |
| `matrix` | `tools/build_matrix.sh` (clang) and `tools/diff_matrix.sh`, which reuses the trees the matrix just built |
| `perf` | `tools/coverage.sh --check` (clang), `tools/wcet_run.sh --check`, `tools/size_matrix.py --check --selftest` (ATFE; informational, over-budget rows are reported and do not fail the group; the ROM/RAM matrix is built with `-DIOLINK_LOG_COMPILE_LEVEL=0`, so the numbers cover protocol code, not diagnostics) and `tools/stack_report.py --selftest --check` against `tools/stack_baseline.json` (target stack frames, `arm-none-eabi-gcc`) |
| `package` | the exported package is installed into a scratch prefix and a two-file consumer is built against it |
| `fuzz` | libFuzzer over the three parsers that take untrusted bytes (received octets, ISDU payloads, OD indices/values); 60 s per target by default, `FUZZ_SECONDS` overrides it (CI passes 5, `nightly.yml` keeps 60). A crash, timeout or leak fails the group |
| `all` | every group above |

Groups compose (`tools/gates.sh quick static`). Four cumulative levels cover the
usual points of a change; each level adds groups to the one above it:

| Level | When | Command | Cost |
| --- | --- | --- | --- |
| L0 | after every save | `./tools/gates.sh quick` | ~3 s, no build |
| L1 | before every commit | `./tools/gates.sh quick build test gcc` | ~45 s |
| L2 | before a push | `./tools/gates.sh quick build test gcc static docs package --keep-going` | ~1 min |
| L3 | before a release, or a full local run | `./tools/gates.sh all` | ~3.5 min |

The sums are group wall times on a 16-core host: `quick` ~3 s, `build` ~6 s,
`test` ~14 s, `gcc` ~3 s, `context` ~2 s, `sanitize` ~14 s, `memcheck` ~9 s,
`analyzer` ~3 s, `static` ~3 s, `docs` ~2 s, `perf` ~21 s, `package` ~7 s,
`matrix` ~52 s and `fuzz` ~`FUZZ_SECONDS` (the three targets run at the same
time, so the group costs one budget, not three). `matrix` dominates L3 and
`fuzz` is the next largest item; both scale with the machine.

Checks that do not read each other's output run at the same time: the three
fuzz targets, the four `perf` baselines, and every `ctest`/valgrind binary.
That is why `test` is 14 s rather than the sum of its 85 cases, and why
`sanitize` costs about one suite. `memcheck` fans out up to eight valgrinds but
runs `test_timing` on its own: that case measures wall-clock behaviour and a
loaded host makes it fail for no reason. `IOLINKI_MEMCHECK_JOBS` lowers the
fan-out on a small machine.

Two compilers run, and they are not interchangeable:

- **clang is primary.** It is the family the firmware is built with (ATFE is
  clang, AC6 armclang is LLVM), and the pointer annotations
  (`IOLINK_NONNULL`/`IOLINK_NULLABLE`) only exist under clang — on gcc they
  expand to nothing. `IOLINKI_CC` selects it for the gates, the matrix, the
  coverage tree and the WCET harness.
- **gcc is the supplement.** It owns the diagnostics clang does not implement:
  `-Wduplicated-branches`, `-Wlogical-op`, `-Wmaybe-uninitialized` (only at
  `-O3`), `-Wstringop-overflow` and `-fanalyzer`. The flag set lives in
  `CMakeLists.txt` (`IOLINK_STRICT_GCC`) and applies to the library target
  only, because `-Wstack-usage`/`-Wframe-larger-than` describe the library, not
  the host examples.

Size baselines record the toolchain that produced them and are never compared
across compilers; the stack baseline compares the numeric frames across
toolchains and only warns when the toolchain string differs:
- `tools/size_baseline.atfe.csv` is measured with ATFE (the
  `tools/size_matrix.py` default); `tools/size_baseline.csv` keeps the
  GNU-toolchain numbers and `IOLINKI_SIZE_TOOLCHAIN=gcc` reproduces them.
  The comparison is informational: `--check` prints `WARN` for every
  measurement above its tolerance and exits 0, so a growing image stays
  visible without blocking a build. Only a stale or malformed baseline (a row
  the matrix does not produce, a missing row, or a duplicate key) and a
  non-zero `.data` (an initialised global) fail; `--selftest` proves a forged
  overrun is flagged, a real shrink is accepted and a duplicate key is
  rejected.
- `tools/coverage_baseline.txt` is calibrated on clang's gcov output, which
  counts 5496 executable lines on this tree where gcc counts 4809. gcc reports
  91.0% and clang 90.7% on the same sources; the file records both denominators
  so the difference is not read as a regression.

`sanitize` runs the same suite with AddressSanitizer and UndefinedBehaviorSanitizer
plus `implicit-conversion`, which covers what `-Wconversion` cannot see (an
`x++` on a narrow type, for example). `unsigned-integer-overflow` is left out on
purpose: the CRC and checksum arithmetic relies on wrapping. A sanitizer report
fails the group; there is no report-only mode.

`analyzer` runs `clang --analyze` over `src/` and fails on any finding. It does
not go through `scan-build`: that tool intercepts compilation by putting a `cc`
wrapper on `PATH`, while `configure_tree()` pins `CMAKE_C_COMPILER` to an
absolute path, so the wrapper never sees an invocation and the run reports "no
bugs" whatever the code says (a deliberate null-dereference probe confirmed it).

`memcheck` runs the unit binaries under valgrind. On hosts where valgrind cannot
redirect loader symbols (Arch with a recent glibc) the group reports `SKIP` with
the reason instead of one startup failure per binary; the Docker image installs
`valgrind` and `libc6-dbg` and runs the group for real, with `-gdwarf-4` because
valgrind 3.18 cannot parse DWARF 5.

Three checks are enforced: `check_context.py` (fields written across the
ISR/main boundary), `check_dead_fields.py` (fields production never reads) and
`check_public_api.py` (public functions referenced only from tests or missing
from the generated API table). The field migration removed the last known
findings; a new one now fails `quick` or `context` and therefore CI. Findings
that are intentional must be justified in the matching allowlist file.

No level up to L2 builds a structural configuration or re-measures size,
coverage or the WCET proxy, so a green L2 says nothing about those. Choose the
groups from what the change can break, not from the level:

#### Change type → required gates

| The change touches | Run before it is ready |
| --- | --- |
| A public header (`include/iolinki/*.h`), the `iolink_phy_api_t` vtable, or a field of a public struct | `./tools/gates.sh quick build test gcc context` and `./tools/build_matrix.sh` |
| A compile-time switch, an `#if` in `src/`/`include/`, or an `IOLINK_*` configuration macro | `./tools/build_matrix.sh`, plus `./tools/gates.sh quick` (delivery rule in §3) |
| How the ISR and main contexts share state (`dll_shared.h`, `dll_main.h`, `dll_isr.h`, `tools/shared_fields.csv`) | `./tools/gates.sh quick context test`, and `context` must stay at zero findings |
| A parser that consumes untrusted bytes (`src/dll_frame.c`, `src/dll_isr_rx.c`, `src/isdu*.c`, `src/od.c`) | `./tools/gates.sh quick test fuzz` |
| The ISR return value, a new "main context has work" source, or an early-return gate in `src/pump_schedule.c` | `./tools/gates.sh quick test fuzz` (the ISR consumes untrusted bytes before it can report work), plus a recorded `tools/isr_latency/run_isolated.sh --check` delta: the added bookkeeping sits on the t_A path and may only be measured on the same host/core/build |
| A specification constant (`tests/spec_constants.csv`), a state-machine transition, or ISDU/event/DS behaviour | `./tools/gates.sh test docs`; a new constant also needs `python3 tools/gen_spec_constants.py` to refresh `tests/gen/spec_constants_table.h` |
| Documentation only (`*.md`) | `./tools/gates.sh quick docs` (`quick` checks the symbol/link references, `docs` the generated blocks; neither regenerates them) |
| A tool, a CI workflow or a shell script | `./tools/gates.sh quick` |
| A hot path, a static table (timer table, OD/ISDU tables, size/stack baselines), or anything that can move ROM/RAM, stack depth or coverage | `./tools/gates.sh perf` |
| A PHY driver or an example firmware | nothing locally (`package` is already in L2); the `stm32g0-example` arm build exists only in CI |

`gcc` and `context` stay in the public-header row because a header change
reaches the second compiler's diagnostics and the ISR/main field ownership
gate; a header also decides which structural configurations exist, so the
compile matrix belongs there too. `fuzz` follows the parsers instead: a header
change alone is covered by the unit suite that `test` recompiles, while the
harnesses only earn their time when the bytes they feed changed. The
change-type rows name the gate that fits the surface; `fuzz` runs there at the
smoke budget (`FUZZ_SECONDS=5`) and the nightly workflow carries the 60 s run.
`sanitize`, `memcheck`, `analyzer` and `static` are acceptance gates rather
than per-commit gates: the combined run before delivery includes them, CI runs
`sanitize`, `gcc`, `analyzer` and `context` in `static-analysis`, and
`memcheck` is in `docker-validation` and the nightly workflow.

`all` is not the release gate either: it does not build the
`examples/stm32g0_l6362a_raw` firmware with `arm-none-eabi`, run
`.docker_test_entrypoint.sh` (Linux and BAREMETAL builds and the unit suite),
validate the IODDs or generate SBOMs. A release is "CI green on
`own_dev`, then tag"; locally that is `./tools/gates.sh all` followed by
`./run_all_tests_docker.sh`.

A missing optional tool (clang-format, cppcheck, doxygen, shellcheck, the Arm
toolchain for the size and stack-frame baselines) reports `SKIP`. A skipped
group checks nothing, so a level only counts when its groups actually ran: CI
installs the tools in the Docker image and the job setup, and
`./run_all_tests_docker.sh` reproduces that environment locally.

### 3. Run the Compile Matrix
Every supported structural configuration must build. The matrix is defined once
in `tools/matrix_configs.sh` as seven configurations, one per axis that can break
the library: `host_default` (BYTE/BYTE), `host_frame` (FRAME/FRAME),
`host_smp_split` (SMP fence, SPLIT stats, ISR logging), `host_trimmed`
(Data Storage and the event engine compiled out), `target_minimal` (SINGLE,
BAREMETAL, Release), `host_no_validate` (init self-check compiled out) and
`host_minimal` (every trim switch off, minimum buffers, BAREMETAL). There is no
second Release row: `build` and `gcc` cover the
`-O3` compile diagnostics (`clang` and `gcc`), and running the suite at `-O3` is
the CI `release-build` job.

`host_trimmed` runs `tests/test_trimmed_contract.c`, which asserts the replies a
trimmed stack still owes a master (missing DS index/commands, `0x0025` ->
`IDX_NOTAVAIL`), and `host_minimal` runs `tests/test_minimal_profile.c`, which
pins the same idea for the fully trimmed profile (init, STARTUP->OPERATE, OD
round-trips, PD exchange, and the `IDX_NOTAVAIL`/`FUNC_NOTAVAIL` answers), so
trimming proves behaviour, not only compilation. The
remaining legal-but-uninstantiated switch combinations stay covered by the
syntax-only probes — including each feature switched off on its own, because
`data_storage.c` and `isdu_ds.c` have their bodies compiled out by their own switch —
and the link-time profile probes carry the layout ABI.

Configurations marked tests=yes (`host_default`, `host_frame`, `host_smp_split`,
`host_trimmed`) also run their registered tests (the full suite except on the
trimmed row). The suite is transport
neutral: `tests/test_helpers.c` implements both PHY contracts — the BYTE hooks
(`rx_octet`/`tx_octet`/`tx_done`) and the FRAME hooks
(`rx_frame`/`tx_frame`/`tx_busy`) — over the same request queue, and
`tools/build_matrix.sh` passes `-DIOLINK_TEST_TRANSPORT=<BYTE|FRAME>` to CMake
so the suite is built and run against the layout of that row.

`iolink_test_transport_probe` compiles the suite's transport label against the
compiled-in `IOLINK_ISR_*_MODE`, so a build that claims FRAME without the FRAME
definitions fails instead of silently running BYTE tests.

FRAME coverage has two explicit gaps, both BYTE-contract facts rather than
untested code:

- Individual cases that need a half-frame or a receive error from the PHY (a
  BYTE intermediate state that a FRAME PHY never delivers), the optional
  `tx_done` hook, timer B re-arm on frame end (the PHY's DMA completion in TX
  FRAME), or the 2-buffer PD-in lease are guarded with `#if IOLINK_ISR_*_MODE`.
  `test_pd_lease` becomes a whole-file skip, reported by ctest as `Skipped`
  through `SKIP_RETURN_CODE`; the in-binary cases print `SKIPPED` in the cmocka
  output.
- The PTY host examples (`conformance_device_smoke`, `conformance_device_master`,
  `conformance_device_iodd_oracle`) are registered only for the BYTE transport:
  `iolink_phy_virtual_get()` returns NULL in a FRAME build because the virtual
  PHY is a byte stream, so the example cannot initialise.

The FRAME counterpart of the PD-in lease is covered rather than skipped:
`tests/test_pd_lease_frame.c` links the `iolink_tx_busy_fixture` (TX FRAME with
`tx_busy()`), so it runs under every suite transport and pins the lease release
at the ISR entry together with the silent-period `pd_in_skips`.

The pump contract has three dedicated binaries, split by what they can observe:

| Test | Covers | Transport |
| --- | --- | --- |
| `test_pump_schedule` | `iolink_device_process()` return value: every "has work" source reports `IOLINK_PUMP_NOW`, every deadline merges into the earliest relative ms, the `t_PD`/`T_WU`/SIO gates report their window's remainder instead of `NOW`/`FOREVER`, an uninitialised context and a missing `T_DSIO` report `FOREVER`, sub-millisecond rounds up to 1, and both `idle_timeout_ms = 0` and `fault_poll_ms = 0` (the defaults) add no deadline | any (device harness) |
| `test_pump_request` | `iolink_device_process_isr()` return value: a valid frame, a corrupt frame, a frame-level length reject, a plan miss and Timer A expiry report `true`; an empty pump, a pure TX octet step, a staged-reply-only entry and an uninitialised context report `false`; the flag is cleared per entry | `BYTE_ONLY` (the FRAME PHY never produces the per-octet steps these cases pin) |
| `test_port_freertos` | The optional `include/iolinki/port_freertos.h`, driven by a minimal FreeRTOS stub: the `IOLINK_PORT_CONFIG_FILE` seam actually takes over (`IOLINK_PLATFORM_CRITICAL_READY == 1`), the token critical section returns and restores the saved mask and nests correctly, and the publish-word macros round-trip through `__atomic_*` | n/a (no library) |

`test_pump_request` is `BYTE_ONLY`: under `IOLINK_TEST_TRANSPORT=FRAME` it is
not built and the configure log lists it as a skipped BYTE-only target.
`test_port_freertos` is built `NO_IOLINKI` against `tests/mocks/freertos`, so
the FreeRTOS port header is compiled without a FreeRTOS dependency, and it
enables the header through the real `IOLINK_PORT_CONFIG_FILE` seam rather than
a `-D`, so the takeover path itself is compiled.

`test_ctx_sizes` pins the layout: 5032/5216 bytes for BYTE/BYTE and FRAME/FRAME,
5096/5280 for RX BYTE + TX FRAME, 4968/5152 for RX FRAME + TX BYTE (DLL/device),
with `IOLINK_STATS_MODE=SPLIT` adding 16 bytes. The transport changes both the
PD-in buffer count (`IOLINK_PD_IN_BUFFERS`) and the ISR RX assembly buffer, so
do not derive one pair from the other; see
[PORTING 的 Memory budget](PORTING.md#memory-budget) for the component breakdown
and the `IOLINK_STATS_MODE=IOLINK_STATS_SPLIT` variant.

Mixed-granularity layouts (`FRAME_BYTE`, `BYTE_FRAME`) remain compile-only: they
have no test transport contract, so their rows stay tests=no.

Non-default COM rates are compile-only as well. `tools/matrix_configs.sh` emits
`com1` (`-DIOLINK_COM=1`) and `com3` (`-DIOLINK_COM=3`) as combination probes,
which run `cc -fsyntax-only` over the core sources; neither rate has a runnable
configuration, a ctest target or a test transport. **Only compilation is
verified** — the `#if IOLINK_COM` branches are never executed by the suite, so a
COM1/COM3 build passing the matrix says nothing about its runtime behaviour.
This paragraph and the probe list change together if a rate ever becomes
runnable.

`IOLINK_STATS_MODE` is a CMake cache variable, not a `CMAKE_C_FLAGS` macro:
leave it empty for the `config.h` default (`IOLINK_STATS_SHARED`), or set
`-DIOLINK_STATS_MODE=IOLINK_STATS_SPLIT` to build the per-context counters that
`test_stats_split` exercises. The value is applied build-wide, so the library and
the test always agree, and the configure log prints the effective mode.

A single FRAME row locally:

```bash
cmake -B build/frame -DIOLINK_PLATFORM=LINUX -DIOLINK_TEST_TRANSPORT=FRAME \
      -DIOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME -DIOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME
cmake --build build/frame
ctest --test-dir build/frame
```

Coverage sees both transports the same way: `tools/coverage.sh --transport both`
builds and tests BYTE and FRAME in separate trees (`build/coverage/` and
`build/coverage/frame/`), writes one gcovr JSON tracefile per transport and
merges them into a combined report. `--check` still compares only the BYTE
number, because `tools/coverage_baseline.txt` is calibrated on the BYTE build.

```bash
./tools/build_matrix.sh                    # everything (~50 s)
./tools/build_matrix.sh --filter host      # names containing "host"
./tools/build_matrix.sh --list             # configuration names
./tools/build_matrix.sh --probes-only      # compile-only probes
```

`tools/diff_matrix.sh` is the second half of the `matrix` group. It runs the
`test_*` binaries that `ctest` registers for each runnable configuration through
the mock PHY, records the reply frames and compares them byte for byte against
`host_default`. The run set comes from the registration, not from the directory:
a reused tree keeps the binaries of tests that have since been removed, and
executing those would compare code this commit no longer contains.

It builds into `build/matrix/<cfg>`, the trees `build_matrix.sh` has just
produced, and only re-configures and rebuilds them in place, so the `matrix`
group does not compile the same configuration twice and a transcript cannot come
from a binary built with other parameters. Each row records the arguments it was
built with (`.matrix_row_args`); when that fingerprint changes — another
`IOLINKI_CC`, a `-D` the row no longer declares — the tree is discarded and
rebuilt instead of carrying the old cache forward.

`ctest` is not repeated there: the gate runs the test binaries itself under the
trace hook and fails on a non-zero exit. The ctest-only entries (the PTY
conformance tests, the IODD checks and the generated-table checks) belong to
`build_matrix.sh`; a standalone `diff_matrix.sh` therefore does not cover them.
With no tree under `build/matrix` each configuration is configured, built and
tested from scratch and the gate prints that it did so. `IOLINKI_MATRIX_DIR`
moves the build trees and `IOLINKI_DIFF_DIR` the logs and transcripts. The two
gates share that tree, so they must not run concurrently.

On a 16-core host the `matrix` group is ~53 s, about 2 s of it the differential
gate on reused trees; a standalone `diff_matrix.sh` from an empty `build/matrix`
is ~50 s.

**Delivery rule:** a change that touches any `#if`, a `IOLINK_*` switch, or a
public header is not ready while `tools/build_matrix.sh` is red. Add a
configuration to the script when you introduce a new build switch.

### 4. Test conventions

Every registered C test binary is a cmocka program:

- one `static void test_x(void** state)` per case, cmocka assertion macros, and
  `cmocka_run_group_tests()` as the entry point. A failing case aborts only
  itself, so one broken expectation does not hide the rest of the binary;
- test bodies that report the first failing step as an integer keep that shape
  and are exposed through `IOLINK_TEST_RC(fn)` (`tests/test_case.h`), which
  turns `int fn(void)` into a case asserting `fn() == 0`. The macro is a
  definition, so it takes no trailing semicolon;
- `assert()` from `<assert.h>` is not used, so the suite does not depend on
  `-UNDEBUG` to keep its checks alive.

Two `ctest` entries are not C binaries: `dll_statemachine_gen_check` re-runs
`tools/gen_dll_statemachine.py --check`, so the state-machine table and its
documentation stay generated, and `od_iodd_export` runs
`tests/test_od_iodd_export.py`, which checks that the IODD export comes from the
C object-dictionary table rather than from JSON variables.

A reply that no case asserts is a failure, not a silent extra. The shared mock
(`tests/test_helpers.c`) counts delivered and asserted replies and every group
that uses it passes `test_tx_all_asserted` as the group teardown. The counters
are cumulative across cases (`setup_mock_phy()` no longer clears them), and a
reply may not be erased: `mock_phy_clear_tx()` counts any pending unasserted
reply as a discard. Use `mock_phy_ignore_tx()` where a reply is deliberately
irrelevant. Binaries with a local PHY mock (`test_reply_plan`, `test_isr_*`,
`test_dll_statemachine`, `test_tx_busy`) keep the same delivered/asserted
bookkeeping in their own group teardown.

A failing group teardown must fail the *process*: cmocka 2.x reports
`[ FAILED ] GROUP TEARDOWN` but still exits 0, so the gate prints the offending
frame and calls `exit(EXIT_FAILURE)` instead of relying on the return value.
`tools/check_test_gates.sh` rejects a teardown body that uses `assert_*` and a
binary that includes the shared harness without wiring the teardown, so the gate
cannot silently turn decorative again.

Tests reach the DLL layout through one header. Behaviour and conformance
tests use the public API (`iolink_device_get_state`, `iolink_device_get_dll_stats`,
`iolink_device_get_events_ctx`, `iolink_device_get_ds_ctx`, ...); where no public
accessor exists they use `tests/dll_access.h` (`test_dll`, `test_dll_main`,
`test_dll_isdu`, `test_dll_ctx`, and the field accessors). Nothing outside that
header names the DLL embedded in a device context (`ctx->dll...`) or the shared
region (`ctx.main.shared...`), so renaming a field or changing how
`iolink_device_ctx_t` embeds the DLL touches one file instead of every test.

Tests whose subject is the DLL internals still declare `iolink_dll_ctx_t` or
`iolink_dll_main_t` themselves - that handle is allowed. What they may not do is
name `iolink_dll_shared_t` or reach a shared field directly; the ISR entry
points that take a region pointer have `test_isr_pump()`,
`test_isr_rx_timeout()` and `test_isr_stack_tick()` wrappers, and
`test_dll_main_shared()` is only for the `IOLINK_STAT_ISR()` macro argument.
`tests/dll_access.h` is also the only test file that includes
`iolinki/internal/dll_ctx.h` directly.

`tools/check_test_whitebox.sh` enforces both rules and its `--selftest` keeps
the matchers honest; both run from `tools/gates.sh quick` and CI.

CMocka is a hard requirement for the suite: a configure without it fails
instead of silently registering no tests. Use `-DBUILD_TESTING=OFF` for a
library-only build. Trimming `IOLINK_FEATURE_DATA_STORAGE` or
`IOLINK_FEATURE_EVENTS` drops the full suite (it exercises the untrimmed stack)
but keeps `tests/test_trimmed_contract.c`, which asserts the responses such a
build still owes a master. `tests/transport_probe.c` is the one plain `main()`
left: it is a compile-time check that the suite's `IOLINK_TEST_TRANSPORT` label
matches the compiled ISR granularity, not a test.

### 5. Build trees

Every build goes below `build/`, one subdirectory per purpose:

| Directory | Created by |
| --- | --- |
| `build/quality`, `build/quality_release` | `tools/gates.sh build` (Debug and `-O3`) |
| `build/matrix` | `build_matrix.sh` (`diff_matrix.sh` reuses and rebuilds these in place) |
| `build/diff` | `diff_matrix.sh` (per-config logs and transcripts) |
| `build/coverage` | `coverage.sh` |
| `build/wcet`, `build/size` | `wcet_run.sh`, `size_matrix.py` |
| `build/isr_latency` | `tools/isr_latency/run_isolated.sh` |
| `build/linux`, `build/baremetal` | `test_all.sh` |
| `build/fuzz` | `tools/fuzz.sh` |
| `build/docker`, `build/bare` | `.docker_test_entrypoint.sh` |

`build/` is ignored by git, so the repository root stays clean and one command
removes everything:

```bash
./tools/clean_builds.sh          # list build/ and its size
./tools/clean_builds.sh --yes    # remove it
```

Ad-hoc work should follow the same rule (`cmake -B build/scratch`), and the
`IOLINKI_*_DIR` environment variables can still point a script elsewhere.

### 6. Mutation spot checks

A small set of deliberate defects that the suite must catch. They are checked by
hand (in a `/tmp` copy of the tree, reverting each one) whenever the related
area changes; a survivor is a real coverage gap, not a warning.

| Mutant | Injected defect | Must be killed by |
|---|---|---|
| M1 | drop `__set_PRIMASK(saved)` in `examples/stm32g0_l6362a_raw/phy_l6362a_raw.c` | `test_phy_l6362a_raw::test_platform_hooks` (and four ISR cases) |
| M2 | `IOLINK_STAT_TOTAL` SPLIT branch ignores the ISR fields | `test_stats_split::test_public_stats_mirror_the_totals` in a `-DIOLINK_STATS_MODE=IOLINK_STATS_SPLIT` build |
| M3 | idle deadline constant `1001U` -> `1000U` in `src/dll.c` | `test_timer_table::test_idle_deadline_boundary` |
| M4 | `IOLINK_ISDU_ERROR_VAL_LEN_OVRRUN` -> `VAL_LEN_UNDRUN` in `src/od.c` | `test_conformance_gaps::test_0123_application_tag_overlong` and the ISDU wire test |
| M5 | DS checksum comparison replaced by a no-op | `test_ds::test_ds_state_transitions` |

### 7. Docker Environment
To ensure a reproducible environment matching CI, run tests inside Docker:

```bash
./run_all_tests_docker.sh
```

It builds `Dockerfile.test` and runs `tools/gates.sh quick build static docs
package`, `tools/size_matrix.py --check --selftest` and
`.docker_test_entrypoint.sh` (Linux and BAREMETAL builds and `ctest`) inside
the container. The image installs clang (the
primary compiler) and the pinned Arm Toolchain for Embedded tarball, so the
ATFE size baseline is reproduced there; Arm publishes no container image, only
checksummed release tarballs.

## ✅ Continuous Integration (CI)

Four workflows, split by cost: `ci.yml` is the pull-request gate, `iodd.yml`
validates the descriptions, `nightly.yml` carries the sustained runs, and
`release.yml` is tag-only.

### Pull requests and pushes

`.github/workflows/ci.yml` runs on every push and PR to `own_dev`/`develop`:

1.  **docker-validation**: `./run_all_tests_docker.sh host`, i.e.
    `tools/gates.sh quick build static docs package`,
    `tools/size_matrix.py --check --selftest`, `tools/gates.sh memcheck`, then
    `.docker_test_entrypoint.sh` (Linux and BAREMETAL builds and `ctest`).
    `quick` is
    also the only shell-lint job: its shellcheck list is the one this project
    maintains, so a separate lint job would only run the same command twice.
2.  **release-build**: strict `-Werror` build and `ctest` at `-O3`.
3.  **build-matrix**: every structural configuration builds with clang
    (`IOLINKI_CC`), plus the syntax-only probes, the link-time profile gate
    (`tools/build_matrix.sh`), the differential gate (`tools/diff_matrix.sh`)
    and the file-size, ownership, white-box and install/consume checks. The
    install/consume step (`tools/test_install_consumer.sh`) is the PR-side
    packaging gate, which is why `release.yml` does not need a pull-request
    trigger.
4.  **static-analysis**: `tools/gates.sh gcc sanitize analyzer context` — the
    gcc-only diagnostics, the unit suite under the sanitizers, the clang static
    analyzer and the ISR/main field ownership gate. `context` is enforced: a
    new cross-context field write or read fails the job. It is meant to be a
    required check.
5.  **docs-drift**: `tools/gates.sh docs`, i.e. the generated blocks compared
    verbatim by `tools/gen_docs.py --check` and a warning-free Doxygen run. It
    is meant to be a required check.
6.  **coverage-baseline / wcet-path-proxy / size-baseline**: three separate
    jobs. `tools/coverage.sh --check` enforces the line-coverage floor,
    `tools/wcet_run.sh --check` the host-side path-length proxy and
    `tools/size_matrix.py --check --selftest --table` prints the ROM/RAM
    matrix and reports over-budget rows. The size job is informational — an
    overrun does not fail it; the selftest fails only if the comparison stops
    detecting a forged overrun. It installs the GNU toolchain from apt, so it
    pins `IOLINKI_SIZE_TOOLCHAIN=gcc` and reports
    `tools/size_baseline.csv`; the ATFE
    baseline is measured where ATFE is installed. The target stack-frame
    baseline (`tools/stack_report.py --check`) has no CI job of its own: it
    needs the cross compiler and runs in `perf` (nightly and locally).
7.  **stm32g0-example**: STM32G0/TIOL112 firmware built with `arm-none-eabi`.
8.  **sbom-tools**: the Python tests of the SBOM generator, the evidence
    bundle and the bench record/run tools.
9.  **fuzz**: `tools/gates.sh fuzz` with `FUZZ_SECONDS=5`, i.e. a 15 s smoke
    pass over the three harnesses. It still fails on a parser that aborts,
    reads out of bounds or ignores its length check for a short input, which is
    what a run from the checked-in seeds can find; the sustained run with a
    cached corpus is nightly. A `-timeout=10` stall, a sanitizer report or a
    leaked allocation fails the job, and the offending input is uploaded from
    `build/fuzz/artifacts/`.

`.github/workflows/iodd.yml` runs on the same pushes and PRs. It downloads the
official IODD package, verifies its checksum, validates the generated
descriptions against the official XSD and runs `tools/test_iodd_cli.py`, which
also exercises `tools/package_release_iodds.py`. The release workflow does not
repeat this on a PR.

### Nightly

`.github/workflows/nightly.yml` runs on a schedule (03:00 UTC) and on
`workflow_dispatch` — but GitHub only evaluates both from the default branch,
and this repository's default is still `develop`. Until it is switched to
`own_dev`, push a commit to `own_dev` whose message contains `[nightly]`; every
other push skips the jobs. These are the gates that need minutes, a warm corpus or a
second toolchain:

- **fuzz** at the default 60 s per target (three targets, 180 s of mutation).
  `build/fuzz/corpus` and `build/fuzz/artifacts` are cached between runs, so
  each night continues from what the previous one found instead of
  rediscovering it from the 20 seeds; the corpus is also uploaded as an
  artifact.
- **perf**: `tools/gates.sh perf`, i.e. the coverage floor, the WCET path proxy,
  the informational ROM/RAM matrix (GNU baseline, `IOLINKI_SIZE_TOOLCHAIN=gcc`,
  the same toolchain the `size-baseline` job uses) and the target stack frames.
- **memcheck**: `tools/gates.sh memcheck`, the unit binaries under valgrind.

### Release

`.github/workflows/release.yml` runs on a `v*` tag push and on
`workflow_dispatch` (which packages the checked-out branch as a
`verification-only` build). It builds Debug with coverage, runs `ctest` with
JUnit output, validates the IODDs and the IAR project, generates SBOMs, packages
the artifacts, and executes the released firmware in both LabWired engine modes.
Tag only after CI on `own_dev` is green, and run the chain once on a throwaway
tag first: the IAR packaging, the release notes and the LabWired runs have no
other coverage, so a `v*` tag is otherwise the first place a break in them
shows up. `workflow_dispatch` is not a substitute yet — the copy of this
workflow on the default branch has no such trigger.

A dry-run tag does publish a Release (`draft: false`), and a leftover tag also
shifts the `git describe` base of the next real release. Use a tag with a `-`
so the Release is a prerelease, then delete both:

```bash
git tag v5.0.0-verify && git push origin v5.0.0-verify
# after the run: delete the Release in the UI, then
git push --delete origin v5.0.0-verify && git tag -d v5.0.0-verify
```

## 📊 Code Standards

See [MAINTENANCE](MAINTENANCE.md#4-conventions) for naming, C standard,
formatting, nullability and static-analysis rules.
