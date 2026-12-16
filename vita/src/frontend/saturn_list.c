#include "frontend/saturn_list.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#define ROOT "ux0:data/saturn"
#define DISCS ROOT "/games"

static struct { char set[16], title[128], cue[400]; StvGameInfo info; } s_g[SAT_MAX];
static int s_n, s_scanned;

static int is_cue(const char *n)
{
	const char *e = strrchr(n, '.');
	return e && !strcasecmp(e, ".cue");
}

static void add(const char *cue, const char *title)
{
	if (s_n >= SAT_MAX)
		return;
	const char *base = strrchr(cue, '/');
	unsigned h = 2166136261u;
	for (const char *p = base ? base + 1 : cue; *p; p++)
		h = (h ^ (unsigned char)*p) * 16777619u;
	snprintf(s_g[s_n].set, sizeof(s_g[s_n].set), "sat_%08x", h);
	for (int i = 0; i < s_n; i++)
		if (!strcmp(s_g[i].set, s_g[s_n].set))
			return; // the same disc twice
	snprintf(s_g[s_n].cue, sizeof(s_g[s_n].cue), "%s", cue);
	snprintf(s_g[s_n].title, sizeof(s_g[s_n].title), "%s", title);
	char *dot = strrchr(s_g[s_n].title, '.');
	if (dot && is_cue(dot))
		*dot = 0;
	// sorted by title
	int k = s_n++;
	for (; k > 0 && strcasecmp(s_g[k - 1].title, s_g[k].title) > 0; k--) {
		__typeof__(s_g[0]) t;
		memcpy(&t, &s_g[k], sizeof(t));
		memcpy(&s_g[k], &s_g[k - 1], sizeof(t));
		memcpy(&s_g[k - 1], &t, sizeof(t));
	}
}

int sat_scan(void)
{
	s_n = 0;
	s_scanned = 1;
	sceIoRename(ROOT "/dischi", DISCS); // (first versions: Italian folder name)
	sceIoMkdir(DISCS, 0777);
	SceIoDirent e, f;
	char dir[300], path[400];
	SceUID d = sceIoDopen(DISCS);
	if (d < 0)
		return 0;
	for (memset(&e, 0, sizeof(e)); sceIoDread(d, &e) > 0; memset(&e, 0, sizeof(e))) {
		if (SCE_S_ISDIR(e.d_stat.st_mode)) {
			snprintf(dir, sizeof(dir), DISCS "/%s", e.d_name);
			SceUID s = sceIoDopen(dir);
			if (s < 0)
				continue;
			for (memset(&f, 0, sizeof(f)); sceIoDread(s, &f) > 0; memset(&f, 0, sizeof(f)))
				if (is_cue(f.d_name)) {
					if (snprintf(path, sizeof(path), "%s/%s", dir, f.d_name) < (int)sizeof(path))
						add(path, f.d_name);
				}
			sceIoDclose(s);
		} else if (is_cue(e.d_name)) {
			if (snprintf(path, sizeof(path), DISCS "/%s", e.d_name) < (int)sizeof(path))
				add(path, e.d_name);
		}
	}
	sceIoDclose(d);
	for (int i = 0; i < s_n; i++) {
		memset(&s_g[i].info, 0, sizeof(s_g[i].info));
		s_g[i].info.romset = s_g[i].set;
		s_g[i].info.name = s_g[i].title;
	}
	return s_n;
}

static int find(const char *set)
{
	if (!s_scanned)
		sat_scan();
	for (int i = 0; set && i < s_n; i++)
		if (!strcmp(s_g[i].set, set))
			return i;
	return -1;
}
const char *sat_set(int i) { return s_g[i].set; }
const char *sat_title(int i) { return s_g[i].title; }
const StvGameInfo *sat_find(const char *set) { const int i = find(set); return i < 0 ? NULL : &s_g[i].info; }
const char *sat_cue(const char *set) { const int i = find(set); return i < 0 ? NULL : s_g[i].cue; }

// area codes of the disc (J T U B K A E L): offset 0x40 of the header, which starts the first sector's data
static int disc_is_japan_only(const char *cue)
{
	char line[512], track[700];
	unsigned char b[0x110];
	int jp = 0;
	FILE *f = fopen(cue, "r");
	if (!f)
		return 0;
	track[0] = 0;
	if (fgets(line, sizeof(line), f)) {
		char *a = strchr(line, '"'), *z = strrchr(line, '"');
		const char *sl = strrchr(cue, '/');
		if (a && z > a && sl) {
			*z = 0;
			snprintf(track, sizeof(track), "%.*s/%s", (int)(sl - cue), cue, a + 1);
		}
	}
	fclose(f);
	f = track[0] ? fopen(track, "rb") : NULL;
	if (!f)
		return 0;
	if (fread(b, 1, sizeof(b), f) == sizeof(b)) {
		const unsigned char *h = !memcmp(b, "SEGA SEGASATURN", 15) ? b : b + 0x10;
		if (!memcmp(h, "SEGA SEGASATURN", 15)) {
			char area[11] = { 0 };
			memcpy(area, h + 0x40, 10);
			jp = strchr(area, 'J') && !strchr(area, 'U') && !strchr(area, 'E');
		}
	}
	fclose(f);
	return jp;
}

const char *sat_bios(const char *cue)
{
	static char path[128];
	static const char *const jp[] = { "sega_101.bin", "saturn_bios.bin", "mpr-17933.bin" };
	static const char *const ww[] = { "mpr-17933.bin", "saturn_bios.bin", "sega_101.bin" };
	const char *const *o = disc_is_japan_only(cue) ? jp : ww;
	SceIoStat st;
	for (int i = 0; i < 3; i++) {
		snprintf(path, sizeof(path), ROOT "/%s", o[i]);
		if (sceIoGetstat(path, &st) >= 0)
			return path;
	}
	return NULL;
}
