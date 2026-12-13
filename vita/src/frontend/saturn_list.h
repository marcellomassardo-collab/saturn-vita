// Saturn discs in ux0:data/saturn/dischi (a folder per game with its .cue, or .cue files right there)
#ifndef SATURN_LIST_H
#define SATURN_LIST_H
#include "stv.h"
#define SAT_MAX 256
int sat_scan(void); // reads the folder again; number of games
const char *sat_set(int i);   // "sat_xxxxxxxx", from the .cue's name: save states and settings go by it
const char *sat_title(int i);
const StvGameInfo *sat_find(const char *set);
const char *sat_cue(const char *set); // path of the .cue, or NULL
const char *sat_bios(const char *cue); // BIOS for the disc's region (header of the first track), or NULL
#endif
