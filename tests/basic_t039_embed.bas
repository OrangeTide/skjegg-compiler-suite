REM EMBED record composition, seeded from blep8's selftest_rec. A field line
REM EMBED T lays T's fields in and promotes them, so they are reached directly.
REM A record that embeds T (transitively) may be passed where T or REF T is
REM expected, with the base adjusted to the embedded part, at a zero or nonzero
REM offset. Composition only: no inheritance.

TYPE Point
  x AS INT
  y AS INT
ENDTYPE

TYPE Entity
  EMBED Point           ' promotes x, y at offset 0
  hp AS INT
ENDTYPE

TYPE Sprite
  EMBED Entity          ' transitively promotes x, y, hp
  frame AS BYTE
ENDTYPE

TYPE Unit
  tag AS INT            ' pushes the embed to a nonzero offset
  EMBED Point
  extra AS INT
ENDTYPE

FN midx(REF p AS Point) AS INT
  RETURN p.x
ENDFN

PROC hurt(REF e AS Entity, d AS INT)
  e.hp = e.hp - d
ENDPROC

DIM s AS Sprite
DIM u AS Unit

s.x = 10 : s.y = 20 : s.hp = 100 : s.frame = 200
PRINT "promoted="; s.x; " "; s.y; " "; s.hp; " "; s.frame
PRINT "upcast_point="; midx(s)
hurt(s, 30)
PRINT "upcast_entity_hp="; s.hp

u.tag = 7 : u.x = 3 : u.y = 4 : u.extra = 9
PRINT "nonzero="; u.tag; " "; u.x; " "; u.y; " "; u.extra
PRINT "upcast_nonzero="; midx(u)
PRINT "whole="; u
END
