/* Bind new glibc symbols to the versions that still exist on glibc 2.34.
 * Fedora, RHEL 9 and current openSUSE have 2.34 or newer. A binary built
 * on a newer Debian would otherwise demand GLIBC_2.43 (log10f) and
 * GLIBC_2.38 (__isoc23_*). The old symbols have the same calling convention
 * for the numbers this program parses. */
__asm__(".symver log10f,log10f@GLIBC_2.2.5");
__asm__(".symver __isoc23_sscanf,sscanf@GLIBC_2.2.5");
__asm__(".symver __isoc23_fscanf,fscanf@GLIBC_2.2.5");
__asm__(".symver __isoc23_strtol,strtol@GLIBC_2.2.5");
__asm__(".symver __isoc23_strtoul,strtoul@GLIBC_2.2.5");
