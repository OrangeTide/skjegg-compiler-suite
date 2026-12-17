REM Generalized REF phase 2: @ takes the address of a local scalar, not only a
REM global. The address of a local is valid while its frame lives, so passing it
REM down into a call is the common, safe use. All values are exact, so the output
REM matches on every backend.

PROC swap(a AS REF INT, b AS REF INT)
  DIM t AS INT
  t = a
  a = b + 0
  b = t
ENDPROC

PROC bump(p AS REF INT)
  p = p + 1
ENDPROC

PROC run()
  REM two locals swapped through their addresses
  DIM x AS INT
  DIM y AS INT
  x = 10
  y = 20
  swap(@x, @y)
  PRINT "x="; x
  PRINT "y="; y

  REM a local addressed by a local REF, then written through it
  DIM n AS INT
  DIM p AS REF INT
  n = 5
  p = @n
  p = p + 100
  PRINT "n="; n
  PRINT "pderef="; p

  REM pass the address of a local into a routine that writes back
  bump(@n)
  PRINT "afterbump="; n

  REM local FLOAT through @ (a BYTE local is not addressable: its slot is
  REM word-sized, so only a global BYTE is a REF BYTE)
  DIM f AS FLOAT
  DIM pf AS REF FLOAT
  f = 1.0
  pf = @f
  pf = 3.5
  PRINT "f="; f
ENDPROC

run()
END
