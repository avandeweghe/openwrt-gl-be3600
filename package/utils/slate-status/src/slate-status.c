// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * slate-status - router status pages for the GL.iNet Slate 7 (GL-BE3600)
 * 284x76 side screen.
 *
 * Based on slate-spinner from the same OpenWrt port: the framebuffer
 * open/rotate/RGB565 blit, the backlight writer, the CST816x touch node
 * discovery, the UTF-8 decoder, the anti-aliased glyph blending and the PPM
 * test output are taken from it.
 *
 * Four pages, cycled by swiping left/right (dots top right show which):
 *   1 Status   Online/Offline (WAN up), WAN IPv4, uptime, max CPU temp
 *   2 Wi-Fi    SSID, per band channel and client count
 *   3 Traffic  WAN down/up rate and a 60 s graph
 *   4 System   memory used, load average, firmware
 *
 * Touch: a tap wakes the screen; swipe up/down changes the backlight level
 * (1..11, overlay bar for 1.5 s); a long press turns the screen off/on. The
 * screen dims after -d seconds and goes dark after -o seconds without touch.
 *
 * Data: /proc and /sys every second; ubus (WAN) and iw (Wi-Fi) every 5 s
 * while the screen is on. The Wi-Fi key and /etc/shadow are never read.
 *
 *   slate-status [-f /dev/fb0] [-r 0|90|180|270] [-b brightness]
 *                [-i /dev/input/eventN] [-d dim_s] [-o off_s]
 *                [-t prefix]   render the pages to prefix-N.ppm and exit:
 *                              1-4 pages, 5 brightness overlay, with -D
 *                              also 6-7 Status/Wi-Fi with WAN and 5G down
 *                [-D]          built-in demo data instead of the system's
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "font_status.h"

#define CANVAS_W	284
#define CANVAS_H	76

#define NPAGES		4
#define MIN_FRAME_MS	250	/* render at most ~4 fps */
#define FAST_MS		1000	/* /proc, /sys, traffic sample */
#define SLOW_MS		5000	/* ubus, iw (popen) */
#define OVERLAY_MS	1500	/* brightness overlay */
#define MENU_DEBOUNCE_MS 1000	/* long-press key repeat guard */
#define TOUCH_RETRY_MS	2000	/* re-scan for the touch node if missing */

#define BL_MIN		1
#define BL_MAX		11
#define DIM_LEVEL	2
#define DEF_BRIGHTNESS	8
#define DEF_DIM_S	30
#define DEF_OFF_S	120

#define HIST		60	/* traffic graph samples, one per second */

/*
 * Swipe direction. The CST816x reports gestures as KEY_LEFT/RIGHT/UP/DOWN.
 * By default a KEY_LEFT (finger moving right to left) goes to the next page
 * and KEY_UP raises the brightness. Build with -DSWIPE_FLIP_LR=1 or
 * -DSWIPE_FLIP_UD=1 to invert either axis. Rotation 180 inverts both at
 * run time (the controller reports in panel coordinates).
 */
#ifndef SWIPE_FLIP_LR
#define SWIPE_FLIP_LR	1	/* measured on the device: KEY_LEFT is a left-to-right swipe */
#endif
#ifndef SWIPE_FLIP_UD
#define SWIPE_FLIP_UD	0
#endif

/* layout */
#define MARGIN		6
#define HEAD_BASE	23	/* headline baseline */
#define ROW1_BASE	46
#define ROW2_BASE	67
#define VAL_X		56	/* value column after a row label */
#define DOT_R		2.6f
#define DOT_STEP	10
#define DOT_Y		13
#define DOTS_W		(DOT_STEP * (NPAGES - 1) + 6)
#define HEAD_MAX_W	(CANVAS_W - 2 * MARGIN - DOTS_W - 8)

#define GRAPH_X		154
#define GRAPH_W		(2 * HIST)
#define GRAPH_TOP	28
#define GRAPH_BOT	70

#define MAX_CHARS	128

#define WIFI_N		2

struct rgb {
	uint8_t r, g, b;
};

static const struct rgb c_white = { 255, 255, 255 };
static const struct rgb c_label = { 140, 140, 150 };
static const struct rgb c_dim = { 70, 70, 76 };
static const struct rgb c_green = { 80, 220, 110 };
static const struct rgb c_red = { 240, 85, 70 };
static const struct rgb c_orange = { 217, 119, 87 };	/* slate-spinner's star */
static const struct rgb c_amber = { 240, 190, 60 };
static const struct rgb c_panel = { 22, 22, 26 };
static const struct rgb c_border = { 90, 90, 100 };

static uint8_t canvas[CANVAS_H][CANVAS_W][3];
static uint8_t shown[CANVAS_H][CANVAS_W][3];	/* last frame blitted */
static bool shown_valid;

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --- text (from slate-spinner) ----------------------------------------- */

static uint32_t utf8_next(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t cp;
	int n;

	if (p[0] < 0x80) {
		cp = p[0];
		n = 1;
	} else if ((p[0] & 0xE0) == 0xC0) {
		cp = p[0] & 0x1F;
		n = 2;
	} else if ((p[0] & 0xF0) == 0xE0) {
		cp = p[0] & 0x0F;
		n = 3;
	} else {
		cp = p[0] & 0x07;
		n = 4;
	}
	for (int i = 1; i < n; i++) {
		if ((p[i] & 0xC0) != 0x80) {
			n = i;
			break;
		}
		cp = (cp << 6) | (p[i] & 0x3F);
	}
	*s += n;
	return cp;
}

static int utf8_decode(const char *s, uint32_t *out, int max)
{
	int n = 0;

	while (*s && n < max)
		out[n++] = utf8_next(&s);
	return n;
}

static const struct sg_glyph *find_glyph(const struct sg_face *f, uint32_t cp)
{
	for (int i = 0; i < f->nglyphs; i++)
		if (f->glyphs[i].cp == cp)
			return &f->glyphs[i];
	if (cp != '?')
		return find_glyph(f, '?');
	return NULL;
}

static void blend(int x, int y, const struct rgb *c, float a)
{
	uint8_t *px;

	if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H || a <= 0.0f)
		return;
	if (a > 1.0f)
		a = 1.0f;
	px = canvas[y][x];
	px[0] = px[0] + (c->r - px[0]) * a;
	px[1] = px[1] + (c->g - px[1]) * a;
	px[2] = px[2] + (c->b - px[2]) * a;
}

static void draw_glyph(const struct sg_face *f, const struct sg_glyph *g,
		       int pen_x, int base_y, const struct rgb *col, float alpha)
{
	const uint8_t *bm = f->pixels + g->off;
	int ox = pen_x + g->bx, oy = base_y + g->by;

	for (int j = 0; j < g->h; j++)
		for (int i = 0; i < g->w; i++) {
			uint8_t a = bm[j * g->w + i];

			if (a)
				blend(ox + i, oy + j, col, (a / 255.0f) * alpha);
		}
}

/* draw n code points; col NULL only measures. Returns the pen after them */
static int draw_cps(const struct sg_face *f, int pen_x, int base_y,
		    const uint32_t *cps, int n, const struct rgb *col)
{
	int x16 = pen_x * 16;

	for (int i = 0; i < n; i++) {
		const struct sg_glyph *g = find_glyph(f, cps[i]);

		if (!g)
			continue;
		if (col)
			draw_glyph(f, g, x16 >> 4, base_y, col, 1.0f);
		x16 += g->adv16;
	}
	return (x16 + 15) >> 4;
}

static int text_width(const struct sg_face *f, const char *s)
{
	uint32_t cps[MAX_CHARS];
	int n = utf8_decode(s, cps, MAX_CHARS);

	return draw_cps(f, 0, 0, cps, n, NULL);
}

/*
 * Draw s at (x, base), cut down to maxw pixels with a "..." tail if it does
 * not fit. Returns the pen position after the text.
 */
static int draw_text(const struct sg_face *f, int x, int base, const char *s,
		     const struct rgb *col, int maxw)
{
	uint32_t cps[MAX_CHARS + 3];
	int n = utf8_decode(s, cps, MAX_CHARS);
	int dots = text_width(f, "...");

	if (maxw > 0 && draw_cps(f, 0, 0, cps, n, NULL) > maxw) {
		while (n > 0 && draw_cps(f, 0, 0, cps, n, NULL) + dots > maxw)
			n--;
		while (n > 0 && cps[n - 1] == ' ')
			n--;
		cps[n++] = '.';
		cps[n++] = '.';
		cps[n++] = '.';
	}
	return draw_cps(f, x, base, cps, n, col);
}

static int draw_right(const struct sg_face *f, int right, int base,
		      const char *s, const struct rgb *col)
{
	return draw_text(f, right - text_width(f, s), base, s, col, 0);
}

/* --- shapes ------------------------------------------------------------- */

static void fill_rect(int x, int y, int w, int h, const struct rgb *c, float a)
{
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++)
			blend(i, j, c, a);
}

static void fill_circle(float cx, float cy, float r, const struct rgb *c)
{
	for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
		for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			float a = r + 0.5f - sqrtf(dx * dx + dy * dy);

			blend(x, y, c, a);
		}
}

/* vertical span between two y values (inclusive), 2 px wide */
static void vspan(int x, int y0, int y1, const struct rgb *c, float a)
{
	if (y0 > y1) {
		int t = y0;

		y0 = y1;
		y1 = t;
	}
	fill_rect(x, y0, 2, y1 - y0 + 1, c, a);
}

/* --- data ------------------------------------------------------------- */

struct wifi {
	const char *ifname, *band;
	bool on;
	char ssid[64];
	int channel, clients;
};

struct sysdata {
	bool wan_up;		/* some interface holds a default route */
	char wan_ip[48];
	char wan_dev[32];	/* l3_device of the uplink in use, or "wan" */
	char wan_label[8];	/* "WAN", or "USB" for a tethered phone/modem */
	double uptime;
	bool have_temp;
	int temp_mc;
	bool have_mem;
	int mem_pct;
	char load[32];
	char fw[96];
	struct wifi wifi[WIFI_N];
	double rx_rate, tx_rate;	/* bytes/s */
	float hist_rx[HIST], hist_tx[HIST];
	int hist_n, hist_pos;
	bool have_last;
	char last_dev[32];
	uint64_t last_rx, last_tx;
	int64_t last_t;
};

static char thermal_paths[8][96];
static int nthermal;

static int read_file(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(buf, 1, len - 1, f);
	buf[n] = 0;
	fclose(f);
	return (int)n;
}

static bool read_u64(const char *path, uint64_t *v)
{
	char buf[32];

	if (read_file(path, buf, sizeof(buf)) <= 0)
		return false;
	*v = strtoull(buf, NULL, 10);
	return true;
}

/* run a fixed command, collect up to len-1 bytes of its stdout */
static size_t run_cmd(const char *cmd, char *buf, size_t len)
{
	FILE *p = popen(cmd, "r");
	size_t n = 0, r;

	buf[0] = 0;
	if (!p)
		return 0;
	while (n < len - 1 && (r = fread(buf + n, 1, len - 1 - n, p)) > 0)
		n += r;
	buf[n] = 0;
	/* drain whatever did not fit so the child is not left blocked */
	if (n == len - 1) {
		char junk[512];

		while (fread(junk, 1, sizeof(junk), p) > 0)
			;
	}
	pclose(p);
	return n;
}

/* minimal JSON: the string value of the first "key" after p */
static bool json_str(const char *p, const char *key, char *out, size_t len)
{
	char pat[48];
	const char *s;
	size_t n = 0;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	s = strstr(p, pat);
	if (!s)
		return false;
	s += strlen(pat);
	while (*s == ' ' || *s == '\t' || *s == '\n')
		s++;
	if (*s++ != ':')
		return false;
	while (*s == ' ' || *s == '\t' || *s == '\n')
		s++;
	if (*s++ != '"')
		return false;
	while (*s && *s != '"' && n < len - 1)
		out[n++] = *s++;
	out[n] = 0;
	return true;
}

static bool json_true(const char *p, const char *key)
{
	char pat[48];
	const char *s;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	s = strstr(p, pat);
	if (!s)
		return false;
	s += strlen(pat);
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == ':')
		s++;
	return !strncmp(s, "true", 4);
}

/* keep only characters that are safe in a /sys path component */
static void sanitize_ifname(char *s)
{
	for (char *p = s; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
		      *p == '.' || *p == '@')) {
			*p = 0;
			break;
		}
}

static long json_int(const char *p, const char *key, long dflt)
{
	char pat[48];
	const char *s;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	s = strstr(p, pat);
	if (!s)
		return dflt;
	s += strlen(pat);
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == ':')
		s++;
	return (*s == '-' || (*s >= '0' && *s <= '9')) ? strtol(s, NULL, 10) : dflt;
}

/* does the active "route" array of one interface hold a default route? */
static bool has_default_route(const char *obj)
{
	const char *r = strstr(obj, "\"route\"");
	const char *end, *t;

	if (!r)
		return false;
	end = strchr(r, ']');	/* route entries contain no arrays */
	for (t = strstr(r, "\"target\""); t && (!end || t < end);
	     t = strstr(t + 1, "\"target\"")) {
		char tgt[48];

		if (json_str(t, "target", tgt, sizeof(tgt)) &&
		    (!strcmp(tgt, "0.0.0.0") || !strcmp(tgt, "::")) &&
		    json_int(t, "mask", -1) == 0)
			return true;
	}
	return false;
}

/*
 * Online when any interface netifd manages (wan, wan6, tether_ios,
 * tether_android, a modem, ...) is up with a default route. Of those, show
 * the one with the lowest metric that has an IPv4 address: that is the
 * uplink the kernel uses.
 */
static void read_wan(struct sysdata *d)
{
	static char buf[65536];
	char *seg, *next;
	long best_metric = 0;
	bool best_v4 = false;

	d->wan_up = false;
	d->wan_ip[0] = 0;
	snprintf(d->wan_label, sizeof(d->wan_label), "WAN");
	if (!run_cmd("ubus -t 2 call network.interface dump 2>/dev/null",
		     buf, sizeof(buf)))
		return;

	/* each interface object starts with its "interface": "<name>" key */
	for (seg = strstr(buf, "\"interface\""); seg; seg = next) {
		char name[32], ip[48] = "", dev[32] = "";
		const char *p;
		long metric;
		bool v4;

		next = strstr(seg + 1, "\"interface\"");
		if (next)
			*next = 0;	/* bound the searches to this object */
		if (!json_str(seg, "interface", name, sizeof(name)) ||
		    !json_true(seg, "up") || !has_default_route(seg))
			goto restore;

		p = strstr(seg, "\"ipv4-address\"");
		if (p) {
			const char *end = strchr(p, ']');
			const char *a = strstr(p, "\"address\"");

			if (a && (!end || a < end))
				json_str(a, "address", ip, sizeof(ip));
		}
		v4 = ip[0] != 0;
		metric = json_int(seg, "metric", 0);
		if (d->wan_up && (best_v4 > v4 || (best_v4 == v4 && metric >= best_metric)))
			goto restore;

		d->wan_up = true;
		best_v4 = v4;
		best_metric = metric;
		snprintf(d->wan_ip, sizeof(d->wan_ip), "%s", ip);
		snprintf(d->wan_label, sizeof(d->wan_label), "%s",
			 strncmp(name, "wan", 3) ? "USB" : "WAN");
		if (json_str(seg, "l3_device", dev, sizeof(dev))) {
			sanitize_ifname(dev);
			if (dev[0])
				snprintf(d->wan_dev, sizeof(d->wan_dev), "%s", dev);
		}
restore:
		if (next)
			*next = '"';
	}
}

/* lines of `cmd` output that start with prefix */
static int count_lines(const char *cmd, const char *prefix)
{
	FILE *p = popen(cmd, "r");
	char line[256];
	int n = 0;

	if (!p)
		return 0;
	while (fgets(line, sizeof(line), p))
		if (!strncmp(line, prefix, strlen(prefix)))
			n++;
	pclose(p);
	return n;
}

static void read_wifi(struct wifi *w)
{
	char path[64], cmd[96], buf[4096], *save, *line;

	w->on = false;
	w->ssid[0] = 0;
	w->channel = 0;
	w->clients = 0;

	snprintf(path, sizeof(path), "/sys/class/net/%s", w->ifname);
	if (access(path, F_OK))
		return;

	snprintf(cmd, sizeof(cmd), "iw dev %s info 2>/dev/null", w->ifname);
	run_cmd(cmd, buf, sizeof(buf));
	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		while (*line == ' ' || *line == '\t')
			line++;
		if (!strncmp(line, "ssid ", 5))
			snprintf(w->ssid, sizeof(w->ssid), "%s", line + 5);
		else if (!strncmp(line, "channel ", 8))
			w->channel = atoi(line + 8);
	}

	if (!w->ssid[0]) {
		/* iwinfo:  phy0-ap0  ESSID: "name" ... Channel: 1 (2.412 GHz) */
		char *s;

		snprintf(cmd, sizeof(cmd), "iwinfo %s info 2>/dev/null", w->ifname);
		run_cmd(cmd, buf, sizeof(buf));
		s = strstr(buf, "ESSID: \"");
		if (s) {
			char *e;

			s += 8;
			e = strrchr(s, '"');
			if (e && e > s && (size_t)(e - s) < sizeof(w->ssid)) {
				memcpy(w->ssid, s, e - s);
				w->ssid[e - s] = 0;
			}
		}
		s = strstr(buf, "Channel: ");
		if (s)
			w->channel = atoi(s + 9);
	}
	if (!w->ssid[0])
		return;		/* interface exists but is not beaconing */

	w->on = true;
	snprintf(cmd, sizeof(cmd), "iw dev %s station dump 2>/dev/null", w->ifname);
	w->clients = count_lines(cmd, "Station");
}

static void read_fw(struct sysdata *d)
{
	char buf[2048], *s, *e;

	snprintf(d->fw, sizeof(d->fw), "unknown");
	if (read_file("/etc/openwrt_release", buf, sizeof(buf)) <= 0)
		return;
	s = strstr(buf, "DISTRIB_DESCRIPTION=");
	if (!s)
		return;
	s += 20;
	if (*s == '\'' || *s == '"')
		s++;
	e = s + strcspn(s, "'\"\n");
	*e = 0;
	snprintf(d->fw, sizeof(d->fw), "%s", s);
}

static void thermal_init(void)
{
	glob_t g;

	if (glob("/sys/class/thermal/thermal_zone*/temp", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && nthermal < 8; i++)
			snprintf(thermal_paths[nthermal++], sizeof(thermal_paths[0]),
				 "%s", g.gl_pathv[i]);
	}
	globfree(&g);
}

static void hist_push(struct sysdata *d)
{
	d->hist_rx[d->hist_pos] = (float)d->rx_rate;
	d->hist_tx[d->hist_pos] = (float)d->tx_rate;
	d->hist_pos = (d->hist_pos + 1) % HIST;
	if (d->hist_n < HIST)
		d->hist_n++;
}

static void sample_traffic(struct sysdata *d, int64_t now)
{
	char path[96];
	uint64_t rx, tx;
	bool ok;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", d->wan_dev);
	ok = read_u64(path, &rx);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", d->wan_dev);
	ok = ok && read_u64(path, &tx);

	d->rx_rate = d->tx_rate = 0;
	if (ok && d->have_last && !strcmp(d->last_dev, d->wan_dev) && now > d->last_t) {
		double dt = (now - d->last_t) / 1000.0;

		/* a counter that went backwards (reset) counts as 0 */
		d->rx_rate = rx >= d->last_rx ? (rx - d->last_rx) / dt : 0;
		d->tx_rate = tx >= d->last_tx ? (tx - d->last_tx) / dt : 0;
	}
	d->have_last = ok;
	if (ok) {
		d->last_rx = rx;
		d->last_tx = tx;
		d->last_t = now;
		snprintf(d->last_dev, sizeof(d->last_dev), "%s", d->wan_dev);
	}
	hist_push(d);
}

/* every second: files only */
static void refresh_fast(struct sysdata *d, int64_t now)
{
	char buf[2048], *s;
	long total = 0, avail = -1;

	if (read_file("/proc/uptime", buf, sizeof(buf)) > 0)
		d->uptime = strtod(buf, NULL);

	if (read_file("/proc/loadavg", buf, sizeof(buf)) > 0) {
		double l1, l5, l15;

		if (sscanf(buf, "%lf %lf %lf", &l1, &l5, &l15) == 3)
			snprintf(d->load, sizeof(d->load), "%.2f %.2f %.2f", l1, l5, l15);
	}

	if (read_file("/proc/meminfo", buf, sizeof(buf)) > 0) {
		if ((s = strstr(buf, "MemTotal:")))
			total = strtol(s + 9, NULL, 10);
		if ((s = strstr(buf, "MemAvailable:")))
			avail = strtol(s + 13, NULL, 10);
		d->have_mem = total > 0 && avail >= 0;
		if (d->have_mem)
			d->mem_pct = (int)((total - avail) * 100 / total);
	}

	d->have_temp = false;
	for (int i = 0; i < nthermal; i++) {
		if (read_file(thermal_paths[i], buf, sizeof(buf)) > 0) {
			int t = atoi(buf);

			if (!d->have_temp || t > d->temp_mc)
				d->temp_mc = t;
			d->have_temp = true;
		}
	}

	sample_traffic(d, now);
}

/* every 5 s while the screen is on: popen */
static void refresh_slow(struct sysdata *d)
{
	read_wan(d);
	for (int i = 0; i < WIFI_N; i++)
		read_wifi(&d->wifi[i]);
}

static void data_init(struct sysdata *d)
{
	memset(d, 0, sizeof(*d));
	snprintf(d->wan_dev, sizeof(d->wan_dev), "wan");
	snprintf(d->load, sizeof(d->load), "-");
	d->wifi[0].ifname = "phy0-ap0";
	d->wifi[0].band = "2.4G";
	d->wifi[1].ifname = "phy1-ap0";
	d->wifi[1].band = "5G";
}

/* --- demo data (-D) ------------------------------------------------------ */

static double demo_rx(int t)
{
	return 1.2e6 + 0.9e6 * sin(t * 0.21) + 0.5e6 * sin(t * 0.77 + 1.0) +
	       (t % 17 == 3 ? 1.1e6 : 0);
}

static double demo_tx(int t)
{
	return 1.6e5 + 1.0e5 * sin(t * 0.33 + 2.0) + 0.4e5 * sin(t * 1.3);
}

static void demo_fill(struct sysdata *d)
{
	d->wan_up = true;
	snprintf(d->wan_ip, sizeof(d->wan_ip), "203.0.113.45");
	d->uptime = 3 * 86400 + 4 * 3600 + 12 * 60 + 7;
	d->have_temp = true;
	d->temp_mc = 61500;
	d->have_mem = true;
	d->mem_pct = 42;
	snprintf(d->load, sizeof(d->load), "0.12 0.08 0.05");
	snprintf(d->fw, sizeof(d->fw), "OpenWrt SNAPSHOT r28417-1b6c2a3e9f (GL-BE3600 port)");
	d->wifi[0].on = true;
	snprintf(d->wifi[0].ssid, sizeof(d->wifi[0].ssid), "Slate-Home");
	d->wifi[0].channel = 1;
	d->wifi[0].clients = 3;
	d->wifi[1].on = true;
	snprintf(d->wifi[1].ssid, sizeof(d->wifi[1].ssid), "Slate-Home");
	d->wifi[1].channel = 40;
	d->wifi[1].clients = 2;
	d->hist_n = d->hist_pos = 0;
	for (int t = 0; t < HIST; t++) {
		d->rx_rate = demo_rx(t);
		d->tx_rate = demo_tx(t);
		hist_push(d);
	}
}

static void demo_tick(struct sysdata *d)
{
	static int t = HIST;

	d->uptime += 1;
	d->rx_rate = demo_rx(t);
	d->tx_rate = demo_tx(t);
	t++;
	hist_push(d);
}

/* --- formatting --------------------------------------------------------- */

static void fmt_uptime(double secs, char *buf, size_t len)
{
	long m = (long)(secs / 60), days = m / 1440, h = (m / 60) % 24;

	m %= 60;
	if (days)
		snprintf(buf, len, "%ldd %ldh %ldm", days, h, m);
	else if (h)
		snprintf(buf, len, "%ldh %ldm", h, m);
	else
		snprintf(buf, len, "%ldm", m);
}

/* bytes/s in, bits/s out with an auto unit */
static void fmt_rate(double bps, char *buf, size_t len, bool compact)
{
	static const char *units[] = { "b/s", "kb/s", "Mb/s", "Gb/s" };
	double v = bps * 8;
	int u = 0;

	while (v >= 1000 && u < 3) {
		v /= 1000;
		u++;
	}
	if (u == 0 || v >= 100 || compact)
		snprintf(buf, len, "%.0f %s", v, units[u]);
	else
		snprintf(buf, len, "%.1f %s", v, units[u]);
}

/* --- pages ------------------------------------------------------------- */

enum power { PWR_ON, PWR_DIM, PWR_OFF };

struct ui {
	int page;
	int brightness;		/* the set level, BL_MIN..BL_MAX */
	int bl_written;		/* last value written to sysfs, -1 = unknown */
	bool test;		/* -t: never touch the backlight */
	enum power pwr;
	int64_t last_input;
	int64_t overlay_until;	/* 0 = no overlay */
	int64_t last_menu;
	bool touch_woke;	/* the current touch woke the screen from off */
	bool dirty;
	int dim_ms, off_ms;	/* 0 = never */
	bool flip_lr, flip_ud;
};

static void draw_dots(int page)
{
	int x0 = CANVAS_W - MARGIN - DOTS_W + 3;

	for (int i = 0; i < NPAGES; i++)
		fill_circle(x0 + i * DOT_STEP + 0.5f, DOT_Y + 0.5f, DOT_R,
			    i == page ? &c_white : &c_dim);
}

static void label(int x, int base, const char *s)
{
	draw_text(&sg_text, x, base, s, &c_label, 0);
}

static void page_status(const struct sysdata *d)
{
	char buf[64];
	int x;

	draw_text(&sg_head, MARGIN, HEAD_BASE, d->wan_up ? "Online" : "Offline",
		  d->wan_up ? &c_green : &c_red, HEAD_MAX_W);

	label(MARGIN, ROW1_BASE, d->wan_label[0] ? d->wan_label : "WAN");
	if (d->wan_ip[0])
		draw_text(&sg_text, VAL_X, ROW1_BASE, d->wan_ip, &c_white,
			  CANVAS_W - VAL_X - MARGIN);
	else
		draw_text(&sg_text, VAL_X, ROW1_BASE,
			  d->wan_up ? "no IPv4 address" : "not connected", &c_label, 0);

	label(MARGIN, ROW2_BASE, "Up");
	fmt_uptime(d->uptime, buf, sizeof(buf));
	draw_text(&sg_text, VAL_X, ROW2_BASE, buf, &c_white, 0);

	x = 170;
	label(x, ROW2_BASE, "CPU");
	if (d->have_temp)
		snprintf(buf, sizeof(buf), "%d°C", (d->temp_mc + 500) / 1000);
	else
		snprintf(buf, sizeof(buf), "-");
	draw_text(&sg_text, x + 38, ROW2_BASE, buf,
		  d->have_temp && d->temp_mc >= 85000 ? &c_red :
		  d->have_temp && d->temp_mc >= 75000 ? &c_amber : &c_white, 0);
}

static void page_wifi(const struct sysdata *d)
{
	const char *head = NULL;
	int base[WIFI_N] = { ROW1_BASE, ROW2_BASE };

	for (int i = 0; i < WIFI_N; i++)
		if (d->wifi[i].on) {
			head = d->wifi[i].ssid;
			break;
		}
	if (head)
		draw_text(&sg_head, MARGIN, HEAD_BASE, head, &c_white, HEAD_MAX_W);
	else
		draw_text(&sg_head, MARGIN, HEAD_BASE, "Wi-Fi off", &c_label, 0);

	for (int i = 0; i < WIFI_N; i++) {
		const struct wifi *w = &d->wifi[i];
		char buf[160];
		int x;

		label(MARGIN, base[i], w->band);
		if (!w->on) {
			draw_text(&sg_text, VAL_X, base[i], "off", &c_label, 0);
			continue;
		}
		if (w->channel)
			snprintf(buf, sizeof(buf), "ch%d · ", w->channel);
		else
			buf[0] = 0;
		x = draw_text(&sg_text, VAL_X, base[i], buf, &c_white, 0);
		snprintf(buf, sizeof(buf), "%d client%s", w->clients,
			 w->clients == 1 ? "" : "s");
		x = draw_text(&sg_text, x, base[i], buf, &c_white, 0);
		/* a band with its own SSID names it after the counts */
		if (strcmp(w->ssid, head)) {
			snprintf(buf, sizeof(buf), " · %s", w->ssid);
			draw_text(&sg_text, x, base[i], buf, &c_label,
				  CANVAS_W - MARGIN - x);
		}
	}
}

static float graph_y(float v, float scale)
{
	float h = v / scale;

	if (h > 1.0f)
		h = 1.0f;
	return GRAPH_BOT - h * (GRAPH_BOT - GRAPH_TOP);
}

static void page_traffic(const struct sysdata *d)
{
	char buf[32];
	float scale = 8000.0f;	/* floor: 64 kb/s full scale */
	int prev_rx = -1, prev_tx = -1;

	draw_text(&sg_head, MARGIN, HEAD_BASE, "Traffic", &c_white, HEAD_MAX_W);

	label(MARGIN, ROW1_BASE, "Down");
	fmt_rate(d->rx_rate, buf, sizeof(buf), false);
	draw_text(&sg_text, VAL_X, ROW1_BASE, buf, &c_green, 0);

	label(MARGIN, ROW2_BASE, "Up");
	fmt_rate(d->tx_rate, buf, sizeof(buf), false);
	draw_text(&sg_text, VAL_X, ROW2_BASE, buf, &c_orange, 0);

	/* graph: oldest sample left, newest at the right edge, 2 px each */
	for (int i = 0; i < d->hist_n; i++) {
		int k = (d->hist_pos - d->hist_n + i + HIST) % HIST;

		if (d->hist_rx[k] > scale)
			scale = d->hist_rx[k];
		if (d->hist_tx[k] > scale)
			scale = d->hist_tx[k];
	}
	scale *= 1.1f;

	fill_rect(GRAPH_X, GRAPH_BOT + 1, GRAPH_W, 1, &c_dim, 1.0f);
	fill_rect(GRAPH_X, GRAPH_TOP, GRAPH_W, 1, &c_dim, 0.5f);

	for (int i = 0; i < d->hist_n; i++) {
		int k = (d->hist_pos - d->hist_n + i + HIST) % HIST;
		int x = GRAPH_X + GRAPH_W - 2 * (d->hist_n - i);
		int yr = (int)(graph_y(d->hist_rx[k], scale) + 0.5f);
		int yt = (int)(graph_y(d->hist_tx[k], scale) + 0.5f);

		if (yr < GRAPH_BOT)
			fill_rect(x, yr, 2, GRAPH_BOT - yr + 1, &c_green, 0.28f);
		vspan(x, prev_rx < 0 ? yr : prev_rx, yr, &c_green, 1.0f);
		vspan(x, prev_tx < 0 ? yt : prev_tx, yt, &c_orange, 1.0f);
		prev_rx = yr;
		prev_tx = yt;
	}

	/* full-scale label just above the graph's top line */
	fmt_rate(scale, buf, sizeof(buf), true);
	draw_text(&sg_small, GRAPH_X, GRAPH_TOP - 3, buf, &c_label, 0);
}

static void page_system(const struct sysdata *d)
{
	char buf[32];
	const struct rgb *bar;
	int bx, bw, by = DOT_Y - 4, bh = 9;

	draw_text(&sg_head, MARGIN, HEAD_BASE, "System", &c_white, HEAD_MAX_W);

	/* memory bar between the headline and the page dots */
	bx = MARGIN + text_width(&sg_head, "System") + 14;
	bw = CANVAS_W - MARGIN - DOTS_W - 10 - bx;
	if (d->have_mem && bw > 20) {
		bar = d->mem_pct >= 90 ? &c_red : d->mem_pct >= 75 ? &c_amber : &c_green;
		fill_rect(bx, by, bw, bh, &c_dim, 0.6f);
		fill_rect(bx, by, bw * d->mem_pct / 100, bh, bar, 1.0f);
	}

	label(MARGIN, ROW1_BASE, "Mem");
	if (d->have_mem)
		snprintf(buf, sizeof(buf), "%d%%", d->mem_pct);
	else
		snprintf(buf, sizeof(buf), "-");
	draw_text(&sg_text, VAL_X, ROW1_BASE, buf, &c_white, 0);

	label(108, ROW1_BASE, "Load");
	draw_text(&sg_text, 150, ROW1_BASE, d->load, &c_white,
		  CANVAS_W - MARGIN - 150);

	label(MARGIN, ROW2_BASE, "FW");
	draw_text(&sg_text, VAL_X, ROW2_BASE, d->fw, &c_white,
		  CANVAS_W - MARGIN - VAL_X);
}

static void draw_overlay(int level)
{
	const int w = 186, h = 44, x = (CANVAS_W - w) / 2, y = (CANVAS_H - h) / 2;
	const int seg_w = 12, gap = 3;
	int sx = x + (w - (BL_MAX * (seg_w + gap) - gap)) / 2;
	char buf[16];

	/* push the page back so the overlay stands out */
	fill_rect(0, 0, CANVAS_W, CANVAS_H, &c_panel, 0.65f);
	fill_rect(x, y, w, h, &c_border, 1.0f);
	fill_rect(x + 1, y + 1, w - 2, h - 2, &c_panel, 1.0f);

	draw_text(&sg_text, sx, y + 18, "Brightness", &c_white, 0);
	snprintf(buf, sizeof(buf), "%d/%d", level, BL_MAX);
	draw_right(&sg_text, sx + BL_MAX * (seg_w + gap) - gap, y + 18, buf, &c_label);

	for (int i = 0; i < BL_MAX; i++)
		fill_rect(sx + i * (seg_w + gap), y + 26, seg_w, 10,
			  i < level ? &c_amber : &c_dim, 1.0f);
}

static void compose(const struct ui *ui, const struct sysdata *d, int64_t now)
{
	memset(canvas, 0, sizeof(canvas));
	switch (ui->page) {
	case 0:
		page_status(d);
		break;
	case 1:
		page_wifi(d);
		break;
	case 2:
		page_traffic(d);
		break;
	default:
		page_system(d);
		break;
	}
	draw_dots(ui->page);
	if (ui->overlay_until && now < ui->overlay_until)
		draw_overlay(ui->brightness);
}

/* --- output (from slate-spinner) ----------------------------------------- */

struct fbdev {
	int fd;
	uint8_t *mem;
	size_t size;
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	int rotation;
	uint8_t *stage;
};

static int fb_open(struct fbdev *fb, const char *path, int rotation)
{
	int want_w = CANVAS_W, want_h = CANVAS_H;

	fb->fd = open(path, O_RDWR);
	if (fb->fd < 0)
		return -errno;
	if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->var) ||
	    ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->fix)) {
		close(fb->fd);
		fb->fd = -1;
		return -EIO;
	}
	if (rotation == 90 || rotation == 270) {
		want_w = CANVAS_H;
		want_h = CANVAS_W;
	}
	if (fb->var.bits_per_pixel != 16 || fb->var.xres != (unsigned)want_w ||
	    fb->var.yres != (unsigned)want_h) {
		fprintf(stderr, "%s is %ux%u @ %u bpp, need %dx%d @ 16 for rotation %d\n",
			path, fb->var.xres, fb->var.yres, fb->var.bits_per_pixel,
			want_w, want_h, rotation);
		close(fb->fd);
		fb->fd = -1;
		return -EINVAL;
	}
	fb->size = (size_t)fb->fix.line_length * fb->var.yres;
	fb->mem = mmap(NULL, fb->size, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
	if (fb->mem == MAP_FAILED) {
		int err = -errno;

		close(fb->fd);
		fb->fd = -1;
		return err;
	}
	fb->stage = calloc(1, fb->size);
	if (!fb->stage) {
		munmap(fb->mem, fb->size);
		close(fb->fd);
		fb->fd = -1;
		return -ENOMEM;
	}
	fb->rotation = rotation;
	return 0;
}

static inline uint16_t rgb565(const uint8_t *p)
{
	return ((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3);
}

/* rotate the landscape canvas into the panel's native orientation */
static void fb_blit(struct fbdev *fb)
{
	for (int y = 0; y < CANVAS_H; y++) {
		for (int x = 0; x < CANVAS_W; x++) {
			int fx, fy;

			switch (fb->rotation) {
			case 90:
				fx = CANVAS_H - 1 - y;
				fy = x;
				break;
			case 180:
				fx = CANVAS_W - 1 - x;
				fy = CANVAS_H - 1 - y;
				break;
			case 270:
				fx = y;
				fy = CANVAS_W - 1 - x;
				break;
			default:
				fx = x;
				fy = y;
				break;
			}
			*(uint16_t *)(fb->stage + fy * fb->fix.line_length + fx * 2) =
				rgb565(canvas[y][x]);
		}
	}
	memcpy(fb->mem, fb->stage, fb->size);
}

static void fb_clear(struct fbdev *fb)
{
	memset(fb->mem, 0, fb->size);
}

static void set_brightness(int level)
{
	glob_t g;

	if (level < 0)
		return;
	if (glob("/sys/class/backlight/*/brightness", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) {
			FILE *f = fopen(g.gl_pathv[i], "w");

			if (f) {
				fprintf(f, "%d\n", level);
				fclose(f);
			}
		}
	}
	globfree(&g);
}

static int write_ppm(const char *path)
{
	FILE *f = fopen(path, "wb");

	if (!f)
		return -errno;
	fprintf(f, "P6\n%d %d\n255\n", CANVAS_W, CANVAS_H);
	fwrite(canvas, 1, sizeof(canvas), f);
	fclose(f);
	return 0;
}

/* --- power / input ------------------------------------------------------ */

static void set_backlight(struct ui *ui, int level)
{
	if (ui->test || level == ui->bl_written)
		return;
	set_brightness(level);
	ui->bl_written = level;
}

/* returns the state before waking */
static enum power wake(struct ui *ui, int64_t now)
{
	enum power was = ui->pwr;

	ui->last_input = now;
	if (was != PWR_ON) {
		ui->pwr = PWR_ON;
		set_backlight(ui, ui->brightness);
		ui->dirty = true;
		if (was == PWR_OFF)
			shown_valid = false;
	}
	return was;
}

static void screen_off(struct ui *ui)
{
	ui->pwr = PWR_OFF;
	ui->overlay_until = 0;
	set_backlight(ui, 0);
}

static void idle_check(struct ui *ui, int64_t now)
{
	int64_t idle = now - ui->last_input;

	if (ui->pwr == PWR_ON && ui->dim_ms > 0 && idle >= ui->dim_ms) {
		ui->pwr = PWR_DIM;
		set_backlight(ui, ui->brightness < DIM_LEVEL ? ui->brightness : DIM_LEVEL);
	}
	if (ui->pwr != PWR_OFF && ui->off_ms > 0 && idle >= ui->off_ms)
		screen_off(ui);
}

struct touch {
	int fd;			/* evdev node, -1 when absent */
	char path[64];		/* "" = find it by name */
	int64_t next_scan;
};

/* the CST816x node: by name, so an extra input device does not confuse it */
static int touch_find(char *path, size_t len)
{
	DIR *d = opendir("/sys/class/input");
	struct dirent *e;
	int found = 0;

	if (!d)
		return 0;
	while (!found && (e = readdir(d))) {
		char np[256], name[128] = "";
		FILE *f;

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(np, sizeof(np), "/sys/class/input/%.32s/device/name", e->d_name);
		f = fopen(np, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f) &&
		    (strstr(name, "CST816") || strstr(name, "cst816") ||
		     strstr(name, "Touchscreen"))) {
			snprintf(path, len, "/dev/input/%.32s", e->d_name);
			found = 1;
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

static void touch_open(struct touch *t, int64_t now)
{
	char path[64];

	t->next_scan = now + TOUCH_RETRY_MS;
	if (t->path[0])
		snprintf(path, sizeof(path), "%s", t->path);
	else if (!touch_find(path, sizeof(path)))
		return;
	t->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (t->fd >= 0)
		fprintf(stderr, "touch on %s\n", path);
}

static void change_page(struct ui *ui, int delta)
{
	ui->page = (ui->page + delta + NPAGES) % NPAGES;
	ui->dirty = true;
}

static void change_brightness(struct ui *ui, int delta, int64_t now)
{
	int b = ui->brightness + delta;

	if (b < BL_MIN)
		b = BL_MIN;
	if (b > BL_MAX)
		b = BL_MAX;
	ui->brightness = b;
	set_backlight(ui, b);
	ui->overlay_until = now + OVERLAY_MS;
	ui->dirty = true;
}

/* one key press (value 1) from the touch node */
static void on_key(struct ui *ui, int code, int64_t now)
{
	int next_key = ui->flip_lr ? KEY_RIGHT : KEY_LEFT;
	int prev_key = ui->flip_lr ? KEY_LEFT : KEY_RIGHT;
	int up_key = ui->flip_ud ? KEY_DOWN : KEY_UP;
	int down_key = ui->flip_ud ? KEY_UP : KEY_DOWN;

	if (code == BTN_TOUCH) {
		/* tap: wake only. Remember whether it woke from off, so the
		 * long press that may follow does not turn it off again. */
		ui->touch_woke = ui->pwr == PWR_OFF;
		wake(ui, now);
	} else if (code == next_key || code == prev_key) {
		wake(ui, now);
		change_page(ui, code == next_key ? 1 : -1);
	} else if (code == up_key || code == down_key) {
		wake(ui, now);
		change_brightness(ui, code == up_key ? 1 : -1, now);
	} else if (code == KEY_MENU) {
		if (now - ui->last_menu < MENU_DEBOUNCE_MS)
			return;
		ui->last_menu = now;
		if (ui->pwr == PWR_OFF)
			wake(ui, now);
		else if (!ui->touch_woke)
			screen_off(ui);
		ui->touch_woke = false;
	}
}

/* drain the pending events */
static void touch_poll(struct touch *t, struct ui *ui, int64_t now)
{
	struct input_event ev[32];
	ssize_t r;

	if (t->fd < 0) {
		if (now >= t->next_scan)
			touch_open(t, now);
		return;
	}
	while ((r = read(t->fd, ev, sizeof(ev))) > 0) {
		for (int i = 0; i < (int)(r / sizeof(ev[0])); i++)
			if (ev[i].type == EV_KEY && ev[i].value == 1)
				on_key(ui, ev[i].code, now);
	}
	if (r < 0 && errno != EAGAIN && errno != EINTR) {
		/* the node went away (driver unbound): look for it again */
		fprintf(stderr, "touch: %s\n", strerror(errno));
		close(t->fd);
		t->fd = -1;
	}
}

/* --- main --------------------------------------------------------------- */

static void usage(void)
{
	fprintf(stderr,
		"usage: slate-status [-f fbdev] [-r 0|90|180|270] [-b brightness]\n"
		"                    [-i touchdev] [-d dim_s] [-o off_s] [-t prefix] [-D]\n"
		"  -f  framebuffer device (default /dev/fb0)\n"
		"  -r  canvas rotation into the framebuffer (default 0)\n"
		"  -b  backlight level 1-11 (default %d)\n"
		"  -i  touch input node (default: the CST816x node, found by name)\n"
		"  -d  dim after this many idle seconds, 0 = never (default %d)\n"
		"  -o  backlight off after this many idle seconds, 0 = never (default %d)\n"
		"  -t  test: write every page to prefix-N.ppm and exit\n"
		"  -D  demo data instead of the system's\n",
		DEF_BRIGHTNESS, DEF_DIM_S, DEF_OFF_S);
}

static int64_t min64(int64_t a, int64_t b)
{
	return a < b ? a : b;
}

int main(int argc, char **argv)
{
	const char *fbpath = "/dev/fb0", *test_prefix = NULL;
	int rotation = 0, opt;
	bool demo = false;
	struct fbdev fb = { .fd = -1 };
	struct touch touch = { .fd = -1 };
	struct ui ui = {
		.brightness = DEF_BRIGHTNESS, .bl_written = -1,
		.dim_ms = DEF_DIM_S * 1000, .off_ms = DEF_OFF_S * 1000,
	};
	static struct sysdata d;
	struct sigaction sa;
	int64_t now, next_fast, next_slow, last_render;

	while ((opt = getopt(argc, argv, "f:r:b:i:d:o:t:Dh")) != -1) {
		switch (opt) {
		case 'f':
			fbpath = optarg;
			break;
		case 'r':
			rotation = atoi(optarg);
			if (rotation % 90 || rotation < 0 || rotation > 270) {
				usage();
				return 2;
			}
			break;
		case 'b':
			ui.brightness = atoi(optarg);
			if (ui.brightness < BL_MIN)
				ui.brightness = BL_MIN;
			if (ui.brightness > BL_MAX)
				ui.brightness = BL_MAX;
			break;
		case 'i':
			snprintf(touch.path, sizeof(touch.path), "%s", optarg);
			break;
		case 'd':
			ui.dim_ms = atoi(optarg) * 1000;
			break;
		case 'o':
			ui.off_ms = atoi(optarg) * 1000;
			break;
		case 't':
			test_prefix = optarg;
			break;
		case 'D':
			demo = true;
			break;
		default:
			usage();
			return 2;
		}
	}
	if (ui.dim_ms < 0)
		ui.dim_ms = 0;
	if (ui.off_ms < 0)
		ui.off_ms = 0;
	ui.flip_lr = SWIPE_FLIP_LR ^ (rotation == 180);
	ui.flip_ud = SWIPE_FLIP_UD ^ (rotation == 180);

	data_init(&d);
	if (demo) {
		demo_fill(&d);
	} else {
		thermal_init();
		read_fw(&d);
	}

	if (test_prefix) {
		char path[256];
		int n = 1;

		ui.test = true;
		now = now_ms();
		if (!demo) {
			refresh_slow(&d);
			refresh_fast(&d, now);
		}
		for (int p = 0; p < NPAGES; p++) {
			ui.page = p;
			compose(&ui, &d, now);
			snprintf(path, sizeof(path), "%s-%d.ppm", test_prefix, n++);
			if (write_ppm(path))
				perror(path);
		}
		ui.page = 0;
		ui.overlay_until = now + OVERLAY_MS;
		compose(&ui, &d, now);
		snprintf(path, sizeof(path), "%s-%d.ppm", test_prefix, n++);
		if (write_ppm(path))
			perror(path);
		if (demo) {
			/* the failure states: WAN down, 5 GHz radio off */
			ui.overlay_until = 0;
			d.wan_up = false;
			d.wan_ip[0] = 0;
			d.wifi[1].on = false;
			for (int p = 0; p < 2; p++) {
				ui.page = p;
				compose(&ui, &d, now);
				snprintf(path, sizeof(path), "%s-%d.ppm", test_prefix, n++);
				if (write_ppm(path))
					perror(path);
			}
		}
		return 0;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;	/* no SA_RESTART: poll() returns EINTR */
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	/* the panel driver may still be probing at boot: wait for it */
	for (int tries = 0; tries < 120; tries++) {
		int rc = fb_open(&fb, fbpath, rotation);

		if (rc == 0)
			break;
		if (rc == -EINVAL)
			return 1;
		if (tries == 0)
			fprintf(stderr, "waiting for %s: %s\n", fbpath, strerror(-rc));
		if (stop)
			return 0;
		usleep(500000);
	}
	if (fb.fd < 0) {
		fprintf(stderr, "%s never appeared\n", fbpath);
		return 1;
	}

	now = now_ms();
	ui.last_input = now;
	ui.dirty = true;
	set_backlight(&ui, ui.brightness);
	touch_open(&touch, now);

	next_fast = next_slow = now;
	last_render = now - MIN_FRAME_MS;
	while (!stop) {
		struct pollfd pfd;
		enum power before;
		int64_t next;

		now = now_ms();
		before = ui.pwr;
		touch_poll(&touch, &ui, now);
		if (before == PWR_OFF && ui.pwr != PWR_OFF)
			next_slow = now;	/* fresh WAN/Wi-Fi after waking */
		idle_check(&ui, now);

		if (ui.pwr != PWR_OFF && now >= next_slow) {
			if (!demo)
				refresh_slow(&d);
			next_slow = now + SLOW_MS;
			ui.dirty = true;
			now = now_ms();	/* popen may have taken a while */
		}
		if (now >= next_fast) {
			if (demo)
				demo_tick(&d);
			else
				refresh_fast(&d, now);
			next_fast += FAST_MS;
			if (next_fast <= now)
				next_fast = now + FAST_MS;
			ui.dirty = true;
		}
		if (ui.overlay_until && now >= ui.overlay_until) {
			ui.overlay_until = 0;
			ui.dirty = true;
		}

		if (ui.pwr != PWR_OFF && ui.dirty && now - last_render >= MIN_FRAME_MS) {
			compose(&ui, &d, now);
			if (!shown_valid || memcmp(canvas, shown, sizeof(canvas))) {
				fb_blit(&fb);
				memcpy(shown, canvas, sizeof(canvas));
				shown_valid = true;
			}
			last_render = now;
			ui.dirty = false;
		}

		/* sleep until the next thing that can change the picture */
		next = next_fast;
		if (ui.pwr != PWR_OFF) {
			next = min64(next, next_slow);
			if (ui.dirty)
				next = min64(next, last_render + MIN_FRAME_MS);
			if (ui.off_ms > 0)
				next = min64(next, ui.last_input + ui.off_ms);
		}
		if (ui.pwr == PWR_ON && ui.dim_ms > 0)
			next = min64(next, ui.last_input + ui.dim_ms);
		if (ui.overlay_until)
			next = min64(next, ui.overlay_until);
		if (touch.fd < 0)
			next = min64(next, touch.next_scan);
		next -= now_ms();
		if (next < 0)
			next = 0;
		if (next > 1000)
			next = 1000;
		pfd.fd = touch.fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		poll(&pfd, 1, (int)next);
	}

	fb_clear(&fb);
	return 0;
}
