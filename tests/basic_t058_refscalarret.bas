REM An FN may return a REF to a scalar: a pointer to an INT/FLOAT/BYTE. The
REM returned pointer follows the REF-scalar rules. Read in value position it
REM dereferences to the pointee; a REF variable reseats from it; a scalar written
REM through it reaches the pointee; it compares by identity. The pointer may be
REM @global, a REF variable, or a fresh NEW. Values are exact on every backend.
DIM g AS INT
g = 10

FN gp() AS REF INT
  RETURN @g
ENDFN

PRINT gp()

DIM r AS REF INT
r = gp()
r = 42
PRINT g

IF gp() = r THEN
  PRINT 1
ELSE
  PRINT 0
ENDIF

FN mk() AS REF INT
  DIM p AS REF INT
  p = NEW INT
  p = 7
  RETURN p
ENDFN

DIM q AS REF INT
q = mk()
PRINT q
q = q + 1
PRINT q
END
