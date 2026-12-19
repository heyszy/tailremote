#include "tr_panel_internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static bool load_sym(void *handle, void *dst_fn_ptr, const char *name) {
    void *sym = dlsym(handle, name);
    if (!sym) return false;
    memcpy(dst_fn_ptr, &sym, sizeof(sym));
    return true;
}

bool tr_panel_gfx_load(tr_gfx_t *g) {
    memset(g, 0, sizeof(*g));
    g->h_cairo = dlopen("libcairo.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!g->h_cairo) {
        return false;
    }

    bool ok = true;
    ok &= load_sym(g->h_cairo, &g->image_surface_create, "cairo_image_surface_create");
    ok &= load_sym(g->h_cairo, &g->image_surface_create_for_data, "cairo_image_surface_create_for_data");
    ok &= load_sym(g->h_cairo, &g->surface_destroy, "cairo_surface_destroy");
    ok &= load_sym(g->h_cairo, &g->surface_flush, "cairo_surface_flush");
    ok &= load_sym(g->h_cairo, &g->surface_write_to_png, "cairo_surface_write_to_png");
    ok &= load_sym(g->h_cairo, &g->create, "cairo_create");
    ok &= load_sym(g->h_cairo, &g->destroy, "cairo_destroy");
    ok &= load_sym(g->h_cairo, &g->save, "cairo_save");
    ok &= load_sym(g->h_cairo, &g->restore, "cairo_restore");
    ok &= load_sym(g->h_cairo, &g->scale, "cairo_scale");
    ok &= load_sym(g->h_cairo, &g->translate, "cairo_translate");
    ok &= load_sym(g->h_cairo, &g->set_source_rgba, "cairo_set_source_rgba");
    ok &= load_sym(g->h_cairo, &g->set_source_rgb, "cairo_set_source_rgb");
    ok &= load_sym(g->h_cairo, &g->set_line_width, "cairo_set_line_width");
    ok &= load_sym(g->h_cairo, &g->set_line_cap, "cairo_set_line_cap");
    ok &= load_sym(g->h_cairo, &g->set_line_join, "cairo_set_line_join");
    ok &= load_sym(g->h_cairo, &g->set_antialias, "cairo_set_antialias");
    ok &= load_sym(g->h_cairo, &g->new_path, "cairo_new_path");
    ok &= load_sym(g->h_cairo, &g->new_sub_path, "cairo_new_sub_path");
    ok &= load_sym(g->h_cairo, &g->close_path, "cairo_close_path");
    ok &= load_sym(g->h_cairo, &g->move_to, "cairo_move_to");
    ok &= load_sym(g->h_cairo, &g->line_to, "cairo_line_to");
    ok &= load_sym(g->h_cairo, &g->arc, "cairo_arc");
    ok &= load_sym(g->h_cairo, &g->rectangle, "cairo_rectangle");
    ok &= load_sym(g->h_cairo, &g->fill, "cairo_fill");
    ok &= load_sym(g->h_cairo, &g->fill_preserve, "cairo_fill_preserve");
    ok &= load_sym(g->h_cairo, &g->stroke, "cairo_stroke");
    ok &= load_sym(g->h_cairo, &g->clip, "cairo_clip");
    ok &= load_sym(g->h_cairo, &g->paint, "cairo_paint");
    ok &= load_sym(g->h_cairo, &g->select_font_face, "cairo_select_font_face");
    ok &= load_sym(g->h_cairo, &g->set_font_size, "cairo_set_font_size");
    ok &= load_sym(g->h_cairo, &g->show_text, "cairo_show_text");
    ok &= load_sym(g->h_cairo, &g->text_extents, "cairo_text_extents");
    if (!ok) {
        dlclose(g->h_cairo);
        g->h_cairo = NULL;
        return false;
    }

    /* Optional PangoCairo text rendering and ellipsis */
    g->h_pangocairo = dlopen("libpangocairo-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    g->h_pango = dlopen("libpango-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    g->h_gobject = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (g->h_pangocairo && g->h_pango && g->h_gobject) {
        bool pok = true;
        pok &= load_sym(g->h_pangocairo, &g->pango_cairo_create_layout, "pango_cairo_create_layout");
        pok &= load_sym(g->h_pangocairo, &g->pango_cairo_show_layout, "pango_cairo_show_layout");
        pok &= load_sym(g->h_pango, &g->pango_font_description_new, "pango_font_description_new");
        pok &= load_sym(g->h_pango, &g->pango_font_description_free, "pango_font_description_free");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_family, "pango_font_description_set_family");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_weight, "pango_font_description_set_weight");
        pok &= load_sym(g->h_pango, &g->pango_font_description_set_absolute_size, "pango_font_description_set_absolute_size");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_font_description, "pango_layout_set_font_description");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_text, "pango_layout_set_text");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_width, "pango_layout_set_width");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_ellipsize, "pango_layout_set_ellipsize");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_alignment, "pango_layout_set_alignment");
        pok &= load_sym(g->h_pango, &g->pango_layout_set_single_paragraph_mode, "pango_layout_set_single_paragraph_mode");
        pok &= load_sym(g->h_pango, &g->pango_layout_get_pixel_size, "pango_layout_get_pixel_size");
        pok &= load_sym(g->h_gobject, &g->g_object_unref, "g_object_unref");
        g->has_pango = pok;
    }

    /* Optional libwayland-cursor for hand/default pointer feedback */
    g->h_wlcursor = dlopen("libwayland-cursor.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (g->h_wlcursor) {
        bool cok = true;
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_load, "wl_cursor_theme_load");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_destroy, "wl_cursor_theme_destroy");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_theme_get_cursor, "wl_cursor_theme_get_cursor");
        cok &= load_sym(g->h_wlcursor, &g->wl_cursor_image_get_buffer, "wl_cursor_image_get_buffer");
        g->has_wlcursor = cok;
    }

    return true;
}

void tr_panel_gfx_unload(tr_gfx_t *g) {
    if (g->h_wlcursor) dlclose(g->h_wlcursor);
    if (g->h_pangocairo) dlclose(g->h_pangocairo);
    if (g->h_pango) dlclose(g->h_pango);
    if (g->h_gobject) dlclose(g->h_gobject);
    if (g->h_cairo) dlclose(g->h_cairo);
    memset(g, 0, sizeof(*g));
}

int tr_panel_render_preview(const tr_panel_config_t *cfg) {
    if (!cfg || !cfg->render_preview_path || !cfg->render_preview_path[0]) {
        fprintf(stderr, "Missing output path for --render-preview\n");
        return 1;
    }

    tr_gfx_t gfx;
    if (!tr_panel_gfx_load(&gfx)) {
        fprintf(stderr, "Cannot render preview: libcairo.so.2 is not installed.\n");
        return 1;
    }

    int scale = (cfg->preview_scale >= 1 && cfg->preview_scale <= 4) ? cfg->preview_scale : 2;
    int w = TR_PANEL_DEFAULT_W;
    int h = TR_PANEL_DEFAULT_H;

    tr_omarchy_theme_t theme;
    memset(&theme, 0, sizeof(theme));
    if (cfg->theme_path && cfg->theme_path[0]) {
        if (!tr_omarchy_read_theme_file(cfg->theme_path, NULL, &theme)) {
            fprintf(stderr, "Warning: failed to parse theme file '%s', using default dark palette.\n",
                    cfg->theme_path);
        }
    } else {
        (void)tr_omarchy_read_theme(&theme);
    }

    tr_palette_t pal;
    tr_panel_build_palette(&theme, &pal);

    tr_panel_state_t st;
    tr_panel_populate_preview_state(&st);

    tr_layout_t layout;
    tr_panel_compute_layout(w, h, &st, &layout);

    cairo_surface_t *surf = gfx.image_surface_create(TR_CAIRO_FORMAT_ARGB32, w * scale, h * scale);
    if (!surf) {
        tr_panel_gfx_unload(&gfx);
        fprintf(stderr, "Failed to allocate Cairo image surface.\n");
        return 1;
    }
    cairo_t *cr = gfx.create(surf);
    if (!cr) {
        gfx.surface_destroy(surf);
        tr_panel_gfx_unload(&gfx);
        return 1;
    }

    tr_hit_t none = { TR_HIT_NONE, -1 };
    tr_panel_render(&gfx, cr, scale, &layout, &pal, &st, 0.0, none, none, tr_panel_monotonic_ms());
    gfx.surface_flush(surf);

    int status = gfx.surface_write_to_png(surf, cfg->render_preview_path);
    gfx.destroy(cr);
    gfx.surface_destroy(surf);
    tr_panel_gfx_unload(&gfx);

    if (status != TR_CAIRO_STATUS_SUCCESS) {
        fprintf(stderr, "Failed to write preview PNG to %s (cairo status=%d)\n",
                cfg->render_preview_path, status);
        return 1;
    }
    printf("Rendered %dx%d (%dx HiDPI) preview -> %s (theme: %s)\n",
           w * scale, h * scale, scale, cfg->render_preview_path,
           pal.omarchy_detected ? pal.theme_name : "TailRemote Dark");
    return 0;
}
