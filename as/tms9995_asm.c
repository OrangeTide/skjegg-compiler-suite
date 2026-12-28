/* tms9995_asm.c : a TMS9900/TMS9995 assembler that emits a flat image.
 *
 * This is the bring-up assembler for the TMS9995 target. It reads the GAS
 * subset the TMS9995 backend emits (and the freestanding runtime is written
 * in), assembles one or more input files, and writes a single flat binary
 * image: assembler and linker collapsed into one tool, the way the WASM and
 * ColdFire bring-up paths started before the full ELF toolchain existed.
 *
 *   skj-as-tms9995 -o image.bin start.s prog.s ...
 *
 * All input files share one global symbol table and are laid out in file
 * order: every file's .text, then every file's .data, then .bss (reserved
 * zero space, not written to the image). The image loads at address 0 and
 * carries its own reset vector in the first words of the first file's .text,
 * so start.s must come first. Addresses are 16-bit, instructions word-aligned.
 *
 * Syntax (my own GAS-like subset, close to the GNU tms9900 port):
 *   - registers r0..r15; indirect *r1; auto-increment *r1+;
 *   - symbolic/indexed @expr and @expr(rN); immediates are bare expressions;
 *   - labels end in ':'; ';' starts a line comment;
 *   - directives .text .data .bss .globl .global .extern .word .byte
 *     .ascii .asciz .string .space .skip .even .align .set .equ .comm;
 *   - expressions are sym/number joined by + and -, optional leading -.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>

static char *
xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) {
        fprintf(stderr, "skj-as-tms9995: out of memory\n");
        exit(1);
    }
    memcpy(p, s, n);
    return p;
}

#define SEC_TEXT 0
#define SEC_DATA 1
#define SEC_BSS  2

#define IMG_BYTES 65536

/* The highest address the flat image, including its bss (the stack lives at the
   top of bss), may reach. The TMS9995 shadows 0xF000-0xF0FB with 256 bytes of
   on-chip RAM and reserves the vectors and decrementer above that, so anything
   the linker places at 0xF000 or above would not be served from the loaded
   image at run time. Keeping the whole image below 0xF000 turns an overflow,
   which otherwise corrupts the stack silently, into a build error. */
#define USABLE_TOP 0xF000

/* ---- symbol table -------------------------------------------------------- */

struct sym {
    char    *name;
    int      sec;        /* SEC_* or -1 for an absolute (.set/.equ) value */
    uint32_t off;        /* offset within section, or absolute value */
    int      defined;
    struct sym *next;
};

static struct sym *symbols;

/* The backend restarts its local-label counter (.L...) at each translation
   unit, so the same .L name recurs across the files assembled together here.
   A .L label is only ever referenced within the file that defines it, so scope
   it to that file: the effective symbol name carries the current file index.
   The front ends number their compiler-generated local globals the same way,
   each restarting per unit and referenced only within that unit: string
   literals as __str_<n>, floating-point literals as __flt_<n>, and for-in
   iterator temporaries as __forin_<n>.  Two files linked together (a program
   and a runtime object, or two objects that both use float literals) each
   define __str_1 / __flt_1, so scope those per file too; otherwise the second
   definition would silently override the first and a reference would resolve to
   the wrong constant.  A runtime helper such as __muldi3, __udivdi3 or
   __skj_dadd is a real cross-file global and keeps its shared name. */
static int cur_fileidx;

static int
is_file_local(const char *name)
{
    return (name[0] == '.' && name[1] == 'L') ||
           strncmp(name, "__str_", 6) == 0 ||
           strncmp(name, "__flt_", 6) == 0 ||
           strncmp(name, "__forin_", 8) == 0;
}

static const char *
eff_name(const char *name, char *buf, size_t bufsz)
{
    if (is_file_local(name)) {
        snprintf(buf, bufsz, "%d\x01%s", cur_fileidx, name);
        return buf;
    }
    return name;
}

static struct sym *
sym_find(const char *name)
{
    char buf[160];
    const char *key = eff_name(name, buf, sizeof buf);
    struct sym *s;
    for (s = symbols; s; s = s->next)
        if (strcmp(s->name, key) == 0)
            return s;
    return NULL;
}

static struct sym *
sym_intern(const char *name)
{
    char buf[160];
    const char *key;
    struct sym *s = sym_find(name);
    if (s)
        return s;
    key = eff_name(name, buf, sizeof buf);
    s = calloc(1, sizeof *s);
    s->name = xstrdup(key);
    s->sec = -1;
    s->next = symbols;
    symbols = s;
    return s;
}

/* ---- error handling ------------------------------------------------------ */

static const char *cur_file = "?";
static int cur_line = 0;

static void
fail(const char *msg, const char *detail)
{
    fprintf(stderr, "skj-as-tms9995: %s:%d: %s%s%s\n", cur_file, cur_line,
            msg, detail ? ": " : "", detail ? detail : "");
    exit(1);
}

/* ---- parsed program ------------------------------------------------------ */

struct line {
    char       *text;      /* the operand/mnemonic text, label stripped */
    const char *file;
    int         fileidx;   /* input-file index, for scoping .L local labels */
    int         lineno;
    int         sec;       /* section this line assembles into */
    uint32_t    addr;      /* absolute address assigned in pass 1 */
    uint32_t    start_off; /* section-relative offset of the item, for relaxation */
    int         jkind;     /* branch relaxation: -1 unknown, 0 not an F_2 jump,
                              1 conditional jump, 2 unconditional jmp */
    int         jlong;     /* 0 short (one word), 1 relaxed to the long form */
    int         frag;      /* GC fragment id: 0 = always kept (data, bss, file
                              headers, directives); >0 = one .text function */
    struct line *next;
};

static struct line *prog_head, *prog_tail;

/* Section sizes and emitted bytes. text and data hold real bytes; bss only
 * reserves space. */
static uint32_t sec_size[3];
static uint32_t sec_base[3];

static uint8_t  image[IMG_BYTES];
static uint32_t image_hi;     /* highest written address + 1 */

/* ---- lexing helpers ------------------------------------------------------ */

static char *
skip_ws(char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* Read an identifier into buf; returns the char past it, or NULL if none. */
static char *
lex_ident(char *p, char *buf, size_t n)
{
    size_t i = 0;
    if (!(isalpha((unsigned char)*p) || *p == '_' || *p == '.'))
        return NULL;
    while (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '$') {
        if (i + 1 < n)
            buf[i++] = *p;
        p++;
    }
    buf[i] = 0;
    return p;
}

/* ---- expression evaluation ----------------------------------------------
 *
 * expr := ['-'] term { ('+'|'-') term }
 * term := number | symbol
 * A relocatable result carries a section; an absolute one has sec == -1.
 * pass==1 permits undefined symbols (value 0); pass==2 requires them. */

struct value {
    int      sec;    /* -1 absolute, else SEC_* (base added at resolve) */
    int32_t  off;
};

static int eval_pass;

static char *
eval_term(char *p, struct value *v)
{
    p = skip_ws(p);
    if (isdigit((unsigned char)*p)) {
        char *end;
        long n = strtol(p, &end, 0);
        v->sec = -1;
        v->off = (int32_t)n;
        return end;
    }
    {
        char name[128];
        char *q = lex_ident(p, name, sizeof name);
        struct sym *s;
        if (!q)
            fail("bad expression operand", p);
        s = sym_find(name);
        if (!s || !s->defined) {
            if (eval_pass == 2)
                fail("undefined symbol", name);
            v->sec = -1;
            v->off = 0;
            return q;
        }
        v->sec = s->sec;
        v->off = (int32_t)s->off;
        return q;
    }
}

static char *
eval_expr(char *p, struct value *v)
{
    struct value t;
    int neg = 0;
    p = skip_ws(p);
    if (*p == '-') {
        neg = 1;
        p++;
    } else if (*p == '+') {
        p++;
    }
    p = eval_term(p, v);
    if (neg) {
        if (v->sec != -1)
            fail("cannot negate a relocatable symbol", NULL);
        v->off = -v->off;
    }
    for (;;) {
        p = skip_ws(p);
        if (*p == '+') {
            p = eval_term(p + 1, &t);
            if (v->sec == -1)
                v->sec = t.sec;
            else if (t.sec != -1)
                fail("sum of two relocatable symbols", NULL);
            v->off += t.off;
        } else if (*p == '-') {
            p = eval_term(p + 1, &t);
            if (t.sec != -1) {
                if (t.sec != v->sec)
                    fail("difference of symbols in different sections", NULL);
                v->sec = -1;   /* sym - sym is absolute */
            }
            v->off -= t.off;
        } else {
            break;
        }
    }
    return p;
}

/* Resolve a value to a final 16-bit number (pass 2). */
static uint16_t
resolve(const struct value *v)
{
    int32_t a = v->off;
    if (v->sec != -1)
        a += (int32_t)sec_base[v->sec];
    return (uint16_t)a;
}

/* ---- the instruction table ----------------------------------------------- */

enum fmt {
    F_1,     /* dual operand, src + dst general */
    F_2,     /* jump, signed 8-bit displacement to a label */
    F_2CRU,  /* single-bit CRU, signed 8-bit displacement constant */
    F_3,     /* general src + dst register (COC/CZC/XOR/MPY/DIV) */
    F_4,     /* CRU multi-bit: general src + count */
    F_5,     /* shift: register + count */
    F_6,     /* single general operand */
    F_7,     /* no operand */
    F_8I,    /* immediate to a register (LI/AI/ANDI/ORI/CI) */
    F_8R,    /* register only (STWP/STST/LST/LWP) */
    F_8IMM,  /* bare immediate (LWPI/LIMI) */
    F_9S     /* signed mul/div: single general src, implied R0:R1 */
};

struct insn {
    const char *mn;
    enum fmt    fmt;
    uint16_t    opc;   /* base opcode with operand fields zero */
};

static const struct insn insns[] = {
    /* format I */
    { "a",    F_1, 0xA000 }, { "ab",   F_1, 0xB000 },
    { "c",    F_1, 0x8000 }, { "cb",   F_1, 0x9000 },
    { "s",    F_1, 0x6000 }, { "sb",   F_1, 0x7000 },
    { "soc",  F_1, 0xE000 }, { "socb", F_1, 0xF000 },
    { "szc",  F_1, 0x4000 }, { "szcb", F_1, 0x5000 },
    { "mov",  F_1, 0xC000 }, { "movb", F_1, 0xD000 },
    /* format II jumps */
    { "jmp",  F_2, 0x1000 }, { "jlt",  F_2, 0x1100 },
    { "jle",  F_2, 0x1200 }, { "jeq",  F_2, 0x1300 },
    { "jhe",  F_2, 0x1400 }, { "jgt",  F_2, 0x1500 },
    { "jne",  F_2, 0x1600 }, { "jnc",  F_2, 0x1700 },
    { "joc",  F_2, 0x1800 }, { "jno",  F_2, 0x1900 },
    { "jl",   F_2, 0x1A00 }, { "jh",   F_2, 0x1B00 },
    { "jop",  F_2, 0x1C00 },
    { "sbo",  F_2CRU, 0x1D00 }, { "sbz",  F_2CRU, 0x1E00 },
    { "tb",   F_2CRU, 0x1F00 },
    /* format III */
    { "coc",  F_3, 0x2000 }, { "czc",  F_3, 0x2400 },
    { "xor",  F_3, 0x2800 }, { "mpy",  F_3, 0x3800 },
    { "div",  F_3, 0x3C00 },
    /* format IV CRU */
    { "ldcr", F_4, 0x3000 }, { "stcr", F_4, 0x3400 },
    /* format V shifts */
    { "sra",  F_5, 0x0800 }, { "srl",  F_5, 0x0900 },
    { "sla",  F_5, 0x0A00 }, { "src",  F_5, 0x0B00 },
    /* format VI single operand */
    { "blwp", F_6, 0x0400 }, { "b",    F_6, 0x0440 },
    { "x",    F_6, 0x0480 }, { "clr",  F_6, 0x04C0 },
    { "neg",  F_6, 0x0500 }, { "inv",  F_6, 0x0540 },
    { "inc",  F_6, 0x0580 }, { "inct", F_6, 0x05C0 },
    { "dec",  F_6, 0x0600 }, { "dect", F_6, 0x0640 },
    { "bl",   F_6, 0x0680 }, { "swpb", F_6, 0x06C0 },
    { "seto", F_6, 0x0700 }, { "abs",  F_6, 0x0740 },
    /* format VII control */
    { "idle", F_7, 0x0340 }, { "rset", F_7, 0x0360 },
    { "rtwp", F_7, 0x0380 }, { "ckon", F_7, 0x03A0 },
    { "ckof", F_7, 0x03C0 }, { "lrex", F_7, 0x03E0 },
    /* nop: the conventional no-op, JMP $+2 (displacement 0, falls through) */
    { "nop",  F_7, 0x1000 },
    /* format VIII immediate */
    { "li",   F_8I, 0x0200 }, { "ai",   F_8I, 0x0220 },
    { "andi", F_8I, 0x0240 }, { "ori",  F_8I, 0x0260 },
    { "ci",   F_8I, 0x0280 },
    { "stwp", F_8R, 0x02A0 }, { "stst", F_8R, 0x02C0 },
    { "lst",  F_8R, 0x0080 }, { "lwp",  F_8R, 0x0090 },
    { "lwpi", F_8IMM, 0x02E0 }, { "limi", F_8IMM, 0x0300 },
    /* format IX signed mul/div */
    { "divs", F_9S, 0x0180 }, { "mpys", F_9S, 0x01C0 },
    { NULL, 0, 0 }
};

static const struct insn *
find_insn(const char *mn)
{
    int i;
    for (i = 0; insns[i].mn; i++)
        if (strcmp(insns[i].mn, mn) == 0)
            return &insns[i];
    return NULL;
}

/* How many 16-bit words a general operand adds beyond the opcode word:
 * @expr and @expr(rN) carry one extra word; registers and indirects none. */
static int
genop_extra_words(const char *op)
{
    op = skip_ws((char *)op);
    return *op == '@' ? 1 : 0;
}

/* The number of words an instruction occupies, from operand syntax alone
 * (needed in pass 1 before symbol values are known). */
static int
insn_words(const struct insn *in, char *ops)
{
    int w = 1;
    char *comma;
    switch (in->fmt) {
    case F_1:
    case F_4:
        /* two general operands */
        comma = strchr(ops, ',');
        if (!comma)
            fail("expected two operands", in->mn);
        *comma = 0;
        w += genop_extra_words(ops);
        w += genop_extra_words(comma + 1);
        *comma = ',';
        break;
    case F_3:
        /* general src , register dst */
        comma = strchr(ops, ',');
        if (!comma)
            fail("expected two operands", in->mn);
        *comma = 0;
        w += genop_extra_words(ops);
        *comma = ',';
        break;
    case F_6:
    case F_9S:
        w += genop_extra_words(ops);
        break;
    case F_8I:
    case F_8IMM:
        w += 1;  /* the immediate word */
        break;
    default:
        break;
    }
    return w;
}

/* ---- operand parsing (pass 2) -------------------------------------------- */

/* A parsed general address: mode (Ts/Td 0-3), reg field, and whether an
 * extra word is present (for @expr). */
struct genop {
    int           mode;
    int           reg;
    int           has_word;
    struct value  word;
};

static int
parse_reg(const char *p)
{
    if ((p[0] == 'r' || p[0] == 'R') && isdigit((unsigned char)p[1])) {
        int n = atoi(p + 1);
        if (n >= 0 && n <= 15) {
            /* reject a trailing non-digit so "rx" is not register r;
               trailing whitespace is fine (an operand may carry it) */
            const char *q = p + 1;
            while (isdigit((unsigned char)*q))
                q++;
            while (*q == ' ' || *q == '\t')
                q++;
            if (*q == 0)
                return n;
        }
    }
    return -1;
}

static void
parse_genop(char *op, struct genop *g)
{
    op = skip_ws(op);
    g->has_word = 0;
    if (op[0] == '*') {
        char *r = skip_ws(op + 1);
        int autoinc = 0;
        char *end = r + strlen(r);
        while (end > r && (end[-1] == ' ' || end[-1] == '\t'))
            end--;
        if (end > r && end[-1] == '+') {
            autoinc = 1;
            end[-1] = 0;
        } else {
            *end = 0;
        }
        g->reg = parse_reg(skip_ws(r));
        if (g->reg < 0)
            fail("bad indirect register", op);
        g->mode = autoinc ? 3 : 1;
        return;
    }
    if (op[0] == '@') {
        char *e = op + 1;
        char *paren = strchr(e, '(');
        g->mode = 2;
        g->has_word = 1;
        if (paren) {
            char *rp = paren + 1;
            char *close = strchr(rp, ')');
            if (!close)
                fail("missing ) in indexed operand", op);
            *close = 0;
            g->reg = parse_reg(skip_ws(rp));
            if (g->reg < 1)
                fail("index register must be r1..r15", op);
            *paren = 0;
        } else {
            g->reg = 0;
        }
        eval_expr(e, &g->word);
        return;
    }
    /* a bare register */
    g->reg = parse_reg(op);
    if (g->reg < 0)
        fail("bad operand", op);
    g->mode = 0;
}

/* ---- image emission ------------------------------------------------------ */

static uint32_t emit_sec;
static uint32_t emit_off;   /* running offset within emit_sec */
static struct line *cur_item;   /* the line handle_item is sizing/emitting */

static void
put_byte(uint8_t b)
{
    uint32_t a = sec_base[emit_sec] + emit_off;
    if (a >= IMG_BYTES)
        fail("image overflow", NULL);
    if (emit_sec != SEC_BSS)
        image[a] = b;
    else if (b != 0)
        fail("nonzero byte in .bss", NULL);
    emit_off++;
    if (a + 1 > image_hi)
        image_hi = a + 1;
}

static void
put_word(uint16_t w)
{
    put_byte((uint8_t)(w >> 8));   /* big-endian */
    put_byte((uint8_t)w);
}

/* ---- two-pass driver ----------------------------------------------------- */

static void
add_line(char *text, int sec)
{
    struct line *l = calloc(1, sizeof *l);
    l->text = xstrdup(text);
    l->file = cur_file;
    l->lineno = cur_line;
    l->sec = sec;
    l->jkind = -1;
    if (prog_tail)
        prog_tail->next = l;
    else
        prog_head = l;
    prog_tail = l;
}

/* directive and label handling shared by pass 1 (sizing) and pass 2 (emit).
 * Returns the item size in bytes for pass 1; emits for pass 2. */
static int
handle_item(char *text, int sec, int pass)
{
    char mn[128];
    char *p = skip_ws(text);
    char *rest;

    if (*p == 0)
        return 0;

    if (p[0] == '.') {
        char *q = lex_ident(p, mn, sizeof mn);
        rest = skip_ws(q);
        if (strcmp(mn, ".text") == 0 || strcmp(mn, ".data") == 0 ||
            strcmp(mn, ".bss") == 0 || strcmp(mn, ".globl") == 0 ||
            strcmp(mn, ".global") == 0 || strcmp(mn, ".extern") == 0 ||
            strcmp(mn, ".type") == 0 || strcmp(mn, ".size") == 0 ||
            strcmp(mn, ".section") == 0)
            return 0;   /* section switches handled by caller; rest no-ops */
        if (strcmp(mn, ".word") == 0) {
            int n = 0;
            char *s = rest;
            while (*s) {
                struct value v;
                s = eval_expr(s, &v);
                if (pass == 2)
                    put_word(resolve(&v));
                n += 2;
                s = skip_ws(s);
                if (*s == ',')
                    s++;
                else
                    break;
            }
            return n;
        }
        if (strcmp(mn, ".byte") == 0) {
            int n = 0;
            char *s = rest;
            while (*s) {
                struct value v;
                s = eval_expr(s, &v);
                if (pass == 2)
                    put_byte((uint8_t)resolve(&v));
                n += 1;
                s = skip_ws(s);
                if (*s == ',')
                    s++;
                else
                    break;
            }
            return n;
        }
        if (strcmp(mn, ".ascii") == 0 || strcmp(mn, ".asciz") == 0 ||
            strcmp(mn, ".string") == 0) {
            int zero = strcmp(mn, ".ascii") != 0;
            int n = 0;
            char *s = skip_ws(rest);
            if (*s != '"')
                fail("expected string literal", rest);
            s++;
            while (*s && *s != '"') {
                char c = *s++;
                if (c == '\\' && *s) {
                    char e = *s++;
                    switch (e) {
                    case 'n': c = '\n'; break;
                    case 't': c = '\t'; break;
                    case 'r': c = '\r'; break;
                    case '0': c = '\0'; break;
                    case '\\': c = '\\'; break;
                    case '"': c = '"'; break;
                    default:  c = e; break;
                    }
                }
                if (pass == 2)
                    put_byte((uint8_t)c);
                n++;
            }
            if (zero) {
                if (pass == 2)
                    put_byte(0);
                n++;
            }
            return n;
        }
        if (strcmp(mn, ".space") == 0 || strcmp(mn, ".skip") == 0) {
            struct value v;
            eval_expr(rest, &v);
            if (v.sec != -1)
                fail(".space needs a constant", NULL);
            if (pass == 2) {
                int i;
                for (i = 0; i < v.off; i++)
                    put_byte(0);
            }
            return (int)v.off;
        }
        if (strcmp(mn, ".even") == 0 || strcmp(mn, ".align") == 0) {
            /* align the section offset to an even address */
            uint32_t off = (pass == 2) ? emit_off : (uint32_t)-1;
            (void)off;
            return -1;   /* signal: caller pads to even */
        }
        if (strcmp(mn, ".set") == 0 || strcmp(mn, ".equ") == 0) {
            /* handled in pass 1 at parse time; nothing to size/emit */
            return 0;
        }
        if (strcmp(mn, ".comm") == 0)
            return 0;   /* handled specially in pass 1 */
        fail("unknown directive", mn);
    }

    /* an instruction */
    {
        char *q = lex_ident(p, mn, sizeof mn);
        const struct insn *in;
        char *ops;
        if (!q)
            fail("bad mnemonic", p);
        {
            size_t i;
            for (i = 0; mn[i]; i++)
                mn[i] = (char)tolower((unsigned char)mn[i]);
        }
        in = find_insn(mn);
        if (!in)
            fail("unknown instruction", mn);
        ops = skip_ws(q);
        /* branch relaxation: an F_2 jump is one word when its target is in the
           +-128-word range, else it grows to a long form (an absolute B, which
           has no range limit).  cur_item->jlong, set by the relaxation loop,
           decides; jkind records the subtype so pass 2 emits the right form. */
        if (in->fmt == F_2 && cur_item) {
            cur_item->jkind = (in->opc == 0x1000) ? 2 : 1;  /* 2 = jmp */
            if (pass == 1)
                return cur_item->jlong
                       ? (cur_item->jkind == 2 ? 2 : 4) * 2   /* words -> bytes */
                       : 1 * 2;
            if (cur_item->jlong) {
                struct value tgt;
                eval_expr(ops, &tgt);
                if (cur_item->jkind == 2) {
                    /* long unconditional: B @target */
                    put_word(0x0460);
                    put_word(resolve(&tgt));
                } else {
                    /* long conditional: take the branch to a nearby B, else
                       skip it with a short jmp -- no inverted-condition jump
                       needed (TMS9900 has no inverse for JGT/JLT). */
                    put_word((uint16_t)(in->opc | 1));   /* jcc +1 -> the B */
                    put_word((uint16_t)(0x1000 | 2));    /* jmp +2 -> past B */
                    put_word(0x0460);
                    put_word(resolve(&tgt));
                }
                return 0;   /* already emitted */
            }
            /* short form falls through to the normal F_2 encoder below */
        }
        if (pass == 1)
            return insn_words(in, ops) * 2;
        /* pass 2: encode */
        {
            uint16_t word = in->opc;
            struct genop src, dst;
            char *comma;
            struct value imm;
            switch (in->fmt) {
            case F_1:
            case F_4:
                comma = strchr(ops, ',');
                *comma = 0;
                parse_genop(ops, &src);
                if (in->fmt == F_1) {
                    parse_genop(comma + 1, &dst);
                    word |= (uint16_t)((dst.mode << 10) | (dst.reg << 6) |
                                       (src.mode << 4) | src.reg);
                    put_word(word);
                    if (src.has_word)
                        put_word(resolve(&src.word));
                    if (dst.has_word)
                        put_word(resolve(&dst.word));
                } else {
                    /* F_4: src general, dst is a count 0..15 */
                    struct value cnt;
                    eval_expr(comma + 1, &cnt);
                    word |= (uint16_t)(((cnt.off & 0xF) << 6) |
                                       (src.mode << 4) | src.reg);
                    put_word(word);
                    if (src.has_word)
                        put_word(resolve(&src.word));
                }
                break;
            case F_3:
                comma = strchr(ops, ',');
                *comma = 0;
                parse_genop(ops, &src);
                {
                    int d = parse_reg(skip_ws(comma + 1));
                    if (d < 0)
                        fail("format III dst must be a register", ops);
                    word |= (uint16_t)((d << 6) | (src.mode << 4) | src.reg);
                }
                put_word(word);
                if (src.has_word)
                    put_word(resolve(&src.word));
                break;
            case F_5:
                comma = strchr(ops, ',');
                if (!comma)
                    fail("shift needs register, count", ops);
                *comma = 0;
                {
                    int w = parse_reg(skip_ws(ops));
                    struct value cnt;
                    if (w < 0)
                        fail("shift target must be a register", ops);
                    eval_expr(comma + 1, &cnt);
                    word |= (uint16_t)(((cnt.off & 0xF) << 4) | w);
                }
                put_word(word);
                break;
            case F_6:
            case F_9S:
                parse_genop(ops, &src);
                word |= (uint16_t)((src.mode << 4) | src.reg);
                put_word(word);
                if (src.has_word)
                    put_word(resolve(&src.word));
                break;
            case F_7:
                put_word(word);
                break;
            case F_8I:
                comma = strchr(ops, ',');
                if (!comma)
                    fail("immediate op needs register, value", ops);
                *comma = 0;
                {
                    int w = parse_reg(skip_ws(ops));
                    if (w < 0)
                        fail("immediate op target must be a register", ops);
                    word |= (uint16_t)w;
                }
                eval_expr(comma + 1, &imm);
                put_word(word);
                put_word(resolve(&imm));
                break;
            case F_8R:
                {
                    int w = parse_reg(skip_ws(ops));
                    if (w < 0)
                        fail("operand must be a register", ops);
                    word |= (uint16_t)w;
                }
                put_word(word);
                break;
            case F_8IMM:
                eval_expr(ops, &imm);
                put_word(word);
                put_word(resolve(&imm));
                break;
            case F_2:
                {
                    struct value tgt;
                    int32_t disp;
                    eval_expr(ops, &tgt);
                    /* displacement in words from the word after this one */
                    disp = ((int32_t)resolve(&tgt) -
                            (int32_t)(sec_base[emit_sec] + emit_off + 2)) / 2;
                    if (disp < -128 || disp > 127)
                        fail("jump target out of range", in->mn);
                    word |= (uint16_t)(disp & 0xFF);
                    put_word(word);
                }
                break;
            case F_2CRU:
                {
                    struct value d;
                    eval_expr(ops, &d);
                    word |= (uint16_t)(d.off & 0xFF);
                    put_word(word);
                }
                break;
            }
        }
        return 0;
    }
}

/* ---- pass 1: section switches, labels, .set, .comm, sizing --------------- */

static int bss_defer;   /* .comm symbols accumulate at end of bss */

static void
pass1(void)
{
    struct line *l;
    uint32_t off[3] = { 0, 0, 0 };
    int sec = SEC_TEXT;

    bss_defer = 0;      /* reset so a re-run during relaxation does not double */
    for (l = prog_head; l; l = l->next) {
        char *p = skip_ws(l->text);
        cur_file = l->file;
        cur_fileidx = l->fileidx;
        cur_line = l->lineno;

        /* a leading "label:" */
        for (;;) {
            char name[128];
            char *q = lex_ident(p, name, sizeof name);
            char *r = q ? skip_ws(q) : NULL;
            if (q && *r == ':') {
                struct sym *s = sym_intern(name);
                s->sec = sec;
                s->off = off[sec];
                s->defined = 1;
                p = skip_ws(r + 1);
            } else {
                break;
            }
        }

        /* section switch directives */
        if (strncmp(p, ".text", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_TEXT;
            l->sec = sec;
            continue;
        }
        if (strncmp(p, ".data", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_DATA;
            l->sec = sec;
            continue;
        }
        if (strncmp(p, ".bss", 4) == 0 && !isalnum((unsigned char)p[4])) {
            sec = SEC_BSS;
            l->sec = sec;
            continue;
        }

        l->sec = sec;

        /* .set name, expr  /  name = expr handled here (needs symbol now) */
        if (strncmp(p, ".set", 4) == 0 || strncmp(p, ".equ", 4) == 0) {
            char name[128];
            char *q = lex_ident(skip_ws(p + 4), name, sizeof name);
            struct value v;
            struct sym *s;
            q = skip_ws(q);
            if (*q == ',')
                q++;
            eval_expr(q, &v);
            s = sym_intern(name);
            s->sec = v.sec;
            s->off = (uint32_t)v.off;
            s->defined = 1;
            continue;
        }
        if (strncmp(p, ".comm", 5) == 0) {
            char name[128];
            char *q = lex_ident(skip_ws(p + 5), name, sizeof name);
            struct value sz;
            struct sym *s;
            q = skip_ws(q);
            if (*q == ',')
                q++;
            eval_expr(q, &sz);
            s = sym_intern(name);
            s->sec = SEC_BSS;
            s->off = off[SEC_BSS] + sec_size[SEC_BSS];
            s->defined = 1;
            bss_defer += (int)((sz.off + 1) & ~1);
            continue;
        }

        {
            int n;
            l->start_off = off[l->sec];   /* item start, section-relative */
            cur_item = l;
            n = handle_item(p, l->sec, 1);
            if (n < 0) {
                /* .even: pad to word */
                if (off[l->sec] & 1)
                    off[l->sec]++;
            } else {
                off[l->sec] += (uint32_t)n;
            }
            l->addr = off[l->sec];  /* unused placeholder; see pass2 */
        }
    }

    sec_size[SEC_TEXT] = (off[SEC_TEXT] + 1) & ~1u;
    sec_size[SEC_DATA] = (off[SEC_DATA] + 1) & ~1u;
    sec_size[SEC_BSS]  = off[SEC_BSS] + (uint32_t)bss_defer;
}

static void
pass2(void)
{
    struct line *l;
    uint32_t off[3] = { 0, 0, 0 };
    int sec = SEC_TEXT;

    eval_pass = 2;
    for (l = prog_head; l; l = l->next) {
        char *p = skip_ws(l->text);
        char name[128];
        char *q;
        cur_file = l->file;
        cur_fileidx = l->fileidx;
        cur_line = l->lineno;

        /* strip labels again */
        for (;;) {
            q = lex_ident(p, name, sizeof name);
            if (q && *skip_ws(q) == ':')
                p = skip_ws(skip_ws(q) + 1);
            else
                break;
        }

        if (strncmp(p, ".text", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_TEXT;
            continue;
        }
        if (strncmp(p, ".data", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_DATA;
            continue;
        }
        if (strncmp(p, ".bss", 4) == 0 && !isalnum((unsigned char)p[4])) {
            sec = SEC_BSS;
            continue;
        }
        if (strncmp(p, ".set", 4) == 0 || strncmp(p, ".equ", 4) == 0 ||
            strncmp(p, ".comm", 5) == 0)
            continue;

        emit_sec = (uint32_t)sec;
        emit_off = off[sec];
        cur_item = l;
        {
            int n = handle_item(p, sec, 2);
            if (n < 0) {
                if (off[sec] & 1) {
                    emit_off = off[sec];
                    put_byte(0);
                    off[sec]++;
                }
            } else {
                off[sec] = emit_off;
            }
        }
    }
}

/* ---- branch relaxation ---------------------------------------------------
 *
 * A TMS9900 jump (format II) reaches only +-128 words.  A large function (the
 * soft-float / 64-bit helpers especially) can put a jump target out of that
 * range.  After the first layout, grow each out-of-range jump to a long form
 * (an absolute B, which has no limit) and re-lay-out, repeating until the set
 * of long jumps is stable.  Growing one jump can push another out of range, so
 * this iterates to a fixpoint. */
static void
relax(void)
{
    int changed = 1, guard = 0;

    while (changed && guard++ < 1000) {
        struct line *l;
        changed = 0;
        eval_pass = 2;      /* targets must resolve to their defined offsets */
        for (l = prog_head; l; l = l->next) {
            char *p, *q, name[128], mn[128];
            struct value tgt;
            int32_t disp;
            size_t i;

            if ((l->jkind != 1 && l->jkind != 2) || l->jlong)
                continue;
            cur_file = l->file;
            cur_fileidx = l->fileidx;
            cur_line = l->lineno;
            p = skip_ws(l->text);
            for (;;) {              /* strip any leading labels */
                q = lex_ident(p, name, sizeof name);
                if (q && *skip_ws(q) == ':')
                    p = skip_ws(skip_ws(q) + 1);
                else
                    break;
            }
            q = lex_ident(p, mn, sizeof mn);
            if (!q)
                continue;
            for (i = 0; mn[i]; i++)
                mn[i] = (char)tolower((unsigned char)mn[i]);
            eval_expr(skip_ws(q), &tgt);
            if (tgt.sec != l->sec) {        /* cross-section: must be long */
                l->jlong = 1;
                changed = 1;
                continue;
            }
            disp = ((int32_t)tgt.off - (int32_t)(l->start_off + 2)) / 2;
            if (disp < -128 || disp > 127) {
                l->jlong = 1;
                changed = 1;
            }
        }
        if (changed) {
            eval_pass = 1;
            pass1();            /* re-lay-out with the grown jumps */
        }
    }
}

/* ---- dead-function stripping (--gc-sections for the flat image) ----------
 *
 * The TMS9995's 64 KiB is tight and the soft-float library is large, so a
 * program that links the whole library but calls only a few helpers would not
 * fit. This pass drops unreferenced .text functions before layout, so a file
 * can carry the full library and only the reachable part costs image space.
 *
 * Granularity is one function. A .text fragment starts at a non-local label
 * (a global function or a file-static helper such as mul32x32) and runs to the
 * next such label; the function's own internal .L labels and instructions stay
 * with it. Data, bss, section switches and the .globl/.type/.size directives
 * are fragment 0, always kept and always scanned as live reference sources
 * (a function pointer stored in .data keeps its target this way).
 *
 * Reachability is a mark/sweep over references. The roots are everything in
 * the first input file (start.S: the reset vector and _start) plus fragment 0.
 * A reference is any identifier token that names a fragment's entry label;
 * because every reference the backend and runtime emit (bl @f, @f(rN), .word f)
 * carries the name as a plain token, scanning all tokens is a safe superset
 * and never drops a live function. */

struct fmap {
    char *name;
    int frag;
    struct fmap *next;
};

static struct fmap *frag_owner;   /* entry label name -> owning fragment */

static int
frag_of_name(const char *name)
{
    struct fmap *m;
    for (m = frag_owner; m; m = m->next)
        if (strcmp(m->name, name) == 0)
            return m->frag;
    return 0;
}

static void
frag_own(const char *name, int frag)
{
    struct fmap *m = calloc(1, sizeof *m);
    m->name = xstrdup(name);
    m->frag = frag;
    m->next = frag_owner;
    frag_owner = m;
}

/* A local label (internal to a function) is never a fragment boundary. */
static int
is_local_label(const char *name)
{
    return name[0] == '.' && name[1] == 'L';
}

static void
gc_sections(void)
{
    struct line *l;
    int sec = SEC_TEXT;
    int curfrag = 0;        /* fragment of the function currently open */
    int frag_has_body = 0;  /* has the current fragment emitted content yet? */
    int next_frag = 1;
    int lastfile = 0;
    int nfrag;
    char *live;
    int changed;

    /* Pass A: assign each line a section and a fragment, and record which
       entry label owns each function fragment. */
    for (l = prog_head; l; l = l->next) {
        char *p = skip_ws(l->text);
        char name[128];

        if (l->fileidx != lastfile) {   /* a new file cannot continue a function */
            curfrag = 0;
            frag_has_body = 0;
            lastfile = l->fileidx;
        }

        /* leading labels. A non-local .text label opens a new fragment, but
           only once the current fragment has a body: back-to-back labels with
           no code between them (a GNU alias emits two such labels) share one
           fragment so the aliased name reaches the shared body. */
        for (;;) {
            char *q = lex_ident(p, name, sizeof name);
            char *r = q ? skip_ws(q) : NULL;
            if (q && *r == ':') {
                if (sec == SEC_TEXT && !is_local_label(name)) {
                    if (curfrag == 0 || frag_has_body) {
                        curfrag = next_frag++;
                        frag_has_body = 0;
                    }
                    frag_own(name, curfrag);
                }
                p = skip_ws(r + 1);
            } else {
                break;
            }
        }

        /* section switches move the running section but stay fragment 0 */
        if (strncmp(p, ".text", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_TEXT; l->sec = sec; l->frag = 0; continue;
        }
        if (strncmp(p, ".data", 5) == 0 && !isalnum((unsigned char)p[5])) {
            sec = SEC_DATA; l->sec = sec; l->frag = 0; continue;
        }
        if (strncmp(p, ".bss", 4) == 0 && !isalnum((unsigned char)p[4])) {
            sec = SEC_BSS; l->sec = sec; l->frag = 0; continue;
        }

        l->sec = sec;

        /* directives that declare but do not emit stay in fragment 0 so a
           stripped function's leftover .globl is harmless (it names nothing) */
        if (strncmp(p, ".globl", 6) == 0 || strncmp(p, ".global", 7) == 0 ||
            strncmp(p, ".type", 5) == 0 || strncmp(p, ".size", 5) == 0 ||
            strncmp(p, ".section", 8) == 0 || strncmp(p, ".extern", 7) == 0 ||
            strncmp(p, ".set", 4) == 0 || strncmp(p, ".equ", 4) == 0 ||
            strncmp(p, ".comm", 5) == 0) {
            l->frag = 0;
            continue;
        }

        l->frag = (sec == SEC_TEXT) ? curfrag : 0;
        if (sec == SEC_TEXT && *p)
            frag_has_body = 1;   /* an instruction or data word, not a bare label */
    }

    nfrag = next_frag;
    live = calloc((size_t)nfrag, 1);
    live[0] = 1;

    /* Pass B: seed roots. The first input file is start.S; keep all of it. */
    for (l = prog_head; l; l = l->next)
        if (l->fileidx == 1 && l->frag > 0)
            live[l->frag] = 1;

    /* Pass C: mark to a fixpoint. A live line's identifier tokens reach the
       fragments they name. Fragment 0 lines (data, .set) are live sources. */
    do {
        changed = 0;
        for (l = prog_head; l; l = l->next) {
            char *p;
            char name[128];
            if (l->frag != 0 && !live[l->frag])
                continue;
            p = skip_ws(l->text);
            /* A declaration directive names a symbol but does not reference it;
               scanning it would mark every declared function live. Skip the
               whole line for pure declarations; for .set/.equ/.comm skip the
               declared name and scan the defining expression that follows. */
            if (strncmp(p, ".globl", 6) == 0 || strncmp(p, ".global", 7) == 0 ||
                strncmp(p, ".type", 5) == 0 || strncmp(p, ".size", 5) == 0 ||
                strncmp(p, ".extern", 7) == 0)
                continue;
            if (strncmp(p, ".set", 4) == 0 || strncmp(p, ".equ", 4) == 0) {
                char *q = lex_ident(skip_ws(p + 4), name, sizeof name);
                p = q ? q : p;   /* skip past the declared name */
            } else if (strncmp(p, ".comm", 5) == 0) {
                char *q = lex_ident(skip_ws(p + 5), name, sizeof name);
                p = q ? q : p;
            }
            while (*p) {
                if (isalpha((unsigned char)*p) || *p == '_' || *p == '.') {
                    char *q = lex_ident(p, name, sizeof name);
                    int g = frag_of_name(name);
                    if (g > 0 && !live[g]) {
                        live[g] = 1;
                        changed = 1;
                    }
                    p = q ? q : p + 1;
                } else {
                    p++;
                }
            }
        }
    } while (changed);

    if (getenv("SKJ_GC_DEBUG")) {
        int i, nlive = 0;
        for (i = 1; i < nfrag; i++)
            if (live[i]) nlive++;
        fprintf(stderr, "gc: %d fragments, %d live\n", nfrag - 1, nlive);
        {
            struct fmap *m;
            for (m = frag_owner; m; m = m->next)
                if (!live[m->frag])
                    fprintf(stderr, "gc:   strip %s\n", m->name);
        }
    }

    /* Pass D: sweep dead function lines out of the stream. */
    {
        struct line *prev = NULL, *nx;
        for (l = prog_head; l; l = nx) {
            nx = l->next;
            if (l->frag > 0 && !live[l->frag]) {
                if (prev)
                    prev->next = nx;
                else
                    prog_head = nx;
            } else {
                prev = l;
            }
        }
        prog_tail = prev;
    }

    free(live);
}

/* ---- file reading -------------------------------------------------------- */

static void
read_file(const char *path)
{
    static int next_fileidx;
    int idx = ++next_fileidx;
    FILE *f = fopen(path, "r");
    char buf[1024];
    if (!f) {
        fprintf(stderr, "skj-as-tms9995: cannot open %s\n", path);
        exit(1);
    }
    cur_file = xstrdup(path);
    cur_line = 0;
    while (fgets(buf, sizeof buf, f)) {
        char *p;
        cur_line++;
        /* strip comment and newline */
        for (p = buf; *p; p++) {
            if (*p == ';' || *p == '\n' || *p == '\r') {
                *p = 0;
                break;
            }
        }
        p = skip_ws(buf);
        if (*p == 0)
            continue;
        /* .set at parse order matters; keep every non-empty line */
        add_line(buf, SEC_TEXT);
        prog_tail->file = cur_file;
        prog_tail->fileidx = idx;
        prog_tail->lineno = cur_line;
    }
    fclose(f);
}

int
main(int argc, char **argv)
{
    const char *out = NULL;
    int i;
    FILE *of;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (argv[i][0] == '-' && argv[i][1] != 0) {
            fprintf(stderr, "skj-as-tms9995: unknown option %s\n", argv[i]);
            return 1;
        } else {
            read_file(argv[i]);
        }
    }
    if (!out) {
        fprintf(stderr, "usage: skj-as-tms9995 -o out.bin in.s ...\n");
        return 1;
    }
    if (!prog_head) {
        fprintf(stderr, "skj-as-tms9995: no input\n");
        return 1;
    }

    if (!getenv("SKJ_NO_GC"))
        gc_sections();       /* drop unreferenced .text functions first */
    eval_pass = 1;
    pass1();
    relax();                 /* grow out-of-range jumps to the long form */
    sec_base[SEC_TEXT] = 0;
    sec_base[SEC_DATA] = sec_size[SEC_TEXT];
    sec_base[SEC_BSS]  = sec_base[SEC_DATA] + sec_size[SEC_DATA];
    if (getenv("SKJ_GC_DEBUG"))
        fprintf(stderr, "sizes: text=%u data=%u bss=%u through-bss=%u\n",
                (unsigned)sec_size[SEC_TEXT], (unsigned)sec_size[SEC_DATA],
                (unsigned)sec_size[SEC_BSS],
                (unsigned)(sec_base[SEC_BSS] + sec_size[SEC_BSS]));
    if (sec_base[SEC_BSS] + sec_size[SEC_BSS] > USABLE_TOP) {
        fprintf(stderr,
                "skj-as-tms9995: image too large: %u bytes through bss, "
                "limit %u (the 0x%X on-chip region)\n",
                (unsigned)(sec_base[SEC_BSS] + sec_size[SEC_BSS]),
                (unsigned)USABLE_TOP, (unsigned)USABLE_TOP);
        return 1;
    }

    pass2();

    of = fopen(out, "wb");
    if (!of) {
        fprintf(stderr, "skj-as-tms9995: cannot write %s\n", out);
        return 1;
    }
    /* write text and data (bss is zero and need not be stored) */
    fwrite(image, 1, sec_base[SEC_DATA] + sec_size[SEC_DATA], of);
    fclose(of);
    return 0;
}
