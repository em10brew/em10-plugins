/* Hardware partial colour: a black-and-white picture that keeps one colour,
 * done by the image processor itself, so it costs no time, works in the
 * normal one-pass picture and shows in live view.
 *
 * The colour (YC) stage has a colour key after its chroma curves (register
 * image words 0x4b..0x4f; found with HWKEY on the camera, 2026-10-07):
 *   0x4b  Y  window, lo | hi << 16
 *   0x4c  Cb window
 *   0x4d  Cr window
 *   0x4e  replacement Y | Cb << 8 | Cr << 16
 *   0x4f  mode: bit 2 on, bit 1 outside the window (else inside), bit 0
 *         replace chroma only (else Y too); bit 3 changes nothing. So 4
 *         inside -> replacement, 5 inside -> its chroma, 6 outside ->
 *         replacement, 7 outside -> its chroma; 0-3 and 8-11 off (mapped
 *         with a 16-picture sweep on the camera, 2026-10-07; live view
 *         behaves the same)
 * Mode 7 with a box around one colour in the Cb/Cr plane and a grey
 * replacement is a colour splash. The box is a rectangle, not a hue wedge,
 * and its edge is hard; PARTCOL does a soft, exact version on the CPU, at
 * 7 s or more a picture.
 * Vivid steepens the two chroma curves (words 0x29.. and 0x3a..). */
#include "../sdk/em10.h"

static const struct em_api *api;

static const char *const colors[] = { "Off", "Red", "Orange", "Yellow", "Green", "Cyan", "Blue", "Purple", "Magenta" };
static const char *const ranges[] = { "Narrow", "Normal", "Wide" };
static const char *const vivids[] = { "Off", "On" };

static struct em_setting settings[] = {
	{ "Color", colors, 9, 0 },
	{ "Range", ranges, 3, 1 },
	{ "Vivid", vivids, 2, 0 },
};

/* Cb lo, Cb hi, Cr lo, Cr hi for Normal; chroma is centred on 128. Tuned
 * on real pictures: everyday colours sit only 20 to 50 from grey, far
 * inside the sRGB primaries. */
static const u8 box[][4] = {
	{ 0, 0, 0, 0 },
	{ 84, 140, 162, 255 },      /* Red */
	{ 0, 98, 148, 215 },        /* Orange */
	{ 0, 96, 118, 150 },        /* Yellow */
	{ 0, 126, 0, 112 },         /* Green */
	{ 132, 180, 0, 100 },       /* Cyan */
	{ 148, 255, 64, 132 },      /* Blue */
	{ 142, 255, 134, 176 },     /* Purple */
	{ 130, 255, 160, 255 },     /* Magenta */
};
#define RANGE_STEP 10

/* A box side for the chosen range: Narrow pulls every side in by
 * RANGE_STEP, Wide pushes it out; 0 and 255 are the plane's edge and stay. */
static u32 edge(u32 v, int range, int is_hi)
{
	if (v == 0 || v == 255) return v;
	int d = (range - 1) * RANGE_STEP, r = is_hi ? (int)v + d : (int)v - d;
	return r < 1 ? 1 : r > 254 ? 254 : r;
}

/* a chroma curve through (128, 128) with slope gain/128, as the firmware's
 * tables are laid out: knots x[16], y[16], and slope[i] for the segment
 * ending at knot i; word 0 is slope[0] << 16, word 1+i is
 * x[i] | y[i] << 8 | slope[i+1] << 16 */
static void curve(u32 *w, int gain)
{
	int half = 127 * 128 / gain;               /* input swing that reaches full scale */
	u8 x[16], y[16], s[17];
	for (int i = 0; i < 16; i++) { x[i] = 255; y[i] = 255; s[i] = 0; }
	s[16] = 0;
	x[0] = x[1] = x[2] = 0; y[0] = y[1] = y[2] = 0;
	x[3] = 128 - half; y[3] = 1;
	x[4] = 128; y[4] = 128; s[4] = gain;
	x[5] = 128 + half; y[5] = 255; s[5] = gain;
	w[0] = (u32)s[0] << 16;
	for (int i = 0; i < 16; i++) w[1 + i] = x[i] | (u32)y[i] << 8 | (u32)s[i + 1] << 16;
}

/* grey replacement, chroma only, outside the window */
#define KEY_VALUE (0x80 | 0x80 << 8 | 0x80u << 16)
#define KEY_MODE 7

/* Stateless: there are many register images (live view cycles through
 * them) and the firmware leaves an image alone until the picture mode
 * changes, so every call writes the whole of what this plugin wants, or
 * puts back the firmware's values where it finds its own. */
static void on_hw(u32 *yc, const u32 *fw_chroma, u32 shots)
{
	(void)shots;
	u32 color = settings[0].value, range = settings[1].value, vivid = settings[2].value;
	/* a Splash entry chosen as the Picture Mode overrides Color */
	u32 extra = api->picture_extra ? api->picture_extra() : 0;
	if (extra >= 0x10 && extra < 0x18) color = extra - 0x10 + 1;
	u32 *cur = yc + 0x29;
	if (!color) {
		if (yc[0x4e] == KEY_VALUE && (yc[0x4b] | yc[0x4c] | yc[0x4d] | yc[0x4f])) {
			for (int i = 0; i < 34; i++) cur[i] = fw_chroma[i];
			for (int i = 0; i < 5; i++) yc[0x4b + i] = 0;
		}
		return;
	}
	if (vivid) {
		curve(cur, 192);
		curve(cur + 17, 192);
	} else {
		for (int i = 0; i < 34; i++) cur[i] = fw_chroma[i];
	}
	const u8 *b = box[color];
	yc[0x4b] = 0 | 255u << 16;
	yc[0x4c] = edge(b[0], range, 0) | edge(b[1], range, 1) << 16;
	yc[0x4d] = edge(b[2], range, 0) | edge(b[3], range, 1) << 16;
	yc[0x4e] = KEY_VALUE;
	yc[0x4f] = KEY_MODE;
	yc[0] &= ~2u;
}

/* nothing for the CPU to do, so pictures keep the one-pass route */
static int active(void)
{
	return 0;
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	self->name = "HWCOL";
	if (a->version >= 6) {
		self->title = "Colour splash";
		self->desc = "Black and white that keeps one colour, done by the image processor: instant, and visible in live view.";
		self->icon = EM_ICON_COLOR;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->active = active;
	self->on_hw = on_hw;
	return 0;
}
