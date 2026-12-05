/* Harmless test provider: writes a marker if the loader actually loads this module. */
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
static void mark(void) {
    const char *path = getenv("EXMBO_OSSL_TEST_MARKER");
    if (!path) return;
    FILE *f = fopen(path, "wb");
    if (f) { fputs("loaded\n", f); fclose(f); }
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)instance; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) mark();
    return TRUE;
}
#else
__attribute__((constructor)) static void mark(void) {
    const char *path = getenv("EXMBO_OSSL_TEST_MARKER");
    if (!path) return;
    FILE *f = fopen(path, "wb");
    if (f) { fputs("loaded\n", f); fclose(f); }
}
#endif
/* Minimal provider entry point, so a real provider load would also find the symbol. */
typedef struct { int unused; } OSSL_CORE_HANDLE;
typedef struct { int unused; } OSSL_DISPATCH;
int OSSL_provider_init(const OSSL_CORE_HANDLE *handle, const OSSL_DISPATCH *in,
                       const OSSL_DISPATCH **out, void **provctx) {
    (void)handle; (void)in; (void)out; (void)provctx;
    return 0;
}
