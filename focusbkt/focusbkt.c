/* Focus bracketing: after each picture the lens moves its focus on by a
 * fixed number of motor pulses, so a run of pictures steps through the
 * subject for stacking on a computer (the E-M10 has no bracketing or
 * stacking of its own). The pictures are taken by whatever takes them: the
 * shutter button, a cable release, or Time Lapse (interval shooting), which
 * makes the whole series hands-off.
 *
 * Set the lens to MF: with AF the body refocuses before the next picture.
 * FcsBkt picks the direction by the sign of the pulses; which sign is nearer
 * depends on the lens, as does how far one pulse goes. With Shots set, the
 * lens goes back to where it started after that many pictures and the next
 * series begins; the loader sends at most 32767 pulses in one move, so a
 * longer way back falls short. Changing a setting starts a new series. */
#include "../sdk/em10.h"

static const struct em_api *api;

static const char *const dirs[] = { "Off", "Plus", "Minus" };
static const char *const steps[] = { "5", "10", "20", "50", "100", "200", "500" };
static const s16 step_pulses[] = { 5, 10, 20, 50, 100, 200, 500 };
static const char *const shots[] = { "All", "5", "10", "15", "20", "30", "50", "99" };
static const u8 shot_count[] = { 0, 5, 10, 15, 20, 30, 50, 99 };

static struct em_setting settings[] = {
	{ "FcsBkt", dirs, 3, 0 },
	{ "Step", steps, 7, 2 },
	{ "Shots", shots, 8, 0 },
};

static u32 taken, seen = ~0u;

static void on_shot(u32 n)
{
	(void)n;
	u32 dir = settings[0].value, key = dir | settings[1].value << 8 | settings[2].value << 16;
	if (key != seen) {
		seen = key;
		taken = 0;
	}
	if (!dir) return;
	int step = step_pulses[settings[1].value];
	u32 series = shot_count[settings[2].value];
	if (dir == 2) step = -step;
	taken++;
	if (series && taken >= series) {
		api->focus_step(-step * (int)(series - 1));
		taken = 0;
	} else {
		api->focus_step(step);
	}
}

/* nothing to do to the picture itself */
static int active(void)
{
	return 0;
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	if (a->version < 5) return 5;
	api = a;
	self->name = "FOCUSBKT";
	if (a->version >= 6) {
		self->title = "Focus bracket";
		self->desc = "Moves the focus on by Step after every picture, for stacking. Lens in MF; Time Lapse makes it hands-off.";
		self->icon = EM_ICON_FOCUS;
	}
	self->settings = settings;
	self->nsettings = sizeof settings / sizeof *settings;
	self->active = active;
	self->on_shot = on_shot;
	return 0;
}
