/* start_mips.S - minimal MIPS I (o32, little-endian) runtime for Linux
 * user-mode, as emulated by qemu-mipsel.
 *
 * Provides _start (the ELF entry point) and thin wrappers for the two
 * syscalls the test programs need: write(2) and exit(2).  qemu-mipsel
 * uses the Linux/MIPS o32 syscall convention:
 *
 *   $v0 = syscall number (the o32 space starts at 4000)
 *   $a0..$a3 = args
 *   syscall to invoke
 *   return value in $v0
 *
 * The backend emits the o32 platform psABI, so arguments arrive in
 * $a0..$a3.  The syscall wrappers pass them straight through: write's
 * (fd, buf, n) are already in $a0, $a1, $a2, which is the syscall order.
 *
 * _start reads argc/argv from the entry stack and passes them to main
 * (so a hosted program such as the self-compiled skj-cc sees its command
 * line), then passes main's return value to _exit.
 *
 * The file relies on the assembler's default `.set reorder`: for
 * -march=mips1 the assembler fills the load delay slot, the branch delay
 * slot, and the mult/div latency, matching what the code generator emits.
 */

	.set reorder

	.text
	.globl _start
	/* GNU ld for mipsel-linux-gnu takes __start as its default entry
	   symbol; alias it to _start so the entry is correct no matter how
	   the objects' .text is ordered. */
	.globl __start
	/* The public fd wrappers are weak: the confined fs/ libc (fdio.c, built
	   with SKJ_FS_INTERPOSE) provides strong definitions that take over the
	   fd model, while the plain libc still resolves the crt's versions.  The
	   raw __sys_* seam the fs/ layer calls stays strong-global. */
	.weak write
	.globl __sys_write
	.weak read
	.globl __sys_read
	.weak open
	.globl __sys_open
	.globl openat
	.weak close
	.globl __sys_close
	.weak lseek
	.globl __sys_lseek
	.globl statx
	.globl mkdirat
	.globl unlinkat
	.globl renameat2
	.globl fchmodat
	.globl getdents64
	.globl nanosleep
	.globl sched_yield
	.weak  exit
	.globl _exit
	.globl skj_spawnv
	.globl skj_wait
	.globl skj_kill
	.globl skj_pipe
	.weak  __libc_fini
	.weak  environ

__start:
_start:
	move	$t0, $sp		/* kernel/skj-run stack: argc at 0($sp), */
					/* the argv pointers just above it */
	la	$sp, stack_top		/* switch to our own, larger stack */
	addiu	$sp, $sp, -16		/* o32 argument-slot space */
	lw	$a0, 0($t0)		/* argc */
	addiu	$a1, $t0, 4		/* argv (lives in the entry stack region, */
					/* which stays mapped) */
	sll	$t1, $a0, 2		/* envp = argv + (argc+1) words: skip the */
	addu	$t1, $a1, $t1		/* argv[] entries and their NULL terminator */
	addiu	$t1, $t1, 4
	la	$t2, environ		/* weak: present only when the libc links it */
	beqz	$t2, 1f
	sw	$t1, 0($t2)
1:
	jal	main
	move	$s0, $v0		/* preserve main's return across the finalizer */
	la	$t0, __libc_fini	/* weak: 0 when no libc is linked */
	beqz	$t0, 1f
	jalr	$t0			/* run atexit handlers and flush stdio */
1:
	move	$a0, $s0		/* exit status = main's return */
	li	$v0, 4001		/* __NR_exit */
	syscall
2:	b	2b

/* The MIPS syscall ABI signals an error with $a3 != 0 and the (positive) errno
   in $v0, rather than the negative-return convention the other targets and the
   libc expect.  SYSRET translates that: on error it negates $v0 to -errno so a
   caller's `r < 0` test works; on success it returns $v0 unchanged.  Every
   wrapper ends with it. */
	.macro SYSRET
	beqz	$a3, 8f
	subu	$v0, $zero, $v0
8:
	jr	$ra
	.endm

/* int write(int fd, const char *buf, int n);
   __sys_write is the same wrapper under the name the fs/ layer and libc fdio
   expect (the sibling of the rv/cf syscall seam). */
write:
__sys_write:
	li	$v0, 4004		/* __NR_write */
	syscall
	SYSRET

/* int read(int fd, char *buf, int n); */
read:
__sys_read:
	li	$v0, 4003		/* __NR_read */
	syscall
	SYSRET

/* int open(const char *path, int flags, int mode); args pass through $a0..$a2 */
open:
__sys_open:
	li	$v0, 4005		/* __NR_open */
	syscall
	SYSRET

/* int openat(int dirfd, const char *path, int flags, int mode); the confined
   fs/ hostcap backend opens every path relative to a capability dirfd.  Args
   pass through $a0..$a3. */
openat:
	li	$v0, 4288		/* __NR_openat (__NR_Linux + 288) */
	syscall
	SYSRET

/* int close(int fd); */
close:
__sys_close:
	li	$v0, 4006		/* __NR_close */
	syscall
	SYSRET

/* int nanosleep(const struct timespec *req, struct timespec *rem);  the sleep
   coreutil parks the task for the requested interval.  Args pass through
   $a0, $a1; the emulator maps #4166 to GSYS_NANOSLEEP. */
nanosleep:
	li	$v0, 4166		/* __NR_nanosleep (__NR_Linux + 166) */
	syscall
	SYSRET

/* int clock_gettime(int clk_id, struct timespec *ts);  MIPS is a legacy 32-bit
   arch, so it keeps the ordinary 32-bit-timespec clock_gettime (unlike rv32).
   Args pass through $a0, $a1; the emulator maps #4263 to GSYS_CLOCK_GETTIME. */
	.globl clock_gettime
clock_gettime:
	li	$v0, 4263		/* __NR_clock_gettime (__NR_Linux + 263) */
	syscall
	SYSRET

/* int getrandom(void *buf, size_t len, unsigned flags);  fills buf with random
   bytes, used to seed the BASIC RND generator.  Args pass through $a0, $a1,
   $a2; the emulator maps #4353 to GSYS_GETRANDOM. */
	.globl getrandom
getrandom:
	li	$v0, 4353		/* __NR_getrandom (__NR_Linux + 353) */
	syscall
	SYSRET

/* int sched_yield(void);  gives up the rest of the task's turn without
   sleeping, so a spawned pipeline makes progress under the cooperative
   scheduler.  No args; the emulator maps #4162 to GSYS_SCHED_YIELD. */
sched_yield:
	li	$v0, 4162		/* __NR_sched_yield (__NR_Linux + 162) */
	syscall
	SYSRET

/* unsigned skj_spawnv(const void *req);  spawn from a size-prefixed request
   (SKJ_SYS_SPAWNV).  unsigned skj_wait(unsigned handle);  wait on a child
   (SKJ_SYS_WAIT).  The one argument is already in $a0.  These are
   emulator-private selectors: the host returns the result directly in $v0, so
   unlike the Linux wrappers they do not run SYSRET. */
skj_spawnv:
	li	$v0, 0x000f0006		/* SKJ_SYS_SPAWNV */
	syscall
	jr	$ra

skj_wait:
	li	$v0, 0x000f0007		/* SKJ_SYS_WAIT */
	syscall
	jr	$ra

/* unsigned skj_kill(unsigned handle, unsigned status);  terminate a child
   (SKJ_SYS_KILL).  $a0=handle, $a1=status already in place; result in $v0. */
skj_kill:
	li	$v0, 0x000f0008		/* SKJ_SYS_KILL */
	syscall
	jr	$ra

/* int skj_pipe(unsigned *ends);  create a host pipe (SKJ_SYS_PIPE); $a0 points
   at two u32 the host fills with the read and write capability indices; result
   (0 or -1) in $v0. */
skj_pipe:
	li	$v0, 0x000f0009		/* SKJ_SYS_PIPE */
	syscall
	jr	$ra

/* void *__sys_brk(void *addr);  the raw Linux brk (#4045), returning the new
   program break.  libc/sbrk.c grows a real heap through it on the ILP32
   targets (under qemu-mipsel here). */
	.globl __sys_brk
__sys_brk:
	li	$v0, 4045		/* __NR_brk */
	syscall
	SYSRET

/* long lseek(int fd, long offset, int whence); o32 has a simple 3-arg lseek */
lseek:
__sys_lseek:
	li	$v0, 4019		/* __NR_lseek */
	syscall
	SYSRET

/* int statx(int dirfd, const char *path, int flags, unsigned mask, void *buf);
   the 5th arg already arrives at 16($sp) per the o32 stack convention */
statx:
	li	$v0, 4366		/* __NR_statx */
	syscall
	SYSRET

/* The directory/path file operations the libc wraps with AT_FDCWD
   (libc/fileops.c): mkdirat, unlinkat (unlink and rmdir), renameat2.  o32 has
   bare mkdir/unlink/rename too, but the *at forms keep the one libc path; the
   fifth renameat2 arg already arrives at 16($sp). */
mkdirat:
	li	$v0, 4289		/* __NR_mkdirat (__NR_Linux + 289) */
	syscall
	SYSRET

unlinkat:
	li	$v0, 4294		/* __NR_unlinkat (__NR_Linux + 294) */
	syscall
	SYSRET

renameat2:
	li	$v0, 4351		/* __NR_renameat2 (__NR_Linux + 351) */
	syscall
	SYSRET

/* int fchmodat(int dirfd, const char *path, int mode, int flags); the libc
   chmod (libc/fileops.c) over AT_FDCWD. */
fchmodat:
	li	$v0, 4333		/* __NR_fchmodat (__NR_Linux + 333) */
	syscall
	SYSRET

/* int getdents64(int fd, void *buf, int count); directory reads for the libc
   opendir/readdir (libc/dirent.c). */
getdents64:
	li	$v0, 4219		/* __NR_getdents64 (__NR_Linux + 219) */
	syscall
	SYSRET

/* void exit(int status); */
exit:
_exit:
	li	$v0, 4001		/* __NR_exit */
	syscall
1:	b	1b

/* 64-bit integer helpers, called under our stack convention and returning
 * the pair in $v0 (low) : $v1 (high).  Ported from start_rv.S; pure integer,
 * leaf, so they save nothing. */

/* __muldi3(b_lo, b_hi, a_lo, a_hi) -> $v0:$v1   (low 64 bits of a*b)
 *   Stack on entry: 0=b_lo, 4=b_hi, 8=a_lo, 12=a_hi */
	.globl __muldi3
__muldi3:
	lw	$t0, 8($sp)		/* a_lo */
	lw	$t1, 12($sp)		/* a_hi */
	lw	$t2, 0($sp)		/* b_lo */
	lw	$t3, 4($sp)		/* b_hi */
	multu	$t0, $t2		/* a_lo * b_lo */
	mflo	$v0			/* result_lo = lo32(a_lo*b_lo) */
	mfhi	$t4			/* hi32(a_lo*b_lo) */
	mul	$t5, $t1, $t2		/* lo32(a_hi*b_lo) */
	addu	$t4, $t4, $t5
	mul	$t5, $t0, $t3		/* lo32(a_lo*b_hi) */
	addu	$v1, $t4, $t5		/* result_hi */
	jr	$ra

/* __ashldi3(shift, a_lo, a_hi) -> $v0:$v1   (64-bit left shift)
 *   Stack on entry: 0=shift, 4=a_lo, 8=a_hi */
	.globl __ashldi3
__ashldi3:
	lw	$a2, 0($sp)		/* shift */
	lw	$v0, 4($sp)		/* a_lo */
	lw	$v1, 8($sp)		/* a_hi */
	li	$t0, 32
	bge	$a2, $t0, .Lashl_ge32
	beqz	$a2, .Lashl_done
	sllv	$v1, $v1, $a2		/* hi << n */
	subu	$t1, $t0, $a2		/* 32 - n */
	srlv	$t2, $v0, $t1		/* lo >> (32-n) */
	or	$v1, $v1, $t2
	sllv	$v0, $v0, $a2		/* lo << n */
	jr	$ra
.Lashl_ge32:
	li	$t0, 64
	bge	$a2, $t0, .Lashl_zero
	addiu	$a2, $a2, -32
	sllv	$v1, $v0, $a2		/* hi = lo << (n-32) */
	li	$v0, 0
	jr	$ra
.Lashl_zero:
	li	$v0, 0
	li	$v1, 0
.Lashl_done:
	jr	$ra

/* __ashrdi3(shift, a_lo, a_hi) -> $v0:$v1   (64-bit arithmetic right shift) */
	.globl __ashrdi3
__ashrdi3:
	lw	$a2, 0($sp)
	lw	$v0, 4($sp)
	lw	$v1, 8($sp)
	li	$t0, 32
	bge	$a2, $t0, .Lashr_ge32
	beqz	$a2, .Lashr_done
	srlv	$v0, $v0, $a2		/* lo >> n */
	subu	$t1, $t0, $a2		/* 32 - n */
	sllv	$t2, $v1, $t1		/* hi << (32-n) */
	or	$v0, $v0, $t2
	srav	$v1, $v1, $a2		/* hi >> n (arithmetic) */
	jr	$ra
.Lashr_ge32:
	li	$t0, 64
	bge	$a2, $t0, .Lashr_sign
	addiu	$a2, $a2, -32
	srav	$v0, $v1, $a2		/* lo = hi >> (n-32) */
	sra	$v1, $v1, 31		/* sign extension */
	jr	$ra
.Lashr_sign:
	sra	$v1, $v1, 31
	move	$v0, $v1
.Lashr_done:
	jr	$ra

/* __lshrdi3(shift, a_lo, a_hi) -> $v0:$v1   (64-bit logical right shift) */
	.globl __lshrdi3
__lshrdi3:
	lw	$a2, 0($sp)
	lw	$v0, 4($sp)
	lw	$v1, 8($sp)
	li	$t0, 32
	bge	$a2, $t0, .Llshr_ge32
	beqz	$a2, .Llshr_done
	srlv	$v0, $v0, $a2		/* lo >> n */
	subu	$t1, $t0, $a2		/* 32 - n */
	sllv	$t2, $v1, $t1		/* hi << (32-n) */
	or	$v0, $v0, $t2
	srlv	$v1, $v1, $a2		/* hi >> n */
	jr	$ra
.Llshr_ge32:
	li	$t0, 64
	bge	$a2, $t0, .Llshr_zero
	addiu	$a2, $a2, -32
	srlv	$v0, $v1, $a2		/* lo = hi >> (n-32) */
	li	$v1, 0
	jr	$ra
.Llshr_zero:
	li	$v0, 0
	li	$v1, 0
.Llshr_done:
	jr	$ra

/* void *__scrt_arena_alloc(int size);
 *   Bump allocator.  Aligns size up to 4 bytes.  Returns pointer in $v0. */
	.globl __scrt_arena_alloc
__scrt_arena_alloc:
	addiu	$a0, $a0, 7
	li	$t1, -8
	and	$a0, $a0, $t1		/* round size up to 8 */
	la	$t0, __scrt_arena_ptr
	lw	$t2, 0($t0)		/* $t2 = current pointer */
	addiu	$t2, $t2, 7
	and	$t2, $t2, $t1		/* 8-align the base (return value) */
	addu	$t3, $t2, $a0		/* $t3 = new pointer */
	sw	$t3, 0($t0)
	move	$v0, $t2
	jr	$ra

/* void __scrt_arena_reset(void); */
	.globl __scrt_arena_reset
__scrt_arena_reset:
	la	$t0, __scrt_arena_ptr
	la	$t1, __moo_arena
	sw	$t1, 0($t0)
	jr	$ra

/* __cont_capture()
 *   Called by IR_CAPTURE inline code after pushing $s0-$s7.
 *   The jal return address ($ra) is on the stack as part of the captured
 *   segment (pushed here).
 *
 *   Reads the 12-byte mark slot via __cont_mark_sp, bump-allocates a buffer
 *   in __cont_arena, copies the stack segment from capture_sp to mark_sp,
 *   then longjmps to the mark's re-entry label with $v0 = buffer address
 *   (nonzero).
 *
 *   On entry:  $s0-$s7 on stack (pushed by IR_CAPTURE inline code)
 *              $ra = return address to IR_CAPTURE resume point
 *   Clobbers:  all regs (callee-saves are in the captured segment) */
	.globl __cont_capture
__cont_capture:
	addiu	$sp, $sp, -4
	sw	$ra, 0($sp)		/* save return address on stack */
	move	$t2, $sp		/* $t2 = capture_sp */
	move	$t3, $fp		/* $t3 = capture_fp */

	/* read 12-byte mark slot */
	la	$t0, __cont_mark_sp
	lw	$t0, 0($t0)		/* $t0 = mark slot pointer */
	lw	$t4, 0($t0)		/* $t4 = mark's saved_fp */
	lw	$t5, 4($t0)		/* $t5 = mark's saved_sp */
	lw	$t6, 8($t0)		/* $t6 = mark's re-entry PC */

	/* size = mark_sp - capture_sp (stack grows down) */
	subu	$a2, $t5, $t2		/* $a2 = size */

	/* bump-allocate: 12-byte header + size bytes */
	la	$t0, __cont_arena_ptr
	lw	$v0, 0($t0)		/* $v0 = buf */

	/* write buffer header [capture_sp, capture_fp, size] */
	sw	$t2, 0($v0)
	sw	$t3, 4($v0)
	sw	$a2, 8($v0)

	/* advance arena pointer past this buffer */
	addu	$t1, $v0, $a2
	addiu	$t1, $t1, 12
	sw	$t1, 0($t0)

	/* copy stack segment: capture_sp -> buf+12 */
	addiu	$a3, $v0, 12		/* $a3 = dst (buf + 12) */
	move	$a1, $t2		/* $a1 = src (capture_sp) */
	move	$a0, $a2		/* $a0 = remaining bytes */
	beqz	$a0, .Lcap_done
.Lcap_loop:
	lw	$t1, 0($a1)
	sw	$t1, 0($a3)
	addiu	$a1, $a1, 4
	addiu	$a3, $a3, 4
	addiu	$a0, $a0, -4
	bnez	$a0, .Lcap_loop
.Lcap_done:

	/* longjmp to mark: restore FP/SP, jump to re-entry label */
	move	$fp, $t4		/* restore mark's FP */
	move	$sp, $t5		/* restore mark's SP */
	jr	$t6			/* $v0 = buf (nonzero) */

/* __cont_resume(buf, value)
 *   Restores the captured stack segment and returns into it.  The saved $ra
 *   on the stack (pushed by __cont_capture) is popped by the epilogue,
 *   landing at the IR_CAPTURE resume point.
 *
 *   On entry:  0($sp) = buf pointer, 4($sp) = resume value */
	.globl __cont_resume
__cont_resume:
	lw	$a3, 0($sp)		/* $a3 = buf */
	lw	$a1, 4($sp)		/* $a1 = resume value */

	/* read buffer header */
	lw	$t2, 0($a3)		/* $t2 = capture_sp */
	lw	$t3, 4($a3)		/* $t3 = capture_fp */
	lw	$a2, 8($a3)		/* $a2 = size */

	/* restore FP and SP to captured state */
	move	$fp, $t3
	move	$sp, $t2

	/* copy stack data back: buf+12 -> capture_sp */
	addiu	$t4, $a3, 12		/* $t4 = src (buf + 12) */
	move	$t5, $sp		/* $t5 = dst (capture_sp) */
	beqz	$a2, .Lres_done
.Lres_loop:
	lw	$t1, 0($t4)
	sw	$t1, 0($t5)
	addiu	$t4, $t4, 4
	addiu	$t5, $t5, 4
	addiu	$a2, $a2, -4
	bnez	$a2, .Lres_loop
.Lres_done:

	move	$v0, $a1		/* $v0 = resume value */
	lw	$ra, 0($sp)		/* restore $ra (saved by __cont_capture) */
	addiu	$sp, $sp, 4
	jr	$ra			/* return to IR_CAPTURE resume point */

	.data
	.align	2
	.globl __cont_mark_sp
__cont_mark_sp:
	.word	0
	.globl	__cont_arena_ptr
__cont_arena_ptr:
	.word	__cont_arena
__scrt_arena_ptr:
	.word	__moo_arena

	.bss
	.align	2
__cont_arena:
	.space	65536
__moo_arena:
	.space	65536
	.space	65536
	.align	3		/* o32 requires an 8-byte-aligned stack: a 64-bit
				   stack argument (a long long / double vararg)
				   is read at an 8-aligned offset from the arg
				   base, so the stack pointer must be 8-aligned */
stack_top:
