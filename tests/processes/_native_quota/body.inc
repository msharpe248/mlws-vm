; (Included by tests/processes/native_quota.masm and tests/jit/native_quota.masm.)
; A child with a quota of 20,000 instructions tells its parent i at each pass
; of a loop, until the quota ends it; the parent prints the last i it was told.
.include "std/io.inc"

.const INSNS = 3

.func by_value(i64 a, i64 b) -> i64
    sub I2, a, b
    ret I2
.endf

.func searches(i64 boss)
    quota INSNS, 20000
    ncall "regex.compile" ("(a|b)*c", "") -> (R0)
    ncall "text.repeat" ("ab", 500) -> (R1)
    mov I1, 0
1:  send boss, I1
    ncall "regex.test" (R0, R1) -> (I2)
    inc I1
    jmp 1b
.endf

.func sorts(i64 boss)
    quota INSNS, 20000
    closure by_value -> (R0)
    mov I1, 0
1:  send boss, I1
    lnew R1, 8
    lpush R1, 8, 7, 6, 5, 4, 3, 2, 1
    ncall "list.sort" (R1, R0) -> ()
    inc I1
    jmp 1b
.endf

.func last -> i64
    mov I0, -1
    mov I1, 0
1:  lnew R0, 1
    lpush R0, 0
    recv R0[0]                         ; an integer, or the child's Down
    tagof I2, R0[0]
    bne I2, 6, 2f
    mov I0, R0[0]
    jmp 1b
2:  mov R1, R0[0]
    PRINT_S R1->Down.code
    ret I0
.endf

.func main
    spawnm searches (PID) -> (I5)
    call last () -> (I0)
    PRINT_S " after searches: "
    PRINTLN_I I0
    spawnm sorts (PID) -> (I5)
    call last () -> (I0)
    PRINT_S " after sorts: "
    PRINTLN_I I0
    ret 0
.endf
