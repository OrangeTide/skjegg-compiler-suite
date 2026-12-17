REM Generalized REF phase 2: a MAP OF K TO REF <record> maps keys to record
REM pointers. A value reads as a record handle (reached through a field, compared
REM by identity, and FREEd); assigning a value reseats the pointer. An absent key
REM reads as null. Values are exact, so the output matches on every backend.

TYPE Player
  score AS INT
  lives AS INT
ENDTYPE

DIM m AS MAP OF STRING TO REF Player
DIM n AS MAP OF INT TO REF Player
DIM p AS REF Player

REM insert fresh allocations, filled through the value handle
p = NEW Player
p.score = 10
p.lives = 3
m("hero") = p

p = NEW Player
p.score = 20
p.lives = 1
m("boss") = p

PRINT "count="; COUNT(m)
PRINT "hero score="; m("hero").score; " lives="; m("hero").lives
PRINT "boss score="; m("boss").score

REM write through a value handle
m("hero").score = 99
PRINT "hero now="; m("hero").score

REM absent key reads as null
IF m("ghost") = 0 THEN PRINT "ghost is null"
PRINT "has hero="; HASKEY(m, "hero"); " has ghost="; HASKEY(m, "ghost")

REM identity: the same key yields the same pointer
IF m("hero") = m("hero") THEN PRINT "identity"
IF m("hero") <> m("boss") THEN PRINT "distinct"

REM an INT-keyed map to the same pointer type
n(1) = m("hero")
PRINT "aliased="; n(1).score
n(1).lives = 7
PRINT "alias lives="; m("hero").lives

REM reseat a value to null, then free the live ones
FREE m("hero")
FREE m("boss")
PRINT "done"
END
