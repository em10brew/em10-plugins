// Raw exposure: how the raw file is exposed, drawn on the JPEG. The camera's own
// histogram and blinkies come from the finished JPEG, which clips well before the
// raw does, so with those we end up a stop too dark. This reads the photosites:
// a histogram in stops below clipping, how much room is left, how much clipped,
// and stripes over the spots that did. For RAW+JPEG, the raw file isn't touched.
#include "../sdk/em10.h"

#define BLACK 256       // 12 bit
#define CLIP 4080       // the sensor's highest value sits a little under 4095
#define CELL 16         // photosites, the stripes go by squares of this
#define ROWSTEP 8       // we look at 2 rows out of every 8
#define MAXCW (4640 / CELL)
#define MAXCH (3472 / CELL)

#define STOPS 10
#define PER 4           // bars per stop
#define BARS (STOPS * PER)

static const char *const onoff[] = { "Off", "On" };
static const char *const sizes[] = { "Off", "Small", "Large" };
static const char *const corners[] = { "Lower left", "Lower right", "Upper left", "Upper right" };

static struct em_setting settings[] = {
	{ "Raw check", onoff, 2, 0 },
	{ "Mark clipped", onoff, 2, 1 },
	{ "Histogram", sizes, 3, 1 },
	{ "Corner", corners, 4, 0 },
};

static const struct em_api *api;
static u32 *hist_mem;           // 4 colors x 1024, by value / 4
static u32 clipped[MAXCH][MAXCW / 32 + 1];      // a bit per cell

static struct {
	u8 ready;
	u16 cols, rows, area_w, area_h;
	u16 bar[BARS];          // 0..1000 of the tallest
	int room;               // 1/10 stop, of the color that's closest to clipping
	u32 over;               // 1/10 percent of the color that clipped most
} seen;

// log2 of v (1..65535), Q8
static int lg(u32 v)
{
	int r = 15 << 8;
	while (v < 32768) { v <<= 1; r -= 256; }
	for (int b = 128; b; b >>= 1) {
		v = v * v >> 15;
		if (v > 65535) { v >>= 1; r += b; }
	}
	return r;
}

static void on_raw(const struct em_ycc *img, const struct em_raw *raw)
{
	(void)img;
	seen.ready = 0;
	if (!settings[0].value) return;
	if (!raw->packing || raw->area_w > 4640 || raw->area_h > 3472 || raw->x0 + raw->area_w > raw->width
	    || raw->y0 + raw->area_h > raw->height || raw->area_w < 64 || raw->area_h < 64) {
		api->log("RAWEXPO: raw layout not supported, skipped");
		return;
	}
	u32 *hist = EM_CACHED(hist_mem);
	for (int i = 0; i < 4 * 1024; i++) hist[i] = 0;
	u32 over[4] = { 0 }, looked = 0, counted = 0;
	u32 cols = seen.cols = (raw->area_w + CELL - 1) / CELL;
	seen.rows = (raw->area_h + CELL - 1) / CELL;
	seen.area_w = raw->area_w;
	seen.area_h = raw->area_h;

	// whole groups of 10 photosites, so up to 9 go unseen at the sides
	u32 pitch = raw->pitch, x0 = raw->x0;
	u32 g0 = (x0 + 9) / 10, g1 = (x0 + raw->area_w) / 10;
	u32 line[MAXCW / 32 + 1];
	for (u32 y = 0; y < seen.rows; y++) for (u32 i = 0; i <= cols / 32; i++) clipped[y][i] = 0;
	for (u32 i = 0; i <= cols / 32; i++) line[i] = 0;
	for (u32 y = 0; y + 1 < raw->area_h; y += y & 1 ? ROWSTEP - 1 : 1) {
		u32 ry = raw->y0 + y;
		u32 *h = hist + ((ry & 1) << 11), left = 0, right = 0;
		const u8 *t = (const u8 *)raw->data + ry * pitch + g0 * 16;
		for (u32 g = g0; g < g1; g++, t += 16) {
			u32 v = t[0] | (t[1] & 15) << 8, w = t[1] >> 4 | t[2] << 4;
			h[v >> 2]++;
			h[1024 + (w >> 2)]++;
			// the top 4 bits first, almost nothing gets past that
			for (const u8 *q = t; q < t + 15; q += 3) {
				int a = (q[1] & 15) == 15 && q[0] >= (CLIP & 255), b = q[2] >= CLIP >> 4;
				if (!(a | b)) continue;
				left += a;
				right += b;
				u32 cell = (g * 10 + (u32)(q - t) / 3 * 2 - x0) / CELL;
				line[cell / 32] |= 1u << cell % 32;
			}
		}
		over[(ry & 1) * 2] += left;
		over[(ry & 1) * 2 + 1] += right;
		if (y & 1) looked += (g1 - g0) * 5, counted += g1 - g0;
		// that was the last row we look at in this row of cells
		if (y & 1 && ((y / ROWSTEP + 1) * ROWSTEP % CELL == 0 || y + ROWSTEP > raw->area_h))
			for (u32 i = 0; i <= cols / 32; i++) clipped[y / CELL][i] = line[i], line[i] = 0;
	}

	// room: how far the brightest 1 in 1000 is from clipping, worst color
	u32 top = 0, worst = 0;
	for (int c = 0; c < 4; c++) {
		u32 sum = 0, v = 1024;
		while (v && sum <= counted / 1000) sum += hist[c * 1024 + --v];
		if (v > top) top = v;
		if (over[c] > worst) worst = over[c];
	}
	top = top * 4 + 3;
	seen.over = (worst * 1000 + looked / 2) / looked;
	if (worst && !seen.over) seen.over = 1;
	seen.room = top >= CLIP ? 0 : top < BLACK + 4 ? 99 : ((lg(CLIP - BLACK) - lg(top - BLACK)) * 10 + 128) >> 8;

	// into stops: low values are more than a bar apart, so each one is spread
	// over all the bars it covers
	u32 bar[BARS], most = 1;
	for (int i = 0; i < BARS; i++) bar[i] = 0;
	const int full = lg(CLIP - BLACK), per = 256 / PER;
	for (int v = BLACK / 4; v < 1024; v++) {
		u32 n = hist[v] + hist[1024 + v] + hist[2048 + v] + hist[3072 + v];
		if (!n) continue;
		int lo = v * 4 - BLACK, hi = lo + 4;
		int a = STOPS * 256 + lg(lo < 1 ? 1 : lo) - full, b = STOPS * 256 + lg(hi) - full;
		if (b <= a) b = a + 1;
		for (int i = a < 0 ? 0 : a / per; i < BARS && i * per < b; i++) {
			int from = i * per > a ? i * per : a, to = (i + 1) * per < b ? (i + 1) * per : b;
			if (to > from) bar[i] += n * 16 * (to - from) / (b - a);
		}
		if (a >= STOPS * 256) bar[BARS - 1] += n * 16;
	}
	for (int i = 0; i < BARS; i++) if (bar[i] > most) most = bar[i];
	for (int i = 0; i < BARS; i++) seen.bar[i] = bar[i] / (most / 1000 + 1);
	seen.ready = 1;
}

// 0xRRGGBB as a pixel pair
#define Y_(c) ((77 * ((c) >> 16 & 255) + 150 * ((c) >> 8 & 255) + 29 * ((c) & 255) + 128) >> 8)
#define U_(c) ((-43 * ((c) >> 16 & 255) - 85 * ((c) >> 8 & 255) + 128 * ((c) & 255) + 32768) >> 8)
#define V_(c) ((128 * ((c) >> 16 & 255) - 107 * ((c) >> 8 & 255) - 21 * ((c) & 255) + 32768) >> 8)
#define PAIR(c) ((u32)Y_(c) * 0x10001u | (u32)U_(c) << 8 | (u32)V_(c) << 24)
#define SURFACE PAIR(0x1f1d2e)
#define RULE PAIR(0x403d52)
#define TEXT PAIR(0xe0def4)
#define FOAM PAIR(0x9ccfd8)
#define LOVE PAIR(0xeb6f92)

static void rect(const struct em_ycc *img, u32 x, u32 y, u32 w, u32 h, u32 color)
{
	for (u32 j = y; j < y + h && j < img->height; j++) {
		u32 *p = (u32 *)(img->data + j * img->pitch) + x / 2;
		for (u32 i = 0; i < w / 2; i++) p[i] = color;
	}
}

// 5x7, a byte per row, the leftmost dot is bit 4
static const char letters[] = "0123456789.%+CELMOPRVI";
static const u8 dots[][7] = {
	{ 14, 17, 19, 21, 25, 17, 14 }, { 4, 12, 4, 4, 4, 4, 14 }, { 14, 17, 1, 6, 8, 16, 31 },
	{ 31, 2, 4, 2, 1, 17, 14 }, { 2, 6, 10, 18, 31, 2, 2 }, { 31, 16, 30, 1, 1, 17, 14 },
	{ 6, 8, 16, 30, 17, 17, 14 }, { 31, 1, 2, 4, 8, 8, 8 }, { 14, 17, 17, 14, 17, 17, 14 },
	{ 14, 17, 17, 15, 1, 2, 12 }, { 0, 0, 0, 0, 0, 12, 12 }, { 24, 25, 2, 4, 8, 19, 3 },
	{ 0, 4, 4, 31, 4, 4, 0 }, { 14, 17, 16, 16, 16, 17, 14 },
	{ 31, 16, 16, 30, 16, 16, 31 }, { 16, 16, 16, 16, 16, 16, 31 }, { 17, 27, 21, 21, 17, 17, 17 },
	{ 14, 17, 17, 17, 17, 17, 14 }, { 30, 17, 17, 30, 16, 16, 16 }, { 30, 17, 17, 30, 20, 18, 17 },
	{ 17, 17, 17, 17, 17, 10, 4 }, { 14, 4, 4, 4, 4, 4, 14 },
};

// s is the size of a dot, 6 of them per letter
static void text(const struct em_ycc *img, u32 x, u32 y, u32 s, const char *t, u32 color)
{
	for (; *t; t++, x += 6 * s)
		for (int k = 0; letters[k]; k++) {
			if (letters[k] != *t) continue;
			for (int r = 0; r < 7; r++)
				for (int c = 0; c < 5; c++)
					if (dots[k][r] & 16 >> c) rect(img, x + c * s, y + r * s, s, s, color);
		}
}

// v in tenths, as "12.3"
static char *tenths(char *d, u32 v)
{
	if (v >= 1000) *d++ = '0' + v / 1000 % 10;
	if (v >= 100) *d++ = '0' + v / 100 % 10;
	*d++ = '0' + v / 10 % 10;
	*d++ = '.';
	*d++ = '0' + v % 10;
	*d = 0;
	return d;
}

static void stripes(const struct em_ycc *img)
{
	u32 cols = seen.cols, w = img->width, h = img->height, aw = seen.area_w, ah = seen.area_h;
	// as wide as they need to be to still show on the camera's screen
	u32 wide = w >= 2304 ? 32 : 8;
	for (u32 cy = 0; cy < seen.rows; cy++) {
		u32 y0 = cy * CELL * h / ah, y1 = (cy + 1) * CELL * h / ah;
		if (y1 > h) y1 = h;
		for (u32 cx = 0; cx < cols; cx++) {
			u32 bits = clipped[cy][cx / 32];
			if (!bits) { cx |= 31; continue; }
			if (!(bits >> cx % 32 & 1)) continue;
			u32 x0 = cx * CELL * w / aw & ~1u, x1 = (cx + 1) * CELL * w / aw & ~1u;
			if (x1 > w) x1 = w;
			for (u32 y = y0; y < y1; y++) {
				u32 *row = (u32 *)(img->data + y * img->pitch);
				for (u32 x = x0; x < x1; x += 2)
					if ((x + y) & wide / 2) row[x / 2] = LOVE;
			}
		}
	}
}

static void panel(const struct em_ycc *img, int large)
{
	// in dots, so it comes out the same on every picture size
	enum { DW = BARS * 3 + 12, DH = 68 };
	u32 s = img->width * (large ? 2 : 1) / (DW * 4) & ~1u;
	if (s < 2) s = 2;
	u32 w = DW * s, h = DH * s, gap = img->width / 64 & ~1u, corner = settings[3].value;
	if (w + 2 * gap > img->width || h + 2 * gap > img->height) return;
	u32 x = corner & 1 ? img->width - gap - w : gap, y = corner & 2 ? gap : img->height - gap - h;
	x &= ~1u;
	// round corners, in steps of a dot
	static const u8 in[] = { 4, 2, 1, 1 };
	for (u32 i = 0; i < DH; i++) {
		u32 e = i < 4 ? in[i] : DH - 1 - i < 4 ? in[DH - 1 - i] : 0;
		rect(img, x + e * s, y + i * s, w - 2 * e * s, s, SURFACE);
	}
	char b[16];
	b[0] = '+';
	char *e = tenths(b + 1, seen.room);
	*e++ = ' ';
	*e++ = 'E';
	*e++ = 'V';
	*e = 0;
	text(img, x + 6 * s, y + 6 * s, s, "ROOM", TEXT);
	text(img, x + 33 * s, y + 6 * s, s, b, FOAM);
	e = tenths(b, seen.over);
	*e++ = '%';
	*e = 0;
	text(img, x + 6 * s, y + 16 * s, s, "CLIP", TEXT);
	text(img, x + 33 * s, y + 16 * s, s, b, seen.over ? LOVE : FOAM);
	u32 floor = y + (DH - 6) * s, tall = 34 * s, thin = s < 8 ? 2 : s / 4 & ~1u;
	for (int i = 0; i <= STOPS; i++) rect(img, x + (6 + i * PER * 3) * s, floor - tall, thin, tall, RULE);
	for (int i = 0; i < BARS; i++) {
		u32 t = seen.bar[i] * tall / 1000;
		if (!t && seen.bar[i]) t = 1;
		rect(img, x + (6 + i * 3) * s + thin, floor - t, 3 * s - thin, t, i == BARS - 1 && seen.over ? LOVE : FOAM);
	}
	rect(img, x + 6 * s, floor, BARS * 3 * s, s, RULE);
}

static void on_ycc(const struct em_ycc *img)
{
	if (!seen.ready) return;
	seen.ready = 0;
	if (settings[1].value) stripes(img);
	if (settings[2].value) panel(img, settings[2].value == 2);
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	hist_mem = a->alloc(4 * 1024 * sizeof *hist_mem);
	if (!hist_mem) return 1;
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_raw = on_raw;
	self->on_ycc = on_ycc;
	return 0;
}
