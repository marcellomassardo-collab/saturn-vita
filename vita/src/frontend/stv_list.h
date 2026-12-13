// Saturn discs take the place of the arcade sets: filled by sat_scan (saturn_list.c)
#ifndef RSTV_STV_LIST_H
#define RSTV_STV_LIST_H
#include "frontend/saturn_list.h"
typedef struct { const char *set, *parent, *year, *maker, *title, *board; } RstvListGame;
static RstvListGame s_stv_list[SAT_MAX];
static int s_stv_n;
#define RSTV_LIST_N s_stv_n
static inline void stv_list_fill(void)
{
	s_stv_n = sat_scan();
	for (int i = 0; i < s_stv_n; i++) {
		const RstvListGame g = { sat_set(i), NULL, "Saturn", "Saturn", sat_title(i), "Sega Saturn" };
		s_stv_list[i] = g;
	}
}
#endif
