#ifndef VIDC_SSR_618_H
#define VIDC_SSR_618_H
#include <linux/errno.h>
static inline void subsystem_crashed(const char *name)
{ pr_err("VIDC: subsystem %s crashed\n", name); }
#endif
