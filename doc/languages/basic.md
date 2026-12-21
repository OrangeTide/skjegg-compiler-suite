# BASIC language specification

Skjegg's BASIC is a fully structured BASIC dialect compiled statically to native
code through the shared IR, the same path the other front ends take (`lex.c`,
`parse.c`, `lower.c`, `main.c`). The compiler is `skj-bc`; source files use the
`.bas` extension. Per-backend variants cover the native targets (`skj-bc-rv`,
`skj-bc-mips`, `skj-bc-x86-64`, `skj-bc-arm64`) and WebAssembly (`skj-bc-wasm`,
which emits a WASI module or a relocatable WASM object and links with
`skj-ld-wasm`).

The language is imported from BASIDE (a structured-BASIC dialect aimed at simple
games). Skjegg takes the core language only: the four value types, declarations,
structured control flow, procedures and functions, aggregates, and the core
built-in functions. BASIDE's bytecode VM and its display and game statement
library are out of scope. Graphics or other host services, if wanted later, come
through a unit such as `libpsx` or a separate runtime, not through built-in
statements. Skjegg does add a module system (`MODULE`, `EXPORT`, `FROM`,
`IMPORT`, and the `EXTERNAL` clause that binds a foreign C routine) for building
and consuming shared libraries; it is specified separately in `basic-modules.md`,
not here.

This document is the grammar specification. As with the other front ends, the
grammar is the source of truth and is kept ahead of the implementation; a
production the compiler does not yet accept is noted where it matters.

## Design summary

- Fully structured. There are no line numbers and no `GOTO`.
- Four value types: `INT`, `FLOAT`, `BYTE`, `STRING`.
- Variables are declared with `DIM name AS type`. There are no type sigils.
- Procedures (`PROC`) and functions (`FN`) take typed parameters. A variable
  declared at module scope is a global, visible in every routine; a variable
  declared inside a routine is local to it. Every variable starts at its zero
  value.
- Statements are one per line, or several per line separated by `:`.
- Keywords and identifiers are case-insensitive. `Print`, `PRINT`, and `print`
  are the same token, and `count` and `Count` are the same variable.

## One-pass notes

The compiler makes a single pass over the source, which shapes the grammar the
same way it does in BASIDE:

- Because there is no `GOTO`, every forward branch comes from a structured block
  (`IF`, `WHILE`, `FOR`, `REPEAT`, `CASE`), so the forward distance is bounded by
  the block and the jump is backpatched at the block terminator.
- A `PROC` or `FN` is defined before it is called, so its signature is known at
  every call. Mutual recursion uses `DECLARE` to give a routine's signature ahead
  of its body; a declared routine never defined is an error reported at end of
  input.

## Program structure

```ebnf
Program     = { ProgramItem } .
ProgramItem = TypeDecl
            | ProcDecl
            | FnDecl
            | ForwardDecl
            | Statement .
```

A program is a sequence of type and routine definitions and statements at module
scope. `DIM`, `CONST`, and `ENUM` are statements (see `SimpleStmt`), so
declarations are just statements that happen to declare. The statements at module
scope form the main program and run in source order. `PROC` and `FN` definitions
are not executed inline; they are entered only when called. A `TYPE` must be
defined before it is used, the same rule `PROC` and `FN` follow.

## Types

```ebnf
Type       = ScalarType | VectorType | MapType | RecordType | RefType | ProcType .
RecordType = IDENTIFIER .                 (* a record type declared with TYPE *)
RefType    = 'REF' ( 'INT' | 'FLOAT' | 'BYTE' | RecordType ) .  (* a typed pointer *)
ScalarType = 'INT'       (* 64-bit signed integer *)
           | 'FLOAT'     (* 64-bit IEEE double *)
           | 'BYTE'      (* 8-bit unsigned, 0..255 *)
           | 'STRING' .
VectorType = 'VECTOR' 'OF' Type .
MapType    = 'MAP' 'OF' ScalarType 'TO' ( ScalarType | RefType ) .
ProcType   = 'PROC' '(' [ ScalarType { ',' ScalarType } ] ')'
           | 'FN' '(' [ ScalarType { ',' ScalarType } ] ')' 'AS' ScalarType .
```

`BYTE` exists mainly for buffer and array work. A `BYTE` promotes to `INT` in
arithmetic and keeps the low 8 bits on assignment back to a `BYTE`, so a store
wraps modulo 256. `INT` arithmetic is 64-bit two's complement and wraps modulo
2^64 on overflow; it does not trap.

The name `INT` is both this type and the truncation function `INT(x)`; which is
meant is clear from context, a type after `AS`, a function in an expression.

`STRING` and `VECTOR OF T` values are handles: a variable of that type holds a
reference to data that lives elsewhere. The scalar types and records built only
from scalars are plain values.

A `PROC(...)` type is a procedure value: a reference to a `PROC` that takes the
listed scalar parameters and returns nothing. An `FN(...) AS T` type is a
function pointer: a reference to an `FN` that takes the listed scalar parameters
and returns the scalar type `T`. `@name` of an `FN` yields such a pointer
(carrying its return type), and calling the holding variable, `fp(args)`, calls
through it and yields the result; `@name` of a `PROC` yields a void procedure
value as before. A function pointer whose return is not a scalar has no
function-pointer form. The parameter types list the
scalar types the procedure takes (`PROC(FLOAT)`, `PROC(INT, INT)`, `PROC()`); a
procedure value carries no return, so only `PROC` routines, never `FN`, have
one. A value of this type is produced by `@name` (the procedure-value operator,
below), held in a variable or parameter of a matching `PROC(...)` type, and
called like a routine, `cb(args)`. It aligns the language with a host drawing
API that registers a frame callback, `RequestFrame(@Draw)`, where the host calls
back once per frame. A procedure value is a plain code pointer, so a `PROC(...)`
parameter also binds a foreign callback type across an `EXTERNAL` declaration. A
`PROC(...)` type is written where a scalar type is, in a `DIM` or a parameter;
it is not yet a record field or an `FN` return, and the parameters it lists are
scalar types only (`INT`, `FLOAT`, `BYTE`, `STRING`), not records or vectors.

A `PROC`/`FN` pointer is also an array or vector element, giving a dispatch
table (a jump table). `DIM ops(n) AS FN(INT) AS INT` is an array of function
pointers and `DIM acts(n) AS PROC(INT)` an array of void callbacks; a
`VECTOR OF FN(INT) AS INT` grows on demand. An element is assigned a pointer,
`ops(k) = @routine` (or `APPEND v, @routine` for a vector), and called through
with a second argument list, `ops(k)(x)`: the first parentheses index the table,
the second call the selected pointer. An element takes only a pointer of the
element's own signature, checked at compile time; elements start null (calling a
null entry is undefined, as for any function pointer). `FOR EACH` over a dispatch
table is not supported; walk it by index.

## Declarations

```ebnf
DimStmt   = 'DIM' DimItem { ',' DimItem } .
DimItem   = IDENTIFIER [ '(' ConstExprList ')' ] 'AS' Type [ '=' Init ] .
Init      = ConstExpr | '{' ConstExprList '}' .
ConstStmt = 'CONST' IDENTIFIER '=' ConstExpr { ',' IDENTIFIER '=' ConstExpr } .
EnumStmt  = 'ENUM' EnumItem { ',' EnumItem }
          | 'ENUM' NEWLINE { EnumItem { ',' EnumItem } NEWLINE } 'ENDENUM' .
EnumItem  = IDENTIFIER [ '=' ConstExpr ] .
ConstExprList = ConstExpr { ',' ConstExpr } .
```

- `DIM count AS INT` declares a scalar. `DIM buf(64) AS BYTE` declares an array.
  `DIM grid(80, 25) AS BYTE` declares a two-dimensional array. Array bounds are
  integer constant expressions folded at compile time; indices run from 0 to
  bound minus one.
- A `CONST` value is a constant expression folded at compile time: numbers, other
  constants already defined (or the predeclared `PI`), and the usual operators. A
  `CONST` has no runtime storage.
- `ENUM` declares a run of `INT` constants that count up: `ENUM SKY, GRASS, DIRT`
  is 0, 1, 2 and `ENUM SKY = 20, GRASS, DIRT` is 20, 21, 22. An item with `=`
  restarts the count from its value. The block form takes one item or comma list
  per line.
- At module scope `DIM` declares a global. Inside a `PROC` or `FN`, `DIM` declares
  a variable local to that routine. The `Type` may be a record type or
  `VECTOR OF T`, so `DIM e AS Enemy`, `DIM enemies(64) AS Enemy`, and
  `DIM bullets AS VECTOR OF Bullet` are all declarations.
- A `DIM` may give a starting value with `= Init`. A scalar takes `= value`, an
  array a braced row-major list `= { v0, v1, ... }`, and each value is a
  constant expression folded at compile time. `DIM level AS INT = 1`,
  `DIM sq(6) AS INT = {0, 1, 4, 9, 16, 25}`, and
  `DIM board(3, 3) AS BYTE = {1, 0, 0, 0, 1, 0, 0, 0, 1}` are all initialized.
  Fewer values than the array holds leaves the rest at zero; more values than it
  holds is an error. The variable is still ordinary writable storage, just with
  a known starting state: a module-scope `DIM` bakes the image into the data
  segment, a local `DIM` fills the values on each entry to the routine. An
  initializer is supported for `INT` and `BYTE` variables so far (`FLOAT`,
  `STRING`, record, and vector initializers are not yet accepted).

BASIDE's `AT addr` mapped-array form (binding a `DIM` onto a memory address) is a
host-memory facility and is not part of skjegg's core BASIC.

### Scope and initial values

A variable declared at module scope is a global: its storage lives for the whole
run and every `PROC` and `FN` reads and writes it by name. A variable declared
inside a routine is local to that routine, and a local may shadow a global of the
same name, in which case the local wins inside that routine. Routines share no
other state, so a routine reaches beyond itself only through a global, through its
parameters, or through its return values. A name that is not a declared variable,
constant, routine, or built-in is an error.

Every variable starts at its zero value before any assignment: `INT` and `BYTE`
are `0`, a `FLOAT` is `0.0`, a `STRING` is empty, an array or record is filled
with those zeros, and a `VECTOR` is empty. Reading a variable before it is
assigned yields that zero value, not an undefined result.

## Aggregate types

### Records

```ebnf
TypeDecl = 'TYPE' IDENTIFIER { Field } 'ENDTYPE' .
Field    = IDENTIFIER [ '(' ConstExprList ')' ] 'AS' Type ( ':' | NEWLINE ) .
```

A record groups named fields. A field may be a scalar, a `STRING`, an array, a
nested record, a vector, a `REF T` pointer to a record, or a `REF` pointer to a
scalar (`REF INT`, `REF FLOAT`, `REF BYTE`); see Heap pointers. A record built
only from scalars is a plain value, copied on assignment and when passed without
`REF`. A `REF`-scalar field behaves exactly as a `REF`-scalar variable: reading
`r.p` dereferences to the pointee, assigning a `REF` value (`NEW`, `@global`,
another `REF`, or `0`) reseats the field, and assigning a scalar value writes
through to the pointee.

A field line `EMBED T` lays type `T`'s fields in and promotes them, so an
embedded field is reached as if it were declared directly (`s.x`, not
`s.point.x`). This is composition, not inheritance: there is no overriding and
no retroactive extension. An embed may sit at any offset in the record, and
embeds nest (a `Sprite` that embeds an `Entity` that embeds a `Point` promotes
all their fields). Because the embedded type sits at a known offset, a record
that embeds `T` can be passed where `T` or `REF T` is expected, with the base
adjusted to the embedded part.

```basic
TYPE Entity
    EMBED Point         ' promotes x and y
    hp AS INT
ENDTYPE
```

Two records of the same type compare for equality with `=` and `<>`, which test
every field and yield `1` or `0`, so a record is usable in an `IF` or `WHILE`
condition. A scalar field compares by value and a `STRING` field by its bytes.
Comparing a record with a different record type, or with a non-record, is a
compile-time error. Both sides are by-value records; an opaque exported `TYPE`
is a handle and compares by identity, like any handle.

`PRINT` of a whole record writes its fields in declaration order, separated by a
single space: an `INT` or `BYTE` field as a number, a `FLOAT` as a float, and a
`STRING` field as its text.

### Vectors

A `VECTOR OF T` is a growable typed list of `T`, where `T` is a scalar, a
`STRING`, or a record. `DIM v AS VECTOR OF T` creates an empty vector. Elements
are reached by a zero-based index like an array, `v(i)`, and the statements that
change a vector are:

- `APPEND v, x` adds `x` as a new last element (a record is copied in by value).
- `REMOVE v, i` drops element `i` by moving the last element into its place, so
  it is cheap but does not preserve the order of the remaining elements.
- `CLEAR v` empties the vector.

### Maps

A `MAP OF K TO V` is an associative array: a growable table that maps keys to
values. The key type `K` is `INT` or `STRING` (a `BYTE` key is accepted and
treated as `INT`); the value type `V` is a scalar or `STRING`. The key type is
part of the map's type, so a `MAP OF INT TO INT` and a `MAP OF STRING TO INT`
are different, incompatible types, and a key of the wrong kind is a compile
error. Like a vector, a map variable is a handle that starts empty.

- `m(key) = value` inserts or overwrites.
- `m(key)` reads. Reading a key that is not present yields the value type's zero
  and never inserts it, so use `HASKEY` to tell an absent key from a stored zero.
- `HASKEY(m, key)` is `1` when the key is present, else `0`.
- `COUNT(m)` is the entry count.
- `REMOVE m, key` deletes one key.
- `CLEAR m` empties the map, which stays usable.

A string key is compared by its bytes. A `MAP` is passed to a routine by
reference, like a `VECTOR` (write the parameter as `m AS MAP OF K TO V`, no
`REF`), so a callee may insert into or edit the caller's map; the argument's key
and value types must match the parameter's.

```basic
DIM score AS MAP OF STRING TO INT
score("hero") = 10
score("boss") = 20
PRINT score("hero")             ' 10
PRINT COUNT(score)              ' 2
PRINT HASKEY(score, "npc")      ' 0
REMOVE score, "boss"
```

`COUNT(v)` is the element count. An index outside `0 .. COUNT(v) - 1` is a
runtime fault. A vector grows on demand, so its storage moves as it fills; a
value of vector type is a handle, so assigning one vector to another, or passing
one to a routine, shares the same elements rather than copying them. A record
element is reached through a field, `v(i).field`, or copied whole with `v(i) = r`
and `r = v(i)`. `FOR EACH` walks a vector the same way it walks an array.

### Collection memory

A `VECTOR` and a `MAP` live on the same coalescing heap the record pointers use
(see below), not on a leak-forever arena, so their storage can be reclaimed. A
local collection built in a routine is freed automatically when the routine
returns, but only when the compiler can prove it does not escape: it is not
returned, not passed to another routine (which could keep its handle), and not
copied or reassigned into another name. A collection that does escape, and a
module-scope collection, lives as long as whatever still refers to it, exactly as
before. The reclaim is an implementation detail, not a visible semantic: a
program behaves the same whether or not a given local is freed, it simply uses
less memory. A collection whose `DIM` sits inside a loop is rebuilt and reclaimed
each iteration, so rebuilding a scratch collection in a loop does not grow memory
(reusing one across iterations with `CLEAR` avoids the rebuild entirely). Only a
`VECTOR` and a `MAP` are reclaimed this way; a `STRING` is an immutable shared
value and is not, and the records a `VECTOR OF REF T` or `MAP OF K TO REF T`
points at are freed by hand with `FREE`, never by this pass (freeing the
collection releases only its own backing store).

### Heap pointers (REF, NEW, FREE)

A `REF T` value is a pointer to a heap-allocated record of type `T`. Unlike a
vector or map, a record reached through a pointer is managed by hand: `NEW`
allocates it and `FREE` releases it.

- `DIM p AS REF T` declares a pointer variable. It starts `0` (null).
- `NEW T` allocates a zeroed `T` on the heap and yields a pointer to it. The
  record type must have a known layout (a `TYPE` declared in this program, not an
  imported opaque type).
- `FREE p` releases the record `p` points at. Freeing `0`, or freeing the same
  block twice, is a safe no-op; using a pointer after it is freed is not checked.
- `0` is the null pointer. `p = 0`, `p <> q`, and `p = q` compare pointers by
  identity (do they refer to the same record), not by content.
- `p.field` reads or writes a field through the pointer, dereferencing it. A
  field may itself be `REF T`, so `p.link.field` follows a chain. A field typed
  `REF T` where `T` is the record being declared gives a self-referential node,
  the basis for linked lists and trees.
- A `REF T` value passes to a routine by value (the pointer is copied, both names
  then refer to the same record), and an `FN` may return one (`FN ... AS REF T`).

A `REF T` field or pointer variable holds one machine pointer, so its width
follows the target. The heap is a coalescing free-list allocator: a freed block
is reused by a later `NEW`, and adjacent freed blocks merge, so a build-and-free
loop does not grow without bound. The language has no `PEEK`, `POKE`, or raw
address arithmetic; a pointer only ever names a value of its declared type.

A record pointer is also a `VECTOR` element or a `MAP` value: `VECTOR OF REF T`
is a growable list of record pointers and `MAP OF K TO REF T` maps keys to them.
Each element or value holds one pointer. `v(i)` and `m(key)` read as a record
handle, so `v(i).field` reaches a field through the pointer, `v(i) = p` and
`v(i) = 0` reseat the element (they do not copy the record), `APPEND v, p` adds a
pointer, and `v(i) = NEW T` stores a fresh allocation. The element compares by
identity (`v(0) <> v(1)`) and `FREE v(i)` releases what it points at. This is
distinct from `VECTOR OF T`, which stores whole records by value. `FOR EACH it IN v`
binds `it` as a record handle holding the element's pointer, so `it.field`
dereferences and a write reaches the shared record.

A `VECTOR` or `MAP` of a scalar pointer is also allowed: `VECTOR OF REF INT`,
`MAP OF STRING TO REF FLOAT`, and the like. Each element or value holds one
pointer to a scalar and follows the `REF`-scalar rule: `v(i)` and `m(key)` read
by dereferencing to the pointee, `APPEND v, @g` / `v(i) = NEW INT` / `m(key) = p`
/ `= 0` reseat the pointer, and assigning a scalar (`v(i) = 42`) writes through to
the pointee. Elements compare by identity and copy out as pointers (`p = v(i)`).
`FOR EACH x IN v` binds `x` by value to the dereferenced pointee and writes it
back through the element pointer after the body, so assigning `x` mutates the
pointee (`FOR EACH x IN v: x = x * 2` doubles each).

#### Pointers to scalars

`T` may also be a scalar, `REF INT`, `REF FLOAT`, or `REF BYTE`, giving a typed
pointer to a scalar value. A scalar pointer follows one rule: it stands for its
pointee wherever a value is expected (an automatic dereference), and it is a
pointer only where a pointer is expected.

- `DIM p AS REF INT` declares one; it starts `0` (null). `NEW INT` (or `FLOAT`,
  `BYTE`) allocates a zeroed scalar on the heap and yields a pointer; `FREE p`
  releases it.
- `@x` is the address of `x`, a `REF` to its type. `x` may be a module-scope
  global scalar or a local scalar. The address of a local is the slot's address
  and stays valid only while the frame that owns it lives: pass it down into a
  call (as `swap` does below) freely, but do not store it where it outlives the
  routine, and do not return it. The compiler does not check this; a dangling
  pointer to a dead frame is the programmer's responsibility, as it is in C. A
  `BYTE` local is the one exception: its slot is word-sized (so a `BYTE`
  parameter can receive a full-width argument), so its address is not a
  `REF BYTE` and `@` rejects it. A global `BYTE`, which is true one-byte
  storage, is addressable, as are `INT` and `FLOAT` locals.
- Reading `p` yields the pointee: `PRINT p` prints the value it points at, and
  `p + 1` adds one to that value.
- Assigning reseats or writes through by the right side's type. A `REF` right
  side reseats the pointer: `p = NEW INT`, `p = @x`, `p = q`, `p = 0`. A scalar
  right side writes through to the pointee: `p = 5` stores 5 where `p` points,
  and `p = p + 1` increments that value. Because `0` is the null pointer, `p = 0`
  always reseats to null; to store the value zero through a pointer, assign it
  from a variable or expression rather than the literal `0`.
- `p = 0`, `p = q`, and `p <> q` compare pointers by identity. A scalar pointer
  cannot be compared with a record pointer.
- A `REF <scalar>` parameter passes a scalar by reference, so a routine can write
  back through it:

```basic
PROC swap(a AS REF INT, b AS REF INT)
  DIM t AS INT
  t = a            ' read through a (dereference)
  a = b + 0        ' b + 0 is an INT, so this writes through a
  b = t
ENDPROC

DIM x AS INT
DIM y AS INT
x = 10 : y = 20
swap(@x, @y)       ' x = 20, y = 10
```

Pointers to `INT`, `FLOAT`, and `BYTE` are supported as variables, parameters,
record fields, `VECTOR`/`MAP` elements, and `FN` returns; `@` takes the address
of a global or local scalar. An `FN` returning a scalar pointer (`FN gp() AS REF
INT`) returns the held pointer, which the caller reads by dereference, reseats a
`REF` variable from, writes through, or compares by identity, exactly as a
`REF <scalar>` variable behaves; an exported module `FN` cannot return one yet. A
`REF` to a `STRING`, a vector, a map, or an aggregate, and a pointer to a pointer
are not yet supported.

```basic
TYPE Node
  num AS INT
  nxt AS REF Node       ' a self-referential pointer field
ENDTYPE

DIM head AS REF Node
DIM p AS REF Node
DIM i AS INT

head = 0
FOR i = 1 TO 3          ' push 1, 2, 3 onto the front
  p = NEW Node
  p.num = i
  p.nxt = head
  head = p
NEXT i

p = head               ' walk and release the list
WHILE p <> 0
  PRINT p.num
  head = p.nxt
  FREE p
  p = head
ENDWHILE
```

A mutually recursive pair of types cannot both hold a `REF` to the other, since a
`REF` field's target type must already be declared (or be the enclosing type);
self-reference is the supported recursive case.

## Procedures and functions

```ebnf
ProcDecl    = 'PROC' [ Receiver ] IDENTIFIER '(' [ ParamList ] ')' StatementList 'ENDPROC' .
FnDecl      = 'FN' [ Receiver ] IDENTIFIER '(' [ ParamList ] ')' 'AS' RetList StatementList 'ENDFN' .
Receiver    = '(' IDENTIFIER 'AS' RecordType ')' .   (* a method; the receiver *)
RetList     = Type { ',' Type } .
ParamList   = Param { ',' Param } .
Param       = [ 'REF' ] IDENTIFIER [ '(' ConstExprList ')' ] 'AS' Type .
ForwardDecl = 'DECLARE' ( 'PROC' IDENTIFIER '(' [ ParamList ] ')'
                        | 'FN' IDENTIFIER '(' [ ParamList ] ')' 'AS' RetList ) .
```

- A `PROC` has no return value. An `FN` returns a value of its declared type: a
  scalar, `STRING`, `VECTOR`, a record, a `REF <record>` or `REF <scalar>`
  pointer, or an opaque handle. A record returns by value: the result assigns to
  a record variable (`q = make(1, 2)`), chains through a field (`make(1, 2).x`),
  and passes as a record argument (`show(make(1, 2))`). A `REF <scalar>` return
  (`FN gp() AS REF INT`) yields the held pointer, read by dereference and usable
  wherever a `REF <scalar>` is. An `FN`
  may return several values (`FN minmax(a AS INT, b AS INT) AS INT, INT`), each a
  scalar or `STRING`, used only where every value has a place (a multiple
  assignment, an argument list, a `PRINT` item, or statement position). At most 8
  values.
- The `REF` parameter modifier applies only to a record parameter, passing that
  record by reference. A record parameter without `REF` is passed by value.
  Arrays and vectors are always by reference, so the modifier on them is not
  allowed. Scalars and `STRING` are passed by value. (This leading `REF` is the
  by-reference modifier; a parameter whose type is `REF T`, a heap pointer, is a
  separate thing and is passed by value like any pointer.)
- `RETURN` leaves a routine early. In an `FN` it carries an expression of the
  return type, or one per value. In a `PROC` it carries none. An `FN` that reaches
  `ENDFN` without a `RETURN` is an error.

### Methods

A `PROC` or `FN` may name a receiver in parentheses before the method name,
making it a method of that record type. The receiver passes by reference, so the
method writes through to the record. A method is called with the dot,
`recv.name(args)`, which lowers to passing `recv` as the receiver.

```basic
PROC (self AS Point) shift(dx AS INT, dy AS INT)
    self.x = self.x + dx
    self.y = self.y + dy
ENDPROC

p.shift(3, 4)           ' sugar for passing p as the receiver
PRINT p.sum()
```

A method belongs to its receiver type, so the same method name may exist on
several types; the call is resolved at compile time by the receiver's type, with
no vtable. A method is reached on a variable or a record vector or array element
(`squad(2).shift(1, 1)`). Methods
promote through `EMBED` the same way fields do: a method written for `T` is
callable on any record that embeds `T`, with the receiver adjusted to the
embedded part.

## Statements

```ebnf
StatementList = { Statement Terminator } .
Terminator    = ':' | NEWLINE .
Statement     = [ SimpleStmt | CompoundStmt | Metacommand ] .
                (* the empty production allows blank lines and a trailing ':' *)

Metacommand = '$' 'CHECK' 'BOUNDS' ( 'ON' | 'OFF' ) .
              (* a compile-time directive, not executable; see Metacommands.
                 CHECK, BOUNDS, ON, OFF are contextual words, not reserved. *)

SimpleStmt = AssignOrCall
           | DimStmt | ConstStmt | EnumStmt
           | ReturnStmt | ExitStmt
           | PrintStmt | InputStmt
           | DataStmt | ReadStmt | RestoreStmt
           | WaitStmt
           | 'END' .

CompoundStmt = IfStmt | WhileStmt | RepeatStmt | ForStmt | ForEachStmt | CaseStmt .

AssignOrCall = Designator [ { ',' Designator } '=' ExprList ] .
               (* a bare Designator is a PROC call; with '=' it is an assignment.
                  Which one is resolved from the symbol table, not the grammar. *)

ReturnStmt = 'RETURN' [ ExprList ] .
ExitStmt   = 'EXIT' ( 'WHILE' | 'REPEAT' | 'FOR' ) .
WaitStmt   = 'WAIT' Expression .   (* pause for Expression milliseconds *)
```

`END` halts the program. `WAIT` pauses for the given number of milliseconds (a
non-positive count returns at once). `PRINT AT row, column` moves the console
cursor, and `PRINT TAB(column)` pads to a column; both are described under
Console I/O.

### IF

```ebnf
IfStmt = 'IF' Expression 'THEN' ( SingleLineTail | BlockTail ) .

SingleLineTail = Statement [ 'ELSE' Statement ] .
BlockTail      = NEWLINE StatementList
                 { 'ELSEIF' Expression 'THEN' NEWLINE StatementList }
                 [ 'ELSE' NEWLINE StatementList ]
                 'ENDIF' .
```

The two forms are told apart by one token of lookahead after `THEN`: a `NEWLINE`
selects the block form, anything else the single-line form. The block form closes
with `ENDIF`, so there is no dangling-else problem.

### Loops

```ebnf
WhileStmt   = 'WHILE' Expression NEWLINE StatementList 'ENDWHILE' .
RepeatStmt  = 'REPEAT' NEWLINE StatementList 'UNTIL' Expression .
ForStmt     = 'FOR' IDENTIFIER '=' Expression 'TO' Expression [ 'STEP' Expression ]
              NEWLINE StatementList 'NEXT' [ IDENTIFIER ] .
ForEachStmt = 'FOR' 'EACH' IDENTIFIER [ ',' IDENTIFIER ] 'IN' Designator NEWLINE
              StatementList 'NEXT' [ IDENTIFIER ] .
```

- `WHILE` tests before the body; `REPEAT` tests after, so its body runs at least
  once.
- The `FOR` control variable is a declared numeric variable (`INT`, `FLOAT`, or
  `BYTE`). `STEP` defaults to 1 and may be negative. The start, limit, and step
  are each evaluated once, before the loop. After the loop the control variable
  holds the first value that failed the limit test, one `STEP` past the last
  value the body ran with. An identifier after `NEXT` must match the control
  variable. (A `FLOAT` control variable, limit, or step is not yet implemented;
  the three must be integers.)
- `FOR EACH v IN coll` walks an array or vector, binding `v` as a reference to
  each element in turn. `v` is declared by the loop and scoped to it.
- `FOR EACH v IN m` walks a map, binding `v` to each value; `FOR EACH k, v IN m`
  binds the key as well. The key is read-only. The value follows the same rules
  as a vector element: a plain scalar or `STRING` writes back to the entry, and a
  `REF` value writes through (a `REF <scalar>` to its pointee, a `REF <record>`
  binds as a record handle). The walk order is unspecified. Do not insert into or
  remove from the map inside the body; that invalidates the walk.
- `FOR` and `FOR EACH` are told apart by one token of lookahead: `EACH` after
  `FOR` selects `ForEachStmt`.

### CASE

```ebnf
CaseStmt = 'CASE' Expression NEWLINE
           { 'WHEN' WhenItem { ',' WhenItem } NEWLINE StatementList }
           [ 'ELSE' NEWLINE StatementList ]
           'ENDCASE' .
WhenItem = Expression [ 'TO' Expression ]     (* a value, or an inclusive range *)
         | RelOp Expression .                 (* a relation to the selector *)
ExprList = Expression { ',' Expression } .
```

The `CASE` expression is evaluated once. Each `WHEN` lists items tested against
it in order: a value matches by equality, `lo TO hi` matches within the inclusive
bounds, and `< v`, `<=`, `>`, `>=`, or `<> v` compares the selector to `v`. The
first matching `WHEN` runs and control jumps past `ENDCASE`; there is no
fall-through. `ELSE` runs when no `WHEN` matches.

### Console I/O

```ebnf
PrintStmt = 'PRINT' [ PrintItem { PrintSep PrintItem } [ PrintSep ] ] .
PrintItem = Expression
          | 'AT' Expression ',' Expression    (* move the cursor *)
          | 'TAB' '(' Expression ')' .        (* pad to a column *)
PrintSep  = ',' | ';' .
            (* ';' joins items with nothing between them; ',' writes one space.
               A trailing separator suppresses the newline. *)

InputStmt = 'INPUT' [ STRING_LITERAL ';' ] Designator { ',' Designator } .
```

### Inline data (DATA, READ, RESTORE)

```ebnf
DataStmt    = 'DATA' DataItem { ',' DataItem } .
DataItem    = STRING_LITERAL | [ '+' | '-' ] ( INT_LITERAL | FLOAT_LITERAL ) .
ReadStmt    = 'READ' Designator { ',' Designator } .
RestoreStmt = 'RESTORE' .
```

A program's `DATA` lines form one ordered pool of constant items, read in turn
by `READ`. Every `DATA` line in the program contributes its items in source
order, wherever the lines appear, so the pool is independent of control flow. A
`DATA` item is a string literal or an optionally signed numeric literal; it is a
constant, not an expression. `DATA` is a top-level statement only. It is not
allowed inside a routine or a nested block.

`READ` takes the next pool item into each of its targets, left to right,
advancing one shared read cursor. A target is any scalar designator: a variable,
an array or vector element, or a record field. The item's kind must suit the
target: a string item reads into a `STRING`, a numeric item into an `INT`,
`BYTE`, or `FLOAT`. An integer item read into a `FLOAT` is promoted; the reverse,
a decimal item read into an integer target, is a fault, as is a string into a
number or a number into a `STRING`. Reading past the last item is a fault too
(see Runtime faults).

`RESTORE` resets the read cursor to the first item, so a later `READ` starts the
pool over. There is no line-numbered form: a program has one pool and `RESTORE`
always rewinds it to the start.

```basic
DIM n AS STRING
DIM hp AS INT
READ n, hp                      ' "Orc", 12
PRINT n; " has "; hp; " hp"

DIM tbl(3) AS INT
DIM i AS INT
FOR i = 0 TO 2
  READ tbl(i)                   ' 3, 5, 8
NEXT i

RESTORE                         ' rewind: the next READ starts at "Orc" again
DIM again AS STRING
READ again                      ' "Orc"
PRINT again

DATA "Orc", 12
DATA 3, 5, 8
```

`PRINT` writes values at the console cursor. An `INT` prints in full; a `FLOAT`
prints the shortest digits that read back to the same value; a `STRING` prints
its characters. A number prints with no leading or trailing space (a negative
sign is the only prefix), so the separators and any literal text are the whole of
the spacing: `;` writes nothing between items and `,` writes a single space.
There are no comma column zones. The `FLOAT` form is fixed-point with at least
one fractional
digit, turning to scientific notation for a decimal exponent outside the range
[-4, 17). The shortest digits come from the Dragon4 algorithm and `VAL`/`INPUT`
round the digits back correctly, so a value survives a print-and-read round trip;
both run in exact integer arithmetic and give identical output on every target.
The `AT row, column` print item moves the cursor before the next item: both
coordinates are zero-based and clamped at zero, emitted as a terminal cursor
escape so output lands at that cell. The `TAB(column)` item pads with spaces up
to the zero-based column, and emits nothing when the cursor is already at or past
it; the runtime tracks the column as it writes, and a newline returns it to the
left margin. `INPUT` reads one line and fills its designators from it left to
right. Numeric fields are separated by commas, and each parses a leading number
the way `VAL` and `VALINT` do; a field with no number reads as `0`. A `STRING`
designator takes the rest of the line, so it is normally the last field. BASIDE's
`INK`/`PAPER` print items set display colours and belong to its console module,
so they are not part of core BASIC.

## Expressions

Precedence runs from lowest (`OR`) to highest (`^` and primary terms). Each
production handles one level, giving left-associative binary operators; `NOT`,
unary sign, and `^` associate to the right.

```ebnf
Expression = AndExpr { 'OR' AndExpr } .
AndExpr    = NotExpr { 'AND' NotExpr } .
NotExpr    = 'NOT' NotExpr | RelExpr .
RelExpr    = AddExpr [ RelOp AddExpr ] .
AddExpr    = MulExpr { AddOp MulExpr } .
MulExpr    = SignExpr { MulOp SignExpr } .
SignExpr   = [ '+' | '-' | 'BNOT' ] PowExpr .
PowExpr    = Primary [ '^' SignExpr ] .
Primary    = Literal | '(' Expression ')' | AddrValue | Designator .

AddrValue  = '@' IDENTIFIER .          (* the procedure value of a named PROC *)
Designator = IDENTIFIER { Selector } .
Selector   = '(' [ ExprList ] ')'      (* array or vector index, or call args *)
           | '.' IDENTIFIER .          (* record field *)

RelOp = '=' | '<>' | '<' | '>' | '<=' | '>=' .
AddOp = '+' | '-' .            (* '+' also concatenates STRING operands *)
MulOp = '*' | '/' | 'MOD' | 'DIV'
      | 'BAND' | 'BOR' | 'BXOR' | 'SHL' | 'SHR' .
```

`=` is assignment only in statement position; inside an expression it is the
equality operator. `DIV` is integer division; `/` produces a `FLOAT`.

`@name` yields the code pointer of a named routine: a `PROC(...)` value for a
`PROC`, or an `FN(...) AS T` function pointer for an `FN` (carrying its return
type). It is the one use of `@`. A `Selector` call on such a designator,
`cb(args)`, is an indirect call through the value rather than a call to a routine
of that name; through a function pointer it yields the result.

| Level | Operators | Associativity |
|-------|-----------|---------------|
| 1 (lowest) | `OR` | left |
| 2 | `AND` | left |
| 3 | `NOT` | right (prefix) |
| 4 | `=` `<>` `<` `>` `<=` `>=` | non-associative |
| 5 | `+` `-` | left |
| 6 | `*` `/` `MOD` `DIV` `BAND` `BOR` `BXOR` `SHL` `SHR` | left |
| 7 | unary `+` `-` `BNOT` | right (prefix) |
| 8 (highest) | `^` | right |

`AND`, `OR`, `NOT` are logical and short-circuit. A comparison yields 1 or 0.
`BAND`, `BOR`, `BXOR`, `SHL`, `SHR`, and prefix `BNOT` work on the bits of an
`INT` and bind at the multiplicative level. `BNOT x` is `x BXOR -1`.

### Operand types and results

`INT` and `BYTE` operands compute in 64-bit `INT`. When either operand of `+`,
`-`, `*`, a comparison, `MIN`, `MAX`, `CLAMP`, or `LERP` is a `FLOAT`, the other
promotes to `FLOAT` and the result is a `FLOAT`. `/` always produces a `FLOAT`,
while `DIV` and `MOD` are integer. An integer `DIV` or `MOD` by zero is a runtime
fault; a `FLOAT` divided by zero is not a fault and follows IEEE 754, giving an
infinity or a NaN.

`^` raises an `INT` to an `INT` power and yields an `INT`. A negative exponent
gives `0`, and `0 ^ 0` is `1`. (A `FLOAT` base is not yet implemented.)

A condition is true when its value is a nonzero `INT` or a nonzero `FLOAT`, and a
comparison yields the `INT` `1` or `0`. The six relational operators order two
`STRING` operands by unsigned byte value, shorter-is-smaller when one is a prefix
of the other. `+` concatenates two `STRING` operands; a `STRING` cannot combine
with a number in the same operator. A `STRING` is a sequence of bytes, so `LEN`
counts bytes and `ASC`/`CHR$` work on byte values.

### Multiple assignment

`a, b = e1, e2` assigns several scalar or `STRING` places at once. The right-hand
side is an expression list in which a call to an `FN` returning several values
counts for each of them, so `lo, hi = minmax(x, y)` balances. Every right-hand
value is computed before any store, so `x, y = y, x` swaps.

## Runtime faults

A few conditions stop the program with a message on standard error and a nonzero
exit status: a vector index outside `0 .. COUNT(v) - 1`, an integer `DIV` or
`MOD` by zero, and, while range checking is on, a fixed-array subscript outside
its declared bound (see Metacommands). A `READ` also faults when it runs past the
last `DATA` item, or when the item's kind does not suit the target (see Inline
data). A `FLOAT` divided by zero is not a fault (see Operand types and results).
A program that reaches `END`, or runs off the end of its module-scope statements,
exits with status 0.

## Metacommands

A metacommand is a compile-time directive on its own line, written with a
leading `$`. It is not a statement and produces no code; it sets a compiler
option from the point where it appears. The effect is positional: it governs the
text that follows it until the next matching directive or the end of the module,
the way a Pascal `{$R+}`/`{$R-}` pair does. A metacommand may appear anywhere a
statement may, inside a routine or at module scope.

```basic
$CHECK BOUNDS OFF          ' no range checks from here on
$CHECK BOUNDS ON           ' range checks again
```

`$CHECK BOUNDS ON` and `$CHECK BOUNDS OFF` turn fixed-array subscript range
checking on or off. It is on by default. While it is on, an index outside a
declared dimension stops the program with a message on standard error, as
described in Runtime faults. Turning it off removes the check, so an out-of-range
subscript then reads or writes outside the array and its effect is undefined;
turn it off only around a loop you have already proven stays in bounds, and turn
it back on afterward. The directive does not affect vectors, whose length is
known only at run time and which are always range-checked.

## Core built-in functions

The core library is available without any import: the math functions `ABS`,
`SGN`, `SQR`, `SIN`, `COS`, `TAN`, `ATN`, `ATN2`, `SIND`, `COSD`, `TAND`,
`LOG`, `EXP`,
`FLOOR`, `CEIL`, `ROUND`, `MIN`, `MAX`, `CLAMP`, `LERP`, `RND`, `SEED`, `TIME`,
the conversions `INT`, `FLOAT`, `VAL`, `VALINT`, `ASC`, and the string functions
`LEN`, `LEFT$`, `RIGHT$`, `MID$`, `INSTR`, `CHR$`, `STR$`, `UCASE$`, `LCASE$`,
`SPACE$`, `STRING$`, `HEX$`, `BIN$`, and the formatting helpers `FIX$`, `ZERO$`,
`RJUST$`, `LJUST$`. A `$`-suffixed name returns a `STRING`.

(The current `skj-bc` implements the string functions `LEN`, `ASC`, `INSTR`,
`CHR$`, `STR$`, `LEFT$`, `RIGHT$`, `MID$`, `UCASE$`, and `LCASE$`; the numeric
built-ins `ABS`, `SGN`, `MIN`, `MAX`, `CLAMP`, `FLOOR`, `CEIL`, `ROUND`,
`LERP`, `SQR`, the trigonometric functions `SIN`, `COS`, `TAN`, `ATN`,
`ATN2`, `SIND`, `COSD`, and `TAND`, and the natural logarithm `LOG` and
exponential `EXP`; and the conversions `INT` and `FLOAT`.
`ABS` keeps its argument's type, `SGN` yields an `INT`, and `MIN`, `MAX`,
`CLAMP`, and `LERP` promote to `FLOAT` when any argument is a `FLOAT`. `INT`,
`FLOOR`, `CEIL`, and `ROUND` yield an `INT`: `INT` truncates toward zero,
`ROUND` rounds halves away from zero, and all four are exact over the signed
32-bit range. `SQR`, the trigonometric functions, `LOG`, and `EXP` return a
`FLOAT`; the runtime computes them without libm. `SQR` is correctly rounded,
while the trigonometric functions, `LOG`, and `EXP` use short polynomials over a
reduced interval, accurate to about seven to ten significant digits, so the
shortest-round-trip printer shows that limit in the trailing digits. `LOG` is
the natural logarithm; a non-positive argument yields 0, as it does for `SQR`.
`EXP` is the inverse, e raised to its argument, saturating to infinity or zero
past the range of a `FLOAT`. The results are identical on every target. The string and formatting helpers
`SPACE$`, `STRING$`, `HEX$`, `BIN$`, `FIX$`, `ZERO$`, `RJUST$`, and `LJUST$`
are implemented, along with the conversions `VAL` (to `FLOAT`) and `VALINT`
(to `INT`), which parse a leading number and ignore any trailing text.
`STRING$(n, s)` repeats s n times; `HEX$` and `BIN$` render the 64-bit
unsigned bit pattern; `FIX$(x, d)` gives d decimal places; `ZERO$(n, w)`
zero-pads to width w with the sign ahead of the zeros; `RJUST$`/`LJUST$` pad
with spaces and return the string unchanged when it already fills the width.
`RND` returns a `FLOAT` in [0, 1) from a linear congruential generator,
auto-seeded from the kernel on first use; `SEED(n)` resets that generator and
returns n, so a program reseeds with a throwaway assignment; `TIME` returns
monotonic-clock seconds as a `FLOAT`, so programs take differences to measure
elapsed time. `RND` and `TIME` may be written bare, without parentheses. All
the core built-in functions are now implemented. An `INSTR` match is 1-based
and 0 means not found; `MID$` takes a 1-based start and an optional length that
defaults to the rest of the string.)

## Constants

`PI` is a predeclared `FLOAT` constant. A program may define its own with `CONST`
and `ENUM`.

## Lexical elements

```ebnf
IDENTIFIER      = LETTER { LETTER | DIGIT | '_' } .     (* not a reserved word *)

INTEGER_LITERAL = DEC_DIGITS
                | ( '0x' | '0X' ) HEX_DIGIT { HEX_DIGIT | '_' }
                | ( '0b' | '0B' ) BIN_DIGIT { BIN_DIGIT | '_' } .

FLOAT_LITERAL   = DEC_DIGITS '.' { DIGIT | '_' } [ Exponent ]
                | DEC_DIGITS Exponent .
Exponent        = ( 'E' | 'e' ) [ '+' | '-' ] DEC_DIGITS .
DEC_DIGITS      = DIGIT { DIGIT | '_' } .   (* '_' separates digits, ignored in value *)

STRING_LITERAL  = '"' { CHAR | '""' } '"' .  (* '""' encodes one '"' character *)

Literal         = INTEGER_LITERAL | FLOAT_LITERAL | STRING_LITERAL .
LETTER          = 'A'..'Z' | 'a'..'z' .
DIGIT           = '0'..'9' .
```

A `BYTE` has no distinct literal; an `INTEGER_LITERAL` in 0..255 assigns directly
to a `BYTE`.

A `$` may suffix the built-in function names that return a `STRING` (`LEFT$`,
`MID$`, and the rest); it is part of those reserved spellings, not an identifier
sigil, so ordinary variables carry no sigil.

## Comments and layout

```ebnf
Comment = 'REM' { CHAR } NEWLINE | "'" { CHAR } NEWLINE .
```

`REM` starts a comment statement to end of line; `'` starts a comment anywhere a
statement could begin. A comment always extends to the end of the physical line.

## Reserved words

The keywords, type names, and built-in operation names are reserved and cannot be
used as identifiers:

```
ABS     AND     APPEND  AS      ASC     AT      ATN     ATN2
BAND    BIN$    BNOT    BOR     BXOR    BYTE
CASE    CEIL    CHR$    CLAMP   CLEAR   CONST   COS     COSD    COUNT
DATA    DECLARE DIM     DIV     EACH    ELSE    ELSEIF  EMBED   END     ENDCASE ENDENUM ENDFN
ENDIF   ENDPROC ENDTYPE ENDWHILE ENUM   EXIT    EXP
FIX$    FLOAT   FLOOR   FN      FOR     FREE    HASKEY  HEX$    IF      IN      INPUT
INSTR   INT     LCASE$  LEFT$   LEN     LERP    LJUST$  LOG
MAP     MAX     MID$    MIN     MOD     NEW     NEXT    NOT     OF      OR      PRINT   PROC
READ    REF     REM     REMOVE  REPEAT  RESTORE RETURN  RIGHT$  RJUST$  RND     ROUND
SEED    SGN     SHL     SHR     SIN     SIND    SPACE$  SQR     STEP    STR$
STRING  STRING$ TAB     TAN     TAND    THEN    TIME    TO      TYPE
UCASE$  UNTIL   VAL     VALINT  VECTOR  WAIT    WHEN    WHILE   ZERO$
MODULE  EXPORT  IMPORT  FROM    EXTERNAL
```

`MODULE`, `EXPORT`, `IMPORT`, `FROM`, and `EXTERNAL` are the module-system
keywords; the module grammar, the `EXTERNAL` C-binding clause, and the on-disk
interface are specified in `basic-modules.md`.

The words of BASIDE's display, console, controls, sound, card, asset, timer, and
matrix statement libraries, and of its game extension modules, are not reserved
here: skjegg's BASIC is the core language, and those statement families are out
of scope, so names like `line`, `box`, `map`, `sprite`, and `sound` are ordinary
identifiers.

## Lookahead profile

The grammar is LL(1) except for three points, each resolved with one extra token
of lookahead and no backtracking:

- `IfStmt`: after `THEN`, a `NEWLINE` selects the block form, anything else the
  single-line form.
- `FOR`: `EACH` after `FOR` selects `ForEachStmt`, an identifier selects
  `ForStmt`.
- `AssignOrCall` and the `Designator` inside an expression: the parser accepts
  the designator, then branches on the following `=` or `,`, and semantic
  analysis distinguishes an array or vector element from a call using the symbol
  table.

## Example

```basic
DIM score AS INT
DIM name AS STRING
DIM board(8, 8) AS BYTE

CONST WIDTH = 320, HEIGHT = 240

PROC clearboard()
    DIM x AS INT : DIM y AS INT
    FOR y = 0 TO 7
        FOR x = 0 TO 7
            board(x, y) = 0
        NEXT x
    NEXT y
ENDPROC

FN scaled(v AS INT) AS INT
    RETURN v * WIDTH DIV 100
ENDFN

clearboard()
score = 0
PRINT "Player: "; name

IF score > 0 THEN PRINT "You scored "; score ELSE PRINT "No score"

CASE score
    WHEN 0
        PRINT "none"
    WHEN 1, 2, 3
        PRINT "low"
    ELSE
        PRINT "high"
ENDCASE

END
```
