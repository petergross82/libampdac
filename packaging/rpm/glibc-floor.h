/* Bind new glibc symbols to the versions that still exist on glibc 2.34.
 * Fedora, RHEL 9 and current openSUSE have 2.34 or newer. A binary built
 * on a newer Debian would otherwise demand GLIBC_2.43 (log10f) and
 * GLIBC_2.38 (__isoc23_*). The old symbols have the same calling convention
 * for the numbers this program parses. */
#include "glibc_baseline.h"
__asm__(".symver log10f,log10f@GLIBC_2.2.5");
