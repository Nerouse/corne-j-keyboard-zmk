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
 * Battery overlay, drawn straight into the cat bitmap (no backing box, so the
 * cat stays visible inside the battery).
 *
 * The panel is 160x68 and the glass shows that framebuffer rotated 90 deg CCW,
 * so a horizontal battery at the bottom-centre of the glass is a VERTICAL strip
 * in framebuffer coordinates. Geometry below is verified by simulation:
 *   glass bottom-centre  <-  body x5..16 y17..46, nub x9..13 y47..49
 */
#define CAT_W 160
#define CAT_H 68
#define CAT_STRIDE (CAT_W / 8)
#define CAT_BYTES (8 + CAT_H * CAT_STRIDE)

#define BAT_X 5
#define BAT_Y 17
#define BAT_W 12
#define BAT_H 30
#define BAT_B 2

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

static void cat_rect(int x, int y, int w, int h, bool ink) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            cat_px(x + i, y + j, ink);
        }
    }
}

static void cat_frame(int x, int y, int w, int h, int t, bool ink) {
    cat_rect(x, y, w, t, ink);
    cat_rect(x, y + h - t, w, t, ink);
    cat_rect(x, y, t, h, ink);
    cat_rect(x + w - t, y, t, h, ink);
}

static void draw_battery_overlay(const struct status_state *state) {
    memcpy(cat_live, cat.data, CAT_BYTES); /* start from the plain cat */

    cat_rect(BAT_X + 4, BAT_Y + BAT_H, 5, 3, false);     /* nub */
    cat_frame(BAT_X, BAT_Y, BAT_W, BAT_H, BAT_B, false); /* body outline */

    int inner = BAT_H - 2 * BAT_B;
    int fh = (inner * state->battery) / 100;
    if (fh > 0) {
        cat_rect(BAT_X + BAT_B, BAT_Y + BAT_B, BAT_W - 2 * BAT_B, fh, false);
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
