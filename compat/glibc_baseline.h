#ifndef AMPDAC_GLIBC_BASELINE_H
#define AMPDAC_GLIBC_BASELINE_H

/* _GNU_SOURCE redirects strto* and scanf to the __isoc23_* symbols, which
 * need glibc 2.38. The call sites parse decimal and hex. The GLIBC_2.2.5
 * symbols do that and are what Ubuntu 22.04, Debian 12, and Astra 1.8 ship.
 * A glibc 2.28 target, such as the Volumio cross build, has no redirect, so
 * this header emits nothing there. */
#include <features.h>

#if defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 38)
__asm__(".symver __isoc23_strtol, strtol@GLIBC_2.2.5");
__asm__(".symver __isoc23_strtoul, strtoul@GLIBC_2.2.5");
__asm__(".symver __isoc23_sscanf, sscanf@GLIBC_2.2.5");
__asm__(".symver __isoc23_fscanf, fscanf@GLIBC_2.2.5");
#endif

#endif
