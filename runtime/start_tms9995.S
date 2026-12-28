; start_tms9995.S : freestanding C runtime for the TMS9995 target.
;
; The machine model and I/O-port ABI are documented at the head of
; emu/tms9995.c (the program runner). This file supplies the reset vector,
; the C entry sequence, and the 64-bit integer helpers the backend's wide-op
; lowering calls. It is assembled by skj-as-tms9995 into the flat image, and
; must be the first input so its reset vector lands at address 0.
;
; skjegg TMS9995 C ABI
; --------------------
;   - One workspace (R0-R15 are the machine registers), set from the reset
;     vector; no per-call BLWP context switch.
;   - R10 is the stack pointer, a full descending stack: a push pre-decrements
;     by two (DECT R10) then stores, a pop loads then post-increments (INCT).
;   - R11 is the link register, written by BL. A function that calls another
;     saves and restores R11 itself.
;   - Arguments are passed on the stack, pushed right to left, and the caller
;     removes them. The return value is in R1 (R1:R2 for a 32-bit long,
;     R1:R2:R3:R4 for a 64-bit long long), high word first.
;   - R0 is scratch, reserved for the shift-count and the implied MPYS/DIVS
;     operand pair R0:R1.
;
; The reset WP points at the workspace in .bss; R0-R15 are zero at entry
; because the runner's RAM starts cleared.

    .text
    .word _wksp         ; reset vector: initial workspace pointer
    .word _start        ; reset vector: initial program counter

_start:
    li   r10, _stack_top    ; set the descending stack pointer
    bl   @main              ; call main (its return value lands in R1)
    mov  r1, r0             ; the runner takes the exit status from R0
    idle                    ; halt the machine

; ------------------------------------------------------------------------
; 32-bit (long) helpers for the wide-op lowering.
;
; The backend inlines add/sub/logic/compare/convert/load/store for long; the
; multiply, shifts and divide/modulo that are awkward inline are these runtime
; routines. Each is called by BL with its operands already on the stack, high
; word first at the lower address, and returns the 32-bit result in R1:R2 (R1
; high, R2 low); the caller removes the arguments. A routine preserves the
; callee-saved registers R3..R8 (saving the ones it needs) and R9..R11.
;
; Stack at entry (BL pushes nothing):
;   binary op:  [sp]=a.hi [sp+2]=a.lo [sp+4]=b.hi [sp+6]=b.lo
;   shift:      [sp]=a.hi [sp+2]=a.lo [sp+4]=count
; ------------------------------------------------------------------------

; __mulsi3: R1:R2 = (a * b) low 32 bits. Uses R0..R2, R12, R13 only.
    .globl __mulsi3
__mulsi3:
    mov  @2(r10), r1        ; a.lo
    mpy  @6(r10), r1        ; r1:r2 = a.lo * b.lo
    mov  @2(r10), r12       ; a.lo
    mpy  @4(r10), r12       ; r12:r13 = a.lo * b.hi
    a    r13, r1            ; result.hi += low(a.lo*b.hi)
    mov  @0(r10), r12       ; a.hi
    mpy  @6(r10), r12       ; r12:r13 = a.hi * b.lo
    a    r13, r1            ; result.hi += low(a.hi*b.lo)
    b    *r11

; __ashlsi3: R1:R2 = a << count (count masked to 0..31).
    .globl __ashlsi3
__ashlsi3:
    mov  @0(r10), r1        ; hi
    mov  @2(r10), r2        ; lo
    mov  @4(r10), r0        ; count
    andi r0, 31
    jeq  .shl_done
    ci   r0, 16
    jl   .shl_small
    ai   r0, -16
    mov  r2, r1            ; hi = lo
    clr  r2
    ci   r0, 0
    jeq  .shl_done
    sla  r1, 0
    jmp  .shl_done
.shl_small:
    mov  r2, r12
    mov  r0, r13
    neg  r0
    ai   r0, 16           ; 16 - count
    srl  r12, 0           ; lo >> (16-count)  -> bits entering hi
    mov  r13, r0          ; count
    sla  r1, 0            ; hi <<= count
    soc  r12, r1          ; hi |= entering bits
    sla  r2, 0            ; lo <<= count
.shl_done:
    b    *r11

; __lshrsi3: R1:R2 = a >> count (logical).
    .globl __lshrsi3
__lshrsi3:
    mov  @0(r10), r1
    mov  @2(r10), r2
    mov  @4(r10), r0
    andi r0, 31
    jeq  .lsr_done
    ci   r0, 16
    jl   .lsr_small
    ai   r0, -16
    mov  r1, r2           ; lo = hi
    clr  r1
    ci   r0, 0
    jeq  .lsr_done
    srl  r2, 0
    jmp  .lsr_done
.lsr_small:
    mov  r1, r12
    mov  r0, r13
    neg  r0
    ai   r0, 16           ; 16 - count
    sla  r12, 0           ; hi << (16-count) -> bits entering lo
    mov  r13, r0
    srl  r2, 0            ; lo >>= count
    soc  r12, r2          ; lo |= entering bits
    srl  r1, 0            ; hi >>= count
.lsr_done:
    b    *r11

; __ashrsi3: R1:R2 = a >> count (arithmetic).
    .globl __ashrsi3
__ashrsi3:
    mov  @0(r10), r1
    mov  @2(r10), r2
    mov  @4(r10), r0
    andi r0, 31
    jeq  .asr_done
    ci   r0, 16
    jl   .asr_small
    ai   r0, -16
    mov  r1, r2           ; lo = hi
    sra  r1, 15           ; hi = sign fill
    ci   r0, 0
    jeq  .asr_done
    sra  r2, 0
    jmp  .asr_done
.asr_small:
    mov  r1, r12
    mov  r0, r13
    neg  r0
    ai   r0, 16           ; 16 - count
    sla  r12, 0           ; hi << (16-count) -> bits entering lo
    mov  r13, r0
    srl  r2, 0            ; lo >>= count (logical for the low word)
    soc  r12, r2
    sra  r1, 0            ; hi >>= count (arithmetic)
.asr_done:
    b    *r11

; udivmod_core: unsigned 32-bit divide. Dividend in R3:R4, divisor in R5:R6;
; leaves quotient in R1:R2 and remainder in R7:R8. Bit-serial restoring
; division, 32 iterations. Returns by BL to its caller (R11), so a public
; helper saves its own return elsewhere before calling this.
udivmod_core:
    clr  r1
    clr  r2            ; quotient = 0
    clr  r7
    clr  r8            ; remainder = 0
    li   r0, 32
.udm_loop:
    ; dividend <<= 1, capturing the bit shifted out of bit 31 into r12 (0/1)
    clr  r13
    sla  r4, 1         ; lo <<= 1, C = carry into hi
    jnc  .udm_l0
    inc  r13
.udm_l0:
    mov  r3, r12
    andi r12, 0x8000   ; old hi bit 15 (the dividend msb)
    srl  r12, 15       ; -> 0 or 1
    sla  r3, 1         ; hi <<= 1
    soc  r13, r3       ; hi bit0 |= carry from lo
    ; remainder = (remainder << 1) | dividend_msb
    clr  r13
    sla  r8, 1
    jnc  .udm_r0
    inc  r13
.udm_r0:
    sla  r7, 1
    soc  r13, r7
    soc  r12, r8       ; remainder lo |= msb
    ; quotient <<= 1
    clr  r13
    sla  r2, 1
    jnc  .udm_q0
    inc  r13
.udm_q0:
    sla  r1, 1
    soc  r13, r1
    ; if remainder >= divisor (unsigned 32-bit): subtract, set quotient bit0
    c    r7, r5
    jh   .udm_ge
    jne  .udm_skip
    c    r8, r6
    jl   .udm_skip
.udm_ge:
    s    r6, r8        ; remainder -= divisor
    joc  .udm_nb
    dec  r7
.udm_nb:
    s    r5, r7
    inc  r2            ; quotient bit0 = 1
.udm_skip:
    dec  r0
    jne  .udm_loop
    b    *r11

; __udivsi3 / __umodsi3: unsigned quotient / remainder.
    .globl __udivsi3
__udivsi3:
    dect r10
    mov  r3, *r10
    dect r10
    mov  r4, *r10
    dect r10
    mov  r5, *r10
    dect r10
    mov  r6, *r10
    dect r10
    mov  r7, *r10
    dect r10
    mov  r8, *r10
    dect r10
    mov  r11, *r10     ; save public return (14 bytes pushed total)
    mov  @14(r10), r3  ; a.hi
    mov  @16(r10), r4  ; a.lo
    mov  @18(r10), r5  ; b.hi
    mov  @20(r10), r6  ; b.lo
    bl   @udivmod_core
    mov  *r10+, r11
    jmp  .udiv_restore
    .globl __umodsi3
__umodsi3:
    dect r10
    mov  r3, *r10
    dect r10
    mov  r4, *r10
    dect r10
    mov  r5, *r10
    dect r10
    mov  r6, *r10
    dect r10
    mov  r7, *r10
    dect r10
    mov  r8, *r10
    dect r10
    mov  r11, *r10
    mov  @14(r10), r3
    mov  @16(r10), r4
    mov  @18(r10), r5
    mov  @20(r10), r6
    bl   @udivmod_core
    mov  *r10+, r11
    mov  r7, r1        ; result = remainder
    mov  r8, r2
.udiv_restore:
    mov  *r10+, r8
    mov  *r10+, r7
    mov  *r10+, r6
    mov  *r10+, r5
    mov  *r10+, r4
    mov  *r10+, r3
    b    *r11

; __divsi3 / __modsi3: signed divide and modulo. Take |a| and |b|, divide
; unsigned, then fix the sign: the quotient's sign is sign(a) xor sign(b); the
; remainder takes the dividend's sign. The sign flag is kept on the stack
; across the core call, which clobbers R1,R2,R7,R8.
    .globl __divsi3
__divsi3:
    dect r10
    mov  r3, *r10
    dect r10
    mov  r4, *r10
    dect r10
    mov  r5, *r10
    dect r10
    mov  r6, *r10
    dect r10
    mov  r7, *r10
    dect r10
    mov  r8, *r10
    dect r10
    mov  r11, *r10        ; 14 bytes saved; args at +14..+20
    mov  @14(r10), r3
    mov  @16(r10), r4
    mov  @18(r10), r5
    mov  @20(r10), r6
    clr  r7              ; r7 = sign flag (odd -> negate quotient)
    mov  r3, r8
    andi r8, 0x8000
    jeq  .divs_ap
    inc  r7
    inv  r3
    inv  r4
    inc  r4
    jnc  .divs_a1
    inc  r3
.divs_a1:
.divs_ap:
    mov  r5, r8
    andi r8, 0x8000
    jeq  .divs_bp
    inc  r7
    inv  r5
    inv  r6
    inc  r6
    jnc  .divs_b1
    inc  r5
.divs_b1:
.divs_bp:
    andi r7, 1
    dect r10
    mov  r7, *r10        ; save sign flag
    bl   @udivmod_core
    mov  *r10+, r7       ; restore sign flag
    ci   r7, 0
    jeq  .divs_done
    inv  r1
    inv  r2
    inc  r2
    jnc  .divs_done
    inc  r1
.divs_done:
    mov  *r10+, r11
    mov  *r10+, r8
    mov  *r10+, r7
    mov  *r10+, r6
    mov  *r10+, r5
    mov  *r10+, r4
    mov  *r10+, r3
    b    *r11

    .globl __modsi3
__modsi3:
    dect r10
    mov  r3, *r10
    dect r10
    mov  r4, *r10
    dect r10
    mov  r5, *r10
    dect r10
    mov  r6, *r10
    dect r10
    mov  r7, *r10
    dect r10
    mov  r8, *r10
    dect r10
    mov  r11, *r10
    mov  @14(r10), r3
    mov  @16(r10), r4
    mov  @18(r10), r5
    mov  @20(r10), r6
    clr  r7              ; r7 = sign of dividend (negate remainder if set)
    mov  r3, r8
    andi r8, 0x8000
    jeq  .mods_ap
    inc  r7
    inv  r3
    inv  r4
    inc  r4
    jnc  .mods_a1
    inc  r3
.mods_a1:
.mods_ap:
    mov  r5, r8
    andi r8, 0x8000
    jeq  .mods_bp
    inv  r5
    inv  r6
    inc  r6
    jnc  .mods_b1
    inc  r5
.mods_b1:
.mods_bp:
    dect r10
    mov  r7, *r10        ; save dividend-sign flag
    bl   @udivmod_core
    mov  *r10+, r12      ; restore flag into r12 (core left remainder in R7:R8)
    mov  r7, r1          ; result = remainder
    mov  r8, r2
    ci   r12, 0
    jeq  .mods_done
    inv  r1
    inv  r2
    inc  r2
    jnc  .mods_done
    inc  r1
.mods_done:
    mov  *r10+, r11
    mov  *r10+, r8
    mov  *r10+, r7
    mov  *r10+, r6
    mov  *r10+, r5
    mov  *r10+, r4
    mov  *r10+, r3
    b    *r11

    .bss
    .even
_wksp:
    .space 32               ; the 16 workspace registers R0-R15
_stack:
    ; 4 KiB stack. The 9995 has only 64 KiB of address space, and its on-chip
    ; RAM and vectors occupy 0xF000 upward, so the usable region is about 61
    ; KiB. The soft-float runtime has large, spill-heavy frames (the deepest
    ; path, a double multiply or divide, runs to roughly 2 KiB), so 4 KiB gives
    ; a safe margin while still leaving room below 0xF000 for a soft-float
    ; program of a reasonable size.
    .space 0x1000
_stack_top:
