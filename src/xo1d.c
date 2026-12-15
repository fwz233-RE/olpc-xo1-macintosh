/*
 * xo1d.c - OLPC XO-1 Hardware & 1984 Macintosh Creative Host Daemon
 *
 * Bridges XO-1 hardware to Mini vMac (1984 Macintosh) with authentic 1-bit Mac UI:
 *   - Official OLPC DCON backlight (/sys/class/backlight/dcon-bl) + reflective/freeze E-Paper mode
 *   - Dual-mode HGPK resistive 3-zone PenTablet drawing pad (/sys/devices/platform/i8042/serio1/hgpk_mode)
 *   - Live V4L2 OV7670 Atkinson-dithered 1984 Camera -> genuine MacPaint (.PNTG) HFS floppy auto-mount
 *   - Classic 1984 Mac 1-bit Frame Overlay (Battery, Wi-Fi, Clock, Actions, Photo Gallery)
 *   - FatBits cursor-following Magnifier (7-dot bar + Search key)
 *   - Landscape (600x450) <-> Portrait (450x600 CCW/CW) tablet rotation + bezel gamepad controls
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/input.h>
#include <linux/videodev2.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <png.h>

#include "xo1_font.h"
#include "xo1_shell.h"

/* Mac MKC keycodes (from Mini vMac MYOSGLUE.h) */
#define MKC_A         0x00
#define MKC_S         0x01
#define MKC_Z         0x06
#define MKC_Q         0x0C
#define MKC_W         0x0D
#define MKC_Period    0x2F
#define MKC_Command   0x37
#define MKC_Control   0x3B
#define MKC_PageUp    0x74
#define MKC_PageDown  0x79

#define DCON_BRIGHT_PATH "/sys/class/backlight/dcon-bl/brightness"
#define DCON_MONO_PATH   "/sys/devices/platform/dcon/monochrome"
#define DCON_FREEZE_PATH "/sys/devices/platform/dcon/freeze"
#define HGPK_MODE_PATH   "/sys/devices/platform/i8042/serio1/hgpk_mode"
#define BAT_CAP_PATH     "/sys/class/power_supply/olpc_battery/capacity"
#define BAT_STAT_PATH    "/sys/class/power_supply/olpc_battery/status"
#define AC_ONLINE_PATH   "/sys/class/power_supply/olpc_ac/online"
#define PHOTOS_DIR       "/opt/mac/photos"
#define SHOTS_DIR        "/opt/mac/screenshots"
#define IPC_SOCK_PATH    "/run/xo1-mac.sock"
#define CTL_SOCK_PATH    "/run/xo1d.sock"

/* --- Timing --- */
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* --- Sysfs helpers --- */
static int sysfs_read_int(const char *path, int fallback) {
    FILE *f = fopen(path, "r");
    if (!f) return fallback;
    int v = fallback;
    if (fscanf(f, "%d", &v) != 1) v = fallback;
    fclose(f);
    return v;
}

static void sysfs_read_str(const char *path, char *buf, size_t sz, const char *fallback) {
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(buf, sz, "%s", fallback); return; }
    if (!fgets(buf, (int)sz, f)) snprintf(buf, sz, "%s", fallback);
    fclose(f);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
}

static int sysfs_write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return (n > 0) ? 0 : -1;
}

static void run_bg(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

/* --- Global state --- */
static Display *dpy = NULL;
static int scr_num = 0;
static Window root_win = 0;
static GC mono_gc = 0;
static unsigned long black_px = 0, white_px = 1;

static int ipc_fd = -1;
static int ctl_fd = -1;
static pid_t mac_pid = -1;
static pid_t emu_pid = -1;
static pid_t ss_pid = -1;
static int mac_stopped = 0;
static int turbo_mode = 1; /* Default 8x smooth (matches -speed 3); Key 3 toggles 1x Classic <-> 8x Smooth */
static int cur_orient = 0; /* 0=0 deg Land, 1=90 CCW Port, 2=180 Flipped Land, 3=270 CW Port */
static int zoom_level = 0; /* 0, 2, 3, 4 */
static int last_zoom = 3;
static int epaper_mode = 0;
static int epaper_saved_bright = 10;
static int dcon_frozen = 0;
static uint64_t last_input_ms = 0;
static int cur_vol = 87;
static int cur_muted = 0;

/* Evdev fds */
static int kbd_fd = -1;
static int ebook_fd = -1;
static int mouse_fd = -1; /* passively watched for E-Paper wake */
static int pwr_fd = -1;   /* XO-1 Power Button (short press = universal Back/Exit; 4s hold = hardware EC poweroff) */
static uint64_t last_pwr_ms = 0;

/* Gamepad D-pad & bezel combo held state */
static int dpad_u = 0, dpad_d = 0, dpad_l = 0, dpad_r = 0;
static int dpad_hold_ticks = 0;
static int bezel_north_held = 0, bezel_west_held = 0;

/* Toast OSD (Modern 16-bit Chinese HUD Pill) */
#define TOAST_W 520
#define TOAST_H 52
static Window toast_win = 0;
static GC toast_gc = 0;
static uint16_t toast_fb[TOAST_W * TOAST_H];
static XImage *toast_img = NULL;
static uint64_t toast_until = 0;

#define MAX_THUMBS 4
typedef struct {
    char pntg_path[256];
    char label[32];
    uint8_t bits[16 * 96]; /* 128x96 1-bit thumbnail */
    int valid;
} PhotoThumb;
static PhotoThumb thumbs[MAX_THUMBS];
static int num_thumbs = 0;

/* Spotlight 1984 Search */
#define SPOT_W 640
#define SPOT_H 428
#define MAX_SPOT_ITEMS 160
#define MAX_SPOT_HITS  8
typedef struct {
    char kind[10];   /* CMD, PHOTO, APP, GAME, DIR, DOC */
    char title[48];
    char sub[64];
    char action[128]; /* cmd:<id> | photo:<path> | disk:<1..4> */
} SpotItem;
static SpotItem spot_items[MAX_SPOT_ITEMS];
static int num_spot_items = 0;
static int spot_hits[MAX_SPOT_ITEMS];
static int num_spot_hits = 0;
static int spot_open = 0;
static int spot_sel = 0;
static char spot_query[32] = "";
static int spot_qlen = 0;
static int spot_shift = 0;
static Window spot_win = 0;
static uint8_t spot_bits[(SPOT_W / 8) * SPOT_H];
static XImage *spot_img = NULL;

/* Camera viewfinder */
static int cam_open = 0;
static int cam_fd = -1;
static void *cam_bufs[2] = {NULL, NULL};
static size_t cam_buflens[2] = {0, 0};
static int cam_bias = 0; /* -40..+40 exposure/contrast bias */
static uint8_t cam_last_y[640 * 480];
static int cam_have_frame = 0;
static Window cam_win = 0;
#define CAM_WIN_W 656
#define CAM_WIN_H 544
static uint8_t cam_win_bits[(CAM_WIN_W / 8) * CAM_WIN_H];
static XImage *cam_win_img = NULL;

/* --- IPC to Mini vMac --- */
static void mac_send(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (ipc_fd < 0) {
        ipc_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        if (ipc_fd < 0) return;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, IPC_SOCK_PATH, sizeof(addr.sun_path) - 1);
    sendto(ipc_fd, buf, (size_t)n, MSG_DONTWAIT, (struct sockaddr *)&addr, sizeof(addr));
}

static void mac_send_combo(int mod_mkc, int key_mkc) {
    if (mod_mkc >= 0) mac_send("K %d 1", mod_mkc);
    usleep(15000);
    mac_send("K %d 1", key_mkc);
    usleep(35000);
    mac_send("K %d 0", key_mkc);
    if (mod_mkc >= 0) {
        usleep(15000);
        mac_send("K %d 0", mod_mkc);
    }
}

static void mac_double_click(int mx, int my) {
    mac_send("M %d %d 0", mx, my);
    usleep(40000);
    mac_send("M %d %d 1", mx, my);
    usleep(45000);
    mac_send("M %d %d 0", mx, my);
    usleep(55000);
    mac_send("M %d %d 1", mx, my);
    usleep(45000);
    mac_send("M %d %d 0", mx, my);
}

/* --- Mini vMac SIGSTOP / SIGCONT & E-Paper DCON Freeze / Wake --- */
static void mac_set_stopped(int stop) {
    if (mac_pid <= 0) { mac_stopped = 0; return; }
    if (stop && !mac_stopped) {
        kill(mac_pid, SIGSTOP);
        mac_stopped = 1;
    } else if (!stop && mac_stopped) {
        kill(mac_pid, SIGCONT);
        mac_stopped = 0;
    }
}

static void epaper_wake(void) {
    last_input_ms = now_ms();
    if (dcon_frozen) {
        if (!shell_is_open() && !cam_open && !spot_open && emu_pid <= 0 && ss_pid <= 0) {
            mac_set_stopped(0);
        }
        sysfs_write_str(DCON_FREEZE_PATH, "0\n");
        dcon_frozen = 0;
    }
}

/* --- Toast OSD (Classic 1984 Macintosh 1-bit Dialog Style) --- */
static void ensure_toast_win(void) {
    if (!toast_win && dpy) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = white_px;
        a.border_pixel = black_px;
        toast_win = XCreateWindow(dpy, root_win, (1200 - TOAST_W) / 2, 822, TOAST_W, TOAST_H, 0,
            CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel, &a);
        toast_gc = XCreateGC(dpy, toast_win, 0, NULL);
        toast_img = XCreateImage(dpy, DefaultVisual(dpy, scr_num), 16, ZPixmap, 0,
            (char *)toast_fb, TOAST_W, TOAST_H, 16, TOAST_W * 2);
    }
}

static void show_toast(const char *msg, int duration_ms) {
    epaper_wake();
    if (!dpy) return;
    ensure_toast_win();
    if (!shell_is_open() && emu_pid <= 0 && ss_pid <= 0) mac_send("T 1");
    shell_render_toast(toast_fb, TOAST_W, TOAST_H, msg);
    XMapRaised(dpy, toast_win);
    if (toast_img) XPutImage(dpy, toast_win, toast_gc, toast_img, 0, 0, 0, 0, TOAST_W, TOAST_H);
    XFlush(dpy);
    toast_until = now_ms() + (uint64_t)duration_ms;
}

static void show_toast_meter(int kind, const char *title, int level, int max_level,
                             const char *val_str, int duration_ms) {
    epaper_wake();
    if (!dpy) return;
    ensure_toast_win();
    if (!shell_is_open() && emu_pid <= 0 && ss_pid <= 0) mac_send("T 1");
    shell_render_toast_meter(toast_fb, TOAST_W, TOAST_H, kind, title, level, max_level, val_str);
    XMapRaised(dpy, toast_win);
    if (toast_img) XPutImage(dpy, toast_win, toast_gc, toast_img, 0, 0, 0, 0, TOAST_W, TOAST_H);
    XFlush(dpy);
    toast_until = now_ms() + (uint64_t)duration_ms;
}

static void hide_toast(void) {
    if (toast_win && toast_until > 0) {
        XUnmapWindow(dpy, toast_win);
        XFlush(dpy);
        if (!shell_is_open() && emu_pid <= 0 && ss_pid <= 0) mac_send("T 0");
    }
    toast_until = 0;
}

/* --- Official DCON Brightness & E-Paper Mode --- */
static void dcon_step_bright(int delta) {
    epaper_wake();
    int cur = sysfs_read_int(DCON_BRIGHT_PATH, 10);
    int nxt = cur + delta;
    if (nxt < 0) nxt = 0;
    if (nxt > 15) nxt = 15;
    char s[16];
    snprintf(s, sizeof(s), "%d\n", nxt);
    if (nxt > 0) {
        epaper_mode = 0;
        epaper_saved_bright = nxt;
        sysfs_write_str(DCON_MONO_PATH, "0\n");
        sysfs_write_str(DCON_BRIGHT_PATH, s);
    } else {
        epaper_mode = 0;
        sysfs_write_str(DCON_BRIGHT_PATH, "0\n");
        sysfs_write_str(DCON_MONO_PATH, "1\n");
    }
    if (shell_is_open()) {
        shell_redraw();
        return;
    }
    char vtxt[32];
    if (nxt == 0) snprintf(vtxt, sizeof(vtxt), "0/15");
    else snprintf(vtxt, sizeof(vtxt), "%d/15", nxt);
    show_toast_meter(1, nxt == 0 ? "Reflective" : "Brightness", nxt, 15, vtxt, 1300);
}

static void toggle_epaper_mode(void) {
    epaper_wake();
    int cur = sysfs_read_int(DCON_BRIGHT_PATH, 10);
    /* Always flip based on real hardware backlight state so 1 tap always toggles E-Paper <-> Backlight */
    int want_epaper = (!epaper_mode && cur > 0);
    epaper_mode = want_epaper;
    if (epaper_mode) {
        if (cur > 0) epaper_saved_bright = cur;
        else if (epaper_saved_bright <= 0) epaper_saved_bright = 12;
        sysfs_write_str(DCON_BRIGHT_PATH, "0\n");
        sysfs_write_str(DCON_MONO_PATH, "1\n");
        if (shell_is_open()) shell_redraw();
        else show_toast("E-Paper Mode: ON (Reflective)", 1400);
    } else {
        int target = (epaper_saved_bright >= 1 && epaper_saved_bright <= 15) ? epaper_saved_bright : 12;
        char s[16];
        snprintf(s, sizeof(s), "%d\n", target);
        sysfs_write_str(DCON_MONO_PATH, "0\n");
        sysfs_write_str(DCON_BRIGHT_PATH, s);
        if (shell_is_open()) shell_redraw();
        else {
            char msg[96];
            snprintf(msg, sizeof(msg), "Backlight Mode: ON (%d/15)", target);
            show_toast(msg, 1400);
        }
    }
}

/* --- ALSA Volume --- */
static void step_volume(int delta) {
    cur_vol += delta;
    if (cur_vol < 0) cur_vol = 0;
    if (cur_vol > 100) cur_vol = 100;
    cur_muted = (cur_vol == 0);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "amixer -q sset Master %d%% unmute", cur_vol);
    run_bg(cmd);
    if (shell_is_open()) {
        shell_redraw();
        return;
    }
    char vtxt[24];
    if (cur_vol == 0) snprintf(vtxt, sizeof(vtxt), "Mute");
    else snprintf(vtxt, sizeof(vtxt), "%d%%", cur_vol);
    show_toast_meter(2, "Volume", cur_vol, 100, vtxt, 1200);
}

static void toggle_mute(void) {
    cur_muted = !cur_muted;
    if (cur_muted) run_bg("amixer -q sset Master mute");
    else {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "amixer -q sset Master %d%% unmute", cur_vol);
        run_bg(cmd);
    }
}

/* --- Input device discovery --- */
static int find_evdev_by_name(const char *substr, int require_abs) {
    char path[128], name[128], caps[128];
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
        sysfs_read_str(path, name, sizeof(name), "");
        if (!strstr(name, substr)) continue;
        if (require_abs >= 0) {
            snprintf(path, sizeof(path), "/sys/class/input/event%d/device/capabilities/abs", i);
            sysfs_read_str(path, caps, sizeof(caps), "0");
            int has_abs = (strcmp(caps, "0") != 0 && caps[0] != '\0');
            if (require_abs && !has_abs) continue;
            if (!require_abs && has_abs) continue;
        }
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) return fd;
    }
    return -1;
}

/* --- Mini vMac Process Supervisor & Orientation Switching --- */
static void start_minivmac(void) {
    /* Play iconic warm F# major Mac startup chime in sync with Happy Mac! */
    run_bg("aplay -q /opt/mac/mac-chime.wav 2>/dev/null || true");
    pid_t p = fork();
    if (p == 0) {
        chdir("/opt/mac");
        if (cur_orient == 0 || cur_orient == 2) {
            setenv("XO1_ROT", (cur_orient == 2) ? "2" : "0", 1);
            execl("/opt/mac/minivmac", "minivmac", (char *)NULL);
        } else {
            setenv("XO1_ROT", (cur_orient == 3) ? "3" : "1", 1);
            execl("/opt/mac/minivmac-portrait", "minivmac-portrait", (char *)NULL);
        }
        _exit(127);
    }
    mac_pid = p;
    mac_stopped = 0;
    turbo_mode = 1;
}

static void stop_minivmac(void) {
    if (mac_pid <= 0) return;
    epaper_wake();
    mac_set_stopped(0);
    mac_send("Q");
    for (int i = 0; i < 40; i++) {
        int st = 0;
        if (waitpid(mac_pid, &st, WNOHANG) == mac_pid) {
            mac_pid = -1;
            return;
        }
        usleep(50000);
    }
    kill(mac_pid, SIGTERM);
    usleep(200000);
    waitpid(mac_pid, NULL, WNOHANG);
    mac_pid = -1;
}

static void cycle_orientation(void) {
    int prev = cur_orient;
    int next = (cur_orient + 1) & 3; /* 0 -> 1 (90) -> 2 (180) -> 3 (270) -> 0 */
    cur_orient = next;
    const char *labels[4] = {
        "Display: 0 deg (Landscape)",
        "Display: 90 deg (Portrait)",
        "Display: 180 deg (Flipped)",
        "Display: 270 deg (Portrait)"
    };
    if ((prev & 1) == (next & 1)) {
        mac_send("S %d", next);
        show_toast(labels[next], 1500);
        return;
    }
    show_toast(labels[next], 2400);
    stop_minivmac();
    start_minivmac();
    zoom_level = 0;
}

/* --- FatBits Magnifier --- */
static void set_zoom(int z) {
    if (z < 2) z = 0;
    if (z > 4) z = 4;
    zoom_level = z;
    if (z >= 2) last_zoom = z;
    mac_send("Z %d", z);
    const char *names[] = { "FatBits Magnifier: Off", "", "FatBits Magnifier: 2x", "FatBits Magnifier: 3x", "FatBits Magnifier: 4x + Grid" };
    show_toast(names[z], 1300);
}

/* --- Atkinson 1984 Dithering & MacPaint .PNTG Encoder --- */
static void atkinson_dither(const uint8_t *gray, int w, int h, int bias,
                            uint8_t *out_bits, int out_stride, int ox, int oy) {
    /* Histogram 5%-95% auto-contrast stretch */
    int hist[256] = {0};
    int total = w * h;
    for (int i = 0; i < total; i++) hist[gray[i]]++;
    int lo = 0, hi = 255, acc = 0;
    for (int i = 0; i < 256; i++) { acc += hist[i]; if (acc >= total / 20) { lo = i; break; } }
    acc = 0;
    for (int i = 255; i >= 0; i--) { acc += hist[i]; if (acc >= total / 20) { hi = i; break; } }
    if (hi - lo < 32) { lo = 0; hi = 255; }

    int16_t *buf = (int16_t *)malloc((size_t)w * (size_t)h * sizeof(int16_t));
    if (!buf) return;
    int span = hi - lo;
    for (int i = 0; i < total; i++) {
        int v = ((int)gray[i] - lo) * 255 / span + bias;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        buf[i] = (int16_t)v;
    }

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int oldv = buf[y * w + x];
            int newv = (oldv >= 128) ? 255 : 0;
            int err = (oldv - newv) / 8;
            /* 1-bit MacPaint / XYBitmap: 1 = black (newv == 0), 0 = white */
            int dx = ox + x, dy = oy + y;
            if (newv == 0) {
                out_bits[dy * out_stride + (dx >> 3)] |= (uint8_t)(0x80 >> (dx & 7));
            } else {
                out_bits[dy * out_stride + (dx >> 3)] &= (uint8_t)(~(0x80 >> (dx & 7)));
            }
            if (x + 1 < w) buf[y * w + x + 1] += err;
            if (x + 2 < w) buf[y * w + x + 2] += err;
            if (y + 1 < h) {
                if (x - 1 >= 0) buf[(y + 1) * w + x - 1] += err;
                buf[(y + 1) * w + x] += err;
                if (x + 1 < w) buf[(y + 1) * w + x + 1] += err;
            }
            if (y + 2 < h) buf[(y + 2) * w + x] += err;
        }
    }
    free(buf);
}

/* PackBits compress one 72-byte MacPaint scanline */
static size_t packbits_line(const uint8_t *in, size_t len, uint8_t *out) {
    size_t i = 0, o = 0;
    while (i < len) {
        size_t run = 1;
        while (i + run < len && in[i + run] == in[i] && run < 128) run++;
        if (run >= 3) {
            out[o++] = (uint8_t)(257 - run);
            out[o++] = in[i];
            i += run;
        } else {
            size_t lit_start = i;
            size_t lit = 0;
            while (i < len && lit < 128) {
                if (i + 2 < len && in[i] == in[i + 1] && in[i] == in[i + 2]) break;
                i++; lit++;
            }
            out[o++] = (uint8_t)(lit - 1);
            memcpy(out + o, in + lit_start, lit);
            o += lit;
        }
    }
    return o;
}

static void load_recent_thumbs(void) {
    num_thumbs = 0;
    DIR *dir = opendir(PHOTOS_DIR);
    if (!dir) return;
    char names[64][64];
    int cnt = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && cnt < 64) {
        size_t l = strlen(de->d_name);
        if (l > 5 && strcmp(de->d_name + l - 5, ".pntg") == 0) {
            snprintf(names[cnt++], 64, "%s", de->d_name);
        }
    }
    closedir(dir);
    /* Sort descending (newest first) */
    for (int i = 0; i < cnt; i++) {
        for (int j = i + 1; j < cnt; j++) {
            if (strcmp(names[i], names[j]) < 0) {
                char tmp[64]; memcpy(tmp, names[i], 64);
                memcpy(names[i], names[j], 64); memcpy(names[j], tmp, 64);
            }
        }
    }
    for (int i = 0; i < cnt && num_thumbs < MAX_THUMBS; i++) {
        PhotoThumb *t = &thumbs[num_thumbs];
        snprintf(t->pntg_path, sizeof(t->pntg_path), "%s/%s", PHOTOS_DIR, names[i]);
        char base[64];
        snprintf(base, sizeof(base), "%s", names[i]);
        char *dot = strrchr(base, '.');
        if (dot) *dot = '\0';
        snprintf(t->label, sizeof(t->label), "%.15s", base);
        char tpath[256];
        snprintf(tpath, sizeof(tpath), "%s/%s.bin", PHOTOS_DIR, base);
        FILE *f = fopen(tpath, "rb");
        if (f && fread(t->bits, 1, sizeof(t->bits), f) == sizeof(t->bits)) {
            t->valid = 1;
            num_thumbs++;
        }
        if (f) fclose(f);
    }
}

static void mount_pntg_to_mac(const char *pntg_path, const char *label) {
    char dsk[128], cmd[512];
    static int seq = 0;
    snprintf(dsk, sizeof(dsk), "/tmp/xo1-cam-%d.dsk", ++seq);
    snprintf(cmd, sizeof(cmd), "/opt/mac/pack-photo.sh '%s' '%s' '%s'", pntg_path, label, dsk);
    if (system(cmd) == 0) {
        mac_send("D %s", dsk);
        show_toast("照片软盘已挂载到 Mac 桌面", 2000);
    } else {
        show_toast("照片软盘打包失败", 1800);
    }
}

static void host_pause_mac(int pause);

/* --- V4L2 Camera Viewfinder --- */
static void cam_close_viewfinder(void) {
    if (!cam_open) return;
    if (cam_fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(cam_fd, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < 2; i++) {
            if (cam_bufs[i] && cam_bufs[i] != MAP_FAILED) munmap(cam_bufs[i], cam_buflens[i]);
            cam_bufs[i] = NULL;
        }
        close(cam_fd);
        cam_fd = -1;
    }
    if (cam_win) {
        XUnmapWindow(dpy, cam_win);
    }
    XFlush(dpy);
    cam_open = 0;
    host_pause_mac(0);
}

static void cam_draw_frame(void);

static void cam_open_viewfinder(void) {
    if (cam_open) { cam_close_viewfinder(); return; }
    epaper_wake();
    cam_fd = open("/dev/video0", O_RDWR | O_NONBLOCK);
    if (cam_fd < 0) {
        show_toast("Camera /dev/video0 Error", 1800);
        return;
    }
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 640;
    fmt.fmt.pix.height = 480;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(cam_fd, VIDIOC_S_FMT, &fmt) < 0) {
        close(cam_fd); cam_fd = -1;
        show_toast("Camera Format Error", 1800);
        return;
    }
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 2;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(cam_fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
        close(cam_fd); cam_fd = -1;
        show_toast("Camera Buffer Error", 1800);
        return;
    }
    for (unsigned i = 0; i < req.count && i < 2; i++) {
        struct v4l2_buffer qb;
        memset(&qb, 0, sizeof(qb));
        qb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        qb.memory = V4L2_MEMORY_MMAP;
        qb.index = i;
        if (ioctl(cam_fd, VIDIOC_QUERYBUF, &qb) < 0) { close(cam_fd); cam_fd = -1; return; }
        cam_buflens[i] = qb.length;
        cam_bufs[i] = mmap(NULL, qb.length, PROT_READ | PROT_WRITE, MAP_SHARED, cam_fd, qb.m.offset);
        ioctl(cam_fd, VIDIOC_QBUF, &qb);
    }
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(cam_fd, VIDIOC_STREAMON, &type) < 0) {
        cam_open = 1;
        cam_close_viewfinder();
        show_toast("Camera Stream Error", 1800);
        return;
    }

    if (!cam_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = white_px;
        a.border_pixel = black_px;
        a.event_mask = ButtonPressMask | ExposureMask;
        cam_win = XCreateWindow(dpy, root_win, (1200 - CAM_WIN_W) / 2, (900 - CAM_WIN_H) / 2,
            CAM_WIN_W, CAM_WIN_H, 0, CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(dpy, XC_left_ptr);
        XDefineCursor(dpy, cam_win, cur);
        cam_win_img = XCreateImage(dpy, DefaultVisual(dpy, scr_num), 1, XYBitmap, 0,
            (char *)cam_win_bits, CAM_WIN_W, CAM_WIN_H, 8, CAM_WIN_W / 8);
        if (cam_win_img) {
            cam_win_img->bitmap_bit_order = MSBFirst;
            cam_win_img->byte_order = MSBFirst;
        }
    }
    cam_have_frame = 0;
    cam_open = 1;
    host_pause_mac(1);
    XMapRaised(dpy, cam_win);
    cam_draw_frame();
    XFlush(dpy);
}

static void cam_draw_frame(void) {
    MonoBuf b = { cam_win_bits, CAM_WIN_W, CAM_WIN_H, CAM_WIN_W / 8 };
    mb_mac_window(&b, 0, 0, CAM_WIN_W - 4, CAM_WIN_H - 4, "Atkinson 1984 Camera");
    if (cam_have_frame) {
        atkinson_dither(cam_last_y, 640, 480, cam_bias, cam_win_bits, CAM_WIN_W / 8, 6, 38);
    } else {
        mb_str(&b, 200, 260, "Warming OV7670...", 2, 1, 0);
    }
    mb_rect(&b, 5, 37, 642, 482, 1, 1);
    /* Bottom toolbar */
    char foot[64];
    snprintf(foot, sizeof(foot), "[Space/V] Snap   [Up/Dn] Exp:%+d   [Esc] Quit", cam_bias);
    mb_str(&b, 14, 522, foot, 1, 1, 1);
    mb_mac_button(&b, 540, 519, 106, 18, "SNAP", 1);

    if (cam_win_img) XPutImage(dpy, cam_win, mono_gc, cam_win_img, 0, 0, 0, 0, CAM_WIN_W, CAM_WIN_H);
    XFlush(dpy);
}

static void cam_poll_frame(void) {
    if (!cam_open || cam_fd < 0) return;
    struct v4l2_buffer vb;
    memset(&vb, 0, sizeof(vb));
    vb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    vb.memory = V4L2_MEMORY_MMAP;
    if (ioctl(cam_fd, VIDIOC_DQBUF, &vb) < 0) return;
    const uint8_t *yuyv = (const uint8_t *)cam_bufs[vb.index];
    for (int i = 0; i < 640 * 480; i++) cam_last_y[i] = yuyv[i * 2];
    cam_have_frame = 1;
    ioctl(cam_fd, VIDIOC_QBUF, &vb);
    cam_draw_frame();
}

static void cam_snap(void) {
    if (!cam_have_frame) return;
    mkdir(PHOTOS_DIR, 0755);
    /* 1. Downscale/crop 640x480 -> 576x432 gray for MacPaint */
    static uint8_t g576[576 * 432];
    for (int y = 0; y < 432; y++) {
        int sy = (y * 480) / 432;
        for (int x = 0; x < 576; x++) {
            int sx = (x * 640) / 576;
            g576[y * 576 + x] = cam_last_y[sy * 640 + sx];
        }
    }
    /* 2. Build 576x720 1-bit MacPaint canvas (72 bytes/row), centered at y=144 */
    static uint8_t mp_bits[72 * 720];
    memset(mp_bits, 0, sizeof(mp_bits));
    MonoBuf mp = { mp_bits, 576, 720, 72 };
    mb_rect(&mp, 0, 142, 576, 436, 2, 1);
    atkinson_dither(g576, 576, 432, cam_bias, mp_bits, 72, 0, 144);
    /* Signature stamp at bottom of MacPaint page */
    time_t tt = time(NULL);
    struct tm *tm = localtime(&tt);
    char stamp[64], fname[32], pntg_path[256], bin_path[256];
    snprintf(stamp, sizeof(stamp), "XO-1 ATKINSON CAMERA  %04d-%02d-%02d %02d:%02d",
        tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min);
    mb_str(&mp, 112, 594, stamp, 1, 1, 1);

    snprintf(fname, sizeof(fname), "Photo_%02d%02d%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
    snprintf(pntg_path, sizeof(pntg_path), "%s/%s.pntg", PHOTOS_DIR, fname);
    snprintf(bin_path, sizeof(bin_path), "%s/%s.bin", PHOTOS_DIR, fname);

    /* 3. Write genuine 1984 MacPaint file (512-byte header + 720 PackBits rows) */
    FILE *f = fopen(pntg_path, "wb");
    if (f) {
        uint8_t hdr[512];
        memset(hdr, 0, sizeof(hdr));
        fwrite(hdr, 1, 512, f);
        uint8_t packed[160];
        for (int row = 0; row < 720; row++) {
            size_t pn = packbits_line(mp_bits + row * 72, 72, packed);
            fwrite(packed, 1, pn, f);
        }
        fclose(f);
    }

    /* 4. Save 128x96 1-bit thumbnail for Frame overlay */
    uint8_t g128[128 * 96], tbits[16 * 96];
    memset(tbits, 0, sizeof(tbits));
    for (int y = 0; y < 96; y++)
        for (int x = 0; x < 128; x++)
            g128[y * 128 + x] = cam_last_y[(y * 480 / 96) * 640 + (x * 640 / 128)];
    atkinson_dither(g128, 128, 96, cam_bias, tbits, 16, 0, 0);
    FILE *tf = fopen(bin_path, "wb");
    if (tf) { fwrite(tbits, 1, sizeof(tbits), tf); fclose(tf); }

    cam_close_viewfinder();
    /* Crisp mechanical SLR camera shutter sound */
    run_bg("aplay -q /opt/mac/shutter.wav 2>/dev/null || true");
    load_recent_thumbs();
    mount_pntg_to_mac(pntg_path, fname);
}

/* --- Key 3: Instant Atomic Mac Speed Toggle (1x 8MHz <-> 8x Turbo, 0ms latency) --- */
static void toggle_mac_speed(void) {
    epaper_wake();
    turbo_mode = !turbo_mode;
    mac_send("V %d", turbo_mode ? 3 : 0);
    show_toast(turbo_mode ? "Mac Speed: 8x Smooth (64MHz)" : "Mac Speed: 1x Classic (8MHz)", 1500);
}

static int count_screenshots(void) {
    int n = 0;
    DIR *d = opendir(SHOTS_DIR);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        if (l > 4 && strcmp(de->d_name + l - 4, ".png") == 0) n++;
    }
    closedir(d);
    return n;
}

/* --- Key 4: Instant Lossless PNG Screenshot (/opt/mac/screenshots/) --- */
static void take_screenshot(void) {
    epaper_wake();
    hide_toast();
    usleep(30000);
    mkdir(SHOTS_DIR, 0755);

    int fd = open("/dev/fb0", O_RDONLY);
    if (fd < 0) { show_toast("Screenshot Failed", 1500); return; }
    static uint16_t fb_buf[1200 * 900];
    size_t total = sizeof(fb_buf), got = 0;
    while (got < total) {
        ssize_t n = read(fd, ((uint8_t *)fb_buf) + got, total - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got < total) { show_toast("Screenshot Failed", 1500); return; }

    time_t tt = time(NULL);
    struct tm *tm = localtime(&tt);
    char fname[64], fpath[256];
    snprintf(fname, sizeof(fname), "mac_%04d%02d%02d_%02d%02d%02d.png",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec);
    snprintf(fpath, sizeof(fpath), "%s/%s", SHOTS_DIR, fname);

    FILE *fp = fopen(fpath, "wb");
    if (!fp) { show_toast("截屏失败：无法写入文件", 1500); return; }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_write_struct(&png, info ? &info : NULL);
        fclose(fp);
        show_toast("截屏失败：PNG 编码错误", 1500);
        return;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, 1200, 900, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 3);
    png_write_info(png, info);

    uint8_t row[1200 * 3];
    for (int y = 0; y < 900; y++) {
        const uint16_t *src = fb_buf + y * 1200;
        uint8_t *dst = row;
        for (int x = 0; x < 1200; x++) {
            uint16_t v = src[x];
            *dst++ = (uint8_t)(((v >> 11) & 0x1F) * 255 / 31);
            *dst++ = (uint8_t)(((v >> 5)  & 0x3F) * 255 / 63);
            *dst++ = (uint8_t)((v         & 0x1F) * 255 / 31);
        }
        png_write_row(png, row);
    }
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);

    run_bg("aplay -q /opt/mac/shutter.wav 2>/dev/null || true");
    int cnt = count_screenshots();
    char msg[96];
    snprintf(msg, sizeof(msg), "Screenshot Saved (%d total)", cnt);
    show_toast(msg, 1800);
}

/* --- Host Callbacks --- */
static void host_pause_mac(int pause) {
    if (pause) {
        mac_send("P 1");
        usleep(15000);
        mac_set_stopped(1);
    } else if (!cam_open && !spot_open && !shell_is_open() && emu_pid <= 0 && ss_pid <= 0) {
        mac_set_stopped(0);
        mac_send("P 0");
    }
}

static void host_launch_screensaver_piece(const char *piece_slug) {
    if (ss_pid > 0 || emu_pid > 0) return;
    epaper_wake();
    hide_toast();
    mac_send("P 1");
    usleep(15000);
    mac_set_stopped(1);

    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        if (piece_slug && piece_slug[0]) {
            execl("/opt/mac/xo1-ascii", "xo1-ascii", "--piece", piece_slug, (char *)NULL);
        } else {
            execl("/opt/mac/xo1-ascii", "xo1-ascii", (char *)NULL);
        }
        _exit(127);
    }
    if (p > 0) {
        ss_pid = p;
    } else {
        shell_open_keep_thumb();
    }
}

static void host_launch_screensaver(void) {
    host_launch_screensaver_piece(NULL);
}

static void host_launch_emu(const char *rom_path) {
    if (!rom_path || !rom_path[0]) return;
    if (emu_pid > 0) return;
    epaper_wake();
    hide_toast();
    mac_send("P 1");
    usleep(20000);
    mac_set_stopped(1);

    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        execl("/opt/mac/xo1-emu", "xo1-emu", rom_path, (char *)NULL);
        _exit(127);
    }
    if (p > 0) {
        emu_pid = p;
    } else {
        host_pause_mac(0);
    }
}

static void host_exit_to_console(void) {
    epaper_wake();
    stop_minivmac();
    sync();
    run_bg("systemd-run --quiet /opt/mac/exit-to-console.sh");
}

static void host_restart_mac(void) {
    epaper_wake();
    show_toast("Restarting Macintosh...", 2000);
    stop_minivmac();
    start_minivmac();
}

static void host_restore_games_disk(void) {
    epaper_wake();
    show_toast("Restoring All 4 Mac Disks...", 2400);
    stop_minivmac();
    if (system("/opt/mac/restore-all-disks.sh") == 0) {
        start_minivmac();
        show_toast("All 4 Mac Disks Restored!", 2200);
    } else {
        start_minivmac();
        show_toast("Disk Restore Failed", 2200);
    }
}

static int host_get_bright(void) { return sysfs_read_int(DCON_BRIGHT_PATH, 10); }
static int host_get_epaper(void) { return epaper_mode; }
static int host_get_volume(void) { return cur_vol; }
static int host_get_muted(void)  { return cur_muted; }

static void host_safe_reboot(void) {
    epaper_wake();
    stop_minivmac();
    sync();
    run_bg("systemctl reboot");
}

static void host_safe_poweroff(void) {
    epaper_wake();
    stop_minivmac();
    sync();
    run_bg("systemctl poweroff");
}

/* --- 1984 Classic Mac Spotlight Search --- */
static int ci_contains(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            i++;
        }
        if (i == nl) return 1;
    }
    return 0;
}

static void spot_add(const char *kind, const char *title, const char *sub, const char *action) {
    if (num_spot_items >= MAX_SPOT_ITEMS) return;
    SpotItem *it = &spot_items[num_spot_items++];
    snprintf(it->kind, sizeof(it->kind), "%s", kind);
    snprintf(it->title, sizeof(it->title), "%s", title);
    snprintf(it->sub, sizeof(it->sub), "%s", sub);
    snprintf(it->action, sizeof(it->action), "%s", action);
}

static void spot_reload_index(void) {
    num_spot_items = 0;
    /* Built-in XO-1 & Mac actions */
    spot_add("CMD", "ASCII Art Screensaver",  "734 animated ASCII pieces",      "cmd:ss");
    spot_add("CMD", "GB / GBA Handheld",      "Play Game Boy & GBA with bezel pad", "cmd:games");
    spot_add("CMD", "Atkinson 1984 Camera",   "Take 1-bit photo -> MacPaint",   "cmd:cam");
    spot_add("CMD", "E-Paper Reading Mode",   "Reflective + auto-freeze DCON",  "cmd:epaper");
    spot_add("CMD", "Toggle Mac Speed",       "Switch 1x (8MHz) <-> Turbo Max", "cmd:speed");
    spot_add("CMD", "Save PNG Screenshot",    "Save screen to /opt/mac/screenshots", "cmd:shot");
    spot_add("CMD", "Linux Host Shell",       "Wi-Fi, Shots, Console, Power",   "cmd:frame");
    spot_add("CMD", "Screenshot Manager",     "Preview & send PNG shots",       "cmd:shots");
    spot_add("CMD", "Touchpad Recalibrate",   "Reset & recalibrate touchpad",   "cmd:mouse");
    spot_add("CMD", "Quit Current App",       "Send Cmd+Q to exit game/app",    "cmd:quit");
    spot_add("CMD", "Close Window",           "Send Cmd+W to close window",     "cmd:close");
    spot_add("CMD", "FatBits Magnifier 4x",   "Cursor loupe with pixel grid",   "cmd:z4");
    spot_add("CMD", "FatBits Magnifier Off",  "Turn off cursor magnifier",      "cmd:z0");
    spot_add("CMD", "Rotate Screen",          "Cycle 0 / 90 / 180 / 270 deg",   "cmd:rot");

    /* Recent Atkinson photos */
    load_recent_thumbs();
    for (int i = 0; i < num_thumbs; i++) {
        char act[128];
        snprintf(act, sizeof(act), "photo:%.115s", thumbs[i].pntg_path);
        spot_add("PHOTO", thumbs[i].label, "Mount photo disk in MacPaint", act);
    }

    /* Mac apps, games, folders, docs from /opt/mac/spotlight.idx */
    FILE *f = fopen("/opt/mac/spotlight.idx", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f) && num_spot_items < MAX_SPOT_ITEMS) {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            char *p1 = strchr(line, '\t'); if (!p1) continue; *p1++ = '\0';
            char *p2 = strchr(p1, '\t');   if (!p2) continue; *p2++ = '\0';
            char *p3 = strchr(p2, '\t');   if (!p3) continue; *p3++ = '\0';
            char act[32];
            snprintf(act, sizeof(act), "disk:%s", p3);
            spot_add(line, p1, p2, act);
        }
        fclose(f);
    }
}

static void spot_filter(void) {
    num_spot_hits = 0;
    for (int i = 0; i < num_spot_items; i++) {
        if (ci_contains(spot_items[i].title, spot_query) ||
            ci_contains(spot_items[i].sub, spot_query) ||
            ci_contains(spot_items[i].kind, spot_query)) {
            spot_hits[num_spot_hits++] = i;
        }
    }
    if (spot_sel >= num_spot_hits) spot_sel = (num_spot_hits > 0) ? num_spot_hits - 1 : 0;
    if (spot_sel < 0) spot_sel = 0;
}

static void spot_draw(void) {
    if (!spot_open || !dpy) return;
    MonoBuf b = { spot_bits, SPOT_W, SPOT_H, SPOT_W / 8 };
    mb_mac_window(&b, 0, 0, SPOT_W - 4, SPOT_H - 4, "Macintosh Spotlight");

    /* Search input box */
    mb_fill(&b, 14, 46, SPOT_W - 32, 36, 0);
    mb_rect(&b, 14, 46, SPOT_W - 32, 36, 2, 1);
    mb_str(&b, 24, 56, ">", 2, 1, 1);
    char qline[40];
    snprintf(qline, sizeof(qline), "%s_", spot_query);
    mb_str(&b, 48, 56, qline, 2, 1, 1);
    if (spot_qlen == 0) {
        mb_str(&b, 80, 60, "Type: paint, frenzy, cam, pen, quit...", 1, 1, 0);
    }

    /* Results list (up to 8 visible rows, scrolled around spot_sel) */
    int start = 0;
    if (spot_sel >= MAX_SPOT_HITS) start = spot_sel - MAX_SPOT_HITS + 1;
    mb_fill(&b, 14, 90, SPOT_W - 32, 1, 1);

    if (num_spot_hits == 0) {
        mb_str(&b, 180, 210, "No matching items", 2, 1, 0);
    } else {
        for (int row = 0; row < MAX_SPOT_HITS && (start + row) < num_spot_hits; row++) {
            int idx = spot_hits[start + row];
            SpotItem *it = &spot_items[idx];
            int ry = 96 + row * 38;
            int sel = ((start + row) == spot_sel);
            if (sel) {
                mb_fill(&b, 14, ry, SPOT_W - 32, 34, 1);
            }
            int fg = sel ? 0 : 1;
            /* Tag pill [APP] / [CMD] / [GAME] */
            char tag[12];
            snprintf(tag, sizeof(tag), "[%.5s]", it->kind);
            mb_str(&b, 20, ry + 11, tag, 1, fg, 1);
            char ttl[26];
            snprintf(ttl, sizeof(ttl), "%.24s", it->title);
            mb_str(&b, 84, ry + 8, ttl, 2, fg, sel);
            /* Location / subtitle on right */
            char sub[28];
            snprintf(sub, sizeof(sub), "%.26s", it->sub);
            int sw = (int)strlen(sub) * 8;
            if (84 + (int)strlen(ttl) * 16 + 12 < SPOT_W - 24 - sw) {
                mb_str(&b, SPOT_W - 24 - sw, ry + 13, sub, 1, fg, 0);
            }
        }
    }

    /* Footer hint */
    mb_fill(&b, 14, SPOT_H - 26, SPOT_W - 32, 1, 1);
    char foot[76];
    snprintf(foot, sizeof(foot), "[Up/Dn] Select  [Enter] Open  [Esc] Close   (%d hits)", num_spot_hits);
    mb_str(&b, 20, SPOT_H - 20, foot, 1, 1, 1);

    if (spot_img) XPutImage(dpy, spot_win, mono_gc, spot_img, 0, 0, 0, 0, SPOT_W, SPOT_H);
    XFlush(dpy);
}

static void spot_close(void) {
    if (!spot_open) return;
    if (spot_win) XUnmapWindow(dpy, spot_win);
    XFlush(dpy);
    spot_open = 0;
    host_pause_mac(0);
}

static void spot_open_bar(void) {
    if (spot_open) { spot_close(); return; }
    epaper_wake();
    if (cam_open) cam_close_viewfinder();
    if (shell_is_open()) shell_close();
    if (!spot_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = white_px;
        a.border_pixel = black_px;
        a.event_mask = ButtonPressMask | ExposureMask;
        spot_win = XCreateWindow(dpy, root_win, (1200 - SPOT_W) / 2, 150,
            SPOT_W, SPOT_H, 0, CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(dpy, XC_left_ptr);
        XDefineCursor(dpy, spot_win, cur);
        spot_img = XCreateImage(dpy, DefaultVisual(dpy, scr_num), 1, XYBitmap, 0,
            (char *)spot_bits, SPOT_W, SPOT_H, 8, SPOT_W / 8);
        if (spot_img) { spot_img->bitmap_bit_order = MSBFirst; spot_img->byte_order = MSBFirst; }
    }
    spot_reload_index();
    spot_query[0] = '\0';
    spot_qlen = 0;
    spot_sel = 0;
    spot_filter();
    spot_open = 1;
    host_pause_mac(1);
    XMapRaised(dpy, spot_win);
    spot_draw();
}

static void spot_activate(int hit_pos) {
    if (hit_pos < 0 || hit_pos >= num_spot_hits) { spot_close(); return; }
    SpotItem it = spot_items[spot_hits[hit_pos]];
    spot_close();
    if (strncmp(it.action, "cmd:", 4) == 0) {
        const char *c = it.action + 4;
        if (strcmp(c, "cam") == 0) cam_open_viewfinder();
        else if (strcmp(c, "ss") == 0) host_launch_screensaver();
        else if (strcmp(c, "games") == 0) shell_open_games();
        else if (strcmp(c, "speed") == 0) toggle_mac_speed();
        else if (strcmp(c, "shot") == 0) take_screenshot();
        else if (strcmp(c, "shots") == 0) shell_open_shots();
        else if (strcmp(c, "mouse") == 0) {
            sysfs_write_str("/sys/devices/platform/i8042/serio1/recalibrate", "1\n");
            show_toast("Touchpad Recalibrated", 1500);
        }
        else if (strcmp(c, "quit") == 0) { usleep(50000); mac_send_combo(MKC_Command, MKC_Q); show_toast("Quit App (Cmd+Q)", 1200); }
        else if (strcmp(c, "close") == 0) { usleep(50000); mac_send_combo(MKC_Command, MKC_W); }
        else if (strcmp(c, "z4") == 0) set_zoom(4);
        else if (strcmp(c, "z0") == 0) set_zoom(0);
        else if (strcmp(c, "epaper") == 0) toggle_epaper_mode();
        else if (strcmp(c, "rot") == 0) cycle_orientation();
        else if (strcmp(c, "frame") == 0) shell_toggle();
    } else if (strncmp(it.action, "photo:", 6) == 0) {
        mount_pntg_to_mac(it.action + 6, it.title);
    } else if (strncmp(it.action, "disk:", 5) == 0) {
        int dno = atoi(it.action + 5);
        /* Double-click the matching disk icon on the right side of the Mac desktop */
        int dy_tbl[5] = { 50, 50, 118, 186, 254 };
        if (dno >= 1 && dno <= 4) {
            int dx = (cur_orient == 0 || cur_orient == 2) ? 562 : 412;
            usleep(60000);
            mac_double_click(dx, dy_tbl[dno]);
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "Open: %.22s", it.title);
        show_toast(msg, 2000);
    }
}

static char evdev_to_char(int code, int shift) {
    static const char *row1 = "1234567890-=";
    static const char *row2 = "qwertyuiop[]";
    static const char *row3 = "asdfghjkl;'`";
    static const char *row4 = "zxcvbnm,./";
    char c = 0;
    if (code >= KEY_1 && code <= KEY_EQUAL) c = row1[code - KEY_1];
    else if (code >= KEY_Q && code <= KEY_RIGHTBRACE) c = row2[code - KEY_Q];
    else if (code >= KEY_A && code <= KEY_APOSTROPHE) c = row3[code - KEY_A];
    else if (code >= KEY_Z && code <= KEY_SLASH) c = row4[code - KEY_Z];
    else if (code == KEY_SPACE) c = ' ';
    if (c >= 'a' && c <= 'z' && shift) c -= 32;
    return c;
}

/* --- Handle X11 clicks on Host Shell, Camera & Spotlight windows --- */
static void handle_x11_events(void) {
    while (dpy && XPending(dpy)) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (ev.type == ButtonPress) epaper_wake();
        if (shell_handle_xevent(&ev)) continue;
        if (ev.type == Expose) {
            if (cam_open && ev.xexpose.window == cam_win)
                cam_draw_frame();
            if (spot_open && ev.xexpose.window == spot_win)
                spot_draw();
        } else if (ev.type == ButtonPress) {
            epaper_wake();
            int x = ev.xbutton.x, y = ev.xbutton.y;
            if (spot_open && ev.xbutton.window == spot_win) {
                if (x >= 12 && x <= 40 && y >= 5 && y <= 32) {
                    spot_close();
                } else if (y >= 96 && y < 96 + MAX_SPOT_HITS * 38) {
                    int row = (y - 96) / 38;
                    int start = (spot_sel >= MAX_SPOT_HITS) ? (spot_sel - MAX_SPOT_HITS + 1) : 0;
                    spot_activate(start + row);
                }
            } else if (cam_open && ev.xbutton.window == cam_win) {
                if (x >= 12 && x <= 40 && y >= 5 && y <= 32) cam_close_viewfinder();
                else if (y >= 515 && x >= 530) cam_snap();
            }
        }
    }
}

/* --- Handle Keyboard + Bezel Gamepad evdev events --- */
static void handle_kbd_events(void) {
    struct input_event ev;
    while (kbd_fd >= 0 && read(kbd_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY) continue;
        epaper_wake();
        int code = ev.code;
        int val = ev.value; /* 1=down, 0=up, 2=repeat */

        /* Hardware Brightness & Volume keys always work (even during GB/GBA gameplay) */
        if (code == KEY_BRIGHTNESSDOWN && (val == 1 || val == 2)) {
            dcon_step_bright(-1);
            continue;
        }
        if (code == KEY_BRIGHTNESSUP && (val == 1 || val == 2)) {
            dcon_step_bright(+1);
            continue;
        }
        if (code == KEY_VOLUMEDOWN && (val == 1 || val == 2)) {
            step_volume(-6);
            continue;
        }
        if (code == KEY_VOLUMEUP && (val == 1 || val == 2)) {
            step_volume(+6);
            continue;
        }
        /* Bezel Rotate button (bottom-left): context-aware per user spec!
         *   - Screensaver mode: jump immediately to a random next ASCII animation
         *   - Host Shell ("解离状态"): toggle E-Paper reflective <-> Backlight
         *   - 1984 Macintosh mode: rotate display orientation (0/90/180/270) */
        if (code == KEY_ROTATE_DISPLAY && val == 1) {
            if (ss_pid > 0) {
                kill(ss_pid, SIGUSR1);
                continue;
            } else if (shell_is_open()) {
                toggle_epaper_mode();
                continue;
            } else if (emu_pid <= 0 && !cam_open && !spot_open) {
                cycle_orientation();
                continue;
            }
        }

        /* ASCII Screensaver active: any other key press wakes cleanly back to Host Shell! */
        if (ss_pid > 0) {
            if (val == 1) {
                kill(ss_pid, SIGTERM);
            }
            continue;
        }

        /* When GB/GBA emulator is active, keep E-Paper (F2) & Screenshot (F4), yield all game keys! */
        if (ss_pid > 0) {
        /* Playing ASCII Screensaver: wake cleanly back to Host Shell */
        kill(ss_pid, SIGTERM);
    } else if (emu_pid > 0) {
            if (val == 1) {
                if (code == KEY_F2) toggle_epaper_mode();
                else if (code == KEY_F4) take_screenshot();
            }
            continue;
        }

        /* Modern Linux Host Shell modal keys (must handle all keys including Shift/text and bezel pad) */
        if (shell_is_open()) {
            shell_handle_key(code, val);
            continue;
        }

        /* Bezel D-pad (orientation-aware cursor for 1984 Mac / Camera) */
        if (code == BTN_DPAD_UP || code == BTN_DPAD_DOWN ||
            code == BTN_DPAD_LEFT || code == BTN_DPAD_RIGHT) {
            int on = (val != 0);
            if (code == BTN_DPAD_UP)    dpad_u = on;
            if (code == BTN_DPAD_DOWN)  dpad_d = on;
            if (code == BTN_DPAD_LEFT)  dpad_l = on;
            if (code == BTN_DPAD_RIGHT) dpad_r = on;
            if (cam_open && val == 1) {
                if (code == BTN_DPAD_UP && cam_bias < 40) cam_bias += 8;
                if (code == BTN_DPAD_DOWN && cam_bias > -40) cam_bias -= 8;
            }
            if (!dpad_u && !dpad_d && !dpad_l && !dpad_r) dpad_hold_ticks = 0;
            continue;
        }

        /* Bezel Gamepad Buttons for 1984 Mac / Camera */
        if (code == BTN_SOUTH) {
            if (cam_open) { if (val == 1) cam_snap(); }
            else if (val != 2) mac_send("B %d", val ? 1 : 0);
            continue;
        }
        if (code == BTN_EAST && val == 1) {
            if (cam_open) cam_close_viewfinder();
            else mac_send("B 2"); /* Drag Lock toggle */
            continue;
        }
        if (code == BTN_NORTH && val != 2) {
            bezel_north_held = (val != 0);
            if (bezel_north_held && bezel_west_held && !cam_open && !spot_open) {
                bezel_north_held = bezel_west_held = 0;
                if (toast_until > 0) { hide_toast(); usleep(25000); }
                shell_open();
                continue;
            }
            mac_send("K %d %d", MKC_PageUp, val ? 1 : 0);
            continue;
        }
        if (code == BTN_WEST && val != 2) {
            bezel_west_held = (val != 0);
            if (bezel_north_held && bezel_west_held && !cam_open && !spot_open) {
                bezel_north_held = bezel_west_held = 0;
                if (toast_until > 0) { hide_toast(); usleep(25000); }
                shell_open();
                continue;
            }
            mac_send("K %d %d", MKC_PageDown, val ? 1 : 0);
            continue;
        }

        if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
            spot_shift = (val != 0);
        }

        if (val != 1 && !(spot_open && val == 2)) continue; /* Press-only below (allow repeat in Spotlight) */

        /* Spotlight modal keys */
        if (spot_open) {
            if (code == KEY_ESC || code == KEY_CAMERA || code == KEY_SEARCH) {
                if (val == 1) spot_close();
            } else if (code == KEY_UP) {
                if (spot_sel > 0) { spot_sel--; spot_draw(); }
            } else if (code == KEY_DOWN) {
                if (spot_sel + 1 < num_spot_hits) { spot_sel++; spot_draw(); }
            } else if (code == KEY_ENTER) {
                if (val == 1) spot_activate(spot_sel);
            } else if (code == KEY_BACKSPACE) {
                if (spot_qlen > 0) {
                    spot_query[--spot_qlen] = '\0';
                    spot_sel = 0;
                    spot_filter();
                    spot_draw();
                }
            } else {
                char ch = evdev_to_char(code, spot_shift);
                if (ch && spot_qlen < (int)sizeof(spot_query) - 2) {
                    spot_query[spot_qlen++] = ch;
                    spot_query[spot_qlen] = '\0';
                    spot_sel = 0;
                    spot_filter();
                    spot_draw();
                }
            }
            continue;
        }

        /* Camera modal keys */
        if (cam_open) {
            if (code == KEY_ESC || code == KEY_F1 || code == KEY_CAMERA) {
                cam_close_viewfinder();
            } else if (code == KEY_SPACE || code == KEY_ENTER) {
                cam_snap();
            } else if (code == KEY_EQUAL || code == KEY_UP) {
                if (cam_bias < 40) cam_bias += 8;
            } else if (code == KEY_MINUS || code == KEY_DOWN) {
                if (cam_bias > -40) cam_bias -= 8;
            }
            continue;
        }

        /* Top-row & special keys */
        switch (code) {
            case KEY_ESC:
                /* Universal panic/exit: close Zoom */
                if (zoom_level >= 2) set_zoom(0);
                break;
            case KEY_CAMERA:
            case KEY_SEARCH:
                /* Magnifying glass (5): 1984 Macintosh Spotlight! */
                spot_open_bar();
                break;
            case KEY_F1:
                /* 1st circle (6): Atkinson 1984 Camera */
                cam_open_viewfinder();
                break;
            case KEY_F2:
                /* 2nd circle (7): One-tap Sunlight E-Paper Mode */
                toggle_epaper_mode();
                break;
            case KEY_F3:
                /* 3rd circle (8): Mac Speed 1x (8MHz) <-> Turbo (Max) */
                toggle_mac_speed();
                break;
            case KEY_F4:
                /* 4th circle (9): Instant Lossless PNG Screenshot */
                take_screenshot();
                break;
            /* 7-dot slider bar (F5..F8 / F13..F19) -> FatBits Magnifier 4 levels */
            case KEY_F5: case KEY_F13: case KEY_F14:
                set_zoom(0);
                break;
            case KEY_F6: case KEY_F15: case KEY_F16:
                set_zoom(2);
                break;
            case KEY_F7: case KEY_F17: case KEY_F18:
                set_zoom(3);
                break;
            case KEY_F8: case KEY_F19:
                set_zoom(4);
                break;
            case KEY_F12:
            case KEY_PROG1:
            case KEY_CHAT:
                /* Double-square key (13): Quit current game/app (Cmd+Q) */
                mac_send_combo(MKC_Command, MKC_Q);
                show_toast("Quit App (Cmd+Q)", 1200);
                break;
            case KEY_MENU:
                /* Square Frame key (14): Modern Linux Host Shell */
                if (!shell_is_open() && toast_until > 0) { hide_toast(); usleep(25000); }
                shell_toggle();
                break;
            default:
                break;
        }
    }
}

static void handle_power_button_action(void) {
    uint64_t t = now_ms();
    if (t - last_pwr_ms < 300) return; /* 300ms mechanical debounce */
    last_pwr_ms = t;
    epaper_wake();

    if (ss_pid > 0) {
        /* Playing ASCII Screensaver: wake cleanly back to Host Shell */
        kill(ss_pid, SIGTERM);
    } else if (emu_pid > 0) {
        /* Playing GB/GBC/GBA/PICO-8: clean exit & return to Host Shell Games list */
        kill(emu_pid, SIGTERM);
    } else if (cam_open) {
        cam_close_viewfinder();
    } else if (spot_open) {
        spot_close();
    } else if (shell_is_open()) {
        /* Inside Host Shell: step back one level (subview/dialog -> overview -> 1984 Mac) */
        shell_handle_key(KEY_ESC, 1);
    } else {
        /* Inside 1984 Macintosh (folded tablet mode): open Host Shell */
        if (toast_until > 0) { hide_toast(); usleep(25000); }
        shell_open();
    }
}

static void handle_pwr_events(void) {
    struct input_event ev;
    while (pwr_fd >= 0 && read(pwr_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_KEY && ev.code == KEY_POWER && ev.value == 1) {
            handle_power_button_action();
        }
    }
}

static void handle_ebook_events(void) {
    struct input_event ev;
    while (ebook_fd >= 0 && read(ebook_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        epaper_wake();
        if (ev.type == EV_SW && ev.code == SW_TABLET_MODE) {
            if (ev.value == 1) {
                show_toast("Tablet Mode (Press Rotate)", 1800);
            } else if (cur_orient != 0) {
                cur_orient = 0;
                show_toast("Laptop Mode: Landscape", 2000);
                stop_minivmac();
                start_minivmac();
            }
        }
    }
}

static void tick_dpad_cursor(void) {
    if (cam_open || (!dpad_u && !dpad_d && !dpad_l && !dpad_r)) return;
    dpad_hold_ticks++;
    int step = (dpad_hold_ticks < 10) ? 3 : (dpad_hold_ticks < 25 ? 6 : 10);
    int px = (dpad_r ? step : 0) - (dpad_l ? step : 0);
    int py = (dpad_d ? step : 0) - (dpad_u ? step : 0);
    /* Rotate physical D-pad vector into current Mac orientation */
    int dx, dy;
    if (cur_orient == 0) {
        dx = px; dy = py;
    } else if (cur_orient == 2) {
        dx = -px; dy = -py;
    } else if (cur_orient == 3) {
        dx = -py; dy = px;
    } else {
        dx = py; dy = -px;
    }
    if (dx || dy) mac_send("R %d %d", dx, dy);
}

static void handle_ctl_events(void) {
    char buf[128];
    ssize_t n;
    while (ctl_fd >= 0 && (n = recv(ctl_fd, buf, sizeof(buf) - 1, 0)) > 0) {
        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
        epaper_wake();
        if (strcmp(buf, "frame") == 0) { if (!shell_is_open() && toast_until > 0) { hide_toast(); usleep(25000); } shell_toggle(); }
        else if (strcmp(buf, "pwr") == 0) { handle_power_button_action(); }
        else if (strcmp(buf, "games") == 0) shell_open_games();
        else if (strncmp(buf, "emu ", 4) == 0) { if (shell_is_open()) shell_close_keep_paused(); host_launch_emu(buf + 4); }
        else if (strcmp(buf, "emu-stop") == 0) { if (emu_pid > 0) kill(emu_pid, SIGTERM); }
        else if (strcmp(buf, "ss") == 0) { if (shell_is_open()) shell_close_keep_paused(); host_launch_screensaver(); }
        else if (strncmp(buf, "ss-piece ", 9) == 0) { if (shell_is_open()) shell_close_keep_paused(); host_launch_screensaver_piece(buf + 9); }
        else if (strcmp(buf, "ss-next") == 0) { if (ss_pid > 0) kill(ss_pid, SIGUSR1); }
        else if (strcmp(buf, "ss-stop") == 0) { if (ss_pid > 0) kill(ss_pid, SIGTERM); }
        else if (strcmp(buf, "shots") == 0) shell_open_shots();
        else if (strcmp(buf, "wifi") == 0) { if (!shell_is_open()) shell_open(); shell_handle_key(KEY_3, 1); }
        else if (strcmp(buf, "spot") == 0) spot_open_bar();
        else if (strcmp(buf, "cam") == 0) cam_open_viewfinder();
        else if (strcmp(buf, "snap") == 0) cam_snap();
        else if (strncmp(buf, "zoom ", 5) == 0) set_zoom(atoi(buf + 5));
        else if (strcmp(buf, "rot") == 0) cycle_orientation();
        else if (strcmp(buf, "epaper") == 0) toggle_epaper_mode();
        else if (strcmp(buf, "speed") == 0) toggle_mac_speed();
        else if (strcmp(buf, "shot") == 0) take_screenshot();
        else if (strncmp(buf, "bright ", 7) == 0) dcon_step_bright(atoi(buf + 7));
        else if (strncmp(buf, "toast ", 6) == 0) show_toast(buf + 6, 2000);
    }
}

static void on_sigterm(int sig) {
    (void)sig;
    epaper_wake();
    if (ss_pid > 0) kill(ss_pid, SIGTERM);
    if (emu_pid > 0) kill(emu_pid, SIGTERM);
    shell_close();
    stop_minivmac();
    _exit(0);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "xo1d: cannot open X display\n");
        return 1;
    }
    scr_num = DefaultScreen(dpy);
    root_win = RootWindow(dpy, scr_num);
    black_px = BlackPixel(dpy, scr_num);
    white_px = WhitePixel(dpy, scr_num);
    mono_gc = XCreateGC(dpy, root_win, 0, NULL);
    XSetState(dpy, mono_gc, black_px, white_px, GXcopy, AllPlanes);

    /* Ensure DCON starts unfrozen & lit */
    sysfs_write_str(DCON_FREEZE_PATH, "0\n");
    if (sysfs_read_int(DCON_BRIGHT_PATH, 15) > 0) sysfs_write_str(DCON_MONO_PATH, "0\n");
    sysfs_write_str(HGPK_MODE_PATH, "Mouse");

    kbd_fd = find_evdev_by_name("AT Translated Set 2 keyboard", -1);
    ebook_fd = find_evdev_by_name("EBook Switch", -1);
    mouse_fd = find_evdev_by_name("HGPK", 0);
    pwr_fd = find_evdev_by_name("Power Button", -1);
    last_input_ms = now_ms();

    /* Local control socket for CLI / verification */
    ctl_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (ctl_fd >= 0) {
        fcntl(ctl_fd, F_SETFL, O_NONBLOCK);
        unlink(CTL_SOCK_PATH);
        struct sockaddr_un ca;
        memset(&ca, 0, sizeof(ca));
        ca.sun_family = AF_UNIX;
        strncpy(ca.sun_path, CTL_SOCK_PATH, sizeof(ca.sun_path) - 1);
        if (bind(ctl_fd, (struct sockaddr *)&ca, sizeof(ca)) < 0) {
            close(ctl_fd);
            ctl_fd = -1;
        }
    }

    /* Initialize Modern Linux Host Shell */
    ShellHostAPI sh_api = {
        .pause_mac          = host_pause_mac,
        .launch_emu         = host_launch_emu,
        .launch_screensaver = host_launch_screensaver,
        .exit_to_console    = host_exit_to_console,
        .restart_mac        = host_restart_mac,
        .restore_games_disk = host_restore_games_disk,
        .step_bright        = dcon_step_bright,
        .toggle_epaper      = toggle_epaper_mode,
        .step_volume        = step_volume,
        .toggle_mute        = toggle_mute,
        .get_bright         = host_get_bright,
        .get_epaper         = host_get_epaper,
        .get_volume         = host_get_volume,
        .get_muted          = host_get_muted,
        .safe_reboot        = host_safe_reboot,
        .safe_poweroff      = host_safe_poweroff,
    };
    shell_init(dpy, scr_num, root_win, &sh_api);

    /* Launch Classic Macintosh (Landscape 600x450@2x) */
    start_minivmac();

    int x11_fd = ConnectionNumber(dpy);
    uint64_t last_cam_ms = 0;

    for (;;) {
        struct pollfd fds[6];
        int nfds = 0;
        int idx_x11 = -1, idx_kbd = -1, idx_eb = -1, idx_ms = -1, idx_ctl = -1, idx_pwr = -1;

        idx_x11 = nfds; fds[nfds].fd = x11_fd; fds[nfds].events = POLLIN; nfds++;
        if (kbd_fd >= 0)   { idx_kbd = nfds; fds[nfds].fd = kbd_fd;   fds[nfds].events = POLLIN; nfds++; }
        if (ebook_fd >= 0) { idx_eb  = nfds; fds[nfds].fd = ebook_fd; fds[nfds].events = POLLIN; nfds++; }
        if (mouse_fd >= 0) { idx_ms  = nfds; fds[nfds].fd = mouse_fd; fds[nfds].events = POLLIN; nfds++; }
        if (ctl_fd >= 0)   { idx_ctl = nfds; fds[nfds].fd = ctl_fd;   fds[nfds].events = POLLIN; nfds++; }
        if (pwr_fd >= 0)   { idx_pwr = nfds; fds[nfds].fd = pwr_fd;   fds[nfds].events = POLLIN; nfds++; }

        poll(fds, (nfds_t)nfds, 25);
        uint64_t t = now_ms();

        if (idx_x11 >= 0 && (fds[idx_x11].revents & POLLIN)) handle_x11_events();
        if (idx_kbd >= 0 && (fds[idx_kbd].revents & POLLIN)) handle_kbd_events();
        if (idx_eb  >= 0 && (fds[idx_eb].revents  & POLLIN)) handle_ebook_events();
        if (idx_ctl >= 0 && (fds[idx_ctl].revents & POLLIN)) handle_ctl_events();
        if (idx_pwr >= 0 && (fds[idx_pwr].revents & POLLIN)) handle_pwr_events();
        if (idx_ms  >= 0 && (fds[idx_ms].revents  & POLLIN)) {
            /* Drain passive touchpad events: wake E-Paper or exit ASCII screensaver on click/real move */
            struct input_event ev;
            while (read(mouse_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                epaper_wake();
                if (ss_pid > 0) {
                    if ((ev.type == EV_KEY && ev.value == 1) ||
                        (ev.type == EV_REL && (ev.value >= 5 || ev.value <= -5))) {
                        kill(ss_pid, SIGTERM);
                    }
                }
            }
        }

        /* Tick Modern Linux Host Shell (async Wi-Fi & live telemetry) */
        shell_tick(t);

        /* Gamepad D-pad smooth cursor tick */
        if (!shell_is_open() && emu_pid <= 0 && ss_pid <= 0) tick_dpad_cursor();

        /* Live Atkinson Camera preview (~12 FPS) */
        if (cam_open && (t - last_cam_ms >= 75)) {
            cam_poll_frame();
            last_cam_ms = t;
        }

        /* Auto-hide OSD toast */
        if (toast_until > 0 && t >= toast_until) {
            hide_toast();
        }

        /* Host Shell ("Macintosh 缩小状态") 5-minute idle -> Auto-play ASCII Magic Screensaver! */
        if (shell_is_open() && ss_pid <= 0 && emu_pid <= 0 && !cam_open && !spot_open) {
            if (t - last_input_ms >= 300000ULL) {
                shell_close_keep_paused();
                host_launch_screensaver();
            }
        }

        /* E-Paper Reading Mode: auto-freeze DCON + pause CPU after 3s idle (never freeze during live gameplay/screensaver!) */
        if (epaper_mode && !dcon_frozen && !cam_open && !shell_is_open() && emu_pid <= 0 && ss_pid <= 0 && toast_until == 0) {
            if (t - last_input_ms >= 3000) {
                sysfs_write_str(DCON_FREEZE_PATH, "1\n");
                mac_set_stopped(1);
                dcon_frozen = 1;
            }
        }

        /* Reap background helpers & supervise Mini vMac / Handheld Emulator / Screensaver */
        int st = 0;
        pid_t dead;
        while ((dead = waitpid(-1, &st, WNOHANG)) > 0) {
            if (dead == ss_pid) {
                ss_pid = -1;
                last_input_ms = now_ms();
                shell_open_keep_thumb();
            } else if (dead == emu_pid) {
                emu_pid = -1;
                shell_open_games_keep_thumb();
            } else if (dead == mac_pid) {
                mac_pid = -1;
                mac_stopped = 0;
                usleep(300000);
                start_minivmac();
            }
        }
    }
    return 0;
}
