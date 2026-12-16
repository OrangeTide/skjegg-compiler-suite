REM MAP OF K TO V associative arrays, seeded from blep8's selftest_map. INT and
REM STRING keys, value read-back, COUNT, overwrite in place, HASKEY, REMOVE,
REM CLEAR and reuse, FLOAT values, a long bucket chain, a by-reference map
REM parameter, a non-escaping local map, and a reentrant key expression.

DIM a AS MAP OF INT TO INT
DIM s AS MAP OF STRING TO INT
DIM f AS MAP OF INT TO FLOAT
DIM g AS MAP OF INT TO INT
DIM big AS MAP OF INT TO INT
DIM rk AS MAP OF INT TO INT
DIM i AS INT

PROC fill(m AS MAP OF INT TO INT)
  m(10) = 111
  m(20) = 222
ENDPROC

FN localsum() AS INT
  DIM t AS MAP OF INT TO INT
  t(5) = 7
  t(9) = 3
  RETURN t(5) + t(9)
ENDFN

REM runs a map of its own, then returns 2, so it exercises a nested map
REM operation while a key is being evaluated
FN keytwo() AS INT
  DIM t AS MAP OF INT TO INT
  t(0) = 9
  RETURN 2
ENDFN

a(1) = 100 : a(2) = 200 : a(3) = 300
PRINT "count="; COUNT(a)
PRINT "k2="; a(2)
a(2) = 999
PRINT "ovr="; a(2); " count="; COUNT(a)
PRINT "has3="; HASKEY(a, 3); " has7="; HASKEY(a, 7)

s("hero") = 1 : s("boss") = 2 : s("npc") = 3
PRINT "scount="; COUNT(s); " boss="; s("boss")
PRINT "shas="; HASKEY(s, "hero"); HASKEY(s, "ogre")

REMOVE a, 2
PRINT "rm count="; COUNT(a); " has2="; HASKEY(a, 2); " k1="; a(1)
CLEAR a
PRINT "clr="; COUNT(a); " missing="; a(99)
a(42) = 7
PRINT "reuse="; COUNT(a); " "; a(42)

f(1) = 3.5 : f(2) = 1.25
PRINT "f="; f(1); " "; f(2); " "; COUNT(f)

FOR i = 0 TO 199
  big(i) = i * 2
NEXT i
PRINT "big="; COUNT(big); " "; big(0); " "; big(100); " "; big(199)

fill(g)
PRINT "byref="; COUNT(g); " "; g(10); " "; g(20)

rk(keytwo()) = 500
PRINT "reentrant="; rk(2); " count="; COUNT(rk)

PRINT "localsum="; localsum()
END
