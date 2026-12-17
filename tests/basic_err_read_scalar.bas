REM READ targets a scalar; a whole record is not a valid target.
TYPE Pair
  a AS INT
  b AS INT
ENDTYPE
DIM r AS Pair
READ r
DATA 1, 2
END
