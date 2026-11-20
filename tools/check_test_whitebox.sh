#!/usr/bin/env bash
#
# Reject direct access to a device's embedded DLL context from tests.
#
# Behaviour and conformance tests must use the public API
# (`iolink_device_get_state`, `iolink_device_get_dll_stats`,
# `iolink_device_get_events_ctx`, ...) or the accessors in
# `tests/dll_access.h`. Only that header may include `iolinki/internal/`, so a
# change to how a device context embeds the DLL touches one file.
#
# Tests whose subject is the DLL internals declare `iolink_dll_ctx_t` or
# `iolink_dll_main_t` themselves; the handle itself is still allowed, but the
# shared region and its fields are not: naming `shared` in a test file couples
# it to the layout the same way `ctx->dll` does. Every field reach goes through
# an accessor in `tests/dll_access.h`.
#
# Run `--selftest` to exercise the matchers and the source scanner against
# known-good and known-bad samples.

set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

ACCESSOR="tests/dll_access.h"

# `&ctx->dll`, `ctx->dll.main`, `offsetof(iolink_device_ctx_t, dll)` and a
# macro wrapping the member are the shapes that couple a test to the layout.
# A bare field named `dll` on an unrelated struct would also match; no test
# does that, and rewording is cheaper than a parser here.
ACCESS_RE='(\.|->)[[:space:]]*dll([^[:alnum:]_]|$)|offsetof\([^,]*,[[:space:]]*dll[[:space:]]*\)'

# `shared.b_state`, `main->shared` and `&ctx.main.shared` are the second way a
# test couples to the layout: the accessors in `tests/dll_access.h` exist so a
# field rename touches one file.
#
# Matching the name `shared` alone is not enough: holding a region pointer in a
# variable, casting one, or taking `offsetof` on the region type reaches any
# field without naming `shared` as a member. Both spellings of that type are
# therefore rejected - `iolink_dll_shared_t` and the `struct iolink_dll_shared`
# tag - which leaves one shape reachable: passing the pointer straight into
# `IOLINK_STAT_ISR()` from `test_dll_main_shared()`. The other ISR entry points
# have `test_isr_pump()` / `test_isr_rx_timeout()` / `test_isr_stack_tick()`
# wrappers that take a main-context handle, so no test needs to name the region
# type at all.
#
# This is a regression guard, not a sandbox. `void*` laundering and
# `__typeof__(*test_dll_main_shared(m))` still get through, and
# `offsetof(struct iolink_dll_main, shared)` stays legal for the layout
# assertion in tests/test_ctx_sizes.c. Comments and string literals are
# stripped before this matches, so prose about `shared.b_isdu` stays legal.
SHARED_RE='(\.|->)[[:space:]]*shared([^[:alnum:]_]|$)|(^|[^[:alnum:]_])shared[[:space:]]*(->|\.)|(^|[^[:alnum:]_])iolink_dll_shared(_t)?([^[:alnum:]_]|$)'

# The context-layout headers are the ones a test must not name. The state
# machine table and the ring are modules with their own unit tests, so those
# two stay reachable. Naming any of them in prose is fine.
INCLUDE_RE='^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"]iolinki/internal/(dll_ctx|dll_main|dll_shared|dll_isr)\.h[>"]'

# Scan C source the way the compiler sees it: comments are not code, and (for
# the access rule) string contents are not identifiers either.
#
#   $1 = 1  keep string contents (the include path lives inside quotes)
#   $1 = 0  blank string and character literals
#
# Line structure is preserved so reported line numbers stay correct.
scan_source() {
    awk -v keep_strings="${1:-1}" '
        BEGIN { in_block = 0; in_string = 0; in_char = 0 }
        {
            out = ""
            n = length($0)
            i = 1
            while (i <= n) {
                c = substr($0, i, 1)
                nxt = substr($0, i + 1, 1)
                if (in_block) {
                    if (c == "*" && nxt == "/") {
                        in_block = 0
                        i += 2
                    } else {
                        i++
                    }
                    continue
                }
                if (in_string) {
                    out = out ((keep_strings == 1) ? c : "")
                    if (c == "\\") {
                        out = out ((keep_strings == 1) ? nxt : "")
                        i += 2
                    } else {
                        if (c == "\"") {
                            in_string = 0
                        }
                        i++
                    }
                    continue
                }
                if (in_char) {
                    out = out ((keep_strings == 1) ? c : "")
                    if (c == "\\") {
                        out = out ((keep_strings == 1) ? nxt : "")
                        i += 2
                    } else {
                        if (c == "\047") {
                            in_char = 0
                        }
                        i++
                    }
                    continue
                }
                if (c == "\"") {
                    in_string = 1
                    out = out c
                    i++
                    continue
                }
                if (c == "\047") {
                    in_char = 1
                    out = out c
                    i++
                    continue
                }
                if (c == "/" && nxt == "*") {
                    in_block = 1
                    i += 2
                    continue
                }
                if (c == "/" && nxt == "/") {
                    i = n + 1
                    continue
                }
                out = out c
                i++
            }
            # A C string or character literal cannot span a raw newline; a
            # stray apostrophe in a preprocessor message must not blank the
            # rest of the file. Only a backslash continuation keeps the
            # state.
            if ((n == 0) || (substr($0, n, 1) != "\\")) {
                in_string = 0
                in_char = 0
            }
            print out
        }'
}

matches_access() {
    local text="$1"
    printf '%s\n' "$text" | grep -qE "$ACCESS_RE"
}

matches_shared() {
    local text="$1"
    printf '%s\n' "$text" | grep -qE "$SHARED_RE"
}

matches_include() {
    local text="$1"
    printf '%s\n' "$text" | grep -qE "$INCLUDE_RE"
}

selftest() {
    local rc=0
    local sample scanned

    local bad_access=(
        'ctx.dll.main.master_lost = true;'
        'dev.ctx->dll.main.shared.b_state'
        'iolink_dll_ctx_t* c = &ctx->dll;'
        'iolink_dll_ctx_t* c = &device->dll;'
        'size_t off = offsetof(iolink_device_ctx_t, dll);'
        '#define DLLP(p) (&(p)->dll)'
        'ctx->dll; /* trailing comment */'
        'const char* u = "http://example.test"; (void) ctx->dll;'
        'const char* open = "/*"; (void) ctx->dll;'
        'const char* quote = "\""; (void) ctx->dll;'
        '#error don\047t build
         void f(iolink_device_ctx_t* c) { (void) c->dll; }'
    )
    local good_access=(
        'test_dll(&ctx)->master_lost = true;'
        'iolink_dll_ctx_t dll;'
        'dll.main.shared.b_state = 0;'
        'iolink_device_get_dll_stats(&ctx, &stats);'
        'iolink_device_get_pd_in_len(&ctx);'
        'offsetof(iolink_device_ctx_t, dll_ctx)'
        '/* ctx->dll is not allowed here */'
        'int x = 0; // ctx->dll would be wrong'
        '/* multi
           ctx->dll
           line comment */'
        'const char* s = "frame.dll.stats";'
        'const char* u = "http://example.test";'
        'const char* open = "/*";'
        'char c = 0x27;'
        '#error don\047t build here'
        'const char* multi = "line one \\
 line two";'
    )
    local bad_shared=(
        'ctx.main.shared.b_state = 0;'
        'main->shared.b_isr_tx_active'
        'const iolink_dll_shared_t* s = &dev.ctx->dll.main.shared;'
        'iolink_dll_process_isr(&s_dll.main.shared);'
        'shared->b_state = 0;'
        'iolink_dll_shared_t* r = test_dll_main_shared(m); r->b_state = 0;'
        '((iolink_dll_shared_t*) m)->b_state = 0;'
        'size_t o = offsetof(iolink_dll_shared_t, b_state);'
        'iolink_dll_shared_t region; (void) region;'
    )
    local good_shared=(
        'iolink_dll_main_t* main = test_dll_main(&s_dll);'
        'test_dll_state(test_dll(&dev.ctx))'
        '/* shared.b_isdu is reached through test_isdu_ctx() */'
        'int x = 0; // shared.c_od_width would be direct'
        'const char* s = "ctx.main.shared.b_state";'
        'iolink_dll_main_t* const main = test_dll(&dev.ctx);'
        'uint8_t w = test_od_width(test_dll_main_const(&s_dll));'
        'test_isr_pump(main);'
        'test_isr_rx_timeout(test_dll(&dev.ctx));'
        'IOLINK_STAT_ISR(test_dll_main_shared(main), b_framing_errors, framing_errors)'
    )
    local bad_include=(
        '#include "iolinki/internal/dll_ctx.h"'
        '   #include <iolinki/internal/dll_main.h>'
        '#include "iolinki/internal/dll_shared.h"'
        '#include "iolinki/internal/dll_isr.h"'
    )
    local good_include=(
        '// see include/iolinki/internal/dll_ctx.h'
        '/* layout lives in iolinki/internal/dll_ctx.h */'
        '#include "dll_access.h"'
        '#include "iolinki/internal/dll_sm.h"'
        '#include "iolinki/internal/ring.h"'
        '// #include "iolinki/internal/dll_ctx.h"'
        '/* #include "iolinki/internal/dll_ctx.h" */'
        'const char* p = "iolinki/internal/dll_ctx.h";'
    )

    for sample in "${bad_access[@]}"; do
        scanned="$(scan_source 0 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if ! matches_access "$scanned"; then
            echo "SELFTEST FAIL: access rule misses: $sample" >&2
            rc=1
        fi
    done
    for sample in "${good_access[@]}"; do
        scanned="$(scan_source 0 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if matches_access "$scanned"; then
            echo "SELFTEST FAIL: access rule false positive: $sample" >&2
            rc=1
        fi
    done
    for sample in "${bad_shared[@]}"; do
        scanned="$(scan_source 0 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if ! matches_shared "$scanned"; then
            echo "SELFTEST FAIL: shared rule misses: $sample" >&2
            rc=1
        fi
    done
    for sample in "${good_shared[@]}"; do
        scanned="$(scan_source 0 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if matches_shared "$scanned"; then
            echo "SELFTEST FAIL: shared rule false positive: $sample" >&2
            rc=1
        fi
    done
    for sample in "${bad_include[@]}"; do
        scanned="$(scan_source 1 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if ! matches_include "$scanned"; then
            echo "SELFTEST FAIL: include rule misses: $sample" >&2
            rc=1
        fi
    done
    for sample in "${good_include[@]}"; do
        scanned="$(scan_source 1 <<< "$sample")" || { echo "SELFTEST FAIL: scanner error" >&2; return 1; }
        if matches_include "$scanned"; then
            echo "SELFTEST FAIL: include rule false positive: $sample" >&2
            rc=1
        fi
    done

    [ "$rc" -eq 0 ] && echo "white-box gate: selftest OK"
    return "$rc"
}

if [ "${1:-}" = "--selftest" ]; then
    selftest
    exit $?
fi

if ! command -v grep > /dev/null; then
    echo "FAIL: grep is required" >&2
    exit 1
fi
if ! command -v awk > /dev/null; then
    echo "FAIL: awk is required" >&2
    exit 1
fi
if [ ! -d tests ]; then
    echo "FAIL: tests/ not found (run from the repository root)" >&2
    exit 1
fi

failed=0

check_includes() {
    local file scanned line
    while IFS= read -r file; do
        [ -z "$file" ] && continue
        [ "$file" = "$ACCESSOR" ] && continue
        # shellcheck disable=SC2218  # defined above; shellcheck 0.11 mis-tracks it
        scanned="$(scan_source 1 < "$file")" ||
            { echo "FAIL: cannot scan $file" >&2; exit 1; }
        while IFS=: read -r line _; do
            [ -z "$line" ] && continue
            echo "FAIL: $file:$line includes an iolinki/internal layout header; use tests/dll_access.h" >&2
            failed=1
        done <<< "$(printf '%s\n' "$scanned" | grep -nE "$INCLUDE_RE" || true)"
    done <<< "$(grep -rlE "$INCLUDE_RE" tests/ 2>/dev/null || true)"
    return 0
}

check_access() {
    local file scanned line
    while IFS= read -r file; do
        [ -z "$file" ] && continue
        [ "$file" = "$ACCESSOR" ] && continue
        # shellcheck disable=SC2218  # defined above; shellcheck 0.11 mis-tracks it
        scanned="$(scan_source 0 < "$file")" ||
            { echo "FAIL: cannot scan $file" >&2; exit 1; }
        while IFS=: read -r line _; do
            [ -z "$line" ] && continue
            echo "FAIL: $file:$line accesses the device's DLL context directly" >&2
            failed=1
        done <<< "$(printf '%s\n' "$scanned" | grep -nE "$ACCESS_RE" || true)"
    done <<< "$(grep -rlE "$ACCESS_RE" tests/ 2>/dev/null || true)"
    return 0
}

check_shared() {
    local file scanned line
    while IFS= read -r file; do
        [ -z "$file" ] && continue
        [ "$file" = "$ACCESSOR" ] && continue
        # shellcheck disable=SC2218  # defined above; shellcheck 0.11 mis-tracks it
        scanned="$(scan_source 0 < "$file")" ||
            { echo "FAIL: cannot scan $file" >&2; exit 1; }
        while IFS=: read -r line _; do
            [ -z "$line" ] && continue
            echo "FAIL: $file:$line names the DLL shared region directly; use an accessor from tests/dll_access.h" >&2
            failed=1
        done <<< "$(printf '%s\n' "$scanned" | grep -nE "$SHARED_RE" || true)"
    done <<< "$(grep -rlE "$SHARED_RE" tests/ 2>/dev/null || true)"
    return 0
}

check_includes
check_access
check_shared

if [ "$failed" -eq 0 ]; then
    echo "white-box access: OK (DLL layout and shared fields reached only through tests/dll_access.h)"
fi
exit "$failed"
