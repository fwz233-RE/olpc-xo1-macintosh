#ifndef XO1_BILI_H
#define XO1_BILI_H

#include <X11/Xlib.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    void (*pause_mac)(int pause);
    void (*show_toast)(const char *msg, int ms);
} MacBiliAPI;

void bili_init(Display *dpy, int scr_num, Window root_win, const MacBiliAPI *api);
void bili_shutdown(void);
int  bili_is_open(void);
int  bili_is_playing(void);
void bili_get_summary(char *out, size_t out_sz);

void bili_open(void);
void bili_close(void);
void bili_toggle(void);

void bili_play_search(const char *query, int audio_only, int open_ui);
void bili_cmd(const char *cmd); /* "pause", "stop", "audio", "danmaku", "qr", "seek_fwd", "seek_back" */

void bili_tick(uint64_t now_ms);
void bili_on_child_exit(pid_t dead);
int  bili_handle_xevent(const XEvent *ev);
int  bili_handle_key(int code, int val);

#endif /* XO1_BILI_H */
