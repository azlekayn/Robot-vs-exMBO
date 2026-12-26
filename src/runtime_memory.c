/* PS4 virtual memory: direct (physical) pool, flexible memory, reservations,
 * protection changes and queries. One sparse memfd backs the whole direct
 * pool, so any mapping of any physical range aliases the same storage.
 * Windows: a pagefile-backed section plays the memfd's part, and the PS4 user range is
 * reserved as one placeholder that views of the section replace (VirtualAlloc2/MapViewOfFile3,
 * as shadPS4 does); see the "host mappings" section below.
 * Guest addresses are placed below 1 TiB (PS4 user range): GPU descriptors
 * encode 40-bit addresses, so host-default 0x7f... addresses would not fit. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
/* sceKernelGetDirectMemorySize on retail PS4: 5056 MiB. EXMBO_DMEM_MB raises it (the resolution
 * patches above 1080p need about 4 GiB more; run.sh sets it). */
static uint64_t pool_size_bytes(void) {
    static uint64_t size;
    if (!size) {
        const char *env = getenv("EXMBO_DMEM_MB");
        uint64_t mb = env ? strtoull(env, NULL, 10) : 0;
        if (mb < 5056 || mb > 16384) mb = 5056;
        size = mb * 1024 * 1024;
    }
    return size;
}
#define POOL_SIZE pool_size_bytes()
#define FLEXIBLE_SIZE (UINT64_C(448) * 1024 * 1024)
#define PAGE UINT64_C(16384)
#define USER_MIN UINT64_C(0x1000000000)
/* Anonymous/flexible memory without a hint goes here, above the range games lay their
 * fixed-hint direct-memory arena in (MBON maps 1 MiB blocks at 0x1000b00000 upward and stops
 * when a hint collides: a flexible block in that range failed its map and it wrote anyway). */
#define ANON_MIN UINT64_C(0x2000000000)
#define USER_MAX UINT64_C(0xfc00000000)
/* Host-owned memory the guest can see (image, stacks, trampolines) lives in
 * [LOW_MIN, USER_MIN): PS4 code packs pointers into 40-bit fields. */
#define LOW_MIN UINT64_C(0x0800000000)
/* Top of the PS4 system-managed range, below the low area: older games (Knack, SDK 1.0) map
 * direct memory there at fixed addresses (0x7f0000000). Windows reserves it like the user range.
 * ponytail: [0x400000, SYSTEM_MIN) stays unreserved (the host exe and heaps live there); a fixed
 * map below SYSTEM_MIN stops, reserve more if a game needs it. */
#define SYSTEM_MIN UINT64_C(0x0400000000)
#define INVALID ((int32_t)UINT32_C(0x80020016))
#define NO_MEMORY ((int32_t)UINT32_C(0x8002000c))
#define ACCESS ((int32_t)UINT32_C(0x8002000d))
#define NO_SPACE ((int32_t)UINT32_C(0x80020023))
#define MAP_FIXED_FLAG 0x10
#define MAP_NO_OVERWRITE 0x80
enum { KIND_RESERVED=1, KIND_DIRECT, KIND_FLEXIBLE };
typedef struct { uint64_t start, size; int type, used; } Block;
/* Direct-memory allocations live in a table that grows with the guest. It used to be a fixed
 * 4096-entry array: MBON fills a 1 MiB block pool sized from sceKernelGetDirectMemorySize(), so
 * with ~70 blocks already live the 4096th slot was the real limit and AllocateDirectMemory began
 * returning NO_SPACE while ~1 GiB of the 5056 MiB pool was still free. The game then retried the
 * same allocation forever and never reached video init (black 0x0 window, issue #1). */
static Block *blocks; static size_t block_count, block_capacity;
static int block_grow(size_t need) {
    if (need <= block_capacity) return 0;
    if (need > SIZE_MAX / sizeof(*blocks)) return -1;
    size_t capacity = block_capacity ? block_capacity : 256;
    while (capacity < need) {
        if (capacity > SIZE_MAX / 2) { capacity = need; break; }
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(*blocks)) return -1;
    Block *next = realloc(blocks, capacity * sizeof(*next));
    if (!next) return -1;
    memset(next + block_capacity, 0, (capacity - block_capacity) * sizeof(*next));
    blocks = next; block_capacity = capacity;
    return 0;
}
/* An unused slot, or a new one at the end; -1 only when the host is out of memory or the index
 * would not fit the int handles used by the allocator. */
static int block_new(void) {
    for (size_t i = 0; i < block_count; ++i) if (!blocks[i].used) return (int)i;
    if (block_count >= (size_t)INT_MAX || block_grow(block_count + 1)) return -1;
    return (int)block_count++;
}
/* Memory diagnostics: the first EXMBO_MEM_DIAG direct-memory HLE calls (default 512, 0 disables
 * everything including the failure lines) print their arguments and result, and failures keep
 * printing after that (bounded). The counters are atomic: guest threads call the HLE concurrently
 * and a data race could lose lines or reset the budget. The host line is printed once, outside the
 * region lock. */
static pthread_once_t mem_diag_once = PTHREAD_ONCE_INIT;
static atomic_int mem_diag_enabled;
static atomic_int mem_diag_left;
static atomic_int mem_diag_fail_left;
static void mem_diag_host(const char *why);
static void mem_diag_init(void) {
    const char *env = getenv("EXMBO_MEM_DIAG");
    long n = env ? strtol(env, NULL, 10) : 512;
    if (n < 0) n = 0;
    if (n > 1000000) n = 1000000;
    atomic_store_explicit(&mem_diag_enabled, n > 0, memory_order_relaxed);
    atomic_store_explicit(&mem_diag_left, (int)n, memory_order_relaxed);
    atomic_store_explicit(&mem_diag_fail_left, 64, memory_order_relaxed);
    if (n > 0) mem_diag_host("creating the guest memory pool");
}
static int mem_diag_on(void) {
    pthread_once(&mem_diag_once, mem_diag_init);
    return atomic_load_explicit(&mem_diag_enabled, memory_order_relaxed);
}
static int mem_diag_take(void) {
    if (!mem_diag_on()) return 0;
    int n = atomic_load_explicit(&mem_diag_left, memory_order_relaxed);
    while (n > 0)
        if (atomic_compare_exchange_weak_explicit(&mem_diag_left, &n, n - 1,
                memory_order_relaxed, memory_order_relaxed)) return 1;
    return 0;
}
static int mem_diag_log(int failed) {
    if (mem_diag_take()) return 1;
    if (!failed || !mem_diag_on()) return 0;
    int n = atomic_load_explicit(&mem_diag_fail_left, memory_order_relaxed);
    while (n > 0)
        if (atomic_compare_exchange_weak_explicit(&mem_diag_fail_left, &n, n - 1,
                memory_order_relaxed, memory_order_relaxed)) return 1;
    return 0;
}
static void mem_diag_host(const char *why) {
#ifdef _WIN32
    MEMORYSTATUSEX m; memset(&m, 0, sizeof(m)); m.dwLength = sizeof(m);
    if (GlobalMemoryStatusEx(&m))
        printf("MEM host: %s: RAM total=%" PRIu64 " MiB avail=%" PRIu64 " MiB, commit limit=%" PRIu64
               " MiB avail=%" PRIu64 " MiB\n", why, m.ullTotalPhys >> 20, m.ullAvailPhys >> 20,
               m.ullTotalPageFile >> 20, m.ullAvailPageFile >> 20);
    else
        printf("MEM host: %s: GlobalMemoryStatusEx failed, error %lu\n", why, GetLastError());
#else
    uint64_t total=0, avail=0, commit_limit=0, committed=0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long kb;
            if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) total = kb;
            else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) avail = kb;
            else if (sscanf(line, "CommitLimit: %llu kB", &kb) == 1) commit_limit = kb;
            else if (sscanf(line, "Committed_AS: %llu kB", &kb) == 1) committed = kb;
        }
        fclose(f);
    }
    printf("MEM host: %s: RAM total=%" PRIu64 " MiB avail=%" PRIu64 " MiB, commit limit=%" PRIu64
           " MiB committed=%" PRIu64 " MiB\n", why, total >> 10, avail >> 10, commit_limit >> 10, committed >> 10);
#endif
}
/* name: the one given to sceKernelMapNamed*Memory, returned by sceKernelVirtualQuery. MBON keeps each
 * flexible block's size there and frees the block with munmap(address, strtol(name)): without the
 * name it unmapped 0 bytes and its heap kept growing until direct memory ran out (guest fault 0x93cd1). */
typedef struct { uintptr_t start, end; int kind, prot, type; uint64_t phys; char name[32]; } Vma;
typedef struct {
    uintptr_t start, end; uint64_t offset; int32_t protection, memory_type;
    uint8_t flags; char name[32]; /* the flag bits share one byte: name is at 0x21 (MBON reads it there) */
} VirtualQueryInfo; /* flags: flexible, direct, stack, pooled, committed */
typedef struct { void *start; uint64_t offset, length; int8_t prot, type; int16_t reserved; int32_t operation; } BatchEntry;
_Static_assert(sizeof(VirtualQueryInfo)==72 && offsetof(VirtualQueryInfo,name)==0x21,"PS4 virtual query info layout");
_Static_assert(sizeof(BatchEntry)==32,"PS4 batch map entry layout");

/* Region table lock. Lookups (GPU per-draw queries, VirtualQuery, GPU page
 * protection) share it; map/unmap/protect take it exclusively. Both nest: code
 * under the lock may write guest memory, and a GPU-tracked page then faults into
 * runtime_memory_gpu_protect on the same thread. Readers nest because glibc's
 * default rwlock prefers readers; a thread holding it exclusively skips relocking. */
static pthread_rwlock_t lock=PTHREAD_RWLOCK_INITIALIZER;
static __thread unsigned exclusive_depth;
/* Odd while a writer holds the lock; readers' region caches are valid for one even value. */
static uint64_t table_generation;
static void write_lock(void) {
    if (!exclusive_depth++) { pthread_rwlock_wrlock(&lock); __atomic_add_fetch(&table_generation,1,__ATOMIC_ACQ_REL); }
}
static void write_unlock(void) {
    if (!--exclusive_depth) { __atomic_add_fetch(&table_generation,1,__ATOMIC_RELEASE); pthread_rwlock_unlock(&lock); }
}
static void read_lock(void) { if (!exclusive_depth) pthread_rwlock_rdlock(&lock); }
static void read_unlock(void) { if (!exclusive_depth) pthread_rwlock_unlock(&lock); }
static Vma *vmas; static size_t vma_count, vma_capacity;
#ifndef _WIN32
static int pool_fd=-1;
#endif
static unsigned char *backing_base; /* second view of the pool: host writes bypass guest/GPU page protection */
#define FLEX_SPAN (UINT64_C(1024) * 1024 * 1024)
static uint64_t flex_bitmap[FLEX_SPAN/PAGE/64];
/* GPU hooks (exmbogpu): notified outside the lock, in order, after each operation. */
typedef void (*GpuRange)(uintptr_t address, uint64_t size);
static GpuRange hook_map, hook_unmap, hook_invalidate;
enum { HOOK_MAP, HOOK_UNMAP, HOOK_INVALIDATE };
typedef struct { int kind; uintptr_t address; uint64_t size; } PendingHook;
/* Grows as needed: one unmap over many regions queues one notice per region (a Greater Rift freed
 * more than 64 at once and the fixed queue stopped the game, GitHub #60). */
static PendingHook *pending; static size_t pending_count, pending_capacity;
static int mem_debug(void) { static int on = -1; if (on < 0) on = getenv("EXMBO_MEM_DEBUG") != NULL; return on; }
/* EXMBO_DMEM_TRACE=1 (development): every direct-memory allocate/release/unmap with the guest
 * call chain (image offsets, from the rbp chain; reads go through process_vm_readv so a bad frame
 * cannot fault). Finds who holds memory when a game's heap keeps growing (MBON: about 500 MiB a battle). */
static int dmem_trace(void) { static int on = -1; if (on < 0) on = getenv("EXMBO_DMEM_TRACE") != NULL; return on; }
#ifndef _WIN32
#include <sys/uio.h>
static void guest_chain(const void *frame, char *out, size_t size) {
    const uintptr_t base=(uintptr_t)runtime_image_base();
    uintptr_t rbp=(uintptr_t)frame;
    size_t used=0; out[0]=0;
    for (int depth=0; depth<10 && rbp && !(rbp&7); ++depth) {
        uintptr_t pair[2];
        struct iovec local={pair,sizeof(pair)}, remote={(void *)rbp,sizeof(pair)};
        if (process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(pair)) break;
        uintptr_t ret=pair[1];
        if (ret-base<UINT64_C(0x10000000)) {
            int n=snprintf(out+used,size-used," %" PRIxPTR,ret-base);
            if (n<0 || (size_t)n>=size-used) break;
            used+=(size_t)n;
        }
        if (pair[0]<=rbp || pair[0]-rbp>UINT64_C(0x1000000)) break;
        rbp=pair[0];
    }
}
#else
static void guest_chain(const void *frame, char *out, size_t size) { (void)frame; if (size) out[0]=0; }
#endif
static size_t allocations, maps, flexible_maps, protects, queries;
static uint64_t live_bytes, flexible_bytes;

static int valid_alignment(uint64_t a) { return a >= PAGE && a <= POOL_SIZE && !(a & (a-1)); }
static uint64_t align_up(uint64_t n, uint64_t a) { return (n+a-1) & ~(a-1); }
static int host_prot(int prot) {
    /* GPU read/write bits (0x10/0x20) need host access for the future GPU backend. */
    return ((prot & 0x11) ? PROT_READ : 0) | ((prot & 0x22) ? PROT_WRITE|PROT_READ : 0) | ((prot & 4) ? PROT_EXEC|PROT_READ : 0);
}
#ifdef _WIN32
/* ---- host mappings (Windows) ----
 * [SYSTEM_MIN,LOW_MIN) and [USER_MIN,USER_MAX) are covered by regions, each one placeholder or one view of the
 * section. Mapping a range carves it out as a single placeholder first: views overlapping
 * it are unmapped, placeholders coalesced and split, and the parts of views outside the
 * range mapped again with the page protections they had (GPU page tracking included). */
typedef struct { uintptr_t start, end; uint64_t phys; int mapped; } HostRegion;
typedef struct { uintptr_t start, end; DWORD protect; } ProtRun;
static HostRegion *regions; static size_t region_count, region_capacity;
static HANDLE section;
static DWORD win_prot(int prot) {
    if (prot & PROT_EXEC) return (prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE : (prot & PROT_READ) ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    if (prot & PROT_WRITE) return PAGE_READWRITE;
    return (prot & PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS;
}
static void win_fail(const char *what, uintptr_t address, uint64_t size) {
    fprintf(stderr,"STOP: %s failed at %p (+0x%" PRIx64 "), error %lu\n",what,(void *)address,size,GetLastError());
    exit(21);
}
static size_t region_index(uintptr_t a) { /* first region with end > a */
    size_t lo=0, hi=region_count;
    while (lo<hi) { size_t mid=(lo+hi)/2; if (regions[mid].end<=a) lo=mid+1; else hi=mid; }
    return lo;
}
static void region_insert(size_t at, HostRegion r) {
    if (region_count==region_capacity) {
        size_t capacity=region_capacity ? region_capacity*2 : 256;
        HostRegion *next=realloc(regions,capacity*sizeof(*regions));
        if (!next) { fputs("Out of memory (host regions)\n",stderr); exit(1); }
        regions=next; region_capacity=capacity;
    }
    memmove(regions+at+1,regions+at,(region_count-at)*sizeof(*regions));
    regions[at]=r; ++region_count;
}
static void region_erase(size_t at, size_t n) {
    memmove(regions+at,regions+at+n,(region_count-at-n)*sizeof(*regions)); region_count-=n;
}
/* The guest ranges are reserved before anything else can be placed there (runtime_start). */
void runtime_memory_reserve(void) {
    if (region_count) return;
    if (!VirtualAlloc2(NULL,(void *)SYSTEM_MIN,LOW_MIN-SYSTEM_MIN,MEM_RESERVE|MEM_RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0))
        win_fail("reserving the PS4 system-managed range",SYSTEM_MIN,LOW_MIN-SYSTEM_MIN);
    if (!VirtualAlloc2(NULL,(void *)USER_MIN,USER_MAX-USER_MIN,MEM_RESERVE|MEM_RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0))
        win_fail("reserving the PS4 address range (link with --disable-high-entropy-va)",USER_MIN,USER_MAX-USER_MIN);
    region_insert(0,(HostRegion){SYSTEM_MIN,LOW_MIN,0,0});
    region_insert(1,(HostRegion){USER_MIN,USER_MAX,0,0});
}
static void view_map(const HostRegion *r, DWORD protect) {
    DWORD initial=protect==PAGE_NOACCESS ? PAGE_READWRITE : protect, old;
    if (!MapViewOfFile3(section,GetCurrentProcess(),(void *)r->start,r->phys,r->end-r->start,MEM_REPLACE_PLACEHOLDER,initial,NULL,0))
        win_fail("MapViewOfFile3",r->start,r->end-r->start);
    if (initial!=protect && !VirtualProtect((void *)r->start,r->end-r->start,protect,&old))
        win_fail("VirtualProtect",r->start,r->end-r->start);
}
static size_t save_protections(uintptr_t start, uintptr_t end, ProtRun **runs, size_t count, size_t *capacity) {
    for (uintptr_t at=start; at<end;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void *)at,&m,sizeof(m))) win_fail("VirtualQuery",at,0);
        uintptr_t next=(uintptr_t)m.BaseAddress+m.RegionSize;
        if (next>end) next=end;
        if (count==*capacity) { *capacity=*capacity ? *capacity*2 : 16; *runs=realloc(*runs,*capacity*sizeof(**runs)); }
        (*runs)[count++]=(ProtRun){at,next,m.Protect};
        at=next;
    }
    return count;
}
/* Leaves [a,b) as exactly one unmapped placeholder; returns its region index. */
static size_t carve_host(uintptr_t a, uintptr_t b) {
    size_t first=region_index(a), last=first;
    if (first==region_count || regions[first].start>a) win_fail("guest range outside the reservation",a,b-a);
    while (last<region_count && regions[last].start<b) ++last;
    if (regions[last-1].end<b) win_fail("guest range outside the reservation",a,b-a);
    for (size_t i=first;i+1<last;++i) /* the two reservations do not touch */
        if (regions[i].end!=regions[i+1].start) win_fail("guest range outside the reservation",a,b-a);
    uintptr_t lo=regions[first].start, hi=regions[last-1].end;
    HostRegion left=regions[first], right=regions[last-1];
    int keep_left=left.mapped && lo<a, keep_right=right.mapped && b<hi;
    if (first==last-1 && !left.mapped && lo==a && hi==b) return first;
    ProtRun *runs=NULL; size_t nruns=0, capacity=0, left_runs=0;
    if (keep_left) left_runs=nruns=save_protections(lo,a,&runs,nruns,&capacity);
    if (keep_right) nruns=save_protections(b,hi,&runs,nruns,&capacity);
    for (size_t i=first;i<last;++i) if (regions[i].mapped) {
        if (!UnmapViewOfFile2(GetCurrentProcess(),(void *)regions[i].start,MEM_PRESERVE_PLACEHOLDER))
            win_fail("UnmapViewOfFile2",regions[i].start,regions[i].end-regions[i].start);
    }
    if (last-first>1 && !VirtualFree((void *)lo,hi-lo,MEM_RELEASE|MEM_COALESCE_PLACEHOLDERS))
        win_fail("coalescing placeholders",lo,hi-lo);
    region_erase(first,last-first);
    region_insert(first,(HostRegion){lo,hi,0,0});
    size_t at=first;
    if (lo<a) {
        if (!VirtualFree((void *)lo,a-lo,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) win_fail("splitting a placeholder",lo,a-lo);
        regions[at].end=a;
        region_insert(at+1,(HostRegion){a,hi,0,0});
        if (keep_left) {
            regions[at].phys=left.phys; regions[at].mapped=1;
            view_map(&regions[at],PAGE_READWRITE);
        }
        ++at;
    }
    if (b<hi) {
        if (!VirtualFree((void *)a,b-a,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) win_fail("splitting a placeholder",a,b-a);
        regions[at].end=b;
        region_insert(at+1,(HostRegion){b,hi,0,0});
        if (keep_right) {
            regions[at+1].phys=right.phys+(b-right.start); regions[at+1].mapped=1;
            view_map(&regions[at+1],PAGE_READWRITE);
        }
    }
    for (size_t i=0;i<nruns;++i) {
        DWORD old;
        if (runs[i].protect!=PAGE_READWRITE && !VirtualProtect((void *)runs[i].start,runs[i].end-runs[i].start,runs[i].protect,&old))
            win_fail("restoring page protection",runs[i].start,runs[i].end-runs[i].start);
    }
    (void)left_runs;
    free(runs);
    return at;
}
static int host_map(uintptr_t address, uint64_t size, int prot, int reserved, uint64_t phys) {
    size_t i=carve_host(address,address+size);
    if (reserved) return 0;
    regions[i].phys=phys; regions[i].mapped=1;
    view_map(&regions[i],win_prot(prot));
    return 0;
}
static int host_unmap(uintptr_t address, uint64_t size) { carve_host(address,address+size); return 0; }
static int host_protect(uintptr_t address, uint64_t size, int prot) {
    DWORD protect=win_prot(prot), old;
    uintptr_t end=address+size;
    for (size_t i=region_index(address); i<region_count && regions[i].start<end; ++i) {
        if (!regions[i].mapped) continue;
        uintptr_t a=regions[i].start>address ? regions[i].start : address, b=regions[i].end<end ? regions[i].end : end;
        if (!VirtualProtect((void *)a,b-a,protect,&old)) return -1;
    }
    return 0;
}
/* Released pages read as zero when reused, like the memfd's punched holes. */
static void host_discard(uint64_t phys, uint64_t size) { memset(backing_base+phys,0,size); }
/* Direct memory occupies [0,POOL_SIZE) of the section, flexible memory [POOL_SIZE,+FLEX_SPAN). */
static int pool(void) {
    if (backing_base) return 0;
    runtime_memory_reserve();
    uint64_t bytes=POOL_SIZE+FLEX_SPAN;
    section=CreateFileMapping2(INVALID_HANDLE_VALUE,NULL,FILE_MAP_ALL_ACCESS,PAGE_EXECUTE_READWRITE,SEC_COMMIT,bytes,NULL,NULL,0);
    if (!section) { fprintf(stderr,"Runtime: cannot create %" PRIu64 " MiB of guest memory (error %lu); is the page file large enough?\n",bytes>>20,GetLastError()); return -1; }
    backing_base=MapViewOfFile3(section,GetCurrentProcess(),NULL,0,bytes,0,PAGE_READWRITE,NULL,0);
    return backing_base ? 0 : -1;
}
#else
/* Direct memory occupies [0,POOL_SIZE) of the memfd, flexible memory [POOL_SIZE,+FLEX_SPAN). */
static int pool(void) {
    if (pool_fd>=0) return 0;
    pool_fd=memfd_create("sanctuary-guest-memory", MFD_CLOEXEC);
    if (pool_fd<0 || ftruncate(pool_fd,(off_t)(POOL_SIZE+FLEX_SPAN))) return -1;
    void *view=mmap(NULL,POOL_SIZE+FLEX_SPAN,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_NORESERVE,pool_fd,0);
    if (view==MAP_FAILED) return -1;
    backing_base=view;
    return 0;
}
void runtime_memory_reserve(void) {}
static int host_map(uintptr_t address, uint64_t size, int prot, int reserved, uint64_t phys) {
    void *mapped = !reserved
        ? mmap((void *)address,size,prot,MAP_SHARED|MAP_FIXED,pool_fd,(off_t)phys)
        : mmap((void *)address,size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE|MAP_FIXED,-1,0);
    return mapped==MAP_FAILED ? -1 : 0;
}
static int host_unmap(uintptr_t address, uint64_t size) { return munmap((void *)address,size); }
static int host_protect(uintptr_t address, uint64_t size, int prot) { return mprotect((void *)address,size,prot); }
static void host_discard(uint64_t phys, uint64_t size) {
    fallocate(pool_fd,FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)phys,(off_t)size);
}
#endif
static void queue_hook(int kind, uintptr_t address, uint64_t size) {
    GpuRange hook = kind==HOOK_MAP ? hook_map : kind==HOOK_UNMAP ? hook_unmap : hook_invalidate;
    if (!hook) return;
    if (pending_count==pending_capacity) {
        size_t capacity=pending_capacity ? pending_capacity*2 : 64;
        PendingHook *grown=realloc(pending,capacity*sizeof(*pending));
        if (!grown) { fputs("STOP: GPU hook queue: out of memory\n",stderr); exit(21); }
        pending=grown; pending_capacity=capacity;
    }
    pending[pending_count++]=(PendingHook){kind,address,size};
}
/* Runs queued GPU notifications; callers invoke it after dropping the lock. */
static void flush_hooks(void) {
    for (;;) {
        write_lock();
        if (!pending_count) { write_unlock(); return; }
        PendingHook h=pending[0];
        memmove(pending,pending+1,--pending_count*sizeof(*pending));
        GpuRange hook = h.kind==HOOK_MAP ? hook_map : h.kind==HOOK_UNMAP ? hook_unmap : hook_invalidate;
        write_unlock();
        if (hook) hook(h.address,h.size);
    }
}
static int flex_test(uint64_t page) { return (int)((flex_bitmap[page/64]>>(page%64))&1); }
static void flex_set(uint64_t first, uint64_t count, int used) {
    for (uint64_t p=first;p<first+count;++p) {
        if (used) flex_bitmap[p/64]|=UINT64_C(1)<<(p%64); else flex_bitmap[p/64]&=~(UINT64_C(1)<<(p%64));
    }
}
static uint64_t flex_alloc(uint64_t size) {
    uint64_t pages=size/PAGE, total=FLEX_SPAN/PAGE, run=0;
    for (uint64_t p=0;p<total;++p) {
        run = flex_test(p) ? 0 : run+1;
        if (run==pages) { flex_set(p+1-pages,pages,1); return POOL_SIZE+(p+1-pages)*PAGE; }
    }
    return UINT64_MAX;
}
static void flex_free(uint64_t phys, uint64_t size) {
    flex_set((phys-POOL_SIZE)/PAGE,size/PAGE,0);
    host_discard(phys,size);
}
static size_t vma_index(uintptr_t a) { /* first VMA with end > a */
    size_t lo=0, hi=vma_count;
    while (lo<hi) { size_t mid=(lo+hi)/2; if (vmas[mid].end<=a) lo=mid+1; else hi=mid; }
    return lo;
}
static int vma_insert(size_t at, Vma v) {
    if (vma_count==vma_capacity) {
        size_t capacity=vma_capacity ? vma_capacity*2 : 256;
        Vma *next=realloc(vmas,capacity*sizeof(*vmas));
        if (!next) return -1;
        vmas=next; vma_capacity=capacity;
    }
    memmove(vmas+at+1,vmas+at,(vma_count-at)*sizeof(*vmas));
    vmas[at]=v; ++vma_count; return 0;
}
static void vma_erase(size_t at, size_t n) {
    memmove(vmas+at,vmas+at+n,(vma_count-at-n)*sizeof(*vmas)); vma_count-=n;
}
static int split_at(uintptr_t a) {
    size_t i=vma_index(a);
    if (i==vma_count || vmas[i].start>=a) return 0;
    Vma right=vmas[i];
    right.start=a;
    /* phys is the offset of THIS piece for both backed kinds: flex_free and
     * runtime_memory_write_backing read it that way. A reserved range has no backing. */
    if (right.kind==KIND_DIRECT || right.kind==KIND_FLEXIBLE) right.phys+=a-vmas[i].start;
    vmas[i].end=a;
    return vma_insert(i+1,right);
}
/* Range [start,end) split on its edges; returns the first index inside it. */
static size_t carve(uintptr_t start, uintptr_t end, int *error) {
    *error = split_at(start) || split_at(end);
    return vma_index(start);
}
static int covered(uintptr_t start, uintptr_t end, int allow_reserved) {
    size_t i=vma_index(start); uintptr_t at=start;
    for (; at<end; ++i) {
        if (i==vma_count || vmas[i].start>at || (!allow_reserved && vmas[i].kind==KIND_RESERVED)) return 0;
        at=vmas[i].end;
    }
    return 1;
}
static int overlaps(uintptr_t start, uintptr_t end, int ignore_reserved) {
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (!ignore_reserved || vmas[i].kind!=KIND_RESERVED) return 1;
    return 0;
}
/* First-fit search in the PS4 user range, starting from the hint. */
static uintptr_t find_free(uintptr_t hint, uint64_t size, uint64_t alignment) {
    uintptr_t at=align_up(hint<USER_MIN ? USER_MIN : hint, alignment);
    for (size_t i=vma_index(at); at+size<=USER_MAX; ++i) {
        if (i==vma_count || vmas[i].start>=at+size) return at;
        at=align_up(vmas[i].end,alignment);
    }
    return 0;
}
static void drop_range(uintptr_t start, uintptr_t end) {
    int error; size_t i=carve(start,end,&error), n=0;
    while (i+n<vma_count && vmas[i+n].end<=end && vmas[i+n].start>=start) {
        if (vmas[i+n].kind==KIND_FLEXIBLE) {
            flexible_bytes-=vmas[i+n].end-vmas[i+n].start;
            flex_free(vmas[i+n].phys,vmas[i+n].end-vmas[i+n].start);
        }
        ++n;
    }
    vma_erase(i,n);
}
/* Places a host mapping; with MAP_FIXED it replaces what the guest had there. */
static int32_t place(void **inout, uint64_t size, int prot, int flags, uint64_t alignment,
                     int kind, int type, uint64_t phys) {
    uintptr_t address=(uintptr_t)*inout;
    if (flags & MAP_FIXED_FLAG) {
        if (!address || address%PAGE) return INVALID;
        if ((flags & MAP_NO_OVERWRITE) && overlaps(address,address+size,1)) return NO_MEMORY;
    } else {
        uintptr_t search=address ? address : ANON_MIN;
        address=find_free(search,size,alignment);
        if (!address) return NO_MEMORY;
    }
    if (host_map(address,size,host_prot(prot),kind==KIND_RESERVED,phys)) return NO_MEMORY;
    void *mapped=(void *)address;
    drop_range(address,address+size);
    if (vma_insert(vma_index(address),(Vma){address,address+size,kind,prot,type,phys,{0}})) return NO_MEMORY;
    if (kind==KIND_FLEXIBLE) flexible_bytes+=size;
    if (kind!=KIND_RESERVED) queue_hook(HOOK_MAP,address,size);
    *inout=mapped;
    return 0;
}
static int block_type(uint64_t phys) {
    for (size_t i=0;i<block_count;++i)
        if (blocks[i].used && phys>=blocks[i].start && phys-blocks[i].start<blocks[i].size) return blocks[i].type;
    return -1;
}
static int direct_range_allocated(uint64_t phys, uint64_t size) {
    for (uint64_t at=phys; at<phys+size;) {
        int found=0;
        for (size_t i=0;i<block_count;++i) if (blocks[i].used && at>=blocks[i].start && at-blocks[i].start<blocks[i].size) {
            at=blocks[i].start+blocks[i].size; found=1; break;
        }
        if (!found) return 0;
    }
    return 1;
}

static ABI uint64_t direct_size(void) { return POOL_SIZE; }
uint64_t runtime_memory_flexible_available(void) {
    read_lock();
    uint64_t used=flexible_bytes;
    read_unlock();
    return used<FLEXIBLE_SIZE ? FLEXIBLE_SIZE-used : 0;
}
static ABI int32_t direct_allocate(int64_t low, int64_t high, uint64_t size,
                                  uint64_t alignment, int type, int64_t *out) {
    if (!alignment) alignment = PAGE;
    int32_t rc = 0; int64_t got = 0;
    if (!out || low < 0 || high < 0 || !size || size % PAGE || !valid_alignment(alignment) || type < 0 || type > 10)
        { rc = INVALID; goto done; }
    uint64_t end = (uint64_t)high < POOL_SIZE ? (uint64_t)high : POOL_SIZE;
    if ((uint64_t)low >= end || size > end - (uint64_t)low) { rc = NO_SPACE; goto done; }
    write_lock();
    if (pool()) { write_unlock(); rc = NO_MEMORY; goto done; }
    uint64_t start = align_up((uint64_t)low, alignment);
    for (;;) {
        if (start > end || size > end-start) { write_unlock(); rc = NO_SPACE; goto done; }
        int overlap = 0;
        for (size_t i=0; i<block_count; ++i) {
            Block b = blocks[i];
            if (b.used && start < b.start+b.size && b.start < start+size) {
                start = align_up(b.start+b.size, alignment); overlap = 1; break;
            }
        }
        if (!overlap) break;
    }
    int slot = block_new();
    if (slot < 0) { write_unlock(); rc = NO_MEMORY; goto done; }
    blocks[slot] = (Block){start, size, type, 1}; *out = (int64_t)start; got = (int64_t)start;
    ++allocations; live_bytes += size;
    write_unlock();
    if (dmem_trace()) {
        char chain[256]; guest_chain(__builtin_frame_address(0),chain,sizeof(chain));
        printf("DMEM alloc 0x%" PRIx64 " +0x%" PRIx64 " type=%d live=%" PRIu64 "M from%s\n", start, size, type, live_bytes>>20, chain);
    } else
    printf("Runtime: direct allocation offset=0x%" PRIx64 ", size=%" PRIu64 " bytes, type=%d\n", start, size, type);
done:
    if (mem_diag_log(rc != 0))
        printf("MEM alloc low=0x%" PRIx64 " high=0x%" PRIx64 " size=%" PRIu64 " align=%" PRIu64
               " type=%d -> rc=%#x out=0x%" PRIx64 "\n", (uint64_t)low, (uint64_t)high, size, alignment, type, (unsigned)rc, (uint64_t)got);
    return rc;
}
static int by_start(const void *a, const void *b) {
    uint64_t x=((const Block *)a)->start, y=((const Block *)b)->start;
    return x<y ? -1 : x>y;
}
/* The largest free aligned direct-memory range in [low,high): its start and size. */
static ABI int32_t direct_available(int64_t low, int64_t high, uint64_t alignment, int64_t *start_out, uint64_t *size_out) {
    if (!alignment) alignment = PAGE;
    int32_t rc = 0; int64_t best_start=0; uint64_t best_size=0;
    if (!start_out || !size_out || low < 0 || high <= low || !valid_alignment(alignment)) { rc = INVALID; goto done; }
    uint64_t end = (uint64_t)high < POOL_SIZE ? (uint64_t)high : POOL_SIZE;
    write_lock();
    size_t n=0;
    Block *used = block_count ? malloc(block_count*sizeof(*used)) : NULL;
    if (block_count && !used) { write_unlock(); rc = NO_MEMORY; goto done; }
    for (size_t i=0;i<block_count;++i) if (blocks[i].used) used[n++]=blocks[i];
    if (n) qsort(used,n,sizeof(*used),by_start);
    uint64_t at=(uint64_t)low;
    for (size_t i=0;i<=n;++i) {
        uint64_t gap_end = i<n ? (used[i].start<end ? used[i].start : end) : end;
        uint64_t s=align_up(at,alignment);
        if (gap_end > s && gap_end-s > best_size) { best_start=s; best_size=gap_end-s; }
        if (i<n && used[i].start+used[i].size > at) at=used[i].start+used[i].size;
    }
    write_unlock();
    free(used);
    if (!best_size) { rc = NO_MEMORY; goto done; }
    *start_out=(int64_t)best_start; *size_out=best_size;
done:
    /* "no free gap" is a normal answer, not a failure worth spending the failure budget on. */
    if (mem_diag_log(rc != 0 && rc != NO_MEMORY))
        printf("MEM available low=0x%" PRIx64 " high=0x%" PRIx64 " align=%" PRIu64
               " -> rc=%#x start=0x%" PRIx64 " size=%" PRIu64 "\n",
               (uint64_t)low, (uint64_t)high, alignment, (unsigned)rc, (uint64_t)best_start, best_size);
    return rc;
}
static int32_t map_direct_locked(void **out, uint64_t size, int prot, int flags, int64_t physical, uint64_t alignment) {
    if (!alignment) alignment=PAGE;
    if (!out || physical < 0 || (uint64_t)physical % PAGE || !size || size % PAGE || !valid_alignment(alignment) ||
        (prot & ~0x37)) return INVALID;
    if (!direct_range_allocated((uint64_t)physical,size)) return INVALID;
    int32_t result=place(out,size,prot,flags,alignment,KIND_DIRECT,block_type((uint64_t)physical),(uint64_t)physical);
    if (!result) ++maps;
    return result;
}
static int mem_debug(void); /* EXMBO_MEM_DEBUG=1: every virtual-memory request, with hints */
static ABI int32_t direct_map(void **out, uint64_t size, int prot, int flags, int64_t physical, uint64_t alignment) {
    void *hint = out ? *out : NULL; /* the caller's hint, before the mapping can replace it */
    if (mem_debug()) printf("MEM direct_map hint=%p size=%" PRIu64 " prot=0x%x flags=0x%x phys=%" PRIx64 " align=%" PRIx64 "\n",
                            hint, size, prot, flags, (uint64_t)physical, alignment);
    write_lock();
    int32_t result=map_direct_locked(out,size,prot,flags,physical,alignment);
    write_unlock();
    flush_hooks();
    if (!result) printf("Runtime: mapped direct memory %p, size=%" PRIu64 ", prot=0x%x\n", *out, size, prot);
    else if (mem_debug()) printf("MEM direct_map FAILED %#x\n", (unsigned)result);
    if (mem_diag_log(result != 0))
        printf("MEM map hint=%p out_ptr=%p size=%" PRIu64 " prot=0x%x flags=0x%x phys=0x%" PRIx64
               " align=%" PRIu64 " -> rc=%#x mapped=%p\n", hint, (void *)out, size, prot, flags,
               (uint64_t)physical, alignment, (unsigned)result, result ? NULL : *out);
    return result;
}
/* The name of the mappings in [start,end) (a new mapping: one region, or the pieces it was split into). */
static void name_range(uintptr_t start, uintptr_t end, const char *name) {
    if (!name) return;
    write_lock();
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (vmas[i].end>start) {
            strncpy(vmas[i].name,name,sizeof(vmas[i].name)-1);
            vmas[i].name[sizeof(vmas[i].name)-1]=0;
        }
    write_unlock();
}
static ABI int32_t direct_map_named(void **out, uint64_t size, int prot, int flags, int64_t physical,
                                    uint64_t alignment, const char *name) {
    int32_t result=direct_map(out,size,prot,flags,physical,alignment);
    if (!result) name_range((uintptr_t)*out,(uintptr_t)*out+size,name);
    return result;
}
static int32_t unmap_locked(uintptr_t start, uint64_t size) {
    if (start%PAGE || !size) return INVALID;
    uint64_t end=start+align_up(size,PAGE);
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (vmas[i].kind!=KIND_RESERVED) {
            uintptr_t a=vmas[i].start>start ? vmas[i].start : start, b=vmas[i].end<end ? vmas[i].end : end;
            queue_hook(HOOK_UNMAP,a,b-a);
        }
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i) {
        uintptr_t a=vmas[i].start>start ? vmas[i].start : start, b=vmas[i].end<end ? vmas[i].end : end;
        if (host_unmap(a,b-a)) return INVALID;
    }
    drop_range(start,end);
    return 0;
}
static ABI int32_t direct_unmap(void *address, uint64_t size) {
    if (dmem_trace()) {
        char chain[256]; guest_chain(__builtin_frame_address(0),chain,sizeof(chain));
        printf("DMEM unmap %p +0x%" PRIx64 " from%s\n", address, size, chain);
    }
    /* The GPU forgets the range before it disappears (as shadPS4's early GPU unmap). */
    if (hook_unmap && !((uintptr_t)address%PAGE) && size) hook_unmap((uintptr_t)address,align_up(size,PAGE));
    write_lock();
    size_t before=pending_count;
    int32_t result=unmap_locked((uintptr_t)address,size);
    pending_count=before; /* already notified above */
    write_unlock();
    return result;
}
static ABI int32_t direct_release(uint64_t start, uint64_t size) {
    int32_t result = 0;
    if (dmem_trace()) {
        char chain[256]; guest_chain(__builtin_frame_address(0),chain,sizeof(chain));
        printf("DMEM release 0x%" PRIx64 " +0x%" PRIx64 " from%s\n", start, size, chain);
    }
    if (start % PAGE || size % PAGE) { result = INVALID; goto done; }
    if (!size) goto done;
    write_lock();
    if (!direct_range_allocated(start,size)) { write_unlock(); result = INVALID; goto done; }
    /* A release can need one new table slot per block whose tail survives (the right fragment).
     * Reserve all of them before mutating anything: on host OOM the release is refused as a whole
     * (the guest can retry) instead of leaving a half-applied range or exiting under the region
     * lock, which could deadlock an atexit handler calling back into runtime memory. */
    size_t extras=0;
    for (size_t i=0; i<block_count; ++i)
        if (blocks[i].used && blocks[i].start<start+size && start<blocks[i].start+blocks[i].size &&
            blocks[i].start+blocks[i].size>start+size) ++extras;
    if (extras > (size_t)INT_MAX || block_count > (size_t)INT_MAX-extras ||
        (extras && block_grow(block_count+extras))) {
        write_unlock();
        fprintf(stderr,"Runtime: out of host memory growing the direct memory block table; "
                       "release of %" PRIu64 " bytes at 0x%" PRIx64 " not applied\n", size, start);
        result = NO_MEMORY; goto done;
    }
    /* Mappings of released physical pages disappear with them. */
    for (size_t i=0; i<vma_count;) {
        Vma v=vmas[i];
        uint64_t length=v.end-v.start;
        if (v.kind==KIND_DIRECT && v.phys<start+size && start<v.phys+length) {
            uint64_t a=v.phys>start ? v.phys : start, b=v.phys+length<start+size ? v.phys+length : start+size;
            unmap_locked(v.start+(a-v.phys),b-a);
            i=vma_index(v.start);
            continue;
        }
        ++i;
    }
    for (size_t i=0; i<block_count; ++i) {
        if (!blocks[i].used || blocks[i].start>=start+size || start>=blocks[i].start+blocks[i].size) continue;
        uint64_t bs=blocks[i].start, bsz=blocks[i].size;
        uint64_t a=bs>start ? bs : start, e=bs+bsz<start+size ? bs+bsz : start+size;
        Block left=blocks[i], right=blocks[i];
        left.size=a-bs; right.start=e; right.size=bs+bsz-e;
        /* Take the right fragment's slot before touching this entry; the pre-grow above makes
         * this infallible, and the copies keep it safe if realloc moved the table. */
        int j=-1;
        if (right.size && (j=block_new())<0) {
            write_unlock();
            fprintf(stderr,"Runtime: direct memory block table exhausted during release\n");
            result = NO_MEMORY; goto done;
        }
        blocks[i].used=0;
        if (left.size) blocks[i]=left;
        if (right.size) blocks[j]=right;
        live_bytes-=e-a;
    }
    host_discard(start,size); /* zero on reuse */
    write_unlock();
    flush_hooks();
done:
    if (mem_diag_log(result != 0))
        printf("MEM release start=0x%" PRIx64 " size=%" PRIu64 " -> rc=%#x\n", start, size, (unsigned)result);
    return result;
}
static int32_t map_flexible_locked(void **inout, uint64_t size, int prot, int flags) {
    if (!inout || !size || size%PAGE || (prot & ~0x37)) return INVALID;
    if (flexible_bytes+size>FLEXIBLE_SIZE || pool()) return NO_MEMORY;
    uint64_t phys=flex_alloc(size);
    if (phys==UINT64_MAX) return NO_MEMORY;
    int32_t result=place(inout,size,prot,flags,PAGE,KIND_FLEXIBLE,0,phys);
    if (result) flex_free(phys,size); else ++flexible_maps;
    return result;
}
static ABI int32_t map_flexible(void **inout, uint64_t size, int prot, int flags) {
    if (mem_debug()) printf("MEM map_flexible hint=%p size=%" PRIu64 " prot=0x%x flags=0x%x\n", inout ? *inout : NULL, size, prot, flags);
    write_lock();
    int32_t result=map_flexible_locked(inout,size,prot,flags);
    write_unlock();
    flush_hooks();
    if (!result) printf("Runtime: mapped flexible memory %p, size=%" PRIu64 ", prot=0x%x\n", *inout, size, prot);
    else fprintf(stderr,"Runtime: flexible map of %" PRIu64 " bytes failed (0x%x), in use=%" PRIu64 "\n",
                 size, (unsigned)result, flexible_bytes);
    return result;
}
static ABI int32_t map_flexible_named(void **inout, uint64_t size, int prot, int flags, const char *name) {
    int32_t result=map_flexible(inout,size,prot,flags);
    if (!result) name_range((uintptr_t)*inout,(uintptr_t)*inout+size,name);
    if (dmem_trace()) printf("DMEM flexible %p +0x%" PRIx64 " name=\"%s\"\n", result ? NULL : *inout, size, name ? name : "");
    return result;
}
static ABI int32_t release_flexible(void *address, uint64_t size) { return direct_unmap(address,size); }
/* POSIX mmap as libc uses it: anonymous memory from the flexible pool. File mappings fail with
 * ENODEV (no guest file descriptor can be mapped). */
static ABI void *posix_mmap(void *address, uint64_t size, int prot, int flags, int fd, int64_t offset) {
    if (!(flags & 0x1000) || fd!=-1 || offset) { *runtime_errno()=19; return (void *)-1; }
    void *out=address;
    int32_t r=map_flexible(&out,(size+PAGE-1)&~(PAGE-1),prot,flags & 0x10);
    if (r) { *runtime_errno()=12; return (void *)-1; }
    return out;
}
static ABI int32_t posix_msync(void *address, uint64_t size, int flags) { (void)address; (void)size; (void)flags; return 0; }
static ABI int32_t reserve_range(void **inout, uint64_t size, int flags, uint64_t alignment) {
    if (mem_debug()) printf("MEM reserve hint=%p size=%" PRIu64 " flags=0x%x align=%" PRIx64 "\n", inout ? *inout : NULL, size, flags, alignment);
    if (!alignment) alignment=PAGE;
    if (!inout || !size || size%PAGE || !valid_alignment(alignment)) return INVALID;
    write_lock();
    if ((flags & MAP_FIXED_FLAG) && overlaps((uintptr_t)*inout,(uintptr_t)*inout+size,0)) {
        write_unlock(); return NO_MEMORY;
    }
    int32_t result=place(inout,size,0,flags,alignment,KIND_RESERVED,0,0);
    write_unlock();
    if (!result) printf("Runtime: reserved virtual range %p, size=%" PRIu64 "\n", *inout, size);
    return result;
}
static int32_t protect_locked(uintptr_t start, uint64_t size, int prot, int type) {
    uintptr_t end=start+align_up(size,PAGE);
    start&=~(uintptr_t)(PAGE-1);
    if ((prot & ~0x37) || !covered(start,end,0)) return INVALID;
    if (host_protect(start,end-start,host_prot(prot))) return INVALID;
    int error; size_t i=carve(start,end,&error);
    if (error) return NO_MEMORY;
    for (; i<vma_count && vmas[i].start<end; ++i) { vmas[i].prot=prot; if (type>=0) vmas[i].type=type; }
    queue_hook(HOOK_INVALIDATE,start,end-start);
    ++protects;
    return 0;
}
static ABI int32_t kernel_mprotect(const void *address, uint64_t size, int prot) {
    write_lock();
    int32_t result=protect_locked((uintptr_t)address,size,prot,-1);
    write_unlock();
    flush_hooks();
    return result;
}
static ABI int32_t query_protection(void *address, void **start, void **end, uint32_t *prot) {
    read_lock();
    size_t i=vma_index((uintptr_t)address);
    if (i==vma_count || vmas[i].start>(uintptr_t)address || vmas[i].kind==KIND_RESERVED) {
        read_unlock(); return ACCESS;
    }
    /* Report the whole contiguous run with identical protection. */
    size_t first=i, last=i;
    while (first && vmas[first-1].end==vmas[first].start && vmas[first-1].kind!=KIND_RESERVED && vmas[first-1].prot==vmas[i].prot) --first;
    while (last+1<vma_count && vmas[last+1].start==vmas[last].end && vmas[last+1].kind!=KIND_RESERVED && vmas[last+1].prot==vmas[i].prot) ++last;
    if (start) *start=(void *)vmas[first].start;
    if (end) *end=(void *)vmas[last].end;
    if (prot) *prot=(uint32_t)vmas[i].prot;
    __atomic_add_fetch(&queries,1,__ATOMIC_RELAXED);
    read_unlock();
    return 0;
}
static ABI int32_t virtual_query(const void *address, int flags, VirtualQueryInfo *info, uint64_t info_size) {
    if (!info || info_size!=sizeof(*info)) return INVALID;
    read_lock();
    size_t i=vma_index((uintptr_t)address);
    if (i==vma_count || (vmas[i].start>(uintptr_t)address && !(flags & 1))) { read_unlock(); return ACCESS; }
    Vma v=vmas[i];
    memset(info,0,sizeof(*info));
    info->start=v.start; info->end=v.end;
    info->offset=v.kind==KIND_DIRECT ? v.phys : 0;
    info->protection=v.prot; info->memory_type=v.type;
    info->flags=(v.kind==KIND_FLEXIBLE ? 1u : 0) | (v.kind==KIND_DIRECT ? 2u : 0) | (v.kind!=KIND_RESERVED ? 16u : 0);
    if (v.name[0]) memcpy(info->name,v.name,sizeof(info->name));
    else strcpy(info->name, v.kind==KIND_RESERVED ? "reserved" : v.kind==KIND_DIRECT ? "direct" : "flexible");
    __atomic_add_fetch(&queries,1,__ATOMIC_RELAXED);
    read_unlock();
    return 0;
}
static ABI int32_t direct_memory_type(uint64_t phys, int *type, void **start, void **end) {
    read_lock();
    for (size_t i=0;i<block_count;++i) if (blocks[i].used && phys>=blocks[i].start && phys-blocks[i].start<blocks[i].size) {
        if (type) *type=blocks[i].type;
        if (start) *start=(void *)(uintptr_t)blocks[i].start;
        if (end) *end=(void *)(uintptr_t)(blocks[i].start+blocks[i].size);
        read_unlock(); return 0;
    }
    read_unlock();
    return ACCESS;
}
static ABI int32_t batch_map2(BatchEntry *entries, int count, int *processed, int flags) {
    if (!entries || count<0) return INVALID;
    int32_t result=0; int done=0;
    write_lock();
    for (; done<count; ++done) {
        BatchEntry *e=&entries[done];
        switch (e->operation) {
        case 0: result=map_direct_locked(&e->start,e->length,(uint8_t)e->prot,flags,(int64_t)e->offset,0); break;
        case 1: result=unmap_locked((uintptr_t)e->start,e->length); break;
        case 2: result=protect_locked((uintptr_t)e->start,e->length,(uint8_t)e->prot,-1); break;
        case 3: result=map_flexible_locked(&e->start,e->length,(uint8_t)e->prot,flags); break;
        case 4: result=protect_locked((uintptr_t)e->start,e->length,(uint8_t)e->prot,e->type); break;
        default: result=INVALID;
        }
        if (result) break;
    }
    write_unlock();
    flush_hooks();
    if (processed) *processed=done;
    return result;
}
static ABI int32_t batch_map(BatchEntry *entries, int count, int *processed) {
    return batch_map2(entries,count,processed,MAP_FIXED_FLAG);
}
static const RuntimeExport exports[]={
    {"mmap",posix_mmap}, {"msync",posix_msync},
    {"sceKernelGetDirectMemorySize",direct_size}, {"sceKernelAllocateDirectMemory",direct_allocate},
    {"sceKernelAvailableDirectMemorySize",direct_available},
    {"sceKernelMapDirectMemory",direct_map}, {"sceKernelMapNamedDirectMemory",direct_map_named},
    /* Checked: fails unless the whole range is allocated, which direct_release already enforces. MBON's
     * heap frees its 1 MiB blocks with it; a no-op here leaked ~500 MiB a battle (guest fault 0x93cd1). */
    {"sceKernelReleaseDirectMemory",direct_release}, {"sceKernelCheckedReleaseDirectMemory",direct_release}, {"sceKernelMunmap",direct_unmap}, {"munmap",direct_unmap},
    {"sceKernelMapFlexibleMemory",map_flexible}, {"sceKernelMapNamedFlexibleMemory",map_flexible_named},
    {"sceKernelReleaseFlexibleMemory",release_flexible}, {"sceKernelReserveVirtualRange",reserve_range},
    {"sceKernelMprotect",kernel_mprotect}, {"sceKernelQueryMemoryProtection",query_protection},
    {"sceKernelVirtualQuery",virtual_query}, {"sceKernelGetDirectMemoryType",direct_memory_type},
    {"sceKernelBatchMap",batch_map}, {"sceKernelBatchMap2",batch_map2},
};
uintptr_t runtime_memory_resolve(const char *name) {
    /* Direct-memory NIDs are exercised by test_runtime.c before names are loaded. */
    if (!strcmp(name, "pO96TwzOm5E#libkernel")) return (uintptr_t)direct_size;
    if (!strcmp(name, "rTXw65xmLIA#libkernel")) return (uintptr_t)direct_allocate;
    if (!strcmp(name, "L-Q3LEjIbgA#libkernel")) return (uintptr_t)direct_map;
    if (!strcmp(name, "MBuItvba6z8#libkernel")) return (uintptr_t)direct_release;
    if (!strcmp(name, "cQke9UuBQOk#libkernel")) return (uintptr_t)direct_unmap;
    return RUNTIME_LOOKUP(exports,name);
}
static uintptr_t low_next=LOW_MIN;
void *runtime_low_map(size_t size, int prot) {
    size=align_up(size,PAGE);
    write_lock();
#ifdef _WIN32
    void *p=NULL;
    while (!p && low_next+size<=USER_MIN) {
        p=VirtualAlloc((void *)low_next,size,MEM_RESERVE|MEM_COMMIT,win_prot(prot));
        low_next+=size+UINT64_C(65536); /* unmapped gap catches overruns; allocation granularity */
    }
    write_unlock();
    return p;
#else
    void *p=MAP_FAILED;
    while (low_next+size<=USER_MIN) {
        p=mmap((void *)low_next,size,prot,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
        low_next+=size+PAGE; /* unmapped gap catches overruns */
        if (p!=MAP_FAILED) break;
    }
    write_unlock();
    return p==MAP_FAILED ? NULL : p;
#endif
}
/* ---- GPU library interface (gpu/shim/exmbogpu.cpp) ---- */
/* Optimizations switched off at run time (diagnostics): the number in the file named by
 * EXMBO_TOGGLE_FILE, re-read every 250 ms. Bits: 1 region cache, 2 fetch shader cache,
 * 4 page tracking early exit, 8 pending-op poll limit, 16 threaded Vulkan recording,
 * 32 texture descriptor cache, 64 lock-free upload check, 128 image lookup cache,
 * 256 buffer uploads on the recording thread, 512 barrier tracker insert memo,
 * 1024 texture binding memo, 2048 page-granular read tracking for barriers,
 * 4096 resource sharps read by the draw-preparation workers,
 * 8192 prepared draws from the draw-preparation workers,
 * 16384 small read-only buffer copies on the recording thread,
 * 32768 hot pages (opt-in with EXMBO_HOT_PAGES=1),
 * 65536 unprotect the 256 KiB window around a guest write fault (EXMBO_FAULT_WINDOW KiB),
 * 131072 large guest memory copies split across copy threads (EXMBO_COPY_THREADS),
 * 262144 with EXMBO_ASYNC_FENCES=1: wait for guest copies at fences again,
 * 524288 small guest copies batched for the copy threads instead of the recording thread,
 * 1073741824 the lock-free UpdateImage path for clean, tracked images. */
/* Bits 32 and up: the draw pipeline and related GPU thread work (gpu/shim/sanctuary_toggles.h). */
uint64_t runtime_disabled_optimizations;
/* Speculative readers of guest memory (GPU draw-preparation workers) register a recovery
 * point: a fault on that thread jumps back to it instead of terminating (probe.c). */
__thread sigjmp_buf *runtime_fault_recover;
static void *toggle_watcher(void *path) {
    for (unsigned long long last=ULLONG_MAX;;) {
        FILE *f=fopen(path,"r");
        unsigned long long value=0;
        if (f) { if (fscanf(f,"%llu",&value)!=1) value=0; fclose(f); }
        if (value!=last) {
            __atomic_store_n(&runtime_disabled_optimizations,(uint64_t)value,__ATOMIC_RELEASE);
            printf("Runtime: disabled optimizations mask=%llu\n",value);
            last=value;
        }
#ifdef _WIN32
        compat_sleep_ns(250000000);
#else
        struct timespec t={0,250000000}; nanosleep(&t,NULL);
#endif
    }
    return NULL;
}
void runtime_memory_set_gpu_hooks(GpuRange map, GpuRange unmap, GpuRange invalidate) {
    /* EXMBO_DISABLED_OPTIMIZATIONS: the mask at start (game profiles); a toggle file replaces it. */
    const char *disabled=getenv("EXMBO_DISABLED_OPTIMIZATIONS");
    if (disabled && *disabled) {
        __atomic_store_n(&runtime_disabled_optimizations,(uint64_t)strtoull(disabled,NULL,0),__ATOMIC_RELEASE);
        printf("Runtime: disabled optimizations mask=%s (game profile)\n",disabled);
    }
    const char *toggles=getenv("EXMBO_TOGGLE_FILE");
    static pthread_t watcher;
    if (toggles && !watcher) pthread_create(&watcher,NULL,toggle_watcher,(void *)toggles);
    write_lock();
    hook_map=map; hook_unmap=unmap; hook_invalidate=invalidate;
    for (size_t i=0;i<vma_count;++i) if (vmas[i].kind!=KIND_RESERVED) queue_hook(HOOK_MAP,vmas[i].start,vmas[i].end-vmas[i].start);
    write_unlock();
    flush_hooks();
}
/* Writes through the backing view; 0 when part of the range has no backing. */
int runtime_memory_write_backing(uintptr_t address, const void *data, uint64_t size) {
    read_lock();
    int ok=1;
    for (uintptr_t at=address, end=address+size; at<end && ok;) {
        size_t i=vma_index(at);
        if (i==vma_count || vmas[i].start>at || vmas[i].kind==KIND_RESERVED) { ok=0; break; }
        uint64_t n=(vmas[i].end<end ? vmas[i].end : end)-at;
        memcpy(backing_base+vmas[i].phys+(at-vmas[i].start),(const unsigned char *)data+(at-address),n);
        at+=n;
    }
    read_unlock();
    return ok;
}
/* Per-thread cache of recently found regions for the GPU's per-draw queries:
 * entries hold for as long as the table generation they were read at. */
typedef struct { uint64_t generation; uintptr_t start, end; int kind; } CachedRegion;
static __thread CachedRegion region_cache[8];
static __thread unsigned region_cache_next;
static const CachedRegion *cached_region(uintptr_t address) {
    uint64_t generation=__atomic_load_n(&table_generation,__ATOMIC_ACQUIRE);
    if (generation & 1) return NULL;
    for (unsigned i=0;i<8;++i) {
        const CachedRegion *c=&region_cache[i];
        if (c->generation==generation && c->end && c->start<=address && address<c->end) return c;
    }
    return NULL;
}
/* Called under the read lock after a lookup of address. */
static void cache_region(size_t i) {
    uint64_t generation=__atomic_load_n(&table_generation,__ATOMIC_ACQUIRE);
    if (i==vma_count || (generation & 1)) return;
    region_cache[region_cache_next++ % 8]=(CachedRegion){generation,vmas[i].start,vmas[i].end,vmas[i].kind};
}
/* Mapped length from address, up to size, across adjacent mappings. */
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size) {
    const CachedRegion *c=(runtime_disabled_optimizations & 1) ? NULL : cached_region(address);
    if (c && c->kind!=KIND_RESERVED && size<=c->end-address) return size;
    read_lock();
    { size_t i=vma_index(address); if (i<vma_count && vmas[i].start<=address) cache_region(i); }
    uint64_t length=0;
    for (size_t i=vma_index(address); i<vma_count && length<size; ++i) {
        if (vmas[i].start>address+length || vmas[i].kind==KIND_RESERVED) break;
        length=vmas[i].end-address;
    }
    read_unlock();
    return length<size ? length : size;
}
/* Region around address: [start,end) mapped or a gap; 0 past the last mapping. */
int runtime_memory_region(uintptr_t address, uintptr_t *start, uintptr_t *end, int *mapped) {
    const CachedRegion *c=(runtime_disabled_optimizations & 1) ? NULL : cached_region(address);
    if (c) { *start=c->start; *end=c->end; *mapped=c->kind!=KIND_RESERVED; return 1; }
    read_lock();
    size_t i=vma_index(address);
    int found=i<vma_count;
    if (found && vmas[i].start<=address) {
        cache_region(i);
        *start=vmas[i].start; *end=vmas[i].end; *mapped=vmas[i].kind!=KIND_RESERVED;
    } else if (found) {
        *start=i ? vmas[i-1].end : 0; *end=vmas[i].start; *mapped=0;
    }
    read_unlock();
    return found;
}
/* GPU page tracking: restrict host access, never beyond the guest's own protection. */
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write) {
    read_lock();
    for (size_t i=vma_index(address); i<vma_count && vmas[i].start<address+size; ++i) {
        if (vmas[i].kind==KIND_RESERVED) continue;
        uintptr_t a=vmas[i].start>address ? vmas[i].start : address;
        uintptr_t b=vmas[i].end<address+size ? vmas[i].end : address+size;
        int guest=host_prot(vmas[i].prot);
        int want=(read ? PROT_READ : 0)|(write ? PROT_WRITE|PROT_READ : 0)|(guest & PROT_EXEC);
        host_protect(a,b-a,guest & want);
    }
    read_unlock();
}
/* Host view of a guest range, for the GPU backend: the range must be mapped. */
int runtime_memory_is_mapped(uintptr_t address, uint64_t size) {
    /* A wrapped [address,address+size) is not a range: covered() would see an empty interval
     * and answer "mapped" (the diagnostic calls this on caller-supplied pointers). */
    if (size > (uint64_t)UINTPTR_MAX - (uint64_t)address) return 0;
    const CachedRegion *c=(runtime_disabled_optimizations & 1) ? NULL : cached_region(address);
    if (c && c->kind!=KIND_RESERVED && size<=c->end-address) return 1;
    read_lock();
    int result=covered(address,address+size,0);
    read_unlock();
    return result;
}
/* Copy guest memory without faulting, including memory the VMA tracker does not know: guest
 * thread stacks (runtime_low_map), the main stack and the loaded module images. The probe reads
 * labels, cache pointers and map nodes from those, so it must not dereference them directly.
 * process_vm_readv on ourselves is the primary path; the pipe-write trick covers kernels or
 * sandboxes where that call is unavailable; the tracker+memcpy path is a last resort. Returns
 * 0 when all `size` bytes were copied, -1 otherwise. */
int64_t runtime_host_read_some(uintptr_t address, void *dst, uint64_t size) {
    if (!dst || !size) return -1;
    if (size > (uint64_t)UINTPTR_MAX - (uint64_t)address) return -1;
#ifdef _WIN32
    SIZE_T got = 0;
    if (ReadProcessMemory(GetCurrentProcess(), (LPCVOID)address, dst, (SIZE_T)size, &got))
        return got ? (int64_t)got : -1;
    if (GetLastError() == ERROR_PARTIAL_COPY && got) return (int64_t)got;
    return -1;
#else
    struct iovec local = { dst, (size_t)size };
    struct iovec remote = { (void *)address, (size_t)size };
    const ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (got >= 0) return (int64_t)got;
    if (errno != ENOSYS && errno != EPERM && errno != EACCES) return -1; /* EFAULT etc. */
    if (size <= 4096) {
        int fds[2];
        if (pipe(fds) == 0) {
            const ssize_t wrote = write(fds[1], (const void *)address, (size_t)size);
            int64_t result = -1;
            if (wrote == (ssize_t)size && read(fds[0], dst, (size_t)size) == (ssize_t)size)
                result = (int64_t)size;
            close(fds[0]);
            close(fds[1]);
            return result;
        }
    }
    if (!runtime_memory_is_mapped(address, size)) return -1;
    memcpy(dst, (const void *)address, (size_t)size);
    return (int64_t)size;
#endif
}

int runtime_host_read(uintptr_t address, void *dst, uint64_t size) {
    const int64_t got = runtime_host_read_some(address, dst, size);
    return got >= 0 && (uint64_t)got == size ? 0 : -1;
}
void runtime_memory_report(void) {
    read_lock();
    printf("Runtime: direct memory allocations=%zu, maps=%zu, live=%" PRIu64 ", budget=%" PRIu64 "\n",
           allocations, maps, live_bytes, POOL_SIZE);
    printf("Runtime: direct memory block table entries=%zu (capacity %zu)\n", block_count, block_capacity);
    printf("Runtime: flexible maps=%zu, in use=%" PRIu64 ", protects=%zu, queries=%zu, regions=%zu\n",
           flexible_maps, flexible_bytes, protects, queries, vma_count);
    read_unlock();
}

