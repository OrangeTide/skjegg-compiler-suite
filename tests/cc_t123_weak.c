/* cc_t123_weak.c : __attribute__((weak)) on a function and on a global emits a
   .weak symbol instead of .globl.  With no strong definition to override it in
   the link, the weak definition is the one used, so the program links and runs
   on every backend.  The strong-overrides-weak case needs a second translation
   unit, which the single-TU cc test harness does not link, so it is checked by
   emitted-assembly inspection rather than here.  Returns 42. */

int weak_base __attribute__((weak)) = 30;

__attribute__((weak))
int
weak_add(int x)
{
    return x + 2;
}

int
main(void)
{
    return weak_add(weak_base) + 10;    /* 30 + 2 + 10 = 42 */
}
