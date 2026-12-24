/* Partial colour: a crisp black-and-white picture that keeps one colour,
 * strong and pure, the way colour-splash photographs look: only areas that
 * are clearly that colour stay in colour (a pale tint of the same hue, skin
 * or wood for orange, goes grey), the kept colour is made more vivid, and
 * the rest gets a punchy black-and-white tone curve.
 *
 * Every developed picture goes through one table lookup per pixel pair. The
 * table is indexed by the pair's chroma (Cb << 8 | Cr) and holds, in the
 * pixel word's own byte positions:
 *   byte 0  how much of the original pixel to keep, 0..128
 *   byte 1  output Cb
 *   byte 2  luma offset of the black-and-white filter, signed
 *   byte 3  output Cr
 * so the output word is the table entry with the two lumas dropped in. */
#include "../sdk/em10.h"

static const char *const colors[] = { "Off", "Red", "Orange", "Yellow", "Green", "Cyan", "Blue", "Purple", "Magenta" };
/* RGB of each kept colour; its hue is the direction of its (Cb, Cr) */
static const u8 color_rgb[][3] = {
	{ 0, 0, 0 }, { 255, 0, 0 }, { 255, 128, 0 }, { 255, 230, 0 }, { 0, 255, 0 },
	{ 0, 255, 255 }, { 0, 64, 255 }, { 128, 0, 255 }, { 255, 0, 192 },
};
/* Range: hue half-width, and the chroma (on the 0..~180 scale of sat
 * below) where a pixel starts and finishes counting as coloured */
static const char *const ranges[] = { "Narrow", "Normal", "Wide" };
static const s16 range_deg[] = { 16, 24, 40 };
static const u8 range_sat[][2] = { { 36, 58 }, { 26, 46 }, { 14, 30 } };
/* Vivid: chroma gain on the kept colour (Q6), and how far its hue is pulled
 * onto the chosen colour (Q7) */
static const char *const vivids[] = { "Off", "Normal", "High" };
static const u8 vivid_gain[] = { 64, 96, 128 };
static const u8 vivid_pull[] = { 0, 32, 72 };
/* Monotone colour filters as in Olympus picture modes: luma from a*R + b*G
 * + c*B, a + b + c = 1, which is Y + (1.772c - 0.344b) Cb' + (1.402a -
 * 0.714b) Cr' (BT.601, Cb' Cr' centred on 0), Q10:
 * Yellow .40/.55/.05, Orange .50/.45/.05, Red .65/.33/.02, Green .25/.70/.05 */
static const char *const filters[] = { "None", "Yellow", "Orange", "Red", "Green" };
static const s16 filter_k[][2] = { { 0, 0 }, { -103, 172 }, { -68, 389 }, { -80, 692 }, { -156, -153 } };
static const char *const contrasts[] = { "Low", "Normal", "High" };
static const u8 contrast_k[] = { 4, 12, 20 };

static struct em_setting settings[] = {
	{ "Color", colors, 9, 0 },
	{ "Range", ranges, 3, 1 },
	{ "Vivid", vivids, 3, 1 },
	{ "Filter", filters, 5, 0 },
	{ "Tone", contrasts, 3, 1 },
};

static const struct em_api *api;
static u32 *lut_mem;        /* 64 Ki entries, uncached view */
static u8 *tone_mem;        /* 512 entries */
static u32 built = ~0u;     /* settings the table was built for */

/* atan(i/64) in 1/16 degree */
static const u16 atan_tab[65] = {
	0, 14, 29, 43, 57, 71, 86, 100, 114, 128, 142, 156, 170, 184, 197, 211, 225, 238, 251, 265, 278, 291,
	304, 316, 329, 341, 354, 366, 378, 390, 402, 414, 425, 436, 448, 459, 470, 481, 491, 502, 512, 522,
	532, 542, 552, 562, 571, 581, 590, 599, 608, 617, 626, 634, 642, 651, 659, 667, 675, 683, 690, 698,
	705, 713, 720,
};

/* angle of (x, y) in 1/16 degree, 0..5759 */
static int iatan2(int y, int x)
{
	int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, a;
	if (!ax && !ay) return 0;
	if (ax >= ay) a = atan_tab[(ay * 64 + ax / 2) / ax];
	else a = 1440 - atan_tab[(ax * 64 + ay / 2) / ay];
	if (x < 0) a = 2880 - a;
	if (y < 0) a = 5760 - a;
	return a == 5760 ? 0 : a;
}

static int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* integer square root */
static int isqrt(int v)
{
	int r = 0;
	for (int b = 1 << 14; b; b >>= 1)
		if ((r + b) * (r + b) <= v) r += b;
	return r;
}

static void build(u32 *lut, u8 *tone, int color, int range, int vivid, int filter, int contrast)
{
	const u8 *rgb = color_rgb[color];
	int tu = (-173 * rgb[0] - 339 * rgb[1] + 512 * rgb[2]) >> 10;
	int tv = (512 * rgb[0] - 429 * rgb[1] - 83 * rgb[2]) >> 10;
	int target = iatan2(tv, tu);
	int full = range_deg[range] * 16, feather = 10 * 16;
	int s0 = range_sat[range][0], s1 = range_sat[range][1];
	int gain = vivid_gain[vivid], pull = vivid_pull[vivid];
	int tlen = isqrt(tu * tu + tv * tv);
	int ku = filter_k[filter][0], kv = filter_k[filter][1];
	int k = contrast_k[contrast];

	for (int i = 0; i < 512; i++) {
		int y = clamp(i - 128, 0, 255), dy = y - 128, ady = dy < 0 ? -dy : dy;
		tone[i] = clamp(y + ((k * dy * (128 - ady)) >> 11), 0, 255);
	}
	for (int cb = 0; cb < 256; cb++)
		for (int cr = 0; cr < 256; cr++) {
			int u = cb - 128, v = cr - 128;
			int au = u < 0 ? -u : u, av = v < 0 ? -v : v;
			int sat = au > av ? au + av / 2 : av + au / 2;
			int dist = iatan2(v, u) - target;
			if (dist < 0) dist = -dist;
			if (dist > 2880) dist = 5760 - dist;
			int hw = dist <= full ? 128 : dist >= full + feather ? 0 : 128 * (full + feather - dist) / feather;
			int sw = sat <= s0 ? 0 : sat >= s1 ? 128 : (sat - s0) * 128 / (s1 - s0);
			int w = color ? hw * sw >> 7 : 0;
			int d = clamp((ku * u + kv * v) >> 10, -128, 127);
			/* the kept colour: hue pulled toward the chosen one, then
			 * chroma raised with a soft knee so it saturates cleanly */
			int ou = u, ov = v;
			if (w && tlen) {
				int len = isqrt(u * u + v * v);
				ou += (len * tu / tlen - u) * pull >> 7;
				ov += (len * tv / tlen - v) * pull >> 7;
				int g = gain, s2 = sat * gain >> 6;
				if (s2 > 80) g = gain * (80 + (s2 - 80) / 3) / s2;
				ou = ou * g >> 6;
				ov = ov * g >> 6;
			}
			u32 ocb = clamp(128 + ((ou * w) >> 7), 1, 255), ocr = clamp(128 + ((ov * w) >> 7), 1, 255);
			lut[cb << 8 | cr] = (u32)w | ocb << 8 | (u32)(u8)d << 16 | ocr << 24;
		}
}

static void on_ycc(const struct em_ycc *img)
{
	int color = settings[0].value, range = settings[1].value, vivid = settings[2].value;
	int filter = settings[3].value, contrast = settings[4].value;
	if (!color) return;
	if (((unsigned long)img->data | img->pitch) & 3) {
		api->log("PARTCOL: image not word aligned, skipped");
		return;
	}
	/* this task alone uses the tables, so they are built and read through
	 * the cached view of this core */
	u32 *lut = EM_CACHED(lut_mem);
	u8 *tone = EM_CACHED(tone_mem);
	u32 key = color | range << 4 | vivid << 8 | filter << 12 | (u32)contrast << 16;
	if (key != built) {
		build(lut, tone, color, range, vivid, filter, contrast);
		built = key;
	}
	for (u32 y = 0; y < img->height; y++) {
		u32 *p = (u32 *)(img->data + y * img->pitch), *end = p + img->width / 2;
		while (p < end) {
			u32 px = *p;
			u32 e = lut[(px & 0xff00) | px >> 24];
			int d = (s8)(e >> 16) + 128;
			int y0 = px & 0xff, y1 = (px >> 16) & 0xff;
			int m0 = tone[y0 + d], m1 = tone[y1 + d];
			int a = e & 0xff;
			if (a) {
				m0 += ((y0 - m0) * a) >> 7;
				m1 += ((y1 - m1) * a) >> 7;
			}
			*p++ = (e & 0xff00ff00) | (u32)m0 | (u32)m1 << 16;
		}
	}
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	lut_mem = a->alloc(65536 * 4);
	tone_mem = a->alloc(512);
	if (!lut_mem || !tone_mem) return 1;
	self->name = "PARTCOL";
	if (a->version >= 6) {
		self->title = "Partial colour";
		self->desc = "The older CPU colour splash: slower than Colour splash, with monotone filters and tone.";
		self->icon = EM_ICON_PICKER;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_ycc = on_ycc;
	return 0;
}
