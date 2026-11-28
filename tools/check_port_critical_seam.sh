#!/usr/bin/env bash
#
# 端口临界区的"混用"必须被编译期拒绝。
#
# 背景：宏接管是按翻译单元生效的，而库有它自己的翻译单元。如果应用侧 include
# 了 `port_freertos.h`、库编译时却没有，同一个构建里就同时存在两套互斥——库走
# `src/platform.c` 的弱符号空实现，应用走真实屏蔽位，库的临界区完全挡不住数据
# 中断。这种缺陷在运行期表现为偶发撕裂，极难定位，所以在编译期就拦掉。
#
# 本脚本检查四种组合的预处理结果是否与契约一致：
#   1. 库 TU + `IOLINK_PORT_CONFIG_FILE`          -> 端口宏
#   2. 库 TU + `IOLINK_PORT_CONFIG_FILE`          -> 端口宏
#   3. 库 TU，无 seam、无 IS_MACRO                 -> 弱符号（默认构建）
#   4. 库 TU，无 seam 但声明 IS_MACRO=1            -> **编译失败**
#   5. SINGLE 档                                   -> 不引用任何临界区符号
#
# 用法：tools/check_port_critical_seam.sh [--cc clang]

set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

CC="${IOLINKI_CC:-clang}"
INCLUDES=(-I "$ROOT/include" -I "$ROOT/tests/mocks/freertos")
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# 预处理一段代码，输出最后一行（宏展开结果）。
expand() {
    local name="$1"
    shift
    "$CC" -E -P "${INCLUDES[@]}" "$@" "$TMP/$name.c" 2>"$TMP/$name.err" |
        grep -v '^$' | tail -1
}

expect_contains() {
    local name="$1" needle="$2" got
    got="$(expand "$name" "${@:3}")" || fail "$name: preprocess failed"
    case "$got" in
        *"$needle"*) ;;
        *) fail "$name: expected '$needle', got '$got'" ;;
    esac
}

expect_compile_error() {
    local name="$1"
    shift
    if "$CC" -E -P "${INCLUDES[@]}" "$@" "$TMP/$name.c" >/dev/null 2>&1; then
        fail "$name: expected a compile error, but it compiled"
    fi
}

# --- 1/2. 通过 seam：库与应用都拿到端口宏 --------------------------------

cat > "$TMP/seam.c" <<'EOF'
#include "FreeRTOS.h"
#define IOLINK_PORT_CONFIG_FILE "iolinki/port_freertos.h"
#include "iolinki/port.h"
IOLINK_CRITICAL_ENTER()
EOF
expect_contains seam "portSET_INTERRUPT_MASK_FROM_ISR"

# 直接 include 端口配置头（不走 seam）也必须得到同一实现。
cat > "$TMP/direct.c" <<'EOF'
#include "FreeRTOS.h"
#include "iolinki/port_freertos.h"
IOLINK_CRITICAL_ENTER()
EOF
expect_contains direct "portSET_INTERRUPT_MASK_FROM_ISR"

# `-DIOLINK_PORT_FREERTOS=1` 是等价的单开关形式：库 TU 不需要知道头文件路径。
cat > "$TMP/builtin.c" <<'EOF'
#include "FreeRTOS.h"
#include "iolinki/port.h"
IOLINK_CRITICAL_ENTER()
EOF
expect_contains builtin "portSET_INTERRUPT_MASK_FROM_ISR" -DIOLINK_PORT_FREERTOS=1

# --- 3. 默认构建：回落到弱符号 ------------------------------------------

cat > "$TMP/weak.c" <<'EOF'
#include "iolinki/port.h"
IOLINK_CRITICAL_ENTER()
EOF
expect_contains weak "iolink_critical_enter"

# --- 4. 混用：声明了宏接管，但这个翻译单元没有宏 -> 必须报错 ------------

cat > "$TMP/mixed.c" <<'EOF'
#include "iolinki/port.h"
IOLINK_CRITICAL_ENTER()
EOF
expect_compile_error mixed -DIOLINK_PORT_CRITICAL_IS_MACRO=1

# --- 5. SINGLE 档：不引用任何临界区符号 ---------------------------------

cat > "$TMP/single.c" <<'EOF'
#include "iolinki/port.h"
static void probe(void)
{
    iolink_critical_state_t s = IOLINK_CRITICAL_ENTER();
    IOLINK_CRITICAL_EXIT(s);
}
EOF
"$CC" -c "${INCLUDES[@]}" -DIOLINK_CONCURRENCY=0 "$TMP/single.c" -o "$TMP/single.o" 2>"$TMP/single.err" ||
    fail "single: compilation failed: $(head -3 "$TMP/single.err")"
if nm -u "$TMP/single.o" | grep -q 'iolink_critical_'; then
    fail "single: the SINGLE profile must not reference critical-section symbols"
fi

echo "port-critical seam: OK (seam + built-in switch takeover, weak fallback, mixed-build rejected, SINGLE symbol-free)"
