REM A module that returns a record by value. Shapes exports Vec2 and two FNs
REM that build one from integers. Vec2 is not opaque, so the .bmi carries its
REM transparent layout and the returns cross as "record Vec2", letting an
REM importer allocate the result, assign it, read its fields, and chain.
MODULE Shapes

TYPE Vec2
  x AS INT
  y AS INT
ENDTYPE

EXPORT FN mk(ax AS INT, ay AS INT) AS Vec2
  DIM v AS Vec2
  v.x = ax
  v.y = ay
  RETURN v
ENDFN

EXPORT FN scaled(k AS INT, ax AS INT, ay AS INT) AS Vec2
  DIM v AS Vec2
  v.x = ax * k
  v.y = ay * k
  RETURN v
ENDFN
