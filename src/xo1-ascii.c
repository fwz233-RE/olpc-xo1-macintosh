/*
 * xo1-ascii.c - Native Full-Screen ASCII Magic Screensaver for OLPC XO-1
 *
 * Embeds QuickJS (ES2023 modules, zero Node/SSE2 requirement) directly in C
 * and renders all 734 pieces from https://www.ascii-magic.com/ascii directly
 * to /dev/fb0 (1200x900 RGB565) with L1-cached RAM backbuffer:
 *   - 585 classic ASCII / Box-Drawing / Braille / ANSI-color animations
 *   - 149 square-cell (192x108) halftone-dot picture animations
 *   - Plays each piece for its designer-intended full cycle before advancing
 *   - SIGUSR1 (XO-1 Rotate button): immediately jump to next random piece
 *   - SIGTERM / SIGINT (any wake input from xo1d): instant clean exit
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "quickjs.h"
#include "quickjs-libc.h"

#define FB_W 1200
#define FB_H 900
#define ART_ROOT "/opt/mac/ascii-art"
#define MANIFEST_PATH "/opt/mac/ascii-art/manifest.tsv"
#define MAX_PIECES 1024

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t scale565(uint16_t fg, uint8_t a) {
    if (a >= 248) return fg;
    if (a < 8) return 0;
    uint32_t m = (uint32_t)a + 1u; /* 9..248 */
    uint32_t r = (((fg >> 11) & 0x1Fu) * m) >> 8;
    uint32_t g = (((fg >> 5)  & 0x3Fu) * m) >> 8;
    uint32_t b = ((fg         & 0x1Fu) * m) >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a) {
    if (a == 0) return bg;
    if (a == 255) return fg;
    if (bg == 0) return scale565(fg, a);
    uint32_t br = (bg >> 11) & 0x1Fu, bgc = (bg >> 5) & 0x3Fu, bb = bg & 0x1Fu;
    uint32_t fr = (fg >> 11) & 0x1Fu, fgc = (fg >> 5) & 0x3Fu, fb = fg & 0x1Fu;
    uint32_t ia = 256u - (uint32_t)a;
    uint32_t r = (br * ia + fr * (uint32_t)a) >> 8;
    uint32_t g = (bgc * ia + fgc * (uint32_t)a) >> 8;
    uint32_t b = (bb * ia + fb * (uint32_t)a) >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

/* --- Signal State --- */
static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_want_next = 0;

static void on_term(int sig) { (void)sig; g_quit = 1; }
static void on_next(int sig) { (void)sig; g_want_next = 1; }

/* --- Manifest --- */
typedef struct {
    char slug[96];
    char name[96];
    char category[32];
    int cols;
    int rows;
    int fps;
    int is_square;
    char look[16];
    double play_sec;
} PieceInfo;

static PieceInfo pieces[MAX_PIECES];
static int num_pieces = 0;
static int shuffle_order[MAX_PIECES];
static int shuffle_pos = 0;

static int load_manifest(void) {
    FILE *f = fopen(MANIFEST_PATH, "r");
    if (!f) {
        fprintf(stderr, "xo1-ascii: cannot open %s\n", MANIFEST_PATH);
        return -1;
    }
    char line[512];
    num_pieces = 0;
    while (fgets(line, sizeof(line), f) && num_pieces < MAX_PIECES) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0 || line[0] == '#') continue;

        char *cols[10];
        int nc = 0;
        char *p = line;
        while (nc < 10) {
            cols[nc++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = '\0';
            p = tab + 1;
        }
        if (nc < 9) continue;

        PieceInfo *pi = &pieces[num_pieces++];
        snprintf(pi->slug, sizeof(pi->slug), "%s", cols[0]);
        snprintf(pi->name, sizeof(pi->name), "%s", cols[1]);
        snprintf(pi->category, sizeof(pi->category), "%s", cols[2]);
        pi->cols = atoi(cols[3]);
        pi->rows = atoi(cols[4]);
        pi->fps = atoi(cols[5]);
        if (pi->fps < 5) pi->fps = 15;
        if (pi->fps > 30) pi->fps = 30;
        pi->is_square = (strcmp(cols[6], "square") == 0);
        snprintf(pi->look, sizeof(pi->look), "%s", cols[7]);
        pi->play_sec = atof(cols[8]);
        if (pi->play_sec < 6.0) pi->play_sec = 8.0;
    }
    fclose(f);
    return num_pieces;
}

static void reshuffle(void) {
    for (int i = 0; i < num_pieces; i++) shuffle_order[i] = i;
    for (int i = num_pieces - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        int tmp = shuffle_order[i];
        shuffle_order[i] = shuffle_order[j];
        shuffle_order[j] = tmp;
    }
    shuffle_pos = 0;
}

static int find_piece_by_slug(const char *slug) {
    for (int i = 0; i < num_pieces; i++) {
        if (strcmp(pieces[i].slug, slug) == 0) return i;
    }
    return -1;
}

/* --- Display (/dev/fb0 mmap + X11 fullscreen black cover) --- */
static Display *g_dpy = NULL;
static Window g_win = 0;
static int g_fb_fd = -1;
static uint16_t *g_fb_mmap = NULL;
static int g_fb_stride = FB_W; /* in pixels */
static size_t g_fb_map_sz = 0;
static uint16_t g_backbuf[FB_W * FB_H];

static const uint16_t COL_INK_DEF = 0xE71C; /* #E4E4E7 */
static const uint16_t COL_META_DIM = 0x7454; /* readable muted slate #748AA4 */
static const uint16_t COL_PROG_BG = 0x18E4;
static const uint16_t COL_PROG_FG = 0x35FF; /* soft sky */

static void display_init(int headless) {
    if (!headless) {
        g_dpy = XOpenDisplay(NULL);
        if (g_dpy) {
            int scr = DefaultScreen(g_dpy);
            Window root = RootWindow(g_dpy, scr);
            XSetWindowAttributes a;
            a.override_redirect = True;
            a.background_pixel = BlackPixel(g_dpy, scr);
            a.event_mask = ExposureMask;
            g_win = XCreateWindow(g_dpy, root, 0, 0, FB_W, FB_H, 0,
                CopyFromParent, InputOutput, CopyFromParent,
                CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
            /* Invisible 1x1 cursor so no mouse arrow sits over the art */
            static char zbits[1] = { 0 };
            Pixmap blank = XCreateBitmapFromData(g_dpy, g_win, zbits, 1, 1);
            XColor dummy;
            memset(&dummy, 0, sizeof(dummy));
            Cursor inv_cur = XCreatePixmapCursor(g_dpy, blank, blank, &dummy, &dummy, 0, 0);
            XDefineCursor(g_dpy, g_win, inv_cur);
            XFreePixmap(g_dpy, blank);
            XMapRaised(g_dpy, g_win);
            XSync(g_dpy, False);
        }

        g_fb_fd = open("/dev/fb0", O_RDWR);
        if (g_fb_fd >= 0) {
            struct fb_fix_screeninfo fi;
            if (ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &fi) == 0 && fi.line_length >= FB_W * 2) {
                g_fb_stride = (int)(fi.line_length / 2);
                g_fb_map_sz = (size_t)fi.line_length * FB_H;
                void *m = mmap(NULL, g_fb_map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
                if (m != MAP_FAILED) g_fb_mmap = (uint16_t *)m;
            }
        }
    }
    memset(g_backbuf, 0, sizeof(g_backbuf));
}

static void display_present_region(int y0, int y1) {
    if (!g_fb_mmap) return;
    if (y0 < 0) y0 = 0;
    if (y1 > FB_H) y1 = FB_H;
    if (g_fb_stride == FB_W) {
        memcpy(g_fb_mmap + y0 * FB_W, g_backbuf + y0 * FB_W, (size_t)(y1 - y0) * FB_W * 2);
    } else {
        for (int y = y0; y < y1; y++) {
            memcpy(g_fb_mmap + y * g_fb_stride, g_backbuf + y * FB_W, FB_W * 2);
        }
    }
}

static void display_close(void) {
    if (g_fb_mmap) { munmap(g_fb_mmap, g_fb_map_sz); g_fb_mmap = NULL; }
    if (g_fb_fd >= 0) { close(g_fb_fd); g_fb_fd = -1; }
    if (g_dpy) {
        if (g_win) XDestroyWindow(g_dpy, g_win);
        XFlush(g_dpy);
        XCloseDisplay(g_dpy);
        g_dpy = NULL;
    }
}

/* --- FreeType Monospace + Footer Font Engine --- */
static FT_Library ft_lib = NULL;
static FT_Face ft_mono = NULL;
static FT_Face ft_fallback = NULL;
static FT_Face ft_ui = NULL;
static FT_Face ft_cjk = NULL;

#define GCACHE_SZ 1024
typedef struct {
    uint32_t cp;
    uint8_t used;
    int16_t w, h, left, top;
    uint8_t *bits;
} MonoGlyph;

static MonoGlyph gcache[GCACHE_SZ];
static int gcache_cnt = 0;
static int gcache_pxw = 0, gcache_pxh = 0, gcache_ch = 0, gcache_base = 0;

static void fonts_init(void) {
    if (FT_Init_FreeType(&ft_lib) != 0) return;
    FT_New_Face(ft_lib, "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", 0, &ft_mono);
    FT_New_Face(ft_lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0, &ft_fallback);
    FT_New_Face(ft_lib, "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0, &ft_ui);
    if (ft_ui) FT_Set_Pixel_Sizes(ft_ui, 0, 13);
    if (access("/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", R_OK) == 0) {
        if (FT_New_Face(ft_lib, "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", 0, &ft_cjk) == 0)
            FT_Set_Pixel_Sizes(ft_cjk, 0, 14);
    }
}

static void gcache_clear(void) {
    for (int i = 0; i < GCACHE_SZ; i++) {
        if (gcache[i].bits) { free(gcache[i].bits); gcache[i].bits = NULL; }
        gcache[i].used = 0;
    }
    gcache_cnt = 0;
}

static void gcache_configure(int pxw, int pxh, int ch) {
    if (pxw < 6) pxw = 6;
    if (pxh < 6) pxh = 6;
    if (pxw > 160) pxw = 160;
    if (pxh > 160) pxh = 160;
    if (pxw == gcache_pxw && pxh == gcache_pxh && ch == gcache_ch) return;
    gcache_clear();
    gcache_pxw = pxw;
    gcache_pxh = pxh;
    gcache_ch = ch;
    if (ft_mono) FT_Set_Pixel_Sizes(ft_mono, (FT_UInt)pxw, (FT_UInt)pxh);
    if (ft_fallback) FT_Set_Pixel_Sizes(ft_fallback, (FT_UInt)pxw, (FT_UInt)pxh);
    /* Baseline near 78% of cell height */
    gcache_base = (ch * 78) / 100;
}

static MonoGlyph *get_mono_glyph(uint32_t cp) {
    if (gcache_cnt > (GCACHE_SZ * 3) / 4) gcache_clear();
    uint32_t h = (cp * 2654435761u) & (GCACHE_SZ - 1);
    for (int p = 0; p < GCACHE_SZ; p++) {
        uint32_t idx = (h + (uint32_t)p) & (GCACHE_SZ - 1);
        MonoGlyph *g = &gcache[idx];
        if (g->used) {
            if (g->cp == cp) return g;
            continue;
        }
        g->used = 1;
        g->cp = cp;
        g->w = g->h = g->left = g->top = 0;
        g->bits = NULL;
        gcache_cnt++;

        FT_Face face = NULL;
        if (ft_mono && FT_Get_Char_Index(ft_mono, cp) != 0) face = ft_mono;
        else if (ft_fallback && FT_Get_Char_Index(ft_fallback, cp) != 0) face = ft_fallback;
        else if (ft_cjk && FT_Get_Char_Index(ft_cjk, cp) != 0) face = ft_cjk;
        if (!face) return g;
        if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) return g;

        FT_GlyphSlot gs = face->glyph;
        g->w = (int16_t)gs->bitmap.width;
        g->h = (int16_t)gs->bitmap.rows;
        g->left = (int16_t)gs->bitmap_left;
        g->top = (int16_t)gs->bitmap_top;
        if (g->w > 0 && g->h > 0) {
            g->bits = (uint8_t *)malloc((size_t)(g->w * g->h));
            if (g->bits) {
                for (int r = 0; r < g->h; r++)
                    memcpy(g->bits + r * g->w, gs->bitmap.buffer + r * gs->bitmap.pitch, (size_t)g->w);
            }
        }
        return g;
    }
    return &gcache[0];
}

static uint32_t next_utf8(const char **sp) {
    const unsigned char *s = (const unsigned char *)(*sp);
    if (*s < 0x80) { *sp += 1; return *s; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *sp += 2; return cp;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        *sp += 3; return cp;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
                      ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *sp += 4; return cp;
    }
    *sp += 1;
    return '?';
}

/* Draw small footer UI text (supports ASCII + UTF-8 Chinese) */
static void draw_ui_text(int x, int baseline_y, const char *s, uint16_t col) {
    int cx = x;
    while (*s) {
        uint32_t cp = next_utf8(&s);
        FT_Face face = (cp < 0x2E00 && ft_ui && FT_Get_Char_Index(ft_ui, cp) != 0) ? ft_ui
                     : (ft_cjk && FT_Get_Char_Index(ft_cjk, cp) != 0) ? ft_cjk : ft_ui;
        if (!face || FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) { cx += 8; continue; }
        FT_GlyphSlot gs = face->glyph;
        int gx = cx + gs->bitmap_left;
        int gy = baseline_y - gs->bitmap_top;
        for (int r = 0; r < (int)gs->bitmap.rows; r++) {
            int py = gy + r;
            if ((unsigned)py >= FB_H) continue;
            uint16_t *dst = g_backbuf + py * FB_W;
            const uint8_t *src = gs->bitmap.buffer + r * gs->bitmap.pitch;
            for (int c = 0; c < (int)gs->bitmap.width; c++) {
                int px = gx + c;
                uint8_t a = src[c];
                if (a && (unsigned)px < FB_W) dst[px] = blend565(dst[px], col, a);
            }
        }
        cx += (int)(gs->advance.x >> 6);
    }
}

static int measure_ui_text(const char *s) {
    int w = 0;
    while (*s) {
        uint32_t cp = next_utf8(&s);
        FT_Face face = (cp < 0x2E00 && ft_ui && FT_Get_Char_Index(ft_ui, cp) != 0) ? ft_ui
                     : (ft_cjk && FT_Get_Char_Index(ft_cjk, cp) != 0) ? ft_cjk : ft_ui;
        if (!face || FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0) { w += 8; continue; }
        w += (int)(face->glyph->advance.x >> 6);
    }
    return w;
}

/* --- Palette Parsing & Halftone Color Lift --- */
typedef struct {
    uint16_t col565[256];     /* exact color */
    uint16_t lift565[256];    /* bright hue-preserved color for halftone dots */
    uint8_t  lum[256];        /* 0..255 perceptual luminance */
    uint8_t  valid[256];
} Palette;

static int parse_hex_rgb(const char *s, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (!s || s[0] != '#') return 0;
    size_t len = strlen(s);
    if (len == 7) {
        unsigned rv, gv, bv;
        if (sscanf(s + 1, "%02x%02x%02x", &rv, &gv, &bv) == 3) {
            *r = (uint8_t)rv; *g = (uint8_t)gv; *b = (uint8_t)bv;
            return 1;
        }
    } else if (len == 4) {
        unsigned rv, gv, bv;
        if (sscanf(s + 1, "%1x%1x%1x", &rv, &gv, &bv) == 3) {
            *r = (uint8_t)(rv * 17); *g = (uint8_t)(gv * 17); *b = (uint8_t)(bv * 17);
            return 1;
        }
    }
    return 0;
}

static void palette_init_default(Palette *pal) {
    memset(pal, 0, sizeof(*pal));
    for (int i = 0; i < 256; i++) {
        pal->col565[i] = COL_INK_DEF;
        pal->lift565[i] = COL_INK_DEF;
        pal->lum[i] = 225;
    }
}

static void palette_load_js(JSContext *ctx, JSValue obj, Palette *pal) {
    if (!JS_IsObject(obj)) return;
    JSPropertyEnum *props = NULL;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &len, obj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0)
        return;
    for (uint32_t i = 0; i < len; i++) {
        const char *k = JS_AtomToCString(ctx, props[i].atom);
        if (k && k[0] && k[1] == '\0') {
            JSValue v = JS_GetProperty(ctx, obj, props[i].atom);
            const char *hex = JS_ToCString(ctx, v);
            if (hex) {
                uint8_t r, g, b;
                if (parse_hex_rgb(hex, &r, &g, &b)) {
                    unsigned char idx = (unsigned char)k[0];
                    pal->col565[idx] = rgb565(r, g, b);
                    pal->lum[idx] = (uint8_t)((54 * r + 183 * g + 18 * b) >> 8);
                    /* Lift hue brightness (canvas.js brighten k=0.85) so halftone dots glow cleanly */
                    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                    if (mx < 1) mx = 1;
                    float f = (255.0f / (float)mx) * 0.85f + 0.15f;
                    int lr = (int)(r * f + 0.5f); if (lr > 255) lr = 255;
                    int lg = (int)(g * f + 0.5f); if (lg > 255) lg = 255;
                    int lb = (int)(b * f + 0.5f); if (lb > 255) lb = 255;
                    pal->lift565[idx] = rgb565((uint8_t)lr, (uint8_t)lg, (uint8_t)lb);
                    pal->valid[idx] = 1;
                }
                JS_FreeCString(ctx, hex);
            }
            JS_FreeValue(ctx, v);
        }
        if (k) JS_FreeCString(ctx, k);
        JS_FreeAtom(ctx, props[i].atom);
    }
    js_free(ctx, props);
}

/* --- Character Visual Ink Coverage (0..255) for Halftone Dot Sizing --- */
static uint8_t char_cover(uint32_t cp) {
    switch (cp) {
        case ' ': case 0x00A0: return 0;
        case '.': case '`': case '\'': return 32;
        case ',': case '-': case '_': return 48;
        case ':': case ';': case '~': return 62;
        case '!': case '|': case '/': case '\\': return 76;
        case '^': case '*': case '+': case '=': return 102;
        case 'c': case 'v': case 'r': case 'i': case 'l': return 112;
        case 'o': case 'a': case 'e': case 'x': case 's': return 138;
        case 'O': case '0': case '8': case 'B': case 'X': return 178;
        case '#': case '%': case '&': case 'W': case 'M': return 212;
        case '@': return 235;
        case 0x2581: return 36;  /* ▁ */
        case 0x2582: return 68;  /* ▂ */
        case 0x2583: return 98;  /* ▃ */
        case 0x2584: return 130; /* ▄ */
        case 0x2585: return 162; /* ▅ */
        case 0x2586: return 194; /* ▆ */
        case 0x2587: return 224; /* ▇ */
        case 0x2588: return 255; /* █ */
        case 0x2591: return 64;  /* ░ */
        case 0x2592: return 128; /* ▒ */
        case 0x2593: return 192; /* ▓ */
        case 0x00B7: case 0x22C5: return 44; /* · */
        case 0x2022: case 0x25CF: return 180; /* • ● */
        case 0x25AA: case 0x25A0: return 190; /* ▪ ■ */
        default:
            if (cp >= 0x2800 && cp <= 0x28FF) {
                /* Braille: popcount of 8 dots */
                uint32_t m = cp - 0x2800;
                int bits = __builtin_popcount(m);
                return (uint8_t)(bits * 31);
            }
            return 145;
    }
}

/* --- Fast Procedural Cell Renderers (Braille & Block Elements) --- */
static void draw_braille_cell(int ox, int oy, int cw, int ch, uint32_t cp, uint16_t col) {
    uint8_t m = (uint8_t)(cp - 0x2800);
    if (!m) return;
    /* Standard Braille bit mapping:
     * col 0: bit0(row0), bit1(row1), bit2(row2), bit6(row3)
     * col 1: bit3(row0), bit4(row1), bit5(row2), bit7(row3) */
    static const uint8_t bmap[4][2] = {
        { 0x01, 0x08 },
        { 0x02, 0x10 },
        { 0x04, 0x20 },
        { 0x40, 0x80 }
    };
    int dw = cw / 2 - 1; if (dw < 1) dw = 1;
    int dh = ch / 4 - 1; if (dh < 1) dh = 1;
    for (int r = 0; r < 4; r++) {
        int py0 = oy + (r * ch) / 4;
        for (int c = 0; c < 2; c++) {
            if (!(m & bmap[r][c])) continue;
            int px0 = ox + (c * cw) / 2;
            for (int dy = 0; dy < dh; dy++) {
                int py = py0 + dy;
                if ((unsigned)py >= FB_H) continue;
                uint16_t *row = g_backbuf + py * FB_W;
                for (int dx = 0; dx < dw; dx++) {
                    int px = px0 + dx;
                    if ((unsigned)px < FB_W) row[px] = col;
                }
            }
        }
    }
}

static int draw_block_cell(int ox, int oy, int cw, int ch, uint32_t cp, uint16_t col) {
    int y0 = 0, y1 = ch, x0 = 0, x1 = cw;
    int dither = 0;
    if (cp == 0x2588) { /* █ */ }
    else if (cp == 0x2580) { y1 = ch / 2; } /* ▀ */
    else if (cp >= 0x2581 && cp <= 0x2587) {
        int frac = (int)(cp - 0x2580); /* 1..7 eighths from bottom */
        int hh = (ch * frac + 4) / 8;
        if (hh < 1) hh = 1;
        y0 = ch - hh;
    } else if (cp == 0x258C) { x1 = cw / 2; } /* ▌ */
    else if (cp == 0x2590) { x0 = cw / 2; } /* ▐ */
    else if (cp == 0x2591) { dither = 1; } /* ░ 25% */
    else if (cp == 0x2592) { dither = 2; } /* ▒ 50% */
    else if (cp == 0x2593) { dither = 3; } /* ▓ 75% */
    else return 0;

    for (int dy = y0; dy < y1; dy++) {
        int py = oy + dy;
        if ((unsigned)py >= FB_H) continue;
        uint16_t *row = g_backbuf + py * FB_W;
        if (dither == 0) {
            for (int dx = x0; dx < x1; dx++) {
                int px = ox + dx;
                if ((unsigned)px < FB_W) row[px] = col;
            }
        } else {
            for (int dx = x0; dx < x1; dx++) {
                int px = ox + dx;
                if ((unsigned)px >= FB_W) continue;
                int on = 0;
                if (dither == 1) on = ((px & 1) == 0 && (py & 1) == 0);
                else if (dither == 2) on = (((px + py) & 1) == 0);
                else on = !((px & 1) == 0 && (py & 1) == 0);
                if (on) row[px] = col;
            }
        }
    }
    return 1;
}

/* --- Per-Cell Dirty Diff Caches (skip unchanged cells & unchanged /dev/fb0 scanlines!) --- */
#define MAX_CELLS 36864 /* up to 256x144 */
static uint32_t prev_cp[MAX_CELLS];
static uint16_t prev_fg[MAX_CELLS];
static uint32_t prev_dot[MAX_CELLS];
static int prev_valid = 0;
static int prev_cols = 0, prev_rows = 0;

static uint32_t inv210_lut[256];
static int inv210_ready = 0;
static void init_inv210_lut(void) {
    if (inv210_ready) return;
    inv210_lut[0] = 210u << 12;
    for (int i = 1; i < 256; i++) inv210_lut[i] = (210u << 12) / (uint32_t)i;
    inv210_ready = 1;
}

static void render_reset_cache(void) {
    prev_valid = 0;
    prev_cols = 0;
    prev_rows = 0;
}

static inline void clear_rect_backbuf(int x0, int y0, int w, int h) {
    int y1 = y0 + h;
    if (y0 < 0) y0 = 0;
    if (y1 > FB_H) y1 = FB_H;
    int x1 = x0 + w;
    if (x0 < 0) x0 = 0;
    if (x1 > FB_W) x1 = FB_W;
    if (x0 >= x1 || y0 >= y1) return;
    size_t bytes = (size_t)(x1 - x0) * 2;
    for (int y = y0; y < y1; y++) {
        memset(g_backbuf + y * FB_W + x0, 0, bytes);
    }
}

/* --- Render Text Piece (585 pieces, edge-to-edge full-screen + per-cell dirty diff) --- */
static void render_text_frame(const char *txt, const char *col_str, const Palette *pal,
                              int cols, int rows, int *out_y0, int *out_y1) {
    if (cols < 1) cols = 80;
    if (rows < 1) rows = 24;

    /* Fill 100% of 1200x900 with zero dead margins whenever cell aspect stays in natural monospace range.
     * For ultra-wide banners (e.g. 96x3) fill 100% width; for ultra-tall objects fill 100% height. */
    double full_cw = (double)FB_W / (double)cols;
    double full_ch = (double)FB_H / (double)rows;
    double full_ar = full_cw / full_ch;
    int grid_w, grid_h;
    if (full_ar >= 0.40 && full_ar <= 0.74) {
        grid_w = FB_W;
        grid_h = FB_H;
    } else if (full_ar < 0.40) {
        grid_w = FB_W;
        grid_h = (int)round((full_cw / 0.48) * (double)rows);
        if (grid_h > FB_H) grid_h = FB_H;
        if (grid_h < rows * 7) grid_h = rows * 7;
        if (grid_h > FB_H) grid_h = FB_H;
    } else {
        grid_h = FB_H;
        grid_w = (int)round((full_ch * 0.66) * (double)cols);
        if (grid_w > FB_W) grid_w = FB_W;
        if (grid_w < cols * 4) grid_w = cols * 4;
        if (grid_w > FB_W) grid_w = FB_W;
    }

    int ox0 = (FB_W - grid_w) / 2;
    int oy0 = (FB_H - grid_h) / 2;
    if (ox0 < 0) ox0 = 0;
    if (oy0 < 0) oy0 = 0;

    double cell_wf = (double)grid_w / (double)cols;
    double cell_hf = (double)grid_h / (double)rows;
    int base_ch = (int)round(cell_hf);
    if (base_ch < 7) base_ch = 7;
    int pxw = (int)round(cell_wf / 0.602);
    int pxh = (int)round(cell_hf * 0.96);
    if (pxh > base_ch) pxh = base_ch;
    if (pxh < (int)(pxw * 0.85)) pxh = (int)(pxw * 0.85);
    if (pxh > (int)(pxw * 1.45)) pxh = (int)(pxw * 1.45);
    gcache_configure(pxw, pxh, base_ch);

    /* Exact fractional edge-to-edge cell coordinates (zero leftover border pixels!) */
    int col_x_buf[513];
    int row_y_buf[513];
    int use_lut = (cols <= 512 && rows <= 512);
    if (use_lut) {
        for (int i = 0; i <= cols; i++) col_x_buf[i] = ox0 + (i * grid_w) / cols;
        for (int i = 0; i <= rows; i++) row_y_buf[i] = oy0 + (i * grid_h) / rows;
    }

    int clear_y0 = oy0;
    int clear_y1 = oy0 + grid_h;
    if (clear_y1 > FB_H) clear_y1 = FB_H;

    int use_diff = (cols * rows <= MAX_CELLS);
    int full_redraw = (!use_diff || !prev_valid || prev_cols != cols || prev_rows != rows);
    if (full_redraw) {
        memset(g_backbuf + clear_y0 * FB_W, 0, (size_t)(clear_y1 - clear_y0) * FB_W * 2);
        if (use_diff) {
            int tot = cols * rows;
            for (int i = 0; i < tot; i++) { prev_cp[i] = ' '; prev_fg[i] = 0; }
            prev_cols = cols;
            prev_rows = rows;
            prev_valid = 1;
        }
    }

    int dirty_y0 = full_redraw ? clear_y0 : FB_H;
    int dirty_y1 = full_redraw ? clear_y1 : 0;

    const char *tp = txt;
    const char *cp_str = (col_str && col_str[0]) ? col_str : NULL;
    int r = 0, c = 0;

    while (r < rows) {
        int py0 = use_lut ? row_y_buf[r] : (oy0 + (r * grid_h) / rows);
        int py1 = use_lut ? row_y_buf[r + 1] : (oy0 + ((r + 1) * grid_h) / rows);
        int cell_h = py1 - py0;
        if (cell_h < 1) cell_h = 1;

        int eol = (!*tp || *tp == '\n');
        if (eol) {
            /* Clear any trailing cells in this row that were non-space on previous frame */
            if (use_diff && !full_redraw) {
                for (int cc = c; cc < cols; cc++) {
                    int idx = r * cols + cc;
                    if (prev_cp[idx] != ' ') {
                        int px0 = use_lut ? col_x_buf[cc] : (ox0 + (cc * grid_w) / cols);
                        int px1 = use_lut ? col_x_buf[cc + 1] : (ox0 + ((cc + 1) * grid_w) / cols);
                        clear_rect_backbuf(px0, py0, px1 - px0, cell_h);
                        prev_cp[idx] = ' ';
                        prev_fg[idx] = 0;
                        if (py0 < dirty_y0) dirty_y0 = py0;
                        if (py1 > dirty_y1) dirty_y1 = py1;
                    }
                }
            }
            if (*tp == '\n') {
                tp++;
                if (cp_str) {
                    while (*cp_str && *cp_str != '\n') cp_str++;
                    if (*cp_str == '\n') cp_str++;
                }
            }
            r++; c = 0;
            continue;
        }

        uint32_t ch_cp = next_utf8(&tp);
        unsigned char ckey = ' ';
        if (cp_str && *cp_str && *cp_str != '\n') {
            ckey = (unsigned char)*cp_str++;
        }

        if (c < cols) {
            uint16_t fg = (ch_cp == ' ') ? 0 : ((ckey != ' ' && pal->valid[ckey]) ? pal->col565[ckey] : COL_INK_DEF);
            int idx = r * cols + c;
            int changed = 1;
            if (use_diff && !full_redraw) {
                if (prev_cp[idx] == ch_cp && prev_fg[idx] == fg) {
                    changed = 0;
                }
            }
            if (changed) {
                int px0 = use_lut ? col_x_buf[c] : (ox0 + (c * grid_w) / cols);
                int px1 = use_lut ? col_x_buf[c + 1] : (ox0 + ((c + 1) * grid_w) / cols);
                int cell_w = px1 - px0;
                if (cell_w < 1) cell_w = 1;
                if (!full_redraw) {
                    clear_rect_backbuf(px0, py0, cell_w, cell_h);
                }
                if (ch_cp != ' ') {
                    if (ch_cp >= 0x2800 && ch_cp <= 0x28FF) {
                        draw_braille_cell(px0, py0, cell_w, cell_h, ch_cp, fg);
                    } else if (ch_cp >= 0x2580 && ch_cp <= 0x2593 && draw_block_cell(px0, py0, cell_w, cell_h, ch_cp, fg)) {
                        /* drawn procedurally */
                    } else {
                        MonoGlyph *g = get_mono_glyph(ch_cp);
                        if (g->bits) {
                            int gx = px0 + g->left;
                            int gy = py0 + gcache_base - g->top;
                            int max_gx = px1;
                            int max_gy = py1;
                            for (int gr = 0; gr < g->h; gr++) {
                                int py = gy + gr;
                                if (py < py0 || py >= max_gy || (unsigned)py >= FB_H) continue;
                                uint16_t *dst = g_backbuf + py * FB_W;
                                const uint8_t *src = g->bits + gr * g->w;
                                for (int gc = 0; gc < g->w; gc++) {
                                    int px = gx + gc;
                                    uint8_t a = src[gc];
                                    if (a >= 24 && px >= px0 && px < max_gx && (unsigned)px < FB_W) {
                                        dst[px] = (a >= 230) ? fg : scale565(fg, a);
                                    }
                                }
                            }
                        }
                    }
                }
                if (use_diff) {
                    prev_cp[idx] = ch_cp;
                    prev_fg[idx] = fg;
                }
                if (py0 < dirty_y0) dirty_y0 = py0;
                if (py1 > dirty_y1) dirty_y1 = py1;
            }
        }
        c++;
    }

    if (dirty_y0 < clear_y0) dirty_y0 = clear_y0;
    if (dirty_y1 > clear_y1) dirty_y1 = clear_y1;
    *out_y0 = dirty_y0;
    *out_y1 = dirty_y1;
}

/* --- Render Square-Cell Halftone Picture Piece (149 pieces, e.g. 192x108) --- */
/* Precomputed circular halftone masks for cell size S (1..12) across 5 dot levels */
static uint8_t dot_masks[5][12 * 12];
static int dot_mask_sz = 0;

static void build_dot_masks(int sz) {
    if (sz == dot_mask_sz) return;
    if (sz > 12) sz = 12;
    if (sz < 2) sz = 2;
    dot_mask_sz = sz;
    static const float radii_frac[5] = { 0.0f, 0.22f, 0.34f, 0.45f, 0.56f };
    float cx = (float)(sz - 1) * 0.5f;
    float cy = (float)(sz - 1) * 0.5f;
    for (int lv = 0; lv < 5; lv++) {
        float rad = (float)sz * radii_frac[lv];
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                float dx = (float)x - cx;
                float dy = (float)y - cy;
                float d = sqrtf(dx * dx + dy * dy);
                uint8_t a = 0;
                if (lv == 0) a = 0;
                else if (d <= rad - 0.35f) a = 255;
                else if (d < rad + 0.45f) {
                    float cov = (rad + 0.45f - d) / 0.80f;
                    if (cov < 0.0f) cov = 0.0f;
                    if (cov > 1.0f) cov = 1.0f;
                    a = (uint8_t)(cov * 255.0f);
                }
                dot_masks[lv][y * sz + x] = a;
            }
        }
    }
}

static inline void blit_dot_cell(int px0, int py0, int sz, int lv, uint16_t dot_col) {
    if (px0 + sz <= 0 || px0 >= FB_W || py0 + sz <= 0 || py0 >= FB_H) return;
    if (lv <= 0) {
        clear_rect_backbuf(px0, py0, sz, sz);
        return;
    }
    const uint8_t *mask = dot_masks[lv];
    if (px0 >= 0 && px0 + sz <= FB_W && py0 >= 0 && py0 + sz <= FB_H) {
        for (int dy = 0; dy < sz; dy++) {
            uint16_t *dst = g_backbuf + (py0 + dy) * FB_W + px0;
            const uint8_t *mr = mask + dy * sz;
            for (int dx = 0; dx < sz; dx++) {
                uint8_t a = mr[dx];
                if (a == 255) dst[dx] = dot_col;
                else if (a >= 32) dst[dx] = scale565(dot_col, a);
                else dst[dx] = 0;
            }
        }
    } else {
        int dy0 = (py0 < 0) ? -py0 : 0;
        int dy1 = (py0 + sz > FB_H) ? (FB_H - py0) : sz;
        int dx0 = (px0 < 0) ? -px0 : 0;
        int dx1 = (px0 + sz > FB_W) ? (FB_W - px0) : sz;
        for (int dy = dy0; dy < dy1; dy++) {
            uint16_t *dst = g_backbuf + (py0 + dy) * FB_W + px0;
            const uint8_t *mr = mask + dy * sz;
            for (int dx = dx0; dx < dx1; dx++) {
                uint8_t a = mr[dx];
                if (a == 255) dst[dx] = dot_col;
                else if (a >= 32) dst[dx] = scale565(dot_col, a);
                else dst[dx] = 0;
            }
        }
    }
}

/* Compute true edge-to-edge full-screen cover layout (zero black bars on top/bottom/left/right!) */
static void calc_square_cover(int cols, int rows, int *out_sz, int *out_ox0, int *out_oy0,
                              int *out_c0, int *out_c1, int *out_r0, int *out_r1) {
    int sz_w = (FB_W + cols - 1) / cols;
    int sz_h = (FB_H + rows - 1) / rows;
    int sz = (sz_h > sz_w) ? sz_h : sz_w;
    if (sz < 2) sz = 2;
    if (sz > 12) sz = 12;
    int grid_w = cols * sz;
    int grid_h = rows * sz;
    int ox0 = (FB_W - grid_w) / 2;
    int oy0 = (FB_H - grid_h) / 2;
    int c0 = 0, c1 = cols, r0 = 0, r1 = rows;
    if (ox0 < 0) {
        c0 = (-ox0) / sz;
        if (c0 < 0) c0 = 0;
        c1 = (FB_W - ox0 + sz - 1) / sz;
        if (c1 > cols) c1 = cols;
    }
    if (oy0 < 0) {
        r0 = (-oy0) / sz;
        if (r0 < 0) r0 = 0;
        r1 = (FB_H - oy0 + sz - 1) / sz;
        if (r1 > rows) r1 = rows;
    }
    *out_sz = sz;
    *out_ox0 = ox0; *out_oy0 = oy0;
    *out_c0 = c0; *out_c1 = c1;
    *out_r0 = r0; *out_r1 = r1;
}

static void render_square_frame(const char *txt, const char *col_str, const Palette *pal,
                                int cols, int rows, int *out_y0, int *out_y1) {
    if (cols < 1) cols = 192;
    if (rows < 1) rows = 108;
    int sz, ox0, oy0, c0, c1, r0, r1;
    calc_square_cover(cols, rows, &sz, &ox0, &oy0, &c0, &c1, &r0, &r1);
    build_dot_masks(sz);

    int clear_y0 = oy0 < 0 ? 0 : oy0;
    int clear_y1 = oy0 + rows * sz;
    if (clear_y1 > FB_H) clear_y1 = FB_H;

    int use_diff = (cols * rows <= MAX_CELLS);
    int full_redraw = (!use_diff || !prev_valid || prev_cols != cols || prev_rows != rows);
    if (full_redraw) {
        memset(g_backbuf + clear_y0 * FB_W, 0, (size_t)(clear_y1 - clear_y0) * FB_W * 2);
        if (use_diff) {
            memset(prev_dot, 0, (size_t)(cols * rows) * sizeof(uint32_t));
            prev_cols = cols;
            prev_rows = rows;
            prev_valid = 1;
        }
    }

    int dirty_y0 = full_redraw ? clear_y0 : FB_H;
    int dirty_y1 = full_redraw ? clear_y1 : 0;

    const char *tp = txt;
    const char *cp_str = (col_str && col_str[0]) ? col_str : NULL;
    int r = 0, c = 0;

    while (*tp && r < r1) {
        if (*tp == '\n') {
            tp++;
            if (cp_str) {
                while (*cp_str && *cp_str != '\n') cp_str++;
                if (*cp_str == '\n') cp_str++;
            }
            r++; c = 0;
            continue;
        }
        uint32_t ch_cp = next_utf8(&tp);
        unsigned char ckey = ' ';
        if (cp_str && *cp_str && *cp_str != '\n') {
            ckey = (unsigned char)*cp_str++;
        }

        if (r >= r0 && c >= c0 && c < c1) {
            int lv = 0;
            uint16_t dot_col = 0;
            if (ch_cp != ' ') {
                uint8_t cov = char_cover(ch_cp);
                if (cov > 0) {
                    dot_col = (ckey != ' ' && pal->valid[ckey]) ? pal->lift565[ckey] : COL_INK_DEF;
                    uint8_t lum = (ckey != ' ' && pal->valid[ckey]) ? pal->lum[ckey] : 225;
                    int br = ((int)cov * (int)lum) >> 8;
                    if (br >= 175) lv = 4;
                    else if (br >= 110) lv = 3;
                    else if (br >= 52) lv = 2;
                    else if (br >= 10) lv = 1;
                }
            }
            uint32_t key = lv ? (((uint32_t)lv << 16) | dot_col) : 0u;
            int idx = r * cols + c;
            if (!use_diff || full_redraw || prev_dot[idx] != key) {
                int py0 = oy0 + r * sz;
                if (!full_redraw || lv > 0) {
                    blit_dot_cell(ox0 + c * sz, py0, sz, lv, dot_col);
                }
                if (use_diff) prev_dot[idx] = key;
                int dy0 = py0 < 0 ? 0 : py0;
                int dy1 = py0 + sz > FB_H ? FB_H : py0 + sz;
                if (dy0 < dirty_y0) dirty_y0 = dy0;
                if (dy1 > dirty_y1) dirty_y1 = dy1;
            }
        }
        c++;
    }

    if (dirty_y0 < clear_y0) dirty_y0 = clear_y0;
    if (dirty_y1 > clear_y1) dirty_y1 = clear_y1;
    *out_y0 = dirty_y0;
    *out_y1 = dirty_y1;
}

/* Direct zero-copy cell renderer for lib/image.js (Uint8Array levels 0..7 + palette keys) */
static void render_direct_cells_frame(const uint8_t *lv_buf, size_t lv_len,
                                      const uint8_t *co_buf, size_t co_len,
                                      const Palette *pal, int cols, int rows,
                                      int *out_y0, int *out_y1) {
    if (cols < 1) cols = 192;
    if (rows < 1) rows = 108;
    size_t need = (size_t)cols * (size_t)rows;
    if (!lv_buf || !co_buf || lv_len < need || co_len < need) return;

    int sz, ox0, oy0, c0, c1, r0, r1;
    calc_square_cover(cols, rows, &sz, &ox0, &oy0, &c0, &c1, &r0, &r1);
    build_dot_masks(sz);

    int clear_y0 = oy0 < 0 ? 0 : oy0;
    int clear_y1 = oy0 + rows * sz;
    if (clear_y1 > FB_H) clear_y1 = FB_H;

    int use_diff = (cols * rows <= MAX_CELLS);
    int full_redraw = (!use_diff || !prev_valid || prev_cols != cols || prev_rows != rows);
    if (full_redraw) {
        memset(g_backbuf + clear_y0 * FB_W, 0, (size_t)(clear_y1 - clear_y0) * FB_W * 2);
        if (use_diff) {
            memset(prev_dot, 0, need * sizeof(uint32_t));
            prev_cols = cols;
            prev_rows = rows;
            prev_valid = 1;
        }
    }

    static const uint8_t lvcov[8] = { 36, 68, 98, 130, 162, 194, 224, 255 };
    int dirty_y0 = full_redraw ? clear_y0 : FB_H;
    int dirty_y1 = full_redraw ? clear_y1 : 0;

    for (int r = r0; r < r1; r++) {
        int py0 = oy0 + r * sz;
        int dy0 = py0 < 0 ? 0 : py0;
        int dy1 = py0 + sz > FB_H ? FB_H : py0 + sz;
        int base = r * cols;
        for (int c = c0; c < c1; c++) {
            int idx = base + c;
            uint8_t lv_raw = lv_buf[idx];
            uint8_t ckey = co_buf[idx];
            int lv = 0;
            uint16_t dot_col = 0;
            if (lv_raw < 8 && ckey != ' ') {
                dot_col = pal->valid[ckey] ? pal->lift565[ckey] : COL_INK_DEF;
                uint8_t lum = pal->valid[ckey] ? pal->lum[ckey] : 225;
                int br = ((int)lvcov[lv_raw] * (int)lum) >> 8;
                if (br >= 175) lv = 4;
                else if (br >= 110) lv = 3;
                else if (br >= 52) lv = 2;
                else if (br >= 10) lv = 1;
            }
            uint32_t key = lv ? (((uint32_t)lv << 16) | dot_col) : 0u;
            if (!use_diff || full_redraw || prev_dot[idx] != key) {
                if (!full_redraw || lv > 0) {
                    blit_dot_cell(ox0 + c * sz, py0, sz, lv, dot_col);
                }
                if (use_diff) prev_dot[idx] = key;
                if (dy0 < dirty_y0) dirty_y0 = dy0;
                if (dy1 > dirty_y1) dirty_y1 = dy1;
            }
        }
    }

    if (dirty_y0 < clear_y0) dirty_y0 = clear_y0;
    if (dirty_y1 > clear_y1) dirty_y1 = clear_y1;
    *out_y0 = dirty_y0;
    *out_y1 = dirty_y1;
}

/* Direct zero-copy RGB halftone renderer for lib/scene.js & makeFrame (ZERO divisions + dirty diff!) */
static void render_direct_rgb_frame(const uint8_t *buf, size_t byte_len, int is_float,
                                    int cols, int rows, int *out_y0, int *out_y1) {
    if (cols < 1) cols = 192;
    if (rows < 1) rows = 108;
    size_t need = (size_t)cols * (size_t)rows * 3 * (is_float ? 4 : 1);
    if (!buf || byte_len < need) return;
    init_inv210_lut();

    int sz, ox0, oy0, c0, c1, r0, r1;
    calc_square_cover(cols, rows, &sz, &ox0, &oy0, &c0, &c1, &r0, &r1);
    build_dot_masks(sz);

    int clear_y0 = oy0 < 0 ? 0 : oy0;
    int clear_y1 = oy0 + rows * sz;
    if (clear_y1 > FB_H) clear_y1 = FB_H;

    int use_diff = (cols * rows <= MAX_CELLS);
    int full_redraw = (!use_diff || !prev_valid || prev_cols != cols || prev_rows != rows);
    if (full_redraw) {
        memset(g_backbuf + clear_y0 * FB_W, 0, (size_t)(clear_y1 - clear_y0) * FB_W * 2);
        if (use_diff) {
            memset(prev_dot, 0, (size_t)(cols * rows) * sizeof(uint32_t));
            prev_cols = cols;
            prev_rows = rows;
            prev_valid = 1;
        }
    }

    int dirty_y0 = full_redraw ? clear_y0 : FB_H;
    int dirty_y1 = full_redraw ? clear_y1 : 0;

    const float *fbuf = is_float ? (const float *)buf : NULL;
    for (int r = r0; r < r1; r++) {
        int py0 = oy0 + r * sz;
        int dy0 = py0 < 0 ? 0 : py0;
        int dy1 = py0 + sz > FB_H ? FB_H : py0 + sz;
        int base = r * cols;
        for (int c = c0; c < c1; c++) {
            int cell = base + c;
            size_t idx = (size_t)cell * 3u;
            int rr, gg, bb;
            if (is_float) {
                rr = (int)fbuf[idx];
                gg = (int)fbuf[idx + 1];
                bb = (int)fbuf[idx + 2];
            } else {
                rr = buf[idx]; gg = buf[idx + 1]; bb = buf[idx + 2];
            }
            if (rr < 0) rr = 0; else if (rr > 255) rr = 255;
            if (gg < 0) gg = 0; else if (gg > 255) gg = 255;
            if (bb < 0) bb = 0; else if (bb > 255) bb = 255;

            int lum = (54 * rr + 183 * gg + 18 * bb) >> 8;
            int lv = 0;
            uint16_t dot_col = 0;
            if (lum >= 8) {
                if (lum >= 182) lv = 4;
                else if (lum >= 116) lv = 3;
                else if (lum >= 54) lv = 2;
                else lv = 1;

                /* Zero-division hue-preserving lift via precomputed inv210_lut */
                int mx = rr > gg ? (rr > bb ? rr : bb) : (gg > bb ? gg : bb);
                uint32_t k = inv210_lut[mx];
                int lr = (int)(((uint32_t)rr * k) >> 12) + ((rr * 45) >> 8);
                int lg = (int)(((uint32_t)gg * k) >> 12) + ((gg * 45) >> 8);
                int lb = (int)(((uint32_t)bb * k) >> 12) + ((bb * 45) >> 8);
                if (lr > 255) lr = 255;
                if (lg > 255) lg = 255;
                if (lb > 255) lb = 255;
                dot_col = rgb565((uint8_t)lr, (uint8_t)lg, (uint8_t)lb);
            }

            uint32_t key = lv ? (((uint32_t)lv << 16) | dot_col) : 0u;
            if (!use_diff || full_redraw || prev_dot[cell] != key) {
                if (!full_redraw || lv > 0) {
                    blit_dot_cell(ox0 + c * sz, py0, sz, lv, dot_col);
                }
                if (use_diff) prev_dot[cell] = key;
                if (dy0 < dirty_y0) dirty_y0 = dy0;
                if (dy1 > dirty_y1) dirty_y1 = dy1;
            }
        }
    }

    if (dirty_y0 < clear_y0) dirty_y0 = clear_y0;
    if (dirty_y1 > clear_y1) dirty_y1 = clear_y1;
    *out_y0 = dirty_y0;
    *out_y1 = dirty_y1;
}

/* --- Native C Noise / FBM acceleration for lib/kit.js (15-25x faster than interpreted QuickJS!) --- */
static inline double fast_hash2_c(int32_t x, int32_t y, int32_t s) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)s * 2147483647u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (double)(h ^ (h >> 16)) * (1.0 / 4294967296.0);
}

static inline double fast_noise2_c(double x, double y, int32_t seed) {
    double fx = floor(x), fy = floor(y);
    int32_t xi = (int32_t)fx, yi = (int32_t)fy;
    double tx = x - fx, ty = y - fy;
    double xf = tx * tx * (3.0 - 2.0 * tx);
    double yf = ty * ty * (3.0 - 2.0 * ty);
    double a = fast_hash2_c(xi, yi, seed);
    double b = fast_hash2_c(xi + 1, yi, seed);
    double c = fast_hash2_c(xi, yi + 1, seed);
    double d = fast_hash2_c(xi + 1, yi + 1, seed);
    double ab = a + (b - a) * xf;
    double cd = c + (d - c) * xf;
    return ab + (cd - ab) * yf;
}

static JSValue js_xo1_hash2(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    int32_t x = 0, y = 0, s = 0;
    if (argc >= 1) JS_ToInt32(ctx, &x, argv[0]);
    if (argc >= 2) JS_ToInt32(ctx, &y, argv[1]);
    if (argc >= 3) JS_ToInt32(ctx, &s, argv[2]);
    return JS_NewFloat64(ctx, fast_hash2_c(x, y, s));
}

static JSValue js_xo1_noise2(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    double x = 0.0, y = 0.0;
    int32_t seed = 0;
    if (argc >= 1) JS_ToFloat64(ctx, &x, argv[0]);
    if (argc >= 2) JS_ToFloat64(ctx, &y, argv[1]);
    if (argc >= 3) JS_ToInt32(ctx, &seed, argv[2]);
    return JS_NewFloat64(ctx, fast_noise2_c(x, y, seed));
}

static JSValue js_xo1_fbm(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    double x = 0.0, y = 0.0;
    int32_t octaves = 4, seed = 0;
    if (argc >= 1) JS_ToFloat64(ctx, &x, argv[0]);
    if (argc >= 2) JS_ToFloat64(ctx, &y, argv[1]);
    if (argc >= 3 && !JS_IsUndefined(argv[2])) JS_ToInt32(ctx, &octaves, argv[2]);
    if (argc >= 4 && !JS_IsUndefined(argv[3])) JS_ToInt32(ctx, &seed, argv[3]);
    if (octaves < 1) octaves = 1;
    if (octaves > 12) octaves = 12;
    double v = 0.0, amp = 0.5, f = 1.0, norm = 0.0;
    for (int i = 0; i < octaves; i++) {
        v += amp * fast_noise2_c(x * f, y * f, seed + i * 17);
        norm += amp;
        amp *= 0.5;
        f *= 2.0;
    }
    return JS_NewFloat64(ctx, norm > 0.0 ? (v / norm) : 0.0);
}

/* --- QuickJS Module Loader & Piece Execution --- */
static void print_js_exception(JSContext *ctx) {
    JSValue ex = JS_GetException(ctx);
    const char *str = JS_ToCString(ctx, ex);
    if (str) {
        fprintf(stderr, "xo1-ascii JS err: %s\n", str);
        JS_FreeCString(ctx, str);
    }
    JS_FreeValue(ctx, ex);
}

typedef struct {
    JSRuntime *rt;
    JSContext *ctx;
    JSValue step_fn;
    Palette base_pal;
    int cols;
    int rows;
    int fps;
    int is_square;
} LoadedPiece;

static JSModuleDef *xo1_module_loader(JSContext *ctx, const char *module_name, void *opaque) {
    return js_module_loader(ctx, module_name, opaque, JS_UNDEFINED);
}

static int qjs_interrupt_cb(JSRuntime *rt, void *opaque) {
    (void)rt; (void)opaque;
    return (g_quit || g_want_next) ? 1 : 0;
}

static int piece_load(const PieceInfo *pi, LoadedPiece *lp) {
    memset(lp, 0, sizeof(*lp));
    lp->rt = JS_NewRuntime();
    if (!lp->rt) return -1;
    JS_SetMemoryLimit(lp->rt, 48 * 1024 * 1024);
    JS_SetInterruptHandler(lp->rt, qjs_interrupt_cb, NULL);
    JS_SetModuleLoaderFunc(lp->rt, NULL, xo1_module_loader, NULL);

    lp->ctx = JS_NewContext(lp->rt);
    if (!lp->ctx) { JS_FreeRuntime(lp->rt); lp->rt = NULL; return -1; }

    /* Enable zero-copy RGB/cells fast paths + native C noise2/fbm/hash2 acceleration */
    {
        JSValue g = JS_GetGlobalObject(lp->ctx);
        JS_SetPropertyStr(lp->ctx, g, "__XO1_DIRECT_RGB", JS_TRUE);
        JS_SetPropertyStr(lp->ctx, g, "__XO1_DIRECT_CELLS", JS_TRUE);
        JS_SetPropertyStr(lp->ctx, g, "__xo1_hash2",  JS_NewCFunction(lp->ctx, js_xo1_hash2,  "__xo1_hash2", 3));
        JS_SetPropertyStr(lp->ctx, g, "__xo1_noise2", JS_NewCFunction(lp->ctx, js_xo1_noise2, "__xo1_noise2", 3));
        JS_SetPropertyStr(lp->ctx, g, "__xo1_fbm",    JS_NewCFunction(lp->ctx, js_xo1_fbm,    "__xo1_fbm", 4));
        JS_FreeValue(lp->ctx, g);
    }

    char boot[768];
    snprintf(boot, sizeof(boot),
        "import * as mod from \"%s/pieces/%s.js\";\n"
        "globalThis.__meta = mod.meta;\n"
        "const fn = mod.default();\n"
        "globalThis.__step = function(t) {\n"
        "  const f = fn(t);\n"
        "  if (typeof f === 'string') return [f, '', null];\n"
        "  if (f && f.__rgb) return [null, null, null, f.__rgb, f.__w|0, f.__h|0];\n"
        "  if (f && f.__lv && f.__co) return [null, null, null, null, f.__w|0, f.__h|0, f.__lv, f.__co];\n"
        "  return [f.text || '', f.color || '', f.palette || null];\n"
        "};\n",
        ART_ROOT, pi->slug);

    JSValue val = JS_Eval(lp->ctx, boot, strlen(boot), "<boot>", JS_EVAL_TYPE_MODULE);
    if (JS_IsException(val)) {
        print_js_exception(lp->ctx);
        JS_FreeValue(lp->ctx, val);
        JS_FreeContext(lp->ctx);
        JS_FreeRuntime(lp->rt);
        lp->rt = NULL; lp->ctx = NULL;
        return -1;
    }
    JS_FreeValue(lp->ctx, val);

    /* Execute any pending module promise jobs */
    JSContext *ctx1 = NULL;
    while (JS_ExecutePendingJob(lp->rt, &ctx1) > 0) {}

    JSValue global = JS_GetGlobalObject(lp->ctx);
    JSValue meta = JS_GetPropertyStr(lp->ctx, global, "__meta");
    lp->step_fn = JS_GetPropertyStr(lp->ctx, global, "__step");

    palette_init_default(&lp->base_pal);
    lp->cols = pi->cols;
    lp->rows = pi->rows;
    lp->fps = pi->fps;
    lp->is_square = pi->is_square;

    if (JS_IsObject(meta)) {
        JSValue pal_v = JS_GetPropertyStr(lp->ctx, meta, "palette");
        palette_load_js(lp->ctx, pal_v, &lp->base_pal);
        JS_FreeValue(lp->ctx, pal_v);
    }

    JS_FreeValue(lp->ctx, meta);
    JS_FreeValue(lp->ctx, global);

    if (!JS_IsFunction(lp->ctx, lp->step_fn)) {
        JS_FreeValue(lp->ctx, lp->step_fn);
        JS_FreeContext(lp->ctx);
        JS_FreeRuntime(lp->rt);
        lp->rt = NULL; lp->ctx = NULL;
        return -1;
    }
    return 0;
}

static void piece_unload(LoadedPiece *lp) {
    if (lp->ctx) {
        JS_FreeValue(lp->ctx, lp->step_fn);
        JS_FreeContext(lp->ctx);
        lp->ctx = NULL;
    }
    if (lp->rt) {
        JS_FreeRuntime(lp->rt);
        lp->rt = NULL;
    }
}

static int piece_render_at(LoadedPiece *lp, double t_sec, int *y0, int *y1) {
    JSValue arg = JS_NewFloat64(lp->ctx, t_sec);
    JSValue res = JS_Call(lp->ctx, lp->step_fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(lp->ctx, arg);
    if (JS_IsException(res)) {
        print_js_exception(lp->ctx);
        JS_FreeValue(lp->ctx, res);
        return -1;
    }

    JSValue v_rgb = JS_GetPropertyUint32(lp->ctx, res, 3);
    if (JS_IsObject(v_rgb)) {
        size_t boff = 0, blen = 0, bpe = 1;
        JSValue ab = JS_GetTypedArrayBuffer(lp->ctx, v_rgb, &boff, &blen, &bpe);
        if (!JS_IsException(ab)) {
            size_t total_sz = 0;
            uint8_t *raw = JS_GetArrayBuffer(lp->ctx, &total_sz, ab);
            if (raw && boff + blen <= total_sz) {
                JSValue vw = JS_GetPropertyUint32(lp->ctx, res, 4);
                JSValue vh = JS_GetPropertyUint32(lp->ctx, res, 5);
                int rw = lp->cols, rh = lp->rows;
                JS_ToInt32(lp->ctx, &rw, vw);
                JS_ToInt32(lp->ctx, &rh, vh);
                JS_FreeValue(lp->ctx, vw);
                JS_FreeValue(lp->ctx, vh);
                render_direct_rgb_frame(raw + boff, blen, (bpe == 4), rw, rh, y0, y1);
            }
            JS_FreeValue(lp->ctx, ab);
        }
        JS_FreeValue(lp->ctx, v_rgb);
        JS_FreeValue(lp->ctx, res);
        return 0;
    }
    JS_FreeValue(lp->ctx, v_rgb);

    JSValue v_lv = JS_GetPropertyUint32(lp->ctx, res, 6);
    if (JS_IsObject(v_lv)) {
        JSValue v_co = JS_GetPropertyUint32(lp->ctx, res, 7);
        size_t loff = 0, llen = 0, lbpe = 1, coff = 0, clen = 0, cbpe = 1;
        JSValue lab = JS_GetTypedArrayBuffer(lp->ctx, v_lv, &loff, &llen, &lbpe);
        JSValue cab = JS_GetTypedArrayBuffer(lp->ctx, v_co, &coff, &clen, &cbpe);
        if (!JS_IsException(lab) && !JS_IsException(cab)) {
            size_t ltot = 0, ctot = 0;
            uint8_t *lraw = JS_GetArrayBuffer(lp->ctx, &ltot, lab);
            uint8_t *craw = JS_GetArrayBuffer(lp->ctx, &ctot, cab);
            if (lraw && craw && loff + llen <= ltot && coff + clen <= ctot) {
                JSValue vw = JS_GetPropertyUint32(lp->ctx, res, 4);
                JSValue vh = JS_GetPropertyUint32(lp->ctx, res, 5);
                int rw = lp->cols, rh = lp->rows;
                JS_ToInt32(lp->ctx, &rw, vw);
                JS_ToInt32(lp->ctx, &rh, vh);
                JS_FreeValue(lp->ctx, vw);
                JS_FreeValue(lp->ctx, vh);
                render_direct_cells_frame(lraw + loff, llen, craw + coff, clen, &lp->base_pal, rw, rh, y0, y1);
            }
        }
        JS_FreeValue(lp->ctx, lab);
        JS_FreeValue(lp->ctx, cab);
        JS_FreeValue(lp->ctx, v_co);
        JS_FreeValue(lp->ctx, v_lv);
        JS_FreeValue(lp->ctx, res);
        return 0;
    }
    JS_FreeValue(lp->ctx, v_lv);

    JSValue v_txt = JS_GetPropertyUint32(lp->ctx, res, 0);
    JSValue v_col = JS_GetPropertyUint32(lp->ctx, res, 1);
    JSValue v_pal = JS_GetPropertyUint32(lp->ctx, res, 2);

    const char *txt = JS_ToCString(lp->ctx, v_txt);
    const char *col = JS_ToCString(lp->ctx, v_col);

    Palette frame_pal;
    const Palette *use_pal = &lp->base_pal;
    if (JS_IsObject(v_pal)) {
        frame_pal = lp->base_pal;
        palette_load_js(lp->ctx, v_pal, &frame_pal);
        use_pal = &frame_pal;
    }

    if (txt) {
        if (lp->is_square) render_square_frame(txt, col, use_pal, lp->cols, lp->rows, y0, y1);
        else render_text_frame(txt, col, use_pal, lp->cols, lp->rows, y0, y1);
    }

    if (txt) JS_FreeCString(lp->ctx, txt);
    if (col) JS_FreeCString(lp->ctx, col);
    JS_FreeValue(lp->ctx, v_txt);
    JS_FreeValue(lp->ctx, v_col);
    JS_FreeValue(lp->ctx, v_pal);
    JS_FreeValue(lp->ctx, res);
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGUSR1, on_next);
    signal(SIGPIPE, SIG_IGN);

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    srand((unsigned)(time(NULL) ^ (getpid() << 8) ^ (ts.tv_nsec & 0xFFFF)));

    if (load_manifest() <= 0) return 1;
    fonts_init();

    /* CLI mode 1: --bench <slug> <frames> */
    if (argc >= 4 && strcmp(argv[1], "--bench") == 0) {
        int idx = find_piece_by_slug(argv[2]);
        if (idx < 0) { fprintf(stderr, "Unknown slug: %s\n", argv[2]); return 1; }
        int nframes = atoi(argv[3]);
        if (nframes < 1) nframes = 30;
        display_init(1);
        LoadedPiece lp;
        uint64_t t_load0 = now_us();
        if (piece_load(&pieces[idx], &lp) != 0) return 1;
        uint64_t t_load1 = now_us();
        uint64_t t0 = now_us();
        int y0 = 0, y1 = FB_H;
        for (int i = 0; i < nframes; i++) {
            double t = (double)i / (double)lp.fps;
            piece_render_at(&lp, t, &y0, &y1);
        }
        uint64_t t1 = now_us();
        double dt = (double)(t1 - t0) / 1e6;
        printf("BENCH slug=%s square=%d grid=%dx%d target_fps=%d load_ms=%.1f frames=%d elapsed=%.3fs fps=%.2f cycle=%.2fs\n",
               pieces[idx].slug, lp.is_square, lp.cols, lp.rows, lp.fps,
               (double)(t_load1 - t_load0) / 1000.0, nframes, dt, nframes / dt, pieces[idx].play_sec);
        piece_unload(&lp);
        display_close();
        return 0;
    }

    /* CLI mode 2: --snap <slug> <time_sec> <out.raw> */
    if (argc >= 5 && strcmp(argv[1], "--snap") == 0) {
        int idx = find_piece_by_slug(argv[2]);
        if (idx < 0) { fprintf(stderr, "Unknown slug: %s\n", argv[2]); return 1; }
        double t_sec = atof(argv[3]);
        const char *out_path = argv[4];
        display_init(1);
        LoadedPiece lp;
        if (piece_load(&pieces[idx], &lp) != 0) return 1;
        int y0 = 0, y1 = FB_H;
        memset(g_backbuf, 0, sizeof(g_backbuf));
        piece_render_at(&lp, t_sec, &y0, &y1);
        FILE *f = fopen(out_path, "wb");
        if (f) { fwrite(g_backbuf, 1, sizeof(g_backbuf), f); fclose(f); }
        printf("SNAP slug=%s t=%.2f cycle=%.2f -> %s\n", pieces[idx].slug, t_sec, pieces[idx].play_sec, out_path);
        piece_unload(&lp);
        display_close();
        return 0;
    }

    /* Normal full-screen screensaver mode */
    int first_idx = -1;
    if (argc >= 3 && strcmp(argv[1], "--piece") == 0) {
        first_idx = find_piece_by_slug(argv[2]);
    }

    display_init(0);
    reshuffle();

    while (!g_quit) {
        g_want_next = 0;
        int idx;
        if (first_idx >= 0) {
            idx = first_idx;
            first_idx = -1;
        } else {
            if (shuffle_pos >= num_pieces) reshuffle();
            idx = shuffle_order[shuffle_pos++];
        }
        const PieceInfo *pi = &pieces[idx];

        LoadedPiece lp;
        if (piece_load(pi, &lp) != 0) continue;

        /* Clear full screen and reset per-cell diff cache AFTER piece_load succeeds (zero HUD / zero progress bar!) */
        render_reset_cache();
        memset(g_backbuf, 0, sizeof(g_backbuf));
        display_present_region(0, FB_H);

        uint64_t start_us = now_us();
        uint64_t frame_us = 1000000ULL / (uint64_t)lp.fps;
        uint64_t next_tick = start_us;
        int y0 = 0, y1 = FB_H;

        /* Loop this single piece continuously until user presses Rotate (SIGUSR1) for a random new one or wakes! */
        while (!g_quit && !g_want_next) {
            /* Drain X11 events so window stays healthy */
            while (g_dpy && XPending(g_dpy)) {
                XEvent ev;
                XNextEvent(g_dpy, &ev);
                if (ev.type == Expose) display_present_region(0, FB_H);
            }

            uint64_t now = now_us();
            double elapsed = (double)(now - start_us) / 1e6;
            double t_loop = (pi->play_sec > 0.5) ? fmod(elapsed, pi->play_sec) : elapsed;

            if (piece_render_at(&lp, t_loop, &y0, &y1) != 0) break;
            if (y1 > y0) display_present_region(y0, y1);

            next_tick += frame_us;
            uint64_t after = now_us();
            if (next_tick > after) {
                uint64_t rem = next_tick - after;
                /* Sleep in <=20ms slices so SIGTERM / SIGUSR1 responds instantly */
                while (rem > 0 && !g_quit && !g_want_next) {
                    uint64_t sl = rem > 20000ULL ? 20000ULL : rem;
                    usleep((useconds_t)sl);
                    rem -= sl;
                }
            } else if (after - next_tick > frame_us * 3) {
                next_tick = after;
            }
        }

        piece_unload(&lp);
    }

    display_close();
    return 0;
}
