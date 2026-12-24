/* System dump: writes what cannot be read out of the update BIN to
 * C:\PLUGINS\ for tools/sysdump.py. Pick a stage under Setup > Homebrew
 * (SysDump) and take one picture; each stage runs once per power-on, in the
 * rec task, while that picture is made. Switch the camera off before taking
 * the card out: the directory is only written then.
 *
 *   Info  SD_INFO.TXT  core speed, where each core's kernel block is
 *         SD_RAM.BIN   RAM the boot loader and the kernel left behind, the
 *                      parameter tables and the two parameter banks
 *   Boot  SD_BOOT.BIN  flash 0x40000000-0x40300000: the boot loader and the
 *                      banks, which the update BIN does not carry
 *   Regs  SD_REGS.BIN  register blocks of the SoC, read once
 *   Fact  SD_Fnn.BIN   flash after the three firmware blocks, FACT_US of
 *                      reading per picture, until it ends
 *   Rom   SD_ROM.BIN   64 KiB read by the CPU at 0x40000000, its reset vector
 *
 * Info only reads RAM. Boot and Fact read flash through the firmware's own
 * READ, which takes the flash semaphore. Regs and Rom read addresses nobody
 * has read on a camera, so one of them may hang it: C:\PLUGINS\SYSDUMP.TXT
 * names the block in hand before each read, and the next run skips a block
 * that never finished. The file is rewritten at its own size, which reaches
 * the card at once; a new file would be lost with the hang. */
#include "../sdk/em10.h"

static const char *const stages[] = { "Off", "Info", "Boot", "Regs", "Fact", "Rom" };
static struct em_setting settings[] = { { "SysDump", stages, 6, 0 } };

static const struct em_api *api;
#define BUF 0x10000u
static u8 *buf;                       /* arena, uncached: READ's and the card's target */
static u8 ran[6];

#define FLASH_AREA0 0x40000000u       /* READ volume 0: 3 MiB below the STL volume */
#define FLASH_FW_END 0x44600000u      /* end of block 02 */
#define FLASH_END 0x50000000u         /* 2 Gbit */
#define FACT_US 15000000u
#define FACT_MISS 16                  /* MiB of read errors in a row that end it */

/* READ(nVol d0, rom a0, dst a1, size d1; flg (4,sp), scts (8,sp)) at
 * 0x7D992410 has no prologue of its own: its callers enter it with
 * `call READ,[d2,d3,a2,a3],40`, which a plugin cannot assemble (the
 * displacement would need a relocation the loader does not have). This does
 * what that call does: return address at (sp) and in mdr, sp down by 40;
 * READ's `ret` takes the frame down and loads d2-a3 from it, so they are
 * kept here. */
u32 fw_read(u32 rom, void *dst, u32 size);
void sd_sled8(u32 n);
void sd_sled72(u32 n);
asm(
"	.text\n"
"	.global _fw_read\n"
"_fw_read:\n"
"	movm [d2,d3,a2,a3],(sp)\n"
"	add -12,sp\n"
"	mov d0,a0\n"
"	mov d1,a1\n"
"	mov (40,sp),d1\n"
"	clr d0\n"
"	mov d0,(4,sp)\n"
"	mov 1,d2\n"
"	mov d2,(8,sp)\n"
"	mov 1f,d2\n"
"	mov d2,(sp)\n"
"	mov d2,mdr\n"
"	mov 0x7d992410,a2\n"
"	add -40,sp\n"
"	jmp (a2)\n"
"1:	add 12,sp\n"
"	movm (sp),[d2,d3,a2,a3]\n"
"	rets\n"
/* n passes of 8 or 72 one-byte nops and the same loop end: the difference
 * between the two is 64 n nops and nothing else */
"	.global _sd_sled8\n"
"_sd_sled8:\n"
"1:	.rept 8\n"
"	nop\n"
"	.endr\n"
"	add -1,d0\n"
"	bne 1b\n"
"	rets\n"
"	.global _sd_sled72\n"
"_sd_sled72:\n"
"1:	.rept 72\n"
"	nop\n"
"	.endr\n"
"	add -1,d0\n"
"	bne 1b\n"
"	rets\n"
);

static u32 now_us(void)
{
	return *(volatile u32 *)0x98900074;
}

/* timer channel 9, 1 MHz, counts down and wraps at 2^30 */
static u32 since(u32 t0)
{
	return (t0 - now_us()) & 0x3fffffff;
}

/* ---- report text ---- */

static char rep[4096];
static u32 replen;

static void put(const char *s)
{
	while (*s && replen < sizeof rep) rep[replen++] = *s++;
}

static void put_hex(u32 v, int digits)
{
	char b[9];
	for (int i = digits - 1; i >= 0; i--, v >>= 4) b[i] = "0123456789abcdef"[v & 15];
	b[digits] = 0;
	put(b);
}

static void put_dec(u32 v)
{
	char b[12];
	int i = 11;
	b[i] = 0;
	do b[--i] = '0' + v % 10; while ((v /= 10) && i);
	put(b + i);
}

static void kv_hex(const char *k, u32 v)
{
	put(k);
	put(" ");
	put_hex(v, 8);
	put("\r\n");
}

static void kv_dec(const char *k, u32 v)
{
	put(k);
	put(" ");
	put_dec(v);
	put("\r\n");
}

static void rep_write(const char *path)
{
	em_file *f = api->fopen(path, "wb");
	if (f) {
		api->fwrite(rep, 1, replen, f);
		api->fclose(f);
	}
	replen = 0;
}

/* ---- SYSDUMP.TXT: "B=ff S=00000000 F=44600000 N=00\r\n" ----
 * B the block in hand (ff none), S blocks to skip, F and N where and into
 * which file Fact goes on. */
#define STATE_PATH "C:\\PLUGINS\\SYSDUMP.TXT"
#define STATE_LEN 33
static struct { u32 busy, skip, fnext, fidx; } st = { 0xff, 0, FLASH_FW_END, 0 };

static int hex_at(const char *s, int digits, u32 *out)
{
	u32 v = 0;
	for (int i = 0; i < digits; i++) {
		char c = s[i];
		u32 d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
		if (d > 15) return 0;
		v = v << 4 | d;
	}
	*out = v;
	return 1;
}

static void state_write(void)
{
	u32 keep = replen;
	char *s = rep + replen;
	put("B=");
	put_hex(st.busy, 2);
	put(" S=");
	put_hex(st.skip, 8);
	put(" F=");
	put_hex(st.fnext, 8);
	put(" N=");
	put_hex(st.fidx, 2);
	put("\r\n");
	em_file *f = api->fopen(STATE_PATH, "wb");
	if (f) {
		api->fwrite(s, 1, STATE_LEN, f);
		api->fclose(f);
	}
	replen = keep;
}

/* a block left in hand is one that hung the camera: skip it from now on */
static void state_read(void)
{
	char s[STATE_LEN + 1];
	em_file *f = api->fopen(STATE_PATH, "r");
	if (f) {
		int n = api->fread(s, 1, STATE_LEN, f);
		api->fclose(f);
		u32 b, k, a, i;
		if (n == STATE_LEN && s[0] == 'B' && s[5] == 'S' && s[16] == 'F' && s[27] == 'N'
		    && hex_at(s + 2, 2, &b) && hex_at(s + 7, 8, &k) && hex_at(s + 18, 8, &a) && hex_at(s + 29, 2, &i)) {
			st.busy = b;
			st.skip = k;
			st.fnext = a;
			st.fidx = i;
		}
	}
	if (st.busy < 32) {
		put("block ");
		put_dec(st.busy);
		put(" did not finish last time: skipped from now on (S in SYSDUMP.TXT)\r\n");
		st.skip |= 1u << st.busy;
		st.busy = 0xff;
		state_write();
	}
}

/* 1 when block k may run; it is then in hand until state_done */
static int state_begin(u32 k)
{
	if (st.skip >> k & 1) return 0;
	st.busy = k;
	state_write();
	return 1;
}

static void state_done(void)
{
	st.busy = 0xff;
	state_write();
}

/* ---- records: 'SDMP', address, length, status (0 read, 1 skipped, else
 * READ's error), then the bytes of a block that was read ---- */

static int rec_head(em_file *f, u32 addr, u32 len, u32 status)
{
	static u32 h[4];
	h[0] = 0x504d4453;
	h[1] = addr;
	h[2] = len;
	h[3] = status;
	return api->fwrite(h, 1, 16, f) == 16;
}

/* memory by words, through the card's buffer */
static int rec_mem(em_file *f, u32 addr, u32 len)
{
	if (!rec_head(f, addr, len, 0)) return 0;
	while (len) {
		u32 n = len < BUF ? len : BUF;
		const volatile u32 *s = (const volatile u32 *)addr;
		u32 *d = (u32 *)buf;
		for (u32 i = 0; i < (n + 3) / 4; i++) d[i] = s[i];
		if ((u32)api->fwrite(buf, 1, n, f) != n) return 0;
		addr += n;
		len -= n;
	}
	return 1;
}

/* ---- Info ---- */

static u32 best(void (*sled)(u32), u32 n)
{
	u32 m = ~0u;
	for (int i = 0; i < 5; i++) {
		u32 t = now_us();
		sled(n);
		t = since(t);
		if (t < m) m = t;
	}
	return m;
}

static void stage_info(void)
{
	static const u32 ram[][2] = {
		{ 0x8ff00000, 0x400 },        /* per-CPU scratch, kernel block pointers */
		{ 0x60000000, 0x2000 },       /* the boot loader's hand-off block, early data */
		{ 0x47000000, 0x2000 },       /* on-chip RAM */
		{ 0xa0a42c00, 0x7e0 },        /* READ log: what boot read from flash */
		{ 0xa0a43548, 0x10008 },      /* parameter tables (prm) */
		{ 0xbffca000, 0x36000 },      /* the parameter and mode banks in RAM */
	};
	put("sysdump info\r\n");
	kv_dec("cpu", *(volatile u32 *)0x8050);
	kv_hex("cache_ctl_8070", *(volatile u32 *)0x8070);
	kv_hex("rtos_state_8ff00078", *(volatile u32 *)0x8ff00078);
	kv_hex("timer_prescale_compare", *(volatile u32 *)0x98900028);

	for (u32 c = 0; c < 3; c++) {
		put("kernel_block_cpu");
		put_dec(c);
		put(" ");
		put_hex(*(volatile u32 *)(0x8ff00004 + 4 * c), 8);
		put("\r\n");
	}

	const u32 n = 1u << 20;
	u32 a = best(sd_sled8, n), b = best(sd_sled72, n);
	kv_dec("sled8_us", a);
	kv_dec("sled72_us", b);
	kv_dec("passes", n);
	if (b > a) {
		/* 64 n nops in b - a us, to two places */
		u32 d = b - a, frac = 64 * n % d * 100 / d;
		put("nops_per_us ");
		put_dec(64 * n / d);
		put(".");
		put_dec(frac / 10);
		put_dec(frac % 10);
		put("\r\n");
	}

	em_file *f = api->fopen("C:\\PLUGINS\\SD_RAM.BIN", "wb");
	int ok = f != 0;
	for (u32 i = 0; ok && i < sizeof ram / sizeof ram[0]; i++) ok = rec_mem(f, ram[i][0], ram[i][1]);
	for (u32 c = 0; ok && c < 3; c++) {
		u32 blk = *(volatile u32 *)(0x8ff00004 + 4 * c);
		if (blk >= 0x60000000 && blk < 0x80000000) ok = rec_mem(f, blk, 0x400);
	}
	if (f) api->fclose(f);
	put(ok ? "SD_RAM.BIN written\r\n" : "SD_RAM.BIN: write failed\r\n");
	rep_write("C:\\PLUGINS\\SD_INFO.TXT");
	api->log(ok ? "sysdump: info done" : "sysdump: info, SD_RAM.BIN failed");
}

/* ---- Boot ---- */

#define BLK_BOOT 10
#define BLK_FACT 11
#define BLK_ROM 12

static void stage_boot(void)
{
	put("sysdump boot: flash 40000000-40300000\r\n");
	state_read();
	if (!state_begin(BLK_BOOT)) {
		put("skipped\r\n");
		rep_write("C:\\PLUGINS\\SD_BOOT.TXT");
		return;
	}
	u32 t0 = now_us(), bad = 0;
	em_file *f = api->fopen("C:\\PLUGINS\\SD_BOOT.BIN", "wb");
	int ok = f != 0;
	for (u32 a = FLASH_AREA0; ok && a < FLASH_AREA0 + 0x300000; a += BUF) {
		u32 rc = fw_read(a, buf, BUF);
		if (rc) {
			/* keep the file's offsets: a block that failed is 0xEE */
			for (u32 i = 0; i < BUF / 4; i++) ((u32 *)buf)[i] = 0xeeeeeeee;
			if (bad++ < 40) {
				put("READ ");
				put_hex(a, 8);
				put(" error ");
				put_hex(rc, 8);
				put("\r\n");
			}
		}
		ok = (u32)api->fwrite(buf, 1, BUF, f) == BUF;
	}
	if (f) api->fclose(f);
	state_done();
	kv_dec("blocks_failed", bad);
	kv_dec("ms", since(t0) / 1000);
	put(ok ? "SD_BOOT.BIN written\r\n" : "SD_BOOT.BIN: write failed\r\n");
	rep_write("C:\\PLUGINS\\SD_BOOT.TXT");
	api->log(ok ? "sysdump: boot done" : "sysdump: boot, write failed");
}

/* ---- Fact: FACT_US of flash per picture, erased blocks left out ---- */

static int all_ff(void)
{
	const u32 *w = (const u32 *)buf;
	for (u32 i = 0; i < BUF / 4; i++)
		if (w[i] != 0xffffffff) return 0;
	return 1;
}

static void stage_fact(void)
{
	static char path[] = "C:\\PLUGINS\\SD_F00.BIN";
	put("sysdump fact\r\n");
	state_read();
	if (st.fnext >= FLASH_END) {
		put("finished before; set F=44600000 in SYSDUMP.TXT to start again\r\n");
		rep_write("C:\\PLUGINS\\SD_FACT.TXT");
		return;
	}
	if (!state_begin(BLK_FACT)) {
		put("skipped\r\n");
		rep_write("C:\\PLUGINS\\SD_FACT.TXT");
		return;
	}
	path[15] = "0123456789abcdef"[st.fidx >> 4 & 15];
	path[16] = "0123456789abcdef"[st.fidx & 15];
	kv_hex("from", st.fnext);
	u32 t0 = now_us(), a = st.fnext, kept = 0, erased = 0, failed = 0, miss = 0;
	em_file *f = api->fopen(path, "wb");
	int ok = f != 0;
	while (ok && a < FLASH_END && since(t0) < FACT_US) {
		u32 rc = fw_read(a, buf, BUF);
		if (rc) {
			/* on to the next MiB; FACT_MISS of them in a row is the end */
			if (failed++ < 24) {
				put("READ ");
				put_hex(a, 8);
				put(" error ");
				put_hex(rc, 8);
				put("\r\n");
			}
			a = (a & ~0xfffffu) + 0x100000;
			if (++miss == FACT_MISS) {
				a = FLASH_END;
				break;
			}
			continue;
		}
		miss = 0;
		if (all_ff()) erased++;
		else {
			ok = rec_head(f, a, BUF, 0) && (u32)api->fwrite(buf, 1, BUF, f) == BUF;
			kept++;
		}
		a += BUF;
	}
	if (f) api->fclose(f);
	st.fnext = a;
	st.fidx++;
	state_done();
	kv_hex("to", a);
	kv_dec("blocks_kept", kept);
	kv_dec("blocks_erased", erased);
	kv_dec("reads_failed", failed);
	kv_dec("ms", since(t0) / 1000);
	put(!ok ? "write failed\r\n" : a >= FLASH_END ? "finished\r\n" : "more: take another picture\r\n");
	rep_write("C:\\PLUGINS\\SD_FACT.TXT");
	api->log(a >= FLASH_END ? "sysdump: fact finished" : "sysdump: fact, more to read");
}

/* ---- Regs and Rom ---- */

static void stage_blocks(const u32 (*blk)[2], u32 n, u32 id0, const char *bin, const char *txt)
{
	state_read();
	em_file *f = api->fopen(bin, "wb");
	int ok = f != 0;
	for (u32 i = 0; ok && i < n; i++) {
		put_hex(blk[i][0], 8);
		put(" ");
		put_hex(blk[i][1], 5);
		if (!state_begin(id0 + i)) {
			put(" skipped\r\n");
			ok = rec_head(f, blk[i][0], blk[i][1], 1);
			continue;
		}
		ok = rec_mem(f, blk[i][0], blk[i][1]);
		put(" read\r\n");
	}
	if (f) api->fclose(f);
	state_done();
	put(ok ? "written\r\n" : "write failed\r\n");
	rep_write(txt);
}

static void stage_regs(void)
{
	/* no FIFOs and no read-to-acknowledge registers that the firmware's
	 * drivers show: the serial ports, the card host and the NAND
	 * controller are left out, and of each core's interrupt block only the
	 * routing table */
	static const u32 blk[][2] = {
		{ 0x98800000, 0x1000 },       /* system control */
		{ 0x98900000, 0x100 },        /* timers */
		{ 0x98c00000, 0x100 },        /* A/D converter */
		{ 0x98e00000, 0x100 },        /* watchdog, reset, wake sources */
		{ 0x99200000, 0x1e8 },        /* interrupt routing, cpu0 */
		{ 0x99300000, 0x1e8 },        /* cpu1 */
		{ 0x99b00000, 0x1e8 },        /* cpu2 */
		{ 0x9b800000, 0x2000 },       /* GPIO */
		{ 0x00008000, 0x1000 },       /* this core's own registers */
	};
	put("sysdump regs\r\n");
	stage_blocks(blk, sizeof blk / sizeof blk[0], 0, "C:\\PLUGINS\\SD_REGS.BIN", "C:\\PLUGINS\\SD_REGS.TXT");
	api->log("sysdump: regs done");
}

static void stage_rom(void)
{
	static const u32 blk[][2] = { { 0x40000000, 0x10000 } };
	put("sysdump rom\r\n");
	stage_blocks(blk, 1, BLK_ROM, "C:\\PLUGINS\\SD_ROM.BIN", "C:\\PLUGINS\\SD_ROM.TXT");
	api->log("sysdump: rom done");
}

static void on_ycc(const struct em_ycc *img)
{
	(void)img;
	u32 s = settings[0].value;
	if (!s || s > 5 || ran[s] || !buf) return;
	ran[s] = 1;
	replen = 0;
	if (s == 1) stage_info();
	else if (s == 2) stage_boot();
	else if (s == 3) stage_regs();
	else if (s == 4) stage_fact();
	else stage_rom();
}

__attribute__((section(".text.em_main")))
int em_main(const struct em_api *a, struct em_plugin *self)
{
	api = a;
	buf = a->alloc(BUF);
	self->name = "SYSDUMP";
	if (a->version >= 6) {
		self->title = "System dump";
		self->desc = "Writes flash, RAM and registers to the card: pick a stage and take one picture.";
		self->icon = EM_ICON_CHIP;
	}
	self->settings = settings;
	self->nsettings = 1;
	self->on_ycc = on_ycc;
	if (!buf) a->log("sysdump: no room for its buffer");
	return 0;
}
