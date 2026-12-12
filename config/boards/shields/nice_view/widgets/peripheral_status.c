/*
 *
 * Copyright (c) 2023 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 */

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/battery.h>
#include <zmk/display.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/split/bluetooth/peripheral.h>
#include <zmk/events/split_peripheral_status_changed.h>
#include <zmk/usb.h>
#include <zmk/ble.h>

#include "peripheral_status.h"

#include <string.h>

LV_IMG_DECLARE(balloon);
LV_IMG_DECLARE(mountain);
LV_IMG_DECLARE(cat);

static sys_slist_t widgets = SYS_SLIST_STATIC_INIT(&widgets);

struct peripheral_status_state {
    bool connected;
};

/*
 * Battery overlay, drawn straight into the cat bitmap so the cat stays visible
 * around it (there is no opaque backing box).
 *
 * The panel is 160x68 and the glass shows that framebuffer rotated 90 deg, so
 * the geometry below is written in GLASS coordinates and mapped back:
 *     glass_x = fb_y            fb_y = glass_x
 *     glass_y = 159 - fb_x      fb_x = 159 - glass_y
 *
 * The layout is the built-in nice!view battery (widgets/util.c draw_battery)
 * scaled to this footprint, plus a charging bolt (see draw_bolt below).
 * Footprint: glass bottom-centre, 30x12 at glass x17 y143.
 */
#define CAT_W 160
#define CAT_H 68
#define CAT_STRIDE (CAT_W / 8)
#define CAT_BYTES (8 + CAT_H * CAT_STRIDE)

#define BAT_X 17
#define BAT_Y 143
#define BAT_W 27 /* body only; the nub adds 3 more */
#define BAT_H 12

static uint8_t cat_live[CAT_BYTES];

static lv_img_dsc_t cat_live_dsc = {
    .header.cf = LV_IMG_CF_INDEXED_1BIT,
    .header.always_zero = 0,
    .header.reserved = 0,
    .header.w = CAT_W,
    .header.h = CAT_H,
    .data_size = CAT_BYTES,
    .data = cat_live,
};

/* palette index 0 = white, index 1 = black -> ink=false paints white */
static void cat_px(int x, int y, bool ink) {
    if (x < 0 || x >= CAT_W || y < 0 || y >= CAT_H) {
        return;
    }
    uint8_t *b = &cat_live[8 + y * CAT_STRIDE + (x >> 3)];
    uint8_t m = 0x80 >> (x & 7);
    if (ink) {
        *b |= m;
    } else {
        *b &= (uint8_t)~m;
    }
}

/* glass-space rect -> framebuffer pixels (see the mapping note above) */
static void glass_rect(int gx, int gy, int w, int h, bool ink) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            cat_px(CAT_W - 1 - (gy + j), gx + i, ink);
        }
    }
}

/*
 * Charging bolt, in glass space: white body with a 1px dark outline so it reads
 * over both the dark level bar and the light interior.
 *
 * Note: the built-in bolt sprite (widgets/bolt.c) is 11x18, taller than this
 * 12px battery. Blitted as-is it overflows and breaks the battery outline, so
 * the same shape is redrawn at a size that fits the interior.
 */
#define BOLT_GW 7
#define BOLT_GH 9
static const uint8_t bolt_glyph[BOLT_GH] = {
    0x06, /* ....##. */
    0x0C, /* ...##.. */
    0x18, /* ..##... */
    0x30, /* .##.... */
    0x7E, /* ######. */
    0x0C, /* ...##.. */
    0x18, /* ..##... */
    0x30, /* .##.... */
    0x60, /* ##..... */
};

static void draw_bolt(int gx0, int gy0) {
    for (int j = 0; j < BOLT_GH; j++) { /* outline, then body wins over it */
        for (int i = 0; i < BOLT_GW; i++) {
            if (!(bolt_glyph[j] & (1 << (BOLT_GW - 1 - i)))) {
                continue;
            }
            for (int dj = -1; dj <= 1; dj++) {
                for (int di = -1; di <= 1; di++) {
                    cat_px(CAT_W - 1 - (gy0 + j + dj), gx0 + i + di, true);
                }
            }
        }
    }
    for (int j = 0; j < BOLT_GH; j++) {
        for (int i = 0; i < BOLT_GW; i++) {
            if (bolt_glyph[j] & (1 << (BOLT_GW - 1 - i))) {
                cat_px(CAT_W - 1 - (gy0 + j), gx0 + i, false);
            }
        }
    }
}

static void draw_battery_overlay(const struct status_state *state) {
    memcpy(cat_live, cat.data, CAT_BYTES); /* start from the plain cat */

    /* Body: the built-in polarity (dark outline, light fill) - readable on the
     * dithered cat, unlike a solid block which just looks blank. */
    glass_rect(BAT_X, BAT_Y, BAT_W, BAT_H, true);
    glass_rect(BAT_X + 1, BAT_Y + 1, BAT_W - 2, BAT_H - 2, false);

    /* Nub on the right, same as the built-in layout. */
    glass_rect(BAT_X + BAT_W, BAT_Y + 3, 3, 6, true);
    glass_rect(BAT_X + BAT_W + 1, BAT_Y + 4, 1, 4, false);

    /* Level bar, grows from the left and stays inset inside the outline so the
     * battery still reads as a battery at 100% instead of a solid block. */
    int fw = ((BAT_W - 4) * state->battery) / 100;
    if (fw > 0) {
        glass_rect(BAT_X + 2, BAT_Y + 2, fw, BAT_H - 4, true);
    }

    /* Charging: bolt in the middle of the body. */
    if (state->charging) {
        draw_bolt(BAT_X + 10, BAT_Y + 2);
    }
}

static void draw_top(lv_obj_t *widget, const struct status_state *state) {
    draw_battery_overlay(state);
    lv_obj_invalidate(lv_obj_get_child(widget, 0));
}

static void set_battery_status(struct zmk_widget_status *widget,
                               struct battery_status_state state) {
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    widget->state.charging = state.usb_present;
#endif /* IS_ENABLED(CONFIG_USB_DEVICE_STACK) */

    widget->state.battery = state.level;

    draw_top(widget->obj, &widget->state);
}

static void battery_status_update_cb(struct battery_status_state state) {
    struct zmk_widget_status *widget;
    SYS_SLIST_FOR_EACH_CONTAINER(&widgets, widget, node) { set_battery_status(widget, state); }
}

static struct battery_status_state battery_status_get_state(const zmk_event_t *eh) {
    return (struct battery_status_state){
        .level = zmk_battery_state_of_charge(),
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
        .usb_present = zmk_usb_is_powered(),
#endif /* IS_ENABLED(CONFIG_USB_DEVICE_STACK) */
    };
}

ZMK_DISPLAY_WIDGET_LISTENER(widget_battery_status, struct battery_status_state,
                            battery_status_update_cb, battery_status_get_state)

ZMK_SUBSCRIPTION(widget_battery_status, zmk_battery_state_changed);
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
ZMK_SUBSCRIPTION(widget_battery_status, zmk_usb_conn_state_changed);
#endif /* IS_ENABLED(CONFIG_USB_DEVICE_STACK) */

static struct peripheral_status_state get_state(const zmk_event_t *_eh) {
    return (struct peripheral_status_state){.connected = zmk_split_bt_peripheral_is_connected()};
}

static void set_connection_status(struct zmk_widget_status *widget,
                                  struct peripheral_status_state state) {
    widget->state.connected = state.connected;

    draw_top(widget->obj, &widget->state);
}

static void output_status_update_cb(struct peripheral_status_state state) {
    struct zmk_widget_status *widget;
    SYS_SLIST_FOR_EACH_CONTAINER(&widgets, widget, node) { set_connection_status(widget, state); }
}

ZMK_DISPLAY_WIDGET_LISTENER(widget_peripheral_status, struct peripheral_status_state,
                            output_status_update_cb, get_state)
ZMK_SUBSCRIPTION(widget_peripheral_status, zmk_split_peripheral_status_changed);

int zmk_widget_status_init(struct zmk_widget_status *widget, lv_obj_t *parent) {
    widget->obj = lv_obj_create(parent);
    lv_obj_set_size(widget->obj, 160, 68);

    memcpy(cat_live, cat.data, CAT_BYTES);
    lv_obj_t *art = lv_img_create(widget->obj);
    lv_img_set_src(art, &cat_live_dsc);
    lv_obj_align(art, LV_ALIGN_TOP_LEFT, 0, 0);

    sys_slist_append(&widgets, &widget->node);
    widget_battery_status_init();
    widget_peripheral_status_init();

    return 0;
}

lv_obj_t *zmk_widget_status_obj(struct zmk_widget_status *widget) { return widget->obj; }
