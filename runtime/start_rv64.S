/* start_rv64.S - minimal RISC-V RV64 (LP64) runtime for Linux user-mode.
 *
 * The cc corpus programs are freestanding: a main() whose return value is the
 * process exit code, linked against this crt and the varargs helper only. This
 * provides _start and the handful of syscalls a test might touch. The RISC-V
 * Linux syscall numbers are the generic set, identical to RV32 (write 64, read
 * 63, exit 93, openat 56, close 57); only the register and stack widths differ,
 * so the entry sequence uses ld / 8-byte argv strides.
 *
 * _start reads argc/argv from the entry stack, switches to a private stack,
 * calls main(argc, argv), runs a weak __libc_fini if one is linked, and exits
 * with main's return value.
 */

	.text
	.globl _start
	.weak  __libc_fini
	.weak  environ

	.type	_start,@function
_start:
	mv	t0, sp			/* entry stack: argc at 0(sp), argv above */
	la	sp, stack_top		/* switch to our own, larger stack */
	andi	sp, sp, -16		/* 16-align */
	ld	a0, 0(t0)		/* argc */
	addi	a1, t0, 8		/* argv (8-byte pointers) */
	slli	t1, a0, 3		/* envp = argv + (argc+1) pointers */
	add	t1, a1, t1
	addi	t1, t1, 8
	la	t2, environ
	beqz	t2, 1f
	sd	t1, 0(t2)
1:
	jal	ra, main
	mv	s1, a0			/* preserve main's return across the finalizer */
	la	t0, __libc_fini
	beqz	t0, 1f
	jalr	t0
1:
	mv	a0, s1
	li	a7, 93			/* exit */
	ecall
2:	j	2b
	.size	_start,.-_start

/* int write(int fd, const char *buf, long n); */
	.globl write
	.type	write,@function
write:
	li	a7, 64
	ecall
	ret
	.size	write,.-write

/* long read(int fd, char *buf, long n); */
	.globl read
	.type	read,@function
read:
	li	a7, 63
	ecall
	ret
	.size	read,.-read

/* int openat(int dirfd, const char *path, int flags, int mode); */
	.globl openat
	.type	openat,@function
openat:
	li	a7, 56
	ecall
	ret
	.size	openat,.-openat

/* int open(const char *path, int flags, int mode) -> openat(AT_FDCWD, ...). */
	.globl open
	.type	open,@function
open:
	mv	a3, a2
	mv	a2, a1
	mv	a1, a0
	li	a0, -100		/* AT_FDCWD */
	li	a7, 56
	ecall
	ret
	.size	open,.-open

/* int close(int fd); */
	.globl close
	.type	close,@function
close:
	li	a7, 57
	ecall
	ret
	.size	close,.-close

/* void exit(int status); (weak) and void _exit(int status); */
	.weak  exit
	.globl _exit
	.type	exit,@function
	.type	_exit,@function
exit:
_exit:
	li	a7, 93
	ecall
1:	j	1b
	.size	exit,.-exit
	.size	_exit,.-_exit

	.bss
	.align	4
	.space	65536
stack_top:
