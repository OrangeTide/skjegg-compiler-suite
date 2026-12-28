; io_tms9995.S - console and file I/O for the TMS9995 language runtimes.
;
; The machine model and I/O-port ABI are documented at the head of
; emu/tms9995.c.  A word store to 0xF0FC writes its low byte to stdout; a word
; load from 0xF0FE reads the next stdin byte (0xFFFF at EOF).
;
; This is a separate object from start_tms9995.S so the cc corpus, which only
; returns an exit code and never does I/O, pays none of its bytes (every image
; must stay below the 0xF000 ceiling, and the soft-float tests sit right at it).
; A language runtime (pascal_rt and the rest) links it for write/read/exit.
;
; Arguments are on the stack (BL pushes nothing, so the first is at *r10); the
; return value is in R1.  Only the scratch registers R0,R1,R2,R12,R13 are used,
; so R3..R8 and R9..R11 are preserved.

    .text

;   int write(int fd, const char *buf, int n);  -- fd ignored, returns n
    .globl write
write:
    mov  @2(r10), r12       ; r12 = buf
    mov  @4(r10), r2        ; r2  = n (bytes remaining)
    mov  r2, r13            ; keep n for the return value
.Lwr_loop:
    ci   r2, 0
    jeq  .Lwr_done
    movb *r12+, r0          ; r0 high byte = *buf, then buf++
    swpb r0                 ; move it to the low byte
    mov  r0, @0xF0FC        ; store; the console writes the low byte
    dec  r2
    jmp  .Lwr_loop
.Lwr_done:
    mov  r13, r1            ; return n
    b    *r11

;   int read(int fd, char *buf, int n);  -- fd ignored, returns bytes read
    .globl read
read:
    mov  @2(r10), r12       ; r12 = buf
    mov  @4(r10), r2        ; r2  = n (max bytes)
    clr  r13                ; r13 = count read
.Lrd_loop:
    ci   r2, 0
    jeq  .Lrd_done
    mov  @0xF0FE, r0        ; r0 = next byte, or 0xFFFF at EOF
    ci   r0, 0xFFFF
    jeq  .Lrd_done
    swpb r0                 ; byte to the high half for a byte store
    movb r0, *r12+          ; *buf = byte, then buf++
    inc  r13
    dec  r2
    jmp  .Lrd_loop
.Lrd_done:
    mov  r13, r1            ; return the count read
    b    *r11

;   void exit(int code);  -- status is the low byte of R0 on IDLE
    .globl exit
exit:
    mov  *r10, r0           ; R0 = code (the argument)
    idle

; This console-only target has no file system, so the file syscalls a runtime
; may reference all fail with -1.  A program that only reads stdin and writes
; stdout never calls them.
    .globl open
open:
    .globl close
close:
    .globl unlinkat
unlinkat:
    .globl renameat2
renameat2:
    seto r1                 ; return -1 (0xFFFF)
    b    *r11

;   long lseek(int fd, long off, int whence);  -- returns -1 in R1:R2
    .globl lseek
lseek:
    seto r1
    seto r2
    b    *r11
