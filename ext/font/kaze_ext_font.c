/* kaze_ext_font.c -- optional system FreeType. */
#include "kaze_ext_font.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

#define FONT_MAX 8
#define FONT_TAG 0xA1u

#ifdef KAZE_HAVE_FREETYPE
typedef struct {
    FT_Library lib;
    FT_Face face;
} Font;
#endif

static kz_kir_ext_fn g_prev = NULL;
#ifdef KAZE_HAVE_FREETYPE
static KzExtSlot g_slots[FONT_MAX];
static uint32_t g_next = 1;
#endif

static int font_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "font_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("media");
#ifndef KAZE_HAVE_FREETYPE
    (void)nargs; (void)args;
    kz_ext_recover("E_EXT_FONT_UNAVAILABLE");
    *out = kz_kir_i64(0);
    return 1;
#else
    if (strcmp(name, "font_available") == 0) {
        *out = kz_kir_bool(1);
        return 1;
    }
    if (strcmp(name, "font_open") == 0 && nargs >= 1) {
        Font *f = (Font *)calloc(1, sizeof *f);
        int64_t h;
        if (!f || FT_Init_FreeType(&f->lib) != 0 ||
            FT_New_Face(f->lib, kz_ext_cstr(args[0]), 0, &f->face) != 0) {
            if (f) {
                if (f->lib) FT_Done_FreeType(f->lib);
                free(f);
            }
            kz_ext_recover("E_EXT_FONT_UNAVAILABLE");
            *out = kz_kir_i64(0);
            return 1;
        }
        h = kz_ext_slot_put(g_slots, FONT_MAX, &g_next, FONT_TAG, f);
        *out = kz_kir_i64(h);
        return 1;
    }
    if (strcmp(name, "font_width") == 0 && nargs >= 3) {
        Font *f = (Font *)kz_ext_slot_get(g_slots, FONT_MAX, FONT_TAG, kz_ext_i64(args[0]));
        const char *text = kz_ext_cstr(args[1]);
        int px = (int)kz_ext_i64(args[2]);
        int width = 0;
        size_t i, n;
        if (!f) { kz_ext_recover("E_EXT_FONT_HANDLE"); *out = kz_kir_i64(0); return 1; }
        if (px <= 0) px = 12;
        FT_Set_Pixel_Sizes(f->face, 0, (FT_UInt)px);
        n = text ? strlen(text) : 0;
        for (i = 0; i < n; i++) {
            if (FT_Load_Char(f->face, (unsigned char)text[i], FT_LOAD_DEFAULT) == 0)
                width += (int)(f->face->glyph->advance.x >> 6);
        }
        *out = kz_kir_i64(width);
        return 1;
    }
    if (strcmp(name, "font_close") == 0 && nargs >= 1) {
        Font *f = (Font *)kz_ext_slot_close(g_slots, FONT_MAX, FONT_TAG, kz_ext_i64(args[0]));
        if (f) {
            if (f->face) FT_Done_Face(f->face);
            if (f->lib) FT_Done_FreeType(f->lib);
            free(f);
        }
        *out = kz_kir_bool(1);
        return 1;
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
#endif
}

static void font_shutdown(void)
{
#ifdef KAZE_HAVE_FREETYPE
    uint32_t i;
    for (i = 0; i < FONT_MAX; i++) {
        Font *f = (Font *)g_slots[i].ptr;
        if (!f) continue;
        if (f->face) FT_Done_Face(f->face);
        if (f->lib) FT_Done_FreeType(f->lib);
        free(f);
        g_slots[i].ptr = NULL;
    }
#endif
}

void kz_ext_register_font(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "font";
    d.required_cap = "media";
    d.dispatch = font_dispatch;
    d.shutdown = font_shutdown;
    kz_ext_register(&d);
}
