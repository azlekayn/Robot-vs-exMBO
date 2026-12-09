#include "runtime.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int32_t (ABI *Module)(uint16_t);
typedef int32_t (ABI *Init)(const void *,void *);
typedef int32_t (ABI *Param)(uint32_t,int32_t *);
typedef int32_t (ABI *List)(uint32_t,void *,uint32_t,uint32_t *);
typedef int32_t (ABI *Mount)(uint32_t,const void *,char *);
typedef int32_t (ABI *Unmount)(const char *);
typedef int32_t (ABI *Key)(uint32_t,const void *,void *);
#define GET(t,n) ((t)runtime_content_resolve(n))
static Module load;
static Module unload;
static Init init;
static Param param;
static List list;
static Mount mount;
static Unmount unmount;
static Key key;
/* The runtime's file mounts (runtime_file.c) are the only host calls the add-on path makes. */
static char mounted_guest[32], mounted_host[1024];
int runtime_file_mount(const char *guest, const char *host) {
    snprintf(mounted_guest,sizeof(mounted_guest),"%s",guest);
    snprintf(mounted_host,sizeof(mounted_host),"%s",host);
    return 0;
}
void runtime_file_unmount(const char *guest) { (void)guest; mounted_guest[0]=0; mounted_host[0]=0; }

/* A param.sfo (the PS4 settings format) with string entries, written by the test: no game data. */
static size_t put_sfo(unsigned char *out, const char *const *keys, const char *const *values, int n) {
    unsigned char key_table[512], data_table[512];
    size_t key_len=0, data_len=0, offsets[8][2];
    for (int i=0;i<n;++i) {
        offsets[i][0]=key_len; offsets[i][1]=data_len;
        size_t k=strlen(keys[i])+1, v=strlen(values[i])+1;
        memcpy(key_table+key_len,keys[i],k); key_len+=k;
        memcpy(data_table+data_len,values[i],v); data_len+=v;
    }
    size_t key_off=20+16*(size_t)n, data_off=(key_off+key_len+3)&~(size_t)3;
    memset(out,0,data_off+data_len);
    memcpy(out,"\0PSF",4);
    out[4]=1; out[5]=1;                                  /* version 1.1 */
    for (int i=0;i<4;++i) out[8+i]=(unsigned char)(key_off>>(8*i));
    for (int i=0;i<4;++i) out[12+i]=(unsigned char)(data_off>>(8*i));
    for (int i=0;i<4;++i) out[16+i]=(unsigned char)((unsigned)n>>(8*i));
    for (int i=0;i<n;++i) {
        unsigned char *e=out+20+16*(size_t)i;
        e[0]=(unsigned char)offsets[i][0]; e[1]=(unsigned char)(offsets[i][0]>>8);
        e[2]=4; e[3]=2;                                  /* fmt 0x0204: UTF-8 string */
        size_t v=strlen(values[i])+1;
        for (int b=0;b<4;++b) e[4+b]=(unsigned char)(v>>(8*b));
        for (int b=0;b<4;++b) e[8+b]=(unsigned char)(v>>(8*b));
        for (int b=0;b<4;++b) e[12+b]=(unsigned char)(offsets[i][1]>>(8*b));
    }
    memcpy(out+key_off,key_table,key_len);
    memcpy(out+data_off,data_table,data_len);
    return data_off+data_len;
}
static void path_join(char *out, size_t size, const char *dir, const char *name) {
    size_t a=strlen(dir), b=strlen(name);
    if (a+b+2>size) { fputs("test path too long\n",stderr); abort(); }
    memcpy(out,dir,a); out[a]='/'; memcpy(out+a+1,name,b+1);
}
static void write_file(const char *path, const void *data, size_t size) {
    FILE *f=fopen(path,"wb");
    assert(f);
    if (size) assert(fwrite(data,1,size,f)==size);
    assert(fclose(f)==0);
}
/* An add-on folder: `content_id` writes its param.sfo (CATEGORY ac); NULL leaves a bare folder
 * whose 16-character name is its label. */
static void write_addon(const char *dir, const char *content_id) {
    char path[2048];
    assert(mkdir(dir,0755)==0);
    if (!content_id) return;
    path_join(path,sizeof(path),dir,"sce_sys"); assert(mkdir(path,0755)==0);
    const char *keys[]={"CATEGORY","CONTENT_ID"}, *values[]={"ac",content_id};
    unsigned char sfo[1024];
    size_t size=put_sfo(sfo,keys,values,2);
    path_join(path,sizeof(path),dir,"sce_sys/param.sfo");
    write_file(path,sfo,size);
}
static void remove_addon(const char *dir, int with_sfo) {
    char path[2048];
    if (with_sfo) {
        path_join(path,sizeof(path),dir,"sce_sys/param.sfo"); assert(remove(path)==0);
        path_join(path,sizeof(path),dir,"sce_sys"); assert(rmdir(path)==0);
    }
    assert(rmdir(dir)==0);
}
static int entry_has(const unsigned char *entries, uint32_t count, const char *label) {
    for (uint32_t i=0;i<count;++i) if (!memcmp(entries+i*24,label,16)) return 1;
    return 0;
}
/* Installed add-ons: listed with the status and the label the system reports, listed for every
 * service label, mountable, and with an entitlement key (zeros without license metadata). */
static void addons_case(void) {
    char root[1024], path[2048], own[2048], other[2048];
    char named[2048], renamed[2048], pal[2048], junk[2048];
    const char *tmp=getenv("TMPDIR");
    snprintf(root,sizeof(root),"%s%s",tmp && *tmp ? tmp : ".","/exmbo-addons-XXXXXX");
    assert(mkdtemp(root) && strlen(root)<512);
    path_join(path,sizeof(path),root,"addcont"); assert(mkdir(path,0755)==0);
    path_join(own,sizeof(own),path,"CUSA18758"); assert(mkdir(own,0755)==0);
    path_join(other,sizeof(other),path,"CUSA18683"); assert(mkdir(other,0755)==0);
    path_join(named,sizeof(named),own,"ABCDEFGHIJKLMNOP");
    path_join(renamed,sizeof(renamed),own,"renamed-by-hand");
    path_join(pal,sizeof(pal),other,"QPONMLKJIHGFEDCB");
    path_join(junk,sizeof(junk),own,"not-an-addon");
    write_addon(named,NULL);
    write_addon(renamed,"UP0700-CUSA18758_00-ZYXWVUTSRQPONMLK");
    write_addon(pal,NULL);
    assert(mkdir(junk,0755)==0);

    assert(setenv("EXMBO_ADDCONT_DIR",path,1)==0);
    unsigned char initial[32]={0}, boot[40];
    assert(init(initial,boot)==0);

    struct { uint32_t hits, canary; } h={99,0xabcdef};
    assert(list(0,NULL,0,&h.hits)==0 && h.hits==3 && h.canary==0xabcdef);
    /* A service label the game links (another region's title id) must not answer empty. */
    assert(list(1,NULL,0,&h.hits)==0 && h.hits==3);
    assert((uint32_t)list(8,NULL,0,&h.hits)==0x80d90002 && h.hits==3);
    struct { unsigned char entries[72]; uint32_t canary; } e;
    memset(e.entries,0xaa,sizeof(e.entries));
    e.canary=0xa5a5a5a5;
    assert(list(0,e.entries,3,&h.hits)==0 && h.hits==3 && e.canary==0xa5a5a5a5);
    for (uint32_t i=0;i<3;++i) {
        const unsigned char *info=e.entries+i*24;
        assert(entry_has(e.entries,3,"ABCDEFGHIJKLMNOP"));
        assert(entry_has(e.entries,3,"ZYXWVUTSRQPONMLK"));
        assert(entry_has(e.entries,3,"QPONMLKJIHGFEDCB"));
        uint32_t status; memcpy(&status,info+20,4);
        assert(status==4);                              /* Installed */
        for (unsigned b=16;b<20;++b) assert(info[b]==0); /* label padding */
    }
    /* Only the requested capacity is written, and the label is NUL-terminated. */
    memset(e.entries,0xaa,sizeof(e.entries));
    assert(list(0,e.entries,2,&h.hits)==0 && h.hits==2);
    for (uint32_t i=0;i<2;++i) assert(e.entries[i*24+16]==0);
    assert(e.canary==0xa5a5a5a5);

    char label[20]={0}, unknown[20]={0}, keybuf[16];
    memcpy(label,"ZYXWVUTSRQPONMLK",16);
    memcpy(unknown,"AAAAAAAAAAAAAAAA",16);
    memset(keybuf,0xcc,sizeof(keybuf));
    assert((uint32_t)key(0,unknown,keybuf)==0x80d90007 && keybuf[0]==(char)0xcc);
    assert(key(0,label,keybuf)==0);
    for (unsigned i=0;i<sizeof(keybuf);++i) assert(keybuf[i]==0);  /* no license metadata */
    assert((uint32_t)key(8,label,keybuf)==0x80d90002);
    assert((uint32_t)key(0,NULL,keybuf)==0x80d90002);

    struct { char data[16]; uint32_t canary; } m={{0},0x1234};
    memset(m.data,0x11,sizeof(m.data));
    assert(mount(0,label,m.data)==0 && m.canary==0x1234);
    assert(!strncmp(m.data,"/addcont",8));
    assert(!strcmp(mounted_guest,m.data));
    {   size_t n=strlen(mounted_host), m=strlen("/renamed-by-hand");
        assert(n>m && !strcmp(mounted_host+n-m,"/renamed-by-hand")); }
    assert((uint32_t)mount(0,unknown,m.data)==0x80d90005);
    assert(unmount(m.data)==0);

    remove_addon(named,0);
    remove_addon(renamed,1);
    remove_addon(pal,0);
    assert(rmdir(junk)==0);
    assert(rmdir(own)==0);
    assert(rmdir(other)==0);
    assert(rmdir(path)==0);
    assert(rmdir(root)==0);
    printf("PASS: add-ons listed, labelled, mounted and keyed\n");
}
int main(int argc,char **argv) {
    Module loaded=GET(Module,"fMP5NHUOaMk#libSceSysmodule");
    load=GET(Module,"g8cM39EUZ6o#libSceSysmodule");
    unload=GET(Module,"eR2bZFAAU0Q#libSceSysmodule");
    init=GET(Init,"R9lA82OraNs#libSceAppContent");
    param=GET(Param,"99b82IKXpH4#libSceAppContent");
    list=GET(List,"xnd8BJzAxmk#libSceAppContent");
    mount=GET(Mount,"VANhIWcqYak#libSceAppContent");
    unmount=GET(Unmount,"3rHWaV-1KC4#libSceAppContent");
    key=GET(Key,"XTWR0UXvcgs#libSceAppContent");
    assert(load && loaded && unload && init && param && list && mount && unmount && key);
    assert(!runtime_content_resolve("g8cM39EUZ6o#libkernel"));
    if (argc>1 && !strcmp(argv[1],"--missing")) { load(0xb4); return 99; }
    const uint32_t profile[]={1,13,0x80000000,0,7};
    runtime_content_configure(profile);
    if (argc>1 && !strcmp(argv[1],"--unknown")) {
        /* Other system modules are host-provided: reference counted, independent. */
        assert((uint32_t)loaded(0xb5)==0x805a1001);
        assert(load(0xb5)==0 && loaded(0xb5)==0 && (uint32_t)loaded(0xb4)==0x805a1001);
        assert(unload(0xb5)==0 && (uint32_t)loaded(0xb5)==0x805a1001);
        puts("PASS: independent module references"); return 0;
    }
    if (argc>1 && !strcmp(argv[1],"--addons")) {
        assert(load(0xb4)==0);
        addons_case();
        return 0;
    }
    assert((uint32_t)loaded(0)==0x805a1000);
    assert((uint32_t)loaded(0xb4)==0x805a1001);
    assert((uint32_t)unload(0xb4)==0x805a1001);
    assert(load(0xb4)==0 && load(0xb4)==0 && loaded(0xb4)==0);
    unsigned char initial[32]={0};
    struct { unsigned char boot[40]; uint32_t canary; } b;
    memset(&b,0xa5,sizeof(b));
    assert((uint32_t)init(NULL,b.boot)==0x80d90002);
    initial[31]=1; assert((uint32_t)init(initial,b.boot)==0x80d90002); initial[31]=0;
    assert(b.boot[0]==0xa5 && init(initial,b.boot)==0);
    for (unsigned i=0;i<40;++i) assert(b.boot[i]==0);
    assert(b.canary==0xa5a5a5a5);
    b.boot[0]=0xcc; assert((uint32_t)init(initial,b.boot)==0x80d90003 && b.boot[0]==0xcc);
    struct { int32_t value; uint32_t canary; } result={-1,0x1234};
    for (unsigned i=0;i<5;++i) {
        assert(param(i,&result.value)==0 && (uint32_t)result.value==profile[i]);
        assert(result.canary==0x1234);
    }
    result.value=77;
    assert((uint32_t)param(5,&result.value)==0x80d90002 && result.value==77);
    assert((uint32_t)param(0,NULL)==0x80d90002);
    unsigned char entries[48]; memset(entries,0xaa,sizeof(entries));
    struct { uint32_t hits,canary; } h={99,0xabcdef};
    assert(list(0,NULL,0,&h.hits)==0 && h.hits==0 && h.canary==0xabcdef);
    assert(list(0,entries,2,&h.hits)==0 && h.hits==0);
    for (unsigned i=0;i<sizeof(entries);++i) assert(entries[i]==0xaa);
    assert((uint32_t)list(0,NULL,0,NULL)==0x80d90002);
    assert(unload(0xb4)==0 && loaded(0xb4)==0);
    assert((uint32_t)init(initial,b.boot)==0x80d90003);
    assert(unload(0xb4)==0 && (uint32_t)loaded(0xb4)==0x805a1001);
    assert(load(0xb4)==0 && init(initial,b.boot)==0 && unload(0xb4)==0);
    puts("PASS: AppContent lifecycle, profile and output boundaries");
    return 0;
}
