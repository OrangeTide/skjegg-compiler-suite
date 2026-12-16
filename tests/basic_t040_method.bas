REM Type-scoped methods, seeded from blep8's selftest_method. A PROC or FN may
REM name a receiver in parentheses before the method name; the receiver passes
REM by reference. The same method name may exist on several types (resolved at
REM compile time by the receiver's type). A method of an embedded type is
REM callable on the outer record, with the receiver adjusted to the embedded
REM part, at a zero or nonzero offset. Methods also work on a vector element.

TYPE Point
  x AS INT
  y AS INT
ENDTYPE

TYPE Counter
  v AS INT
ENDTYPE

TYPE Unit
  tag AS INT          ' pushes the embed to a nonzero offset
  EMBED Point
  hp AS INT
ENDTYPE

PROC (self AS Point) shift(dx AS INT, dy AS INT)
  self.x = self.x + dx
  self.y = self.y + dy
ENDPROC

FN (self AS Point) sum() AS INT
  RETURN self.x + self.y
ENDFN

PROC (self AS Counter) bump()
  self.v = self.v + 1
ENDPROC

PROC (self AS Unit) bump()        ' same method name as Counter.bump
  self.hp = self.hp + 5
ENDPROC

FN (self AS Point) scaled(k AS FLOAT) AS FLOAT
  RETURN FLOAT(self.x) * k + FLOAT(self.y)
ENDFN

DIM u AS Unit
DIM c AS Counter
DIM squad AS VECTOR OF Unit
DIM one AS Unit

u.tag = 7 : u.x = 10 : u.y = 20 : u.hp = 100
u.shift(3, 4)                     ' Point.shift promoted onto Unit (nonzero offset)
PRINT "promoted="; u.x; " "; u.y; " "; u.tag
PRINT "fn_method="; u.sum()
u.bump()                          ' Unit.bump, not Counter.bump
PRINT "own="; u.hp
c.v = 40 : c.bump()               ' Counter.bump, same name, different type
PRINT "other_type="; c.v
PRINT "float_method="; INT(u.scaled(FLOAT(2)))

one.hp = 60 : one.x = 1 : one.y = 2
APPEND squad, one
squad(0).bump()
squad(0).shift(5, 6)
PRINT "elem="; squad(0).hp; " "; squad(0).sum()
END
