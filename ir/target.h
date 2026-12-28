/* target.h : one source of truth for the target data model.
 *
 * The pointer-width axis is a single fact, SKJ_LP64 (1 for the 64-bit guests,
 * 0 for the 32-bit ones), and every width fact derives from it here, so no tool
 * re-derives pointer size or re-spells "is this LP64". Before this header the
 * same choice lived in three parallel families (cc's CC_LP64, pascal's PC_LP64,
 * kobold's KP_LP64), plus an X86_BITS==64 proxy in the KPM reader; a mismatch
 * between them read a pointer at the wrong width.
 *
 * Width is NOT an independent opt-in: it DERIVES from the instruction-set
 * selector, so selecting a 64-bit ISA makes the tool LP64 and selecting a
 * 32-bit ISA makes it ILP32. That makes a width mismatch impossible to build:
 * a tool can no longer name the x86-64 backend yet stay ILP32 and then reject
 * the LP64 modules it is handed (the bug that bit skj-kp-jit). A tool may still
 * pass -DSKJ_LP64 explicitly, but a value that contradicts the ISA is a compile
 * error (the checks below).
 *
 * The 64-bit ISAs are x86-64 (X86_BITS==64) and AArch64; the 32-bit ISAs are
 * x86-32 (X86_BITS==32), RISC-V RV32 (CC_RISCV), ColdFire/m68k (CC_M68K), and
 * MIPS (CC_MIPS). AArch64 is named by CC_ARM64 in the cc and Excelsior tools;
 * the scheme/pascal arm64 tools select it by compiling backend/arm64_emit.c
 * (which asserts LP64 itself) and pass -DSKJ_LP64=1.
 *
 * AArch64 is always LP64 in this tree (there is no ILP32 arm64 build), so the
 * arm64 selector uses a uniform 64-bit integer-register home unconditionally
 * (INT_HOME_X in backend/arm64_select.c) rather than a per-build opt-in. Width
 * there derives from the ISA selector (CC_ARM64) like every other target.
 *
 * Width is now one fact among a parametric set, not the lone SKJ_LP64 boolean.
 * SKJ_LP64 stays the width-class input for the flat 32/64-bit targets (its
 * derivation handles the selector, freestanding, and override cases), and the
 * full fact set (SKJ_INT_BYTES, SKJ_ALU_BYTES, SKJ_ADDR_BYTES, and the rest)
 * derives from it in the parametric descriptor at the end of this header. A
 * future target whose int, pointer, and long are three different widths
 * predefines those facts in an ISA profile instead; see that block and the
 * PLAN.md target roadmap.
 */

#ifndef SKJ_TARGET_H
#define SKJ_TARGET_H

/* A tool that selects an instruction set names it with one of these; code with
   no ISA selector (a native-unit glue object, the freestanding guest runtime)
   is compiled by the target's own C compiler, so its pointer width is that
   compiler's data model. */
#if defined(X86_BITS) || defined(CC_ARM64) || defined(CC_RISCV) \
    || defined(CC_RISCV64) || defined(CC_M68K) || defined(CC_MIPS) \
    || defined(CC_ARM32) || defined(CC_TMS9995) || defined(CC_WASM)
#  define SKJ_HAVE_ISA_SELECTOR 1
#else
#  define SKJ_HAVE_ISA_SELECTOR 0
#endif

/* Derive the width (unless a tool set it explicitly).

   With an ISA selector a 64-bit ISA is LP64 and everything else is ILP32.

   With no selector there are two cases, told apart by KP_FREESTANDING. A
   native-unit glue object and the freestanding guest runtime are compiled by
   the target's OWN C compiler (KP_FREESTANDING set), so their pointer width is
   that compiler's data model: an LP64 host compiler builds LP64 glue, a 32-bit
   cross compiler (rv32, ColdFire) builds ILP32 glue. This is what lets a
   native-unit glue get the right kp_gptr width without a hand-set -DSKJ_LP64,
   which would be wrong the moment a 32-bit target reused the same flags.

   Every other selector-less tool (the TinScheme and BASIC front ends, which
   name no ISA to keep cf_emit.c's CC_M68K paths off, and host utilities) is a
   cross compiler running on a 64-bit host while targeting a 32-bit ISA, so it
   stays ILP32 as before. */
#ifndef SKJ_LP64
#  if (defined(X86_BITS) && (X86_BITS == 64)) || defined(CC_ARM64) \
      || defined(CC_RISCV64)
#    define SKJ_LP64 1
#  elif SKJ_HAVE_ISA_SELECTOR
#    define SKJ_LP64 0
#  elif defined(KP_FREESTANDING) && (defined(__LP64__) || defined(_LP64) \
        || (defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8))
#    define SKJ_LP64 1
#  else
#    define SKJ_LP64 0
#  endif
#endif

/* An explicit (or derived) width must not contradict the ISA selector, so a
   wrong -DSKJ_LP64 fails the build instead of silently reading pointers at the
   wrong width. The arm64 emitter front ends (scheme/pascal) carry no ISA
   macro here; backend/arm64_emit.c asserts LP64 for them. */
#if defined(X86_BITS) && (X86_BITS == 64) && !SKJ_LP64
#  error "x86-64 target must be LP64: an ILP32 x86-64 tool would reject LP64 modules"
#endif
#if defined(X86_BITS) && (X86_BITS == 32) && SKJ_LP64
#  error "x86-32 target must be ILP32, not LP64"
#endif
#if defined(CC_ARM64) && !SKJ_LP64
#  error "arm64 target must be LP64"
#endif
#if defined(CC_RISCV64) && !SKJ_LP64
#  error "rv64 target must be LP64"
#endif
#if (defined(CC_RISCV) || defined(CC_M68K) || defined(CC_MIPS) \
     || defined(CC_ARM32) || defined(CC_TMS9995) || defined(CC_WASM)) && SKJ_LP64
#  error "RV32/ColdFire/MIPS/ARM32/TMS9995/WASM32 target must not be LP64"
#endif
#if defined(CC_RISCV) && defined(CC_RISCV64)
#  error "select rv32 (CC_RISCV) or rv64 (CC_RISCV64), not both"
#endif

/* For freestanding glue/runtime with no ISA selector the width must match the
   compiler's own data model, so a -DSKJ_LP64 that contradicts it (e.g. forcing
   LP64 into a 32-bit glue) is a build error rather than a silent wrong-width
   pointer. This does not constrain the selector-less cross tools (TinScheme,
   BASIC), which target a 32-bit ISA from a 64-bit host and are ILP32 by the
   derivation above. */
#if defined(KP_FREESTANDING) && !SKJ_HAVE_ISA_SELECTOR && defined(__SIZEOF_POINTER__)
#  if SKJ_LP64 && (__SIZEOF_POINTER__ != 8)
#    error "SKJ_LP64=1 but the compiler's pointer is not 64-bit"
#  endif
#  if !SKJ_LP64 && (__SIZEOF_POINTER__ == 8)
#    error "SKJ_LP64=0 but the compiler's pointer is 64-bit"
#  endif
#endif

/* ---- Narrow ISA profiles -------------------------------------------------
 *
 * A target whose int, pointer and long are not the flat-target "all follow
 * LP64" shape predefines each width fact here, before the #ifndef defaults
 * below, so the default derivation leaves them alone. This is the mechanism
 * the parametric-descriptor comment names for TMS9995, x86-16 and Z80.
 *
 * TMS9995: the clean 16-bit case. char 1, short 2, int 2, long 4, long long 8,
 * pointer 2, big-endian, with a 16-bit ALU. A value wider than the ALU (long
 * and long long) lowers to multi-step code or a helper call (the wide-op path,
 * PLAN.md phase D). SKJ_LP64 comes out 0 from the derivation above, consistent
 * with the 2-byte pointer. */
#ifdef CC_TMS9995
#  define SKJ_SHORT_BYTES 2
#  define SKJ_INT_BYTES   2
#  define SKJ_LONG_BYTES  4
#  define SKJ_LLONG_BYTES 8
#  define SKJ_PTR_BYTES   2
#  define SKJ_ADDR_BYTES  2
#  define SKJ_SIZE_BYTES  2
#  define SKJ_ALU_BYTES   2
#  define SKJ_BIG_ENDIAN  1
#endif

/* Pointer and long widths. The LP64 axis above picks them for every flat
   target in the tree; the #ifndef lets a future ISA profile (a 16-bit target)
   set them directly instead. See the parametric descriptor at the end. */
#ifndef SKJ_PTR_BYTES
#  if SKJ_LP64
#    define SKJ_PTR_BYTES  8
#  else
#    define SKJ_PTR_BYTES  4
#  endif
#endif
#ifndef SKJ_LONG_BYTES
#  if SKJ_LP64
#    define SKJ_LONG_BYTES 8
#  else
#    define SKJ_LONG_BYTES 4
#  endif
#endif

/* Byte order, for a front end that lays out initialized data by hand (e.g. the
   BASIC string-literal length prefix). ColdFire/m68k is big-endian; every other
   supported target is little-endian. This derives from the ISA selector like the
   width facts above, but a tool that names no ISA selector (the BASIC front end
   sets none, to keep cf_emit.c's CC_M68K float path off) passes SKJ_BIG_ENDIAN
   explicitly, which this guard respects. */
#ifndef SKJ_BIG_ENDIAN
#  if defined(CC_M68K)
#    define SKJ_BIG_ENDIAN 1
#  else
#    define SKJ_BIG_ENDIAN 0
#  endif
#endif

/* The KPM pointer-width class a backend emits and accepts (see kobold/kpm.c):
   the 64-bit guests are "lp64", the 32-bit ones "ilp32". Sourced from the
   pointer-width fact so it follows the descriptor, not a separate boolean. */
#define SKJ_KPM_TARGET (SKJ_PTR_BYTES == 8 ? "lp64" : "ilp32")

/* The target ARCHITECTURE a backend emits and accepts unit modules for. Unlike
   the width class above, this binds a unit to one ISA/ABI: a Kobold unit carries
   native-code assumptions beyond pointer width, so an rv32 unit is not valid for
   ColdFire even though both are ilp32. One backend per target (Plan 9 style), so
   the build passes SKJ_KPM_ARCH per binary; this is a best-effort fallback from
   the ISA selectors for any tool that does not set it explicitly. */
#ifndef SKJ_KPM_ARCH
#  if defined(X86_BITS) && (X86_BITS == 64)
#    define SKJ_KPM_ARCH "x86-64"
#  elif defined(X86_BITS) && (X86_BITS == 32)
#    define SKJ_KPM_ARCH "x86-32"
#  elif defined(CC_ARM64)
#    define SKJ_KPM_ARCH "arm64"
#  elif defined(KP_AOT_RV) || defined(CC_RISCV)
#    define SKJ_KPM_ARCH "rv32"
#  elif defined(CC_RISCV64)
#    define SKJ_KPM_ARCH "rv64"
#  elif defined(CC_MIPS)
#    define SKJ_KPM_ARCH "mips"
#  elif defined(CC_ARM32)
#    define SKJ_KPM_ARCH "arm32"
#  elif defined(CC_TMS9995)
#    define SKJ_KPM_ARCH "tms9995"
#  elif defined(CC_M68K)
#    define SKJ_KPM_ARCH "cf"
#  elif defined(CC_WASM)
#    define SKJ_KPM_ARCH "wasm"
#  elif SKJ_LP64
#    define SKJ_KPM_ARCH "arm64"   /* an LP64 kobold tool with no X86_BITS is the arm64 backend */
#  else
#    define SKJ_KPM_ARCH "ilp32"   /* unknown 32-bit ISA: a width string, never matches an arch tag */
#  endif
#endif

/* ---- Parametric target descriptor ----------------------------------------
 *
 * Width is a SET of independent facts. For every flat 32/64-bit target in the
 * tree today each fact derives from the LP64 axis and the ISA above, so this
 * block is equivalent to the old two-line pointer/long derivation: it only
 * names more facts, and the consumed macros (SKJ_LP64, SKJ_PTR_BYTES,
 * SKJ_LONG_BYTES, SKJ_BIG_ENDIAN) keep their old values. A future target whose
 * int, pointer, and long differ (TMS9995, x86-16, Z80: see the PLAN.md
 * roadmap) predefines the facts in an ISA profile placed before these #ifndef
 * defaults, and SKJ_LP64 then comes out 0 consistently.
 *
 * char is one byte by definition. Not carried yet: stack alignment and
 * per-class register residency. Those are ABI/backend facts no current
 * consumer reads; the phase that first needs them (shrink-wrap, the narrow-ALU
 * backends) adds them rather than baking guessed values in now.
 */

/* One ISA identity, folding the scattered selector macros into a value a
   switch or #if can test. SKJ_ISA_NONE is a selector-less tool: the BASIC and
   TinScheme front ends, host utilities, and freestanding glue. */
#define SKJ_ISA_NONE    0
#define SKJ_ISA_X86_64  1
#define SKJ_ISA_ARM64   2
#define SKJ_ISA_X86_32  3
#define SKJ_ISA_RV32    4
#define SKJ_ISA_M68K    5
#define SKJ_ISA_MIPS    6
#define SKJ_ISA_WASM32  7
#define SKJ_ISA_RV64    8   /* Tier 1: LP64 flat, shape of x86-64/arm64 */
#define SKJ_ISA_ARM32   9   /* Tier 1: ILP32 flat ARMv7-A, shape of rv32/mips */
#define SKJ_ISA_TMS9995 10  /* Tier 1: 16-bit (int/ptr 2, long 4), big-endian */
/* Planned, no selector macro yet (see PLAN.md): X86_16, Z80, EZ80, AC791N.
   Each gets an id when its backend lands. */

#ifndef SKJ_ISA
#  if defined(X86_BITS) && (X86_BITS == 64)
#    define SKJ_ISA SKJ_ISA_X86_64
#  elif defined(X86_BITS) && (X86_BITS == 32)
#    define SKJ_ISA SKJ_ISA_X86_32
#  elif defined(CC_ARM64)
#    define SKJ_ISA SKJ_ISA_ARM64
#  elif defined(CC_RISCV)
#    define SKJ_ISA SKJ_ISA_RV32
#  elif defined(CC_RISCV64)
#    define SKJ_ISA SKJ_ISA_RV64
#  elif defined(CC_M68K)
#    define SKJ_ISA SKJ_ISA_M68K
#  elif defined(CC_MIPS)
#    define SKJ_ISA SKJ_ISA_MIPS
#  elif defined(CC_ARM32)
#    define SKJ_ISA SKJ_ISA_ARM32
#  elif defined(CC_TMS9995)
#    define SKJ_ISA SKJ_ISA_TMS9995
#  elif defined(CC_WASM)
#    define SKJ_ISA SKJ_ISA_WASM32
#  else
#    define SKJ_ISA SKJ_ISA_NONE
#  endif
#endif

/* The width facts. SKJ_PTR_BYTES and SKJ_LONG_BYTES come from the LP64 axis
   above; the rest follow. Each is #ifndef-guarded so an ISA profile can win.
   Every current target is char 1 / short 2 / int 4 / long long 8, with the IR
   address and size_t equal to the pointer. */
#ifndef SKJ_CHAR_BYTES
#  define SKJ_CHAR_BYTES 1
#endif
#ifndef SKJ_SHORT_BYTES
#  define SKJ_SHORT_BYTES 2
#endif
#ifndef SKJ_INT_BYTES
#  define SKJ_INT_BYTES 4
#endif
#ifndef SKJ_LLONG_BYTES
#  define SKJ_LLONG_BYTES 8
#endif
/* IR address width, kept separate from int so pointer arithmetic is not pinned
   to int width (the IR_LEA64/ADD64/LD64/ST64 split, generalized). Equals the
   pointer on every target until the x86 segment model lands. */
#ifndef SKJ_ADDR_BYTES
#  define SKJ_ADDR_BYTES SKJ_PTR_BYTES
#endif
#ifndef SKJ_SIZE_BYTES
#  define SKJ_SIZE_BYTES SKJ_PTR_BYTES
#endif
/* Native integer-ALU width. A value wider than this lowers to multi-step code
   or a helper call (the __muldi3 family today, PLAN.md idea 3). It is its own
   fact, not derived: wasm32 has 4-byte pointers but 8-byte native integer ops,
   and a narrow target has a pointer wider than its ALU. */
#ifndef SKJ_ALU_BYTES
#  if defined(CC_WASM) || SKJ_LP64
#    define SKJ_ALU_BYTES 8
#  else
#    define SKJ_ALU_BYTES 4
#  endif
#endif

/* Width invariants, checked by the preprocessor so they hold in every dialect
   (no dependency on C11 _Static_assert; target.h is included in C99 sources
   and in freestanding glue). They generalize the two-point contradiction
   checks into relationships every profile must satisfy. */
#if SKJ_CHAR_BYTES != 1
#  error "char must be one byte"
#endif
#if SKJ_SHORT_BYTES > SKJ_INT_BYTES
#  error "short must not be wider than int"
#endif
#if SKJ_INT_BYTES > SKJ_LONG_BYTES
#  error "int must not be wider than long"
#endif
#if SKJ_LONG_BYTES > SKJ_LLONG_BYTES
#  error "long must not be wider than long long"
#endif
#if SKJ_ADDR_BYTES != SKJ_PTR_BYTES
#  error "IR address width must equal pointer width until the segment model lands"
#endif
#if SKJ_SIZE_BYTES != SKJ_PTR_BYTES
#  error "size_t width must equal pointer width"
#endif
#if SKJ_ALU_BYTES < 1
#  error "ALU width must be at least one byte"
#endif
/* SKJ_LP64 is now just a view of the pointer width. */
#if (SKJ_LP64) != (SKJ_PTR_BYTES == 8)
#  error "SKJ_LP64 must equal (SKJ_PTR_BYTES == 8)"
#endif

/* Fields the later tiers add (not here yet, so the invariants stay simple for
   the flat targets): a segment model for x86-16 far pointers and x86-32
   segmented pmode (a far pointer is SKJ_PTR_BYTES wide but is seg:offset, not a
   flat address, so SKJ_ADDR_BYTES == SKJ_PTR_BYTES stops holding and a
   memory-model fact joins the set), a selectable SKJ_ALU_BYTES for x86-16's
   optional 386 extensions, and stack alignment plus register residency when a
   consumer needs them. */

/* The descriptor as data, for code that must describe a target other than its
   own build: the KPM reader's width decision and any future multi-target
   driver. Built from the macros for the native case. */
struct skj_target {
    unsigned char isa;
    unsigned char char_bytes, short_bytes, int_bytes, long_bytes, llong_bytes;
    unsigned char ptr_bytes, addr_bytes, size_bytes, alu_bytes;
    unsigned char big_endian;
};

#define SKJ_TARGET_NATIVE_INIT { \
    (unsigned char)(SKJ_ISA), \
    SKJ_CHAR_BYTES, SKJ_SHORT_BYTES, SKJ_INT_BYTES, SKJ_LONG_BYTES, \
    SKJ_LLONG_BYTES, SKJ_PTR_BYTES, SKJ_ADDR_BYTES, SKJ_SIZE_BYTES, \
    SKJ_ALU_BYTES, SKJ_BIG_ENDIAN }

#endif /* SKJ_TARGET_H */
