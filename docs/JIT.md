# The JIT

MLWSVM's JIT turns a function's quickened instructions into machine code,
for arm64 and x86-64, and runs it in mixed mode with the interpreter: the
machine code works on the same register windows, frames and heap as the
interpreter, and hands back to it at any instruction it does not compile.
A program's results, errors, instruction counts and preemption are the same
with it as without it. It removes the interpreter's dispatch, and keeps a
block's registers, and a loop's, in machine registers: programs whose time
goes to dispatch (calls, loops, field and element access) take 20–78% less
time.

```
mlwsvm run --jit on prog.masm              # compile each function once it is hot
mlwsvm run --jit on --jit-report - prog.masm   # and say what it did
```

The JIT is off unless asked for. It is also `MLWSVM_JIT=on`, `; option:
--jit on` in a test, and `mlws_set_option(vm, "jit", "on")` for a host
([EMBEDDING.md](EMBEDDING.md)).

## Options

| Option | Default | Meaning |
|---|---|---|
| `--jit off\|on\|all` | `off` | `on`: compile each function once it is hot. `all`: compile every function as it is loaded, and enter its machine code at every block, which is slower but runs every compiled instruction (for testing). `0` and `1` mean off and on. |
| `--jit-hot N` | 1000 | with `--jit on`, how many calls and loop iterations make a function hot |
| `--jit-report FILE\|-` | (none) | when the run ends, write what the JIT did to FILE (`-`: stderr) |

`MLWSVM_JIT_DUMP=FILE` writes each piece of machine code as `.byte` lines,
to check with an assembler and a disassembler (`cc -c FILE.s && objdump -d
FILE.o`).
`MLWSVM_JIT_MAP=FILE` writes where each compiled instruction's machine code
starts, a line `ADDRESS FUNCTION PC MNEMONIC` per instruction, then where the
function's stubs (its side exits' and stops' code) and its code end, so a
sampling profiler's addresses can be put back on the program's
instructions.

## When a function is compiled

With `--jit on`, a function's first instruction and the head of each of its
loops count each time they run. When the count reaches `--jit-hot`, the
function is compiled, and its next block start goes into the machine code:
a loop that made its function hot goes on in the machine code at its next
iteration, since the interpreter's frame and registers are the machine
code's too. A function that never gets hot is never compiled, so a large
program starts as fast as without the JIT: compiled Lua's `nbody` (a 1.1 MB
file of 335 functions, most of them the Lua runtime's) compiles 5 of them,
in 2 ms on the M5. Compiling every function (`--jit all`) takes 6 ms and 4 MB
of machine code.

Compiling takes a lock of the VM's; other worker threads go on running the
function in the interpreter meanwhile, and in the machine code once it is
installed.

## What it compiles

The JIT compiles the quickened forms ([PERFORMANCE.md](PERFORMANCE.md#how-the-interpreter-is-made-fast)):

* moves, integer and float arithmetic, `i32` arithmetic, shifts, `min` and
  `max`, division and remainder, one-operand arithmetic of integers and floats,
  roundings, `fma`, `sel`, conversions and bit casts (on x86-64, `popcnt`, `fma`,
  and `floor`, `ceil` and `trunc` where the processor has instructions for them,
  and `round`, half away from zero, never: those are stepped);
* compares into a register and compare-and-branch, signed, unsigned and
  float, `jmp`, `jtab`;
* calls, closure calls, returns and tail calls;
* struct fields, list and array elements, bytes of strings and byte
  buffers, globals, closure captures, `len`,
  constants stored to fields, elements and globals,
  `new` and `lnew` (for a struct, and for a list whose storage is inside
  it, the allocator's pointer bump in machine code: DESIGN.md §11.2),
  `lpush` (a full list grown by a call of C, in a stub out of the way), `lpop`,
  `mget` of a constant key or a key in a register,
  `mnew`, `mset` and `mhas` (by calls of C),
  `ldv`, `typeof`, `isa`, `bisa`, `bnisa`, and a tuple's tag test;
* raw memory loaded and stored (a register or a constant) by type, at an
  offset or a scaled register index, and bytes of it tested by `bz`/`bnz`
  (`mov.f64 F0, P1[I2]`, `bnz.u8 P1{I2}, L`), each checking the segment, and
  that its first and last bytes are inside;
* the string builders, `strcat`, `bufcat`, `tostr`, `substr`, `bufnew` and
  `bufpush`, and `strcmp`, by calls of their quickened forms' C functions.

It also compiles a few generic instructions that have no quickened form,
from their operands: `i64` and `u64` add, sub, mul, and, or, xor (of any
number of operands) and compares into a register, with constants
and closure captures; and `f64` add, sub, mul and div of F registers,
constants and list or array elements, into an F register or an element
(`add.f64 R1[I2], R3[I2]`).

Each form does what its handler's fast path does, with the same checks.
Whatever the handler hands to the generic instruction (a struct of another
type, an index out of range, an element or capture of another type, a list
without room, a map's `len`) is a *side exit*: the machine code writes back
the registers it changed, and stops before the instruction for the
interpreter to run it.

Any other instruction (a native call, a string operation, a coroutine
instruction, a throw) is *stepped*: the machine code calls the
instruction's own handler and goes on after it, in the machine code of
wherever the instruction went (the next instruction, a branch's target, a
callee). `yield`, `sleep` and `break` stop for the interpreter instead.

The report lists the forms stepped most and the instructions the
interpreter took over at most, which is how a form worth compiling shows
up.

## How it runs with the interpreter

**Blocks.** A function's compiled instructions fall into basic blocks. The
first instruction of a block where entering pays gets the execution opcode
`Q_JIT` (the instruction's own form is kept aside), whose handler enters the
machine code there. Entering and leaving costs about as much as 20
interpreted instructions, and so does a step, so a block is entered only if
what runs from it before the interpreter must take over has a loop or a
call, or is long, and steps rarely (for a loop, rarely within the loop
itself: what runs before it, once, does not count). (`--jit all` enters at
every block.)

**The slice.** Each block's code starts by taking its length from the
slice's count, or, if the slice has less left, by stopping before its first
instruction for the interpreter. So `Process.insns`, instruction quotas and
preemption are exactly the interpreter's, and a slice can end in the middle
of a loop as it would without the JIT.

**Calls.** A call from machine code pushes the frame as the interpreter's
call does and goes to the callee's machine code. A direct call to a function
that has no machine code stops for the interpreter, which makes it; a
closure call goes to the interpreter at the callee's first instruction. The
call clears the callee's window two words at a time (`stp` on arm64, a
16-byte store on x86-64), writes the frame's pc and flags as one word, and
stores caller arguments that are live in the register cache straight from
their machine registers into the callee's window without reloading them from
memory.
Its continuation follows it in the machine code, and the code of the
instruction after the call follows the continuation. A return to a call made
from machine code goes to the continuation, with the first four results in
machine registers (the rest go through memory); any other return is the
interpreter's. Calls and returns are
paired machine calls and returns, so the CPU's return predictor follows
them. On arm64 nothing is pushed; on x86-64 a call pushes its return
address, and a return checks it against the frame's continuation. A call
stops for the interpreter when the machine stack is near 256 KB deep, and
the interpreter grows the frame and register stacks when they are full.

**Closure calls.** A closure call (`calli`) or closure tail call (`tcalli`)
records, in its call site, the function it called last. Compiled once hot,
it is compiled for that function, if the call suits it (its arguments and
results fit the function's parameters and results): the machine code checks
that the value called is a closure of that function, and then calls it as a
direct call does, with the closure in the frame; anything else (a closure of
another function, something that is not a closure) takes the general
closure call, which checks the callee's parameters at each call. Both go on
at the same machine call, so the continuation is the same either way. A
call site that calls one function from many closures (a method, a callback)
is the common case: on the M5, compiled Lox's `invocation` and `properties`
take 56% and 36% less time than with the general call, and Lua's `methods`
31% less. With
`--jit all` every function is compiled before any call has run, so nothing
is compiled for a callee.

**Registers.** Inside a block, I and F registers live in machine registers
once read or written, and those changed are written back at the block's
end: 16 general and 24 float registers on arm64, 5 and 13 on x86-64. On
arm64, an R register read twice in a block also stays in a general register
that is free: it is written to the window as soon as it is set, where the
collector sees it, so it is never written back. What a block has checked of an R register's object (a struct of a type, a
list, or a typed array) holds until the register is set again, so a second
field or element of the same object skips the checks. Because a typed array's
length is fixed, a block also remembers up to four `(array, index)` pairs
whose bounds it has checked, skipping repeat length checks until either
register is written; two-operand `f64` arithmetic on a known typed array
element (`sub R1[I1], F0`, `add.f64 R0[I1], R1[I1]`) checks bounds once and
updates the element in place (on x86-64, using indexed addressing with a
displacement to fold `ObjArray.data` into the load and store).

**Falling through.** A block that only the conditional branch ending the
block before reaches by falling through (no branch, `jmp` or `jtab` goes to
it), outside a loop, goes on with that block's machine registers: the branch
writes the changed ones back to the window before it, as at any block's
end, but the block after it does not load them again, and keeps what the
block before checked of R registers. Such a block is never entered from the
interpreter.

**Two-word values.** Compiled Lox reads a value as its number word and
then its reference word (`mov.f64 F1, R2[I3]`, `mov.r R1, R2[I3+1]`), and
compiled Lua as its tag word and then `ldv` of its number. Two such loads of
different banks from one object, at an index and the one after it, are one
form: one check that the object is a list, then both loads. Anything but a
list stops before the first, since an array's elements have one type and
cannot give both. The block knows the object is a list from then on.

**Globals.** A global of the function's own module is read or written
without checking its segment's size, since a process's segment of a module
is that module's size; a global of another module is checked. That the
process has a module's globals at all is checked once a block, and a
global's word is read at an offset fixed when it is compiled. Together with
falling through, against 0.12.0 on the M5, the i7 and the Ryzen: compiled
Lua's `nbody` 6–7% less time, `methods` 5–9%, `fannkuch` 1–13%, and Lox's
`zoo` and `properties` 4–13% and 3–9%.

**Loops.** A loop keeps its I and F registers in machine registers across
iterations when they fit: they are loaded on the way in and written back on
every way out (a branch out, a side exit, the slice's end). The loop is the
code from its head that reaches its branch back, so a cold path in its
range that leaves it (a type check's slow path to a return or an error) is
not part of it. A call or an instruction the interpreter runs inside it is
a *hole*: the registers are written back before it and loaded after it, as
they are on any way back in past the head (a slow path that rejoins the
loop, or the interpreter). A loop with more than 2 holes on arm64, or any on
x86-64, does not keep its registers: each hole costs a write-back and a
load of all of them. A loop whose registers do not all fit keeps those it
uses most, and leaves the rest of the cache's slots (at least three, and as
many as its widest instruction uses) to the others, block by block. When an
enclosing loop has no holes, fits all of its I and F registers without
spilling, and does not stop an inner loop from hoisting its own invariants,
the outer loop is chosen so both levels stay in registers without reloading
at each outer iteration.

Loop-invariant R registers stay in otherwise-unused general slots for the
duration of the loop (on x86-64 too, where loading them once at loop entry
avoids the per-block move cost that keeps intra-block R caching off). Type
guards for loop-invariant structs, lists and typed arrays (using sole
`anew`/`lnew` definitions as hints), and raw-memory segment checks for
loop-invariant P registers used in `.u8` operations (hoisted to `data + off`
and `size - off` in two free general slots when the loop has no holes or C
stubs), are lifted into the loop's preheader—only when the guarded access
dominates every back edge of the loop, so an untaken conditional branch
cannot trigger repeated preheader exits. On a failed preheader guard, the
loop stops cleanly for the interpreter before its first instruction. For a
hoisted raw pointer with a non-zero offset, the fast path compares the index
unsigned against `size - off`; a negative index whose sum with `off` is still
in bounds side-exits to the interpreter.

**Tools.** The debugger, profiler and tracer see every instruction, so a run
under them compiles nothing.

### Reloading

A reload (`module.reload`) changes what a call means, and machine code is never
patched. Compiled calls read the callee's `jit_entry` before each call, so
clearing it (`interp_jit_forget`) makes them stop for the interpreter's call, whose
operand then names the new version. A function with call sites that moved goes back
to its quickened forms and counts towards compiling again, for what it calls now;
its old machine code stays in memory, since the process that asked may be in it.
The old version's exported functions stay interpreted.

## Memory

Each VM has its own code memory (64 MB of address space, reserved when it
first compiles something, and freed with the VM). Code is written, then
made executable, and never written again: on macOS on Apple silicon, the
memory is `MAP_JIT`, writable or executable for each thread in turn; on
Linux each piece of code has pages of its own, made executable once
written. If the memory runs out, later functions stay interpreted. So does
a function whose machine code on arm64 would be 1 MB or more (a generated
table of thousands of instructions), since a conditional branch there
reaches only 1 MB, and a side exit's branch must reach the end of the
function's code. A host
built with the hardened runtime needs the
`com.apple.security.cs.allow-jit` entitlement for `MAP_JIT`; without it the
JIT compiles nothing.

## Platforms

The JIT needs the tail-call interpreter (Clang, or GCC 15 and later) on
arm64 or x86-64: macOS, Linux, Windows, FreeBSD and OpenBSD. On Windows,
the machine code is the same as elsewhere. On x86-64 the C functions it
calls use System V's calling convention there too (Clang's `sysv_abi`);
on arm64 the convention is the usual one, and x18, which Windows reserves,
is never used (macOS reserves it too). The machine code has no unwind
tables, so on Windows a trap's `longjmp` must not unwind: on x86-64 `setjmp`
is given no frame, and on arm64 MinGW's `__mingw_setjmp` and
`__mingw_longjmp` are used. Elsewhere (other processors, older GCC,
ThreadSanitizer builds, which use the dispatch loop) `--jit` is accepted
and the program runs in the interpreter.

## The report

```
$ mlwsvm run --jit on --jit-report - nbody.masm 500000
...
mlwsvm jit (arm64): a function compiled after 1000 calls or loop iterations
  functions compiled  5
  instructions        6571 of 6745 compiled (97.4%)
  loops               0 with their registers in machine registers
  closure calls       0 of 0 compiled for the function they called last
  machine code        601076 bytes, in 1.89 ms
  entries             567441, 1130332729 instructions run in machine code (1992.0 per entry)
  stepped             2 instructions
  most stepped (forms the JIT does not compile):
               2  mget (form 95)
  most common stops (where the interpreter took over, a time slice's end included):
          108499  mov (form 214)
           90500  bne (form 226)
           ...
```

*Entries* counts the times the interpreter entered the machine code;
*stepped* the instructions it ran by their handlers. A stop is where the
machine code handed over: a side exit, an instruction it does not compile,
a return to the interpreter, or the end of a time slice (2,000 instructions
by default: about one per entry above). Entries, steps and stops are counted
only for a report.

## Testing

* `tests/jit/` checks the machine code against the interpreter: every form,
  with its side exits; calls, tail calls, closures, unwinding through
  machine-code frames and coroutines; loops with their registers in machine
  registers, entered from the interpreter in the middle; hot compiling;
  closure calls compiled for their callees, given closures of other
  functions and values that are not closures; a tail call made for callers
  that take its results differently;
  processes on four threads compiling the same functions; and an
  instruction quota stopping a process at the same instruction. Their
  expected output is the interpreter's.
* `; expect-jit: compiled FUNCTION N`, `; expect-jit: loops FUNCTION N`,
  `; expect-jit: speculated FUNCTION N` (closure calls compiled for a callee),
  `; expect-jit: hoisted FUNCTION N` (loop-invariant R guards and raw-P checks
  hoisted) and `; expect-jit: steps N` in a test check what the JIT did (where
  the build has one). A line ending with `arm64` or `x86-64` is checked only
  for that JIT.
* `make check-jit` runs every test and example with `--jit all` (also under
  GC stress and with every module optimized) and with `--jit on
  --jit-hot 2` (also on one worker thread). `make check-asan` runs the tests
  with `--jit all` and `--jit on --jit-hot 2` too. CI runs both on Linux (x86-64 and arm64) and
  macOS, and `check-jit` on Windows (x86-64 and arm64).
* The Brainfuck, Lox, Lua and Erlang compilers' suites pass with the JIT,
  plainly, under GC stress and at `-O3`.

## Performance

[PERFORMANCE.md](PERFORMANCE.md#the-jit) has the results on the three
machines, for the benchmarks and the compilers' programs. Calls (`fib`) take
62–69% less time, closure calls (`closures`, compiled Lox's `invocation`)
52–85% less, loops (`loop`, `fannkuch`, `spectralnorm`) 56–81% less,
field and element access with method calls (compiled Lua's `nbody` and
`methods`, Lox's `trees`) 46–67% less, arithmetic on elements
(`bench/nbody`) 91–92% less, and bytes of raw memory (`sieve`) 53–63% less.
Where the time goes to natives (`maps`) or the scheduler (Erlang's `ring`),
the JIT changes little.

## Design

The machine code is written directly, one encoder per processor
(`src/vm/jit_a64.inc`, `src/vm/jit_x64.inc`), behind one set of
operations (`jm_*`) that `src/vm/jit.inc` writes every form in, once. The
alternative was copy-and-patch (compiling the interpreter's handlers into
templates at build time), which keeps the machine code and the handlers
from drifting apart but needs Clang and an extractor of object-file
relocations in the build, and gives up the register cache, which is most of
the gain on loops. The tests guard against drift instead: every form runs
against the interpreter's results under `--jit all`, and so do the whole
suite and the compilers' suites.

What it does not do: it does not reorder or remove instructions (that is
the optimizer's job, [OPTIMIZER.md](OPTIMIZER.md)), speculate on types
(only on a closure call's callee), inline, or keep values in machine
registers across calls (a call in a loop is a hole). A function's
machine code is kept for the life of the VM.
