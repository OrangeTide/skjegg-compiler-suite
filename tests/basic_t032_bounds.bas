REM Range checking is on by default; in-range access works. The $CHECK BOUNDS
REM metacommand toggles it by source position (region scope).
DIM A(5) AS INT
A(0) = 10
A(4) = 40
PRINT A(0) + A(4)
$CHECK BOUNDS OFF
A(2) = 7
$CHECK BOUNDS ON
PRINT A(2)
