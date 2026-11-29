/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "reference_device.h"
#include <string.h>

/* `IOLINK_FEATURE_ACCESS_LOCKS=0` 删除索引 0x000C，本构建没有任何锁位可查：
 * 三个标签项退回普通可写，而不是声明一个主站永远解不开的锁。 */
#if IOLINK_FEATURE_ACCESS_LOCKS
#define APP_TAG_ACCESS IOLINK_OD_ACCESS_RW_LOCKED
#else
#define APP_TAG_ACCESS IOLINK_OD_ACCESS_RW
#endif

static const iolink_device_info_t identity = {
    .vendor_name = "iolinki example",
    .vendor_text = "Experimental identity; replace before shipping",
    .product_name = "Counter button LED",
    .product_id = "reference-device",
    .product_text = "Three input bytes and one output byte",
    .serial_number = "EXAMPLE-001",
    .hardware_revision = "simulation",
    .firmware_revision = "1",
    .vendor_id = 1234,
    .device_id = 5678,
    .min_cycle_time = 10,
    .revision_id = IOLINK_REVISION_ID_1_1,
};

/* 应用实例由调用方显式给出。NULL 是声明允许的"无实例"值：本设备没有需要
 * 实例的回调，因此原样存进 trait（`app->self` 为 NULL 时库按自身契约处理）。
 * 只有需要把自己的状态挂在实例上的板级适配器（例如从 self 找回驱动成员）
 * 才必须传非 NULL，不能在这里替它兜底成 app 地址。 */
int reference_device_init(reference_device_t* app, iolink_app_t* app_self,
                          const iolink_phy_api_t* phy, iolink_device_time_us_fn time_us)
{
    if ((app == NULL) || (phy == NULL) || (time_us == NULL)) {
        return -1;
    }
    memset(app, 0, sizeof(*app));
    app->config.phy = phy;
    app->app_trait.self = app_self;
    app->app_trait.time_us = time_us;
    app->config.app = &app->app_trait;
    app->config.device_info = &identity;
    /* 三个标签是应用数据：以 STORAGE 表项提供，默认应用标签 "DefaultTag"。 */
    static const char default_tag[] = "DefaultTag";
    (void) memcpy(app->tags[0], default_tag, sizeof(default_tag) - 1U);
    app->tag_len[0] = (uint8_t) (sizeof(default_tag) - 1U);
    app->od_entries[0] = (iolink_od_entry_t) IOLINK_OD_STORAGE_BYTES(
        IOLINK_IDX_APPLICATION_TAG, app->tags[0], sizeof(app->tags[0]), &app->tag_len[0],
        APP_TAG_ACCESS, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 32U, "ApplicationSpecificTag",
        NULL, NULL);
    app->od_entries[1] = (iolink_od_entry_t) IOLINK_OD_STORAGE_BYTES(
        IOLINK_IDX_FUNCTION_TAG, app->tags[1], sizeof(app->tags[1]), &app->tag_len[1],
        APP_TAG_ACCESS, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 32U, "FunctionTag", NULL,
        NULL);
    app->od_entries[2] = (iolink_od_entry_t) IOLINK_OD_STORAGE_BYTES(
        IOLINK_IDX_LOCATION_TAG, app->tags[2], sizeof(app->tags[2]), &app->tag_len[2],
        APP_TAG_ACCESS, IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_DS, 32U, "LocationTag", NULL,
        NULL);
    app->od.entries = app->od_entries;
    app->od.count = 3U;
    app->config.od = &app->od;
    app->stack.m_seq_type = IOLINK_M_SEQ_TYPE_2_V;
    app->stack.od_width = 2U;
    app->stack.pd_in_len = sizeof(app->input);
    app->stack.pd_out_len = 1;
    app->stack.min_cycle_time = 10;
    app->config.stack = &app->stack;
    return iolink_device_init(&app->device, &app->config);
}

int reference_device_tick(reference_device_t* app, bool button)
{
    if (app == NULL) {
        return -1;
    }
    /* 16 位计数器按设计回绕（65535 -> 0），因此写回时显式收窄：
     * 隐式转换会被 `-fsanitize=implicit-conversion` 判为丢值。 */
    app->counter = (uint16_t) (app->counter + 1U);
    app->input[0] = (uint8_t) (app->counter >> 8);
    app->input[1] = (uint8_t) app->counter;
    app->input[2] = button ? 1U : 0U;
    if (button && !app->button) {
#if IOLINK_FEATURE_EVENTS
        iolink_event_trigger(iolink_device_get_events_ctx(&app->device), 0x8CA0,
                             IOLINK_EVENT_TYPE_NOTIFICATION);
#endif
    }
    app->button = button;
    uint8_t output = 0;
    if (iolink_device_pd_output_read(&app->device, &output, 1) == 1) {
        app->led = (output & 1U) != 0U;
    }
    return iolink_device_pd_input_update(&app->device, app->input, sizeof(app->input), true);
}
