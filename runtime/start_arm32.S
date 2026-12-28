/* start_arm32.S - minimal ARMv7-A (EABI) runtime for Linux user-mode.
 *
 * The cc corpus programs are freestanding: a main() whose return value is the
 * process exit code, linked against this crt and the varargs helper only. This
 * provides _start and the handful of syscalls a test might touch. ARM Linux
 * EABI puts the syscall number in r7 and the arguments in r0-r6, entered with
 * svc #0 (write 4, read 3, exit 1, openat 322, open 5, close 6). r7 is
 * callee-saved, so each wrapper preserves it.
 *
 * _start reads argc/argv from the entry stack, switches to a private stack,
 * calls main(argc, argv), runs a weak __libc_fini if one is linked, and exits
 * with main's return value.
 */

	.syntax unified
	.arch armv7-a
	.text
	.globl _start
	.weak  __libc_fini
	.weak  environ

	.type	_start,%function
_start:
	mov	r4, sp			@ entry stack: argc at [sp], argv above
	movw	sp, #:lower16:stack_top	@ switch to our own, larger stack
	movt	sp, #:upper16:stack_top
	bic	sp, sp, #15		@ 16-align
	ldr	r0, [r4]		@ argc
	add	r1, r4, #4		@ argv (4-byte pointers)
	add	r2, r1, r0, lsl #2	@ envp = argv + (argc+1) pointers
	add	r2, r2, #4
	movw	r3, #:lower16:environ
	movt	r3, #:upper16:environ
	cmp	r3, #0
	strne	r2, [r3]
	bl	main
	mov	r5, r0			@ preserve main's return across the finalizer
	movw	r0, #:lower16:__libc_fini
	movt	r0, #:upper16:__libc_fini
	cmp	r0, #0
	blxne	r0
	mov	r0, r5
	mov	r7, #1			@ exit
	svc	#0
1:	b	1b
	.size	_start,.-_start

/* int write(int fd, const char *buf, int n); */
	.globl write
	.type	write,%function
write:
	push	{r7}
	mov	r7, #4
	svc	#0
	pop	{r7}
	bx	lr
	.size	write,.-write

/* int read(int fd, char *buf, int n); */
	.globl read
	.type	read,%function
read:
	push	{r7}
	mov	r7, #3
	svc	#0
	pop	{r7}
	bx	lr
	.size	read,.-read

/* int openat(int dirfd, const char *path, int flags, int mode); */
	.globl openat
	.type	openat,%function
openat:
	push	{r7}
	movw	r7, #322
	svc	#0
	pop	{r7}
	bx	lr
	.size	openat,.-openat

/* int open(const char *path, int flags, int mode); */
	.globl open
	.type	open,%function
open:
	push	{r7}
	mov	r7, #5
	svc	#0
	pop	{r7}
	bx	lr
	.size	open,.-open

/* int close(int fd); */
	.globl close
	.type	close,%function
close:
	push	{r7}
	mov	r7, #6
	svc	#0
	pop	{r7}
	bx	lr
	.size	close,.-close

/* void exit(int status); (weak) and void _exit(int status); */
	.weak  exit
	.globl _exit
	.type	exit,%function
	.type	_exit,%function
exit:
_exit:
	mov	r7, #1
	svc	#0
1:	b	1b
	.size	exit,.-exit
	.size	_exit,.-_exit

/* 64-bit integer helpers for the ARM32 backend's wide-op lowering.  The backend
 * passes these on the stack (not AAPCS register pairs): the selector pushes the
 * operands and reads the result from r0:r1.  Only the three the cc corpus emits
 * are provided (multiply and the arithmetic/logical-left shifts); a divide would
 * add the __divdi3 family.  Each clobbers only caller-saved registers.
 *
 * __muldi3: low 64 bits of a*b.  Stack at entry (commutative, so operand order
 * does not matter): [sp]=b.lo, [sp+4]=b.hi, [sp+8]=a.lo, [sp+12]=a.hi. */
	.globl __muldi3
	.type	__muldi3,%function
__muldi3:
	push	{r4}
	ldr	r0, [sp, #12]		@ a.lo
	ldr	r1, [sp, #4]		@ b.lo
	ldr	r2, [sp, #16]		@ a.hi
	ldr	r3, [sp, #8]		@ b.hi
	umull	ip, r4, r0, r1		@ ip:r4 = a.lo * b.lo
	mla	r4, r0, r3, r4		@ r4 += a.lo * b.hi
	mla	r4, r2, r1, r4		@ r4 += a.hi * b.lo
	mov	r0, ip			@ result.lo
	mov	r1, r4			@ result.hi
	pop	{r4}
	bx	lr
	.size	__muldi3,.-__muldi3

/* __ashldi3: a << count (logical left).  Stack: [sp]=count, [sp+4]=a.lo,
 * [sp+8]=a.hi.  Result in r0:r1. */
	.globl __ashldi3
	.type	__ashldi3,%function
__ashldi3:
	ldr	r3, [sp, #0]		@ count
	ldr	r0, [sp, #4]		@ a.lo
	ldr	r1, [sp, #8]		@ a.hi
	and	r3, r3, #63
	cmp	r3, #0
	bxeq	lr			@ count 0: r0:r1 already = a
	cmp	r3, #32
	bge	1f
	rsb	ip, r3, #32		@ ip = 32 - count
	lsl	r1, r1, r3		@ a.hi << count
	orr	r1, r1, r0, lsr ip	@   | a.lo >> (32-count)
	lsl	r0, r0, r3		@ a.lo << count
	bx	lr
1:	sub	r3, r3, #32
	lsl	r1, r0, r3		@ hi = a.lo << (count-32)
	mov	r0, #0
	bx	lr
	.size	__ashldi3,.-__ashldi3

/* __ashrdi3: a >> count (arithmetic right).  Stack: [sp]=count, [sp+4]=a.lo,
 * [sp+8]=a.hi.  Result in r0:r1. */
	.globl __ashrdi3
	.type	__ashrdi3,%function
__ashrdi3:
	ldr	r3, [sp, #0]		@ count
	ldr	r0, [sp, #4]		@ a.lo
	ldr	r1, [sp, #8]		@ a.hi
	and	r3, r3, #63
	cmp	r3, #0
	bxeq	lr
	cmp	r3, #32
	bge	1f
	rsb	ip, r3, #32		@ 32 - count
	lsr	r0, r0, r3		@ a.lo >> count (logical)
	orr	r0, r0, r1, lsl ip	@   | a.hi << (32-count)
	asr	r1, r1, r3		@ a.hi >> count (arithmetic)
	bx	lr
1:	sub	ip, r3, #32
	asr	r0, r1, ip		@ lo = a.hi >> (count-32)
	asr	r1, r1, #31		@ hi = sign
	bx	lr
	.size	__ashrdi3,.-__ashrdi3

/* __lshrdi3: a >> count (logical right).  Not emitted by the cc corpus today,
 * but provided so an i64 unsigned shift links.  Same stack layout. */
	.globl __lshrdi3
	.type	__lshrdi3,%function
__lshrdi3:
	ldr	r3, [sp, #0]		@ count
	ldr	r0, [sp, #4]		@ a.lo
	ldr	r1, [sp, #8]		@ a.hi
	and	r3, r3, #63
	cmp	r3, #0
	bxeq	lr
	cmp	r3, #32
	bge	1f
	rsb	ip, r3, #32
	lsr	r0, r0, r3
	orr	r0, r0, r1, lsl ip
	lsr	r1, r1, r3
	bx	lr
1:	sub	ip, r3, #32
	lsr	r0, r1, ip
	mov	r1, #0
	bx	lr
	.size	__lshrdi3,.-__lshrdi3

	.bss
	.balign	16
	.space	65536
stack_top:
