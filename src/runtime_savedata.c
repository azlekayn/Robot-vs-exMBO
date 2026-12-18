/* libSceSaveData on host directories:
 *   <user>/savedata/<profile>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<profile>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<profile>/<title id>.memory/memory.dat  SaveDataMemory
 * <profile> is the profile in the user's seat (runtime_profiles.c): the user id itself unless
 * the launcher assigns profiles.
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/exmbogpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <ftw.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_NOT_MOUNTED ((int32_t)0x809F0004)
#define ERR_EXISTS ((int32_t)0x809F0007)
#define ERR_NOT_FOUND ((int32_t)0x809F0008)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MOUNT_FULL ((int32_t)0x809F000C)
#define ERR_BAD_MOUNTED ((int32_t)0x809F000D)
#define ERR_INVALID_USER ((int32_t)0x809F0011)
#define ERR_MEMORY_NOT_READY ((int32_t)0x809F0012)
#define MODE_RDONLY 1
#define MODE_CREATE 4
#define MODE_COPY_ICON 16
#define MODE_CREATE2 32
#define SLOTS 16

typedef struct { char data[10]; char pad[6]; } TitleId;
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param; int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; const void *fingerprint;
                 uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } Mount1;
typedef struct { int32_t user; int32_t pad; const DirName *dir; uint64_t blocks; uint32_t mode;
                 uint8_t reserved[32]; int32_t pad2; } Mount2;
typedef struct { MountPoint point; uint64_t required_blocks; uint32_t unused, status; uint8_t reserved[28]; int32_t pad; } MountResult;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t unused;
                 uint8_t reserved[32]; int32_t pad2; } Delete;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t key, order;
                 uint8_t reserved[32]; } SearchCond;
typedef struct { uint64_t blocks, free_blocks; uint8_t reserved[32]; } SearchInfo;
typedef struct { uint32_t hits; int32_t pad; DirName *names; uint32_t names_capacity, set_count;
                 Param *params; SearchInfo *infos; uint8_t reserved[12]; int32_t pad2; } SearchResult;
typedef struct { const void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1)==80 && sizeof(Mount2)==64,"OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult)==64,"OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond)==64 && sizeof(SearchResult)==56,"dir name search layouts");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static char title_id[16]="UNKNOWN";
static struct { int used; char host[700], meta[700]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
static size_t mounts_done, memory_writes;
/* recomp plugins (SaveServ): the save is the .memory folder. Sync before the game reads it, once
 * per start, tell the plugin after each completed write, and give it the both-way window again
 * when the game stops holding its saves (terminate, quit).
 *
 * All three are called from the game's own save calls (one thread), so the folder and the latch
 * need no lock of their own. The folder is recorded when the plugin is told, so the release passes
 * exactly the folder the plugin was loaded for. */
static int plugins_loading_done;
static char plugins_save_folder[720];
static void plugins_saves_loading(const char *dir) {
    if (plugins_loading_done) return;
    plugins_loading_done=1;
    /* A later memory setup (another profile) must not retarget the release: the plugin was told
     * this folder and only this one. */
    snprintf(plugins_save_folder,sizeof(plugins_save_folder),"%s",dir);
    exmbogpu_plugins_saves_loading(dir);
}
static void plugins_saves_released(void) {
    if (!plugins_save_folder[0]) return;
    /* The next memory setup is a new start of the save data: sync both ways before it reads. */
    plugins_loading_done=0;
    exmbogpu_plugins_saves_released(plugins_save_folder);
}

void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
}
const char *runtime_savedata_title(void) { return title_id; }

static int host_separator(char c) {
#ifdef _WIN32
    return c=='/' || c=='\\';
#else
    return c=='/';
#endif
}
/* Creates `path` and its parents. The separators are the ones the path uses (an extended "\\?\"
 * path has only '\'; elsewhere only '/') and its root ("C:", "\\server\share",
 * "\\?\UNC\server\share") is skipped. */
static int make_dirs(const char *path) {
    char buffer[700];
    snprintf(buffer,sizeof(buffer),"%s",path);
    runtime_host_path(buffer);
    for (char *p=buffer+runtime_host_root(buffer);*p;++p)
        if (host_separator(*p)) { const char sep=*p; *p=0; mkdir(buffer,0755); *p=sep; }
    return mkdir(buffer,0755) && errno!=EEXIST ? -1 : 0;
}
static int title_shape9(const char *text) {
    for (size_t i=0;i<4;++i) if (text[i]<'A' || text[i]>'Z') return 0;
    for (size_t i=4;i<9;++i) if (text[i]<'0' || text[i]>'9') return 0;
    return 1;
}
static int title_shape(const char *text) { return title_shape9(text) && text[9]==0; }
/* The guest's TitleId becomes a directory name: 0 when there is none or it is empty (the API's
 * "use the calling title", which the old root() also treated as the host title), 1 when a
 * validated id was copied, -1 for a malformed non-empty one. Empty-as-default matters because
 * a game may zero-fill the struct instead of passing NULL. The 10-byte field need not be
 * NUL-terminated: read at most its size, then keep the nine characters a PS4 title id has. */
static int title_arg(const TitleId *title, char out[11]) {
    if (!title || title->data[0]==0) return 0;
    if (strnlen(title->data,sizeof(title->data))<9) return -1;
    memcpy(out,title->data,9); out[9]=0;
    return title_shape9(out) ? 1 : -1;
}
static void root(int32_t user, const char *title, char *out, size_t size) {
    char profile[RUNTIME_PROFILE_ID_SIZE];
    runtime_profile_dir(user,profile);
    /* Only a validated title, or the host's own when it has the shape, becomes a component. */
    const char *id=title && title_shape(title) ? title : title_shape(title_id) ? title_id : "UNKNOWN";
    snprintf(out,size,"%s/savedata/%s/%s",runtime_file_user_dir(),profile,id);
    runtime_host_path(out);
}
static int valid_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (!n || n==max) return 0;
    /* No separators and no parent component. */
    for (size_t i=0;i<n;++i) {
        if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
#ifdef _WIN32
        if (name[i]==':') return 0; /* a drive letter or an NTFS stream on Windows */
#endif
    }
    return 1;
}
static void write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta); runtime_host_path(path);
    FILE *f=fopen(path,"wb");
    if (f) { Param copy=*p; copy.mtime=time(NULL); fwrite(&copy,sizeof(copy),1,f); fclose(f); }
}
static int read_param(const char *meta, Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta); runtime_host_path(path);
    memset(p,0,sizeof(*p));
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    size_t n=fread(p,sizeof(*p),1,f); fclose(f);
    struct stat st;
    if (!stat(path,&st)) p->mtime=st.st_mtime;
    return n==1 ? 0 : -1;
}
#ifdef _WIN32
static void remove_tree(const char *path) { compat_remove_tree(path); }
#else
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw; return remove(path);
}
static void remove_tree(const char *path) { nftw(path,remove_entry,16,FTW_DEPTH|FTW_PHYS); }
#endif

/* A save's param (title, subtitle, date) for the save dialog; 0 when it exists. */
int runtime_savedata_param(int32_t user, const char *dir, void *param) {
    if (!valid_name(dir,32)) return -1;
    char base[600], meta[680];
    root(user,NULL,base,sizeof(base));
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir); runtime_host_path(meta);
    return read_param(meta,(Param *)param);
}
/* Host path of a save's icon0.png (the location picture in the save dialog); 0 when named. */
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size) {
    if (!valid_name(dir,32)) return -1;
    char base[600];
    root(user,NULL,base,sizeof(base));
    snprintf(out,size,"%s/%s.sce_sys/icon0.png",base,dir); runtime_host_path(out);
    return 0;
}
static ABI int32_t save_initialize(const void *param) { (void)param; initialized=1; return 0; }
static ABI int32_t save_terminate(void) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    initialized=0;
    /* The game has finished with its saves: the plugins get their both-way window (SaveServ). */
    plugins_saves_released();
    return 0;
}
static int32_t mount(int32_t user, const char *title, const DirName *dir, uint32_t mode, MountResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !result || !valid_name(dir->data,sizeof(dir->data))) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(user,title,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,dir->data); runtime_host_path(host);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir->data); runtime_host_path(meta);
    struct stat st;
    int exists=!stat(host,&st) && S_ISDIR(st.st_mode);
    if ((mode & MODE_CREATE) && exists) return ERR_EXISTS;
    if (!(mode & (MODE_CREATE|MODE_CREATE2)) && !exists) return ERR_NOT_FOUND;
    pthread_mutex_lock(&lock);
    int slot=-1;
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
        if (!slots[i].used && slot<0) slot=i;
    }
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
    if (!exists && (make_dirs(host) || make_dirs(meta))) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if (!exists) { Param empty={0}; write_param(meta,&empty); }
    slots[slot].used=1;
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    memset(result,0,sizeof(*result));
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    runtime_file_mount(result->point.data,host);
    ++mounts_done;
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
           exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    return 0;
}
static ABI int32_t save_mount(const Mount1 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    char id[11];
    const int titled=title_arg(m->title,id);
    if (titled<0) return ERR_PARAMETER;
    return mount(m->user,titled ? id : NULL,m->dir,m->mode,result);
}
static ABI int32_t save_mount2(const Mount2 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,NULL,m->dir,m->mode,result);
}
static int slot_of(const MountPoint *point) {
    if (!point || strnlen(point->data,sizeof(point->data))>=sizeof(point->data)) return -1;
    if (strncmp(point->data,"/savedata",9)) return -1;
    const long slot=strtol(point->data+9,NULL,10);
    return slot>=0 && slot<SLOTS && slots[slot].used ? (int)slot : -1;
}
static ABI int32_t save_no_backup(const void *param) { return param ? ERR_NOT_FOUND : ERR_PARAMETER; }
static ABI int32_t save_umount(const MountPoint *point) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot>=0) {
        /* Unmount the canonical name, not the guest's 16-byte field. */
        char name[16];
        snprintf(name,sizeof(name),"/savedata%d",slot);
        runtime_file_unmount(name);
        /* No plugin release here. A plugin is told one save folder (`saves_loading`), and for this
         * port that is the SaveDataMemory blob, which is not a mount: releasing an unrelated
         * save directory would point the plugin at a folder it was never loaded for, and a
         * both-way sync could then download over a save the game still holds. The release
         * belongs to terminate and the quit path (and to a memory setup's folder only). */
        slots[slot].used=0;
    }
    pthread_mutex_unlock(&lock);
    return slot>=0 ? 0 : ERR_NOT_FOUND;
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
    Param p; read_param(slots[slot].meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)size,(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)size,(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)size,(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
    write_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    return 0;
bad:
    pthread_mutex_unlock(&lock);
    return ERR_PARAMETER;
}
/* The other half of save_set_param, plus type 5 (modification time, time_t). */
static ABI int32_t save_get_param(const MountPoint *point, uint32_t type, void *buffer, uint64_t size, uint64_t *got) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || !size) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
    Param p; read_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    const void *from;
    uint64_t n;
    switch (type) {
    case 0: from=&p; n=sizeof(p); break;
    case 1: from=p.title; n=strnlen(p.title,sizeof(p.title)-1)+1; break;
    case 2: from=p.subtitle; n=strnlen(p.subtitle,sizeof(p.subtitle)-1)+1; break;
    case 3: from=p.detail; n=strnlen(p.detail,sizeof(p.detail)-1)+1; break;
    case 4: from=&p.user_param; n=4; break;
    case 5: from=&p.mtime; n=8; break;
    default: return ERR_PARAMETER;
    }
    if ((type==0 || type>=4) && size<n) return ERR_PARAMETER;
    if (n>size) n=size; /* a string cut to the buffer, still terminated */
    memcpy(buffer,from,n);
    if (type>=1 && type<=3) ((char *)buffer)[n-1]=0;
    if (got) *got=n;
    return 0;
}
static ABI int32_t save_icon(const MountPoint *point, const Icon *icon) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!icon || !icon->buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t r=ERR_NOT_MOUNTED;
    if (slot>=0) {
        char path[700]; snprintf(path,sizeof(path),"%s/icon0.png",slots[slot].meta); runtime_host_path(path);
        FILE *f=fopen(path,"wb");
        r=f && fwrite(icon->buffer,1,icon->data_size,f)==icon->data_size ? 0 : ERR_INTERNAL;
        if (f) fclose(f);
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t save_delete(const Delete *d) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!d || !d->dir || !valid_name(d->dir->data,sizeof(d->dir->data))) return ERR_PARAMETER;
    char id[11];
    const int titled=title_arg(d->title,id);
    if (titled<0) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(d->user,titled ? id : NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,d->dir->data); runtime_host_path(host);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,d->dir->data); runtime_host_path(meta);
    struct stat st;
    if (stat(host,&st)) return ERR_NOT_FOUND;
    remove_tree(host);
    remove_tree(meta);
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return 0;
}
/* SQL-LIKE pattern: % any run, _ one character. */
static int like(const char *s, const char *p) {
    if (!*p) return !*s;
    if (*p=='%') { for (;;++s) { if (like(s,p+1)) return 1; if (!*s) return 0; } }
    return *s && (*p=='_' || *p==*s) && like(s+1,p+1);
}
typedef struct { char name[32]; Param param; } Entry;
static uint32_t sort_key, sort_order;
static int compare(const void *a, const void *b) {
    const Entry *x=a, *y=b;
    int c = sort_key==1 ? (x->param.user_param>y->param.user_param)-(x->param.user_param<y->param.user_param)
          : sort_key==3 ? (x->param.mtime>y->param.mtime)-(x->param.mtime<y->param.mtime)
          : strcmp(x->name,y->name);
    return sort_order ? -c : c;
}
static ABI int32_t save_search(const SearchCond *cond, SearchResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!cond || !result) return ERR_PARAMETER;
    char id[11], pattern[33];
    const int titled=title_arg(cond->title,id);
    if (titled<0) return ERR_PARAMETER;
    /* DirName is 32 bytes with no guaranteed NUL: the pattern is never a path, but like()
     * and the log line read it as a string. */
    const size_t dn=cond->dir ? strnlen(cond->dir->data,sizeof(cond->dir->data)) : 0;
    memcpy(pattern,cond->dir ? cond->dir->data : "",dn); pattern[dn]=0;
    printf("Runtime: save data search '%s'\n",dn ? pattern : "*");
    char base[600];
    root(cond->user,titled ? id : NULL,base,sizeof(base));
    Entry *entries=NULL; size_t count=0, capacity=0;
    DIR *d=opendir(base);
    for (struct dirent *e; d && (e=readdir(d));) {
        size_t n=strlen(e->d_name);
        if (e->d_name[0]=='.' || n>=32 || (n>8 && !strcmp(e->d_name+n-8,".sce_sys"))) continue;
        if (cond->dir && pattern[0] && !like(e->d_name,pattern)) continue;
        if (count==capacity) { capacity=capacity ? capacity*2 : 16; entries=realloc(entries,capacity*sizeof(*entries)); }
        snprintf(entries[count].name,32,"%s",e->d_name);
        char meta[680]; snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,e->d_name); runtime_host_path(meta);
        read_param(meta,&entries[count].param);
        ++count;
    }
    if (d) closedir(d);
    sort_key=cond->key; sort_order=cond->order;
    if (count) qsort(entries,count,sizeof(*entries),compare);
    result->hits=(uint32_t)count;
    uint32_t set=count<result->names_capacity ? (uint32_t)count : result->names_capacity;
    for (uint32_t i=0;i<set;++i) {
        if (result->names) memcpy(result->names[i].data,entries[i].name,32);
        if (result->params) result->params[i]=entries[i].param;
        if (result->infos) { memset(&result->infos[i],0,sizeof(SearchInfo)); result->infos[i].blocks=32768; result->infos[i].free_blocks=16384; }
    }
    result->set_count=set;
    free(entries);
    return 0;
}
/* SaveDataMemory: one fixed-size blob per user/title. */
static int32_t memory_setup_existed(int32_t user, uint64_t size, const Param *param, uint64_t *existed);
static ABI int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
    return memory_setup_existed(user,size,param,NULL);
}
static int32_t memory_setup_existed(int32_t user, uint64_t size, const Param *param, uint64_t *existed) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!size) return ERR_PARAMETER;
    char base[600], dir[640];
    root(user,NULL,base,sizeof(base));
    snprintf(dir,sizeof(dir),"%s.memory",base); runtime_host_path(dir);
    if (make_dirs(dir)) return ERR_INTERNAL;
    /* The plugin may replace memory.dat here; it must be final before the game reads it. */
    plugins_saves_loading(dir);
    pthread_mutex_lock(&lock);
    snprintf(memory_path,sizeof(memory_path),"%s/memory.dat",dir); runtime_host_path(memory_path);
    FILE *f=fopen(memory_path,"r+b");
    if (!f) f=fopen(memory_path,"w+b");
    int32_t r=ERR_INTERNAL;
    if (f) {
        fseek(f,0,SEEK_END);
        const long had=ftell(f);
        if (existed) *existed=had>0 ? (uint64_t)had : 0;
        if ((uint64_t)had<size && ftruncate(fileno(f),(off_t)size)) goto done;
        memory_size=size; r=0;
    done:
        fclose(f);
    }
    if (!r && param) write_param(dir,param);
    pthread_mutex_unlock(&lock);
    if (!r) printf("Runtime: save data memory ready (%llu bytes)\n",(unsigned long long)size);
    return r;
}
static int32_t memory_io(void *buffer, uint64_t size, int64_t offset, int write) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || offset<0) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!memory_size) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }
    if ((uint64_t)offset+size>memory_size) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    FILE *f=fopen(memory_path,"r+b");
    int32_t r=ERR_INTERNAL;
    if (f && !fseek(f,offset,SEEK_SET) &&
        (write ? fwrite(buffer,1,size,f) : fread(buffer,1,size,f))==size) r=0;
    if (f) fclose(f);
    if (!r && write) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t memory_get(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,0); }
static ABI int32_t memory_set(int32_t user, void *buffer, uint64_t size, int64_t offset) {
    (void)user;
    const int32_t r=memory_io(buffer,size,offset,1);
    if (!r) exmbogpu_plugins_saves_committed();
    return r;
}
/* The v2 calls (SDK 4.5+; MBON 1.15 keeps its progress there) take one parameter struct each.
 * Bound to the v1 functions they read the struct pointer as the user and a size of 0: setup
 * failed, every read and write failed, and the game reported its save as corrupted and played
 * on without saving. One save memory (slot 0); the icon is not kept. */
typedef struct { void *buf; uint64_t size; int64_t offset; uint8_t reserved[40]; } MemoryData;
typedef struct { uint32_t option; int32_t user; uint64_t memory_size, icon_size; const Param *param;
                 const Icon *icon; uint32_t slot; uint8_t reserved[20]; } MemorySetup2;
typedef struct { uint64_t existed; uint8_t reserved[16]; } MemorySetupResult;
typedef struct { int32_t user; int32_t pad; MemoryData *data; Param *param; Icon *icon; uint32_t slot;
                 uint8_t reserved[28]; } MemoryGet2;
typedef struct { int32_t user; int32_t pad; const MemoryData *data; const Param *param; const Icon *icon;
                 uint32_t count, slot; uint8_t reserved[24]; } MemorySet2;
_Static_assert(sizeof(MemoryData)==64 && sizeof(MemorySetup2)==64 && sizeof(MemoryGet2)==64 &&
               sizeof(MemorySet2)==64,"OrbisSaveDataMemory*2 layouts");
static void memory_param_path(char *out, size_t size) {
    snprintf(out,size,"%s",memory_path);
    char *slash=strrchr(out,'/');
    if (slash) *slash=0;
}
static ABI int32_t memory_setup2(const MemorySetup2 *setup, MemorySetupResult *result) {
    if (!setup) return ERR_PARAMETER;
    uint64_t existed=0;
    const int32_t r=memory_setup_existed(setup->user,setup->memory_size,setup->param,&existed);
    if (!r && result) { memset(result,0,sizeof(*result)); result->existed=existed; }
    if (!r) printf("Runtime: save data memory: %s (slot %u)\n",existed ? "existing save" : "new save",setup->slot);
    return r;
}
static ABI int32_t memory_get2(MemoryGet2 *get) {
    if (!get) return ERR_PARAMETER;
    if (get->data) {
        const int32_t r=memory_io(get->data->buf,get->data->size,get->data->offset,0);
        if (r) return r;
    }
    if (get->param) {
        char meta[720]; memory_param_path(meta,sizeof(meta));
        pthread_mutex_lock(&lock);
        if (read_param(meta,get->param)) memset(get->param,0,sizeof(*get->param));
        pthread_mutex_unlock(&lock);
    }
    return 0;
}
static ABI int32_t memory_set2(const MemorySet2 *set) {
    if (!set) return ERR_PARAMETER;
    const uint32_t count=set->data ? (set->count ? set->count : 1) : 0;
    for (uint32_t i=0;i<count;++i) {
        const int32_t r=memory_io(set->data[i].buf,set->data[i].size,set->data[i].offset,1);
        if (r) return r;
    }
    if (set->param) {
        char meta[720]; memory_param_path(meta,sizeof(meta));
        pthread_mutex_lock(&lock);
        write_param(meta,set->param);
        pthread_mutex_unlock(&lock);
    }
    /* A completed save: every block and the param are on disk now. */
    exmbogpu_plugins_saves_committed();
    return 0;
}

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize",save_initialize}, {"sceSaveDataInitialize2",save_initialize},
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataMount",save_mount}, {"sceSaveDataMount2",save_mount2}, {"sceSaveDataUmount",save_umount},
    /* No backup copies are kept (saves are written straight to disk): unmount normally, and
     * there is never a backup to check or restore. */
    {"sceSaveDataUmountWithBackup",save_umount},
    {"sceSaveDataCheckBackupData",save_no_backup}, {"sceSaveDataRestoreBackupData",save_no_backup},
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataGetParam",save_get_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set},
    /* MBON 1.15: the v2 calls, over the same blob. */
    {"sceSaveDataSetupSaveDataMemory2",memory_setup2}, {"sceSaveDataGetSaveDataMemory2",memory_get2},
    {"sceSaveDataSetSaveDataMemory2",memory_set2},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }

