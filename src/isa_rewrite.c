#include "isa_rewrite.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HEADER_BYTES = 72, RECORD_BYTES = 64, MAX_SITES = 1u << 20, JMP_BYTES = 5, ONES_LANES = 8 };

/* ---- SHA-256 (FIPS 180-4), for isa_table_matches ---- */

static uint32_t ror32(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha256_block(uint32_t h[8], const unsigned char *block) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 | (uint32_t)block[4 * i + 2] << 8 |
               block[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (ror32(v[4], 6) ^ ror32(v[4], 11) ^ ror32(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) +
                      k[i] + w[i];
        uint32_t t2 = (ror32(v[0], 2) ^ ror32(v[0], 13) ^ ror32(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) h[i] += v[i];
}

static void sha256(const unsigned char *data, uint64_t size, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint64_t done = 0;
    for (; size - done >= 64; done += 64) sha256_block(h, data + done);
    unsigned char tail[128] = {0};
    size_t rest = (size_t)(size - done), tail_size = rest < 56 ? 64 : 128;
    memcpy(tail, data + done, rest);
    tail[rest] = 0x80;
    for (int i = 0; i < 8; i++) tail[tail_size - 1 - i] = (unsigned char)(size * 8 >> 8 * i);
    for (size_t at = 0; at < tail_size; at += 64) sha256_block(h, tail + at);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---- table ---- */

static uint64_t read_u64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

static uint32_t read_u32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void write_u32(unsigned char *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i);
}

static int register_valid(uint8_t reg) { return reg <= 15 || reg == ISA_NO_REG; }

static int kind_valid(uint8_t kind) { return kind >= ISA_MOVBE_LOAD && kind <= ISA_RSQRTSS; }

/* Bytes a site's patch covers. A short site's 5-byte jmp runs into the instruction after it (or,
 * for a chain, into the next site's first byte). */
static size_t covered_bytes(const IsaSite *s) {
    if (s->mode == ISA_MODE_JMP_RELOCATE) return (size_t)s->length + s->relocated_length;
    if (s->mode == ISA_MODE_JMP_CHAIN) return JMP_BYTES;
    return s->length;
}

/* Field ranges of spec 4.4, plus what the patch writes: a 5-byte jmp needs a 5-byte site (mode 0)
 * or a relocated instruction (mode 1), an int3 site is 4 bytes, and every write stays inside the
 * image. The writer stores scale 0 without a memory operand, else iced's scale (1 when there is
 * no index). RCP/RSQRT records carry their lane count in width (1, 4 or 8) and the source
 * register in src1 (ISA_NO_REG when the source is the memory operand). */
static int record_valid(const IsaSite *s, uint64_t image_size) {
    if (s->length < 3 || s->length > 15 || s->relocated_length > 15) return 0;
    if (!kind_valid(s->kind) || s->mode > ISA_MODE_STUB_ONLY) return 0;
    if (!register_valid(s->dst) || !register_valid(s->src1) || !register_valid(s->src2) || !register_valid(s->base) ||
        !register_valid(s->index) || s->mem_slot > ISA_MEM_SRC)
        return 0;
    if (s->kind <= ISA_BLSR && s->width != 16 && s->width != 32 && s->width != 64) return 0;
    if (ISA_KIND_FP(s->kind) && s->width != 1 && s->width != 4 && s->width != 8) return 0;
    if (s->scale != 1 && s->scale != 2 && s->scale != 4 && s->scale != 8 && !(s->scale == 0 && s->index == ISA_NO_REG))
        return 0;
    if (s->reloc_kind > ISA_RELOC_REL32) return 0;
    /* Only a relocated instruction keeps a copy with a displacement to fix, so its mode is 1. */
    if (s->reloc_kind != ISA_RELOC_VERBATIM) {
        if (s->mode != ISA_MODE_JMP_RELOCATE) return 0;
        if (s->reloc_kind == ISA_RELOC_JCC8 || s->reloc_kind == ISA_RELOC_JMP8) {
            /* A 2-byte short branch: the stub widens it to 6 (jcc) or 5 (jmp) bytes and takes the
             * target from byte 1, so the record carries those two bytes and nothing else. */
            if (s->relocated_length != 2 || s->reloc_disp_at != 1) return 0;
        } else if (s->reloc_disp_at + 4 > s->relocated_length) {
            return 0;                          /* the displacement field leaves the copied bytes */
        }
    }
    if (ISA_KIND_FP(s->kind)) {
        /* RCP/RSQRT writes a vector register. A memory source is either its register (src1) or the
         * memory operand; the stub reads image + disp for a RIP-relative one, so that target must
         * be inside the image. A scalar site merges into src2 (vvvv, or the destination). */
        if (s->dst == ISA_NO_REG) return 0;
        if (s->src1 == ISA_NO_REG) {
            if (s->mem_slot != ISA_MEM_SRC) return 0;
            if ((s->mem_flags & ISA_MEM_RIP_RELATIVE) &&
                (s->disp < 0 || (uint64_t)s->disp + (uint64_t)s->width * 4 > image_size))
                return 0;
        } else if (s->mem_slot != ISA_MEM_NONE) {
            return 0;
        }
        if (s->width == 1 && s->src2 == ISA_NO_REG) return 0;
    }
    if (s->mode == ISA_MODE_JMP && s->length < JMP_BYTES) return 0;
    if (s->mode == ISA_MODE_INT3 && s->length != 4) return 0;
    if (s->mode == ISA_MODE_JMP_RELOCATE &&
        (s->relocated_length == 0 || (size_t)s->length + s->relocated_length < JMP_BYTES))
        return 0;
    if (s->mode == ISA_MODE_JMP_CHAIN && (s->length >= JMP_BYTES || s->relocated_length != 0)) return 0;
    /* A STUB_ONLY site is only entered through its predecessor's chain, which runs its own
     * instruction in the stub and then jumps back past this site: this record carries nothing to
     * relocate. The scanners clear it; a record that still has one is refused (they used to keep
     * it, and the "relocation means JMP_RELOCATE" rule then refused the whole pair). */
    if (s->mode == ISA_MODE_STUB_ONLY && (s->relocated_length != 0 || s->reloc_kind != ISA_RELOC_VERBATIM))
        return 0;
    uint64_t end = covered_bytes(s);
    return s->offset <= image_size && end <= image_size - s->offset;
}

static IsaTable *load_fail(FILE *f, IsaTable *t, const char *reason, const char *path) {
    fprintf(stderr, "ISA: %s%s\n", reason, path ? path : "");
    if (f) fclose(f);
    if (t) {
        free(t->sites);
        free(t->hits);
        free(t);
    }
    return NULL;
}

IsaTable *isa_table_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return load_fail(NULL, NULL, "cannot open rewrite table ", path);
    unsigned char header[HEADER_BYTES];
    if (fread(header, 1, sizeof header, f) != sizeof header || memcmp(header, "G3ISA4\0\0", 8) != 0)
        return load_fail(f, NULL, "not a G3ISA4 table: ", path);
    uint32_t count = read_u32(header + 48);
    if (count > MAX_SITES) return load_fail(f, NULL, "table has too many sites", NULL);
    if (fseek(f, 0, SEEK_END) != 0 || ftell(f) != (long)(HEADER_BYTES + (uint64_t)RECORD_BYTES * count) ||
        fseek(f, HEADER_BYTES, SEEK_SET) != 0)
        return load_fail(f, NULL, "table size does not match its site count", NULL);
    IsaTable *t = calloc(1, sizeof *t);
    if (!t) return load_fail(f, NULL, "out of memory", NULL);
    t->sites = calloc(count ? count : 1, sizeof *t->sites);
    t->hits = calloc(count ? count : 1, sizeof *t->hits);
    if (!t->sites || !t->hits) return load_fail(f, t, "out of memory", NULL);
    if (fread(t->sites, sizeof *t->sites, count, f) != count) return load_fail(f, t, "cannot read table ", path);
    fclose(f);
    t->count = count;
    t->unsupported = read_u32(header + 52);
    t->candidates = read_u32(header + 56);
    t->data = read_u32(header + 60);
    t->unproven = read_u32(header + 64);
    t->image_size = read_u64(header + 8);
    memcpy(t->sha256, header + 16, sizeof t->sha256);
    for (uint32_t i = 0; i < count; i++) {
        if (i > 0 && t->sites[i].offset <= t->sites[i - 1].offset)
            return load_fail(NULL, t, "table records are not sorted", NULL);
        if (!record_valid(&t->sites[i], t->image_size)) {
            char reason[48];
            snprintf(reason, sizeof reason, "invalid table record %u", i);
            return load_fail(NULL, t, reason, NULL);
        }
        if (ISA_KIND_FP(t->sites[i].kind)) {
            if (t->sites[i].mode == ISA_MODE_UNSUPPORTED) t->fp_unsupported++;
            else t->fp_live++;
        }
    }
    /* Census (#9): the scanner counts every RCP/RSQRT encoding it saw in an executable segment
     * (header + 56), how many of them its function table proves are data (+ 60) and how many it
     * cannot prove either way (+ 64, outside every FDE). Every one of them is then a live site, an
     * unsupported site, data or unproven; a site missing from all of them would keep the host's
     * approximation without anyone noticing, so the table is refused instead. A non-zero
     * `unproven` keeps the probe from advertising exact FP. */
    if ((uint64_t)t->fp_live + t->fp_unsupported + t->data + t->unproven != t->candidates)
        return load_fail(NULL, t, "table census does not add up: every RCP/RSQRT encoding must be a site, unsupported, data or unproven", NULL);
    return t;
}

int isa_table_matches(const IsaTable *t, const unsigned char *image, uint64_t size) {
    if (size != t->image_size) return 1;
    uint8_t digest[32];
    sha256(image, size, digest);
    return memcmp(digest, t->sha256, sizeof digest) != 0;
}

size_t isa_stub_area_size(const IsaTable *t) { return (size_t)t->count * ISA_STUB_BYTES; }

unsigned isa_site_set(const IsaSite *s) {
    switch (s->kind) {
    case ISA_MOVBE_LOAD: case ISA_MOVBE_STORE: return CPU_SET_MOVBE;
    case ISA_LZCNT: return CPU_SET_LZCNT;
    case ISA_TZCNT: case ISA_ANDN: case ISA_BEXTR: case ISA_BLSI: case ISA_BLSMSK: case ISA_BLSR: return CPU_SET_BMI1;
    case ISA_VCVTPH2PS: case ISA_VCVTPS2PH: return CPU_SET_F16C;
    case ISA_RCPPS: case ISA_RSQRTPS: case ISA_RCPSS: case ISA_RSQRTSS: return CPU_SET_FPEXACT;
    default: return 0;
    }
}

/* ---- stub emission (spec 5.5) ---- */

static void emit_u8(unsigned char **p, uint8_t v) { *(*p)++ = v; }
static void emit_u32(unsigned char **p, uint32_t v) { for (int i = 0; i < 4; i++) emit_u8(p, (uint8_t)(v >> 8 * i)); }
static void emit_u64(unsigned char **p, uint64_t v) { for (int i = 0; i < 8; i++) emit_u8(p, (uint8_t)(v >> 8 * i)); }
static void emit_bytes(unsigned char **p, const uint8_t *bytes, size_t n) {
    memcpy(*p, bytes, n);
    *p += n;
}

/* mov [rsp+disp8], reg (opcode 89) or mov reg, [rsp+disp8] (opcode 8B): REX.W(.R) modrm(01 reg 100) SIB 24. */
static void emit_rsp_mov(unsigned char **p, uint8_t opcode, int reg, uint8_t disp) {
    emit_u8(p, reg >= 8 ? 0x4c : 0x48);
    emit_u8(p, opcode);
    emit_u8(p, (uint8_t)(0x44 | (reg & 7) << 3));
    emit_u8(p, 0x24);
    emit_u8(p, disp);
}
static void emit_mov_store(unsigned char **p, int reg, uint8_t disp) { emit_rsp_mov(p, 0x89, reg, disp); }
static void emit_mov_load(unsigned char **p, int reg, uint8_t disp) { emit_rsp_mov(p, 0x8b, reg, disp); }

/* rel32 from the byte after a jmp ending at `next` to `target`; 0 when it does not fit. */
static int rel32_to(const unsigned char *next, const unsigned char *target, int32_t *rel) {
    int64_t delta = (int64_t)((intptr_t)target - (intptr_t)next);
    if (delta < INT32_MIN || delta > INT32_MAX) return 0;
    *rel = (int32_t)delta;
    return 1;
}

/* ---- one SSE/AVX instruction in a stub (#9) ---- */

/* ModRM, SIB and displacement of one operand: a register when `rm` >= 0, else the site's memory
 * operand. The caller puts rex_b/rex_x into its REX or VEX prefix. A RIP-relative operand keeps
 * its absolute guest offset in `disp` and is patched once the instruction's end is known. */
typedef struct { uint8_t modrm, sib, rex_b, rex_x, has_sib, disp_bytes, riprel; int32_t disp; } MemEnc;

static MemEnc encode_operand(const IsaSite *s, int reg, int rm) {
    MemEnc m;
    memset(&m, 0, sizeof m);
    if (rm >= 0) {                                      /* register form: mod 11 */
        m.modrm = (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7));
        m.rex_b = (uint8_t)(rm >= 8);
        return m;
    }
    int base = s->base == ISA_NO_REG ? -1 : s->base;
    int index = s->index == ISA_NO_REG ? -1 : s->index;
    int32_t disp = (int32_t)s->disp;
    int mod = 0, rm_field = 4;
    m.disp = disp;
    if (s->mem_flags & ISA_MEM_RIP_RELATIVE) {          /* mod 00, r/m 101: disp32 from the end */
        m.riprel = 1;
        m.disp_bytes = 4;
        m.modrm = (uint8_t)((reg & 7) << 3 | 5);
        return m;
    }
    if (base < 0 && index < 0) {                        /* absolute [disp32]: SIB, base 101, no index */
        m.has_sib = 1;
        m.sib = 0x25;
        m.disp_bytes = 4;
    } else if (index < 0 && (base & 7) != 4) {          /* no SIB needed (rsp and r12 need one) */
        rm_field = base & 7;
        m.rex_b = (uint8_t)(base >= 8);
        if (disp == 0 && (base & 7) != 5) mod = 0;       /* rbp and r13 need a displacement */
        else if (disp >= -128 && disp <= 127) { mod = 1; m.disp_bytes = 1; }
        else { mod = 2; m.disp_bytes = 4; }
    } else {
        m.has_sib = 1;
        rm_field = 4;
        int scale = s->scale == 8 ? 3 : s->scale == 4 ? 2 : s->scale == 2 ? 1 : 0;
        int idx = index < 0 ? 4 : (index & 7);
        m.rex_x = (uint8_t)(index >= 8);
        m.sib = (uint8_t)(scale << 6 | idx << 3 | (base < 0 ? 5 : base & 7));
        m.rex_b = (uint8_t)(base >= 8);
        if (base < 0) { mod = 0; m.disp_bytes = 4; }
        else if (disp == 0 && (base & 7) != 5) mod = 0;
        else if (disp >= -128 && disp <= 127) { mod = 1; m.disp_bytes = 1; }
        else { mod = 2; m.disp_bytes = 4; }
    }
    m.modrm = (uint8_t)(mod << 6 | (reg & 7) << 3 | rm_field);
    return m;
}

/* Emits one SSE (legacy: pp 0 = no prefix, 2 = F3) or AVX instruction with a single opcode byte.
 * `vvvv` is the VEX source register (15 for "unused"; legacy instructions ignore it). Addresses
 * are guest offsets: `image` is the loaded image, `base`/`at` the stub's buffer and address.
 * `failed` is set when a RIP-relative displacement does not fit rel32 (the loader bound the
 * site's target to the image and the stub area sits next to it, so this cannot happen; the
 * caller refuses the stub rather than run a wrong address). */
static void emit_xmm(unsigned char **p, const unsigned char *base, const unsigned char *at,
                     const unsigned char *image, const IsaSite *s,
                     int vex, int pp, int L, uint8_t opcode, int vvvv, int reg, int rm, int *failed) {
    MemEnc m = encode_operand(s, reg, rm);
    if (!vex) {
        if (pp == 2) emit_u8(p, 0xf3);
        uint8_t rex = (uint8_t)(0x40 | (reg >= 8 ? 0x44 : 0) | (m.rex_x ? 0x42 : 0) | (m.rex_b ? 0x41 : 0));
        if (rex != 0x40) emit_u8(p, rex);
        emit_u8(p, 0x0f);
        emit_u8(p, opcode);
    } else {
        emit_u8(p, 0xc4);                               /* three-byte VEX, 0F map, W = 0 */
        emit_u8(p, (uint8_t)((reg < 8 ? 0x80 : 0) | (m.rex_x ? 0 : 0x40) | (m.rex_b ? 0 : 0x20) | 0x01));
        /* A register source is stored inverted; "no source" (ISA_NO_REG) is the raw 1111b the
         * manuals name, which is why register 15 stays expressible. */
        emit_u8(p, (uint8_t)(((vvvv == ISA_NO_REG ? 0xf : ~vvvv & 0xf) << 3) | (L ? 4 : 0) | pp));
        emit_u8(p, opcode);
    }
    emit_u8(p, m.modrm);
    if (m.has_sib) emit_u8(p, m.sib);
    for (int i = 0; i < m.disp_bytes; i++) emit_u8(p, (uint8_t)((uint32_t)m.disp >> 8 * i));
    if (m.riprel) {
        int64_t end = (int64_t)(uintptr_t)at + (int64_t)(*p - base);
        int64_t target = (int64_t)(uintptr_t)image + (int64_t)m.disp;
        int64_t rel = target - end;
        if (rel < INT32_MIN || rel > INT32_MAX) {
            *failed = 1;                       /* the stub cannot name this address */
            rel = 0;
        }
        write_u32(*p - 4, (uint32_t)(int32_t)rel);
    }
}

/* The instruction moved into a stub: copied bytes with their displacement fixed, or a short branch
 * widened to a near one. Returns 0 when it cannot be expressed there. */
static size_t emit_relocated(unsigned char **p, const unsigned char *base, const unsigned char *at,
                             const IsaSite *s, const unsigned char *image) {
    const unsigned char *succ = image + s->offset + s->length;   /* where the copy would run */
    int64_t copy_at = (int64_t)(uintptr_t)at + (int64_t)(*p - base);
    if (s->reloc_kind == ISA_RELOC_JCC8 || s->reloc_kind == ISA_RELOC_JMP8) {
        int8_t old = (int8_t)s->relocated[s->reloc_disp_at];
        int64_t target = (int64_t)(uintptr_t)succ + s->relocated_length + old;
        size_t len = s->reloc_kind == ISA_RELOC_JCC8 ? 6 : 5;
        int64_t rel = target - (copy_at + (int64_t)len);
        if (rel < INT32_MIN || rel > INT32_MAX) return 0;
        unsigned char *q = *p;
        if (s->reloc_kind == ISA_RELOC_JCC8) { emit_u8(&q, 0x0f); emit_u8(&q, (uint8_t)(0x80 | (s->relocated[0] & 0x0f))); }
        else emit_u8(&q, 0xe9);
        emit_u32(&q, (uint32_t)(int32_t)rel);
        *p += len;
        return len;
    }
    memcpy(*p, s->relocated, s->relocated_length);
    *p += s->relocated_length;
    if (s->reloc_kind == ISA_RELOC_IPREL || s->reloc_kind == ISA_RELOC_REL32) {
        int32_t old = (int32_t)read_u32(s->relocated + s->reloc_disp_at);
        int64_t target = (int64_t)(uintptr_t)succ + s->relocated_length + old;
        int64_t rel = target - (copy_at + (int64_t)s->relocated_length);
        if (rel < INT32_MIN || rel > INT32_MAX) return 0;
        write_u32(*p - s->relocated_length + s->reloc_disp_at, (uint32_t)(int32_t)rel);
    }
    return s->relocated_length;
}

/* The replacement for one RCP/RSQRT site (#9). The guest's approximations differ between Intel and
 * AMD in the low mantissa bits; 1/x and 1/sqrt(x) built from correctly rounded DIV and SQRT do not
 * differ anywhere. The result is then cut to 12 fraction bits, so it is the same estimate on every
 * host and still an ESTIMATE: the guest refines it with a Newton step written for one, and that
 * step on an already exact 1/x can round up, which makes d * (1/d) 1 + 2^-23. The game's tone
 * curve takes pow(1 - d * (1/d), g) of that, stores the NaN as 0 and draws every bright pixel of
 * the stage black. A seed cut towards zero does not overshoot there, as the hardware's do not.
 * The specials come out the same under the pinned MXCSR (0x9fc0) and pass the cut unchanged:
 * 1/0 = +inf, 1/-0 = -inf, 1/sqrt(negative) = the quiet NaN. */
static size_t emit_fp_stub(unsigned char *code, const unsigned char *at, const IsaSite *s,
                           unsigned char *image, const unsigned char *chain) {
    static const uint8_t lea_rsp_down[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0xff, 0xff, 0xff};
    static const uint8_t lea_rsp_up[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0x01, 0x00, 0x00};
    static const uint32_t ones[ONES_LANES] = {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u,
                                              0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u};
    uint32_t mask[ONES_LANES];
    for (int i = 0; i < ONES_LANES; i++) mask[i] = ISA_FP_ESTIMATE_MASK;
    unsigned char *p = code;
    int vex = s->original[0] == 0xc4 || s->original[0] == 0xc5;
    int L = s->width == 8;                      /* 256-bit lanes */
    int scalar = s->width == 1;
    int dst = s->dst, src = s->src1 == ISA_NO_REG ? -1 : s->src1;
    int rsqrt = s->kind == ISA_RSQRTPS || s->kind == ISA_RSQRTSS;
    int pp = scalar ? 2 : 0;                    /* F3 for the scalar forms, none for the packed */
    int scratch = 15;                           /* a vector the site does not use, saved below */
    while (scratch >= 0 && (scratch == dst || scratch == src || scratch == s->src2)) scratch--;
    if (scratch < 0) return 0;
    IsaSite addr;
    memset(&addr, 0, sizeof addr);
    addr.base = 4;                              /* [rsp], the red-zone-safe save slot */
    addr.index = ISA_NO_REG;
    addr.mem_slot = ISA_MEM_SRC;
    IsaSite at_ones = addr;                     /* [rip + the one-float table at the stub's end] */
    at_ones.mem_flags = ISA_MEM_RIP_RELATIVE;
    at_ones.disp = (int64_t)((intptr_t)(at + ISA_STUB_ONESHIFT) - (intptr_t)image);
    IsaSite at_mask = at_ones;                  /* the estimate mask, just before the ones */
    at_mask.disp = (int64_t)((intptr_t)(at + ISA_STUB_MASKSHIFT) - (intptr_t)image);
    int save_l = vex ? 1 : 0;                   /* a VEX write clears bits 255:128 of the scratch */
    int failed = 0;

    /* lea rsp,[rsp-0x100] keeps every write below the guest's red zone, as the general stubs do. */
    emit_bytes(&p, lea_rsp_down, sizeof lea_rsp_down);
    emit_xmm(&p, code, at, image, &addr, vex, 0, save_l, 0x11, ISA_NO_REG, scratch, -1, &failed);       /* save scratch */
    emit_xmm(&p, code, at, image, &at_ones, vex, 0, L, 0x28, ISA_NO_REG, scratch, -1, &failed);         /* scratch = 1.0f */
    if (rsqrt) {
        emit_xmm(&p, code, at, image, s, vex, pp, L, 0x51, scalar ? s->src2 : ISA_NO_REG, dst, src, &failed);   /* sqrt(src) */
        emit_xmm(&p, code, at, image, s, vex, pp, L, 0x5e, vex ? scratch : ISA_NO_REG, scratch, dst, &failed);  /* 1.0 / sqrt */
    } else {
        emit_xmm(&p, code, at, image, s, vex, pp, L, 0x5e, vex ? scratch : ISA_NO_REG, scratch, src, &failed);  /* 1.0 / src */
    }
    emit_xmm(&p, code, at, image, &at_mask, vex, 0, L, 0x54, vex ? scratch : ISA_NO_REG, scratch, -1, &failed);  /* cut to an estimate */
    if (scalar) {                              /* low lane only, upper 96 bits as the site leaves them */
        emit_xmm(&p, code, at, image, s, vex, 2, 0, 0x10, vex ? s->src2 : ISA_NO_REG, dst, scratch, &failed);
    } else {
        emit_xmm(&p, code, at, image, s, vex, 0, L, 0x28, ISA_NO_REG, dst, scratch, &failed);              /* dst = result */
    }
    emit_xmm(&p, code, at, image, &addr, vex, 0, save_l, 0x10, ISA_NO_REG, scratch, -1, &failed);       /* restore scratch */
    emit_bytes(&p, lea_rsp_up, sizeof lea_rsp_up);
    memcpy(code + ISA_STUB_MASKSHIFT, mask, sizeof mask);
    memcpy(code + ISA_STUB_ONESHIFT, ones, sizeof ones);
    if (chain) {
        int32_t rel;
        if (!rel32_to(at + (p - code) + JMP_BYTES, chain, &rel)) return 0;
        emit_u8(&p, 0xe9);
        emit_u32(&p, (uint32_t)rel);
    } else {
        if (s->mode == ISA_MODE_JMP_RELOCATE && !emit_relocated(&p, code, at, s, image)) return 0;
        const unsigned char *back = image + s->offset + covered_bytes(s);
        int32_t rel;
        if (!rel32_to(at + (p - code) + JMP_BYTES, back, &rel)) return 0;
        emit_u8(&p, 0xe9);
        emit_u32(&p, (uint32_t)rel);
    }
    /* The code has to end before the constants at the stub's end (the whole stub must still
     * fit ISA_STUB_BYTES): checked once the tail is emitted, not before it. */
    if (failed || (size_t)(p - code) > ISA_STUB_MASKSHIFT) return 0;
    return (size_t)(p - code);
}

/* Writes the stub for `s` into `code` (laid out to run at `at`). Returns its size, or 0 when the
 * jmp back is out of rel32 range. `chain` is the stub a JMP_CHAIN site continues into. */
static size_t emit_stub(unsigned char *code, const unsigned char *at, const IsaSite *s, uint64_t *hit,
                        unsigned char *image, const unsigned char *chain) {
    static const uint8_t lea_rsp_down[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0xff, 0xff, 0xff};   /* lea rsp,[rsp-0x100] */
    static const uint8_t lea_rax_rsp_up[] = {0x48, 0x8d, 0x84, 0x24, 0x00, 0x01, 0x00, 0x00}; /* lea rax,[rsp+0x100] */
    static const uint8_t lea_rsp_up[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0x01, 0x00, 0x00};     /* lea rsp,[rsp+0x100] */
    if (ISA_KIND_FP(s->kind)) return emit_fp_stub(code, at, s, image, chain);
    unsigned char *p = code;
    emit_bytes(&p, lea_rsp_down, sizeof lea_rsp_down);
    for (int reg = 0; reg < 16; reg++)
        if (reg != 4) emit_mov_store(&p, reg, (uint8_t)(8 * reg));
    emit_bytes(&p, lea_rax_rsp_up, sizeof lea_rax_rsp_up);
    emit_mov_store(&p, 0, 8 * 4);                                   /* gpr[4] = guest rsp */
    emit_u8(&p, 0x9c);                                              /* pushfq: rsp = IsaRegs* */
    emit_bytes(&p, (const uint8_t[]){0x48, 0xb8}, 2);               /* mov rax, &hits[i] */
    emit_u64(&p, (uint64_t)(uintptr_t)hit);
    emit_bytes(&p, (const uint8_t[]){0x48, 0xff, 0x00}, 3);         /* inc qword [rax] */
    emit_bytes(&p, (const uint8_t[]){0x48, 0x89, 0xe5}, 3);         /* mov rbp, rsp */
    emit_bytes(&p, (const uint8_t[]){0x48, 0x83, 0xe4, 0xf0}, 4);   /* and rsp, -16 */
    emit_bytes(&p, (const uint8_t[]){0x48, 0xbf}, 2);               /* mov rdi, site */
    emit_u64(&p, (uint64_t)(uintptr_t)s);
    emit_bytes(&p, (const uint8_t[]){0x48, 0x89, 0xee}, 3);         /* mov rsi, rbp */
    emit_bytes(&p, (const uint8_t[]){0x48, 0xb8}, 2);               /* mov rax, isa_emulate */
    emit_u64(&p, (uint64_t)(uintptr_t)isa_emulate);
    emit_bytes(&p, (const uint8_t[]){0xff, 0xd0}, 2);               /* call rax */
    emit_bytes(&p, (const uint8_t[]){0x48, 0x89, 0xec}, 3);         /* mov rsp, rbp */
    emit_u8(&p, 0x9d);                                              /* popfq: rsp = &gpr[0] */
    for (int reg = 0; reg < 16; reg++)
        if (reg != 4) emit_mov_load(&p, reg, (uint8_t)(8 * reg));
    emit_bytes(&p, lea_rsp_up, sizeof lea_rsp_up);
    if (s->mode == ISA_MODE_JMP_RELOCATE && !emit_relocated(&p, code, at, s, image)) return 0;
    const unsigned char *back = image + s->offset + covered_bytes(s);
    int32_t rel;
    if (!rel32_to(at + (p - code) + JMP_BYTES, back, &rel)) return 0;
    emit_u8(&p, 0xe9);
    emit_u32(&p, (uint32_t)rel);
    return (size_t)(p - code);
}

/* Site bytes of spec 4.3. */
static void patch_site(unsigned char *site, const IsaSite *s, int32_t rel) {
    if (s->mode == ISA_MODE_INT3) {
        site[0] = 0xcc;
        return;
    }
    unsigned char *p = site;
    emit_u8(&p, 0xe9);
    emit_u32(&p, (uint32_t)rel);
    memset(p, 0x90, covered_bytes(s) - JMP_BYTES);
}

IsaReport isa_rewrite_apply(IsaTable *t, unsigned char *image, unsigned char *stubs, unsigned sets) {
    IsaReport report = {0};
    t->image = image;
    t->stubs = stubs;
    isa_emulate_set_image(image);
    for (uint32_t i = 0; i < t->count; i++)
        if (t->sites[i].mode == ISA_MODE_UNSUPPORTED && (isa_site_set(&t->sites[i]) & sets)) report.unsupported_needed++;
    if (report.unsupported_needed) return report;
    for (uint32_t i = 0; i < t->count; i++) {
        const IsaSite *s = &t->sites[i];
        if (s->mode == ISA_MODE_UNSUPPORTED || !(isa_site_set(s) & sets)) continue;
        unsigned char *site = image + s->offset;
        const int fp = ISA_KIND_FP(s->kind);
        if (fp) report.fp_total++;
        /* A STUB_ONLY site's first bytes are part of its predecessor's jump by design. */
        if (s->mode != ISA_MODE_STUB_ONLY && memcmp(site, s->original, s->length) != 0) {
            if (fp) {
                /* Never leave an RCP/RSQRT site approximate: a patch or hook changed its bytes. */
                fprintf(stderr, "ISA: RCP/RSQRT site 0x%llx %s: bytes changed, refusing to run\n",
                        (unsigned long long)s->offset, isa_kind_name(s->kind));
                report.mismatch++;
            } else {
                fprintf(stderr, "ISA: site 0x%llx %s skipped: bytes changed\n", (unsigned long long)s->offset,
                        isa_kind_name(s->kind));
                report.skipped++;
            }
            continue;
        }
        if (s->mode == ISA_MODE_JMP_RELOCATE && memcmp(site + s->length, s->relocated, s->relocated_length) != 0) {
            if (fp) {
                fprintf(stderr, "ISA: RCP/RSQRT site 0x%llx %s: next instruction changed, refusing to run\n",
                        (unsigned long long)s->offset, isa_kind_name(s->kind));
                report.mismatch++;
                continue;
            }
            /* A patch or hook changed the instruction the jmp would cover: the stub would run the old copy. */
            fprintf(stderr, "ISA: site 0x%llx %s: next instruction changed, int3 fallback\n",
                    (unsigned long long)s->offset, isa_kind_name(s->kind));
            t->sites[i].mode = ISA_MODE_INT3;
        }
        if (s->mode == ISA_MODE_INT3) {
            patch_site(site, s, 0);
            report.int3++;
            report.rewritten++;
            continue;
        }
        unsigned char *stub = stubs + (size_t)i * ISA_STUB_BYTES;
        unsigned char code[2 * ISA_STUB_BYTES];
        const unsigned char *chain = NULL;
        if (s->mode == ISA_MODE_JMP_CHAIN) {
            if (i + 1 >= t->count || t->sites[i + 1].mode != ISA_MODE_STUB_ONLY ||
                t->sites[i + 1].offset != s->offset + s->length) {
                fprintf(stderr, "ISA: site 0x%llx %s: bad chain, refusing to run\n", (unsigned long long)s->offset,
                        isa_kind_name(s->kind));
                report.mismatch++;
                continue;
            }
            chain = stubs + (size_t)(i + 1) * ISA_STUB_BYTES;
        }
        int32_t rel = 0;
        const int patched = s->mode != ISA_MODE_STUB_ONLY;
        if (patched && !rel32_to(site + JMP_BYTES, stub, &rel)) {
            fprintf(stderr, "ISA: site 0x%llx out of rel32 range\n", (unsigned long long)s->offset);
            report.skipped++;
            continue;
        }
        size_t size = emit_stub(code, stub, s, &t->hits[i], image, chain);
        if (size == 0) {
            fprintf(stderr, "ISA: stub for site 0x%llx does not fit\n", (unsigned long long)s->offset);
            report.skipped++;
            continue;
        }
        if (size > ISA_STUB_BYTES) {
            fprintf(stderr, "ISA: stub for site 0x%llx exceeds %d bytes, site skipped\n",
                    (unsigned long long)s->offset, ISA_STUB_BYTES);
            report.skipped++;
            continue;
        }
        memcpy(stub, code, size);
        /* An RCP/RSQRT stub keeps its constants (mask, then ones) past its code, at the end of the
         * slot: they are part of the stub, so they are copied too. */
        if (fp) memcpy(stub + ISA_STUB_MASKSHIFT, code + ISA_STUB_MASKSHIFT, ISA_STUB_BYTES - ISA_STUB_MASKSHIFT);
        if (patched) patch_site(site, s, rel);
        if (fp) report.fp++;
        if (s->mode == ISA_MODE_JMP) report.jmp++;
        else if (s->mode == ISA_MODE_JMP_RELOCATE) report.relocated++;
        else if (s->mode == ISA_MODE_JMP_CHAIN) report.chained++;
        else report.stub_only++;
        report.rewritten++;
    }
    return report;
}

/* ---- int3 trap, stub lookup, report ---- */

int isa_rewrite_trap(IsaTable *t, uintptr_t address, IsaRegs *regs, uintptr_t *next_rip) {
    if (!t || !t->image || address < (uintptr_t)t->image) return 0;
    uint64_t offset = address - (uintptr_t)t->image;
    uint32_t lo = 0, hi = t->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t->sites[mid].offset < offset) lo = mid + 1;
        else hi = mid;
    }
    if (lo == t->count || t->sites[lo].offset != offset) return 0;
    if (t->sites[lo].mode != ISA_MODE_INT3 || *(const unsigned char *)address != 0xcc) return 0;
    isa_emulate(&t->sites[lo], regs);
    t->hits[lo]++;
    *next_rip = address + t->sites[lo].length;
    return 1;
}

int isa_rewrite_site_of_stub(const IsaTable *t, uintptr_t rip) {
    if (!t || !t->stubs || rip < (uintptr_t)t->stubs) return -1;
    uintptr_t at = rip - (uintptr_t)t->stubs;
    return at < isa_stub_area_size(t) ? (int)(at / ISA_STUB_BYTES) : -1;
}

const char *isa_kind_name(uint8_t kind) {
    static const char *const names[] = {"?",      "movbe",  "movbe",   "lzcnt", "tzcnt", "andn",     "bextr", "blsi",
                                        "blsmsk", "blsr",   "vcvtph2ps", "vcvtps2ph", "rcpps", "rsqrtps", "rcpss",
                                        "rsqrtss"};
    return kind < sizeof names / sizeof names[0] ? names[kind] : "?";
}

/* Report order: more hits first, then lower offset. */
static int ranks_before(const IsaTable *t, uint32_t a, uint32_t b) {
    return t->hits[a] > t->hits[b] || (t->hits[a] == t->hits[b] && t->sites[a].offset < t->sites[b].offset);
}

void isa_rewrite_report(const IsaTable *t, FILE *out) {
    fprintf(out, "ISA: most executed sites:\n");
    int64_t prev = -1;   /* last printed site; each pass takes the best one ranked after it */
    for (int line = 0; line < 10; line++) {
        int64_t best = -1;
        for (uint32_t i = 0; i < t->count; i++) {
            if (t->hits[i] == 0 || (prev >= 0 && !ranks_before(t, (uint32_t)prev, i))) continue;
            if (best < 0 || ranks_before(t, i, (uint32_t)best)) best = i;
        }
        if (best < 0) return;
        fprintf(out, "  0x%llx %s %llu\n", (unsigned long long)t->sites[best].offset,
                isa_kind_name(t->sites[best].kind), (unsigned long long)t->hits[best]);
        prev = best;
    }
}
