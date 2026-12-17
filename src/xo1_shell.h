#ifndef XO1_SHELL_H
#define XO1_SHELL_H

#include <X11/Xlib.h>
#include <stdint.h>

/* Callbacks provided by xo1d.c into the Modern Linux Host Shell */
typedef struct {
    void (*pause_mac)(int pause);
    void (*launch_emu)(const char *rom_path);
    void (*launch_screensaver)(void);
    void (*open_music)(void);
    void (*get_music_summary)(char *buf, size_t sz);
    void (*open_bili)(void);
    void (*get_bili_summary)(char *buf, size_t sz);
    void (*exit_to_console)(void);
    void (*restart_mac)(void);
    void (*restore_games_disk)(void);
    void (*step_bright)(int delta);
    void (*toggle_epaper)(void);
    void (*step_volume)(int delta);
    void (*toggle_mute)(void);
    int  (*get_bright)(void);
    int  (*get_epaper)(void);
    int  (*get_volume)(void);
    int  (*get_muted)(void);
    void (*safe_reboot)(void);
    void (*safe_poweroff)(void);
} ShellHostAPI;

void shell_init(Display *dpy, int scr_num, Window root_win, const ShellHostAPI *api);
int  shell_is_open(void);
int  shell_is_busy(void);
const uint16_t *shell_get_mac_thumb(void);
const uint16_t *shell_capture_mac_thumb(void);
void shell_open(void);
void shell_open_keep_thumb(void);
void shell_open_games(void);
void shell_open_games_keep_thumb(void);
void shell_open_shots(void);
void shell_close(void);
void shell_close_keep_paused(void);
void shell_toggle(void);
void shell_redraw(void);
void shell_redraw_hw(void);
void shell_tick(uint64_t now_ms);
int  shell_handle_xevent(const XEvent *ev);
int  shell_handle_key(int code, int val);

/* Classic 1984 Macintosh 1-bit style OSD Toast renderers (RGB565) */
void shell_render_toast(uint16_t *fb_out, int w, int h, const char *utf8_msg);
void shell_render_toast_meter(uint16_t *fb_out, int w, int h, int kind,
                              const char *title, int level, int max_level, const char *val_str);

/* Shared crisp 1-bit UTF-8 FreeType text helpers (reuses loaded Inter/DejaVu + WQY MicroHei) */
/* slot: 0=REG_13, 1=REG_15, 2=BOLD_13, 3=BOLD_15, 4=BOLD_18, 5=BOLD_22, 6=MONO_13, 7=MONO_15 */
int  shell_text_width_slot(int slot, const char *utf8);
int  shell_next_utf8_adv(int slot, const char **sp);
void shell_draw_text_1bit_slot(uint16_t *fb_out, int fb_w, int fb_h, int slot,
                               int x, int baseline_y, int max_w, const char *utf8, uint16_t col);

#endif /* XO1_SHELL_H */
