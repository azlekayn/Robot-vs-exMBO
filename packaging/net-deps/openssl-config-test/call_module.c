/* Calls exmbonet_init(NULL); the module must initialise OpenSSL without reading a config,
 * then reject the null host. Used under Wine with a planted openssl.cnf. */
#include <windows.h>
#include <stdio.h>
typedef int (*init_fn)(const void *host);
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    HMODULE module = LoadLibraryA(argv[1]);
    if (!module) { printf("load failed %lu\n", GetLastError()); return 1; }
    init_fn init = (init_fn)GetProcAddress(module, "exmbonet_init");
    if (!init) { printf("no init export\n"); return 1; }
    int rc = init(NULL);
    printf("init(NULL)=%d (expected -1)\n", rc);
    return 0;
}
