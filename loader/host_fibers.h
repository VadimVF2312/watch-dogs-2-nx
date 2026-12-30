#pragma once
#include "import_dispatch.h"

/* libSceFiber on the x86-64 Windows/Cygwin host. Returns the binding count. */
unsigned wd2_host_register_fiber_shims(Wd2ImportDispatcher* dispatcher);
