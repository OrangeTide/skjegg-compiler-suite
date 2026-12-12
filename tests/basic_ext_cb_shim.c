/* A C shim for the BASIC procedure-value callback test. cb_run takes a BASIC
   procedure value (a PROC(FLOAT), which is a void (*)(double) code pointer) and
   calls it back once per step, the way a host drawing API drives a per-frame
   callback. It proves a BASIC @name value crosses an EXTERNAL boundary and is
   callable by foreign code on a real target, the mechanism a BASIC canvas
   module's RequestFrame uses. */

void
cb_run(void (*cb)(double))
{
    cb(1.5);
    cb(2.5);
    cb(4.0);
}
