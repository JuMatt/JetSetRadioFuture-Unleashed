/*
 * recomp_regs.h -- the guest's registers in one thread-local block
 * (RECOMP_REGS_BLOCK: Android, see port/CMakeLists.txt).
 *
 * Each register is a thread-local variable of its own everywhere else. In an
 * executable that costs nothing: the linker knows every one's distance from
 * the thread pointer. The Android engine is a shared library that Java loads,
 * and there each thread-local variable's address is asked of the dynamic
 * linker at run time (a TLS descriptor: a call through a pointer to a
 * resolver that looks the module up in the thread's table) -- once per
 * variable per function. 0.6.10's libmain.so held some 91,000 of those calls
 * for the registers, ten a function, and the resolver alone was a fifth of the
 * game's own work in 99th Street. In one block it is one a function: 8,773.
 * (The sound registers' path keeps its own, recomp_p32 and the like in
 * recomp_types.h: 184,000 of them, hardly ever run.)
 *
 * In one variable there is one address to ask for, and the rest is offsets.
 * The names stay: g_eax and the others are macros onto the block's fields.
 * The fields are called r_*, because the generated code's own names for the
 * registers (eax, esp...) are macros too.
 *
 * The generated code's header (recomp_types.h) declares the variables; with
 * the block on, port/CMakeLists.txt compiles against a copy without those
 * declarations that includes this instead.
 */
#ifndef RECOMP_REGS_H
#define RECOMP_REGS_H
#if defined(RECOMP_REGS_BLOCK)

#include <stdint.h>

/* As in xbox_memory_layout.h and recomp_types.h, whichever comes first. */
#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif
#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif

struct RecompRegs {
    /* The first cache line: what nearly every function touches. */
    uint32_t  r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;
    uint32_t  r_seh_ebp, r_fs_base;
    int       r_fp_top, r_fp_cmp, r_df;
    uint32_t  r_eflags, r_mxcsr;
    uint16_t  r_fp_control_word, r_fp_cc;
    double    r_fp_stack[8];
    RecompXmm r_xmm[8];
    RecompMmx r_mm[8];
};
extern __thread struct RecompRegs g_recomp_regs __attribute__((aligned(64)));

#define g_eax             (g_recomp_regs.r_eax)
#define g_ecx             (g_recomp_regs.r_ecx)
#define g_edx             (g_recomp_regs.r_edx)
#define g_esp             (g_recomp_regs.r_esp)
#define g_ebx             (g_recomp_regs.r_ebx)
#define g_esi             (g_recomp_regs.r_esi)
#define g_edi             (g_recomp_regs.r_edi)
#define g_ebp             (g_recomp_regs.r_ebp)
#define g_seh_ebp         (g_recomp_regs.r_seh_ebp)
#define g_fs_base         (g_recomp_regs.r_fs_base)
#define g_fp_top          (g_recomp_regs.r_fp_top)
#define g_fp_cmp          (g_recomp_regs.r_fp_cmp)
#define g_df              (g_recomp_regs.r_df)
#define g_eflags          (g_recomp_regs.r_eflags)
#define g_mxcsr           (g_recomp_regs.r_mxcsr)
#define g_fp_control_word (g_recomp_regs.r_fp_control_word)
#define g_fp_cc           (g_recomp_regs.r_fp_cc)
#define g_fp_stack        (g_recomp_regs.r_fp_stack)
#define g_xmm0            (g_recomp_regs.r_xmm[0])
#define g_xmm1            (g_recomp_regs.r_xmm[1])
#define g_xmm2            (g_recomp_regs.r_xmm[2])
#define g_xmm3            (g_recomp_regs.r_xmm[3])
#define g_xmm4            (g_recomp_regs.r_xmm[4])
#define g_xmm5            (g_recomp_regs.r_xmm[5])
#define g_xmm6            (g_recomp_regs.r_xmm[6])
#define g_xmm7            (g_recomp_regs.r_xmm[7])
#define g_mm0             (g_recomp_regs.r_mm[0])
#define g_mm1             (g_recomp_regs.r_mm[1])
#define g_mm2             (g_recomp_regs.r_mm[2])
#define g_mm3             (g_recomp_regs.r_mm[3])
#define g_mm4             (g_recomp_regs.r_mm[4])
#define g_mm5             (g_recomp_regs.r_mm[5])
#define g_mm6             (g_recomp_regs.r_mm[6])
#define g_mm7             (g_recomp_regs.r_mm[7])

#endif /* RECOMP_REGS_BLOCK */
#endif /* RECOMP_REGS_H */
