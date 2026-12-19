/* cc_t119_section.c : __attribute__((section("name"))) placement on a function
   and on globals (initialized, read-only, and zero-filled).  The toolchain
   emits each named section and the default linker script globs the
   base-prefixed names (.text.* / .rodata.* / .data.* / .bss.*) back into the
   standard output sections, so the program links and runs on every backend.
   Placement of arbitrary (non-prefixed) section names is a from-object check,
   not exercised here, since a bare name's run-time placement is linker-script
   dependent. */

int boot_flag __attribute__((section(".data.boot"))) = 10;
const int magic __attribute__((section(".rodata.magic"))) = 20;
int scratch __attribute__((section(".bss.scratch")));

__attribute__((section(".text.hot")))
static int
addk(int x)
{
    return x + scratch;
}

int
main(void)
{
    scratch = 12;
    return addk(boot_flag) + magic;     /* 10 + 12 + 20 = 42 */
}
