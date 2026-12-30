program pascal_t262_extended_real;
{ 80-bit extended precision: arithmetic, unary minus, division, a comparison,
  and the extra precision an extended value carries over a double.  A _real
  test, so it runs on the host tiers (x86-64 native x87, AArch64 software 80
  bit) and is excluded from the 64-bit-only ColdFire run. }
var
  a, b, c, d: extended;
  q, n, tiny, sum: extended;
  r: real;
  k: integer;
begin
  a := 1.5;
  b := 2.25;
  c := a * b + 1.0;              { 4.375 }
  d := c - 2.5;                  { 1.875 }
  writeln(trunc(d * 1000.0));    { 1875 }
  q := 9.0 / 4.0;               { 2.25 }
  writeln(trunc(q * 100.0));     { 225 }
  n := -q;
  writeln(trunc(n * 100.0));     { -225 }
  writeln(c);                    { 4.375 }
  { 1 + 2^-60 differs from 1 in 80-bit, where the same sum rounds away in a
    double.  The extended value keeps the bit; narrowing to a real loses it. }
  tiny := 1.0;
  for k := 1 to 60 do
    tiny := tiny / 2.0;
  sum := 1.0 + tiny;
  if sum <> 1.0 then writeln(1) else writeln(0);    { 1: kept in extended }
  r := sum;
  if r = 1.0 then writeln(1) else writeln(0);        { 1: lost in a double }
end.
