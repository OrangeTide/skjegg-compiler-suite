REM The address of a BYTE local is rejected: a BYTE local uses a word-sized
REM slot (so a BYTE parameter can receive a full-width argument), so its address
REM is not a REF BYTE. A global BYTE is true one-byte storage and is addressable.
PROC run()
  DIM b AS BYTE
  DIM pb AS REF BYTE
  pb = @b
ENDPROC

run()
END
