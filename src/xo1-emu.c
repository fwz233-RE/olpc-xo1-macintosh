/*
 * xo1-emu.c - Ultra-lightweight Native Libretro Runner for OLPC XO-1
 *
 * Tailored for AMD Geode LX 433MHz (i586) + 1200x900 16-bit RGB565 DCON display:
 *   - Direct RGB565 XShmPutImage (zero socket copy) with exact integer scaling:
 *       GB / GBC (160x144) -> 6x = 960x864 centered
 *       GBA      (240x160) -> 5x = 1200x800 centered
 *   - Direct Linux evdev reading for XO-1 screen-bezel D-Pad & ○ □ × ✓ buttons
 *     (which X11 drops because keycodes > 255) + full laptop keyboard support
 *   - Direct ALSA S16_LE playback + clean frame pacing & Turbo fast-forward
 *   - Automatic SRAM battery save (.sav) + instant Save/Load State (F5 / F7)
 *   - Sends Chinese HUD notifications to xo1d via /run/xo1d.sock
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/input.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <alsa/asoundlib.h>

#define SCR_W 1200
#define SCR_H 900
#define CTL_SOCK_PATH "/run/xo1d.sock"
#define BIOS_DIR      "/opt/mac/roms/bios"
#define SAVE_DIR      "/opt/mac/roms/saves"

/* --- Minimal Libretro API Definitions --- */
#define RETRO_DEVICE_JOYPAD 1

#define RETRO_DEVICE_ID_JOYPAD_B      0
#define RETRO_DEVICE_ID_JOYPAD_Y      1
#define RETRO_DEVICE_ID_JOYPAD_SELECT 2
#define RETRO_DEVICE_ID_JOYPAD_START  3
#define RETRO_DEVICE_ID_JOYPAD_UP     4
#define RETRO_DEVICE_ID_JOYPAD_DOWN   5
#define RETRO_DEVICE_ID_JOYPAD_LEFT   6
#define RETRO_DEVICE_ID_JOYPAD_RIGHT  7
#define RETRO_DEVICE_ID_JOYPAD_A      8
#define RETRO_DEVICE_ID_JOYPAD_X      9
#define RETRO_DEVICE_ID_JOYPAD_L      10
#define RETRO_DEVICE_ID_JOYPAD_R      11

#define RETRO_MEMORY_SAVE_RAM 0

#define RETRO_PIXEL_FORMAT_0RGB1555 0
#define RETRO_PIXEL_FORMAT_XRGB8888 1
#define RETRO_PIXEL_FORMAT_RGB565   2

#define RETRO_ENVIRONMENT_GET_CAN_DUPE            3
#define RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY    9
#define RETRO_ENVIRONMENT_SET_PIXEL_FORMAT       10
#define RETRO_ENVIRONMENT_GET_VARIABLE           15
#define RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE    17
#define RETRO_ENVIRONMENT_GET_LOG_INTERFACE      27
#define RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY     31
#define RETRO_ENVIRONMENT_SET_GEOMETRY           37
#define RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION 52

typedef struct {
    const char *library_name;
    const char *library_version;
    const char *valid_extensions;
    bool need_fullpath;
    bool block_extract;
} retro_system_info;

typedef struct {
    unsigned base_width;
    unsigned base_height;
    unsigned max_width;
    unsigned max_height;
    float aspect_ratio;
} retro_game_geometry;

typedef struct {
    double fps;
    double sample_rate;
} retro_system_timing;

typedef struct {
    retro_game_geometry geometry;
    retro_system_timing timing;
} retro_system_av_info;

typedef struct {
    const char *path;
    const void *data;
    size_t size;
    const char *meta;
} retro_game_info;

typedef struct {
    const char *key;
    const char *value;
} retro_variable;

typedef void (*retro_log_printf_t)(int level, const char *fmt, ...);
typedef struct {
    retro_log_printf_t log;
} retro_log_callback;

typedef bool (*retro_environment_t)(unsigned cmd, void *data);
typedef void (*retro_video_refresh_t)(const void *data, unsigned width, unsigned height, size_t pitch);
typedef void (*retro_audio_sample_t)(int16_t left, int16_t right);
typedef size_t (*retro_audio_sample_batch_t)(const int16_t *data, size_t frames);
typedef void (*retro_input_poll_t)(void);
typedef int16_t (*retro_input_state_t)(unsigned port, unsigned device, unsigned index, unsigned id);

typedef struct {
    void *handle;
    void (*init)(void);
    void (*deinit)(void);
    void (*set_environment)(retro_environment_t);
    void (*set_video_refresh)(retro_video_refresh_t);
    void (*set_audio_sample)(retro_audio_sample_t);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void (*set_input_poll)(retro_input_poll_t);
    void (*set_input_state)(retro_input_state_t);
    void (*get_system_info)(retro_system_info *);
    void (*get_system_av_info)(retro_system_av_info *);
    bool (*load_game)(const retro_game_info *);
    void (*unload_game)(void);
    void (*run)(void);
    void (*reset)(void);
    size_t (*serialize_size)(void);
    bool (*serialize)(void *data, size_t size);
    bool (*unserialize)(const void *data, size_t size);
    void *(*get_memory_data)(unsigned id);
    size_t (*get_memory_size)(unsigned id);
} Core;

/* --- Global Runtime State --- */
static Core core;
static volatile sig_atomic_t g_quit = 0;

static int is_gba = 0;
static int is_p8 = 0;
static int g_bench_frames = 0;
static int g_pixel_fmt = RETRO_PIXEL_FORMAT_RGB565;
static int g_turbo = 0;
static int g_gba_lr_mode = 0; /* In GBA: 0 -> ○=Start □=Select, 1 -> ○=R □=L */
static int g_dmg_palette = 0; /* 0=Pocket Grayscale, 1=DMG Olive Green, 2=GBC/Auto */
static bool g_vars_updated = false;

static char g_rom_path[512] = "";
static char g_rom_base[192] = "";
static char g_sav_path[512] = "";
static char g_state_path[512] = "";

/* X11 + Direct /dev/fb0 mmap Video */
static Display *dpy = NULL;
static int scr_num = 0;
static Window win = 0;
static GC gc = 0;
static int fb_fd = -1;
static uint16_t *fb_map = NULL;
static XImage *ximg = NULL;
static XShmSegmentInfo shminfo;
static int use_shm = 0;
static uint16_t *fb_buf = NULL;
static unsigned vid_src_w = 0, vid_src_h = 0;
static int vid_scale = 1;
static int vid_dst_w = 0, vid_dst_h = 0;
static int vid_ox = 0, vid_oy = 0;
static uint16_t prev_src[256 * 256];
static int prev_src_valid = 0;
static uint64_t force_full_until = 0;
static int g_frame_skip_cnt = 0;

/* ALSA Audio (48kHz native dmixer blocking audio-synced engine, zero crackle!) */
#define AUDIO_OUT_RATE 48000
#define AUDIO_BATCH_FRAMES 256
static snd_pcm_t *pcm = NULL;
static snd_pcm_uframes_t audio_buf_frames = 6144;
static snd_pcm_uframes_t audio_period_frames = 1024;
static double audio_in_rate = 44100.0;
static uint32_t resamp_step = 65536;  /* 16.16 fixed-point src samples per dst sample */
static uint32_t resamp_frac = 0;
static int16_t resamp_prev_l = 0, resamp_prev_r = 0;
static int16_t audio_out_buf[AUDIO_BATCH_FRAMES * 2];
static int audio_out_len = 0;
static int audio_primed = 0;
static int audio_xruns = 0;
static int g_skip_next_video = 0;
static int g_consec_skips = 0;
static int g_audio_test_frames = 0;
static uint32_t last_sram_hash = 0;
static int sram_hash_valid = 0;

/* Input (evdev direct from XO-1 keyboard + bezel gamepad) */
static int kbd_fd = -1;
static uint8_t key_state[KEY_MAX + 1];
static int16_t joy_state[16];
static uint64_t combo_exit_since = 0;

/* --- Helpers --- */
static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

static void send_toast(const char *fmt, ...) {
    if (g_bench_frames > 0) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "toast ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg + 6, sizeof(msg) - 6, fmt, ap);
    va_end(ap);

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CTL_SOCK_PATH, sizeof(addr.sun_path) - 1);
    sendto(fd, msg, strlen(msg), MSG_DONTWAIT, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    /* Force full redraw for 2.6s so area under xo1d toast repaints cleanly after it hides */
    force_full_until = now_us() + 2600000ULL;
}

static void on_sig(int sig) {
    (void)sig;
    g_quit = 1;
}

static int find_xo1_kbd_evdev(void) {
    char path[128], name[128];
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        name[0] = '\0';
        if (fgets(name, sizeof(name), f)) {
            if (strstr(name, "AT Translated Set 2 keyboard")) {
                fclose(f);
                snprintf(path, sizeof(path), "/dev/input/event%d", i);
                return open(path, O_RDONLY | O_NONBLOCK);
            }
        }
        fclose(f);
    }
    return -1;
}

static uint32_t fnv1a_32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* --- SRAM & Save State --- */
static void load_sram(void) {
    if (!core.get_memory_data || !core.get_memory_size) return;
    size_t sz = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *ptr = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!ptr || sz == 0) return;
    FILE *f = fopen(g_sav_path, "rb");
    if (f) {
        size_t n = fread(ptr, 1, sz, f);
        (void)n;
        fclose(f);
    }
    last_sram_hash = fnv1a_32(ptr, sz);
    sram_hash_valid = 1;
}

static void save_sram(int force) {
    if (!core.get_memory_data || !core.get_memory_size) return;
    size_t sz = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *ptr = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!ptr || sz == 0) return;
    uint32_t h = fnv1a_32(ptr, sz);
    if (!force && sram_hash_valid && h == last_sram_hash) return;
    last_sram_hash = h;
    sram_hash_valid = 1;
    mkdir(SAVE_DIR, 0755);
    FILE *f = fopen(g_sav_path, "wb");
    if (!f) return;
    fwrite(ptr, 1, sz, f);
    fflush(f);
    fclose(f);
}

static void do_save_state(void) {
    if (!core.serialize_size || !core.serialize) {
        send_toast("当前核心不支持即时存档");
        return;
    }
    size_t sz = core.serialize_size();
    if (sz == 0) return;
    void *buf = malloc(sz);
    if (!buf) return;
    if (core.serialize(buf, sz)) {
        mkdir(SAVE_DIR, 0755);
        FILE *f = fopen(g_state_path, "wb");
        if (f) {
            fwrite(buf, 1, sz, f);
            fclose(f);
            send_toast("即时存档已保存（按 2 或 F7 读取）");
        }
    } else {
        send_toast("即时存档失败");
    }
    free(buf);
}

static void do_load_state(void) {
    if (!core.serialize_size || !core.unserialize) return;
    FILE *f = fopen(g_state_path, "rb");
    if (!f) {
        send_toast("还没有即时存档（按 1 或 F5 保存）");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return; }
    void *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return; }
    if (fread(buf, 1, (size_t)sz, f) == (size_t)sz && core.unserialize(buf, (size_t)sz)) {
        send_toast("已读取即时存档");
    } else {
        send_toast("读取存档失败");
    }
    free(buf);
    fclose(f);
}

/* --- Video Setup & Blit --- */
static void video_init_fb0(void) {
    fb_fd = open("/dev/fb0", O_RDWR);
    if (fb_fd >= 0) {
        void *p = mmap(NULL, SCR_W * SCR_H * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
        if (p != MAP_FAILED) {
            fb_map = (uint16_t *)p;
            return;
        }
        close(fb_fd);
        fb_fd = -1;
    }
}

static void video_free_surface(void) {
    if (fb_map) {
        munmap(fb_map, SCR_W * SCR_H * 2);
        fb_map = NULL;
    }
    if (fb_fd >= 0) {
        close(fb_fd);
        fb_fd = -1;
    }
    if (!dpy) return;
    if (ximg) {
        if (use_shm) {
            XShmDetach(dpy, &shminfo);
            XDestroyImage(ximg);
            shmdt(shminfo.shmaddr);
            shmctl(shminfo.shmid, IPC_RMID, 0);
        } else {
            ximg->data = NULL;
            XDestroyImage(ximg);
            free(fb_buf);
        }
        ximg = NULL;
        fb_buf = NULL;
        use_shm = 0;
    }
}

static void video_configure_surface(unsigned w, unsigned h) {
    if (w == 0 || h == 0) return;
    if (w == vid_src_w && h == vid_src_h && (fb_map || ximg)) return;

    vid_src_w = w;
    vid_src_h = h;
    prev_src_valid = 0;

    int sx = SCR_W / (int)w;
    int sy = SCR_H / (int)h;
    vid_scale = (sx < sy) ? sx : sy;
    if (vid_scale < 1) vid_scale = 1;

    vid_dst_w = (int)w * vid_scale;
    vid_dst_h = (int)h * vid_scale;
    vid_ox = (SCR_W - vid_dst_w) / 2;
    vid_oy = (SCR_H - vid_dst_h) / 2;

    if (!fb_map) video_init_fb0();
    if (fb_map) {
        memset(fb_map, 0, SCR_W * SCR_H * 2);
        return;
    }

    if (!dpy) return;

    /* Clear screen to pitch black once when geometry changes */
    XSetForeground(dpy, gc, BlackPixel(dpy, scr_num));
    XFillRectangle(dpy, win, gc, 0, 0, SCR_W, SCR_H);

    Visual *vis = DefaultVisual(dpy, scr_num);
    if (XShmQueryExtension(dpy)) {
        memset(&shminfo, 0, sizeof(shminfo));
        ximg = XShmCreateImage(dpy, vis, 16, ZPixmap, NULL, &shminfo,
                               (unsigned)vid_dst_w, (unsigned)vid_dst_h);
        if (ximg) {
            shminfo.shmid = shmget(IPC_PRIVATE,
                                   (size_t)ximg->bytes_per_line * (size_t)ximg->height,
                                   IPC_CREAT | 0600);
            if (shminfo.shmid >= 0) {
                shminfo.shmaddr = ximg->data = (char *)shmat(shminfo.shmid, 0, 0);
                if (shminfo.shmaddr != (char *)-1) {
                    shminfo.readOnly = False;
                    if (XShmAttach(dpy, &shminfo)) {
                        fb_buf = (uint16_t *)shminfo.shmaddr;
                        use_shm = 1;
                        XSync(dpy, False);
                        return;
                    }
                    shmdt(shminfo.shmaddr);
                }
                shmctl(shminfo.shmid, IPC_RMID, 0);
            }
            XDestroyImage(ximg);
            ximg = NULL;
        }
    }

    /* Fallback to regular XImage */
    fb_buf = (uint16_t *)calloc((size_t)vid_dst_w * (size_t)vid_dst_h, sizeof(uint16_t));
    ximg = XCreateImage(dpy, vis, 16, ZPixmap, 0, (char *)fb_buf,
                        (unsigned)vid_dst_w, (unsigned)vid_dst_h, 16, vid_dst_w * 2);
    use_shm = 0;
}

static inline uint16_t conv_pixel_to_565(const uint8_t *row, unsigned x) {
    if (g_pixel_fmt == RETRO_PIXEL_FORMAT_RGB565) {
        return ((const uint16_t *)row)[x];
    } else if (g_pixel_fmt == RETRO_PIXEL_FORMAT_XRGB8888) {
        uint32_t c = ((const uint32_t *)row)[x];
        return (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
    } else {
        /* 0RGB1555 */
        uint16_t c = ((const uint16_t *)row)[x];
        return (uint16_t)(((c & 0x7C00) << 1) | ((c & 0x03E0) << 1) | (c & 0x001F));
    }
}

static void cb_video_refresh(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data || width == 0 || height == 0) return;

    /* Dynamic video-only frameskip: if audio buffer ran low on a heavy scene, skip 1 video blit to protect audio! */
    if (g_skip_next_video) {
        g_skip_next_video = 0;
        if (g_consec_skips < 2) {
            g_consec_skips++;
            return;
        }
    }
    g_consec_skips = 0;

    /* In Turbo fast-forward, render every 3rd frame to save Geode memory bandwidth */
    if (g_turbo) {
        g_frame_skip_cnt++;
        if ((g_frame_skip_cnt % 3) != 0) return;
    }

    if (width != vid_src_w || height != vid_src_h) {
        video_configure_surface(width, height);
    }

    const int sc = vid_scale;
    const uint8_t *src_base = (const uint8_t *)data;
    const int can_diff = (width <= 256 && height <= 256 &&
                          (g_pixel_fmt == RETRO_PIXEL_FORMAT_RGB565 || g_pixel_fmt == RETRO_PIXEL_FORMAT_XRGB8888));
    const int force_all = (!prev_src_valid || (force_full_until && now_us() < force_full_until));
    if (force_full_until && now_us() >= force_full_until) {
        /* One final full repaint after toast expires, then resume dirty-row skip */
        force_full_until = 0;
        prev_src_valid = 0;
    }

    /* Fast path 1: Direct /dev/fb0 mmap with L1-cached row buffer (write-only to VRAM, ZERO VRAM reads!) */
    if (fb_map) {
        static uint16_t line_buf[SCR_W];
        const size_t dst_row_bytes = (size_t)vid_dst_w * sizeof(uint16_t);
        if (sc == 7 && width <= 256 && height <= 256) {
            /* Fast-path: PICO-8 128x128 -> 896x896 (7x exact integer!) */
            for (unsigned y = 0; y < height; y++) {
                const uint8_t *srow = src_base + y * pitch;
                uint16_t *prow = prev_src + y * width;
                uint16_t row565[256];
                if (g_pixel_fmt == RETRO_PIXEL_FORMAT_RGB565) {
                    const uint16_t *s16 = (const uint16_t *)srow;
                    if (!force_all && memcmp(s16, prow, width * 2) == 0) continue;
                    memcpy(prow, s16, width * 2);
                    uint16_t *d = line_buf;
                    for (unsigned x = 0; x < width; x++) {
                        uint16_t px = s16[x];
                        d[0]=px; d[1]=px; d[2]=px; d[3]=px; d[4]=px; d[5]=px; d[6]=px;
                        d += 7;
                    }
                } else {
                    for (unsigned x = 0; x < width; x++) row565[x] = conv_pixel_to_565(srow, x);
                    if (!force_all && memcmp(row565, prow, width * 2) == 0) continue;
                    memcpy(prow, row565, width * 2);
                    uint16_t *d = line_buf;
                    for (unsigned x = 0; x < width; x++) {
                        uint16_t px = row565[x];
                        d[0]=px; d[1]=px; d[2]=px; d[3]=px; d[4]=px; d[5]=px; d[6]=px;
                        d += 7;
                    }
                }
                uint16_t *drow = fb_map + (size_t)(vid_oy + (int)y * 7) * SCR_W + vid_ox;
                for (int r = 0; r < 7; r++) {
                    memcpy(drow + (size_t)r * SCR_W, line_buf, dst_row_bytes);
                }
            }
        } else if (g_pixel_fmt == RETRO_PIXEL_FORMAT_RGB565 && sc == 6) {
            for (unsigned y = 0; y < height; y++) {
                const uint16_t *srow = (const uint16_t *)(src_base + y * pitch);
                uint16_t *prow = prev_src + y * width;
                if (can_diff && !force_all && memcmp(srow, prow, width * 2) == 0) continue;
                if (can_diff) memcpy(prow, srow, width * 2);

                uint32_t *d32 = (uint32_t *)line_buf;
                for (unsigned x = 0; x < width; x++) {
                    uint32_t px = srow[x];
                    uint32_t pair = px | (px << 16);
                    d32[0] = pair; d32[1] = pair; d32[2] = pair;
                    d32 += 3;
                }
                uint16_t *drow = fb_map + (size_t)(vid_oy + (int)y * 6) * SCR_W + vid_ox;
                for (int r = 0; r < 6; r++) {
                    memcpy(drow + (size_t)r * SCR_W, line_buf, dst_row_bytes);
                }
            }
        } else if (g_pixel_fmt == RETRO_PIXEL_FORMAT_RGB565 && sc == 5) {
            for (unsigned y = 0; y < height; y++) {
                const uint16_t *srow = (const uint16_t *)(src_base + y * pitch);
                uint16_t *prow = prev_src + y * width;
                if (can_diff && !force_all && memcmp(srow, prow, width * 2) == 0) continue;
                if (can_diff) memcpy(prow, srow, width * 2);

                uint16_t *d = line_buf;
                for (unsigned x = 0; x < width; x++) {
                    uint16_t px = srow[x];
                    d[0] = px; d[1] = px; d[2] = px; d[3] = px; d[4] = px;
                    d += 5;
                }
                uint16_t *drow = fb_map + (size_t)(vid_oy + (int)y * 5) * SCR_W + vid_ox;
                for (int r = 0; r < 5; r++) {
                    memcpy(drow + (size_t)r * SCR_W, line_buf, dst_row_bytes);
                }
            }
        } else {
            for (unsigned y = 0; y < height; y++) {
                const uint8_t *srow = src_base + y * pitch;
                uint16_t *d = line_buf;
                for (unsigned x = 0; x < width; x++) {
                    uint16_t px = conv_pixel_to_565(srow, x);
                    for (int k = 0; k < sc; k++) *d++ = px;
                }
                uint16_t *drow = fb_map + (size_t)(vid_oy + (int)y * sc) * SCR_W + vid_ox;
                for (int r = 0; r < sc; r++) {
                    memcpy(drow + (size_t)r * SCR_W, line_buf, dst_row_bytes);
                }
            }
        }
        prev_src_valid = 1;
        return;
    }

    if (!fb_buf || !dpy) return;
    const size_t dst_row_bytes = (size_t)vid_dst_w * sizeof(uint16_t);
    for (unsigned y = 0; y < height; y++) {
        const uint8_t *srow = src_base + y * pitch;
        uint16_t *drow0 = fb_buf + (size_t)(y * (unsigned)sc) * (size_t)vid_dst_w;
        uint16_t *d = drow0;
        for (unsigned x = 0; x < width; x++) {
            uint16_t px = conv_pixel_to_565(srow, x);
            for (int k = 0; k < sc; k++) *d++ = px;
        }
        for (int r = 1; r < sc; r++) {
            memcpy(drow0 + (size_t)r * (size_t)vid_dst_w, drow0, dst_row_bytes);
        }
    }

    if (use_shm) {
        XShmPutImage(dpy, win, gc, ximg, 0, 0, vid_ox, vid_oy,
                     (unsigned)vid_dst_w, (unsigned)vid_dst_h, False);
    } else {
        XPutImage(dpy, win, gc, ximg, 0, 0, vid_ox, vid_oy,
                  (unsigned)vid_dst_w, (unsigned)vid_dst_h);
    }
    XFlush(dpy);
}

/* --- ALSA Audio (Blocking 48kHz hardware-synced, zero underruns, zero clock drift) --- */
static void audio_prime_silence(void) {
    if (!pcm) return;
    static int16_t zeros[1024 * 2];
    memset(zeros, 0, sizeof(zeros));
    /* Prime ~65% of ALSA buffer (~85ms) so CS5535 dmix starts comfortably cushioned */
    snd_pcm_uframes_t target = (audio_buf_frames * 2) / 3;
    if (target < 2048) target = 2048;
    if (target > 4096) target = 4096;
    while (target > 0) {
        snd_pcm_uframes_t chunk = (target > 1024) ? 1024 : target;
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, zeros, chunk);
        if (w <= 0) break;
        target -= (snd_pcm_uframes_t)w;
    }
}

static void audio_init(double rate) {
    if (g_bench_frames > 0) return;
    audio_in_rate = (rate >= 8000.0 && rate <= 96000.0) ? rate : 44100.0;
    resamp_step = (uint32_t)((audio_in_rate / (double)AUDIO_OUT_RATE) * 65536.0 + 0.5);
    resamp_frac = 0;
    resamp_prev_l = 0;
    resamp_prev_r = 0;
    audio_out_len = 0;
    audio_xruns = 0;
    g_consec_skips = 0;

    /* Open blocking directly on native 48000Hz dmixer (bypasses plug layer), fallback to default/plughw */
    if (snd_pcm_open(&pcm, "dmixer", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
        if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
            if (snd_pcm_open(&pcm, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
                pcm = NULL;
                return;
            }
        }
    }
    /* 140ms buffer (~6-7 periods of 1024 @ 48kHz) eliminates Geode scheduling underruns */
    if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                           2, AUDIO_OUT_RATE, 1, 140000) < 0) {
        snd_pcm_close(pcm);
        pcm = NULL;
        return;
    }
    audio_buf_frames = 6144;
    audio_period_frames = 1024;
    snd_pcm_get_params(pcm, &audio_buf_frames, &audio_period_frames);
    audio_primed = 0;
}

static void audio_flush_period(void) {
    if (!pcm || audio_out_len <= 0) { audio_out_len = 0; return; }
    const int16_t *p = audio_out_buf;
    snd_pcm_uframes_t rem = (snd_pcm_uframes_t)audio_out_len;
    while (rem > 0 && !g_quit) {
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, p, rem);
        if (w == -EPIPE) {
            audio_xruns++;
            snd_pcm_prepare(pcm);
            /* Re-prime ~42ms cushion + protect next frame with video skip */
            static int16_t z[1024 * 2];
            memset(z, 0, sizeof(z));
            snd_pcm_writei(pcm, z, 1024);
            snd_pcm_writei(pcm, z, 1024);
            g_skip_next_video = 1;
            continue;
        } else if (w == -EINTR) {
            continue;
        } else if (w < 0) {
            if (snd_pcm_recover(pcm, (int)w, 1) < 0) break;
            continue;
        }
        p += (size_t)w * 2;
        rem -= (snd_pcm_uframes_t)w;
    }
    audio_out_len = 0;

    /* Proactive audio protection: if ALSA buffer dropped below 33% filled, skip next video blit */
    snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
    snd_pcm_sframes_t low_thresh = (snd_pcm_sframes_t)((audio_buf_frames * 2) / 3);
    if (avail > low_thresh && !g_turbo) {
        g_skip_next_video = 1;
    }
}

static size_t cb_audio_batch(const int16_t *data, size_t frames) {
    if (!pcm || !data || frames == 0 || g_turbo || g_bench_frames > 0) return frames;
    if (!audio_primed) {
        snd_pcm_prepare(pcm);
        audio_prime_silence();
        audio_primed = 1;
    }

    /* Fast fixed-point 16.16 linear resampler: core rate -> native 48000Hz in 1024-frame batches */
    size_t idx = 0;
    while (idx < frames) {
        int16_t cur_l = data[idx * 2];
        int16_t cur_r = data[idx * 2 + 1];

        while (resamp_frac < 65536u) {
            int32_t f = (int32_t)(resamp_frac >> 8); /* 0..255 */
            int32_t inv = 256 - f;
            int16_t out_l = (int16_t)((resamp_prev_l * inv + cur_l * f) >> 8);
            int16_t out_r = (int16_t)((resamp_prev_r * inv + cur_r * f) >> 8);
            audio_out_buf[audio_out_len * 2]     = out_l;
            audio_out_buf[audio_out_len * 2 + 1] = out_r;
            audio_out_len++;
            if (audio_out_len >= AUDIO_BATCH_FRAMES) {
                audio_flush_period();
            }
            resamp_frac += resamp_step;
        }
        resamp_prev_l = cur_l;
        resamp_prev_r = cur_r;
        uint32_t adv = resamp_frac >> 16;
        resamp_frac &= 0xFFFFu;
        idx += adv;
    }
    return frames;
}

static void cb_audio_sample(int16_t left, int16_t right) {
    int16_t pair[2] = { left, right };
    cb_audio_batch(pair, 1);
}

/* --- Input Polling (XO-1 Bezel Gamepad + Laptop Keyboard) --- */
static void cb_input_poll(void) {
    struct input_event ev;
    while (kbd_fd >= 0 && read(kbd_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY || ev.code > KEY_MAX) continue;
        int code = ev.code;
        int val = ev.value;
        key_state[code] = (val != 0) ? 1 : 0;

        if (val == 1) {
            if (code == KEY_ESC || code == KEY_MENU || code == KEY_F12 ||
                code == KEY_PROG1 || code == KEY_CHAT) {
                g_quit = 1;
            } else if (code == KEY_F3 || code == KEY_TAB) {
                g_turbo = !g_turbo;
                audio_out_len = 0;
                if (pcm) {
                    if (g_turbo) { snd_pcm_drop(pcm); audio_primed = 0; }
                    else { snd_pcm_prepare(pcm); audio_prime_silence(); audio_primed = 1; }
                }
                send_toast(g_turbo ? "Fast-Forward: ON" : "Fast-Forward: OFF");
            } else if (code == KEY_F5 || code == KEY_1) {
                do_save_state();
            } else if (code == KEY_F7 || code == KEY_2) {
                do_load_state();
            } else if (code == KEY_F6 || code == KEY_3) {
                if (is_gba) {
                    g_gba_lr_mode = !g_gba_lr_mode;
                    send_toast(g_gba_lr_mode ? "GBA Pad: O=R / Sq=L"
                                             : "GBA Pad: O=Start / Sq=Select");
                } else {
                    g_dmg_palette = (g_dmg_palette + 1) % 3;
                    g_vars_updated = true;
                    const char *pnames[3] = {
                        "GB Palette: Pocket Gray",
                        "GB Palette: Classic DMG",
                        "GB Palette: Auto Color"
                    };
                    send_toast("%s", pnames[g_dmg_palette]);
                }
            }
        }
    }

    /* Hold Bezel ○ + □ for 0.8s to exit cleanly in folded tablet mode! */
    if (key_state[BTN_NORTH] && key_state[BTN_WEST]) {
        uint64_t now = now_us();
        if (combo_exit_since == 0) combo_exit_since = now;
        else if (now - combo_exit_since >= 800000ULL) g_quit = 1;
    } else {
        combo_exit_since = 0;
    }

    /* Combine XO-1 Screen-Bezel Gamepad + Laptop Keyboard */
    joy_state[RETRO_DEVICE_ID_JOYPAD_UP]     = (key_state[BTN_DPAD_UP]    || key_state[KEY_UP]    || key_state[KEY_W]) ? 1 : 0;
    joy_state[RETRO_DEVICE_ID_JOYPAD_DOWN]   = (key_state[BTN_DPAD_DOWN]  || key_state[KEY_DOWN]  || key_state[KEY_S]) ? 1 : 0;
    joy_state[RETRO_DEVICE_ID_JOYPAD_LEFT]   = (key_state[BTN_DPAD_LEFT]  || key_state[KEY_LEFT]  || key_state[KEY_A]) ? 1 : 0;
    joy_state[RETRO_DEVICE_ID_JOYPAD_RIGHT]  = (key_state[BTN_DPAD_RIGHT] || key_state[KEY_RIGHT] || key_state[KEY_D]) ? 1 : 0;

    /* Right Bezel: × (BTN_EAST) = A, ✓ (BTN_SOUTH) = B; Keyboard: X/K = A, Z/J = B */
    joy_state[RETRO_DEVICE_ID_JOYPAD_A] = (key_state[BTN_EAST]  || key_state[KEY_X] || key_state[KEY_K]) ? 1 : 0;
    joy_state[RETRO_DEVICE_ID_JOYPAD_B] = (key_state[BTN_SOUTH] || key_state[KEY_Z] || key_state[KEY_J]) ? 1 : 0;

    /* Start / Select / L / R */
    int kb_start  = (key_state[KEY_ENTER] || key_state[KEY_SPACE]);
    int kb_select = (key_state[KEY_BACKSPACE] || key_state[KEY_RIGHTSHIFT]);
    int kb_l      = (key_state[KEY_Q] || key_state[KEY_U]);
    int kb_r      = (key_state[KEY_E] || key_state[KEY_I]);

    if (is_gba && g_gba_lr_mode) {
        joy_state[RETRO_DEVICE_ID_JOYPAD_L]      = (key_state[BTN_WEST]  || kb_l) ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_R]      = (key_state[BTN_NORTH] || kb_r) ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_START]  = kb_start  ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_SELECT] = kb_select ? 1 : 0;
    } else {
        joy_state[RETRO_DEVICE_ID_JOYPAD_START]  = (key_state[BTN_NORTH] || kb_start)  ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_SELECT] = (key_state[BTN_WEST]  || kb_select) ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_L]      = kb_l ? 1 : 0;
        joy_state[RETRO_DEVICE_ID_JOYPAD_R]      = kb_r ? 1 : 0;
    }
}

static int16_t cb_input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
    (void)index;
    if (port != 0 || device != RETRO_DEVICE_JOYPAD) return 0;
    if (id < 16) return joy_state[id];
    return 0;
}

/* --- Libretro Environment Callback --- */
static void cb_log_dummy(int level, const char *fmt, ...) {
    (void)level; (void)fmt;
}

static bool cb_environment(unsigned cmd, void *data) {
    switch (cmd) {
        case RETRO_ENVIRONMENT_GET_CAN_DUPE:
            *(bool *)data = true;
            return true;
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
            *(const char **)data = BIOS_DIR;
            return true;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            *(const char **)data = SAVE_DIR;
            return true;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            int fmt = *(const int *)data;
            if (fmt == RETRO_PIXEL_FORMAT_RGB565 ||
                fmt == RETRO_PIXEL_FORMAT_0RGB1555 ||
                fmt == RETRO_PIXEL_FORMAT_XRGB8888) {
                g_pixel_fmt = fmt;
                return true;
            }
            return false;
        }
        case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
            *(unsigned *)data = 0;
            return true;
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: {
            retro_log_callback *cb = (retro_log_callback *)data;
            cb->log = cb_log_dummy;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_GEOMETRY: {
            const retro_game_geometry *geo = (const retro_game_geometry *)data;
            if (geo && geo->base_width > 0 && geo->base_height > 0) {
                video_configure_surface(geo->base_width, geo->base_height);
            }
            return true;
        }
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            *(bool *)data = g_vars_updated;
            g_vars_updated = false;
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            retro_variable *v = (retro_variable *)data;
            if (!v || !v->key) return false;
            /* Gambatte options (GB/GBC — valid v0.5.0 internal palette names!) */
            if (strcmp(v->key, "gambatte_gb_colorization") == 0) {
                v->value = (g_dmg_palette == 2) ? "auto" : "internal";
                return true;
            }
            if (strcmp(v->key, "gambatte_gb_internal_palette") == 0) {
                v->value = (g_dmg_palette == 1) ? "Special 1" : "GBC - Grayscale";
                return true;
            }
            if (strcmp(v->key, "gambatte_gbc_color_correction") == 0) {
                v->value = "disabled";
                return true;
            }
            if (strcmp(v->key, "gambatte_mix_frames") == 0) {
                v->value = "disabled";
                return true;
            }
            /* mGBA options (tuned for 433MHz Geode LX) */
            if (strcmp(v->key, "mgba_frameskip") == 0) {
                v->value = "auto_threshold";
                return true;
            }
            if (strcmp(v->key, "mgba_frameskip_threshold") == 0) {
                v->value = "40";
                return true;
            }
            if (strcmp(v->key, "mgba_frameskip_interval") == 0) {
                v->value = "2";
                return true;
            }
            if (strcmp(v->key, "mgba_idle_optimization") == 0) {
                v->value = "remove";
                return true;
            }
            if (strcmp(v->key, "mgba_color_correction") == 0) {
                v->value = "OFF";
                return true;
            }
            if (strcmp(v->key, "mgba_interframe_blending") == 0) {
                v->value = "OFF";
                return true;
            }
            if (strcmp(v->key, "mgba_skip_bios") == 0) {
                v->value = "ON";
                return true;
            }
            /* gpSP options (x86 dynarec for full-speed GBA on Geode LX!) */
            if (strcmp(v->key, "gpsp_drc") == 0) {
                v->value = "enabled";
                return true;
            }
            if (strcmp(v->key, "gpsp_frameskip") == 0) {
                v->value = "auto_threshold";
                return true;
            }
            if (strcmp(v->key, "gpsp_frameskip_threshold") == 0) {
                v->value = "40";
                return true;
            }
            if (strcmp(v->key, "gpsp_frameskip_interval") == 0) {
                v->value = "1";
                return true;
            }
            if (strcmp(v->key, "gpsp_color_correction") == 0) {
                v->value = "disabled";
                return true;
            }
            if (strcmp(v->key, "gpsp_bios") == 0) {
                v->value = "auto";
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* --- Load Core & ROM --- */
#define LOAD_SYM(field, sym) do { \
    *(void **)(&core.field) = dlsym(core.handle, sym); \
    if (!core.field) { fprintf(stderr, "xo1-emu: missing %s\n", sym); return -1; } \
} while (0)

static int load_core(const char *so_path) {
    core.handle = dlopen(so_path, RTLD_LAZY);
    if (!core.handle) {
        fprintf(stderr, "xo1-emu: dlopen(%s): %s\n", so_path, dlerror());
        return -1;
    }
    LOAD_SYM(init, "retro_init");
    LOAD_SYM(deinit, "retro_deinit");
    LOAD_SYM(set_environment, "retro_set_environment");
    LOAD_SYM(set_video_refresh, "retro_set_video_refresh");
    LOAD_SYM(set_audio_sample, "retro_set_audio_sample");
    LOAD_SYM(set_audio_sample_batch, "retro_set_audio_sample_batch");
    LOAD_SYM(set_input_poll, "retro_set_input_poll");
    LOAD_SYM(set_input_state, "retro_set_input_state");
    LOAD_SYM(get_system_info, "retro_get_system_info");
    LOAD_SYM(get_system_av_info, "retro_get_system_av_info");
    LOAD_SYM(load_game, "retro_load_game");
    LOAD_SYM(unload_game, "retro_unload_game");
    LOAD_SYM(run, "retro_run");
    *(void **)(&core.reset) = dlsym(core.handle, "retro_reset");
    *(void **)(&core.serialize_size) = dlsym(core.handle, "retro_serialize_size");
    *(void **)(&core.serialize) = dlsym(core.handle, "retro_serialize");
    *(void **)(&core.unserialize) = dlsym(core.handle, "retro_unserialize");
    *(void **)(&core.get_memory_data) = dlsym(core.handle, "retro_get_memory_data");
    *(void **)(&core.get_memory_size) = dlsym(core.handle, "retro_get_memory_size");
    return 0;
}

static int has_ext_ci(const char *s, const char *ext) {
    size_t ls = strlen(s), le = strlen(ext);
    if (ls < le) return 0;
    return strcasecmp(s + ls - le, ext) == 0;
}

static int gba_needs_mgba(const char *rom) {
    /* Some GBA titles (e.g. Metroid: Zero Mission BMXE/BMXJ/BMXP) hang in gpSP DRC;
     * check the standard 4-byte GBA header Game ID at offset 0xAC and route to mGBA. */
    FILE *f = fopen(rom, "rb");
    if (!f) return 0;
    char id[5] = {0};
    if (fseek(f, 0xAC, SEEK_SET) == 0 && fread(id, 1, 4, f) == 4) {
        if (memcmp(id, "BMX", 3) == 0) { fclose(f); return 1; }
    }
    fclose(f);
    return 0;
}

static void pick_default_core(const char *rom, char *out, size_t sz) {
    if (has_ext_ci(rom, ".p8.png") || has_ext_ci(rom, ".p8")) {
        is_p8 = 1;
        is_gba = 0;
        snprintf(out, sz, "/opt/mac/cores/fake08_libretro.so");
    } else if (has_ext_ci(rom, ".gba")) {
        is_gba = 1;
        is_p8 = 0;
        if (gba_needs_mgba(rom) && access("/opt/mac/cores/mgba_libretro.so", R_OK) == 0)
            snprintf(out, sz, "/opt/mac/cores/mgba_libretro.so");
        else if (access("/opt/mac/cores/gpsp_libretro.so", R_OK) == 0)
            snprintf(out, sz, "/opt/mac/cores/gpsp_libretro.so");
        else
            snprintf(out, sz, "/opt/mac/cores/mgba_libretro.so");
    } else {
        is_gba = 0;
        is_p8 = 0;
        if (access("/opt/mac/cores/gambatte_libretro.so", R_OK) == 0)
            snprintf(out, sz, "/opt/mac/cores/gambatte_libretro.so");
        else
            snprintf(out, sz, "/opt/mac/cores/mgba_libretro.so");
    }
}

static void hide_x11_cursor(Display *d, Window w) {
    static char zero[8] = {0};
    Pixmap pm = XCreateBitmapFromData(d, w, zero, 8, 8);
    XColor col;
    memset(&col, 0, sizeof(col));
    Cursor cur = XCreatePixmapCursor(d, pm, pm, &col, &col, 0, 0);
    XDefineCursor(d, w, cur);
    XFreePixmap(d, pm);
}

int main(int argc, char **argv) {
    const char *rom_arg = NULL;
    const char *core_arg = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bench") == 0 && i + 1 < argc) {
            g_bench_frames = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--audio-test") == 0 && i + 1 < argc) {
            g_audio_test_frames = atoi(argv[++i]);
        } else if (!rom_arg) {
            rom_arg = argv[i];
        } else if (!core_arg) {
            core_arg = argv[i];
        }
    }
    if (!rom_arg) {
        fprintf(stderr, "Usage: xo1-emu [--bench N] <rom.gb|gbc|gba> [core.so]\n");
        return 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    mkdir(BIOS_DIR, 0755);
    mkdir(SAVE_DIR, 0755);

    snprintf(g_rom_path, sizeof(g_rom_path), "%s", rom_arg);
    const char *slash = strrchr(g_rom_path, '/');
    snprintf(g_rom_base, sizeof(g_rom_base), "%.180s", slash ? slash + 1 : g_rom_path);
    if (has_ext_ci(g_rom_base, ".p8.png")) {
        g_rom_base[strlen(g_rom_base) - 7] = '\0';
    } else {
        char *dot = strrchr(g_rom_base, '.');
        if (dot) *dot = '\0';
    }
    snprintf(g_sav_path, sizeof(g_sav_path), "%s/%s.sav", SAVE_DIR, g_rom_base);
    snprintf(g_state_path, sizeof(g_state_path), "%s/%s.state", SAVE_DIR, g_rom_base);

    char core_path[512];
    if (core_arg) {
        is_gba = has_ext_ci(rom_arg, ".gba");
        is_p8  = (has_ext_ci(rom_arg, ".p8") || has_ext_ci(rom_arg, ".p8.png"));
        snprintf(core_path, sizeof(core_path), "%s", core_arg);
    } else {
        pick_default_core(rom_arg, core_path, sizeof(core_path));
    }

    if (load_core(core_path) != 0) return 1;

    /* Open X11 fullscreen 1200x900 16-bit RGB565 window */
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "xo1-emu: cannot open X display\n");
        return 1;
    }
    scr_num = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr_num);
    XSetWindowAttributes a;
    a.override_redirect = True;
    a.background_pixel = BlackPixel(dpy, scr_num);
    a.event_mask = ExposureMask;
    win = XCreateWindow(dpy, root, 0, 0, SCR_W, SCR_H, 0,
                        CopyFromParent, InputOutput, CopyFromParent,
                        CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    gc = XCreateGC(dpy, win, 0, NULL);
    hide_x11_cursor(dpy, win);
    XMapRaised(dpy, win);
    XSync(dpy, False);

    kbd_fd = find_xo1_kbd_evdev();

    /* Initialize Libretro Core */
    core.set_environment(cb_environment);
    core.set_video_refresh(cb_video_refresh);
    core.set_audio_sample(cb_audio_sample);
    core.set_audio_sample_batch(cb_audio_batch);
    core.set_input_poll(cb_input_poll);
    core.set_input_state(cb_input_state);
    core.init();

    retro_system_info sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    core.get_system_info(&sinfo);

    retro_game_info ginfo;
    memset(&ginfo, 0, sizeof(ginfo));
    ginfo.path = g_rom_path;
    uint8_t *rom_buf = NULL;

    if (!sinfo.need_fullpath) {
        FILE *rf = fopen(g_rom_path, "rb");
        if (!rf) {
            fprintf(stderr, "xo1-emu: cannot open ROM %s\n", g_rom_path);
            return 1;
        }
        fseek(rf, 0, SEEK_END);
        long rsz = ftell(rf);
        fseek(rf, 0, SEEK_SET);
        rom_buf = (uint8_t *)malloc((size_t)rsz);
        if (!rom_buf || fread(rom_buf, 1, (size_t)rsz, rf) != (size_t)rsz) {
            fclose(rf);
            free(rom_buf);
            fprintf(stderr, "xo1-emu: failed reading ROM\n");
            return 1;
        }
        fclose(rf);
        ginfo.data = rom_buf;
        ginfo.size = (size_t)rsz;
    }

    if (!core.load_game(&ginfo)) {
        fprintf(stderr, "xo1-emu: core rejected ROM %s\n", g_rom_path);
        free(rom_buf);
        return 1;
    }
    /* Keep rom_buf alive until unload_game() — cores like fake-08 queue cart load for first retro_run()! */

    retro_system_av_info av;
    memset(&av, 0, sizeof(av));
    core.get_system_av_info(&av);
    double target_fps = (av.timing.fps > 10.0 && av.timing.fps < 120.0) ? av.timing.fps : 59.7275;
    uint64_t frame_us = (uint64_t)(1000000.0 / target_fps);

    video_configure_surface(av.geometry.base_width, av.geometry.base_height);
    audio_init(av.timing.sample_rate);
    load_sram();

    if (g_bench_frames > 0) {
        uint64_t t0 = now_us();
        for (int i = 0; i < g_bench_frames && !g_quit; i++) {
            core.run();
        }
        uint64_t dt = now_us() - t0;
        double secs = (double)dt / 1000000.0;
        printf("BENCH core=%s rom=%s frames=%d src=%ux%u scale=%dx fb0=%d shm=%d elapsed=%.3fs fps=%.1f\n",
               sinfo.library_name ? sinfo.library_name : core_path,
               g_rom_base, g_bench_frames, vid_src_w, vid_src_h, vid_scale, fb_map ? 1 : 0, use_shm,
               secs, (double)g_bench_frames / secs);
    } else {
        if (g_audio_test_frames == 0) {
            if (is_p8) {
                send_toast("PICO-8 Ready - Power=Back / Check=O / X=X");
            } else if (is_gba) {
                send_toast("GBA Ready - Power=Back / Check=A / X=B");
            } else {
                send_toast("Game Boy Ready - Power=Back / Check=A / X=B");
            }
        }

        uint64_t next_frame = now_us();
        uint64_t test_t0 = next_frame;
        uint64_t last_autosave = next_frame;
        int ran_frames = 0;

        while (!g_quit) {
            /* Drain any X11 expose events without blocking; repaint fb0 cleanly when toast unmaps */
            while (XPending(dpy)) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                if (ev.type == Expose) prev_src_valid = 0;
            }

            core.run();
            ran_frames++;
            if (g_audio_test_frames > 0 && ran_frames >= g_audio_test_frames) {
                double secs = (double)(now_us() - test_t0) / 1000000.0;
                printf("AUDIO_TEST core=%s rom=%s frames=%d sr=%.1f buf=%lu period=%lu xruns=%d elapsed=%.3fs fps=%.2f\n",
                       sinfo.library_name ? sinfo.library_name : core_path,
                       g_rom_base, ran_frames, audio_in_rate,
                       (unsigned long)audio_buf_frames, (unsigned long)audio_period_frames,
                       audio_xruns, secs, (double)ran_frames / secs);
                break;
            }

            uint64_t now = now_us();
            if (now - last_autosave >= 60000000ULL) {
                /* Only write SRAM if game battery RAM actually changed (zero periodic SD hitches!) */
                save_sram(0);
                last_autosave = now;
            }

            if (g_turbo) {
                next_frame = now;
            } else if (pcm) {
                /* Blocking 48kHz ALSA audio naturally paces frames to hardware crystal (zero clock drift!) */
                next_frame = now;
            } else {
                /* Fallback wall-clock pacing only if ALSA failed to open */
                next_frame += frame_us;
                if (now < next_frame) {
                    uint64_t rem = next_frame - now;
                    if (rem > 1000) usleep((useconds_t)(rem - 500));
                } else if (now - next_frame > frame_us * 4) {
                    next_frame = now;
                }
            }
        }
    }

    save_sram(1);
    if (pcm) {
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
        pcm = NULL;
    }
    core.unload_game();
    free(rom_buf);
    core.deinit();
    if (core.handle) dlclose(core.handle);
    if (kbd_fd >= 0) close(kbd_fd);
    video_free_surface();
    if (dpy) {
        XDestroyWindow(dpy, win);
        XCloseDisplay(dpy);
    }
    return 0;
}
