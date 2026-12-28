; co_switch_tms9995.S : TMS9995 context switch for the Kobold coroutine runtime.
;
; void co_switch(struct co_ctx *from, struct co_ctx *to)
;   The toolkit convention passes arguments on the R10 stack, pushed right to
;   left, so on entry *R10 = from and @2(R10) = to, with the return address in
;   R11 (the BL link). co_ctx holds one 2-byte word, the saved stack pointer,
;   at offset 0.
;
; The 9995 keeps all state in one workspace, so a switch only has to preserve
; the registers a suspended coroutine expects across a call and swap the stack
; pointer. The backend's callee-saved set is R3-R8 (frame-saved in a prologue),
; R9 (the frame pointer) and R11 (the return link); R10 is the stack pointer
; being swapped and R0-R2 are caller-saved scratch. Push the eight callee-saved
; registers onto the current (from) stack, stash R10 into *from, load R10 from
; *to, pop the eight registers from the switched stack, and branch through the
; restored R11 onto whatever that stack was about to return to.
;
; The saved block is eight words, pushed R11 first (deepest) through R3 (on
; top), so from the saved stack pointer upward it reads R3,R4,R5,R6,R7,R8,R9,R11
; with the return link at offset 14. kp_co_new seeds a fresh coroutine's block
; with that link set to the trampoline, so the first switch into it returns
; straight there.

    .text
    .globl co_switch
co_switch:
    mov  *r10, r0           ; r0 = from  (scratch, survives the pushes below)
    mov  @2(r10), r2        ; r2 = to

    dect r10
    mov  r11, *r10          ; save the return link (deepest)
    dect r10
    mov  r9, *r10           ; frame pointer
    dect r10
    mov  r8, *r10
    dect r10
    mov  r7, *r10
    dect r10
    mov  r6, *r10
    dect r10
    mov  r5, *r10
    dect r10
    mov  r4, *r10
    dect r10
    mov  r3, *r10           ; r3 on top, at the saved stack pointer

    mov  r10, *r0           ; from->sp = r10
    mov  *r2, r10           ; r10 = to->sp

    mov  *r10+, r3          ; pop the switched stack's saved block
    mov  *r10+, r4
    mov  *r10+, r5
    mov  *r10+, r6
    mov  *r10+, r7
    mov  *r10+, r8
    mov  *r10+, r9
    mov  *r10+, r11
    b    *r11               ; return onto the switched stack
