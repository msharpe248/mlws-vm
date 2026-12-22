; (Included by tests/arith/typed_forms.masm and tests/jit/typed_forms.masm.)
; Each instruction runs twice on the same values: with its operands in
; registers (or constants), which has a fast form, and with them in globals,
; which the general path runs. Every difference is printed.
.include "std/io.inc"

x:  .i64 0
y:  .i64 0
z:  .i64 0
fx: .f64 0.0
fy: .f64 0.0
fz: .f64 0.0
fr: .f64 0.0
rx: .zero 8
ry: .zero 8
rz: .zero 8

.func differ(ref name, i64 a, i64 b, i64 fast, i64 general)
    ncall "io.print_s" (name)
    ncall "io.print_c" (' ')
    ncall "io.print_i" (a)
    ncall "io.print_c" (' ')
    ncall "io.print_i" (b)
    ncall "io.print_c" (':')
    ncall "io.print_i" (fast)
    ncall "io.print_c" (' ')
    ncall "io.print_i" (general)
    ncall "io.nl" ()
    ret
.endf

; I5 (the fast form's) against @z (the general path's); I30 counts.
.macro SAME name
    inc I30
    mov I6, @z
    beq I5, I6, 9f
    call differ (\name, I0, I1, I5, I6)
9:
.endm

; op of two registers, three and two operands
.macro TWO op, name
    \op I5, a, b
    \op @z, @x, @y
    SAME \name
    mov I5, a
    \op I5, b
    SAME \name
.endm

; op of a register and a constant
.macro WITHK op, k, name
    mov @y, \k
    \op I5, a, \k
    \op @z, @x, @y
    SAME \name
    mov I5, a
    \op I5, \k
    SAME \name
    mov @y, b
.endm

.macro ONE op, name
    \op I5, a
    \op @z, @x
    SAME \name
    mov I5, a
    \op I5
    SAME \name
.endm

; an i32 op, of registers and with a constant past an i32's range (@z's low 4 bytes written: extended here)
.macro TWOW op, name
    \op I5, a, b
    \op @z, @x, @y
    mov.i32 I7, @z
    mov @z, I7
    SAME \name
    mov I5, a
    \op I5, b
    SAME \name
    mov @y, 6442450945
    \op I5, a, 6442450945
    \op @z, @x, @y
    mov.i32 I7, @z
    mov @z, I7
    SAME \name
    mov I5, a
    \op I5, 6442450945
    SAME \name
    mov @y, b
.endm

; a compare into a register, with a register and a constant (the general
; path's writes one byte of the destination)
.macro SETS op, name
    \op.i64 I5, a, b
    mov @z, 0
    \op.i64 @z, @x, @y
    SAME \name
    mov @y, 7
    \op.i64 I5, a, 7
    mov @z, 0
    \op.i64 @z, @x, @y
    SAME \name
    mov @y, b
.endm

; an i32 branch, of registers and with a constant (-1 as an i32), against the
; compare of the same names
.macro BRANCH op, set, name
    mov I5, 1
    \op.i32 a, b, 8f
    mov I5, 0
8:  mov @z, 0
    \set.i32 @z, @x, @y
    SAME \name
    mov @y, 4294967295
    mov I5, 1
    \op.i32 a, 4294967295, 8f
    mov I5, 0
8:  mov @z, 0
    \set.i32 @z, @x, @y
    SAME \name
    mov @y, b
.endm

.func ints(i64 a, i64 b, i64 n) -> i64
    mov I30, n
    mov @x, a
    mov @y, b
    TWO min, "min"
    TWO max, "max"
    WITHK min, -5, "min k"
    WITHK max, 9223372036854775807, "max k"
    SETS seq, "seq"
    SETS sne, "sne"
    SETS slt, "slt"
    SETS sle, "sle"
    SETS sgt, "sgt"
    SETS sge, "sge"
    ONE neg, "neg"
    ONE abs, "abs"
    ONE not, "not"
    ONE clz, "clz"
    ONE ctz, "ctz"
    ONE neg.u64, "neg.u64"
    ONE abs.u64, "abs.u64"
    bz b, 1f
    TWO div, "div"
    TWO rem, "rem"
    TWO div.u64, "div.u64"
    TWO rem.u64, "rem.u64"
1:  ret I30
.endf

.func narrow(i64 a, i64 b, i64 n) -> i64
    mov I30, n
    mov @x, a
    mov @y, b
    mov @z, 0
    TWOW add.i32, "add.i32"
    TWOW sub.i32, "sub.i32"
    TWOW mul.i32, "mul.i32"
    TWOW and.i32, "and.i32"
    TWOW or.i32, "or.i32"
    TWOW xor.i32, "xor.i32"
    BRANCH beq, seq, "beq.i32"
    BRANCH bne, sne, "bne.i32"
    BRANCH blt, slt, "blt.i32"
    BRANCH ble, sle, "ble.i32"
    BRANCH bgt, sgt, "bgt.i32"
    BRANCH bge, sge, "bge.i32"
    ret I30
.endf

; sel of each shape, and onto its own operands
.func select(i64 a, i64 b, i64 n) -> i64
    mov I30, n
    mov @x, a
    mov @y, b
    sel I5, a, a, b
    sel @z, @x, @x, @y
    SAME "sel"
    sel I5, a, 17, b
    sel @z, @x, 17, @y
    SAME "sel of a constant and a register"
    sel I5, a, b, -18
    sel @z, @x, @y, -18
    SAME "sel of a register and a constant"
    sel I5, a, 1, 0
    sel @z, @x, 1, 0
    SAME "sel of constants"
    mov I5, a
    sel I5, I5, b, 3
    sel @z, @x, @y, 3
    SAME "sel onto its condition"
    mov I5, b
    sel I5, a, 4, I5
    sel @z, @x, 4, @y
    SAME "sel onto its second value"
    mov I5, b
    sel I5, a, I5, 4
    sel @z, @x, @y, 4
    SAME "sel onto its first value"
    ret I30
.endf

.func counts(i64 a, i64 b, i64 n) -> i64
    mov I30, n
    mov @x, a
    ONE popcnt, "popcnt"
    ret I30
.endf

; F5 against @fz, by their bits.
.macro SAMEF name
    bitcast.i64.f64 I5, F5
    mov.f64 F6, @fz
    bitcast.i64.f64 I6, F6
    mov @z, I6
    SAME \name
.endm

.macro ONEF op, name
    \op.f64 F5, u
    \op.f64 @fz, @fx
    SAMEF \name
    mov F5, u
    \op.f64 F5
    SAMEF \name
.endm

.func floats(f64 u, f64 v, i64 n) -> i64
    mov I1, 0
    mov I30, n
    bitcast.i64.f64 I0, u              ; (what differ prints)
    bitcast.i64.f64 I1, v
    mov.f64 @fx, u
    mov.f64 @fy, v
    ONEF floor, "floor"
    ONEF ceil, "ceil"
    ONEF trunc, "trunc"
    cvt.i64.f64 I5, u
    cvt.i64.f64 @z, @fx
    SAME "cvt.i64.f64"
    sel.f64 F5, I30, u, v
    mov @x, I30
    sel.f64 @fz, @x, @fx, @fy
    SAMEF "sel.f64"
    mov I2, 0
    sel.f64 F5, I2, u, 2.5
    mov.f64 @fz, 2.5
    SAMEF "sel.f64 of a register and a constant"
    sel.f64 F5, I2, 3, v
    mov.f64 @fz, @fy
    SAMEF "sel.f64 of a constant and a register"
    sel.f64 F5, I2, -0.5, -0.0
    mov.f64 @fz, -0.0
    SAMEF "sel.f64 of constants"
    mov F5, v
    sel.f64 F5, I2, u, F5
    mov.f64 @fz, @fy
    SAMEF "sel.f64 onto its second value"
    mov F5, v
    sel.f64 F5, I30, F5, u
    SAMEF "sel.f64 onto its first value"
    ret I30
.endf

.func rounds(f64 u, f64 v, i64 n) -> i64
    mov I1, 0
    mov I30, n
    bitcast.i64.f64 I0, u
    mov.f64 @fx, u
    ONEF round, "round"
    ret I30
.endf

.func fused(f64 u, f64 v, i64 n) -> i64
    mov I30, n
    bitcast.i64.f64 I0, u
    bitcast.i64.f64 I1, v
    mov.f64 @fx, u
    mov.f64 @fy, v
    mov F9, -1.0
    fma.f64 F5, u, v, F9
    fma.f64 @fz, @fx, @fy, -1.0
    SAMEF "fma"
    mov F5, u
    fma.f64 F5, F5, v, F5              ; onto its first operand and its third
    fma.f64 @fz, @fx, @fy, @fx
    SAMEF "fma onto its first"
    mov F5, v
    fma.f64 F5, u, F5, F9
    fma.f64 @fz, @fx, @fy, -1.0
    SAMEF "fma onto its second"
    ret I30
.endf

.macro ALL2 f, vals, n
    mov I10, 0
5:  mov I11, 0
6:  mov I12, \vals[I10]
    mov I13, \vals[I11]
    call \f (I12, I13, I20) -> (I20)
    inc I11
    blt I11, \n, 6b
    inc I10
    blt I10, \n, 5b
.endm
.macro ALL2F f, vals, n
    mov I10, 0
5:  mov I11, 0
6:  mov F12, \vals[I10]
    mov F13, \vals[I11]
    call \f (F12, F13, I20) -> (I20)
    inc I11
    blt I11, \n, 6b
    inc I10
    blt I10, \n, 5b
.endm

.func compared
    lnew R0, 32
    lpush R0, 0, 1, -1, 2, -2, 7, -7, 64, 65535, 2147483647, 2147483648, -2147483648, -2147483649
    lpush R0, 4294967295, 4294967296, 6442450944, 81985529216486895, -81985529216486895
    lpush R0, 9223372036854775807, -9223372036854775807, -9223372036854775808
    mov I20, 1
    len I9, R0
    ALL2 ints, R0, I9
    ALL2 narrow, R0, I9
    ALL2 select, R0, I9
    ALL2 counts, R0, I9
    lnew R1, 32
    lpush R1, 0.0, -0.0, 0.5, -0.5, 0.49999999999999994, 1.0, -1.0, 1.5, 2.5, -2.5, 1.0000000000000002
    lpush R1, 4503599627370495.5, 4503599627370497.0, -4503599627370495.5, 9223372036854774784.0
    lpush R1, 9223372036854775808.0, -9223372036854775808.0, -9223372036854777856.0, 1e300, 5e-324
    lpush R1, inf, -inf, nan
    len I9, R1
    ALL2F floats, R1, I9
    ALL2F rounds, R1, I9
    ALL2F fused, R1, I9
    ncall "io.print_s" ("comparisons ")
    ncall "io.print_i" (I20)
    ncall "io.nl" ()
    ret
.endf

; ---- strcmp and lpop: what each gives, and its traps ----

.func order(ref s, ref t) -> i64
    strcmp I0, s, t
    ret I0
.endf
.func pop_i(ref l) -> i64
    lpop I0, l
    ret I0
.endf
.func pop_f(ref l) -> f64
    lpop F0, l
    ret F0
.endf
.func pop_r(ref l) -> ref
    lpop R1, l
    ret R1
.endf

.macro SHOWI v
    ncall "io.print_c" (' ')
    ncall "io.print_i" (\v)
.endm
.macro TITLE s
    ncall "io.print_s" (\s)
.endm
.macro CODE                            ; the caught error's code
    catch R9
    mov R9, R9->Error.code
    ncall "io.print_c" (' ')
    ncall "io.print_s" (R9)
.endm

.func strings
    TITLE "strcmp"
    call order ("abc", "abd") -> (I0)
    SHOWI I0
    call order ("abd", "abc") -> (I0)
    SHOWI I0
    call order ("abc", "abc") -> (I0)
    SHOWI I0
    call order ("ab", "abc") -> (I0)
    SHOWI I0
    call order ("abc", "ab") -> (I0)
    SHOWI I0
    call order ("", "") -> (I0)
    SHOWI I0
    call order ("", "a") -> (I0)
    SHOWI I0
    call order ("a\0b", "a\0c") -> (I0)    ; past a NUL
    SHOWI I0
    call order ("\xc3\xa9", "z") -> (I0)     ; bytes are unsigned
    SHOWI I0
    bufnew R0, 0
    bufcat R0, "abc"
    call order (R0, "abb") -> (I0)     ; a byte buffer: the general path's
    SHOWI I0
    call order ("abc", R0) -> (I0)
    SHOWI I0
.try n1
    call order ("a", null) -> (I0)
.endtry
n1: CODE
    lnew R1
.try n2
    call order (R1, "a") -> (I0)
.endtry
n2: CODE
    ncall "io.nl" ()
    ret
.endf

.func pops
    TITLE "lpop"
    lnew R0
    lpush R0, 5, 2.5, "s", 6
    lpush.i32 R0, 7
    call pop_i (R0) -> (I0)            ; an i32, read as an i64
    SHOWI I0
    call pop_i (R0) -> (I0)
    SHOWI I0
.try n1
    call pop_i (R0) -> (I0)            ; a reference: nothing popped
.endtry
n1: CODE
    len I1, R0
    SHOWI I1
    call pop_r (R0) -> (R2)
    ncall "io.print_c" (' ')
    ncall "io.print_s" (R2)
    call pop_f (R0) -> (F0)
    ncall "io.print_c" (' ')
    ncall "io.print_f" (F0)
    len I1, R0
    SHOWI I1
    lpop I2, R0
.try n2
    call pop_i (R0) -> (I0)
.endtry
n2: CODE
.try n3
    call pop_f (null) -> (F0)
.endtry
n3: CODE
.try n4
    call pop_r ("text") -> (R2)
.endtry
n4: CODE
    ncall "io.nl" ()
    ret
.endf

; ---- raw memory ----

; Each type stored and loaded at [p + d] and [p + i*s + d], at any alignment,
; against its bytes read one at a time.
.func bytes_at(ptr p, i64 at, i64 n) -> i64
    mov I3, 0
    mov I4, n
1:  dec I4
    blt I4, 0, 2f
    add I5, at, I4
    mov.u8 I6, p{I5}
    shl I3, 8
    or I3, I6
    jmp 1b
2:  ret I3
.endf

.macro BYTES at, n
    call bytes_at (P0, \at, \n) -> (I7)
    mov @z, I7
.endm

.func raw_forms(i64 a, i64 b, i64 n) -> i64
    mov I30, n
    alloc P0, 96
    mov I2, 3
    mov.i64 [P0], a
    mov.i64 I5, [P0]
    BYTES 0, 8
    SAME "i64 at [P]"
    mov.i64 P0{13}, a
    mov.i64 I5, P0{13}
    BYTES 13, 8
    SAME "i64 at P{d}"
    mov P0[I2*2+1], a
    mov I5, P0[I2*2+1]
    BYTES 56, 8
    SAME "i64 at P[I*2+1]"
    mov P0{I2*3+2}, a
    mov I5, P0{I2*3+2}
    BYTES 11, 8
    SAME "i64 at P{I*3+2}"
    mov P0{I2+5}, a
    mov I5, P0{I2+5}
    BYTES 8, 8
    SAME "i64 at P{I+5}"
    mov I5, I2                         ; the index as it was
    mov @z, 3
    SAME "the index of P{I+5}"
    mov.i32 P0{17}, a
    mov.i32 I5, P0{17}
    BYTES 17, 4
    mov I7, @z
    shl I7, 32
    sar I7, 32
    mov @z, I7
    SAME "i32 at P{d}"
    mov.i32 P0{I2*4}, b
    mov.i32 I5, P0{I2*4}
    BYTES 12, 4
    mov I7, @z
    shl I7, 32
    sar I7, 32
    mov @z, I7
    SAME "i32 at P{I*4}"
    mov.u8 P0{21}, a
    mov.u8 I5, P0{21}
    BYTES 21, 1
    SAME "u8 at P{d}"
    mov.u8 P0{I2*8-1}, b
    mov.u8 I5, P0{I2*8-1}
    BYTES 23, 1
    SAME "u8 at P{I*8-1}"
    bitcast.f64.i64 F0, a
    mov.f64 P0{31}, F0
    mov.f64 F5, P0{31}
    bitcast.i64.f64 I5, F5
    BYTES 31, 8
    SAME "f64 at P{d}"
    mov.f64 P0[I2+1], F0
    mov.f64 F5, P0[I2+1]
    bitcast.i64.f64 I5, F5
    BYTES 32, 8
    SAME "f64 at P[I+1]"
    ; constants
    mov.i64 P0{3}, -2
    BYTES 3, 8
    mov I5, -2
    SAME "i64 constant"
    mov.i32 P0[I2], -3
    BYTES 24, 4
    mov I5, 4294967293
    SAME "i32 constant"
    mov.u8 P0{I2*2}, 513
    BYTES 6, 1
    mov I5, 1
    SAME "u8 constant"
    mov.f64 P0[I2+2], 1.5
    BYTES 40, 8
    bitcast.i64.f64 I5, 1.5
    SAME "f64 constant"
    mov.f64 P0[2], 3
    BYTES 16, 8
    bitcast.i64.f64 I5, 3.0
    SAME "f64 of an integer constant"
    ; a pointer in raw memory, and through it
    add.p P1, P0, 64
    mov.p P0[5], P1
    mov.p P2, P0[5]
    mov.i64 P2[1], b
    mov I5, P0[9]
    mov @z, b
    SAME "through a pointer in memory"
    mov.p P0[I2+3], P2
    mov.p P0, P0[I2+3]                 ; onto its own base
    mov I5, P0[1]
    SAME "a pointer loaded onto its base"
    sub.p P0, P0, 64
    mov.p P0[5], null
    mov.p P0[I2+3], null
    mov I5, P0[5]
    mov I6, P0[I2+3]
    or I5, I6
    mov @z, 0
    SAME "null"
    free P0
    ret I30
.endf

.func load8(ptr p, i64 i) -> i64
    mov.i64 I1, p{I0}
    ret I1
.endf
.func load4(ptr p, i64 i) -> i64
    mov.i32 I1, p{I0}
    ret I1
.endf
.func load1(ptr p, i64 i) -> i64
    mov.u8 I1, p{I0*2+1}
    ret I1
.endf
.func loadk(ptr p) -> i64
    mov.i64 I1, p[1]
    ret I1
.endf
.func store8(ptr p, i64 i)
    mov.i64 p{I0*8}, I0
    ret
.endf

; The 8 bytes at p, p+8, ... summed until past the end: the loop's checks of p
; are made once, and the last load's bytes are partly inside. Returns the
; index that trapped.
.func scan(ptr p, i64 step) -> (i64, i64)
    mov I1, 0
    mov I2, 0
.try out
1:  mov.i64 I3, p{I1}
    add I2, I3
    add I1, step
    jmp 1b
.endtry
out:
    catch R0
    ret I1, I2
.endf

.macro TRY f, p, i
.try n\@
    call \f (\p, \i) -> (I5)
    SHOWI I5
    jmp o\@
.endtry
n\@: CODE
o\@:
.endm

.func raw_traps
    TITLE "raw"
    alloc P0, 20
    mov P0[0], 1
    mov P0[1], 2
    mov.i32 P0{16}, 3
    TRY load8, P0, 0
    TRY load8, P0, 12                  ; the last that fits
    TRY load8, P0, 13                  ; a byte too far
    TRY load8, P0, 19
    TRY load8, P0, 20
    TRY load8, P0, -1
    TRY load8, P0, -8
    TRY load8, P0, 9223372036854775807
    TRY load4, P0, 16
    TRY load4, P0, 17
    TRY load1, P0, 9
    TRY load1, P0, 10
    add.p P1, P0, 8
    TRY load8, P1, -8                  ; before the pointer, inside the block
    call loadk (P0) -> (I5)
    SHOWI I5
.try n1
    call loadk (P1) -> (I5)
.endtry
n1: CODE
.try n2
    call store8 (P0, 2) -> ()          ; bytes 16 to 23 of 20
.endtry
n2: CODE
    mov.i32 I5, P0{16}                 ; nothing of it stored
    SHOWI I5
    call scan (P0, 8) -> (I1, I2)
    SHOWI I1
    SHOWI I2
    free P0
.try n3
    call loadk (P0) -> (I5)
.endtry
n3: CODE
.try n4
    call loadk (null) -> (I5)
.endtry
n4: CODE
    lea P2, @x                         ; not raw memory: the general path's
    mov @y, 77
    call loadk (P2) -> (I5)
    SHOWI I5
    ncall "io.nl" ()
    ret
.endf

; sel of references
.func pick_r(i64 c, ref s, ref t) -> (ref, ref, ref, ref)
    sel.r R2, c, s, t
    sel.r R3, c, "yes", t
    sel.r R4, c, s, null
    sel.r R5, c, "yes", "no"
    ret R2, R3, R4, R5
.endf

.macro PRINTR r
    mov R9, \r
    bnz.r R9, 9f
    mov R9, "null"
9:  ncall "io.print_c" (' ')
    ncall "io.print_s" (R9)
.endm

.func refs
    TITLE "sel.r"
    mov I0, 1
7:  call pick_r (I0, "s", "t") -> (R0, R1, R2, R3)
    PRINTR R0
    PRINTR R1
    PRINTR R2
    PRINTR R3
    dec I0
    beq I0, 0, 7b
    ncall "io.nl" ()
    ret
.endf

.func main
    call compared () -> ()
    mov I20, 0
    lnew R0
    lpush R0, 0, -1, 81985529216486895, -81985529216486896, 4611686018427387904
    len I9, R0
    ALL2 raw_forms, R0, I9
    ncall "io.print_s" ("raw comparisons ")
    ncall "io.print_i" (I20)
    ncall "io.nl" ()
    call strings () -> ()
    call pops () -> ()
    call raw_traps () -> ()
    call refs () -> ()
    ret 0
.endf
