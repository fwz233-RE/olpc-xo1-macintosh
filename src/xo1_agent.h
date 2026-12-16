#ifndef XO1_AGENT_H
#define XO1_AGENT_H

#include <X11/Xlib.h>
#include <stdint.h>
#include <sys/types.h>

/* Strictly inside-Macintosh callbacks provided by xo1d.c (NO host/outside controls!) */
typedef struct {
    void (*pause_mac)(int pause);
    void (*open_disk)(int disk_no);
    void (*mount_disk)(const char *dsk_path);
    void (*mount_photo)(const char *pntg_path);
    void (*mac_cmd)(const char *action, const char *arg);
    void (*show_toast)(const char *msg, int ms);
} MacAgentAPI;

void agent_init(Display *dpy, int scr_num, Window root_win, const MacAgentAPI *api);
void agent_shutdown(void);
int  agent_is_open(void);
void agent_open(void);
void agent_close(void);
void agent_toggle(void);
void agent_tick(uint64_t now_ms);
void agent_on_child_exit(pid_t dead);
int  agent_handle_xevent(const XEvent *ev);
int  agent_handle_key(int code, int val);

/* Control socket helpers for testing/automation */
void agent_send_text(const char *utf8_text);
void agent_toggle_record(void);

#endif /* XO1_AGENT_H */
