/* Film looks: colour response, tone curve and split toning in the style of
 * a few well-known film stocks and darkroom processes, plus optional grain.
 *
 * Per pixel pair: chroma goes through a 64 Ki-entry table (Cb << 8 | Cr ->
 * new Cb, Cr and a luma shift), luma through a tone curve, then the pair's
 * mean luma picks a split-toning shift for the chroma. Grain is a
 * deterministic hash per pixel, strongest in the midtones. */
#include "../sdk/em10.h"

static const char *const looks[] = { "Off", "Chrome", "Gold", "Bleach", "Cross", "Teal", "Faded" };
static const char *const grains[] = { "Off", "Fine", "Medium", "Strong" };
static const u8 grain_amp[] = { 0, 3, 6, 10 };

/* per look: saturation (Q8), contrast k (as PARTCOL's Tone), black lift,
 * warmth (Cb/Cr shift overall), shadow and highlight tints (Cb, Cr) */
struct look { s16 sat, contrast, lift, wcb, wcr, scb, scr, hcb, hcr; };
static const struct look lk[] = {
	{ 256, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ 190, 9, 0, 0, 2, 4, -2, -3, 3 },      /* muted, cool shadows, warm light */
	{ 300, 3, 8, -5, 6, 0, 2, -6, 4 },      /* warm, rich, soft */
	{ 110, 16, 0, 0, 0, 0, 0, 0, 0 },       /* silver kept: flat colour, hard */
	{ 300, 12, 0, 0, 0, 10, -8, -12, 4 },   /* cyan shadows, yellow highlights */
	{ 280, 8, 0, 0, 0, 9, -9, -9, 9 },      /* teal shadows, orange highlights */
	{ 200, 2, 22, -2, 2, 2, 0, -2, 2 },     /* lifted blacks, matte */
};

static struct em_setting settings[] = {
	{ "Look", looks, 7, 0 },
	{ "Grain", grains, 4, 0 },
};

static u32 *lut_mem;
static u8 *tone_mem;
static u16 *split_mem;     /* 256: Cb shift << 8 | Cr shift, signed bytes */
static u32 built = ~0u;

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void build(u32 *lut, u8 *tone, u16 *split, const struct look *l)
{
	for (int i = 0; i < 512; i++) {
		int y = clamp(i - 128, 0, 255);
		y = l->lift + y * (255 - l->lift) / 255;
		int dy = y - 128, ady = dy < 0 ? -dy : dy;
		tone[i] = clamp(y + ((l->contrast * dy * (128 - ady)) >> 11), 0, 255);
	}
	for (int y = 0; y < 256; y++) {
		/* shadows below 96, highlights above 160, blended between */
		int ws = y < 96 ? 256 : y > 160 ? 0 : (160 - y) * 4;
		int cb = (l->scb * ws + l->hcb * (256 - ws)) >> 8, cr = (l->scr * ws + l->hcr * (256 - ws)) >> 8;
		split[y] = (u16)((u8)(s8)cb << 8 | (u8)(s8)cr);
	}
	for (int cb = 0; cb < 256; cb++)
		for (int cr = 0; cr < 256; cr++) {
			int u = cb - 128, v = cr - 128;
			int ou = clamp(128 + l->wcb + ((u * l->sat) >> 8), 0, 255);
			int ov = clamp(128 + l->wcr + ((v * l->sat) >> 8), 0, 255);
			lut[cb << 8 | cr] = (u32)ou << 8 | (u32)ov << 24;
		}
}

static u32 hash(u32 x)
{
	x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
	return x;
}

/* a look, or grain on its own */
static int active(void)
{
	return settings[0].value || grain_amp[settings[1].value];
}

static void on_ycc(const struct em_ycc *img)
{
	int look = settings[0].value, amp = grain_amp[settings[1].value];
	if (!look && !amp) return;
	u32 *lut = EM_CACHED(lut_mem);
	u8 *tone = EM_CACHED(tone_mem);
	u16 *split = EM_CACHED(split_mem);
	if ((u32)look != built) { build(lut, tone, split, &lk[look]); built = look; }
	for (u32 y = 0; y < img->height; y++) {
		u32 *p = (u32 *)(img->data + y * img->pitch), *end = p + img->width / 2;
		u32 seed = hash(y * 0x9e3779b9u + 0x1234567);
		while (p < end) {
			u32 px = *p;
			u32 e = lut[(px & 0xff00) | px >> 24];
			int y0 = tone[(px & 0xff) + 128], y1 = tone[((px >> 16) & 0xff) + 128];
			u16 st = split[(y0 + y1) >> 1];
			int cb = clamp(((e >> 8) & 0xff) + (s8)(st >> 8), 0, 255);
			int cr = clamp((e >> 24) + (s8)st, 0, 255);
			if (amp) {
				u32 h = seed = hash(seed);
				/* triangular noise, weighted to the midtones */
				int n0 = (int)(h & 0xff) - (int)((h >> 8) & 0xff), n1 = (int)((h >> 16) & 0xff) - (int)(h >> 24);
				int m0 = 255 - ((y0 - 128) * (y0 - 128) >> 6), m1 = 255 - ((y1 - 128) * (y1 - 128) >> 6);
				y0 = clamp(y0 + ((n0 * amp * clamp(m0, 64, 255)) >> 16), 0, 255);
				y1 = clamp(y1 + ((n1 * amp * clamp(m1, 64, 255)) >> 16), 0, 255);
			}
			*p++ = (u32)y0 | (u32)cb << 8 | (u32)y1 << 16 | (u32)cr << 24;
		}
	}
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	lut_mem = a->alloc(65536 * 4);
	tone_mem = a->alloc(512);
	split_mem = a->alloc(512);
	if (!lut_mem || !tone_mem || !split_mem) return 1;
	self->name = "FILMSIM";
	if (a->version >= 6) {
		self->title = "Film looks";
		self->desc = "Colour and tone recipes in the spirit of film stocks, with optional grain. Applied to the JPEG.";
		self->icon = EM_ICON_FILM;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_ycc = on_ycc;
	self->active = active;
	return 0;
}
