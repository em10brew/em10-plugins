// Keystone: straightens a building we had to tilt the camera up at. The narrow
// edge gets stretched back out, with the squash that perspective puts along the
// other axis undone too, so windows keep their shape. It costs the corners.
//
// A picture is 32 MB and our memory is 640 KB, so everything happens in place.
// That works because we only ever enlarge: each output pixel comes from one
// closer to a fixed point, so going from the edges in towards that point never
// reads something we already wrote. Only the two sides of that point need each
// other, so what's right after it gets worked out first and stored last.
#include "../sdk/em10.h"

#define MAXW 4608
#define MAXH 3456
#define BAND 16         // rows per part
#define STRIP 32        // words (pixel pairs) per part, 128 bytes
#define MAXPART (MAXH / BAND > MAXW / 2 / STRIP ? MAXH / BAND : MAXW / 2 / STRIP)
#define SEG 16          // pairs that share one step along a row

static const char *const onoff[] = { "Off", "On" };
// how much narrower the far edge is, + is the top or the right side
static const struct em_range lean = { -30, 30, 2, "%" };

static struct em_setting settings[] = {
	{ "Keystone", onoff, 2, 0 },
	{ "Vertical", EM_RANGE(&lean), 20 },    // step 20 is 10%
	{ "Horizontal", EM_RANGE(&lean), 15 },  // 0%
};

static const struct em_api *api;
static u16 *scale_mem;  // MAXW: how big a source step is at each row or column, Q16

// what the parts need, set before each parallel call. Each part takes a copy:
// ours is uncached (every core has to see it) and a read of that costs over 1 us
struct job {
	u8 *data;
	u32 pitch, width, height;
	u32 n, fixed;           // length of the axis we fix, and its fixed point
	u32 base;               // Q16
	int amount, across;
};
static struct job job;
static volatile u8 begun[MAXPART];

// a part has to be safe to run twice, and warping twice isn't
static int first(u32 part)
{
	if (begun[part]) return 0;
	begun[part] = 1;
	return 1;
}

// Only the brightness gets blended. Color comes from the closest pixel, it's
// half as sharp in 4:2:2 anyway and every multiply costs us 270 ns
#define LUMA 0x00ff00ffu
#define COLOR 0xff00ff00u

// both Y of a pair at once, f is 0..255
static inline u32 blend(u32 v, u32 w, u32 f)
{
	v &= LUMA;
	w &= LUMA;
	return ((v << 8) + (w - v) * f + 0x00800080) >> 8 & LUMA;
}

// where row or column i of the corrected picture is in the source, Q16
static u32 along(const struct job *j, const u16 *scale, u32 i)
{
	u32 s = j->amount > 0 ? j->n - 1 - i : i;       // from the edge that stays
	u32 d = s * scale[i] + j->base;
	return j->amount > 0 ? ((j->n - 1) << 16) - d : d;
}

static void prepare(struct job *j, u16 *scale)
{
	u32 n = j->n, cut = j->amount < 0 ? -j->amount : j->amount, keep = 100 - cut, len = (n - 1) * keep;
	for (u32 i = 0; i < n; i++) {
		u32 s = j->amount > 0 ? n - 1 - i : i;
		u32 v = ((unsigned long long)len << 16) / (len + cut * s);
		scale[i] = v > 65535 ? 65535 : v;
	}
	// what we lose along the axis comes off both ends
	j->base = (((n - 1) << 16) / 100 * cut) >> 1;
	for (j->fixed = 0; j->fixed < n && along(j, scale, j->fixed) >= j->fixed << 16; j->fixed++) ;
}

static inline u32 pair(const u32 *row, u32 pos, u32 step)
{
	const u8 *b = (const u8 *)row, *l = b + (pos >> 16) * 2;
	u32 y0 = ((l[0] << 8) + (l[2] - l[0]) * (int)(pos >> 8 & 255) + 128) >> 8;
	u32 next = pos + step;
	l = b + (next >> 16) * 2;
	u32 y1 = ((l[0] << 8) + (l[2] - l[0]) * (int)(next >> 8 & 255) + 128) >> 8;
	return y0 | y1 << 16 | (row[(pos + next + 65536) >> 18] & COLOR);
}

// pairs p0..p1 of a row, pos is where p0 comes from
static void outward(u32 *row, u32 p0, u32 p1, u32 pos, u32 step)
{
	for (; p0 < p1; p0++, pos += 2 * step) row[p0] = pair(row, pos, step);
}

static void inward(u32 *row, u32 p0, u32 p1, u32 pos, u32 step)
{
	pos += 2 * step * (p1 - p0);
	while (p1 > p0) {
		pos -= 2 * step;
		p1--;
		row[p1] = pair(row, pos, step);
	}
}

static void rows(void *arg, u32 part)
{
	(void)arg;
	if (!first(part)) return;
	const struct job j = job;
	const u16 *scale = EM_CACHED(scale_mem);
	u32 w = j.width, pairs = w / 2, end = (part + 1) * BAND < j.height ? (part + 1) * BAND : j.height;
	for (u32 y = part * BAND; y < end; y++) {
		u32 *row = (u32 *)(j.data + y * j.pitch);
		if (!j.across) {
			u32 step = scale[y], pos = (w - 1) * (65536 - step) / 2, turn = (pairs + 1) / 2;
			u32 middle = pair(row, pos + 2 * step * turn, step);
			outward(row, 0, turn, pos, step);
			inward(row, turn + 1, pairs, pos + 2 * step * (turn + 1), step);
			row[turn] = middle;
			continue;
		}
		// the step changes slowly along the row, so one per SEG pairs is plenty
		u32 turn = j.fixed / 2, at = along(&j, scale, 2 * turn);
		u32 middle = pair(row, at, along(&j, scale, 2 * turn + 1) - at);
		for (u32 p = 0; p < turn; p += SEG) {
			u32 e = p + SEG < turn ? p + SEG : turn, pos = along(&j, scale, 2 * p);
			outward(row, p, e, pos, (along(&j, scale, 2 * e - 1) - pos) / (2 * (e - p) - 1));
		}
		for (u32 e = pairs; e > turn + 1; ) {
			u32 p = e - turn - 1 > SEG ? e - SEG : turn + 1, pos = along(&j, scale, 2 * p);
			inward(row, p, e, pos, (along(&j, scale, 2 * e - 1) - pos) / (2 * (e - p) - 1));
			e = p;
		}
		row[turn] = middle;
	}
}

// one row of a strip whose pairs all come from the same place
static void level(u32 *out, const u8 *col, u32 pitch, u32 n, u32 pos)
{
	const u32 *a = (const u32 *)(col + (pos >> 16) * pitch), *b = (const u32 *)((const u8 *)a + pitch);
	u32 f = pos >> 8 & 255;
	// from the closer row, and it's the same one all the way
	if (f >= 128) {
		const u32 *t = a;
		a = b;
		b = t;
		f = 256 - f;
	}
	while (n--) {
		u32 v = *a++;
		*out++ = blend(v, *b++, f) | (v & COLOR);
	}
}

// and one where they don't, they drift apart as we go down
static void slanted(u32 *out, const u32 *col, u32 pitch, u32 n, const u32 *pos)
{
	while (n--) {
		const u32 *a = (const u32 *)((const u8 *)col++ + (*pos >> 16) * pitch);
		u32 f = *pos++ >> 8 & 255, v = *a, w = *(const u32 *)((const u8 *)a + pitch);
		*out++ = blend(v, w, f) | ((f < 128 ? v : w) & COLOR);
	}
}

static void columns(void *arg, u32 part)
{
	(void)arg;
	if (!first(part)) return;
	const struct job j = job;
	const u16 *scale = EM_CACHED(scale_mem);
	u32 h = j.height, pitch = j.pitch, x = part * STRIP;
	u32 n = j.width / 2 - x < STRIP ? j.width / 2 - x : STRIP;
	if (!n) return;
	u8 *col = j.data + 4 * x;
	u32 middle[STRIP], *mid;
	if (!j.across) {
		level(middle, col, pitch, n, along(&j, scale, j.fixed));
		for (u32 y = 0; y < j.fixed; y++) level((u32 *)(col + y * pitch), col, pitch, n, along(&j, scale, y));
		for (u32 y = h; --y > j.fixed; ) level((u32 *)(col + y * pitch), col, pitch, n, along(&j, scale, y));
		mid = (u32 *)(col + j.fixed * pitch);
		for (u32 i = 0; i < n; i++) mid[i] = middle[i];
		return;
	}
	u32 pos[STRIP], half = (h + 1) / 2;
	scale += 2 * x;
	for (u32 i = 0; i < n; i++) pos[i] = (h - 1) * (65536 - scale[2 * i]) / 2 + half * scale[2 * i];
	slanted(middle, (u32 *)col, pitch, n, pos);
	for (u32 i = 0; i < n; i++) pos[i] -= half * scale[2 * i];
	for (u32 y = 0; y < half; y++) {
		slanted((u32 *)(col + y * pitch), (u32 *)col, pitch, n, pos);
		for (u32 i = 0; i < n; i++) pos[i] += scale[2 * i];
	}
	for (u32 i = 0; i < n; i++) pos[i] = ((h - 1) << 16) - (h - 1) * (65536 - scale[2 * i]) / 2;
	for (u32 y = h; --y > half; ) {
		slanted((u32 *)(col + y * pitch), (u32 *)col, pitch, n, pos);
		for (u32 i = 0; i < n; i++) pos[i] -= scale[2 * i];
	}
	mid = (u32 *)(col + half * pitch);
	for (u32 i = 0; i < n; i++) mid[i] = middle[i];
}

static void run(void (*fn)(void *, u32), u32 parts)
{
	for (u32 i = 0; i < parts; i++) begun[i] = 0;
	// parts on different cores can't share a 32 byte cache line
	if (((unsigned long)job.data | job.pitch) & 31) for (u32 i = 0; i < parts; i++) fn(0, i);
	else api->parallel(fn, 0, parts);
}

static int active(void)
{
	return settings[0].value && (em_number(&settings[1]) || em_number(&settings[2]));
}

static void on_ycc(const struct em_ycc *img)
{
	if (!active()) return;
	if (img->width > MAXW || img->height > MAXH || img->width < 320 || img->height < 240) {
		api->log("KEYSTONE: picture size not supported, skipped");
		return;
	}
	u32 bands = (img->height + BAND - 1) / BAND, strips = (img->width / 2 + STRIP - 1) / STRIP;
	job.data = img->data;
	job.pitch = img->pitch;
	job.width = img->width;
	job.height = img->height;
	for (int across = 0; across < 2; across++) {
		job.across = across;
		job.amount = em_number(&settings[1 + across]);
		if (!job.amount) continue;
		job.n = across ? img->width : img->height;
		prepare(&job, EM_CACHED(scale_mem));
		// the scale goes by the finished picture's rows (or columns), so the
		// pass that moves things along that axis is the first one
		if (across) {
			run(rows, bands);
			run(columns, strips);
		} else {
			run(columns, strips);
			run(rows, bands);
		}
	}
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	scale_mem = a->alloc(MAXW * sizeof *scale_mem);
	if (!scale_mem) return 1;
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_ycc = on_ycc;
	self->active = active;
	return 0;
}
