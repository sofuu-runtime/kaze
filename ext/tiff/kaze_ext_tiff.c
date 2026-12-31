/* kaze_ext_tiff.c -- TIFF dimensions and a tiny gray writer. */
#include "kaze_ext_tiff.h"
#include "kaze_ext_abi.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef KAZE_HAVE_TIFF
#include <tiffio.h>
#endif

static kz_kir_ext_fn g_prev = NULL;

static int tiff_dispatch(const char *name, int64_t nargs, KzKirVal *args, KzKirVal *out)
{
    if (!name || strncmp(name, "tiff_", 5) != 0) {
        if (g_prev) return g_prev(name, nargs, args, out);
        return 0;
    }
    kz_ext_require_cap("media");
    if (strcmp(name, "tiff_available") == 0) {
#ifdef KAZE_HAVE_TIFF
        *out = kz_kir_bool(1);
#else
        *out = kz_kir_bool(0);
#endif
        return 1;
    }
    if ((strcmp(name, "tiff_width") == 0 || strcmp(name, "tiff_height") == 0) && nargs >= 1) {
#ifdef KAZE_HAVE_TIFF
        TIFF *tf = TIFFOpen(kz_ext_cstr(args[0]), "r");
        uint32_t v = 0;
        if (!tf) {
            kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
            *out = kz_kir_i64(-1);
            return 1;
        }
        TIFFGetField(tf, strcmp(name, "tiff_width") == 0 ? TIFFTAG_IMAGEWIDTH : TIFFTAG_IMAGELENGTH, &v);
        TIFFClose(tf);
        *out = kz_kir_i64((int64_t)v);
        return 1;
#else
        kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
        *out = kz_kir_i64(-1);
        return 1;
#endif
    }
    if (strcmp(name, "tiff_write_gray") == 0 && nargs >= 3) {
#ifdef KAZE_HAVE_TIFF
        const char *path = kz_ext_cstr(args[0]);
        uint32_t w = (uint32_t)kz_ext_i64(args[1]);
        uint32_t h = (uint32_t)kz_ext_i64(args[2]);
        TIFF *tf;
        unsigned char *row;
        uint32_t y, x;
        if (!path || w == 0 || h == 0 || w > 4096 || h > 4096) {
            kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        tf = TIFFOpen(path, "w");
        row = (unsigned char *)malloc(w);
        if (!tf || !row) {
            if (tf) TIFFClose(tf);
            free(row);
            kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
            *out = kz_kir_bool(0);
            return 1;
        }
        TIFFSetField(tf, TIFFTAG_IMAGEWIDTH, w);
        TIFFSetField(tf, TIFFTAG_IMAGELENGTH, h);
        TIFFSetField(tf, TIFFTAG_SAMPLESPERPIXEL, 1);
        TIFFSetField(tf, TIFFTAG_BITSPERSAMPLE, 8);
        TIFFSetField(tf, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
        TIFFSetField(tf, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(tf, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
        TIFFSetField(tf, TIFFTAG_ROWSPERSTRIP, h);
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) row[x] = (unsigned char)((x + y) & 255);
            if (TIFFWriteScanline(tf, row, y, 0) < 0) {
                free(row);
                TIFFClose(tf);
                kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
                *out = kz_kir_bool(0);
                return 1;
            }
        }
        free(row);
        TIFFClose(tf);
        *out = kz_kir_bool(1);
        return 1;
#else
        kz_ext_recover("E_EXT_TIFF_UNAVAILABLE");
        *out = kz_kir_bool(0);
        return 1;
#endif
    }
    if (g_prev) return g_prev(name, nargs, args, out);
    return 0;
}

static void tiff_shutdown(void) {}

void kz_ext_register_tiff(void)
{
    KzExtDesc d;
    g_prev = kz_kir_rt_get_ext();
    d.abi_version = KAZE_EXT_ABI_VERSION;
    d.name = "tiff";
    d.required_cap = "media";
    d.dispatch = tiff_dispatch;
    d.shutdown = tiff_shutdown;
    kz_ext_register(&d);
}
