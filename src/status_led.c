/*
 * Copyright (c) 2025 sekigon-gonnoc
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/drivers/led.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zmk/battery.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/workqueue.h>

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
#include <hal/nrf_power.h>
#endif

#if defined(CONFIG_BT)
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#if defined(CONFIG_ZMK_SPLIT) && !defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/bluetooth/peripheral.h>
#endif
#endif
LOG_MODULE_REGISTER(zmk_status_led, CONFIG_ZMK_LOG_LEVEL);

#define DT_DRV_COMPAT zmk_status_led

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

// Timer work is only needed for Bluetooth advertising indications.
#if defined(CONFIG_BT)
static struct k_work_delayable status_led_timer;
#endif

// The status LED is a child of a gpio-leds or pwm-leds node, so it is driven
// through the LED driver API. That way the same code works whether the LED
// is on/off only (gpio-leds) or has real brightness control (pwm-leds).
#define LED_NODE DT_PHANDLE(DT_INST(0, zmk_status_led), led)
static const struct device *const led_dev = DEVICE_DT_GET(DT_PARENT(LED_NODE));
#define LED_INDEX DT_NODE_CHILD_IDX(LED_NODE)

static bool led_state = false;

// Current state tracking
static bool is_showing_battery_level = false; // Flag to track battery level display
static bool suspended = false;                // Track suspended state

#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
// Cosine table with 128 entries, max step 3%. The update rate is fixed
// (BREATH_STEP_MS), and the table is walked faster or slower to fit the
// requested period, so a longer cycle does not mean longer-held steps.
static const uint8_t breath_table[] = {
      0,   0,   0,   1,   1,   1,   2,   3,   4,   5,   6,   7,   8,  10,  11,  13,
     15,  16,  18,  20,  22,  24,  26,  29,  31,  33,  35,  38,  40,  43,  45,  48,
     50,  52,  55,  57,  60,  62,  65,  67,  69,  71,  74,  76,  78,  80,  82,  84,
     85,  87,  89,  90,  92,  93,  94,  95,  96,  97,  98,  99,  99,  99, 100, 100,
    100, 100, 100,  99,  99,  99,  98,  97,  96,  95,  94,  93,  92,  90,  89,  87,
     85,  84,  82,  80,  78,  76,  74,  71,  69,  67,  65,  62,  60,  57,  55,  52,
     50,  48,  45,  43,  40,  38,  35,  33,  31,  29,  26,  24,  22,  20,  18,  16,
     15,  13,  11,  10,   8,   7,   6,   5,   4,   3,   2,   1,   1,   1,   0,   0,
};
#define BREATH_ENTRIES ARRAY_SIZE(breath_table)

// Fixed cadence, independent of the cycle length.
#define BREATH_STEP_MS 25

// Ticks in one cycle. Clamped to at least one so a period shorter than a
// single tick still builds instead of dividing by zero.
#define BREATH_TICKS MAX(1, (CONFIG_ZMK_STATUS_LED_BREATH_PERIOD_MS / BREATH_STEP_MS))

// Number of table entries to advance per tick so the whole table spans the
// configured period. 16.16 fixed point, so long periods step fractionally
// instead of holding a coarse step for several ticks.
#define BREATH_STEP_Q16 ((uint32_t)(((uint64_t)BREATH_ENTRIES << 16) / BREATH_TICKS))

static struct k_work_delayable breath_work;
static uint32_t breath_pos_q16;
static bool breathing = false;
#endif // CONFIG_ZMK_STATUS_LED_BREATHING

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
// External power state, read straight from the nRF POWER peripheral.
static bool usb_powered = false;
static struct k_work_delayable usb_poll_work;
static struct k_work_delayable usb_unplug_work;
#endif

#if defined(CONFIG_BT)
static bool is_advertising = false;
static bool is_connected = false;
#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static bool status_led_initialized = false;
#endif

// Counter variable to track blink state
#if !defined(CONFIG_ZMK_STATUS_LED_BREATHING)
static uint8_t blink_count = 0;
static const uint8_t MAX_BLINKS = 2; // 2 blinks
#endif
#endif

static int status_led_on(void) {
    int ret = -ENODEV;
    if (device_is_ready(led_dev)) {
        ret = led_on(led_dev, LED_INDEX);
        if (ret == 0) {
            led_state = true;
        } else {
            LOG_ERR("Failed to turn on LED: %d", ret);
        }
    } else {
        LOG_ERR("LED device not ready");
    }
    return ret;
}

static int status_led_off(void) {
    int ret = -ENODEV;
    if (device_is_ready(led_dev)) {
        ret = led_off(led_dev, LED_INDEX);
        if (ret == 0) {
            led_state = false;
        } else {
            LOG_ERR("Failed to turn off LED: %d", ret);
        }
    } else {
        LOG_ERR("LED device not ready");
    }
    return ret;
}

#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
// Runs on the low-priority queue, the same one as the unplug handler. Both
// drive the LED and touch led_state, so keeping them on one thread avoids a
// race between the breathing ramp and the "report battery after unplug"
// sequence.
static void breath_work_handler(struct k_work *work) {
    if (!breathing || suspended) {
        return;
    }

    size_t idx = (breath_pos_q16 >> 16) % BREATH_ENTRIES;
    uint8_t level = breath_table[idx];
    int ret = led_set_brightness(led_dev, LED_INDEX, level);
    if (ret == 0) {
        led_state = level > 0;
    }

    breath_pos_q16 = (breath_pos_q16 + BREATH_STEP_Q16) % ((uint32_t)BREATH_ENTRIES << 16);
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &breath_work,
                              K_MSEC(BREATH_STEP_MS));
}

static void breath_start(void) {
    if (breathing) {
        return;
    }

    breathing = true;
    breath_pos_q16 = 0;
    k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &breath_work, K_NO_WAIT);
}

static void breath_stop(void) {
    breathing = false;
    k_work_cancel_delayable(&breath_work);
}
#endif // CONFIG_ZMK_STATUS_LED_BREATHING

static void advertising_breath_work_handler(struct k_work *work);

#if defined(CONFIG_BT)
static void start_advertising_indicator(void) {
    // Don't start advertising indicator while showing battery level
    if (is_showing_battery_level) {
        return;
    }

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    // External power takes over the LED: no advertising blinks while charging.
    if (usb_powered) {
        return;
    }
#endif

    is_advertising = true;
#if !defined(CONFIG_ZMK_STATUS_LED_BREATHING)
    blink_count = 0; // Reset counter
#endif
    k_work_schedule(&status_led_timer, K_NO_WAIT);
}
#endif // CONFIG_BT

/**
 * Run the battery-level indication (1-3 blinks by state of charge).
 *
 * resume_advertising is false when the sequence is triggered by unplugging:
 * the keyboard is then on battery power and the LED must go dark afterwards
 * instead of falling back to the advertising blink.
 */
static void blink_battery_level(bool resume_advertising) {
    int batt_lvl = zmk_battery_state_of_charge();
    uint8_t blinks;

    if (batt_lvl > 70) {
        blinks = 3;
    } else if (batt_lvl > 30) {
        blinks = 2;
    } else {
        blinks = 1;
    }

    is_showing_battery_level = true;

    for (int i = 0; i < blinks; i++) {
        status_led_on();
        k_sleep(K_MSEC(CONFIG_ZMK_STATUS_LED_BATTERY_BLINK_MS));
        status_led_off();
        k_sleep(K_MSEC(CONFIG_ZMK_STATUS_LED_BATTERY_PAUSE_MS));
    }

    is_showing_battery_level = false;

    if (resume_advertising) {
#if defined(CONFIG_BT)
        // Start advertising indicator if needed after battery display is complete
        if (!is_connected && CONFIG_ZMK_STATUS_LED_ADVERTISING) {
            k_sleep(K_MSEC(CONFIG_ZMK_STATUS_LED_ADVERTISING_INTERVAL_MS));
            start_advertising_indicator();
        }
#endif
    }
}

#if defined(CONFIG_BT)
static void stop_advertising_indicator(void) {
    is_advertising = false;
    k_work_cancel_delayable(&status_led_timer);
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
    breath_stop();
#endif
    status_led_off();
}

#if !defined(CONFIG_ZMK_STATUS_LED_BREATHING)
static void status_led_work_handler(struct k_work *work) {
    // Don't run advertising blinks while showing battery level or when suspended
    if (is_showing_battery_level || suspended) {
        return;
    }

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    // While externally powered the LED is held solid by the VBUS poller, so
    // leave the advertising loop parked instead of re-arming it.
    if (usb_powered) {
        return;
    }
#endif

    if (is_advertising && CONFIG_ZMK_STATUS_LED_ADVERTISING) {
        /* A missing BLE connection does not imply advertising while the
         * Bluetooth stack is disabled. Keep polling so the indicator resumes
         * when Bluetooth is enabled again. */
        if (!bt_is_ready()) {
            status_led_off();
            k_work_schedule(&status_led_timer,
                            K_MSEC(CONFIG_ZMK_STATUS_LED_ADVERTISING_INTERVAL_MS));
            return;
        }
        // Check actual connection state and update is_connected if needed
        bool actually_connected = false;
#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
        // For central or non-split keyboards, check profile connection
        actually_connected = zmk_ble_active_profile_is_connected();
#else
        // For peripherals, check connection to central
        actually_connected = zmk_split_bt_peripheral_is_connected();
#endif

        // If we detect connection but our state says we're not connected, update
        // state and stop advertising
        if (actually_connected && !is_connected) {
            LOG_INF("Connection detected in work handler, stopping advertising "
                    "indicator");
            is_connected = true;
            stop_advertising_indicator();
            return;
        }

        if (led_state) {
            // If LED is on, turn it off and set the timing for the next blink
            status_led_off();

            // Increment counter
            blink_count++;

            if (blink_count < MAX_BLINKS) {
                // If we haven't reached the required number of blinks, schedule next
                // blink with short interval
                k_work_schedule(&status_led_timer, K_MSEC(CONFIG_ZMK_STATUS_LED_PAUSE_MS));
            } else {
                // If we've blinked the required number of times, reset counter and set
                // a longer interval
                blink_count = 0;
                k_work_schedule(&status_led_timer,
                                K_MSEC(CONFIG_ZMK_STATUS_LED_ADVERTISING_INTERVAL_MS));
            }
        } else {
            // If LED is off, turn it on
            status_led_on();
            // Set short on duration
            k_work_schedule(&status_led_timer, K_MSEC(CONFIG_ZMK_STATUS_LED_BLINK_MS));
        }
    } else {
        status_led_off();
        blink_count = 0; // Reset counter when not in advertising mode
    }
}
#endif // !CONFIG_ZMK_STATUS_LED_BREATHING

#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
// Advertising indication for boards with brightness control: a continuous
// breathing ramp, while the timer above only polls the connection state.
static void advertising_breath_work_handler(struct k_work *work) {
    if (is_showing_battery_level || suspended) {
        return;
    }

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    if (usb_powered) {
        return;
    }
#endif

    if (!is_advertising || !CONFIG_ZMK_STATUS_LED_ADVERTISING) {
        breath_stop();
        return;
    }

    if (!bt_is_ready()) {
        breath_stop();
        status_led_off();
        k_work_schedule(&status_led_timer,
                        K_MSEC(CONFIG_ZMK_STATUS_LED_ADVERTISING_INTERVAL_MS));
        return;
    }

    bool actually_connected;
#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    actually_connected = zmk_ble_active_profile_is_connected();
#else
    actually_connected = zmk_split_bt_peripheral_is_connected();
#endif

    if (actually_connected && !is_connected) {
        LOG_INF("Connection detected in work handler, stopping advertising indicator");
        is_connected = true;
        stop_advertising_indicator();
        return;
    }

    breath_start();
    k_work_schedule(&status_led_timer, K_MSEC(CONFIG_ZMK_STATUS_LED_ADVERTISING_INTERVAL_MS));
}
#endif // CONFIG_ZMK_STATUS_LED_BREATHING
#endif // CONFIG_BT

static void show_battery_level(void) {
#if defined(CONFIG_ZMK_STATUS_LED_BATTERY_LEVEL) && defined(CONFIG_ZMK_BATTERY_REPORTING)
    blink_battery_level(true);
#endif
}

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
static bool usb_power_present(void) {
    return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
}

// After VBUS disappears the LED is dark. Sample the battery once VDDH has
// fallen back to the cell voltage, report it, then stay off.
//
// Runs on the low-priority queue because the battery indication sleeps.
static void usb_unplug_work_handler(struct k_work *work) {
    if (usb_powered) {
        // Power came back before the settle delay elapsed; nothing to do.
        return;
    }

    LOG_INF("External power removed, reporting battery level");
    blink_battery_level(false);
    status_led_off();
}

static void usb_poll_work_handler(struct k_work *work) {
    bool present = usb_power_present();

    if (present != usb_powered) {
        usb_powered = present;

        if (present) {
            LOG_INF("External power detected, breathing LED");
            k_work_cancel_delayable(&usb_unplug_work);
#if defined(CONFIG_BT)
            k_work_cancel_delayable(&status_led_timer);
            is_advertising = false;
            is_connected = false;
#endif
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
            breath_start();
#else
            status_led_on();
#endif
        } else {
            // Cut the LED immediately so it is obviously off while the
            // battery indication waits for VDDH to settle.
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
            breath_stop();
#endif
            status_led_off();
            k_work_schedule_for_queue(zmk_workqueue_lowprio_work_q(), &usb_unplug_work,
                                      K_MSEC(CONFIG_ZMK_STATUS_LED_USB_SETTLE_MS));
        }
    }

    k_work_schedule(&usb_poll_work, K_MSEC(CONFIG_ZMK_STATUS_LED_USB_POLL_MS));
}
#endif // CONFIG_ZMK_STATUS_LED_USB_POWER

#if defined(CONFIG_BT)
static void show_connected(void) {
#if CONFIG_ZMK_STATUS_LED_CONNECTED
    // Don't interrupt battery level display
    if (is_showing_battery_level) {
        return;
    }

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    // The LED is held solid while charging; do not flash it off.
    if (usb_powered) {
        return;
    }
#endif

    status_led_on();
    k_sleep(K_MSEC(CONFIG_ZMK_STATUS_LED_CONNECTED_MS));
    status_led_off();
#endif
}

static void bt_connected(struct bt_conn *conn, uint8_t err) {
    // if (err) {
    //     return;
    // }

    is_connected = true;
    stop_advertising_indicator();
    show_connected();
}

static void bt_disconnected(struct bt_conn *conn, uint8_t reason) {
    is_connected = false;
    start_advertising_indicator();
}

static struct bt_conn_cb conn_callbacks = {
    .connected = bt_connected,
    .disconnected = bt_disconnected,
};

#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int active_profile_changed_listener(const zmk_event_t *eh) {
    if (as_zmk_ble_active_profile_changed(eh) == NULL || !status_led_initialized) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    is_connected = zmk_ble_active_profile_is_connected();
    if (is_connected) {
        stop_advertising_indicator();
    } else {
        start_advertising_indicator();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(status_led_active_profile, active_profile_changed_listener);
ZMK_SUBSCRIPTION(status_led_active_profile, zmk_ble_active_profile_changed);
#endif
#endif // CONFIG_BT

// Delayed initialization work
static struct k_work_delayable status_led_init_work;

// Function to handle the actual initialization tasks
static void status_led_init_work_handler(struct k_work *work) {
    LOG_INF("Executing delayed status LED initialization");

#if defined(CONFIG_BT)
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
    k_work_init_delayable(&status_led_timer, advertising_breath_work_handler);
#else
    k_work_init_delayable(&status_led_timer, status_led_work_handler);
#endif
#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    status_led_initialized = true;
#endif

    bt_conn_cb_register(&conn_callbacks);
#endif

    // Wait a bit for battery reading to stabilize
    k_sleep(K_MSEC(500));

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    // Sample VBUS once so the very first power-up does not look like an
    // unplug event. If we boot on external power the LED simply stays on.
    usb_powered = usb_power_present();
    k_work_schedule(&usb_poll_work, K_MSEC(CONFIG_ZMK_STATUS_LED_USB_POLL_MS));

    if (usb_powered) {
        LOG_INF("Booting on external power, breathing LED");
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
        breath_start();
#else
        status_led_on();
#endif
        LOG_INF("Status LED initialization completed");
        return;
    }
#endif

    // Show battery level at startup
    show_battery_level();

#if defined(CONFIG_BT)
    // Check connectivity based on keyboard role
#if !defined(CONFIG_ZMK_SPLIT) || defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    // For central or non-split keyboards, check profile connection
    if (zmk_ble_active_profile_is_connected()) {
        is_connected = true;
    } else {
        start_advertising_indicator();
    }
#else
    // For peripherals, check connection to central
    if (zmk_split_bt_peripheral_is_connected()) {
        is_connected = true;
    } else {
        start_advertising_indicator();
    }
#endif
#endif // CONFIG_BT

    LOG_INF("Status LED initialization completed");
}

// Handle activity state change events
static int activity_state_changed_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *event = as_zmk_activity_state_changed(eh);

    switch (event->state) {
    case ZMK_ACTIVITY_SLEEP:
        LOG_INF("Status LED system entering sleep mode");
        suspended = true;
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
        breath_stop();
#endif
        status_led_off();
        break;
    case ZMK_ACTIVITY_ACTIVE:
        LOG_INF("Status LED system resuming from sleep");
        suspended = false;
#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
        // Re-arm whatever indication was interrupted by the sleep.
        bool resume_breath = false;
#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
        resume_breath = resume_breath || usb_powered;
#endif
#if defined(CONFIG_BT)
        resume_breath = resume_breath || is_advertising;
#endif
        if (resume_breath) {
            breath_start();
        }
#endif
        break;
    default:
        break;
    }

    return 0;
}

ZMK_LISTENER(status_led, activity_state_changed_listener);
ZMK_SUBSCRIPTION(status_led, zmk_activity_state_changed);

static int status_led_init(void) {
    LOG_INF("Starting status LED basic initialization");

    // Find the status_led_device node
    if (!DT_NODE_EXISTS(DT_INST(0, zmk_status_led))) {
        LOG_ERR("No status LED device found");
        return -ENODEV;
    }

    // Check if the LED device is ready
    if (!device_is_ready(led_dev)) {
        LOG_ERR("LED device not ready");
        return -ENODEV;
    }

    led_off(led_dev, LED_INDEX);
    LOG_INF("LED device %s ready, index %d", led_dev->name, LED_INDEX);

#if defined(CONFIG_ZMK_STATUS_LED_BREATHING)
    k_work_init_delayable(&breath_work, breath_work_handler);
#endif

#if defined(CONFIG_ZMK_STATUS_LED_USB_POWER)
    k_work_init_delayable(&usb_poll_work, usb_poll_work_handler);
    k_work_init_delayable(&usb_unplug_work, usb_unplug_work_handler);
#endif

    // Initialize and schedule the delayed work
    k_work_init_delayable(&status_led_init_work, status_led_init_work_handler);
    k_work_schedule(&status_led_init_work, K_MSEC(1)); // Delay for 1 ms

    LOG_INF("Status LED basic initialization complete, full initialization "
            "scheduled");
    return 0;
}

// Make sure the initialization priority is high enough to run after LED drivers
SYS_INIT(status_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#endif // DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
