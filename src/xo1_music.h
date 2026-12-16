#ifndef XO1_MUSIC_H
#define XO1_MUSIC_H

#include <X11/Xlib.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    void (*pause_mac)(int pause);
    void (*show_toast)(const char *msg, int ms);
} MacMusicAPI;

void music_init(Display *dpy, int scr_num, Window root_win, const MacMusicAPI *api);
void music_shutdown(void);
int  music_is_open(void);
int  music_is_playing(void);
void music_get_summary(char *out, size_t out_sz);

void music_open(void);
void music_close(void);
void music_toggle(void);

void music_play_search(const char *query, int open_ui);
void music_cmd(const char *cmd); /* "toggle", "next", "prev", "stop", "qr" */

void music_tick(uint64_t now_ms);
void music_on_child_exit(pid_t dead);
int  music_handle_xevent(const XEvent *ev);
int  music_handle_key(int code, int val);

#endif /* XO1_MUSIC_H */
