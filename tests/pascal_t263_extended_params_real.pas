program pascal_t263_extended_params;
{ Extended (80-bit) value parameters and extended function results.  A value
  parameter is passed as a copy, so mutating it inside the callee must not
  reach the caller; a function result of type extended is returned through the
  caller's buffer on a software-f80 target and in st0 where native.  A _real
  test: it runs on the host tiers (x86-64 native x87, AArch64 software 80-bit)
  and is excluded from the 64-bit-only ColdFire run. }

{ value parameters mixed with an integer, and an extended result }
function poly(a: extended; k: integer; b, c: extended): extended;
begin
  poly := a * k + b - c;
end;

{ a value parameter mutated in the callee: the caller's argument is unchanged }
function bump(x: extended): extended;
begin
  x := x + 100.0;       { local copy only }
  bump := x;
end;

{ a returned extended fed straight into another call keeps full precision }
function half(x: extended): extended;
begin
  half := x / 2.0;
end;

{ identity through a value parameter: the 16-byte extended value is copied in
  and returned intact, so no precision is lost crossing the boundary }
function idext(x: extended): extended;
begin
  idext := x;
end;

var
  v, r: extended;
  tiny: extended;
  kk: integer;
begin
  { poly(2.5, 3, 10.25, 1.75) = 2.5*3 + 10.25 - 1.75 = 16.0 }
  writeln(trunc(poly(2.5, 3, 10.25, 1.75) * 100.0));   { 1600 }

  { bump returns x+100 but leaves the caller's v intact }
  v := 5.0;
  r := bump(v);
  writeln(trunc(r * 10.0));         { 1050 }
  writeln(trunc(v * 10.0));         { 50, unchanged }

  { nested calls: half(half(10.0)) = 2.5 }
  writeln(trunc(half(half(10.0)) * 10.0));   { 25 }

  { extended precision survives the value-parameter boundary: pass 1 + 2^-60
    through an identity value parameter and it still differs from 1 }
  tiny := 1.0;
  for kk := 1 to 60 do
    tiny := tiny / 2.0;
  if idext(1.0 + tiny) <> 1.0 then writeln(1) else writeln(0);  { 1 }
end.
