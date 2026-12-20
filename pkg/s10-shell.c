// SPDX-License-Identifier: MIT
/*
 * s10-shell: touch shell for the S10 pocket terminal, drawn with LVGL on the framebuffer.
 * Step 1: the lock screen. While locked it owns the whole screen and the touchscreen
 * (EVIOCGRAB, so the on-screen keyboard and the terminal get nothing) and asks for a PIN.
 *
 *   s10-shell lock                 lock now (reads the PIN hash from /etc/s10-lock)
 *   s10-shell lock --test-pin N    development: accept PIN N, give up after 90 s
 *
 * Amber phosphor look with the terminal's scanlines, S10 VT font (VT323) via LVGL's
 * TTF renderer. Keys act on touch-down and buzz, like s10-osk.
 */
#define _GNU_SOURCE
#include "lvgl/lvgl.h"
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define FONT       "A:/usr/share/fonts/s10-vt/S10VT-Regular.ttf"
#define TOUCH      "/dev/input/s10-touchscreen"
#define FBDEV      "/dev/fb0"
#define PIN_HASH   "/etc/s10-lock"
#define VIBRATOR   "/sys/class/timed_output/vibrator/enable"
#define SCANLINES  "/etc/s10-scanlines"
#define BATTERY    "/sys/class/power_supply/battery"
#define PIN_MAX    12
#define BUF_LINES  256

/* amber palette, as in s10-term / s10-osk */
#define C_BG     lv_color_make(5, 2, 0)
#define C_TEXT   lv_color_make(244, 178, 64)
#define C_DIM    lv_color_make(128, 88, 26)
#define C_KEY    lv_color_make(36, 24, 6)
#define C_WARN   lv_color_make(245, 130, 90)

static int scr_w, scr_h;

/* ---- framebuffer output: copy rendered areas into the visible page, with scanlines ---- */
static uint8_t *fb_mem;
static long fb_stride, fb_page;           /* bytes per row; byte offset of the visible page */
static int scan_period = 3;
static int fb_fd = -1;
static struct fb_var_screeninfo fb_var;

static int fb_open(void)
{
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	int fd = open(FBDEV, O_RDWR | O_CLOEXEC);
	if (fd < 0) return -1;
	if (ioctl(fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fix) < 0) return -1;
	fb_var = var;
	fb_fd = fd;
	if (var.bits_per_pixel != 16) { errno = EINVAL; return -1; }
	scr_w = var.xres;
	scr_h = var.yres;
	fb_stride = fix.line_length;
	fb_page = (long)var.yoffset * fb_stride;
	fb_mem = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fb_mem == MAP_FAILED) return -1;
	FILE *f = fopen(SCANLINES, "r");
	if (f) { if (fscanf(f, "%d", &scan_period) != 1) scan_period = 3; fclose(f); }
	return 0;
}

static int debug;
static long dbg_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}
static long dbg_down;                     /* time of the last touch-down, for latency logs */

static void fb_flush(lv_display_t *disp, const lv_area_t *a, uint8_t *px)
{
	if (debug && dbg_down)
		fprintf(stderr, "%ld flush %dx%d at %d,%d (+%ld ms after touch)%s\n", dbg_ms(),
		        lv_area_get_width(a), lv_area_get_height(a), a->x1, a->y1, dbg_ms() - dbg_down,
		        lv_display_flush_is_last(disp) ? " last" : "");
	int w = lv_area_get_width(a);
	const uint16_t *src = (const uint16_t *)px;
	for (int y = a->y1; y <= a->y2; y++, src += w) {
		uint16_t *dst = (uint16_t *)(fb_mem + fb_page + y * fb_stride) + a->x1;
		if (scan_period >= 2 && y % scan_period == scan_period - 1)
			for (int x = 0; x < w; x++) dst[x] = (src[x] >> 1) & 0x7BEF;   /* half bright */
		else
			memcpy(dst, src, w * 2);
	}
	/* command-mode panel: push the finished frame now instead of waiting for the
	 * refresher's next round (up to ~33 ms) */
	if (lv_display_flush_is_last(disp) && fb_fd >= 0)
		ioctl(fb_fd, FBIOPAN_DISPLAY, &fb_var);
	lv_display_flush_ready(disp);
}

/* ---- touchscreen: our own grabbed evdev reader ----
 * This touchscreen (sec_touchscreen) sends no BTN_TOUCH: a contact starts and ends with
 * ABS_MT_TRACKING_ID (>= 0 / -1), as s10-osk reads it. Only slot 0, the first finger.
 * A tap shorter than one read period still counts: a touch-down is reported as pressed
 * for one read even if the finger already lifted. */
static int touch_fd = -1;
static int abs_xmin, abs_xmax, abs_ymin, abs_ymax;
static int touch_x, touch_y, touch_down, touch_latched, slot, primary = -1;

static int touch_open(void)
{
	struct input_absinfo ax, ay;
	touch_fd = open(TOUCH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (touch_fd < 0) return -1;
	if (ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
	    ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0) return -1;
	abs_xmin = ax.minimum; abs_xmax = ax.maximum;
	abs_ymin = ay.minimum; abs_ymax = ay.maximum;
	if (abs_xmax <= abs_xmin) { abs_xmin = 0; abs_xmax = 4095; }
	if (abs_ymax <= abs_ymin) { abs_ymin = 0; abs_ymax = 4095; }
	/* exclusive: nothing else (s10-osk, the terminal) sees touches while locked */
	if (ioctl(touch_fd, EVIOCGRAB, 1) < 0) return -1;
	return 0;
}

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
	(void)indev;
	struct input_event ev;
	static int calls;
	static long last_report;
	if (debug && ++calls && dbg_ms() - last_report > 2000) {
		last_report = dbg_ms();
		errno = 0;
		ssize_t r = read(touch_fd, &ev, 0);
		fprintf(stderr, "%ld touch reader alive: %d calls, probe read %zd (%s)\n",
		        last_report, calls, r, strerror(errno));
	}
	while (read(touch_fd, &ev, sizeof ev) == sizeof ev) {
		if (ev.type != EV_ABS) continue;
		if (debug > 1) fprintf(stderr, "%ld ev abs 0x%x = %d (slot %d, primary %d)\n",
		                       dbg_ms(), ev.code, ev.value, slot, primary);
		if (ev.code == ABS_MT_SLOT) { slot = ev.value; continue; }
		/* the driver numbers contacts in rotating slots: follow the slot of the first finger */
		if (ev.code == ABS_MT_TRACKING_ID && ev.value >= 0 && primary < 0) primary = slot;
		if (slot != primary) continue;
		if (ev.code == ABS_MT_POSITION_X)
			touch_x = (ev.value - abs_xmin) * (scr_w - 1) / (abs_xmax - abs_xmin);
		else if (ev.code == ABS_MT_POSITION_Y)
			touch_y = (ev.value - abs_ymin) * (scr_h - 1) / (abs_ymax - abs_ymin);
		else if (ev.code == ABS_MT_TRACKING_ID) {
			touch_down = ev.value >= 0;
			if (touch_down) {
				touch_latched = 1;
				if (debug) {
					long evms = ev.time.tv_sec * 1000L + ev.time.tv_usec / 1000;
					struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt);
					dbg_down = dbg_ms();
					fprintf(stderr, "%ld touch-down read %ld ms after the kernel event\n", dbg_down,
					        rt.tv_sec * 1000L + rt.tv_nsec / 1000000L - evms);
				}
			} else {
				primary = -1;                       /* first finger lifted */
				if (debug) fprintf(stderr, "%ld touch-up at %d,%d\n", dbg_ms(), touch_x, touch_y);
			}
		}
	}
	data->point.x = touch_x;
	data->point.y = touch_y;
	data->state = (touch_down || touch_latched) ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
	touch_latched = 0;
}

static void buzz(void)
{
	int fd = open(VIBRATOR, O_WRONLY | O_CLOEXEC);   /* root only; silently skipped otherwise */
	if (fd >= 0) { (void)!write(fd, "18", 2); close(fd); }
}

/* ---- PIN ---- */
static char pin[PIN_MAX + 1];
static const char *test_pin;          /* development only */
static char hash[256];
static int failures;
static time_t wait_until;
static int unlocked;

static lv_obj_t *slots, *status_lbl, *clock_lbl, *date_lbl, *info_lbl;

static void show_slots(void)
{
	/* one block per digit typed, then an empty slot: "█ █ █ _" */
	char buf[PIN_MAX * 4 + 8] = "";
	size_t n = strlen(pin);
	for (size_t i = 0; i < n; i++) strcat(buf, i ? " \xe2\x96\x88" : "\xe2\x96\x88");
	if (n < PIN_MAX) strcat(buf, n ? " _" : "_");
	lv_label_set_text(slots, buf);
}

static void shake_cb(void *obj, int32_t v) { lv_obj_set_style_translate_x(obj, v, 0); }

static void shake(void)
{
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, slots);
	lv_anim_set_exec_cb(&a, shake_cb);
	lv_anim_set_values(&a, -40, 40);
	lv_anim_set_duration(&a, 60);
	lv_anim_set_playback_duration(&a, 60);
	lv_anim_set_repeat_count(&a, 3);
	lv_anim_set_completed_cb(&a, NULL);
	lv_anim_start(&a);
}

static int pin_ok(void)
{
	if (test_pin) return strcmp(pin, test_pin) == 0;
	const char *h = crypt(pin, hash);
	return h && strcmp(h, hash) == 0;
}

static void try_pin(void)
{
	if (time(NULL) < wait_until || !pin[0]) return;
	if (pin_ok()) {
		unlocked = 1;
		return;
	}
	failures++;
	int delay = failures < 3 ? 0 : (1 << (failures - 3));   /* 1, 2, 4 ... s after 3 tries */
	if (delay > 300) delay = 300;
	wait_until = time(NULL) + delay;
	memset(pin, 0, sizeof pin);
	show_slots();
	shake();
	lv_label_set_text_fmt(status_lbl, delay ? "WRONG PIN - WAIT %d S" : "WRONG PIN", delay);
}

#define ACTIVITY "/run/s10-shell-activity"

static void press_key(const char *k)
{
	/* tell s10-idle-blank someone is typing (it cannot see grabbed touches) */
	int a = open(ACTIVITY, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (a >= 0) close(a);
	buzz();
	if (!strcmp(k, "DEL")) {
		size_t n = strlen(pin);
		if (n) pin[n - 1] = 0;
	} else if (!strcmp(k, "OK")) {
		try_pin();
		return;
	} else if (strlen(pin) < PIN_MAX) {
		strcat(pin, k);
	}
	if (time(NULL) >= wait_until) lv_label_set_text(status_lbl, "");
	show_slots();
}

static void key_event(lv_event_t *e)          /* on touch-down, like the keyboard */
{
	const char *k = lv_event_get_user_data(e);
	if (!k) return;
	if (debug) fprintf(stderr, "%ld key %s at %d,%d (+%ld ms after touch)\n", dbg_ms(), k,
	                   touch_x, touch_y, dbg_ms() - dbg_down);
	press_key(k);
}

/* ---- the session: keep the terminal, keyboard and USB keyboards away while locked ---- */
#define LOCKED   "/run/s10-locked"
#define TMUX_SOCK "/tmp/tmux-10000/default"
#define MAX_KBD  16

static int kbd_fd[MAX_KBD], n_kbd;
static volatile sig_atomic_t stop_requested;

static pid_t find_pid(const char *comm, const char *cmdline_has)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	pid_t found = 0;
	if (!d) return 0;
	while (!found && (e = readdir(d))) {
		char path[64], buf[256];
		pid_t pid = atoi(e->d_name);
		if (pid <= 0) continue;
		snprintf(path, sizeof path, "/proc/%d/%s", pid, comm ? "comm" : "cmdline");
		FILE *f = fopen(path, "r");
		if (!f) continue;
		size_t n = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		buf[n] = 0;
		if (comm) { buf[strcspn(buf, "\n")] = 0; if (!strcmp(buf, comm)) found = pid; continue; }
		for (size_t i = 0; i < n; i++) if (!buf[i]) buf[i] = ' ';   /* cmdline is NUL-separated */
		if (strstr(buf, cmdline_has)) found = pid;
	}
	closedir(d);
	return found;
}

/* Grab every keyboard-like device except the phone buttons (gpio_keys: s10-idle-blank needs
 * Power to switch the screen), so no key press reaches the paused terminal. */
static void grab_keyboards(void)
{
	for (int i = 0; i < 32 && n_kbd < MAX_KBD; i++) {
		char path[32], name[64] = "";
		unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		ioctl(fd, EVIOCGNAME(sizeof name), name);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
		int has_a = keys[KEY_A / (8 * sizeof(long))] & (1UL << (KEY_A % (8 * sizeof(long))));
		if (!has_a || !strcmp(name, "gpio_keys") || ioctl(fd, EVIOCGRAB, 1) < 0) { close(fd); continue; }
		kbd_fd[n_kbd++] = fd;
		if (debug) fprintf(stderr, "grabbed keyboard %s (%s)\n", path, name);
	}
}

/* digits, Backspace and Enter from a USB keyboard type the PIN too */
static void read_keyboards(void)
{
	static const char *digit[] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", "9" };
	for (int i = 0; i < n_kbd; i++) {
		struct input_event ev;
		while (read(kbd_fd[i], &ev, sizeof ev) == sizeof ev) {
			if (ev.type != EV_KEY || ev.value != 1) continue;
			int c = ev.code;
			if (c >= KEY_1 && c <= KEY_9) press_key(digit[c - KEY_1 + 1]);
			else if (c == KEY_0) press_key("0");
			else if (c >= KEY_KP7 && c <= KEY_KP9) press_key(digit[c - KEY_KP7 + 7]);
			else if (c >= KEY_KP4 && c <= KEY_KP6) press_key(digit[c - KEY_KP4 + 4]);
			else if (c >= KEY_KP1 && c <= KEY_KP3) press_key(digit[c - KEY_KP1 + 1]);
			else if (c == KEY_KP0) press_key("0");
			else if (c == KEY_BACKSPACE) press_key("DEL");
			else if (c == KEY_ENTER || c == KEY_KPENTER) press_key("OK");
		}
	}
}

static pid_t fbterm_pid;

static void session_begin(void)
{
	int fd = open(LOCKED, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd >= 0) { dprintf(fd, "%d\n", getpid()); close(fd); }
	fbterm_pid = find_pid("fbterm", NULL);
	if (fbterm_pid) kill(fbterm_pid, SIGSTOP);    /* the terminal must not draw over us */
	grab_keyboards();
}

static void session_end(void)
{
	for (int i = 0; i < n_kbd; i++) { ioctl(kbd_fd[i], EVIOCGRAB, 0); close(kbd_fd[i]); }
	n_kbd = 0;
	unlink(LOCKED);
	/* black first, so no lock-screen pixels survive where nobody repaints (the gap between
	 * the terminal's last row and the keyboard, or a hidden keyboard's strip) */
	if (fb_mem) {
		memset(fb_mem + fb_page, 0, (size_t)fb_stride * scr_h);
		if (fb_fd >= 0) ioctl(fb_fd, FBIOPAN_DISPLAY, &fb_var);
	}
	if (fbterm_pid) kill(fbterm_pid, SIGCONT);
	/* repaint: tmux redraws every cell through fbterm, then the keyboard redraws itself */
	/* from outside tmux there is no "current client": name each one */
	if (fork() == 0) {
		execl("/bin/sh", "sh", "-c",
		      "for c in $(tmux -S " TMUX_SOCK " list-clients -F '#{client_name}'); do "
		      "tmux -S " TMUX_SOCK " refresh-client -t \"$c\"; done", (char *)NULL);
		_exit(127);
	}
	pid_t osk = find_pid(NULL, "/usr/bin/s10-osk");
	if (osk) kill(osk, SIGUSR1);
}

static void on_stop(int sig) { (void)sig; stop_requested = 1; }

/* already locked (another s10-shell holds the lock marker and is alive)? */
static int already_locked(void)
{
	FILE *f = fopen(LOCKED, "r");
	int pid = 0;
	if (!f) return 0;
	if (fscanf(f, "%d", &pid) != 1) pid = 0;
	fclose(f);
	return pid > 0 && pid != getpid() && kill(pid, 0) == 0;
}

/* ---- status line, clock ---- */
static int read_int(const char *path, int dflt)
{
	FILE *f = fopen(path, "r");
	int v = dflt;
	if (f) { if (fscanf(f, "%d", &v) != 1) v = dflt; fclose(f); }
	return v;
}

static void update_info(void)
{
	char status[32] = "", bars[32] = "";
	FILE *f = fopen(BATTERY "/status", "r");
	if (f) { if (!fgets(status, sizeof status, f)) status[0] = 0; fclose(f); }
	int cap = read_int(BATTERY "/capacity", 0);
	int charging = !strncmp(status, "Charging", 8) || !strncmp(status, "Full", 4);
	/* Wi-Fi signal from "iw dev wlan0 link" (this driver has no /proc/net/wireless), as 0-4 bars */
	int dbm = 0;
	f = popen("iw dev wlan0 link 2>/dev/null", "r");
	if (f) {
		char line[256];
		while (fgets(line, sizeof line, f))
			if (strstr(line, "signal:")) sscanf(strstr(line, "signal:") + 7, "%d", &dbm);
		pclose(f);
	}
	if (dbm >= 0) strcpy(bars, "NO NET");
	else {
		static const char *b[] = { "\xe2\x96\x82", "\xe2\x96\x84", "\xe2\x96\x86", "\xe2\x96\x88" };
		int n = dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : dbm >= -85 ? 1 : 0;
		for (int i = 0; i < n; i++) strcat(bars, b[i]);
		for (int i = n; i < 4; i++) strcat(bars, "_");
	}
	lv_label_set_text_fmt(info_lbl, "%s   %s%d%%", bars, charging ? "+" : "", cap);
}

static void tick(lv_timer_t *t)
{
	static int n;
	(void)t;
	time_t now = time(NULL);
	struct tm tm;
	char buf[64];
	localtime_r(&now, &tm);
	/* only when the minute changes: the 300 px clock is the biggest redraw on screen */
	strftime(buf, sizeof buf, "%H:%M", &tm);
	if (strcmp(buf, lv_label_get_text(clock_lbl))) {
		lv_label_set_text(clock_lbl, buf);
		strftime(buf, sizeof buf, "%A %d %B", &tm);
		lv_label_set_text(date_lbl, buf);
	}
	if (n++ % 15 == 0) update_info();
	if (wait_until && now >= wait_until && failures >= 3) {
		wait_until = 0;
		lv_label_set_text(status_lbl, "");
	}
}

static lv_obj_t *label(lv_obj_t *parent, lv_font_t *font, lv_color_t color, lv_align_t align, int x, int y)
{
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, font, 0);
	lv_obj_set_style_text_color(l, color, 0);
	lv_obj_align(l, align, x, y);
	lv_label_set_text(l, "");
	return l;
}

static void build_lock_screen(void)
{
	lv_font_t *huge = lv_tiny_ttf_create_file(FONT, 300);
	lv_font_t *big = lv_tiny_ttf_create_file(FONT, 100);
	lv_font_t *mid = lv_tiny_ttf_create_file(FONT, 75);

	lv_obj_t *scr = lv_screen_active();
	lv_obj_set_style_bg_color(scr, C_BG, 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

	/* status line, like the terminal's: name left, Wi-Fi and battery right */
	lv_obj_t *name = label(scr, mid, C_DIM, LV_ALIGN_TOP_LEFT, 60, 40);
	lv_label_set_text(name, "S10");
	info_lbl = label(scr, mid, C_TEXT, LV_ALIGN_TOP_RIGHT, -60, 40);
	lv_obj_t *rule = lv_obj_create(scr);
	lv_obj_set_size(rule, scr_w - 120, 3);
	lv_obj_align(rule, LV_ALIGN_TOP_MID, 0, 140);
	lv_obj_set_style_bg_color(rule, C_DIM, 0);
	lv_obj_set_style_border_width(rule, 0, 0);
	lv_obj_set_style_radius(rule, 0, 0);

	clock_lbl = label(scr, huge, C_TEXT, LV_ALIGN_TOP_MID, 0, 260);
	date_lbl = label(scr, mid, C_DIM, LV_ALIGN_TOP_MID, 0, 580);
	lv_obj_t *locked = label(scr, mid, C_DIM, LV_ALIGN_TOP_MID, 0, 780);
	lv_label_set_text(locked, "ENTER PIN");
	slots = label(scr, big, C_TEXT, LV_ALIGN_TOP_MID, 0, 880);
	status_lbl = label(scr, mid, C_WARN, LV_ALIGN_TOP_MID, 0, 1030);
	show_slots();
	tick(NULL);
	lv_timer_create(tick, 1000, NULL);

	/* 12 separate buttons, not one button matrix: a press then redraws only that key
	 * (the matrix repainted all 12 keys, about 100 ms, on every press) */
	static const char *keys[] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "DEL", "0", "OK" };
	const int gap = 36, left = 60, bottom = 80;
	const int kw = (scr_w - 2 * left - 2 * gap) / 3, kh = (1640 - 3 * gap) / 4;
	const int top = scr_h - bottom - (4 * kh + 3 * gap);
	static lv_style_t key, pressed;
	lv_style_init(&key);
	lv_style_set_bg_color(&key, C_KEY);
	lv_style_set_bg_opa(&key, LV_OPA_COVER);
	lv_style_set_border_color(&key, C_DIM);
	lv_style_set_border_width(&key, 3);
	lv_style_set_radius(&key, 0);
	lv_style_set_shadow_width(&key, 0);
	lv_style_set_text_font(&key, big);
	lv_style_set_text_color(&key, C_TEXT);
	lv_style_init(&pressed);
	lv_style_set_bg_color(&pressed, C_TEXT);
	lv_style_set_text_color(&pressed, C_BG);
	for (int i = 0; i < 12; i++) {
		lv_obj_t *b = lv_button_create(scr);
		lv_obj_remove_style_all(b);
		lv_obj_add_style(b, &key, 0);
		lv_obj_add_style(b, &pressed, LV_STATE_PRESSED);
		lv_obj_set_size(b, kw, kh);
		lv_obj_set_pos(b, left + (i % 3) * (kw + gap), top + (i / 3) * (kh + gap));
		lv_obj_t *t = lv_label_create(b);
		lv_label_set_text(t, keys[i]);
		lv_obj_center(t);
		lv_obj_add_event_cb(b, key_event, LV_EVENT_PRESSED, (void *)keys[i]);
	}
}

static int read_hash(void)
{
	FILE *f = fopen(PIN_HASH, "r");
	if (!f) return -1;
	int ok = fgets(hash, sizeof hash, f) != NULL;
	fclose(f);
	hash[strcspn(hash, "\r\n")] = 0;
	return ok && hash[0] == '$' ? 0 : -1;
}

static void render_ev(lv_event_t *e)      /* debug: how long each frame takes to render */
{
	static long start;
	if (lv_event_get_code(e) == LV_EVENT_RENDER_START) start = dbg_ms();
	else if (dbg_down) fprintf(stderr, "%ld frame rendered in %ld ms (+%ld ms after touch)\n",
	                           dbg_ms(), dbg_ms() - start, dbg_ms() - dbg_down);
}

static uint32_t tick_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000U + ts.tv_nsec / 1000000U);
}

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* s10-shell set-pin: ask twice (no echo), store a salted SHA-512 crypt hash, root only */
static int read_secret(const char *prompt, char *out, size_t len)
{
	struct termios old, quiet;
	int tty = isatty(0);
	fputs(prompt, stderr);
	if (tty) { tcgetattr(0, &old); quiet = old; quiet.c_lflag &= ~ECHO; tcsetattr(0, TCSANOW, &quiet); }
	int ok = fgets(out, len, stdin) != NULL;
	if (tty) { tcsetattr(0, TCSANOW, &old); fputc('\n', stderr); }
	out[strcspn(out, "\r\n")] = 0;
	return ok;
}

static int set_pin(void)
{
	char a[64], b[64], salt[32] = "$6$";
	static const char set[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	if (!read_secret("New PIN (4-12 digits): ", a, sizeof a) || !read_secret("Again: ", b, sizeof b)) return 1;
	size_t n = strlen(a);
	if (strcmp(a, b)) { fprintf(stderr, "The PINs differ; nothing changed.\n"); return 1; }
	if (n < 4 || n > PIN_MAX || strspn(a, "0123456789") != n) {
		fprintf(stderr, "Use 4 to %d digits; nothing changed.\n", PIN_MAX);
		return 1;
	}
	unsigned char r[16];
	FILE *u = fopen("/dev/urandom", "r");
	if (!u || fread(r, 1, sizeof r, u) != sizeof r) { fprintf(stderr, "no randomness\n"); return 1; }
	fclose(u);
	for (int i = 0; i < 16; i++) salt[3 + i] = set[r[i] % 64];
	salt[19] = '$'; salt[20] = 0;
	const char *h = crypt(a, salt);
	memset(a, 0, sizeof a); memset(b, 0, sizeof b);
	if (!h || strncmp(h, "$6$", 3)) { fprintf(stderr, "crypt failed\n"); return 1; }
	int fd = open(PIN_HASH ".new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) { perror(PIN_HASH); return 1; }
	dprintf(fd, "%s\n", h);
	close(fd);
	if (rename(PIN_HASH ".new", PIN_HASH) < 0) { perror(PIN_HASH); return 1; }
	fprintf(stderr, "PIN set. The phone locks when the screen goes off.\n");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "set-pin")) return set_pin();
	if (argc < 2 || strcmp(argv[1], "lock")) {
		fprintf(stderr, "usage: s10-shell lock [--test-pin N] | s10-shell set-pin\n");
		return 2;
	}
	if (argc == 4 && !strcmp(argv[2], "--test-pin")) test_pin = argv[3];
	debug = getenv("S10_SHELL_DEBUG") ? atoi(getenv("S10_SHELL_DEBUG")) : 0;
	if (!test_pin && read_hash() < 0) {
		fprintf(stderr, "s10-shell: no PIN set (%s); not locking\n", PIN_HASH);
		return 1;
	}
	if (already_locked()) return 0;
	signal(SIGTERM, on_stop);
	signal(SIGINT, on_stop);
	signal(SIGHUP, on_stop);
	signal(SIGCHLD, SIG_IGN);                 /* the tmux refresh child needs no waiting */
	if (fb_open() < 0) {
		fprintf(stderr, "s10-shell: %s: %s\n", FBDEV, strerror(errno));
		return 1;
	}
	if (touch_open() < 0) {
		fprintf(stderr, "s10-shell: touchscreen %s: %s\n", TOUCH, strerror(errno));
		return 1;
	}

	lv_init();
	lv_tick_set_cb(tick_ms);                  /* LVGL's clock: timers, touch reading, animations */
	lv_display_t *disp = lv_display_create(scr_w, scr_h);
	lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
	static uint8_t *buf;
	size_t bufsize = (size_t)scr_w * BUF_LINES * 2;
	buf = malloc(bufsize);
	lv_display_set_buffers(disp, buf, NULL, bufsize, LV_DISPLAY_RENDER_MODE_PARTIAL);
	lv_display_set_flush_cb(disp, fb_flush);
	if (debug) {
		lv_display_add_event_cb(disp, render_ev, LV_EVENT_RENDER_START, NULL);
		lv_display_add_event_cb(disp, render_ev, LV_EVENT_RENDER_READY, NULL);
	}

	lv_indev_t *indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, touch_read);

	session_begin();
	build_lock_screen();

	long start = now_ms();
	while (!unlocked && !stop_requested) {
		uint32_t idle = lv_timer_handler();
		read_keyboards();
		if (test_pin && now_ms() - start > 90000) break;   /* development safety exit */
		usleep((idle > 5 ? 5 : idle) * 1000);               /* poll touch every 5 ms */
	}
	ioctl(touch_fd, EVIOCGRAB, 0);
	close(touch_fd);
	memset(pin, 0, sizeof pin);
	session_end();
	return unlocked ? 0 : 3;
}
