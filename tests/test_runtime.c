#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_host_api.h"
/* The probe owns the guest image; these tests load none. */
unsigned char *runtime_image_base(void) { return NULL; }
#include <stdlib.h>

/* The settings menu of the GPU library restarts through probe.c, which tests do not link. */
void runtime_restart(void) { abort(); }
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

typedef int (ABI *Register)(GuestCallback);
typedef int (ABI *RegisterCxa)(void (ABI *)(void *), void *, void *);
typedef int (ABI *Acquire)(uint64_t *);
typedef void (ABI *Guard)(uint64_t *);
typedef int32_t (ABI *AttrInit)(void **);
typedef int32_t (ABI *AttrType)(void **, int);
typedef int32_t (ABI *MutexInit)(void **, void **, const char *);
typedef int32_t (ABI *HandleOp)(void **);
typedef int32_t (ABI *Allocate)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *);
typedef int32_t (ABI *Map)(void **, uint64_t, int, int, int64_t, uint64_t);
typedef int32_t (ABI *Unmap)(void *, uint64_t);
typedef int32_t (ABI *Release)(uint64_t, uint64_t);
#define GET(type, name) ((type)runtime_resolve(name, 0))
typedef void *(ABI *TlsAddress)(const uint64_t *);
typedef void *(ABI *ThreadSelf)(void);
typedef int32_t (ABI *ThreadGetAttr)(void *,void **);
typedef int32_t (ABI *ThreadAffinity)(void **,uint64_t *);
static void *main_identity;
static void *tls_worker(void *unused) {
    (void)unused;
    const uint64_t index[]={2,0};
    unsigned char *p=GET(TlsAddress,"vNe1w4diLCs#libkernel")(index);
    assert(p[0]==42 && p[1]==17 && p[31]==0);
    p[0]=99;
    assert(GET(ThreadSelf,"aI+OeCz8xrQ#libkernel")()!=main_identity);
    return NULL;
}
static void libc_support(void) {
    static const unsigned char initial[]={42,17};
    runtime_set_libc_tls(initial,sizeof(initial),32);
    const uint64_t index[]={2,0}, last[]={2,31};
    TlsAddress tls=GET(TlsAddress,"vNe1w4diLCs#libkernel");
    unsigned char *p=tls(index);
    assert(p[0]==42 && p[1]==17 && p[2]==0 && p[31]==0);
    assert(tls(last)==p+31 && tls(index)==p);
    p[0]=23;
    main_identity=GET(ThreadSelf,"aI+OeCz8xrQ#libkernel")();
    pthread_t worker;
    assert(pthread_create(&worker,NULL,tls_worker,NULL)==0);
    assert(pthread_join(worker,NULL)==0);
    assert(p[0]==23 && initial[0]==42);
    void *attr=NULL;
    AttrInit init=GET(AttrInit,"nsYoNRywwNg#libkernel");
    ThreadGetAttr get=GET(ThreadGetAttr,"x1X76arYMxU#libkernel");
    ThreadAffinity affinity=GET(ThreadAffinity,"8+s5BzZjxSg#libkernel");
    HandleOp destroy=GET(HandleOp,"62KCwEMmzcM#libkernel");
    uint64_t mask=0;
    assert((uint32_t)init(NULL)==0x80020016);
    assert(init(&attr)==0 && get(main_identity,&attr)==0);
    assert(affinity(&attr,&mask)==0 && mask==0x7f);
    assert((uint32_t)get(&mask,&attr)==0x80020003);
    assert((uint32_t)affinity(&attr,NULL)==0x80020016);
    assert(destroy(&attr)==0 && !attr);
    assert((uint32_t)affinity(&attr,&mask)==0x80020016);
    uint64_t param[8]={64};
    runtime_set_procparam(param);
    assert(GET(ThreadSelf,"959qrazPIrg#libkernel")()==param);
    typedef void (ABI *SetHeap)(void **);
    void *heap[10]={0};
    GET(SetHeap,"p5EcQeEeJAE#libkernel")(heap);
    assert(runtime_application_heap_api()==heap);
    GET(SetHeap,"p5EcQeEeJAE#libkernel")(NULL);
    assert(runtime_application_heap_api()==NULL);
    runtime_set_procparam(NULL);
}
static int order[512], count;
static Register register_plain;
static ABI void first(void) { order[count++]=1; }
static ABI void second(void) { order[count++]=2; }
static ABI void with_arg(void *p) { order[count++]=(int)(uintptr_t)p; }
static ABI void add_handler(void) { order[count++]=4; assert(register_plain(first)==0); }

static void exit_handlers(void) {
    register_plain=GET(Register,"8G2LB+A3rzg#libc");
    RegisterCxa cxa=GET(RegisterCxa,"tsvEmnenz48#libc");
    assert(register_plain && cxa);
    assert(register_plain(first)==0);
    assert(cxa(with_arg,(void *)3,(void *)11)==0);
    assert(register_plain(second)==0);
    runtime_finalize((void *)11);
    assert(count==1 && order[0]==3);
    runtime_finalize((void *)11); assert(count==1);
    runtime_finalize(NULL);
    assert(count==3 && order[1]==2 && order[2]==1);
    runtime_finalize(NULL); assert(count==3);
    assert(register_plain(add_handler)==0);
    runtime_finalize(NULL);
    assert(count==5 && order[3]==4 && order[4]==1);
    /* Exercise reallocating the registry and strict LIFO ordering. */
    count=0;
    for (uintptr_t i=0; i<200; ++i) assert(cxa(with_arg,(void *)i,(void *)12)==0);
    runtime_finalize((void *)12);
    assert(count==200);
    for (int i=0; i<200; ++i) assert(order[i]==199-i);
}
static void guards(void) {
    uint64_t state=0;
    Acquire acquire=GET(Acquire,"3GPpjQdAMTw#libc");
    Guard release=GET(Guard,"9rAeANT2tyE#libc"), abort_guard=GET(Guard,"2emaaluWzUw#libc");
    assert(acquire(&state)==1 && state==(UINT64_C(1)<<32));
    abort_guard(&state); assert(state==0);
    assert(acquire(&state)==1);
    release(&state); assert(state==1);
    assert(acquire(&state)==0);
}
static void mutexes(void) {
    AttrInit attr_init=GET(AttrInit,"F8bUHwAG284#libkernel");
    AttrType type=GET(AttrType,"iMp8QpE+XO4#libkernel");
    HandleOp attr_destroy=GET(HandleOp,"smWEktiyyG0#libkernel");
    MutexInit init=GET(MutexInit,"cmo1RIYva9o#libkernel");
    HandleOp lock=GET(HandleOp,"9UK1vLZQft4#libkernel"), unlock=GET(HandleOp,"tn3VlD0hG60#libkernel");
    HandleOp trylock=GET(HandleOp,"upoVrzMHFeE#libkernel"), destroy=GET(HandleOp,"2Of0f+3mhhE#libkernel");
    void *attr=NULL, *mutex=NULL;
    assert((uint32_t)attr_init(NULL)==0x80020016);
    assert(attr_init(&attr)==0);
    assert((uint32_t)type(&attr,99)==0x80020016);
    assert(type(&attr,2)==0 && init(&mutex,&attr,"recursive-test")==0);
    assert(attr_destroy(&attr)==0 && attr==NULL);
    /* The game's libc sets its private flag at +0x20 of each new mutex; the
     * host lock must keep working and must not touch that word. */
    uint32_t *guest_flags=(uint32_t *)((unsigned char *)mutex+0x20);
    assert(*guest_flags==2);
    *guest_flags|=0x100;
    assert(lock(&mutex)==0 && trylock(&mutex)==0);
    assert((uint32_t)destroy(&mutex)==0x80020010);
    assert(*guest_flags==0x102);
    assert(unlock(&mutex)==0 && unlock(&mutex)==0 && destroy(&mutex)==0);
    assert((uint32_t)lock(&mutex)==0x80020016);
    mutex=NULL;
    assert(lock(&mutex)==0); /* static initialization */
    assert((uint32_t)lock(&mutex)==0x8002000b);
    assert((uint32_t)trylock(&mutex)==0x80020010);
    assert(unlock(&mutex)==0 && destroy(&mutex)==0);
}
static void posix_mutexes(void) {
    AttrInit init=GET(AttrInit,"dQHWEsJtoE4#libkernel");
    AttrType type=GET(AttrType,"mDmgMOGVUqg#libkernel");
    HandleOp destroy_attr=GET(HandleOp,"HF7lK46xzjY#libkernel");
    typedef int32_t (ABI *PosixInit)(void **,void **);
    PosixInit mutex_init=GET(PosixInit,"ttHNfU+qDBU#libkernel");
    HandleOp lock=GET(HandleOp,"7H0iTOciTLo#libkernel");
    HandleOp unlock=GET(HandleOp,"2Z+PpY6CaJg#libkernel");
    HandleOp trylock=GET(HandleOp,"K-jXhbt2gn4#libkernel");
    HandleOp destroy=GET(HandleOp,"ltCfaGr2JGE#libkernel");
    void *a=NULL,*m=NULL;
    assert(init(NULL)==22 && init(&a)==0);
    assert(type(&a,99)==22 && type(&a,2)==0);
    assert(mutex_init(&m,&a)==0 && destroy_attr(&a)==0);
    assert(lock(&m)==0 && trylock(&m)==0 && destroy(&m)==16);
    assert(unlock(&m)==0 && unlock(&m)==0 && destroy(&m)==0);
    m=NULL;
    assert(lock(&m)==0 && lock(&m)==11 && trylock(&m)==16);
    assert(unlock(&m)==0 && destroy(&m)==0);
    assert(!runtime_resolve("dQHWEsJtoE4#libc",0));
}
static void wall_time(void) {
    typedef int (ABI *GetTime)(int64_t *,int32_t *);
    GetTime get=GET(GetTime,"n88vx3C5nW8#libkernel");
    struct { int64_t value[2]; uint64_t canary; } t={{0,0},0xabcdef};
    struct { int32_t value[2]; uint32_t canary; } z={{0,0},0x123456};
    time_t before=time(NULL);
    assert(get(t.value,z.value)==0);
    time_t after=time(NULL);
    assert(t.value[0]>=before && t.value[0]<=after);
    assert(t.value[1]>=0 && t.value[1]<1000000);
    assert(t.canary==0xabcdef && z.canary==0x123456);
    assert(get(NULL,NULL)==0 && get(NULL,z.value)==0);
    assert(!runtime_resolve("n88vx3C5nW8#libc",0));
}
static void direct_memory(void) {
    Allocate alloc=GET(Allocate,"rTXw65xmLIA#libkernel");
    Map map=GET(Map,"L-Q3LEjIbgA#libkernel");
    Unmap unmap=GET(Unmap,"cQke9UuBQOk#libkernel");
    Release release=GET(Release,"MBuItvba6z8#libkernel");
    int64_t a=-1,b=-1,c=-1;
    const uint64_t pool=536870912, length=16384;
    assert((uint32_t)alloc(0,pool,1,0,0,&a)==0x80020016 && a==-1);
    assert((uint32_t)alloc(0,8192,length,0,0,&a)==0x80020023);
    assert(alloc(0,pool,length,2097152,0,&a)==0 && a==0);
    assert(alloc(0,pool,length,2097152,0,&b)==0 && b==2097152);
    assert(alloc(0,pool,length,16384,0,&c)==0 && c==16384);
    void *x=NULL,*y=NULL,*invalid=NULL;
    assert((uint32_t)map(&invalid,length*2,3,0,b,0)==0x80020016);
    assert(map(&x,length,3,0,a,2097152)==0 && !((uintptr_t)x%2097152));
    assert(map(&y,length,3,0,a,0)==0);
    assert(*(uint64_t *)x==0);
    *(uint64_t *)x=UINT64_C(0xabcdef0123456789);
    assert(*(uint64_t *)y==UINT64_C(0xabcdef0123456789)); /* real shared backing */
    assert((uint32_t)unmap((char *)x+4096,length)==0x80020016); /* unaligned */
    assert(unmap(x,length)==0 && unmap(y,length)==0);
    /* Used: [0,32K) and [2M,2M+16K). Largest free range below 4M: [2M+16K,4M). */
    int32_t (ABI *available)(int64_t,int64_t,uint64_t,int64_t *,uint64_t *)=
        (int32_t (ABI *)(int64_t,int64_t,uint64_t,int64_t *,uint64_t *))runtime_resolve("C0f7TJcbfac#libkernel",0);
    int64_t free_start=-1; uint64_t free_size=0;
    assert(available(0,4194304,16384,&free_start,&free_size)==0);
    assert(free_start==2097152+16384 && free_size==2097152-16384);
    assert(release(a,length)==0 && release(b,length)==0 && release(c,length)==0);
    assert(alloc(0,pool,length,0,0,&a)==0 && a==0);
    x=NULL; assert(map(&x,length,3,0,a,0)==0);
    assert(*(uint64_t *)x==0); /* released allocation does not leak previous data */
    assert(release(a,length)==0); /* release also unmaps owned mapping */
}
/* GitHub #60: one unmap over more regions than the old 64-entry GPU notice queue held. */
void runtime_memory_set_gpu_hooks(void (*)(uintptr_t,uint64_t), void (*)(uintptr_t,uint64_t), void (*)(uintptr_t,uint64_t));
static uint64_t unmapped_bytes;
static void count_map(uintptr_t a, uint64_t n) { (void)a; (void)n; }
static void count_unmap(uintptr_t a, uint64_t n) { (void)a; unmapped_bytes+=n; }
static void many_regions_unmapped_at_once(void) {
    Allocate alloc=GET(Allocate,"rTXw65xmLIA#libkernel");
    Map map=GET(Map,"L-Q3LEjIbgA#libkernel");
    Unmap unmap=GET(Unmap,"cQke9UuBQOk#libkernel");
    Release release=GET(Release,"MBuItvba6z8#libkernel");
    const uint64_t piece=16384, pieces=100, pool=536870912;
    int64_t phys=-1;
    assert(alloc(0,pool,piece*pieces,0,0,&phys)==0);
    runtime_memory_set_gpu_hooks(count_map,count_unmap,count_map);
    void *base=NULL;
    assert(map(&base,piece,3,0,phys,0)==0);
    for (uint64_t i=1;i<pieces;++i) {
        void *at=(char *)base+i*piece;
        /* Alternate protections so neighbours stay separate regions. */
        assert(map(&at,piece,(i&1) ? 1 : 3,0x10,phys+(int64_t)(i*piece),0)==0 && at==(char *)base+i*piece);
    }
    assert(unmap(base,piece*pieces)==0);
    assert(unmapped_bytes>=piece*pieces);
    runtime_memory_set_gpu_hooks(NULL,NULL,NULL);
    assert(release((uint64_t)phys,piece*pieces)==0);
}
static void memory_primitives(void) {
    typedef void *(ABI *Set)(void *,int,size_t);
    typedef void *(ABI *Copy)(void *,const void *,size_t);
    typedef int (ABI *Compare)(const void *,const void *,size_t);
    char a[16],b[16];
    assert(GET(Set,"8zTFvBIAIN8#libc")(a,0x5a,sizeof(a))==a);
    assert(GET(Copy,"Q3VBxCXhUHs#libc")(b,a,sizeof(a))==b);
    assert(GET(Compare,"DfivPArhucg#libc")(a,b,sizeof(a))==0);
    memcpy(a,"abcdef",7);
    GET(Copy,"+P6FRGH4LfA#libc")(a+1,a,6);
    assert(memcmp(a,"aabcdef",7)==0);
    typedef size_t (ABI *Length)(const char *);
    Length length=GET(Length,"j4ViWNHEgww#libc");
    assert(length("")==0 && length("abc\0def")==3 && length("\xff\x80")==2);
}

static HandleOp rw_read, rw_write, rw_tryread, rw_trywrite, rw_unlock, rw_destroy;
typedef struct { int64_t seconds, nanoseconds; } TestTime;
typedef int32_t (ABI *TimedLock)(void **, const TestTime *);
static void rw_setup(void) {
    rw_read=GET(HandleOp,"Ox9i0c7L5w0#libkernel"); rw_write=GET(HandleOp,"mqdNorrB+gI#libkernel");
    rw_tryread=GET(HandleOp,"XD3mDeybCnk#libkernel"); rw_trywrite=GET(HandleOp,"bIHoZCTomsI#libkernel");
    rw_unlock=GET(HandleOp,"+L98PIbGttk#libkernel"); rw_destroy=GET(HandleOp,"BB+kb08Tl9A#libkernel");
    assert(rw_read && rw_write && rw_tryread && rw_trywrite && rw_unlock && rw_destroy);
}
static void rw_lifecycle(void) {
    rw_setup();
    MutexInit init=GET(MutexInit,"6ULAa0fq4jA#libkernel");
    void *lock;
    assert((uint32_t)init(NULL,NULL,NULL)==0x80020016);
    assert(init(&lock,NULL,"rw-test")==0);
    assert(rw_read(&lock)==0 && rw_read(&lock)==0);
    assert((uint32_t)rw_trywrite(&lock)==0x80020010);
    assert((uint32_t)rw_write(&lock)==0x8002000b);
    assert((uint32_t)rw_destroy(&lock)==0x80020010);
    assert(rw_unlock(&lock)==0 && rw_unlock(&lock)==0);
    assert((uint32_t)rw_unlock(&lock)==0x80020001);
    assert(rw_write(&lock)==0);
    assert((uint32_t)rw_tryread(&lock)==0x80020010);
    assert((uint32_t)rw_read(&lock)==0x8002000b);
    assert(rw_unlock(&lock)==0 && rw_destroy(&lock)==0);
    assert((uintptr_t)lock==1);
    assert((uint32_t)rw_read(&lock)==0x80020016);
    assert((uint32_t)rw_destroy(&lock)==0x80020016);
    lock=NULL;
    assert(rw_destroy(&lock)==0);
    assert(rw_read(&lock)==0 && rw_unlock(&lock)==0 && rw_destroy(&lock)==0);
    lock=(void *)(uintptr_t)0xdead;
    assert((uint32_t)rw_tryread(&lock)==0x80020016);
}
typedef struct {
    void *lock;
    pthread_barrier_t ready, release, writer_ready;
    _Atomic int value;
} RwFixture;
static void barrier(pthread_barrier_t *b) {
    int e=pthread_barrier_wait(b); assert(e==0 || e==PTHREAD_BARRIER_SERIAL_THREAD);
}
static void *reader_worker(void *context) {
    RwFixture *f=context;
    assert(rw_read(&f->lock)==0);
    barrier(&f->ready); barrier(&f->release);
    assert(atomic_load(&f->value)==0);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void *writer_worker(void *context) {
    RwFixture *f=context;
    assert((uint32_t)rw_trywrite(&f->lock)==0x80020010);
    barrier(&f->writer_ready);
    assert(rw_write(&f->lock)==0);
    atomic_store(&f->value,1);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void *holding_writer(void *context) {
    RwFixture *f=context;
    assert(rw_write(&f->lock)==0);
    barrier(&f->ready); barrier(&f->release);
    assert(rw_unlock(&f->lock)==0); return NULL;
}
static void fixture_init(RwFixture *f) {
    assert(pthread_barrier_init(&f->ready,NULL,2)==0);
    assert(pthread_barrier_init(&f->release,NULL,2)==0);
    assert(pthread_barrier_init(&f->writer_ready,NULL,2)==0);
}
static void fixture_destroy(RwFixture *f) {
    assert(rw_destroy(&f->lock)==0);
    assert(pthread_barrier_destroy(&f->ready)==0);
    assert(pthread_barrier_destroy(&f->release)==0);
    assert(pthread_barrier_destroy(&f->writer_ready)==0);
}
static void rw_concurrency(void) {
    rw_setup();
    RwFixture f={0}; fixture_init(&f);
    pthread_t reader,writer;
    assert(rw_read(&f.lock)==0);
    assert(pthread_create(&reader,NULL,reader_worker,&f)==0);
    barrier(&f.ready); /* two threads now hold read locks at once */
    assert(rw_unlock(&f.lock)==0);
    assert(pthread_create(&writer,NULL,writer_worker,&f)==0);
    barrier(&f.writer_ready);
    assert((uint32_t)rw_destroy(&f.lock)==0x80020010);
    assert(atomic_load(&f.value)==0);
    barrier(&f.release);
    assert(pthread_join(reader,NULL)==0 && pthread_join(writer,NULL)==0);
    assert(atomic_load(&f.value)==1);
    fixture_destroy(&f);
}
static void rw_timeouts(void) {
    rw_setup();
    TimedLock read_timed=GET(TimedLock,"iPtZRWICjrM#libkernel"), write_timed=GET(TimedLock,"adh--6nIqTk#libkernel");
    RwFixture f={0}; fixture_init(&f);
    pthread_t writer; assert(pthread_create(&writer,NULL,holding_writer,&f)==0);
    barrier(&f.ready);
    TestTime expired={0,0},invalid={0,1000000000};
    assert((uint32_t)read_timed(&f.lock,&expired)==0x8002003c);
    assert((uint32_t)write_timed(&f.lock,&expired)==0x8002003c);
    assert((uint32_t)read_timed(&f.lock,&invalid)==0x80020016);
    assert((uint32_t)rw_unlock(&f.lock)==0x80020001);
    barrier(&f.release); assert(pthread_join(writer,NULL)==0);
    assert(read_timed(&f.lock,&invalid)==0); /* available lock ignores deadline */
    assert(rw_unlock(&f.lock)==0);
    fixture_destroy(&f);
}
/* Issue #1 regression: the old fixed 4096-entry block table failed the guest's 1 MiB batches.
 * Cross that ceiling with 4,100 concurrently live 16 KiB blocks, free them individually, and
 * allocate the batch again (both sides of the table must stay consistent). */
static void direct_memory_many_blocks(void) {
    Allocate alloc=GET(Allocate,"rTXw65xmLIA#libkernel");
    Release release=GET(Release,"MBuItvba6z8#libkernel");
    typedef int32_t (ABI *Available)(int64_t,int64_t,uint64_t,int64_t *,uint64_t *);
    Available available=(Available)runtime_resolve("C0f7TJcbfac#libkernel",0);
    const uint64_t pool=536870912, piece=16384, count=4100;
    int64_t *block=malloc(count*sizeof(*block));
    assert(block);
    for (uint64_t i=0;i<count;++i) {
        block[i]=-1;
        assert(alloc(0,(int64_t)pool,piece,piece,0,&block[i])==0);
        assert(block[i]>=0 && (uint64_t)block[i]%piece==0);
        if (i) assert(block[i]==block[i-1]+(int64_t)piece); /* first-fit with nothing released */
    }
    /* Free the first half and check the low hole is reported and reusable. */
    for (uint64_t i=0;i<count/2;++i) assert(release((uint64_t)block[i],piece)==0);
    int64_t free_start=-1; uint64_t free_size=0;
    assert(available(0,(int64_t)pool,piece,&free_start,&free_size)==0);
    assert(free_size>=(count/2)*piece);
    int64_t again=-1;
    assert(alloc(0,(int64_t)pool,piece,piece,0,&again)==0 && again==block[0]);
    assert(release((uint64_t)again,piece)==0);
    for (uint64_t i=count/2;i<count;++i) assert(release((uint64_t)block[i],piece)==0);
    /* Everything is free: a fresh batch must still cross the old 4096-block ceiling. */
    for (uint64_t i=0;i<count;++i) {
        block[i]=-1;
        assert(alloc(0,(int64_t)pool,piece,piece,0,&block[i])==0);
    }
    for (uint64_t i=0;i<count;++i) assert(release((uint64_t)block[i],piece)==0);
    free(block);
}
static void host_paths(void) {
    /* A game on a network share reaches the runtime as \\?\UNC\host\share\..., where '/' is not
     * a separator: every "%s/%s" join named nothing and the probe read no param.sfo (title and
     * serial UNKNOWN). "\\"-rooted paths are rewritten; other paths keep their '/'. */
    char extended[]="\\\\?\\UNC\\server\\share\\game/sce_sys/param.sfo";
    runtime_host_path(extended);
    assert(!strcmp(extended,"\\\\?\\UNC\\server\\share\\game\\sce_sys\\param.sfo"));
    char unc[]="\\\\server\\share\\game/sce_sys";
    runtime_host_path(unc);
    assert(!strcmp(unc,"\\\\server\\share\\game\\sce_sys"));
    char drive[]="C:/games/x";
    runtime_host_path(drive);
    assert(!strcmp(drive,"C:/games/x"));
    char relative[]="user/temp0";
    runtime_host_path(relative);
    assert(!strcmp(relative,"user/temp0"));
    char guest[]="/app0/sce_sys";
    runtime_host_path(guest);
    assert(!strcmp(guest,"/app0/sce_sys"));
    runtime_host_path(NULL);
    /* The root prefix make_dirs must not create: "/", "C:", UNC and extended forms. */
    assert(runtime_host_root("/a/b")==1);
    assert(runtime_host_root("a/b")==0);
    assert(runtime_host_root("C:/a")==2);
    assert(runtime_host_root("C:\\a")==2);
    assert(runtime_host_root("\\\\server\\share\\a")==strlen("\\\\server\\share\\"));
    assert(runtime_host_root("\\\\?\\C:\\a")==strlen("\\\\?\\C:\\"));
    assert(runtime_host_root("\\\\?\\UNC\\server\\share\\a")==strlen("\\\\?\\UNC\\server\\share\\"));
    /* A bare UNC root has no trailing separator: skip the whole path, do not walk into it. */
    assert(runtime_host_root("\\\\server\\share")==strlen("\\\\server\\share"));
    /* "UNC" may be spelled in any case, as Windows accepts it. */
    assert(runtime_host_root("\\\\?\\unc\\server\\share\\a")==strlen("\\\\?\\unc\\server\\share\\"));
    /* End to end through the mount table: a \\?\ mount host yields a native host path. */
    assert(runtime_file_mount("/unc","\\\\?\\UNC\\server\\share\\game")==0);
    char moved[256]="";
    assert(runtime_file_translate("/unc/sce_sys/param.sfo",moved,sizeof moved)==0);
    assert(!strcmp(moved,"\\\\?\\UNC\\server\\share\\game\\sce_sys\\param.sfo"));
    runtime_file_unmount("/unc");
}
static int path_exists(const char *path) { struct stat st; return !stat(path,&st); }
static void make_path(const char *path) {
    char buffer[600]; snprintf(buffer,sizeof buffer,"%s",path);
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    mkdir(buffer,0755);
}
/* The guest structs of the save-data API: fixed ABI, mirrored here to call the HLE. */
typedef struct { char data[10]; char pad[6]; } TestTitleId;
typedef struct { char data[32]; } TestDirName;
typedef struct { char data[16]; } TestMountPoint;
typedef struct { int32_t user; int32_t pad; const TestTitleId *title; const TestDirName *dir;
                 uint32_t unused; uint8_t reserved[32]; int32_t pad2; } TestDelete;
typedef struct { int32_t user; int32_t pad; const TestTitleId *title; const TestDirName *dir;
                 const void *fingerprint; uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } TestMount1;
typedef struct { TestMountPoint point; uint64_t required_blocks; uint32_t unused, status;
                 uint8_t reserved[28]; int32_t pad; } TestMountResult;
typedef struct { int32_t user; int32_t pad; const TestTitleId *title; const TestDirName *dir;
                 uint32_t key, order; uint8_t reserved[32]; } TestSearchCond;
typedef struct { uint32_t hits; int32_t pad; TestDirName *names; uint32_t names_capacity, set_count;
                 void *params, *infos; uint8_t reserved[12]; int32_t pad2; } TestSearchResult;
_Static_assert(sizeof(TestTitleId)==16 && sizeof(TestDelete)==64,"guest save-data layouts");
_Static_assert(sizeof(TestMount1)==80 && sizeof(TestMountResult)==64,"guest mount layouts");
_Static_assert(sizeof(TestSearchCond)==64 && sizeof(TestSearchResult)==56,"guest search layouts");
typedef int32_t (ABI *SaveInitFn)(const void *);
typedef int32_t (ABI *SaveDeleteFn)(const TestDelete *);
typedef int32_t (ABI *SaveMountFn)(const TestMount1 *, TestMountResult *);
typedef int32_t (ABI *SaveUmountFn)(const TestMountPoint *);
typedef int32_t (ABI *SaveSearchFn)(const TestSearchCond *, TestSearchResult *);
static void guest_paths(void) {
    /* A guest path may not walk up with either separator: each becomes host syntax. ':' is
     * host syntax only on Windows (a drive letter / NTFS stream); PS4/FreeBSD allows it. */
    char out_path[256]="";
    assert(runtime_file_mount("/gp","\\\\?\\UNC\\server\\share\\game")==0);
    assert(runtime_file_translate("/gp/../x",out_path,sizeof out_path)==EACCES);
    assert(runtime_file_translate("/gp/..\\..\\x",out_path,sizeof out_path)==EACCES);
    assert(runtime_file_translate("/gp/a\\..\\b",out_path,sizeof out_path)==EACCES);
#ifdef _WIN32
    assert(runtime_file_translate("/gp/a:b",out_path,sizeof out_path)==EACCES);
#else
    assert(runtime_file_translate("/gp/a:b",out_path,sizeof out_path)==0);
#endif
    assert(runtime_file_translate("/gp/a.b",out_path,sizeof out_path)==0);
    assert(runtime_file_translate("/gp/a..b",out_path,sizeof out_path)==0);
    runtime_file_unmount("/gp");
}
/* The game's BGM import, in the order and with the values its own code uses. */
static void music_import(void) {
    typedef int32_t (ABI *UsbListFn)(void *, int32_t *);
    typedef int32_t (ABI *UsbMapFn)(int32_t, const char *, uint32_t, uint32_t, char *, uint64_t *);
    typedef int32_t (ABI *UsbUnmapFn)(int32_t, const char *);
    typedef int32_t (ABI *UsbDialogFn)(void *);
    UsbListFn list=GET(UsbListFn,"mryrNITeYvI#libSceUsbStorage");
    UsbMapFn map=GET(UsbMapFn,"IDYJZSeBgDs#libSceUsbStorage");
    UsbUnmapFn unmap=GET(UsbUnmapFn,"fl3roYs7F9U#libSceUsbStorage");
    UsbDialogFn init=GET(UsbDialogFn,"IX49aL2rOGU#libSceUsbStorageDialog");
    UsbDialogFn open_dialog=GET(UsbDialogFn,"ClBMa8CWKkM#libSceUsbStorageDialog");
    UsbDialogFn status=GET(UsbDialogFn,"MpXK+QLRpwU#libSceUsbStorageDialog");
    UsbDialogFn result=GET(UsbDialogFn,"ul-kdmwPExY#libSceUsbStorageDialog");
    UsbDialogFn terminate=GET(UsbDialogFn,"O2rgVi8YyOg#libSceUsbStorageDialog");
    const char *tmpdir=getenv("TMPDIR");
    char folder[600], path[700], point[0x90];
    snprintf(folder,sizeof folder,"%s/music-XXXXXX",tmpdir && *tmpdir ? tmpdir : ".");
    assert(mkdtemp(folder));
    uint32_t device[10]={0}, answer[20]={0x50,0,0x80b80007};
    int32_t count=-1;
    /* No folder set, or one that does not exist: no device, and nothing can be opened or mapped. */
    unsetenv("EXMBO_MUSIC_DIR");
    assert(!list(device,&count) && count==0);
    snprintf(path,sizeof path,"%s/none",folder); setenv("EXMBO_MUSIC_DIR",path,1); count=-1;
    assert(!list(device,&count) && count==0);
    assert(open_dialog(NULL)<0 && status(NULL)==0 && result(answer)<0 && map(1,"/MBONMUSIC",1,0,point,NULL)<0);
    snprintf(path,sizeof path,"%s/song.mp3",folder);
    FILE *f=fopen(path,"wb"); assert(f && fputs("mp3",f)>=0 && !fclose(f));
    setenv("EXMBO_MUSIC_DIR",folder,1);
    assert(!list(device,&count) && count==1);
    assert(status(NULL)==0 && !init(NULL) && !open_dialog(NULL) && status(NULL)==3);
    assert(!result(answer) && answer[0]==0x50 && answer[2]==0 && answer[3]==1);
    assert(!map((int32_t)answer[3],"/MBONMUSIC",1,0,point,NULL));
    strcat(point,"/");
    int fd=(int)runtime_file_open(point,0x20000,0); assert(fd>=0);
    char entries[4096]; int64_t base, bytes=runtime_file_getdents(fd,entries,sizeof entries,&base);
    int found=0;
    for (int64_t at=0; at<bytes; at+=*(uint16_t *)(entries+at+4))
        found+=entries[at+6]==8 && !strcmp(entries+at+8,"song.mp3");
    assert(found==1 && !runtime_file_close(fd));
    /* Before each copy the game wants the file plus 32 MiB free, computed in 32 bits. */
    typedef int32_t (ABI *SpaceFn)(const char *, uint64_t *);
    SpaceFn space=GET(SpaceFn,"Gl6w5i0JokY#libSceAppContent");
    char mount[16]="/download0"; uint64_t kb=0;
    assert(!space(mount,&kb) && !strcmp(mount,"/download0") && kb && kb<=UINT32_MAX);
    assert((uint32_t)((uint32_t)kb<<10)>=0x2000000u+(20u<<20));
    /* The player's files can be read, never changed. */
    strcat(point,"song.mp3");
    assert((fd=(int)runtime_file_open(point,0,0))>=0 && !runtime_file_close(fd));
    assert(runtime_file_open(point,1,0)<0 && runtime_file_open("/usb0/new.mp3",0x201,0644)<0);
    typedef int32_t (ABI *UnlinkFn)(const char *);
    assert(GET(UnlinkFn,"AUXVxWeJU-A#libkernel")(point)<0 && path_exists(path));
    assert(!unmap(1,"/MBONMUSIC") && !terminate(NULL) && status(NULL)==0);
    /* A stick made for the PS4: its MBONMUSIC folder is the one read. */
    snprintf(path,sizeof path,"%s/MBONMUSIC",folder); assert(!mkdir(path,0755));
    char host[700]="";
    assert(!list(device,&count) && count==1 && !runtime_file_translate("/usb0",host,sizeof host) && !strcmp(host,path));
    assert(!rmdir(path));
    snprintf(path,sizeof path,"%s/song.mp3",folder); assert(!unlink(path) && !rmdir(folder));
    unsetenv("EXMBO_MUSIC_DIR");
    assert(!list(device,&count) && count==0 && runtime_file_translate("/usb0",host,sizeof host)==ENOENT);
}
static void savedata_paths(void) {
    const char *tmpdir=getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir=".";
    char home_template[600], escape_template[600];
    snprintf(home_template,sizeof home_template,"%s/unc-save-XXXXXX",tmpdir);
    snprintf(escape_template,sizeof escape_template,"%s/unc-escape-XXXXXX",tmpdir);
    char *home=mkdtemp(home_template), *outside=mkdtemp(escape_template);
    assert(home && outside);
    runtime_file_configure(".",home);
    runtime_savedata_configure("CUSA18758");
    SaveInitFn init=GET(SaveInitFn,"ZkZhskCPXFw#libSceSaveData");
    SaveDeleteFn del=GET(SaveDeleteFn,"S1GkePI17zQ#libSceSaveData");
    SaveMountFn mount=GET(SaveMountFn,"32HQAQdwM2o#libSceSaveData");
    SaveUmountFn umount=GET(SaveUmountFn,"BMR4F-Uek3E#libSceSaveData");
    SaveSearchFn search=GET(SaveSearchFn,"dyIhnXq-0SM#libSceSaveData");
    assert(init && del && mount && umount && search && init(NULL)==0);
    char base[700], keep[760], gone[760], meta[760], marker[760];
    snprintf(base,sizeof base,"%s/savedata/2/CUSA18758",home);
    snprintf(keep,sizeof keep,"%s/keep.txt",base);
    snprintf(gone,sizeof gone,"%s/gone",base);
    snprintf(meta,sizeof meta,"%s/gone.sce_sys",base);
    make_path(base); make_path(gone); make_path(meta);
    FILE *file=fopen(keep,"wb"); assert(file); fclose(file);
    snprintf(marker,sizeof marker,"%s/inside.txt",outside);
    file=fopen(marker,"wb"); assert(file); fclose(file);
    const char *outside_name=strrchr(outside,'/');
    outside_name=outside_name ? outside_name+1 : outside;
    TestTitleId empty={{0},{0}}, bad={"../../..",{0}}, good={"CUSA18758",{0}};
    /* An empty or zero-filled TitleId means "use the host title" (the API also takes NULL):
     * read-only mount, canonical /savedata<N> unmount, delete and search. */
    TestDirName mount_name; memset(&mount_name,0,sizeof mount_name);
    snprintf(mount_name.data,sizeof mount_name.data,"mnt");
    char mount_path[760]; snprintf(mount_path,sizeof mount_path,"%s/mnt",base); make_path(mount_path);
    TestMount1 empty_mount={2,0,&empty,&mount_name,NULL,0,1,{0}};
    TestMountResult mounted; memset(&mounted,0,sizeof mounted);
    assert(mount(&empty_mount,&mounted)==0);
    assert(!strcmp(mounted.point.data,"/savedata0"));
    assert(umount(&mounted.point)==0);
    /* A malformed non-empty title is rejected before any path is built. */
    TestMount1 bad_mount={2,0,&bad,&mount_name,NULL,0,1,{0}};
    assert((uint32_t)mount(&bad_mount,&mounted)==0x809F0000u);
    TestSearchCond bad_search={2,0,&bad,NULL,0,0,{0}};
    TestSearchResult found; memset(&found,0,sizeof found);
    assert((uint32_t)search(&bad_search,&found)==0x809F0000u);
    /* A traversing TitleId is rejected, and the folder it would have removed stays. */
    TestDirName victim; memset(&victim,0,sizeof victim);
    snprintf(victim.data,sizeof victim.data,"%s",outside_name);
    TestDelete escape={2,0,&bad,&victim,0,{0},0};
    assert((uint32_t)del(&escape)==0x809F0000u);
    assert(path_exists(outside) && path_exists(marker));
    assert(path_exists(base) && path_exists(keep));
    /* A valid title id still deletes its own save and the .sce_sys metadata beside it. */
    TestDirName own; memset(&own,0,sizeof own);
    snprintf(own.data,sizeof own.data,"gone");
    TestDelete remove={2,0,&good,&own,0,{0},0};
    assert(del(&remove)==0);
    assert(!path_exists(gone) && !path_exists(meta));
    assert(path_exists(base) && path_exists(keep));
    /* Empty TitleId: delete and search use the host title as well. */
    snprintf(gone,sizeof gone,"%s/empty",base);
    snprintf(meta,sizeof meta,"%s/empty.sce_sys",base);
    make_path(gone); make_path(meta);
    TestDirName empty_dir; memset(&empty_dir,0,sizeof empty_dir);
    snprintf(empty_dir.data,sizeof empty_dir.data,"empty");
    TestDelete empty_delete={2,0,&empty,&empty_dir,0,{0},0};
    assert(del(&empty_delete)==0);
    assert(!path_exists(gone) && !path_exists(meta));
    TestSearchCond empty_search={2,0,&empty,NULL,0,0,{0}};
    memset(&found,0,sizeof found);
    assert(search(&empty_search,&found)==0);
    assert(found.hits>=1); /* listed <user>/savedata/2/CUSA18758, not UNKNOWN */
    /* A full 10-byte field without a NUL is read bounded and still works (same nine chars). */
    snprintf(gone,sizeof gone,"%s/nonul",base);
    snprintf(meta,sizeof meta,"%s/nonul.sce_sys",base);
    make_path(gone); make_path(meta);
    TestTitleId nonul={{'C','U','S','A','1','8','7','5','8','X'},{0}};
    TestDirName nonul_dir; memset(&nonul_dir,0,sizeof nonul_dir);
    snprintf(nonul_dir.data,sizeof nonul_dir.data,"nonul");
    TestDelete nonul_remove={2,0,&nonul,&nonul_dir,0,{0},0};
    assert(del(&nonul_remove)==0);
    assert(!path_exists(gone) && !path_exists(meta));
}
/* split_at must advance phys for a FLEXIBLE piece too: it is the offset of that piece in the
 * flexible span, and flex_free and runtime_memory_write_backing use it as such. A right piece that
 * keeps the parent's phys makes both use the WRONG pages. */
static void memory_split_phys_test(void) {
#ifndef _WIN32
    typedef int32_t (ABI *MapFn)(void **, uint64_t, int, int);
    typedef int32_t (ABI *ProtFn)(const void *, uint64_t, int);
    typedef int32_t (ABI *RelFn)(void *, uint64_t);
    typedef int32_t (ABI *AllocFn)(int64_t, int64_t, uint64_t, uint64_t, int, int64_t *);
    typedef int32_t (ABI *DmapFn)(void **, uint64_t, int, int, int64_t, uint64_t);
    typedef int32_t (ABI *DrelFn)(uint64_t, uint64_t);
    MapFn mapf = (MapFn)(void *)runtime_memory_resolve("IWIBBdTHit4#libkernel");
    ProtFn protf = (ProtFn)(void *)runtime_memory_resolve("vSMAm3cxYTY#libkernel");
    RelFn relf = (RelFn)(void *)runtime_memory_resolve("teiItL2boFw#libkernel");
    AllocFn allocf = (AllocFn)(void *)runtime_memory_resolve("rTXw65xmLIA#libkernel");
    DmapFn dmapf = (DmapFn)(void *)runtime_memory_resolve("L-Q3LEjIbgA#libkernel");
    DrelFn drelf = (DrelFn)(void *)runtime_memory_resolve("MBuItvba6z8#libkernel");
    assert(mapf && protf && relf && allocf && dmapf && drelf);
    const uint64_t PG = 0x4000;                        /* this runtime's page */

    /* (a) fill, then munmap the RIGHT half: the left half must keep its bytes.  With the old
     * split the right piece keeps the parent's phys, so its free punches the LEFT backing. */
    unsigned char *p = NULL;
    assert(mapf((void **)&p, 0x20000, 3, 0) == 0 && p);
    for (unsigned i = 0; i < 0x20000; ++i) p[i] = (unsigned char)(i * 7u + 1u);
    int left_ok = 1;
    assert(relf(p + 0x10000, 0x10000) == 0);
    for (unsigned i = 0; i < 0x10000; ++i)
        if (p[i] != (unsigned char)(i * 7u + 1u)) { left_ok = 0; break; }
    assert(left_ok);

    /* (b) new flexible maps never share backing with the left half, and the pages freed in (a)
     * are usable again: their own writes must not reach the left half. */
    void *q = NULL, *r = NULL;
    assert(mapf(&q, 0x10000, 3, 0) == 0 && q);
    memset(q, 0xAA, 0x10000);
    assert(mapf(&r, 0x10000, 3, 0) == 0 && r);
    memset(r, 0x55, 0x10000);
    for (unsigned i = 0; i < 0x10000; ++i)
        assert(p[i] == (unsigned char)(i * 7u + 1u));
    assert(relf(q, 0x10000) == 0 && relf(r, 0x10000) == 0 && relf(p, 0x10000) == 0);

    /* (c) mprotect a page in the middle, then free ONLY the split-off page: the page really goes
     * back to the pool (first-fit hands it out again) and neither the rest of the mapping nor a
     * neighbouring flexible mapping changes.  With the old split the freed page is the mapping's
     * FIRST page, so the next map aliases it and the new bytes land in m. */
    unsigned char *m = NULL, *nb = NULL, *re = NULL;
    assert(mapf((void **)&m, 0x20000, 3, 0) == 0 && m);
    for (uint64_t i = 0; i < 0x20000; ++i) m[i] = (unsigned char)(i * 3u + 9u);
    assert(mapf((void **)&nb, PG, 3, 0) == 0 && nb);
    memset(nb, 0x3C, PG);
    assert(protf(m + PG, PG, 1) == 0);
    assert(relf(m + PG, PG) == 0);                     /* the split-off middle page only */
    assert(mapf((void **)&re, PG, 3, 0) == 0 && re);
    memset(re, 0x77, PG);
    for (uint64_t i = 0; i < PG; ++i) {
        assert(m[i] == (unsigned char)(i * 3u + 9u));
        assert(nb[i] == 0x3C);
    }
    assert(relf(re, PG) == 0);
    assert(relf(m, PG) == 0 && relf(m + PG + PG, 0x20000 - 3 * PG) == 0);
    assert(relf(nb, PG) == 0);

    /* (d) a host write through the alias into the RIGHT piece after a split lands at the right
     * guest address (and the left piece is untouched). */
    unsigned char *h = NULL;
    assert(mapf((void **)&h, 0x20000, 3, 0) == 0 && h);
    memset(h, 0, 0x20000);
    assert(protf(h + 0x8000, PG, 1) == 0);             /* three pieces: 0x8000 | PG | 0x8000 */
    unsigned char pat[0x4000];
    memset(pat, 0x5A, sizeof pat);
    assert(runtime_memory_write_backing((uintptr_t)h + 0xC000, pat, sizeof pat) == 1);
    for (unsigned i = 0; i < sizeof pat; ++i) {
        assert(h[0xC000 + i] == 0x5A);                 /* right piece: the write landed here */
        assert(h[i] == 0);                             /* left piece untouched */
    }
    assert(protf(h + 0x8000, PG, 3) == 0);
    assert(relf(h, 0x20000) == 0);

    printf("PASS: split_at keeps phys of the right piece for FLEXIBLE as well - the left half "
           "survives a right-half munmap, a new map never aliases it, the split-off page is handed "
           "out again and neither the rest of the mapping nor the neighbour changes, and a host "
           "write through the alias lands in the right piece\n");
#endif
}

int main(int argc,char **argv) {
    /* EXMBO_GUEST_MXCSR (src/runtime_thread.c): unset is the console's 0x9fc0, another value is
     * taken as hex, and 0 (or an empty value) keeps the host's. probe.c advertises exact FP only
     * for the console's value, because the stubs are SQRTSS/DIVSS under the guest's MXCSR. */
    assert(runtime_guest_mxcsr_value(NULL)==RUNTIME_GUEST_MXCSR_CONSOLE);
    assert(runtime_guest_mxcsr_value("9fc0")==RUNTIME_GUEST_MXCSR_CONSOLE);
    assert(runtime_guest_mxcsr_value("9FC0")==RUNTIME_GUEST_MXCSR_CONSOLE);
    assert(runtime_guest_mxcsr_value("1f80")==0x1f80u);
    assert(runtime_guest_mxcsr_value("0")==0 && runtime_guest_mxcsr_value("")==0);
    runtime_start(0); assert(runtime_resolve("bzQExy189ZI#libc",0)==0);
    runtime_start(1);
    assert(runtime_resolve("bzQExy189ZI#wrong#module",0)==0);
    assert(runtime_resolve("unknown",0)==0);
    memory_split_phys_test();
    /* Keys are NID#library for every game; libScePosix shares libkernel's contracts. */
    assert(runtime_resolve("n88vx3C5nW8#libScePosix",0) &&
           runtime_resolve("n88vx3C5nW8#libScePosix",0)==runtime_resolve("n88vx3C5nW8#libkernel",0));
    assert(!strcmp(runtime_import_name("n88vx3C5nW8#libScePosix"),"gettimeofday"));
    assert(runtime_resolve("n88vx3C5nW8#libScePosixX",0)==0);
    assert(runtime_resolve("8zTFvBIAIN8#libc",1)==0);
    assert(runtime_resolve("f7uOxY9mM1U#libkernel",0)==0);
    uint64_t *canary=(uint64_t *)runtime_resolve("f7uOxY9mM1U#libkernel",1);
    assert(canary && *canary && !(*canary & 255));
    if (argc>1 && !strcmp(argv[1],"--guard-recursion")) {
        uint64_t guard=0; Acquire acquire=GET(Acquire,"3GPpjQdAMTw#libc");
        acquire(&guard); acquire(&guard); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--bad-tls")) {
        static const char data[4]={0};
        runtime_set_libc_tls(data,4,8);
        const uint64_t index[]={2,8};
        GET(TlsAddress,"vNe1w4diLCs#libkernel")(index); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--stack-failure")) {
        GET(GuestCallback,"Ou3iL1abvng#libkernel")(); return 99;
    }
    if (argc>1 && !strcmp(argv[1],"--rwlock-lifecycle")) { rw_lifecycle(); return 0; }
    if (argc>1 && !strcmp(argv[1],"--rwlock-concurrency")) { rw_concurrency(); return 0; }
    if (argc>1 && !strcmp(argv[1],"--rwlock-timeouts")) { rw_timeouts(); return 0; }
    libc_support(); posix_mutexes(); wall_time(); exit_handlers(); guards(); mutexes(); direct_memory(); memory_primitives();
    rw_lifecycle(); rw_concurrency(); rw_timeouts();
    many_regions_unmapped_at_once();
    direct_memory_many_blocks();
    host_paths();
    guest_paths();
    savedata_paths();
    music_import();
    puts("PASS: callback lifecycle, guard ABI, mutex errors, shared direct memory, memory primitives, resolver scope");
    puts("PASS: direct memory above the old 4096-block table");
    return 0;
}
