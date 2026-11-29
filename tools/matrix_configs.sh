#!/usr/bin/env bash
#
# Single source of truth for the structural configuration matrix.
#
# Both tools/build_matrix.sh and tools/diff_matrix.sh source this file. A
# configuration exists exactly once here; the differential gate reads the
# runnable subset and fails on a stale allowlist entry instead of silently
# skipping a comparison that no longer exists.
#
# The matrix is **structure x platform**, not one entry per switch. Seven
# configurations, one per axis that can actually break the library:
#   C1 host_default  BYTE/BYTE, ISR + COMPILER fence, SHARED stats, full stack
#   C2 host_frame    FRAME/FRAME, SHARED stats, full stack
#   C3 host_smp_split BYTE/BYTE, SMP + SMP fence, SPLIT stats, ISR logging
#   C4 host_trimmed  BYTE/BYTE, Data Storage and event engine compiled out
#   C5 target_minimal BYTE/BYTE, SINGLE (no critical-section symbols), no DS,
#                    no events, BAREMETAL platform, Release
#   C6 host_no_validate BYTE/BYTE, init-time OD self-check compiled out
#   C7 host_minimal  BYTE/BYTE, every trim switch off, minimum buffers, BAREMETAL
#
# C1, C2, C3, C6 and C7 run the full suite; C4 registers only the trimmed-behaviour
# contract and C7 only the minimal-profile contract. C6 proves that a legal table
# keeps its init/read/write behaviour
# when the validator is absent instead of only that it compiles. The Release
# build type is covered by `tools/gates.sh build` and `gcc`, so there is no
# second Release row here. ISR logging rides on C3 because both axes are about
# the lock contract (see `test_log`).
# C2 passes -DIOLINK_TEST_TRANSPORT=FRAME (build_matrix.sh derives it from the
# mode), which drops the targets that pin a BYTE transport contract; see
# docs/TESTING.md. C2 carries no IOLINK_PHY_FEATURE_TX_BUSY=1 because that
# build requires every PHY under test to provide tx_busy(); that layout is
# compiled by the tx_busy_lease probe and exercised by the test_tx_busy
# fixture.
#
# Everything that is no longer a structural difference (compat bits, system
# command, wake-up, SIO C/Q, PD-input callback, ISR-tx-only) is a runtime
# capability and is covered by expected-frame tests in the C1 suite, not by a
# configuration here. The probe list below covers only the legal combinations
# no row instantiates: FRAME/BYTE and BYTE/FRAME granularity, tx_busy, the
# log/workspace switches, either feature switched off alone, capacity overrides
# and the two other COM rates. FRAME/FRAME, trimming both features at once, the
# absent validator and SINGLE are rows, so probing them again would only add
# names.

# Structural configuration names (what --list reports as the matrix size).
# shellcheck disable=SC2034 # consumed by the scripts that source this file
IOLINK_MATRIX_STRUCTURAL_CONFIGS=(
    host_default host_frame host_smp_split host_trimmed target_minimal
    host_no_validate host_minimal)

# Emit every build row: <callback> <name> <mode> <build-type> <tests> <cmake-extra> <cflags-extra>
#
iolink_matrix_emit()
{
    local cb="$1"
    "$cb" host_default BYTE_BYTE Debug yes "" ""
    "$cb" host_frame FRAME_FRAME Debug yes "" ""
    "$cb" host_smp_split BYTE_BYTE Debug yes \
        "-DIOLINK_STATS_MODE=IOLINK_STATS_SPLIT" \
        "-DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SMP -DIOLINK_FENCE_LEVEL=IOLINK_FENCE_SMP -DIOLINK_FENCE_SMP_IMPL=__sync_synchronize -DIOLINK_LOG_ENABLE_ISR=1"
    # The trimmed build runs only tests/test_trimmed_contract.c, which pins the
    # responses the master can observe when a subsystem is compiled out. Both
    # subsystems are removed together: one configuration, not one per switch.
    "$cb" host_trimmed BYTE_BYTE Debug yes \
        "-DIOLINK_FEATURE_DATA_STORAGE=OFF -DIOLINK_FEATURE_EVENTS=OFF" ""
    "$cb" target_minimal BYTE_BYTE Release no \
        "-DIOLINK_FEATURE_DATA_STORAGE=OFF -DIOLINK_FEATURE_EVENTS=OFF -DIOLINK_PLATFORM=BAREMETAL" \
        "-DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE"
    # The validator is a .text-only switch, but turning it off must not change
    # what a legal table does at init or on a read/write, so this row keeps the
    # whole suite instead of only compiling.
    "$cb" host_no_validate BYTE_BYTE Debug yes "-DIOLINK_FEATURE_VALIDATE=0" ""
    # The minimal profile: every trim switch off at once, smallest buffers, and
    # exactly the reply-plan slots the table needs (10 per state slice: 30 for
    # Type-0, 40 for Type-1/2). It runs the minimal-profile contract test rather
    # than the full suite, because most of the suite assumes the removed
    # subsystems. It builds on LINUX like the other host rows: the examples drop
    # IOLINK_OD_ACCESS_LOCK_PARAM through their own compile-time selector when
    # the lock index does not exist, so the host examples are part of the build.
    "$cb" host_minimal BYTE_BYTE Debug yes \
        "-DIOLINK_FEATURE_DATA_STORAGE=OFF -DIOLINK_FEATURE_EVENTS=OFF -DIOLINK_FEATURE_VALIDATE=OFF -DIOLINK_FEATURE_SYSTEM_COMMAND=OFF -DIOLINK_FEATURE_SIO=OFF -DIOLINK_FEATURE_ACCESS_LOCKS=OFF -DIOLINK_FEATURE_ERROR_COUNT=OFF" \
        "-DIOLINK_CONCURRENCY=IOLINK_CONCURRENCY_SINGLE -DIOLINK_ISDU_BUFFER_SIZE=64 -DIOLINK_PD_IN_MAX_SIZE=8 -DIOLINK_PD_OUT_MAX_SIZE=8 -DIOLINK_MBX_SLOTS=2 -DIOLINK_REPLY_PLAN_SLOTS=40"
}

# Configurations the differential gate rebuilds. It compares protocol reply
# transcripts, so only BYTE/BYTE configurations take part; host_frame runs the
# unit suite but not the transcript comparison.
iolink_matrix_runnable_configs()
{
    echo host_default host_smp_split
}

# Differential-gate baseline (must be one of the runnable configurations).
iolink_matrix_diff_baseline()
{
    echo host_default
}

# Configuration that must not reference iolink_critical_* (SINGLE profile).
iolink_matrix_no_critical_config()
{
    echo target_minimal
}

# Compile-only combination probes.
#
# These combinations stay legal in the preprocessor but are not structural
# configurations, so they must at least keep compiling: they only need
# cc -fsyntax-only over the core sources, not a linked image. A probe failure
# is a red CI result, never a "note".
#
# <callback> <name> <cflags>
iolink_matrix_emit_probes()
{
    local cb="$1"
    "$cb" isr_frame_byte "-DIOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME -DIOLINK_ISR_TX_MODE=IOLINK_ISR_TX_BYTE"
    "$cb" isr_byte_frame "-DIOLINK_ISR_RX_MODE=IOLINK_ISR_RX_BYTE -DIOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME"
    "$cb" tx_busy_lease "-DIOLINK_ISR_RX_MODE=IOLINK_ISR_RX_FRAME -DIOLINK_ISR_TX_MODE=IOLINK_ISR_TX_FRAME -DIOLINK_PHY_FEATURE_TX_BUSY=1"
    # Both features off is the C4 row; each one alone is a different
    # translation-unit shape (the bodies of data_storage.c and isdu_ds.c are
    # compiled out by their own switch), so keep the single-switch probes.
    "$cb" no_data_storage "-DIOLINK_FEATURE_DATA_STORAGE=0"
    "$cb" no_events "-DIOLINK_FEATURE_EVENTS=0"
    "$cb" logs_off "-DIOLINK_LOG_COMPILE_LEVEL=0"
    "$cb" workspace_external "-DIOLINK_WORKSPACE_EMBEDDED=0"
    "$cb" capacity_overrides "-DIOLINK_MBX_SLOTS=8 -DIOLINK_REPLY_PLAN_SLOTS=12"
    "$cb" com1 "-DIOLINK_COM=1"
    "$cb" com3 "-DIOLINK_COM=3"
}
