/*
 * Per-key lighting for the Eyelash Corne.
 *
 * Two modes:
 * - KEYPRESS: a pressed key flashes white and fades out. The LEDs are wired
 *   in column groups, so the whole column of the key lights up.
 * - SOLID: every key shows one colour (white by default; hue, saturation and
 *   brightness are adjustable).
 *
 * Each half drives its own LED strip (chosen zmk,underglow). The &kl
 * behavior has global locality, so commands apply to both halves. Settings
 * are saved to flash. The LED power rail (EXT_POWER) is only on while
 * something is lit.
 */

#define DT_DRV_COMPAT zmk_behavior_key_lighting

#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <drivers/behavior.h>
#include <drivers/ext_power.h>
#include <zmk/activity.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/position_state_changed.h>

#include <dt-bindings/key_lighting.h>

LOG_MODULE_REGISTER(key_lighting, CONFIG_ZMK_LOG_LEVEL);

#define STRIP_NODE DT_CHOSEN(zmk_underglow)
#define CELLS DT_PROP(STRIP_NODE, chain_length)
#define NONE -1

#define TICK_MS 20
#define FADE_STEP MAX(1, 255 * TICK_MS / CONFIG_KEY_LIGHTING_FADE_MS)
/* Keep the LEDs powered a little after the last fade, so fast typing does
 * not toggle the rail on every key. */
#define POWER_HOLD_MS 1000
/* WS2812s need a moment after power-up before they accept data. */
#define POWER_UP_MS 5

enum kl_mode { KL_MODE_KEYPRESS, KL_MODE_SOLID, KL_MODE_COUNT };

/* ---- Key to LED map ----
 *
 * pos_to_key: keymap position (0-47) -> this half's key index, keymap order:
 *
 *    0  1  2  3  4  5
 *    6  7  8  9 10 11
 *   12 13 14 15 16 17
 *            18 19 20      (left; right thumbs are 18 19 20 from the inside)
 *
 * key_to_cell: key index -> cell in this half's LED chain. Measure it with
 * the calibration build (CONFIG_KEY_LIGHTING_CALIBRATE), where key N lights
 * cell N.
 */

#if defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static const int8_t pos_to_key[] = {
     0,  1,  2,  3,  4,  5, NONE, NONE, NONE, NONE, NONE, NONE, NONE,
     6,  7,  8,  9, 10, 11, NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE,
    12, 13, 14, 15, 16, 17, NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE,
    18, 19, 20, NONE, NONE, NONE,
};
#else
static const int8_t pos_to_key[] = {
    NONE, NONE, NONE, NONE, NONE, NONE, NONE,  0,  1,  2,  3,  4,  5,
    NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE,  6,  7,  8,  9, 10, 11,
    NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE, 12, 13, 14, 15, 16, 17,
    NONE, NONE, NONE, 18, 19, 20,
};
#endif

BUILD_ASSERT(ARRAY_SIZE(pos_to_key) == 48, "Keymap has 48 positions");

#if defined(CONFIG_KEY_LIGHTING_CALIBRATE)
static const uint8_t key_to_cell[] = {
     0,  1,  2,  3,  4,  5,
     6,  7,  8,  9, 10, 11,
    12, 13, 14, 15, 16, 17,
                18, 19, 20,
};
/*
 * Measured: only 6 cells per half drive LEDs, each one a whole column (plus a
 * thumb key), so a press lights the pressed key's column. The left Esc LED
 * never lit on its own; it is grouped with its neighbouring column.
 */
#elif defined(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static const uint8_t key_to_cell[] = {
    10,  4,  5, 11, 17, 20,
    10,  4,  5, 11, 17, 20,
    10,  4,  5, 11, 17, 20,
                11, 17, 20,
};
#else
static const uint8_t key_to_cell[] = {
    18, 12,  6,  0,  1,  7,
    18, 12,  6,  0,  1,  7,
    18, 12,  6,  0,  1,  7,
    18, 12,  6,
};
#endif

BUILD_ASSERT(ARRAY_SIZE(key_to_cell) == 21, "21 keys per half");

/* ---- State ---- */

struct kl_settings {
    bool on;
    uint8_t mode;
    uint16_t hue; /* 0-359 */
    uint8_t sat;  /* 0-100 */
    uint8_t brt;  /* 0-100 */
};

static struct kl_settings cfg = {
    .on = true,
    .mode = KL_MODE_KEYPRESS,
    .hue = 0,
    .sat = 0,
    .brt = CONFIG_KEY_LIGHTING_BRT_START,
};

static const struct device *strip = DEVICE_DT_GET(STRIP_NODE);
static struct led_rgb pixels[CELLS];
static uint8_t level[CELLS]; /* KEYPRESS mode: 255 on press, fades to 0 */
static bool active = true;

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic) && IS_ENABLED(CONFIG_ZMK_EXT_POWER)
static const struct device *ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));

static bool power_is_on(void) { return device_is_ready(ext_power) && ext_power_get(ext_power) > 0; }

static void power_set(bool on) {
    if (device_is_ready(ext_power) && power_is_on() != on) {
        on ? ext_power_enable(ext_power) : ext_power_disable(ext_power);
    }
}
#else
static bool power_is_on(void) { return true; }
static void power_set(bool on) { ARG_UNUSED(on); }
#endif

/* ---- Rendering ---- */

static struct led_rgb hsb_to_rgb(uint16_t h, uint8_t s, uint8_t b) {
    uint32_t v = b * 255 / 100;
    uint32_t sector = (h / 60) % 6, f = h % 60;
    uint32_t p = v * (100 - s) / 100;
    uint32_t q = v * (100 - s * f / 60) / 100;
    uint32_t t = v * (100 - s * (60 - f) / 60) / 100;

    switch (sector) {
    case 0: return (struct led_rgb){.r = v, .g = t, .b = p};
    case 1: return (struct led_rgb){.r = q, .g = v, .b = p};
    case 2: return (struct led_rgb){.r = p, .g = v, .b = t};
    case 3: return (struct led_rgb){.r = p, .g = q, .b = v};
    case 4: return (struct led_rgb){.r = t, .g = p, .b = v};
    default: return (struct led_rgb){.r = v, .g = p, .b = q};
    }
}

static bool any_lit(void) {
    for (int i = 0; i < CELLS; i++) {
        if (level[i]) {
            return true;
        }
    }
    return false;
}

static bool wants_power(void) {
    if (!cfg.on || !active) {
        return false;
    }
    return cfg.mode == KL_MODE_SOLID || any_lit();
}

static void draw(void) {
    bool lit = cfg.on && active;
    struct led_rgb solid = hsb_to_rgb(cfg.hue, cfg.sat, cfg.brt);
    uint8_t white = cfg.brt * 255 / 100;

    for (int i = 0; i < CELLS; i++) {
        if (!lit) {
            pixels[i] = (struct led_rgb){0};
        } else if (cfg.mode == KL_MODE_SOLID) {
            pixels[i] = solid;
        } else {
            uint8_t v = white * level[i] / 255;
            pixels[i] = (struct led_rgb){.r = v, .g = v, .b = v};
        }
    }
    led_strip_update_rgb(strip, pixels, CELLS);
}

static void power_off_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(power_off_work, power_off_work_cb);

static void render_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(render_work, render_work_cb);

static void power_off_work_cb(struct k_work *work) {
    if (!wants_power()) {
        power_set(false);
    }
}

/* Draws the current frame, powering the strip up first if needed, and keeps
 * ticking while KEYPRESS fades are running. */
static void render_work_cb(struct k_work *work) {
    if (wants_power()) {
        k_work_cancel_delayable(&power_off_work);
        if (!power_is_on()) {
            power_set(true);
            k_work_reschedule(&render_work, K_MSEC(POWER_UP_MS));
            return;
        }
    }

    draw();

    if (!wants_power()) {
        k_work_reschedule(&power_off_work, K_MSEC(cfg.on && active ? POWER_HOLD_MS : 0));
        return;
    }

    if (cfg.mode == KL_MODE_KEYPRESS && any_lit()) {
#if !defined(CONFIG_KEY_LIGHTING_CALIBRATE)
        for (int i = 0; i < CELLS; i++) {
            level[i] = level[i] > FADE_STEP ? level[i] - FADE_STEP : 0;
        }
#endif
        k_work_reschedule(&render_work, K_MSEC(TICK_MS));
    }
}

static void refresh(void) { k_work_reschedule(&render_work, K_NO_WAIT); }

/* ---- Settings ---- */

#if IS_ENABLED(CONFIG_SETTINGS) && !defined(CONFIG_KEY_LIGHTING_CALIBRATE)

static void save_work_cb(struct k_work *work) {
    settings_save_one("key_light/state", &cfg, sizeof(cfg));
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_work_cb);

static void save(void) { k_work_reschedule(&save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE)); }

static int settings_set_cb(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;
    if (settings_name_steq(name, "state", &next) && !next && len == sizeof(cfg)) {
        struct kl_settings loaded;
        if (read_cb(cb_arg, &loaded, sizeof(loaded)) == sizeof(loaded) && loaded.mode < KL_MODE_COUNT) {
            cfg = loaded;
        }
        return 0;
    }
    return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(key_light, "key_light", NULL, settings_set_cb, NULL, NULL);

#else
static void save(void) {}
#endif

/* ---- Commands (&kl) ---- */

static int command(uint32_t cmd) {
    switch (cmd) {
    case KL_TOG: cfg.on = !cfg.on; break;
    case KL_ON: cfg.on = true; break;
    case KL_OFF: cfg.on = false; break;
    case KL_MODE: cfg.mode = (cfg.mode + 1) % KL_MODE_COUNT; break;
    case KL_HUI: cfg.hue = (cfg.hue + CONFIG_KEY_LIGHTING_HUE_STEP) % 360; break;
    case KL_HUD: cfg.hue = (cfg.hue + 360 - CONFIG_KEY_LIGHTING_HUE_STEP) % 360; break;
    case KL_SAI: cfg.sat = MIN(100, cfg.sat + CONFIG_KEY_LIGHTING_SAT_STEP); break;
    case KL_SAD: cfg.sat = MAX(0, (int)cfg.sat - CONFIG_KEY_LIGHTING_SAT_STEP); break;
    case KL_BRI: cfg.brt = MIN(100, cfg.brt + CONFIG_KEY_LIGHTING_BRT_STEP); break;
    case KL_BRD: cfg.brt = MAX(0, (int)cfg.brt - CONFIG_KEY_LIGHTING_BRT_STEP); break;
    default: return -ENOTSUP;
    }
    memset(level, 0, sizeof(level));
    save();
    refresh();
    return 0;
}

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_pressed(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event) {
    return command(binding->param1);
}

static int on_released(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_kl_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
    /* Run on both halves, each drives its own strip. */
    .locality = BEHAVIOR_LOCALITY_GLOBAL,
};

static int behavior_kl_init(const struct device *dev) { return 0; }

BEHAVIOR_DT_INST_DEFINE(0, behavior_kl_init, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_kl_api);

#endif

/* ---- Events ---- */

static int key_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev == NULL || !ev->state || ev->position >= ARRAY_SIZE(pos_to_key)) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    int8_t key = pos_to_key[ev->position];
    if (key == NONE || !cfg.on || cfg.mode != KL_MODE_KEYPRESS) {
        return ZMK_EV_EVENT_BUBBLE;
    }

#if defined(CONFIG_KEY_LIGHTING_CALIBRATE)
    /* Keep only the last pressed cell lit, so its key is easy to spot. */
    memset(level, 0, sizeof(level));
#endif
    level[key_to_cell[key]] = 255;
    refresh();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(key_lighting_keys, key_listener);
ZMK_SUBSCRIPTION(key_lighting_keys, zmk_position_state_changed);

static int activity_listener(const zmk_event_t *eh) {
    active = zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE;
    if (!active) {
        memset(level, 0, sizeof(level));
    }
    refresh();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(key_lighting_activity, activity_listener);
ZMK_SUBSCRIPTION(key_lighting_activity, zmk_activity_state_changed);

/* ---- Init ---- */

static int key_lighting_init(void) {
    if (!device_is_ready(strip)) {
        LOG_ERR("LED strip not ready");
        return -ENODEV;
    }
#if defined(CONFIG_KEY_LIGHTING_CALIBRATE)
    cfg.on = true;
    cfg.mode = KL_MODE_KEYPRESS;
    cfg.brt = 60;
#elif IS_ENABLED(CONFIG_SETTINGS)
    settings_subsys_init();
    settings_load_subtree("key_light");
#endif
    refresh();
    return 0;
}

SYS_INIT(key_lighting_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
