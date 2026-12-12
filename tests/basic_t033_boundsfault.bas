REM An out-of-range fixed-array subscript faults when range checking is on
REM (the default). A(10) is past the declared bound (0..4).
DIM A(5) AS INT
A(1) = 42
PRINT A(1)
PRINT A(10)
