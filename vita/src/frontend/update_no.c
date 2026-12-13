// Saturn: no update check
#include "frontend/update.h"
void rstv_update_check_start(void) {}
int rstv_update_ready(void) { return 0; }
void rstv_update_check_now(void) {}
int rstv_update_state(void) { return RSTV_UPD_NONE; }
const char *rstv_update_version(void) { return ""; }
const char *rstv_update_notes(void) { return ""; }
void rstv_update_skip(void) {}
const char *rstv_update_install(void (*p)(const char *, int)) { (void)p; return "-"; }
int rstv_update_auto;
