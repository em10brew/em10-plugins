/* Host build of a plugin for plugins/test/selftest.py: runs em_main, then
 * on_raw and on_ycc on a YCbCr file (and a raw frame), with the settings
 * given as values on the command line.
 *   ref IN.yuv W H OUT.yuv RAW|- RW RH X0 Y0 VALUE...  */
#include <stdio.h>
#include <stdlib.h>
#include "../sdk/em10.h"

static void *alloc32(u32 n) { return calloc(1, n); }
static void logmsg(const char *m) { fprintf(stderr, "%s\n", m); }
/* EM10_EXTRA: what the loader would report for property 0x2A5 (the Picture
 * Mode entries patch.py picture-modes adds) */
static u32 picture_extra(void) { const char *e = getenv("EM10_EXTRA"); return e ? strtoul(e, 0, 0) : 0; }
static void parallel(void (*fn)(void *arg, u32 part), void *arg, u32 nparts)
{
	for (u32 i = 0; i < nparts; i++) fn(arg, i);
}
static const struct em_api api = { EM_API_VERSION, 0, 0, 0, 0, logmsg, alloc32, picture_extra, parallel };

static void *slurp(const char *p, size_t n)
{
	void *b = malloc(n);
	FILE *f = fopen(p, "rb");
	if (!f || fread(b, 1, n, f) != n) { perror(p); exit(1); }
	fclose(f);
	return b;
}

int main(int argc, char **argv)
{
	struct em_plugin p = { 0 };
	if (argc < 10 || em_main(&api, &p)) return 1;
	int w = atoi(argv[2]), h = atoi(argv[3]);
	u8 *img = slurp(argv[1], (size_t)w * h * 2);
	for (u32 i = 0; i < p.nsettings && 10 + (int)i < argc; i++) p.settings[i].value = atoi(argv[10 + i]);
	for (u32 i = 0; p.on_setting && i < p.nsettings; i++) p.on_setting(i);
	struct em_ycc y = { img, (u32)w * 2, (u16)w, (u16)h };
	struct em_raw r = { 0 };
	if (argv[5][0] != '-') {
		r.width = atoi(argv[6]); r.height = atoi(argv[7]);
		r.packing = 1;      /* the camera's 12-bit format, as selftest.py packs it */
		r.pitch = (r.width + 9) / 10 * 16; r.bits = 12;
		r.data = slurp(argv[5], (size_t)r.pitch * r.height);
		r.x0 = atoi(argv[8]); r.y0 = atoi(argv[9]);
		r.area_w = w; r.area_h = h;
	}
	if (r.data && p.on_raw) p.on_raw(&y, &r);
	if (p.on_ycc) p.on_ycc(&y);
	FILE *f = fopen(argv[4], "wb");
	fwrite(img, 1, (size_t)w * h * 2, f);
	fclose(f);
	return 0;
}
