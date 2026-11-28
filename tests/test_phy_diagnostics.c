/*
 * Copyright (C) 2026 Andrii Shylenko
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of iolinki.
 * See LICENSE for details.
 */

/**
 * @file test_phy_diagnostics.c
 * @brief Unit tests for the PHY fault bitmask (get_faults) diagnostics.
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdint.h>
#include <stdbool.h>

#include "dll_access.h"
#include "iolinki/phy.h"
#include "iolinki/events.h"
#include "iolinki/internal/wiring.h"

static uint64_t fault_time_us(iolink_app_t* IOLINK_NULLABLE self);

static iolink_app_t* const s_no_instance_cell = NULL;

static const iolink_clock_t s_diag_clock = {.time_us = fault_time_us,
                                            .self_ref = &s_no_instance_cell};

static uint8_t mock_faults;

static int mock_init(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return 0;
}

static void mock_set_mode(iolink_app_t* IOLINK_NULLABLE self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static uint8_t mock_get_faults(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return mock_faults;
}

static const iolink_phy_api_t mock_phy_faults = {
    .init = mock_init,
    .set_mode = mock_set_mode,
    .detect_wakeup = NULL,
    .get_faults = mock_get_faults,
};

/* PHY without a fault source: diagnostics stay silent. */
static const iolink_phy_api_t mock_phy_no_faults = {
    .init = mock_init,
    .set_mode = mock_set_mode,
    .detect_wakeup = NULL,
    .get_faults = NULL,
};

static void reset_fault_mock(void)
{
    mock_faults = 0U;
}

static void test_no_faults_hook_is_silent(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_dll_stats_t stats;

    reset_fault_mock();
    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_no_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    iolink_dll_process(&ctx.main);

    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 0);
    assert_int_equal(stats.overtemp_faults, 0);
    assert_int_equal(stats.short_circuits, 0);
    assert_false(iolink_events_pending(test_events_ctx_const(test_dll_main_const(&ctx))));
}

/* The fault bitmask reports edges only: one count/event per 0->1 transition,
 * no repeats while the fault stays asserted, and a fall clears the event. */
static void test_get_faults_edges_only(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_dll_stats_t stats;
    reset_fault_mock();
    mock_faults = IOLINK_PHY_FAULT_UNDERVOLTAGE;

    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 1);

    iolink_event_t ev;
    assert_true(iolink_events_pop(test_events_ctx(test_dll_main(&ctx)), &ev));
    assert_int_equal(ev.code, 0x5111U);
    assert_int_equal(ev.type, IOLINK_EVENT_TYPE_WARNING);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);

    /* Steady fault: no repeated count. */
    iolink_dll_process(&ctx.main);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 1);

    /* Fall: the pending condition is cleared (disappears is deferred to the
     * event engine, which needs the 50 ms window). */
    mock_faults = 0U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 0U);

    /* A new rise counts again. */
    mock_faults = IOLINK_PHY_FAULT_UNDERVOLTAGE;
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 2);
}

static void test_get_faults_overtemp_and_short(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_dll_stats_t stats;
    reset_fault_mock();
    mock_faults = (uint8_t) (IOLINK_PHY_FAULT_OVERTEMP | IOLINK_PHY_FAULT_SHORT_CIRCUIT);

    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.overtemp_faults, 1);
    assert_int_equal(stats.short_circuits, 1);
    assert_int_equal(stats.voltage_faults, 0);

    /* Both errors are queued; the order within one severity is not asserted. */
    const uint16_t expected[2] = {IOLINK_EVENTCODE_TEMPERATURE_OVERLOAD,
                                  IOLINK_EVENTCODE_SHORT_CIRCUIT};
    bool seen[2] = {false, false};
    for (int i = 0; i < 2; i++) {
        iolink_event_t ev;
        assert_true(iolink_events_pop(test_events_ctx(test_dll_main(&ctx)), &ev));
        assert_int_equal(ev.type, IOLINK_EVENT_TYPE_ERROR);
        for (int k = 0; k < 2; k++) {
            if (ev.code == expected[k]) {
                seen[k] = true;
            }
        }
    }
    assert_true(seen[0]);
    assert_true(seen[1]);
    assert_false(iolink_events_pending(test_events_ctx(test_dll_main(&ctx))));

    /* Partial fall: only the over-temp condition clears. Check the per-code
     * present flag, so clearing the wrong event cannot pass. */
    mock_faults = IOLINK_PHY_FAULT_SHORT_CIRCUIT;
    iolink_dll_process(&ctx.main);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);
    bool overtemp_present = false;
    bool short_present = false;
    const iolink_events_ctx_t* const events = test_events_ctx_const(test_dll_main_const(&ctx));
    for (uint8_t i = 0U; i < IOLINK_EVENT_PENDING_MAX; i++) {
        if (!events->pending[i].active) {
            continue;
        }
        if (events->pending[i].code == IOLINK_EVENTCODE_TEMPERATURE_OVERLOAD) {
            overtemp_present = events->pending[i].present;
        }
        if (events->pending[i].code == IOLINK_EVENTCODE_SHORT_CIRCUIT) {
            short_present = events->pending[i].present;
        }
    }
    assert_false(overtemp_present);
    assert_true(short_present);

    /* Full fall clears the remaining condition. */
    mock_faults = 0U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 0U);
}

static uint32_t g_fault_ms;

static uint64_t fault_time_us(iolink_app_t* IOLINK_NULLABLE self)
{
    (void) self;
    return (uint64_t) g_fault_ms * 1000U;
}

/* Clear -> disappears end to end: the falling edge must clear the mapped code,
 * and the event engine must emit its disappearance once the 50 ms window has
 * elapsed. A wrong mapping would clear a different code and leave this one
 * pending forever. */
static void test_get_faults_clear_emits_disappears(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_event_t ev;
    reset_fault_mock();
    g_fault_ms = 0U;
    mock_faults = IOLINK_PHY_FAULT_OVERTEMP;

    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    test_events_ctx(test_dll_main(&ctx))->clock = test_clock_const(test_dll_main_const(&ctx));
    iolink_dll_process(&ctx.main);

    assert_true(iolink_events_pop(test_events_ctx(test_dll_main(&ctx)), &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_TEMPERATURE_OVERLOAD);
    assert_int_equal(ev.mode, IOLINK_EVENT_MODE_APPEARS);

    /* The fall is reported immediately, but the disappearance must respect the
     * 50 ms minimum window: nothing is queued at 10 ms. */
    g_fault_ms = 10U;
    mock_faults = 0U;
    iolink_dll_process(&ctx.main);
    iolink_events_process(test_events_ctx(test_dll_main(&ctx)));
    assert_false(iolink_events_pending(test_events_ctx(test_dll_main(&ctx))));

    g_fault_ms = IOLINK_EVENT_MIN_APPEAR_MS;
    iolink_events_process(test_events_ctx(test_dll_main(&ctx)));

    assert_true(iolink_events_pop(test_events_ctx(test_dll_main(&ctx)), &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_TEMPERATURE_OVERLOAD);
    assert_int_equal(ev.mode, IOLINK_EVENT_MODE_DISAPPEARS);
}

static void test_get_faults_overvoltage(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_dll_stats_t stats;
    reset_fault_mock();
    mock_faults = IOLINK_PHY_FAULT_OVERVOLTAGE;

    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 1);

    iolink_event_t ev;
    assert_true(iolink_events_pop(test_events_ctx(test_dll_main(&ctx)), &ev));
    assert_int_equal(ev.code, IOLINK_EVENTCODE_SUPPLY_VOLTAGE_OVERRUN);
    assert_int_equal(ev.type, IOLINK_EVENT_TYPE_WARNING);

    /* The falling edge clears the overvoltage condition. */
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);
    mock_faults = 0U;
    iolink_dll_process(&ctx.main);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 0U);
}

/* A diagnostic reset drops the condition tracking; a fault that is still
 * present must be reported again in the new session (otherwise the master sees
 * a cleared DeviceStatus while the hardware is still faulted). */
static void test_get_faults_rearmed_after_reset(void** state)
{
    (void) state;
    iolink_dll_ctx_t ctx;
    iolink_dll_stats_t stats;
    reset_fault_mock();
    mock_faults = IOLINK_PHY_FAULT_UNDERVOLTAGE;

    assert_int_equal(iolink_dll_init(&ctx.main, &ctx.isr, &mock_phy_faults, &s_diag_clock),
                     IOLINK_DLL_INIT_OK);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 1);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);

    iolink_dll_reset_diagnostics(&ctx.main);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 0U);

    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 2);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);

    /* STARTUP 路径同样清空条件表（ISR 中的 iolink_events_reset）；下一轮
     * 采样必须对仍存在的电平重新产生上升沿，因此这里再复位一次。 */
    iolink_dll_reset_diagnostics(&ctx.main);
    iolink_dll_process(&ctx.main);
    iolink_dll_get_stats(&ctx.main, &stats);
    assert_int_equal(stats.voltage_faults, 3);
    assert_int_equal(test_events_ctx_const(test_dll_main_const(&ctx))->pending_count, 1U);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_no_faults_hook_is_silent),
        cmocka_unit_test(test_get_faults_edges_only),
        cmocka_unit_test(test_get_faults_overtemp_and_short),
        cmocka_unit_test(test_get_faults_clear_emits_disappears),
        cmocka_unit_test(test_get_faults_overvoltage),
        cmocka_unit_test(test_get_faults_rearmed_after_reset),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
