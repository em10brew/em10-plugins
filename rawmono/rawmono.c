/* Raw monochrome: the picture is made from the photosites themselves, one
 * photosite per pixel and no demosaicing, the way a sensor without a colour
 * filter array would see it. The four Bayer phases are scaled to the same
 * mean (gray world), so neutral surfaces come out flat and coloured ones keep
 * the checkerboard a colour filter leaves; brightness follows the camera's
 * own developed picture so metering and exposure compensation still apply. */
#include "../sdk/em10.h"
#include "srgb.h"

static const char *const onoff[] = { "Off", "On" };
static const char *const tones[] = { "Low", "Normal", "High" };
static const u8 tone_k[] = { 0, 6, 12 };

static struct em_setting settings[] = {
	{ "RawMono", onoff, 2, 0 },
	{ "Tone", tones, 3, 1 },
};

static const struct em_api *api;
static u8 *lut_mem;          /* 4 phases x 2048 (12-bit value >> 1), uncached view */
#define LN 2048

#define NS 4096              /* samples per phase */
static u16 samp[4][NS];
static u8 samp_y[NS];
static int nsamp;

/* on by its own setting, or by the Picture Mode entry "Raw Mono" (patch.py
 * picture-modes stores 0x18 in property 0x2A5 for it) */
#define PM_RAW_MONO 0x18
static int active(void)
{
	return settings[0].value || (api->picture_extra && api->picture_extra() == PM_RAW_MONO);
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* mean output Y of the samples for exposure scale k (Q8) */
static int mean_out(const u32 *gain, int black, int shift, int white, u32 k, const u8 *g)
{
	u32 sum = 0;
	for (int i = 0; i < nsamp; i++) {
		u32 acc = 0;
		for (int p = 0; p < 4; p++) {
			int v = (samp[p][i] >> shift) - black;
			if (v < 0) v = 0;
			u32 l = (u32)v * gain[p] >> 8;            /* gain Q8 */
			l = l * k >> 8;
			u32 idx = l * 4095 / white;
			acc += g[idx > 4095 ? 4095 : idx];
		}
		sum += acc / 4;
	}
	return nsamp ? sum / nsamp : 0;
}

/* rows BAND * part .. of the full-size picture: every row is whole 32-byte
 * lines of its own, so bands share nothing they write */
#define BAND 16
static const struct em_ycc *band_img;      /* on_raw's, for the length of the call */
static const struct em_raw *band_raw;

static void band(void *arg, u32 part)
{
	(void)arg;
	const struct em_ycc *img = band_img;
	const struct em_raw *raw = band_raw;
	const u8 *lut = EM_CACHED(lut_mem);
	u32 width = img->width, pitch = img->pitch, rpitch = raw->pitch, x0 = raw->x0;
	u32 y1 = part * BAND + BAND < img->height ? part * BAND + BAND : img->height;
	u8 *data = img->data;
	const u8 *rdata = (const u8 *)raw->data;
	for (u32 y = part * BAND; y < y1; y++) {
		u32 ry = raw->y0 + y;
		const u8 *l0 = lut + ((ry & 1) << 1) * LN, *l1 = l0 + LN;
		const u8 *t = rdata + ry * rpitch + x0 / 10 * 16 + x0 % 10 / 2 * 3;
		int k = x0 % 10 / 2;
		u32 *out = (u32 *)(data + y * pitch), *end = out + width / 2;
		while (out < end) {
			u32 b1 = t[1];
			u32 v0 = (t[0] | (b1 & 15) << 8) >> 1, v1 = (b1 >> 4 | (u32)t[2] << 4) >> 1;
			*out++ = l0[v0] | 0x80 << 8 | (u32)l1[v1] << 16 | 0x80u << 24;
			t += 3;
			if (++k == 5) { k = 0; t++; }
		}
	}
}

static void on_raw(const struct em_ycc *img, const struct em_raw *raw)
{
	if (!active() || !img->width || !img->height) return;
	const u8 *g = srgb;
	u8 *lut = EM_CACHED(lut_mem);

	/* raw photosite for picture pixel x: x0 + x * area_w / width */
	u32 sx = ((u32)raw->area_w << 16) / img->width, sy = ((u32)raw->area_h << 16) / img->height;
#define RAW(rx, ry) em_raw_at(raw, (rx), (ry))

	/* sample 2x2 quads on a grid, with the camera's Y at the same spot */
	nsamp = 0;
	int stepx = img->width / 64 + 1, stepy = img->height / 64 + 1;
	u32 vmax = 0;
	for (u32 y = stepy / 2; y < img->height && nsamp < NS; y += stepy)
		for (u32 x = stepx / 2; x < img->width && nsamp < NS; x += stepx) {
			u32 rx = (raw->x0 + (x * sx >> 16)) & ~1u, ry = (raw->y0 + (y * sy >> 16)) & ~1u;
			if (rx + 1 >= raw->width || ry + 1 >= raw->height) continue;
			for (int p = 0; p < 4; p++) {
				u16 v = RAW(rx + (p & 1), ry + (p >> 1));
				samp[p][nsamp] = v;
				if (v > vmax) vmax = v;
			}
			samp_y[nsamp] = img->data[y * img->pitch + 2 * x];
			nsamp++;
		}
	if (!nsamp) return;
	/* data wider than the stated depth is left aligned */
	int shift = vmax >> raw->bits ? 16 - raw->bits : 0;
	if (raw->bits > 12) shift += raw->bits - 12;      /* work at 12 bits */
	int top = (1 << (raw->bits > 12 ? 12 : raw->bits)) - 1;

	/* black: the darkest samples, capped at a typical sensor offset */
	int black = top;
	for (int i = 0; i < nsamp; i++)
		for (int p = 0; p < 4; p++) {
			int v = samp[p][i] >> shift;
			if (v < black) black = v;
		}
	int cap = 256 >> (12 - (raw->bits > 12 ? 12 : raw->bits));
	if (black > cap) black = cap;
	int white = top - black;

	/* gray world: scale each phase's mean to the brightest phase's mean,
	 * over samples below clipping */
	u32 sum[4] = { 0 }, cnt = 0, best = 1;
	for (int i = 0; i < nsamp; i++) {
		int clip = 0;
		for (int p = 0; p < 4; p++) if ((samp[p][i] >> shift) >= top - 16) clip = 1;
		if (clip) continue;
		for (int p = 0; p < 4; p++) sum[p] += (samp[p][i] >> shift) - black > 0 ? (samp[p][i] >> shift) - black : 0;
		cnt++;
	}
	for (int p = 0; p < 4; p++) if (sum[p] > best) best = sum[p];
	u32 gain[4];
	for (int p = 0; p < 4; p++) {
		gain[p] = sum[p] ? (u32)(((unsigned long long)best << 8) / sum[p]) : 256;
		if (gain[p] > 16 * 256) gain[p] = 16 * 256;
	}

	/* exposure: match the camera's mean Y */
	u32 target = 0;
	for (int i = 0; i < nsamp; i++) target += samp_y[i];
	target /= nsamp;
	u32 lo = 16, hi = 256 * 64;
	for (int it = 0; it < 18 && lo < hi; it++) {
		u32 mid = (lo + hi) / 2;
		if ((u32)mean_out(gain, black, shift, white, mid, g) < target) lo = mid + 1;
		else hi = mid;
	}
	u32 k = lo;

	/* per-phase table: raw value (12-bit, halved) -> Y, with the tone
	 * curve; 2 KiB per phase so a row's two phases stay in the data cache */
	int kt = tone_k[settings[1].value];
	for (int p = 0; p < 4; p++)
		for (int v = 0; v < LN; v++) {
			int l = 2 * v + 1 - black;
			if (l < 0) l = 0;
			u32 idx = ((u32)l * gain[p] >> 8) * k >> 8;
			idx = idx * 4095 / white;
			int y = g[idx > 4095 ? 4095 : idx], dy = y - 128, ady = dy < 0 ? -dy : dy;
			lut[p * LN + v] = clamp(y + ((kt * dy * (128 - ady)) >> 11), 0, 255);
		}

	/* full-size picture from packed 12-bit data: one triplet is one output
	 * pixel pair, read in order; bands of rows on all three cores */
	if (raw->packing && !shift && raw->area_w == img->width && raw->area_h == img->height
	    && !(raw->x0 & 1) && raw->x0 + img->width <= raw->width && raw->y0 + img->height <= raw->height) {
		band_img = img;
		band_raw = raw;
		u32 n = (img->height + BAND - 1) / BAND;
		if (api->version >= 4 && api->parallel) api->parallel(band, 0, n);
		else for (u32 i = 0; i < n; i++) band(0, i);
		return;
	}

	for (u32 y = 0; y < img->height; y++) {
		u32 ry = raw->y0 + (y * sy >> 16);
		if (ry >= raw->height) ry = raw->height - 1;
		const u8 *l0 = lut + ((ry & 1) << 1) * LN;
		u32 *out = (u32 *)(img->data + y * img->pitch);
		for (u32 x = 0; x < img->width; x += 2) {
			u32 ra = raw->x0 + (x * sx >> 16), rbx = raw->x0 + ((x + 1) * sx >> 16);
			if (rbx >= raw->width) rbx = raw->width - 1;
			if (ra >= raw->width) ra = raw->width - 1;
			u32 y0 = l0[(ra & 1) * LN + ((RAW(ra, ry) >> shift & 4095) >> 1)];
			u32 y1 = l0[(rbx & 1) * LN + ((RAW(rbx, ry) >> shift & 4095) >> 1)];
			*out++ = y0 | 0x80 << 8 | y1 << 16 | 0x80u << 24;
		}
	}
#undef RAW
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	lut_mem = a->alloc(4 * LN);
	if (!lut_mem) return 1;
	self->name = "RAWMONO";
	if (a->version >= 6) {
		self->title = "Raw monochrome";
		self->desc = "Rebuilds the picture from the raw photosites, one per pixel and no demosaic, as a sensor without a colour filter would.";
		self->icon = EM_ICON_MONO;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_raw = on_raw;
	self->active = active;
	return 0;
}
