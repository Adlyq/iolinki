/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "conformance_device.h"

#include <string.h>

#include "iolinki/protocol.h"
#include <time.h>

static void conformance_parameter_defaults(conformance_device_t* app)
{
    (void) memset(app->config1, 0x49, sizeof(app->config1));
    app->config1_len = sizeof(app->config1);
    app->config2 = 0U;
    for (size_t i = 0U; i < sizeof(app->config3); i++) {
        app->config3[i] = (uint8_t) (0x30U + (i & 0x07U));
    }
    app->config3_len = sizeof(app->config3);
    for (size_t i = 0U; i < CONFORMANCE_CONFIG4_COUNT; i++) {
        (void) memset(app->config4[i], (int) (0x40U + i), sizeof(app->config4[i]));
        app->config4_len[i] = sizeof(app->config4[i]);
    }
}

static void conformance_defaults(conformance_device_t* app)
{
    conformance_parameter_defaults(app);
    for (size_t i = 0U; i < sizeof(app->tags) / sizeof(app->tags[0]); i++) {
        (void) memset(app->tags[i], 0, sizeof(app->tags[i]));
        app->tag_len[i] = 0U;
    }
}

static void conformance_capture_defaults(conformance_device_t* app)
{
    (void) memcpy(app->default_config1, app->config1, sizeof(app->default_config1));
    app->default_config2 = app->config2;
    (void) memcpy(app->default_config3, app->config3, sizeof(app->default_config3));
    for (size_t i = 0U; i < CONFORMANCE_CONFIG4_COUNT; i++) {
        (void) memcpy(app->default_config4[i], app->config4[i], sizeof(app->default_config4[i]));
    }
}

bool conformance_device_is_default_state(const conformance_device_t* app)
{
    if (app == NULL) {
        return false;
    }
    if ((app->config1_len != sizeof(app->default_config1)) ||
        (app->config2 != app->default_config2) ||
        (app->config3_len != sizeof(app->default_config3))) {
        return false;
    }
    if (memcmp(app->config1, app->default_config1, sizeof(app->default_config1)) != 0) {
        return false;
    }
    if (memcmp(app->config3, app->default_config3, sizeof(app->default_config3)) != 0) {
        return false;
    }
    for (size_t i = 0U; i < CONFORMANCE_CONFIG4_COUNT; i++) {
        if ((app->config4_len[i] != sizeof(app->default_config4[i])) ||
            (memcmp(app->config4[i], app->default_config4[i], sizeof(app->default_config4[i])) !=
             0)) {
            return false;
        }
    }
    return true;
}

static void conformance_observe_reset(conformance_device_t* app, conformance_reset_reason_t reason)
{
    if (app == NULL) {
        return;
    }
    app->reset_observation.valid = true;
    app->reset_observation.last_reset_reason = reason;
    switch (reason) {
        case CONFORMANCE_RESET_DEVICE:
            app->reset_observation.device_reset_count++;
            break;
        case CONFORMANCE_RESET_APPLICATION:
            app->reset_observation.application_reset_count++;
            break;
        case CONFORMANCE_RESET_FACTORY:
            app->reset_observation.factory_reset_count++;
            break;
        case CONFORMANCE_RESET_BACK_TO_BOX:
            app->reset_observation.back_to_box_count++;
            break;
        case CONFORMANCE_RESET_POWER_ON:
        default:
            break;
    }
}

static void conformance_reset_handler(iolink_app_t* IOLINK_NULLABLE self, iolink_reset_type_t type)
{
    conformance_device_t* app = (conformance_device_t*) self;
    if (app == NULL) {
        return;
    }
    switch (type) {
        case IOLINK_RESET_APPLICATION:
            /* An application reset restores the application parameter defaults.
             * Identification data and the writable tags are not touched. */
            conformance_parameter_defaults(app);
            conformance_observe_reset(app, CONFORMANCE_RESET_APPLICATION);
            break;
        case IOLINK_RESET_FACTORY:
            /* Factory settings restore the parameters and clear the tags. */
            conformance_defaults(app);
            conformance_observe_reset(app, CONFORMANCE_RESET_FACTORY);
            app->reset_observation.factory_reset_notified = true;
            break;
        case IOLINK_RESET_BACK_TO_BOX:
            /* Delivery values equal the factory defaults for this example. */
            conformance_defaults(app);
            conformance_observe_reset(app, CONFORMANCE_RESET_BACK_TO_BOX);
            app->reset_observation.back_to_box_notified = true;
            break;
        case IOLINK_RESET_DEVICE:
        default:
            /* A device reset restarts communication but preserves parameters. */
            conformance_observe_reset(app, CONFORMANCE_RESET_DEVICE);
            break;
    }
}

static uint64_t conformance_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return ((uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) ts.tv_nsec / 1000ULL);
}

int conformance_device_init(conformance_device_t* app, const conformance_profile_t* profile,
                            const iolink_phy_api_t* phy, const char* nvm_path)
{
    if ((app == NULL) || (profile == NULL) || (phy == NULL)) {
        return -1;
    }
    (void) nvm_path;
    (void) memset(app, 0, sizeof(*app));
    app->profile = profile;
    app->pd_valid = true;
    app->reset_observation.valid = true;
    app->reset_observation.startup_count = 1U;
    app->reset_observation.last_reset_reason = CONFORMANCE_RESET_POWER_ON;
    conformance_defaults(app);
    conformance_capture_defaults(app);

    app->config.phy = phy;
    app->app_trait.self = (iolink_app_t * IOLINK_NULLABLE) app;
    app->app_trait.time_us = conformance_time_us;
    app->app_trait.on_reset = conformance_reset_handler;
    app->config.app = &app->app_trait;
    app->config.stack = &profile->stack;
    app->config.device_info = profile->identity;
    conformance_od_init(&app->od);
    app->config.od = &app->od;

    const int rc = iolink_device_init(&app->device, &app->config);
    if (rc != 0) {
        return rc;
    }

    return 0;
}

int conformance_device_power_cycle(conformance_device_t* app, const iolink_phy_api_t* phy,
                                   const char* nvm_path)
{
    if (app == NULL) {
        return -1;
    }
    const conformance_profile_t* profile = app->profile;
    const conformance_reset_observation_t observation = app->reset_observation;
    const uint32_t local_change_count = app->local_change_count;

    conformance_device_close(app);
    const int rc = conformance_device_init(app, profile, phy, nvm_path);
    if (rc == 0) {
        app->reset_observation = observation;
        app->reset_observation.valid = true;
        app->reset_observation.startup_count++;
        app->reset_observation.last_reset_reason = CONFORMANCE_RESET_POWER_ON;
        app->reset_observation.factory_reset_notified = false;
        app->reset_observation.back_to_box_notified = false;
        app->local_change_count = local_change_count;
    }
    return rc;
}

void conformance_device_close(const conformance_device_t* app)
{
    /* No resources are owned by the example; kept for the power-cycle symmetry. */
    (void) app;
}

int conformance_device_tick(conformance_device_t* app, bool button)
{
    if (app == NULL) {
        return -1;
    }
    app->counter++;
    app->input[0] = button ? 1U : 0U;
    app->input[1] = (uint8_t) (app->counter >> 8);
    app->input[2] = (uint8_t) app->counter;
    if (button && !app->button) {
#if IOLINK_FEATURE_EVENTS
        iolink_event_trigger(iolink_device_get_events_ctx(&app->device), 0x8CA0U,
                             IOLINK_EVENT_TYPE_NOTIFICATION);
#endif
    }
    app->button = button;

    if (app->profile->has_pd_in) {
        const size_t len = app->profile->stack.pd_in_len;
        if (iolink_device_pd_input_update(&app->device, app->input, len, app->pd_valid) != 0) {
            return -1;
        }
    }
    if (app->profile->has_pd_out) {
        const size_t len = app->profile->stack.pd_out_len;
        if (iolink_device_pd_output_read(&app->device, app->output, len) >= 0) {
            /* Application consumes output[0] as the LED state. */
        }
    }
    return 0;
}

void conformance_device_process(conformance_device_t* app)
{
    if (app == NULL) {
        return;
    }
    iolink_device_process_isr(&app->device);
    while (app->device.dll.main.shared.b_isr_tx_active != 0U) {
        iolink_device_process_isr(&app->device);
    }
    /* 主机 PTY 集成测试由外部 CLI 驱动节奏，这里不根据返回值改变等待：
     * 显式忽略它，而不是把它当成"无活可做"。 */
    (void) iolink_device_process(&app->device);
    while (app->device.dll.main.shared.b_isr_tx_active != 0U) {
        iolink_device_process_isr(&app->device);
    }
}

int conformance_device_inject_event(conformance_device_t* app, uint16_t code,
                                    iolink_event_type_t type)
{
    if (app == NULL) {
        return -1;
    }
#if IOLINK_FEATURE_EVENTS
    iolink_event_trigger(iolink_device_get_events_ctx(&app->device), code, type);
    return 0;
#else
    (void) code;
    (void) type;
    return -1;
#endif
}

int conformance_device_clear_event(conformance_device_t* app, uint16_t code)
{
    if (app == NULL) {
        return -1;
    }
#if IOLINK_FEATURE_EVENTS
    iolink_event_clear(iolink_device_get_events_ctx(&app->device), code);
    return 0;
#else
    (void) code;
    return -1;
#endif
}

void conformance_device_set_pd_valid(conformance_device_t* app, bool valid)
{
    if (app != NULL) {
        app->pd_valid = valid;
    }
}

/* In builds without Data Storage the parameter is only NULL-checked, which is
   why cppcheck suggests const; the Data Storage build mutates it. */
// cppcheck-suppress constParameter
int conformance_device_local_change(conformance_device_t* app)
{
    if (app == NULL) {
        return -1;
    }
#if IOLINK_FEATURE_DATA_STORAGE
    iolink_ds_ctx_t* ds = iolink_device_get_ds_ctx(&app->device);
    if (ds == NULL) {
        return -1;
    }
    /* Emulate a local teach-in/panel edit: change an application parameter,
     * then report the local parameter set change to the DS engine. */
    app->config2 = (uint16_t) (app->config2 + 1U);
    app->local_change_count++;
    iolink_ds_request_upload(ds);
    return 0;
#else
    return -1;
#endif
}

void conformance_device_note_factory_reset(conformance_device_t* app)
{
    if (app == NULL) {
        return;
    }
    conformance_defaults(app);
    /* The library already reports 0x82 through on_reset. The host-side hook
     * only supplies the observation when that path did not run; a real
     * notification is consumed once so a later CLI call still counts. */
    if (app->reset_observation.factory_reset_notified) {
        app->reset_observation.factory_reset_notified = false;
    }
    else {
        conformance_observe_reset(app, CONFORMANCE_RESET_FACTORY);
    }
}

void conformance_device_note_back_to_box(conformance_device_t* app)
{
    if (app == NULL) {
        return;
    }
    conformance_defaults(app);
    if (app->reset_observation.back_to_box_notified) {
        app->reset_observation.back_to_box_notified = false;
    }
    else {
        conformance_observe_reset(app, CONFORMANCE_RESET_BACK_TO_BOX);
    }
}

const conformance_reset_observation_t* conformance_device_reset_observation(
    const conformance_device_t* app)
{
    return (app != NULL) ? &app->reset_observation : NULL;
}

int conformance_device_read_param(conformance_device_t* app, uint16_t index, uint8_t subindex,
                                  uint8_t* output, size_t* output_length)
{
    if ((app == NULL) || (output_length == NULL)) {
        return -1;
    }
    if (output == NULL) {
        return IOLINK_ISDU_ERROR_IDX_NOT_AVAIL;
    }
    const iolink_od_entry_t* entry = iolink_od_find(&app->od, index, subindex);
    if (entry == NULL) {
        return IOLINK_ISDU_ERROR_IDX_NOT_AVAIL;
    }
    iolink_od_ctx_t od;
    if (iolink_device_get_od_ctx(&app->device, &od) != 0) {
        return IOLINK_ISDU_ERROR_IDX_NOT_AVAIL;
    }
    const iolink_result_t result =
        iolink_od_read_value(&od, entry, subindex, output, *output_length);
    if (!iolink_result_succeeded(result)) {
        return (result.code > 0) ? (int) result.code : -1;
    }
    *output_length = result.len;
    return 0;
}

int conformance_device_write_param(conformance_device_t* app, uint16_t index, uint8_t subindex,
                                   const uint8_t* input, size_t length)
{
    if (app == NULL) {
        return -1;
    }
    const iolink_od_entry_t* entry = iolink_od_find(&app->od, index, subindex);
    if (entry == NULL) {
        return IOLINK_ISDU_ERROR_IDX_NOT_AVAIL;
    }
    iolink_od_ctx_t od;
    if (iolink_device_get_od_ctx(&app->device, &od) != 0) {
        return IOLINK_ISDU_ERROR_IDX_NOT_AVAIL;
    }
    const iolink_result_t result = iolink_od_write_value(&od, entry, subindex, input, length);
    if (!iolink_result_succeeded(result)) {
        return (result.code > 0) ? (int) result.code : -1;
    }
    return 0;
}
