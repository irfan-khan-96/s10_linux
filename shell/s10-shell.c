// SPDX-License-Identifier: MIT
/*
 * s10-shell: touch shell for the S10 pocket terminal, drawn with LVGL on the framebuffer.
 * Step 1: the lock screen. While locked it owns the whole screen and the touchscreen
 * (EVIOCGRAB, so the on-screen keyboard and the terminal get nothing) and asks for a PIN.
 *
 *   s10-shell lock                 lock now (reads the PIN hash from /etc/s10-lock)
 *   s10-shell lock --test-pin N    development: accept PIN N, give up after 90 s
 *
 * Amber phosphor look, S10 VT font (VT323) via LVGL's TTF renderer.
 */
#define _GNU_SOURCE
#include "lvgl/lvgl.h"
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FONT       "A:/usr/share/fonts/s10-vt/S10VT-Regular.ttf"
#define TOUCH      "/dev/input/s10-touchscreen"
#define PIN_HASH   "/etc/s10-lock"
#define PIN_MAX    12

/* amber palette, as in s10-term / s10-osk */
#define C_BG     lv_color_make(5, 2, 0)
#define C_TEXT   lv_color_make(244, 178, 64)
#define C_DIM    lv_color_make(128, 88, 26)
#define C_KEY    lv_color_make(36, 24, 6)
#define C_WARN   lv_color_make(245, 130, 90)

static int touch_fd = -1;
static int abs_xmin, abs_xmax, abs_ymin, abs_ymax, scr_w, scr_h;
static int touch_x, touch_y, touch_down;

static char pin[PIN_MAX + 1];
static const char *test_pin;          /* development only */
static char hash[256];
static int failures;
static time_t wait_until;
static int unlocked;

static lv_obj_t *dots, *status_lbl, *clock_lbl, *date_lbl;

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* ---- touchscreen: our own grabbed evdev reader (multitouch protocol, first contact) ---- */
static int touch_open(void)
{
	struct input_absinfo ax, ay;
	touch_fd = open(TOUCH, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (touch_fd < 0) return -1;
	if (ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
	    ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0) return -1;
	abs_xmin = ax.minimum; abs_xmax = ax.maximum;
	abs_ymin = ay.minimum; abs_ymax = ay.maximum;
	/* exclusive: nothing else (s10-osk, the terminal) sees touches while locked */
	if (ioctl(touch_fd, EVIOCGRAB, 1) < 0) return -1;
	return 0;
}

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
	(void)indev;
	struct input_event ev;
	while (read(touch_fd, &ev, sizeof ev) == sizeof ev) {
		if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_X)
			touch_x = (ev.value - abs_xmin) * (scr_w - 1) / (abs_xmax - abs_xmin);
		else if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_Y)
			touch_y = (ev.value - abs_ymin) * (scr_h - 1) / (abs_ymax - abs_ymin);
		else if (ev.type == EV_KEY && ev.code == BTN_TOUCH)
			touch_down = ev.value;
		else if (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID && ev.value == -1)
			touch_down = 0;
	}
	data->point.x = touch_x;
	data->point.y = touch_y;
	data->state = touch_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* ---- PIN ---- */
static void show_dots(void)
{
	char buf[PIN_MAX * 2 + 1] = "";
	size_t n = strlen(pin);
	for (size_t i = 0; i < n; i++) strcat(buf, i ? " *" : "*");
	lv_label_set_text(dots, n ? buf : "_");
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
	show_dots();
	lv_label_set_text_fmt(status_lbl, delay ? "WRONG PIN - WAIT %d S" : "WRONG PIN", delay);
}

static void key_event(lv_event_t *e)
{
	lv_obj_t *m = lv_event_get_target(e);
	const char *k = lv_buttonmatrix_get_button_text(m, lv_buttonmatrix_get_selected_button(m));
	if (!k) return;
	if (!strcmp(k, "DEL")) {
		size_t n = strlen(pin);
		if (n) pin[n - 1] = 0;
	} else if (!strcmp(k, "OK")) {
		try_pin();
		return;
	} else if (strlen(pin) < PIN_MAX) {
		strcat(pin, k);
	}
	lv_label_set_text(status_lbl, "");
	show_dots();
}

/* ---- screen ---- */
static void tick_clock(lv_timer_t *t)
{
	(void)t;
	time_t now = time(NULL);
	struct tm tm;
	char buf[64];
	localtime_r(&now, &tm);
	strftime(buf, sizeof buf, "%H:%M", &tm);
	lv_label_set_text(clock_lbl, buf);
	strftime(buf, sizeof buf, "%A %d %B", &tm);
	lv_label_set_text(date_lbl, buf);
	if (wait_until && now >= wait_until && failures >= 3) {
		wait_until = 0;
		lv_label_set_text(status_lbl, "");
	}
}

static lv_obj_t *label(lv_obj_t *parent, lv_font_t *font, lv_color_t color, lv_align_t align, int y)
{
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, font, 0);
	lv_obj_set_style_text_color(l, color, 0);
	lv_obj_align(l, align, 0, y);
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

	clock_lbl = label(scr, huge, C_TEXT, LV_ALIGN_TOP_MID, 220);
	date_lbl = label(scr, mid, C_DIM, LV_ALIGN_TOP_MID, 540);
	lv_obj_t *locked = label(scr, mid, C_DIM, LV_ALIGN_TOP_MID, 760);
	lv_label_set_text(locked, "LOCKED - ENTER PIN");
	dots = label(scr, big, C_TEXT, LV_ALIGN_TOP_MID, 880);
	status_lbl = label(scr, mid, C_WARN, LV_ALIGN_TOP_MID, 1020);
	show_dots();
	tick_clock(NULL);
	lv_timer_create(tick_clock, 1000, NULL);

	static const char *map[] = { "1", "2", "3", "\n", "4", "5", "6", "\n",
	                             "7", "8", "9", "\n", "DEL", "0", "OK", "" };
	lv_obj_t *pad = lv_buttonmatrix_create(scr);
	lv_buttonmatrix_set_map(pad, map);
	lv_obj_set_size(pad, scr_w - 120, 1640);
	lv_obj_align(pad, LV_ALIGN_BOTTOM_MID, 0, -80);
	lv_obj_set_style_bg_opa(pad, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(pad, 0, 0);
	lv_obj_set_style_pad_all(pad, 0, 0);
	lv_obj_set_style_pad_gap(pad, 36, 0);
	lv_obj_set_style_bg_color(pad, C_KEY, LV_PART_ITEMS);
	lv_obj_set_style_bg_opa(pad, LV_OPA_COVER, LV_PART_ITEMS);
	lv_obj_set_style_border_color(pad, C_DIM, LV_PART_ITEMS);
	lv_obj_set_style_border_width(pad, 3, LV_PART_ITEMS);
	lv_obj_set_style_radius(pad, 0, LV_PART_ITEMS);
	lv_obj_set_style_shadow_width(pad, 0, LV_PART_ITEMS);
	lv_obj_set_style_text_font(pad, big, LV_PART_ITEMS);
	lv_obj_set_style_text_color(pad, C_TEXT, LV_PART_ITEMS);
	lv_obj_set_style_bg_color(pad, C_TEXT, LV_PART_ITEMS | LV_STATE_PRESSED);
	lv_obj_set_style_text_color(pad, C_BG, LV_PART_ITEMS | LV_STATE_PRESSED);
	lv_obj_add_event_cb(pad, key_event, LV_EVENT_VALUE_CHANGED, NULL);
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

int main(int argc, char **argv)
{
	if (argc < 2 || strcmp(argv[1], "lock")) {
		fprintf(stderr, "usage: s10-shell lock [--test-pin N]\n");
		return 2;
	}
	if (argc == 4 && !strcmp(argv[2], "--test-pin")) test_pin = argv[3];
	if (!test_pin && read_hash() < 0) {
		fprintf(stderr, "s10-shell: no PIN set (%s); not locking\n", PIN_HASH);
		return 1;
	}

	lv_init();
	lv_display_t *disp = lv_linux_fbdev_create();
	lv_linux_fbdev_set_file(disp, "/dev/fb0");
	scr_w = lv_display_get_horizontal_resolution(disp);
	scr_h = lv_display_get_vertical_resolution(disp);

	if (touch_open() < 0) {
		fprintf(stderr, "s10-shell: touchscreen %s: %s\n", TOUCH, strerror(errno));
		return 1;
	}
	lv_indev_t *indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, touch_read);

	build_lock_screen();

	long start = now_ms(), last_full = 0;
	while (!unlocked) {
		uint32_t idle = lv_timer_handler();
		long t = now_ms();
		/* the terminal underneath may still draw: repaint everything once a second */
		if (t - last_full > 1000) {
			lv_obj_invalidate(lv_screen_active());
			last_full = t;
		}
		if (test_pin && t - start > 90000) break;          /* development safety exit */
		usleep((idle > 16 ? 16 : idle) * 1000);
	}
	ioctl(touch_fd, EVIOCGRAB, 0);
	close(touch_fd);
	memset(pin, 0, sizeof pin);
	return unlocked ? 0 : 3;
}
