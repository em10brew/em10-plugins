/* Host build of a plugin's on_hw for plugins/test/hwtest.py.
 *   hwref IN OUT EXTRA VALUE...    IN: 80 register words, then the 34 curve words */
#include <stdio.h>
#include <stdlib.h>
#include "../sdk/em10.h"

static u32 extra;
static u32 picture_extra(void) { return extra; }
static const struct em_api api = { .version = EM_API_VERSION, .picture_extra = picture_extra };

int main(int argc, char **argv)
{
	struct em_plugin p = { 0 };
	u32 w[80 + 34];
	FILE *f = argc > 3 ? fopen(argv[1], "rb") : 0;
	if (!f || fread(w, 4, 114, f) != 114 || em_main(&api, &p) || !p.on_hw) return 1;
	fclose(f);
	extra = strtoul(argv[3], 0, 0);
	for (u32 i = 0; i < p.nsettings && 4 + (int)i < argc; i++) p.settings[i].value = atoi(argv[4 + i]);
	p.on_hw(w, w + 80, 0);
	f = fopen(argv[2], "wb");
	fwrite(w, 4, 80, f);
	fclose(f);
	return 0;
}
