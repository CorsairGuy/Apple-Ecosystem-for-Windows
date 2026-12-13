/* Portable adapter: libc allocation and a serial row loop. It is the reference
 * the platform adapters are checked against. */
#include "glass.h"

static const GlassAdapter cpu_adapter = {0};

const GlassAdapter *glass_adapter_cpu(void) { return &cpu_adapter; }
