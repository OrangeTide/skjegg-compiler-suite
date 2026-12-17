REM Generalized REF phase 1: typed pointers to scalars (INT, FLOAT, BYTE).
REM A REF <scalar> reads as its pointee (auto-dereference); assigning a REF value
REM (NEW, @variable, another REF, or 0) reseats the pointer, while assigning a
REM scalar value writes through to the pointee. @ takes the address of a global
REM scalar; NEW/FREE allocate and release a heap scalar; 0 is null and REF values
REM compare by identity. All values are exact, so the output matches on every
REM backend.

DIM g1 AS INT
DIM g2 AS INT
DIM gf AS FLOAT
DIM gb AS BYTE

REM swap two INTs through REF parameters and @global arguments
PROC swap(a AS REF INT, b AS REF INT)
  DIM t AS INT
  t = a
  a = b + 0
  b = t
ENDPROC

g1 = 10
g2 = 20
swap(@g1, @g2)
PRINT "g1="; g1
PRINT "g2="; g2

REM heap INT: NEW, write through, read, reseat to null, FREE
DIM p AS REF INT
p = NEW INT
PRINT "fresh="; p
p = 42
PRINT "deref="; p
p = p + 1
PRINT "inc="; p
IF p = 0 THEN PRINT "null=1" ELSE PRINT "null=0"
FREE p
p = 0
IF p = 0 THEN PRINT "nownull=1"

REM @global, pointer copy, and write-through to a global
DIM q AS REF INT
q = @g1
PRINT "q="; q
q = 99
PRINT "g1now="; g1
DIM r AS REF INT
r = q
r = 7
PRINT "alias="; g1

REM REF FLOAT and REF BYTE through @ and write-through
DIM pf AS REF FLOAT
pf = @gf
pf = 2.5
PRINT "gf="; gf
PRINT "pfderef="; pf

DIM pb AS REF BYTE
pb = @gb
pb = 65
PRINT "gb="; gb
PRINT "pbderef="; pb
END
