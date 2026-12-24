/* Colour for the Flat Picture Mode (patch.py picture-modes; property 0x2A5
 * is 0x19 while it is chosen). The firmware side of Flat is Muted with
 * contrast, sharpness and saturation at -2, the lowest the menus go. This
 * takes the colour lower than that in the image processor, for footage
 * that will be graded: the colour (YC) stage's two chroma curves are the
 * mode's own with every output pulled towards grey by the same factor, so
 * it costs nothing and shows in live view and movies. Luma is untouched:
 * the tone curve is not in this register image. */
#include "../sdk/em10.h"

#define FLAT_EXTRA 0x19

static const struct em_api *api;

static const char *const chromas[] = { "Menu", "-25%", "-50%" };
static const u8 gain[] = { 128, 96, 64 };       /* of 128 */

static struct em_setting settings[] = {
	{ "FlatCol", chromas, 3, 0 },
};

/* the firmware's identity table (0x7DF0E235) as curve words: knots at 0, 64,
 * 128, 192, 255 with slope 128; word 1+i is x | y << 8 | slope << 16 */
static const u32 identity[17] = {
	0, 0, 0, 0x800000, 0x800000, 0x804040, 0x808080, 0x80c0c0, 0x80ffff, 0x80ffff,
	0x80ffff, 0x80ffff, 0x80ffff, 0x80ffff, 0x80ffff, 0x80ffff, 0x80ffff,
};

/* one curve with its outputs scaled about 128 by g/128; a picture mode
 * without a table has the neutral fill (every word 0x800000) and its curves
 * switched off, so that one is built from the identity */
static void scaled(u32 *w, const u32 *fw, int g)
{
	int neutral = 1;
	for (int i = 0; i < 17; i++)
		if (fw[i] != 0x800000) neutral = 0;
	if (neutral) fw = identity;
	w[0] = ((fw[0] >> 16 & 0xff) * g >> 7) << 16;
	for (int i = 1; i < 17; i++) {
		int x = fw[i] & 0xff, y = fw[i] >> 8 & 0xff, s = fw[i] >> 16 & 0xff;
		y = 128 + ((y - 128) * g >> 7);
		w[i] = x | (u32)y << 8 | (u32)(s * g >> 7) << 16;
	}
}

/* Stateless, as HWCOL: the firmware rewrites a register image only when the
 * picture mode changes, so in Flat this writes the curves every time, the
 * firmware's own for Menu, and outside Flat it leaves everything alone
 * (leaving Flat is a mode change, which puts the firmware's back). */
static void on_hw(u32 *yc, const u32 *fw_chroma, u32 shots)
{
	(void)shots;
	if (api->version < 3 || api->picture_extra() != FLAT_EXTRA) return;
	u32 *cur = yc + 0x29, c = settings[0].value;
	if (!c) {
		for (int i = 0; i < 34; i++) cur[i] = fw_chroma[i];
		return;
	}
	scaled(cur, fw_chroma, gain[c]);
	scaled(cur + 17, fw_chroma + 17, gain[c]);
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
	self->name = "FLAT";
	if (a->version >= 6) {
		self->title = "Flat colour";
		self->desc = "Lowers the chroma of the Flat picture mode further, for grading later.";
		self->icon = EM_ICON_CONTRAST;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->active = active;
	self->on_hw = on_hw;
	return 0;
}
