// Film negatives: photograph one on a light table and get the positive on the
// spot. The brightest and the darkest tone of each color are the film's clear
// base and its densest part, and that's all it takes to undo the orange mask.
//
// Light through film falls off as a power of the light that made it, so each
// color goes through value^-1.5 between those two ends. A shared curve then
// puts the average where a normal picture has it.
#include "../sdk/em10.h"

#define BAND 16
#define MAXBAND 512
#define LOW 228         // the furthest below 0 a color gets out of Y Cb Cr
#define SPAN 720

static const char *const films[] = { "Off", "Color", "B&W" };
static const char *const contrasts[] = { "Low", "Normal", "High" };
static const char *const measures[] = { "Each", "Hold" };
static const u8 contrast_k[] = { 0, 4, 12 };
static const struct em_range bright = { -5, 5, 1, 0 };

static struct em_setting settings[] = {
	{ "Film", films, 3, 0 },
	{ "Contrast", contrasts, 3, 1 },
	{ "Brightness", EM_RANGE(&bright), 5 },
	// Hold keeps the last picture's film base and curve, for a whole roll that matches
	{ "Measure", measures, 2, 0 },
};

static const struct em_api *api;

// one word per color value: what it adds to Y, Cb and Cr, in quarters, at bits
// 22, 11 and 0. Three of these added up are a pixel, and Cb and Cr have room for two
static u32 *color_mem;          // 3 x SPAN
static s16 *shift_mem;          // 4 x 256: Cr to R, Cb to G, Cr to G, Cb to B
static u8 *gray_mem;            // 256

// the last measurement: ends per channel (R G B, or Y alone in [1]) and the curve
static struct found { u8 set, clear[3], dense[3]; s16 gamma; } found[2];
static u16 hist[3][256];

static u8 *data;
static u32 pitch, width, height;
static volatile u8 begun[MAXBAND];

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// log2 of v (1..65535) and 2^v, both Q12, a bit at a time
static int lg(u32 v)
{
	int r = 15 << 12;
	while (v < 32768) { v <<= 1; r -= 4096; }
	for (int b = 2048; b; b >>= 1) {
		v = v * v >> 15;
		if (v > 65535) { v >>= 1; r += b; }
	}
	return r;
}

static u32 ex(int v)
{
	// 2^(1/2), 2^(1/4) .. in Q15
	static const u16 root[] = { 46341, 38968, 35734, 34219, 33486, 33125, 32946, 32857, 32812, 32790, 32779, 32774 };
	if (v < 0) return 0;
	u32 r = 32768;
	for (int i = 0; i < 12; i++) if (v & 2048 >> i) r = r * root[i] >> 15;
	v >>= 12;
	return v > 15 ? r << (v - 15) : r >> (15 - v);
}

// light on the film for a value, 0..4095 between the clear and the dense end
static int light(int v, int clear, int dense)
{
	v = clamp(v, dense, clear);
	u32 top = ex((lg(clear) - lg(dense)) * 3 / 2 + 8 * 4096) - 256;
	u32 at = ex((lg(clear) - lg(v)) * 3 / 2 + 8 * 4096) - 256;
	return at * 4095 / top;
}

// 0..255 out of that, gamma and the contrast curve on top
static int tone(int l, int gamma, int k)
{
	if (l <= 0) return 0;
	int y = (ex(12 * 4096 + (lg(l) - 12 * 4096) * gamma / 256) * 255 + 2048) >> 12;
	int d = y - 128, a = d < 0 ? -d : d;
	return clamp(y + (k * d * (128 - a) >> 11), 0, 255);
}

static void measure(const struct em_ycc *img, int mono, struct found *f)
{
	for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) hist[c][i] = 0;
	// the middle only, the edges are often the holder
	u32 x0 = img->width / 10 & ~1u, y0 = img->height / 10, n = 0;
	u32 sx = (img->width - 2 * x0) / 72 + 1, sy = (img->height - 2 * y0) / 56 + 1;
	for (u32 y = y0; y < img->height - y0; y += sy)
		for (u32 x = x0; x < img->width - x0; x += sx, n++) {
			const u8 *p = img->data + y * img->pitch + (x & ~1u) * 2;
			int l = p[0], u = p[1] - 128, v = p[3] - 128;
			hist[1][mono ? l : clamp(l - ((88 * u + 183 * v) >> 8), 0, 255)]++;
			if (mono) continue;
			hist[0][clamp(l + (359 * v >> 8), 0, 255)]++;
			hist[2][clamp(l + (454 * u >> 8), 0, 255)]++;
		}
	for (int c = mono; c < (mono ? 2 : 3); c++) {
		// leave out 1 in 256 at each end, dust and scratches are at them
		int lo = 0, hi = 255;
		for (u32 s = hist[c][0]; s <= n / 256 && lo < 250; s += hist[c][lo]) lo++;
		for (u32 s = hist[c][255]; s <= n / 256 && hi > 8; s += hist[c][hi]) hi--;
		lo = clamp(lo, 2, 240);
		f->dense[c] = lo;
		f->clear[c] = hi < lo + 8 ? lo + 8 : hi;
	}
	// the gamma that puts the average at a normal picture's
	int lo = 80, hi = 400;
	while (lo < hi) {
		int mid = (lo + hi) / 2;
		u32 sum = 0;
		for (int v = 0; v < 256; v++)
			if (hist[1][v]) sum += hist[1][v] * tone(light(v, f->clear[1], f->dense[1]), mid, 0);
		if (sum / n > 112) lo = mid + 1;
		else hi = mid;
	}
	f->gamma = lo;
	f->set = 1;
}

static void tables(const struct found *f, int mono, int k, int add)
{
	int gamma = f->gamma * (16 - add) / 16;
	u8 *gray = EM_CACHED(gray_mem);
	if (mono) {
		for (int v = 0; v < 256; v++) gray[v] = tone(light(v, f->clear[1], f->dense[1]), gamma, k);
		return;
	}
	u32 *color = EM_CACHED(color_mem);
	s16 *shift = EM_CACHED(shift_mem);
	for (int c = 0; c < 3; c++) {
		for (int v = 0; v < 256; v++) gray[v] = tone(light(v, f->clear[c], f->dense[c]), gamma, k);
		for (int i = 0; i < SPAN; i++) {
			int o = gray[clamp(i - LOW, 0, 255)];
			// green takes what the other two leave, so gray adds up to gray
			int yr = (o * 306 + 128) >> 8, yb = (o * 117 + 128) >> 8;
			int br = ((255 - o) * 173 + 128) >> 8, rb = ((255 - o) * 83 + 128) >> 8;
			color[c * SPAN + i] = c == 0 ? (u32)yr << 22 | br << 11 | 2 * o
				: c == 2 ? (u32)yb << 22 | 2 * o << 11 | rb
				: (u32)(4 * o - yr - yb) << 22 | (512 - 2 * o - br) << 11 | (512 - 2 * o - rb);
		}
	}
	for (int i = 0; i < 256; i++) {
		shift[i] = 359 * (i - 128) >> 8;
		shift[256 + i] = -(88 * (i - 128)) >> 8;
		shift[512 + i] = -(183 * (i - 128)) >> 8;
		shift[768 + i] = 454 * (i - 128) >> 8;
	}
}

// a part has to be safe to run twice, and a negative of a negative isn't
static int first(u32 part)
{
	if (begun[part]) return 0;
	begun[part] = 1;
	return 1;
}

static void color_band(void *arg, u32 part)
{
	(void)arg;
	if (!first(part)) return;
	const u32 *red = (const u32 *)EM_CACHED(color_mem) + LOW, *green = red + SPAN, *blue = green + SPAN;
	const s16 *shift = EM_CACHED(shift_mem);
	u32 w = width, h = height, step = pitch;
	u32 y = part * BAND, end = y + BAND < h ? y + BAND : h;
	u8 *row = data + y * step;
	for (; y < end; y++, row += step)
		for (u32 *p = (u32 *)row, *stop = p + w / 2; p < stop; ) {
			u32 px = *p;
			const s16 *cb = shift + 256 + (px >> 8 & 255), *cr = shift + (px >> 24);
			const u32 *r = red + cr[0], *g = green + cb[0] + cr[512], *b = blue + cb[512];
			u32 y0 = px & 255, y1 = px >> 16 & 255;
			u32 a = r[y0] + g[y0] + b[y0], c = r[y1] + g[y1] + b[y1];
			// 3 and not 4 to round, the purest blue would carry into Y with that
			u32 both = a + c + (3 << 11 | 3);
			*p++ = (a + (2u << 22)) >> 24 | (both >> 14 & 255) << 8
				| (c + (2u << 22)) >> 24 << 16 | (both >> 3 & 255) << 24;
		}
}

static void mono_band(void *arg, u32 part)
{
	(void)arg;
	if (!first(part)) return;
	const u8 *gray = EM_CACHED(gray_mem);
	u32 w = width, h = height, step = pitch;
	u32 y = part * BAND, end = y + BAND < h ? y + BAND : h;
	u8 *row = data + y * step;
	for (; y < end; y++, row += step)
		for (u32 *p = (u32 *)row, *stop = p + w / 2; p < stop; ) {
			u32 px = *p;
			*p++ = 0x80008000 | gray[px & 255] | (u32)gray[px >> 16 & 255] << 16;
		}
}

static void on_ycc(const struct em_ycc *img)
{
	if (!settings[0].value) return;
	u32 bands = (img->height + BAND - 1) / BAND;
	if (bands > MAXBAND || img->width < 64 || img->height < 64) {
		api->log("NEGATIVE: picture size not supported, skipped");
		return;
	}
	int mono = settings[0].value == 2;
	struct found *f = &found[mono];
	if (!settings[3].value || !f->set) measure(img, mono, f);
	tables(f, mono, contrast_k[settings[1].value], em_number(&settings[2]));
	data = img->data;
	pitch = img->pitch;
	width = img->width;
	height = img->height;
	for (u32 i = 0; i < bands; i++) begun[i] = 0;
	void (*fn)(void *, u32) = mono ? mono_band : color_band;
	// parts on different cores can't share a 32 byte cache line
	if (((unsigned long)data | pitch) & 31) for (u32 i = 0; i < bands; i++) fn(0, i);
	else api->parallel(fn, 0, bands);
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	color_mem = a->alloc(3 * SPAN * sizeof *color_mem);
	shift_mem = a->alloc(4 * 256 * sizeof *shift_mem);
	gray_mem = a->alloc(256);
	if (!color_mem || !shift_mem || !gray_mem) return 1;
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_ycc = on_ycc;
	return 0;
}
