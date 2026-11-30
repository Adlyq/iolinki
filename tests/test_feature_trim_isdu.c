/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ISDU 编译期裁剪开关的行为契约。
 *
 * `IOLINK_FEATURE_SYSTEM_COMMAND` / `_ACCESS_LOCKS` / `_ERROR_COUNT` 关闭后
 * 完整套件无法运行（它断言这些对象存在），但三个开关改变的是主站能观测到的
 * 应答。每个开关的夹具库按对应开关编译一次，本文件用同一组 `#if` 选择要
 * 执行的契约，避免"能编译"被当成"行为正确"。
 *
 * 每个被裁掉的对象都配一条控制断言（DeviceStatus 仍可读），避免
 * "整个 ISDU 都坏了"也被读成合规。
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <string.h>

#include "iolinki/capability.h"
#include "iolinki/isdu.h"
#include "iolinki/protocol.h"

/* 本文件不关心实例回调，用一个长期存活的"无实例"单元满足 ISDU 绑定契约。 */
static iolink_app_t* const no_instance_cell = NULL;

/** @brief V1.1.5 交织格式：CHKPDU 是全部八位组（校验位清零）的 XOR。 */
static uint8_t chkpdu(const uint8_t* octets, size_t len)
{
    uint8_t c = 0U;
    for (size_t i = 0U; i < len; i++) {
        c = (uint8_t) (c ^ octets[i]);
    }
    return c;
}

static int collect_response(iolink_isdu_ctx_t* ctx, uint8_t* out, size_t capacity)
{
    int n = 0;
    uint8_t byte = 0U;

    while ((n < (int) capacity) && (iolink_isdu_get_response_byte(ctx, &byte) == 1)) {
        out[n++] = byte;
    }
    return n;
}

static int read_object(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t subindex, uint8_t* out,
                       size_t capacity)
{
    uint8_t request[6];
    size_t n = 0U;

    if (index > 0xFFU) {
        request[n++] = 0xB5U;
        request[n++] = (uint8_t) (index >> 8U);
        request[n++] = (uint8_t) (index & 0xFFU);
        request[n++] = subindex;
    }
    else if (subindex != 0U) {
        request[n++] = 0xA4U;
        request[n++] = (uint8_t) index;
        request[n++] = subindex;
    }
    else {
        request[n++] = 0x93U;
        request[n++] = (uint8_t) index;
    }

    request[n] = 0U;
    request[n] = chkpdu(request, n + 1U);
    n++;

    iolink_isdu_od_write(ctx, IOLINK_FLOWCTRL_START, request, (uint8_t) n);
    iolink_isdu_process(ctx);
    return collect_response(ctx, out, capacity);
}

/** @brief 写 1 字节数据到 8 位索引（无子索引）。 */
#if !IOLINK_FEATURE_SYSTEM_COMMAND
static int write_object_u8(iolink_isdu_ctx_t* ctx, uint16_t index, uint8_t value, uint8_t* out,
                           size_t capacity)
{
    uint8_t request[4];

    request[0] = 0x14U; /* I-Service，共 4 个八位组 */
    request[1] = (uint8_t) index;
    request[2] = value;
    request[3] = 0U;
    request[3] = chkpdu(request, sizeof(request));

    iolink_isdu_od_write(ctx, IOLINK_FLOWCTRL_START, request, (uint8_t) sizeof(request));
    iolink_isdu_process(ctx);
    return collect_response(ctx, out, capacity);
}
#endif

static void test_untrimmed_object_still_readable(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    uint8_t out[8] = {0};

    assert_int_equal(iolink_isdu_init(&ctx, &no_instance_cell), 0);
    assert_int_equal(read_object(&ctx, IOLINK_IDX_DEVICE_STATUS, 0U, out, sizeof(out)), 1);
}

#if !IOLINK_FEATURE_SYSTEM_COMMAND
/* --- 0 档：所有 SystemCommand 都回 FUNC_NOTAVAIL 且无副作用 -------------- */

static void test_system_commands_unavailable(void** state)
{
    (void) state;
    /* 构建位随开关一起消失：能力表不再置位 IOLINK_CAP_SYSTEM_COMMAND。 */
    assert_false(
        iolink_caps_has(iolink_caps_resolve(NULL, NULL, NULL, NULL), IOLINK_CAP_SYSTEM_COMMAND));
    /* 0x01-0x06 数据存储命令、0x80-0x83 复位命令、0x84/0x9F 保留值。 */
    static const uint8_t commands[] = {
        IOLINK_CMD_PARAM_DOWNLOAD_START,
        IOLINK_CMD_PARAM_DOWNLOAD_END,
        IOLINK_CMD_PARAM_UPLOAD_START,
        IOLINK_CMD_PARAM_UPLOAD_END,
        IOLINK_CMD_PARAM_DOWNLOAD_STORE,
        IOLINK_CMD_PARAM_BREAK,
        IOLINK_CMD_DEVICE_RESET,
        IOLINK_CMD_APPLICATION_RESET,
        IOLINK_CMD_RESTORE_FACTORY_SETTINGS,
        IOLINK_CMD_BACK_TO_BOX,
        0x84U,
        0x9FU,
    };

    for (size_t i = 0U; i < (sizeof(commands) / sizeof(commands[0])); i++) {
        iolink_isdu_ctx_t ctx;
        uint8_t out[8] = {0};

        assert_int_equal(iolink_isdu_init(&ctx, &no_instance_cell), 0);
        assert_int_equal(
            write_object_u8(&ctx, IOLINK_IDX_SYSTEM_COMMAND, commands[i], out, sizeof(out)), 2);
        assert_int_equal(out[0], 0x80U);
        assert_int_equal(out[1], IOLINK_ISDU_ERROR_FUNCTION_NOT_AVAIL);
        /* 命令体与它登记的待处理动作都不在镜像里：ISDU 上下文中没有
         * reset/app_reset/factory_reset/back_to_box 任何一个标志可读。 */
    }
}
#endif

#if !IOLINK_FEATURE_ACCESS_LOCKS
/* --- 0 档：DeviceAccessLocks 完全不可访问 -------------------------------- */

static void test_device_access_locks_unavailable(void** state)
{
    (void) state;
    iolink_isdu_ctx_t ctx;
    uint8_t out[8] = {0};

    assert_int_equal(iolink_isdu_init(&ctx, &no_instance_cell), 0);
    /* 表项不在镜像里：读落到 IDX_NOT_AVAIL，而不是回答"0 个锁"。 */
    assert_int_equal(read_object(&ctx, IOLINK_IDX_DEVICE_ACCESS_LOCKS, 0U, out, sizeof(out)), 2);
    assert_int_equal(out[0], 0x80U);
    assert_int_equal(out[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
}
#endif

#if !IOLINK_FEATURE_ERROR_COUNT
/* --- 0 档：ErrorCount 与厂商错误统计都不可访问 --------------------------- */

static void test_error_counters_unavailable(void** state)
{
    (void) state;
    static const uint16_t indexes[] = {IOLINK_IDX_ERROR_COUNT, IOLINK_IDX_ERROR_STATS};

    for (size_t i = 0U; i < (sizeof(indexes) / sizeof(indexes[0])); i++) {
        iolink_isdu_ctx_t ctx;
        uint8_t out[8] = {0};

        assert_int_equal(iolink_isdu_init(&ctx, &no_instance_cell), 0);
        assert_int_equal(read_object(&ctx, indexes[i], 0U, out, sizeof(out)), 2);
        assert_int_equal(out[0], 0x80U);
        assert_int_equal(out[1], IOLINK_ISDU_ERROR_IDX_NOT_AVAIL);
    }
}
#endif

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_untrimmed_object_still_readable),
#if !IOLINK_FEATURE_SYSTEM_COMMAND
        cmocka_unit_test(test_system_commands_unavailable),
#endif
#if !IOLINK_FEATURE_ACCESS_LOCKS
        cmocka_unit_test(test_device_access_locks_unavailable),
#endif
#if !IOLINK_FEATURE_ERROR_COUNT
        cmocka_unit_test(test_error_counters_unavailable),
#endif
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
