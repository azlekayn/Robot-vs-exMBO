/* Guest file system: PS4 mount points mapped onto host directories.
 *   /app0, /hostapp  -> game package root (read-only by convention)
 *   /temp0, /download0, /data, and mounts added by SaveData -> user directory
 * Guest descriptors are small integers in our own table; stdio 0-2 pass through.
 * Paths containing ".." components are rejected rather than normalized. */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/exmbogpu.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
/* 64-bit sizes and times; directories are never opened as CRT descriptors. */
typedef struct _stat64 HostStat;
#define host_stat(path,s) _stat64(path,s)
#define host_fstat(fd,s) _fstat64(fd,s)
#define host_lseek _lseeki64
#define O_DIRECTORY 0x40000000 /* sanctuary marker, removed before _open */
#else
typedef struct stat HostStat;
#define host_stat(path,s) stat(path,s)
#define host_fstat(fd,s) fstat(fd,s)
#define host_lseek lseek
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define MAX_FILES 1024
#define MAX_MOUNTS 16

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat)==120,"FreeBSD stat layout");

typedef struct { char *names; size_t count, *offsets; unsigned char *types; } Listing;
typedef struct { int used, host; Listing *dir; size_t position; char path[512]; } File;
typedef struct { char guest[64]; char host[512]; } Mount;
static File files[MAX_FILES];
static Mount mounts[MAX_MOUNTS];
static size_t mount_count, opens, missing;
static _Atomic size_t reads, writes;
static _Atomic uint64_t bytes_read;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;

int runtime_file_mount(const char *guest,const char *host) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        snprintf(mounts[i].host,sizeof(mounts[i].host),"%s",host);
        pthread_mutex_unlock(&lock); return 0;
    }
    if (mount_count==MAX_MOUNTS || strlen(guest)>=64 || strlen(host)>=512) { pthread_mutex_unlock(&lock); return -1; }
    snprintf(mounts[mount_count].guest,64,"%s",guest);
    snprintf(mounts[mount_count].host,512,"%s",host);
    ++mount_count;
    pthread_mutex_unlock(&lock);
    return 0;
}
void runtime_file_unmount(const char *guest) {
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        mounts[i]=mounts[--mount_count]; break;
    }
    pthread_mutex_unlock(&lock);
}
/* EXMBO_APP0_LOWER: the game folder under an update folder mounted at /app0. A game path the
 * update lacks resolves there, and directory listings hold both: the update is read in place over
 * the dump, without a combined copy of the game (GitHub #22: on exFAT/FAT32 or across drives that
 * copy was ~27 GB at every start). */
static char app0_lower[512];
static char user_root[512]="user";
const char *runtime_file_user_dir(void) { return user_root; }
void runtime_file_configure(const char *app0,const char *user) {
    char path[600];
    snprintf(user_root,sizeof(user_root),"%s",user);
    const char *lower=getenv("EXMBO_APP0_LOWER");
    snprintf(app0_lower,sizeof(app0_lower),"%s",lower ? lower : "");
    if (app0_lower[0]) printf("Runtime: /app0 reads the update, then %s\n",app0_lower);
    runtime_file_mount("/app0",app0);
    runtime_file_mount("/hostapp",app0);
    const char *writable[]={"temp0","download0","data"};
    snprintf(path,sizeof(path),"%s",user);
    runtime_host_path(path);
    mkdir(path,0755);
    for (int i=0;i<3;++i) {
        snprintf(path,sizeof(path),"%s/%s",user,writable[i]);
        runtime_host_path(path);
        mkdir(path,0755);
        char guest[32]; snprintf(guest,sizeof(guest),"/%s",writable[i]);
        runtime_file_mount(guest,path);
    }
}
/* Resolve a guest path to a host path; returns 0 or a host errno. */
static int translate(const char *guest,char *out,size_t size) {
    if (!guest || !*guest) return ENOENT;
    char buffer[1024];
    if (guest[0]!='/') snprintf(buffer,sizeof(buffer),"/app0/%s",guest);
    else snprintf(buffer,sizeof(buffer),"%s",guest);
    /* A guest path may not name a parent directory, with either separator (a host path is built
     * from it, and '\' is a separator once it reaches Windows). Checked on the guest string,
     * before the '/'->'\' rewrite. */
    for (const char *p=buffer; *p;) {
        const char *end=p;
        while (*end && *end!='/' && *end!='\\') ++end;
        const size_t n=(size_t)(end-p);
        if (n==2 && p[0]=='.' && p[1]=='.') return EACCES;
#ifdef _WIN32
        /* ':' names a drive letter or an NTFS stream on Windows; PS4/FreeBSD paths allow it. */
        if (memchr(p,':',n)) return EACCES;
#endif
        p = *end ? end+1 : end;
    }
    pthread_mutex_lock(&lock);
    size_t best=0; const Mount *m=NULL;
    for (size_t i=0;i<mount_count;++i) {
        size_t n=strlen(mounts[i].guest);
        if (!strncmp(buffer,mounts[i].guest,n) && (buffer[n]=='/' || !buffer[n]) && n>best) { best=n; m=&mounts[i]; }
    }
    int result=0;
    /* Only the folder mounts of the game have a lower layer, not an exact-file mount under them. */
    int layered=m && app0_lower[0] && (!strcmp(m->guest,"/app0") || !strcmp(m->guest,"/hostapp"));
    char rest[1024]="";
    if (!m) result=ENOENT;
    else if ((size_t)snprintf(out,size,"%s%s",m->host,buffer+best)>=size) result=ENAMETOOLONG;
    else if (layered) snprintf(rest,sizeof(rest),"%s",buffer+best);
    pthread_mutex_unlock(&lock);
    if (!result) runtime_host_path(out);
    if (result==ENOENT) fprintf(stderr,"Runtime: no mount for guest path %s\n",guest);
    if (!result && layered) {
        HostStat s;
        char lower[1024];
        size_t n=(size_t)snprintf(lower,sizeof(lower),"%s%s",app0_lower,rest);
        runtime_host_path(lower);
        if (host_stat(out,&s) && n<sizeof(lower) && n<size && !host_stat(lower,&s))
            snprintf(out,size,"%s",lower);
    }
    return result;
}
/* The lower layer's copy of guest directory `guest` (also when the update has it), or 0. */
static int lower_directory(const char *guest,char *out,size_t size) {
    if (!app0_lower[0] || !guest) return 0;
    const char *rest=NULL;
    if (guest[0]!='/') rest=guest;
    else if (!strncmp(guest,"/app0",5) && (!guest[5] || guest[5]=='/')) rest=guest+5;
    else if (!strncmp(guest,"/hostapp",8) && (!guest[8] || guest[8]=='/')) rest=guest+8;
    if (!rest) return 0;
    if ((size_t)snprintf(out,size,"%s%s%s",app0_lower,rest[0] && rest[0]!='/' ? "/" : "",rest)>=size) return 0;
    runtime_host_path(out);
    HostStat s;
    return !host_stat(out,&s) && S_ISDIR(s.st_mode);
}
static int host_flags(int flags) {
    int r;
    switch (flags&3) { case 0: r=O_RDONLY; break; case 1: r=O_WRONLY; break; default: r=O_RDWR; }
    if (flags&0x4) r|=O_NONBLOCK;
    if (flags&0x8) r|=O_APPEND;
    if (flags&0x80) r|=O_SYNC;
    if (flags&0x200) r|=O_CREAT;
    if (flags&0x400) r|=O_TRUNC;
    if (flags&0x800) r|=O_EXCL;
    if (flags&0x20000) r|=O_DIRECTORY;
#ifdef _WIN32
    r|=O_BINARY;
#endif
    return r|O_CLOEXEC;
}
static void free_listing(Listing *l) { if (l) { free(l->names); free(l->offsets); free(l->types); free(l); } }
static Listing *list_directory(const char *path) {
    DIR *d=opendir(path);
    if (!d) return NULL;
    Listing *l=calloc(1,sizeof(*l));
    size_t capacity=0,bytes=0,cap_names=0;
    struct dirent *e;
    while (l && (e=readdir(d))) {
        size_t n=strlen(e->d_name)+1;
        if (l->count==capacity) {
            capacity=capacity ? capacity*2 : 64;
            l->offsets=realloc(l->offsets,capacity*sizeof(size_t));
            l->types=realloc(l->types,capacity);
        }
        if (bytes+n>cap_names) { cap_names=(bytes+n)*2; l->names=realloc(l->names,cap_names); }
        if (!l->offsets || !l->types || !l->names) { fputs("Out of memory listing directory\n",stderr); exit(1); }
        memcpy(l->names+bytes,e->d_name,n);
        l->offsets[l->count]=bytes;
#ifdef _WIN32
        /* MinGW's dirent has no d_type. */
        char child[1100]; HostStat entry;
        snprintf(child,sizeof(child),"%s/%s",path,e->d_name);
        runtime_host_path(child);
        l->types[l->count]=host_stat(child,&entry) ? 0 : S_ISDIR(entry.st_mode) ? 4 : S_ISREG(entry.st_mode) ? 8 : 0;
#else
        unsigned char type=e->d_type;
        if (type==DT_LNK || type==DT_UNKNOWN) {
            struct stat entry;
            if (!fstatat(dirfd(d),e->d_name,&entry,0))
                type=S_ISDIR(entry.st_mode) ? DT_DIR : S_ISREG(entry.st_mode) ? DT_REG : type;
        }
        l->types[l->count]=type==DT_DIR ? 4 : type==DT_REG ? 8 : type==DT_LNK ? 10 : 0;
#endif
        ++l->count; bytes+=n;
    }
    closedir(d);
    return l;
}
#ifdef _WIN32
/* The player's songs have names in any script, which the ANSI calls lose: UTF-8 below /usb0, as on the
 * console. `path` is the ANSI host path of `guest`; returns 0 when `guest` is not below /usb0. */
static int usb_path(const char *guest,const char *path,wchar_t *out,int size) {
    if (strncmp(guest,"/usb0",5) || (guest[5] && guest[5]!='/')) return 0;
    size_t below=strlen(guest+5), n=strlen(path);
    if (below>n) return 0;
    int host=MultiByteToWideChar(CP_ACP,0,path,(int)(n-below),out,size-1);
    if (host<=0) return 0;
    int rest=below ? MultiByteToWideChar(CP_UTF8,0,path+n-below,(int)below,out+host,size-1-host) : 0;
    if (below && rest<=0) return 0;
    int end=host+rest;
    while (end>3 && (out[end-1]=='\\' || out[end-1]=='/')) --end; /* _wstat64 finds no folder with one; "C:\" keeps it */
    out[end]=0;
    return 1;
}
static Listing *list_usb(const wchar_t *folder) {
    wchar_t pattern[1100]; WIN32_FIND_DATAW e;
    if (swprintf(pattern,1100,L"%ls\\*",folder)<0) return NULL;
    HANDLE find=FindFirstFileW(pattern,&e);
    if (find==INVALID_HANDLE_VALUE) return NULL;
    Listing *l=calloc(1,sizeof(*l));
    size_t bytes=0;
    if (l) do {
        char name[MAX_PATH*3+1];
        int n=WideCharToMultiByte(CP_UTF8,0,e.cFileName,-1,name,sizeof(name),NULL,NULL);
        if (n<=0) continue;
        l->offsets=realloc(l->offsets,(l->count+1)*sizeof(size_t));
        l->types=realloc(l->types,l->count+1);
        l->names=realloc(l->names,bytes+(size_t)n);
        if (!l->offsets || !l->types || !l->names) { fputs("Out of memory listing directory\n",stderr); exit(1); }
        memcpy(l->names+bytes,name,(size_t)n);
        l->offsets[l->count]=bytes; bytes+=(size_t)n;
        l->types[l->count++]=e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? 4 : 8;
    } while (FindNextFileW(find,&e));
    FindClose(find);
    return l;
}
#endif
/* Adds the names of `lower` that `upper` lacks (the update's files win). */
static void merge_listing(Listing *upper,const Listing *lower) {
    if (!upper || !lower) return;
    for (size_t i=0;i<lower->count;++i) {
        const char *name=lower->names+lower->offsets[i];
        int present=0;
        for (size_t j=0;j<upper->count && !present;++j) present=!strcmp(upper->names+upper->offsets[j],name);
        if (present) continue;
        size_t bytes=upper->count ? upper->offsets[upper->count-1]+strlen(upper->names+upper->offsets[upper->count-1])+1 : 0;
        size_t n=strlen(name)+1;
        upper->names=realloc(upper->names,bytes+n);
        upper->offsets=realloc(upper->offsets,(upper->count+1)*sizeof(size_t));
        upper->types=realloc(upper->types,upper->count+1);
        if (!upper->names || !upper->offsets || !upper->types) { fputs("Out of memory listing directory\n",stderr); exit(1); }
        memcpy(upper->names+bytes,name,n);
        upper->offsets[upper->count]=bytes;
        upper->types[upper->count]=lower->types[i];
        ++upper->count;
    }
}
/* The listing of guest directory `guest` at host `path`, with the lower layer's names added. */
static Listing *list_guest_directory(const char *guest,const char *path) {
    Listing *l=list_directory(path);
    char lower[1024];
    if (l && lower_directory(guest,lower,sizeof(lower)) && strcmp(lower,path)) {
        Listing *more=list_directory(lower);
        merge_listing(l,more);
        free_listing(more);
    }
    return l;
}
static void convert_stat(const HostStat *s,GuestStat *g) {
    memset(g,0,sizeof(*g));
    g->dev=(uint32_t)s->st_dev; g->ino=(uint32_t)s->st_ino;
    g->nlink=(uint16_t)s->st_nlink;
    g->size=s->st_size;
#ifdef _WIN32
    /* FreeBSD mode bits: directories rwxr-xr-x, files rw-r--r--. */
    g->mode=(uint16_t)(S_ISDIR(s->st_mode) ? 0040755 : 0100644);
    g->blocks=(s->st_size+511)/512; g->blksize=4096;
    g->atime=(GuestTimespec){s->st_atime,0};
    g->mtime=(GuestTimespec){s->st_mtime,0};
    g->ctime=(GuestTimespec){s->st_ctime,0};
#else
    g->mode=(uint16_t)s->st_mode;
    g->blocks=s->st_blocks; g->blksize=(uint32_t)s->st_blksize;
    g->atime=(GuestTimespec){s->st_atim.tv_sec,s->st_atim.tv_nsec};
    g->mtime=(GuestTimespec){s->st_mtim.tv_sec,s->st_mtim.tv_nsec};
    g->ctime=(GuestTimespec){s->st_ctim.tv_sec,s->st_ctim.tv_nsec};
#endif
    g->birthtime=g->ctime;
}
static File *get(int fd) {
    if (fd<3 || fd>=MAX_FILES || !files[fd].used) return NULL;
    return &files[fd];
}
/* EXMBO_AUDIO_TRACE=1: sound file opens and failed reads (missing game sounds). */
/* EXMBO_FILE_TRACE=1: every open, stat and read of guest files (diagnostics). */
static int file_trace(void) { static int v=-1; if (v<0) { const char *e=getenv("EXMBO_FILE_TRACE"); v=e && e[0]=='1'; } return v; }
static int audio_trace(void) { static int v=-1; if (v<0) { const char *e=getenv("EXMBO_AUDIO_TRACE"); v=e && e[0]=='1'; } return v; }

/* rc14 diagnostics: a tester log named no map (no stage row at all), so the map had to be guessed
 * from a screenshot. Keep the last guest paths opened and print them once when the guest reaches a
 * battle's arrival phase: the stage data archive is among them. Cost per open is one bounded
 * memcpy under the descriptor lock; nothing is printed unless a battle starts. */
#define RECENT_OPEN_COUNT 32
#define RECENT_OPEN_PATH 160
static char recent_opens[RECENT_OPEN_COUNT][RECENT_OPEN_PATH];
static unsigned recent_open_slot, recent_open_count;
/* The marker may be split across two writes: the tail of the last one is kept. */
#define SCAN_TAIL 32
static char scan_tail[SCAN_TAIL];
static size_t scan_tail_len;
static pthread_mutex_t log_lock=PTHREAD_MUTEX_INITIALIZER;
/* A marker of the guest's own log for "the map is up" (see STAGE34-NOTES: battle detection). */
static const char BattleArrival[] = "BattleFlowArrivalPhase";
static void note_recent_open_locked(const char *guest) {
    if (!guest || !*guest) return;
    snprintf(recent_opens[recent_open_slot], RECENT_OPEN_PATH, "%s", guest);
    recent_open_slot = (recent_open_slot + 1) % RECENT_OPEN_COUNT;
    if (recent_open_count < RECENT_OPEN_COUNT) ++recent_open_count;
}
static const char *find_sub(const char *hay, size_t hay_size, const char *needle) {
    const size_t n = strlen(needle);
    if (hay_size < n || !n) return NULL;
    const char *end = hay + (hay_size - n);
    for (const char *p = hay; p <= end; ++p) {
        p = memchr(p, needle[0], (size_t)(end - p) + 1);
        if (!p) return NULL;
        if (!memcmp(p, needle, n)) return p;
    }
    return NULL;
}
static void report_stage_paths(void) {
    char copy[RECENT_OPEN_COUNT][RECENT_OPEN_PATH];
    unsigned count, at;
    pthread_mutex_lock(&lock);
    memcpy(copy, recent_opens, sizeof copy);
    count = recent_open_count;
    at = (recent_open_slot + RECENT_OPEN_COUNT - count) % RECENT_OPEN_COUNT;
    pthread_mutex_unlock(&lock);
    printf("Stage data: %u guest paths opened before this battle (oldest first)\n", count);
    for (unsigned i = 0; i < count; ++i, at = (at + 1) % RECENT_OPEN_COUNT)
        printf("Stage path: %s\n", copy[at]);
}
/* Guest log output (fd 1/2). The guest buffers its own stdout, so the marker may sit anywhere in
 * a flush: the first 64 KiB of the write are scanned, and a marker split across two writes is
 * caught through the 32 bytes kept from the previous one. A battle starts a few times an hour. */
#define SCAN_MAX (64u << 10)
static void note_guest_log(int fd, const void *buffer, size_t size) {
    if (fd > 2 || size == 0 || !buffer) return;
    const char *p = buffer;
    const size_t scanned = size < SCAN_MAX ? size : SCAN_MAX;
    const size_t head = scanned < SCAN_TAIL ? scanned : SCAN_TAIL;
    char window[SCAN_TAIL + SCAN_TAIL];
    pthread_mutex_lock(&log_lock);
    memcpy(window, scan_tail, scan_tail_len);
    memcpy(window + scan_tail_len, p, head);
    const int split = find_sub(window, scan_tail_len + head, BattleArrival) != NULL;
    scan_tail_len = scanned < SCAN_TAIL ? scanned : SCAN_TAIL;
    memcpy(scan_tail, p + (scanned - scan_tail_len), scan_tail_len);
    pthread_mutex_unlock(&log_lock);
    if (split || find_sub(p, scanned, BattleArrival)) {
        printf("Battle start: the guest reached its arrival phase\n");
        report_stage_paths();
        exmbogpu_note_battle_start();
    }
}

/* Game mounts (including linked mod overlays) are read-only, and so is the player's own music folder
 * (/usb0, runtime_exvs.c). Saves use other mounts. */
static int game_path(const char *p) {
    if (!p || !*p) return 0;
    if (*p!='/') return 1;
    return (!strncmp(p,"/app0",5) && (!p[5] || p[5]=='/')) ||
           (!strncmp(p,"/hostapp",8) && (!p[8] || p[8]=='/')) ||
           (!strncmp(p,"/usb0",5) && (!p[5] || p[5]=='/'));
}
/* All operations return >=0 or -(host errno); wrappers adapt the convention. */
static int64_t do_open(const char *guest,int flags,int mode) {
    if (game_path(guest) && (flags & (3|0x8|0x200|0x400|0x800))) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
#ifdef _WIN32
    /* Windows cannot open a directory as a CRT descriptor: directories are listings only. */
    (void)mode;
    HostStat s;
    Listing *dir=NULL;
    int host=-1;
    wchar_t wide[1100];
    const int usb=usb_path(guest,path,wide,1100);
    if (!(usb ? _wstat64(wide,&s) : host_stat(path,&s)) && S_ISDIR(s.st_mode)) {
        if (flags&3) return -EISDIR;
        if (!(dir=usb ? list_usb(wide) : list_guest_directory(guest,path))) return -EACCES;
    } else if (flags&0x20000) {
        e=errno==ENOENT ? ENOENT : ENOTDIR;
        if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
        return -e;
    } else {
        host=usb ? _wopen(wide,_O_RDONLY|_O_BINARY|_O_NOINHERIT) : open(path,host_flags(flags)&~O_DIRECTORY,_S_IREAD|_S_IWRITE);
        if (host<0) {
            e=errno;
            if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
            return -e;
        }
        if (host_fstat(host,&s)) memset(&s,0,sizeof(s));
    }
#else
    int host=open(path,host_flags(flags),mode ? mode : 0644);
    if (host<0) {
        e=errno;
        if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
        return -e;
    }
    struct stat s;
    Listing *dir=NULL;
    if (!fstat(host,&s) && S_ISDIR(s.st_mode)) dir=list_guest_directory(guest,path);
#endif
    pthread_mutex_lock(&lock);
    int fd=-1;
    for (int i=3;i<MAX_FILES;++i) if (!files[i].used) { fd=i; break; }
    if (fd<0) { pthread_mutex_unlock(&lock); if (host>=0) close(host); free_listing(dir); return -EMFILE; }
    files[fd]=(File){.used=1,.host=host,.dir=dir};
    snprintf(files[fd].path,sizeof(files[fd].path),"%s",guest);
    ++opens;
    note_recent_open_locked(guest);
    pthread_mutex_unlock(&lock);
    if (file_trace()) printf("File trace: open(%s, flags 0x%x) -> fd %d, %lld bytes\n",guest,flags,fd,(long long)s.st_size);
    if (audio_trace() && strstr(guest,"sound/")) printf("Audio trace: open(%s) -> fd %d, %lld bytes\n",guest,fd,(long long)s.st_size);
    const char *mod_trace=getenv("EXMBO_MOD_TRACE"), *mod_root=getenv("EXMBO_MODS_DIR");
    if (mod_trace && mod_trace[0]=='1' && mod_root) {
        char actual[PATH_MAX],root[PATH_MAX];
        static _Atomic unsigned traced;
        if (realpath(path,actual) && realpath(mod_root,root)) {
            size_t n=strlen(root);
            if (!strncmp(actual,root,n) && (actual[n]=='/' || actual[n]=='\\') &&
                atomic_fetch_add_explicit(&traced,1,memory_order_relaxed)<32)
                printf("Mods: open %s -> %s\n",guest,actual);
        }
    }
    return fd;
}
static int64_t do_close(int fd) {
    if (fd>=0 && fd<3) return 0;
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    if (!f) { pthread_mutex_unlock(&lock); return -EBADF; }
    if (f->host>=0) close(f->host);
    free_listing(f->dir);
    *f=(File){0};
    pthread_mutex_unlock(&lock);
    return 0;
}
static int host_fd(int fd) {
    if (fd>=0 && fd<3) return fd;
    File *f=get(fd);
    return f ? f->host : -1;
}
#ifdef _WIN32
/* The CRT reads and writes at most INT_MAX bytes per call. */
static ssize_t host_read(int h,void *buffer,uint64_t size) { return read(h,buffer,(unsigned)(size>0x7ffff000 ? 0x7ffff000 : size)); }
static ssize_t host_write(int h,const void *buffer,uint64_t size) { return write(h,buffer,(unsigned)(size>0x7ffff000 ? 0x7ffff000 : size)); }
#else
#define host_read read
#define host_write write
#endif
/* Pages of the destination may be write-protected for GPU tracking: the kernel's copy then
 * fails with EFAULT instead of faulting to our handler. A user-mode write to each page first
 * goes through the handler, which unprotects it (and records the upcoming write). */
static void touch_for_write(void *buffer,uint64_t size) {
    if (!size) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096) {
        volatile unsigned char *b=(volatile unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
        *b=*b;
    }
}
/* EXMBO_IO_STATS=1: read latency, every two seconds. A streaming engine whose asset threads
 * fall behind shows up here as long or many reads before a model appears. */
static int io_stats(void) {
    static int on = -1;
    if (on < 0) on = getenv("EXMBO_IO_STATS") != NULL;
    return on;
}
static _Atomic uint64_t io_count, io_total_ns, io_max_ns, io_next_ms;
static void io_note(uint64_t ns) {
    if (!io_stats()) return;
    atomic_fetch_add_explicit(&io_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&io_total_ns, ns, memory_order_relaxed);
    uint64_t seen = atomic_load_explicit(&io_max_ns, memory_order_relaxed);
    while (ns > seen && !atomic_compare_exchange_strong_explicit(&io_max_ns, &seen, ns, memory_order_relaxed, memory_order_relaxed)) {}
    struct timespec now_ts;
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    const uint64_t now = (uint64_t)now_ts.tv_sec * 1000 + (uint64_t)now_ts.tv_nsec / 1000000;
    uint64_t due = atomic_load_explicit(&io_next_ms, memory_order_relaxed);
    if (now >= due && atomic_compare_exchange_strong_explicit(&io_next_ms, &due, now + 2000, memory_order_relaxed, memory_order_relaxed)) {
        const uint64_t count = atomic_exchange_explicit(&io_count, 0, memory_order_relaxed);
        const uint64_t total = atomic_exchange_explicit(&io_total_ns, 0, memory_order_relaxed);
        const uint64_t worst = atomic_exchange_explicit(&io_max_ns, 0, memory_order_relaxed);
        if (count) printf("IO: %llu reads in 2 s, avg %.3f ms, max %.3f ms\n",
                          (unsigned long long)count, count ? total / 1e6 / count : 0.0, worst / 1e6);
    }
}
static int64_t do_read(int fd,void *buffer,uint64_t size) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    struct timespec t0, t1;
    const int timed = io_stats();
    if (timed) clock_gettime(CLOCK_MONOTONIC, &t0);
    touch_for_write(buffer,size);
    ssize_t n=host_read(h,buffer,size);
    if (timed) { clock_gettime(CLOCK_MONOTONIC, &t1);
        io_note((uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t1.tv_nsec - t0.tv_nsec)); }
    if (file_trace()) printf("File trace: read(fd %d, %llu into %p) -> %lld\n",fd,(unsigned long long)size,buffer,(long long)n);
    if (n<0) { if (audio_trace()) printf("Audio trace: read(fd %d, %llu) failed, errno %d\n",fd,(unsigned long long)size,errno); return -errno; }
    atomic_fetch_add_explicit(&reads,1,memory_order_relaxed); atomic_fetch_add_explicit(&bytes_read,(uint64_t)n,memory_order_relaxed);
    return n;
}
static int64_t do_pread(int fd,void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    struct timespec t0, t1;
    const int timed = io_stats();
    if (timed) clock_gettime(CLOCK_MONOTONIC, &t0);
    touch_for_write(buffer,size);
    ssize_t n=pread(h,buffer,size,offset);
    if (timed) { clock_gettime(CLOCK_MONOTONIC, &t1);
        io_note((uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t1.tv_nsec - t0.tv_nsec)); }
    if (file_trace()) printf("File trace: pread(fd %d, %llu @%lld into %p) -> %lld\n",fd,(unsigned long long)size,(long long)offset,buffer,(long long)n);
    if (n<0) { if (audio_trace()) printf("Audio trace: pread(fd %d, %llu @%lld) failed, errno %d\n",fd,(unsigned long long)size,(long long)offset,errno); return -errno; }
    atomic_fetch_add_explicit(&reads,1,memory_order_relaxed); atomic_fetch_add_explicit(&bytes_read,(uint64_t)n,memory_order_relaxed);
    return n;
}
static int64_t do_write(int fd,const void *buffer,uint64_t size) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    note_guest_log(fd,buffer,size);
    ssize_t n=host_write(h,buffer,size);
    if (n<0) return -errno;
    atomic_fetch_add_explicit(&writes,1,memory_order_relaxed);
    return n;
}
static int64_t do_pwrite(int fd,const void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    ssize_t n=pwrite(h,buffer,size,offset);
    return n<0 ? -errno : n;
}
static int64_t do_lseek(int fd,int64_t offset,int whence) {
    File *f=get(fd);
    if (!f) return -EBADF;
    if (whence<0 || whence>2) return -EINVAL;
    if (f->dir) {
        /* Directory offsets are entry indices for getdirentries. */
        if (whence==0 && offset>=0) { f->position=(size_t)offset; return offset; }
        return -EINVAL;
    }
    int64_t r=host_lseek(f->host,offset,whence);
    return r<0 ? -errno : r;
}
static int64_t do_fstat(int fd,GuestStat *out) {
    int h=host_fd(fd);
    HostStat s;
#ifdef _WIN32
    if (h<0) { /* directory: a listing only, stat the path it was opened with */
        File *f=get(fd); char path[1024];
        if (!f || !f->dir) return -EBADF;
        if (!out) return -EFAULT;
        if (translate(f->path,path,sizeof(path)) || host_stat(path,&s)) return -EBADF;
        convert_stat(&s,out); return 0;
    }
#else
    if (h<0) return -EBADF;
#endif
    if (!out) return -EFAULT;
    if (host_fstat(h,&s)) return -errno;
    convert_stat(&s,out); return 0;
}
static int64_t do_stat(const char *guest,GuestStat *out) {
    char path[1024]; HostStat s;
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (!out) return -EFAULT;
    if (host_stat(path,&s)) { int err=errno; if (file_trace()) printf("File trace: stat(%s) -> errno %d\n",guest,err); return -err; }
    if (file_trace()) printf("File trace: stat(%s) -> %lld bytes\n",guest,(long long)s.st_size);
    convert_stat(&s,out); return 0;
}
static int64_t do_getdents(int fd,char *buffer,uint64_t size,int64_t *basep) {
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    int64_t result=0;
    if (!f) result=-EBADF;
    else if (!f->dir) result=-EINVAL;
    else if (!buffer) result=-EFAULT;
    else if (size<512) result=-EINVAL;
    else {
        if (basep) *basep=(int64_t)f->position;
        uint64_t written=0;
        while (f->position<f->dir->count) {
            const char *name=f->dir->names+f->dir->offsets[f->position];
            size_t n=strlen(name); if (n>255) n=255;
            uint16_t reclen=(uint16_t)((8+n+1+7)&~(size_t)7);
            if (written+reclen>size) break;
            char *p=buffer+written;
            memset(p,0,reclen);
            uint32_t ino=(uint32_t)f->position+1;
            memcpy(p,&ino,4); memcpy(p+4,&reclen,2);
            p[6]=(char)f->dir->types[f->position]; p[7]=(char)n;
            memcpy(p+8,name,n);
            written+=reclen; ++f->position;
        }
        result=(int64_t)written;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int64_t path_op(const char *guest,int op,int mode) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    int r= op==0 ? mkdir(path,mode ? mode : 0755) : op==1 ? rmdir(path) : unlink(path);
    return r ? -errno : 0;
}
static int64_t do_rename(const char *from,const char *to) {
    if (game_path(from) || game_path(to)) return -EROFS;
    char a[1024],b[1024];
    int e=translate(from,a,sizeof(a));
    if (!e) e=translate(to,b,sizeof(b));
    if (e) return -e;
#ifdef _WIN32
    /* POSIX rename replaces an existing target; the CRT's fails. */
    return MoveFileExA(a,b,MOVEFILE_REPLACE_EXISTING) ? 0 : -compat_errno_from_win32(GetLastError());
#else
    return rename(a,b) ? -errno : 0;
#endif
}
static int64_t do_ftruncate(int fd,int64_t length) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
#ifdef _WIN32
    return _chsize_s(h,length) ? -errno : 0;
#else
    return ftruncate(h,length) ? -errno : 0;
#endif
}
static int64_t do_truncate(const char *guest,int64_t length) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
#ifdef _WIN32
    int h=open(path,O_RDWR|O_BINARY);
    if (h<0) return -errno;
    int r=_chsize_s(h,length) ? -errno : 0;
    close(h);
    return r;
#else
    return truncate(path,length) ? -errno : 0;
#endif
}
static int64_t do_fsync(int fd) { int h=host_fd(fd); if (h<0) return -EBADF; return fsync(h) ? -errno : 0; }
static int64_t do_access(const char *guest,int mode) {
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
#ifdef _WIN32
    return access(path,mode&6) ? -errno : 0; /* X_OK is invalid for the CRT */
#else
    return access(path,mode&7) ? -errno : 0;
#endif
}

/* Convention adapters: sceKernel* -> Orbis error codes, POSIX -> -1 + errno. */
static int64_t sce(int64_t r) { return r<0 ? ERR(runtime_guest_errno((int)-r)) : r; }
static int64_t posix(int64_t r) { if (r<0) { *runtime_errno()=runtime_guest_errno((int)-r); return -1; } return r; }
#define PAIR(name,params,args) \
    static ABI int64_t sce_##name params { return sce(do_##name args); } \
    static ABI int64_t posix_##name params { return posix(do_##name args); }
PAIR(open,(const char *p,int f,int m),(p,f,m))
PAIR(close,(int fd),(fd))
PAIR(read,(int fd,void *b,uint64_t n),(fd,b,n))
PAIR(pread,(int fd,void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(write,(int fd,const void *b,uint64_t n),(fd,b,n))
PAIR(pwrite,(int fd,const void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(lseek,(int fd,int64_t o,int w),(fd,o,w))
PAIR(fstat,(int fd,GuestStat *s),(fd,s))
PAIR(stat,(const char *p,GuestStat *s),(p,s))
PAIR(getdents,(int fd,char *b,uint64_t n,int64_t *base),(fd,b,n,base))
PAIR(rename,(const char *a,const char *b),(a,b))
PAIR(ftruncate,(int fd,int64_t l),(fd,l))
PAIR(truncate,(const char *p,int64_t l),(p,l))
PAIR(fsync,(int fd),(fd))
static ABI int64_t posix_access(const char *p,int m) { return posix(do_access(p,m)); }
static ABI int64_t sce_mkdir(const char *p,int m) { return sce(path_op(p,0,m)); }
static ABI int64_t posix_mkdir(const char *p,int m) { return posix(path_op(p,0,m)); }
static ABI int64_t sce_rmdir(const char *p) { return sce(path_op(p,1,0)); }
static ABI int64_t posix_rmdir(const char *p) { return posix(path_op(p,1,0)); }
static ABI int64_t sce_unlink(const char *p) { return sce(path_op(p,2,0)); }
static ABI int64_t posix_unlink(const char *p) { return posix(path_op(p,2,0)); }
static ABI int32_t sce_check_reachability(const char *p) {
    GuestStat s; return (int32_t)sce(do_stat(p,&s));
}

static const RuntimeExport exports[]={
    {"sceKernelOpen",sce_open}, {"open",posix_open}, {"_open",posix_open},
    {"sceKernelClose",sce_close}, {"close",posix_close}, {"_close",posix_close},
    {"sceKernelRead",sce_read}, {"read",posix_read}, {"_read",posix_read},
    {"sceKernelPread",sce_pread}, {"pread",posix_pread},
    {"sceKernelWrite",sce_write}, {"write",posix_write}, {"_write",posix_write},
    {"sceKernelPwrite",sce_pwrite}, {"pwrite",posix_pwrite},
    {"sceKernelLseek",sce_lseek}, {"lseek",posix_lseek},
    {"sceKernelFstat",sce_fstat}, {"fstat",posix_fstat},
    {"sceKernelStat",sce_stat}, {"stat",posix_stat},
    {"sceKernelGetdirentries",sce_getdents}, {"getdirentries",posix_getdents},
    {"sceKernelRename",sce_rename}, {"rename",posix_rename},
    {"sceKernelFtruncate",sce_ftruncate}, {"ftruncate",posix_ftruncate},
    {"sceKernelTruncate",sce_truncate}, {"truncate",posix_truncate},
    {"sceKernelFsync",sce_fsync}, {"fsync",posix_fsync},
    {"access",posix_access}, {"sceKernelCheckReachability",sce_check_reachability},
    {"sceKernelMkdir",sce_mkdir}, {"mkdir",posix_mkdir},
    {"sceKernelRmdir",sce_rmdir}, {"rmdir",posix_rmdir},
    {"sceKernelUnlink",sce_unlink}, {"unlink",posix_unlink},
};
uintptr_t runtime_file_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
/* Host-side helpers for other modules (e.g. SaveData, Fios). */
int64_t runtime_file_open(const char *p,int f,int m) { return do_open(p,f,m); }
int64_t runtime_file_close(int fd) { return do_close(fd); }
int64_t runtime_file_read(int fd,void *b,uint64_t n) { return do_read(fd,b,n); }
int64_t runtime_file_pread(int fd,void *b,uint64_t n,int64_t o) { return do_pread(fd,b,n,o); }
int64_t runtime_file_write(int fd,const void *b,uint64_t n) { return do_write(fd,b,n); }
int64_t runtime_file_lseek(int fd,int64_t o,int w) { return do_lseek(fd,o,w); }
int64_t runtime_file_stat(const char *p,void *s) { return do_stat(p,s); }
int64_t runtime_file_fstat(int fd,void *s) { return do_fstat(fd,s); }
int64_t runtime_file_getdents(int fd,char *b,uint64_t n,int64_t *base) { return do_getdents(fd,b,n,base); }
int runtime_file_translate(const char *guest,char *out,size_t size) { return translate(guest,out,size); }
void runtime_file_report(void) {
    printf("Runtime: files opened=%zu, reads=%zu (%llu bytes), writes=%zu, not found=%zu\n",
           opens,reads,(unsigned long long)bytes_read,writes,missing);
}

