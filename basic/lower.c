/* lower.c : lower the BASIC AST to the shared IR (doc/languages/basic.md).

   One `main` function holds the module-scope statements. Values carry a type
   (struct val): Phase 2 produces INT, a 64-bit signed integer per the spec, so
   INT scalars are 8-byte slots and arithmetic uses the IR's 64-bit opcodes
   (IR_LIC64, IR_ADD64, ... IR_DIVS64/IR_MODS64 via the runtime __divdi3 family on
   ColdFire). FLOAT, BYTE, and the aggregate types land in later phases; the
   struct-val model is the seam they slot into. */

#include <stdlib.h>
#include <string.h>

#include "basic.h"
#include "target.h"
#include "util.h"

/* Value types a lowered expression can have. A STRING is a handle: a pointer to
   a runtime object laid out as [int length][bytes]. The handle is pointer-width,
   4 bytes on an ILP32 target and 8 on an LP64 target, so a STRING temp is neither
   i64 nor float; it is a pointer, carried with the width-polymorphic pointer
   opcodes and marked with mark_ptr. */
/* TY_HANDLE is the value of an opaque exported TYPE: a pointer-width token to a
   heap record. A variable of an opaque type is a record variable whose slot holds
   this handle; reading it whole yields TY_HANDLE, while a field access (valid
   only inside the defining module, where the record's fields are known) reaches
   through it. Like a STRING, a handle is a pointer and follows the target width. */
/* TY_PROC is a procedure value: a pointer-width code pointer to a PROC. Like a
   STRING or HANDLE it is a pointer and follows the target width. A val of this
   type carries the signature's ptype_tbl index in `rec`, so a procedure value is
   checked structurally (same parameter types) on assignment, argument passing,
   and an indirect call. */
enum { TY_INT, TY_FLOAT, TY_BYTE, TY_STRING, TY_RECORD, TY_HANDLE, TY_VECTOR,
       TY_PROC, TY_MAP, TY_REF };
/* TY_REF is a typed pointer to a scalar (REF INT / FLOAT / BYTE). In a struct
   val or a func_ent param slot, the pointee's scalar TY_* rides in the rec
   field. A pointer to a record keeps using TY_HANDLE (rec = the record index),
   the representation records have used since REF <record> landed. */

/* Pointer width follows the target (ir/target.h): LP64 on x86-64/arm64, ILP32 on
   ColdFire/rv32/MIPS. A pointer value (STRING or HANDLE handle, a record/array
   address) uses the IR's *64 address opcodes under LP64 and the plain ones under
   ILP32, exactly as pascal/lower.c does for the same stack-ABI backends. INT
   (i64) and FLOAT (f64) are already full width on every target and are untouched. */
#define BAS_LP64      SKJ_LP64
#define BAS_PTR_BYTES SKJ_PTR_BYTES

/* A lowered expression: its IR temp and the BASIC type it holds. For a handle
   (ty == TY_HANDLE), rec is the opaque TYPE's rec_tbl index, so a handle's
   opaque type is checked nominally; rec is unused (and left 0) for every other
   type, since nothing reads it unless ty == TY_HANDLE. */
struct val { int temp; int ty; int rec; };

static struct arena      *lower_arena;
static struct ir_program *cur_prog;
static struct ir_func    *cur_fn;

/* Local-slot table for this compile (one function in Phase 1/2). */
static int  *slot_sizes;
static int   nslots;
static int   slot_cap;

/* Per-temp flag: the temp holds a 64-bit value, so it is passed as IR_ARG64 and
   stored/loaded with the 64-bit opcodes. Indexed by temp id, reset per compile. */
static unsigned char *temp_i64;
static int            temp_i64_cap;

/* A record type: ordered scalar fields with byte offsets, and the total size. */
struct rfield {
    const char *name;
    int         ty;             /* scalar field type (TY_HANDLE for a REF field) */
    int         offset;
    int         is_ref;         /* 1: a REF <record> pointer field (pointer-width) */
    int         rec;            /* the REF field's target record index, else -1 */
};
struct rec_type {
    const char   *name;
    int           nfields;
    struct rfield fields[32];
    int           size;
    int           align;        /* worst-case member alignment: a record with a
                                   FLOAT/INT (or an LP64 STRING/HANDLE) field is
                                   8-aligned, an all-BYTE record is 1-aligned. The
                                   size is padded to this, so the record is a whole
                                   number of its widest member and a small all-byte
                                   record is not over-padded. The LP64 arena hands
                                   back 8-aligned storage; the ILP32 moo arena is
                                   4-granular (its return.. push-back packs 4-byte
                                   slots), so an ILP32 heap record stays 4-aligned. */
    int           opaque;       /* an exported (or imported) opaque TYPE: its
                                   values are handles. A local one has fields and
                                   a known size (so a constructor can heap-allocate
                                   it); an imported one has neither. */
    int           nembed;       /* embedded types (EMBED T), for upcast and method
                                   promotion; their fields are also flattened into
                                   fields[] with promoted names and adjusted
                                   offsets */
    struct { int rec; int offset; } embeds[8];
};
static struct rec_type *rec_tbl;
static int              nrec, rec_cap;

/* Variable name -> slot + type map. An array variable adds element type and
   per-dimension bounds; a record variable names a record type and, when it is a
   REF parameter, holds a pointer to the caller's record rather than the bytes. */
#define MAX_DIMS 4
struct var {
    const char *name;
    int         slot;
    int         ty;             /* scalar type; for an array, the element type */
    int         is_array;
    int         ndims;
    int         dims[MAX_DIMS];
    int         elem_size;      /* bytes per element (array or vector) */
    int         is_vector;      /* slot holds a growable-vector handle; ty is the
                                   element type and elem_size its byte width */
    int         elem_rec;       /* element record index when a vector's element
                                   type is TY_RECORD, else -1 */
    int         elem_is_ref;    /* a vector element is a REF <scalar> pointer: the
                                   element slot holds a pointer to a scalar of type
                                   ty, with value semantics (reseat / write-through
                                   / identity), like a REF <scalar> variable */
    int         is_map;         /* slot holds a map handle */
    int         map_keykind;    /* map key: 0 = INT, 1 = STRING */
    int         map_valty;      /* map value's TY_* (TY_HANDLE: a record pointer) */
    int         map_valsz;      /* map value's byte width */
    int         map_valrec;     /* map value's target record when map_valty is
                                   TY_HANDLE, else -1 */
    int         map_val_is_ref; /* a map value is a REF <scalar> pointer: the value
                                   slot holds a pointer to a scalar of type
                                   map_valty, like a REF <scalar> variable */
    int         is_record;
    int         rec;            /* record type index (record only) */
    int         is_ref;         /* slot holds a pointer (REF record parameter, or a
                                   REF <record> heap-pointer variable) */
    int         is_ptr;         /* a REF <record> heap pointer with value semantics:
                                   it reads whole as its pointer, is assignable, and
                                   compares to 0 (null) and to another pointer by
                                   identity. A by-reference record parameter has
                                   is_ref set but is_ptr clear. */
    int         is_global;      /* storage is a module-scope global at gsym, not a
                                   frame slot; every access uses gsym's address */
    char       *gsym;           /* the global's assembler symbol (is_global only) */
    int         managed;        /* a local VECTOR/MAP the escape pass reclaims: its
                                   slot is zeroed at entry, each DIM of it frees the
                                   prior handle before building a new one, and every
                                   routine exit frees it (see the C1 pass below) */
    int         pending;        /* a managed local declared up front by the pre-pass
                                   but not yet reached by its DIM: invisible to name
                                   lookup so a use before the DIM is still rejected.
                                   The DIM clears it. */
};
static struct var *vars;
static int         nvars, var_cap;

/* Module-scope variables are globals: they live in their own zeroed storage and
   are visible inside every PROC and FN, not only the main program. They are kept
   in a separate table that outlives the per-function `vars` scratch. A reference
   to a global from any function imports a local alias (tagged is_global) so the
   vars[] access paths keep working unchanged. */
static struct var *gvars;
static int         ngvars, gvar_cap;
static int         cur_scope_global;    /* 1 while lowering module-scope statements */

/* Routine signatures, for resolving calls (collected before any body is
   lowered, so a call may precede its definition). */
#define MAX_PARAMS 16
struct func_ent {
    const char *name;
    const char *link;               /* object symbol to call; = name for a local
                                       routine, the .bmi link symbol for an import */
    int         is_fn;              /* 1 = FN (returns a value), 0 = PROC */
    int         ret_ty;             /* TY_* of the return, for an FN */
    int         ret_rec;            /* opaque type index when ret_ty == TY_HANDLE,
                                       else -1 */
    int         nparams;
    int         param_ty[MAX_PARAMS];   /* TY_*, TY_RECORD for a record param */
    int         param_rec[MAX_PARAMS];  /* record/opaque type index (record or
                                           handle param), else -1 */
    int         param_ref[MAX_PARAMS];  /* REF flag (record param) */
    int         param_mapkey[MAX_PARAMS]; /* map key kind when param_ty is TY_MAP */
    int         param_mapval[MAX_PARAMS]; /* map value TY_* when param_ty is TY_MAP */
    int         param_i32[MAX_PARAMS];  /* a foreign (EXTERNAL/imported) routine's
                                           INT parameter that crosses at the C
                                           `int` width: narrow the arg to 32 bits */
    int         ret_i32;                /* likewise for the FN result: widen the
                                           32-bit return to INT */
    int         recv_rec;               /* method receiver's rec index, or -1 for
                                           an ordinary (non-method) routine */
};
static struct func_ent *func_tbl;
static int              nfunc, func_cap;

/* Procedure-type signatures. Each entry is the parameter type list of a
   PROC(...) type; the return is always void. A procedure value (TY_PROC) carries
   its entry's index, so two procedure types are the same type when they intern
   to the same index. Interned once per compile and never freed (arena-lived
   names are not held here, only TY_* codes). */
#define MAX_PTYPE_PARAMS MAX_PARAMS
struct proc_type {
    int nparams;
    int param_ty[MAX_PTYPE_PARAMS];     /* TY_INT/TY_FLOAT/TY_BYTE/TY_STRING */
    int ret_ty;                         /* -1 = a void PROC value; else the FN
                                           pointer's return TY_* */
};
static struct proc_type *ptype_tbl;
static int               nptype, ptype_cap;

static int decl_to_ty(int decl);

/* Intern a procedure-type signature, returning its ptype_tbl index. A signature
   already present returns its existing index, so structural equality is index
   equality. */
static int
ptype_intern(int nparams, const int *param_ty, int ret_ty)
{
    for (int i = 0; i < nptype; i++) {
        if (ptype_tbl[i].nparams != nparams || ptype_tbl[i].ret_ty != ret_ty)
            continue;
        int same = 1;
        for (int k = 0; k < nparams; k++)
            if (ptype_tbl[i].param_ty[k] != param_ty[k]) {
                same = 0;
                break;
            }
        if (same)
            return i;
    }
    if (nptype == ptype_cap) {
        ptype_cap = ptype_cap ? ptype_cap * 2 : 8;
        ptype_tbl = realloc(ptype_tbl, ptype_cap * sizeof(*ptype_tbl));
        if (!ptype_tbl)
            die("oom");
    }
    ptype_tbl[nptype].nparams = nparams;
    ptype_tbl[nptype].ret_ty = ret_ty;
    for (int k = 0; k < nparams; k++)
        ptype_tbl[nptype].param_ty[k] = param_ty[k];
    return nptype++;
}

/* Intern the procedure type an N_PROCTYPE node spells (its N_PARAM list carries
   scalar TY_DECL_* codes). */
static int
ptype_from_node(struct node *pt, int line)
{
    int tys[MAX_PTYPE_PARAMS], np = 0;

    if (!pt)
        die("line %d: a PROC(...) type has no signature", line);
    for (struct node *pm = pt->a; pm; pm = pm->next) {
        if (np >= MAX_PTYPE_PARAMS)
            die("line %d: a PROC(...) type has too many parameters", line);
        tys[np++] = decl_to_ty(pm->op);
    }
    /* pt->op < 0 for a void PROC(...) value; otherwise an FN(...) AS ret
       function pointer, pt->op being the return TY_DECL_*. */
    return ptype_intern(np, tys, pt->op < 0 ? -1 : decl_to_ty(pt->op));
}

static int rec_lookup(const char *name);
static int rec_register_opaque(const char *name);
static int fn_ret_ty(struct node *def);

/* The return type of the function being lowered: TY_* for an FN, -1 for a PROC
   or the module's main. cur_ret_rec is its record index when cur_ret_ty is
   TY_HANDLE (an opaque type) or TY_RECORD (a by-value record), else -1.
   cur_sret_slot is the hidden destination-pointer slot of a by-value record FN
   (the sret parameter), else -1. */
static int   cur_ret_ty;
static int   cur_ret_rec;
static int   cur_sret_slot;

static int   strctr;

static int
decl_to_ty(int decl)
{
    return decl == TY_DECL_FLOAT  ? TY_FLOAT
         : decl == TY_DECL_BYTE   ? TY_BYTE
         : decl == TY_DECL_STRING ? TY_STRING
         : TY_INT;
}

static struct func_ent *
func_lookup(const char *name)
{
    for (int i = 0; i < nfunc; i++)
        if (func_tbl[i].recv_rec < 0 && strcmp(func_tbl[i].name, name) == 0)
            return &func_tbl[i];        /* ordinary routines only; methods differ */
    return NULL;
}

/* Register a PROC/FN signature from its definition or forward declaration. A
   duplicate name (a DECLARE then its definition) keeps the first entry. */
static void
func_register(struct node *n)
{
    struct func_ent *f;
    int np = 0;
    int recv_rec = -1;

    if (n->recv) {
        recv_rec = rec_lookup(n->recv);
        if (recv_rec < 0)
            die("line %d: method receiver names unknown record type '%s'",
                n->line, n->recv);
        /* dedup a method by (receiver type, method name); a mangled symbol keeps
           same-named methods on different types distinct in the object file */
        for (int i = 0; i < nfunc; i++)
            if (func_tbl[i].recv_rec == recv_rec &&
                strcmp(func_tbl[i].name, n->name) == 0)
                return;
        if (!n->link) {
            int m = snprintf(NULL, 0, "__bm_%s.%s", n->recv, n->name);
            char *sym = arena_alloc(lower_arena, m + 1);
            snprintf(sym, m + 1, "__bm_%s.%s", n->recv, n->name);
            n->link = sym;
        }
    } else if (func_lookup(n->name)) {
        return;
    }
    if (nfunc == func_cap) {
        func_cap = func_cap ? func_cap * 2 : 16;
        func_tbl = realloc(func_tbl, func_cap * sizeof(*func_tbl));
        if (!func_tbl)
            die("oom");
    }
    f = &func_tbl[nfunc++];
    f->name = n->name;
    f->recv_rec = recv_rec;
    f->link = n->link ? n->link : n->name;   /* EXTERNAL C symbol, or method mangle */
    f->is_fn = (n->kind == N_FN);
    f->ret_ty = f->is_fn ? fn_ret_ty(n) : -1;
    /* fn_ret_ty has already resolved and validated the return type name, so the
       lookup here cannot fail when the return is a handle or a by-value record.
       A REF <scalar> return carries its pointee scalar type in ret_rec. */
    if (f->ret_ty == TY_HANDLE || f->ret_ty == TY_RECORD)
        f->ret_rec = rec_lookup(n->sval);
    else if (f->ret_ty == TY_REF)
        f->ret_rec = decl_to_ty(n->velem);
    else
        f->ret_rec = -1;
    /* a vector return crosses as a handle; it is not a module value class, so an
       exported routine cannot carry one */
    if (f->ret_ty == TY_VECTOR && n->is_export)
        die("line %d: an exported FN cannot return a VECTOR", n->line);
    /* a REF <scalar> return has no .bmi class yet; keep it in-module */
    if (f->ret_ty == TY_REF && n->is_export)
        die("line %d: an exported FN cannot return a REF to a scalar yet",
            n->line);
    /* an EXTERNAL routine crosses INT at the C `int` width (i32); a BASIC-to-BASIC
       routine keeps the native 64-bit INT. A method also carries a link symbol
       (its mangled name) but is an ordinary BASIC routine, so key the i32 rule on
       a true EXTERNAL binding (a link with no receiver), not on n->link alone. */
    int is_ext = n->link && !n->recv;
    f->ret_i32 = (is_ext && n->kind == N_FN && n->op == TY_DECL_INT);
    for (struct node *pm = n->a; pm; pm = pm->next) {
        if (np >= MAX_PARAMS)
            die("line %d: routine '%s' has too many parameters",
                n->line, n->name);
        f->param_i32[np] = 0;           /* overridden for an EXTERNAL INT below */
        if (pm->op == TY_DECL_RECORD) {
            int ri = rec_lookup(pm->sval);
            if (ri < 0)
                die("line %d: unknown record type '%s'", n->line, pm->sval);
            if (rec_tbl[ri].opaque) {
                /* an opaque TYPE crosses as a handle; it is passed by reference
                   implicitly, so REF is neither needed nor written */
                f->param_ty[np] = TY_HANDLE;
                f->param_rec[np] = ri;
                f->param_ref[np] = 0;
            } else {
                if (!pm->ival)
                    die("line %d: a record parameter must be REF in this phase",
                        n->line);
                /* An exported routine must not name a private record type: the
                   .bmi would advertise it as a bare handle an importer can never
                   construct. Only an exported (opaque) TYPE crosses a boundary. */
                if (n->is_export)
                    die("line %d: exported routine '%s' takes the private record "
                        "type '%s'; EXPORT the TYPE to pass it as an opaque "
                        "handle", n->line, n->name, pm->sval);
                f->param_ty[np] = TY_RECORD;
                f->param_rec[np] = ri;
                f->param_ref[np] = 1;
            }
        } else if (pm->op == TY_DECL_REF) {
            /* a REF pointer, passed by value as a pointer-width token (an
               integer-register argument, like an opaque handle). A REF <record>
               is TY_HANDLE (rec = the record); a REF <scalar> is TY_REF (rec =
               the pointee's scalar TY_*). */
            if (n->is_export)
                die("line %d: an exported routine cannot take a REF pointer "
                    "parameter", n->line);
            if (pm->velem == TY_DECL_RECORD) {
                int ri = rec_lookup(pm->sval);
                if (ri < 0)
                    die("line %d: unknown record type '%s'", n->line, pm->sval);
                f->param_ty[np] = TY_HANDLE;
                f->param_rec[np] = ri;
            } else {
                f->param_ty[np] = TY_REF;
                f->param_rec[np] = decl_to_ty(pm->velem);
            }
            f->param_ref[np] = 0;
        } else if (pm->op == TY_DECL_VECTOR) {
            /* a vector passes by reference (its handle); it is not a module
               value class, so an exported routine cannot take one */
            if (n->is_export)
                die("line %d: an exported routine cannot take a VECTOR parameter",
                    n->line);
            f->param_ty[np] = TY_VECTOR;
            f->param_rec[np] = -1;
            f->param_ref[np] = 0;
        } else if (pm->op == TY_DECL_MAP) {
            /* a map passes by reference (its handle), like a vector; it is not
               a module value class, so an exported routine cannot take one */
            if (n->is_export)
                die("line %d: an exported routine cannot take a MAP parameter",
                    n->line);
            f->param_ty[np] = TY_MAP;
            f->param_rec[np] = -1;
            f->param_ref[np] = 0;
            f->param_mapkey[np] = (pm->mkey == TY_DECL_STRING) ? 1 : 0;
            f->param_mapval[np] = (pm->mval == TY_DECL_REF) ? TY_HANDLE
                                                            : decl_to_ty(pm->mval);
        } else if (pm->op == TY_DECL_PROC) {
            /* a procedure value: a pointer-width code pointer. The .bmi encodes
               it as a "proc" class carrying its scalar signature, so an exported
               routine may take one (the canvas module's RequestFrame binds the
               rAF callback this way). */
            f->param_ty[np] = TY_PROC;
            f->param_rec[np] = ptype_from_node(pm->ptype, n->line);
            f->param_ref[np] = 0;
        } else {
            f->param_ty[np] = decl_to_ty(pm->op);
            f->param_rec[np] = -1;
            f->param_ref[np] = 0;
            f->param_i32[np] = (is_ext && pm->op == TY_DECL_INT);
        }
        np++;
    }
    f->nparams = np;
}

/* Map a .bmi primitive value class to a BASIC TY_*. A handle (opaque exported
   type) and a by-reference parameter have no step-2 lowering, so the caller
   rejects them before this runs. */
static int
bmi_class_to_ty(int cls)
{
    switch (cls) {
    case BMI_I8:                      return TY_BYTE;
    case BMI_I16: case BMI_I32: case BMI_I64: return TY_INT;
    case BMI_F32: case BMI_F64:       return TY_FLOAT;
    case BMI_STR:                     return TY_STRING;
    case BMI_HANDLE:                  return TY_HANDLE;
    case BMI_RECORD:                  return TY_RECORD;
    default:                          return -1;   /* void */
    }
}

/* Build the dotted key `qual.name`, matching how a qualified import registers an
   opaque type, so a routine's handle parameter resolves to that same rec index. */
static const char *
qualify_type_name(const char *qual, const char *name)
{
    size_t ql = strlen(qual), nl = strlen(name);
    char *q = malloc(ql + nl + 2);

    if (!q)
        die("oom");
    memcpy(q, qual, ql);
    q[ql] = '.';
    memcpy(q + ql + 1, name, nl);
    q[ql + nl + 1] = '\0';
    return q;
}

/* Register an imported routine under `key` (the dotted name for a qualified
   import, the bare name for a FROM import). `qual` is the module name for a
   qualified import, so a handle type named in the .bmi signature can be resolved
   to its dotted rec key, or NULL for a FROM import whose type names stay bare.
   The parser has already filtered out the unsupported signatures (by-reference
   parameters), so the predicate at the import site is a safety assertion. */
static void
func_register_import(const char *key, struct bmi_sym *s, const char *qual)
{
    struct func_ent *f;
    int i;

    if (func_lookup(key))
        die("imported routine '%s' clashes with an existing name", key);
    if (s->nparam > MAX_PARAMS)
        die("imported routine '%s' has too many parameters", s->name);
    if (nfunc == func_cap) {
        func_cap = func_cap ? func_cap * 2 : 16;
        func_tbl = realloc(func_tbl, func_cap * sizeof(*func_tbl));
        if (!func_tbl)
            die("oom");
    }
    f = &func_tbl[nfunc++];
    f->name = key;
    f->link = s->link;
    f->recv_rec = -1;                   /* imports are never methods */
    f->is_fn = (s->kind == BMI_FUNC);
    f->ret_ty = f->is_fn ? bmi_class_to_ty(s->ret) : -1;
    /* A handle param/return names its opaque type in the .bmi; resolve it to the
       shared rec_tbl index (registering it if a routine was imported without its
       type), so the importer checks handle types against the same identity a
       handle variable of that type carries. A by-value record return names a
       transparent type whose layout was imported first (pass 1a), so it resolves
       by lookup. */
    if (f->ret_ty == TY_HANDLE)
        f->ret_rec = rec_register_opaque(qual ? qualify_type_name(qual, s->ret_type)
                                              : s->ret_type);
    else if (f->ret_ty == TY_RECORD) {
        f->ret_rec = rec_lookup(qual ? qualify_type_name(qual, s->ret_type)
                                     : s->ret_type);
        if (f->ret_rec < 0)
            die("imported routine '%s' returns record '%s', whose layout was not "
                "imported", s->name, s->ret_type);
    } else {
        f->ret_rec = -1;
    }
    /* an i16/i32 result crosses at the C `int` width, so a 32-bit return widens
       to INT; i64 is native (a BASIC-to-BASIC routine) */
    f->ret_i32 = (s->ret == BMI_I32 || s->ret == BMI_I16);
    for (i = 0; i < s->nparam; i++) {
        if (s->param[i] == BMI_PROCVAL) {
            /* a procedure-value parameter: intern its scalar signature into the
               same ptype_tbl an @name expression interns into, so a procedure
               value of the matching signature passes the type check. */
            int tys[MAX_PTYPE_PARAMS], k;
            if (s->param_proc_n[i] > MAX_PTYPE_PARAMS)
                die("imported routine '%s' has a procedure-value parameter with "
                    "too many parameters", s->name);
            for (k = 0; k < s->param_proc_n[i]; k++)
                tys[k] = bmi_class_to_ty(s->param_proc[i][k]);
            f->param_ty[i] = TY_PROC;
            f->param_rec[i] = ptype_intern(s->param_proc_n[i], tys, -1);
            f->param_ref[i] = 0;
            f->param_i32[i] = 0;
            continue;
        }
        f->param_ty[i] = bmi_class_to_ty(s->param[i]);
        f->param_rec[i] = (f->param_ty[i] == TY_HANDLE)
                          ? rec_register_opaque(qual
                                ? qualify_type_name(qual, s->param_type[i])
                                : s->param_type[i]) : -1;
        f->param_ref[i] = 0;
        f->param_i32[i] = (s->param[i] == BMI_I32 || s->param[i] == BMI_I16);
    }
    f->nparams = s->nparam;
}

static struct ir_insn *
emit(int op)
{
    return ir_emit(cur_fn, op);
}

static int
new_temp(void)
{
    return ir_new_temp(cur_fn);
}

static void
mark_i64(int t)
{
    if (t >= temp_i64_cap) {
        int ncap = temp_i64_cap ? temp_i64_cap * 2 : 64;
        while (t >= ncap)
            ncap *= 2;
        temp_i64 = realloc(temp_i64, ncap);
        if (!temp_i64)
            die("oom");
        memset(temp_i64 + temp_i64_cap, 0, ncap - temp_i64_cap);
        temp_i64_cap = ncap;
    }
    temp_i64[t] = 1;
}

static int
is_i64(int t)
{
    return t >= 0 && t < temp_i64_cap && temp_i64[t];
}

/* Per-temp flag: the temp holds a FLOAT (IEEE 754 double). A float temp is
   passed as IR_FARG and loaded/stored with the F-opcodes. BASIC FLOAT is always
   double, so the width tag (imm) on every float op is 0. */
static unsigned char *temp_float;
static int            temp_float_cap;

static void
mark_float(int t)
{
    if (t >= temp_float_cap) {
        int ncap = temp_float_cap ? temp_float_cap * 2 : 64;
        while (t >= ncap)
            ncap *= 2;
        temp_float = realloc(temp_float, ncap);
        if (!temp_float)
            die("oom");
        memset(temp_float + temp_float_cap, 0, ncap - temp_float_cap);
        temp_float_cap = ncap;
    }
    temp_float[t] = 1;
}

static int
is_float(int t)
{
    return t >= 0 && t < temp_float_cap && temp_float[t];
}

/* Per-temp flag: the temp holds a pointer (a STRING/HANDLE handle, or a
   record/array address). Under LP64 a pointer temp is passed as IR_ARG64 and
   returned via IR_RETV64/IR_CALL64; under ILP32 it is a plain 32-bit value. The
   pointer-emit helpers below set this; the arg/return boundaries read it. */
static unsigned char *temp_ptr;
static int            temp_ptr_cap;

static void
mark_ptr(int t)
{
    if (t >= temp_ptr_cap) {
        int ncap = temp_ptr_cap ? temp_ptr_cap * 2 : 64;
        while (t >= ncap)
            ncap *= 2;
        temp_ptr = realloc(temp_ptr, ncap);
        if (!temp_ptr)
            die("oom");
        memset(temp_ptr + temp_ptr_cap, 0, ncap - temp_ptr_cap);
        temp_ptr_cap = ncap;
    }
    temp_ptr[t] = 1;
}

static int
is_ptr(int t)
{
    return t >= 0 && t < temp_ptr_cap && temp_ptr[t];
}

static int
alloc_slot(int bytes)
{
    if (nslots == slot_cap) {
        slot_cap = slot_cap ? slot_cap * 2 : 16;
        slot_sizes = realloc(slot_sizes, slot_cap * sizeof(*slot_sizes));
        if (!slot_sizes)
            die("oom");
    }
    slot_sizes[nslots] = bytes;
    return nslots++;
}

static int
ty_slot_size(int ty)
{
    /* A STRING slot holds a pointer (BAS_PTR_BYTES: 4 on ILP32, 8 on LP64). INT
       and FLOAT are 8 bytes; a scalar BYTE also uses an 8-byte slot and the
       64-bit load/store opcodes, holding a value masked to 0..255. */
    return ty == TY_STRING ? BAS_PTR_BYTES : 8;
}

static struct var *
local_alloc(const char *name)           /* append a blank local var entry */
{
    if (nvars == var_cap) {
        var_cap = var_cap ? var_cap * 2 : 16;
        vars = realloc(vars, var_cap * sizeof(*vars));
        if (!vars)
            die("oom");
    }
    memset(&vars[nvars], 0, sizeof(vars[nvars]));
    vars[nvars].name = name;
    return &vars[nvars++];
}

static struct var *
global_alloc(const char *name)          /* append a blank module-scope global */
{
    if (ngvars == gvar_cap) {
        gvar_cap = gvar_cap ? gvar_cap * 2 : 16;
        gvars = realloc(gvars, gvar_cap * sizeof(*gvars));
        if (!gvars)
            die("oom");
    }
    memset(&gvars[ngvars], 0, sizeof(gvars[ngvars]));
    gvars[ngvars].name = name;
    return &gvars[ngvars++];
}

static int
var_find(const char *name)
{
    for (int i = 0; i < nvars; i++)
        if (!vars[i].pending && strcmp(vars[i].name, name) == 0)
            return i;       /* a pending managed local is not yet in scope */
    /* A module-scope global is visible from any function. Import a local alias
       (a copy, so is_global and gsym come with it) and the vars[] access paths
       below reach the global through its symbol without further change. */
    for (int i = 0; i < ngvars; i++)
        if (strcmp(gvars[i].name, name) == 0) {
            struct var *v = local_alloc(gvars[i].name);
            *v = gvars[i];
            return (int)(v - vars);
        }
    return -1;
}

/* Bytes for one element of the given scalar type, which doubles as the field's
   natural alignment in a record (STRING is a pointer-width handle, BYTE a single
   byte, INT and FLOAT eight bytes). */
static int
elem_bytes(int ty)
{
    return ty == TY_STRING ? BAS_PTR_BYTES : ty == TY_BYTE ? 1 : 8;
}

static struct var *
var_new(const char *name, int line)
{
    /* A declaration lands in the scope it is written in: a module-scope DIM makes
       a global, a DIM inside a routine makes a local (which may shadow a global
       of the same name). The duplicate check scans only that scope. */
    if (cur_scope_global) {
        for (int i = 0; i < ngvars; i++)
            if (strcmp(gvars[i].name, name) == 0)
                die("line %d: variable '%s' is already declared", line, name);
        return global_alloc(name);
    }
    for (int i = 0; i < nvars; i++)
        if (strcmp(vars[i].name, name) == 0)
            die("line %d: variable '%s' is already declared", line, name);
    return local_alloc(name);
}

/* Emit a zeroed module-scope global of `bytes` bytes: a .bss byte blob aligned
   for the widest access it holds. Scalars, arrays, records, and vector or STRING
   handles all live in such a blob, reached through its symbol's address. */
static void
emit_global_blob(const char *sym, int bytes)
{
    struct ir_global *g = arena_zalloc(lower_arena, sizeof(*g));
    g->name = arena_strdup(lower_arena, sym);
    g->base_type = IR_I8;
    g->arr_size = bytes;
    g->align = 8;
    g->is_local = 1;
    g->next = cur_prog->globals;
    cur_prog->globals = g;
}

/* Give a freshly declared variable its storage: a global blob at module scope, a
   frame slot inside a routine. */
static void
place_var(struct var *v, int bytes)
{
    if (cur_scope_global) {
        int n = snprintf(NULL, 0, "__bgv_%s", v->name);
        char *sym = arena_alloc(lower_arena, n + 1);
        snprintf(sym, n + 1, "__bgv_%s", v->name);
        v->is_global = 1;
        v->gsym = sym;
        emit_global_blob(sym, bytes);
    } else {
        v->slot = alloc_slot(bytes);
    }
}

static void
var_declare(const char *name, int ty, int line)
{
    struct var *v = var_new(name, line);
    v->ty = ty;
    place_var(v, ty_slot_size(ty));
}

/* Declare an array: one slot holds every element row-major. The slot's byte size
   is rounded up to a multiple of 8 so the following slot stays even-aligned for
   word and long memory accesses. A PROC/FN-pointer element (elem_ty == TY_PROC)
   holds one code pointer and carries its signature's ptype index in elem_rec, so
   a dispatch table ops(k)(x) can type-check and call the element indirectly. */
static void
var_declare_array(const char *name, int elem_ty, int elem_ptype,
                  int *dims, int ndims, int line)
{
    struct var *v = var_new(name, line);
    int total = 1, bytes;

    if (ndims > MAX_DIMS)
        die("line %d: array '%s' has too many dimensions", line, name);
    for (int i = 0; i < ndims; i++) {
        if (dims[i] <= 0)
            die("line %d: array '%s' bound must be positive", line, name);
        total *= dims[i];
        v->dims[i] = dims[i];
    }
    v->ty = elem_ty;
    v->is_array = 1;
    v->ndims = ndims;
    v->elem_rec = (elem_ty == TY_PROC) ? elem_ptype : -1;
    v->elem_size = (elem_ty == TY_PROC) ? BAS_PTR_BYTES : elem_bytes(elem_ty);
    bytes = total * v->elem_size;
    bytes = (bytes + 7) & ~7;
    place_var(v, bytes);
}

/* Declare a vector: its slot holds a pointer-width handle to a growable-vector
   object that the runtime allocates (see __basic_vec_new). ty is the element
   type and elem_size its byte width, reused for the element load/store path. A
   by-value record element carries its record index in elem_rec and is sized by
   the whole record; a REF-record element (elem_ty == TY_HANDLE) holds one
   pointer and carries its target record in elem_rec; a scalar or STRING element
   carries elem_rec = -1. */
static void
var_declare_vector(const char *name, int elem_ty, int elem_rec, int line)
{
    struct var *v = var_new(name, line);
    v->ty = elem_ty;
    v->is_vector = 1;
    v->elem_rec = elem_rec;             /* record index, REF target, or proc ptype */
    v->elem_size = (elem_ty == TY_RECORD) ? rec_tbl[elem_rec].size
                 : (elem_ty == TY_HANDLE || elem_ty == TY_PROC) ? BAS_PTR_BYTES
                                          : elem_bytes(elem_ty);
    place_var(v, BAS_PTR_BYTES);
}

/* Declare a map variable or parameter: its slot holds a map handle, like a
   vector. keykind is 0 (INT) or 1 (STRING); valty is the value's TY_*. A value
   sits in an 8-byte slot (INT/FLOAT/BYTE), a pointer-width slot (STRING), or a
   pointer to a record (TY_HANDLE, with the target record in valrec). */
static void
var_declare_map(const char *name, int keykind, int valty, int valrec, int line)
{
    struct var *v = var_new(name, line);
    v->ty = TY_MAP;
    v->is_map = 1;
    v->map_keykind = keykind;
    v->map_valty = valty;
    v->map_valrec = valrec;
    v->map_valsz = (valty == TY_STRING || valty == TY_HANDLE) ? BAS_PTR_BYTES : 8;
    place_var(v, BAS_PTR_BYTES);
}

/* Declare a procedure-value variable or parameter: its slot holds a pointer-width
   code pointer. ty is TY_PROC and rec carries the ptype_tbl signature index, so
   assignment and an indirect call can type-check structurally. */
static void
var_declare_proc(const char *name, int ptype, int line)
{
    struct var *v = var_new(name, line);
    v->ty = TY_PROC;
    v->rec = ptype;
    place_var(v, BAS_PTR_BYTES);
}

static int
align_up(int off, int a)
{
    return (off + a - 1) & ~(a - 1);
}

static int
rec_lookup(const char *name)
{
    for (int i = 0; i < nrec; i++)
        if (strcmp(rec_tbl[i].name, name) == 0)
            return i;
    return -1;
}

static struct rfield *
rec_field(struct rec_type *r, const char *name)
{
    for (int i = 0; i < r->nfields; i++)
        if (strcmp(r->fields[i].name, name) == 0)
            return &r->fields[i];
    return NULL;
}

/* The byte offset at which `target` sits inside `outer` as an embedded type,
   searched transitively; 0 when they are the same type, or -1 when target is
   not embedded in outer. Lets a record that EMBEDs T be passed where T (or a
   REF T) is expected, with the base adjusted to the embedded part. */
static int
embed_offset(int outer, int target)
{
    if (outer == target)
        return 0;
    if (outer < 0 || target < 0)
        return -1;
    for (int i = 0; i < rec_tbl[outer].nembed; i++) {
        int sub = embed_offset(rec_tbl[outer].embeds[i].rec, target);
        if (sub >= 0)
            return rec_tbl[outer].embeds[i].offset + sub;
    }
    return -1;
}

/* Register a record type, laying out its fields with natural alignment (8 for
   INT/FLOAT, 4 for STRING, 1 for BYTE) and rounding the size up to 8. */
static void
rec_register(struct node *n)
{
    struct rec_type *r;
    int off = 0;

    if (rec_lookup(n->name) >= 0)
        die("line %d: record type '%s' is already defined", n->line, n->name);
    if (nrec == rec_cap) {
        rec_cap = rec_cap ? rec_cap * 2 : 8;
        rec_tbl = realloc(rec_tbl, rec_cap * sizeof(*rec_tbl));
        if (!rec_tbl)
            die("oom");
    }
    r = &rec_tbl[nrec++];
    r->name = n->name;
    r->nfields = 0;
    r->align = 1;
    r->nembed = 0;
    r->opaque = n->is_export;       /* an exported TYPE is opaque at the boundary */
    for (struct node *f = n->a; f; f = f->next) {
        int ty, sz;
        if (f->op == TY_DECL_RECORD && f->ival) {   /* EMBED T */
            int ti = rec_lookup(f->sval);
            struct rec_type *t;
            int embase;
            if (ti < 0)
                die("line %d: EMBED of unknown record type '%s'",
                    n->line, f->sval);
            t = &rec_tbl[ti];
            if (t->opaque)
                die("line %d: cannot EMBED the opaque type '%s'",
                    n->line, f->sval);
            off = align_up(off, t->align);
            embase = off;
            /* flatten the embedded type's (already flattened) fields in, with
               promoted names and offsets shifted by the embed's base */
            for (int j = 0; j < t->nfields; j++) {
                if (r->nfields >= (int)(sizeof(r->fields) / sizeof(r->fields[0])))
                    die("line %d: record '%s' has too many fields",
                        n->line, n->name);
                r->fields[r->nfields].name = t->fields[j].name;
                r->fields[r->nfields].ty = t->fields[j].ty;
                r->fields[r->nfields].offset = embase + t->fields[j].offset;
                r->fields[r->nfields].is_ref = t->fields[j].is_ref;
                r->fields[r->nfields].rec = t->fields[j].rec;
                r->nfields++;
            }
            if (r->nembed >= (int)(sizeof(r->embeds) / sizeof(r->embeds[0])))
                die("line %d: record '%s' has too many EMBEDs", n->line, n->name);
            r->embeds[r->nembed].rec = ti;
            r->embeds[r->nembed].offset = embase;
            r->nembed++;
            off = embase + t->size;
            if (t->align > r->align)
                r->align = t->align;
            continue;
        }
        if (f->op == TY_DECL_RECORD)
            die("line %d: a named nested record field is not yet supported",
                n->line);
        if (r->nfields >= (int)(sizeof(r->fields) / sizeof(r->fields[0])))
            die("line %d: record '%s' has too many fields", n->line, n->name);
        if (f->op == TY_DECL_REF && f->sval == NULL) {  /* a REF <scalar> field */
            int pty = decl_to_ty(f->velem);
            sz = BAS_PTR_BYTES;
            off = align_up(off, sz);
            r->fields[r->nfields].name = f->name;
            r->fields[r->nfields].ty = pty;     /* the pointee's scalar type */
            r->fields[r->nfields].offset = off;
            r->fields[r->nfields].is_ref = 1;
            r->fields[r->nfields].rec = -1;     /* rec < 0 marks a scalar pointer */
            r->nfields++;
            off += sz;
            if (sz > r->align)
                r->align = sz;
            continue;
        }
        if (f->op == TY_DECL_REF) {         /* a REF <record> pointer field */
            int ti = rec_lookup(f->sval);
            /* resolve against the types registered so far; the enclosing type is
               already in the table (added above), so a self-referential field
               (a linked list or tree) resolves to itself */
            if (ti < 0)
                die("line %d: REF field '%s' names the undeclared record type "
                    "'%s'; its target type must be declared earlier or be this "
                    "same type", n->line, f->name, f->sval);
            sz = BAS_PTR_BYTES;
            off = align_up(off, sz);
            r->fields[r->nfields].name = f->name;
            r->fields[r->nfields].ty = TY_HANDLE;
            r->fields[r->nfields].offset = off;
            r->fields[r->nfields].is_ref = 1;
            r->fields[r->nfields].rec = ti;
            r->nfields++;
            off += sz;
            if (sz > r->align)
                r->align = sz;
            continue;
        }
        ty = decl_to_ty(f->op);
        sz = elem_bytes(ty);
        off = align_up(off, sz);
        r->fields[r->nfields].name = f->name;
        r->fields[r->nfields].ty = ty;
        r->fields[r->nfields].offset = off;
        r->fields[r->nfields].is_ref = 0;
        r->fields[r->nfields].rec = -1;
        r->nfields++;
        off += sz;
        if (sz > r->align)
            r->align = sz;          /* worst-case member alignment */
    }
    r->size = align_up(off, r->align);
}

/* Register an imported opaque TYPE: a handle type with no visible fields and no
   known size (the importer never allocates or lays it out). Idempotent. */
static int
rec_register_opaque(const char *name)
{
    struct rec_type *r;
    int idx = rec_lookup(name);

    if (idx >= 0)
        return idx;
    if (nrec == rec_cap) {
        rec_cap = rec_cap ? rec_cap * 2 : 8;
        rec_tbl = realloc(rec_tbl, rec_cap * sizeof(*rec_tbl));
        if (!rec_tbl)
            die("oom");
    }
    r = &rec_tbl[nrec];
    r->name = name;
    r->nfields = 0;
    r->size = 0;
    r->align = 1;           /* a handle; never laid out by value here */
    r->opaque = 1;
    return nrec++;
}

/* A record field's scalar type as a .bmi value class, for a transparent export.
   A REF-record field crosses as a handle naming its target; every other field is
   its scalar's class. */
static int
ty_to_bmi_class(int ty)
{
    switch (ty) {
    case TY_INT:    return BMI_I64;
    case TY_FLOAT:  return BMI_F64;
    case TY_BYTE:   return BMI_I8;
    case TY_STRING: return BMI_STR;
    case TY_HANDLE: return BMI_HANDLE;
    default:        return BMI_VOID;
    }
}

/* ---- rec-layout queries for bmi_write (see basic.h) ---- */

int
basic_rec_index(const char *name)
{
    return rec_lookup(name);
}

int
basic_rec_opaque(int ri)
{
    return ri >= 0 && ri < nrec ? rec_tbl[ri].opaque : 1;
}

int
basic_rec_size(int ri)
{
    return rec_tbl[ri].size;
}

int
basic_rec_align(int ri)
{
    return rec_tbl[ri].align;
}

int
basic_rec_nfields(int ri)
{
    return rec_tbl[ri].nfields;
}

void
basic_rec_field_info(int ri, int i, const char **name, int *cls, int *isref,
                     int *offset, const char **target)
{
    struct rfield *f = &rec_tbl[ri].fields[i];

    *name = f->name;
    *cls = ty_to_bmi_class(f->is_ref && f->rec >= 0 ? TY_HANDLE : f->ty);
    *isref = f->is_ref ? 1 : 0;
    *offset = f->offset;
    *target = (f->is_ref && f->rec >= 0) ? rec_tbl[f->rec].name : NULL;
}

/* Register a transparent record type imported from a .bmi (built by bmi_read
   from a `.type ... record` line), so an importer can return it by value: the
   fields, offsets, size and alignment are taken verbatim, and a REF-record field
   resolves its target name to a (possibly opaque) rec for nominal identity. */
static int
rec_register_transparent(struct bmi_sym *s, const char *qual)
{
    struct rec_type *r;
    int i;

    if (rec_lookup(s->name) >= 0)
        return rec_lookup(s->name);
    if (s->rec_nf > (int)(sizeof(r->fields) / sizeof(r->fields[0])))
        die("imported record '%s' has too many fields", s->name);
    if (nrec == rec_cap) {
        rec_cap = rec_cap ? rec_cap * 2 : 8;
        rec_tbl = realloc(rec_tbl, rec_cap * sizeof(*rec_tbl));
        if (!rec_tbl)
            die("oom");
    }
    r = &rec_tbl[nrec];
    r->name = qual ? qualify_type_name(qual, s->name) : s->name;
    r->nfields = s->rec_nf;
    r->size = s->rec_size;
    r->align = s->rec_align;
    r->opaque = 0;
    r->nembed = 0;
    for (i = 0; i < s->rec_nf; i++) {
        r->fields[i].name = s->rec_fname[i];
        r->fields[i].offset = s->rec_foff[i];
        r->fields[i].is_ref = s->rec_fref[i];
        if (s->rec_fcls[i] == BMI_HANDLE) {     /* a REF-record field */
            r->fields[i].ty = TY_HANDLE;
            r->fields[i].rec = rec_register_opaque(
                qual ? qualify_type_name(qual, s->rec_ftarget[i])
                     : s->rec_ftarget[i]);
        } else {
            r->fields[i].ty = bmi_class_to_ty(s->rec_fcls[i]);
            r->fields[i].rec = -1;
        }
    }
    return nrec++;
}

/* The opaque type name for a handle's rec index, for a diagnostic. A negative
   index means the handle's type could not be resolved (a malformed .bmi). */
static const char *
handle_type_name(int rec)
{
    return rec >= 0 ? rec_tbl[rec].name : "<unknown>";
}

/* The return type of an FN: a scalar TY_*, TY_HANDLE when it returns an exported
   opaque TYPE (a pointer-width token), or TY_RECORD when it returns a transparent
   record by value (through a hidden caller-allocated destination pointer). */
static int
fn_ret_ty(struct node *def)
{
    int ri;

    if (def->op == TY_DECL_VECTOR)
        return TY_VECTOR;
    if (def->op == TY_DECL_REF) {       /* FN ... AS REF T : returns a pointer */
        if (def->velem != TY_DECL_RECORD)
            return TY_REF;              /* REF <scalar>: a pointer to a scalar */
        ri = rec_lookup(def->sval);
        if (ri < 0)
            die("line %d: unknown record type '%s'", def->line, def->sval);
        return TY_HANDLE;
    }
    if (def->op != TY_DECL_RECORD)
        return decl_to_ty(def->op);
    ri = rec_lookup(def->sval);
    if (ri < 0)
        die("line %d: unknown record type '%s'", def->line, def->sval);
    return rec_tbl[ri].opaque ? TY_HANDLE   /* opaque exported TYPE: a handle */
                              : TY_RECORD;  /* transparent record: by value */
}

/* Declare a record variable: its slot holds the record bytes, or a pointer when
   it is a REF parameter. */
static void
var_declare_record(const char *name, int rec, int is_ref, int line)
{
    struct var *v = var_new(name, line);

    v->ty = TY_RECORD;
    v->is_record = 1;
    v->rec = rec;
    v->is_ref = is_ref;
    /* a REF/handle slot holds a pointer (BAS_PTR_BYTES); a by-value record slot
       holds the record bytes */
    place_var(v, is_ref ? BAS_PTR_BYTES : rec_tbl[rec].size);
}

/* A REF <scalar> pointer variable or parameter: a one-word, value-semantics
   pointer to a scalar of type pointee_ty (TY_INT/FLOAT/BYTE). The slot holds the
   pointer; is_ptr marks value semantics (reseat, null compare, identity) and the
   missing is_record distinguishes it from a REF <record>. The pointee type is
   kept in ty, read by the auto-dereference path. */
static void
var_declare_ref_scalar(const char *name, int pointee_ty, int line)
{
    struct var *v = var_new(name, line);

    v->ty = pointee_ty;
    v->is_ref = 1;
    v->is_ptr = 1;
    place_var(v, BAS_PTR_BYTES);
}

/* A scalar-pointer variable: a value-semantics pointer whose pointee is a scalar
   (REF INT/FLOAT/BYTE), as opposed to a REF <record> (is_record set). */
static int
var_is_scalar_ptr(struct var *v)
{
    return v->is_ptr && !v->is_record && !v->is_vector && !v->is_map
           && v->ty != TY_PROC;
}

/* A 32-bit integer constant (for exit's status, the return value, and the
   byte-length argument of __basic_write_raw). */
static int
lower_const32(long v)
{
    struct ir_insn *ins = emit(IR_LIC);
    ins->dst = new_temp();
    ins->imm = v;
    return ins->dst;
}

/* ---- pointer / address helpers (width-polymorphic, mirroring pascal/lower.c) ----
   Each picks the LP64 *64 opcode or the ILP32 plain one off BAS_LP64, and marks
   the result a pointer so the arg/return boundary sends it at the right width. */

static int
emit_lea_sym(const char *name)          /* address of a global symbol */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_LEA64 : IR_LEA);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    mark_ptr(ins->dst);
    return ins->dst;
}

static int
emit_adl(int slot)                      /* address of a local slot */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_ADL64 : IR_ADL);
    ins->dst = new_temp();
    ins->slot = slot;
    mark_ptr(ins->dst);
    return ins->dst;
}

static int
emit_load_ptr(int slot)                 /* load a pointer value out of a slot */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_LDL64 : IR_LDL);
    ins->dst = new_temp();
    ins->slot = slot;
    mark_ptr(ins->dst);
    return ins->dst;
}

static void
emit_store_ptr(int slot, int val)       /* store a pointer value into a slot */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_STL64 : IR_STL);
    ins->slot = slot;
    ins->a = val;
}

static int
emit_load_ptr_at(int addr)              /* load a pointer value from an address */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_LD64 : IR_LW);
    ins->dst = new_temp();
    ins->a = addr;
    mark_ptr(ins->dst);
    return ins->dst;
}

static void
emit_store_ptr_at(int addr, int val)    /* store a pointer value to an address */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_ST64 : IR_SW);
    ins->a = addr;
    ins->b = val;
}

static int
emit_null_ptr(void)                     /* a null (0) pointer-width value */
{
    struct ir_insn *ins = emit(BAS_LP64 ? IR_LIC64 : IR_LIC);
    ins->dst = new_temp();
    ins->imm = 0;
    mark_ptr(ins->dst);
    return ins->dst;
}

/* The three access wrappers below pick a variable's storage: a frame slot for a
   local, or the global symbol's address for a module-scope global. */
static int
var_ptr_addr(struct var *v)             /* address of v's storage (aggregate base) */
{
    return v->is_global ? emit_lea_sym(v->gsym) : emit_adl(v->slot);
}

static int
var_load_ptr(struct var *v)             /* load the pointer/handle held in v */
{
    return v->is_global ? emit_load_ptr_at(emit_lea_sym(v->gsym))
                        : emit_load_ptr(v->slot);
}

static void
var_store_ptr(struct var *v, int val)   /* store a pointer/handle into v */
{
    if (v->is_global)
        emit_store_ptr_at(emit_lea_sym(v->gsym), val);
    else
        emit_store_ptr(v->slot, val);
}

static int
emit_addp(int base, int off)            /* pointer + signed 32-bit offset -> pointer */
{
    struct ir_insn *ins;

    /* Under LP64 the offset is a signed 32-bit value (a field offset, or an array
       index times the element size). A 32-bit op zero-extends, so sign-extend the
       offset to 64 bits before adding it to the 64-bit base, or a small negative
       offset would become a huge address. */
    if (BAS_LP64) {
        ins = emit(IR_SEXT64);
        ins->dst = new_temp();
        ins->a = off;
        off = ins->dst;
    }
    ins = emit(BAS_LP64 ? IR_ADD64 : IR_ADD);
    ins->dst = new_temp();
    ins->a = base;
    ins->b = off;
    mark_ptr(ins->dst);
    return ins->dst;
}

/* A 64-bit INT constant. */
static struct val
lower_const64(long long v)
{
    struct ir_insn *ins = emit(IR_LIC64);
    ins->dst = new_temp();
    ins->imm = v;
    mark_i64(ins->dst);
    return (struct val){ ins->dst, TY_INT, -1 };
}

/* A FLOAT (double) constant: a read-only global holding the bit pattern, loaded
   with IR_FLD. */
static struct val
lower_const_float(double v)
{
    char label[32];
    struct ir_global *g;
    struct ir_insn *ins;
    int addr;
    union { double d; int64_t i; } u;

    snprintf(label, sizeof(label), "__bflt_%d", strctr++);
    u.d = v;
    g = arena_zalloc(lower_arena, sizeof(*g));
    g->name = arena_strdup(lower_arena, label);
    g->base_type = IR_F64;
    g->is_local = 1;
    g->is_rodata = 1;
    g->init_ivals = arena_alloc(lower_arena, sizeof(int64_t));
    g->init_ivals[0] = u.i;
    g->init_count = 1;
    g->next = cur_prog->globals;
    cur_prog->globals = g;

    addr = emit_lea_sym(label);      /* emit the address first (not inline) */
    ins = emit(IR_FLD);
    ins->dst = new_temp();
    ins->a = addr;
    ins->imm = 0;                    /* double */
    mark_float(ins->dst);
    return (struct val){ ins->dst, TY_FLOAT, -1 };
}

/* ---- control-flow and call helpers ---- */

static int
new_label(void)
{
    return ir_new_label(cur_fn);
}

static void
emit_bz(int t, int lab)
{
    struct ir_insn *i = emit(IR_BZ);
    i->a = t;
    i->label = lab;
}

static void
emit_bnz(int t, int lab)
{
    struct ir_insn *i = emit(IR_BNZ);
    i->a = t;
    i->label = lab;
}

static void
emit_jmp(int lab)
{
    struct ir_insn *i = emit(IR_JMP);
    i->label = lab;
}

static void
emit_label(int lab)
{
    struct ir_insn *i = emit(IR_LABEL);
    i->label = lab;
}

static struct val lower_expr(struct node *n);
static struct val lower_short_circuit(struct node *n, int is_and);
static struct val lower_call(struct node *n);
static struct val lower_builtin(struct node *n);
static struct val lower_str_value(struct node *s);
static struct val lower_index_read(struct node *n);
static struct val load_scalar(int addr, int ety);
static struct val lower_field_read(struct node *n);
static int        record_arg_addr(struct node *arg, int want_rec, int line);
static int        as_i32(struct val v);
static struct val int_from_i32(int c32);
static int        lower_record_desig(struct node *d, int *rec_out);
static int        node_record_type(struct node *d);
static struct val lower_record_eq(struct node *n, int negate);
static struct val lower_method_call(struct node *n);
static struct val lower_new(struct node *n);
static int        desig_rec_type(struct node *d);
static int        node_is_ptr_expr(struct node *n);
static int        lower_ptr_value(struct node *node, int want_rec, int line);
static struct val lower_ptr_eq(struct node *n, int negate);
static int        node_scalar_ptr_pointee(struct node *n);
static int        lower_scalar_ptr_value(struct node *node, int want_ty, int line);
static struct val lower_indirect_call(struct node *n, int vi);
static struct val lower_callptr(struct node *n);
static void       store_var(int vi, struct val v, int line);
static int        var_is_scalar_ptr(struct var *v);

/* Emit each argument with the opcode its width needs: a FLOAT as IR_FARG, a
   64-bit INT as IR_ARG64, anything else as IR_ARG. */
static void
emit_args(int *args, int nargs)
{
    struct ir_insn *ins;

    for (int i = 0; i < nargs; i++) {
        if (is_float(args[i])) {
            ins = emit(IR_FARG);
            ins->a = args[i];
            ins->imm = 0;            /* double */
        } else if (is_i64(args[i]) || (BAS_LP64 && is_ptr(args[i]))) {
            /* an i64 is 64-bit everywhere; a pointer is 64-bit under LP64 */
            ins = emit(IR_ARG64);
            ins->a = args[i];
        } else {
            ins = emit(IR_ARG);
            ins->a = args[i];
        }
    }
}

/* An i64-returning runtime call (IR_CALL64); the result is a 64-bit temp. */
static int
emit_call_ret64(const char *name, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_CALL64);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    ins->nargs = nargs;
    mark_i64(ins->dst);
    return ins->dst;
}

/* A call whose result is a 32-bit int (a small code or length from a runtime
   helper, e.g. LEN/ASC/INSTR, later sign-extended to INT). Read from IR_CALL's
   result register; not marked, so it passes as a plain IR_ARG. For a pointer
   result (a STRING/HANDLE handle) use emit_call_retptr instead. */
static int
emit_call_ret32(const char *name, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_CALL);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    ins->nargs = nargs;
    return ins->dst;
}

/* A call whose result is a pointer (a STRING/HANDLE handle, or a heap pointer
   from __scrt_arena_alloc): IR_CALL64 under LP64 so the full 64-bit return
   register is read, IR_CALL under ILP32. The result is marked a pointer. */
static int
emit_call_retptr(const char *name, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(BAS_LP64 ? IR_CALL64 : IR_CALL);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    ins->nargs = nargs;
    mark_ptr(ins->dst);
    return ins->dst;
}

/* A FLOAT-returning call (IR_FCALL); the result is a double temp. This matches
   an IR_FRETV callee (a BASIC FN), which uses the backend's own FP return
   convention. It is not for a C helper that returns a double (see to_float). */
static int
emit_call_retf(const char *name, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_FCALL);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    ins->nargs = nargs;
    ins->imm = 0;                    /* double */
    mark_float(ins->dst);
    return ins->dst;
}

/* Reinterpret a 64-bit integer temp's bits as a double, by storing it to a slot
   and reloading it as a float. A C helper that computes a double returns its
   bits as an i64 (the m68k/ColdFire C ABI returns a double in d0:d1, which does
   not match the backend's FP return convention for IR_FCALL, while an integer
   return does match), so the caller reinterprets them here. */
static struct val
bits_to_float(int bits)
{
    int slot = alloc_slot(8);
    struct ir_insn *ins;

    ins = emit(IR_STL64);
    ins->slot = slot;
    ins->a = bits;

    ins = emit(IR_FLDL);
    ins->dst = new_temp();
    ins->slot = slot;
    ins->imm = 0;                    /* double */
    mark_float(ins->dst);
    return (struct val){ ins->dst, TY_FLOAT, -1 };
}

/* Promote a value to FLOAT. A FLOAT is returned unchanged; an INT goes through
   the __basic_i64tof_bits helper (correct for the full 64-bit range, unlike a
   32-bit IR_ITOF) and is reinterpreted from its bits. */
static int
to_float(struct val v)
{
    int arg, bits;

    if (v.ty == TY_FLOAT)
        return v.temp;
    arg = v.temp;
    bits = emit_call_ret64("__basic_i64tof_bits", &arg, 1);
    return bits_to_float(bits).temp;
}

/* The truthiness of a 64-bit value as a 32-bit 0/1 (for a branch test). */
static int
truth_i32(int v64)
{
    struct val z = lower_const64(0);
    struct ir_insn *i = emit(IR_CMP64NE);
    i->dst = new_temp();
    i->a = v64;
    i->b = z.temp;
    return i->dst;   /* i32 */
}

/* Widen a 32-bit boolean (0/1 from a compare) to a 64-bit INT value. */
static struct val
bool_to_int(int b32)
{
    struct ir_insn *i = emit(IR_ZEXT64);
    i->dst = new_temp();
    i->a = b32;
    mark_i64(i->dst);
    return (struct val){ i->dst, TY_INT, -1 };
}

/* ---- loop context (for EXIT) ---- */

/* A stack of the enclosing loops, so EXIT WHILE / REPEAT / FOR can jump to the
   break label of the nearest loop of the named kind. */
struct loop_ctx { int kind; int brk; };
static struct loop_ctx loop_stack[64];
static int             loop_sp;

static void
loop_push(int kind, int brk)
{
    if (loop_sp >= (int)(sizeof(loop_stack) / sizeof(loop_stack[0])))
        die("lower: loops nested too deeply");
    loop_stack[loop_sp].kind = kind;
    loop_stack[loop_sp].brk = brk;
    loop_sp++;
}

static void
loop_pop(void)
{
    loop_sp--;
}

/* The break label of the nearest enclosing loop of kind EXIT_*; -1 if none. */
static int
loop_break_label(int exit_kind)
{
    for (int i = loop_sp - 1; i >= 0; i--)
        if (loop_stack[i].kind == exit_kind)
            return loop_stack[i].brk;
    return -1;
}

/* The i32 truthiness (0/1) of a value, for a branch test: nonzero is true. A
   FLOAT is true when it is not 0.0. */
static int
lower_truth(struct val v)
{
    struct ir_insn *ins;
    int eq, one, zero;

    if (v.ty != TY_FLOAT)
        return truth_i32(v.temp);

    /* float: truth = !(v == 0.0). The zero constant is lowered before the
       compare so its load does not land after the FCMPEQ that uses it. */
    zero = lower_const_float(0.0).temp;
    ins = emit(IR_FCMPEQ);
    ins->dst = new_temp();
    ins->a = v.temp;
    ins->b = zero;
    eq = ins->dst;
    one = lower_const32(1);
    ins = emit(IR_XOR);
    ins->dst = new_temp();
    ins->a = eq;
    ins->b = one;
    return ins->dst;
}

static void lower_stmt(struct node *n);

/* Lower a statement list (a compound statement's body). */
static void
lower_stmt_list(struct node *head)
{
    for (struct node *s = head; s; s = s->next)
        lower_stmt(s);
}

/* A FLOAT comparison, yielding an INT 0/1. The IR has three float predicates
   (EQ, LT, LE); NE negates EQ, and GT/GE swap the operands of LT/LE. */
static struct val
lower_fcmp(int bop, int af, int bf)
{
    struct ir_insn *ins;
    int cmp, swap = 0, neg = 0, r;

    switch (bop) {
    case BOP_EQ: cmp = IR_FCMPEQ;              break;
    case BOP_NE: cmp = IR_FCMPEQ; neg = 1;     break;
    case BOP_LT: cmp = IR_FCMPLT;              break;
    case BOP_LE: cmp = IR_FCMPLE;              break;
    case BOP_GT: cmp = IR_FCMPLT; swap = 1;    break;
    case BOP_GE: cmp = IR_FCMPLE; swap = 1;    break;
    default:     die("lower: bad float compare"); cmp = IR_FCMPEQ;
    }
    ins = emit(cmp);
    ins->dst = new_temp();
    ins->a = swap ? bf : af;
    ins->b = swap ? af : bf;
    r = ins->dst;                /* i32 0/1 */
    if (neg) {
        int one = lower_const32(1);
        ins = emit(IR_XOR);
        ins->dst = new_temp();
        ins->a = r;
        ins->b = one;
        r = ins->dst;
    }
    return bool_to_int(r);
}

/* ---- expressions ---- */

static int is_cmp(int op) { return op >= BOP_EQ && op <= BOP_GE; }

/* The record type index when d denotes a by-value record (a record variable or
   a record array/vector element), or -1. An opaque handle record and a
   non-record both return -1, so whole-record '=' and PRINT apply only to
   by-value records; handles and scalars keep their ordinary treatment. Emits no
   IR: it only inspects the symbol table. */
static int
node_record_type(struct node *d)
{
    int vi;

    if (d->kind == N_VAR) {
        vi = var_find(d->name);
        if (vi >= 0 && vars[vi].is_record && !vars[vi].is_ptr &&
            !rec_tbl[vars[vi].rec].opaque)
            return vars[vi].rec;        /* a REF pointer is not a whole record */
    } else if (d->kind == N_CALL) {
        vi = var_find(d->name);
        if (vi >= 0 && vars[vi].ty == TY_RECORD &&
            (vars[vi].is_vector || vars[vi].is_array) &&
            vars[vi].elem_rec >= 0 && !rec_tbl[vars[vi].elem_rec].opaque)
            return vars[vi].elem_rec;
    }
    return -1;
}

/* Lower a whole-record '=' (negate = 0) or '<>' (negate = 1): both sides are
   by-value records of the same type, compared field by field. A scalar field
   compares by value, a FLOAT field as a float, and a STRING field by its bytes;
   the per-field results are AND-ed. Yields an INT 0/1. */
static struct val
lower_record_eq(struct node *n, int negate)
{
    int ra = node_record_type(n->a);
    int rb = node_record_type(n->b);
    int pa, pb, rca, rcb;
    struct rec_type *r;
    struct val acc;
    struct ir_insn *ins;

    if (ra < 0 || rb < 0)
        die("line %d: a record compares only with a record of the same type",
            n->line);
    if (ra != rb)
        die("line %d: record comparison type mismatch", n->line);

    pa = lower_record_desig(n->a, &rca);
    pb = lower_record_desig(n->b, &rcb);
    r = &rec_tbl[ra];
    acc = lower_const64(1);
    for (int i = 0; i < r->nfields; i++) {
        struct rfield *f = &r->fields[i];
        int oa = f->offset ? emit_addp(pa, lower_const32(f->offset)) : pa;
        int ob = f->offset ? emit_addp(pb, lower_const32(f->offset)) : pb;
        struct val va = load_scalar(oa, f->ty);
        struct val vb = load_scalar(ob, f->ty);
        struct val eq;

        if (f->ty == TY_FLOAT) {
            eq = lower_fcmp(BOP_EQ, va.temp, vb.temp);
        } else if (f->ty == TY_STRING) {
            int args[2], c32, c64, zero;
            args[0] = va.temp;
            args[1] = vb.temp;
            c32 = emit_call_ret32("__basic_str_cmp", args, 2);
            ins = emit(IR_SEXT64);
            ins->dst = new_temp();
            ins->a = c32;
            mark_i64(ins->dst);
            c64 = ins->dst;
            zero = lower_const64(0).temp;    /* before the compare, not inline */
            ins = emit(IR_CMP64EQ);
            ins->dst = new_temp();
            ins->a = c64;
            ins->b = zero;
            eq = bool_to_int(ins->dst);
        } else {
            ins = emit(IR_CMP64EQ);
            ins->dst = new_temp();
            ins->a = va.temp;
            ins->b = vb.temp;
            eq = bool_to_int(ins->dst);
        }
        ins = emit(IR_AND64);
        ins->dst = new_temp();
        ins->a = acc.temp;
        ins->b = eq.temp;
        mark_i64(ins->dst);
        acc = (struct val){ ins->dst, TY_INT, -1 };
    }
    if (negate) {
        int zero = lower_const64(0).temp;    /* before the compare, not inline */
        ins = emit(IR_CMP64EQ);
        ins->dst = new_temp();
        ins->a = acc.temp;
        ins->b = zero;
        return bool_to_int(ins->dst);
    }
    return acc;
}

static struct val
lower_expr(struct node *n)
{
    struct ir_insn *ins;

    switch (n->kind) {
    case N_INT:
        return lower_const64(n->ival);

    case N_FLT:
        return lower_const_float(n->fval);

    case N_STR:
        return lower_str_value(n);

    case N_BUILTIN:
        return lower_builtin(n);

    case N_FIELD:
        return lower_field_read(n);

    case N_NEW:
        return lower_new(n);

    case N_CALL: {
        /* name(args) is a function call, or an array index if the name is a
           declared variable rather than a routine. */
        int vi;
        if (func_lookup(n->name)) {
            struct val r = lower_call(n);
            if (r.ty < 0)
                die("line %d: '%s' is a PROC and has no value",
                    n->line, n->name);
            if (r.ty == TY_RECORD)
                die("line %d: the record result of '%s' must go to a record "
                    "variable or be used through a field", n->line, n->name);
            /* a REF <scalar> result read in value position dereferences to its
               pointee, like a REF <scalar> variable; a reseat/arg/compare site
               reaches the pointer through lower_scalar_ptr_value instead. */
            if (r.ty == TY_REF)
                return load_scalar(r.temp, r.rec);
            return r;
        }
        vi = var_find(n->name);
        if (vi >= 0 && vars[vi].ty == TY_PROC && !vars[vi].is_array &&
            !vars[vi].is_vector) {
            /* a call through a function-pointer variable yields its result; a
               void PROC value has none, so it is only a statement. A PROC-typed
               array or vector is a dispatch table: name(index) indexes it, and
               the call is the following name(index)(args) (an N_CALLPTR). */
            if (ptype_tbl[vars[vi].rec].ret_ty < 0)
                die("line %d: a call through the procedure value '%s' has no "
                    "value; call it as a statement", n->line, n->name);
            return lower_indirect_call(n, vi);
        }
        return lower_index_read(n);
    }

    case N_CALLPTR: {
        struct val r = lower_callptr(n);
        if (r.ty < 0)
            die("line %d: this call is through a void PROC pointer and has no "
                "value; call it as a statement", n->line);
        return r;
    }

    case N_METHOD: {
        struct val r = lower_method_call(n);
        if (r.ty < 0)
            die("line %d: method '%s' is a PROC and has no value",
                n->line, n->name);
        if (r.ty == TY_RECORD)
            die("line %d: the record result of '%s' must go to a record "
                "variable or be used through a field", n->line, n->name);
        return r;
    }

    case N_ADDR: {
        /* @name : a code pointer or a data pointer. If name is a routine it is a
           procedure value (a PROC is void; an FN carries its return type). Else
           name must be a variable, and @name is a REF to it. The variable may be
           a module-scope global or a frame local; the address of a local uses
           the slot address and stays valid only while the frame lives (see the
           lifetime note in the language reference). */
        struct func_ent *f = func_lookup(n->name);
        int tys[MAX_PTYPE_PARAMS], ret;
        if (!f) {
            int vi = var_find(n->name);
            if (vi < 0)
                die("line %d: '@%s' names no routine or variable",
                    n->line, n->name);
            if (vars[vi].is_array || vars[vi].is_vector || vars[vi].is_map
                || vars[vi].is_record || vars[vi].ty == TY_PROC
                || vars[vi].ty == TY_STRING)
                die("line %d: '@%s' takes the address of a non-scalar; only INT, "
                    "FLOAT, and BYTE are addressable so far", n->line, n->name);
            if (var_is_scalar_ptr(&vars[vi]))
                die("line %d: '@%s' would make a pointer to a pointer, which is "
                    "not supported yet", n->line, n->name);
            /* A BYTE local lives in a word-sized slot (so a BYTE parameter can
               receive a full-width argument), not a byte of memory, so its
               address is not a REF BYTE. A global BYTE is true one-byte storage
               and is addressable; an INT or FLOAT local is word-wide both ways. */
            if (!vars[vi].is_global && vars[vi].ty == TY_BYTE)
                die("line %d: '@%s' takes the address of a BYTE local, whose "
                    "storage is word-sized; only a global BYTE, or an INT or "
                    "FLOAT local, is addressable", n->line, n->name);
            return (struct val){ var_ptr_addr(&vars[vi]), TY_REF, vars[vi].ty };
        }
        if (f->nparams > MAX_PTYPE_PARAMS)
            die("line %d: '@%s' has too many parameters for a procedure value",
                n->line, n->name);
        for (int i = 0; i < f->nparams; i++)
            if (f->param_ty[i] != TY_INT && f->param_ty[i] != TY_FLOAT &&
                f->param_ty[i] != TY_BYTE && f->param_ty[i] != TY_STRING)
                die("line %d: '@%s' takes a non-scalar parameter, so it has no "
                    "procedure value", n->line, n->name);
            else
                tys[i] = f->param_ty[i];
        /* an FN pointer carries its return type; a PROC value is void (-1). A
           non-scalar FN return has no function-pointer form. */
        ret = -1;
        if (f->is_fn) {
            if (f->ret_ty != TY_INT && f->ret_ty != TY_FLOAT &&
                f->ret_ty != TY_BYTE && f->ret_ty != TY_STRING)
                die("line %d: '@%s' returns a non-scalar, so it has no function "
                    "pointer", n->line, n->name);
            ret = f->ret_ty;
        }
        return (struct val){ emit_lea_sym(f->link), TY_PROC,
                             ptype_intern(f->nparams, tys, ret) };
    }

    case N_VAR: {
        int vi = var_find(n->name);
        if (vi < 0)
            die("line %d: undeclared variable '%s'", n->line, n->name);
        if (vars[vi].is_array)
            die("line %d: the array '%s' needs an index", n->line, n->name);
        if (vars[vi].is_vector)         /* a bare vector yields its handle */
            return (struct val){ var_load_ptr(&vars[vi]), TY_VECTOR, -1 };
        if (vars[vi].is_map)            /* a bare map yields its handle */
            return (struct val){ var_load_ptr(&vars[vi]), TY_MAP, -1 };
        if (var_is_scalar_ptr(&vars[vi]))
            /* a REF <scalar> reads as its pointee: dereference (load *p). The
               pointer itself is reached only where a REF is wanted (a reseat, a
               null/identity compare, a REF argument), which fetch it directly. */
            return load_scalar(var_load_ptr(&vars[vi]), vars[vi].ty);
        if (vars[vi].is_record) {
            /* a REF <record> pointer reads whole as the pointer it holds (a
               handle of its target type); an opaque-type variable likewise
               yields its handle; a transparent by-value record must be used
               through a field. */
            if (vars[vi].is_ptr)
                return (struct val){ var_load_ptr(&vars[vi]), TY_HANDLE,
                                     vars[vi].rec };
            if (!rec_tbl[vars[vi].rec].opaque)
                die("line %d: the record '%s' needs a field", n->line, n->name);
            return (struct val){ var_load_ptr(&vars[vi]), TY_HANDLE,
                                 vars[vi].rec };
        }
        if (vars[vi].ty == TY_PROC)     /* a procedure value: its code pointer */
            return (struct val){ var_load_ptr(&vars[vi]), TY_PROC,
                                 vars[vi].rec };
        if (vars[vi].is_global)         /* a scalar global: load from its symbol */
            return load_scalar(emit_lea_sym(vars[vi].gsym), vars[vi].ty);
        if (vars[vi].ty == TY_FLOAT) {
            ins = emit(IR_FLDL);
            ins->dst = new_temp();
            ins->slot = vars[vi].slot;
            ins->imm = 0;            /* double */
            mark_float(ins->dst);
            return (struct val){ ins->dst, TY_FLOAT, -1 };
        }
        if (vars[vi].ty == TY_STRING)
            return (struct val){ var_load_ptr(&vars[vi]), TY_STRING, -1 };
        /* INT reads as INT; BYTE promotes to INT (its slot holds 0..255). */
        ins = emit(IR_LDL64);
        ins->dst = new_temp();
        ins->slot = vars[vi].slot;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    }

    case N_NEG: {
        struct val a = lower_expr(n->a);
        if (a.ty == TY_FLOAT) {
            ins = emit(IR_FNEG);
            ins->dst = new_temp();
            ins->a = a.temp;
            ins->imm = 0;
            mark_float(ins->dst);
            return (struct val){ ins->dst, TY_FLOAT, -1 };
        }
        ins = emit(IR_NEG64);
        ins->dst = new_temp();
        ins->a = a.temp;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    }

    case N_NOT: {
        /* logical NOT: zero -> 1, nonzero -> 0, i.e. (a == 0). INT only. */
        struct val a = lower_expr(n->a);
        struct val z;
        if (a.ty == TY_FLOAT)
            die("line %d: NOT requires an INT operand", n->line);
        z = lower_const64(0);
        ins = emit(IR_CMP64EQ);
        ins->dst = new_temp();
        ins->a = a.temp;
        ins->b = z.temp;
        return bool_to_int(ins->dst);
    }

    case N_BNOT: {
        struct val a = lower_expr(n->a);
        struct val c;
        if (a.ty == TY_FLOAT)
            die("line %d: BNOT requires an INT operand", n->line);
        c = lower_const64(-1);
        ins = emit(IR_XOR64);
        ins->dst = new_temp();
        ins->a = a.temp;
        ins->b = c.temp;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    }

    case N_BINOP: {
        struct val a, b;
        int op, cmp, fl;

        /* AND/OR short-circuit, so their right operand must not be lowered
           eagerly: handle them before evaluating both sides. */
        if (n->op == BOP_AND)
            return lower_short_circuit(n, 1);
        if (n->op == BOP_OR)
            return lower_short_circuit(n, 0);

        /* REF pointer '=' / '<>': identity comparison (0 is null). Checked
           before the whole-record compare, since a REF pointer is not a record
           value, and before either side is lowered as a scalar. */
        if ((n->op == BOP_EQ || n->op == BOP_NE) &&
            (node_is_ptr_expr(n->a) >= 0 || node_is_ptr_expr(n->b) >= 0 ||
             node_scalar_ptr_pointee(n->a) >= 0 ||
             node_scalar_ptr_pointee(n->b) >= 0))
            return lower_ptr_eq(n, n->op == BOP_NE);

        /* whole-record '=' / '<>': a field-by-field compare, before either side
           is lowered as a scalar (a record has no scalar value). */
        if ((n->op == BOP_EQ || n->op == BOP_NE) &&
            (node_record_type(n->a) >= 0 || node_record_type(n->b) >= 0))
            return lower_record_eq(n, n->op == BOP_NE);

        a = lower_expr(n->a);
        b = lower_expr(n->b);

        /* STRING operands: '+' concatenates, the comparisons order by bytes. */
        if (a.ty == TY_STRING || b.ty == TY_STRING) {
            int args[2];
            if (a.ty != TY_STRING || b.ty != TY_STRING)
                die("line %d: a STRING cannot combine with a number here",
                    n->line);
            args[0] = a.temp;
            args[1] = b.temp;
            if (n->op == BOP_ADD)
                return (struct val){ emit_call_retptr("__basic_str_cat", args, 2),
                                     TY_STRING, -1 };
            if (is_cmp(n->op)) {
                int c32 = emit_call_ret32("__basic_str_cmp", args, 2);
                int c64, zero;
                ins = emit(IR_SEXT64);          /* widen cmp result to i64 */
                ins->dst = new_temp();
                ins->a = c32;
                mark_i64(ins->dst);
                c64 = ins->dst;
                zero = lower_const64(0).temp;
                switch (n->op) {
                case BOP_EQ: cmp = IR_CMP64EQ;  break;
                case BOP_NE: cmp = IR_CMP64NE;  break;
                case BOP_LT: cmp = IR_CMP64LTS; break;
                case BOP_LE: cmp = IR_CMP64LES; break;
                case BOP_GT: cmp = IR_CMP64GTS; break;
                default:     cmp = IR_CMP64GES; break;   /* BOP_GE */
                }
                ins = emit(cmp);
                ins->dst = new_temp();
                ins->a = c64;
                ins->b = zero;
                return bool_to_int(ins->dst);
            }
            die("line %d: that operator does not apply to a STRING", n->line);
        }

        fl = (a.ty == TY_FLOAT || b.ty == TY_FLOAT);

        /* comparisons yield an INT 0/1 */
        if (is_cmp(n->op)) {
            if (fl)
                return lower_fcmp(n->op, to_float(a), to_float(b));
            switch (n->op) {
            case BOP_EQ: cmp = IR_CMP64EQ;  break;
            case BOP_NE: cmp = IR_CMP64NE;  break;
            case BOP_LT: cmp = IR_CMP64LTS; break;
            case BOP_LE: cmp = IR_CMP64LES; break;
            case BOP_GT: cmp = IR_CMP64GTS; break;
            default:     cmp = IR_CMP64GES; break;   /* BOP_GE */
            }
            ins = emit(cmp);
            ins->dst = new_temp();
            ins->a = a.temp;
            ins->b = b.temp;
            return bool_to_int(ins->dst);
        }

        /* '/' is FLOAT division; its operands always promote to FLOAT. The
           promotions must be lowered before the IR_FDIV is emitted, or their
           instructions would land after it (operands used before defined). */
        if (n->op == BOP_SLASH) {
            int fa = to_float(a), fb = to_float(b);
            ins = emit(IR_FDIV);
            ins->dst = new_temp();
            ins->a = fa;
            ins->b = fb;
            ins->imm = 0;
            mark_float(ins->dst);
            return (struct val){ ins->dst, TY_FLOAT, -1 };
        }

        /* '^' power. INT operands use the integer helper; a FLOAT base is not
           yet supported (it needs a real pow, deferred to a later phase). */
        if (n->op == BOP_POW) {
            int args[2];
            if (fl)
                die("line %d: FLOAT '^' is not yet supported", n->line);
            args[0] = a.temp;
            args[1] = b.temp;
            return (struct val){ emit_call_ret64("__basic_ipow", args, 2), TY_INT, -1 };
        }

        /* + - * promote to FLOAT when either operand is FLOAT. As with '/', the
           promotions are lowered into locals before the float op is emitted. */
        if (fl) {
            int fa, fb;
            switch (n->op) {
            case BOP_ADD: op = IR_FADD; break;
            case BOP_SUB: op = IR_FSUB; break;
            case BOP_MUL: op = IR_FMUL; break;
            default:
                die("line %d: that operator requires INT operands", n->line);
                op = IR_FADD;
            }
            fa = to_float(a);
            fb = to_float(b);
            ins = emit(op);
            ins->dst = new_temp();
            ins->a = fa;
            ins->b = fb;
            ins->imm = 0;
            mark_float(ins->dst);
            return (struct val){ ins->dst, TY_FLOAT, -1 };
        }

        switch (n->op) {
        case BOP_ADD:  op = IR_ADD64;  break;
        case BOP_SUB:  op = IR_SUB64;  break;
        case BOP_MUL:  op = IR_MUL64;  break;
        case BOP_DIV:  op = IR_DIVS64; break;
        case BOP_MOD:  op = IR_MODS64; break;
        case BOP_BAND: op = IR_AND64;  break;
        case BOP_BOR:  op = IR_OR64;   break;
        case BOP_BXOR: op = IR_XOR64;  break;
        case BOP_SHL:  op = IR_SHL64;  break;
        case BOP_SHR:  op = IR_SHRS64; break;   /* arithmetic shift, keeps sign */
        default:       die("lower: bad binop %d", n->op); op = IR_ADD64;
        }
        ins = emit(op);
        ins->dst = new_temp();
        ins->a = a.temp;
        ins->b = b.temp;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    }

    default:
        die("lower: unexpected expression node %d", n->kind);
        return (struct val){ 0, TY_INT, -1 };   /* not reached */
    }
}

/* Lower `a AND b` / `a OR b` with short-circuit evaluation, yielding an INT 0/1.
   The right operand is evaluated only when the left does not settle the result:
   a falsy left settles AND (to 0), a truthy left settles OR (to 1). */
static struct val
lower_short_circuit(struct node *n, int is_and)
{
    int slot = alloc_slot(8);
    int lshort = new_label();
    int lend = new_label();
    struct val a, b;
    int ta, tb;
    struct val tb64, settled;
    struct ir_insn *ins;

    a = lower_expr(n->a);
    ta = truth_i32(a.temp);
    if (is_and)
        emit_bz(ta, lshort);    /* left falsy: AND result is 0 */
    else
        emit_bnz(ta, lshort);   /* left truthy: OR result is 1 */

    /* left did not settle it: result is the truthiness of the right operand */
    b = lower_expr(n->b);
    tb = truth_i32(b.temp);
    tb64 = bool_to_int(tb);
    ins = emit(IR_STL64);
    ins->slot = slot;
    ins->a = tb64.temp;
    emit_jmp(lend);

    emit_label(lshort);
    settled = lower_const64(is_and ? 0 : 1);
    ins = emit(IR_STL64);
    ins->slot = slot;
    ins->a = settled.temp;

    emit_label(lend);
    ins = emit(IR_LDL64);
    ins->dst = new_temp();
    ins->slot = slot;
    mark_i64(ins->dst);
    return (struct val){ ins->dst, TY_INT, -1 };
}

/* ---- calls ---- */

/* Emit a void/int call, with each argument's width chosen by emit_args. */
static void
emit_call(const char *name, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_CALL);
    ins->dst = new_temp();
    ins->sym = arena_strdup(lower_arena, name);
    ins->nargs = nargs;
    /* These are statement-position calls (PRINT seams, PROC calls, exit): the
       callee returns no value and the dst temp is never read.  Marking the call
       void keeps a strictly typed backend (WASM) from declaring the seam as a
       value-returning import, which would clash with its void definition in the
       runtime.  On register backends the flag only drops an unused result. */
    ins->call_void = 1;
}

/* Emit a void indirect call through the code pointer in temp `fptr` (IR_CALLI
   with the target in operand a), used to call a procedure value. A procedure
   type has no return, so the call is void. */
static void
emit_calli_void(int fptr, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_CALLI);
    ins->dst = new_temp();
    ins->a = fptr;
    ins->nargs = nargs;
    ins->call_void = 1;
}

/* Value-returning indirect calls through a function pointer, mirroring the
   direct emit_call_ret* helpers but taking the code pointer in ins->a. */
static int
emit_calli_ret64(int fptr, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_CALLI64);
    ins->dst = new_temp();
    ins->a = fptr;
    ins->nargs = nargs;
    mark_i64(ins->dst);
    return ins->dst;
}

static int
emit_calli_retptr(int fptr, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(BAS_LP64 ? IR_CALLI64 : IR_CALLI);
    ins->dst = new_temp();
    ins->a = fptr;
    ins->nargs = nargs;
    mark_ptr(ins->dst);
    return ins->dst;
}

static int
emit_calli_retf(int fptr, int *args, int nargs)
{
    struct ir_insn *ins;

    emit_args(args, nargs);
    ins = emit(IR_FCALLI);
    ins->dst = new_temp();
    ins->a = fptr;
    ins->nargs = nargs;
    ins->imm = 0;                    /* double */
    mark_float(ins->dst);
    return ins->dst;
}

/* Marshal an argument chain against a procedure signature and call the code
   pointer `fptr` indirectly. ptype indexes the signature in ptype_tbl; `what`
   names the callee for diagnostics. Returns the result for an FN pointer, or
   {0, -1, -1} for a void PROC value. The code pointer is loaded by the caller,
   so this serves both a PROC/FN-pointer variable and a dispatch-table element. */
static struct val
lower_indirect_call_fp(struct node *args, int fptr, int ptype,
                       const char *what, int line)
{
    struct proc_type *pt = &ptype_tbl[ptype];
    int argv[MAX_PTYPE_PARAMS];
    int nargs = 0;

    for (struct node *a = args; a; a = a->next) {
        struct val v;
        if (nargs >= pt->nparams)
            die("line %d: too many arguments in the call through %s", line, what);
        v = lower_expr(a);
        if (pt->param_ty[nargs] == TY_FLOAT) {
            if (v.ty == TY_STRING || v.ty == TY_PROC)
                die("line %d: argument %d through %s must be a number",
                    line, nargs + 1, what);
            argv[nargs] = to_float(v);
        } else if (pt->param_ty[nargs] == TY_STRING) {
            if (v.ty != TY_STRING)
                die("line %d: argument %d through %s must be a STRING",
                    line, nargs + 1, what);
            argv[nargs] = v.temp;
        } else {                                /* INT or BYTE */
            if (v.ty != TY_INT && v.ty != TY_BYTE)
                die("line %d: argument %d through %s must be an integer",
                    line, nargs + 1, what);
            argv[nargs] = v.temp;
        }
        nargs++;
    }
    if (nargs != pt->nparams)
        die("line %d: too few arguments in the call through %s", line, what);
    if (pt->ret_ty < 0) {
        emit_calli_void(fptr, argv, nargs);
        return (struct val){ 0, -1, -1 };       /* a void PROC value */
    }
    if (pt->ret_ty == TY_FLOAT)
        return (struct val){ emit_calli_retf(fptr, argv, nargs), TY_FLOAT, -1 };
    if (pt->ret_ty == TY_STRING)
        return (struct val){ emit_calli_retptr(fptr, argv, nargs), TY_STRING, -1 };
    return (struct val){ emit_calli_ret64(fptr, argv, nargs), TY_INT, -1 };
}

/* Lower a call through a procedure value or function pointer: `n` is an N_CALL
   whose name is a PROC(...)- or FN(...)-typed variable. */
static struct val
lower_indirect_call(struct node *n, int vi)
{
    char what[80];
    snprintf(what, sizeof(what), "'%s'", n->name);
    return lower_indirect_call_fp(n->a, var_load_ptr(&vars[vi]), vars[vi].rec,
                                  what, n->line);
}

/* Lower an N_CALLPTR: a call through a code pointer that is itself an
   expression, e.g. a dispatch-table element ops(k)(x). The callee (n->a) is
   lowered to a PROC/FN-pointer value; its arguments (n->b) are called through
   it. */
static struct val
lower_callptr(struct node *n)
{
    struct val callee = lower_expr(n->a);

    if (callee.ty != TY_PROC)
        die("line %d: this value is not a PROC or FN pointer, so it cannot be "
            "called", n->line);
    return lower_indirect_call_fp(n->b, callee.temp, callee.rec,
                                  "a function pointer", n->line);
}

/* Lower a PROC or FN call. Each argument is coerced to its parameter's type
   (an INT promotes to a FLOAT parameter; a FLOAT into an integer parameter is
   an error). The result value carries the FN's return type, or ty = -1 for a
   PROC (which has no value). */
/* Emit a call to a resolved routine f, lowering the argument chain `arglist`
   against its parameters. Shared by a plain call and a method call (whose
   receiver is prepended to arglist as a record REF argument). name and line are
   for diagnostics. */
static struct val
lower_call_resolved(struct func_ent *f, struct node *arglist,
                    const char *name, int line)
{
    int args[MAX_PARAMS];
    int nargs = 0;

    for (struct node *a = arglist; a; a = a->next) {
        struct val v;
        if (nargs >= f->nparams)
            die("line %d: too many arguments to '%s'", line, name);
        if (f->param_ty[nargs] == TY_RECORD) {
            /* a record argument passes by reference: its address */
            args[nargs] = record_arg_addr(a, f->param_rec[nargs], line);
            nargs++;
            continue;
        }
        if (f->param_ty[nargs] == TY_REF) {
            /* a REF <scalar> parameter: pass the pointer, not the pointee.
               param_rec holds the pointee's scalar TY_*. */
            args[nargs] = lower_scalar_ptr_value(a, f->param_rec[nargs], line);
            nargs++;
            continue;
        }
        v = lower_expr(a);
        if (f->param_ty[nargs] == TY_STRING) {
            if (v.ty != TY_STRING)
                die("line %d: argument %d of '%s' must be a STRING",
                    line, nargs + 1, name);
            args[nargs] = v.temp;               /* 32-bit handle */
        } else if (f->param_ty[nargs] == TY_HANDLE) {
            if (v.ty != TY_HANDLE)
                die("line %d: argument %d of '%s' must be a handle (an opaque "
                    "TYPE value)", line, nargs + 1, name);
            if (v.rec != f->param_rec[nargs])
                die("line %d: argument %d of '%s' is a %s handle but the "
                    "parameter is a %s handle", line, nargs + 1, name,
                    handle_type_name(v.rec),
                    handle_type_name(f->param_rec[nargs]));
            args[nargs] = v.temp;               /* opaque handle, pointer-width */
        } else if (f->param_ty[nargs] == TY_VECTOR) {
            if (v.ty != TY_VECTOR)
                die("line %d: argument %d of '%s' must be a vector",
                    line, nargs + 1, name);
            args[nargs] = v.temp;               /* vector handle, pointer-width */
        } else if (f->param_ty[nargs] == TY_MAP) {
            int avi = a->kind == N_VAR ? var_find(a->name) : -1;
            if (v.ty != TY_MAP)
                die("line %d: argument %d of '%s' must be a map",
                    line, nargs + 1, name);
            if (avi >= 0 && vars[avi].is_map &&
                (vars[avi].map_keykind != f->param_mapkey[nargs] ||
                 vars[avi].map_valty != f->param_mapval[nargs]))
                die("line %d: argument %d of '%s' is a map of a different key "
                    "or value type", line, nargs + 1, name);
            args[nargs] = v.temp;               /* map handle, pointer-width */
        } else if (f->param_ty[nargs] == TY_PROC) {
            if (v.ty != TY_PROC)
                die("line %d: argument %d of '%s' must be a procedure value",
                    line, nargs + 1, name);
            if (v.rec != f->param_rec[nargs])
                die("line %d: argument %d of '%s' is a procedure value of a "
                    "different signature", line, nargs + 1, name);
            args[nargs] = v.temp;               /* code pointer, pointer-width */
        } else if (f->param_ty[nargs] == TY_FLOAT) {
            if (v.ty == TY_STRING)
                die("line %d: argument %d of '%s' is a STRING but the parameter "
                    "is FLOAT", line, nargs + 1, name);
            args[nargs] = to_float(v);          /* promote INT, pass FLOAT */
        } else {
            if (v.ty != TY_INT && v.ty != TY_BYTE)
                die("line %d: argument %d of '%s' does not match the integer "
                    "parameter", line, nargs + 1, name);
            /* a foreign i32 parameter takes a 32-bit arg; a native INT stays i64 */
            args[nargs] = f->param_i32[nargs] ? as_i32(v) : v.temp;
        }
        nargs++;
    }
    if (nargs != f->nparams)
        die("line %d: too few arguments to '%s'", line, name);

    if (!f->is_fn) {
        emit_call(f->link, args, nargs);
        return (struct val){ 0, -1, -1 };           /* PROC: no value */
    }
    if (f->ret_ty == TY_RECORD) {
        /* a by-value record return: allocate the destination here and pass its
           address as the hidden first (sret) argument. The callee fills it and
           returns the pointer, so the call yields an addressable record. */
        int dslot = alloc_slot(rec_tbl[f->ret_rec].size);
        int ca[MAX_PARAMS + 1];
        int i, r;
        ca[0] = emit_adl(dslot);
        for (i = 0; i < nargs; i++)
            ca[i + 1] = args[i];
        r = emit_call_retptr(f->link, ca, nargs + 1);
        return (struct val){ r, TY_RECORD, f->ret_rec };
    }
    if (f->ret_ty == TY_REF)
        return (struct val){ emit_call_retptr(f->link, args, nargs), TY_REF,
                             f->ret_rec };   /* a scalar pointer; pointee in rec */
    if (f->ret_ty == TY_FLOAT)
        return (struct val){ emit_call_retf(f->link, args, nargs), TY_FLOAT, -1 };
    if (f->ret_ty == TY_STRING)
        return (struct val){ emit_call_retptr(f->link, args, nargs), TY_STRING, -1 };
    if (f->ret_ty == TY_HANDLE)
        return (struct val){ emit_call_retptr(f->link, args, nargs), TY_HANDLE,
                             f->ret_rec };
    if (f->ret_ty == TY_VECTOR)
        return (struct val){ emit_call_retptr(f->link, args, nargs), TY_VECTOR,
                             -1 };
    /* INT or BYTE result: BYTE promotes to INT at the call site. A foreign i32
       result is read as a 32-bit value and sign-extended to INT. */
    if (f->ret_i32)
        return int_from_i32(emit_call_ret32(f->link, args, nargs));
    return (struct val){ emit_call_ret64(f->link, args, nargs), TY_INT, -1 };
}

static struct val
lower_call(struct node *n)
{
    struct func_ent *f = func_lookup(n->name);

    if (!f)
        die("line %d: call to undefined routine '%s'", n->line, n->name);
    return lower_call_resolved(f, n->a, n->name, n->line);
}

/* Find a method named `name` on record type `rrec`, searching the type and its
   embedded types (transitively), so a method of an embedded type is callable on
   the outer record. Returns the func_ent, or NULL. */
static struct func_ent *
method_lookup(int rrec, const char *name)
{
    for (int i = 0; i < nfunc; i++)
        if (func_tbl[i].recv_rec >= 0 &&
            strcmp(func_tbl[i].name, name) == 0 &&
            embed_offset(rrec, func_tbl[i].recv_rec) >= 0)
            return &func_tbl[i];
    return NULL;
}

/* Lower a method call recv.name(args): the receiver passes by reference as the
   first argument (adjusted to the method's receiver type when it is embedded),
   then the explicit arguments. Reuses the call machinery by prepending the
   receiver node to the argument list. */
static struct val
lower_method_call(struct node *n)
{
    int rrec = node_record_type(n->a);
    struct func_ent *f;
    struct node *recv = n->a, *oldnext;
    struct val r;

    if (rrec < 0)
        die("line %d: '.%s(...)' is called on something that is not a record",
            n->line, n->name);
    f = method_lookup(rrec, n->name);
    if (!f)
        die("line %d: record '%s' has no method '%s'",
            n->line, rec_tbl[rrec].name, n->name);
    oldnext = recv->next;
    recv->next = n->b;                  /* receiver, then the explicit args */
    r = lower_call_resolved(f, recv, n->name, n->line);
    recv->next = oldnext;
    return r;
}

/* Count the arguments on a builtin's argument chain. */
static int
arg_count(struct node *a)
{
    int n = 0;
    for (; a; a = a->next)
        n++;
    return n;
}

/* Truncate an INT value to a 32-bit temp, for a C helper that takes an int
   count or index (keeps builtin argument layout uniformly word-sized). */
static int
as_i32(struct val v)
{
    struct ir_insn *ins = emit(IR_TRUNC64);
    ins->dst = new_temp();
    ins->a = v.temp;
    return ins->dst;
}

/* Widen a 32-bit helper result (a length, code, or index) to an INT. */
static struct val
int_from_i32(int c32)
{
    struct ir_insn *ins = emit(IR_SEXT64);
    ins->dst = new_temp();
    ins->a = c32;
    mark_i64(ins->dst);
    return (struct val){ ins->dst, TY_INT, -1 };
}

/* A string argument of a builtin; errors if the argument is not a STRING. */
static int
str_arg(struct node *a, int bf)
{
    struct val v = lower_expr(a);
    if (v.ty != TY_STRING)
        die("line %d: this built-in needs a STRING argument", a->line);
    (void)bf;
    return v.temp;
}

/* An integer argument of a builtin, truncated to 32 bits for the helper. */
static int
int_arg(struct node *a)
{
    struct val v = lower_expr(a);
    if (v.ty != TY_INT && v.ty != TY_BYTE)
        die("line %d: this built-in needs an integer argument", a->line);
    return as_i32(v);
}

/* An integer argument kept at full 64-bit width, for a helper that takes a
   long long (HEX$, BIN$, ZERO$). */
static int
int_arg64(struct node *a)
{
    struct val v = lower_expr(a);
    if (v.ty != TY_INT && v.ty != TY_BYTE)
        die("line %d: this built-in needs an integer argument", a->line);
    return v.temp;
}

/* Lower a built-in function call (the string library). */
static struct val
lower_builtin(struct node *n)
{
    int nargs = arg_count(n->a);
    int args[3];

    switch (n->op) {
    case BF_LEN:
        if (nargs != 1) die("line %d: LEN takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return int_from_i32(emit_call_ret32("__basic_str_len", args, 1));

    case BF_COUNT: {
        int vi, h;
        if (nargs != 1 || !n->a || n->a->kind != N_VAR)
            die("line %d: COUNT takes one vector or map", n->line);
        vi = var_find(n->a->name);
        if (vi < 0 || (!vars[vi].is_vector && !vars[vi].is_map))
            die("line %d: COUNT needs a vector or map", n->line);
        h = var_load_ptr(&vars[vi]);
        return int_from_i32(emit_call_ret32(vars[vi].is_map
                                            ? "__basic_map_count"
                                            : "__basic_vec_count", &h, 1));
    }

    case BF_HASKEY: {
        int vi, args[2];
        struct val k;
        struct var *v;
        if (nargs != 2 || !n->a || n->a->kind != N_VAR)
            die("line %d: HASKEY takes a map and a key", n->line);
        vi = var_find(n->a->name);
        if (vi < 0 || !vars[vi].is_map)
            die("line %d: HASKEY needs a map", n->line);
        v = &vars[vi];
        args[0] = var_load_ptr(v);
        k = lower_expr(n->a->next);
        args[1] = k.temp;
        if (v->map_keykind == 1) {
            if (k.ty != TY_STRING)
                die("line %d: this map's key is a STRING", n->line);
            return int_from_i32(emit_call_ret32("__basic_map_has_s", args, 2));
        }
        if (k.ty != TY_INT && k.ty != TY_BYTE)
            die("line %d: this map's key is an INT", n->line);
        return int_from_i32(emit_call_ret32("__basic_map_has_i", args, 2));
    }

    case BF_ASC:
        if (nargs != 1) die("line %d: ASC takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return int_from_i32(emit_call_ret32("__basic_asc", args, 1));

    case BF_INSTR:
        if (nargs != 2) die("line %d: INSTR takes two arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = str_arg(n->a->next, n->op);
        return int_from_i32(emit_call_ret32("__basic_instr", args, 2));

    case BF_CHR:
        if (nargs != 1) die("line %d: CHR$ takes one argument", n->line);
        args[0] = int_arg(n->a);
        return (struct val){ emit_call_retptr("__basic_chr", args, 1), TY_STRING, -1 };

    case BF_STR: {
        struct val x;
        if (nargs != 1) die("line %d: STR$ takes one argument", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING)
            die("line %d: STR$ needs a number", n->line);
        if (x.ty == TY_FLOAT) {
            args[0] = x.temp;
            return (struct val){ emit_call_retptr("__basic_str_from_float",
                                                 args, 1), TY_STRING, -1 };
        }
        args[0] = x.temp;               /* i64, passed as ARG64 */
        return (struct val){ emit_call_retptr("__basic_str_from_int",
                                             args, 1), TY_STRING, -1 };
    }

    case BF_LEFT:
        if (nargs != 2) die("line %d: LEFT$ takes two arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_left", args, 2),
                             TY_STRING, -1 };

    case BF_RIGHT:
        if (nargs != 2) die("line %d: RIGHT$ takes two arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_right", args, 2),
                             TY_STRING, -1 };

    case BF_MID:
        if (nargs != 2 && nargs != 3)
            die("line %d: MID$ takes two or three arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = int_arg(n->a->next);
        if (nargs == 3)
            args[2] = int_arg(n->a->next->next);
        else
            args[2] = as_i32(lower_const64(-1));   /* -1 = to end of string */
        return (struct val){ emit_call_retptr("__basic_mid", args, 3),
                             TY_STRING, -1 };

    case BF_UCASE:
        if (nargs != 1) die("line %d: UCASE$ takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return (struct val){ emit_call_retptr("__basic_ucase", args, 1),
                             TY_STRING, -1 };

    case BF_LCASE:
        if (nargs != 1) die("line %d: LCASE$ takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return (struct val){ emit_call_retptr("__basic_lcase", args, 1),
                             TY_STRING, -1 };

    case BF_ABS: {
        struct val x;
        if (nargs != 1) die("line %d: ABS takes one argument", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: ABS needs a number", n->line);
        if (x.ty == TY_FLOAT) {
            args[0] = x.temp;
            return bits_to_float(emit_call_ret64("__basic_fabs_bits", args, 1));
        }
        args[0] = x.temp;
        return (struct val){ emit_call_ret64("__basic_iabs", args, 1), TY_INT, -1 };
    }

    case BF_SGN: {
        struct val x;
        if (nargs != 1) die("line %d: SGN takes one argument", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: SGN needs a number", n->line);
        args[0] = x.temp;
        if (x.ty == TY_FLOAT)
            return (struct val){ emit_call_ret64("__basic_fsgn", args, 1),
                                 TY_INT, -1 };
        return (struct val){ emit_call_ret64("__basic_isgn", args, 1), TY_INT, -1 };
    }

    case BF_MIN:
    case BF_MAX: {
        struct val a, b;
        int is_max = (n->op == BF_MAX);
        if (nargs != 2)
            die("line %d: %s takes two arguments", n->line,
                is_max ? "MAX" : "MIN");
        a = lower_expr(n->a);
        b = lower_expr(n->a->next);
        if (a.ty == TY_STRING || b.ty == TY_STRING)
            die("line %d: %s needs numbers", n->line, is_max ? "MAX" : "MIN");
        if (a.ty == TY_FLOAT || b.ty == TY_FLOAT) {
            args[0] = to_float(a);
            args[1] = to_float(b);
            return bits_to_float(emit_call_ret64(
                is_max ? "__basic_fmax_bits" : "__basic_fmin_bits", args, 2));
        }
        args[0] = a.temp;
        args[1] = b.temp;
        return (struct val){ emit_call_ret64(
            is_max ? "__basic_imax" : "__basic_imin", args, 2), TY_INT, -1 };
    }

    case BF_CLAMP: {
        struct val x, lo, hi;
        if (nargs != 3) die("line %d: CLAMP takes three arguments", n->line);
        x = lower_expr(n->a);
        lo = lower_expr(n->a->next);
        hi = lower_expr(n->a->next->next);
        if (x.ty == TY_STRING || lo.ty == TY_STRING || hi.ty == TY_STRING)
            die("line %d: CLAMP needs numbers", n->line);
        if (x.ty == TY_FLOAT || lo.ty == TY_FLOAT || hi.ty == TY_FLOAT) {
            args[0] = to_float(x);
            args[1] = to_float(lo);
            args[2] = to_float(hi);
            return bits_to_float(
                emit_call_ret64("__basic_fclamp_bits", args, 3));
        }
        args[0] = x.temp;
        args[1] = lo.temp;
        args[2] = hi.temp;
        return (struct val){ emit_call_ret64("__basic_iclamp", args, 3),
                             TY_INT, -1 };
    }

    case BF_INT: {
        struct val x;
        if (nargs != 1) die("line %d: INT takes one argument", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: INT needs a number", n->line);
        if (x.ty != TY_FLOAT)
            return (struct val){ x.temp, TY_INT, -1 };   /* already integral */
        args[0] = x.temp;
        return (struct val){ emit_call_ret64("__basic_ftoi", args, 1), TY_INT, -1 };
    }

    case BF_FLOAT: {
        struct val x;
        if (nargs != 1) die("line %d: FLOAT takes one argument", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: FLOAT needs a number", n->line);
        return (struct val){ to_float(x), TY_FLOAT, -1 };
    }

    case BF_FLOOR:
    case BF_CEIL:
    case BF_ROUND: {
        struct val x;
        const char *name = n->op == BF_FLOOR ? "__basic_floor"
                         : n->op == BF_CEIL  ? "__basic_ceil"
                                             : "__basic_round";
        const char *who = n->op == BF_FLOOR ? "FLOOR"
                        : n->op == BF_CEIL  ? "CEIL" : "ROUND";
        if (nargs != 1) die("line %d: %s takes one argument", n->line, who);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: %s needs a number", n->line, who);
        if (x.ty != TY_FLOAT)
            return (struct val){ x.temp, TY_INT, -1 };   /* already integral */
        args[0] = x.temp;
        return (struct val){ emit_call_ret64(name, args, 1), TY_INT, -1 };
    }

    case BF_LERP: {
        struct val a, b, t;
        if (nargs != 3) die("line %d: LERP takes three arguments", n->line);
        a = lower_expr(n->a);
        b = lower_expr(n->a->next);
        t = lower_expr(n->a->next->next);
        if (a.ty == TY_STRING || b.ty == TY_STRING || t.ty == TY_STRING)
            die("line %d: LERP needs numbers", n->line);
        args[0] = to_float(a);
        args[1] = to_float(b);
        args[2] = to_float(t);
        return bits_to_float(emit_call_ret64("__basic_lerp_bits", args, 3));
    }

    case BF_SQR: case BF_SIN: case BF_COS: case BF_TAN:
    case BF_ATN: case BF_SIND: case BF_COSD: case BF_TAND:
    case BF_LOG: case BF_EXP: {
        struct val x;
        const char *name;
        const char *who;
        switch (n->op) {
        case BF_SQR:  name = "__basic_sqr_bits";  who = "SQR";  break;
        case BF_SIN:  name = "__basic_sin_bits";  who = "SIN";  break;
        case BF_COS:  name = "__basic_cos_bits";  who = "COS";  break;
        case BF_TAN:  name = "__basic_tan_bits";  who = "TAN";  break;
        case BF_ATN:  name = "__basic_atn_bits";  who = "ATN";  break;
        case BF_SIND: name = "__basic_sind_bits"; who = "SIND"; break;
        case BF_COSD: name = "__basic_cosd_bits"; who = "COSD"; break;
        case BF_TAND: name = "__basic_tand_bits"; who = "TAND"; break;
        case BF_LOG:  name = "__basic_log_bits";  who = "LOG";  break;
        default:      name = "__basic_exp_bits";  who = "EXP";  break;
        }
        if (nargs != 1) die("line %d: %s takes one argument", n->line, who);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: %s needs a number", n->line, who);
        args[0] = to_float(x);
        return bits_to_float(emit_call_ret64(name, args, 1));
    }

    case BF_ATN2: {
        struct val y, x;
        if (nargs != 2) die("line %d: ATN2 takes two arguments", n->line);
        y = lower_expr(n->a);
        x = lower_expr(n->a->next);
        if (y.ty == TY_STRING || x.ty == TY_STRING)
            die("line %d: ATN2 needs numbers", n->line);
        args[0] = to_float(y);
        args[1] = to_float(x);
        return bits_to_float(emit_call_ret64("__basic_atn2_bits", args, 2));
    }

    case BF_VAL:
        if (nargs != 1) die("line %d: VAL takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return bits_to_float(emit_call_ret64("__basic_val_bits", args, 1));

    case BF_VALINT:
        if (nargs != 1) die("line %d: VALINT takes one argument", n->line);
        args[0] = str_arg(n->a, n->op);
        return (struct val){ emit_call_ret64("__basic_valint", args, 1),
                             TY_INT, -1 };

    case BF_SPACE:
        if (nargs != 1) die("line %d: SPACE$ takes one argument", n->line);
        args[0] = int_arg(n->a);
        return (struct val){ emit_call_retptr("__basic_space", args, 1),
                             TY_STRING, -1 };

    case BF_STRING:
        if (nargs != 2) die("line %d: STRING$ takes two arguments", n->line);
        args[0] = int_arg(n->a);
        args[1] = str_arg(n->a->next, n->op);
        return (struct val){ emit_call_retptr("__basic_string", args, 2),
                             TY_STRING, -1 };

    case BF_HEX:
        if (nargs != 1) die("line %d: HEX$ takes one argument", n->line);
        args[0] = int_arg64(n->a);
        return (struct val){ emit_call_retptr("__basic_hex", args, 1),
                             TY_STRING, -1 };

    case BF_BIN:
        if (nargs != 1) die("line %d: BIN$ takes one argument", n->line);
        args[0] = int_arg64(n->a);
        return (struct val){ emit_call_retptr("__basic_bin", args, 1),
                             TY_STRING, -1 };

    case BF_FIX: {
        struct val x;
        if (nargs != 2) die("line %d: FIX$ takes two arguments", n->line);
        x = lower_expr(n->a);
        if (x.ty == TY_STRING) die("line %d: FIX$ needs a number", n->line);
        args[0] = to_float(x);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_fix", args, 2),
                             TY_STRING, -1 };
    }

    case BF_ZERO:
        if (nargs != 2) die("line %d: ZERO$ takes two arguments", n->line);
        args[0] = int_arg64(n->a);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_zero", args, 2),
                             TY_STRING, -1 };

    case BF_RJUST:
        if (nargs != 2) die("line %d: RJUST$ takes two arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_rjust", args, 2),
                             TY_STRING, -1 };

    case BF_LJUST:
        if (nargs != 2) die("line %d: LJUST$ takes two arguments", n->line);
        args[0] = str_arg(n->a, n->op);
        args[1] = int_arg(n->a->next);
        return (struct val){ emit_call_retptr("__basic_ljust", args, 2),
                             TY_STRING, -1 };

    case BF_RND:
        if (nargs != 0) die("line %d: RND takes no arguments", n->line);
        return bits_to_float(emit_call_ret64("__basic_rnd_bits", args, 0));

    case BF_TIME:
        if (nargs != 0) die("line %d: TIME takes no arguments", n->line);
        return bits_to_float(emit_call_ret64("__basic_time_bits", args, 0));

    case BF_SEED:
        if (nargs != 1) die("line %d: SEED takes one argument", n->line);
        args[0] = int_arg64(n->a);
        return (struct val){ emit_call_ret64("__basic_seed", args, 1), TY_INT, -1 };

    default:
        die("lower: unknown builtin %d", n->op);
        return (struct val){ 0, TY_INT, -1 };
    }
}

/* ---- aggregate element load/store ---- */

/* Load a scalar of type ety from a computed address. */
static struct val
load_scalar(int addr, int ety)
{
    struct ir_insn *ins;

    switch (ety) {
    case TY_INT:
        ins = emit(IR_LD64);
        ins->dst = new_temp();
        ins->a = addr;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    case TY_BYTE: {
        int b;
        ins = emit(IR_LB);                  /* zero-extended byte -> i32 */
        ins->dst = new_temp();
        ins->a = addr;
        b = ins->dst;
        ins = emit(IR_ZEXT64);              /* promote 0..255 to INT */
        ins->dst = new_temp();
        ins->a = b;
        mark_i64(ins->dst);
        return (struct val){ ins->dst, TY_INT, -1 };
    }
    case TY_FLOAT:
        ins = emit(IR_FLD);
        ins->dst = new_temp();
        ins->a = addr;
        ins->imm = 0;
        mark_float(ins->dst);
        return (struct val){ ins->dst, TY_FLOAT, -1 };
    default:                                /* TY_STRING: a pointer-width handle */
        ins = emit(BAS_LP64 ? IR_LD64 : IR_LW);
        ins->dst = new_temp();
        ins->a = addr;
        mark_ptr(ins->dst);
        return (struct val){ ins->dst, TY_STRING, -1 };
    }
}

/* Store val (type-coerced to ety) to a computed address. `what` names the
   destination for diagnostics. */
static void
store_scalar(int addr, int ety, struct val v, int line, const char *what)
{
    struct ir_insn *ins;

    switch (ety) {
    case TY_INT:
        if (v.ty != TY_INT && v.ty != TY_BYTE)
            die("line %d: wrong value type for %s", line, what);
        ins = emit(IR_ST64);
        ins->a = addr;
        ins->b = v.temp;
        break;
    case TY_BYTE: {
        int i32;
        if (v.ty != TY_INT && v.ty != TY_BYTE)
            die("line %d: wrong value type for %s", line, what);
        i32 = as_i32(v);                    /* IR_SB keeps the low byte */
        ins = emit(IR_SB);
        ins->a = addr;
        ins->b = i32;
        break;
    }
    case TY_FLOAT: {
        int fv;
        if (v.ty == TY_STRING)
            die("line %d: wrong value type for %s", line, what);
        fv = to_float(v);
        ins = emit(IR_FSD);
        ins->a = addr;
        ins->b = fv;
        ins->imm = 0;
        break;
    }
    default:                                /* TY_STRING: a pointer-width handle */
        if (v.ty != TY_STRING)
            die("line %d: %s needs a STRING value", line, what);
        ins = emit(BAS_LP64 ? IR_ST64 : IR_SW);
        ins->a = addr;
        ins->b = v.temp;
        break;
    }
}

/* Find a module-scope global by its assembler symbol, for attaching a DIM
   initializer image to the blob place_var just emitted. */
static struct ir_global *
find_global(const char *sym)
{
    for (struct ir_global *g = cur_prog->globals; g; g = g->next)
        if (strcmp(g->name, sym) == 0)
            return g;
    return NULL;
}

/* A DIM initializer (INT/BYTE scalar or array). The parser folded each value to
   an N_INT and chained them on n->b, row-major for an array. A module-scope
   global gets a baked data image (an ir_init chunk list over the blob); a local
   gets a run of stores, emitted after its zero-fill so they are not wiped. An
   array element is esz bytes (1 for BYTE, 8 for INT); a scalar sits in an
   8-byte slot. Fewer values than the array holds leaves the rest zero; more is
   an error, caught in parse count terms here. */
static void
lower_dim_init(struct node *n, struct var *v)
{
    int esz = v->is_array ? v->elem_size : 8;
    int count = 1, given = 0;
    struct node *e;

    if (v->ty != TY_INT && v->ty != TY_BYTE)
        die("line %d: only INT and BYTE variables take an initializer", n->line);
    if (v->is_array)
        for (int i = 0; i < v->ndims; i++)
            count *= v->dims[i];
    for (e = n->b; e; e = e->next)
        given++;
    if (given > count)
        die("line %d: %d initializer values for %d element(s)",
            n->line, given, count);

    if (v->is_global) {
        struct ir_global *g = find_global(v->gsym);
        struct ir_init **tail = &g->inits;
        int i = 0;
        for (e = n->b; e; e = e->next, i++) {
            struct ir_init *pc = arena_zalloc(lower_arena, sizeof(*pc));
            pc->offset = i * esz;
            pc->size = esz;
            pc->ival = v->ty == TY_BYTE ? (e->ival & 0xff) : e->ival;
            *tail = pc;
            tail = &pc->next;
        }
    } else {
        int base = var_ptr_addr(v);
        int i = 0;
        for (e = n->b; e; e = e->next, i++) {
            int addr = i ? emit_addp(base, lower_const32(i * esz)) : base;
            struct val val = lower_const64(v->ty == TY_BYTE
                                           ? (e->ival & 0xff) : e->ival);
            val.ty = v->ty;
            store_scalar(addr, v->ty, val, n->line, "the initializer");
        }
    }
}

/* ---- arrays ---- */

/* Emit a range check on a fixed array's subscript: fault unless 0 <= idx < dim.
   The single unsigned compare (idx >=u dim) catches a negative index too, since
   a negative value is a large unsigned one. dimc is the bound, already a temp. */
static void
emit_bounds_check(int idx32, int dimc)
{
    struct ir_insn *ins;
    int oob, lok;

    ins = emit(IR_CMPGEU);
    ins->dst = new_temp();
    ins->a = idx32;
    ins->b = dimc;
    oob = ins->dst;

    lok = new_label();
    emit_bz(oob, lok);                  /* in range: skip the trap */
    emit_call("__basic_arr_oob", NULL, 0);  /* reports and exits, no return */
    emit_label(lok);
}

/* The address (32-bit) of array element v(indices...). The row-major linear
   index and the byte offset are computed with 32-bit address arithmetic. When
   rcheck is set (the $CHECK BOUNDS state at the subscript), each index is range
   checked against its declared dimension before the address is formed. */
static int
lower_elem_addr(struct var *v, struct node *args, int line, int rcheck)
{
    struct ir_insn *ins;
    int lin = -1, k = 0, off, base, esz;

    for (struct node *a = args; a; a = a->next, k++) {
        struct val iv;
        int idx32;
        if (k >= v->ndims)
            die("line %d: too many indices for '%s'", line, v->name);
        iv = lower_expr(a);
        if (iv.ty != TY_INT && iv.ty != TY_BYTE)
            die("line %d: an array index must be an integer", line);
        idx32 = as_i32(iv);
        if (rcheck)
            emit_bounds_check(idx32, lower_const32(v->dims[k]));
        if (lin < 0) {
            lin = idx32;
        } else {
            int dimc = lower_const32(v->dims[k]);
            ins = emit(IR_MUL);
            ins->dst = new_temp();
            ins->a = lin;
            ins->b = dimc;
            lin = ins->dst;
            ins = emit(IR_ADD);
            ins->dst = new_temp();
            ins->a = lin;
            ins->b = idx32;
            lin = ins->dst;
        }
    }
    if (k != v->ndims)
        die("line %d: '%s' needs %d indices", line, v->name, v->ndims);

    esz = lower_const32(v->elem_size);
    ins = emit(IR_MUL);
    ins->dst = new_temp();
    ins->a = lin;
    ins->b = esz;
    off = ins->dst;

    /* the base is the array slot's address (pointer-width); the index offset is a
       signed 32-bit byte count, added with emit_addp (sign-extended under LP64) */
    base = var_ptr_addr(v);
    return emit_addp(base, off);
}

/* The address of vector element v(index): the runtime resolves it from the
   handle, with a bounds check. A vector is one-dimensional. */
static int
lower_vec_elem_addr(struct var *v, struct node *args, int line)
{
    struct val iv;
    int a[2];

    if (!args || args->next)
        die("line %d: a vector takes exactly one index", line);
    iv = lower_expr(args);
    if (iv.ty != TY_INT && iv.ty != TY_BYTE)
        die("line %d: a vector index must be an integer", line);
    a[1] = as_i32(iv);
    a[0] = var_load_ptr(v);
    return emit_call_retptr("__basic_vec_elem", a, 2);
}

/* The address of a map's value slot for m(key). put = 1 inserts a zeroed entry
   when the key is absent (an assignment target); put = 0 returns the shared zero
   when absent (a read), so a missing key reads as the value type's zero. */
static int
lower_map_slot(struct var *v, struct node *keynode, int put, int line)
{
    int h = var_load_ptr(v);
    struct val k;
    int args[2];
    const char *fn;

    if (!keynode || keynode->next)
        die("line %d: a map takes one key", line);
    k = lower_expr(keynode);
    args[0] = h;
    args[1] = k.temp;
    if (v->map_keykind == 1) {              /* STRING key */
        if (k.ty != TY_STRING)
            die("line %d: this map's key is a STRING", line);
        fn = put ? "__basic_map_put_s" : "__basic_map_get_s";
    } else {                                /* INT key */
        if (k.ty != TY_INT && k.ty != TY_BYTE)
            die("line %d: this map's key is an INT", line);
        fn = put ? "__basic_map_put_i" : "__basic_map_get_i";
    }
    return emit_call_retptr(fn, args, 2);
}

/* Read array, vector, or map element n->name(n->a...). */
static struct val
lower_index_read(struct node *n)
{
    int vi = var_find(n->name);
    struct var *v;

    if (vi < 0)
        die("line %d: undefined '%s'", n->line, n->name);
    v = &vars[vi];
    if (v->is_map) {
        if (v->map_valty == TY_HANDLE)  /* value is a record pointer */
            return (struct val){
                emit_load_ptr_at(lower_map_slot(v, n->a, 0, n->line)),
                TY_HANDLE, v->map_valrec };
        if (v->map_val_is_ref)          /* value is a REF <scalar>: auto-deref */
            return load_scalar(emit_load_ptr_at(lower_map_slot(v, n->a, 0, n->line)),
                               v->map_valty);
        return load_scalar(lower_map_slot(v, n->a, 0, n->line), v->map_valty);
    }
    if (v->ty == TY_RECORD)
        die("line %d: a record element of '%s' is used through a field "
            "(%s(i).field) or copied whole, not read as a value",
            n->line, n->name, n->name);
    if (v->ty == TY_PROC) {                   /* a dispatch-table element */
        int addr = v->is_vector ? lower_vec_elem_addr(v, n->a, n->line)
                                : lower_elem_addr(v, n->a, n->line, n->rcheck);
        return (struct val){ emit_load_ptr_at(addr), TY_PROC, v->elem_rec };
    }
    if (v->is_vector && v->ty == TY_HANDLE)   /* element is a record pointer */
        return (struct val){ emit_load_ptr_at(lower_vec_elem_addr(v, n->a, n->line)),
                             TY_HANDLE, v->elem_rec };
    if (v->is_vector && v->elem_is_ref)       /* element is a REF <scalar>: deref */
        return load_scalar(emit_load_ptr_at(lower_vec_elem_addr(v, n->a, n->line)),
                           v->ty);
    if (v->is_vector)
        return load_scalar(lower_vec_elem_addr(v, n->a, n->line), v->ty);
    if (!v->is_array)
        die("line %d: '%s' is not an array", n->line, n->name);
    return load_scalar(lower_elem_addr(v, n->a, n->line, n->rcheck), v->ty);
}

/* Store val into array element designated by desig (an N_CALL: name + indices).
   The value is lowered by the caller; the element type governs the coercion. */
static void
lower_index_store(struct node *desig, struct val val, int line)
{
    int vi = var_find(desig->name);
    struct var *v;

    if (vi < 0)
        die("line %d: undefined '%s'", line, desig->name);
    v = &vars[vi];
    if (v->ty == TY_PROC) {                   /* a dispatch-table element */
        int addr;
        if (val.ty != TY_PROC)
            die("line %d: '%s' is a dispatch table; an element takes a PROC/FN "
                "pointer (@routine)", line, desig->name);
        if (val.rec != v->elem_rec)
            die("line %d: the pointer assigned to '%s' has a different signature",
                line, desig->name);
        addr = v->is_vector ? lower_vec_elem_addr(v, desig->a, line)
                            : lower_elem_addr(v, desig->a, line, desig->rcheck);
        emit_store_ptr_at(addr, val.temp);
        return;
    }
    if (v->is_map) {
        if (v->map_val_is_ref)      /* REF <scalar> value: write through the pointer */
            store_scalar(emit_load_ptr_at(lower_map_slot(v, desig->a, 1, line)),
                         v->map_valty, val, line, desig->name);
        else
            store_scalar(lower_map_slot(v, desig->a, 1, line), v->map_valty, val,
                         line, desig->name);
        return;
    }
    if (v->is_vector) {
        if (v->elem_is_ref)         /* REF <scalar> element: write through the pointer */
            store_scalar(emit_load_ptr_at(lower_vec_elem_addr(v, desig->a, line)),
                         v->ty, val, line, desig->name);
        else
            store_scalar(lower_vec_elem_addr(v, desig->a, line), v->ty, val, line,
                         desig->name);
        return;
    }
    if (!v->is_array)
        die("line %d: '%s' is not an array", line, desig->name);
    store_scalar(lower_elem_addr(v, desig->a, line, desig->rcheck), v->ty, val,
                 line, desig->name);
}

/* ---- records ---- */

/* The base address (pointer-width) of a record variable: the slot's address for
   a by-value record, or the pointer the slot holds for a REF/handle parameter. */
static int
record_base(struct var *v)
{
    return v->is_ref ? var_load_ptr(v) : var_ptr_addr(v);
}

/* The address of a record designator and its record index: a record variable
   (its slot or, for a REF, the pointer it holds), or a record element of a
   vector or array (resolved through the element-address path). This is the one
   place that turns "where a record lives" into an address, so field access,
   whole-record copy, and record-argument passing all reach a vector element. */
static int
lower_record_desig(struct node *d, int *rec_out)
{
    int vi;
    struct var *v;

    if (d->kind == N_VAR) {
        vi = var_find(d->name);
        if (vi < 0)
            die("line %d: undefined '%s'", d->line, d->name);
        v = &vars[vi];
        if (!v->is_record)
            die("line %d: '%s' is not a record", d->line, d->name);
        *rec_out = v->rec;
        return record_base(v);
    }
    if (d->kind == N_METHOD) {               /* a method returning a record */
        struct val r = lower_method_call(d);
        if (r.ty != TY_RECORD)
            die("line %d: method '%s' does not return a record", d->line,
                d->name);
        *rec_out = r.rec;
        return r.temp;
    }
    if (d->kind == N_CALL) {                 /* an indexed element, or a record FN */
        struct func_ent *rf = func_lookup(d->name);
        if (rf && rf->is_fn && rf->ret_ty == TY_RECORD) {
            /* a by-value record FN: its result is a destination the call fills */
            struct val r = lower_call_resolved(rf, d->a, d->name, d->line);
            *rec_out = r.rec;
            return r.temp;
        }
        vi = var_find(d->name);
        if (vi < 0)
            die("line %d: undefined '%s'", d->line, d->name);
        v = &vars[vi];
        if (v->is_map && v->map_valty == TY_HANDLE) {
            /* a REF-record map value: the slot holds a pointer; dereference it */
            *rec_out = v->map_valrec;
            return emit_load_ptr_at(lower_map_slot(v, d->a, 0, d->line));
        }
        if (v->is_vector && v->ty == TY_HANDLE) {
            /* a REF-record vector element: dereference the pointer it holds */
            *rec_out = v->elem_rec;
            return emit_load_ptr_at(lower_vec_elem_addr(v, d->a, d->line));
        }
        if (v->ty != TY_RECORD || (!v->is_vector && !v->is_array))
            die("line %d: '%s' is not a record collection", d->line, d->name);
        *rec_out = v->elem_rec;
        return v->is_vector ? lower_vec_elem_addr(v, d->a, d->line)
                            : lower_elem_addr(v, d->a, d->line, d->rcheck);
    }
    if (d->kind == N_FIELD) {                /* a REF field: dereference it */
        int brec, base;
        struct rfield *fld;
        base = lower_record_desig(d->a, &brec);
        fld = rec_field(&rec_tbl[brec], d->name);
        if (!fld)
            die("line %d: record '%s' has no field '%s'", d->line,
                rec_tbl[brec].name, d->name);
        if (!fld->is_ref || fld->rec < 0)
            die("line %d: field '%s' is not a REF <record> pointer, so it cannot "
                "be dereferenced to a record", d->line, d->name);
        *rec_out = fld->rec;
        if (fld->offset != 0)
            base = emit_addp(base, lower_const32(fld->offset));
        return emit_load_ptr_at(base);      /* the pointer the REF field holds */
    }
    if (d->kind == N_NEW) {                  /* NEW T used directly as a record */
        struct val v2 = lower_new(d);
        *rec_out = v2.rec;
        return v2.temp;
    }
    die("line %d: expected a record", d->line);
    return 0;
}

/* Resolve a field designator (N_FIELD: a = record designator, name = field),
   returning the field's address and type. The base may be a record variable or
   an indexed record element (v(i).field). Fields are scalars (one level). */
static int
lower_field_addr(struct node *n, struct rfield **fld_out, int line)
{
    int rec, addr;
    struct rfield *fld;

    addr = lower_record_desig(n->a, &rec);
    if (rec_tbl[rec].opaque && rec_tbl[rec].nfields == 0)
        die("line %d: '%s' is an opaque TYPE; its fields are private to its "
            "module", line, rec_tbl[rec].name);
    fld = rec_field(&rec_tbl[rec], n->name);
    if (!fld)
        die("line %d: record '%s' has no field '%s'", line,
            rec_tbl[rec].name, n->name);
    if (fld_out)
        *fld_out = fld;

    if (fld->offset != 0)
        addr = emit_addp(addr, lower_const32(fld->offset));
    return addr;
}

static struct val
lower_field_read(struct node *n)
{
    struct rfield *fld;
    int addr = lower_field_addr(n, &fld, n->line);

    /* a REF <record> field reads as its pointer (a handle of the field's target
       type); a REF <scalar> field (rec < 0) auto-dereferences to its pointee
       value, like a REF <scalar> variable; a plain scalar field reads its value. */
    if (fld->is_ref) {
        if (fld->rec < 0)
            return load_scalar(emit_load_ptr_at(addr), fld->ty);
        return (struct val){ emit_load_ptr_at(addr), TY_HANDLE, fld->rec };
    }
    return load_scalar(addr, fld->ty);
}

/* The address of a record argument (a record variable or indexed record element
   of the wanted type), for passing a REF record parameter. */
static int
record_arg_addr(struct node *arg, int want_rec, int line)
{
    int rec, addr = lower_record_desig(arg, &rec);
    int off;

    if (rec == want_rec)
        return addr;
    off = embed_offset(rec, want_rec);      /* upcast: pass the embedded part */
    if (off < 0)
        die("line %d: record argument is the wrong type", line);
    return off ? emit_addp(addr, lower_const32(off)) : addr;
}

/* Whole-record assignment dst = src (a block copy of the record bytes). The
   source is a record designator (a record variable or an indexed element) of
   the same type. */
static void
lower_record_assign(struct var *dst, struct node *srcnode, int line)
{
    int rec, sb, db, nb, args[3];

    sb = lower_record_desig(srcnode, &rec);
    if (rec != dst->rec)
        die("line %d: record assignment type mismatch", line);
    db = record_base(dst);
    nb = lower_const32(rec_tbl[dst->rec].size);
    args[0] = db;
    args[1] = sb;
    args[2] = nb;
    emit_call("__basic_blockcopy", args, 3);
}

/* ---- heap pointers (REF <record>, NEW, FREE) ---- */

/* NEW <Type> : allocate a zeroed heap record and yield its pointer as a handle
   of that record type. The runtime allocator returns zeroed storage (or 0 when
   the heap is exhausted). */
static struct val
lower_new(struct node *n)
{
    int ri, szc, p;

    if (n->velem >= 0) {                 /* NEW <scalar>: a pointer to the scalar */
        int pty = decl_to_ty(n->velem);
        szc = lower_const32(pty == TY_BYTE ? 1 : 8);
        p = emit_call_retptr("__basic_heap_alloc", &szc, 1);
        return (struct val){ p, TY_REF, pty };
    }
    ri = rec_lookup(n->sval);
    if (ri < 0)
        die("line %d: NEW names the unknown record type '%s'", n->line, n->sval);
    if (rec_tbl[ri].opaque && rec_tbl[ri].nfields == 0)
        die("line %d: NEW needs a record type with a known layout, not the "
            "imported opaque type '%s'", n->line, n->sval);
    szc = lower_const32(rec_tbl[ri].size);
    p = emit_call_retptr("__basic_heap_alloc", &szc, 1);
    return (struct val){ p, TY_HANDLE, ri };
}

/* The record type a designator refers to, dereferencing a REF pointer to its
   target. Static (emits nothing); -1 when the node is not a record designator.
   Unlike node_record_type, this follows REF pointers, so it answers "what record
   type does p.next denote" for the pointer-expression test below. */
static int
desig_rec_type(struct node *d)
{
    int vi;

    if (d->kind == N_VAR) {
        vi = var_find(d->name);
        return (vi >= 0 && vars[vi].is_record) ? vars[vi].rec : -1;
    }
    if (d->kind == N_CALL) {
        vi = var_find(d->name);
        if (vi < 0)
            return -1;
        if (vars[vi].ty == TY_RECORD &&
            (vars[vi].is_vector || vars[vi].is_array))
            return vars[vi].elem_rec;
        if (vars[vi].is_vector && vars[vi].ty == TY_HANDLE)
            return vars[vi].elem_rec;               /* a REF-record element derefs */
        if (vars[vi].is_map && vars[vi].map_valty == TY_HANDLE)
            return vars[vi].map_valrec;             /* a REF-record map value derefs */
        return -1;
    }
    if (d->kind == N_FIELD) {
        int brec = desig_rec_type(d->a);
        struct rfield *f;
        if (brec < 0)
            return -1;
        f = rec_field(&rec_tbl[brec], d->name);
        return (f && f->is_ref) ? f->rec : -1;      /* a REF field derefs */
    }
    if (d->kind == N_NEW)
        return rec_lookup(d->sval);
    return -1;
}

/* The target record type when a node yields a REF pointer value (a REF variable,
   a REF field, or NEW), else -1. Drives the pointer-identity compare and the
   validity check for FREE. A bare 0 is null, but is only a pointer in context
   (the other operand), so it is not matched here. */
static int
node_is_ptr_expr(struct node *n)
{
    if (!n)
        return -1;
    if (n->kind == N_NEW)
        return rec_lookup(n->sval);
    if (n->kind == N_VAR) {
        int vi = var_find(n->name);
        return (vi >= 0 && vars[vi].is_record && vars[vi].is_ptr)
               ? vars[vi].rec : -1;
    }
    if (n->kind == N_CALL) {            /* a REF-record vector element or map value */
        int vi = var_find(n->name);
        if (vi < 0)
            return -1;
        if (vars[vi].is_vector && vars[vi].ty == TY_HANDLE)
            return vars[vi].elem_rec;
        if (vars[vi].is_map && vars[vi].map_valty == TY_HANDLE)
            return vars[vi].map_valrec;
        return -1;
    }
    if (n->kind == N_FIELD) {
        int brec = desig_rec_type(n->a);
        struct rfield *f;
        if (brec < 0)
            return -1;
        f = rec_field(&rec_tbl[brec], n->name);
        return (f && f->is_ref) ? f->rec : -1;
    }
    return -1;
}

/* Lower a node to a REF pointer value (pointer-width). 0 is null; NEW allocates;
   a REF designator yields the pointer it holds. want_rec (>= 0) type-checks the
   value against the pointer's target type. */
static int
lower_ptr_value(struct node *node, int want_rec, int line)
{
    int rec;

    if (node->kind == N_INT && node->ival == 0)
        return emit_null_ptr();
    if (node->kind == N_NEW) {
        struct val v = lower_new(node);
        if (want_rec >= 0 && v.rec != want_rec)
            die("line %d: NEW %s does not match the pointer's type %s", line,
                rec_tbl[v.rec].name, handle_type_name(want_rec));
        return v.temp;
    }
    if (node_is_ptr_expr(node) >= 0) {
        rec = -1;
        int p = lower_record_desig(node, &rec);     /* the held pointer value */
        if (want_rec >= 0 && rec != want_rec)
            die("line %d: pointer type mismatch (%s assigned to %s)", line,
                handle_type_name(rec), handle_type_name(want_rec));
        return p;
    }
    die("line %d: expected a REF pointer (a REF variable or field, NEW, or 0)",
        line);
    return 0;
}

/* p = q / p <> q with pointer operands: identity comparison. 0 on either side
   is null. Pointer width follows the target (64-bit on LP64, 32-bit on ILP32). */
static struct val
lower_ptr_eq(struct node *n, int negate)
{
    /* Each side is a record pointer, a scalar pointer, or null (0). Comparing a
       record pointer to a scalar one is a type error; two of a kind (or either
       against null) compare by identity. */
    int sa = node_scalar_ptr_pointee(n->a), sb = node_scalar_ptr_pointee(n->b);
    int ra = node_is_ptr_expr(n->a), rb = node_is_ptr_expr(n->b);
    int pa, pb;
    struct ir_insn *ins;

    if ((sa >= 0 && rb >= 0) || (sb >= 0 && ra >= 0))
        die("line %d: cannot compare a scalar REF with a record REF", n->line);

    if (sa >= 0 || sb >= 0) {
        pa = lower_scalar_ptr_value(n->a, -1, n->line);
        pb = lower_scalar_ptr_value(n->b, -1, n->line);
    } else {
        pa = lower_ptr_value(n->a, -1, n->line);
        pb = lower_ptr_value(n->b, -1, n->line);
    }
    ins = emit(negate ? (BAS_LP64 ? IR_CMP64NE : IR_CMPNE)
                      : (BAS_LP64 ? IR_CMP64EQ : IR_CMPEQ));
    ins->dst = new_temp();
    ins->a = pa;
    ins->b = pb;
    return bool_to_int(ins->dst);
}

/* The pointee scalar type (TY_INT/FLOAT/BYTE) if node yields a scalar pointer
   value (a REF <scalar> variable, @<global scalar>, or NEW <scalar>), else -1.
   Static; emits nothing, parallel to node_is_ptr_expr for the record case. */
static int
node_scalar_ptr_pointee(struct node *n)
{
    int vi;

    if (!n)
        return -1;
    if (n->kind == N_NEW)
        return n->velem >= 0 ? decl_to_ty(n->velem) : -1;
    if (n->kind == N_VAR) {
        vi = var_find(n->name);
        return (vi >= 0 && var_is_scalar_ptr(&vars[vi])) ? vars[vi].ty : -1;
    }
    if (n->kind == N_ADDR) {
        if (func_lookup(n->name))
            return -1;                  /* a routine's address is a proc value */
        vi = var_find(n->name);
        return (vi >= 0 && !var_is_scalar_ptr(&vars[vi])
                && !vars[vi].is_array && !vars[vi].is_vector && !vars[vi].is_map
                && !vars[vi].is_record && vars[vi].ty != TY_PROC
                && vars[vi].ty != TY_STRING) ? vars[vi].ty : -1;
    }
    if (n->kind == N_FIELD) {           /* r.p where p is a REF <scalar> field */
        int brec = desig_rec_type(n->a);
        struct rfield *f;
        if (brec < 0)
            return -1;
        f = rec_field(&rec_tbl[brec], n->name);
        return (f && f->is_ref && f->rec < 0) ? f->ty : -1;
    }
    if (n->kind == N_CALL) {            /* an FN returning REF <scalar>, or v(i)/m(key) */
        struct func_ent *f = func_lookup(n->name);
        if (f && f->is_fn && f->ret_ty == TY_REF)
            return f->ret_rec;          /* the pointee scalar type */
        vi = var_find(n->name);
        if (vi < 0)
            return -1;
        if (vars[vi].is_vector && vars[vi].elem_is_ref)
            return vars[vi].ty;
        if (vars[vi].is_map && vars[vi].map_val_is_ref)
            return vars[vi].map_valty;
        return -1;
    }
    return -1;
}

/* Does the right side of an assignment to a REF <scalar> target reseat it? A REF
   target takes a pointer value (NEW, @x, another REF <scalar> designator, or the
   literal 0 for null), which reseats the held pointer; any other right side is a
   scalar value written through the pointer to its pointee. The four REF <scalar>
   targets (variable, record field, vector element, map value) share this test. */
static int
rhs_reseats(struct node *rhs)
{
    return rhs->kind == N_NEW || rhs->kind == N_ADDR ||
           (rhs->kind == N_INT && rhs->ival == 0) ||
           node_scalar_ptr_pointee(rhs) >= 0;
}

/* Lower node to a scalar pointer temp (pointer-width), type-checking its pointee
   against want_ty (-1 = any). 0 is null. A REF <scalar> variable yields the
   pointer it holds, not its auto-dereferenced pointee. */
static int
lower_scalar_ptr_value(struct node *node, int want_ty, int line)
{
    struct val v;

    if (node->kind == N_INT && node->ival == 0)
        return emit_null_ptr();
    if (node->kind == N_VAR) {              /* the held pointer, no deref */
        int vi = var_find(node->name);
        if (vi < 0 || !var_is_scalar_ptr(&vars[vi]))
            die("line %d: expected a REF pointer (a REF variable, @variable, "
                "NEW, or 0)", line);
        if (want_ty >= 0 && vars[vi].ty != want_ty)
            die("line %d: REF pointer type mismatch", line);
        return var_load_ptr(&vars[vi]);
    }
    if (node->kind == N_FIELD && node_scalar_ptr_pointee(node) >= 0) {
        /* a REF <scalar> field: yield the pointer it holds, no deref */
        struct rfield *fld;
        int addr = lower_field_addr(node, &fld, line);
        if (want_ty >= 0 && fld->ty != want_ty)
            die("line %d: REF pointer type mismatch", line);
        return emit_load_ptr_at(addr);
    }
    if (node->kind == N_CALL) {
        /* an FN returning a REF <scalar>: yield the returned pointer, no deref */
        struct func_ent *f = func_lookup(node->name);
        int vi;
        if (f && f->is_fn && f->ret_ty == TY_REF) {
            if (want_ty >= 0 && f->ret_rec != want_ty)
                die("line %d: REF pointer type mismatch", line);
            return lower_call_resolved(f, node->a, node->name, line).temp;
        }
        /* v(i) / m(key) of a REF <scalar> element: yield the held pointer */
        vi = var_find(node->name);
        if (vi >= 0 && vars[vi].is_vector && vars[vi].elem_is_ref) {
            if (want_ty >= 0 && vars[vi].ty != want_ty)
                die("line %d: REF pointer type mismatch", line);
            return emit_load_ptr_at(lower_vec_elem_addr(&vars[vi], node->a, line));
        }
        if (vi >= 0 && vars[vi].is_map && vars[vi].map_val_is_ref) {
            if (want_ty >= 0 && vars[vi].map_valty != want_ty)
                die("line %d: REF pointer type mismatch", line);
            return emit_load_ptr_at(lower_map_slot(&vars[vi], node->a, 0, line));
        }
    }
    /* @variable and NEW lower to a scalar REF value (and emit their own precise
       diagnostics, e.g. for the address of a local or an unknown name). */
    v = lower_expr(node);
    if (v.ty != TY_REF)
        die("line %d: expected a REF pointer (a REF variable, @variable, NEW, "
            "or 0)", line);
    if (want_ty >= 0 && v.rec != want_ty)
        die("line %d: REF pointer type mismatch", line);
    return v.temp;
}

/* Emit a private, read-only string object: a global laid out as [int length]
   [bytes], matching struct bstr. The runtime reads the length as a native int,
   so the 4-byte prefix is written in the target's byte order (big-endian on
   ColdFire, little-endian on RISC-V and the other little-endian targets). The
   returned symbol's address is the STRING handle. */
static char *
emit_string_object(const char *bytes, int len)
{
    char label[32];
    struct ir_global *g;
    unsigned char *buf;

    snprintf(label, sizeof(label), "__bstr_%d", strctr++);
    g = arena_zalloc(lower_arena, sizeof(*g));
    g->name = arena_strdup(lower_arena, label);
    g->base_type = IR_I8;
    g->arr_size = 4 + len;
    g->is_local = 1;
    g->is_rodata = 1;
    buf = arena_alloc(lower_arena, 4 + len);
#if SKJ_BIG_ENDIAN
    buf[0] = (unsigned char)((len >> 24) & 0xff);
    buf[1] = (unsigned char)((len >> 16) & 0xff);
    buf[2] = (unsigned char)((len >> 8) & 0xff);
    buf[3] = (unsigned char)(len & 0xff);
#else
    buf[0] = (unsigned char)(len & 0xff);
    buf[1] = (unsigned char)((len >> 8) & 0xff);
    buf[2] = (unsigned char)((len >> 16) & 0xff);
    buf[3] = (unsigned char)((len >> 24) & 0xff);
#endif
    memcpy(buf + 4, bytes, len);
    g->init_string = (char *)buf;
    g->init_strlen = 4 + len;
    g->next = cur_prog->globals;
    cur_prog->globals = g;
    return g->name;
}

/* A string literal becomes such an object; its handle is the object's address
   (pointer-width). */
static struct val
lower_str_value(struct node *s)
{
    return (struct val){ emit_lea_sym(emit_string_object(s->sval, s->slen)),
                         TY_STRING, -1 };
}

/* ---- DATA pool (DATA / READ / RESTORE) ----

   Every DATA line in the program contributes its items, in source order, to one
   ordered pool. The pool is three parallel global arrays, one cell per item, so
   no cross-ABI struct padding can slip between the compiler's image and the
   runtime's view: a tag byte (0 INT, 1 FLOAT, 2 STRING), an 8-byte cell (the INT
   value, or the FLOAT's IEEE-754 bit pattern), and a pointer cell (a string
   object's address for a string item, else zero). main registers the three
   bases and the count with the runtime; READ advances a cursor, RESTORE resets
   it. */

enum { DT_INT, DT_FLOAT, DT_STRING };

static char *data_tag_sym, *data_num_sym, *data_str_sym;
static int   data_count;

static struct ir_global *
new_pool_global(const char *name, int bytes, struct ir_init *inits)
{
    struct ir_global *g = arena_zalloc(lower_arena, sizeof(*g));
    g->name = arena_strdup(lower_arena, name);
    g->base_type = IR_I8;
    g->arr_size = bytes;
    g->align = 8;
    g->is_local = 1;
    g->is_rodata = 1;
    g->inits = inits;
    g->next = cur_prog->globals;
    cur_prog->globals = g;
    return g;
}

/* Walk the program's top-level statements, flatten every DATA line's items into
   the three pool arrays, and emit them. Sets data_count (0 when the program has
   no DATA, in which case no globals are emitted). Each absorbed N_DATA node is
   marked (op = 1) so lower_stmt can reject a DATA that is not top level. */
static void
build_data_pool(struct node *prog_list)
{
    struct ir_init *tag_head = NULL, **tag_tail = &tag_head;
    struct ir_init *num_head = NULL, **num_tail = &num_head;
    struct ir_init *str_head = NULL, **str_tail = &str_head;
    int i = 0;

    data_tag_sym = data_num_sym = data_str_sym = NULL;
    data_count = 0;

    for (struct node *s = prog_list; s; s = s->next) {
        if (s->kind != N_DATA)
            continue;
        s->op = 1;
        for (struct node *item = s->a; item; item = item->next, i++) {
            struct ir_init *tg = arena_zalloc(lower_arena, sizeof(*tg));
            struct ir_init *nm = arena_zalloc(lower_arena, sizeof(*nm));

            tg->offset = i;
            tg->size = 1;
            nm->offset = i * 8;
            nm->size = 8;
            if (item->kind == N_STR) {
                struct ir_init *st = arena_zalloc(lower_arena, sizeof(*st));
                tg->ival = DT_STRING;
                st->offset = i * BAS_PTR_BYTES;
                st->size = BAS_PTR_BYTES;
                st->sym = emit_string_object(item->sval, item->slen);
                *str_tail = st;
                str_tail = &st->next;
            } else if (item->kind == N_FLT) {
                union { double d; uint64_t u; } cvt;
                cvt.d = item->fval;
                tg->ival = DT_FLOAT;
                nm->ival = (int64_t)cvt.u;
            } else {
                tg->ival = DT_INT;
                nm->ival = item->ival;
            }
            *tag_tail = tg;
            tag_tail = &tg->next;
            *num_tail = nm;
            num_tail = &nm->next;
        }
    }
    data_count = i;
    if (data_count == 0)
        return;

    data_tag_sym = new_pool_global("__bdata_tag", data_count, tag_head)->name;
    data_num_sym = new_pool_global("__bdata_num", data_count * 8, num_head)->name;
    data_str_sym = new_pool_global("__bdata_str",
                                   data_count * BAS_PTR_BYTES, str_head)->name;
}

/* The next pool item, as a value of the target's scalar type. The runtime
   enforces that the item's kind matches (number into INT/FLOAT, string into
   STRING) and that the cursor has not run past the last item. */
static struct val
read_datum(int ety)
{
    if (ety == TY_STRING)
        return (struct val){ emit_call_retptr("__basic_data_read_str", NULL, 0),
                             TY_STRING, -1 };
    if (ety == TY_FLOAT)
        return bits_to_float(emit_call_ret64("__basic_data_read_float_bits",
                                             NULL, 0));
    return (struct val){ emit_call_ret64("__basic_data_read_int", NULL, 0),
                         TY_INT, -1 };
}

/* Lower one READ target: a scalar variable, an array/vector element or map
   value, or a record field. Each stores the next pool item through the same
   path a plain assignment would use. */
static void
lower_read_target(struct node *t)
{
    if (t->kind == N_FIELD) {
        struct rfield *fld;
        int addr = lower_field_addr(t, &fld, t->line);
        if (fld->is_ref)
            die("line %d: READ cannot target a REF field", t->line);
        if (fld->ty == TY_RECORD)
            die("line %d: READ cannot target a whole-record field", t->line);
        store_scalar(addr, fld->ty, read_datum(fld->ty), t->line, "the field");
        return;
    }
    if (t->kind == N_CALL) {
        int vi = var_find(t->name);
        struct var *v;
        int ety;

        if (vi < 0)
            die("line %d: undefined '%s'", t->line, t->name);
        v = &vars[vi];
        if (v->is_map)
            ety = v->map_valty;
        else if (v->is_vector || v->is_array)
            ety = v->ty;
        else
            die("line %d: '%s' is not an indexable collection", t->line, t->name);
        if (ety != TY_INT && ety != TY_BYTE && ety != TY_FLOAT &&
            ety != TY_STRING)
            die("line %d: READ needs an INT, BYTE, FLOAT, or STRING element",
                t->line);
        lower_index_store(t, read_datum(ety), t->line);
        return;
    }
    if (t->kind == N_VAR) {
        int vi = var_find(t->name);
        struct var *v;

        if (vi < 0)
            die("line %d: undeclared variable '%s'", t->line, t->name);
        v = &vars[vi];
        if (v->is_vector || v->is_map || v->is_record || v->is_array ||
            var_is_scalar_ptr(v) || v->ty == TY_PROC)
            die("line %d: READ needs a scalar INT, BYTE, FLOAT, or STRING "
                "variable", t->line);
        store_var(vi, read_datum(v->ty), t->line);
        return;
    }
    die("line %d: that is not a valid READ target", t->line);
}

/* ---- statements ---- */

/* PRINT of a whole by-value record: its scalar fields in declaration order,
   separated by a single space. An INT or BYTE field prints as a number, a
   FLOAT as a float, and a STRING field as its text. Records are flat here (no
   nested-record fields), so there is nothing to recurse into. */
static void
lower_print_record(struct node *d)
{
    int rc, pa = lower_record_desig(d, &rc);
    struct rec_type *r = &rec_tbl[rc];

    for (int i = 0; i < r->nfields; i++) {
        struct rfield *f = &r->fields[i];
        int off = f->offset ? emit_addp(pa, lower_const32(f->offset)) : pa;
        struct val v = load_scalar(off, f->ty);
        int arg = v.temp;

        if (i > 0)
            emit_call("__basic_write_sp", NULL, 0);
        if (f->ty == TY_STRING)
            emit_call("__basic_write_str", &arg, 1);
        else if (f->ty == TY_FLOAT)
            emit_call("__basic_write_float", &arg, 1);
        else
            emit_call("__basic_write_int", &arg, 1);
    }
}

static void
lower_print(struct node *n)
{
    struct node *item, *prev = NULL;

    for (item = n->a; item; item = item->next) {
        if (prev && prev->op == TK_COMMA)
            emit_call("__basic_write_sp", NULL, 0);

        if (item->ival == PI_AT) {
            struct val r = lower_expr(item->a);
            struct val c = lower_expr(item->b);
            int args[2];
            if ((r.ty != TY_INT && r.ty != TY_BYTE) ||
                (c.ty != TY_INT && c.ty != TY_BYTE))
                die("line %d: PRINT AT needs an integer row and column",
                    n->line);
            args[0] = r.temp;
            args[1] = c.temp;
            emit_call("__basic_at", args, 2);
        } else if (item->ival == PI_TAB) {
            struct val c = lower_expr(item->a);
            int arg;
            if (c.ty != TY_INT && c.ty != TY_BYTE)
                die("line %d: PRINT TAB needs an integer column", n->line);
            arg = c.temp;
            emit_call("__basic_tab", &arg, 1);
        } else if (node_record_type(item->a) >= 0) {
            lower_print_record(item->a);
        } else {
            struct val v = lower_expr(item->a);
            int args[1];
            args[0] = v.temp;
            if (v.ty == TY_STRING)
                emit_call("__basic_write_str", args, 1);
            else if (v.ty == TY_FLOAT)
                emit_call("__basic_write_float", args, 1);
            else
                emit_call("__basic_write_int", args, 1);
        }
        prev = item;
    }

    if (!n->ival)
        emit_call("__basic_write_nl", NULL, 0);
}

/* Store a value into variable vi, applying the variable's type rule: an INT
   promotes to FLOAT for a FLOAT variable, a value masks to 0..255 for a BYTE,
   and a FLOAT cannot go into an INT or BYTE. STRING and numeric types do not
   mix. */
static void
store_var(int vi, struct val v, int line)
{
    struct ir_insn *ins;

    if (vars[vi].is_array)
        die("line %d: cannot assign to the whole array '%s'",
            line, vars[vi].name);
    if (vars[vi].ty == TY_STRING || v.ty == TY_STRING) {
        if (vars[vi].ty != TY_STRING || v.ty != TY_STRING)
            die("line %d: cannot mix STRING and a number in an assignment "
                "to '%s'", line, vars[vi].name);
        var_store_ptr(&vars[vi], v.temp);   /* pointer-width handle */
        return;
    }
    if (vars[vi].ty == TY_PROC || v.ty == TY_PROC) {
        if (vars[vi].ty != TY_PROC || v.ty != TY_PROC)
            die("line %d: '%s' mixes a procedure value with another type",
                line, vars[vi].name);
        if (v.rec != vars[vi].rec)
            die("line %d: '%s' takes a procedure value of a different signature",
                line, vars[vi].name);
        var_store_ptr(&vars[vi], v.temp);   /* pointer-width code pointer */
        return;
    }
    if (vars[vi].is_global) {    /* a numeric global: coerce then store to its symbol */
        store_scalar(emit_lea_sym(vars[vi].gsym), vars[vi].ty, v, line,
                     vars[vi].name);
        return;
    }
    if (vars[vi].ty == TY_FLOAT) {
        int fv = to_float(v);           /* promotion lowered before the store */
        ins = emit(IR_FSTL);
        ins->slot = vars[vi].slot;
        ins->a = fv;
        ins->imm = 0;                   /* double */
        return;
    }
    if (v.ty == TY_FLOAT)
        die("line %d: cannot assign a FLOAT to the integer variable '%s'",
            line, vars[vi].name);
    if (vars[vi].ty == TY_BYTE) {
        int mask = lower_const64(255).temp;
        ins = emit(IR_AND64);
        ins->dst = new_temp();
        ins->a = v.temp;
        ins->b = mask;
        mark_i64(ins->dst);
        v.temp = ins->dst;
    }
    ins = emit(IR_STL64);
    ins->slot = vars[vi].slot;
    ins->a = v.temp;
}

/* Compare two values with a bop comparison, yielding an i32 0/1. A FLOAT on
   either side promotes both and uses the float predicates. */
static int
lower_cmp_i32(int bop, struct val a, struct val b)
{
    struct ir_insn *ins;
    int cmp;

    if (a.ty == TY_FLOAT || b.ty == TY_FLOAT) {
        struct val r = lower_fcmp(bop, to_float(a), to_float(b));
        return truth_i32(r.temp);
    }
    switch (bop) {
    case BOP_EQ: cmp = IR_CMP64EQ;  break;
    case BOP_NE: cmp = IR_CMP64NE;  break;
    case BOP_LT: cmp = IR_CMP64LTS; break;
    case BOP_LE: cmp = IR_CMP64LES; break;
    case BOP_GT: cmp = IR_CMP64GTS; break;
    default:     cmp = IR_CMP64GES; break;   /* BOP_GE */
    }
    ins = emit(cmp);
    ins->dst = new_temp();
    ins->a = a.temp;
    ins->b = b.temp;
    return ins->dst;
}

/* Reload the CASE selector (kept in a slot so each WHEN test reads a fresh
   value). */
static struct val
reload_sel(int slot, int ty)
{
    struct ir_insn *ins;

    if (ty == TY_FLOAT) {
        ins = emit(IR_FLDL);
        ins->dst = new_temp();
        ins->slot = slot;
        ins->imm = 0;
        mark_float(ins->dst);
        return (struct val){ ins->dst, TY_FLOAT, -1 };
    }
    ins = emit(IR_LDL64);
    ins->dst = new_temp();
    ins->slot = slot;
    mark_i64(ins->dst);
    return (struct val){ ins->dst, TY_INT, -1 };
}

/* Lower one WHEN item against the selector in `slot`, yielding an i32 0/1. */
static int
lower_when_item(struct node *item, int slot, int ty)
{
    struct ir_insn *ins;
    int c1, c2;

    switch (item->op) {
    case WI_VALUE:
        return lower_cmp_i32(BOP_EQ, reload_sel(slot, ty), lower_expr(item->a));
    case WI_REL:
        return lower_cmp_i32((int)item->ival, reload_sel(slot, ty),
                             lower_expr(item->a));
    case WI_RANGE:
        /* lo <= sel <= hi */
        c1 = lower_cmp_i32(BOP_GE, reload_sel(slot, ty), lower_expr(item->a));
        c2 = lower_cmp_i32(BOP_LE, reload_sel(slot, ty), lower_expr(item->b));
        ins = emit(IR_AND);
        ins->dst = new_temp();
        ins->a = c1;
        ins->b = c2;
        return ins->dst;
    default:
        die("lower: bad WHEN item");
        return 0;
    }
}

/* CaseStmt: evaluate the selector once, keep it in a slot, test each WHEN item
   in order, and jump to the first matching WHEN body (no fall-through). */
static void
lower_case(struct node *n)
{
    struct ir_insn *ins;
    int lend = new_label();
    int lelse = n->c ? new_label() : lend;
    int slot = alloc_slot(8);
    struct val sel = lower_expr(n->a);
    int ty = sel.ty;
    struct node *w;

    if (ty == TY_FLOAT) {
        ins = emit(IR_FSTL);
        ins->slot = slot;
        ins->a = sel.temp;
        ins->imm = 0;
    } else {
        ins = emit(IR_STL64);
        ins->slot = slot;
        ins->a = sel.temp;
    }

    /* tests: a match jumps straight to that WHEN's body */
    for (w = n->b; w; w = w->next) {
        int bodylab = new_label();
        w->ival = bodylab;
        for (struct node *item = w->a; item; item = item->next)
            emit_bnz(lower_when_item(item, slot, ty), bodylab);
    }
    emit_jmp(lelse);                            /* no WHEN matched */

    /* bodies */
    for (w = n->b; w; w = w->next) {
        emit_label((int)w->ival);
        lower_stmt_list(w->b);
        emit_jmp(lend);
    }
    if (n->c) {
        emit_label(lelse);
        lower_stmt_list(n->c);
    }
    emit_label(lend);
}

/* Read a declared scalar variable's slot into a value of its own type. */
static struct val
read_scalar_var(int vi)
{
    struct ir_insn *ins;

    if (vars[vi].is_global) {           /* load a scalar global from its symbol */
        struct val r = load_scalar(emit_lea_sym(vars[vi].gsym), vars[vi].ty);
        if (vars[vi].ty == TY_BYTE)
            r.ty = TY_BYTE;
        return r;
    }
    if (vars[vi].ty == TY_FLOAT) {
        ins = emit(IR_FLDL);
        ins->dst = new_temp();
        ins->slot = vars[vi].slot;
        ins->imm = 0;
        mark_float(ins->dst);
        return (struct val){ ins->dst, TY_FLOAT, -1 };
    }
    if (vars[vi].ty == TY_STRING)
        return (struct val){ var_load_ptr(&vars[vi]), TY_STRING, -1 };
    ins = emit(IR_LDL64);                    /* INT, or BYTE held 0..255 */
    ins->dst = new_temp();
    ins->slot = vars[vi].slot;
    mark_i64(ins->dst);
    return (struct val){ ins->dst, vars[vi].ty == TY_BYTE ? TY_BYTE : TY_INT, -1 };
}

/* The address of the current FOR EACH element, given the 0-based index in islot:
   resolved through the vector runtime for a vector (so a grown data block is
   followed and the index is bounds-checked), or base + index*esz for an array. */
static int
foreach_elem_addr(struct var *arr, int islot, int is_vec, int esz)
{
    struct ir_insn *ins;
    int i, off, base, esz_c;

    ins = emit(IR_LDL); ins->dst = new_temp(); ins->slot = islot;
    i = ins->dst;
    if (is_vec) {
        int a[2];
        a[0] = var_load_ptr(arr);
        a[1] = i;
        return emit_call_retptr("__basic_vec_elem", a, 2);
    }
    esz_c = lower_const32(esz);
    ins = emit(IR_MUL); ins->dst = new_temp();
    ins->a = i; ins->b = esz_c; off = ins->dst;
    base = var_ptr_addr(arr);
    return emit_addp(base, off);
}

/* FOR EACH over a map. A map has no addressable element, so the loop walks an
   entry cursor held in a local slot instead of an index counter. The two-variable
   form (n->b set) binds the key to n->name and the value to n->b->name; the
   one-variable form binds the value to n->name. The key binds by value (an INT or
   a STRING handle) and is read-only. The value binds with the same rules a vector
   element follows: a REF <record> value (map_valty TY_HANDLE) binds as a record
   handle, a REF <scalar> value binds the dereferenced pointee and writes back
   through the pointer after the body, and a plain scalar or STRING binds by value
   and writes back to the entry's value slot. The cursor is reloaded from its slot
   each place it is used, since it crosses basic-block boundaries. Inserting into
   or removing from the map inside the body invalidates the cursor; do not. */
static void
lower_foreach_map(struct node *n, struct var *mv)
{
    int cslot = alloc_slot(BAS_PTR_BYTES);
    int ltop = new_label(), lend = new_label();
    const char *keyname = n->b ? n->name : NULL;
    const char *valname = n->b ? n->b->name : n->name;
    int keyty = mv->map_keykind ? TY_STRING : TY_INT;
    int valty = mv->map_valty;
    int is_recptr = (valty == TY_HANDLE);       /* REF <record> value */
    int is_scalptr = mv->map_val_is_ref;        /* REF <scalar> value */
    int keyvi = -1, valvi, h, first;

    if (keyname) {
        keyvi = var_find(keyname);
        if (keyvi < 0) {
            var_declare(keyname, keyty, n->line);
            keyvi = var_find(keyname);
        } else {
            struct var *lv = &vars[keyvi];
            if (lv->is_array || lv->is_record || lv->is_vector || lv->is_map ||
                lv->ty != keyty)
                die("line %d: FOR EACH key variable '%s' conflicts with an "
                    "existing declaration", n->line, keyname);
        }
    }
    valvi = var_find(valname);
    if (valvi < 0) {
        if (is_recptr)
            var_declare_record(valname, mv->map_valrec, 1, n->line);
        else
            var_declare(valname, valty, n->line);
        valvi = var_find(valname);
    } else {
        struct var *lv = &vars[valvi];
        int ok = is_recptr
                 ? (lv->is_record && lv->is_ref && lv->rec == mv->map_valrec)
                 : (!lv->is_array && !lv->is_record && !lv->is_vector &&
                    !lv->is_map && lv->ty == valty);
        if (!ok)
            die("line %d: FOR EACH value variable '%s' conflicts with an "
                "existing declaration", n->line, valname);
    }

    h = var_load_ptr(mv);
    first = emit_call_retptr("__basic_map_first", &h, 1);
    emit_store_ptr(cslot, first);

    emit_label(ltop);
    {
        struct ir_insn *ins;
        int cur, z, eq, vaddr;

        cur = emit_load_ptr(cslot);
        z = emit_null_ptr();
        ins = emit(BAS_LP64 ? IR_CMP64EQ : IR_CMPEQ);
        ins->dst = new_temp(); ins->a = cur; ins->b = z; eq = ins->dst;
        emit_bnz(eq, lend);                         /* cursor null -> exit */

        cur = emit_load_ptr(cslot);                 /* reload: new basic block */
        if (keyvi >= 0) {
            if (keyty == TY_STRING)
                store_var(keyvi,
                          (struct val){ emit_call_retptr("__basic_map_ent_skey",
                                                         &cur, 1), TY_STRING, -1 },
                          n->line);
            else
                store_var(keyvi,
                          (struct val){ emit_call_ret64("__basic_map_ent_ikey",
                                                        &cur, 1), TY_INT, -1 },
                          n->line);
        }
        vaddr = emit_call_retptr("__basic_map_ent_valaddr", &cur, 1);
        if (is_recptr)
            var_store_ptr(&vars[valvi], emit_load_ptr_at(vaddr));
        else if (is_scalptr)
            store_var(valvi, load_scalar(emit_load_ptr_at(vaddr), valty), n->line);
        else
            store_var(valvi, load_scalar(vaddr, valty), n->line);

        loop_push(EXIT_FOR, lend);
        lower_stmt_list(n->d);
        loop_pop();

        /* write a by-value element back after the body (the key is read-only) */
        if (!is_recptr) {
            cur = emit_load_ptr(cslot);
            vaddr = emit_call_retptr("__basic_map_ent_valaddr", &cur, 1);
            if (is_scalptr)
                store_scalar(emit_load_ptr_at(vaddr), valty,
                             read_scalar_var(valvi), n->line, valname);
            else
                store_scalar(vaddr, valty, read_scalar_var(valvi),
                             n->line, valname);
        }

        /* advance the cursor */
        {
            int a2[2];
            cur = emit_load_ptr(cslot);
            a2[0] = var_load_ptr(mv);
            a2[1] = cur;
            emit_store_ptr(cslot,
                           emit_call_retptr("__basic_map_next_ent", a2, 2));
        }
    }
    emit_jmp(ltop);
    emit_label(lend);
}

/* Lower a control-flow statement (IF / WHILE / REPEAT / FOR / EXIT / CASE). */
static void
lower_control(struct node *n)
{
    struct ir_insn *ins;

    switch (n->kind) {
    case N_IF: {
        int lelse = new_label();
        int lend = new_label();
        int t = lower_truth(lower_expr(n->a));
        emit_bz(t, n->c ? lelse : lend);        /* false -> else / past the IF */
        lower_stmt_list(n->b);
        if (n->c) {
            emit_jmp(lend);
            emit_label(lelse);
            lower_stmt_list(n->c);
        }
        emit_label(lend);
        break;
    }

    case N_WHILE: {
        int ltop = new_label();
        int lend = new_label();
        int t;
        emit_label(ltop);
        t = lower_truth(lower_expr(n->a));
        emit_bz(t, lend);                       /* condition false -> exit */
        loop_push(EXIT_WHILE, lend);
        lower_stmt_list(n->b);
        loop_pop();
        emit_jmp(ltop);
        emit_label(lend);
        break;
    }

    case N_REPEAT: {
        int ltop = new_label();
        int lend = new_label();
        int t;
        emit_label(ltop);
        loop_push(EXIT_REPEAT, lend);
        lower_stmt_list(n->b);
        loop_pop();
        t = lower_truth(lower_expr(n->a));      /* UNTIL: exit when true */
        emit_bz(t, ltop);                       /* false -> loop again */
        emit_label(lend);
        break;
    }

    case N_FOR: {
        int vi = var_find(n->name);
        int ltop = new_label();
        int lend = new_label();
        int ldesc = new_label();
        int lbody = new_label();
        int limslot, stepslot, ascslot;
        struct val lim, step;
        int v, a, cmp;

        if (vi < 0)
            die("line %d: FOR control variable '%s' is not declared",
                n->line, n->name);
        if (vars[vi].ty == TY_FLOAT)
            die("line %d: a FLOAT FOR control variable is not yet supported",
                n->line);

        /* start, limit, and step are evaluated once, before the loop. */
        store_var(vi, lower_expr(n->a), n->line);
        limslot = alloc_slot(8);
        lim = lower_expr(n->b);
        if (lim.ty == TY_FLOAT)
            die("line %d: a FLOAT FOR limit is not yet supported", n->line);
        ins = emit(IR_STL64); ins->slot = limslot; ins->a = lim.temp;

        stepslot = alloc_slot(8);
        if (n->c) {
            step = lower_expr(n->c);
            if (step.ty == TY_FLOAT)
                die("line %d: a FLOAT FOR step is not yet supported", n->line);
        } else {
            step = lower_const64(1);
        }
        ins = emit(IR_STL64); ins->slot = stepslot; ins->a = step.temp;

        /* ascending = (step >= 0), computed once and kept in a slot. */
        ascslot = alloc_slot(8);
        {
            int s, zero, ge, asc;
            ins = emit(IR_LDL64); ins->dst = new_temp(); ins->slot = stepslot;
            mark_i64(ins->dst); s = ins->dst;
            zero = lower_const64(0).temp;
            ins = emit(IR_CMP64GES); ins->dst = new_temp();
            ins->a = s; ins->b = zero; ge = ins->dst;
            ins = emit(IR_ZEXT64); ins->dst = new_temp(); ins->a = ge;
            mark_i64(ins->dst); asc = ins->dst;
            ins = emit(IR_STL64); ins->slot = ascslot; ins->a = asc;
        }

        emit_label(ltop);
        /* test: ascending -> exit when var > limit; else exit when var < limit */
        {
            int asc;
            ins = emit(IR_LDL64); ins->dst = new_temp(); ins->slot = ascslot;
            mark_i64(ins->dst); asc = ins->dst;
            emit_bz(truth_i32(asc), ldesc);     /* step < 0 -> descending test */
        }
        /* ascending test */
        v = read_scalar_var(vi).temp;           /* control var (local or global) */
        ins = emit(IR_LDL64); ins->dst = new_temp(); ins->slot = limslot;
        mark_i64(ins->dst); a = ins->dst;
        ins = emit(IR_CMP64GTS); ins->dst = new_temp(); ins->a = v; ins->b = a;
        cmp = ins->dst;
        emit_bnz(cmp, lend);                    /* var > limit -> exit */
        emit_jmp(lbody);
        /* descending test */
        emit_label(ldesc);
        v = read_scalar_var(vi).temp;           /* control var (local or global) */
        ins = emit(IR_LDL64); ins->dst = new_temp(); ins->slot = limslot;
        mark_i64(ins->dst); a = ins->dst;
        ins = emit(IR_CMP64LTS); ins->dst = new_temp(); ins->a = v; ins->b = a;
        cmp = ins->dst;
        emit_bnz(cmp, lend);                    /* var < limit -> exit */

        emit_label(lbody);
        loop_push(EXIT_FOR, lend);
        lower_stmt_list(n->d);
        loop_pop();

        /* increment: var = var + step */
        {
            int vv, ss, sum;
            vv = read_scalar_var(vi).temp;      /* control var (local or global) */
            ins = emit(IR_LDL64); ins->dst = new_temp(); ins->slot = stepslot;
            mark_i64(ins->dst); ss = ins->dst;
            ins = emit(IR_ADD64); ins->dst = new_temp(); ins->a = vv; ins->b = ss;
            mark_i64(ins->dst); sum = ins->dst;
            store_var(vi, (struct val){ sum, TY_INT, -1 }, n->line);
        }
        emit_jmp(ltop);
        emit_label(lend);
        break;
    }

    case N_FOREACH: {
        int ai = var_find(n->a->name);
        struct var *arr;
        int ety, total = 1, esz, islot, vi, is_vec, is_rec;
        int ltop = new_label(), lend = new_label();

        if (ai < 0)
            die("line %d: undeclared collection '%s'", n->line, n->a->name);
        arr = &vars[ai];
        if (arr->is_map) {
            lower_foreach_map(n, arr);
            break;
        }
        if (n->b)
            die("line %d: 'FOR EACH key, value' needs a MAP; '%s' is not one",
                n->line, n->a->name);
        is_vec = arr->is_vector;
        if (!arr->is_array && !is_vec)
            die("line %d: FOR EACH needs an array or vector; '%s' is not one",
                n->line, n->a->name);
        if (arr->ty == TY_PROC)
            die("line %d: FOR EACH over a dispatch table is not supported; walk "
                "it by index", n->line);
        ety = arr->ty;
        esz = arr->elem_size;
        if (!is_vec)
            for (int k = 0; k < arr->ndims; k++)
                total *= arr->dims[k];

        /* The element variable is declared by the loop. A by-value record element
           binds as an aliasing reference (its slot holds the element address), so
           a field write reaches the element in place. A REF <record> element binds
           the loop variable as a record handle holding the element's pointer, so
           node.field dereferences through it. A scalar, STRING, or REF <scalar>
           element binds by value and is written back after the body: a plain
           scalar through its slot, a REF <scalar> through the element pointer. The
           flat symbol table has no block scope, so a name reused by a later FOR
           EACH is accepted when it still matches. */
        is_rec = (ety == TY_RECORD);
        int is_recptr = is_vec && arr->ty == TY_HANDLE;  /* VECTOR OF REF <record> */
        int is_scalptr = is_vec && arr->elem_is_ref;     /* VECTOR OF REF <scalar> */
        int bind_as_rec = is_rec || is_recptr;      /* loop var is a record handle */
        vi = var_find(n->name);
        if (vi < 0) {
            if (bind_as_rec)
                var_declare_record(n->name, arr->elem_rec, 1, n->line);
            else
                var_declare(n->name, ety, n->line);
            vi = var_find(n->name);
        } else {
            struct var *lv = &vars[vi];
            int ok = bind_as_rec
                     ? (lv->is_record && lv->is_ref && lv->rec == arr->elem_rec)
                     : (!lv->is_array && !lv->is_record && !lv->is_vector &&
                        lv->ty == ety);
            if (!ok)
                die("line %d: FOR EACH variable '%s' conflicts with an existing "
                    "declaration", n->line, n->name);
        }

        /* A 32-bit index counter, 0..count-1. */
        islot = alloc_slot(8);
        {
            int zero = lower_const32(0);
            ins = emit(IR_STL); ins->slot = islot; ins->a = zero;
        }

        emit_label(ltop);
        {
            int i, lim, cmp, addr, one_c;

            /* Operands that themselves emit instructions (lower_const32) are
               computed into locals before the consuming instruction, never
               inline on ins->a/b (that would emit the consumer first). The loop
               limit is the live element count for a vector (so appends and
               removes during the walk are seen) and the fixed total for an
               array. */
            ins = emit(IR_LDL); ins->dst = new_temp(); ins->slot = islot;
            i = ins->dst;
            if (is_vec) {
                int h = var_load_ptr(arr);
                lim = emit_call_ret32("__basic_vec_count", &h, 1);
            } else {
                lim = lower_const32(total);
            }
            ins = emit(IR_CMPGES); ins->dst = new_temp();
            ins->a = i; ins->b = lim; cmp = ins->dst;
            emit_bnz(cmp, lend);                /* index >= count -> exit */

            /* bind the element into the loop variable: alias a record in place,
               or load a scalar/STRING by value (written back after the body) */
            addr = foreach_elem_addr(arr, islot, is_vec, esz);
            if (is_rec)
                var_store_ptr(&vars[vi], addr);                   /* alias in place */
            else if (is_recptr)
                var_store_ptr(&vars[vi], emit_load_ptr_at(addr)); /* element pointer */
            else if (is_scalptr)
                store_var(vi, load_scalar(emit_load_ptr_at(addr), ety), n->line);
            else
                store_var(vi, load_scalar(addr, ety), n->line);

            loop_push(EXIT_FOR, lend);
            lower_stmt_list(n->d);
            loop_pop();

            /* Write back a by-value element after the body. A REF <scalar> writes
               through the element pointer; a plain scalar/STRING writes its slot.
               A record alias and a REF <record> pointer need no copy. */
            if (is_scalptr) {
                addr = foreach_elem_addr(arr, islot, is_vec, esz);
                store_scalar(emit_load_ptr_at(addr), ety, read_scalar_var(vi),
                             n->line, n->name);
            } else if (!bind_as_rec) {
                addr = foreach_elem_addr(arr, islot, is_vec, esz);
                store_scalar(addr, ety, read_scalar_var(vi), n->line, n->name);
            }

            /* index += 1 */
            ins = emit(IR_LDL); ins->dst = new_temp(); ins->slot = islot;
            i = ins->dst;
            one_c = lower_const32(1);
            ins = emit(IR_ADD); ins->dst = new_temp();
            ins->a = i; ins->b = one_c; i = ins->dst;
            ins = emit(IR_STL); ins->slot = islot; ins->a = i;
        }
        emit_jmp(ltop);
        emit_label(lend);
        break;
    }

    case N_EXIT: {
        int lab = loop_break_label(n->op);
        if (lab < 0)
            die("line %d: EXIT is not inside a matching loop", n->line);
        emit_jmp(lab);
        break;
    }

    case N_CASE:
        lower_case(n);
        break;

    default:
        die("lower: unexpected control node %d", n->kind);
    }
}

/* Declare a vector variable from its N_DIM node (type decode only, no storage
   built), returning its vars[] index. Shared by the plain DIM path and the
   managed-local pre-pass. */
static int
declare_vector(struct node *n)
{
    int ety, erec = -1, scalar_ref = 0, vi;

    if (n->a)
        die("line %d: a VECTOR has no fixed bound; drop the '(...)'", n->line);
    if (n->velem == TY_DECL_RECORD) {
        erec = rec_lookup(n->sval);
        if (erec < 0)
            die("line %d: unknown record type '%s'", n->line, n->sval);
        if (rec_tbl[erec].opaque && rec_tbl[erec].nfields == 0)
            die("line %d: VECTOR OF an opaque TYPE is not supported", n->line);
        ety = TY_RECORD;
    } else if (n->velem == TY_DECL_REF && n->sval != NULL) {  /* REF <record> */
        erec = rec_lookup(n->sval);
        if (erec < 0)
            die("line %d: unknown record type '%s'", n->line, n->sval);
        ety = TY_HANDLE;                        /* element holds one pointer */
    } else if (n->velem == TY_DECL_REF) {       /* VECTOR OF REF <scalar> */
        ety = decl_to_ty(n->mval);              /* the pointee's scalar type */
        scalar_ref = 1;
    } else if (n->velem == TY_DECL_PROC) {      /* VECTOR OF PROC/FN pointer */
        erec = ptype_from_node(n->ptype, n->line);
        ety = TY_PROC;
    } else {
        ety = decl_to_ty(n->velem);
    }
    var_declare_vector(n->name, ety, erec, n->line);
    vi = var_find(n->name);
    if (scalar_ref) {                           /* element is a pointer to scalar */
        vars[vi].elem_is_ref = 1;
        vars[vi].elem_size = BAS_PTR_BYTES;
    }
    return vi;
}

/* Declare a map variable from its N_DIM node, returning its vars[] index. */
static int
declare_map(struct node *n)
{
    int valty, valrec = -1, scalar_ref = 0, vi;

    if (n->a)
        die("line %d: a MAP has no fixed bound; drop the '(...)'", n->line);
    if (n->mval == TY_DECL_REF && n->sval != NULL) {    /* MAP OF K TO REF <record> */
        valrec = rec_lookup(n->sval);
        if (valrec < 0)
            die("line %d: unknown record type '%s'", n->line, n->sval);
        valty = TY_HANDLE;
    } else if (n->mval == TY_DECL_REF) {        /* MAP OF K TO REF <scalar> */
        valty = decl_to_ty(n->velem);           /* the pointee's scalar type */
        scalar_ref = 1;
    } else {
        valty = decl_to_ty(n->mval);
    }
    var_declare_map(n->name, (n->mkey == TY_DECL_STRING) ? 1 : 0, valty, valrec,
                    n->line);
    vi = var_find(n->name);
    if (scalar_ref) {                           /* value is a pointer to scalar */
        vars[vi].map_val_is_ref = 1;
        vars[vi].map_valsz = BAS_PTR_BYTES;
    }
    return vi;
}

/* Build an empty vector / map into the variable's slot. For a managed local this
   runs on every execution of its DIM (so freeing the prior handle first, below,
   reclaims a collection rebuilt in a loop). */
static void
construct_vector(int vi)
{
    int esz = lower_const32(vars[vi].elem_size);
    var_store_ptr(&vars[vi], emit_call_retptr("__basic_vec_new", &esz, 1));
}

static void
construct_map(int vi)
{
    int a[2];
    a[0] = lower_const32(vars[vi].map_keykind);
    a[1] = lower_const32(vars[vi].map_valsz);
    var_store_ptr(&vars[vi], emit_call_retptr("__basic_map_new", a, 2));
}

/* ---- escape analysis for local collections (C1) ------------------------------

   A local VECTOR or MAP is reclaimed automatically when the routine that owns it
   returns, but only when the collection provably does not escape: its handle is
   never returned, passed to a call (which could keep it), or aliased into another
   name. Because the escape test also rejects every whole-variable assignment to
   it, a managed collection's only handle source is its own DIM, which calls
   vec_new / map_new and so always yields a genuinely fresh, solely-owned handle.

   A managed local is declared up front (collect_managed, before the body) and its
   slot is zeroed at routine entry. Its DIM then frees the slot's prior handle
   before building the new one, so a collection rebuilt each loop iteration does
   not leak, and every routine exit frees it. All three frees are null-guarded by
   the runtime, so a DIM that has not run yet (slot still zero) is safe. The
   up-front declaration carries a `pending` flag that hides it from name lookup
   until its DIM is reached, so a use before the DIM is still a compile error
   rather than a read of the zero handle. */

/* n is a bare reference to the variable `name`. */
static int
node_is_varref(struct node *n, const char *name)
{
    return n && n->kind == N_VAR && n->name && strcmp(n->name, name) == 0;
}

/* Does node n itself (not its children) use `name` in a way that lets the
   collection handle escape the routine, or reassign/hand-free it? A collection
   handle leaves the routine's control only by being returned, passed to a
   callee (by reference), or aliased by a whole assignment to another name; a
   bare assignment to `name` is a reassignment and FREE name a hand-free. Reads
   (element access, COUNT, HASKEY, APPEND, PRINT, FOR EACH) never capture the
   handle and are not flagged. A collection cannot be an element, a map value, or
   an APPEND value (those types are scalars, records, or record pointers), so
   those positions never carry a collection handle and need no check. */
static int
escapes_here(struct node *n, const char *name)
{
    struct node *arg;

    switch (n->kind) {
    case N_RETURN:
        return node_is_varref(n->a, name);          /* RETURN v */
    case N_ASSIGN:
        if (!n->b && n->name && strcmp(n->name, name) == 0)
            return 1;                               /* v = ...  (reassignment) */
        return node_is_varref(n->a, name);          /* x = v    (alias) */
    case N_FREE:
        return node_is_varref(n->a, name);          /* FREE v */
    case N_CALL:
        for (arg = n->a; arg; arg = arg->next)      /* foo(v) passes by reference */
            if (node_is_varref(arg, name))
                return 1;
        return 0;
    case N_CALLPTR:
        for (arg = n->b; arg; arg = arg->next)
            if (node_is_varref(arg, name))
                return 1;
        return 0;
    case N_METHOD:
        if (node_is_varref(n->a, name))             /* recv.m(...) receiver */
            return 1;
        for (arg = n->b; arg; arg = arg->next)
            if (node_is_varref(arg, name))
                return 1;
        return 0;
    }
    return 0;
}

/* Does the subtree rooted at n (following the ->next sibling chain) use `name`
   in an escaping or disqualifying way? */
static int
uses_escape(struct node *n, const char *name)
{
    for (; n; n = n->next) {
        if (escapes_here(n, name))
            return 1;
        if (n->a && uses_escape(n->a, name))
            return 1;
        if (n->b && uses_escape(n->b, name))
            return 1;
        if (n->c && uses_escape(n->c, name))
            return 1;
        if (n->d && uses_escape(n->d, name))
            return 1;
    }
    return 0;
}

/* How many DIM statements in the subtree name the variable `name` (recursing the
   sibling chain and nested bodies). A managed collection must be DIMed exactly
   once: two DIMs of one name are a duplicate-declaration error (or a type
   conflict), which the plain path must still raise. A re-DIM in a loop is one
   DIM node executed many times, so it counts as one. */
static int
dim_count(struct node *n, const char *name)
{
    int c = 0;

    for (; n; n = n->next) {
        if (n->kind == N_DIM && n->name && strcmp(n->name, name) == 0)
            c++;
        if (n->a) c += dim_count(n->a, name);
        if (n->b) c += dim_count(n->b, name);
        if (n->c) c += dim_count(n->c, name);
        if (n->d) c += dim_count(n->d, name);
    }
    return c;
}

/* The managed local of this name, or -1. */
static int
find_managed(const char *name)
{
    for (int i = 0; i < nvars; i++)
        if (vars[i].managed && strcmp(vars[i].name, name) == 0)
            return i;
    return -1;
}

/* Pre-pass over a routine body: declare every non-escaping local VECTOR/MAP up
   front, zero its slot at entry, and mark it managed. Recurses so a collection
   DIMed inside a loop or conditional is managed too. Runs after the parameters
   are declared and before the body is lowered, so the entry-zero stores sit at
   the top of the frame. */
static void
collect_managed(struct node *n, struct node *body)
{
    for (; n; n = n->next) {
        if (n->kind == N_DIM &&
            (n->op == TY_DECL_VECTOR || n->op == TY_DECL_MAP) &&
            find_managed(n->name) < 0 && dim_count(body, n->name) == 1 &&
            !uses_escape(body, n->name)) {
            int vi = (n->op == TY_DECL_VECTOR) ? declare_vector(n)
                                               : declare_map(n);
            vars[vi].managed = 1;
            vars[vi].pending = 1;       /* hidden until its DIM is reached */
            var_store_ptr(&vars[vi], emit_null_ptr());
        }
        if (n->a) collect_managed(n->a, body);
        if (n->b) collect_managed(n->b, body);
        if (n->c) collect_managed(n->c, body);
        if (n->d) collect_managed(n->d, body);
    }
}

/* Free every managed local collection. Emitted at each routine exit; the slots
   are zeroed at entry and the runtime frees are null-guarded, so freeing one
   whose DIM has not run (or ran in a branch not taken) is a no-op. */
static void
emit_autofrees(void)
{
    for (int i = 0; i < nvars; i++) {
        int h;
        if (!vars[i].managed)
            continue;
        h = var_load_ptr(&vars[i]);
        if (vars[i].is_map)
            emit_call("__basic_map_free", &h, 1);
        else if (vars[i].is_vector)
            emit_call("__basic_vec_free", &h, 1);
    }
}

static void
lower_stmt(struct node *n)
{
    switch (n->kind) {
    case N_DIM:
        if (n->op == TY_DECL_VECTOR) {          /* a growable vector */
            int vi = find_managed(n->name);
            if (vi < 0) {                       /* escaping: declare in place */
                vi = declare_vector(n);
            } else {                            /* managed: free the prior handle */
                int old;
                vars[vi].pending = 0;           /* now in scope from here on */
                old = var_load_ptr(&vars[vi]);
                emit_call("__basic_vec_free", &old, 1);
            }
            construct_vector(vi);
        } else if (n->op == TY_DECL_MAP) {      /* a growable map */
            int vi = find_managed(n->name);
            if (vi < 0) {
                vi = declare_map(n);
            } else {
                int old;
                vars[vi].pending = 0;           /* now in scope from here on */
                old = var_load_ptr(&vars[vi]);
                emit_call("__basic_map_free", &old, 1);
            }
            construct_map(vi);
        } else if (n->op == TY_DECL_RECORD) {   /* a record variable */
            int ri = rec_lookup(n->sval);
            if (ri < 0)
                die("line %d: unknown record type '%s'", n->line, n->sval);
            if (n->a)
                die("line %d: arrays of records are not yet supported", n->line);
            if (rec_tbl[ri].opaque) {
                /* an opaque-type variable is handle-backed (its slot holds a
                   pointer). A local opaque TYPE (known size) is heap-allocated
                   here so a constructor can return it; an imported one has no
                   known size and simply holds a handle assigned from a call. */
                int vi;
                var_declare_record(n->name, ri, 1, n->line);
                vi = var_find(n->name);
                if (rec_tbl[ri].size > 0) {
                    int sz = lower_const32(rec_tbl[ri].size);
                    int h = emit_call_retptr("__scrt_arena_alloc", &sz, 1);
                    var_store_ptr(&vars[vi], h);
                }
            } else {
                var_declare_record(n->name, ri, 0, n->line);
            }
        } else if (n->op == TY_DECL_REF) {      /* a REF pointer variable */
            if (n->a)
                die("line %d: arrays of REF pointers are not yet supported",
                    n->line);
            if (n->velem == TY_DECL_RECORD) {   /* REF <record> */
                int ri = rec_lookup(n->sval);
                int vi;
                if (ri < 0)
                    die("line %d: unknown record type '%s'", n->line, n->sval);
                var_declare_record(n->name, ri, 1, n->line);  /* slot is a pointer */
                vi = var_find(n->name);
                vars[vi].is_ptr = 1;            /* value semantics, zeroed to null */
            } else {                            /* REF INT / FLOAT / BYTE */
                var_declare_ref_scalar(n->name, decl_to_ty(n->velem), n->line);
            }
        } else if (n->op == TY_DECL_PROC && n->a) {
            /* a dispatch table: an array of PROC/FN pointers */
            int dims[MAX_DIMS], nd = 0;
            for (struct node *b = n->a; b; b = b->next) {
                if (nd >= MAX_DIMS)
                    die("line %d: array '%s' has too many dimensions",
                        n->line, n->name);
                dims[nd++] = (int)b->ival;
            }
            var_declare_array(n->name, TY_PROC,
                              ptype_from_node(n->ptype, n->line), dims, nd,
                              n->line);
        } else if (n->op == TY_DECL_PROC) {     /* a procedure-value variable */
            var_declare_proc(n->name, ptype_from_node(n->ptype, n->line),
                             n->line);
        } else if (n->a) {                      /* bounds present: an array */
            int dims[MAX_DIMS], nd = 0;
            for (struct node *b = n->a; b; b = b->next) {
                if (nd >= MAX_DIMS)
                    die("line %d: array '%s' has too many dimensions",
                        n->line, n->name);
                dims[nd++] = (int)b->ival;
            }
            var_declare_array(n->name, decl_to_ty(n->op), -1, dims, nd, n->line);
        } else {
            var_declare(n->name, decl_to_ty(n->op), n->line);
        }
        /* A local's frame slot is not cleared on entry, so zero it: every
           declared variable starts at its zero value (0, 0.0, "" for a STRING,
           a zero-filled array or record). A global sits in zeroed .bss, a vector
           is set by vec_new above, and an opaque handle by its allocation, so
           none of those need this. */
        {
            int vi = var_find(n->name);
            struct var *d = &vars[vi];
            int opaque_handle = d->is_record && rec_tbl[d->rec].opaque &&
                                !d->is_ptr;     /* a REF pointer is zeroed to null */
            if (!d->is_global && !d->is_vector && !d->is_map && !opaque_handle) {
                int z[2];
                z[0] = emit_adl(d->slot);
                z[1] = lower_const32(slot_sizes[d->slot]);
                emit_call("__basic_bzero", z, 2);
            }
            /* A DIM initializer runs after the zero-fill so its values survive;
               a global's baked image is attached instead (no store emitted). */
            if (n->b)
                lower_dim_init(n, d);
        }
        break;

    case N_ASSIGN:
        if (n->b && n->b->kind == N_FIELD) {    /* field target: r.f = expr */
            struct rfield *fld;
            int addr = lower_field_addr(n->b, &fld, n->line);
            if (fld->is_ref && fld->rec < 0) {
                /* a REF <scalar> field: a REF right side (NEW/@x/q/0) reseats the
                   held pointer; a scalar right side writes through to the pointee,
                   exactly as for a REF <scalar> variable. */
                if (rhs_reseats(n->a)) {
                    int p = lower_scalar_ptr_value(n->a, fld->ty, n->line);
                    emit_store_ptr_at(addr, p);
                } else {
                    struct val v = lower_expr(n->a);
                    store_scalar(emit_load_ptr_at(addr), fld->ty, v, n->line,
                                 "the REF pointee");
                }
            } else if (fld->is_ref) {
                /* a REF <record> field takes a pointer value (another REF, NEW, 0) */
                int p = lower_ptr_value(n->a, fld->rec, n->line);
                emit_store_ptr_at(addr, p);
            } else {
                struct val v = lower_expr(n->a);
                store_scalar(addr, fld->ty, v, n->line, "the field");
            }
        } else if (n->b) {                      /* indexed target: a(i) = expr */
            int tvi = var_find(n->b->name);
            if (tvi >= 0 && vars[tvi].ty == TY_RECORD &&
                (vars[tvi].is_vector || vars[tvi].is_array)) {
                /* whole-record element assignment v(i) = r (a block copy) */
                struct var *tv = &vars[tvi];
                int rec, src, dst, cp[3];
                dst = tv->is_vector
                      ? lower_vec_elem_addr(tv, n->b->a, n->line)
                      : lower_elem_addr(tv, n->b->a, n->line, n->b->rcheck);
                src = lower_record_desig(n->a, &rec);
                if (rec != tv->elem_rec)
                    die("line %d: record assignment type mismatch", n->line);
                cp[0] = dst;
                cp[1] = src;
                cp[2] = lower_const32(tv->elem_size);
                emit_call("__basic_blockcopy", cp, 3);
            } else if (tvi >= 0 && vars[tvi].is_vector &&
                       vars[tvi].ty == TY_HANDLE) {
                /* REF-record element reseat: v(i) = <record pointer> (another
                   REF, NEW, or 0), stored as the pointer the element holds */
                struct var *tv = &vars[tvi];
                int p = lower_ptr_value(n->a, tv->elem_rec, n->line);
                emit_store_ptr_at(lower_vec_elem_addr(tv, n->b->a, n->line), p);
            } else if (tvi >= 0 && vars[tvi].is_map &&
                       vars[tvi].map_valty == TY_HANDLE) {
                /* REF-record map value reseat: m(key) = <record pointer> */
                struct var *tv = &vars[tvi];
                int p = lower_ptr_value(n->a, tv->map_valrec, n->line);
                emit_store_ptr_at(lower_map_slot(tv, n->b->a, 1, n->line), p);
            } else if (tvi >= 0 && vars[tvi].is_vector && vars[tvi].elem_is_ref) {
                /* REF-scalar vector element: a REF right side reseats the element
                   pointer, a scalar right side writes through to the pointee */
                struct var *tv = &vars[tvi];
                if (rhs_reseats(n->a)) {
                    int p = lower_scalar_ptr_value(n->a, tv->ty, n->line);
                    emit_store_ptr_at(lower_vec_elem_addr(tv, n->b->a, n->line), p);
                } else {
                    struct val v = lower_expr(n->a);
                    lower_index_store(n->b, v, n->line);    /* write through */
                }
            } else if (tvi >= 0 && vars[tvi].is_map && vars[tvi].map_val_is_ref) {
                /* REF-scalar map value: reseat on a REF right side, else write
                   through to the pointee */
                struct var *tv = &vars[tvi];
                if (rhs_reseats(n->a)) {
                    int p = lower_scalar_ptr_value(n->a, tv->map_valty, n->line);
                    emit_store_ptr_at(lower_map_slot(tv, n->b->a, 1, n->line), p);
                } else {
                    struct val v = lower_expr(n->a);
                    lower_index_store(n->b, v, n->line);    /* write through */
                }
            } else {
                struct val v = lower_expr(n->a);
                lower_index_store(n->b, v, n->line);
            }
        } else {
            int vi = var_find(n->name);
            if (vi < 0)
                die("line %d: undeclared variable '%s'", n->line, n->name);
            if (vars[vi].is_vector) {
                /* a vector variable holds a handle; assignment copies the handle
                   (both names then refer to the same data), like a STRING */
                struct val rv = lower_expr(n->a);
                if (rv.ty != TY_VECTOR)
                    die("line %d: '%s' is a vector and takes a vector value",
                        n->line, n->name);
                var_store_ptr(&vars[vi], rv.temp);
            } else if (var_is_scalar_ptr(&vars[vi])) {
                /* a REF <scalar>: a REF-typed right side reseats the pointer (p =
                   NEW/@x/q/0); a scalar right side writes through to the pointee
                   (p = value stores *p). */
                if (rhs_reseats(n->a)) {
                    int p = lower_scalar_ptr_value(n->a, vars[vi].ty, n->line);
                    var_store_ptr(&vars[vi], p);
                } else {
                    struct val v = lower_expr(n->a);
                    store_scalar(var_load_ptr(&vars[vi]), vars[vi].ty, v,
                                 n->line, "the REF pointee");
                }
            } else if (vars[vi].is_record) {
                if (vars[vi].is_ptr) {
                    /* a REF <record> pointer takes a pointer value (another REF
                       pointer, NEW, or 0), stored into its slot */
                    int p = lower_ptr_value(n->a, vars[vi].rec, n->line);
                    var_store_ptr(&vars[vi], p);
                } else if (rec_tbl[vars[vi].rec].opaque) {
                    /* an opaque handle variable takes a handle value, stored as
                       the pointer in its slot (not a record block copy) */
                    struct val v = lower_expr(n->a);
                    if (v.ty != TY_HANDLE)
                        die("line %d: '%s' is an opaque handle and takes only a "
                            "handle value", n->line, n->name);
                    if (v.rec != vars[vi].rec)
                        die("line %d: '%s' is a %s handle but the value is a %s "
                            "handle", n->line, n->name,
                            handle_type_name(vars[vi].rec),
                            handle_type_name(v.rec));
                    var_store_ptr(&vars[vi], v.temp);
                } else {                        /* whole-record copy */
                    lower_record_assign(&vars[vi], n->a, n->line);
                }
            } else {
                store_var(vi, lower_expr(n->a), n->line);
            }
        }
        break;

    case N_IF:
    case N_WHILE:
    case N_REPEAT:
    case N_FOR:
    case N_FOREACH:
    case N_EXIT:
    case N_CASE:
        lower_control(n);
        break;

    case N_CALL: {
        /* a routine call, or an indirect call through a procedure value when the
           name is a PROC(...)-typed variable rather than a routine */
        int vi;
        if (func_lookup(n->name)) {
            lower_call(n);              /* an FN result in this position is dropped */
        } else if ((vi = var_find(n->name)) >= 0 && vars[vi].ty == TY_PROC &&
                   !vars[vi].is_array && !vars[vi].is_vector) {
            lower_indirect_call(n, vi);
        } else {
            lower_call(n);              /* reports the undefined routine */
        }
        break;
    }

    case N_CALLPTR:
        lower_callptr(n);               /* an FN result in this position is dropped */
        break;

    case N_METHOD:
        lower_method_call(n);           /* an FN method result here is dropped */
        break;

    case N_RETURN: {
        struct ir_insn *ins;
        if (n->a) {
            struct val v;
            if (cur_ret_ty < 0)
                die("line %d: RETURN with a value is only valid in an FN",
                    n->line);
            if (cur_ret_ty == TY_RECORD) {
                /* copy the returned record into the caller's destination, then
                   return that destination pointer as the result */
                int srec, sb = lower_record_desig(n->a, &srec);
                int dst, cargs[3];
                if (srec != cur_ret_rec)
                    die("line %d: this FN returns a %s but a %s is returned",
                        n->line, rec_tbl[cur_ret_rec].name, rec_tbl[srec].name);
                dst = emit_load_ptr(cur_sret_slot);
                cargs[0] = dst;
                cargs[1] = sb;
                cargs[2] = lower_const32(rec_tbl[cur_ret_rec].size);
                emit_call("__basic_blockcopy", cargs, 3);
                emit_autofrees();
                dst = emit_load_ptr(cur_sret_slot);     /* reload across frees */
                ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);  /* a pointer result */
                ins->a = dst;
                break;
            }
            if (cur_ret_ty == TY_REF) {
                /* return a REF <scalar> pointer: the held pointer, not its
                   pointee (RETURN @g / NEW / a REF variable, or 0 for null) */
                int p = lower_scalar_ptr_value(n->a, cur_ret_rec, n->line);
                emit_autofrees();
                ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);
                ins->a = p;
                break;
            }
            /* RETURN 0 from a handle/pointer FN yields a null pointer. */
            if (cur_ret_ty == TY_HANDLE && n->a->kind == N_INT && n->a->ival == 0)
                v = (struct val){ emit_null_ptr(), TY_HANDLE, cur_ret_rec };
            else
                v = lower_expr(n->a);
            /* The return value is in v.temp (held live across the frees); an
               eligible collection never escapes, so it is never the value. */
            emit_autofrees();
            if (cur_ret_ty == TY_STRING) {
                if (v.ty != TY_STRING)
                    die("line %d: an FN of STRING must RETURN a STRING",
                        n->line);
                ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);   /* pointer handle */
                ins->a = v.temp;
            } else if (cur_ret_ty == TY_HANDLE) {
                if (v.ty != TY_HANDLE)
                    die("line %d: an FN of an opaque TYPE must RETURN a handle "
                        "of that type", n->line);
                if (v.rec != cur_ret_rec)
                    die("line %d: this FN returns a %s handle but a %s handle is "
                        "returned", n->line, handle_type_name(cur_ret_rec),
                        handle_type_name(v.rec));
                ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);   /* pointer handle */
                ins->a = v.temp;
            } else if (cur_ret_ty == TY_VECTOR) {
                if (v.ty != TY_VECTOR)
                    die("line %d: an FN of VECTOR must RETURN a vector", n->line);
                ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);   /* pointer handle */
                ins->a = v.temp;
            } else if (cur_ret_ty == TY_FLOAT) {
                int fv = to_float(v);
                ins = emit(IR_FRETV);
                ins->a = fv;
                ins->imm = 0;
            } else {
                int rv;
                if (v.ty != TY_INT && v.ty != TY_BYTE)
                    die("line %d: cannot RETURN that type from an integer FN",
                        n->line);
                rv = v.temp;
                if (cur_ret_ty == TY_BYTE) {    /* a BYTE result masks to 0..255 */
                    int mask = lower_const64(255).temp;
                    ins = emit(IR_AND64);
                    ins->dst = new_temp();
                    ins->a = rv;
                    ins->b = mask;
                    mark_i64(ins->dst);
                    rv = ins->dst;
                }
                ins = emit(IR_RETV64);
                ins->a = rv;
            }
        } else {
            if (cur_ret_ty >= 0)
                die("line %d: RETURN in an FN must carry a value", n->line);
            emit_autofrees();
            emit(IR_RET);
        }
        break;
    }

    case N_INPUT: {
        /* optional prompt, then read one line and parse a field per target */
        if (n->a) {
            int ph = lower_str_value(n->a).temp;
            emit_call("__basic_write_str", &ph, 1);
        }
        emit_call("__basic_input_begin", NULL, 0);
        for (struct node *t = n->b; t; t = t->next) {
            int vi = var_find(t->name);
            if (vi < 0)
                die("line %d: undeclared variable '%s'", t->line, t->name);
            if (vars[vi].ty == TY_STRING) {
                int h = emit_call_retptr("__basic_input_str", NULL, 0);
                store_var(vi, (struct val){ h, TY_STRING, -1 }, t->line);
            } else if (vars[vi].ty == TY_FLOAT) {
                int bits = emit_call_ret64("__basic_input_float_bits", NULL, 0);
                store_var(vi, bits_to_float(bits), t->line);
            } else {
                int v = emit_call_ret64("__basic_input_int", NULL, 0);
                store_var(vi, (struct val){ v, TY_INT, -1 }, t->line);
            }
        }
        break;
    }

    case N_DATA:
        /* Declarative: the pool builder already absorbed a top-level DATA line.
           A DATA reached here lives inside a routine or block, which is not
           allowed. */
        if (n->op != 1)
            die("line %d: DATA must be a top-level statement", n->line);
        break;

    case N_READ:
        for (struct node *t = n->a; t; t = t->next)
            lower_read_target(t);
        break;

    case N_RESTORE:
        emit_call("__basic_data_restore", NULL, 0);
        break;

    case N_PRINT:
        lower_print(n);
        break;

    case N_WAIT: {
        struct val ms = lower_expr(n->a);
        int arg;
        if (ms.ty != TY_INT && ms.ty != TY_BYTE)
            die("line %d: WAIT needs an integer number of milliseconds",
                n->line);
        arg = as_i32(ms);
        emit_call("__basic_wait", &arg, 1);
        break;
    }

    case N_APPEND: {
        int vi = var_find(n->a->name);
        struct var *v;
        struct val val;
        int h, addr;

        if (vi < 0)
            die("line %d: undeclared vector '%s'", n->line, n->a->name);
        v = &vars[vi];
        if (!v->is_vector)
            die("line %d: APPEND needs a vector; '%s' is not one",
                n->line, n->a->name);
        if (v->ty == TY_RECORD) {
            /* Append a record element: grow the vector first, then resolve the
               source record address and block-copy its bytes into the new slot.
               Growing before resolving the source keeps the copy correct even
               when the source is an element of this same vector (the grow may
               move the data block, and the later resolve reads the new one). */
            int rec, src, cp[3];
            h = var_load_ptr(v);
            addr = emit_call_retptr("__basic_vec_push", &h, 1);
            src = lower_record_desig(n->b, &rec);
            if (rec != v->elem_rec)
                die("line %d: APPEND value is the wrong record type", n->line);
            cp[0] = addr;
            cp[1] = src;
            cp[2] = lower_const32(v->elem_size);
            emit_call("__basic_blockcopy", cp, 3);
            break;
        }
        if (v->ty == TY_HANDLE) {
            /* Append a record pointer: evaluate the pointer value first, then
               grow the vector and store the pointer into the new element. */
            int p = lower_ptr_value(n->b, v->elem_rec, n->line);
            h = var_load_ptr(v);
            addr = emit_call_retptr("__basic_vec_push", &h, 1);
            emit_store_ptr_at(addr, p);
            break;
        }
        if (v->elem_is_ref) {
            /* Append a REF <scalar> pointer: evaluate the pointer value (NEW,
               @global, another REF, or 0), grow, and store it into the new slot. */
            int p = lower_scalar_ptr_value(n->b, v->ty, n->line);
            h = var_load_ptr(v);
            addr = emit_call_retptr("__basic_vec_push", &h, 1);
            emit_store_ptr_at(addr, p);
            break;
        }
        if (v->ty == TY_PROC) {
            /* Append a PROC/FN pointer: evaluate and signature-check it, then
               grow the vector and store the code pointer into the new element. */
            val = lower_expr(n->b);
            if (val.ty != TY_PROC)
                die("line %d: APPEND to the dispatch table '%s' needs a PROC/FN "
                    "pointer (@routine)", n->line, n->a->name);
            if (val.rec != v->elem_rec)
                die("line %d: the pointer appended to '%s' has a different "
                    "signature", n->line, n->a->name);
            h = var_load_ptr(v);
            addr = emit_call_retptr("__basic_vec_push", &h, 1);
            emit_store_ptr_at(addr, val.temp);
            break;
        }
        /* Evaluate the value before growing the vector, so a side effect in the
           value expression cannot reallocate the storage under the slot address
           that push returns. */
        val = lower_expr(n->b);
        h = var_load_ptr(v);
        addr = emit_call_retptr("__basic_vec_push", &h, 1);
        store_scalar(addr, v->ty, val, n->line, n->a->name);
        break;
    }

    case N_REMOVE: {
        int vi = var_find(n->a->name);
        struct val iv;
        int args[2];
        struct var *v;

        if (vi < 0)
            die("line %d: undeclared vector or map '%s'", n->line, n->a->name);
        v = &vars[vi];
        if (v->is_map) {
            /* REMOVE m, key: delete one key */
            args[0] = var_load_ptr(v);
            iv = lower_expr(n->b);
            args[1] = iv.temp;
            if (v->map_keykind == 1) {
                if (iv.ty != TY_STRING)
                    die("line %d: this map's key is a STRING", n->line);
                emit_call("__basic_map_remove_s", args, 2);
            } else {
                if (iv.ty != TY_INT && iv.ty != TY_BYTE)
                    die("line %d: this map's key is an INT", n->line);
                emit_call("__basic_map_remove_i", args, 2);
            }
            break;
        }
        if (!v->is_vector)
            die("line %d: REMOVE needs a vector or map; '%s' is not one",
                n->line, n->a->name);
        iv = lower_expr(n->b);
        if (iv.ty != TY_INT && iv.ty != TY_BYTE)
            die("line %d: a vector index must be an integer", n->line);
        args[1] = as_i32(iv);
        args[0] = var_load_ptr(v);
        emit_call("__basic_vec_remove", args, 2);
        break;
    }

    case N_CLEAR: {
        int vi = var_find(n->a->name);
        int h;

        if (vi < 0)
            die("line %d: undeclared vector or map '%s'", n->line, n->a->name);
        if (!vars[vi].is_vector && !vars[vi].is_map)
            die("line %d: CLEAR needs a vector or map; '%s' is not one",
                n->line, n->a->name);
        h = var_load_ptr(&vars[vi]);
        emit_call(vars[vi].is_map ? "__basic_map_clear" : "__basic_vec_clear",
                  &h, 1);
        break;
    }

    case N_END: {
        int args[1];
        args[0] = lower_const32(0);
        emit_call("exit", args, 1);
        break;
    }

    case N_FREE: {
        /* FREE p : release a heap block. p is a REF pointer (a record pointer or
           a scalar pointer); the runtime ignores a null or double free. */
        int rec = -1, p;
        if (n->a->kind != N_VAR && n->a->kind != N_FIELD &&
            n->a->kind != N_CALL)
            die("line %d: FREE needs a REF pointer variable, field, or element",
                n->line);
        if (node_scalar_ptr_pointee(n->a) >= 0)
            p = lower_scalar_ptr_value(n->a, -1, n->line);
        else if (node_is_ptr_expr(n->a) >= 0)
            p = lower_record_desig(n->a, &rec);     /* the pointer the REF holds */
        else
            die("line %d: FREE needs a REF pointer (not a by-value record or a "
                "scalar)", n->line);
        emit_call("__basic_heap_free", &p, 1);
        break;
    }

    default:
        die("lower: unexpected statement node %d", n->kind);
    }
}

/* Is this top-level node a definition (not an executable module statement)? An
   exported CONST carries an N_CONST node for the interface writer but produces no
   code, so it counts as a definition. */
static int
is_def_node(struct node *n)
{
    return n->kind == N_PROC || n->kind == N_FN || n->kind == N_TYPE ||
           n->kind == N_CONST || n->kind == N_IMPORT;
}

/* Start a new function: fresh per-function scratch (slots, variables, temp
   flags, loop stack) and the IR function object. */
static struct ir_func *
begin_func(const char *name)
{
    struct ir_func *fn = ir_new_func(lower_arena, name);

    cur_fn = fn;
    slot_sizes = NULL; nslots = 0; slot_cap = 0;
    vars = NULL; nvars = 0; var_cap = 0;
    temp_i64 = NULL; temp_i64_cap = 0;
    temp_float = NULL; temp_float_cap = 0;
    temp_ptr = NULL; temp_ptr_cap = 0;
    loop_sp = 0;
    return fn;
}

/* Finish a function: copy the slot sizes into the arena and free the scratch. */
static void
end_func(struct ir_func *fn, int nparams)
{
    fn->nparams = nparams;
    fn->nslots = nslots;
    if (nslots > 0) {
        fn->slot_size = arena_alloc(lower_arena, nslots * sizeof(int));
        memcpy(fn->slot_size, slot_sizes, nslots * sizeof(int));
    }
    free(slot_sizes); slot_sizes = NULL; nslots = 0; slot_cap = 0;
    free(vars); vars = NULL; nvars = 0; var_cap = 0;
    free(temp_i64); temp_i64 = NULL; temp_i64_cap = 0;
    free(temp_float); temp_float = NULL; temp_float_cap = 0;
    free(temp_ptr); temp_ptr = NULL; temp_ptr_cap = 0;
}

/* Lower one PROC/FN definition. Parameters become the first nparams slots, so
   they are declared before the body (which may DIM further locals). */
static struct ir_func *
lower_user_func(struct node *def)
{
    const char *sym = def->link ? def->link : def->name;   /* mangled for a method */
    struct ir_func *fn = begin_func(sym);
    struct ir_insn *ins;
    int np = 0;
    int pfloat[MAX_PARAMS];
    int any_float = 0;

    cur_ret_ty = (def->kind == N_FN) ? fn_ret_ty(def) : -1;
    if (cur_ret_ty == TY_HANDLE || cur_ret_ty == TY_RECORD)
        cur_ret_rec = rec_lookup(def->sval);
    else if (cur_ret_ty == TY_REF)
        cur_ret_rec = decl_to_ty(def->velem);   /* the pointee scalar type */
    else
        cur_ret_rec = -1;
    cur_sret_slot = -1;

    /* A by-value record return uses a hidden first parameter: a pointer to
       caller-allocated storage for the result (the sret pointer). Declared ahead
       of the user parameters, it takes slot 0 / argument 0; RETURN copies the
       record there and returns the pointer. The name is unspellable, so it never
       collides with a user identifier. */
    if (cur_ret_ty == TY_RECORD) {
        var_declare_record("\x01sret", cur_ret_rec, 1, def->line);
        cur_sret_slot = vars[var_find("\x01sret")].slot;
        if (np < MAX_PARAMS)
            pfloat[np] = 0;
        np++;
    }

    for (struct node *pm = def->a; pm; pm = pm->next) {
        int is_float_param = 0;
        if (pm->op == TY_DECL_RECORD) {
            int ri = rec_lookup(pm->sval);
            if (ri < 0)
                die("line %d: unknown record type '%s'", def->line, pm->sval);
            /* a record parameter is REF: the slot holds a pointer */
            var_declare_record(pm->name, ri, 1, def->line);
        } else if (pm->op == TY_DECL_REF) {
            /* a REF pointer parameter: its slot holds the pointer the caller
               passes; it reads, assigns, and compares as a pointer */
            if (pm->velem == TY_DECL_RECORD) {  /* REF <record> */
                int ri = rec_lookup(pm->sval);
                int vi;
                if (ri < 0)
                    die("line %d: unknown record type '%s'", def->line, pm->sval);
                var_declare_record(pm->name, ri, 1, def->line);
                vi = var_find(pm->name);
                vars[vi].is_ptr = 1;
            } else {                            /* REF INT / FLOAT / BYTE */
                var_declare_ref_scalar(pm->name, decl_to_ty(pm->velem), def->line);
            }
        } else if (pm->op == TY_DECL_VECTOR) {
            /* a vector parameter: its slot holds the handle the caller passes */
            int ety, erec = -1;
            if (pm->velem == TY_DECL_RECORD) {
                erec = rec_lookup(pm->sval);
                if (erec < 0)
                    die("line %d: unknown record type '%s'", def->line, pm->sval);
                ety = TY_RECORD;
            } else if (pm->velem == TY_DECL_REF) {  /* VECTOR OF REF <record> */
                erec = rec_lookup(pm->sval);
                if (erec < 0)
                    die("line %d: unknown record type '%s'", def->line, pm->sval);
                ety = TY_HANDLE;
            } else if (pm->velem == TY_DECL_PROC) {  /* VECTOR OF PROC/FN pointer */
                erec = ptype_from_node(pm->ptype, def->line);
                ety = TY_PROC;
            } else {
                ety = decl_to_ty(pm->velem);
            }
            var_declare_vector(pm->name, ety, erec, def->line);
        } else if (pm->op == TY_DECL_MAP) {
            /* a map parameter: its slot holds the handle the caller passes */
            int valty, valrec = -1;
            if (pm->mval == TY_DECL_REF) {      /* MAP OF K TO REF <record> */
                valrec = rec_lookup(pm->sval);
                if (valrec < 0)
                    die("line %d: unknown record type '%s'", def->line, pm->sval);
                valty = TY_HANDLE;
            } else {
                valty = decl_to_ty(pm->mval);
            }
            var_declare_map(pm->name, (pm->mkey == TY_DECL_STRING) ? 1 : 0,
                            valty, valrec, def->line);
        } else if (pm->op == TY_DECL_PROC) {
            /* a procedure-value parameter: its slot holds the code pointer the
               caller passes (a pointer-width integer register, class 0) */
            var_declare_proc(pm->name, ptype_from_node(pm->ptype, def->line),
                             def->line);
        } else {
            int ty = decl_to_ty(pm->op);
            var_declare(pm->name, ty, def->line);
            is_float_param = (ty == TY_FLOAT);
        }
        if (np < MAX_PARAMS)
            pfloat[np] = is_float_param;
        any_float |= is_float_param;
        np++;
    }

    /* Thread the float parameter classes to the register psABI. A FLOAT
       parameter rides a hardware float register (xmm on x86-64 System V, d on
       AArch64 AAPCS), so the selector backends need its class; integer and
       pointer parameters default to class 0. The ILP32 soft-float targets
       (ColdFire, rv32, MIPS) pass every argument in integer registers or on the
       stack, so they ignore these arrays, but a BASIC FLOAT is always a double
       (param_fw 0), which is their default, so setting them is harmless there. */
    if (any_float && np <= MAX_PARAMS) {
        fn->param_class = arena_zalloc(lower_arena, np * sizeof(int));
        fn->param_neb = arena_zalloc(lower_arena, np * sizeof(signed char));
        fn->param_cls = arena_zalloc(lower_arena,
                                     4 * np * sizeof(signed char));
        fn->param_fw = arena_zalloc(lower_arena, np * sizeof(signed char));
        for (int i = 0; i < np; i++) {
            fn->param_neb[i] = 1;
            fn->param_class[i] = pfloat[i];
            fn->param_cls[4 * i] = (signed char)pfloat[i];
            fn->param_cls[4 * i + 1] = -1;
            fn->param_cls[4 * i + 2] = -1;
            fn->param_cls[4 * i + 3] = -1;
            fn->param_fw[i] = 0;        /* BASIC FLOAT is always a double */
        }
    }

    ins = emit(IR_FUNC);
    ins->sym = arena_strdup(lower_arena, sym);
    ins->nargs = np;

    collect_managed(def->b, def->b);
    lower_stmt_list(def->b);

    /* Reclaim the eligible local collections on the fall-through path, then the
       fallback return. A body that always returns makes this unreachable, like
       the fallback itself. */
    emit_autofrees();

    /* A fallback return keeps codegen valid when control reaches the end. An FN
       that can fall off its end without RETURN is a spec error not yet
       diagnosed; it gets a defined zero result here. */
    if (cur_ret_ty == TY_FLOAT) {
        struct val z = lower_const_float(0.0);
        ins = emit(IR_FRETV); ins->a = z.temp; ins->imm = 0;
    } else if (cur_ret_ty == TY_STRING || cur_ret_ty == TY_HANDLE) {
        /* NULL handle, pointer-width */
        if (BAS_LP64) {
            ins = emit(IR_RETV64); ins->a = lower_const64(0).temp;
        } else {
            ins = emit(IR_RETV); ins->a = lower_const32(0);
        }
    } else if (cur_ret_ty == TY_RECORD) {
        /* no RETURN reached: hand back the (zero-filled) destination pointer */
        ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);
        ins->a = emit_load_ptr(cur_sret_slot);
    } else if (cur_ret_ty == TY_REF) {
        /* no RETURN reached: a null scalar pointer, pointer-width */
        ins = emit(BAS_LP64 ? IR_RETV64 : IR_RETV);
        ins->a = emit_null_ptr();
    } else if (cur_ret_ty >= 0) {
        struct val z = lower_const64(0);
        ins = emit(IR_RETV64); ins->a = z.temp;
    } else {
        emit(IR_RET);
    }
    emit(IR_ENDF);

    end_func(fn, np);
    return fn;
}

struct ir_program *
lower_program(struct arena *a, struct node *ast)
{
    struct ir_program *prog;
    struct ir_func *main_fn, **fn_tail;
    struct ir_insn *ins;
    struct node *s;
    int args[1];

    lower_arena = a;
    prog = arena_zalloc(a, sizeof(*prog));
    cur_prog = prog;

    func_tbl = NULL; nfunc = 0; func_cap = 0;
    /* The rec table outlives lowering: bmi_write queries it after this returns,
       to export a record type by value. Free any prior one here instead of at
       the end, so it stays valid for that read. */
    free(rec_tbl); rec_tbl = NULL; nrec = 0; rec_cap = 0;
    gvars = NULL; ngvars = 0; gvar_cap = 0;
    cur_scope_global = 0;
    strctr = 0;

    if (!ast || ast->kind != N_PROGRAM)
        die("lower: expected a program node");

    /* pass 1a: record types first (local, then imported opaque ones), so routine
       signatures and DIMs can name them. pass 1b: routine signatures, so a call
       may precede its definition (and forward DECLAREs are honoured), followed by
       the imported routines. */
    for (s = ast->a; s; s = s->next)
        if (s->kind == N_TYPE)
            rec_register(s);
    for (s = ast->a; s; s = s->next)
        if (s->kind == N_IMPORT && s->imp->kind == BMI_TYPE) {
            if (s->imp->is_record)      /* a transparent record (returned by value) */
                rec_register_transparent(s->imp, s->sval);
            else
                rec_register_opaque(s->name);   /* dotted key for a qualified import */
        }
    for (s = ast->a; s; s = s->next)
        if (s->kind == N_PROC || s->kind == N_FN)
            func_register(s);
    for (s = ast->a; s; s = s->next)
        if (s->kind == N_IMPORT && s->imp->kind != BMI_TYPE)
            func_register_import(s->name, s->imp, s->sval);

    /* A file headed by MODULE is a library: it has no entry point, and only its
       exported routines are globally visible. A program instead forms a main
       function from its module-scope statements. */
    if (ast->name) {
        for (s = ast->a; s; s = s->next)
            if (!is_def_node(s))
                die("line %d: a MODULE has no top-level statements", s->line);
        prog->funcs = NULL;
        fn_tail = &prog->funcs;
    } else {
        main_fn = begin_func("main");
        cur_ret_ty = -1;
        cur_ret_rec = -1;
        ins = emit(IR_FUNC);
        ins->sym = arena_strdup(a, "main");
        ins->nargs = 0;
        /* Module-scope DIMs declare globals (visible in every routine); the main
           program's own statements run here in source order. */
        cur_scope_global = 1;
        build_data_pool(ast->a);
        if (data_count > 0) {
            int ini[4];
            ini[0] = emit_lea_sym(data_tag_sym);
            ini[1] = emit_lea_sym(data_num_sym);
            ini[2] = emit_lea_sym(data_str_sym);
            ini[3] = lower_const32(data_count);
            emit_call("__basic_data_init", ini, 4);
        }
        for (s = ast->a; s; s = s->next)
            if (!is_def_node(s))
                lower_stmt(s);
        cur_scope_global = 0;
        args[0] = lower_const32(0);             /* implicit exit(0) */
        emit_call("exit", args, 1);
        ins = emit(IR_RETV);
        ins->a = lower_const32(0);
        emit(IR_ENDF);
        end_func(main_fn, 0);

        prog->funcs = main_fn;
        fn_tail = &main_fn->next;
    }

    /* each PROC/FN with a body becomes its own function (forward DECLAREs,
       marked ival = 1, have no body and emit nothing). In a module, only an
       EXPORTed routine is global; the rest are file-local. */
    for (s = ast->a; s; s = s->next)
        if ((s->kind == N_PROC || s->kind == N_FN) && !s->ival) {
            struct ir_func *fn = lower_user_func(s);
            if (ast->name)
                fn->is_local = !s->is_export;
            *fn_tail = fn;
            fn_tail = &fn->next;
        }
    *fn_tail = NULL;

    free(func_tbl); func_tbl = NULL; nfunc = 0; func_cap = 0;
    /* rec_tbl is intentionally kept (freed at the next lower_program): see the
       note at the top of this function. */
    free(gvars); gvars = NULL; ngvars = 0; gvar_cap = 0;

    return prog;
}
