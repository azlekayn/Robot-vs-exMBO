/* isa_rewrite (src/isa_rewrite.c): the generated stubs run real patched code in an RWX region. */
#define _GNU_SOURCE   /* MAP_ANONYMOUS and REG_RIP under -std=c11 */
#include <assert.h>
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif
#include "isa_rewrite.h"

typedef uint64_t (ABI *Snippet)(uint64_t in, uint64_t *out);
enum { PAGE = 4096, S1 = 0x000, S2 = 0x040, S3 = 0x080, S4 = 0x0c0, S5 = 0x100 };

/* S1: mov qword [rsp-8], 0xdeadbeef ; mov ecx, edi ; blsr ecx, ecx ; mov rdx, [rsp-8] ; mov [rsi+8], rdx ;
 *     pushfq ; pop qword [rsi] ; mov eax, ecx ; ret     -> site blsr at +0x0b (5 bytes, JMP)
 *     (the red-zone slot is read before pushfq overwrites it; mov never touches flags) */
static const uint8_t S1_CODE[] = {0x48, 0xc7, 0x44, 0x24, 0xf8, 0xef, 0xbe, 0xad, 0xde, 0x89, 0xf9,
                                  0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0x48, 0x8b, 0x54, 0x24, 0xf8, 0x48,
                                  0x89, 0x56, 0x08, 0x9c, 0x8f, 0x06, 0x89, 0xc8, 0xc3};
/* S2: mov ecx, esi ; movbe [rdi], ecx ; mov eax, ecx ; ret  -> site movbe at +2 (4 bytes) + relocated mov eax, ecx */
static const uint8_t S2_CODE[] = {0x89, 0xf1, 0x0f, 0x38, 0xf1, 0x0f, 0x89, 0xc8, 0xc3};
/* S3: mov ecx, edi ; blsr ecx, ecx ; blsr ecx, ecx ; mov eax, ecx ; ret  -> two adjacent JMP sites at +2, +7 */
static const uint8_t S3_CODE[] = {0x89, 0xf9, 0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0x89, 0xc8, 0xc3};
/* S4: lzcnt eax, edi ; ret  -> 4-byte site, mode INT3 (only patched here) */
static const uint8_t S4_CODE[] = {0xf3, 0x0f, 0xbd, 0xc7, 0xc3};
/* S5: lzcnt eax, edi ; 15 x nop ; ret  -> JMP_RELOCATE site with the longest relocated instruction */
static const uint8_t S5_CODE[] = {0xf3, 0x0f, 0xbd, 0xc7, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                                  0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0xc3};
/* andn eax, ecx, edx */
static const uint8_t ANDN_CODE[] = {0xc4, 0xe2, 0x70, 0xf2, 0xc2};
enum { ANDN_AT = 0x0e0 };

static unsigned char *region, *image, *stubs;
static unsigned char pristine[PAGE];

static IsaSite site_at(uint64_t offset, uint8_t length, uint8_t kind, uint8_t mode, uint8_t dst, uint8_t src1) {
    IsaSite s;
    memset(&s, 0, sizeof s);
    s.offset = offset;
    s.length = length;
    s.kind = kind;
    s.width = 32;
    s.mode = mode;
    s.dst = dst;
    s.src1 = src1;
    s.src2 = ISA_NO_REG;
    s.mem_slot = ISA_MEM_NONE;
    s.base = ISA_NO_REG;
    s.index = ISA_NO_REG;
    memcpy(s.original, pristine + offset, length);
    return s;
}

static IsaTable *table_of(const IsaSite *sites, uint32_t count) {
    IsaTable *t = calloc(1, sizeof *t);
    t->sites = calloc(count, sizeof *sites);
    t->hits = calloc(count, sizeof *t->hits);
    memcpy(t->sites, sites, count * sizeof *sites);
    t->count = count;
    t->image_size = PAGE;
    return t;
}

/* S1-S4 sites, ascending. */
static IsaTable *snippet_table(void) {
    IsaSite sites[5];
    sites[0] = site_at(S1 + 0x0b, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[1] = site_at(S2 + 2, 4, ISA_MOVBE_STORE, ISA_MODE_JMP_RELOCATE, ISA_NO_REG, 1);
    sites[1].mem_slot = ISA_MEM_DST;
    sites[1].base = 7;
    sites[1].scale = 1;
    sites[1].relocated_length = 2;
    memcpy(sites[1].relocated, pristine + S2 + 6, 2);
    sites[2] = site_at(S3 + 2, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[3] = site_at(S3 + 7, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[4] = site_at(S4, 4, ISA_LZCNT, ISA_MODE_INT3, 0, 7);
    return table_of(sites, 5);
}

static void reset_region(void) {
    memcpy(image, pristine, PAGE);
    memset(stubs, 0, 2 * PAGE);
}

static int32_t rel32_at(const unsigned char *at) {
    int32_t v;
    memcpy(&v, at, 4);
    return v;
}

static uint64_t native_blsr_flags(uint32_t in) {
    uint64_t flags;
    __asm__("blsrl %[v], %[v]\n\tleaq -128(%%rsp), %%rsp\n\tpushfq\n\tpopq %[f]\n\tleaq 128(%%rsp), %%rsp"
            : [v] "+r"(in), [f] "=r"(flags) : : "cc");
    return flags;
}

static void test_jmp_site(void) {
    reset_region();
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 5 && r.jmp == 3 && r.relocated == 1 && r.int3 == 1 && r.skipped == 0);
    assert(t->image == image && t->stubs == stubs);
    unsigned char *site = image + S1 + 0x0b;
    assert(site[0] == 0xe9 && site + 5 + rel32_at(site + 1) == stubs);
    static const uint8_t prologue[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0xff, 0xff, 0xff};
    assert(memcmp(stubs, prologue, sizeof prologue) == 0);
    Snippet s1 = (Snippet)(void *)(image + S1);
    static const uint32_t inputs[] = {0, 1, 0xf0, 0x80000000};
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        uint64_t out[2] = {0, 0};
        uint64_t result = s1(inputs[i], out);
        assert(result == _blsr_u32(inputs[i]));
        assert(((out[0] ^ native_blsr_flags(inputs[i])) & isa_defined_flags(ISA_BLSR)) == 0);
        assert(out[1] == 0xffffffffdeadbeefull);
    }
    assert(s1(0xf0, (uint64_t[2]){0, 0}) == 0xe0);
    assert(t->hits[0] == 5);
}

static void test_relocated_site(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    unsigned char *site = image + S2 + 2;
    assert(site[0] == 0xe9 && site + 5 + rel32_at(site + 1) == stubs + 1 * ISA_STUB_BYTES && site[5] == 0x90);
    uint32_t buffer = 0;
    Snippet s2 = (Snippet)(void *)(image + S2);
    uint64_t result = s2((uint64_t)(uintptr_t)&buffer, (uint64_t *)(uintptr_t)0x11223344);
    assert(buffer == 0x44332211 && result == 0x11223344);
}

static void test_adjacent_sites(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    Snippet s3 = (Snippet)(void *)(image + S3);
    assert(s3(0xf0, NULL) == _blsr_u32(_blsr_u32(0xf0)));
    assert(s3(0xf0, NULL) == 0xc0);
}

#define XMM_LOAD(n) "movdqu " #n "*16(%%rbx), %%xmm" #n "\n\t"
#define XMM_STORE(n) "movdqu %%xmm" #n ", " #n "*16(%%rbx)\n\t"
#define XMM_ALL(op) op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15)

static void test_xmm_preserved(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    unsigned char pattern[256], xmm[256];
    for (int i = 0; i < 256; i++) pattern[i] = (unsigned char)(i * 37 + 11);
    memcpy(xmm, pattern, sizeof xmm);
    uint64_t out[2] = {0, 0};
    uint64_t in = 0xf0, *out_ptr = out;
    void *fn = image + S1;
    /* The call steps over this function's red zone; rbx is preserved by the snippet. */
    __asm__ volatile(XMM_ALL(XMM_LOAD) "leaq -128(%%rsp), %%rsp\n\tcall *%%rax\n\tleaq 128(%%rsp), %%rsp\n\t"
                     XMM_ALL(XMM_STORE)
                     : "+a"(fn), "+D"(in), "+S"(out_ptr)
                     : "b"(xmm)
                     : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3",
                       "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13",
                       "xmm14", "xmm15");
    assert((uint64_t)(uintptr_t)fn == 0xe0);
    assert(memcmp(xmm, pattern, sizeof xmm) == 0);
}

/* ---- RCPPS/RSQRTPS/RCPSS/RSQRTSS stubs (#9) ---- */
/* Each snippet takes (const float *in, float *out, const float *pre) in rdi, rsi, rdx and stores
 * the patched instruction's 128- or 256-bit result to out; `pre` supplies the destination's upper
 * lanes (legacy) and the vvvv source (VEX). The site is marked in the comment. */
enum { FA = 0x130, FB = 0x150, FC = 0x170, FD = 0x190, FE = 0x1b0, FF = 0x1d0, FG = 0x1f0, FH = 0x220,
       FRIP = 0x260 };
/* movups xmm0,[rdx]; movss xmm1,[rdi]; rsqrtss xmm0,xmm1; movups [rsi],xmm0; ret */
static const uint8_t FA_CODE[] = {0x0f, 0x10, 0x02, 0xf3, 0x0f, 0x10, 0x0f, 0xf3, 0x0f, 0x52, 0xc1,
                                  0x0f, 0x11, 0x06, 0xc3};
/* rsqrtps xmm7,[rdi]; movups [rsi],xmm7; ret */
static const uint8_t FB_CODE[] = {0x0f, 0x52, 0x3f, 0x0f, 0x11, 0x3e, 0xc3};
/* rcpps xmm2,[rdi+rdx*4+8]; movups [rsi],xmm2; ret */
static const uint8_t FC_CODE[] = {0x0f, 0x53, 0x54, 0x97, 0x08, 0x0f, 0x11, 0x16, 0xc3};
/* vmovups xmm15,[rdx]; vrsqrtss xmm8,xmm15,xmm15; vmovups [rsi],xmm8; ret */
static const uint8_t FD_CODE[] = {0xc5, 0x78, 0x10, 0x3a, 0xc4, 0x41, 0x02, 0x52, 0xc7, 0xc5, 0x78, 0x11, 0x06, 0xc3};
/* vmovups ymm2,[rdi]; vrsqrtps ymm1,ymm2; vmovups [rsi],ymm1; vzeroupper; ret */
static const uint8_t FE_CODE[] = {0xc5, 0xfc, 0x10, 0x17, 0xc5, 0xfc, 0x52, 0xca, 0xc5, 0xfc, 0x11, 0x0e,
                                  0xc5, 0xf8, 0x77, 0xc3};
/* vrcpps xmm0,[rip+disp32]; vmovups [rsi],xmm0; ret   (disp32 written below) */
static const uint8_t FF_CODE[] = {0xc5, 0xf8, 0x53, 0x05, 0x00, 0x00, 0x00, 0x00, 0xc5, 0xf8, 0x11, 0x06, 0xc3};
/* vmovups xmm4,[rdx]; vrcpss xmm3,xmm4,[rdi]; vmovups [rsi],xmm3; ret */
static const uint8_t FG_CODE[] = {0xc5, 0xf8, 0x10, 0x22, 0xc5, 0xda, 0x53, 0x1f, 0xc5, 0xf8, 0x11, 0x1e, 0xc3};
/* movss xmm2,[rdi]; vmovups xmm4,[rdx]; rsqrtps xmm1,xmm2; vrsqrtss xmm3,xmm4,xmm1;
 * vmovups [rsi],xmm3; ret  -> the second site starts where the first site's jump runs into it */
static const uint8_t FH_CODE[] = {0xf3, 0x0f, 0x10, 0x17, 0xc5, 0xf8, 0x10, 0x22, 0x0f, 0x52, 0xca,
                                  0xc5, 0xda, 0x52, 0xd9, 0xc5, 0xf8, 0x11, 0x1e, 0xc3};

typedef void (*FpSnippet)(const float *in, float *out, const float *pre);

static IsaSite fp_site(uint64_t offset, uint8_t length, uint8_t kind, uint8_t lanes, uint8_t dst,
                       uint8_t src1, uint8_t src2) {
    IsaSite s;
    memset(&s, 0, sizeof s);
    s.offset = offset;
    s.length = length;
    s.kind = kind;
    s.width = lanes;
    s.mode = ISA_MODE_JMP;
    s.dst = dst;
    s.src1 = src1;
    s.src2 = src2;
    s.mem_slot = ISA_MEM_NONE;
    s.base = ISA_NO_REG;
    s.index = ISA_NO_REG;
    memcpy(s.original, pristine + offset, length);
    return s;
}

/* The memory-source sites take their operand from the fields below src1 = ISA_NO_REG. */
static IsaSite fp_mem(IsaSite s, uint8_t base, uint8_t index, uint8_t scale, int64_t disp, uint8_t flags) {
    s.src1 = ISA_NO_REG;
    s.mem_slot = ISA_MEM_SRC;
    s.base = base;
    s.index = index;
    s.scale = scale;
    s.disp = disp;
    s.mem_flags = flags;
    return s;
}

/* Every RCP/RSQRT site of the snippets above, in address order. */
static IsaTable *fp_table(void) {
    IsaSite s[9];
    s[0] = fp_site(FA + 7, 4, ISA_RSQRTSS, 1, 0, 1, 0);          /* legacy scalar, dst upper kept */
    s[0].mode = ISA_MODE_JMP_RELOCATE;
    s[0].relocated_length = 3;
    memcpy(s[0].relocated, pristine + FA + 11, 3);
    s[1] = fp_mem(fp_site(FB, 3, ISA_RSQRTPS, 4, 7, ISA_NO_REG, ISA_NO_REG), 7, ISA_NO_REG, 0, 0, 0);
    s[1].mode = ISA_MODE_JMP_RELOCATE;
    s[1].relocated_length = 3;
    memcpy(s[1].relocated, pristine + FB + 3, 3);
    s[2] = fp_mem(fp_site(FC, 5, ISA_RCPPS, 4, 2, ISA_NO_REG, ISA_NO_REG), 7, 2, 4, 8, 0);
    s[3] = fp_site(FD + 4, 5, ISA_RSQRTSS, 1, 8, 15, 15);        /* VEX scalar, high registers */
    s[4] = fp_site(FE + 4, 4, ISA_RSQRTPS, 8, 1, 2, ISA_NO_REG);  /* VEX 256-bit */
    s[4].mode = ISA_MODE_JMP_RELOCATE;
    s[4].relocated_length = 4;
    memcpy(s[4].relocated, pristine + FE + 8, 4);
    s[5] = fp_mem(fp_site(FF, 8, ISA_RCPPS, 4, 0, ISA_NO_REG, ISA_NO_REG), ISA_NO_REG, ISA_NO_REG, 0,
                  FRIP, ISA_MEM_RIP_RELATIVE);
    s[6] = fp_mem(fp_site(FG + 4, 4, ISA_RCPSS, 1, 3, ISA_NO_REG, 4), 7, ISA_NO_REG, 0, 0, 0);
    s[6].mode = ISA_MODE_JMP_RELOCATE;                 /* 4 bytes: the jmp also covers the store */
    s[6].relocated_length = 4;
    memcpy(s[6].relocated, pristine + FG + 8, 4);
    s[7] = fp_site(FH + 8, 3, ISA_RSQRTPS, 4, 1, 2, ISA_NO_REG);  /* chain: the jump runs into... */
    s[7].mode = ISA_MODE_JMP_CHAIN;
    s[8] = fp_site(FH + 11, 4, ISA_RSQRTSS, 1, 3, 1, 4);         /* ...this site, which is stub-only */
    s[8].mode = ISA_MODE_STUB_ONLY;
    return table_of(s, 9);
}

/* sqrtss itself, without libm (sqrtf would keep errno handling and need -lm). */
static float ref_sqrt(float x) {
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
}
static uint32_t bits_of(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
/* What a stub must return: the correctly rounded value cut to 12 fraction bits. */
static float ref_estimate(float f) {
    uint32_t v = bits_of(f) & 0xfffff800u;
    memcpy(&f, &v, 4);
    return f;
}
static float ref_rsqrt(float x) { return ref_estimate(1.0f / ref_sqrt(x)); }
static float ref_rcp(float x) { return ref_estimate(1.0f / x); }

/* A deterministic input set: specials, denormals, powers of two with neighbours, a strided sweep
 * and a pseudo-random tail. EXMBO_TEST_EXHAUSTIVE=1 replaces it with all 2^32 patterns. */
static unsigned fp_inputs(uint32_t *out, unsigned max) {
    static const uint32_t specials[] = {0x00000000u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
                                        0x7f800001u, 0xffc00001u, 0x00000001u, 0x007fffffu, 0x00800000u,
                                        0x80000001u, 0x807fffffu, 0x3f800000u, 0xbf800000u, 0x7f7fffffu,
                                        0xff7fffffu, 0x40000000u, 0x40490fdbu, 0x4b000000u, 0x00000002u};
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof specials / sizeof *specials && n < max; i++) out[n++] = specials[i];
    for (unsigned e = 0; e < 256 && n + 3 < max; e++) {   /* each exponent, first/last mantissa and mid */
        uint32_t base = e << 23;
        out[n++] = base;
        out[n++] = base | 1u;
        out[n++] = base | 0x7fffffu;
        out[n++] = base | 0x400000u;
    }
    uint32_t x = 0x1234567u;
    for (unsigned i = 0; i < max / 2 && n < max; i++) {   /* strided: every 4096th pattern */
        out[n++] = (uint32_t)i * 4096u;
    }
    while (n < max) {                                     /* xorshift32 */
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[n++] = x;
    }
    return n;
}

static void fp_sweep_scalar(uint64_t offset, uint8_t kind, int pre_upper, const char *name) {
    FpSnippet fn = (FpSnippet)(void *)(image + offset);
    uint32_t *inputs = malloc((1u << 21) * sizeof *inputs);
    assert(inputs != NULL);
    unsigned n = fp_inputs(inputs, 1u << 21);
    _Alignas(16) float in[8], pre[8], got[8];
    int exhaustive = getenv("EXMBO_TEST_EXHAUSTIVE") != NULL;
    uint64_t first = 0, last = exhaustive ? 0x100000000ull : n;
    for (uint64_t k = first; k < last; k++) {
        uint32_t v = exhaustive ? (uint32_t)k : inputs[k];
        memcpy(&in[0], &v, 4);
        memcpy(&pre[0], &in[0], 4);
        for (int i = 1; i < 4; i++) pre[i] = (float)(i * 0.5 + 2.0);
        fn(in, got, pre);
        float want[4];
        want[0] = kind == ISA_RSQRTSS ? ref_rsqrt(in[0]) : ref_rcp(in[0]);
        for (int i = 1; i < 4; i++) want[i] = pre_upper ? pre[i] : got[i];
        for (int i = 0; i < 4; i++)
            if (bits_of(got[i]) != bits_of(want[i])) {
                fprintf(stderr, "%s: input %08x lane %d got %08x want %08x\n", name, v, i, bits_of(got[i]),
                        bits_of(want[i]));
                assert(0);
            }
    }
    free(inputs);
}

static void test_fp_scalar_sites(void) {
    reset_region();
    IsaTable *t = fp_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    assert(r.rewritten == 9 && r.fp == 9 && r.fp_total == 9 && r.skipped == 0 && r.mismatch == 0);
    assert(r.jmp == 3 && r.relocated == 4 && r.chained == 1 && r.stub_only == 1 && r.int3 == 0);
    assert(image[FA + 7] == 0xe9 && image[FB] == 0xe9 && image[FC] == 0xe9);
    fp_sweep_scalar(FA, ISA_RSQRTSS, 1, "rsqrtss legacy");        /* upper lanes from dst/pre */
    fp_sweep_scalar(FD, ISA_RSQRTSS, 1, "vrsqrtss xmm8");
}

static void test_fp_packed_sites(void) {
    reset_region();
    for (int i = 0; i < 4; i++) {                                 /* the RIP-relative operand */
        float v = 2.0f * (float)(i + 1);
        memcpy(image + FRIP + 4 * i, &v, 4);
    }
    IsaTable *t = fp_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    assert(r.fp == 9);
    _Alignas(16) float in[8], out[8], pre[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    _Alignas(16) float fin[16];
    for (int i = 0; i < 8; i++) in[i] = 0.5f * (float)(i + 1);
    for (int i = 0; i < 16; i++) fin[i] = 0.5f * (float)(i + 1);
    /* FB: rsqrtps xmm7,[rdi] */
    ((FpSnippet)(void *)(image + FB))(in, out, pre);
    for (int i = 0; i < 4; i++) assert(bits_of(out[i]) == bits_of(ref_rsqrt(in[i])));
    /* FC: rcpps xmm2,[rdi+rdx*4+8] with rdx = 0. This host faults on an unaligned 128-bit SSE
     * read, so hand it an rdi whose rdi+8 is 16-byte aligned (fin[8]). */
    ((FpSnippet)(void *)(image + FC))(fin + 6, out, NULL);
    for (int i = 0; i < 4; i++) assert(bits_of(out[i]) == bits_of(ref_rcp(fin[8 + i])));
    /* FF: vrcpps xmm0,[rip+disp] reads the four floats the test put at FRIP */
    ((FpSnippet)(void *)(image + FF))(in, out, pre);
    for (int i = 0; i < 4; i++) assert(bits_of(out[i]) == bits_of(ref_rcp(2.0f * (float)(i + 1))));
    /* FE: vrsqrtps ymm1,ymm2 over eight lanes */
    ((FpSnippet)(void *)(image + FE))(in, out, pre);
    for (int i = 0; i < 8; i++) assert(bits_of(out[i]) == bits_of(ref_rsqrt(in[i])));
}

/* The game's tone curve (0x70b7d0): t = d * refine(rcpps(d)) with d = 255 - pivot has to end at 1 or
 * just below it, because the curve takes pow(1 - t, g) and stores a NaN as table entry 0: every
 * bright pixel black. An uncut 1/x breaks 19 of the 252 pivots, 36 and 41 (d = 219 and 214) of the
 * "Abandoned Colony (lunar orbit)" stage among them. */
static float curve_end(float d, float r) {
    volatile float product = d * r, error = 1.0f - product, step = r * error, refined = r + step, t = d * refined;
    return t;
}

static void test_fp_tone_curve_end(void) {
    reset_region();
    IsaTable *t = fp_table();
    isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    FpSnippet rcpps = (FpSnippet)(void *)(image + FC);       /* rcpps xmm2,[rdi+rdx*4+8], rdx = 0 */
    int uncut = 0;
    for (int pivot = 1; pivot < 253; pivot++) {
        _Alignas(16) float in[8] = {0}, out[4];
        for (int i = 4; i < 8; i++) in[i] = 255.0f - (float)pivot;
        rcpps(in + 2, out, NULL);
        for (int i = 0; i < 4; i++) assert(curve_end(in[4], out[i]) <= 1.0f);
        uncut += curve_end(in[4], 1.0f / in[4]) > 1.0f;
    }
    assert(uncut == 19);                                     /* the check does see the old bug */
}

static void test_fp_scalar_memory_site(void) {
    reset_region();
    IsaTable *t = fp_table();
    isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    _Alignas(16) float in[4] = {3.0f, 5.0f, 7.0f, 11.0f}, out[4], pre[4] = {1.5f, 2.5f, 3.5f, 4.5f};
    ((FpSnippet)(void *)(image + FG))(in, out, pre);
    assert(bits_of(out[0]) == bits_of(ref_rcp(in[0])));
    for (int i = 1; i < 4; i++) assert(bits_of(out[i]) == bits_of(pre[i]));   /* vvvv upper lanes */
}

static void test_fp_chain_site(void) {
    reset_region();
    IsaTable *t = fp_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    assert(r.chained == 1 && r.stub_only == 1);
    assert(image[FH + 8] == 0xe9);                   /* the chain site's own jump is written */
    /* That jump covers the stub-only site's first byte by design; the chain runs both stubs. */
    for (int k = 0; k < 64; k++) {
        _Alignas(16) float in[4] = {(float)(k + 1), 2.0f, 3.0f, 4.0f}, out[4], pre[4] = {0, 1.5f, 2.5f, 3.5f};
        ((FpSnippet)(void *)(image + FH))(in, out, pre);
        float mid[4];
        for (int i = 0; i < 4; i++) mid[i] = ref_rsqrt(in[i]);       /* site 1: vrsqrtps */
        assert(bits_of(out[0]) == bits_of(ref_rsqrt(mid[0])));       /* site 2: vrsqrtss lane 0 */
        for (int i = 1; i < 4; i++) assert(bits_of(out[i]) == bits_of(pre[i]));
    }
}

/* Every vector register the site does not own survives it, 256 bits each: a VEX write clears
 * bits 255:128, so the stub's scratch vector (xmm15 here) must be saved and restored whole. */
#define YMM_LOAD(n) "vmovups " #n "*32(%%rbx), %%ymm" #n "\n\t"
#define YMM_STORE(n) "vmovups %%ymm" #n ", " #n "*32(%%rbx)\n\t"
#define YMM_ALL(op) op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15)

static void test_fp_preserves_registers(void) {
    reset_region();
    for (int i = 0; i < 4; i++) {
        float v = 2.0f * (float)(i + 1);
        memcpy(image + FRIP + 4 * i, &v, 4);
    }
    IsaTable *t = fp_table();
    isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    unsigned char pattern[512], ymm[512];
    for (int i = 0; i < 512; i++) pattern[i] = (unsigned char)(i * 29 + 7);
    memcpy(ymm, pattern, sizeof ymm);
    _Alignas(16) float out[8];
    const float *inp = out;
    float *outp = out;
    void *fn = image + FF;                            /* vrcpps xmm0,[rip+..]: dst xmm0, scratch xmm15 */
    __asm__ volatile(YMM_ALL(YMM_LOAD)
                     "leaq -128(%%rsp), %%rsp\n\tcall *%%rax\n\tleaq 128(%%rsp), %%rsp\n\t"
                     YMM_ALL(YMM_STORE)
                     : "+a"(fn), "+D"(inp), "+S"(outp)
                     : "b"(ymm)
                     : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3",
                       "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13",
                       "xmm14", "xmm15");
    for (int reg = 0; reg < 16; reg++)
        if (reg != 0)                                  /* xmm0 is the site's destination */
            assert(memcmp(ymm + 32 * reg, pattern + 32 * reg, 32) == 0);
    for (int i = 0; i < 4; i++) assert(bits_of(out[i]) == bits_of(ref_rcp(2.0f * (float)(i + 1))));
}

/* The knob-off path: with the FP set left out nothing is written, and the guest keeps running the
 * console's own approximations. */
static void test_fp_knob_off_is_byte_identical(void) {
    reset_region();
    IsaTable *t = fp_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_BMI1);
    assert(r.rewritten == 0 && r.fp == 0 && r.fp_total == 0 && r.skipped == 0 && r.mismatch == 0);
    assert(memcmp(image, pristine, PAGE) == 0);
    for (int i = 0; i < 2 * PAGE; i++) assert(stubs[i] == 0);
    /* the same table with the set on does rewrite, so the assertion above is not vacuous */
    r = isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    assert(r.fp == 9 && memcmp(image, pristine, PAGE) != 0);
}

/* The stub's exact 1/x and 1/sqrt(x) come from divss/sqrtss, which honour the guest's MXCSR:
 * FTZ and DAZ (both set in the PS4's 0x9fc0) decide what a denormal operand does. The loader sets
 * 0x9fc0 on every guest thread (runtime_thread.c:set_guest_fpu), so two hosts that both run the
 * loader agree bit for bit; this test pins down that the result is *not* independent of MXCSR, so
 * the agreement rests on the identical value and not on the arithmetic alone. */
static uint32_t mxcsr_get(void) {
    uint32_t value;
    __asm__ volatile("stmxcsr %0" : "=m"(value));
    return value;
}
static void mxcsr_set(uint32_t value) { __asm__ volatile("ldmxcsr %0" : : "m"(value)); }

static void test_fp_mxcsr_sensitivity(void) {
    reset_region();
    IsaTable *t = fp_table();
    isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    FpSnippet fn = (FpSnippet)(void *)(image + FA);          /* rsqrtss legacy */
    const uint32_t denormal = 0x00000001u;                   /* 1.4e-45 */
    _Alignas(16) float in[4] = {0, 0, 0, 0}, got[4], pre[4] = {0, 1.0f, 2.0f, 3.0f};
    memcpy(&in[0], &denormal, 4);
    const uint32_t saved = mxcsr_get();
    mxcsr_set(0x9fc0u);                                      /* the PS4/guest value: FTZ + DAZ */
    fn(in, got, pre);
    const uint32_t guest = bits_of(got[0]);
    mxcsr_set(0x1f80u);                                      /* the host default: neither */
    fn(in, got, pre);
    const uint32_t host = bits_of(got[0]);
    mxcsr_set(saved);
    assert(guest == 0x7f800000u);                            /* DAZ flushes the operand: 1/0 = +inf */
    assert(host != guest);                                   /* without it: 1/sqrt(denormal) */
    assert(host == bits_of(ref_rsqrt(in[0])));              /* the denormal, unflushed */
}

static void test_fp_changed_bytes_refused(void) {
    reset_region();
    image[FB] = 0x0f;
    image[FB + 1] = 0x51;                             /* rsqrtps -> sqrtps */
    IsaTable *t = fp_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_FPEXACT);
    /* One live site not rewritten: fp_total still counts it, so the caller cannot advertise
     * exact FP for a partial rewrite (R3 pass-3). */
    assert(r.mismatch == 1 && r.fp == 8 && r.fp_total == 9);
}

static void test_sets_filter(void) {
    reset_region();
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_LZCNT);
    assert(r.rewritten == 1 && r.int3 == 1);
    assert(image[S4] == 0xcc && memcmp(image + S4 + 1, pristine + S4 + 1, 3) == 0);
    assert(memcmp(image, pristine, S4) == 0 && memcmp(image + S4 + 1, pristine + S4 + 1, PAGE - S4 - 1) == 0);
}

static void test_skipped_when_bytes_differ(void) {
    reset_region();
    image[S1 + 0x0b + 4] = 0xc8;
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.skipped == 1 && r.rewritten == 4);
    static const uint8_t expected[] = {0xc4, 0xe2, 0x70, 0xf3, 0xc8};
    assert(memcmp(image + S1 + 0x0b, expected, 5) == 0);
}

static void test_table_mismatch(void) {
    static const uint8_t abc_sha256[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                           0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                           0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    IsaTable t;
    memset(&t, 0, sizeof t);
    t.image_size = 3;
    memcpy(t.sha256, abc_sha256, 32);
    assert(isa_table_matches(&t, (const unsigned char *)"abc", 3) == 0);
    assert(isa_table_matches(&t, (const unsigned char *)"abc", 2) != 0);
    assert(isa_table_matches(&t, (const unsigned char *)"abd", 3) != 0);
}

static void test_unsupported_blocks_apply(void) {
    reset_region();
    IsaSite sites[2];
    sites[0] = site_at(S1 + 0x0b, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[1] = site_at(ANDN_AT, 5, ISA_ANDN, ISA_MODE_UNSUPPORTED, 0, 1);
    IsaTable *t = table_of(sites, 2);
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.unsupported_needed == 1 && r.rewritten == 0);
    assert(memcmp(image, pristine, PAGE) == 0);
    for (int i = 0; i < 2 * PAGE; i++) assert(stubs[i] == 0);
}

static void test_largest_stub_fits(void) {
    reset_region();
    IsaSite site = site_at(S5, 4, ISA_LZCNT, ISA_MODE_JMP_RELOCATE, 0, 7);
    site.relocated_length = 15;
    memcpy(site.relocated, pristine + S5 + 4, 15);
    IsaTable *t = table_of(&site, 1);
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 1 && r.relocated == 1 && r.skipped == 0);
    assert(stubs[0] == 0x48 && stubs[ISA_STUB_BYTES - 1] == 0);
    for (int i = 5; i < 19; i++) assert(image[S5 + i] == 0x90);
    Snippet s5 = (Snippet)(void *)(image + S5);
    assert(s5(0x00f00000, NULL) == _lzcnt_u32(0x00f00000));
    assert(s5(0, NULL) == 32);
}

static void test_table_load_fixture(const char *path) {
    IsaTable *t = isa_table_load(path);
    assert(t != NULL);
    assert(t->count == 13 && t->unsupported == 0);
    assert(t->candidates == 7 && t->data == 0 && t->unproven == 0);
    assert(t->fp_live == 7 && t->fp_unsupported == 0);
    assert(t->sites[0].kind == ISA_BLSR);
    assert(t->sites[1].mode == ISA_MODE_JMP_RELOCATE);
    assert(t->sites[5].mode == ISA_MODE_INT3);
    assert(isa_stub_area_size(t) == 13 * 256);
    assert(isa_site_set(&t->sites[0]) == CPU_SET_BMI1);
    assert(isa_site_set(&t->sites[1]) == CPU_SET_MOVBE);
    /* The RCP/RSQRT records the scanner wrote (#9): scalar, VEX scalar, a SIB memory operand and a
     * relocated 3-byte site. */
    assert(isa_site_set(&t->sites[6]) == CPU_SET_FPEXACT && t->sites[6].kind == ISA_RCPSS);
    assert(t->sites[6].width == 1 && t->sites[6].dst == 0 && t->sites[6].src1 == 1 && t->sites[6].src2 == 0);
    assert(t->sites[7].kind == ISA_RSQRTSS && t->sites[7].src2 == 0 && t->sites[7].width == 1);
    assert(t->sites[8].kind == ISA_RCPPS && t->sites[8].width == 4 && t->sites[8].mem_slot == ISA_MEM_SRC);
    assert(t->sites[8].base == 0 && t->sites[8].index == 1 && t->sites[8].scale == 4 && t->sites[8].disp == 8);
    assert(t->sites[9].kind == ISA_RSQRTPS && t->sites[9].mode == ISA_MODE_JMP_RELOCATE &&
           t->sites[9].relocated_length == 2);
    /* The widened short branch: 2 copied bytes with their displacement at byte 1. The loader used
     * to ask for 4 displacement bytes there and rejected the whole table (R3 pass-3). */
    assert(t->sites[10].reloc_kind == ISA_RELOC_JCC8 && t->sites[10].relocated_length == 2 &&
           t->sites[10].reloc_disp_at == 1 && t->sites[10].mode == ISA_MODE_JMP_RELOCATE);
    /* The chained pair whose STUB_ONLY partner used to keep that relocation: a STUB_ONLY site is
     * only entered through its predecessor's stub, so it carries nothing to relocate. The loader
     * refused the whole table when it did ("relocation means JMP_RELOCATE"). */
    assert(t->sites[11].mode == ISA_MODE_JMP_CHAIN && t->sites[11].relocated_length == 0);
    assert(t->sites[12].mode == ISA_MODE_STUB_ONLY && t->sites[12].relocated_length == 0 &&
           t->sites[12].reloc_kind == ISA_RELOC_VERBATIM);
    assert(isa_kind_name(ISA_RCPSS) && !strcmp(isa_kind_name(ISA_RSQRTPS), "rsqrtps"));
}

/* The probe's int3 handler (Task 7) in miniature: registers in, isa_rewrite_trap, registers out. */
static IsaTable *trap_table;

#ifdef _WIN32
static LONG WINAPI trap_handler(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = info->ContextRecord;
    DWORD64 *gpr[16] = {&c->Rax, &c->Rcx, &c->Rdx, &c->Rbx, &c->Rsp, &c->Rbp, &c->Rsi, &c->Rdi,
                        &c->R8,  &c->R9,  &c->R10, &c->R11, &c->R12, &c->R13, &c->R14, &c->R15};
    IsaRegs regs;
    for (int i = 0; i < 16; i++) regs.gpr[i] = *gpr[i];
    regs.rflags = c->EFlags;
    uintptr_t rip;
    if (!isa_rewrite_trap(trap_table, (uintptr_t)info->ExceptionRecord->ExceptionAddress, &regs, &rip))
        return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < 16; i++) *gpr[i] = regs.gpr[i];
    c->EFlags = (DWORD)regs.rflags;
    c->Rip = rip;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void install_trap_handler(void) { assert(AddVectoredExceptionHandler(1, trap_handler) != NULL); }
#else
static void trap_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    ucontext_t *uc = context;
    greg_t *g = uc->uc_mcontext.gregs;
    static const int index[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    IsaRegs regs;
    for (int i = 0; i < 16; i++) regs.gpr[i] = (uint64_t)g[index[i]];
    regs.rflags = (uint64_t)g[REG_EFL];
    uintptr_t rip;
    if (!isa_rewrite_trap(trap_table, (uintptr_t)g[REG_RIP] - 1, &regs, &rip)) abort();
    for (int i = 0; i < 16; i++) g[index[i]] = (greg_t)regs.gpr[i];
    g[REG_EFL] = (greg_t)regs.rflags;
    g[REG_RIP] = (greg_t)rip;
}

static void install_trap_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = trap_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    assert(sigaction(SIGTRAP, &sa, NULL) == 0);
}
#endif

static void test_int3_site_via_handler(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(image[S4] == 0xcc);
    trap_table = t;
    install_trap_handler();
    Snippet s4 = (Snippet)(void *)(image + S4);
    assert(s4(0x1000, NULL) == 19 && _lzcnt_u32(0x1000) == 19);
    assert(t->hits[4] == 1);
}

static void test_trap_unknown_address(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    IsaRegs regs, before;
    for (int i = 0; i < 16; i++) regs.gpr[i] = 0x1111111111111111ull * (uint64_t)(i + 1);
    regs.rflags = 0x202;
    before = regs;
    uintptr_t rip = 0x1234;
    assert(isa_rewrite_trap(t, (uintptr_t)image + 0x3ff, &regs, &rip) == 0);
    assert(memcmp(&regs, &before, sizeof regs) == 0 && rip == 0x1234);
    assert(isa_rewrite_trap(NULL, (uintptr_t)image + S4, &regs, &rip) == 0);
}

static void test_site_of_stub(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs + 256 + 10) == 1);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs - 1) == -1);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs + t->count * 256) == -1);
}

static void test_report_top_sites(void) {
    static const uint8_t kinds[4] = {ISA_BLSR, ISA_MOVBE_LOAD, ISA_LZCNT, ISA_BEXTR};
    IsaSite sites[4];
    memset(sites, 0, sizeof sites);
    for (int i = 0; i < 4; i++) {
        sites[i].offset = 0x10 * (uint64_t)(i + 1);
        sites[i].kind = kinds[i];
    }
    uint64_t hits[4] = {5, 0, 7, 1};
    IsaTable t;
    memset(&t, 0, sizeof t);
    t.sites = sites;
    t.hits = hits;
    t.count = 4;
    FILE *f = tmpfile();
    assert(f != NULL);
    isa_rewrite_report(&t, f);
    rewind(f);
    char text[256];
    size_t n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    fclose(f);
    assert(strcmp(text, "ISA: most executed sites:\n  0x30 lzcnt 7\n  0x10 blsr 5\n  0x40 bextr 1\n") == 0);
}

/* The instruction after a JMP_RELOCATE site changed (a patch or hook): the site falls back to int3,
 * so the changed instruction runs instead of the table's copy. */
static void test_relocated_next_changed(void) {
    reset_region();
    image[S2 + 6] = 0x31;   /* mov eax, ecx -> xor eax, eax */
    image[S2 + 7] = 0xc0;
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 5 && r.jmp == 3 && r.relocated == 0 && r.int3 == 2 && r.skipped == 0);
    assert(t->sites[1].mode == ISA_MODE_INT3);
    assert(image[S2 + 2] == 0xcc && memcmp(image + S2 + 3, pristine + S2 + 3, 3) == 0);
    assert(image[S2 + 6] == 0x31 && image[S2 + 7] == 0xc0);
    trap_table = t;
    install_trap_handler();
    uint32_t buffer = 0;
    Snippet s2 = (Snippet)(void *)(image + S2);
    uint64_t result = s2((uint64_t)(uintptr_t)&buffer, (uint64_t *)(uintptr_t)0x11223344);
    assert(buffer == 0x44332211 && result == 0);
    assert(t->hits[1] == 1);
}

/* A copy of the fixture, `size` bytes long, with byte `at` set to `value`, must not load. */
static void expect_rejected(const unsigned char *fixture, long size, long at, unsigned char value) {
    const char *dir = getenv("TMPDIR");
    if (!dir) dir = getenv("TEMP");
    if (!dir) dir = "/tmp";
    char path[512];
    snprintf(path, sizeof path, "%s/sanctuary-isa-stub-test.bin", dir);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    for (long i = 0; i < size; i++) fputc(i == at ? value : fixture[i], f);
    assert(fclose(f) == 0);
    assert(isa_table_load(path) == NULL);
    remove(path);
}

enum { HEADER_SIZE = 72, RECORD0 = HEADER_SIZE, RECORD1 = HEADER_SIZE + 64, RECORD10 = HEADER_SIZE + 10 * 64,
       RECORD12 = HEADER_SIZE + 12 * 64, R_LENGTH = 8, R_WIDTH = 10, R_MODE = 11,
       R_DST = 12, R_SRC1 = 13, R_MEM_SLOT = 15, R_BASE = 16, R_SCALE = 18, R_MEM_FLAGS = 19,
       R_RELOC_KIND = 20, R_RELOC_AT = 21, R_RELOCATED_LEN = 47, R_RELOCATED = 48,
       H_SEEN = 56, H_DATA = 60, H_UNPROVEN = 64 };

/* Last: each rejection prints one "ISA: ..." line on stderr. */
static void test_table_load_rejects(const char *path) {
    unsigned char fixture[HEADER_SIZE + 13 * 64 + 1];
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    long size = (long)fread(fixture, 1, sizeof fixture - 1, f);
    assert(size == (long)sizeof fixture - 1 && fgetc(f) == EOF);
    fclose(f);
    fixture[size] = 0;
    assert(fixture[RECORD0 + R_MODE] == ISA_MODE_JMP && fixture[RECORD0 + R_LENGTH] == 5);
    assert(fixture[RECORD1 + R_MEM_SLOT] == ISA_MEM_DST && fixture[RECORD1 + R_SCALE] == 1);
    expect_rejected(fixture, size, 0, 'X');                                /* magic */
    expect_rejected(fixture, size + 1, -1, 0);                             /* file size */
    expect_rejected(fixture, size - 1, -1, 0);
    expect_rejected(fixture, size, RECORD1, fixture[RECORD0]);             /* offsets not ascending */
    expect_rejected(fixture, size, RECORD0 + R_DST, 16);                   /* register 16 */
    expect_rejected(fixture, size, RECORD1 + R_BASE, 16);
    expect_rejected(fixture, size, RECORD0 + R_WIDTH, 8);                  /* width 8 */
    expect_rejected(fixture, size, RECORD1 + R_SCALE, 3);                  /* scale 3 */
    expect_rejected(fixture, size, RECORD0 + R_MODE, ISA_MODE_INT3);       /* 5-byte int3 */
    /* The widened short branch (record 10) and the RCP/RSQRT field ranges. */
    assert(fixture[RECORD10 + R_RELOC_KIND] == ISA_RELOC_JCC8);
    expect_rejected(fixture, size, RECORD10 + R_RELOC_AT, 0);               /* disp32 wanted */
    expect_rejected(fixture, size, RECORD10 + R_RELOC_KIND, ISA_RELOC_REL32); /* 4 bytes wanted */
    expect_rejected(fixture, size, RECORD10 + R_RELOC_KIND, 9);             /* unknown reloc kind */
    expect_rejected(fixture, size, RECORD10 + R_RELOCATED_LEN, 3);          /* 3 copied bytes */
    expect_rejected(fixture, size, RECORD10 + R_MODE, ISA_MODE_JMP);        /* reloc in a plain jmp */
    expect_rejected(fixture, size, HEADER_SIZE + 6 * 64 + R_DST, ISA_NO_REG);   /* RCPSS without a dst */
    expect_rejected(fixture, size, HEADER_SIZE + 6 * 64 + R_SRC1, ISA_NO_REG);  /* register src, no memory */
    expect_rejected(fixture, size, HEADER_SIZE + 8 * 64 + R_DST, ISA_NO_REG);   /* vrcpps without a dst */
    /* The chained pair's partner (record 12) must carry nothing to relocate. */
    assert(fixture[RECORD12 + R_MODE] == ISA_MODE_STUB_ONLY && fixture[RECORD12 + R_RELOCATED_LEN] == 0);
    expect_rejected(fixture, size, RECORD12 + R_RELOCATED_LEN, 2);          /* STUB_ONLY with a copy */
    expect_rejected(fixture, size, RECORD12 + R_RELOC_KIND, ISA_RELOC_JCC8);/* STUB_ONLY with a fixup */
    /* The census has to account for every encoding the scanner saw (seen +56, data +60, unproven +64). */
    expect_rejected(fixture, size, H_DATA, (unsigned char)(fixture[H_DATA] + 1));
    expect_rejected(fixture, size, H_UNPROVEN, (unsigned char)(fixture[H_UNPROVEN] + 1));
    expect_rejected(fixture, size, H_SEEN, (unsigned char)(fixture[H_SEEN] + 2));
}

/* `--loads <table>...`: the loader must accept every table (the Python tests hand it the table the
 * scanner writes for the player's own dump, and one built from every record shape it can emit).
 * A table for the real image is never committed: it is game data, and CONTRIBUTING says it is
 * produced at run time from the player's dump. */
static int loads(int argc, char **argv) {
    int failed = 0;
    for (int i = 2; i < argc; i++) {
        IsaTable *t = isa_table_load(argv[i]);
        if (!t) {
            failed = 1;
            continue;
        }
        printf("ISA: loads ok: %u records, %u live RCP/RSQRT, %u data, %u unproven, image %llu bytes\n",
               t->count, t->fp_live, t->data, t->unproven, (unsigned long long)t->image_size);
        free(t->sites);
        free(t->hits);
        free(t);
    }
    return failed;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "--loads")) return loads(argc, argv);
    if (argc != 2) {
        fprintf(stderr, "usage: isa-stub-test tests/data/isa_fixture.bin | --loads <table>...\n");
        return 2;
    }
#ifdef _WIN32
    region = VirtualAlloc(NULL, 3 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    assert(region != NULL);
#else
    region = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(region != MAP_FAILED);
#endif
    image = region;
    stubs = region + PAGE;
    memset(pristine, 0xcc, sizeof pristine);
    memcpy(pristine + S1, S1_CODE, sizeof S1_CODE);
    memcpy(pristine + S2, S2_CODE, sizeof S2_CODE);
    memcpy(pristine + S3, S3_CODE, sizeof S3_CODE);
    memcpy(pristine + S4, S4_CODE, sizeof S4_CODE);
    memcpy(pristine + S5, S5_CODE, sizeof S5_CODE);
    memcpy(pristine + ANDN_AT, ANDN_CODE, sizeof ANDN_CODE);
    memcpy(pristine + FA, FA_CODE, sizeof FA_CODE);
    memcpy(pristine + FB, FB_CODE, sizeof FB_CODE);
    memcpy(pristine + FC, FC_CODE, sizeof FC_CODE);
    memcpy(pristine + FD, FD_CODE, sizeof FD_CODE);
    memcpy(pristine + FE, FE_CODE, sizeof FE_CODE);
    memcpy(pristine + FF, FF_CODE, sizeof FF_CODE);
    {   /* the RIP-relative operand: [rip + disp] must name the four floats at FRIP */
        int32_t disp = (int32_t)FRIP - (int32_t)(FF + sizeof FF_CODE);
        memcpy(pristine + FF + 4, &disp, 4);
    }
    memcpy(pristine + FG, FG_CODE, sizeof FG_CODE);
    memcpy(pristine + FH, FH_CODE, sizeof FH_CODE);
    test_jmp_site();
    test_relocated_site();
    test_adjacent_sites();
    test_xmm_preserved();
    test_sets_filter();
    test_skipped_when_bytes_differ();
    test_table_mismatch();
    test_unsupported_blocks_apply();
    test_largest_stub_fits();
    test_table_load_fixture(argv[1]);
    test_int3_site_via_handler();
    test_trap_unknown_address();
    test_site_of_stub();
    test_report_top_sites();
    test_relocated_next_changed();
    test_table_load_rejects(argv[1]);
    test_fp_scalar_sites();
    test_fp_packed_sites();
    test_fp_tone_curve_end();
    test_fp_scalar_memory_site();
    test_fp_chain_site();
    test_fp_preserves_registers();
    test_fp_knob_off_is_byte_identical();
    test_fp_changed_bytes_refused();
    test_fp_mxcsr_sensitivity();
    puts("isa-stub-test ok");
    return 0;
}
