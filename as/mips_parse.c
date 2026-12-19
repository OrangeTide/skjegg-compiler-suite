/* mips_parse.c : two-pass driver, operand and directive parsing for MIPS I
 *
 * The scanner and object bookkeeping are the shared skeleton (asm_lex.c,
 * asm_obj.c); this file supplies the MIPS operand grammar, directive set and
 * label handling, and drives the sizing and emit passes over mips_encode.
 * Sections carry the little-endian flag so the shared byte emitter produces
 * mipsel byte order.  Macro expansion and the .set reorder delay-slot engine
 * are later steps; here .set operands are accepted and ignored and every
 * mnemonic is a real (non-macro) instruction. */

#include "mips.h"
#include "dwarf.h"

#include <stdlib.h>
#include <string.h>

/****************************************************************
 * Numeric local labels (GAS 1: / 1f / 1b)
 *
 * A digit label may be redefined; a forward reference (1f) binds to the next
 * definition, a backward reference (1b) to the most recent one.  Each
 * definition is given a unique internal name .Lnum_<d>_<k>, so references
 * resolve through the ordinary symbol table (and the same local-label branch
 * resolution as a .L name).
 ****************************************************************/

/* If str is a numeric reference like "1f", "2b" or "42f", return its label
 * number and direction; else return 0. */
static int
numeric_ref(const char *str, int *num, char *dir)
{
    size_t n = strlen(str);
    if (n < 2)
        return 0;
    if (str[n - 1] != 'f' && str[n - 1] != 'b')
        return 0;
    for (size_t i = 0; i < n - 1; i++)
        if (str[i] < '0' || str[i] > '9')
            return 0;
    *num = atoi(str);                   /* the leading digits */
    *dir = str[n - 1];
    return 1;
}

/* The redefinition counter for a label number, created at 0 the first time a
 * number is seen (as a definition or a reference). */
static int *
numlabel_count(struct mips_asm *a, int num)
{
    for (int i = 0; i < a->n_numlabels; i++)
        if (a->numlabels[i].num == num)
            return &a->numlabels[i].count;

    if (a->n_numlabels >= a->numlabel_cap) {
        a->numlabel_cap = a->numlabel_cap ? a->numlabel_cap * 2 : 16;
        a->numlabels = realloc(a->numlabels,
            (size_t)a->numlabel_cap * sizeof(*a->numlabels));
        if (!a->numlabels)
            die("mips_parse: out of memory");
    }
    a->numlabels[a->n_numlabels].num = num;
    a->numlabels[a->n_numlabels].count = 0;
    return &a->numlabels[a->n_numlabels++].count;
}

/* Resolve "1f"/"1b" (or "42f"/"42b") to the internal name of the matching
 * definition. */
static const char *
numeric_ref_name(struct mips_asm *a, int num, char dir)
{
    char buf[32];
    int k = *numlabel_count(a, num);
    if (dir == 'b')
        k -= 1;                         /* most recent definition */
    /* dir == 'f' -> next definition (index k, not yet defined) */
    snprintf(buf, sizeof(buf), ".Lnum_%d_%d", num, k < 0 ? 0 : k);
    return arena_strdup(&a->arena, buf);
}

/****************************************************************
 * Operand parsing
 ****************************************************************/

static int
reloc_op_of(const char *name)
{
    if (strcmp(name, "hi") == 0) return MRELOC_OP_HI;
    if (strcmp(name, "lo") == 0) return MRELOC_OP_LO;
    return -1;
}

/* Parse an optional trailing "+ N" or "- N" addend. */
static long
parse_addend(struct lexer *l)
{
    long add = 0;
    if (l->tok.type == T_PLUS) {
        lex_next(l);
        if (l->tok.type == T_INT) { add = l->tok.ival; lex_next(l); }
    } else if (l->tok.type == T_MINUS) {
        lex_next(l);
        if (l->tok.type == T_INT) { add = -l->tok.ival; lex_next(l); }
    }
    return add;
}

/* Parse "(reg)" trailing a memory operand's offset; fills the base register.
 * Returns 1 if a base was parsed, 0 if there was no '(', -1 on error. */
static int
parse_mem_base(struct lexer *l, int *base)
{
    int reg;
    if (l->tok.type != T_LPAREN)
        return 0;
    lex_next(l);
    if (l->tok.type != T_IDENT)
        return -1;
    reg = mips_ireg(l->tok.str);
    if (reg < 0)
        return -1;
    lex_next(l);
    if (l->tok.type != T_RPAREN)
        return -1;
    lex_next(l);
    *base = reg;
    return 1;
}

/* Parse one operand.  Returns 1 on success, 0 on syntax error. */
static int
parse_operand(struct mips_asm *a, struct mips_operand *op)
{
    struct lexer *l = &a->lex;
    int reg, base;

    memset(op, 0, sizeof(*op));
    op->reloc_op = MRELOC_OP_NONE;

    /* relocation operator: %hi(sym [+/- add]) or %lo(sym)(reg) */
    if (l->tok.type == T_RELOC) {
        int rop = reloc_op_of(l->tok.str);
        if (rop < 0) return 0;
        lex_next(l);
        if (l->tok.type != T_LPAREN) return 0;
        lex_next(l);
        if (l->tok.type != T_IDENT && l->tok.type != T_DOT_IDENT) return 0;
        op->sym = arena_strdup(&a->arena, l->tok.str);
        lex_next(l);
        op->imm = parse_addend(l);
        if (l->tok.type != T_RPAREN) return 0;
        lex_next(l);
        op->reloc_op = rop;
        base = -1;
        {
            int r = parse_mem_base(l, &base);
            if (r < 0) return 0;
            if (r == 1) { op->kind = MO_MEM; op->reg = base; return 1; }
        }
        op->kind = MO_IMM;
        return 1;
    }

    /* (reg) : memory with zero offset */
    if (l->tok.type == T_LPAREN) {
        base = -1;
        if (parse_mem_base(l, &base) != 1) return 0;
        op->kind = MO_MEM;
        op->reg = base;
        op->imm = 0;
        return 1;
    }

    /* signed integer, possibly a memory offset  imm(reg) */
    if (l->tok.type == T_INT || l->tok.type == T_MINUS) {
        long val;
        if (l->tok.type == T_MINUS) {
            lex_next(l);
            if (l->tok.type != T_INT) return 0;
            val = -l->tok.ival;
        } else {
            val = l->tok.ival;
        }
        lex_next(l);
        base = -1;
        {
            int r = parse_mem_base(l, &base);
            if (r < 0) return 0;
            if (r == 1) {
                op->kind = MO_MEM;
                op->reg = base;
                op->imm = val;
                return 1;
            }
        }
        op->kind = MO_IMM;
        op->imm = val;
        return 1;
    }

    /* identifier: a numeric local-label reference, a register, or a symbol */
    if (l->tok.type == T_IDENT) {
        int num;
        char dir;
        if (numeric_ref(l->tok.str, &num, &dir)) {
            op->kind = MO_SYM;
            op->sym = numeric_ref_name(a, num, dir);
            lex_next(l);
            return 1;
        }
        reg = mips_ireg(l->tok.str);
        if (reg >= 0) {
            op->kind = MO_REG;
            op->reg = reg;
            op->sym = arena_strdup(&a->arena, l->tok.str);
            lex_next(l);
            return 1;
        }
        reg = mips_freg(l->tok.str);
        if (reg >= 0) {
            op->kind = MO_FREG;
            op->reg = reg;
            op->sym = arena_strdup(&a->arena, l->tok.str);
            lex_next(l);
            return 1;
        }
        op->kind = MO_SYM;
        op->sym = arena_strdup(&a->arena, l->tok.str);
        lex_next(l);
        return 1;
    }

    /* .L-style local label used as a branch/jump target */
    if (l->tok.type == T_DOT_IDENT) {
        op->kind = MO_SYM;
        op->sym = arena_strdup(&a->arena, l->tok.str);
        lex_next(l);
        return 1;
    }

    return 0;
}

/****************************************************************
 * Directives
 ****************************************************************/

static void
skip_to_eol(struct lexer *l)
{
    while (l->tok.type != T_NEWLINE && l->tok.type != T_EOF)
        lex_next(l);
}

/* Emit an integer-list directive (.byte/.short/.word), each element `width`
 * bytes; an identifier in a .word list becomes an R_MIPS_32 relocation. */
static void
emit_int_list(struct mips_asm *a, int width)
{
    struct section *s = &a->sections[a->cur_section];
    struct lexer *l = &a->lex;

    for (;;) {
        lex_next(l);
        if (l->tok.type == T_INT) {
            if (a->pass == 2) {
                if (width == 1) sec_emit8(s, (uint8_t)l->tok.ival);
                else if (width == 2) sec_emit16(s, (uint16_t)l->tok.ival);
                else sec_emit32(s, (uint32_t)l->tok.ival);
            } else {
                s->len += width;
            }
            lex_next(l);
        } else if (l->tok.type == T_MINUS) {
            lex_next(l);
            if (l->tok.type == T_INT) {
                long v = -l->tok.ival;
                if (a->pass == 2) {
                    if (width == 1) sec_emit8(s, (uint8_t)v);
                    else if (width == 2) sec_emit16(s, (uint16_t)v);
                    else sec_emit32(s, (uint32_t)v);
                } else {
                    s->len += width;
                }
                lex_next(l);
            }
        } else if ((l->tok.type == T_IDENT || l->tok.type == T_DOT_IDENT)
                   && width == 4) {
            /* resolve the symbol while tok.str is valid, then parse an optional
               "+ N" / "- N" addend (a symbol-relative `.word sym + 8`).  MIPS
               is REL, so the addend rides in the relocated field: emit it there
               (0 for no offset) and leave the reloc entry's addend at 0, which
               is correct both for a local symbol folded in and for an external
               symbol whose field the linker reads in place. */
            int idx = -1;
            if (a->pass == 2) {
                idx = sym_lookup(&a->st, l->tok.str);
                if (idx < 0) idx = sym_add(&a->st, l->tok.str);
            }
            lex_next(l);
            int32_t addend = 0;
            if (l->tok.type == T_PLUS || l->tok.type == T_MINUS) {
                int neg = l->tok.type == T_MINUS;
                lex_next(l);
                if (l->tok.type == T_INT) {
                    addend = neg ? -(int32_t)l->tok.ival : (int32_t)l->tok.ival;
                    lex_next(l);
                }
            }
            if (a->pass == 2) {
                sec_add_reloc_t(s, (uint32_t)s->len, idx, 0, R_MIPS_32);
                sec_emit32(s, (uint32_t)addend);
            } else {
                s->len += 4;
            }
        } else {
            break;
        }
        if (l->tok.type != T_COMMA) break;
    }
}

static void
emit_string(struct mips_asm *a, int nul)
{
    struct section *s = &a->sections[a->cur_section];
    struct lexer *l = &a->lex;

    lex_next(l);
    if (l->tok.type == T_STRING) {
        if (a->pass == 2) {
            int k;
            for (k = 0; k < l->tok.str_len; k++)
                sec_emit8(s, (uint8_t)l->tok.str[k]);
            if (nul) sec_emit8(s, 0);
        } else {
            s->len += l->tok.str_len + (nul ? 1 : 0);
        }
        lex_next(l);
    }
}

static void
do_align(struct mips_asm *a, int bytes)
{
    struct section *s = &a->sections[a->cur_section];
    if (bytes > s->align)
        s->align = bytes;
    if (a->pass == 2)
        sec_align(s, bytes);
    else
        while (s->len % bytes) s->len++;
}

/* Append one line-table row (emit pass only; see .loc below). */
static void
mips_add_locrow(struct mips_asm *a, uint32_t offset, int line)
{
    if (a->n_locrows >= a->locrow_cap) {
        a->locrow_cap = a->locrow_cap ? a->locrow_cap * 2 : 64;
        a->locrows = realloc(a->locrows,
                             (size_t)a->locrow_cap * sizeof *a->locrows);
        if (!a->locrows)
            die("mips_parse: out of memory");
    }
    a->locrows[a->n_locrows].offset = offset;
    a->locrows[a->n_locrows].line = line;
    a->n_locrows++;
}

static void
handle_directive(struct mips_asm *a, const char *dir)
{
    struct lexer *l = &a->lex;
    struct section *s = &a->sections[a->cur_section];

    if (strcmp(dir, ".text") == 0)   { a->cur_section = MSEC_TEXT; return; }
    if (strcmp(dir, ".data") == 0)   { a->cur_section = MSEC_DATA; return; }
    if (strcmp(dir, ".rodata") == 0) { a->cur_section = MSEC_RODATA; return; }
    if (strcmp(dir, ".bss") == 0 || strcmp(dir, ".sbss") == 0) {
        a->cur_section = MSEC_BSS; return;
    }

    if (strcmp(dir, ".section") == 0) {
        lex_next(l);
        if (l->tok.type == T_DOT_IDENT || l->tok.type == T_IDENT) {
            char name[128];
            int kind;
            /* A base-section prefix name (`.text.<fn>` etc.) takes the matching
               kind so --gc-sections can drop it and the linker script globs it
               back.  Any other name is its own output section too; its kind
               comes from the flag string below, defaulting to writable data.
               This is what __attribute__((section("name"))) emits. */
            const char *n = l->tok.str;
            if (strncmp(n, ".text", 5) == 0)        kind = SECK_TEXT;
            else if (strncmp(n, ".rodata", 7) == 0) kind = SECK_RODATA;
            else if (strncmp(n, ".bss", 4) == 0)    kind = SECK_BSS;
            else                                    kind = SECK_DATA;
            strncpy(name, n, sizeof name - 1);
            name[sizeof name - 1] = '\0';
            int alloc = 1;      /* no flag string => a content section (alloc) */
            lex_next(l);
            if (l->tok.type == T_COMMA) {
                lex_next(l);
                if (l->tok.type == T_STRING) {
                    const char *fl = l->tok.str;
                    alloc = strchr(fl, 'a') != NULL;
                    if (strchr(fl, 'x'))      kind = SECK_TEXT;
                    else if (strchr(fl, 'w')) kind = SECK_DATA;
                    else                      kind = SECK_RODATA;
                    lex_next(l);
                    if (l->tok.type == T_COMMA) {
                        lex_next(l);
                        if (l->tok.type == T_AT)
                            lex_next(l);
                        if ((l->tok.type == T_IDENT ||
                             l->tok.type == T_DOT_IDENT) &&
                            strcmp(l->tok.str, "nobits") == 0)
                            kind = SECK_BSS;
                    }
                }
            }
            /* A non-allocated section (flags "") carries no content: leave the
               current section unchanged. */
            if (alloc)
                a->cur_section = mips_section_named(a, name, kind);
        }
        skip_to_eol(l);
        return;
    }

    if (strcmp(dir, ".globl") == 0 || strcmp(dir, ".global") == 0 ||
        strcmp(dir, ".weak") == 0) {
        int is_weak = (dir[1] == 'w');
        lex_next(l);
        if (l->tok.type == T_IDENT || l->tok.type == T_DOT_IDENT) {
            int idx = sym_lookup(&a->st, l->tok.str);
            if (idx < 0) idx = sym_add(&a->st, l->tok.str);
            if (is_weak) sym_set_weak(&a->st, idx);
            else sym_set_global(&a->st, idx);
            lex_next(l);
        }
        return;
    }

    /* .align N aligns to 2^N (GAS MIPS). */
    if (strcmp(dir, ".align") == 0 || strcmp(dir, ".p2align") == 0) {
        lex_next(l);
        if (l->tok.type == T_INT) {
            int n = (int)l->tok.ival;
            int bytes = 1 << (n < 0 ? 0 : n > 12 ? 12 : n);
            lex_next(l);
            do_align(a, bytes);
        }
        skip_to_eol(l);
        return;
    }

    if (strcmp(dir, ".word") == 0 || strcmp(dir, ".long") == 0) {
        emit_int_list(a, 4); return;
    }
    if (strcmp(dir, ".short") == 0 || strcmp(dir, ".half") == 0
        || strcmp(dir, ".2byte") == 0) {
        emit_int_list(a, 2); return;
    }
    if (strcmp(dir, ".byte") == 0) { emit_int_list(a, 1); return; }

    if (strcmp(dir, ".ascii") == 0)  { emit_string(a, 0); return; }
    if (strcmp(dir, ".asciiz") == 0 || strcmp(dir, ".asciz") == 0
        || strcmp(dir, ".string") == 0) {
        emit_string(a, 1); return;
    }

    if (strcmp(dir, ".space") == 0 || strcmp(dir, ".zero") == 0
        || strcmp(dir, ".skip") == 0) {
        lex_next(l);
        if (l->tok.type == T_INT) {
            if (a->pass == 2) sec_space(s, (int)l->tok.ival);
            else s->len += (int)l->tok.ival;
            lex_next(l);
        }
        skip_to_eol(l);
        return;
    }

    /* .type sym,@function : mark the symbol STT_FUNC, so the ELF writer and a
       debugger map an address to the function. */
    if (strcmp(dir, ".type") == 0) {
        lex_next(l);
        if (l->tok.type == T_IDENT || l->tok.type == T_DOT_IDENT) {
            int idx = sym_lookup(&a->st, l->tok.str);
            if (idx < 0) idx = sym_add(&a->st, l->tok.str);
            for (lex_next(l); l->tok.type != T_NEWLINE
                              && l->tok.type != T_EOF; lex_next(l)) {
                if ((l->tok.type == T_IDENT || l->tok.type == T_DOT_IDENT)
                    && strcmp(l->tok.str, "function") == 0)
                    sym_set_func(&a->st, idx);
            }
        } else {
            skip_to_eol(l);
        }
        return;
    }

    /* .size sym,expr : the symbol's byte extent (st_size).  expr is a sum of
       label and integer terms (the backend emits `.Lfunc_endN - func`); symbol
       values are final by the emit pass, so evaluating the terms then leaves
       the authoritative size. */
    if (strcmp(dir, ".size") == 0) {
        int target = -1;
        lex_next(l);
        if (l->tok.type == T_IDENT || l->tok.type == T_DOT_IDENT) {
            target = sym_lookup(&a->st, l->tok.str);
            if (target < 0) target = sym_add(&a->st, l->tok.str);
            lex_next(l);
        }
        if (target >= 0 && l->tok.type == T_COMMA) {
            int32_t acc = 0;
            int neg = 0;
            for (lex_next(l); l->tok.type != T_NEWLINE
                              && l->tok.type != T_EOF; lex_next(l)) {
                int32_t v;
                if (l->tok.type == T_MINUS) { neg = 1; continue; }
                if (l->tok.type == T_PLUS)  { neg = 0; continue; }
                if (l->tok.type == T_INT) {
                    v = (int32_t)l->tok.ival;
                } else if (l->tok.type == T_IDENT
                           || l->tok.type == T_DOT_IDENT) {
                    int si = sym_lookup(&a->st, l->tok.str);
                    v = si >= 0 ? (int32_t)a->st.syms[si].value : 0;
                } else {
                    break;
                }
                acc += neg ? -v : v;
                neg = 0;
            }
            if (acc < 0) acc = 0;
            sym_set_size(&a->st, target, (uint32_t)acc);
        }
        skip_to_eol(l);
        return;
    }

    /* .file ["]name["] or .file N "name" : the DWARF source name, last wins. */
    if (strcmp(dir, ".file") == 0) {
        lex_next(l);
        if (l->tok.type == T_INT)           /* the file number, if present */
            lex_next(l);
        if (l->tok.type == T_STRING)
            a->debug_file = arena_strndup(&a->arena, l->tok.str,
                                          (size_t)l->tok.str_len);
        skip_to_eol(l);
        return;
    }

    /* .loc N line [column] : one line-table row.  The address is the current
       .text offset, known only in the emit pass, so rows are collected then. */
    if (strcmp(dir, ".loc") == 0) {
        int line = 0, seen_line = 0;
        lex_next(l);
        if (l->tok.type == T_INT) {         /* file number */
            lex_next(l);
            if (l->tok.type == T_INT) {
                line = (int)l->tok.ival;
                seen_line = 1;
            }
        }
        if (a->pass == 2 && seen_line && a->cur_section == MSEC_TEXT)
            mips_add_locrow(a, (uint32_t)a->sections[MSEC_TEXT].len, line);
        skip_to_eol(l);
        return;
    }

    /* Accepted and ignored: assembler-mode and metadata directives.  The .set
     * reorder engine is a later step, so .set operands are consumed here. */
    if (strcmp(dir, ".set") == 0 || strcmp(dir, ".ent") == 0
        || strcmp(dir, ".end") == 0 || strcmp(dir, ".frame") == 0
        || strcmp(dir, ".mask") == 0 || strcmp(dir, ".fmask") == 0
        || strcmp(dir, ".option") == 0
        || strcmp(dir, ".ident") == 0 || strcmp(dir, ".local") == 0
        || strcmp(dir, ".gpword") == 0 || strcmp(dir, ".cprestore") == 0
        || strncmp(dir, ".cfi_", 5) == 0) {
        skip_to_eol(l);
        return;
    }

    warn("line %d: unknown directive '%s'", l->tok.line, dir);
    skip_to_eol(l);
}

/****************************************************************
 * Instruction lines
 ****************************************************************/

#define MAX_OPS 4

static void
parse_instruction(struct mips_asm *a, const char *mnemonic)
{
    struct lexer *l = &a->lex;
    struct mips_operand ops[MAX_OPS];
    int nops = 0;
    int result;

    memset(ops, 0, sizeof(ops));

    if (l->tok.type != T_NEWLINE && l->tok.type != T_EOF) {
        for (;;) {
            if (nops >= MAX_OPS)
                die("line %d: too many operands for '%s'",
                    l->tok.line, mnemonic);
            if (!parse_operand(a, &ops[nops]))
                die("line %d: bad operand for '%s'", l->tok.line, mnemonic);
            nops++;
            if (l->tok.type != T_COMMA) break;
            lex_next(l);
        }
    }

    result = mips_encode(a, mnemonic, ops, nops, a->pass == 2);
    if (result < 0)
        die("line %d: cannot encode '%s'", l->tok.line, mnemonic);
    if (a->pass == 1)
        a->sections[a->cur_section].len += result;
    skip_to_eol(l);
}

/****************************************************************
 * Pass driver
 ****************************************************************/

static void
define_label(struct mips_asm *a, const char *name)
{
    if (a->pass == 1) {
        int idx = sym_lookup(&a->st, name);
        if (idx < 0) idx = sym_add(&a->st, name);
        sym_define(&a->st, idx, a->cur_section,
                   (uint32_t)a->sections[a->cur_section].len);
    }
}

static void
run_pass(struct mips_asm *a)
{
    struct lexer *l = &a->lex;
    int k;

    a->cur_section = MSEC_TEXT;
    for (k = 0; k < a->n_numlabels; k++)
        a->numlabels[k].count = 0;      /* same numbers each pass, recount */
    lex_next(l);

    while (l->tok.type != T_EOF) {
        if (l->tok.type == T_NEWLINE) {
            lex_next(l);
            continue;
        }

        /* numeric local label: N:  (the rest of the line still parses) */
        if (l->tok.type == T_INT) {
            int num = (int)l->tok.ival;
            struct lexer saved = *l;
            lex_next(l);
            if (l->tok.type == T_COLON && num >= 0) {
                char buf[32];
                int *cnt = numlabel_count(a, num);
                lex_next(l);
                if (a->pass == 1) {
                    int idx;
                    snprintf(buf, sizeof(buf), ".Lnum_%d_%d", num, *cnt);
                    idx = sym_lookup(&a->st, buf);
                    if (idx < 0) idx = sym_add(&a->st, buf);
                    sym_define(&a->st, idx, a->cur_section,
                               (uint32_t)a->sections[a->cur_section].len);
                }
                (*cnt)++;
                continue;
            }
            lex_restore(l, &saved);
            skip_to_eol(l);
            if (l->tok.type == T_NEWLINE) lex_next(l);
            continue;
        }

        /* dotted token: a directive, or a dotted label (.L1:).  Peek one token
         * for a ':' to tell them apart, restoring the lexer to the name if it
         * is a directive. */
        if (l->tok.type == T_DOT_IDENT) {
            const char *name = l->tok.str;
            struct lexer saved = *l;
            lex_next(l);
            if (l->tok.type == T_COLON) {
                lex_next(l);
                define_label(a, name);
                continue;
            }
            lex_restore(l, &saved);
            handle_directive(a, name);
            skip_to_eol(l);
            if (l->tok.type == T_NEWLINE) lex_next(l);
            continue;
        }

        if (l->tok.type == T_IDENT) {
            const char *name = l->tok.str;
            lex_next(l);
            if (l->tok.type == T_COLON) {
                lex_next(l);
                define_label(a, name);
                continue;
            }
            parse_instruction(a, name);
            if (l->tok.type == T_NEWLINE) lex_next(l);
            continue;
        }

        skip_to_eol(l);
        if (l->tok.type == T_NEWLINE) lex_next(l);
    }
}

static void
reset_lexer(struct mips_asm *a)
{
    a->lex.pos = a->lex.src;
    a->lex.line = 1;
    a->lex.tok.type = T_NEWLINE;
}

/****************************************************************
 * Setup and teardown
 ****************************************************************/

void
mips_init(struct mips_asm *a, const char *src)
{
    int k;

    memset(a, 0, sizeof(*a));
    arena_init(&a->arena);
    a->lex.arena = &a->arena;
    a->st.arena = &a->arena;
    a->cur_section = MSEC_TEXT;
    /* Allocate the fixed base sections (indices 0..MSEC_COUNT-1); extra named
       sections append past MSEC_COUNT. */
    a->sections_cap = MSEC_COUNT + 8;
    a->sections = xmalloc(a->sections_cap * sizeof(struct section));
    memset(a->sections, 0, a->sections_cap * sizeof(struct section));
    a->nsections = MSEC_COUNT;
    for (k = 0; k < MSEC_COUNT; k++)
        a->sections[k].little_endian = 1;
    /* fill the delay slots in the .set reorder regions before lexing */
    src = mips_schedule(&a->arena, src);
    a->sched_src = src;
    lex_init(&a->lex, src, '#', 1);
    a->lex.dollar_reg = 1;
}

int
mips_section_named(struct mips_asm *a, const char *name, int kind)
{
    int i;

    /* A bare base-section name maps to its fixed index; the ELF writer names
       those itself, so they carry no per-section name. */
    if (strcmp(name, ".text") == 0)   return MSEC_TEXT;
    if (strcmp(name, ".data") == 0)   return MSEC_DATA;
    if (strcmp(name, ".rodata") == 0) return MSEC_RODATA;
    if (strcmp(name, ".bss") == 0)    return MSEC_BSS;

    for (i = MSEC_COUNT; i < a->nsections; i++)
        if (a->sections[i].name && strcmp(a->sections[i].name, name) == 0)
            return i;

    if (a->nsections == a->sections_cap) {
        a->sections_cap *= 2;
        a->sections = realloc(a->sections,
                              a->sections_cap * sizeof(struct section));
        if (!a->sections)
            die("out of memory");
    }
    i = a->nsections++;
    memset(&a->sections[i], 0, sizeof(struct section));
    a->sections[i].name = arena_strdup(&a->arena, name);
    a->sections[i].kind = kind;
    a->sections[i].little_endian = 1;
    return i;
}

void
mips_free(struct mips_asm *a)
{
    int k;

    for (k = 0; k < a->nsections; k++) {
        free(a->sections[k].data);
        free(a->sections[k].relocs);
    }
    free(a->sections);
    free(a->st.syms);
    free(a->lex.str_buf);
    free(a->locrows);
    free(a->numlabels);
    arena_free(&a->arena);
}

/* Build the DWARF debug sections from the .loc rows collected in the emit
   pass.  The three sections are non-alloc, so they do not perturb the
   text/data layout.  MIPS is REL, so each absolute address field carries its
   addend in place (dw_*_build writes the value) and the R_MIPS_32 relocation
   against the synthesized .text base symbol only adds the final base. */
void
mips_emit_debug(struct mips_asm *a)
{
    struct arena *ar = &a->arena;
    struct section *sl = &a->sections[MSEC_DEBUG_LINE];
    struct section *si = &a->sections[MSEC_DEBUG_INFO];
    struct section *sa = &a->sections[MSEC_DEBUG_ABBREV];
    const char *name = a->debug_file ? a->debug_file : "?";
    struct dw_line_row *rows;
    uint8_t *bytes;
    size_t len, set_addr_off, low_off, high_off, b;
    uint32_t text_end;
    int sym, i;

    if (a->n_locrows == 0)
        return;                 /* no .loc seen (no -g): emit nothing */

    /* The text-base symbol the absolute address fields relocate against. */
    sym = sym_lookup(&a->st, ".Ldebug_text0");
    if (sym < 0)
        sym = sym_add(&a->st, ".Ldebug_text0");
    sym_define(&a->st, sym, MSEC_TEXT, 0);

    rows = arena_zalloc(ar, (size_t)a->n_locrows * sizeof *rows);
    for (i = 0; i < a->n_locrows; i++) {
        rows[i].addr = a->locrows[i].offset;
        rows[i].line = a->locrows[i].line;
    }
    text_end = (uint32_t)a->sections[MSEC_TEXT].len;

    /* .debug_line: the line program, set_address fixed to .text + first row. */
    len = dw_line_build(ar, &name, 1, rows, a->n_locrows, text_end, &bytes,
                        &set_addr_off, 0, 4);
    for (b = 0; b < len; b++)
        sec_emit8(sl, bytes[b]);
    sec_add_reloc_t(sl, (uint32_t)set_addr_off, sym, 0, R_MIPS_32);

    /* .debug_abbrev: fixed, no relocations. */
    len = dw_abbrev_build(ar, &bytes);
    for (b = 0; b < len; b++)
        sec_emit8(sa, bytes[b]);

    /* .debug_info: a CU spanning all of .text, stmt_list at line program 0. */
    len = dw_info_build(ar, "skjegg", name, ".", 0, text_end, 0, &bytes,
                        &low_off, &high_off, 0, 4);
    for (b = 0; b < len; b++)
        sec_emit8(si, bytes[b]);
    sec_add_reloc_t(si, (uint32_t)low_off, sym, 0, R_MIPS_32);
    sec_add_reloc_t(si, (uint32_t)high_off, sym, 0, R_MIPS_32);
}

/****************************************************************
 * Two-pass assemble: sizing (label addresses), then emit (real bytes).
 ****************************************************************/

void
mips_assemble(struct mips_asm *a)
{
    int k;

    /* pass 1: sizing, to place labels */
    for (k = 0; k < a->nsections; k++)
        a->sections[k].len = 0;
    a->pass = 1;
    reset_lexer(a);
    run_pass(a);

    /* pass 2: emit real bytes and relocations */
    for (k = 0; k < a->nsections; k++)
        a->sections[k].len = 0;
    a->pass = 2;
    reset_lexer(a);
    run_pass(a);
}
