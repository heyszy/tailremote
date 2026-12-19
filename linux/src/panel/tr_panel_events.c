#include "tr_panel_internal.h"
#include "xdg-shell-client-protocol.h"

#include <math.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#ifndef BTN_LEFT
#define BTN_LEFT 0x110
#endif

/* Linux evdev keycodes (for wl_keyboard.key) */
#define TR_KEY_ESC       1
#define TR_KEY_1         2
#define TR_KEY_9         10
#define TR_KEY_0         11
#define TR_KEY_BACKSPACE 14
#define TR_KEY_Q         16
#define TR_KEY_R         19
#define TR_KEY_ENTER     28
#define TR_KEY_C         46
#define TR_KEY_F5        63
#define TR_KEY_KP7       71
#define TR_KEY_KP8       72
#define TR_KEY_KP9       73
#define TR_KEY_KP4       75
#define TR_KEY_KP5       76
#define TR_KEY_KP6       77
#define TR_KEY_KP1       79
#define TR_KEY_KP2       80
#define TR_KEY_KP3       81
#define TR_KEY_KP0       82
#define TR_KEY_KPENTER   96

static bool hit_is_interactive(tr_hit_t h) {
    return h.kind != TR_HIT_NONE && h.kind != TR_HIT_HEADER_DRAG;
}

static bool hit_equal(tr_hit_t a, tr_hit_t b) {
    return a.kind == b.kind && a.peer_index == b.peer_index;
}

static void update_cursor_shape(tr_wl_panel_t *p, bool pointer_hand) {
    if (!p->pointer || !p->gfx.has_wlcursor || !p->cursor_theme || !p->cursor_surface) {
        return;
    }
    if (p->cursor_is_pointer == pointer_hand) {
        return;
    }
    p->cursor_is_pointer = pointer_hand;
    const char *name = pointer_hand ? "pointer" : "default";
    struct wl_cursor *cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, name);
    if (!cur && pointer_hand) {
        cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, "hand2");
    }
    if (!cur && !pointer_hand) {
        cur = p->gfx.wl_cursor_theme_get_cursor(p->cursor_theme, "left_ptr");
    }
    if (!cur || cur->image_count == 0) return;

    struct wl_cursor_image *img = cur->images[0];
    struct wl_buffer *buf = p->gfx.wl_cursor_image_get_buffer(img);
    if (!buf) return;

    wl_pointer_set_cursor(p->pointer, p->pointer_enter_serial, p->cursor_surface,
                          (int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
    wl_surface_attach(p->cursor_surface, buf, 0, 0);
    wl_surface_damage(p->cursor_surface, 0, 0, (int32_t)img->width, (int32_t)img->height);
    wl_surface_commit(p->cursor_surface);
}

static void on_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener g_wm_base_listener = {
    .ping = on_xdg_wm_base_ping,
};

static void on_xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    xdg_surface_ack_configure(surface, serial);
    p->configured = true;
    p->dirty = true;
}

const struct xdg_surface_listener tr_panel_xdg_surface_listener = {
    .configure = on_xdg_surface_configure,
};

static void on_xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height, struct wl_array *states) {
    (void)toplevel;
    (void)states;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (width > 0 && height > 0) {
        int nw = (width < TR_PANEL_MIN_W) ? TR_PANEL_MIN_W : (width > TR_PANEL_MAX_W ? TR_PANEL_MAX_W : width);
        int nh = (height < TR_PANEL_MIN_H) ? TR_PANEL_MIN_H : height;
        if (nw != p->width || nh != p->height) {
            p->width = nw;
            p->height = nh;
            tr_panel_relayout(p);
        }
    }
}

static void on_xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel) {
    (void)toplevel;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->running = false;
}

const struct xdg_toplevel_listener tr_panel_xdg_toplevel_listener = {
    .configure = on_xdg_toplevel_configure,
    .close = on_xdg_toplevel_close,
};

static void on_output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                               int32_t pw, int32_t ph, int32_t subpixel,
                               const char *make, const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void on_output_mode(void *data, struct wl_output *output, uint32_t flags,
                           int32_t w, int32_t h, int32_t refresh) {
    (void)data; (void)output; (void)flags; (void)w; (void)h; (void)refresh;
}

static void on_output_done(void *data, struct wl_output *output) {
    (void)data; (void)output;
}

static void on_output_scale(void *data, struct wl_output *output, int32_t factor) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (factor < 1) factor = 1;
    if (factor > 4) factor = 4;
    for (size_t i = 0; i < p->output_count; ++i) {
        if (p->outputs[i].output == output) {
            p->outputs[i].scale = factor;
            break;
        }
    }
    if (factor > p->scale) {
        p->scale = factor;
        p->dirty = true;
    }
}

static const struct wl_output_listener g_output_listener = {
    .geometry = on_output_geometry,
    .mode = on_output_mode,
    .done = on_output_done,
    .scale = on_output_scale,
};

static void on_surface_enter(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    for (size_t i = 0; i < p->output_count; ++i) {
        if (p->outputs[i].output == output && p->outputs[i].scale >= 1) {
            if (p->scale != p->outputs[i].scale) {
                p->scale = p->outputs[i].scale;
                p->dirty = true;
            }
            break;
        }
    }
}

static void on_surface_leave(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)data; (void)surface; (void)output;
}

const struct wl_surface_listener tr_panel_surface_listener = {
    .enter = on_surface_enter,
    .leave = on_surface_leave,
};

static void on_pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                             struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)pointer; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->pointer_enter_serial = serial;
    p->ptr_inside = true;
    p->ptr_x = wl_fixed_to_double(sx);
    p->ptr_y = wl_fixed_to_double(sy);
    p->hovered = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    p->cursor_is_pointer = !hit_is_interactive(p->hovered); /* force update */
    update_cursor_shape(p, hit_is_interactive(p->hovered));
    p->dirty = true;
}

static void on_pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                             struct wl_surface *surface) {
    (void)pointer; (void)serial; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->ptr_inside = false;
    p->hovered = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
    p->dirty = true;
}

static void on_pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                              wl_fixed_t sx, wl_fixed_t sy) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->ptr_x = wl_fixed_to_double(sx);
    p->ptr_y = wl_fixed_to_double(sy);
    tr_hit_t nh = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    if (!hit_equal(nh, p->hovered)) {
        p->hovered = nh;
        update_cursor_shape(p, hit_is_interactive(nh));
        p->dirty = true;
    }
}

static void on_pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                              uint32_t time, uint32_t button, uint32_t state) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (button != BTN_LEFT) return;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        tr_hit_t h = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        if (h.kind == TR_HIT_HEADER_DRAG && p->xdg_toplevel && p->seat) {
            xdg_toplevel_move(p->xdg_toplevel, p->seat, serial);
            return;
        }
        p->pressed = h;
        p->dirty = true;
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        tr_hit_t h = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        tr_hit_t was = p->pressed;
        p->pressed = (tr_hit_t){ TR_HIT_NONE, -1 };
        if (hit_equal(h, was) && h.kind != TR_HIT_NONE) {
            tr_panel_handle_click(p, h);
        }
        p->dirty = true;
    }
}

static void on_pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                            uint32_t axis, wl_fixed_t value) {
    (void)pointer; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    double delta = wl_fixed_to_double(value) * 2.2;
    double max_sc = tr_panel_max_peers_scroll(&p->layout, p->state.peer_count);
    double ns = p->scroll_y + delta;
    if (ns < 0.0) ns = 0.0;
    if (ns > max_sc) ns = max_sc;
    if (fabs(ns - p->scroll_y) > 0.25) {
        p->scroll_y = ns;
        p->hovered = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        p->dirty = true;
    }
}

static void on_pointer_frame(void *data, struct wl_pointer *pointer) {
    (void)data; (void)pointer;
}

static void on_pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t src) {
    (void)data; (void)pointer; (void)src;
}

static void on_pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis) {
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void on_pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t disc) {
    (void)data; (void)pointer; (void)axis; (void)disc;
}

static const struct wl_pointer_listener g_pointer_listener = {
    .enter = on_pointer_enter,
    .leave = on_pointer_leave,
    .motion = on_pointer_motion,
    .button = on_pointer_button,
    .axis = on_pointer_axis,
    .frame = on_pointer_frame,
    .axis_source = on_pointer_axis_source,
    .axis_stop = on_pointer_axis_stop,
    .axis_discrete = on_pointer_axis_discrete,
};

static void on_keyboard_keymap(void *data, struct wl_keyboard *kbd, uint32_t format,
                               int32_t fd, uint32_t size) {
    (void)data; (void)kbd; (void)format; (void)size;
    if (fd >= 0) close(fd);
}

static void on_keyboard_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
                              struct wl_surface *surface, struct wl_array *keys) {
    (void)data; (void)kbd; (void)serial; (void)surface; (void)keys;
}

static void on_keyboard_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
                              struct wl_surface *surface) {
    (void)kbd; (void)serial; (void)surface;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->kbd_mods = 0;
}

static void on_keyboard_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
                                  uint32_t depressed, uint32_t latched, uint32_t locked,
                                  uint32_t group) {
    (void)kbd; (void)serial; (void)latched; (void)locked; (void)group;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    p->kbd_mods = depressed;
}

static int keycode_to_digit(uint32_t key) {
    if (key >= TR_KEY_1 && key <= TR_KEY_9) return (int)(key - TR_KEY_1 + 1);
    if (key == TR_KEY_0 || key == TR_KEY_KP0) return 0;
    if (key >= TR_KEY_KP1 && key <= TR_KEY_KP3) return (int)(key - TR_KEY_KP1 + 1);
    if (key >= TR_KEY_KP4 && key <= TR_KEY_KP6) return (int)(key - TR_KEY_KP4 + 4);
    if (key >= TR_KEY_KP7 && key <= TR_KEY_KP9) return (int)(key - TR_KEY_KP7 + 7);
    return -1;
}

static void on_keyboard_key(void *data, struct wl_keyboard *kbd, uint32_t serial,
                            uint32_t time, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time;
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

    if (p->state.port_editing) {
        if (key == TR_KEY_ESC) {
            p->state.port_editing = false;
            p->state.port_err = false;
            p->dirty = true;
            return;
        }
        if (key == TR_KEY_ENTER || key == TR_KEY_KPENTER) {
            tr_panel_action_commit_port_edit(p);
            return;
        }
        if (key == TR_KEY_BACKSPACE) {
            size_t len = strlen(p->state.port_buf);
            if (len > 0) {
                p->state.port_buf[len - 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
        int digit = keycode_to_digit(key);
        if (digit >= 0) {
            size_t len = strlen(p->state.port_buf);
            if (len < 5) {
                p->state.port_buf[len] = (char)('0' + digit);
                p->state.port_buf[len + 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
    }

    /* Standard XKB modifier masks: Ctrl = bit 2 (0x4), Super/Meta = bit 6 (0x40) */
    bool ctrl_or_super = (p->kbd_mods & (0x04U | 0x40U)) != 0;

    if (key == TR_KEY_ESC) {
        p->running = false;
    } else if (key == TR_KEY_C && ctrl_or_super) {
        if (p->state.share_tab == TR_TAB_DIRECT) {
            tr_panel_action_copy_direct_url(p);
        } else {
            tr_panel_action_copy_url(p);
        }
    } else if (key == TR_KEY_Q && ctrl_or_super) {
        p->running = false;
    } else if (key == TR_KEY_F5 || (key == TR_KEY_R && ctrl_or_super)) {
        if (p->cfg.fuzz_steps > 0) {
            tr_panel_refresh_live_state(&p->state, p->cfg.host_port, true);
            tr_panel_relayout(p);
        } else {
            tr_panel_start_refresh_async(p);
            tr_panel_start_peer_probe_async(p);
        }
        p->last_refresh_ms = tr_panel_monotonic_ms();
        tr_panel_show_toast(p, "Devices refreshed", 1400);
    }
}

static void on_keyboard_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener g_keyboard_listener = {
    .keymap = on_keyboard_keymap,
    .enter = on_keyboard_enter,
    .leave = on_keyboard_leave,
    .key = on_keyboard_key,
    .modifiers = on_keyboard_modifiers,
    .repeat_info = on_keyboard_repeat_info,
};

static void on_seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p->pointer) {
        p->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(p->pointer, &g_pointer_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && p->pointer) {
        wl_pointer_destroy(p->pointer);
        p->pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !p->keyboard) {
        p->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(p->keyboard, &g_keyboard_listener, p);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && p->keyboard) {
        wl_keyboard_destroy(p->keyboard);
        p->keyboard = NULL;
    }
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = on_seat_capabilities,
    .name = on_seat_name,
};

static void on_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    tr_wl_panel_t *p = (tr_wl_panel_t *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = (version < 4) ? version : 4;
        p->compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        p->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        p->wm_base = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(p->wm_base, &g_wm_base_listener, p);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !p->seat) {
        uint32_t v = (version < 5) ? version : 5;
        p->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(p->seat, &g_seat_listener, p);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && p->output_count < 8) {
        uint32_t v = (version < 2) ? version : 2;
        struct wl_output *out = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, v);
        p->outputs[p->output_count].output = out;
        p->outputs[p->output_count].name = name;
        p->outputs[p->output_count].scale = 1;
        p->output_count++;
        wl_output_add_listener(out, &g_output_listener, p);
    }
}

static void on_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

const struct wl_registry_listener tr_panel_registry_listener = {
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

static uint64_t fuzz_next(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    return (*s = x) * 0x2545F4914F6CDD1DULL;
}

static void fuzz_click_rect(tr_wl_panel_t *p, tr_rect_t r) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    on_pointer_motion(p, p->pointer, 0, wl_fixed_from_double(r.x + r.w * 0.5),
                      wl_fixed_from_double(r.y + r.h * 0.5));
    on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
}

void tr_panel_fuzz_step(tr_wl_panel_t *p, uint64_t *rng) {
    uint64_t r = fuzz_next(rng);
    switch (r % 10U) {
    case 0:
        on_pointer_motion(p, p->pointer, 0,
                          wl_fixed_from_double((double)(fuzz_next(rng) % (uint64_t)(p->width > 0 ? p->width : 1))),
                          wl_fixed_from_double((double)(fuzz_next(rng) % (uint64_t)(p->height > 0 ? p->height : 1))));
        break;
    case 1:
        on_pointer_motion(p, p->pointer, 0,
                          wl_fixed_from_double(p->layout.close_btn.x + p->layout.close_btn.w * 0.5),
                          wl_fixed_from_double(p->layout.close_btn.y + p->layout.close_btn.h * 0.5));
        on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        on_pointer_motion(p, p->pointer, 0, 0, 0);
        on_pointer_button(p, p->pointer, 0, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        break;
    case 2: fuzz_click_rect(p, (r & 16U) ? p->layout.tab_direct : p->layout.tab_tailscale); break;
    case 3:
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        fuzz_click_rect(p, p->layout.direct_toggle);
        break;
    case 4: {
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click_rect(p, p->layout.tab_direct);
        if (!p->state.direct_enabled) fuzz_click_rect(p, p->layout.direct_toggle);
        if (p->state.direct_enabled) {
            tr_rect_t t[5] = { p->layout.direct_copy, p->layout.direct_qr,
                               p->layout.direct_rotate, p->layout.direct_addr,
                               p->layout.direct_port_pill };
            uint64_t pick = fuzz_next(rng) % 5U;
            fuzz_click_rect(p, t[pick]);
            if (pick == 4U && p->state.port_editing) {
                on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
                on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_1 + (uint32_t)(fuzz_next(rng) % 8U), WL_KEYBOARD_KEY_STATE_PRESSED);
                on_keyboard_key(p, p->keyboard, 0, 0, (r & 32U) ? TR_KEY_ENTER : TR_KEY_ESC, WL_KEYBOARD_KEY_STATE_PRESSED);
            }
        }
        break;
    }
    case 5:
        if (p->state.share_tab != TR_TAB_TAILSCALE) fuzz_click_rect(p, p->layout.tab_tailscale);
        fuzz_click_rect(p, (r & 16U) ? p->layout.copy_btn : p->layout.qr_badge);
        break;
    case 6:
        on_pointer_axis(p, p->pointer, 0, WL_POINTER_AXIS_VERTICAL_SCROLL,
                        wl_fixed_from_double(((r & 16U) ? 1.0 : -1.0) * (double)(12 + (fuzz_next(rng) % 48U))));
        break;
    case 7:
        if (p->state.peer_count > 0) {
            tr_rect_t row = tr_panel_peer_row_rect(&p->layout, (size_t)(fuzz_next(rng) % p->state.peer_count), p->scroll_y);
            if (row.y >= p->layout.peers_card.y && row.y + row.h <= p->layout.peers_card.y + p->layout.peers_card.h) {
                tr_rect_t btn = tr_panel_peer_action_btn_rect(&row);
                fuzz_click_rect(p, (r & 16U) ? tr_panel_peer_name_hit_rect(&row, &btn) : btn);
            }
        }
        break;
    case 8:
        fuzz_click_rect(p, (r & 16U) ? p->layout.footer_version : p->layout.launch_login_hit);
        break;
    default: {
        uint64_t sub = fuzz_next(rng) % 3U;
        if (sub == 0) {
            on_xdg_toplevel_configure(p, p->xdg_toplevel,
                TR_PANEL_MIN_W + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_W - TR_PANEL_MIN_W + 1)),
                TR_PANEL_MIN_H + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_H - TR_PANEL_MIN_H + 1)), NULL);
        } else if (sub == 1) {
            p->kbd_mods = 0x04U;
            on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_C, WL_KEYBOARD_KEY_STATE_PRESSED);
            p->kbd_mods = 0;
        } else {
            on_keyboard_key(p, p->keyboard, 0, 0, TR_KEY_F5, WL_KEYBOARD_KEY_STATE_PRESSED);
        }
        break;
    }
    }
}
