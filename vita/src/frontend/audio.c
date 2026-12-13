#include "frontend/audio.h"

#include <stdint.h>
#include <string.h>

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#include "frontend/resample.h"
#include "platform/log.h"

#ifdef RSTV_AUDIO_DUMP
#include <stdio.h>
#include <stdlib.h>
#define RSTV_AUDIO_DUMP_SAMPLES (48000 * 60) // 60 s (sample pairs)
static uint32_t *s_dump_buf[2];
static uint32_t s_dump_n[2];
static int s_dump_done[2];

void rstv_audio_dump(const char *path, int slot, const int16_t *samples, int frames)
{
	if (s_dump_done[slot])
		return;
	if (!s_dump_buf[slot])
		s_dump_buf[slot] = (uint32_t *)malloc(RSTV_AUDIO_DUMP_SAMPLES * sizeof(uint32_t));
	const uint32_t *src = (const uint32_t *)samples;
	for (int i = 0; i < frames && s_dump_n[slot] < RSTV_AUDIO_DUMP_SAMPLES; i++)
		s_dump_buf[slot][s_dump_n[slot]++] = src[i];
	if (s_dump_n[slot] >= RSTV_AUDIO_DUMP_SAMPLES) {
		FILE *f = fopen(path, "wb");
		if (f) {
			fwrite(s_dump_buf[slot], sizeof(uint32_t), s_dump_n[slot], f);
			fclose(f);
		}
		s_dump_done[slot] = 1;
		RSTV_LOG("audio: dump slot %d -> %s (%u samples)", slot, path, s_dump_n[slot]);
	}
}
#endif

#define GRAIN       256              // samples per sceAudioOutOutput call (multiple of 64)
#define RING_FRAMES 8192             // ring buffer size (sample pairs, power of 2, about 170ms)
#define RING_MASK   (RING_FRAMES - 1)
#define PREFILL     1600             // amount to fill before start (2 frames)
#define OUT_BUFS    3                // number of rotating output buffers

// Single producer (emu thread) / single consumer (output thread) ring buffer. Sample pairs stored as uint32
static uint32_t s_ring[RING_FRAMES];
static volatile uint32_t s_head; // total written by producer
static volatile uint32_t s_tail; // total read by consumer

static int s_port = -1;
static SceUID s_thread = -1;
static volatile int s_running;
static volatile uint32_t s_underruns, s_overflows;

// --- time stretch (WSOLA) on the output thread ---
// When the emulation runs below full speed the ring drains (VF2 at 42 fps makes 70% of the samples) and the sound broke
// into gaps. The output then reuses input: each grain (HS samples) crossfades the natural continuation of the last grain
// with an input segment taken HA = HS / alpha further on, shifted by up to +-SRCH samples to where the waveforms match
// best, so the pitch stays and there are no clicks. alpha follows the fill (1 = untouched: with the ring at the target
// the output is the input sample for sample). ux0:data/saturn/nostretch turns it off (rstv_audio_stretch_on = 0)
#define HS     GRAIN   // output grain
#define SRCH   96      // search range (samples, +-), about 2 ms
#define HIST   (HS + SRCH) // samples kept before the read point
#define ST_TARGET 4800 // fill the stretch steers to (sample pairs, 100 ms: the emulated frames come in bursts of up to 60 ms)
int rstv_audio_stretch_on = 1;
static volatile uint32_t s_in_total; // total input sample pairs (stats; also the stretch rate)
static volatile int32_t s_alpha_q8 = 256; // current stretch (x256, stats)
static inline int mono(uint32_t p) { return (int)(int16_t)(p & 0xFFFF) + (int)(int16_t)(p >> 16); }

static int audio_thread(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	// sceAudioOutOutput can return before the hardware has read the whole buffer. Overwriting a single buffer right away
	// corrupts the tail of every grain (256 samples) and gives a 187.5Hz tone, so rotate 3 buffers
	static uint32_t bufs[OUT_BUFS][GRAIN] __attribute__((aligned(64)));
	int cur = 0;
	int started = 0;

	// pos = read point; the ring keeps HIST samples before it (s_tail = pos - HIST) for the stretch's earlier segment
	uint32_t pos = 0;
	while (s_running) {
		uint32_t head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
		if (!started) {
			if (head - s_tail < PREFILL) {
				sceKernelDelayThread(1000);
				continue;
			}
			started = 1;
			pos = s_tail;
		}
		if ((int32_t)(pos - s_tail) < 0) // (the producer never moves s_tail; safety)
			pos = s_tail;
		const uint32_t avail = head - pos;

		uint32_t *buf = bufs[cur];
		cur = (cur + 1) % OUT_BUFS;
		int done = 0;
		if (rstv_audio_stretch_on) {
			// WSOLA: the grain crossfades A = ring[pos ..) (continuation of what was played) into B = ring[pos + ha - HS + d ..),
			// a segment that starts earlier (already played) and ends where the next grain continues (pos + ha + d): HS samples
			// out for ha in. d (+-SRCH) puts B where its waveform matches A, so the crossfade neither cancels nor clicks
			static int32_t alpha = 256, rate_alpha = 256;
			{ // the rate the samples arrive at (every 250 ms): alpha = output rate / arrival rate, when below full speed
				static uint64_t t_prev;
				static uint32_t h_prev;
				const uint64_t now = sceKernelGetProcessTimeWide();
				const uint32_t in = s_in_total; // input of the emulator (44.1 kHz), before the ring (which stops growing when full)
				if (!t_prev) { t_prev = now; h_prev = in; }
				else if (now - t_prev >= 250000) {
					const uint64_t got = (uint64_t)(in - h_prev) * 1000000u / (now - t_prev) * RSTV_AUDIO_RATE / RSTV_AUDIO_IN_RATE; // at 48 kHz
					const int32_t ra = got >= RSTV_AUDIO_RATE * 98 / 100 ? 256 :
						got < RSTV_AUDIO_RATE * 2 / 5 ? 640 : (int32_t)((uint64_t)RSTV_AUDIO_RATE * 256 / (got ? got : 1));
					rate_alpha += (ra - rate_alpha) / 2;
					t_prev = now; h_prev = in;
				}
			}
			// plus a correction on the fill: a little more stretch as the ring nears empty, none above the low mark
			// (both ways around the DRC target: above it less stretch, so a ring that fills up drains again)
			const int32_t want = rate_alpha + ((int32_t)ST_TARGET - (int32_t)avail) * 256 / (int32_t)ST_TARGET; // (empty: +1x)
			alpha += (want - alpha) / 4;
			if (alpha < 256) alpha = 256;
			s_alpha_q8 = alpha;
			if (alpha > 768) alpha = 768;
			const int32_t ha = HS * 256 / alpha; // input advance for this grain (>= 85 samples)
			if (alpha > 260 && avail >= (uint32_t)ha + SRCH) { // (B ends at pos + ha + d)
				int best_d = 0;
				int64_t best = INT64_MIN;
				for (int d = -SRCH; d <= SRCH; d += 2) {
					if (ha + d < 32) // (the read point always moves on)
						continue;
					const uint32_t bs = pos + (uint32_t)(ha - HS + d);
					if ((int32_t)(bs - s_tail) < 0 || (int32_t)(bs + HS - head) > 0)
						continue;
					int64_t c = 0;
					for (int i = 0; i < HS; i += 4)
						c += (int64_t)mono(s_ring[(pos + i) & RING_MASK]) * mono(s_ring[(bs + i) & RING_MASK]);
					if (c > best) { best = c; best_d = d; }
				}
				if (best != INT64_MIN) {
					const uint32_t bs = pos + (uint32_t)(ha - HS + best_d);
					for (int i = 0; i < HS; i++) { // linear crossfade A -> B
						const uint32_t a0 = s_ring[(pos + i) & RING_MASK], b0 = s_ring[(bs + i) & RING_MASK];
						const int w = i, v = HS - i;
						const int l = ((int)(int16_t)(a0 & 0xFFFF) * v + (int)(int16_t)(b0 & 0xFFFF) * w) / HS;
						const int r = ((int)(int16_t)(a0 >> 16) * v + (int)(int16_t)(b0 >> 16) * w) / HS;
						buf[i] = (uint16_t)l | ((uint32_t)(uint16_t)r << 16);
					}
					pos = bs + HS;
					done = 1;
				}
			}
		}
		if (!done) {
			const uint32_t n = avail < GRAIN ? avail : GRAIN;
			for (uint32_t i = 0; i < n; i++)
				buf[i] = s_ring[(pos + i) & RING_MASK];
			if (n < GRAIN) {
				memset(buf + n, 0, (GRAIN - n) * sizeof(uint32_t));
				s_underruns++;
			}
			pos += n;
		}
		{
			const uint32_t keep = rstv_audio_stretch_on ? HIST : 0;
			const uint32_t t = pos - keep;
			if ((int32_t)(t - s_tail) > 0)
				__atomic_store_n(&s_tail, t, __ATOMIC_RELEASE);
		}

#ifdef RSTV_AUDIO_DUMP
		if (started)
			rstv_audio_dump("ux0:data/nbbatman/dump_out.raw", 1, (const int16_t *)buf, GRAIN);
#endif
		sceAudioOutOutput(s_port, buf); // blocks until the hardware consumes it
	}
	return sceKernelExitDeleteThread(0);
}

int rstv_audio_init(void)
{
	s_head = s_tail = 0;
	rstv_resample_init();
	s_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, RSTV_AUDIO_RATE,
		SCE_AUDIO_OUT_MODE_STEREO);
	if (s_port < 0) {
		RSTV_LOG("audio: open port failed 0x%08x", s_port);
		return -1;
	}

	s_running = 1;
	// highest user priority
	// keep CPU0 free for emulation (audio output is light, goes on CPU2)
	s_thread = sceKernelCreateThread("rstv_audio", audio_thread, 64, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
	if (s_thread < 0) {
		RSTV_LOG("audio: thread create failed 0x%08x", s_thread);
		sceAudioOutReleasePort(s_port);
		s_port = -1;
		return -1;
	}
	sceKernelStartThread(s_thread, 0, NULL);
	RSTV_LOG("audio: %d Hz, grain %d, ring %d", RSTV_AUDIO_RATE, GRAIN, RING_FRAMES);
	return 0;
}

void rstv_audio_fini(void)
{
	if (s_thread >= 0) {
		s_running = 0;
		sceKernelWaitThreadEnd(s_thread, NULL, NULL);
		s_thread = -1;
	}
	if (s_port >= 0) {
		sceAudioOutReleasePort(s_port);
		s_port = -1;
	}
}

// --- dynamic rate control (DRC) ---
// Absorbs the difference between the emulated refresh rate and the Vita display rate. Input is stretched or
// shrunk within ±0.5% (16-tap resampler, resample.c) to keep the ring buffer fill at the target (4 frames).
#define DRC_TARGET   3200                  // target fill (sample pairs, about 67ms: no dropout if one or two frames are late)
#define DRC_MAX_PPM  10000                 // max adjustment 1% (ADR-082: recovers fill twice as fast after a single long frame; 0.5% took 8 s and dropped out on the next one)
static int16_t s_drc_out[(RSTV_RESAMPLE_MAX_IN * 2 + 8) * 2]; // 44.1k -> 48k: output is about 1.09x
static int32_t s_drc_err;                  // low-pass of the fill error (sample pairs * 256)
static volatile int32_t s_drc_ppm;         // current adjustment (stats)
static uint32_t s_und_seen;                // ADR-089: last seen underrun count

static void ring_put(uint32_t *head, uint32_t tail, int16_t l, int16_t r)
{
	if (*head - tail >= RING_FRAMES) {
		s_overflows++;
		return;
	}
	s_ring[*head & RING_MASK] = (uint16_t)l | ((uint32_t)(uint16_t)r << 16);
	(*head)++;
}

void rstv_audio_push(const int16_t *samples, int frames)
{
	uint32_t head = s_head;
	uint32_t tail = __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE);
	int32_t fill = (int32_t)(head - tail);
	s_in_total += (uint32_t)frames;
	// ADR-089: after an underrun (long stall, state load) the sound has already dropped; fill with silence straight to near the target.
	// Getting from 0 to the target with ±1% adjustment took over 20 s, and small delays kept dropping out in the meantime
	const uint32_t und = s_underruns;
	if (und != s_und_seen) {
		s_und_seen = und;
		while (!rstv_audio_stretch_on && fill < DRC_TARGET - 800) { // (the stretch refills by itself: silence would be stretched into a gap)
			ring_put(&head, tail, 0, 0);
			fill++;
		}
		s_drc_err = 0;
	}

	// follow the error slowly so the pitch does not wobble (1/16 low-pass)
	s_drc_err += (((fill - DRC_TARGET) << 8) - s_drc_err) >> 4;
	int32_t ppm = (int32_t)((int64_t)(s_drc_err >> 8) * DRC_MAX_PPM / DRC_TARGET);
	if (ppm > DRC_MAX_PPM) ppm = DRC_MAX_PPM;
	if (ppm < -DRC_MAX_PPM) ppm = -DRC_MAX_PPM;
	s_drc_ppm = ppm;
	// input advance per output sample. Large fill (ppm>0) advances faster, so less output
	// base advance = input rate / output rate (SCSP 44.1kHz -> 48kHz)
	const int64_t base = (int64_t)65536 * RSTV_AUDIO_IN_RATE / RSTV_AUDIO_RATE;
	uint32_t step = (uint32_t)(base + base * ppm / 1000000);

	int n = rstv_resample(samples, frames, step, s_drc_out);
	for (int i = 0; i < n; i++)
		ring_put(&head, tail, s_drc_out[i * 2], s_drc_out[i * 2 + 1]);
	__atomic_store_n(&s_head, head, __ATOMIC_RELEASE);
}

void rstv_audio_get_stats(rstv_audio_stats *out)
{
	out->underruns = s_underruns;
	out->overflows = s_overflows;
	out->fill = (int)(s_head - s_tail);
	out->drc_ppm = s_drc_ppm;
	out->stretch_q8 = s_alpha_q8;
	out->in_total = s_in_total;
	out->out_total = s_tail;
}
