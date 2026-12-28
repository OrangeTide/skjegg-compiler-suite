/* va_tms9995.c - TMS9995 va_arg helper for skj-cc.

   The toolkit calling convention pushes every argument on the caller's stack
   (caller pops), so there is no register save area: the varargs sit
   contiguously just past the named parameters.  The backend's IR_VA_START
   points overflow_arg_area at the first unnamed argument; cc lowers va_arg to
   a call to __va_arg, which returns a pointer to the next slot and advances
   the va_list by the slot size.  The stack is word (2-byte) granular, so an
   int or pointer occupies one word and a 64-bit value (double or long long)
   four.  Compiled by skj-cc-tms9995 itself, so the struct uses the target's
   own 2-byte unsigned and pointer widths. */

struct __va_list_tag {
    unsigned gp_offset;
    unsigned fp_offset;
    void *overflow_arg_area;
    void *reg_save_area;
};

/* kind: 0 = int/pointer (2 bytes), 1 = double, 2 = 64-bit integer (8 bytes) */
void *
__va_arg(struct __va_list_tag *ap, int kind)
{
    void *p = ap->overflow_arg_area;
    ap->overflow_arg_area = (char *)p + (kind == 0 ? 2 : 8);
    return p;
}
