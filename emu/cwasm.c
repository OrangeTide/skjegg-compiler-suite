/* cwasm.c : compact WASM 1.0 interpreter */
/*
 * MIT No Attribution
 *
 * Copyright 2026 Jon Mayo <jon@rm-f.net>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this
 * software and associated documentation files (the "Software"), to deal in the Software
 * without restriction, including without limitation the rights to use, copy, modify,
 * merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
 * PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

/* Define STAND_ALONE to build a small command-line utility.
 * suitable for general use and used for the internal testing
 */

/* The WASI layer and the command line utility call POSIX: ask for it
 * before the first header, so that -std=c99 still builds.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "cwasm.h"

#include <fenv.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/****************************************************************
 * Tunable limits. Override any of these with -D at build time.
 ****************************************************************/

#ifndef CWASM_STACK_SIZE
#define CWASM_STACK_SIZE 16384	/* value stack slots */
#endif
#ifndef CWASM_CALL_DEPTH
#define CWASM_CALL_DEPTH 512	/* nested calls */
#endif
#ifndef CWASM_CTRL_SIZE
#define CWASM_CTRL_SIZE 1024	/* nested blocks, over all frames */
#endif
#ifndef CWASM_MAX_PAGES
#define CWASM_MAX_PAGES 1024	/* linear memory ceiling: 64 MB */
#endif
#ifndef CWASM_MAX_LOCALS
#define CWASM_MAX_LOCALS 4096	/* locals in one function */
#endif

#define CWASM_PAGE_SIZE 65536
#define CWASM_PAGE_LIMIT 65536		/* a memory may declare at most 4 GiB */
#define CWASM_NO_FUNC 0xffffffffu	/* empty table element */

/****************************************************************
 * Byte order. WASM linear memory is little-endian.
 ****************************************************************/

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define CWASM_BIG_ENDIAN 1
#else
#define CWASM_BIG_ENDIAN 0
#endif

#if CWASM_BIG_ENDIAN
#if defined(__GNUC__)
#define BSWAP16(x) __builtin_bswap16(x)
#define BSWAP32(x) __builtin_bswap32(x)
#define BSWAP64(x) __builtin_bswap64(x)
#else
#define BSWAP16(x) ((uint16_t)(((x) >> 8) | ((x) << 8)))
#define BSWAP32(x) ((uint32_t)(((x) >> 24) | (((x) >> 8) & 0xff00) | \
                               (((x) << 8) & 0xff0000) | ((x) << 24)))
#define BSWAP64(x) ((uint64_t)(((uint64_t)BSWAP32((uint32_t)(x)) << 32) | \
                               BSWAP32((uint32_t)((x) >> 32))))
#endif
#else
#define BSWAP16(x) (x)
#define BSWAP32(x) (x)
#define BSWAP64(x) (x)
#endif

static uint16_t
ld16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, 2);
	return BSWAP16(v);
}

static uint32_t
ld32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return BSWAP32(v);
}

static uint64_t
ld64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, 8);
	return BSWAP64(v);
}

static void
st16(uint8_t *p, uint16_t v)
{
	v = BSWAP16(v);
	memcpy(p, &v, 2);
}

static void
st32(uint8_t *p, uint32_t v)
{
	v = BSWAP32(v);
	memcpy(p, &v, 4);
}

static void
st64(uint8_t *p, uint64_t v)
{
	v = BSWAP64(v);
	memcpy(p, &v, 8);
}

/****************************************************************
 * Bit counting
 ****************************************************************/

#if defined(__GNUC__)
#define CLZ32(v) ((v) ? (uint32_t)__builtin_clz(v) : 32u)
#define CTZ32(v) ((v) ? (uint32_t)__builtin_ctz(v) : 32u)
#define POP32(v) ((uint32_t)__builtin_popcount(v))
#define CLZ64(v) ((v) ? (uint32_t)__builtin_clzll(v) : 64u)
#define CTZ64(v) ((v) ? (uint32_t)__builtin_ctzll(v) : 64u)
#define POP64(v) ((uint32_t)__builtin_popcountll(v))
#else
static uint32_t
clz64(uint64_t v)
{
	uint32_t n = 0;

	if (!v) return 64;
	while (!(v >> 63)) {
		v <<= 1;
		n++;
	}
	return n;
}

static uint32_t
ctz64(uint64_t v)
{
	uint32_t n = 0;

	if (!v) return 64;
	while (!(v & 1)) {
		v >>= 1;
		n++;
	}
	return n;
}

static uint32_t
pop64(uint64_t v)
{
	uint32_t n = 0;

	while (v) {
		v &= v - 1;
		n++;
	}
	return n;
}

#define CLZ32(v) (clz64((uint64_t)(uint32_t)(v)) - 32)
#define CTZ32(v) ((v) ? ctz64(v) : 32u)
#define POP32(v) pop64((uint32_t)(v))
#define CLZ64(v) clz64(v)
#define CTZ64(v) ctz64(v)
#define POP64(v) pop64(v)
#endif

/****************************************************************
 * Instance state
 ****************************************************************/

/* A function signature. Parameter and result types are read in place
 * from the module's type section rather than copied.
 */
struct ftype {
	const uint8_t *param;
	const uint8_t *result;
	uint32_t nparam;
	uint32_t nresult;
};

struct func {
	uint32_t type;
	uint32_t code;		/* offset of the first instruction */
	uint32_t code_end;	/* offset of the body's closing 'end' */
	uint32_t nlocals;	/* locals beyond the parameters */
	uint32_t max_stack;	/* deepest the body's operand stack goes */
	cwasm_hostfn host;	/* imported functions only */
	void *udata;
	const uint8_t *imod;	/* import names: not NUL terminated */
	const uint8_t *iname;
	uint32_t imod_len;
	uint32_t iname_len;
	uint8_t imported;
};

struct global {
	cwasm_val val;
	uint8_t type;
	uint8_t mut;
};

struct export {
	const uint8_t *name;
	uint32_t len;
	uint32_t idx;
	uint8_t kind;
};

/* One block/loop/if, located at load time so that branches are O(1). */
struct block {
	uint32_t pc;		/* offset of the block opcode */
	uint32_t else_pc;	/* offset of 'else', or 0 for none */
	uint32_t end_pc;	/* offset of the matching 'end' */
	uint8_t arity;		/* result values a branch here carries */
	uint8_t loop;
};

/* A live branch target on the control stack. */
struct label {
	uint32_t pc;		/* where a branch here resumes */
	uint32_t sp;		/* value stack depth on entry */
	uint8_t arity;
	uint8_t loop;
};

struct frame {
	uint32_t fidx;
	uint32_t ret_pc;
	uint32_t locals;	/* value stack index of local 0 */
	uint32_t cp;		/* control stack depth on entry */
};

/* A data section segment, kept for memory.init and data.drop. */
struct segment {
	const uint8_t *data;
	uint32_t len;
};

struct wasi_state {
	int argc;
	int envc;
	char **argv;
	char **envp;
	uint64_t rng;		/* fallback entropy for random_get */
};

struct cwasm {
	const uint8_t *bytes;	/* the module, owned by the caller */
	uint32_t len;

	struct ftype *types;
	struct func *funcs;
	struct global *globals;
	struct export *exports;
	struct block *blocks;
	struct block **bmap;	/* open-addressed index of blocks by pc */
	struct segment *segs;
	uint32_t *table;

	uint32_t ntypes;
	uint32_t nfuncs;
	uint32_t nimports;	/* imported functions, always first in funcs */
	uint32_t nglobals;
	uint32_t nimport_globals;	/* imported globals, first in globals */
	uint32_t nexports;
	uint32_t nblocks;
	uint32_t nblocks_cap;
	uint32_t bmask;
	uint32_t nsegs;
	uint32_t ntable;

	uint8_t *mem;
	size_t mem_size;
	uint32_t pages;
	uint32_t max_pages;

	uint32_t ndatadecl;	/* data segments the data count section declares */
	int has_datacount;

	uint32_t start;
	int has_start;
	int exit_code;

	cwasm_val *stack;
	struct frame *frames;
	struct label *ctrl;
	uint32_t sp;

	struct wasi_state wasi;
};

/****************************************************************
 * Binary reader
 ****************************************************************/

struct rd {
	const uint8_t *buf;
	uint32_t pos;
	uint32_t end;
	int err;
};

static uint8_t
rd_byte(struct rd *r)
{
	if (r->pos >= r->end) {
		r->err = CWASM_ETRUNC;
		return 0;
	}
	return r->buf[r->pos++];
}

static uint64_t
rd_uleb(struct rd *r, int bits)
{
	uint64_t v = 0;
	int shift = 0;

	for (;;) {
		uint8_t b = rd_byte(r);

		if (r->err) return 0;
		v |= (uint64_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) break;
		shift += 7;
		if (shift >= bits) {
			r->err = CWASM_EFORMAT;
			return 0;
		}
	}
	return v;
}

static uint32_t
rd_u32(struct rd *r)
{
	return (uint32_t)rd_uleb(r, 32);
}

/* Signed LEB128. The value accumulates unsigned: the final byte of a
 * ten byte i64 shifts into the sign bit, which is undefined for a signed
 * left shift.
 */
static int64_t
rd_sleb(struct rd *r, int bits)
{
	uint64_t v = 0;
	int shift = 0;
	uint8_t b;

	do {
		b = rd_byte(r);
		if (r->err) return 0;
		if (shift < 64)
			v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
		if (shift > bits + 7) {
			r->err = CWASM_EFORMAT;
			return 0;
		}
	} while (b & 0x80);

	if (shift < 64 && (b & 0x40))
		v |= ~(uint64_t)0 << shift;
	return (int64_t)v;
}

/** Claim n bytes and return a pointer into the module, or NULL. */
static const uint8_t *
rd_block(struct rd *r, uint32_t n)
{
	const uint8_t *p = r->buf + r->pos;

	if (n > r->end - r->pos) {
		r->err = CWASM_ETRUNC;
		return NULL;
	}
	r->pos += n;
	return p;
}

/****************************************************************
 * Immediate operands, read from already-scanned code
 ****************************************************************/

/* These skip the bounds and length checks of the rd_* readers: every
 * code body is walked once by check_code() at load time, so immediates
 * inside a function body are known to be well formed.
 */

static uint32_t
imm_u32(const uint8_t *p, uint32_t *ppc)
{
	uint32_t pos = *ppc, v, shift;
	uint8_t b = p[pos++];

	if (b < 0x80) {			/* one byte covers the common case */
		*ppc = pos;
		return b;
	}
	v = b & 0x7f;
	shift = 7;
	do {
		b = p[pos++];
		v |= (uint32_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);

	*ppc = pos;
	return v;
}

static int64_t
imm_sleb(const uint8_t *p, uint32_t *ppc)
{
	uint32_t pos = *ppc;
	uint64_t v = 0;
	int shift = 0;
	uint8_t b = p[pos];

	if (b < 0x80) {			/* one byte: value in -64..63 */
		*ppc = pos + 1;
		return (b & 0x40) ? (int64_t)b - 0x80 : (int64_t)b;
	}

	do {
		b = p[pos++];
		if (shift < 64)
			v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);

	if (shift < 64 && (b & 0x40))
		v |= ~(uint64_t)0 << shift;
	*ppc = pos;
	return (int64_t)v;
}

/****************************************************************
 * Float helpers with WASM semantics
 ****************************************************************/

static float
f32_min(float a, float b)
{
	if (isnan(a) || isnan(b)) return (float)NAN;
	if (a == b) return signbit(a) ? a : b;	/* -0.0 < +0.0 */
	return a < b ? a : b;
}

static float
f32_max(float a, float b)
{
	if (isnan(a) || isnan(b)) return (float)NAN;
	if (a == b) return signbit(a) ? b : a;
	return a > b ? a : b;
}

static double
f64_min(double a, double b)
{
	if (isnan(a) || isnan(b)) return (double)NAN;
	if (a == b) return signbit(a) ? a : b;
	return a < b ? a : b;
}

static double
f64_max(double a, double b)
{
	if (isnan(a) || isnan(b)) return (double)NAN;
	if (a == b) return signbit(a) ? b : a;
	return a > b ? a : b;
}

/****************************************************************
 * Block index
 ****************************************************************/

static int
add_block(struct cwasm *vm, uint32_t pc, uint8_t type, int loop,
          uint32_t *idx)
{
	struct block *b;

	if (vm->nblocks == vm->nblocks_cap) {
		uint32_t cap = vm->nblocks_cap ? vm->nblocks_cap * 2 : 64;
		struct block *p = realloc(vm->blocks, cap * sizeof *p);

		if (!p) return CWASM_ENOMEM;
		vm->blocks = p;
		vm->nblocks_cap = cap;
	}
	b = &vm->blocks[vm->nblocks];
	b->pc = pc;
	b->else_pc = 0;
	b->end_pc = 0;
	b->loop = (uint8_t)(loop != 0);
	b->arity = (uint8_t)(!loop && type != CWASM_VOID);
	*idx = vm->nblocks++;
	return CWASM_OK;
}

static uint32_t
block_hash(uint32_t pc)
{
	return pc * 2654435761u;
}

/** Build the pc to block index once all code has been scanned. */
static int
build_bmap(struct cwasm *vm)
{
	uint32_t size = 16, i;

	while (size < vm->nblocks * 2)
		size <<= 1;
	vm->bmap = calloc(size, sizeof *vm->bmap);
	if (!vm->bmap) return CWASM_ENOMEM;
	vm->bmask = size - 1;

	for (i = 0; i < vm->nblocks; i++) {
		uint32_t h = block_hash(vm->blocks[i].pc) & vm->bmask;

		while (vm->bmap[h])
			h = (h + 1) & vm->bmask;
		vm->bmap[h] = &vm->blocks[i];
	}
	return CWASM_OK;
}

static struct block *
find_block(struct cwasm *vm, uint32_t pc)
{
	uint32_t h = block_hash(pc) & vm->bmask;

	while (vm->bmap[h]) {
		if (vm->bmap[h]->pc == pc)
			return vm->bmap[h];
		h = (h + 1) & vm->bmask;
	}
	return NULL;
}

/****************************************************************
 * Validation
 ****************************************************************/

/* Internal value type codes. These are the encodings from the binary
 * format, plus V_NONE for "no value" and V_ANY for the polymorphic type
 * that unreachable code produces.
 */
#define V_NONE 0
#define V_ANY 1
#define V_I32 CWASM_I32
#define V_I64 CWASM_I64
#define V_F32 CWASM_F32
#define V_F64 CWASM_F64

/* The numeric opcodes come in runs that share a signature, so they are
 * described as ranges rather than one entry per opcode. in[1] is the
 * operand popped first; V_NONE means the run is unary.
 */
static const struct oprange {
	uint8_t first, last;
	uint8_t in[2];
	uint8_t out;
} opranges[] = {
	{ 0x45, 0x45, { V_I32, V_NONE }, V_I32 },	/* i32.eqz */
	{ 0x46, 0x4f, { V_I32, V_I32 },  V_I32 },	/* i32 compare */
	{ 0x50, 0x50, { V_I64, V_NONE }, V_I32 },	/* i64.eqz */
	{ 0x51, 0x5a, { V_I64, V_I64 },  V_I32 },	/* i64 compare */
	{ 0x5b, 0x60, { V_F32, V_F32 },  V_I32 },	/* f32 compare */
	{ 0x61, 0x66, { V_F64, V_F64 },  V_I32 },	/* f64 compare */
	{ 0x67, 0x69, { V_I32, V_NONE }, V_I32 },	/* i32 bit counts */
	{ 0x6a, 0x78, { V_I32, V_I32 },  V_I32 },	/* i32 arithmetic */
	{ 0x79, 0x7b, { V_I64, V_NONE }, V_I64 },	/* i64 bit counts */
	{ 0x7c, 0x8a, { V_I64, V_I64 },  V_I64 },	/* i64 arithmetic */
	{ 0x8b, 0x91, { V_F32, V_NONE }, V_F32 },	/* f32 unary */
	{ 0x92, 0x98, { V_F32, V_F32 },  V_F32 },	/* f32 binary */
	{ 0x99, 0x9f, { V_F64, V_NONE }, V_F64 },	/* f64 unary */
	{ 0xa0, 0xa6, { V_F64, V_F64 },  V_F64 },	/* f64 binary */
	{ 0xa7, 0xa7, { V_I64, V_NONE }, V_I32 },	/* i32.wrap_i64 */
	{ 0xa8, 0xa9, { V_F32, V_NONE }, V_I32 },	/* i32.trunc_f32 */
	{ 0xaa, 0xab, { V_F64, V_NONE }, V_I32 },	/* i32.trunc_f64 */
	{ 0xac, 0xad, { V_I32, V_NONE }, V_I64 },	/* i64.extend_i32 */
	{ 0xae, 0xaf, { V_F32, V_NONE }, V_I64 },	/* i64.trunc_f32 */
	{ 0xb0, 0xb1, { V_F64, V_NONE }, V_I64 },	/* i64.trunc_f64 */
	{ 0xb2, 0xb3, { V_I32, V_NONE }, V_F32 },	/* f32.convert_i32 */
	{ 0xb4, 0xb5, { V_I64, V_NONE }, V_F32 },	/* f32.convert_i64 */
	{ 0xb6, 0xb6, { V_F64, V_NONE }, V_F32 },	/* f32.demote_f64 */
	{ 0xb7, 0xb8, { V_I32, V_NONE }, V_F64 },	/* f64.convert_i32 */
	{ 0xb9, 0xba, { V_I64, V_NONE }, V_F64 },	/* f64.convert_i64 */
	{ 0xbb, 0xbb, { V_F32, V_NONE }, V_F64 },	/* f64.promote_f32 */
	{ 0xbc, 0xbc, { V_F32, V_NONE }, V_I32 },	/* i32.reinterpret */
	{ 0xbd, 0xbd, { V_F64, V_NONE }, V_I64 },	/* i64.reinterpret */
	{ 0xbe, 0xbe, { V_I32, V_NONE }, V_F32 },	/* f32.reinterpret */
	{ 0xbf, 0xbf, { V_I64, V_NONE }, V_F64 },	/* f64.reinterpret */
	{ 0xc0, 0xc1, { V_I32, V_NONE }, V_I32 },	/* i32.extendN_s */
	{ 0xc2, 0xc4, { V_I64, V_NONE }, V_I64 },	/* i64.extendN_s */
};

/* Loads and stores, indexed by opcode - 0x28: the natural alignment as a
 * power of two, which the alignment immediate may not exceed, and the
 * type loaded or stored.
 */
static const struct memop {
	uint8_t align;
	uint8_t type;
} memops[] = {
	{ 2, V_I32 }, { 3, V_I64 }, { 2, V_F32 }, { 3, V_F64 },	/* 0x28 */
	{ 0, V_I32 }, { 0, V_I32 }, { 1, V_I32 }, { 1, V_I32 },	/* 0x2c */
	{ 0, V_I64 }, { 0, V_I64 }, { 1, V_I64 }, { 1, V_I64 },	/* 0x30 */
	{ 2, V_I64 }, { 2, V_I64 },				/* 0x34 */
	{ 2, V_I32 }, { 3, V_I64 }, { 2, V_F32 }, { 3, V_F64 },	/* 0x36 */
	{ 0, V_I32 }, { 1, V_I32 },				/* 0x3a */
	{ 0, V_I64 }, { 1, V_I64 }, { 2, V_I64 },		/* 0x3c */
};

/* One block, loop or if on the validator's control stack. */
struct vframe {
	uint32_t height;	/* type stack depth on entry */
	uint8_t label;		/* value a branch to this label carries */
	uint8_t result;		/* value present at the matching end */
	uint8_t unreachable;	/* the rest of this block cannot run */
	uint8_t kind;		/* the opcode that opened it */
};

/* Working state for checking one function body. The buffers are
 * allocated once per module and reused for every function.
 */
struct validate {
	struct cwasm *vm;
	uint8_t *vals;		/* type stack */
	uint32_t nvals;
	uint32_t maxvals;	/* high water mark: the frame's stack need */
	struct vframe *frames;
	uint32_t nframes;
	uint8_t *locals;	/* parameter types, then declared locals */
	uint32_t nlocals;
	uint8_t result;		/* the function's result type */
	int err;
};

static void
v_fail(struct validate *v)
{
	if (!v->err) v->err = CWASM_EINVALID;
}

static void
v_push(struct validate *v, uint8_t type)
{
	if (type == V_NONE) return;
	if (v->nvals >= CWASM_STACK_SIZE) {
		if (!v->err) v->err = CWASM_ELIMIT;
		return;
	}
	v->vals[v->nvals++] = type;
	if (v->nvals > v->maxvals) v->maxvals = v->nvals;
}

/** Pop one value, or V_ANY where unreachable code makes the type free. */
static uint8_t
v_pop(struct validate *v)
{
	struct vframe *f = &v->frames[v->nframes - 1];

	if (v->nvals > f->height)
		return v->vals[--v->nvals];
	if (!f->unreachable)
		v_fail(v);		/* the block's operands ran out */
	return V_ANY;
}

/* V_NONE pops nothing, mirroring v_push(): a void block, a void return
 * and an unconditional branch to a void label all expect an empty stack.
 */
static void
v_pop_expect(struct validate *v, uint8_t want)
{
	uint8_t got;

	if (want == V_NONE) return;
	got = v_pop(v);
	if (want != V_ANY && got != V_ANY && got != want)
		v_fail(v);
}

/** Discard the rest of the block: code after a branch is unreachable. */
static void
v_unreachable(struct validate *v)
{
	struct vframe *f = &v->frames[v->nframes - 1];

	v->nvals = f->height;
	f->unreachable = 1;
}

static void
v_push_frame(struct validate *v, uint8_t kind, uint8_t result)
{
	struct vframe *f;

	if (v->nframes >= CWASM_CTRL_SIZE) {
		if (!v->err) v->err = CWASM_ELIMIT;
		return;
	}
	f = &v->frames[v->nframes++];
	f->height = v->nvals;
	f->result = result;
	/* A branch to a loop repeats it, so it carries no result. */
	f->label = kind == 0x03 ? V_NONE : result;
	f->unreachable = 0;
	f->kind = kind;
}

/** Close a block: its result, and only its result, must be on the stack. */
static void
v_pop_frame(struct validate *v)
{
	struct vframe *f = &v->frames[v->nframes - 1];
	uint8_t result = f->result;
	uint32_t height = f->height;

	v_pop_expect(v, result);
	if (v->nvals != height) v_fail(v);
	v->nvals = height;
	v->nframes--;
	v_push(v, result);
}

/** Check a branch to the label depth levels out. */
static void
v_branch(struct validate *v, uint32_t depth)
{
	uint8_t label;

	if (depth >= v->nframes) {
		v_fail(v);
		return;
	}
	label = v->frames[v->nframes - 1 - depth].label;
	if (label != V_NONE) {
		/* The branch carries the value; br_if leaves it behind. */
		v_pop_expect(v, label);
		v_push(v, label);
	}
}

static int
check_valtype(uint8_t t)
{
	switch (t) {
	case CWASM_I32:
	case CWASM_I64:
	case CWASM_F32:
	case CWASM_F64:
		return CWASM_OK;
	default:
		return CWASM_EUNSUP;	/* a reference or vector type */
	}
}

static int
check_blocktype(uint8_t t)
{
	return t == CWASM_VOID ? CWASM_OK : check_valtype(t);
}

/** Type check one numeric opcode from the signature ranges. */
static int
check_numeric(struct validate *v, uint8_t op)
{
	size_t i;

	for (i = 0; i < sizeof opranges / sizeof *opranges; i++) {
		const struct oprange *o = &opranges[i];

		if (op < o->first || op > o->last) continue;
		if (o->in[1] != V_NONE) v_pop_expect(v, o->in[1]);
		v_pop_expect(v, o->in[0]);
		v_push(v, o->out);
		return CWASM_OK;
	}
	return CWASM_EFORMAT;		/* not a WASM 1.0 opcode */
}

/** Type check one load or store, including its alignment immediate. */
static int
check_memop(struct validate *v, struct rd *r, uint8_t op)
{
	const struct memop *m = &memops[op - 0x28];
	uint32_t align = rd_u32(r);

	rd_u32(r);			/* offset */
	if (r->err) return r->err;
	if (!v->vm->mem) return CWASM_EINVALID;
	if (align > m->align) return CWASM_EINVALID;

	if (op < 0x36) {		/* load */
		v_pop_expect(v, V_I32);
		v_push(v, m->type);
	} else {
		v_pop_expect(v, m->type);
		v_pop_expect(v, V_I32);
	}
	return CWASM_OK;
}

/** Type check the saturating conversion and bulk memory opcodes. */
static int
check_prefixed(struct validate *v, struct rd *r)
{
	struct cwasm *vm = v->vm;
	uint32_t sub = rd_u32(r), seg;

	if (r->err) return r->err;
	switch (sub) {
	case 0x00: case 0x01:		/* i32.trunc_sat_f32 */
		v_pop_expect(v, V_F32);
		v_push(v, V_I32);
		break;
	case 0x02: case 0x03:		/* i32.trunc_sat_f64 */
		v_pop_expect(v, V_F64);
		v_push(v, V_I32);
		break;
	case 0x04: case 0x05:		/* i64.trunc_sat_f32 */
		v_pop_expect(v, V_F32);
		v_push(v, V_I64);
		break;
	case 0x06: case 0x07:		/* i64.trunc_sat_f64 */
		v_pop_expect(v, V_F64);
		v_push(v, V_I64);
		break;
	case 0x08:			/* memory.init */
	case 0x09:			/* data.drop */
		/* The data section follows the code section, so the data
		 * count section is what makes these checkable.
		 */
		seg = rd_u32(r);
		if (sub == 0x08) rd_u32(r);		/* memory index */
		if (r->err) return r->err;
		if (seg >= vm->ndatadecl) return CWASM_EINVALID;
		if (sub == 0x09) break;
		if (!vm->mem) return CWASM_EINVALID;
		v_pop_expect(v, V_I32);
		v_pop_expect(v, V_I32);
		v_pop_expect(v, V_I32);
		break;
	case 0x0a:			/* memory.copy */
	case 0x0b:			/* memory.fill */
		rd_u32(r);				/* memory index */
		if (sub == 0x0a) rd_u32(r);		/* source memory */
		if (r->err) return r->err;
		if (!vm->mem) return CWASM_EINVALID;
		v_pop_expect(v, V_I32);
		v_pop_expect(v, V_I32);
		v_pop_expect(v, V_I32);
		break;
	default:
		return CWASM_EUNSUP;
	}
	return CWASM_OK;
}

/** Walk one function body, validating it and locating its branch targets.
 *
 * The single pass does both jobs: each block, loop and if is paired with
 * its else and end for the runtime branch index, while the types flowing
 * through the body are checked against an abstract stack. The deepest
 * the operand stack reaches is recorded so that entering the function at
 * runtime is one comparison.
 */
static int
check_code(struct validate *v, struct rd *r, uint32_t end)
{
	struct cwasm *vm = v->vm;
	uint32_t open[CWASM_CTRL_SIZE];
	uint32_t depth = 0;
	int rc;

	v->nvals = 0;
	v->maxvals = 0;
	v->nframes = 0;
	v->err = CWASM_OK;
	v_push_frame(v, 0x00, v->result);	/* the body itself */

	while (r->pos < end) {
		uint32_t pc = r->pos;
		uint8_t op = rd_byte(r);
		struct vframe *f;
		uint32_t idx, n, i;

		if (r->err) return r->err;

		if (op >= 0x45 && op <= 0xc4) {
			rc = check_numeric(v, op);
		} else if (op >= 0x28 && op <= 0x3e) {
			rc = check_memop(v, r, op);
		} else if (op == 0xfc) {
			rc = check_prefixed(v, r);
		} else {
			rc = CWASM_OK;
			switch (op) {
			case 0x00:		/* unreachable */
				v_unreachable(v);
				break;
			case 0x01:		/* nop */
				break;
			case 0x02:		/* block */
			case 0x03:		/* loop */
			case 0x04: {		/* if */
				uint8_t bt = rd_byte(r);

				if (r->err) return r->err;
				rc = check_blocktype(bt);
				if (rc != CWASM_OK) break;
				if (op == 0x04) v_pop_expect(v, V_I32);
				if (depth >= CWASM_CTRL_SIZE)
					return CWASM_ELIMIT;
				rc = add_block(vm, pc, bt, op == 0x03,
				               &open[depth]);
				if (rc != CWASM_OK) break;
				depth++;
				v_push_frame(v, op,
				             bt == CWASM_VOID ? V_NONE : bt);
				break;
			}
			case 0x05:		/* else */
				if (!depth) return CWASM_EFORMAT;
				f = &v->frames[v->nframes - 1];
				if (f->kind != 0x04) {
					v_fail(v);
					break;
				}
				v_pop_expect(v, f->result);
				if (v->nvals != f->height) v_fail(v);
				v->nvals = f->height;
				f->unreachable = 0;
				f->kind = 0x05;		/* else arm seen */
				vm->blocks[open[depth - 1]].else_pc = pc;
				break;
			case 0x0b:		/* end */
				f = &v->frames[v->nframes - 1];
				/* an if without an else falls through, so
				 * it cannot produce a value */
				if (f->kind == 0x04 && f->result != V_NONE)
					v_fail(v);
				v_pop_frame(v);
				if (!depth) {
					if (v->err) return v->err;
					if (v->nvals !=
					    (v->result != V_NONE ? 1u : 0u))
						return CWASM_EINVALID;
					return r->pos == end ? CWASM_OK :
					    CWASM_EFORMAT;
				}
				vm->blocks[open[--depth]].end_pc = pc;
				break;
			case 0x0c:		/* br */
				idx = rd_u32(r);
				if (r->err) return r->err;
				v_branch(v, idx);
				v_unreachable(v);
				break;
			case 0x0d:		/* br_if */
				idx = rd_u32(r);
				if (r->err) return r->err;
				v_pop_expect(v, V_I32);
				v_branch(v, idx);
				break;
			case 0x0e: {		/* br_table */
				uint8_t label = V_ANY;

				n = rd_u32(r);
				if (r->err) return r->err;
				v_pop_expect(v, V_I32);
				for (i = 0; i <= n; i++) {
					uint32_t d = rd_u32(r);
					uint8_t t;

					if (r->err) return r->err;
					if (d >= v->nframes) {
						v_fail(v);
						break;
					}
					t = v->frames[v->nframes - 1 - d].label;
					if (label == V_ANY)
						label = t;
					else if (label != t)
						v_fail(v);	/* mixed arity */
					v_branch(v, d);
				}
				v_unreachable(v);
				break;
			}
			case 0x0f:		/* return */
				v_pop_expect(v, v->result);
				v_unreachable(v);
				break;
			case 0x10: {		/* call */
				struct ftype *t;

				idx = rd_u32(r);
				if (r->err) return r->err;
				if (idx >= vm->nfuncs) return CWASM_EINVALID;
				t = &vm->types[vm->funcs[idx].type];
				for (i = t->nparam; i > 0; i--)
					v_pop_expect(v, t->param[i - 1]);
				if (t->nresult) v_push(v, t->result[0]);
				break;
			}
			case 0x11: {		/* call_indirect */
				struct ftype *t;

				idx = rd_u32(r);
				rd_u32(r);	/* table index */
				if (r->err) return r->err;
				if (idx >= vm->ntypes || !vm->table)
					return CWASM_EINVALID;
				t = &vm->types[idx];
				v_pop_expect(v, V_I32);
				for (i = t->nparam; i > 0; i--)
					v_pop_expect(v, t->param[i - 1]);
				if (t->nresult) v_push(v, t->result[0]);
				break;
			}
			case 0x1a:		/* drop */
				v_pop(v);
				break;
			case 0x1b: {		/* select */
				uint8_t a, b;

				v_pop_expect(v, V_I32);
				a = v_pop(v);
				b = v_pop(v);
				if (a != V_ANY && b != V_ANY && a != b)
					v_fail(v);
				v_push(v, a == V_ANY ? b : a);
				break;
			}
			case 0x20:		/* local.get */
				idx = rd_u32(r);
				if (r->err) return r->err;
				if (idx >= v->nlocals) return CWASM_EINVALID;
				v_push(v, v->locals[idx]);
				break;
			case 0x21:		/* local.set */
			case 0x22:		/* local.tee */
				idx = rd_u32(r);
				if (r->err) return r->err;
				if (idx >= v->nlocals) return CWASM_EINVALID;
				v_pop_expect(v, v->locals[idx]);
				if (op == 0x22) v_push(v, v->locals[idx]);
				break;
			case 0x23:		/* global.get */
				idx = rd_u32(r);
				if (r->err) return r->err;
				if (idx >= vm->nglobals) return CWASM_EINVALID;
				v_push(v, vm->globals[idx].type);
				break;
			case 0x24:		/* global.set */
				idx = rd_u32(r);
				if (r->err) return r->err;
				if (idx >= vm->nglobals) return CWASM_EINVALID;
				if (!vm->globals[idx].mut)
					return CWASM_EINVALID;
				v_pop_expect(v, vm->globals[idx].type);
				break;
			case 0x3f:		/* memory.size */
				rd_u32(r);	/* memory index */
				if (r->err) return r->err;
				if (!vm->mem) return CWASM_EINVALID;
				v_push(v, V_I32);
				break;
			case 0x40:		/* memory.grow */
				rd_u32(r);	/* memory index */
				if (r->err) return r->err;
				if (!vm->mem) return CWASM_EINVALID;
				v_pop_expect(v, V_I32);
				v_push(v, V_I32);
				break;
			case 0x41:		/* i32.const */
				rd_sleb(r, 32);
				v_push(v, V_I32);
				break;
			case 0x42:		/* i64.const */
				rd_sleb(r, 64);
				v_push(v, V_I64);
				break;
			case 0x43:		/* f32.const */
				rd_block(r, 4);
				v_push(v, V_F32);
				break;
			case 0x44:		/* f64.const */
				rd_block(r, 8);
				v_push(v, V_F64);
				break;
			case 0xfd:		/* SIMD */
			case 0xfe:		/* threads */
				rc = CWASM_EUNSUP;
				break;
			default:
				rc = CWASM_EFORMAT;
				break;
			}
		}

		if (rc != CWASM_OK) return rc;
		if (v->err != CWASM_OK) return v->err;
		if (r->err) return r->err;
	}
	return CWASM_EFORMAT;		/* body ends without its final 'end' */
}

/****************************************************************
 * Section parsing
 ****************************************************************/

#define ALLOC(ptr, count) do { \
	(ptr) = calloc((count) ? (count) : 1, sizeof *(ptr)); \
	if (!(ptr)) return CWASM_ENOMEM; \
} while (0)

static int
grow_funcs(struct cwasm *vm, uint32_t extra)
{
	struct func *p;

	if (extra == 0) return CWASM_OK;	/* realloc(p, 0) may free p */
	if (extra > 0x100000) return CWASM_ELIMIT;
	p = realloc(vm->funcs, (vm->nfuncs + extra) * sizeof *p);
	if (!p) return CWASM_ENOMEM;
	memset(p + vm->nfuncs, 0, extra * sizeof *p);
	vm->funcs = p;
	vm->nfuncs += extra;
	return CWASM_OK;
}

static int
parse_types(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i, j;

	if (r->err) return r->err;
	ALLOC(vm->types, n);
	vm->ntypes = n;

	for (i = 0; i < n; i++) {
		struct ftype *t = &vm->types[i];

		if (rd_byte(r) != 0x60) return CWASM_EFORMAT;
		t->nparam = rd_u32(r);
		t->param = rd_block(r, t->nparam);
		t->nresult = rd_u32(r);
		t->result = rd_block(r, t->nresult);
		if (r->err) return r->err;
		if (t->nresult > 1) return CWASM_EUNSUP;

		for (j = 0; j < t->nparam + t->nresult; j++) {
			int rc = check_valtype(j < t->nparam ?
			    t->param[j] : t->result[j - t->nparam]);

			if (rc != CWASM_OK) return rc;
		}
	}
	return CWASM_OK;
}

static int
parse_limits(struct rd *r, uint32_t *min, uint32_t *max)
{
	uint8_t flags = rd_byte(r);

	*min = rd_u32(r);
	*max = (flags & 1) ? rd_u32(r) : 0;
	if (r->err) return r->err;
	if (flags & ~3u) return CWASM_EFORMAT;	/* bit 1: shared memory */
	if ((flags & 1) && *max < *min) return CWASM_EINVALID;
	return CWASM_OK;
}

static int
parse_memtype(struct cwasm *vm, struct rd *r)
{
	uint32_t min, max;
	int rc = parse_limits(r, &min, &max);

	if (rc != CWASM_OK) return rc;
	if (vm->mem) return CWASM_EFORMAT;	/* at most one memory */
	/* The declared size is invalid above 65536 pages, whatever this
	 * build can allocate; max is 0 when the type omits an upper bound.
	 */
	if (min > CWASM_PAGE_LIMIT || max > CWASM_PAGE_LIMIT)
		return CWASM_EINVALID;
	if (min > CWASM_MAX_PAGES) return CWASM_ELIMIT;

	vm->max_pages = max && max < CWASM_MAX_PAGES ? max : CWASM_MAX_PAGES;
	vm->pages = min;
	vm->mem_size = (size_t)min * CWASM_PAGE_SIZE;
	vm->mem = calloc(min ? min : 1, CWASM_PAGE_SIZE);
	if (!vm->mem) return CWASM_ENOMEM;
	return CWASM_OK;
}

static int
parse_tabletype(struct cwasm *vm, struct rd *r)
{
	uint32_t min, max, i;
	int rc;

	if (rd_byte(r) != 0x70) return CWASM_EUNSUP;	/* funcref only */
	rc = parse_limits(r, &min, &max);
	if (rc != CWASM_OK) return rc;
	if (vm->table) return CWASM_EFORMAT;
	if (min > 0x100000) return CWASM_ELIMIT;

	ALLOC(vm->table, min);
	vm->ntable = min;
	for (i = 0; i < min; i++)
		vm->table[i] = CWASM_NO_FUNC;
	return CWASM_OK;
}

static int
add_global(struct cwasm *vm, uint8_t type, uint8_t mut, cwasm_val val)
{
	struct global *p = realloc(vm->globals,
	                          (vm->nglobals + 1) * sizeof *p);

	if (!p) return CWASM_ENOMEM;
	vm->globals = p;
	p += vm->nglobals++;
	p->val = val;
	p->type = type;
	p->mut = mut;
	return CWASM_OK;
}

static int
parse_imports(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i;

	if (r->err) return r->err;

	for (i = 0; i < n; i++) {
		const uint8_t *mod, *name;
		uint32_t modlen, namelen;
		uint8_t kind;
		int rc;

		modlen = rd_u32(r);
		mod = rd_block(r, modlen);
		namelen = rd_u32(r);
		name = rd_block(r, namelen);
		kind = rd_byte(r);
		if (r->err) return r->err;

		switch (kind) {
		case 0x00: {				/* function */
			uint32_t type = rd_u32(r);
			struct func *f;

			if (r->err) return r->err;
			if (type >= vm->ntypes) return CWASM_EFORMAT;
			rc = grow_funcs(vm, 1);
			if (rc != CWASM_OK) return rc;
			f = &vm->funcs[vm->nfuncs - 1];
			f->type = type;
			f->imported = 1;
			f->imod = mod;
			f->imod_len = modlen;
			f->iname = name;
			f->iname_len = namelen;
			break;
		}
		case 0x01:				/* table */
			rc = parse_tabletype(vm, r);
			if (rc != CWASM_OK) return rc;
			break;
		case 0x02:				/* memory */
			rc = parse_memtype(vm, r);
			if (rc != CWASM_OK) return rc;
			break;
		case 0x03: {				/* global */
			uint8_t type = rd_byte(r);
			uint8_t mut = rd_byte(r);
			cwasm_val zero;

			if (r->err) return r->err;
			rc = check_valtype(type);
			if (rc != CWASM_OK) return rc;
			if (mut > 1) return CWASM_EFORMAT;
			zero.u64 = 0;
			rc = add_global(vm, type, mut, zero);
			if (rc != CWASM_OK) return rc;
			break;
		}
		default:
			return CWASM_EFORMAT;
		}
	}
	vm->nimports = vm->nfuncs;
	vm->nimport_globals = vm->nglobals;	/* only imports so far */
	return CWASM_OK;
}

static int
parse_funcs(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), base = vm->nfuncs, i;
	int rc;

	if (r->err) return r->err;
	rc = grow_funcs(vm, n);
	if (rc != CWASM_OK) return rc;

	for (i = 0; i < n; i++) {
		uint32_t type = rd_u32(r);

		if (r->err) return r->err;
		if (type >= vm->ntypes) return CWASM_EFORMAT;
		vm->funcs[base + i].type = type;
	}
	return CWASM_OK;
}

/** Evaluate a constant initializer expression of the expected type.
 *
 * MVP initializers are a single constant or a global.get. Only globals
 * declared earlier are in scope, which in a well formed module means the
 * imported ones.
 */
static int
init_expr(struct cwasm *vm, struct rd *r, cwasm_val *out, uint8_t expect)
{
	uint8_t op = rd_byte(r);
	uint8_t type;

	out->u64 = 0;
	switch (op) {
	case 0x41:				/* i32.const */
		out->i32 = (int32_t)rd_sleb(r, 32);
		type = CWASM_I32;
		break;
	case 0x42:				/* i64.const */
		out->i64 = rd_sleb(r, 64);
		type = CWASM_I64;
		break;
	case 0x43: {				/* f32.const */
		const uint8_t *p = rd_block(r, 4);

		if (p) out->u32 = ld32(p);
		type = CWASM_F32;
		break;
	}
	case 0x44: {				/* f64.const */
		const uint8_t *p = rd_block(r, 8);

		if (p) out->u64 = ld64(p);
		type = CWASM_F64;
		break;
	}
	case 0x23: {				/* global.get */
		uint32_t g = rd_u32(r);

		if (r->err) return r->err;
		/* A constant expression may read only an imported, immutable
		 * global: imports come first, and a later or mutable global
		 * has no defined value at instantiation.
		 */
		if (g >= vm->nimport_globals) return CWASM_EINVALID;
		if (vm->globals[g].mut) return CWASM_EINVALID;
		*out = vm->globals[g].val;
		type = vm->globals[g].type;
		break;
	}
	default:
		return CWASM_EFORMAT;
	}
	if (r->err) return r->err;
	if (type != expect) return CWASM_EINVALID;
	if (rd_byte(r) != 0x0b) return CWASM_EFORMAT;
	return r->err;
}

static int
parse_globals(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i;

	if (r->err) return r->err;

	for (i = 0; i < n; i++) {
		uint8_t type = rd_byte(r);
		uint8_t mut = rd_byte(r);
		cwasm_val val;
		int rc;

		if (r->err) return r->err;
		rc = check_valtype(type);
		if (rc != CWASM_OK) return rc;
		if (mut > 1) return CWASM_EFORMAT;
		rc = init_expr(vm, r, &val, type);
		if (rc != CWASM_OK) return rc;
		rc = add_global(vm, type, mut, val);
		if (rc != CWASM_OK) return rc;
	}
	return CWASM_OK;
}

/* Order two exports by name, so that a sort groups any duplicates. */
static int
export_name_cmp(const void *pa, const void *pb)
{
	const struct export *a = *(const struct export *const *)pa;
	const struct export *b = *(const struct export *const *)pb;
	uint32_t n = a->len < b->len ? a->len : b->len;
	int c = memcmp(a->name, b->name, n);

	if (c) return c;
	return (a->len > b->len) - (a->len < b->len);
}

/* Reject duplicate export names. Sorting pointers to the exports and
 * scanning adjacent pairs keeps this O(n log n), so a module declaring a
 * great many exports cannot turn validation into a quadratic scan.
 */
static int
check_export_names(struct cwasm *vm)
{
	const struct export **idx;
	uint32_t i;
	int rc = CWASM_OK;

	if (vm->nexports < 2) return CWASM_OK;
	idx = malloc(vm->nexports * sizeof *idx);
	if (!idx) return CWASM_ENOMEM;
	for (i = 0; i < vm->nexports; i++)
		idx[i] = &vm->exports[i];
	qsort(idx, vm->nexports, sizeof *idx, export_name_cmp);
	for (i = 1; i < vm->nexports; i++) {
		if (idx[i]->len == idx[i - 1]->len &&
		    !memcmp(idx[i]->name, idx[i - 1]->name, idx[i]->len)) {
			rc = CWASM_EINVALID;
			break;
		}
	}
	free(idx);
	return rc;
}

static int
parse_exports(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i;

	if (r->err) return r->err;
	ALLOC(vm->exports, n);
	vm->nexports = n;

	for (i = 0; i < n; i++) {
		struct export *e = &vm->exports[i];

		e->len = rd_u32(r);
		e->name = rd_block(r, e->len);
		e->kind = rd_byte(r);
		e->idx = rd_u32(r);
		if (r->err) return r->err;

		switch (e->kind) {
		case 0x00:
			if (e->idx >= vm->nfuncs) return CWASM_EINVALID;
			break;
		case 0x01:
			if (!vm->table || e->idx) return CWASM_EINVALID;
			break;
		case 0x02:
			if (!vm->mem || e->idx) return CWASM_EINVALID;
			break;
		case 0x03:
			if (e->idx >= vm->nglobals) return CWASM_EINVALID;
			break;
		default:
			return CWASM_EFORMAT;
		}
	}
	return check_export_names(vm);
}

static int
parse_elements(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i, j;

	if (r->err) return r->err;

	for (i = 0; i < n; i++) {
		uint32_t flags = rd_u32(r), count, off;
		cwasm_val base;
		int rc;

		if (r->err) return r->err;
		if (flags != 0) return CWASM_EUNSUP;	/* passive elements */
		if (!vm->table) return CWASM_EINVALID;	/* unknown table */
		rc = init_expr(vm, r, &base, CWASM_I32);
		if (rc != CWASM_OK) return rc;
		count = rd_u32(r);
		if (r->err) return r->err;
		off = base.u32;
		if ((uint64_t)off + count > vm->ntable) return CWASM_EFORMAT;

		for (j = 0; j < count; j++) {
			uint32_t f = rd_u32(r);

			if (r->err) return r->err;
			if (f >= vm->nfuncs) return CWASM_EFORMAT;
			vm->table[off + j] = f;
		}
	}
	return CWASM_OK;
}

/** Read every function body and validate it.
 *
 * The validator's buffers are allocated once here and reused for each
 * body: the type stack can be as deep as the value stack, and the local
 * types are only needed while the body that declares them is checked.
 */
static int
parse_code(struct cwasm *vm, struct rd *r)
{
	struct validate v;
	uint32_t n = rd_u32(r), i, j;
	int rc = CWASM_OK;

	if (r->err) return r->err;
	if (n != vm->nfuncs - vm->nimports) return CWASM_EFORMAT;

	memset(&v, 0, sizeof v);
	v.vm = vm;
	v.vals = malloc(CWASM_STACK_SIZE);
	v.frames = malloc(CWASM_CTRL_SIZE * sizeof *v.frames);
	v.locals = malloc(CWASM_MAX_LOCALS);
	if (!v.vals || !v.frames || !v.locals) {
		rc = CWASM_ENOMEM;
		goto done;
	}

	for (i = 0; i < n; i++) {
		struct func *f = &vm->funcs[vm->nimports + i];
		struct ftype *t = &vm->types[f->type];
		uint32_t size = rd_u32(r), body_end, ndecl, total;

		if (r->err) {
			rc = r->err;
			goto done;
		}
		if (size > r->end - r->pos) {
			rc = CWASM_ETRUNC;
			goto done;
		}
		body_end = r->pos + size;

		/* The parameters are the function's first locals. */
		if (t->nparam > CWASM_MAX_LOCALS) {
			rc = CWASM_ELIMIT;
			goto done;
		}
		memcpy(v.locals, t->param, t->nparam);
		total = t->nparam;

		ndecl = rd_u32(r);
		for (j = 0; j < ndecl; j++) {
			uint32_t cnt = rd_u32(r);
			uint8_t type = rd_byte(r);

			if (r->err) {
				rc = r->err;
				goto done;
			}
			rc = check_valtype(type);
			if (rc != CWASM_OK) goto done;
			if (cnt > CWASM_MAX_LOCALS - total) {
				rc = CWASM_ELIMIT;
				goto done;
			}
			memset(v.locals + total, type, cnt);
			total += cnt;
		}
		if (r->err) {
			rc = r->err;
			goto done;
		}

		f->nlocals = total - t->nparam;
		f->code = r->pos;
		f->code_end = body_end - 1;

		v.nlocals = total;
		v.result = t->nresult ? t->result[0] : V_NONE;
		rc = check_code(&v, r, body_end);
		if (rc != CWASM_OK) goto done;

		f->max_stack = v.maxvals;
		r->pos = body_end;
	}
done:
	free(v.vals);
	free(v.frames);
	free(v.locals);
	return rc;
}

static int
parse_data(struct cwasm *vm, struct rd *r)
{
	uint32_t n = rd_u32(r), i;

	if (r->err) return r->err;
	if (vm->has_datacount && n != vm->ndatadecl) return CWASM_EFORMAT;
	ALLOC(vm->segs, n);
	vm->nsegs = n;

	for (i = 0; i < n; i++) {
		struct segment *s = &vm->segs[i];
		uint32_t flags = rd_u32(r), len;
		cwasm_val base;
		int passive, rc;

		if (r->err) return r->err;
		passive = flags == 1;
		if (flags > 2) return CWASM_EFORMAT;
		if (flags == 2) {			/* explicit memory index */
			uint32_t memidx = rd_u32(r);

			if (r->err) return r->err;
			if (memidx != 0) return CWASM_EINVALID;
		}
		base.u64 = 0;
		if (!passive) {
			if (!vm->mem) return CWASM_EINVALID;
			rc = init_expr(vm, r, &base, CWASM_I32);
			if (rc != CWASM_OK) return rc;
		}
		len = rd_u32(r);
		if (r->err) return r->err;
		s->data = rd_block(r, len);
		s->len = len;
		if (r->err) return r->err;

		if (!passive) {
			/* active: copy now, then treat as dropped */
			if ((uint64_t)base.u32 + len > vm->mem_size)
				return CWASM_TRAP_MEM;
			if (len) memcpy(vm->mem + base.u32, s->data, len);
			s->len = 0;
			s->data = NULL;
		}
	}
	return CWASM_OK;
}

/* The table and memory sections hold a vector of at most one entry; the
 * count is read here so that parse_tabletype() and parse_memtype() can
 * be shared with the import section.
 */
static int
parse_count1(struct rd *r)
{
	uint32_t n = rd_u32(r);

	if (r->err) return r->err;
	return n > 1 ? CWASM_EUNSUP : CWASM_OK;
}

static int
parse_module(struct cwasm *vm)
{
	/* Canonical order of the non-custom sections, keyed by id. The data
	 * count section (12) falls between elements (9) and code (10), so the
	 * ranks are not the ids. A rank of 0 marks an id that is not a known
	 * section. Each known section must appear at most once and in this
	 * order; a repeat or a backward step is malformed.
	 */
	static const uint8_t sec_rank[] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 10
	};
	struct rd rr = { vm->bytes, 0, vm->len, CWASM_OK };
	struct rd *r = &rr;
	uint32_t i;
	uint8_t last_rank = 0;
	int rc;

	if (vm->len < 8) return CWASM_EMAGIC;
	if (memcmp(vm->bytes, "\0asm", 4)) return CWASM_EMAGIC;
	if (ld32(vm->bytes + 4) != 1) return CWASM_EVERSION;
	r->pos = 8;

	while (r->pos < r->end) {
		uint8_t id = rd_byte(r);
		uint32_t size = rd_u32(r), end;
		struct rd sec;

		if (r->err) return r->err;
		if (size > r->end - r->pos) return CWASM_ETRUNC;
		end = r->pos + size;

		/* Custom sections (id 0) may appear anywhere and repeat; every
		 * other id must be known, unique, and in canonical order.
		 */
		if (id != 0) {
			if (id >= sizeof sec_rank || sec_rank[id] <= last_rank)
				return CWASM_EFORMAT;
			last_rank = sec_rank[id];
		}

		sec = *r;
		sec.end = end;

		switch (id) {
		case 0: {					/* custom */
			uint32_t nlen = rd_u32(&sec);	/* name vector */

			rd_block(&sec, nlen);
			rc = sec.err;			/* its body is ignored */
			break;
		}
		case 1:  rc = parse_types(vm, &sec); break;
		case 2:  rc = parse_imports(vm, &sec); break;
		case 3:  rc = parse_funcs(vm, &sec); break;
		case 4:  rc = parse_count1(&sec);
			 if (rc == CWASM_OK && sec.pos < sec.end)
				 rc = parse_tabletype(vm, &sec);
			 break;
		case 5:  rc = parse_count1(&sec);
			 if (rc == CWASM_OK && sec.pos < sec.end)
				 rc = parse_memtype(vm, &sec);
			 break;
		case 6:  rc = parse_globals(vm, &sec); break;
		case 7:  rc = parse_exports(vm, &sec); break;
		case 8:  vm->start = rd_u32(&sec);
			 vm->has_start = 1;
			 rc = sec.err;
			 break;
		case 9:  rc = parse_elements(vm, &sec); break;
		case 10: rc = parse_code(vm, &sec); break;
		case 11: rc = parse_data(vm, &sec); break;
		case 12:				/* data count */
			 vm->ndatadecl = rd_u32(&sec);
			 vm->has_datacount = 1;
			 rc = sec.err;
			 break;
		default: rc = CWASM_EFORMAT; break;
		}
		if (rc != CWASM_OK) return rc;
		r->pos = end;
	}

	/* The function section declares bodies that the code section must
	 * supply; without this a missing body would execute from offset 0.
	 */
	for (i = vm->nimports; i < vm->nfuncs; i++)
		if (!vm->funcs[i].code) return CWASM_EFORMAT;

	if (vm->has_start) {
		struct ftype *t;

		if (vm->start >= vm->nfuncs) return CWASM_EFORMAT;
		t = &vm->types[vm->funcs[vm->start].type];
		if (t->nparam || t->nresult) return CWASM_EINVALID;
	}

	return build_bmap(vm);
}

/****************************************************************
 * Execution
 ****************************************************************/

static int
type_eq(const struct ftype *a, const struct ftype *b)
{
	return a->nparam == b->nparam && a->nresult == b->nresult &&
	    !memcmp(a->param, b->param, a->nparam) &&
	    !memcmp(a->result, b->result, a->nresult);
}

static int
mem_grow(struct cwasm *vm, uint32_t pages)
{
	size_t size = (size_t)pages * CWASM_PAGE_SIZE;
	uint8_t *p = realloc(vm->mem, size ? size : 1);

	if (!p) return CWASM_ENOMEM;
	memset(p + vm->mem_size, 0, size - vm->mem_size);
	vm->mem = p;
	vm->pages = pages;
	vm->mem_size = size;
	return CWASM_OK;
}

/** Begin a call to fidx, whose arguments are on top of the value stack.
 *
 * Host functions run to completion here; for a WASM function a frame is
 * pushed, its locals are zeroed and *ppc is moved to the body.
 */
static int
enter_func(struct cwasm *vm, uint32_t fidx, uint32_t *psp, uint32_t *pfp,
           uint32_t cp, uint32_t *ppc)
{
	struct func *f;
	struct ftype *t;
	struct frame *fr;
	uint32_t sp, base, i;

	if (fidx >= vm->nfuncs) return CWASM_EFORMAT;
	f = &vm->funcs[fidx];
	t = &vm->types[f->type];
	sp = *psp;
	if (t->nparam > sp) return CWASM_TRAP_DEPTH;
	base = sp - t->nparam;

	if (f->imported) {
		cwasm_val ret;
		int rc;

		if (!f->host) return CWASM_EIMPORT;
		ret.u64 = 0;
		rc = f->host(vm, &vm->stack[base], &ret, f->udata);
		if (rc != CWASM_OK) return rc;
		/* A host import may have changed the rounding mode; restore the
		 * nearest-even that the rest of the module relies on.
		 */
		if (fegetround() != FE_TONEAREST) fesetround(FE_TONEAREST);
		sp = base;
		if (t->nresult) vm->stack[sp++] = ret;
		*psp = sp;
		return CWASM_OK;
	}

	if (*pfp >= CWASM_CALL_DEPTH) return CWASM_TRAP_DEPTH;
	if (base + t->nparam + f->nlocals + f->max_stack > CWASM_STACK_SIZE)
		return CWASM_TRAP_DEPTH;

	fr = &vm->frames[(*pfp)++];
	fr->fidx = fidx;
	fr->ret_pc = *ppc;
	fr->locals = base;
	fr->cp = cp;

	sp = base + t->nparam;
	for (i = 0; i < f->nlocals; i++)
		vm->stack[sp++].u64 = 0;

	*psp = sp;
	*ppc = f->code;
	return CWASM_OK;
}

#define BIN(fld, op) do { \
	sp--; \
	stack[sp - 1].fld = stack[sp - 1].fld op stack[sp].fld; \
} while (0)

#define CMP(fld, op) do { \
	sp--; \
	stack[sp - 1].i32 = stack[sp - 1].fld op stack[sp].fld; \
} while (0)

#define CALL2(fld, fn) do { \
	sp--; \
	stack[sp - 1].fld = fn(stack[sp - 1].fld, stack[sp].fld); \
} while (0)

/* Effective address for a load: the base operand stays on the stack and
 * is replaced by the loaded value.
 */
#define LOADEA(n) do { \
	imm_u32(bytes, &pc); \
	ea = (uint64_t)stack[sp - 1].u32 + imm_u32(bytes, &pc); \
	if (ea + (n) > vm->mem_size) goto trap_mem; \
} while (0)

/* Effective address for a store: value on top, base below it. */
#define STOREEA(n) do { \
	imm_u32(bytes, &pc); \
	ea = (uint64_t)stack[sp - 2].u32 + imm_u32(bytes, &pc); \
	if (ea + (n) > vm->mem_size) goto trap_mem; \
} while (0)

/* Opcode dispatch: a computed-goto (threaded) loop on GCC and Clang, a
 * plain switch everywhere else. Threading gives each handler its own
 * indirect branch, which the CPU predicts far better than the single
 * shared branch a switch compiles to. The handler bodies are identical
 * either way; only OPC() (the case or label), NEXT (end of a handler)
 * and REDISPATCH (resume after a control-flow transfer) differ. Define
 * CWASM_SWITCH_DISPATCH to force the portable switch on GCC too.
 */
#if defined(__GNUC__) && !defined(CWASM_SWITCH_DISPATCH)
#define CWASM_THREADED	1
#define OPC(x)		L_##x
#define NEXT		goto *dtab[bytes[pc++]]
#define REDISPATCH	goto *dtab[bytes[pc++]]
#else
#define OPC(x)		case x
#define NEXT		break
#define REDISPATCH	continue
#endif

/** Interpret a call to fidx with its arguments already on the stack. */
static int
exec_body(struct cwasm *vm, uint32_t fidx)
{
	const uint8_t *bytes = vm->bytes;
	cwasm_val *stack = vm->stack;
	struct frame *frames = vm->frames;
	struct label *ctrl = vm->ctrl;
	struct frame *fr = NULL;
	struct block *blk;
	struct label *l;
	uint32_t sp = vm->sp, fp = 0, cp = 0, pc = 0;
	uint32_t depth = 0, idx, n, i;
	uint64_t ea;
	float vf;
	double vd;
	int rc;

#ifdef CWASM_THREADED
	static const void *const dtab[256] = {
		[0x00] = &&L_0x00, [0x01] = &&L_0x01, [0x02] = &&L_0x02, [0x03] = &&L_0x03,
		[0x04] = &&L_0x04, [0x05] = &&L_0x05, [0x06] = &&L_bad, [0x07] = &&L_bad,
		[0x08] = &&L_bad, [0x09] = &&L_bad, [0x0a] = &&L_bad, [0x0b] = &&L_0x0b,
		[0x0c] = &&L_0x0c, [0x0d] = &&L_0x0d, [0x0e] = &&L_0x0e, [0x0f] = &&L_0x0f,
		[0x10] = &&L_0x10, [0x11] = &&L_0x11, [0x12] = &&L_bad, [0x13] = &&L_bad,
		[0x14] = &&L_bad, [0x15] = &&L_bad, [0x16] = &&L_bad, [0x17] = &&L_bad,
		[0x18] = &&L_bad, [0x19] = &&L_bad, [0x1a] = &&L_0x1a, [0x1b] = &&L_0x1b,
		[0x1c] = &&L_bad, [0x1d] = &&L_bad, [0x1e] = &&L_bad, [0x1f] = &&L_bad,
		[0x20] = &&L_0x20, [0x21] = &&L_0x21, [0x22] = &&L_0x22, [0x23] = &&L_0x23,
		[0x24] = &&L_0x24, [0x25] = &&L_bad, [0x26] = &&L_bad, [0x27] = &&L_bad,
		[0x28] = &&L_0x28, [0x29] = &&L_0x29, [0x2a] = &&L_0x2a, [0x2b] = &&L_0x2b,
		[0x2c] = &&L_0x2c, [0x2d] = &&L_0x2d, [0x2e] = &&L_0x2e, [0x2f] = &&L_0x2f,
		[0x30] = &&L_0x30, [0x31] = &&L_0x31, [0x32] = &&L_0x32, [0x33] = &&L_0x33,
		[0x34] = &&L_0x34, [0x35] = &&L_0x35, [0x36] = &&L_0x36, [0x37] = &&L_0x37,
		[0x38] = &&L_0x38, [0x39] = &&L_0x39, [0x3a] = &&L_0x3a, [0x3b] = &&L_0x3b,
		[0x3c] = &&L_0x3c, [0x3d] = &&L_0x3d, [0x3e] = &&L_0x3e, [0x3f] = &&L_0x3f,
		[0x40] = &&L_0x40, [0x41] = &&L_0x41, [0x42] = &&L_0x42, [0x43] = &&L_0x43,
		[0x44] = &&L_0x44, [0x45] = &&L_0x45, [0x46] = &&L_0x46, [0x47] = &&L_0x47,
		[0x48] = &&L_0x48, [0x49] = &&L_0x49, [0x4a] = &&L_0x4a, [0x4b] = &&L_0x4b,
		[0x4c] = &&L_0x4c, [0x4d] = &&L_0x4d, [0x4e] = &&L_0x4e, [0x4f] = &&L_0x4f,
		[0x50] = &&L_0x50, [0x51] = &&L_0x51, [0x52] = &&L_0x52, [0x53] = &&L_0x53,
		[0x54] = &&L_0x54, [0x55] = &&L_0x55, [0x56] = &&L_0x56, [0x57] = &&L_0x57,
		[0x58] = &&L_0x58, [0x59] = &&L_0x59, [0x5a] = &&L_0x5a, [0x5b] = &&L_0x5b,
		[0x5c] = &&L_0x5c, [0x5d] = &&L_0x5d, [0x5e] = &&L_0x5e, [0x5f] = &&L_0x5f,
		[0x60] = &&L_0x60, [0x61] = &&L_0x61, [0x62] = &&L_0x62, [0x63] = &&L_0x63,
		[0x64] = &&L_0x64, [0x65] = &&L_0x65, [0x66] = &&L_0x66, [0x67] = &&L_0x67,
		[0x68] = &&L_0x68, [0x69] = &&L_0x69, [0x6a] = &&L_0x6a, [0x6b] = &&L_0x6b,
		[0x6c] = &&L_0x6c, [0x6d] = &&L_0x6d, [0x6e] = &&L_0x6e, [0x6f] = &&L_0x6f,
		[0x70] = &&L_0x70, [0x71] = &&L_0x71, [0x72] = &&L_0x72, [0x73] = &&L_0x73,
		[0x74] = &&L_0x74, [0x75] = &&L_0x75, [0x76] = &&L_0x76, [0x77] = &&L_0x77,
		[0x78] = &&L_0x78, [0x79] = &&L_0x79, [0x7a] = &&L_0x7a, [0x7b] = &&L_0x7b,
		[0x7c] = &&L_0x7c, [0x7d] = &&L_0x7d, [0x7e] = &&L_0x7e, [0x7f] = &&L_0x7f,
		[0x80] = &&L_0x80, [0x81] = &&L_0x81, [0x82] = &&L_0x82, [0x83] = &&L_0x83,
		[0x84] = &&L_0x84, [0x85] = &&L_0x85, [0x86] = &&L_0x86, [0x87] = &&L_0x87,
		[0x88] = &&L_0x88, [0x89] = &&L_0x89, [0x8a] = &&L_0x8a, [0x8b] = &&L_0x8b,
		[0x8c] = &&L_0x8c, [0x8d] = &&L_0x8d, [0x8e] = &&L_0x8e, [0x8f] = &&L_0x8f,
		[0x90] = &&L_0x90, [0x91] = &&L_0x91, [0x92] = &&L_0x92, [0x93] = &&L_0x93,
		[0x94] = &&L_0x94, [0x95] = &&L_0x95, [0x96] = &&L_0x96, [0x97] = &&L_0x97,
		[0x98] = &&L_0x98, [0x99] = &&L_0x99, [0x9a] = &&L_0x9a, [0x9b] = &&L_0x9b,
		[0x9c] = &&L_0x9c, [0x9d] = &&L_0x9d, [0x9e] = &&L_0x9e, [0x9f] = &&L_0x9f,
		[0xa0] = &&L_0xa0, [0xa1] = &&L_0xa1, [0xa2] = &&L_0xa2, [0xa3] = &&L_0xa3,
		[0xa4] = &&L_0xa4, [0xa5] = &&L_0xa5, [0xa6] = &&L_0xa6, [0xa7] = &&L_0xa7,
		[0xa8] = &&L_0xa8, [0xa9] = &&L_0xa9, [0xaa] = &&L_0xaa, [0xab] = &&L_0xab,
		[0xac] = &&L_0xac, [0xad] = &&L_0xad, [0xae] = &&L_0xae, [0xaf] = &&L_0xaf,
		[0xb0] = &&L_0xb0, [0xb1] = &&L_0xb1, [0xb2] = &&L_0xb2, [0xb3] = &&L_0xb3,
		[0xb4] = &&L_0xb4, [0xb5] = &&L_0xb5, [0xb6] = &&L_0xb6, [0xb7] = &&L_0xb7,
		[0xb8] = &&L_0xb8, [0xb9] = &&L_0xb9, [0xba] = &&L_0xba, [0xbb] = &&L_0xbb,
		[0xbc] = &&L_0xbc, [0xbd] = &&L_0xbd, [0xbe] = &&L_0xbe, [0xbf] = &&L_0xbf,
		[0xc0] = &&L_0xc0, [0xc1] = &&L_0xc1, [0xc2] = &&L_0xc2, [0xc3] = &&L_0xc3,
		[0xc4] = &&L_0xc4, [0xc5] = &&L_bad, [0xc6] = &&L_bad, [0xc7] = &&L_bad,
		[0xc8] = &&L_bad, [0xc9] = &&L_bad, [0xca] = &&L_bad, [0xcb] = &&L_bad,
		[0xcc] = &&L_bad, [0xcd] = &&L_bad, [0xce] = &&L_bad, [0xcf] = &&L_bad,
		[0xd0] = &&L_bad, [0xd1] = &&L_bad, [0xd2] = &&L_bad, [0xd3] = &&L_bad,
		[0xd4] = &&L_bad, [0xd5] = &&L_bad, [0xd6] = &&L_bad, [0xd7] = &&L_bad,
		[0xd8] = &&L_bad, [0xd9] = &&L_bad, [0xda] = &&L_bad, [0xdb] = &&L_bad,
		[0xdc] = &&L_bad, [0xdd] = &&L_bad, [0xde] = &&L_bad, [0xdf] = &&L_bad,
		[0xe0] = &&L_bad, [0xe1] = &&L_bad, [0xe2] = &&L_bad, [0xe3] = &&L_bad,
		[0xe4] = &&L_bad, [0xe5] = &&L_bad, [0xe6] = &&L_bad, [0xe7] = &&L_bad,
		[0xe8] = &&L_bad, [0xe9] = &&L_bad, [0xea] = &&L_bad, [0xeb] = &&L_bad,
		[0xec] = &&L_bad, [0xed] = &&L_bad, [0xee] = &&L_bad, [0xef] = &&L_bad,
		[0xf0] = &&L_bad, [0xf1] = &&L_bad, [0xf2] = &&L_bad, [0xf3] = &&L_bad,
		[0xf4] = &&L_bad, [0xf5] = &&L_bad, [0xf6] = &&L_bad, [0xf7] = &&L_bad,
		[0xf8] = &&L_bad, [0xf9] = &&L_bad, [0xfa] = &&L_bad, [0xfb] = &&L_bad,
		[0xfc] = &&L_0xfc, [0xfd] = &&L_bad, [0xfe] = &&L_bad, [0xff] = &&L_bad,
	};
#endif
	rc = enter_func(vm, fidx, &sp, &fp, cp, &pc);
	if (rc != CWASM_OK) goto fail;
	if (fp == 0) {			/* an import: nothing to interpret */
		vm->sp = sp;
		return CWASM_OK;
	}
	fr = &frames[fp - 1];

#ifdef CWASM_THREADED
	NEXT;
#else
	for (;;) {
		switch (bytes[pc++]) {
#endif

		/**** control flow ****/

		OPC(0x00):			/* unreachable */
			rc = CWASM_TRAP;
			goto fail;
		OPC(0x01):			/* nop */
			NEXT;
		OPC(0x02):			/* block */
		OPC(0x03):			/* loop */
			blk = find_block(vm, pc - 1);
			if (!blk) goto bad_block;
			pc++;			/* block type */
			if (cp >= CWASM_CTRL_SIZE) {
				rc = CWASM_TRAP_DEPTH;
				goto fail;
			}
			l = &ctrl[cp++];
			l->sp = sp;
			l->arity = blk->arity;
			l->loop = blk->loop;
			l->pc = blk->loop ? blk->pc + 2 : blk->end_pc + 1;
			NEXT;
		OPC(0x04): {			/* if */
			int taken;

			blk = find_block(vm, pc - 1);
			if (!blk) goto bad_block;
			pc++;			/* block type */
			taken = stack[--sp].i32 != 0;
			if (!taken && !blk->else_pc) {
				pc = blk->end_pc + 1;	/* nothing to run */
				NEXT;
			}
			if (cp >= CWASM_CTRL_SIZE) {
				rc = CWASM_TRAP_DEPTH;
				goto fail;
			}
			l = &ctrl[cp++];
			l->sp = sp;
			l->arity = blk->arity;
			l->loop = 0;
			l->pc = blk->end_pc + 1;
			if (!taken) pc = blk->else_pc + 1;
			NEXT;
		}
		OPC(0x05):			/* else: leave the then arm */
			pc = ctrl[--cp].pc;
			NEXT;
		OPC(0x0b):			/* end */
			if (cp > fr->cp) {
				cp--;
				NEXT;
			}
			goto do_return;
		OPC(0x0c):			/* br */
			depth = imm_u32(bytes, &pc);
			goto do_br;
		OPC(0x0d):			/* br_if */
			depth = imm_u32(bytes, &pc);
			if (stack[--sp].i32) goto do_br;
			NEXT;
		OPC(0x0e): {			/* br_table */
			uint32_t sel;

			n = imm_u32(bytes, &pc);
			sel = stack[--sp].u32;
			depth = 0;
			for (i = 0; i <= n; i++) {
				uint32_t d = imm_u32(bytes, &pc);

				if (i == sel || i == n) {
					depth = d;
					if (i == sel) break;
				}
			}
			goto do_br;
		}
		OPC(0x0f):			/* return */
			goto do_return;
		OPC(0x10):			/* call */
			idx = imm_u32(bytes, &pc);
			rc = enter_func(vm, idx, &sp, &fp, cp, &pc);
			if (rc != CWASM_OK) goto fail;
			fr = &frames[fp - 1];
			NEXT;
		OPC(0x11): {			/* call_indirect */
			uint32_t ti = imm_u32(bytes, &pc);

			imm_u32(bytes, &pc);	/* table index */
			idx = stack[--sp].u32;
			if (idx >= vm->ntable) goto trap_table;
			idx = vm->table[idx];
			if (idx >= vm->nfuncs) goto trap_table;
			if (!type_eq(&vm->types[ti],
			             &vm->types[vm->funcs[idx].type]))
				goto trap_sig;
			rc = enter_func(vm, idx, &sp, &fp, cp, &pc);
			if (rc != CWASM_OK) goto fail;
			fr = &frames[fp - 1];
			NEXT;
		}

		/**** parametric and variables ****/

		OPC(0x1a):			/* drop */
			sp--;
			NEXT;
		OPC(0x1b):			/* select */
			sp -= 2;
			if (!stack[sp + 1].i32)
				stack[sp - 1] = stack[sp];
			NEXT;
		OPC(0x20):			/* local.get */
			stack[sp++] = stack[fr->locals + imm_u32(bytes, &pc)];
			NEXT;
		OPC(0x21):			/* local.set */
			stack[fr->locals + imm_u32(bytes, &pc)] = stack[--sp];
			NEXT;
		OPC(0x22):			/* local.tee */
			stack[fr->locals + imm_u32(bytes, &pc)] =
			    stack[sp - 1];
			NEXT;
		OPC(0x23):			/* global.get */
			stack[sp++] = vm->globals[imm_u32(bytes, &pc)].val;
			NEXT;
		OPC(0x24):			/* global.set */
			vm->globals[imm_u32(bytes, &pc)].val = stack[--sp];
			NEXT;

		/**** memory ****/

		OPC(0x28):			/* i32.load */
			LOADEA(4);
			stack[sp - 1].u32 = ld32(vm->mem + ea);
			NEXT;
		OPC(0x29):			/* i64.load */
			LOADEA(8);
			stack[sp - 1].u64 = ld64(vm->mem + ea);
			NEXT;
		OPC(0x2a): {			/* f32.load */
			uint32_t bits;

			LOADEA(4);
			bits = ld32(vm->mem + ea);
			memcpy(&stack[sp - 1].f32, &bits, 4);
			NEXT;
		}
		OPC(0x2b): {			/* f64.load */
			uint64_t bits;

			LOADEA(8);
			bits = ld64(vm->mem + ea);
			memcpy(&stack[sp - 1].f64, &bits, 8);
			NEXT;
		}
		OPC(0x2c):			/* i32.load8_s */
			LOADEA(1);
			stack[sp - 1].i32 = (int8_t)vm->mem[ea];
			NEXT;
		OPC(0x2d):			/* i32.load8_u */
			LOADEA(1);
			stack[sp - 1].u32 = vm->mem[ea];
			NEXT;
		OPC(0x2e):			/* i32.load16_s */
			LOADEA(2);
			stack[sp - 1].i32 = (int16_t)ld16(vm->mem + ea);
			NEXT;
		OPC(0x2f):			/* i32.load16_u */
			LOADEA(2);
			stack[sp - 1].u32 = ld16(vm->mem + ea);
			NEXT;
		OPC(0x30):			/* i64.load8_s */
			LOADEA(1);
			stack[sp - 1].i64 = (int8_t)vm->mem[ea];
			NEXT;
		OPC(0x31):			/* i64.load8_u */
			LOADEA(1);
			stack[sp - 1].u64 = vm->mem[ea];
			NEXT;
		OPC(0x32):			/* i64.load16_s */
			LOADEA(2);
			stack[sp - 1].i64 = (int16_t)ld16(vm->mem + ea);
			NEXT;
		OPC(0x33):			/* i64.load16_u */
			LOADEA(2);
			stack[sp - 1].u64 = ld16(vm->mem + ea);
			NEXT;
		OPC(0x34):			/* i64.load32_s */
			LOADEA(4);
			stack[sp - 1].i64 = (int32_t)ld32(vm->mem + ea);
			NEXT;
		OPC(0x35):			/* i64.load32_u */
			LOADEA(4);
			stack[sp - 1].u64 = ld32(vm->mem + ea);
			NEXT;
		OPC(0x36):			/* i32.store */
			STOREEA(4);
			st32(vm->mem + ea, stack[sp - 1].u32);
			sp -= 2;
			NEXT;
		OPC(0x37):			/* i64.store */
			STOREEA(8);
			st64(vm->mem + ea, stack[sp - 1].u64);
			sp -= 2;
			NEXT;
		OPC(0x38): {			/* f32.store */
			uint32_t bits;

			STOREEA(4);
			memcpy(&bits, &stack[sp - 1].f32, 4);
			st32(vm->mem + ea, bits);
			sp -= 2;
			NEXT;
		}
		OPC(0x39): {			/* f64.store */
			uint64_t bits;

			STOREEA(8);
			memcpy(&bits, &stack[sp - 1].f64, 8);
			st64(vm->mem + ea, bits);
			sp -= 2;
			NEXT;
		}
		OPC(0x3a):			/* i32.store8 */
			STOREEA(1);
			vm->mem[ea] = (uint8_t)stack[sp - 1].u32;
			sp -= 2;
			NEXT;
		OPC(0x3b):			/* i32.store16 */
			STOREEA(2);
			st16(vm->mem + ea, (uint16_t)stack[sp - 1].u32);
			sp -= 2;
			NEXT;
		OPC(0x3c):			/* i64.store8 */
			STOREEA(1);
			vm->mem[ea] = (uint8_t)stack[sp - 1].u64;
			sp -= 2;
			NEXT;
		OPC(0x3d):			/* i64.store16 */
			STOREEA(2);
			st16(vm->mem + ea, (uint16_t)stack[sp - 1].u64);
			sp -= 2;
			NEXT;
		OPC(0x3e):			/* i64.store32 */
			STOREEA(4);
			st32(vm->mem + ea, (uint32_t)stack[sp - 1].u64);
			sp -= 2;
			NEXT;
		OPC(0x3f):			/* memory.size */
			imm_u32(bytes, &pc);	/* memory index */
			stack[sp++].u32 = vm->pages;
			NEXT;
		OPC(0x40): {			/* memory.grow */
			uint32_t delta = stack[sp - 1].u32;

			imm_u32(bytes, &pc);	/* memory index */
			if (delta == 0) {
				stack[sp - 1].i32 = (int32_t)vm->pages;
			} else if (delta > vm->max_pages - vm->pages ||
			    mem_grow(vm, vm->pages + delta) != CWASM_OK) {
				stack[sp - 1].i32 = -1;
			} else {
				stack[sp - 1].i32 =
				    (int32_t)(vm->pages - delta);
			}
			NEXT;
		}

		/**** constants ****/

		OPC(0x41):			/* i32.const */
			stack[sp++].i32 = (int32_t)imm_sleb(bytes, &pc);
			NEXT;
		OPC(0x42):			/* i64.const */
			stack[sp++].i64 = imm_sleb(bytes, &pc);
			NEXT;
		OPC(0x43):			/* f32.const */
			stack[sp++].u32 = ld32(bytes + pc);
			pc += 4;
			NEXT;
		OPC(0x44):			/* f64.const */
			stack[sp++].u64 = ld64(bytes + pc);
			pc += 8;
			NEXT;

		/**** i32 comparison ****/

		OPC(0x45):			/* i32.eqz */
			stack[sp - 1].i32 = stack[sp - 1].u32 == 0;
			NEXT;
		OPC(0x46): CMP(u32, ==); NEXT;		/* i32.eq */
		OPC(0x47): CMP(u32, !=); NEXT;		/* i32.ne */
		OPC(0x48): CMP(i32, <); NEXT;		/* i32.lt_s */
		OPC(0x49): CMP(u32, <); NEXT;		/* i32.lt_u */
		OPC(0x4a): CMP(i32, >); NEXT;		/* i32.gt_s */
		OPC(0x4b): CMP(u32, >); NEXT;		/* i32.gt_u */
		OPC(0x4c): CMP(i32, <=); NEXT;		/* i32.le_s */
		OPC(0x4d): CMP(u32, <=); NEXT;		/* i32.le_u */
		OPC(0x4e): CMP(i32, >=); NEXT;		/* i32.ge_s */
		OPC(0x4f): CMP(u32, >=); NEXT;		/* i32.ge_u */

		/**** i64 comparison ****/

		OPC(0x50):			/* i64.eqz */
			stack[sp - 1].i32 = stack[sp - 1].u64 == 0;
			NEXT;
		OPC(0x51): CMP(u64, ==); NEXT;		/* i64.eq */
		OPC(0x52): CMP(u64, !=); NEXT;		/* i64.ne */
		OPC(0x53): CMP(i64, <); NEXT;		/* i64.lt_s */
		OPC(0x54): CMP(u64, <); NEXT;		/* i64.lt_u */
		OPC(0x55): CMP(i64, >); NEXT;		/* i64.gt_s */
		OPC(0x56): CMP(u64, >); NEXT;		/* i64.gt_u */
		OPC(0x57): CMP(i64, <=); NEXT;		/* i64.le_s */
		OPC(0x58): CMP(u64, <=); NEXT;		/* i64.le_u */
		OPC(0x59): CMP(i64, >=); NEXT;		/* i64.ge_s */
		OPC(0x5a): CMP(u64, >=); NEXT;		/* i64.ge_u */

		/**** float comparison ****/

		OPC(0x5b): CMP(f32, ==); NEXT;		/* f32.eq */
		OPC(0x5c): CMP(f32, !=); NEXT;		/* f32.ne */
		OPC(0x5d): CMP(f32, <); NEXT;		/* f32.lt */
		OPC(0x5e): CMP(f32, >); NEXT;		/* f32.gt */
		OPC(0x5f): CMP(f32, <=); NEXT;		/* f32.le */
		OPC(0x60): CMP(f32, >=); NEXT;		/* f32.ge */
		OPC(0x61): CMP(f64, ==); NEXT;		/* f64.eq */
		OPC(0x62): CMP(f64, !=); NEXT;		/* f64.ne */
		OPC(0x63): CMP(f64, <); NEXT;		/* f64.lt */
		OPC(0x64): CMP(f64, >); NEXT;		/* f64.gt */
		OPC(0x65): CMP(f64, <=); NEXT;		/* f64.le */
		OPC(0x66): CMP(f64, >=); NEXT;		/* f64.ge */

		/**** i32 arithmetic ****/

		OPC(0x67):			/* i32.clz */
			stack[sp - 1].u32 = CLZ32(stack[sp - 1].u32);
			NEXT;
		OPC(0x68):			/* i32.ctz */
			stack[sp - 1].u32 = CTZ32(stack[sp - 1].u32);
			NEXT;
		OPC(0x69):			/* i32.popcnt */
			stack[sp - 1].u32 = POP32(stack[sp - 1].u32);
			NEXT;
		OPC(0x6a): BIN(u32, +); NEXT;		/* i32.add */
		OPC(0x6b): BIN(u32, -); NEXT;		/* i32.sub */
		OPC(0x6c): BIN(u32, *); NEXT;		/* i32.mul */
		OPC(0x6d):			/* i32.div_s */
			sp--;
			if (stack[sp].i32 == 0) goto trap_div0;
			if (stack[sp - 1].i32 == INT32_MIN &&
			    stack[sp].i32 == -1)
				goto trap_over;
			stack[sp - 1].i32 /= stack[sp].i32;
			NEXT;
		OPC(0x6e):			/* i32.div_u */
			sp--;
			if (stack[sp].u32 == 0) goto trap_div0;
			stack[sp - 1].u32 /= stack[sp].u32;
			NEXT;
		OPC(0x6f):			/* i32.rem_s */
			sp--;
			if (stack[sp].i32 == 0) goto trap_div0;
			if (stack[sp].i32 == -1)
				stack[sp - 1].i32 = 0;
			else
				stack[sp - 1].i32 %= stack[sp].i32;
			NEXT;
		OPC(0x70):			/* i32.rem_u */
			sp--;
			if (stack[sp].u32 == 0) goto trap_div0;
			stack[sp - 1].u32 %= stack[sp].u32;
			NEXT;
		OPC(0x71): BIN(u32, &); NEXT;		/* i32.and */
		OPC(0x72): BIN(u32, |); NEXT;		/* i32.or */
		OPC(0x73): BIN(u32, ^); NEXT;		/* i32.xor */
		OPC(0x74):			/* i32.shl */
			sp--;
			stack[sp - 1].u32 <<= stack[sp].u32 & 31;
			NEXT;
		OPC(0x75):			/* i32.shr_s */
			sp--;
			stack[sp - 1].i32 >>= stack[sp].u32 & 31;
			NEXT;
		OPC(0x76):			/* i32.shr_u */
			sp--;
			stack[sp - 1].u32 >>= stack[sp].u32 & 31;
			NEXT;
		OPC(0x77): {			/* i32.rotl */
			uint32_t k;

			sp--;
			k = stack[sp].u32 & 31;
			stack[sp - 1].u32 = (stack[sp - 1].u32 << k) |
			    (stack[sp - 1].u32 >> ((32 - k) & 31));
			NEXT;
		}
		OPC(0x78): {			/* i32.rotr */
			uint32_t k;

			sp--;
			k = stack[sp].u32 & 31;
			stack[sp - 1].u32 = (stack[sp - 1].u32 >> k) |
			    (stack[sp - 1].u32 << ((32 - k) & 31));
			NEXT;
		}

		/**** i64 arithmetic ****/

		OPC(0x79):			/* i64.clz */
			stack[sp - 1].u64 = CLZ64(stack[sp - 1].u64);
			NEXT;
		OPC(0x7a):			/* i64.ctz */
			stack[sp - 1].u64 = CTZ64(stack[sp - 1].u64);
			NEXT;
		OPC(0x7b):			/* i64.popcnt */
			stack[sp - 1].u64 = POP64(stack[sp - 1].u64);
			NEXT;
		OPC(0x7c): BIN(u64, +); NEXT;		/* i64.add */
		OPC(0x7d): BIN(u64, -); NEXT;		/* i64.sub */
		OPC(0x7e): BIN(u64, *); NEXT;		/* i64.mul */
		OPC(0x7f):			/* i64.div_s */
			sp--;
			if (stack[sp].i64 == 0) goto trap_div0;
			if (stack[sp - 1].i64 == INT64_MIN &&
			    stack[sp].i64 == -1)
				goto trap_over;
			stack[sp - 1].i64 /= stack[sp].i64;
			NEXT;
		OPC(0x80):			/* i64.div_u */
			sp--;
			if (stack[sp].u64 == 0) goto trap_div0;
			stack[sp - 1].u64 /= stack[sp].u64;
			NEXT;
		OPC(0x81):			/* i64.rem_s */
			sp--;
			if (stack[sp].i64 == 0) goto trap_div0;
			if (stack[sp].i64 == -1)
				stack[sp - 1].i64 = 0;
			else
				stack[sp - 1].i64 %= stack[sp].i64;
			NEXT;
		OPC(0x82):			/* i64.rem_u */
			sp--;
			if (stack[sp].u64 == 0) goto trap_div0;
			stack[sp - 1].u64 %= stack[sp].u64;
			NEXT;
		OPC(0x83): BIN(u64, &); NEXT;		/* i64.and */
		OPC(0x84): BIN(u64, |); NEXT;		/* i64.or */
		OPC(0x85): BIN(u64, ^); NEXT;		/* i64.xor */
		OPC(0x86):			/* i64.shl */
			sp--;
			stack[sp - 1].u64 <<= stack[sp].u64 & 63;
			NEXT;
		OPC(0x87):			/* i64.shr_s */
			sp--;
			stack[sp - 1].i64 >>= stack[sp].u64 & 63;
			NEXT;
		OPC(0x88):			/* i64.shr_u */
			sp--;
			stack[sp - 1].u64 >>= stack[sp].u64 & 63;
			NEXT;
		OPC(0x89): {			/* i64.rotl */
			uint32_t k;

			sp--;
			k = stack[sp].u64 & 63;
			stack[sp - 1].u64 = (stack[sp - 1].u64 << k) |
			    (stack[sp - 1].u64 >> ((64 - k) & 63));
			NEXT;
		}
		OPC(0x8a): {			/* i64.rotr */
			uint32_t k;

			sp--;
			k = stack[sp].u64 & 63;
			stack[sp - 1].u64 = (stack[sp - 1].u64 >> k) |
			    (stack[sp - 1].u64 << ((64 - k) & 63));
			NEXT;
		}

		/**** f32 arithmetic ****/

		OPC(0x8b):			/* f32.abs */
			stack[sp - 1].f32 = fabsf(stack[sp - 1].f32);
			NEXT;
		OPC(0x8c):			/* f32.neg */
			stack[sp - 1].f32 = -stack[sp - 1].f32;
			NEXT;
		OPC(0x8d):			/* f32.ceil */
			stack[sp - 1].f32 = ceilf(stack[sp - 1].f32);
			NEXT;
		OPC(0x8e):			/* f32.floor */
			stack[sp - 1].f32 = floorf(stack[sp - 1].f32);
			NEXT;
		OPC(0x8f):			/* f32.trunc */
			stack[sp - 1].f32 = truncf(stack[sp - 1].f32);
			NEXT;
		OPC(0x90):			/* f32.nearest */
			stack[sp - 1].f32 = rintf(stack[sp - 1].f32);
			NEXT;
		OPC(0x91):			/* f32.sqrt */
			stack[sp - 1].f32 = sqrtf(stack[sp - 1].f32);
			NEXT;
		OPC(0x92): BIN(f32, +); NEXT;		/* f32.add */
		OPC(0x93): BIN(f32, -); NEXT;		/* f32.sub */
		OPC(0x94): BIN(f32, *); NEXT;		/* f32.mul */
		OPC(0x95): BIN(f32, /); NEXT;		/* f32.div */
		OPC(0x96): CALL2(f32, f32_min); NEXT;	/* f32.min */
		OPC(0x97): CALL2(f32, f32_max); NEXT;	/* f32.max */
		OPC(0x98): CALL2(f32, copysignf); NEXT; /* f32.copysign */

		/**** f64 arithmetic ****/

		OPC(0x99):			/* f64.abs */
			stack[sp - 1].f64 = fabs(stack[sp - 1].f64);
			NEXT;
		OPC(0x9a):			/* f64.neg */
			stack[sp - 1].f64 = -stack[sp - 1].f64;
			NEXT;
		OPC(0x9b):			/* f64.ceil */
			stack[sp - 1].f64 = ceil(stack[sp - 1].f64);
			NEXT;
		OPC(0x9c):			/* f64.floor */
			stack[sp - 1].f64 = floor(stack[sp - 1].f64);
			NEXT;
		OPC(0x9d):			/* f64.trunc */
			stack[sp - 1].f64 = trunc(stack[sp - 1].f64);
			NEXT;
		OPC(0x9e):			/* f64.nearest */
			stack[sp - 1].f64 = rint(stack[sp - 1].f64);
			NEXT;
		OPC(0x9f):			/* f64.sqrt */
			stack[sp - 1].f64 = sqrt(stack[sp - 1].f64);
			NEXT;
		OPC(0xa0): BIN(f64, +); NEXT;		/* f64.add */
		OPC(0xa1): BIN(f64, -); NEXT;		/* f64.sub */
		OPC(0xa2): BIN(f64, *); NEXT;		/* f64.mul */
		OPC(0xa3): BIN(f64, /); NEXT;		/* f64.div */
		OPC(0xa4): CALL2(f64, f64_min); NEXT;	/* f64.min */
		OPC(0xa5): CALL2(f64, f64_max); NEXT;	/* f64.max */
		OPC(0xa6): CALL2(f64, copysign); NEXT;	/* f64.copysign */

		/**** conversions ****/

		OPC(0xa7):			/* i32.wrap_i64 */
			stack[sp - 1].u32 = (uint32_t)stack[sp - 1].u64;
			NEXT;
		OPC(0xa8):			/* i32.trunc_f32_s */
			vf = stack[sp - 1].f32;
			if (!(vf >= -2147483648.0f && vf < 2147483648.0f))
				goto trap_conv;
			stack[sp - 1].i32 = (int32_t)vf;
			NEXT;
		OPC(0xa9):			/* i32.trunc_f32_u */
			vf = stack[sp - 1].f32;
			if (!(vf > -1.0f && vf < 4294967296.0f))
				goto trap_conv;
			stack[sp - 1].u32 = (uint32_t)vf;
			NEXT;
		OPC(0xaa):			/* i32.trunc_f64_s */
			vd = stack[sp - 1].f64;
			if (!(vd > -2147483649.0 && vd < 2147483648.0))
				goto trap_conv;
			stack[sp - 1].i32 = (int32_t)vd;
			NEXT;
		OPC(0xab):			/* i32.trunc_f64_u */
			vd = stack[sp - 1].f64;
			if (!(vd > -1.0 && vd < 4294967296.0))
				goto trap_conv;
			stack[sp - 1].u32 = (uint32_t)vd;
			NEXT;
		OPC(0xac):			/* i64.extend_i32_s */
			stack[sp - 1].i64 = stack[sp - 1].i32;
			NEXT;
		OPC(0xad):			/* i64.extend_i32_u */
			stack[sp - 1].u64 = stack[sp - 1].u32;
			NEXT;
		OPC(0xae):			/* i64.trunc_f32_s */
			vf = stack[sp - 1].f32;
			if (!(vf >= -9223372036854775808.0f &&
			    vf < 9223372036854775808.0f))
				goto trap_conv;
			stack[sp - 1].i64 = (int64_t)vf;
			NEXT;
		OPC(0xaf):			/* i64.trunc_f32_u */
			vf = stack[sp - 1].f32;
			if (!(vf > -1.0f && vf < 18446744073709551616.0f))
				goto trap_conv;
			stack[sp - 1].u64 = (uint64_t)vf;
			NEXT;
		OPC(0xb0):			/* i64.trunc_f64_s */
			vd = stack[sp - 1].f64;
			if (!(vd >= -9223372036854775808.0 &&
			    vd < 9223372036854775808.0))
				goto trap_conv;
			stack[sp - 1].i64 = (int64_t)vd;
			NEXT;
		OPC(0xb1):			/* i64.trunc_f64_u */
			vd = stack[sp - 1].f64;
			if (!(vd > -1.0 && vd < 18446744073709551616.0))
				goto trap_conv;
			stack[sp - 1].u64 = (uint64_t)vd;
			NEXT;
		OPC(0xb2):			/* f32.convert_i32_s */
			stack[sp - 1].f32 = (float)stack[sp - 1].i32;
			NEXT;
		OPC(0xb3):			/* f32.convert_i32_u */
			stack[sp - 1].f32 = (float)stack[sp - 1].u32;
			NEXT;
		OPC(0xb4):			/* f32.convert_i64_s */
			stack[sp - 1].f32 = (float)stack[sp - 1].i64;
			NEXT;
		OPC(0xb5):			/* f32.convert_i64_u */
			stack[sp - 1].f32 = (float)stack[sp - 1].u64;
			NEXT;
		OPC(0xb6):			/* f32.demote_f64 */
			stack[sp - 1].f32 = (float)stack[sp - 1].f64;
			NEXT;
		OPC(0xb7):			/* f64.convert_i32_s */
			stack[sp - 1].f64 = stack[sp - 1].i32;
			NEXT;
		OPC(0xb8):			/* f64.convert_i32_u */
			stack[sp - 1].f64 = stack[sp - 1].u32;
			NEXT;
		OPC(0xb9):			/* f64.convert_i64_s */
			stack[sp - 1].f64 = (double)stack[sp - 1].i64;
			NEXT;
		OPC(0xba):			/* f64.convert_i64_u */
			stack[sp - 1].f64 = (double)stack[sp - 1].u64;
			NEXT;
		OPC(0xbb):			/* f64.promote_f32 */
			stack[sp - 1].f64 = stack[sp - 1].f32;
			NEXT;
		OPC(0xbc):			/* i32.reinterpret_f32 */
		OPC(0xbd):			/* i64.reinterpret_f64 */
		OPC(0xbe):			/* f32.reinterpret_i32 */
		OPC(0xbf):			/* f64.reinterpret_i64 */
			NEXT;			/* the union already aliases */

		/**** sign extension ****/

		OPC(0xc0):			/* i32.extend8_s */
			stack[sp - 1].i32 = (int8_t)stack[sp - 1].u32;
			NEXT;
		OPC(0xc1):			/* i32.extend16_s */
			stack[sp - 1].i32 = (int16_t)stack[sp - 1].u32;
			NEXT;
		OPC(0xc2):			/* i64.extend8_s */
			stack[sp - 1].i64 = (int8_t)stack[sp - 1].u64;
			NEXT;
		OPC(0xc3):			/* i64.extend16_s */
			stack[sp - 1].i64 = (int16_t)stack[sp - 1].u64;
			NEXT;
		OPC(0xc4):			/* i64.extend32_s */
			stack[sp - 1].i64 = (int32_t)stack[sp - 1].u64;
			NEXT;

		/**** saturating conversion and bulk memory ****/

		OPC(0xfc):
			switch (imm_u32(bytes, &pc)) {
			case 0x00:		/* i32.trunc_sat_f32_s */
				vf = stack[sp - 1].f32;
				stack[sp - 1].i32 = isnan(vf) ? 0 :
				    vf <= -2147483648.0f ? INT32_MIN :
				    vf >= 2147483648.0f ? INT32_MAX :
				    (int32_t)vf;
				break;
			case 0x01:		/* i32.trunc_sat_f32_u */
				vf = stack[sp - 1].f32;
				stack[sp - 1].u32 = isnan(vf) || vf <= 0.0f ?
				    0 : vf >= 4294967296.0f ? UINT32_MAX :
				    (uint32_t)vf;
				break;
			case 0x02:		/* i32.trunc_sat_f64_s */
				vd = stack[sp - 1].f64;
				stack[sp - 1].i32 = isnan(vd) ? 0 :
				    vd <= -2147483648.0 ? INT32_MIN :
				    vd >= 2147483648.0 ? INT32_MAX :
				    (int32_t)vd;
				break;
			case 0x03:		/* i32.trunc_sat_f64_u */
				vd = stack[sp - 1].f64;
				stack[sp - 1].u32 = isnan(vd) || vd <= 0.0 ?
				    0 : vd >= 4294967296.0 ? UINT32_MAX :
				    (uint32_t)vd;
				break;
			case 0x04:		/* i64.trunc_sat_f32_s */
				vf = stack[sp - 1].f32;
				stack[sp - 1].i64 = isnan(vf) ? 0 :
				    vf <= -9223372036854775808.0f ? INT64_MIN :
				    vf >= 9223372036854775808.0f ? INT64_MAX :
				    (int64_t)vf;
				break;
			case 0x05:		/* i64.trunc_sat_f32_u */
				vf = stack[sp - 1].f32;
				stack[sp - 1].u64 = isnan(vf) || vf <= 0.0f ?
				    0 : vf >= 18446744073709551616.0f ?
				    UINT64_MAX : (uint64_t)vf;
				break;
			case 0x06:		/* i64.trunc_sat_f64_s */
				vd = stack[sp - 1].f64;
				stack[sp - 1].i64 = isnan(vd) ? 0 :
				    vd <= -9223372036854775808.0 ? INT64_MIN :
				    vd >= 9223372036854775808.0 ? INT64_MAX :
				    (int64_t)vd;
				break;
			case 0x07:		/* i64.trunc_sat_f64_u */
				vd = stack[sp - 1].f64;
				stack[sp - 1].u64 = isnan(vd) || vd <= 0.0 ?
				    0 : vd >= 18446744073709551616.0 ?
				    UINT64_MAX : (uint64_t)vd;
				break;
			case 0x08: {		/* memory.init */
				uint32_t seg = imm_u32(bytes, &pc), src, dst;

				imm_u32(bytes, &pc);	/* memory index */
				n = stack[--sp].u32;
				src = stack[--sp].u32;
				dst = stack[--sp].u32;
				if (seg >= vm->nsegs) goto trap_mem;
				if ((uint64_t)src + n > vm->segs[seg].len ||
				    (uint64_t)dst + n > vm->mem_size)
					goto trap_mem;
				if (n) memcpy(vm->mem + dst,
				              vm->segs[seg].data + src, n);
				break;
			}
			case 0x09:		/* data.drop */
				idx = imm_u32(bytes, &pc);
				if (idx < vm->nsegs) {
					vm->segs[idx].data = NULL;
					vm->segs[idx].len = 0;
				}
				break;
			case 0x0a: {		/* memory.copy */
				uint32_t src, dst;

				imm_u32(bytes, &pc);	/* destination */
				imm_u32(bytes, &pc);	/* source */
				n = stack[--sp].u32;
				src = stack[--sp].u32;
				dst = stack[--sp].u32;
				if ((uint64_t)src + n > vm->mem_size ||
				    (uint64_t)dst + n > vm->mem_size)
					goto trap_mem;
				if (n) memmove(vm->mem + dst, vm->mem + src, n);
				break;
			}
			case 0x0b: {		/* memory.fill */
				uint32_t val, dst;

				imm_u32(bytes, &pc);	/* memory index */
				n = stack[--sp].u32;
				val = stack[--sp].u32;
				dst = stack[--sp].u32;
				if ((uint64_t)dst + n > vm->mem_size)
					goto trap_mem;
				if (n) memset(vm->mem + dst, (int)(val & 0xff),
				              n);
				break;
			}
			default:
				rc = CWASM_EUNSUP;
				goto fail;
			}
			NEXT;

#ifndef CWASM_THREADED
		default:
			rc = CWASM_EUNSUP;
			goto fail;
		}
		continue;
#endif

	do_br:
		if (depth >= cp - fr->cp) goto do_return;
		l = &ctrl[cp - 1 - depth];
		if (l->arity) stack[l->sp] = stack[sp - 1];
		sp = l->sp + l->arity;
		pc = l->pc;
		cp -= depth + (l->loop ? 0 : 1);
		REDISPATCH;

	do_return:
		n = vm->types[vm->funcs[fr->fidx].type].nresult;
		if (n) stack[fr->locals] = stack[sp - 1];
		sp = fr->locals + n;
		cp = fr->cp;
		pc = fr->ret_pc;
		if (--fp == 0) {
			vm->sp = sp;
			return CWASM_OK;
		}
		fr = &frames[fp - 1];
		REDISPATCH;
#ifndef CWASM_THREADED
	}
#endif
#ifdef CWASM_THREADED
	L_bad:
		rc = CWASM_EUNSUP;
		goto fail;
#endif

bad_block:
	rc = CWASM_EFORMAT;		/* a jump landed off an instruction */
	goto fail;
trap_mem:
	rc = CWASM_TRAP_MEM;
	goto fail;
trap_table:
	rc = CWASM_TRAP_TABLE;
	goto fail;
trap_sig:
	rc = CWASM_TRAP_SIG;
	goto fail;
trap_div0:
	rc = CWASM_TRAP_DIV0;
	goto fail;
trap_over:
	rc = CWASM_TRAP_OVER;
	goto fail;
trap_conv:
	rc = CWASM_TRAP_CONV;
fail:
	vm->sp = sp;
	return rc;
}

/** Run a module function with the rounding mode pinned to nearest-even.
 *
 * WASM mandates round-to-nearest-ties-to-even for every rounding
 * operation (the arithmetic ops, demote, the integer-to-float
 * conversions, and nearest), independent of whatever mode the host left
 * the FPU in. Pin it for the duration and restore the caller's mode on
 * the way out, so results never depend on ambient FPU state.
 */
static int
exec(struct cwasm *vm, uint32_t fidx)
{
	int saved = fegetround();
	int rc;

	if (saved != FE_TONEAREST) fesetround(FE_TONEAREST);
	rc = exec_body(vm, fidx);
	if (saved != FE_TONEAREST && saved >= 0) fesetround(saved);
	return rc;
}

/****************************************************************
 * Public API
 ****************************************************************/

struct cwasm *
cwasm_load(const void *bytes, size_t len, int *err)
{
	struct cwasm *vm;
	int rc;

	if (err) *err = CWASM_OK;
	if (len > 0xffffffffu) {
		if (err) *err = CWASM_ELIMIT;
		return NULL;
	}

	vm = calloc(1, sizeof *vm);
	if (!vm) {
		if (err) *err = CWASM_ENOMEM;
		return NULL;
	}
	vm->bytes = bytes;
	vm->len = (uint32_t)len;
	vm->max_pages = CWASM_MAX_PAGES;
	vm->stack = calloc(CWASM_STACK_SIZE, sizeof *vm->stack);
	vm->frames = calloc(CWASM_CALL_DEPTH, sizeof *vm->frames);
	vm->ctrl = calloc(CWASM_CTRL_SIZE, sizeof *vm->ctrl);
	if (!vm->stack || !vm->frames || !vm->ctrl) {
		cwasm_free(vm);
		if (err) *err = CWASM_ENOMEM;
		return NULL;
	}

	rc = parse_module(vm);
	if (rc != CWASM_OK) {
		cwasm_free(vm);
		if (err) *err = rc;
		return NULL;
	}
	return vm;
}

void
cwasm_free(struct cwasm *vm)
{
	if (!vm) return;
	free(vm->types);
	free(vm->funcs);
	free(vm->globals);
	free(vm->exports);
	free(vm->blocks);
	free(vm->bmap);
	free(vm->segs);
	free(vm->table);
	free(vm->mem);
	free(vm->stack);
	free(vm->frames);
	free(vm->ctrl);
	free(vm);
}

static int
name_eq(const uint8_t *name, uint32_t len, const char *s)
{
	return strlen(s) == len && !memcmp(name, s, len);
}

int
cwasm_bind(struct cwasm *vm, const char *module, const char *name,
           cwasm_hostfn fn, void *udata)
{
	uint32_t i;
	int found = 0;

	for (i = 0; i < vm->nimports; i++) {
		struct func *f = &vm->funcs[i];

		if (!f->imported) continue;
		if (!name_eq(f->imod, f->imod_len, module)) continue;
		if (!name_eq(f->iname, f->iname_len, name)) continue;
		f->host = fn;
		f->udata = udata;
		found = 1;
	}
	return found ? CWASM_OK : CWASM_EIMPORT;
}

static const struct export *
find_export(struct cwasm *vm, const char *name, uint8_t kind)
{
	uint32_t i;

	for (i = 0; i < vm->nexports; i++) {
		const struct export *e = &vm->exports[i];

		if (e->kind == kind && name_eq(e->name, e->len, name))
			return e;
	}
	return NULL;
}

int
cwasm_start(struct cwasm *vm)
{
	if (!vm->has_start) return CWASM_OK;
	vm->sp = 0;
	return exec(vm, vm->start);
}

int
cwasm_call(struct cwasm *vm, const char *name, const cwasm_val *args,
           int nargs, cwasm_val *ret)
{
	const struct export *e = find_export(vm, name, 0x00);
	struct ftype *t;
	int rc, i;

	if (!e) return CWASM_EEXPORT;
	if (e->idx >= vm->nfuncs) return CWASM_EFORMAT;
	t = &vm->types[vm->funcs[e->idx].type];
	if (nargs < 0 || (uint32_t)nargs != t->nparam) return CWASM_EARGS;

	vm->sp = 0;
	for (i = 0; i < nargs; i++)
		vm->stack[vm->sp++] = args[i];

	rc = exec(vm, e->idx);
	if (rc == CWASM_OK && ret && t->nresult && vm->sp)
		*ret = vm->stack[vm->sp - 1];
	return rc;
}

int
cwasm_signature(struct cwasm *vm, const char *name, uint8_t *types,
                int maxtypes, int *nparams, int *nresults)
{
	const struct export *e = find_export(vm, name, 0x00);
	struct ftype *t;
	uint32_t i;

	if (!e) return CWASM_EEXPORT;
	if (e->idx >= vm->nfuncs) return CWASM_EFORMAT;
	t = &vm->types[vm->funcs[e->idx].type];
	if (maxtypes < 0 || t->nparam + t->nresult > (uint32_t)maxtypes)
		return CWASM_ELIMIT;

	for (i = 0; i < t->nparam; i++)
		types[i] = t->param[i];
	for (i = 0; i < t->nresult; i++)
		types[t->nparam + i] = t->result[i];
	if (nparams) *nparams = (int)t->nparam;
	if (nresults) *nresults = (int)t->nresult;
	return CWASM_OK;
}

uint8_t *
cwasm_memory(struct cwasm *vm, size_t *size)
{
	if (size) *size = vm->mem_size;
	return vm->mem;
}

void *
cwasm_addr(struct cwasm *vm, uint32_t addr, uint32_t len)
{
	if ((uint64_t)addr + len > vm->mem_size) return NULL;
	return vm->mem + addr;
}

int
cwasm_exit_code(struct cwasm *vm)
{
	return vm->exit_code;
}

const char *
cwasm_errstr(int err)
{
	switch (err) {
	case CWASM_OK:		return "ok";
	case CWASM_EMAGIC:	return "not a WASM module";
	case CWASM_EVERSION:	return "unsupported WASM version";
	case CWASM_ETRUNC:	return "truncated module";
	case CWASM_EFORMAT:	return "malformed module";
	case CWASM_ENOMEM:	return "out of memory";
	case CWASM_ELIMIT:	return "module exceeds a build-time limit";
	case CWASM_EIMPORT:	return "unresolved import";
	case CWASM_EEXPORT:	return "no such export";
	case CWASM_EARGS:	return "wrong number of arguments";
	case CWASM_EUNSUP:	return "unsupported feature";
	case CWASM_EINVALID:	return "module failed validation";
	case CWASM_TRAP:	return "unreachable executed";
	case CWASM_TRAP_DIV0:	return "integer divide by zero";
	case CWASM_TRAP_OVER:	return "integer overflow";
	case CWASM_TRAP_CONV:	return "invalid conversion to integer";
	case CWASM_TRAP_MEM:	return "out of bounds memory access";
	case CWASM_TRAP_TABLE:	return "undefined element";
	case CWASM_TRAP_SIG:	return "indirect call type mismatch";
	case CWASM_TRAP_DEPTH:	return "call stack exhausted";
	case CWASM_EXIT:	return "exited";
	default:		return "unknown error";
	}
}

/****************************************************************
 * WASI preview 1
 ****************************************************************/

#ifndef CWASM_NO_WASI

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

/* The errno subset cwasm reports. */
#define WASI_ESUCCESS 0
#define WASI_EBADF 8
#define WASI_EFAULT 21
#define WASI_EINVAL 28
#define WASI_EIO 29
#define WASI_ENOSYS 52
#define WASI_ESPIPE 70
#define WASI_ENOTCAPABLE 76

#define WASI_FILETYPE_CHARACTER_DEVICE 2

/* Only the standard descriptors are visible to the module: without
 * preopened directories there is nothing else to name.
 */
static int
wasi_fd_ok(uint32_t fd)
{
	return fd <= 2;
}

static int
wasi_poke32(struct cwasm *vm, uint32_t addr, uint32_t val)
{
	uint8_t *p = cwasm_addr(vm, addr, 4);

	if (!p) return 0;
	st32(p, val);
	return 1;
}

static int
wasi_poke64(struct cwasm *vm, uint32_t addr, uint64_t val)
{
	uint8_t *p = cwasm_addr(vm, addr, 8);

	if (!p) return 0;
	st64(p, val);
	return 1;
}

#define WASI_RETURN(code) do { ret->i32 = (code); return CWASM_OK; } while (0)

/** Bytes needed to hold n strings back to back, NUL included. */
static uint32_t
wasi_blob_size(char **v, int n)
{
	uint32_t len = 0;
	int i;

	for (i = 0; i < n; i++)
		len += (uint32_t)strlen(v[i]) + 1;
	return len;
}

/** Write a string vector into the module as pointers plus a text blob. */
static int
wasi_copy_vec(struct cwasm *vm, char **v, int n, uint32_t ptrs, uint32_t buf)
{
	int i;

	for (i = 0; i < n; i++) {
		uint32_t len = (uint32_t)strlen(v[i]) + 1;
		void *dst = cwasm_addr(vm, buf, len);

		if (!dst || !wasi_poke32(vm, ptrs + (uint32_t)i * 4, buf))
			return WASI_EFAULT;
		memcpy(dst, v[i], len);
		buf += len;
	}
	return WASI_ESUCCESS;
}

static int
wasi_args_sizes_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                    void *udata)
{
	int n = vm->wasi.argc;

	(void)udata;
	if (!wasi_poke32(vm, args[0].u32, (uint32_t)n) ||
	    !wasi_poke32(vm, args[1].u32,
	    wasi_blob_size(vm->wasi.argv, n)))
		WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_args_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
              void *udata)
{
	(void)udata;
	WASI_RETURN(wasi_copy_vec(vm, vm->wasi.argv, vm->wasi.argc,
	                          args[0].u32, args[1].u32));
}

static int
wasi_environ_sizes_get(struct cwasm *vm, const cwasm_val *args,
                       cwasm_val *ret, void *udata)
{
	int n = vm->wasi.envc;

	(void)udata;
	if (!wasi_poke32(vm, args[0].u32, (uint32_t)n) ||
	    !wasi_poke32(vm, args[1].u32,
	    wasi_blob_size(vm->wasi.envp, n)))
		WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_environ_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                 void *udata)
{
	(void)udata;
	WASI_RETURN(wasi_copy_vec(vm, vm->wasi.envp, vm->wasi.envc,
	                          args[0].u32, args[1].u32));
}

/** Write the buffers of an iovec array to a descriptor. */
static int
wasi_writev(struct cwasm *vm, uint32_t fd, uint32_t iovs, uint32_t niov,
            uint32_t nout, cwasm_val *ret)
{
	uint32_t total = 0, i;

	if (!wasi_fd_ok(fd)) WASI_RETURN(WASI_EBADF);

	for (i = 0; i < niov; i++) {
		const uint8_t *iov = cwasm_addr(vm, iovs + i * 8, 8);
		uint8_t *base;
		uint32_t len;

		if (!iov) WASI_RETURN(WASI_EFAULT);
		len = ld32(iov + 4);
		base = cwasm_addr(vm, ld32(iov), len);
		if (!base) WASI_RETURN(WASI_EFAULT);

		while (len) {
			ssize_t got = write((int)fd, base, len);

			if (got < 0) {
				if (errno == EINTR) continue;
				if (total) goto done;
				WASI_RETURN(WASI_EIO);
			}
			base += got;
			len -= (uint32_t)got;
			total += (uint32_t)got;
		}
	}
done:
	if (!wasi_poke32(vm, nout, total)) WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

/** Read into the first non-empty buffer of an iovec array. */
static int
wasi_readv(struct cwasm *vm, uint32_t fd, uint32_t iovs, uint32_t niov,
           uint32_t nout, cwasm_val *ret)
{
	uint32_t i;

	if (!wasi_fd_ok(fd)) WASI_RETURN(WASI_EBADF);

	for (i = 0; i < niov; i++) {
		const uint8_t *iov = cwasm_addr(vm, iovs + i * 8, 8);
		uint8_t *base;
		uint32_t len;
		ssize_t got;

		if (!iov) WASI_RETURN(WASI_EFAULT);
		len = ld32(iov + 4);
		base = cwasm_addr(vm, ld32(iov), len);
		if (!base) WASI_RETURN(WASI_EFAULT);
		if (!len) continue;

		do {
			got = read((int)fd, base, len);
		} while (got < 0 && errno == EINTR);
		if (got < 0) WASI_RETURN(WASI_EIO);
		if (!wasi_poke32(vm, nout, (uint32_t)got))
			WASI_RETURN(WASI_EFAULT);
		WASI_RETURN(WASI_ESUCCESS);
	}

	if (!wasi_poke32(vm, nout, 0)) WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_fd_write(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
              void *udata)
{
	(void)udata;
	return wasi_writev(vm, args[0].u32, args[1].u32, args[2].u32,
	                   args[3].u32, ret);
}

static int
wasi_fd_read(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
             void *udata)
{
	(void)udata;
	return wasi_readv(vm, args[0].u32, args[1].u32, args[2].u32,
	                  args[3].u32, ret);
}

static int
wasi_fd_close(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
              void *udata)
{
	(void)vm;
	(void)udata;
	/* The standard descriptors outlive the module. */
	WASI_RETURN(wasi_fd_ok(args[0].u32) ? WASI_ESUCCESS : WASI_EBADF);
}

static int
wasi_fd_seek(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
             void *udata)
{
	(void)vm;
	(void)udata;
	WASI_RETURN(wasi_fd_ok(args[0].u32) ? WASI_ESPIPE : WASI_EBADF);
}

static int
wasi_fd_fdstat_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                   void *udata)
{
	uint8_t *p;

	(void)udata;
	if (!wasi_fd_ok(args[0].u32)) WASI_RETURN(WASI_EBADF);
	p = cwasm_addr(vm, args[1].u32, 24);
	if (!p) WASI_RETURN(WASI_EFAULT);

	memset(p, 0, 24);
	p[0] = WASI_FILETYPE_CHARACTER_DEVICE;	/* fs_filetype */
	st16(p + 2, 0);				/* fs_flags */
	st64(p + 8, ~(uint64_t)0);		/* fs_rights_base */
	st64(p + 16, ~(uint64_t)0);		/* fs_rights_inheriting */
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_fd_filestat_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                     void *udata)
{
	uint8_t *p;

	(void)udata;
	if (!wasi_fd_ok(args[0].u32)) WASI_RETURN(WASI_EBADF);
	p = cwasm_addr(vm, args[1].u32, 64);
	if (!p) WASI_RETURN(WASI_EFAULT);

	memset(p, 0, 64);
	p[16] = WASI_FILETYPE_CHARACTER_DEVICE;	/* after dev and ino */
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_clock_time_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                    void *udata)
{
	struct timespec ts;
	clockid_t id;

	(void)udata;
	switch (args[0].u32) {
	case 0: id = CLOCK_REALTIME; break;
	case 1: id = CLOCK_MONOTONIC; break;
	default: id = CLOCK_MONOTONIC; break;	/* cpu time clocks */
	}
	if (clock_gettime(id, &ts) != 0) WASI_RETURN(WASI_EINVAL);
	if (!wasi_poke64(vm, args[2].u32,
	    (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec))
		WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_clock_res_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                   void *udata)
{
	(void)udata;
	if (!wasi_poke64(vm, args[1].u32, 1000)) WASI_RETURN(WASI_EFAULT);
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_random_get(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                void *udata)
{
	uint8_t *p = cwasm_addr(vm, args[0].u32, args[1].u32);
	uint32_t len = args[1].u32, i;
	int fd;

	(void)udata;
	if (!p) WASI_RETURN(WASI_EFAULT);

	fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		uint32_t got = 0;

		while (got < len) {
			ssize_t n = read(fd, p + got, len - got);

			if (n <= 0) break;
			got += (uint32_t)n;
		}
		close(fd);
		if (got == len) WASI_RETURN(WASI_ESUCCESS);
		p += got;
		len -= got;
	}

	/* Fall back to a per-instance xorshift: better than failing, and
	 * the module only asked for bytes, not for entropy guarantees.
	 */
	if (!vm->wasi.rng) vm->wasi.rng = (uint64_t)time(NULL) | 1;
	for (i = 0; i < len; i++) {
		vm->wasi.rng ^= vm->wasi.rng << 13;
		vm->wasi.rng ^= vm->wasi.rng >> 7;
		vm->wasi.rng ^= vm->wasi.rng << 17;
		p[i] = (uint8_t)(vm->wasi.rng >> 33);
	}
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_proc_exit(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
               void *udata)
{
	(void)ret;
	(void)udata;
	vm->exit_code = args[0].i32;
	return CWASM_EXIT;
}

static int
wasi_sched_yield(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                 void *udata)
{
	(void)vm;
	(void)args;
	(void)udata;
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_ok(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret, void *udata)
{
	(void)vm;
	(void)args;
	(void)udata;
	WASI_RETURN(WASI_ESUCCESS);
}

static int
wasi_badf(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
          void *udata)
{
	(void)vm;
	(void)args;
	(void)udata;
	WASI_RETURN(WASI_EBADF);
}

static int
wasi_notcapable(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
                void *udata)
{
	(void)vm;
	(void)args;
	(void)udata;
	WASI_RETURN(WASI_ENOTCAPABLE);
}

static int
wasi_nosys(struct cwasm *vm, const cwasm_val *args, cwasm_val *ret,
           void *udata)
{
	(void)vm;
	(void)args;
	(void)udata;
	WASI_RETURN(WASI_ENOSYS);
}

static const struct {
	const char *name;
	cwasm_hostfn fn;
} wasi_funcs[] = {
	{ "args_get",		wasi_args_get },
	{ "args_sizes_get",	wasi_args_sizes_get },
	{ "clock_res_get",	wasi_clock_res_get },
	{ "clock_time_get",	wasi_clock_time_get },
	{ "environ_get",	wasi_environ_get },
	{ "environ_sizes_get",	wasi_environ_sizes_get },
	{ "fd_advise",		wasi_ok },
	{ "fd_close",		wasi_fd_close },
	{ "fd_datasync",	wasi_ok },
	{ "fd_fdstat_get",	wasi_fd_fdstat_get },
	{ "fd_fdstat_set_flags", wasi_ok },
	{ "fd_filestat_get",	wasi_fd_filestat_get },
	{ "fd_prestat_dir_name", wasi_badf },
	{ "fd_prestat_get",	wasi_badf },
	{ "fd_read",		wasi_fd_read },
	{ "fd_seek",		wasi_fd_seek },
	{ "fd_sync",		wasi_ok },
	{ "fd_write",		wasi_fd_write },
	{ "path_create_directory", wasi_notcapable },
	{ "path_filestat_get",	wasi_notcapable },
	{ "path_open",		wasi_notcapable },
	{ "path_remove_directory", wasi_notcapable },
	{ "path_unlink_file",	wasi_notcapable },
	{ "poll_oneoff",	wasi_nosys },
	{ "proc_exit",		wasi_proc_exit },
	{ "random_get",		wasi_random_get },
	{ "sched_yield",	wasi_sched_yield },
};

static int
is_wasi_module(const struct func *f)
{
	return name_eq(f->imod, f->imod_len, "wasi_snapshot_preview1") ||
	    name_eq(f->imod, f->imod_len, "wasi_unstable");
}

int
cwasm_wasi_bind(struct cwasm *vm, int argc, char **argv, char **envp)
{
	uint32_t i;
	size_t j;

	vm->wasi.argc = argc > 0 ? argc : 0;
	vm->wasi.argv = argv;
	vm->wasi.envp = envp;
	for (vm->wasi.envc = 0; envp && envp[vm->wasi.envc]; vm->wasi.envc++)
		;

	for (i = 0; i < vm->nimports; i++) {
		struct func *f = &vm->funcs[i];

		if (f->host || !is_wasi_module(f)) continue;

		f->host = wasi_nosys;	/* unimplemented but linkable */
		for (j = 0; j < sizeof wasi_funcs / sizeof *wasi_funcs; j++) {
			if (name_eq(f->iname, f->iname_len,
			    wasi_funcs[j].name)) {
				f->host = wasi_funcs[j].fn;
				break;
			}
		}
	}
	return CWASM_OK;
}

#endif /* CWASM_NO_WASI */

/****************************************************************
 * Command line utility
 ****************************************************************/

#ifdef STAND_ALONE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

static char version_str[] = "0.1.0";

struct options {
	const char *entry;
	int verbose;
	int list;
	const char **envreq;	/* --env NAME or NAME=value requests */
	int nenvreq;
};

static void
usage(const char *progname)
{
	fprintf(stderr,
	    "Usage: %s [-hlvV] [-e func] [--env NAME] module.wasm [args...]\n"
	    "  -e func    call this export instead of _start\n"
	    "  --env NAME forward one host variable, or NAME=value to set it;\n"
	    "             repeatable. Without it the module sees no environment\n"
	    "  -l         list the module's imports and exports, then exit\n"
	    "  -v         verbose: repeat for more detail\n"
	    "  -V         print the version\n"
	    "  -h         this help\n",
	    progname);
}

static void *
read_file(const char *path, size_t *len)
{
	FILE *fp = fopen(path, "rb");
	uint8_t *buf = NULL;
	long size;

	if (!fp) return NULL;
	if (fseek(fp, 0, SEEK_END) != 0 || (size = ftell(fp)) < 0)
		goto done;
	rewind(fp);
	buf = malloc((size_t)size ? (size_t)size : 1);
	if (!buf) goto done;
	if (fread(buf, 1, (size_t)size, fp) != (size_t)size) {
		free(buf);
		buf = NULL;
		goto done;
	}
	*len = (size_t)size;
done:
	fclose(fp);
	return buf;
}

static const char *
type_name(uint8_t t)
{
	switch (t) {
	case CWASM_I32: return "i32";
	case CWASM_I64: return "i64";
	case CWASM_F32: return "f32";
	case CWASM_F64: return "f64";
	default: return "?";
	}
}

static void
list_module(struct cwasm *vm)
{
	static const char *kinds[] = { "func", "table", "memory", "global" };
	uint32_t i;

	for (i = 0; i < vm->nimports; i++) {
		struct func *f = &vm->funcs[i];

		printf("import %.*s.%.*s (func %u)\n", (int)f->imod_len,
		       f->imod, (int)f->iname_len, f->iname, i);
	}
	for (i = 0; i < vm->nexports; i++) {
		struct export *e = &vm->exports[i];

		printf("export %.*s (%s %u)", (int)e->len, e->name,
		       e->kind < 4 ? kinds[e->kind] : "?", e->idx);
		if (e->kind == 0 && e->idx < vm->nfuncs) {
			struct ftype *t = &vm->types[vm->funcs[e->idx].type];
			uint32_t j;

			printf(" : (");
			for (j = 0; j < t->nparam; j++)
				printf("%s%s", j ? ", " : "",
				       type_name(t->param[j]));
			printf(") -> %s", t->nresult ?
			       type_name(t->result[0]) : "void");
		}
		putchar('\n');
	}
}

/** Convert one command line argument to the type the callee expects. */
static int
parse_arg(const char *s, uint8_t type, cwasm_val *out)
{
	char *end;

	errno = 0;
	switch (type) {
	case CWASM_I32:
		out->i32 = (int32_t)strtoll(s, &end, 0);
		break;
	case CWASM_I64:
		out->i64 = strtoll(s, &end, 0);
		break;
	case CWASM_F32:
		out->f32 = strtof(s, &end);
		break;
	case CWASM_F64:
		out->f64 = strtod(s, &end);
		break;
	default:
		return CWASM_EUNSUP;
	}
	if (end == s || *end || errno) return CWASM_EARGS;
	return CWASM_OK;
}

static void
print_val(const cwasm_val *v, uint8_t type)
{
	switch (type) {
	case CWASM_I32: printf("%" PRId32 "\n", v->i32); break;
	case CWASM_I64: printf("%" PRId64 "\n", v->i64); break;
	case CWASM_F32: printf("%.9g\n", (double)v->f32); break;
	case CWASM_F64: printf("%.17g\n", v->f64); break;
	default: printf("?\n"); break;
	}
}

/** Invoke one export, converting arguments from the command line. */
static int
invoke(struct cwasm *vm, const char *name, int argc, char **argv,
       int verbose)
{
	uint8_t types[64];
	cwasm_val args[32], ret;
	int nparams = 0, nresults = 0, i, rc;

	rc = cwasm_signature(vm, name, types, (int)sizeof types, &nparams,
	                     &nresults);
	if (rc != CWASM_OK) {
		fprintf(stderr, "%s: %s\n", name, cwasm_errstr(rc));
		return rc;
	}
	if (nparams > (int)(sizeof args / sizeof *args)) {
		fprintf(stderr, "%s: too many parameters\n", name);
		return CWASM_ELIMIT;
	}
	/* A WASI entry point takes no WASM arguments: the command line
	 * reaches it through args_get instead.
	 */
	if (nparams && argc != nparams) {
		fprintf(stderr, "%s: expected %d argument%s, got %d\n", name,
		        nparams, nparams == 1 ? "" : "s", argc);
		return CWASM_EARGS;
	}

	for (i = 0; i < nparams; i++) {
		rc = parse_arg(argv[i], types[i], &args[i]);
		if (rc != CWASM_OK) {
			fprintf(stderr, "%s: bad %s argument '%s'\n", name,
			        type_name(types[i]), argv[i]);
			return rc;
		}
	}

	if (verbose) fprintf(stderr, "calling %s\n", name);
	ret.u64 = 0;
	rc = cwasm_call(vm, name, args, nparams, &ret);
	if (rc == CWASM_OK && nresults)
		print_val(&ret, types[nparams]);
	return rc;
}

/* Build a NULL-terminated environment vector from the --env requests.
 *
 * A request already of the form NAME=value is forwarded verbatim; a bare
 * NAME forwards the host's current value and is dropped with a warning
 * when the host does not set it. With no --env the vector is empty: the
 * runner exposes nothing of its own environment unless asked, so a module
 * cannot read the host's variables by default. Returns NULL only on an
 * allocation failure; an empty request list yields a one-element vector.
 */
static char **
build_env(const struct options *opt)
{
	char **env = calloc((size_t)opt->nenvreq + 1, sizeof *env);
	int n = 0, i;

	if (!env) return NULL;
	for (i = 0; i < opt->nenvreq; i++) {
		const char *req = opt->envreq[i];

		if (strchr(req, '=')) {
			env[n] = strdup(req);
		} else {
			const char *val = getenv(req);

			if (!val) {
				fprintf(stderr,
				        "cwasm: --env %s: not set, ignored\n", req);
				continue;
			}
			env[n] = malloc(strlen(req) + strlen(val) + 2);
			if (env[n]) sprintf(env[n], "%s=%s", req, val);
		}
		if (!env[n]) {			/* allocation failed */
			while (n > 0) free(env[--n]);
			free(env);
			return NULL;
		}
		n++;
	}
	env[n] = NULL;
	return env;
}

static void
free_env(char **env)
{
	size_t i;

	if (!env) return;
	for (i = 0; env[i]; i++) free(env[i]);
	free(env);
}

static int
process_args(int argc, char **argv, struct options *opt)
{
	static const struct option longopts[] = {
		{ "env", required_argument, NULL, 'E' },
		{ NULL, 0, NULL, 0 },
	};
	int c;

	while ((c = getopt_long(argc, argv, "+e:hlvV", longopts, NULL)) != -1) {
		switch (c) {
		case 'e':
			opt->entry = optarg;
			break;
		case 'E': {			/* --env */
			const char **p = realloc(opt->envreq,
			    ((size_t)opt->nenvreq + 1) * sizeof *p);

			if (!p) {
				fprintf(stderr, "cwasm: out of memory\n");
				return -1;
			}
			opt->envreq = p;
			opt->envreq[opt->nenvreq++] = optarg;
			break;
		}
		case 'l':
			opt->list = 1;
			break;
		case 'v':
			opt->verbose++;
			break;
		case 'V':
			printf("cwasm %s (built: %s)\n", version_str,
			       __DATE__ " " __TIME__);
			return 1;
		default:
		case 'h':
			return -1;
		}
	}
	return 0;
}

int
main(int argc, char *argv[])
{
	const char *progname = strrchr(argv[0], '/');
	struct options opt = { NULL, 0, 0, NULL, 0 };
	struct cwasm *vm;
	const char *entry;
	char **envp;
	uint8_t *mod;
	size_t len;
	int rc, status = EXIT_SUCCESS;

	progname = progname ? progname + 1 : argv[0];

	rc = process_args(argc, argv, &opt);
	if (rc) {
		if (rc < 0) usage(progname);
		return rc < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
	}
	if (optind >= argc) {
		usage(progname);
		return EXIT_FAILURE;
	}

	mod = read_file(argv[optind], &len);
	if (!mod) {
		fprintf(stderr, "%s: %s\n", argv[optind], strerror(errno));
		return EXIT_FAILURE;
	}

	vm = cwasm_load(mod, len, &rc);
	if (!vm) {
		fprintf(stderr, "%s: %s\n", argv[optind], cwasm_errstr(rc));
		free(mod);
		return EXIT_FAILURE;
	}
	if (opt.verbose) {
		fprintf(stderr, "%s: %u types, %u functions (%u imported), "
		        "%u globals, %u exports, %u pages\n", argv[optind],
		        vm->ntypes, vm->nfuncs, vm->nimports, vm->nglobals,
		        vm->nexports, vm->pages);
	}
	if (opt.list) {
		list_module(vm);
		cwasm_free(vm);
		free(mod);
		free(opt.envreq);
		return EXIT_SUCCESS;
	}

	/* The module's environment holds only the variables named with
	 * --env; the host's own environment is not forwarded.
	 */
	envp = build_env(&opt);
	free(opt.envreq);
	if (!envp) {
		fprintf(stderr, "%s: out of memory\n", progname);
		cwasm_free(vm);
		free(mod);
		return EXIT_FAILURE;
	}

	/* The module sees itself as argv[0]; cwasm's own options are
	 * consumed here and the rest is passed through.
	 */
	cwasm_wasi_bind(vm, argc - optind, argv + optind, envp);

	rc = cwasm_start(vm);
	if (rc == CWASM_OK) {
		entry = opt.entry ? opt.entry : "_start";
		rc = invoke(vm, entry, argc - optind - 1, argv + optind + 1,
		            opt.verbose);
	}

	if (rc == CWASM_EXIT) {
		status = cwasm_exit_code(vm);
	} else if (rc != CWASM_OK) {
		fprintf(stderr, "%s: %s\n", argv[optind], cwasm_errstr(rc));
		status = EXIT_FAILURE;
	}

	cwasm_free(vm);
	free(mod);
	free_env(envp);
	return status;
}
#endif
