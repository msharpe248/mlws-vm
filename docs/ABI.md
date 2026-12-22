# MLWSVM Execution Model and ABI

This document explains what happens when MLWSVM code runs: processes, registers, the
calling convention, the data stack, memory and traps. Compiler writers should read
it alongside [TARGETING.md](TARGETING.md).

## 1. Processes

A program runs as a **process**. Each process owns:

* a call-frame stack and a register stack, on which each frame's window holds
  its `I`, `F`, `R` and `P` registers one after another
* a **data stack** of 8-byte words (1 MiB by default; `mlwsvm run --stack-words N`)
* any number of **coroutines**, each with frames, registers and a data stack of
  its own (§8)
* its own copy of every loaded module's **global segment**
* its own **raw heap** (blocks created with `alloc`)
* its own **garbage-collected heap** (§6) and handle table
* a **mailbox** of messages, and its **quotas** and statistics

Processes share nothing mutable. Loaded code, constant-pool strings and large
strings that have been sent are immutable and shared. Everything else belongs to
exactly one process.

### 1.1 Scheduling

* `mlwsvm run` starts `main` as process 1. More are started with
  `spawn f (args) -> (pid)`. Process ids are positive and never reused.
* Scheduling is **preemptive**. Each process runs for a time slice of 2,000
  instructions, then the next ready process runs. A process in an endless loop
  never starves the others.
* Processes run **in parallel** on several OS worker threads: one per CPU core by
  default, or `mlwsvm run --threads N` (also `MLWSVM_THREADS=N`). A process runs
  on one thread at a time, but may move to another thread between time slices.
  Each thread has its own queue of ready processes; a thread with nothing to do
  takes half of another thread's queue (work stealing).
* A process that executes `recv` with an empty mailbox, or `sleep`, stops using
  the CPU until a message or its timer arrives. A process woken by a message is
  queued on the sender's thread, so a pair of processes talking to each other
  tends to stay on one thread. Threads with no work sleep.
* **Ordering.** With one thread, scheduling is deterministic round robin. With
  more, the only ordering is what messages impose: messages from one process to
  another arrive in the order they were sent, and a process's messages arrive
  before the `Down` sent when it ends. Anything else (which of two processes runs
  first, the order in which their lines of output appear) can vary from run to
  run.
* **Output comes out a whole line at a time.** What a process prints
  (`io.print*`, `fs.write` to `fs.stdout`) is kept until it prints a newline;
  then the whole line is written at once. So lines of processes (or programs)
  running at the same time never mix, however many prints make up each line.
  An unfinished line goes out when the process stops running other than by
  using up its time slice (it waits in `recv`, sleeps, waits for I/O or a
  blocking call, stops in the debugger, or ends), when it calls `io.flush`, and
  before it writes to `fs.stderr`. So a prompt appears before the program waits
  for its answer. A line longer than 64 KiB goes out in pieces.
* A process waiting for I/O (a pipe or socket, [STDLIB.md](STDLIB.md)) waits in
  the poller, like `recv`, holding no thread; the monitor shows it as `io`.
* **The program ends when `main` ends**, or when any process calls `os.exit`.
  Any processes still running are stopped, and the exit code is `main`'s (or
  `os.exit`'s). If `main` waits in `recv` while every other process
  is also waiting, so no message can ever arrive, `main` gets a catchable
  `E_DEADLOCK`.
* **Several programs** can run in one VM: `mlwsvm run a.masm x --also b.masm y`
  starts each program's `main` as a process of its own, with its own `os.args`.
  Every process belongs to the program whose process spawned it. When a
  program's `main` ends, that program's other processes are stopped (their
  monitors see `E_KILLED`), and the others run on; the run ends when the last
  program's `main` ends, or at once when any process calls `os.exit`.
  Each program's imports look in its own directory first, and a module found
  there is that program's (programs from one directory share it), so two
  programs may both have a `main` or a `util`
  ([ASSEMBLY.md §8](ASSEMBLY.md#8-modules-and-libraries)). Programs share
  the scheduler, the modules on the library path, one version of each
  library (chosen against every program's `.requires`) and the name
  registry, so they can find each other with
  `proc.whereis` and send messages. The exit status is that of the first
  program on the command line that did not succeed (a load error 65, an
  uncaught error 70, else its return value), or 0. When every process is
  waiting, each waiting `main` gets `E_DEADLOCK`.
* The debugger, tracer and profiler see every instruction, so a program run under
  them uses one thread.

### 1.2 Messages

* `send pid, value` appends a copy of `value` to the receiver's mailbox, and
  `recv dst` takes the oldest message (FIFO). `recvt dst, ms, Ltimeout` gives up
  after a timeout, and `mlen` counts the waiting messages.
* A message keeps its type, as a list element does: `send.f64` / `recv F0`, a string
  received into an `R` register, and so on. Receiving into the wrong register bank
  traps with `E_TYPE` and leaves the message in the mailbox.
* References are **deep-copied** into the receiver's heap, preserving sharing and
  cycles, so the sender and receiver never share a mutable object. Constant
  strings are shared, since they are immutable, and so is a string of 4 KiB or
  more, which goes by reference. Raw pointers are process-local and cannot be sent
  (`E_TYPE`), nor can weak references. `spawn` arguments are copied the same way.
* A pid whose top 16 bits are not zero names a process on another node. `send`
  takes it through `std.node`, and drops the message if that node is not connected
  ([STDLIB.md](STDLIB.md#other-vms-stdnode)). `PID` is always the plain local pid, and
  `link`, `monitor` and `kill` work only on those.
* Sending to a finished or unknown process silently does nothing.
* The sender copies a message into a separate block of objects, and the receiver
  links that block into its own heap when it next runs (or at `recv`). So a heap
  is only ever touched by its own process's thread, and messages count towards
  the receiver's heap (and its heap quota) from then on.

### 1.3 Failure: links and monitors

A process **fails** when an exception escapes it, when it is killed (`kill pid`,
`E_KILLED`), or when it exceeds its instruction quota or its wall-clock deadline
(§1.4). Otherwise it exits normally when its entry function returns or it
executes `halt`.

* `monitor pid`: when that process ends, this one receives a `Down` struct with
  fields `pid`, `exit` (the exit code), and `code` / `message`, which are null for a
  normal exit and the error otherwise. Monitoring a process that no longer exists
  delivers a `Down` immediately, with code `E_NOPROC`. `spawnm` (and `spawnim` for
  closures) starts a process already monitored, so its `Down` is never missed.
* `link pid`: the two processes fail together. When one fails, the other is
  killed with `E_LINKED`, and so on along chains of links. A normal exit just
  removes the link. If a failure reaches `main`, the program ends with that error.
  A process whose own wall-clock deadline has passed ends with `E_QUOTA`
  instead, however it was stopped: processes that share a deadline all end
  with it, in whatever order.
  `spawnl` (`spawnil`) starts a process already linked.
* A child process that fails with nobody monitoring or linked prints a crash
  report on stderr, so failures are never silent; one stopped on purpose, by
  `kill` or by its deadline, does not.
* By the time a `Down` arrives (or a linked process is killed), the process's
  files, sockets and other foreign handles are closed and its registered names
  are gone. So a supervisor can restart a server at once, on the same port and
  under the same name.
* `kill` stops a waiting or ready process at once. A process that is running on
  another thread at that moment stops at the end of its time slice, at most 2,000
  instructions later; `alive` reports it dead straight away, and messages sent to
  it are dropped.

### 1.4 Quotas

`quota kind, limit` lowers one of the current process's limits; a process can't
raise its own limits. Every process starts with the VM's default limits:
unlimited, unless set with the `--quota` option, which therefore also limits
`main`. Processes inherit the limits of the process that spawned
them, so to sandbox untrusted code, spawn a wrapper that sets quotas and then calls
it.

| Kind | Limit | When exceeded |
|---|---|---|
| 0 | heap bytes (the collector runs early as the limit approaches) | catchable `E_QUOTA` at the allocation |
| 1 | raw-memory bytes | catchable `E_QUOTA` at `alloc`/`realloc` |
| 2 | waiting messages in the mailbox | catchable `E_QUOTA` in the **sender** |
| 3 | instructions executed in total | the process is stopped with `E_QUOTA` (a hard CPU limit) |
| 4 | foreign calls (natives from extensions and `.extern`); 0 shuts out native code | catchable `E_QUOTA` at the call |
| 5 | OS calls (`fs.*`, `os.*`, `net.*`; [STDLIB.md](STDLIB.md)); 0 shuts out files, commands, the network and the environment | catchable `E_QUOTA` at the call |
| 6 | milliseconds of wall-clock time from now: a deadline | the process is stopped with `E_QUOTA`, as `kill` stops it, whatever it is doing |

**The wall-clock deadline** (kind 6) is a moment, not a length of time: `quota
6, 100` stops the process 100 ms from now, and a process it spawns, even 40 ms
later, inherits the same moment, so a parent's deadline holds for everything
it starts. Like the other kinds it only moves earlier. A process waiting
(`sleep`, `recv`, `proc.call`, a socket in the poller) stops at once when it
passes; one running, at the end of its time slice; one in a call on the I/O
thread pool (a regular file), when the call returns. `proc.deadline_ms()` says
how much is left ([STDLIB.md](STDLIB.md#request-and-reply)), to pass on as the
timeout of what it waits for. A deadline costs nothing until it passes: no
check on any instruction, and one entry in the scheduler's timers for each
live process that has one.

Since quotas cannot be raised, a deadline for part of a program is a process:
spawn one (`spawnm`) that sets the deadline and does the work, its helpers
spawned with `spawnl`, and wait for its `Down`. `E_QUOTA` in it means the time
ran out; `kill` stops it, and all it linked, sooner.

`mlwsvm run --stats` reports processes spawned, the most alive at once, time
slices, and instructions across all processes. `proc.count` returns the number
of live processes.

## 2. Registers and frames

Every **call** creates a frame with a fresh window of registers, each of which
reads as zero until it is written:

```
caller frame:   I0..I(n-1)   F0..   R0..   P0..       (window sized for caller)
callee frame:   I0..I(m-1)   F0..   R0..   P0..       (fresh window sized for callee)
```

* The size of each bank's window is computed by the assembler (highest register
  used + 1, at least the parameter count, at least `.regs`). It is stored in the
  module and checked by the verifier, so a function can only touch its own window.
* No register is shared between caller and callee. There are no callee-saved or
  caller-saved registers to manage: when a call returns, the caller's registers
  are exactly as it left them.
* `SP`, `FP` and `PID` are per process, not per frame.

### 2.1 Calling convention

```asm
call f (a0, a1, ...) -> (d0, d1, ...)
```

1. Each argument is read **in the caller**, left to right, using the callee's
   declared parameter type.
2. A new frame is pushed. `FP` is set to the current `SP`.
3. Arguments are bound **per bank, in order**: the first int-class parameter (any
   of `b c i8..u64`) goes to `I0`, the next to `I1`, and so on. Floats go to `F0, F1, ...`,
   references to `R0, ...` and pointers to `P0, ...`.

   ```asm
   .func f(i64 a, f64 x, ref s, i64 b, ptr p)   ; a=I0 b=I1 x=F0 s=R0 p=P0
   ```
4. `ret v0, v1, ...` reads its values in the callee, with the declared result
   types if there are any (otherwise their natural types). It pops the frame,
   restores `SP` and `FP` to their values at the call, and writes `v0, v1, ...` to
   the caller's `d0, d1, ...`. The caller may take fewer results than are returned,
   but not more (`E_RET_COUNT`).
5. Destinations can be any writable operand: registers, stack slots, globals, or
   memory through pointers.

At load time the verifier checks every call against the callee's signature: the
argument count, and the argument and result operand kinds (for example, a float
literal can't be passed to an `i64` parameter). This includes calls across modules.

### 2.2 Stack-passed arguments

Up to 30 arguments fit in a call instruction. For more, or for variadic functions,
pass values on the data stack:

```asm
; caller
    push a2, a1, a0           ; push in reverse, so ARG[0] = a0
    call sum3 -> (I0)
    drop 3                    ; the caller removes its arguments

; callee
.func sum3
    add I0, ARG[0], ARG[1], ARG[2]     ; ARG[n] = FP[n]
    ret I0
.endf
```

### 2.3 Frame layout on the data stack

```
higher addresses
    ...                caller's data
    ARG[1]   = FP[1]
    ARG[0]   = FP[0]   <- FP (= SP at the call)
    LOC[0]   = FP[-1]  \
    LOC[1]   = FP[-2]   > reserved by `enter 3`
    LOC[2]   = FP[-3]  /  <- SP after enter
    ...                pushes made by the callee
lower addresses
```

* `enter n` reserves n zeroed words: `SP -= n words`.
* There is no `leave`: `ret` restores `SP` to `FP`'s value at entry, freeing locals
  and anything else the callee pushed.
* The caller's own pushes (stack arguments) are above `FP` and survive the call.

### 2.4 Closure calls

`calli R0 (args) -> (results)` binds arguments exactly like `call`, but to the
closure's function, which is only known at run time. The argument count and each
argument's register bank are checked when the call runs (`E_TYPE`), not by the
verifier. The new frame records the closure, so `UP[n]` reaches its captures. A
closure's captures are GC roots while it runs.

### 2.5 Tail calls

`tcall f (args)` replaces the current frame with a call to `f`. `f`'s results go
directly to the current function's caller, and the stack depth does not grow, so
tail recursion runs in constant space. Because the current frame is freed first,
`tcall` supports **register arguments only**: don't pass stack arguments to a tail
call.

### 2.6 Natives

`ncall "name" (args) -> (results)` calls a host function. Parameter and result
types come from the native registry ([NATIVES.md](NATIVES.md)) and are checked by
the verifier. Natives do not create a frame.

Natives also come from native extensions (`.extension "name"`) and from C
functions declared with `.extern` ([EXTENDING.md](EXTENDING.md)). Errors in that
foreign code are raised as `Error`s once it returns. A *blocking* one runs on a
pool of I/O threads, and its process waits meanwhile (state `native` in the
monitor). Foreign calls count towards quota kind 4.

### 2.7 Program entry and exit

* The root module must define `main` with no parameters.
* The process ends when `main` returns. If `main`'s first result is an integer,
  it is the **exit code** (the OS sees its low 8 bits). Otherwise the exit code is 0.
* `halt [code]` ends the process immediately, from any depth.
* `mlwsvm run` exits with 65 if the program fails to load and 70 on a runtime trap.

### 2.8 Limits

Limits marked *option* can be changed with a VM option (`--max-frames N` on the
command line, `MLWSVM_MAX_FRAMES=N` in the environment, or `; option:` in a test;
see [TOOLING.md](TOOLING.md#vm-options)). The others are fixed by the instruction
encoding, the pointer layout or the object headers.

| Limit | Value |
|---|---|
| Registers per bank | 32 |
| Operands per instruction | 32 (calls: target + count + 30 arguments/results) |
| Call depth | 100,000 frames (`E_CALL_DEPTH`); *option* `--max-frames`. Frames live on the heap, not the C stack, so a deeper limit only costs memory |
| Data stack | 131,072 words (1 MiB) per process, allocated when first used; *option* `--stack-words` |
| Coroutine data stack | 1,024 words (8 KiB) by default; 16 to 2^29 − 1 words (2^27 on a 32-bit host), set by `conew`'s third operand (§8) |
| Time slice | 2,000 instructions; *option* `--slice` |
| Starting quotas | unlimited; *option* `--quota heap=…,raw=…,mailbox=…,insns=…,foreign=…,os=…,wall=…` (§1.4) |
| Raw block size | < 4 GiB (1 GiB on a 32-bit host) |
| Modules per VM | 4,094 |
| Elements in a string or buffer | < 2^31 |
| Elements in an array, list or map | < 2^31 (2^26 on a 32-bit host) |
| BigInt / decimal coefficient | 2^24 limbs of 32 bits (about 160 million digits) |
| Decimal exponent | ±1,000,000 |

## 3. Instruction semantics shared by many opcodes

* **Canonical integers.** Integer registers hold 64-bit values that are canonical
  for the type last written: signed narrow types are sign-extended and unsigned
  ones zero-extended. Operations wrap modulo 2^width. Reading a register as a
  narrower type truncates it first.
* **Two-operand forms.** `op dst, src` means `dst = dst op src`.
* **Variadic forms.** `op dst, s1, s2, ..., sN` folds left to right.
* **Division.** Integer division and remainder truncate toward zero and trap with
  `E_DIV_ZERO`. `INT64_MIN / -1` wraps to `INT64_MIN`. Float division never traps.
* **Comparisons.** Comparisons involving NaN are false (except `!=`). Signedness
  comes from the instruction type: `blt.u64` compares unsigned.
* **Conversions.** `cvt` from float to int truncates toward zero and saturates; NaN
  converts to 0.

## 4. Pointers

A pointer (`p`) is a checked 64-bit value:

```
 63        44 43      32 31                  0
+------------+----------+---------------------+
|  segment   |   gen    |       offset        |
+------------+----------+---------------------+
```

| Segment | What |
|---|---|
| 0 | null |
| 1 | the running data stack: the process's, or the running coroutine's (§8) |
| 2 ... 4095 | module global segments (module k is segment 2 + k) |
| 4096 ... | raw heap blocks |

* Pointers come from `SP`/`FP`, `lea`, `alloc`/`realloc` and pointer arithmetic.
  No instruction converts an integer to a pointer. Pointers stored in raw memory
  are plain bytes, though, so a program can fabricate one by writing integer bits
  there and loading them as `p`. That is harmless: every dereference is still
  segment-, generation- and bounds-checked, and the segment table is per process,
  so a pointer can never reach another process's memory or the host's.
* `add.p`/`sub.p` adjust the offset by a byte count, trapping with `E_BOUNDS` if
  the result leaves 0 .. 2^32-1. `lea P1, P0[3]` advances by words.
* Pointers compare (`beq.p`, `blt.p`, ...) as 64-bit values. Within one block that
  is the order of their offsets.
* `free`/`realloc` bump the block's generation, so stale pointers trap with `E_UAF`.
  Freeing a pointer twice traps with `E_DOUBLE_FREE`, and freeing a non-start
  pointer traps with `E_BAD_FREE`.
* A process's raw blocks are released when it ends. `--stats` reports any bytes
  still allocated as "raw leaked".
* Each data stack has its own generation, so a pointer into one stack is valid
  only while that stack is running: dereferencing a pointer into a suspended
  coroutine's stack, or into the resumer's stack from inside a coroutine, traps
  with `E_BAD_PTR` (§8).

## 5. Memory

* All memory is byte-addressable and **little-endian** on every host.
* The stack and the global segments are **tagged**: every 8-byte word records the
  type it was last written with (`i64`, `f64`, `r`, `p`, ...), or "raw" after
  partial, unaligned, `memcpy` or `memset` writes. Raw heap blocks have no tags.
* Untyped `mov`, `swap`, `push` and `pop` copy a word together with its tag, so
  values keep their types when spilled and reloaded.
* **References** (`r`) may only be stored in word-aligned, tagged words (stack and
  globals), in `R` registers, and inside heap objects. A word can be read as `r` only
  if its tag is `r` or it was never written (it then reads as null). A reference word
  cannot be read as anything else, and `memcpy` refuses to copy one. This keeps the
  GC precise (§6) and makes references unforgeable. To refer to a GC object from raw
  memory, use a handle (`hnew`).

## 6. The garbage-collected heap

Objects (strings, byte buffers, arrays, structs, lists, maps) live on the heap of
the process that created them. Processes never share heap objects, with two
exceptions, both immutable strings: constant-pool strings, which are immortal,
and strings of 4 KiB or more that have been sent, which are sent by reference
and counted in each holder's heap (`gc.shared_bytes`).

* **Collector.** Precise, non-moving, generational mark-region. A minor
  collection, of the objects allocated since the last one, starts when the
  process has allocated its young generation's size (from 64 KiB, *option*
  `--gc-min`, growing to 16 MiB while much of it survives); one of the whole
  heap when what has survived has doubled, or as a heap quota approaches.
  `gc.collect` requests one of the whole heap. Weak references, weak maps and
  finalizers: [STDLIB.md](STDLIB.md#weak-references-and-finalizers).
* **Allocation.** Objects of up to 2 KiB are bump-allocated from the
  process's own chunks, into the lines no surviving object is on; larger
  ones use `malloc`. A list keeps its values and their type tags in one block: inside
  the list's own allocation if it is made with a capacity of up to 24
  (`lnew R0, 4`), otherwise a buffer, which also comes from the process's
  chunks while it is small, as a map's table and a byte buffer's bytes do.
  `MLWSVM_NO_SLABS=1`
  allocates every object and buffer with `malloc` (as do AddressSanitizer
  builds).
* **Safepoints.** Collections happen only *between* instructions. During one
  instruction, including a native call, nothing moves or is freed.
* **Roots.** These are every `R` register of every live frame, every
  reference-tagged word of the data stack and of every module's global segment,
  every live handle, the messages in the mailbox, the exception being thrown,
  and the values a native call in progress is using. A coroutine's registers, frames and stack are reachable
  through the coroutine object (§8); the running one and its resumers are roots. Nothing else keeps an object alive, so a reference held
  only in raw memory (which can't store references anyway) or in an integer
  doesn't count.
* **Precision.** The VM always knows which words are references: from the register
  bank, from the memory word tags, from array element and struct field types, and
  from list and map tags. Integers that happen to look like addresses never keep
  objects alive, and references can't be forged.
* **Cycles** are collected like any other garbage.
* **Handles.** `hnew` returns an `i64` handle that is a root until `hfree`. Use one
  to refer to an object from raw memory or from host code.
* **Statistics.** `mlwsvm run --stats` reports peak heap, objects allocated and
  collected, and GC count (and how many were of the whole heap) and time. `gc.heap_bytes` and `gc.collections` read them
  from inside a program.
* **Stress testing.** `--gc-stress` (or `MLWSVM_GC_STRESS=1`) collects at the
  first safepoint after every allocation: after the next generic instruction,
  or at the next slice's start, so a run of quickened instructions delays it by
  at most a slice ([DESIGN.md §8.5](DESIGN.md#85-safepoints)). `--gc-verify` (or
  `MLWSVM_GC_VERIFY=1`) checks each minor collection against a walk of the whole
  heap, and makes the young generation 16 KiB unless `--gc-min` is given, so
  that minor collections are frequent. `make check-gc` runs the
  whole test suite both ways, and `mlwsvm fuzz` random programs, with the JIT and without.

## 7. Exceptions and traps

**Raising.** `throw R0` raises any non-null reference. A runtime fault (division
by zero, bounds, null, type, call depth, a failed assertion, ...) raises a new
built-in `Error` struct with `code`, `message` and `trace` string fields.

**Finding a handler.** Each function has a table of handler regions
`[start, end) -> handler`, built from `.try` directives:

1. The VM looks at the frame that raised. The *faulting instruction* is the
   instruction executing in that frame. In the frames below it, it is the `call`
   that is still in progress.
2. Among the regions containing that instruction, the **smallest** one wins, so
   nested regions behave as expected whatever order they are declared in.
3. If no region matches, the frame is popped, which restores `SP` and `FP` exactly
   as a `ret` would, and the search continues in the caller. Below a coroutine's
   first frame, the coroutine dies and the search continues at the `coresume`
   that ran it (§8).
4. When a handler is found, execution continues at its first instruction, in
   that frame, with that frame's registers as they were. `SP` is as it was when
   the faulting instruction started (for an outer frame, as it was at the call).
   `catch dst` then fetches the exception.

**Uncaught exceptions** end the process. An `Error` reports its own code,
message and backtrace (its `trace`, captured where it was made), even if a
handler caught it and threw it again. Any other value reports `E_UNCAUGHT`, with
the backtrace from where it was last thrown:

```
runtime error[E_ASSERT]: ASSERT_EQ(x, 3) failed
  at fail.helper (fail.masm:3)
  at fail.main (fail.masm:7)
```

[ERRORS.md](ERRORS.md) lists every code. Because handlers are tables beside the
code, a `.try` region costs nothing at run time until an exception is actually
thrown.

## 8. Coroutines

A **coroutine** is a second line of execution inside a process. It has its own
call frames, register stacks and data stack, and shares everything else with the
rest of the process: the heap, globals, raw memory, mailbox and quotas. Only one
runs at a time, and control passes only where the program says, so no locking is
ever needed. Coroutines are *stackful*: `coyield` works at any call depth inside
one, not only in its first function. Languages use them for generators,
iterators, Lua's `coroutine` library, and asynchronous code written in a
sequential style. For concurrency, use processes (§1).

```
.func range(i64 from, i64 to) -> i64
1:  bge from, to, 2f
    coyield (from)                 ; suspend, handing `from` to the resumer
    inc from
    jmp 1b
2:  ret -1                         ; the end: the last coresume gets -1
.endf

    closure range -> (R0)
    conew R1, R0                   ; suspended, not started
    coresume R1 (3, 6) -> (I0)     ; range(3, 6) runs to its coyield: I0 = 3
    coresume R1 -> (I0)            ; I0 = 4
```

**States.** `costatus` reports one of:

| Value | State | Meaning |
|---|---|---|
| 0 | suspended | Made by `conew` and not yet resumed, or stopped at a `coyield` |
| 1 | running | Running now (`cocur` returns it) |
| 2 | normal | It resumed another coroutine and is waiting for it to yield or end |
| 3 | dead | Its function returned, an exception left it, or `coclose` ended it |

Only a suspended coroutine can be resumed (otherwise `E_CORO`).

**Passing values.** `coresume` and `coyield` both use the call-block syntax, and
values cross in both directions:

* The **first** `coresume` calls the closure: its arguments are checked against
  the function's parameters and bound to registers as a `calli`'s are (§2.4).
* Every later `coresume`'s arguments become the results of the `coyield` the
  coroutine is suspended at: `coyield (out...) -> (in...)`.
* `coyield`'s values become the results of the `coresume` that is waiting.
* When the function returns, its values (declared types, as a `ret`'s) become the
  results of the last `coresume`, and the coroutine is dead.

Values keep their natural types, as an untyped `ret`'s do. A destination of the
wrong bank traps with `E_TYPE`, and a receiver that expects more values than were
sent traps with `E_RET_COUNT`; extra values are dropped. A language whose
coroutines pass any number of values (such as Lua) can pass a single list.

**Exceptions.** A coroutine's `.try` handlers work as anywhere else, including
across `coyield`: a handler around a `coyield` is still in force when the
coroutine is resumed. An exception that leaves the coroutine's first frame kills
the coroutine (it becomes dead) and is thrown again by the `coresume` that ran
it, where the search for a handler continues (§7). Its `trace` shows the
coroutine's frames, then `(in a coroutine resumed by)`, then the resumer's. To
turn errors into values, as Lua's `coroutine.resume` does, put the `coresume`
inside a `.try`.

**Memory.** A coroutine's data stack is 1,024 words (8 KiB) unless `conew`'s
third operand gives another size (a stack starts zeroed, so making a coroutine
costs more the larger it is). Its frames and register windows grow as needed,
like a process's. The stack is charged to the heap quota, and a coroutine and
everything it holds (its registers and stack included) is collected once nothing
refers to it, even while it is suspended. A dead coroutine's stacks are freed at
once, and `coclose` frees a suspended one's without resuming it (its handlers do
not run). Pointers into a data stack are valid only while that stack runs (§4).

**Limits.**

* Coroutines belong to their process: sending one in a message traps with
  `E_TYPE`, as a foreign handle does.
* Code that C called back (a native's callback, such as `list.sort`'s comparator)
  can use coroutines that are not running, but cannot `coresume` or `coyield`
  (`E_CALLBACK`): C is waiting for the callback to return.
* `halt`, `recv`, `sleep` and waiting natives work inside a coroutine and affect
  the whole process.
* Tools see the running context: a backtrace includes the resumers, while the
  debugger's `bt`, the profiler's stacks and the monitor show the running
  coroutine's frames.

## 9. Loading modules at run time

A running program can load a module it did not import, and call it:

```asm
    ncall "module.load" ("plugins.csv")            ; and what it imports
    ncall "module.function" ("plugins.csv", "parse") -> (R1)
    calli R1 (R0) -> (R2)                          ; parse(R0)
```

* `module.load` loads the module as if the calling function's module had
  imported it: found in the program's directory if the caller is one of the
  program's own modules, else on the library path (a plain module file or a
  library archive), its imports loaded too, every library chosen against the version
  constraints already stated ([ASSEMBLY.md §8.1](ASSEMBLY.md#81-libraries)),
  privacy checked, and everything verified before it can run. Loading a
  loaded module does nothing. Errors are the loader's (`E_LOAD_NOT_FOUND`,
  `E_LINK_VERSION`, `E_LINK_PRIVATE`, `E_VERIFY`, ...), raised as catchable
  exceptions; a load that fails leaves none of its unlinked modules behind,
  nor the library constraints and versions only they needed, so it can be
  tried again, and other modules loaded as if it had not been tried. It counts as an OS call (quota kind 5), since it reads
  files and may load native extensions.
* `module.function` returns a closure for a function the module exports
  (`E_LINK_UNDEF` if it exports none of that name); `calli` checks its
  signature at each call. `module.loaded` and `module.exports` ask what is
  loaded and exported. A module is named by its string, which all four
  natives look up as an import from the calling module would: from one of
  the program's own modules, `"util"` means the program's `util` if its
  directory has one.
* **A loaded module stays loaded** until the VM ends. `module.load` of a
  loaded module does nothing; a new version comes only by a reload (below),
  and an old version is freed only when nothing can run it, so a closure never
  outlives its code.
* **Globals.** Every process has its own copy of each module's global
  segment, as always: a process started before the module was loaded gets
  its copy the first time it uses one of the module's globals.
* Processes on any worker thread may load modules at the same time; loads
  are serialized, and spawning waits only while a module is being added.

### Reloading a module

`module.reload` loads a new version of a loaded module from its file, and
`module.reload_text` from assembly text, which suits a language's own
compiler or a deployment that sends code over a socket:

```asm
    ncall "module.reload" ("plugins.csv")
```

* **Calls from other modules, and `spawn` and `closure` of the module's functions
  in them, go to the new version** from then on, as does `module.function`.
  Compiled code goes back to the interpreter and is compiled again when hot.
* **What is running stays on the old version:** frames already in it, closures
  made from it (`module.function`'s too), and the old version's calls to its own
  functions.
* **A handle follows the reloads.** `module.handle(module, function)` returns a
  closure that always calls the function's current version: one to keep, in a
  global say, for calls that must reach the newest code without looking it up
  each time (a language's fully qualified calls, as Erlang's `M:f()`). It is a
  closure of a small function, in a module of its own named `(handle) M.f #N`,
  whose code is one tail call to the function; as for any module calling it, a
  reload moves that call to the new version. Unlike a module's call, a handle
  lets a reload remove the function or change its signature, as Erlang lets a
  new version drop a function others call by name: the handle then raises
  `E_LINK_UNDEF` when called, and calls the function again once a later
  version has it with the signature the handle was made for. The cost is that
  tail call. So a process
  in a loop moves to the new code when the loop calls through a closure from
  `module.function`, or returns to a caller in another module. This is
  Erlang's rule, in which a local call stays and a qualified call moves.
* **A global keeps its value if it keeps its name and size.** Globals are each
  process's own, so in each process that has the old version's, the new
  version's start from them, as they are when that process first meets the new
  version (by calling it, or after a reload of its own). A reference in a global
  goes with it. A global that is new, or changes its size, starts as the file
  says, and so do all of a process's that starts after the reload; to start one
  afresh, rename it. A new version that says `.reload fresh` keeps none: all
  its globals start as its file says, as for a module loaded the first time. A
  compiler that keeps in globals what it makes once (a closure for a constant,
  say) wants that, since a closure carried there is the old version's code,
  which the process would then still run and hold, even after a reload of the
  same text. It is each version's own choice: a reload from a fresh version to
  one that does not say it carries as usual. The old version's globals stay with the old code: a write
  there, by code still running in it, after the process has met the new version
  is not seen by the new one, and a pointer into them still points there.
* **A struct type with the same name, fields and types in both versions is one
  type,** so objects pass between old and new code. A struct type that changes
  is a new type, and an old object used with the new code is `E_TYPE`, as for
  any other struct. `module.upgrade(obj)` makes such an object one of the new
  type: each field that keeps its name and type keeps its value, and the rest
  start empty (0, 0.0 or null). It is a new object, of the struct type the
  module's current version has under that name. Anything else, an object whose
  type has not changed included, comes back as it is. It goes one level deep:
  the objects in its fields are as they were.
* **A process can hear of reloads.** `module.watch(name, true)` gives it a
  built-in `Reloaded` struct, `{module}`, for each new version of a module of
  that name a reload brings in (`false`: no more). It comes before any message
  the new version's code can send, so what came before it in the mailbox was
  sent before the reload. To follow a module it cannot name (a program's own,
  from a library), code takes a closure of one of its functions:
  `module.of(closure)` gives the module's name and a number for the closure's
  version, which no other version has; `module.function(closure, name)` finds
  a function of that same version, and `module.current(closure, name)` one of
  the version current now. This is what a process needs to move its own state
  to new code, as Erlang's `code_change` does, and what `std.server` does for
  it ([STDLIB.md](STDLIB.md#servers-stdserver)): it runs one version's
  callbacks until the `Reloaded`, then calls the new version's `code_change`
  with its state.
* **It fails with nothing changed** if a module using the old version would not
  link to the new one: an export it uses has gone (`E_LINK_UNDEF`), or its
  signature or struct has changed, or it uses the old version's exported data
  (`E_LINK_RELOAD`). The loader's own errors are raised as for `module.load`.
  A second reload while one is at work is `E_BUSY`.
* A reload stops the other worker threads for an instant, at the end of their
  time slices. It counts as an OS call, as `module.load` does.

### Freeing old versions

An old version stays in memory until `module.purge` finds that nothing can run
it, and frees it:

```asm
    ncall "module.purge" ("plugins.csv") -> (I0, I1)   ; freed, kept
```

* **A version is in use** while any process has one of its functions on its
  stack, or can reach a closure of its functions or a coroutine suspended in
  them: in its registers, stack, globals or heap, in a message delivered to it
  and not yet taken, or as a finalizer still to be called. Its own globals do
  not count, since only its code reads them.
* **It returns how many old versions it freed, and how many it kept.** A kept
  version is freed by a later purge, once whatever held it lets go. Purging is
  never needed for correctness: an old version only costs memory.
* **`module.purge_kill(name)`** frees them even so, as Erlang's `code:purge`
  does: every process that still holds an old version (as `module.purge`
  judges it) fails first with `E_KILLED`, and is waited for; then it purges, and
  returns how many versions it freed and kept, and how many processes it
  killed. The caller is never killed: a version it holds itself is kept, and
  nobody dies for it. Nor is anyone killed while a purge would keep everything
  (a blocking native call, a debugger, profiler or trace); a program's main
  that has ended keeps what its results hold.
* **Kept without looking:** every old version while a process is in a blocking
  native call (the call may use its process's heap) or while the debugger,
  profiler or trace is on, and, always, a version that declares foreign
  functions, callbacks or an extension (`.extern`, `.callback`, `.extension`),
  whose foreign bindings outlive it.
* **What stays of a freed version:** its struct types, since objects of them
  live on and newer versions share them; a few bytes for each of its functions;
  and the machine code the JIT made for it, which is never freed. Its
  instructions and its data go: a pointer into its data, kept from before,
  traps (`E_BAD_PTR`).
* Like a reload, a purge stops the other worker threads while it looks, for as
  long as it takes to walk every process's heap, and a purge while a reload or
  another purge is at work is `E_BUSY`. It costs nothing unless called. It is not
  allowed in a restricted process (`E_PERMISSION`).


