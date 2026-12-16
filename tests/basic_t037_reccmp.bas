REM Whole-record '=' / '<>' and PRINT of a whole record, seeded from blep8's
REM record-equality and record-print features. Our records are flat (scalar and
REM STRING fields), so equality is field by field: scalars by value, a STRING
REM field by its bytes. PRINT writes the fields in order, space-separated.

TYPE Mix
  n AS INT
  b AS BYTE
  r AS FLOAT
  s AS STRING
ENDTYPE

DIM a AS Mix
DIM c AS Mix
DIM v AS VECTOR OF Mix

a.n = 7 : a.b = 200 : a.r = 1.25 : a.s = "hi"
c.n = 7 : c.b = 200 : c.r = 1.25 : c.s = "hi"
PRINT "eq="; a = c
PRINT "ne="; a <> c

c.s = "ho"
PRINT "str_ne="; a = c
c.s = "hi" : c.r = 2.5
PRINT "flt_ne="; a = c
c.r = 1.25 : c.b = 199
PRINT "byte_ne="; a = c
c.b = 200 : c.n = 8
PRINT "int_ne="; a = c

PRINT "rec="; a

APPEND v, a
PRINT "velem_eq="; v(0) = a
v(0).n = 42
PRINT "velem_ne="; v(0) = a
PRINT "velem="; v(0)
END
