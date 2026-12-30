// Core glue (Vita). Starts the core with the same settings as the PC harness tools/harness/main.c.
#include "frontend/emu.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <psp2/io/stat.h>

#include "cdbase.h"
#include "cs0.h"
#include "m68kcore.h"
#include "peripheral.h"
#include "scsp.h"
#include "sh2core.h"
#include "sh2int.h"
#include "stvio.h"
#include "vidsoft.h"
#include "yabause.h"
#include "yui.h"

#include "frontend/audio.h"
#include "frontend/cheats.h"
#include "frontend/saturn_list.h"
#include <math.h>
#include "platform/log.h"
#include "video/video.h"

// ---- core list ----
#if defined(RSTV_DYNAREC) && defined(RSTV_ARI64)
extern SH2Interface_struct SH2Dyn, SH2Dynarec;
SH2Interface_struct *SH2CoreList[] = { &SH2Interpreter, &SH2Dyn, &SH2Dynarec, NULL };
#elif defined(RSTV_DYNAREC)
extern SH2Interface_struct SH2Dyn;
SH2Interface_struct *SH2CoreList[] = { &SH2Interpreter, &SH2Dyn, NULL };
#else
SH2Interface_struct *SH2CoreList[] = { &SH2Interpreter, NULL };
#endif
// ---- Saturn: control pad, CD, BIOS ----
static int s_saturn;
static int sat_per_init(void)
{
	PerPortReset();
	void *pad = PerPadAdd(&PORTDATA1);
	for (int k = PERPAD_UP; k <= PERPAD_Z; k++)
		PerSetKey(k, k, pad);
	return 0;
}
static void sat_nop(void) {}
static int sat_run(void) { return YabauseExec(); }
static u32 sat_perscan(u32 f) { (void)f; return 0; }
static void sat_keyname(u32 k, char *n, int size) { (void)k; (void)n; (void)size; }
static PerInterface_struct PERSaturn = { 2, "saturn", sat_per_init, sat_nop, sat_run, sat_perscan, 0, sat_nop, sat_keyname };
static void sat_key(int on, int k)
{
	if (on) PerKeyDown(k); else PerKeyUp(k);
}
static void sat_inputs(uint16_t p, uint8_t system)
{
	sat_key(p & STV_IN_UP, PERPAD_UP);
	sat_key(p & STV_IN_DOWN, PERPAD_DOWN);
	sat_key(p & STV_IN_LEFT, PERPAD_LEFT);
	sat_key(p & STV_IN_RIGHT, PERPAD_RIGHT);
	sat_key(p & STV_IN_B1, PERPAD_A);
	sat_key(p & STV_IN_B2, PERPAD_B);
	sat_key(p & STV_IN_B3, PERPAD_C);
	sat_key(p & STV_IN_B4, PERPAD_X);
	sat_key(p & STV_IN_B5, PERPAD_Y);
	sat_key(p & STV_IN_B6, PERPAD_Z);
	sat_key(system & STV_SYS_START1, PERPAD_START);
}
PerInterface_struct *PERCoreList[] = { &PERDummy, &PERSaturn, NULL };
extern CDInterface ISOCD;
CDInterface *CDCoreList[] = { &DummyCD, &ISOCD, NULL };
VideoInterface_struct *VIDCoreList[] = { &VIDSoft, NULL };
M68K_struct *M68KCoreList[] = { &M68KMusashi, NULL };

// ---- sound: SCSP output (44.1kHz, 32-bit) → INT16 → audio ring buffer ----
#define SNDCORE_VITA 21
static int16_t s_snd_buf[4096 * 2];

static int snd_init(void);
static void snd_deinit(void) {}
static int snd_reset(void) { return 0; }
static int snd_vf(int f) { (void)f; return 0; }
// ADR-192 (owner): the output was about half of MAME's (6 dB lower in dnmtdeka, diehard, vfkids). Doubled, with a soft
// limit above 75% of full scale instead of clipping (loud sets such as thuntk already peak near full scale): past the
// knee the curve bends smoothly towards full scale (same slope at the knee, never reaches it)
// ADR-248 (owner: Princess Clara was much quieter than the rest; as ReBOX audio.c ADR-021): the gain follows the level
// instead of a fixed x2: x6 at most, less where the peaks would pass the knee. An envelope of the peaks (x256: at once
// up, about 11 s down), so a game's gain settles and quiet games come up; the soft limit stays for what is past it
#define SND_GAIN_MAX 6
static int32_t s_env = 4096 << 8, s_gain256 = SND_GAIN_MAX * 256;
static inline void gain_track(int32_t l, int32_t r)
{
	int32_t m = l < 0 ? -l : l;
	const int32_t mr = r < 0 ? -r : r;
	if (mr > m)
		m = mr;
	m <<= 8;
	if (m > s_env)
		s_env = m;
	else
		s_env -= (s_env - m) >> 19;
	const int32_t e = (s_env >> 8) < 4096 ? 4096 : (s_env >> 8);
	s_gain256 = (int32_t)((int64_t)24576 * 256 / e);
	if (s_gain256 > SND_GAIN_MAX * 256)
		s_gain256 = SND_GAIN_MAX * 256;
}
static inline int16_t snd_out(int32_t v)
{
	enum { KNEE = 24576, ROOM = 32767 - KNEE };
	v = (int32_t)(((int64_t)v * s_gain256) >> 8);
	const int32_t m = v < 0 ? -v : v;
	if (m <= KNEE)
		return (int16_t)v;
	const int32_t e = m - KNEE, y = KNEE + (int32_t)((int64_t)e * ROOM / (e + ROOM));
	return (int16_t)(v < 0 ? -y : y);
}
#ifdef RSTV_DEBUG_TOOLS
// diag: the output's level every ~10 s (RMS and peak of the doubled signal before the limiter, dBFS)
static double s_lvl_sum;
static int32_t s_lvl_peak;
static uint32_t s_lvl_n;
#endif
static void snd_update(u32 *l, u32 *r, u32 n)
{
	while (n > 0) {
		u32 k = n > 4096 ? 4096 : n;
		for (u32 i = 0; i < k; i++) {
#ifdef RSTV_DEBUG_TOOLS
			{
				const int32_t a = (int32_t)l[i] * 2, b = (int32_t)r[i] * 2;
				s_lvl_sum += (double)a * a + (double)b * b;
				const int32_t ma = a < 0 ? -a : a, mb = b < 0 ? -b : b;
				if (ma > s_lvl_peak) s_lvl_peak = ma;
				if (mb > s_lvl_peak) s_lvl_peak = mb;
				if (++s_lvl_n >= 441000) {
					const double rms = sqrt(s_lvl_sum / (2.0 * s_lvl_n));
					RSTV_LOG("audio level: rms %.1f dBFS peak %.1f dBFS (input x2) gain x%.2f", rms > 0 ? 20.0 * log10(rms / 32768.0) : -99.0,
						s_lvl_peak > 0 ? 20.0 * log10(s_lvl_peak / 32768.0) : -99.0, s_gain256 / 256.0);
					s_lvl_sum = 0;
					s_lvl_peak = 0;
					s_lvl_n = 0;
				}
			}
#endif
			gain_track((int32_t)l[i], (int32_t)r[i]);
			s_snd_buf[i * 2] = snd_out((int32_t)l[i]);
			s_snd_buf[i * 2 + 1] = snd_out((int32_t)r[i]);
		}
		rstv_audio_push(s_snd_buf, (int)k);
		l += k;
		r += k;
		n -= k;
	}
}
static int snd_init(void)
{
	s_env = 4096 << 8; // (each game's gain from x6, ADR-248)
	s_gain256 = SND_GAIN_MAX * 256;
	return 0;
}
static u32 snd_space(void) { return 0x10000; }
static void snd_nop(void) {}
static void snd_vol(int v) { (void)v; }
static SoundInterface_struct SNDVita = { SNDCORE_VITA, "Vita", snd_init, snd_deinit, snd_reset, snd_vf,
	snd_update, snd_space, snd_nop, snd_nop, snd_vol };
SoundInterface_struct *SNDCoreList[] = { &SNDVita, &SNDDummy, NULL };

// ---- Yui callbacks ----
static int s_w = 320, s_h = 224;

void YuiErrorMsg(const char *string) { RSTV_LOG("core error: %s", string); }
void YuiMsg(const char *format, ...)
{
#ifdef RSTV_ENABLE_LOG
	char buf[256];
	va_list ap;
	va_start(ap, format);
	vsnprintf(buf, sizeof(buf), format, ap);
	va_end(ap);
	RSTV_LOG("core: %s", buf);
#else
	(void)format;
#endif
}
int YuiUseOGLOnThisThread(void) { return 0; }
int YuiRevokeOGLOnThisThread(void) { return 0; }
int YuiGetFB(void) { return 0; }

// called when the soft renderer finishes a frame → copy to texture
void YuiSwapBuffers(void)
{
	int interlace = 0;
	VIDCore->GetNativeResolution(&s_w, &s_h, &interlace);
	if (!dispbuffer || s_w <= 0 || s_h <= 0)
		return;
	if (s_w > RSTV_VIDEO_TEX_W) s_w = RSTV_VIDEO_TEX_W;
	if (s_h > RSTV_VIDEO_TEX_H) s_h = RSTV_VIDEO_TEX_H;
	uint32_t *dst = rstv_video_frame_begin(s_w, s_h);
	const pixel_t *src = dispbuffer;
	for (int y = 0; y < s_h; y++)
		memcpy(dst + y * RSTV_VIDEO_PITCH, src + y * s_w, s_w * sizeof(uint32_t));
	rstv_video_frame_end();
}

// ADR-228: Ari64 only for the sets where it was measured faster and checked (the rest keep devmiyax, which already
// runs them at 60 fps): ux0:data/saturn/ari64 = every set (test), noari64 = none
int rstv_emu_uses_ari64(const char *romset)
{
#if defined(RSTV_DYNAREC) && defined(RSTV_ARI64)
	static const char *const ari_sets[] = { "dfeverg", "thunt" }; // (cotton2 / cottonbm back on devmiyax: Ari64 compile stutter, ADR-229)
	SceIoStat st;
	int ari = 0;
	for (unsigned k = 0; k < sizeof(ari_sets) / sizeof(ari_sets[0]); k++)
		if (!strcmp(romset, ari_sets[k]))
			ari = 1;
	if (sceIoGetstat("ux0:data/saturn/ari64", &st) >= 0)
		ari = 1;
	if (sceIoGetstat("ux0:data/saturn/noari64", &st) >= 0)
		ari = 0;
	return ari;
#else
	(void)romset;
	return 0;
#endif
}

// The RAM cartridge a game asks for (0x5A the 1 MB one, 0x5C the 4 MB one): a file "cart.txt" beside the disc with 0, 1 or 4
// decides; without it, the games known to refuse to start without theirs get it by the disc's name.
static int sat_cart(const char *cue)
{
	static const char *const four[] = { "Final Fight Revenge", "X-Men vs. Street Fighter", "Marvel Super Heroes vs. Street Fighter",
		"Vampire Savior", "Street Fighter Zero 3", "Dungeons & Dragons Collection", "Pocket Fighter", "Cyberbots" };
	static const char *const one[] = { "King of Fighters '96", "King of Fighters '97", "Metal Slug", "Samurai Spirits - Amakusa",
		"Real Bout", "Waku Waku 7", "Groove on Fight" };
	char p[512];
	const char *sl = strrchr(cue, '/');
	if (sl && (size_t)(sl - cue) + 10 < sizeof(p)) {
		memcpy(p, cue, sl - cue + 1);
		strcpy(p + (sl - cue) + 1, "cart.txt");
		FILE *f = fopen(p, "r");
		if (f) {
			const int c = fgetc(f);
			fclose(f);
			return c == '4' ? CART_DRAM32MBIT : c == '1' ? CART_DRAM8MBIT : CART_NONE;
		}
	}
	for (unsigned i = 0; i < sizeof(four) / sizeof(*four); i++)
		if (strstr(cue, four[i])) return CART_DRAM32MBIT;
	for (unsigned i = 0; i < sizeof(one) / sizeof(*one); i++)
		if (strstr(cue, one[i])) return CART_DRAM8MBIT;
	return CART_NONE;
}

int rstv_emu_init(const char *rom_dir, const char *romset, int use_dynarec, char *err, int errlen)
{
	yabauseinit_struct yinit;
	memset(&yinit, 0, sizeof(yinit));
	yinit.percoretype = PERCORE_DUMMY;
	yinit.sh2coretype = SH2CORE_INTERPRETER;
#ifdef RSTV_DYNAREC
	if (use_dynarec)
		yinit.sh2coretype = 3; // SH2CORE_DYNAMIC (devmiyax)
#ifdef RSTV_ARI64
	{ // ADR-222 trial: ux0:data/saturn/ari64 = the Ari64 recompiler instead
		SceIoStat st;
		int ari = rstv_emu_uses_ari64(romset);
		{ // (not enough code memory left for Ari64 in this process: devmiyax; main.c restarts the app first, ADR-229)
			extern unsigned char *ari_code_base;
			extern size_t rstv_jit_code_avail(void);
			if (ari && !ari_code_base && rstv_jit_code_avail() < (8u << 20))
				ari = 0;
		}
		if (use_dynarec && ari)
			yinit.sh2coretype = 2;
		extern int ari_chkm_on; // (diag: the master block check, see sh2_dynarec.c ari_chk_master)
		ari_chkm_on = sceIoGetstat("ux0:data/saturn/arichkm", &st) >= 0;
		extern int ari_nolit;
		ari_nolit = sceIoGetstat("ux0:data/saturn/arinolit", &st) >= 0;
		extern int ari_slaveint;
		ari_slaveint = sceIoGetstat("ux0:data/saturn/arislaveint", &st) >= 0;
		extern int ari_chks_on;
		ari_chks_on = sceIoGetstat("ux0:data/saturn/arichks", &st) >= 0;
		extern int ari_noidle_s;
		ari_noidle_s = sceIoGetstat("ux0:data/saturn/arinosidle", &st) >= 0;
	}
#endif
#else
	(void)use_dynarec;
#endif
	yinit.vidcoretype = VIDCORE_SOFT;
	yinit.sndcoretype = SNDCORE_VITA;
	yinit.m68kcoretype = M68KCORE_MUSASHI;
	yinit.cdcoretype = CDCORE_DUMMY;
	yinit.carttype = CART_NONE;
	yinit.buppath = "ux0:data/saturn/bup.bin";
	yinit.videoformattype = VIDEOFORMATTYPE_NTSC;
	yinit.clocksync = 1;
	yinit.use_new_scsp = 1;
	yinit.scsp_sync_count_per_frame = 1;
	yinit.stv_rom_dir = rom_dir;
	yinit.stv_romset = romset;
	s_saturn = !strncmp(romset, "sat_", 4);
	if (s_saturn) {
		const char *cue = sat_cue(romset);
		if (!cue) {
			snprintf(err, errlen, "no disc %s", romset);
			return -1;
		}
		const char *bios = sat_bios(cue);
		yinit.stv_rom_dir = yinit.stv_romset = NULL;
		yinit.percoretype = 2;
		yinit.cdcoretype = CDCORE_ISO;
		yinit.cdpath = cue;
		yinit.carttype = sat_cart(cue);
		yinit.biospath = bios;
		yinit.regionid = 0;
		RSTV_LOG("saturn: disc %s bios %s", cue, bios ? bios : "none");
	}
	int r = YabauseInit(&yinit);
	if (r != 0) {
		snprintf(err, errlen, "YabauseInit %d (%s)", r, romset);
		return -1;
	}
	return 0;
}

void rstv_emu_shutdown(void)
{
	// ADR-103: the sound and VDP1 threads finish their work before the core is freed
	extern void rstv_sound_quiesce(void);
	extern void rstv_vdp1_quiesce(void);
	extern void rstv_rax_quiesce(void);
	rstv_sound_quiesce();
	rstv_rax_quiesce(); // (batmanfr's board thread, ADR-196)
	rstv_vdp1_quiesce();
	YabauseDeInit();
	// the sound thread could still ask the board for a frame between the waits above and its stop in YabauseDeInit: the
	// board thread then ran a compiled block while the code region was freed (exit) or used again (the next game):
	// a prefetch abort at exit. The sound thread is stopped now: what it asked is finished here
	rstv_rax_quiesce();
}

void rstv_emu_run_frame(uint16_t p1, uint16_t p2, uint8_t system)
{
	extern void rstv_v1watch_frame(void);
	if (s_saturn)
		sat_inputs(p1, system);
	else
		StvIoSetInputs(p1, p2, system);
	YabauseExec();
	rstv_v1watch_frame();
	rstv_cheats_frame();
	if ((yabsys.frame_count & 127) == 0)
		rstv_log_flush(); // diag file (logfile flag)
	// diag: ux0:data/saturn/pclog = "from to" frames: master/slave PC and PR after each frame in that range
	static int pl_from = -2, pl_to; static unsigned pl_a, pl_n;
	if (pl_from == -2) {
		FILE *pf = fopen("ux0:data/saturn/pclog", "r");
		pl_from = -1;
		if (pf) {
			if (fscanf(pf, "%d %d %x %x", &pl_from, &pl_to, &pl_a, &pl_n) < 2)
				pl_from = -1;
			fclose(pf);
		}
	}
	if (pl_from >= 0 && (int)yabsys.frame_count >= pl_from && (int)yabsys.frame_count <= pl_to)
		RSTV_LOG("pclog f%u m %08x pr %08x sr %03x s %08x", (unsigned)yabsys.frame_count, (unsigned)SH2Core->GetPC(MSH2),
			(unsigned)SH2Core->GetPR(MSH2), (unsigned)SH2Core->GetSR(MSH2), (unsigned)SH2Core->GetPC(SSH2));
	if (pl_from >= 0 && (int)yabsys.frame_count == pl_to) { // the code around where the master is, as words
		u32 base[2] = { (SH2Core->GetPC(MSH2) - 0x60) & ~1u, pl_a };
		u32 len[2] = { 0xC0, pl_n };
		for (int k = 0; k < 2; k++)
			for (u32 a = base[k]; a < base[k] + len[k]; a += 16)
				RSTV_LOG("mem %08x: %04x %04x %04x %04x %04x %04x %04x %04x", (unsigned)a,
					MappedMemoryReadWordNocache(a), MappedMemoryReadWordNocache(a + 2), MappedMemoryReadWordNocache(a + 4),
					MappedMemoryReadWordNocache(a + 6), MappedMemoryReadWordNocache(a + 8), MappedMemoryReadWordNocache(a + 10),
					MappedMemoryReadWordNocache(a + 12), MappedMemoryReadWordNocache(a + 14));
		RSTV_LOG("wdt en %d int %d shift %d WTCSR %02x WTCNT %02x VCRWDT %04x IPRA %04x RSTCSR %02x SBYCR %02x", (int)MSH2->wdt.isenable, (int)MSH2->wdt.isinterval,
			(int)MSH2->wdt.shift, (unsigned)MSH2->onchip.WTCSR, (unsigned)MSH2->onchip.WTCNT, (unsigned)MSH2->onchip.VCRWDT, (unsigned)MSH2->onchip.IPRA,
			(unsigned)MSH2->onchip.RSTCSR, (unsigned)MSH2->onchip.SBYCR);
		MSH2->NumberOfInterrupts = SH2Core->GetInterrupts(MSH2, MSH2->interrupts);
		for (u32 k = 0; k < MSH2->NumberOfInterrupts; k++)
			RSTV_LOG("pend %u: vec %02x level %u", (unsigned)k, (unsigned)MSH2->interrupts[k].vector, (unsigned)MSH2->interrupts[k].level);
		RSTV_LOG("pend n %u", (unsigned)MSH2->NumberOfInterrupts);
		sh2regs_struct rg;
		SH2Core->GetRegisters(MSH2, &rg);
		RSTV_LOG("reg %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned)rg.R[0], (unsigned)rg.R[1], (unsigned)rg.R[2], (unsigned)rg.R[3],
			(unsigned)rg.R[4], (unsigned)rg.R[5], (unsigned)rg.R[6], (unsigned)rg.R[7]);
		RSTV_LOG("reg %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned)rg.R[8], (unsigned)rg.R[9], (unsigned)rg.R[10], (unsigned)rg.R[11],
			(unsigned)rg.R[12], (unsigned)rg.R[13], (unsigned)rg.R[14], (unsigned)rg.R[15]);
	}
}

void rstv_emu_reset(void)
{
	extern void rstv_sound_quiesce(void);
	extern void rstv_vdp1_quiesce(void);
	extern void rstv_rax_quiesce(void);
	rstv_sound_quiesce();
	rstv_rax_quiesce();
	rstv_vdp1_quiesce();
	YabauseResetNoLoad();
}

void rstv_emu_screen_size(int *w, int *h)
{
	*w = s_w;
	*h = s_h;
}
