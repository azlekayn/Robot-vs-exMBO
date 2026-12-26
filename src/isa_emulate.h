/* Emulation of the guest's MOVBE, BMI1 and LZCNT instructions for hosts that lack them (Sandy and
 * Ivy Bridge, #33, #66). Each G3ISA4 record (scripts/isa_rewrite.py) describes one instruction
 * site; a stub calls isa_emulate with the guest's registers. Built with -mgeneral-regs-only and
 * no libc: it runs inside guest code and must leave the XMM/YMM registers untouched.
 *
 * The RCPPS/RSQRTPS/RCPSS/RSQRTSS kinds (#9) are never emulated here: their stubs are emitted as
 * machine code in isa_rewrite.c, because the exact result needs SSE arithmetic and this file must
 * not touch XMM. */
#ifndef EXMBO_ISA_EMULATE_H
#define EXMBO_ISA_EMULATE_H
#include <stdint.h>
#ifndef ABI               /* same as runtime.h, which needs sigjmp_buf (_GNU_SOURCE) */
#define ABI __attribute__((sysv_abi))
#endif

enum { ISA_MOVBE_LOAD = 1, ISA_MOVBE_STORE, ISA_LZCNT, ISA_TZCNT, ISA_ANDN, ISA_BEXTR, ISA_BLSI, ISA_BLSMSK, ISA_BLSR, ISA_VCVTPH2PS, ISA_VCVTPS2PH,
       ISA_RCPPS, ISA_RSQRTPS, ISA_RCPSS, ISA_RSQRTSS };
#define ISA_KIND_FP(kind) ((kind) >= ISA_RCPPS)
/* JMP: a jump at the site. JMP_RELOCATE: shorter than 5 bytes, so the jump also covers the
 * instruction after it, which runs in the stub. JMP_CHAIN: shorter, and the byte the jump takes
 * from the next instruction belongs to another RCP/RSQRT site, so the stub chains into that
 * site's stub. STUB_ONLY: that next site: its stub exists, its bytes are not patched. INT3: a
 * trap, never used for the RCP/RSQRT kinds. UNSUPPORTED: refused when its set is needed. */
enum { ISA_MODE_JMP = 0, ISA_MODE_JMP_RELOCATE, ISA_MODE_INT3, ISA_MODE_UNSUPPORTED, ISA_MODE_JMP_CHAIN, ISA_MODE_STUB_ONLY };
/* How the copied instruction is made to run in the stub. */
enum { ISA_RELOC_VERBATIM = 0, ISA_RELOC_IPREL, ISA_RELOC_JCC8, ISA_RELOC_JMP8, ISA_RELOC_REL32 };
enum { ISA_NO_REG = 0xff, ISA_MEM_NONE = 0, ISA_MEM_DST = 1, ISA_MEM_SRC = 2, ISA_MEM_RIP_RELATIVE = 1 };
typedef struct {                       /* one G3ISA4 record (spec 4.4), as stored in the file */
    uint64_t offset;
    uint8_t length, kind, width, mode, dst, src1, src2, mem_slot, base, index, scale, mem_flags;
    uint8_t reloc_kind, reloc_disp_at, reserved[2];
    int64_t disp;
    uint8_t original[15];
    uint8_t relocated_length;
    uint8_t relocated[15];
    uint8_t reserved2;
} IsaSite;
_Static_assert(sizeof(IsaSite) == 64, "G3ISA4 record");
typedef struct { uint64_t rflags; uint64_t gpr[16]; } IsaRegs;   /* gpr: x86 numbering; gpr[4] = guest rsp */
enum { ISA_CF = 1u << 0, ISA_ZF = 1u << 6, ISA_SF = 1u << 7, ISA_OF = 1u << 11 };
/* Memory operands with mem_flags & ISA_MEM_RIP_RELATIVE address image + disp. */
void isa_emulate_set_image(unsigned char *image);
/* Executes the site's instruction on regs (spec 5.6). */
void ABI isa_emulate(const IsaSite *site, IsaRegs *regs);
/* Flags the instruction defines (the test compares only these). */
uint64_t isa_defined_flags(uint8_t kind);

#endif
