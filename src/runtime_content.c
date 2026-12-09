#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Offline AppContent provider for the configured base-game profile, plus the additional content
 * (DLC) installed on the host: one folder per entitlement label, as the PS4 keeps it
 * (`addcont/<TITLE_ID>/<label>/`), listed, mountable and with its entitlement key. No downloads
 * and no license server: a folder that is present is reported installed, which is what a console
 * does once the add-on's license is on the machine. */
#include <dirent.h>
#include <pthread.h>
#include <stddef.h>
#include "runtime.h"
#include "runtime_dlc_diag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define INVALID_ID ((int32_t)0x805a1000)
#define NOT_LOADED ((int32_t)0x805a1001)
#define PARAMETER ((int32_t)0x80d90002)
#define BUSY ((int32_t)0x80d90003)
#define NOT_FOUND ((int32_t)0x80d90005)
#define NO_ENTITLEMENT ((int32_t)0x80d90007)
static unsigned refs, initialized, configured;
static uint32_t parameters[5];
static unsigned queries, lists;
void runtime_content_configure(const uint32_t values[5]) {
    if (refs || initialized || (values[0]!=1 && values[0]!=3)) {
        fputs("ERROR: invalid or late content profile\n",stderr); exit(1);
    }
    memcpy(parameters,values,sizeof(parameters)); configured=1;
}
static void require_provider(void) {
    if (!configured) { fputs("STOP: AppContent needs --content-profile\n",stderr); exit(21); }
}
/* System modules: every library this eboot imports is provided by the host
 * runtime, so loading one only tracks a reference count. AppContent (0xb4)
 * additionally requires the configured content profile. */
static unsigned module_refs[0x10000];
static ABI int32_t module_load(uint16_t id) {
    if (!id) return INVALID_ID;
    if (id==0xb4) require_provider();
    if (module_refs[id]==UINT32_MAX) { fputs("STOP: module reference overflow\n",stderr); exit(21); }
    ++module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; printf("Runtime: AppContent host provider loaded; references=%u\n",refs); }
    else printf("Runtime: system module 0x%x loaded (host implementation)\n",id);
    return 0;
}
/* Internal variant (WipEout's Fios2 loads 0xd7): same tracking; the module's start result is 0. */
static ABI int32_t module_load_internal_arg(uint32_t id, int32_t argc, const void *argv, uint64_t flags, int32_t *result) {
    (void)argc; (void)argv; (void)flags;
    int32_t status=module_load((uint16_t)id);
    if (!status && result) *result=0;
    return status;
}
static ABI int32_t module_loaded(uint16_t id) {
    if (!id) return INVALID_ID;
    return module_refs[id] ? 0 : NOT_LOADED;
}
static ABI int32_t module_unload(uint16_t id) {
    int32_t result=module_loaded(id);
    if (result) return result;
    --module_refs[id];
    if (id==0xb4) { refs=module_refs[id]; if (!refs) initialized=0; }
    return 0;
}
static void require_loaded(void) {
    require_provider();
    if (!refs) { fputs("STOP: AppContent called before module load\n",stderr); exit(21); }
}
static ABI int32_t content_init(const unsigned char *init,unsigned char *boot) {
    require_loaded();
    if (!init || !boot) return PARAMETER;
    if (initialized) return BUSY;
    /* Only the reserved-zero init profile is implemented. */
    for (unsigned i=0;i<32;++i) if (init[i]) return PARAMETER;
    memset(boot,0,40); initialized=1;
    const char *addcont=getenv("EXMBO_ADDCONT_DIR");
    printf("Runtime: AppContent initialized; profile SKU=%u, add-ons from %s\n",
           parameters[0], addcont && *addcont ? addcont : "(none configured)");
    return 0;
}
static void require_initialized(void) {
    require_loaded();
    if (!initialized) { fputs("STOP: AppContent query before initialization\n",stderr); exit(21); }
}
static ABI int32_t param_int(uint32_t id,int32_t *out) {
    require_initialized();
    if (id>4 || !out) return PARAMETER;
    memcpy(out,&parameters[id],4); ++queries;
    printf("Runtime: AppContent parameter %u = %d\n",id,*out);
    return 0;
}
/* Add-ons: EXMBO_ADDCONT_DIR holds one or more host folders, separated by os.pathsep (';' on
 * Windows, ':' elsewhere). Each may be the addcont root (`.../addcont`), one title's folder
 * (`.../addcont/CUSA18758`) or a single add-on folder, so the same setting covers the launcher's
 * layout and a hand-copied one.
 *
 * The entitlement label is what the system reports and what the game looks up, and it is the last
 * part of the add-on's own `sce_sys/param.sfo` CONTENT_ID (`UP0700-CUSA18758_00-<label>`), not the
 * folder name: an add-on folder renamed by hand still has to list its real label. A 16-character
 * folder name is the fallback for a folder without a param.sfo.
 *
 * Service labels: the system ties add-ons to label 0 (the game's own title) and 1..7 (the titles
 * its param.sfo links with SERVICE_ID_ADDCONT_ADD_n, usually another region's release). This
 * provider has no param.sfo reader for the game, so it reports the installed set for every label
 * 0..7 rather than answering an empty list for a label it cannot attribute: a game only unlocks
 * what it looks up by label, and an empty list is the failure being fixed. */
typedef struct { char label[17]; char dir[1024]; } Addon;
#define ADDCONT_MAX 64
#define ADDCONT_INSTALLED 4
#ifdef _WIN32
#define ADDCONT_SEPARATOR ';'
#else
#define ADDCONT_SEPARATOR ':'
#endif
static Addon addons[ADDCONT_MAX];
static uint32_t addon_count, addons_scanned;
/* The comparator hook may ask from any guest thread, while the list/mount calls run on the
 * host's own threads: the scan and the label lookup take this lock, and the scan completes
 * before addons_scanned is set so a second caller never reads a half-built list. */
static pthread_mutex_t addons_lock=PTHREAD_MUTEX_INITIALIZER;
/* The guest struct the list call fills (OrbisAppContentAddcontInfo): the 17-byte label and its
 * padding, then the status at offset 20. */
typedef struct { char label[17]; uint8_t pad[3]; uint32_t status; } AddcontInfo;
_Static_assert(sizeof(AddcontInfo)==24,"OrbisAppContentAddcontInfo layout");
_Static_assert(offsetof(AddcontInfo,status)==20,"OrbisAppContentAddcontInfo status offset");

static void copy_text(char *out, size_t size, const char *text) {
    size_t n=strlen(text);
    if (n>=size) n=size-1;
    memcpy(out,text,n); out[n]=0;
}
/* `dir` + '/' + `name`; 0 when it does not fit. */
static int join_path(char *out, size_t size, const char *dir, const char *name) {
    size_t a=strlen(dir), b=strlen(name);
    if (!a || a+b+2>size) return 0;
    memcpy(out,dir,a); out[a]='/'; memcpy(out+a+1,name,b+1);
    runtime_host_path(out);
    return 1;
}
/* The last component of a host path. */
static void path_base(const char *path, char *out, size_t size) {
    const char *base=path, *p=path;
    for (; *p; ++p) if ((*p=='/' || *p=='\\') && p[1]) base=p+1;
    copy_text(out,size,base);
}
/* A little-endian reader for the param.sfo tables. */
static uint32_t read_le(const unsigned char *p, unsigned size) {
    uint32_t value=0;
    for (unsigned i=0;i<size;++i) value|=(uint32_t)p[i]<<(8*i);
    return value;
}
/* The UTF-8 string `key` of a param.sfo at `path`, or 0. A param.sfo is a few KiB; anything larger
 * than the buffer is not one, and every table offset is checked against what was read. */
static int sfo_string(const char *path, const char *key, char *out, size_t size) {
    enum { SFO_MAX = 64*1024 };
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    unsigned char *data=(unsigned char *)malloc(SFO_MAX);
    if (!data) { fclose(f); return 0; }
    size_t n=fread(data,1,SFO_MAX,f);
    fclose(f);
    int found=0;
    if (n>=20 && !memcmp(data,"\0PSF",4)) {
        const size_t keys=read_le(data+8,4), values=read_le(data+12,4);
        const size_t count=read_le(data+16,4);
        for (size_t i=0;i<count && !found && 20+(i+1)*16<=n;++i) {
            const unsigned char *entry=data+20+i*16;
            const size_t key_off=read_le(entry,2), value_off=read_le(entry+12,4);
            size_t len=read_le(entry+4,4);
            if (keys+key_off>=n || values+value_off>n || len>n-(values+value_off)) continue;
            const char *name=(const char *)(data+keys+key_off);
            if (!memchr(name,0,n-(keys+key_off)) || strcmp(name,key)) continue;
            if (len>=size) len=size-1;
            memcpy(out,data+values+value_off,len); out[len]=0;
            found=1;
        }
    }
    free(data);
    return found;
}
/* Whether `dir` is one add-on folder (it carries the metadata the system reads). */
static int addon_folder(const char *dir) {
    char path[1100];
    if (!join_path(path,sizeof(path),dir,"sce_sys/param.sfo")) return 0;
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}
/* The 16-byte entitlement key of an installed add-on, from its own license metadata; zeros when
 * the add-on has none (a license-only pack still lists and mounts). Returns 1 when a license
 * source supplied 16 bytes, 0 for the all-zero fallback. The bytes themselves are never logged. */
static int addon_key(const char *dir, char *key) {
    memset(key,0,16);
    static const struct { const char *name; long offset; } sources[]={
        {"sce_sys/license.info",0x30},  /* OrbisLicenseInfo entitlement key */
        {"sce_sys/license.dat",0x2e0},  /* RIF encrypted secret, entitlement key */
    };
    for (size_t i=0;i<sizeof(sources)/sizeof(*sources);++i) {
        char path[1100];
        if (!join_path(path,sizeof(path),dir,sources[i].name)) continue;
        FILE *f=fopen(path,"rb");
        if (!f) continue;
        int ok=fseek(f,sources[i].offset,SEEK_SET)==0 && fread(key,1,16,f)==16;
        fclose(f);
        if (ok) return 1;
        memset(key,0,16);
    }
    return 0;
}
static void addon_add(const char *dir) {
    char path[1100], label[17]="", value[80]="";
    if (!join_path(path,sizeof(path),dir,"sce_sys/param.sfo")) return;
    if (sfo_string(path,"CATEGORY",value,sizeof(value)) && strncmp(value,"ac",2)) {
        printf("Runtime: AppContent skipped %s (CATEGORY %s is not an add-on)\n",dir,value);
        runtime_dlc_diag_log("addon skipped reason=category:%s",value);
        return;
    }
    if (!sfo_string(path,"CONTENT_ID",value,sizeof(value))) value[0]=0;
    const char *last=strrchr(value,'-');               /* UP0700-CUSA18758_00-<label> */
    if (last && last[1]) copy_text(label,sizeof(label),last+1);
    else path_base(dir,label,sizeof(label));
    if (strlen(label)!=16) {
        printf("Runtime: AppContent skipped %s (no 16-character entitlement label; "
               "an add-on folder is addcont/<TITLE_ID>/<label>)\n",dir);
        runtime_dlc_diag_log("addon skipped reason=label_length:%zu",strlen(label));
        return;
    }
    for (uint32_t i=0;i<addon_count;++i) if (!memcmp(addons[i].label,label,16)) return;
    if (addon_count==ADDCONT_MAX) {
        printf("Runtime: AppContent ignoring %s (%u add-ons is the limit)\n",dir,(unsigned)ADDCONT_MAX);
        runtime_dlc_diag_log("addon skipped reason=limit");
        return;
    }
    Addon *a=&addons[addon_count++];
    memcpy(a->label,label,sizeof(a->label));
    copy_text(a->dir,sizeof(a->dir),dir);
    printf("Runtime: AppContent add-on %s (%s)\n",a->label,a->dir);
    runtime_dlc_diag_log("addon label=%s",a->label);
}
/* Walk one configured folder: an add-on folder itself, a title's folder of them, or the addcont
 * root that holds the title folders (one level down, so anything deeper is a mistake, not a
 * layout). */
static void scan_addon_dir(const char *dir, int depth) {
    if (!dir || !*dir) return;
    /* EXMBO_ADDCONT_DIR may be a \\?\ path with '/': opendir() needs the native form, which
     * the children already get from join_path(). */
    char normal[2048];
    if (strlen(dir)>=sizeof(normal)) return;
    snprintf(normal,sizeof(normal),"%s",dir);
    runtime_host_path(normal);
    dir=normal;
    char base[64];
    path_base(dir,base,sizeof(base));
    if (addon_folder(dir) || (depth==0 && strlen(base)==16)) { addon_add(dir); return; }
    DIR *d=opendir(dir);
    if (!d) { printf("Runtime: AppContent add-on folder not readable: %s\n",dir); return; }
    for (struct dirent *e; (e=readdir(d)) && addon_count<ADDCONT_MAX;) {
        if (e->d_name[0]=='.') continue;
        char child[2048];
        if (!join_path(child,sizeof(child),dir,e->d_name)) continue;
        if (addon_folder(child) || strlen(e->d_name)==16) { addon_add(child); continue; }
        if (!depth) { scan_addon_dir(child,depth+1); continue; }
        printf("Runtime: AppContent skipped %s in %s (not an add-on folder)\n",e->d_name,dir);
    }
    closedir(d);
}
static void scan_addons_locked(void) {
    if (addons_scanned) return;
    const char *list=getenv("EXMBO_ADDCONT_DIR");
    if (!list || !*list) { runtime_dlc_diag_log("scan addons=0"); addons_scanned=1; return; }
    char dir[1024];
    for (const char *p=list; *p;) {
        const char *end=strchr(p,ADDCONT_SEPARATOR);
        size_t n=end ? (size_t)(end-p) : strlen(p);
        if (n && n<sizeof(dir)) { memcpy(dir,p,n); dir[n]=0; scan_addon_dir(dir,0); }
        if (!end) break;
        p=end+1;
    }
    runtime_dlc_diag_log("scan addons=%u",(unsigned)addon_count);
    addons_scanned=1;
}
static void scan_addons(void) {
    pthread_mutex_lock(&addons_lock);
    scan_addons_locked();
    pthread_mutex_unlock(&addons_lock);
}
/* Whether the configured add-on scan lists this 16-character entitlement label as installed.
 * The caller has validated the guest string; the bytes are copied once into a local key so the
 * comparison only reads host memory. Thread-safe and callable from a guest thread. */
int runtime_content_addon_installed(const char *label) {
    if (!label) return 0;
    char key[17];
    memcpy(key,label,16); key[16]=0;
    int found=0;
    pthread_mutex_lock(&addons_lock);
    scan_addons_locked();
    for (uint32_t i=0;i<addon_count;++i)
        if (!memcmp(addons[i].label,key,16)) { found=1; break; }
    pthread_mutex_unlock(&addons_lock);
    return found;
}
static ABI int32_t addon_list(uint32_t service,void *list,uint32_t capacity,uint32_t *hits) {
    require_initialized();
    if (service>7) return PARAMETER;   /* the system library's service label range */
    if ((!capacity || !list) && !hits) return PARAMETER;
    scan_addons();
    uint32_t n=0;
    if (list) for (; n<capacity && n<addon_count; ++n) {
        AddcontInfo *info=(AddcontInfo *)list+n;
        memset(info,0,sizeof(*info));
        memcpy(info->label,addons[n].label,17);
        info->status=ADDCONT_INSTALLED;
    }
    if (hits) *hits=list ? n : addon_count;
    const uint32_t reported=hits ? *hits : n;
    printf("Runtime: AppContent list service=%u -> %u of %u installed\n",
           service,(unsigned)reported,(unsigned)addon_count);
    runtime_dlc_diag_log("list service=%u requested=%u hits=%u addons=%u",
                         (unsigned)service,(unsigned)capacity,(unsigned)reported,(unsigned)addon_count);
    if (list) for (uint32_t i=0;i<n;++i)
        runtime_dlc_diag_log("list entry=%u label=%s status=%u",
                             (unsigned)i,addons[i].label,(unsigned)ADDCONT_INSTALLED);
    ++lists; return 0;
}
static ABI int32_t addon_mount(uint32_t service,const void *label,char *mount_point) {
    require_initialized();
    if (service>7 || !label || !mount_point) return PARAMETER;
    runtime_dlc_diag_log("mount service=%u label=%.16s",(unsigned)service,(const char *)label);
    scan_addons();
    for (uint32_t i=0;i<addon_count;++i) {
        if (memcmp(label,addons[i].label,16)) continue;
        /* "/addcont<N>", as the system names the mount point (bounded: ADDCONT_MAX is 64). */
        char point[16]; char digits[4]; unsigned len=0, value=i;
        do { digits[len++]=(char)('0'+value%10); value/=10; } while (value && len<sizeof(digits));
        memcpy(point,"/addcont",8);
        for (unsigned k=0;k<len;++k) point[8+k]=digits[len-1-k];
        point[8+len]=0;
        if (runtime_file_mount(point,addons[i].dir)) {
            printf("Runtime: AppContent mount %s busy\n",point);
            return BUSY;
        }
        memset(mount_point,0,16);
        memcpy(mount_point,point,len+9);
        printf("Runtime: AppContent mounted %s at %s\n",addons[i].label,point);
        return 0;
    }
    printf("Runtime: AppContent mount: no add-on with that entitlement label\n");
    return NOT_FOUND;
}
static ABI int32_t addon_unmount(const char *mount_point) {
    if (!mount_point) return PARAMETER;
    runtime_file_unmount(mount_point);
    return 0;
}
/* The entitlement key of an installed add-on (OrbisAppContentGetEntitlementKey: service label,
 * label, then the 16-byte key). An add-on the list reports is not refused here. */
static ABI int32_t addon_entitlement_key(uint32_t service,const void *label,void *key) {
    require_initialized();
    if (service>7 || !label || !key) return PARAMETER;
    scan_addons();
    for (uint32_t i=0;i<addon_count;++i) {
        if (memcmp(label,addons[i].label,16)) continue;
        const int found=addon_key(addons[i].dir,(char *)key);
        runtime_dlc_diag_log("key label=%s service=%u found=%d result=0",
                             addons[i].label,(unsigned)service,found);
        printf("Runtime: AppContent entitlement key for %s\n",addons[i].label);
        return 0;
    }
    runtime_dlc_diag_log("key label=%.16s service=%u found=0 result=0x%08x",
                         (const char *)label,(unsigned)service,(unsigned)NO_ENTITLEMENT);
    return NO_ENTITLEMENT;
}
/* Add-ons the game can list once AppContent is initialized (for the system's entitlement event). */
unsigned runtime_content_addons_ready(void) {
    if (!initialized) return 0;
    scan_addons();
    return addon_count;
}
uintptr_t runtime_content_resolve(const char *name) {
    if (!strcmp(name,"g8cM39EUZ6o#libSceSysmodule")) return (uintptr_t)module_load;
    if (!strcmp(name,"hHrGoGoNf+s#libSceSysmodule")) return (uintptr_t)module_load_internal_arg;
    if (!strcmp(name,"fMP5NHUOaMk#libSceSysmodule")) return (uintptr_t)module_loaded;
    if (!strcmp(name,"eR2bZFAAU0Q#libSceSysmodule")) return (uintptr_t)module_unload;
    if (!strcmp(name,"R9lA82OraNs#libSceAppContent")) return (uintptr_t)content_init;
    if (!strcmp(name,"99b82IKXpH4#libSceAppContent")) return (uintptr_t)param_int;
    if (!strcmp(name,"xnd8BJzAxmk#libSceAppContent")) return (uintptr_t)addon_list;
    if (!strcmp(name,"VANhIWcqYak#libSceAppContent")) return (uintptr_t)addon_mount;
    if (!strcmp(name,"3rHWaV-1KC4#libSceAppContent")) return (uintptr_t)addon_unmount;
    if (!strcmp(name,"XTWR0UXvcgs#libSceAppContent")) return (uintptr_t)addon_entitlement_key;
    return 0;
}
void runtime_content_report(void) {
    printf("Runtime: AppContent references=%u, initialized=%u, parameter queries=%u, "
           "list queries=%u, add-ons=%u\n",refs,initialized,queries,lists,addon_count);
}
