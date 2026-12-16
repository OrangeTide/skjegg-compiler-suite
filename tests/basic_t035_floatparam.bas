REM FLOAT parameters and FN returns, seeded from blep8 selftest_floatparam/
REM selftest_floatarr. Exercises what our existing corpus leaves thin: an FN
REM taking a FLOAT and returning INT, an FN returning FLOAT, mixed INT/FLOAT
REM parameters in one signature (frame-offset interleaving), a negative FLOAT
REM argument, a PROC with a FLOAT parameter writing a global FLOAT, and an FN
REM that reads a module-scope FLOAT array. All values are exact binary
REM fractions or integer-valued, so the output is identical on every backend.

DIM g AS FLOAT
DIM a(4) AS FLOAT
DIM m(2, 3) AS FLOAT
DIM i AS INT

FN ftoi(x AS FLOAT) AS INT
  RETURN INT(x)
ENDFN

FN addf(x AS FLOAT, y AS FLOAT) AS FLOAT
  RETURN x + y
ENDFN

REM mixed INT and FLOAT parameters, to exercise the frame offsets
FN mix(k AS INT, x AS FLOAT, y AS FLOAT) AS FLOAT
  RETURN x + y + FLOAT(k)
ENDFN

REM a PROC with a FLOAT parameter writing a global FLOAT
PROC stash(v AS FLOAT)
  g = v + FLOAT(1)
ENDPROC

REM an FN that reads the module-scope FLOAT array
FN total4() AS FLOAT
  DIM s AS FLOAT
  DIM k AS INT
  s = FLOAT(0)
  FOR k = 0 TO 3
    s = s + a(k)
  NEXT k
  RETURN s
ENDFN

PRINT "ftoi="; ftoi(FLOAT(42))
PRINT "addf="; addf(FLOAT(3), FLOAT(4))
PRINT "addfcmp="; addf(FLOAT(10), FLOAT(5)) = FLOAT(15)
PRINT "mix="; INT(mix(100, FLOAT(2), FLOAT(3)))
PRINT "neg="; INT(addf(FLOAT(-8), FLOAT(3)))

g = FLOAT(0)
stash(FLOAT(9))
PRINT "stash="; INT(g)

REM fill the array with halves: a(i) = i / 2, so the sum is 3.0
FOR i = 0 TO 3
  a(i) = FLOAT(i) / FLOAT(2)
NEXT i
PRINT "a3="; a(3)
PRINT "total4="; total4()

REM a two-dimensional FLOAT array element, an exact binary fraction
m(1, 2) = FLOAT(7) / FLOAT(4)
PRINT "m="; m(1, 2)
END
