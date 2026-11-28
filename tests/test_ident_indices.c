/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_ident_indices.c
 * @brief 协议栈已提供的标识类索引：VendorID、
 *        ProfileCharacteristic、标识字符串以及
 *        DeviceAccessLocks (0x000C) 读/写。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/isdu.h"
#include "iolinki/device_info.h"
#include "iolinki/protocol.h"
#include "test_helpers.h"
#include "test_null.h"

static iolink_test_env_t g_test_env;

static iolink_app_t* const s_no_instance_cell = NULL;

#include "conformance_test.h"

static iolink_device_info_t make_info(void)
{
    iolink_device_info_t info;
    (void) memset(&info, 0, sizeof(info));
    info.vendor_id = 0x1234U;
    info.device_id = 0x010203U;
    info.profile_characteristic = 0x0001U;
    info.function_id = 0xABCDU;
    info.revision_id = IOLINK_REVISION_ID_1_1;
    info.min_cycle_time = 0x0AU;

    info.vendor_name = "VendorX";
    info.vendor_text = "Vendor text";
    info.product_name = "Product name";
    info.product_id = "PID-42";
    info.product_text = "Product text";
    info.serial_number = "SN-0001";
    info.hardware_revision = "HW-1";
    info.firmware_revision = "FW-2";
    return info;
}

static int setup(void** state)
{
    (void) state;
    iolink_device_info_t info = make_info();
    test_env_init(&g_test_env, &info);
    test_env_reset_params(&g_test_env);
    return 0;
}

static int teardown(void** state)
{
    (void) state;
    test_env_init(&g_test_env, NULL);
    return 0;
}

static void expect_read_value(uint16_t index, const uint8_t* expected, size_t expected_len)
{
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    assert_int_equal(isdu_send_read_request(&ctx, index, 0U), 1);
    iolink_isdu_process(&ctx);

    uint8_t out[64] = {0};
    int n = isdu_collect_response(&ctx, out, sizeof(out));
    assert_int_equal(n, (int) expected_len);
    assert_memory_equal(out, expected, expected_len);
}

static void expect_read_string(uint16_t index, const char* expected)
{
    expect_read_value(index, (const uint8_t*) expected, strlen(expected));
}

static void test_profile_characteristic_read(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0111");
    (void) state;
    const uint8_t expected[] = {0x00U, 0x01U};
    expect_read_value(IOLINK_IDX_PROFILE_CHARACTERISTIC, expected, sizeof(expected));
}

static void test_identification_strings(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0114");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0115");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0116");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0117");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0118");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0119");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0120");
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0121");
    (void) state;

    expect_read_string(IOLINK_IDX_VENDOR_NAME, "VendorX");
    expect_read_string(IOLINK_IDX_VENDOR_TEXT, "Vendor text");
    expect_read_string(IOLINK_IDX_PRODUCT_NAME, "Product name");
    expect_read_string(IOLINK_IDX_PRODUCT_ID, "PID-42");
    expect_read_string(IOLINK_IDX_PRODUCT_TEXT, "Product text");
    expect_read_string(IOLINK_IDX_SERIAL_NUMBER, "SN-0001");
    expect_read_string(IOLINK_IDX_HARDWARE_REVISION, "HW-1");
    expect_read_string(IOLINK_IDX_FIRMWARE_REVISION, "FW-2");
}

static void test_device_access_locks_round_trip(void** state)
{
    IOLINK_CONFORMANCE_CASE("SDCI_TC_0109");
    (void) state;
    iolink_isdu_ctx_t ctx;
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);

    /* 默认：所有锁均已释放。 */
    const uint8_t unlocked[] = {0x00U, 0x00U};
    expect_read_value(IOLINK_IDX_DEVICE_ACCESS_LOCKS, unlocked, sizeof(unlocked));

    /* 写入 DeviceAccessLocks = DS 锁 | 本地 UI 锁。 */
    const uint8_t locks[] = {0x00U, (uint8_t) (IOLINK_LOCK_DS | IOLINK_LOCK_LOCAL_UI)};
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, locks, sizeof(locks)), 1);
    iolink_isdu_process(&ctx);
    uint8_t resp[2];
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);

    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)),
                     (IOLINK_LOCK_DS | IOLINK_LOCK_LOCAL_UI));

    /* 回读反映新的锁字（MSB 在前）。 */
    expect_read_value(IOLINK_IDX_DEVICE_ACCESS_LOCKS, locks, sizeof(locks));

    /* 置位每个已实现的锁位（0..3）并校验原始字。 */
    const uint8_t all_locks[] = {0x00U, (uint8_t) IOLINK_ACCESS_LOCKS_IMPLEMENTED};
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, all_locks,
                                             sizeof(all_locks)),
                     1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)),
                     IOLINK_ACCESS_LOCKS_IMPLEMENTED);
    expect_read_value(IOLINK_IDX_DEVICE_ACCESS_LOCKS, all_locks, sizeof(all_locks));

    /* SDCI_TC_0109 步骤 c/d：写入 0x0000 释放所有锁，且回读
       值保持不变。 */
    const uint8_t zero[] = {0x00U, 0x00U};
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, zero, sizeof(zero)), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)), 0U);
    expect_read_value(IOLINK_IDX_DEVICE_ACCESS_LOCKS, zero, sizeof(zero));

    /* 位 0（Parameter）与位 1（Data Storage）已实现。对置位它们的写入
       返回肯定应答在测试规范中是警告而非
       失败；固定该被接受的值，然后再释放它。 */
    const uint8_t param_ds[] = {0x00U, (uint8_t) (IOLINK_LOCK_PARAM | IOLINK_LOCK_DS)};
    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    assert_int_equal(isdu_send_write_request(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, param_ds,
                                             sizeof(param_ds)),
                     1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)),
                     (IOLINK_LOCK_PARAM | IOLINK_LOCK_DS));
    expect_read_value(IOLINK_IDX_DEVICE_ACCESS_LOCKS, param_ds, sizeof(param_ds));
    print_message("[warning] SDCI_TC_0109: positive write with bits 0/1 set\n");

    assert_int_equal(iolink_isdu_init(&ctx, &s_no_instance_cell), 0);
    test_isdu_bind_params(&ctx, &g_test_env);
    assert_int_equal(
        isdu_send_write_request(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, zero, sizeof(zero)), 1);
    iolink_isdu_process(&ctx);
    assert_int_equal(isdu_collect_response(&ctx, resp, sizeof(resp)), 0);
    assert_int_equal(iolink_device_info_ctx_get_access_locks(test_env_info(&g_test_env)), 0U);
}

static void test_device_info_ctx_edges(void** state)
{
    (void) state;
    iolink_device_info_t info = make_info();
    iolink_device_info_ctx_t ctx;

    /* 兜底路径：NULL 上下文/身份，初始化失败，访问器安全返回。 */
    assert_int_equal(iolink_device_info_ctx_init(TEST_NULL(iolink_device_info_ctx_t*), &info), -1);
    /* 先绑定有效身份，再让一次绑定失败：旧身份必须被清掉。 */
    assert_int_equal(iolink_device_info_ctx_init(&ctx, &info), 0);
    assert_non_null(iolink_device_info_ctx_get(&ctx));
    assert_int_equal(iolink_device_info_ctx_init(&ctx, TEST_NULL(const iolink_device_info_t*)), -1);
    assert_null(iolink_device_info_ctx_get(&ctx));
    assert_int_equal(iolink_device_info_ctx_get_access_locks(&ctx), 0U);
    assert_null(iolink_device_info_ctx_get(TEST_NULL(const iolink_device_info_ctx_t*)));
    assert_int_equal(
        iolink_device_info_ctx_get_access_locks(TEST_NULL(const iolink_device_info_ctx_t*)), 0U);
    iolink_device_info_ctx_set_access_locks(TEST_NULL(iolink_device_info_ctx_t*), 0x1234U);

    /* 超长 application tag 截断到 32 字节。 */
    char long_tag[40];
    (void) memset(long_tag, 'A', sizeof(long_tag) - 1U);
    long_tag[sizeof(long_tag) - 1U] = '\0';
    info.application_tag = long_tag;
    assert_int_equal(iolink_device_info_ctx_init(&ctx, &info), 0);
    assert_int_equal((int) strlen(iolink_device_info_ctx_get(&ctx)->application_tag), 32);

    /* set_application_tag：非法参数、超长、合法更新。 */
    assert_int_equal(
        iolink_device_info_ctx_set_application_tag(TEST_NULL(iolink_device_info_ctx_t*), "x", 1U),
        -1);
    assert_int_equal(iolink_device_info_ctx_set_application_tag(&ctx, TEST_NULL(const char*), 0U),
                     -1);
    assert_int_equal(iolink_device_info_ctx_set_application_tag(&ctx, "x", 33U), -1);
    assert_int_equal(iolink_device_info_ctx_set_application_tag(&ctx, "ABC", 3U), 0);
    assert_string_equal(iolink_device_info_ctx_get(&ctx)->application_tag, "ABC");
    assert_int_equal(iolink_device_info_ctx_get_access_locks(&ctx), info.access_locks);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(test_profile_characteristic_read, setup, teardown),
        cmocka_unit_test_setup_teardown(test_identification_strings, setup, teardown),
        cmocka_unit_test_setup_teardown(test_device_access_locks_round_trip, setup, teardown),
        cmocka_unit_test(test_device_info_ctx_edges),
    };
    return cmocka_run_group_tests(tests, NULL, test_tx_all_asserted);
}
