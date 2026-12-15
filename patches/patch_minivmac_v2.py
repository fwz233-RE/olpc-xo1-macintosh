#!/usr/bin/env python3
"""
Patch Mini vMac 36.04 for OLPC XO-1:
  - Exact zero-border 1200x900 (Landscape: 600x450@2x; Portrait: 450x600@2x rotated 90 deg)
  - FatBits cursor-following magnifier loupe (240x240, 2x/3x/4x with FatBits pixel grid)
  - Non-blocking UNIX datagram IPC (/run/xo1-mac.sock) for xo1d:
      M x y btn    absolute mouse + button (PenTablet / Gamepad)
      R dx dy      relative mouse delta (Gamepad D-pad)
      B mode       0=up, 1=down, 2=toggle drag lock
      K mkc down   inject Mac keycode (Cmd+., PageUp/Down, etc.)
      Z level      FatBits loupe zoom (0=off, 2, 3, 4)
      D path       live hot-insert floppy image (Atkinson Camera / Frame import)
      F            click MultiFinder top-right switcher
      S rot        portrait rotation 1=90 CCW, 3=90 CW
      Q            clean quit (for Landscape <-> Portrait switch)
  - Touchpad right-click Drag Lock + Grab keys hold-to-drag
  - Cooperative X11 (no keyboard grab) so xo1d overlays work seamlessly
"""
import sys

mode = sys.argv[1] if len(sys.argv) > 1 else "landscape"
assert mode in ("landscape", "portrait"), f"bad mode {mode}"
portrait = (mode == "portrait")
vis_w = 450 if portrait else 600
vis_h = 600 if portrait else 450

# 1. Patch src/SCRNHACK.h so Mac Plus ROM uses exact visible width (600 or 450) with 32-aligned stride
p = "src/SCRNHACK.h"
s = open(p).read()
for offset in ("1176", "2576", "7790"):
    old = f"do_put_mem_word({offset} + ROM, vMacScreenWidth);"
    new = f"do_put_mem_word({offset} + ROM, {vis_w});"
    assert s.count(old) == 1, f"SCRNHACK anchor missing: {old}"
    s = s.replace(old, new, 1)
open(p, "w").write(s)
print(f"Patched SCRNHACK.h for {mode} ({vis_w}x{vis_h})")

# 2. Patch src/OSGLUXWN.c
p = "src/OSGLUXWN.c"
s = open(p).read()

# 2a. Add headers right after #include "STRCONST.h"
inc_anchor = '#include "STRCONST.h"'
inc_add = f"""#include "STRCONST.h"
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

#define XO1_PORTRAIT {1 if portrait else 0}
#define XO1_VIS_W {vis_w}
#define XO1_VIS_H {vis_h}
#define XO1_LOUPE_SZ 240
#define XO1_TOAST_X0 340
#define XO1_TOAST_X1 860
#define XO1_TOAST_Y0 822
#define XO1_TOAST_Y1 874
"""
assert s.count(inc_anchor) == 1
s = s.replace(inc_anchor, inc_add, 1)

# 2b. Add XO-1 rendering, Portrait rotation, FatBits loupe, and IPC helpers right before HaveChangedScreenBuff
render_anchor = "LOCALPROC HaveChangedScreenBuff(ui4r top, ui4r left,"
render_helpers = """
#if XO1_PORTRAIT
LOCALVAR ui3b xo1_rot_buf[150 * 900];
LOCALVAR XImage *xo1_rot_img = NULL;
LOCALVAR int xo1_rot = 1; /* 1 = 90 CCW, 3 = 90 CW */
#else
LOCALVAR ui3b xo1_rot_buf[150 * 900];
LOCALVAR XImage *xo1_rot_img = NULL;
LOCALVAR int xo1_rot = 0; /* 0 = 0 deg normal, 2 = 180 deg flipped */
#endif

LOCALVAR int xo1_zoom = 0; /* 0=off, 2=4x, 3=6x, 4=8x FatBits */
LOCALVAR ui3b xo1_loupe_buf[30 * XO1_LOUPE_SZ];
LOCALVAR XImage *xo1_loupe_img = NULL;
LOCALVAR int xo1_loupe_ox = -1;
LOCALVAR int xo1_loupe_oy = -1;
LOCALVAR blnr xo1_loupe_dirty = falseblnr;
LOCALVAR blnr xo1_drag_lock = falseblnr;
LOCALVAR blnr xo1_ignore_next_release = falseblnr;
LOCALVAR int xo1_mf_phase = 0;
LOCALVAR int xo1_ipc_fd = -1;
LOCALVAR blnr xo1_mute_input = falseblnr;
LOCALVAR blnr xo1_toast_active = falseblnr;
LOCALVAR int xo1_boot_mute_ticks = 70;

/* Direct /dev/fb0 mmap + L1-cached 8KB 1-bit->RGB565 2x LUT (ZERO X11 copy, ZERO VRAM read!) */
LOCALVAR int xo1_fb_fd = -1;
LOCALVAR uint16_t *xo1_fb_map = NULL;
LOCALVAR int xo1_fb_inited = 0;
LOCALVAR uint32_t xo1_lut_2x[256][8];
LOCALVAR uint32_t xo1_lut_2x_rev[256][8];

LOCALPROC xo1_fb_init(void)
{
	int b, k;
	if (xo1_fb_inited) return;
	xo1_fb_inited = 1;
	for (b = 0; b < 256; b++) {
		for (k = 0; k < 8; k++) {
			uint32_t px = ((b >> (7 - k)) & 1) ? 0x00000000u : 0xFFFFFFFFu;
			xo1_lut_2x[b][k] = px;
			xo1_lut_2x_rev[b][7 - k] = px;
		}
	}
	xo1_fb_fd = open("/dev/fb0", O_RDWR);
	if (xo1_fb_fd >= 0) {
		void *p = mmap(NULL, 1200 * 900 * 2, PROT_READ | PROT_WRITE, MAP_SHARED, xo1_fb_fd, 0);
		if (p != MAP_FAILED) {
			xo1_fb_map = (uint16_t *)p;
		} else {
			close(xo1_fb_fd);
			xo1_fb_fd = -1;
		}
	}
}

LOCALPROC xo1_fb_put_row(int py, int px, const uint16_t *src, int pw)
{
	uint16_t *dst;
	if ((unsigned)py >= 900 || pw <= 0 || !xo1_fb_map) return;
	dst = xo1_fb_map + (size_t)py * 1200 + px;
	if (!xo1_toast_active || py < XO1_TOAST_Y0 || py >= XO1_TOAST_Y1 ||
	    px + pw <= XO1_TOAST_X0 || px >= XO1_TOAST_X1) {
		memcpy(dst, src, (size_t)pw * 2);
		return;
	}
	if (px < XO1_TOAST_X0) {
		int lw = XO1_TOAST_X0 - px;
		memcpy(dst, src, (size_t)lw * 2);
	}
	if (px + pw > XO1_TOAST_X1) {
		int skip = XO1_TOAST_X1 - px;
		int rw = (px + pw) - XO1_TOAST_X1;
		memcpy(dst + skip, src + skip, (size_t)rw * 2);
	}
}

LOCALPROC xo1_fb_blit_mac_rect(ui4r top, ui4r left, ui4r bottom, ui4r right)
{
	static uint16_t line_buf[1200];
	ui3b *scr = (ui3b *)GetCurDrawBuff();
	int stride = vMacScreenWidth / 8;
	ui4r l = left, r = right, t = top, b = bottom;
	if (!xo1_fb_map || xo1_mute_input || !scr) return;
	if (r > XO1_VIS_W) r = XO1_VIS_W;
	if (b > XO1_VIS_H) b = XO1_VIS_H;
	if (l >= r || t >= b) return;
#if XO1_PORTRAIT
	{
		int py_mac, px_mac;
		for (py_mac = (int)l; py_mac < (int)r; py_mac++) {
			int py_phys = (xo1_rot == 3) ? ((XO1_VIS_W - 1 - py_mac) * 2) : (py_mac * 2);
			int bx = py_mac >> 3;
			ui3b bitmask = (ui3b)(0x80 >> (py_mac & 7));
			int x_start, pw;
			uint32_t *d32 = (uint32_t *)line_buf;
			if (xo1_rot == 3) {
				x_start = (int)t * 2;
				pw = (int)(b - t) * 2;
				for (px_mac = (int)t; px_mac < (int)b; px_mac++) {
					*d32++ = (scr[px_mac * stride + bx] & bitmask) ? 0x00000000u : 0xFFFFFFFFu;
				}
			} else {
				x_start = (XO1_VIS_H - (int)b) * 2;
				pw = (int)(b - t) * 2;
				for (px_mac = (int)b - 1; px_mac >= (int)t; px_mac--) {
					*d32++ = (scr[px_mac * stride + bx] & bitmask) ? 0x00000000u : 0xFFFFFFFFu;
				}
			}
			xo1_fb_put_row(py_phys,     x_start, line_buf, pw);
			xo1_fb_put_row(py_phys + 1, x_start, line_buf, pw);
		}
	}
#else
	{
		ui4r bl = l >> 3;
		ui4r br = (r + 7) >> 3;
		if (br > (ui4r)(XO1_VIS_W >> 3)) br = (ui4r)(XO1_VIS_W >> 3);
		int pw = (int)(br - bl) * 16;
		ui4r my, bx;
		if (xo1_rot == 2) {
			int px_phys = (XO1_VIS_W - (int)(br << 3)) * 2;
			for (my = t; my < b; my++) {
				const ui3b *srow = scr + my * stride;
				uint32_t *d32 = (uint32_t *)line_buf;
				int py_phys = (XO1_VIS_H - 1 - (int)my) * 2;
				for (bx = br; bx > bl; ) {
					--bx;
					memcpy(d32, xo1_lut_2x_rev[srow[bx]], 32);
					d32 += 8;
				}
				xo1_fb_put_row(py_phys,     px_phys, line_buf, pw);
				xo1_fb_put_row(py_phys + 1, px_phys, line_buf, pw);
			}
		} else {
			int px_phys = (int)(bl << 3) * 2;
			for (my = t; my < b; my++) {
				const ui3b *srow = scr + my * stride;
				uint32_t *d32 = (uint32_t *)line_buf;
				int py_phys = (int)my * 2;
				for (bx = bl; bx < br; bx++) {
					memcpy(d32, xo1_lut_2x[srow[bx]], 32);
					d32 += 8;
				}
				xo1_fb_put_row(py_phys,     px_phys, line_buf, pw);
				xo1_fb_put_row(py_phys + 1, px_phys, line_buf, pw);
			}
		}
	}
#endif
}

LOCALPROC xo1_mac_to_phys(int mx, int my, int *px, int *py)
{
#if XO1_PORTRAIT
	if (xo1_rot == 3) {
		*px = my * 2;
		*py = (XO1_VIS_W - 1 - mx) * 2;
	} else {
		*px = (XO1_VIS_H - 1 - my) * 2;
		*py = mx * 2;
	}
#else
	if (xo1_rot == 2) {
		*px = (XO1_VIS_W - 1 - mx) * 2;
		*py = (XO1_VIS_H - 1 - my) * 2;
	} else {
		*px = mx * 2;
		*py = my * 2;
	}
#endif
}

LOCALPROC xo1_restore_phys_rect(int rx, int ry, int rw, int rh)
{
	if (rx < 0) { rw += rx; rx = 0; }
	if (ry < 0) { rh += ry; ry = 0; }
	if (rx + rw > 1200) rw = 1200 - rx;
	if (ry + rh > 900) rh = 900 - ry;
	if (rw <= 0 || rh <= 0) return;
	xo1_fb_init();
	if (xo1_fb_map) {
		xo1_fb_blit_mac_rect(0, 0, XO1_VIS_H, XO1_VIS_W);
		return;
	}
	if (!my_main_wind || !my_gc) return;
#if XO1_PORTRAIT
	if (xo1_rot_img) {
		XPutImage(x_display, my_main_wind, my_gc, xo1_rot_img,
			rx, ry, rx, ry, rw, rh);
	}
#else
	if (xo1_rot == 2 && xo1_rot_img) {
		XPutImage(x_display, my_main_wind, my_gc, xo1_rot_img,
			rx, ry, rx, ry, rw, rh);
	} else if (my_Scaled_image && ScalingBuff) {
		char *saveData = my_Scaled_image->data;
		my_Scaled_image->data = (char *)ScalingBuff;
		XPutImage(x_display, my_main_wind, my_gc, my_Scaled_image,
			rx, ry, rx, ry, rw, rh);
		my_Scaled_image->data = saveData;
	}
#endif
}

LOCALPROC xo1_draw_loupe(void)
{
	int cpx, cpy, lx, ly, dx, dy;
	int cell;
	ui3b *scr;
	int stride = vMacScreenWidth / 8;

	if (!my_main_wind || !my_gc) return;

	if (xo1_loupe_ox >= 0) {
		xo1_restore_phys_rect(xo1_loupe_ox, xo1_loupe_oy, XO1_LOUPE_SZ, XO1_LOUPE_SZ);
		xo1_loupe_ox = -1;
		xo1_loupe_oy = -1;
	}

	if (xo1_zoom < 2) {
		xo1_loupe_dirty = falseblnr;
		return;
	}

	if (!xo1_loupe_img) {
		xo1_loupe_img = XCreateImage(x_display,
			DefaultVisual(x_display, DefaultScreen(x_display)),
			1, XYBitmap, 0, (char *)xo1_loupe_buf,
			XO1_LOUPE_SZ, XO1_LOUPE_SZ, 8, 30);
		if (xo1_loupe_img) {
			xo1_loupe_img->bitmap_bit_order = MSBFirst;
			xo1_loupe_img->byte_order = MSBFirst;
		}
	}
	if (!xo1_loupe_img) return;

	xo1_mac_to_phys(CurMouseH, CurMouseV, &cpx, &cpy);
	lx = cpx - (XO1_LOUPE_SZ / 2);
	ly = cpy - (XO1_LOUPE_SZ / 2);
	if (lx < 0) lx = 0;
	if (ly < 0) ly = 0;
	if (lx > 1200 - XO1_LOUPE_SZ) lx = 1200 - XO1_LOUPE_SZ;
	if (ly > 900 - XO1_LOUPE_SZ) ly = 900 - XO1_LOUPE_SZ;

	cell = xo1_zoom * 2; /* 4, 6, or 8 physical px per Mac px */
	scr = (ui3b *)GetCurDrawBuff();
	memset(xo1_loupe_buf, 0, sizeof(xo1_loupe_buf));

	for (dy = 0; dy < XO1_LOUPE_SZ; dy++) {
		ui3b *row = xo1_loupe_buf + dy * 30;
		for (dx = 0; dx < XO1_LOUPE_SZ; dx++) {
			int bit = 0;
			/* Classic 1984 Mac double frame: 2px black, 1px white, 1px black */
			if (dx < 2 || dx >= XO1_LOUPE_SZ - 2 || dy < 2 || dy >= XO1_LOUPE_SZ - 2) {
				bit = 1;
			} else if (dx == 2 || dx == XO1_LOUPE_SZ - 3 || dy == 2 || dy == XO1_LOUPE_SZ - 3) {
				bit = 0;
			} else if (dx == 3 || dx == XO1_LOUPE_SZ - 4 || dy == 3 || dy == XO1_LOUPE_SZ - 4) {
				bit = 1;
			} else {
				int pdx = dx - (XO1_LOUPE_SZ / 2);
				int pdy = dy - (XO1_LOUPE_SZ / 2);
				int smx, smy;
				/* Floor-divide by cell */
				int cx = (pdx >= 0) ? (pdx / cell) : ((pdx - cell + 1) / cell);
				int cy = (pdy >= 0) ? (pdy / cell) : ((pdy - cell + 1) / cell);
#if XO1_PORTRAIT
				if (xo1_rot == 3) {
					smx = CurMouseH - cy;
					smy = CurMouseV + cx;
				} else {
					smx = CurMouseH + cy;
					smy = CurMouseV - cx;
				}
#else
				if (xo1_rot == 2) {
					smx = CurMouseH - cx;
					smy = CurMouseV - cy;
				} else {
					smx = CurMouseH + cx;
					smy = CurMouseV + cy;
				}
#endif
				if (smx >= 0 && smx < XO1_VIS_W && smy >= 0 && smy < XO1_VIS_H) {
					bit = (scr[smy * stride + (smx >> 3)] >> (7 - (smx & 7))) & 1;
				} else {
					bit = 1;
				}
				/* FatBits 1px white grid at 4x zoom */
				if (xo1_zoom == 4) {
					int rx = ((pdx % cell) + cell) % cell;
					int ry = ((pdy % cell) + cell) % cell;
					if (rx == 0 || ry == 0) bit = 0;
				}
				/* Inverted center crosshair */
				if ((pdx == 0 && pdy >= -5 && pdy <= 5) ||
				    (pdy == 0 && pdx >= -5 && pdx <= 5)) {
					bit ^= 1;
				}
			}
			if (bit) row[dx >> 3] |= (ui3b)(0x80 >> (dx & 7));
		}
	}

	if (xo1_fb_map && !xo1_mute_input) {
		static uint16_t lrow[XO1_LOUPE_SZ];
		for (dy = 0; dy < XO1_LOUPE_SZ; dy++) {
			const ui3b *rbytes = xo1_loupe_buf + dy * 30;
			for (dx = 0; dx < XO1_LOUPE_SZ; dx++) {
				lrow[dx] = ((rbytes[dx >> 3] >> (7 - (dx & 7))) & 1) ? 0x0000u : 0xFFFFu;
			}
			xo1_fb_put_row(ly + dy, lx, lrow, XO1_LOUPE_SZ);
		}
	} else {
		XPutImage(x_display, my_main_wind, my_gc, xo1_loupe_img,
			0, 0, lx, ly, XO1_LOUPE_SZ, XO1_LOUPE_SZ);
	}
	xo1_loupe_ox = lx;
	xo1_loupe_oy = ly;
	xo1_loupe_dirty = falseblnr;
}

"""
assert s.count(render_anchor) == 1
s = s.replace(render_anchor, render_helpers + render_anchor, 1)

# 2c. Patch HaveChangedScreenBuff for Portrait 90-deg rotation and Loupe overlay
if portrait:
    old_blit = """\t\t{
\t\t\tchar *saveData = my_Scaled_image->data;
\t\t\tmy_Scaled_image->data = (char *)ScalingBuff;

\t\t\tXPutImage(x_display, my_main_wind, my_gc, my_Scaled_image,
\t\t\t\tleft * MyWindowScale, top * MyWindowScale,
\t\t\t\tXDest, YDest,
\t\t\t\t(right - left) * MyWindowScale,
\t\t\t\t(bottom - top) * MyWindowScale);

\t\t\tmy_Scaled_image->data = saveData;
\t\t}"""
    new_blit = """\t\t{
\t\t\tui4r mx, my;
\t\t\tui3b *scr = (ui3b *)GetCurDrawBuff();
\t\t\tint stride = vMacScreenWidth / 8;
\t\t\tui4r l = left, r = right, t = top, b = bottom;
\t\t\tint px0, py0, px1, py1;
\t\t\tif (r > XO1_VIS_W) r = XO1_VIS_W;
\t\t\tif (b > XO1_VIS_H) b = XO1_VIS_H;
\t\t\tif (l < r && t < b) {
\t\t\t\tif (!xo1_rot_img) {
\t\t\t\t\tconst char *re = getenv("XO1_ROT");
\t\t\t\t\tif (re && atoi(re) == 3) xo1_rot = 3;
\t\t\t\t\txo1_rot_img = XCreateImage(x_display,
\t\t\t\t\t\tDefaultVisual(x_display, DefaultScreen(x_display)),
\t\t\t\t\t\t1, XYBitmap, 0, (char *)xo1_rot_buf,
\t\t\t\t\t\t1200, 900, 8, 150);
\t\t\t\t\tif (xo1_rot_img) {
\t\t\t\t\t\txo1_rot_img->bitmap_bit_order = MSBFirst;
\t\t\t\t\t\txo1_rot_img->byte_order = MSBFirst;
\t\t\t\t\t}
\t\t\t\t}
\t\t\t\tfor (my = t; my < b; my++) {
\t\t\t\t\tui3b *srow = scr + my * stride;
\t\t\t\t\tfor (mx = l; mx < r; mx++) {
\t\t\t\t\t\tint bit = (srow[mx >> 3] >> (7 - (mx & 7))) & 1;
\t\t\t\t\t\tint px, py;
\t\t\t\t\t\tif (xo1_rot == 3) {
\t\t\t\t\t\t\tpx = (int)my * 2;
\t\t\t\t\t\t\tpy = (XO1_VIS_W - 1 - (int)mx) * 2;
\t\t\t\t\t\t} else {
\t\t\t\t\t\t\tpx = (XO1_VIS_H - 1 - (int)my) * 2;
\t\t\t\t\t\t\tpy = (int)mx * 2;
\t\t\t\t\t\t}
\t\t\t\t\t\tint idx = py * 150 + (px >> 3);
\t\t\t\t\t\tui3b mask = (ui3b)(0xC0 >> (px & 7));
\t\t\t\t\t\tif (bit) {
\t\t\t\t\t\t\txo1_rot_buf[idx] |= mask;
\t\t\t\t\t\t\txo1_rot_buf[idx + 150] |= mask;
\t\t\t\t\t\t} else {
\t\t\t\t\t\t\txo1_rot_buf[idx] &= (ui3b)(~mask);
\t\t\t\t\t\t\txo1_rot_buf[idx + 150] &= (ui3b)(~mask);
\t\t\t\t\t\t}
\t\t\t\t\t}
\t\t\t\t}
\t\t\t\tif (xo1_rot == 3) {
\t\t\t\t\tpx0 = (int)t * 2; px1 = (int)b * 2;
\t\t\t\t\tpy0 = (XO1_VIS_W - (int)r) * 2; py1 = (XO1_VIS_W - (int)l) * 2;
\t\t\t\t} else {
\t\t\t\t\tpx0 = (XO1_VIS_H - (int)b) * 2; px1 = (XO1_VIS_H - (int)t) * 2;
\t\t\t\t\tpy0 = (int)l * 2; py1 = (int)r * 2;
\t\t\t\t}
\t\t\t\tif (xo1_rot_img) {
\t\t\t\t\tXPutImage(x_display, my_main_wind, my_gc, xo1_rot_img,
\t\t\t\t\t\tpx0, py0, px0, py0, px1 - px0, py1 - py0);
\t\t\t\t}
\t\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t\t}
\t\t}"""
    assert s.count(old_blit) == 1
    s = s.replace(old_blit, new_blit, 1)
else:
    old_blit = """\t\t\tmy_Scaled_image->data = saveData;
\t\t}"""
    new_blit = """\t\t\tmy_Scaled_image->data = saveData;
\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t}"""
    assert s.count(old_blit) == 1
    s = s.replace(old_blit, new_blit, 1)

# 2d. Patch ViewHSize / ViewVSize / hOffset / vOffset so both modes are exact 1200x900 zero-border
old_view = """\t\tif (ViewHSize >= vMacScreenWidth) {
\t\t\tViewHStart = 0;
\t\t\tViewHSize = vMacScreenWidth;
\t\t} else {
\t\t\tViewHSize &= ~ 1;
\t\t}
\t\tif (ViewVSize >= vMacScreenHeight) {
\t\t\tViewVStart = 0;
\t\t\tViewVSize = vMacScreenHeight;
\t\t} else {
\t\t\tViewVSize &= ~ 1;
\t\t}"""
new_view = """\t\tViewHStart = 0;
\t\tViewHSize = XO1_VIS_W;
\t\tViewVStart = 0;
\t\tViewVSize = XO1_VIS_H;"""
assert s.count(old_view) == 1
s = s.replace(old_view, new_view, 1)

old_off = """\t\t\thOffset = leftPos;
\t\t\tvOffset = topPos;"""
new_off = """\t\t\thOffset = 0;
\t\t\tvOffset = 0;"""
assert s.count(old_off) == 1
s = s.replace(old_off, new_off, 1)

# 2e. Patch MousePositionNotify for exact visible bounds + Portrait inverse transform + loupe update
if portrait:
    old_mp = """\tif (NewMousePosh < 0) {
\t\t\tNewMousePosh = 0;
\t\t\tShouldHaveCursorHidden = falseblnr;
\t\t} else if (NewMousePosh >= vMacScreenWidth) {
\t\t\tNewMousePosh = vMacScreenWidth - 1;
\t\t\tShouldHaveCursorHidden = falseblnr;
\t\t}
\t\tif (NewMousePosv < 0) {
\t\t\tNewMousePosv = 0;
\t\t\tShouldHaveCursorHidden = falseblnr;
\t\t} else if (NewMousePosv >= vMacScreenHeight) {
\t\t\tNewMousePosv = vMacScreenHeight - 1;
\t\t\tShouldHaveCursorHidden = falseblnr;
\t\t}"""
    # Actually replace the whole coordinate conversion in MousePositionNotify for portrait!
    old_mp_full = """LOCALPROC MousePositionNotify(int NewMousePosh, int NewMousePosv)
{
\tblnr ShouldHaveCursorHidden = trueblnr;

#if VarFullScreen
\tif (UseFullScreen)
#endif
#if MayFullScreen
\t{
\t\tNewMousePosh -= hOffset;
\t\tNewMousePosv -= vOffset;
\t}
#endif

#if EnableMagnify
\tif (UseMagnify) {
\t\tNewMousePosh /= MyWindowScale;
\t\tNewMousePosv /= MyWindowScale;
\t}
#endif"""
    new_mp_full = """LOCALPROC MousePositionNotify(int NewMousePosh, int NewMousePosv)
{
\tblnr ShouldHaveCursorHidden = trueblnr;
\t{
\t\tint px = NewMousePosh;
\t\tint py = NewMousePosv;
\t\tif (xo1_rot == 3) {
\t\t\tNewMousePosh = XO1_VIS_W - 1 - (py / 2);
\t\t\tNewMousePosv = px / 2;
\t\t} else {
\t\t\tNewMousePosh = py / 2;
\t\t\tNewMousePosv = XO1_VIS_H - 1 - (px / 2);
\t\t}
\t}"""
    assert s.count(old_mp_full) == 1
    s = s.replace(old_mp_full, new_mp_full, 1)
else:
    old_mp_land = """\t\tif (NewMousePosh < 0) {"""
    new_mp_land = """\t\tif (xo1_rot == 2) {
\t\t\tNewMousePosh = XO1_VIS_W - 1 - NewMousePosh;
\t\t\tNewMousePosv = XO1_VIS_H - 1 - NewMousePosv;
\t\t}
\t\tif (NewMousePosh < 0) {"""
    assert s.count(old_mp_land) == 1
    s = s.replace(old_mp_land, new_mp_land, 1)

old_clamp = """\t\t} else if (NewMousePosh >= vMacScreenWidth) {
\t\t\tNewMousePosh = vMacScreenWidth - 1;"""
new_clamp = """\t\t} else if (NewMousePosh >= XO1_VIS_W) {
\t\t\tNewMousePosh = XO1_VIS_W - 1;"""
assert s.count(old_clamp) == 1
s = s.replace(old_clamp, new_clamp, 1)

old_set = """\t\tMyMousePositionSet(NewMousePosh, NewMousePosv);"""
new_set = """\t\tif (NewMousePosh != CurMouseH || NewMousePosv != CurMouseV) {
\t\t\tMyMousePositionSet(NewMousePosh, NewMousePosv);
\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t}"""
assert s.count(old_set) == 1
s = s.replace(old_set, new_set, 1)

# 2f. Disable XGrabKeyboard so xo1d overlays cooperate smoothly
old_grab = """#if GrabKeysFullScreen
\tMyGrabKeyboard();
#endif"""
new_grab = """/* XO-1: cooperative X11 without keyboard grab for xo1d overlays */"""
assert s.count(old_grab) == 1
s = s.replace(old_grab, new_grab, 1)

# 2g. Add IPC receiver & hotkey filter before HandleTheEvent
anchor_he = "LOCALPROC HandleTheEvent(XEvent *theEvent)"
ipc_block = """LOCALPROC xo1_ipc_init(void)
{
\tstruct sockaddr_un addr;
\tif (xo1_ipc_fd >= 0) return;
\txo1_ipc_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
\tif (xo1_ipc_fd < 0) return;
\tfcntl(xo1_ipc_fd, F_SETFL, O_NONBLOCK);
\tunlink("/run/xo1-mac.sock");
\tmemset(&addr, 0, sizeof(addr));
\taddr.sun_family = AF_UNIX;
\tstrncpy(addr.sun_path, "/run/xo1-mac.sock", sizeof(addr.sun_path) - 1);
\tif (bind(xo1_ipc_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
\t\tclose(xo1_ipc_fd);
\t\txo1_ipc_fd = -1;
\t}
}

LOCALPROC xo1_ipc_poll(void)
{
\tchar buf[512];
\tssize_t n;
\tif (xo1_ipc_fd < 0) {
\t\txo1_ipc_init();
\t\tif (xo1_ipc_fd < 0) return;
\t}
\twhile ((n = recv(xo1_ipc_fd, buf, sizeof(buf) - 1, 0)) > 0) {
\t\tbuf[n] = '\\0';
\t\twhile (n > 0 && (buf[n - 1] == '\\n' || buf[n - 1] == '\\r')) {
\t\t\tbuf[--n] = '\\0';
\t\t}
\t\tif (buf[0] == 'M' && buf[1] == ' ') {
\t\t\tint mx = 0, my = 0, btn = -1;
\t\t\tif (sscanf(buf + 2, "%d %d %d", &mx, &my, &btn) >= 2) {
\t\t\t\tif (mx < 0) mx = 0;
\t\t\t\tif (mx >= XO1_VIS_W) mx = XO1_VIS_W - 1;
\t\t\t\tif (my < 0) my = 0;
\t\t\t\tif (my >= XO1_VIS_H) my = XO1_VIS_H - 1;
\t\t\t\tMyMousePositionSet(mx, my);
\t\t\t\tif (btn == 0 || btn == 1) {
\t\t\t\t\txo1_drag_lock = falseblnr;
\t\t\t\t\tMyMouseButtonSet(btn ? trueblnr : falseblnr);
\t\t\t\t}
\t\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t\t}
\t\t} else if (buf[0] == 'R' && buf[1] == ' ') {
\t\t\tint dx = 0, dy = 0;
\t\t\tif (sscanf(buf + 2, "%d %d", &dx, &dy) == 2) {
\t\t\t\tint mx = CurMouseH + dx;
\t\t\t\tint my = CurMouseV + dy;
\t\t\t\tif (mx < 0) mx = 0;
\t\t\t\tif (mx >= XO1_VIS_W) mx = XO1_VIS_W - 1;
\t\t\t\tif (my < 0) my = 0;
\t\t\t\tif (my >= XO1_VIS_H) my = XO1_VIS_H - 1;
\t\t\t\tMyMousePositionSet(mx, my);
\t\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t\t}
\t\t} else if (buf[0] == 'B' && buf[1] == ' ') {
\t\t\tint m = atoi(buf + 2);
\t\t\tif (m == 2) {
\t\t\t\txo1_drag_lock = !xo1_drag_lock;
\t\t\t\tMyMouseButtonSet(xo1_drag_lock);
\t\t\t} else {
\t\t\t\txo1_drag_lock = falseblnr;
\t\t\t\tMyMouseButtonSet(m ? trueblnr : falseblnr);
\t\t\t}
\t\t} else if (buf[0] == 'K' && buf[1] == ' ') {
\t\t\tint mkc = 0, dn = 0;
\t\t\tif (sscanf(buf + 2, "%d %d", &mkc, &dn) == 2) {
\t\t\t\tKeyboard_UpdateKeyMap2((ui3r)mkc, dn ? trueblnr : falseblnr);
\t\t\t}
\t\t} else if (buf[0] == 'Z' && buf[1] == ' ') {
\t\t\tint z = atoi(buf + 2);
\t\t\tif (z < 2) z = 0;
\t\t\tif (z > 4) z = 4;
\t\t\txo1_zoom = z;
\t\t\txo1_draw_loupe();
\t\t} else if (buf[0] == 'D' && buf[1] == ' ') {
\t\t\tSony_Insert1(buf + 2, trueblnr);
\t\t} else if (buf[0] == 'F') {
\t\t\txo1_drag_lock = falseblnr;
\t\t\tMyMousePositionSet(XO1_VIS_W - 12, 10);
\t\t\tMyMouseButtonSet(trueblnr);
\t\t\txo1_mf_phase = 6;
\t\t} else if (buf[0] == 'S' && buf[1] == ' ') {
\t\t\tint r = atoi(buf + 2);
#if XO1_PORTRAIT
\t\t\txo1_rot = (r == 3) ? 3 : 1;
#else
\t\t\txo1_rot = (r == 2) ? 2 : 0;
#endif
\t\t\tNeedWholeScreenDraw = trueblnr;
\t\t} else if (buf[0] == 'P' && buf[1] == ' ') {
\t\t\tint mute = (atoi(buf + 2) != 0);
\t\t\txo1_mute_input = mute ? trueblnr : falseblnr;
#if MySoundEnabled
\t\t\tif (mute) {
\t\t\t\tMySound_Stop();
\t\t\t} else {
\t\t\t\tMySound_Start();
\t\t\t}
#endif
\t\t\tif (!mute) NeedWholeScreenDraw = trueblnr;
\t\t} else if (buf[0] == 'T' && buf[1] == ' ') {
\t\t\tint ta = (atoi(buf + 2) != 0);
\t\t\txo1_toast_active = ta ? trueblnr : falseblnr;
\t\t\tif (!ta) NeedWholeScreenDraw = trueblnr;
\t\t} else if (buf[0] == 'V' && buf[1] == ' ') {
\t\t\tint v = atoi(buf + 2);
\t\t\tSpeedValue = (v < 0) ? (ui3b)-1 : (ui3b)v;
\t\t} else if (buf[0] == 'Q') {
\t\t\tForceMacOff = trueblnr;
\t\t}
\t}
}

LOCALFUNC blnr xo1_filter_key(XKeyEvent *xk, blnr down)
{
\tKeySym ks = XLookupKeysym(xk, 0);
\t(void)down;
\tif (xo1_mute_input) {
\t\treturn trueblnr;
\t}
\t/* Swallow hardware / top-row / unmapped keys owned by xo1d via evdev */
\tif (ks == NoSymbol || ks == XK_Escape || ks == XK_Menu ||
\t    (ks >= XK_F1 && ks <= XK_F19) ||
\t    (ks >= 0x1008FF00 && ks <= 0x1008FFFF)) {
\t\treturn trueblnr;
\t}
\treturn falseblnr;
}

"""
assert s.count(anchor_he) == 1
s = s.replace(anchor_he, ipc_block + anchor_he, 1)

# 2h. Hook KeyPress and KeyRelease
old_kp = """\t\t\t\tMousePositionNotify(theEvent->xkey.x, theEvent->xkey.y);
\t\t\t\tDoKeyCode(theEvent->xkey.keycode, trueblnr);"""
new_kp = """\t\t\t\tMousePositionNotify(theEvent->xkey.x, theEvent->xkey.y);
\t\t\t\tif (!xo1_filter_key(&theEvent->xkey, trueblnr)) {
\t\t\t\t\tDoKeyCode(theEvent->xkey.keycode, trueblnr);
\t\t\t\t}"""
assert s.count(old_kp) == 1
s = s.replace(old_kp, new_kp, 1)

old_kr = """\t\t\t\tMousePositionNotify(theEvent->xkey.x, theEvent->xkey.y);
\t\t\t\tDoKeyCode(theEvent->xkey.keycode, falseblnr);"""
new_kr = """\t\t\t\tMousePositionNotify(theEvent->xkey.x, theEvent->xkey.y);
\t\t\t\tif (!xo1_filter_key(&theEvent->xkey, falseblnr)) {
\t\t\t\t\tDoKeyCode(theEvent->xkey.keycode, falseblnr);
\t\t\t\t}"""
assert s.count(old_kr) == 1
s = s.replace(old_kr, new_kr, 1)

# 2i. Right-button Drag Lock
old_bp = """\t\t\t\tMousePositionNotify(
\t\t\t\t\ttheEvent->xbutton.x, theEvent->xbutton.y);
\t\t\t\tMyMouseButtonSet(trueblnr);"""
new_bp = """\t\t\t\tMousePositionNotify(
\t\t\t\t\ttheEvent->xbutton.x, theEvent->xbutton.y);
\t\t\t\tif (theEvent->xbutton.button == Button3) {
\t\t\t\t\txo1_drag_lock = !xo1_drag_lock;
\t\t\t\t\tMyMouseButtonSet(xo1_drag_lock);
\t\t\t\t} else {
\t\t\t\t\tif (xo1_drag_lock) {
\t\t\t\t\t\txo1_drag_lock = falseblnr;
\t\t\t\t\t\tMyMouseButtonSet(falseblnr);
\t\t\t\t\t\txo1_ignore_next_release = trueblnr;
\t\t\t\t\t} else {
\t\t\t\t\t\tMyMouseButtonSet(trueblnr);
\t\t\t\t\t}
\t\t\t\t}"""
assert s.count(old_bp) == 1
s = s.replace(old_bp, new_bp, 1)

old_br = """\t\t\t\tMousePositionNotify(
\t\t\t\t\ttheEvent->xbutton.x, theEvent->xbutton.y);
\t\t\t\tMyMouseButtonSet(falseblnr);"""
new_br = """\t\t\t\tMousePositionNotify(
\t\t\t\t\ttheEvent->xbutton.x, theEvent->xbutton.y);
\t\t\t\tif (theEvent->xbutton.button == Button3) {
\t\t\t\t\t/* Drag Lock */
\t\t\t\t} else if (xo1_ignore_next_release) {
\t\t\t\t\txo1_ignore_next_release = falseblnr;
\t\t\t\t} else if (!xo1_drag_lock) {
\t\t\t\t\tMyMouseButtonSet(falseblnr);
\t\t\t\t}"""
assert s.count(old_br) == 1
s = s.replace(old_br, new_br, 1)

# 2j. Poll IPC, tick MultiFinder, and redraw FatBits loupe in CheckForSavedTasks
anchor_tick = "\tif (NeedWholeScreenDraw) {"
tick_add = """\txo1_ipc_poll();
\tif (xo1_boot_mute_ticks > 0) xo1_boot_mute_ticks--;
\tif (xo1_mf_phase > 0) {
\t\txo1_mf_phase--;
\t\tif (xo1_mf_phase == 3) {
\t\t\tMyMouseButtonSet(falseblnr);
\t\t} else if (xo1_mf_phase == 0) {
\t\t\tCheckMouseState();
\t\t}
\t}
\tif (NeedWholeScreenDraw) {"""
assert s.count(anchor_tick) == 1
s = s.replace(anchor_tick, tick_add, 1)

# Also draw loupe right after MyDrawChangesAndClear in CheckForSavedTasks / MyDrawChangesAndClear
old_draw = """LOCALPROC MyDrawChangesAndClear(void)
{
\tif (ScreenChangedBottom > ScreenChangedTop) {
\t\tHaveChangedScreenBuff(ScreenChangedTop, ScreenChangedLeft,
\t\t\tScreenChangedBottom, ScreenChangedRight);
\t\tScreenClearChanges();
\t}
}"""
new_draw = """LOCALPROC MyDrawChangesAndClear(void)
{
\tif (ScreenChangedBottom > ScreenChangedTop) {
\t\tHaveChangedScreenBuff(ScreenChangedTop, ScreenChangedLeft,
\t\t\tScreenChangedBottom, ScreenChangedRight);
\t\tScreenClearChanges();
\t}
\tif (xo1_loupe_dirty) {
\t\txo1_draw_loupe();
\t}
}"""
assert s.count(old_draw) == 1
s = s.replace(old_draw, new_draw, 1)

# 2k. Clear drag lock in DisconnectKeyCodes3
old_dc = """\tDisconnectKeyCodes2();
\tMyMouseButtonSet(falseblnr);"""
new_dc = """\tDisconnectKeyCodes2();
\txo1_drag_lock = falseblnr;
\txo1_ignore_next_release = falseblnr;
\tMyMouseButtonSet(falseblnr);"""
assert s.count(old_dc) == 1
s = s.replace(old_dc, new_dc, 1)

# 2l. Silence the harsh 0.2s Mac Plus square-wave ROM beep during first ~1.1s so classic Mac chime plays cleanly
old_snd = """\tTheWriteOffset += actL;"""
new_snd = """\tif (xo1_boot_mute_ticks > 0 && TheSoundBuffer) {
\t\tmemset(TheSoundBuffer + (TheWriteOffset & kAllBuffMask), 0x80, actL);
\t}
\tTheWriteOffset += actL;"""
assert s.count(old_snd) == 1, "MySound_EndWrite0 anchor missing"
s = s.replace(old_snd, new_snd, 1)

# 2m. Map XO-1 Hand keys (Super_L/R) -> Mac Command, and Alt_L/R -> Mac Option
for old_k, new_k in [
    ("KC2MKCAssignOne(XK_Super_L, MKC_formac_Option);", "KC2MKCAssignOne(XK_Super_L, MKC_formac_Command);"),
    ("KC2MKCAssignOne(XK_Super_R, MKC_formac_ROption);", "KC2MKCAssignOne(XK_Super_R, MKC_formac_RCommand);"),
    ("KC2MKCAssignOne(XK_Alt_L, MKC_formac_Command);", "KC2MKCAssignOne(XK_Alt_L, MKC_formac_Option);"),
    ("KC2MKCAssignOne(XK_Alt_R, MKC_formac_RCommand);", "KC2MKCAssignOne(XK_Alt_R, MKC_formac_ROption);"),
]:
    assert s.count(old_k) == 1, f"key anchor missing: {old_k}"
    s = s.replace(old_k, new_k, 1)

# 2n. Portrait (90/270) AND Landscape (0/180) Ultra-Fast Direct /dev/fb0 mmap blitter
if portrait:
    old_h = """LOCALPROC HaveChangedScreenBuff(ui4r top, ui4r left,
\tui4r bottom, ui4r right)
{"""
    new_h = """LOCALPROC HaveChangedScreenBuff(ui4r top, ui4r left,
\tui4r bottom, ui4r right)
{
#if XO1_PORTRAIT
\t{
\t\tstatic blnr rot_env_init = falseblnr;
\t\tif (!rot_env_init) {
\t\t\tconst char *re = getenv("XO1_ROT");
\t\t\tif (re && atoi(re) == 3) xo1_rot = 3;
\t\t\trot_env_init = trueblnr;
\t\t}
\t\txo1_fb_init();
\t\tif (xo1_fb_map) {
\t\t\tif (!xo1_mute_input) {
\t\t\t\txo1_fb_blit_mac_rect(top, left, bottom, right);
\t\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t\t}
\t\t\treturn;
\t\t}
\t}
\t{
\t\tui4r mx, my;
\t\tui3b *scr = (ui3b *)GetCurDrawBuff();
\t\tint stride = vMacScreenWidth / 8;
\t\tui4r l = left, r = right, t = top, b = bottom;
\t\tint px0, py0, px1, py1;
\t\tif (r > XO1_VIS_W) r = XO1_VIS_W;
\t\tif (b > XO1_VIS_H) b = XO1_VIS_H;
\t\tif (l < r && t < b && my_main_wind && my_gc) {
\t\t\tif (!xo1_rot_img) {
\t\t\t\txo1_rot_img = XCreateImage(x_display,
\t\t\t\t\tDefaultVisual(x_display, DefaultScreen(x_display)),
\t\t\t\t\t1, XYBitmap, 0, (char *)xo1_rot_buf,
\t\t\t\t\t1200, 900, 8, 150);
\t\t\t\tif (xo1_rot_img) {
\t\t\t\t\txo1_rot_img->bitmap_bit_order = MSBFirst;
\t\t\t\t\txo1_rot_img->byte_order = MSBFirst;
\t\t\t\t}
\t\t\t}
\t\t\tfor (my = t; my < b; my++) {
\t\t\t\tui3b *srow = scr + my * stride;
\t\t\t\tfor (mx = l; mx < r; mx++) {
\t\t\t\t\tint bit = (srow[mx >> 3] >> (7 - (mx & 7))) & 1;
\t\t\t\t\tint px, py;
\t\t\t\t\tif (xo1_rot == 3) {
\t\t\t\t\t\tpx = (int)my * 2;
\t\t\t\t\t\tpy = (XO1_VIS_W - 1 - (int)mx) * 2;
\t\t\t\t\t} else {
\t\t\t\t\t\tpx = (XO1_VIS_H - 1 - (int)my) * 2;
\t\t\t\t\t\tpy = (int)mx * 2;
\t\t\t\t\t}
\t\t\t\t\tint idx = py * 150 + (px >> 3);
\t\t\t\t\tui3b mask = (ui3b)(0xC0 >> (px & 7));
\t\t\t\t\tif (bit) {
\t\t\t\t\t\txo1_rot_buf[idx] |= mask;
\t\t\t\t\t\txo1_rot_buf[idx + 150] |= mask;
\t\t\t\t\t} else {
\t\t\t\t\t\txo1_rot_buf[idx] &= (ui3b)(~mask);
\t\t\t\t\t\txo1_rot_buf[idx + 150] &= (ui3b)(~mask);
\t\t\t\t\t}
\t\t\t\t}
\t\t\t}
\t\t\tif (xo1_rot == 3) {
\t\t\t\tpx0 = (int)t * 2; px1 = (int)b * 2;
\t\t\t\tpy0 = (XO1_VIS_W - (int)r) * 2; py1 = (XO1_VIS_W - (int)l) * 2;
\t\t\t} else {
\t\t\t\tpx0 = (XO1_VIS_H - (int)b) * 2; px1 = (XO1_VIS_H - (int)t) * 2;
\t\t\t\tpy0 = (int)l * 2; py1 = (int)r * 2;
\t\t\t}
\t\t\tif (xo1_rot_img) {
\t\t\t\tXPutImage(x_display, my_main_wind, my_gc, xo1_rot_img,
\t\t\t\t\tpx0, py0, px0, py0, px1 - px0, py1 - py0);
\t\t\t}
\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t}
\t\treturn;
\t}
#endif"""
    assert s.count(old_h) == 1
    s = s.replace(old_h, new_h, 1)
else:
    old_h = """LOCALPROC HaveChangedScreenBuff(ui4r top, ui4r left,
\tui4r bottom, ui4r right)
{"""
    new_h = """LOCALPROC HaveChangedScreenBuff(ui4r top, ui4r left,
\tui4r bottom, ui4r right)
{
\t{
\t\tstatic blnr rot_env_init = falseblnr;
\t\tif (!rot_env_init) {
\t\t\tconst char *re = getenv("XO1_ROT");
\t\t\tif (re && atoi(re) == 2) xo1_rot = 2;
\t\t\trot_env_init = trueblnr;
\t\t}
\t\txo1_fb_init();
\t\tif (xo1_fb_map) {
\t\t\tif (!xo1_mute_input) {
\t\t\t\txo1_fb_blit_mac_rect(top, left, bottom, right);
\t\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t\t}
\t\t\treturn;
\t\t}
\t}
\tif (xo1_rot == 2) {
\t\tui4r mx, my;
\t\tui3b *scr = (ui3b *)GetCurDrawBuff();
\t\tint stride = vMacScreenWidth / 8;
\t\tui4r l = left, r = right, t = top, b = bottom;
\t\tint px0, py0, px1, py1;
\t\tif (r > XO1_VIS_W) r = XO1_VIS_W;
\t\tif (b > XO1_VIS_H) b = XO1_VIS_H;
\t\tif (l < r && t < b && my_main_wind && my_gc) {
\t\t\tif (!xo1_rot_img) {
\t\t\t\txo1_rot_img = XCreateImage(x_display,
\t\t\t\t\tDefaultVisual(x_display, DefaultScreen(x_display)),
\t\t\t\t\t1, XYBitmap, 0, (char *)xo1_rot_buf,
\t\t\t\t\t1200, 900, 8, 150);
\t\t\t\tif (xo1_rot_img) {
\t\t\t\t\txo1_rot_img->bitmap_bit_order = MSBFirst;
\t\t\t\t\txo1_rot_img->byte_order = MSBFirst;
\t\t\t\t}
\t\t\t}
\t\t\tfor (my = t; my < b; my++) {
\t\t\t\tui3b *srow = scr + my * stride;
\t\t\t\tfor (mx = l; mx < r; mx++) {
\t\t\t\t\tint bit = (srow[mx >> 3] >> (7 - (mx & 7))) & 1;
\t\t\t\t\tint px = (XO1_VIS_W - 1 - (int)mx) * 2;
\t\t\t\t\tint py = (XO1_VIS_H - 1 - (int)my) * 2;
\t\t\t\t\tint idx = py * 150 + (px >> 3);
\t\t\t\t\tui3b mask = (ui3b)(0xC0 >> (px & 7));
\t\t\t\t\tif (bit) {
\t\t\t\t\t\txo1_rot_buf[idx] |= mask;
\t\t\t\t\t\txo1_rot_buf[idx + 150] |= mask;
\t\t\t\t\t} else {
\t\t\t\t\t\txo1_rot_buf[idx] &= (ui3b)(~mask);
\t\t\t\t\t\txo1_rot_buf[idx + 150] &= (ui3b)(~mask);
\t\t\t\t\t}
\t\t\t\t}
\t\t\t}
\t\t\tpx0 = (XO1_VIS_W - (int)r) * 2; px1 = (XO1_VIS_W - (int)l) * 2;
\t\t\tpy0 = (XO1_VIS_H - (int)b) * 2; py1 = (XO1_VIS_H - (int)t) * 2;
\t\t\tif (xo1_rot_img) {
\t\t\t\tXPutImage(x_display, my_main_wind, my_gc, xo1_rot_img,
\t\t\t\t\tpx0, py0, px0, py0, px1 - px0, py1 - py0);
\t\t\t}
\t\t\tif (xo1_zoom >= 2) xo1_loupe_dirty = trueblnr;
\t\t}
\t\treturn;
\t}"""
    assert s.count(old_h) == 1
    s = s.replace(old_h, new_h, 1)

open(p, "w").write(s)
print(f"Patched OSGLUXWN.c for {mode} successfully!")

# 3. Patch src/SGLUALSA.h so ALSA Broken Pipe / XRUN recovers cleanly via drop+prepare (fixes 60% CPU spin after SIGSTOP/SIGCONT!)
sp = "src/SGLUALSA.h"
ss = open(sp).read()
old_alsa = """\t\t} else if ((avail = My_snd_pcm_avail_update(pcm_handle)) < 0) {
\t\t\tfprintf(stderr, "pcm update error: %s\\n",
\t\t\t\tMy_snd_strerror(avail));
\t\t} else {"""
new_alsa = """\t\t} else if ((avail = My_snd_pcm_avail_update(pcm_handle)) < 0) {
\t\t\tMy_snd_pcm_drop(pcm_handle);
\t\t\tif (My_snd_pcm_prepare(pcm_handle) >= 0) {
\t\t\t\tMySound_StartPend = trueblnr;
\t\t\t\tgoto label_retry;
\t\t\t}
\t\t} else {"""
assert ss.count(old_alsa) == 1, "SGLUALSA pcm update error anchor missing"
ss = ss.replace(old_alsa, new_alsa, 1)
open(sp, "w").write(ss)
print("Patched SGLUALSA.h ALSA XRUN auto-recovery!")
