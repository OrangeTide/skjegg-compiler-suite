/* cc_t124_alias.c : __attribute__((alias("target"))) makes a second symbol name
   for a definition in the same translation unit.  The toolchain emits the alias
   as a co-located label just before the target's own label (the in-tree
   assemblers do not honour .set), so both names resolve to one address and the
   program links and runs on every backend.  A function alias and a data alias
   are exercised.  Returns 42. */

int
real_add(int x)
{
    return x + 5;
}

/* my_add names real_add; calling it calls real_add */
int my_add(int x) __attribute__((alias("real_add")));

int real_val = 20;

/* my_val names real_val; reading it reads real_val */
int my_val __attribute__((alias("real_val")));

int
main(void)
{
    return my_add(17) + my_val;         /* (17 + 5) + 20 = 42 */
}
