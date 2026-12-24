/* Hardware colour key, experiment: the image processor's colour (YC) stage
 * has five registers after its two chroma curves (register image words
 * 0x4b..0x4f, offsets 0x12C..0x13C) that the firmware only uses for the
 * unnamed art filter 114, which loads them from
 *   00 80 FF | 00 A5 FF | 00 E8 FF | 04
 * as (lo | hi << 16) x 3, (v0 | v1 << 8 | v2 << 16), mode: apparently a
 * window on three components with a replacement value. If it can replace
 * everything outside a chroma window with grey, that is a colour splash done
 * by the hardware in the normal one-pass picture. These presets find out
 * what the fields mean; each is one photograph of something colourful. */
#include "../sdk/em10.h"

static const char *const tests[] = { "Off", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15" };
static struct em_setting settings[] = { { "HwTest", tests, 16, 0 } };

#define W(lo, hi) ((lo) | (u32)(hi) << 16)
#define V(a, b, c) ((a) | (b) << 8 | (u32)(c) << 16)
static const u32 preset[][5] = {
	{ 0, 0, 0, 0, 0 },
	/* 1: filter 114 as the firmware sets it */
	{ W(0, 255), W(0, 255), W(0, 255), V(0x80, 0xa5, 0xe8), 4 },
	/* 2: the same with a neutral value: which components get replaced? */
	{ W(0, 255), W(0, 255), W(0, 255), V(0x80, 0x80, 0x80), 4 },
	/* 3-5: one window narrowed at a time: which component is which, and
	 * is it the inside that is replaced? */
	{ W(0x80, 255), W(0, 255), W(0, 255), V(0x80, 0x80, 0x80), 4 },
	{ W(0, 255), W(0x90, 255), W(0, 255), V(0x80, 0x80, 0x80), 4 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 4 },
	/* 6-13: the mode register, with the window of 5 */
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 1 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 2 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 3 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 5 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 6 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 7 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 8 },
	{ W(0, 255), W(0, 255), W(0x90, 255), V(0x80, 0x80, 0x80), 0xc },
	/* 14: an empty window (lo > hi) on one component, mode 4 */
	{ W(0, 255), W(0, 255), W(0xff, 0), V(0x80, 0x80, 0x80), 4 },
	/* 15: all three windows narrowed, mode 4 */
	{ W(0x40, 0xc0), W(0, 0x7f), W(0x90, 255), V(0x80, 0x80, 0x80), 4 },
};

static u32 applied;

static void on_hw(u32 *yc, const u32 *fw_chroma, u32 shots)
{
	(void)fw_chroma;
	(void)shots;
	u32 t = settings[0].value;
	if (!t) {
		/* the firmware does not rewrite these when the picture mode is
		 * unchanged, so turn the key back off once */
		if (applied) {
			for (int i = 0; i < 5; i++) yc[0x4b + i] = 0;
			applied = 0;
		}
		return;
	}
	for (int i = 0; i < 5; i++) yc[0x4b + i] = preset[t][i];
	yc[0] &= ~2u;
	applied = t;
}

static int active(void)
{
	return 0;
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	(void)a;
	self->name = "HWKEY";
	if (a->version >= 6) {
		self->title = "Colour key test";
		self->desc = "Steps through the colour key registers of the image processor, for mapping them.";
		self->icon = EM_ICON_SCIENCE;
	}
	self->settings = settings;
	self->nsettings = 1;
	self->active = active;
	self->on_hw = on_hw;
	return 0;
}
