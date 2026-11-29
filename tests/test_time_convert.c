/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Copyright (C) 2026 Andrii Shylenko
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_time_convert.c
 * @brief 微秒/毫秒换算的唯一实现的等价性契约。
 *
 * `dll_us_to_ms()` 与 `dll_ms_to_us()` 取代了散落在各翻译单元里的
 * `uint64_t / 1000U` 与 `* 1000U`：前者把 libgcc 的 `__aeabi_uldivmod` /
 * `__udivmoddi4` 带进镜像，后者带进 `__aeabi_lmul` / `__muldi3`。换算本身
 * 必须与原来的 64 位表达式逐值相同，因此这里用 64 位参考运算逐值比对，
 * 并覆盖 32 位毫秒/微秒回绕边界。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>

#include "dll_shared_internal.h"

/** @brief 参考实现：64 位除法，取低 32 位（原先每个调用点的写法）。 */
static uint32_t reference_us_to_ms(uint64_t us)
{
    return (uint32_t) (us / 1000U);
}

/** @brief 参考实现：毫秒乘 1000（原先每个调用点的写法）。 */
static uint64_t reference_ms_to_us(uint32_t ms)
{
    return (uint64_t) ms * 1000U;
}

/** @brief 逐值断言 us -> ms，失败时给出输入。 */
static void assert_us_to_ms(uint64_t us)
{
    const uint32_t expected = reference_us_to_ms(us);
    const uint32_t actual = dll_us_to_ms(us);
    if (actual != expected) {
        fail_msg("dll_us_to_ms(0x%llx) = 0x%lx, expected 0x%lx", (unsigned long long) us,
                 (unsigned long) actual, (unsigned long) expected);
    }
}

static void assert_ms_to_us(uint32_t ms)
{
    const uint64_t expected = reference_ms_to_us(ms);
    const uint64_t actual = dll_ms_to_us(ms);
    if (actual != expected) {
        fail_msg("dll_ms_to_us(0x%lx) = 0x%llx, expected 0x%llx", (unsigned long) ms,
                 (unsigned long long) actual, (unsigned long long) expected);
    }
}

/** @brief 覆盖 0、1 ms 两侧、32 位边界与 64 位顶端。 */
static const uint64_t s_us_samples[] = {
    0U,
    1U,
    999U,
    1000U,
    1001U,
    1999U,
    2000U,
    (1U << 31) - 1U,
    1U << 31,
    ((uint64_t) UINT32_MAX) - 1001U,
    ((uint64_t) UINT32_MAX) - 1000U,
    ((uint64_t) UINT32_MAX) - 999U,
    (uint64_t) UINT32_MAX,
    ((uint64_t) UINT32_MAX) + 1U,
    ((uint64_t) UINT32_MAX) + 999U,
    ((uint64_t) UINT32_MAX) + 1000U,
    ((uint64_t) 1U) << 40,
    (((uint64_t) 1U) << 40) + 999U,
    (((uint64_t) 1U) << 40) + 1000U,
    /* 32 位毫秒回绕边界（毫秒真商 = 2^32）附近的微秒值。 */
    (((uint64_t) UINT32_MAX) + 1U) * 1000U - 1U,
    (((uint64_t) UINT32_MAX) + 1U) * 1000U,
    (((uint64_t) UINT32_MAX) + 1U) * 1000U + 999U,
    UINT64_MAX - 1000U,
    UINT64_MAX - 999U,
    UINT64_MAX - 1U,
    UINT64_MAX,
};

static void test_us_to_ms_literal_samples(void** state)
{
    (void) state;
    for (size_t i = 0U; i < (sizeof(s_us_samples) / sizeof(s_us_samples[0])); i++) {
        assert_us_to_ms(s_us_samples[i]);
    }
}

/**
 * @brief 每个高 16 位段都取 0/1/0x7FFF/0x8000/0xFFFF 的组合。
 *
 * 长除法逐 16 位推进，段值边界（全 0、进位刚好跨段、最高位段）是唯一
 * 可能出错的地方，因此这里穷举段上的边界模式。
 */
static void test_us_to_ms_chunk_boundaries(void** state)
{
    (void) state;
    static const uint16_t chunks[] = {0x0000U, 0x0001U, 0x03E8U /*1000*/,
                                      0x7FFFU, 0x8000U, 0xFFFFU};
    for (size_t a = 0U; a < (sizeof(chunks) / sizeof(chunks[0])); a++) {
        for (size_t b = 0U; b < (sizeof(chunks) / sizeof(chunks[0])); b++) {
            for (size_t c = 0U; c < (sizeof(chunks) / sizeof(chunks[0])); c++) {
                for (size_t d = 0U; d < (sizeof(chunks) / sizeof(chunks[0])); d++) {
                    const uint64_t us = ((uint64_t) chunks[a] << 48) |
                                        ((uint64_t) chunks[b] << 32) |
                                        ((uint64_t) chunks[c] << 16) | (uint64_t) chunks[d];
                    assert_us_to_ms(us);
                }
            }
        }
    }
}

/**
 * @brief 确定性伪随机扫描：覆盖各量级的任意位型。
 *
 * 线性同余的递推是自带的：测试不能依赖设备时钟，也不引入随机源。
 */
static void test_us_to_ms_sweep(void** state)
{
    (void) state;
    uint64_t x = 0x0123456789ABCDEFULL;
    for (uint32_t i = 0U; i < 4000U; i++) {
        x = (x * 6364136223846793005ULL) + 1442695040888963407ULL;
        /* 按 2 的幂缩放，使样本分布在各量级而不是集中在 2^64 附近。 */
        assert_us_to_ms(x >> (i % 64U));
        assert_us_to_ms(x);
    }
}

static void test_ms_to_us_samples(void** state)
{
    (void) state;
    assert_ms_to_us(0U);
    assert_ms_to_us(1U);
    assert_ms_to_us(3U);
    assert_ms_to_us(301U);
    assert_ms_to_us(500U);
    assert_ms_to_us(65535U);
    assert_ms_to_us(UINT32_MAX - 1U);
    assert_ms_to_us(UINT32_MAX);
    for (uint32_t i = 0U; i < 1000U; i++) {
        assert_ms_to_us(i * 4294967U);
    }
}

/**
 * @brief 绝对截止时间：先在毫秒域相加再换算，与先换算再相加必须同值。
 *
 * 32 位毫秒回绕边界是唯一的分歧点：`now_ms + delta_ms` 越过 2^32 时，
 * 只有分开换算（64 位相加）才保持原来的 64 位表达式结果。
 */
static void test_absolute_deadline(void** state)
{
    (void) state;
    assert_int_equal(dll_abs_deadline_us(0U, 0U), 0U);
    assert_int_equal(dll_abs_deadline_us(1U, 1U), 2000U);
    assert_int_equal(dll_abs_deadline_us(UINT32_MAX - 100U, 301U),
                     ((uint64_t) UINT32_MAX - 100U + 301U) * 1000U);
    assert_int_equal(dll_abs_deadline_us(UINT32_MAX, 1U), (((uint64_t) UINT32_MAX) + 1U) * 1000U);
    assert_int_equal(dll_abs_deadline_us(UINT32_MAX, IOLINK_T_FBD_MAX_MS),
                     (((uint64_t) UINT32_MAX) + IOLINK_T_FBD_MAX_MS) * 1000U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_us_to_ms_literal_samples),
        cmocka_unit_test(test_us_to_ms_chunk_boundaries),
        cmocka_unit_test(test_us_to_ms_sweep),
        cmocka_unit_test(test_ms_to_us_samples),
        cmocka_unit_test(test_absolute_deadline),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
