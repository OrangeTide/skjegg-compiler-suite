{ Regression: calling an `external` (void) procedure must lower to a void call,
  not a result-capturing one.  Capturing a result is harmless on a register
  target (the unused value sits in a0) but invalid on WASM, where the void
  callee leaves nothing on the stack for the result's local.set.  These bind to
  runtime void procedures every backend provides: a paramless one and one with a
  scalar argument. }
program ExtProc;
procedure __pascal_randomize; external cdecl;
procedure __pascal_set_iocheck(on: LongInt); external cdecl;
begin
  __pascal_randomize;
  __pascal_set_iocheck(1);
  writeln('ok');
end.
