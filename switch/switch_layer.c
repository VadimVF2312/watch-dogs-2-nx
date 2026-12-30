/* System layer test on the console; the result also goes to sdmc:/switch/wd2/layer.txt. */
#include <switch.h>
#include <stdio.h>
#include "layer_test.h"
#include "wd2_vmem.h"

int main(void) {
    consoleInit(NULL);
    printf("Testing memory, threads and fibers...\n");
    consoleUpdate(NULL);
    freopen("sdmc:/switch/wd2/layer_log.txt", "w", stderr);
    FILE* f = fopen("sdmc:/switch/wd2/layer.txt", "w");
    if (!f) return 1;
    const int bad = wd2_layer_test(f);
    wd2_vmem_dump(f);
    fprintf(f, "END\n");
    fclose(f);
    printf("%s\n", bad ? "FAILED, see layer.txt" : "PASSED");
    consoleUpdate(NULL);
    svcSleepThread(3000000000ll);
    consoleExit(NULL);
    return bad;
}
