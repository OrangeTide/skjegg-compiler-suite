/* va_rv64.c - RISC-V RV64 (LP64) va_arg helper for skj-cc.

   Like va_rv.c, but for LP64: skjegg routes every unnamed argument of a
   variadic call onto the caller's outgoing stack block (rv_abi_assign's
   first_vararg path in rv64_select.c), each in one 8-byte doubleword slot. The
   backend's IR_VA_START points overflow_arg_area at the first unnamed argument;
   cc lowers va_arg to a call to __va_arg, which 8-aligns the cursor, returns a
   pointer to the slot, and advances by 8. An int reads the low 4 bytes of its
   doubleword (little-endian), so returning the slot pointer works for every
   kind. Self-consistent for skj -> skj, not the standard RISC-V variadic ABI. */

struct __va_list_tag {
    unsigned gp_offset;
    unsigned fp_offset;
    void *overflow_arg_area;
    void *reg_save_area;
};

/* kind: 0 = 32-bit int/float-in-gpr, 1 = double, 2 = 64-bit integer/pointer.
   On LP64 every unnamed scalar occupies one 8-byte, 8-aligned slot. */
void *
__va_arg(struct __va_list_tag *ap, int kind)
{
    char *p = ap->overflow_arg_area;
    void *r;

    (void)kind;
    p = (char *)(((unsigned long)p + 7u) & ~(unsigned long)7u);
    r = p;
    p += 8;
    ap->overflow_arg_area = p;
    return r;
}
