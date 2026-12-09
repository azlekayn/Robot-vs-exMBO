#ifndef EXMBO_RUNTIME_DLC_DIAG_H
#define EXMBO_RUNTIME_DLC_DIAG_H
/* Opt-in DLC/AppContent diagnostics (EXMBO_DLC_DIAG=1).
 *
 * Host-side only: no guest-code hooks, no return-value changes, no host paths,
 * no keys or save bytes. Each record is one stdout line beginning "DLC-DIAG:"
 * and is formatted into one buffer and written with one stdio call, so records
 * do not interleave. t= is monotonic seconds; use differences, not the value. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

static inline int runtime_dlc_diag_enabled(void) {
    const char *v=getenv("EXMBO_DLC_DIAG");
    return v && v[0]=='1' && v[1]=='\0';
}
static inline double runtime_dlc_diag_now(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, counter;
    if (!QueryPerformanceFrequency(&freq) || !freq.QuadPart) return 0;
    if (!QueryPerformanceCounter(&counter)) return 0;
    return (double)counter.QuadPart/(double)freq.QuadPart;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) return 0;
    return (double)ts.tv_sec+(double)ts.tv_nsec/1e9;
#endif
}
static inline void runtime_dlc_diag_log(const char *fmt,...) {
    if (!runtime_dlc_diag_enabled()) return;
    char record[512];
    int prefix=snprintf(record,sizeof record,"DLC-DIAG: t=%.3f ",runtime_dlc_diag_now());
    if (prefix<0) return;
    size_t used=(size_t)prefix<(sizeof record)?(size_t)prefix:sizeof record-1;
    va_list ap;
    va_start(ap,fmt);
    size_t room=sizeof record-used;
    int body=vsnprintf(record+used,room,fmt,ap);
    va_end(ap);
    if (body<0) return;
    used+=(size_t)body<room?(size_t)body:room-1;
    if (used<sizeof record-1) record[used++]='\n';
    fwrite(record,1,used,stdout);
    fflush(stdout);
}
#endif
