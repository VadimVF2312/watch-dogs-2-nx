#pragma once
#include <stdio.h>
/* Checks guest memory, threads, synchronization and fibers through the same
 * import handlers the game calls. Needs no game files. Returns the failures. */
int wd2_layer_test(FILE* out);
