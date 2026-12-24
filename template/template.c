/* A plugin: brightens or darkens each picture. sdk/em10.h has the rest of
 * what a plugin can do. */
#include "../sdk/em10.h"

static const char *const onoff[] = { "Off", "On" };
static const struct em_range amount = { -50, 50, 5, 0 };

/* The rows on the Homebrew page. The loader restores and saves the values;
 * the first row should be the one that turns the plugin on. */
static struct em_setting settings[] = {
	{ "Brighten", onoff, 2, 0 },
	{ "Amount", EM_RANGE(&amount), 12 },            /* step 12 of the range: 10 */
};

static u8 curve[256];

/* a setting changed, or was restored: work out what the pictures need */
static void on_setting(u32 row)
{
	(void)row;
	int add = em_number(&settings[1]);
	for (int i = 0; i < 256; i++) {
		int v = i + add;
		curve[i] = v < 0 ? 0 : v > 255 ? 255 : v;
	}
}

/* Once per picture, before the camera makes the JPEG: rows of Y Cb Y Cr
 * bytes. A full picture is 32 MB, so take whole words and do little to each. */
static void on_ycc(const struct em_ycc *img)
{
	if (!settings[0].value) return;
	for (u32 y = 0; y < img->height; y++) {
		u32 *p = (u32 *)(img->data + y * img->pitch);
		for (u32 x = 0; x < img->width; x += 2, p++) {
			u32 v = *p;
			*p = (v & 0xff00ff00) | curve[v & 255] | (u32)curve[v >> 16 & 255] << 16;
		}
	}
}

/* Runs once at start. Return 0, or anything else to not be loaded. */
__attribute__((section(".text.em_main")))
int em_main(const struct em_api *api, struct em_plugin *self)
{
	(void)api;
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->on_ycc = on_ycc;
	self->on_setting = on_setting;
	return 0;
}
