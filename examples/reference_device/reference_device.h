/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef REFERENCE_DEVICE_H
#define REFERENCE_DEVICE_H
#include "iolinki/device.h"

/* Config and identity must outlive the stack. Keep the entire app in static
 * storage on embedded targets; each target supplies a real PHY and clock.
 *
 * `reference_device_init()` takes the application instance explicitly rather
 * than inventing one, so a board can make this reference app part of a larger
 * composite object. Boards that need extra state next to the stack declare the
 * composite with `reference_device_t` as its **first member** and prove the
 * layout with `IOLINK_STATIC_ASSERT(offsetof(composite_t, app) == 0U, ...)` at
 * the definition site (see examples/stm32g0_tiol112/main.c). That is a local
 * choice for the example, not a rule for every application: PHY driver state is
 * not required to sit at offset 0 and is reached through typed driver calls.
 *
 * `app_self` may be NULL: it is the declared "no instance" value and is stored
 * as-is in the trait. Only an adapter that maps the instance back to its own
 * state (and therefore needs one) has to pass a non-NULL value. */
typedef struct
{
    iolink_device_ctx_t device;
    iolink_device_config_t config;
    iolink_device_app_t app_trait;
    iolink_stack_config_t stack;
    uint16_t counter;
    uint8_t input[3];
    bool button;
    bool led;
    uint8_t tags[3][32];
    uint8_t tag_len[3];
    iolink_od_entry_t od_entries[3];
    iolink_od_app_t od;
} reference_device_t;

int reference_device_init(reference_device_t* app, iolink_app_t* app_self,
                          const iolink_phy_api_t* phy, iolink_device_time_us_fn time_us);
/* Call once per application sampling tick, independently of the much faster
 * protocol processing loop. Input: big-endian counter + button; output: LED bit 0. */
int reference_device_tick(reference_device_t* app, bool button);
#endif
