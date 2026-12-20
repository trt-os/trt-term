// trt-term: terminal emulator window. Work in progress, see docs/trt-term.md.
#include "trtos_term.h"
#include "trtos_wm.h"

__attribute__((export_name("trtos_start")))
void trtos_start(void) { SYS(exit, 0, 0, 0); }
