# MLWSVM Built-in Natives

> Generated from `src/native/natives.c` by `mlwsvm doc natives`. Do not edit by hand.

Natives are host functions called with `ncall "name" (args...) -> (results...)`.
Arguments are read with the parameter types listed below, and the verifier checks
argument counts and register banks at load time. Most programs call them through the
wrappers in `lib/std/*.masm` instead of directly.

| Name | Parameters | Results | Description |
|---|---|---|---|
| `io.print_i` | i64 | - | Print a signed integer. |
| `io.print_u` | u64 | - | Print an unsigned integer. |
| `io.print_hex` | u64 | - | Print an integer in hexadecimal with a 0x prefix. |
| `io.print_f` | f64 | - | Print a float in the fewest digits that read back as the same float: plain from 1e-4 up to 1e16, with an exponent outside it. |
| `io.print_s` | r | - | Print a string or byte buffer (null prints `null`). |
| `io.print_c` | c | - | Print a character (UTF-8 encoded). |
| `io.print_b` | b | - | Print `true` or `false`. |
| `io.print_p` | p | - | Print a pointer for debugging. |
| `io.nl` | - | - | Print a newline. |
| `io.flush` | - | - | Write out the program's buffered standard output now, with the calling process's unfinished line (output otherwise goes out a whole line at a time). Output is also flushed when the VM is idle, at exit, and before anything is written to standard error. |
| `time.now_ns` | - | i64 | Monotonic clock in nanoseconds (the same as time.monotonic). |
| `str.len` | r | i64 | Length of a string or byte buffer in bytes (same as the len instruction). |
| `str.byte` | r, i64 | u8 | Byte at an index of a string (bounds checked). |
| `test.fail` | r | - | Trap with E_ASSERT and the given message. |
| `foreign.release` | r | - | Release a foreign handle now: run its finalizer (an extension's, or the tag's .ffi_free function) once; later uses see a released handle. |
| `ffi.sizeof` | r | i64 | The size in bytes of a .cstruct (by name), as C lays it out on this host: for malloc and memcpy. |
| `ffi.little_endian` | - | b | True if C stores numbers little-endian on this host (VM memory is little-endian on every host): how to lay out a byte buffer that C reads as numbers. |
| `ffi.async_callback` | r, i64 | r | A C function pointer for an async .callback type (by name) whose calls, from any thread, become Callback{name, args} messages to a process. Keep the handle while C may call it. |
| `gc.collect` | - | - | Request a collection of the whole heap; it runs before the next instruction. |
| `gc.heap_bytes` | - | i64 | Bytes currently allocated on this process's heap (live and not yet collected). |
| `gc.collections` | - | i64 | Number of garbage collections so far in this process. |
| `gc.shared_bytes` | - | i64 | Bytes of the large strings this process shares with others: they are sent by reference, and counted in each holder's heap. |
| `gc.finalize` | r, r | - | Call a closure with an object, once, after a collection finds nothing else holds it; the closure must not hold the object itself. It runs in this process between two instructions (or when it calls gc.run_finalizers, if it holds them), cannot wait, and what it throws is dropped. Strings, BigInts and decimals are values and cannot be finalized. |
| `gc.hold_finalizers` | i64 | - | 1: this process's finalizers wait, once their objects are found dead, until it calls gc.run_finalizers, so they never interrupt it. 0: they run between instructions again, and those waiting run now. |
| `gc.run_finalizers` | - | i64 | Call the finalizers waiting to run, and those their own collections find, now; returns how many ran (0 inside a finalizer). |
| `dec.round` | r, i64, r | r | A decimal rounded to n fractional digits (negative: to tens, hundreds, ...), with exactly that many: dec.round(2.345d, 2, null) is 2.34, of 2.5d it is 2.50. The mode: null or "half_even" (a tie goes to the even digit, as division rounds), "half_up" (away from zero), "half_down", "down" (toward zero), "up", "floor" or "ceiling". |
| `dec.scale` | r | i64 | A decimal's fractional digits as written or computed: 2 for 1.50d, 0 for 15d, -1 for 1.5e2d (150). |
| `weak.ref` | r | r | A weak reference to an object: it does not keep the object alive. Strings, BigInts and decimals are values, and it holds them like any other value. |
| `weak.get` | r | r | What a weak reference refers to, or null once a collection has found nothing else holds it. |
| `weak.map` | r, i64 | - | Make a map weak: 1 weak keys (a value is held only while its key lives, even if the value refers to the key), 2 weak values, 3 both, 0 neither. An entry goes when a collection finds a weak key or value dead. Strings, BigInts, decimals and non-references are held as in any map. |
| `proc.count` | - | i64 | Number of processes currently alive in the VM (including this one). |
| `math.sin` | f64 | f64 | Sine (radians). |
| `math.cos` | f64 | f64 | Cosine (radians). |
| `math.tan` | f64 | f64 | Tangent (radians). |
| `math.asin` | f64 | f64 | Arc sine. |
| `math.acos` | f64 | f64 | Arc cosine. |
| `math.atan` | f64 | f64 | Arc tangent. |
| `math.atan2` | f64, f64 | f64 | atan2(y, x). |
| `math.exp` | f64 | f64 | e raised to x. |
| `math.log` | f64 | f64 | Natural logarithm. |
| `math.log2` | f64 | f64 | Base-2 logarithm. |
| `math.log10` | f64 | f64 | Base-10 logarithm. |
| `math.pow` | f64, f64 | f64 | x raised to y. |
| `math.hypot` | f64, f64 | f64 | sqrt(x*x + y*y) without undue overflow. |
| `proc.register` | r, i64 | - | Give a process a name (E_EXISTS if a live process has it); the name goes when the process ends. |
| `proc.unregister` | r | - | Remove a name. |
| `proc.whereis` | r | i64 | The pid with a name, or 0. |
| `proc.call` | i64, r, i64 | r | Send Call{from, id, body} and wait for proc.reply's answer, up to a timeout in ms (negative: none; E_TIMEOUT). The answer does not go through the mailbox. |
| `proc.reply` | r, r | - | Answer a Call. |
| `proc.deadline_ms` | - | i64 | The milliseconds left before this process's wall-clock deadline (quota 6): 0 if it has passed, -1 if it has none. For the timeouts of what it waits for. |
| `proc.alive` | i64, i64 | b | Whether a process runs, as alive says, on this VM or another node, which is asked, up to a timeout in ms (negative: none; E_TIMEOUT). False for a node that is not connected. |
| `cap.restrict` | r | - | From now on this process, and those it spawns, may reach only what a map grants: from read, write, connect, listen, run or env to a list of what each allows. What is not granted is denied, foreign code too, and a process can only narrow what it has. |
| `cap.allowed` | r, r | b | Whether this process may reach something: a kind, and a path, host:port, command or variable. |
| `cap.limited` | - | b | Whether this process has been restricted. |
| `node.set_self` | i64 | - | Give this VM its node number, 1 to 65535: once, and unique in its cluster. |
| `node.self` | - | i64 | This VM's node number, or 0. |
| `node.global` | i64 | i64 | A pid as other nodes can use it, naming this node. |
| `node.of` | i64 | i64 | The node a pid names, or 0 for a plain local one. |
| `node.may_attach` | i64, i64 | b | Whether a connection to a node, which the node of the second number dialed, stays (both dialed at once: the lower's). For std.node. |
| `node.disconnect` | i64 | - | Close the connection to a node, as if it had gone. |
| `node.detach` | i64, i64 | - | The connection a writer carried to a node has gone. For std.node. |
| `node.attach` | i64, i64, i64 | b | Messages for a node go to this writer, of a connection the node of the third number dialed; false if another connection to it stays instead. For std.node. |
| `node.set_name` | r | - | Give this VM its name among nodes (as Erlang's name@host): once, not empty, at most 255 bytes. Sent to each node it connects to. |
| `node.name` | i64 | r | A node's name, as it gave it when it last connected; this VM's for 0 or its own number; "" if none is known. |
| `node.number` | r | i64 | The number of the node with this name: this VM's, a connected node's, or else the last node that had it; 0 if none. |
| `node.named` | i64, r | b | Record the name a node gave; false if this VM or another connected node has it. For std.node. |
| `node.watch` | b | - | Whether this process gets a NodeEvent {node, name, up} for each connection to another node that comes (up) or goes, from now on. |
| `node.number_for` | r | i64 | A node number, 1 to 65535, made from a node's name (as std.node's start_named does when given 0). |
| `node.nodes` | - | r | The numbers of the nodes connected now, as a list, in order. |
| `node.route` | i64 | i64 | The process messages for a node go to, or 0. For std.node. |
| `node.function` | r, r | r | A closure for a module's exported function, as a peer names it. For std.node. |
| `node.frame` | r | r | A value as bytes for a connection, with its length. For std.node. |
| `node.decode` | r | r | A value from a frame's bytes. Untrusted bytes raise E_PARSE, never worse. For std.node. |
| `node.name_pid` | i64, r | i64 | A pid for whichever process has a name registered on a node (0: this VM) when a message arrives there: for send and proc.call, and to keep. |
| `node.set_dialer` | i64 | - | std.node's dialer, asked [n, try] to connect to node n when a message needs it. For std.node. |
| `node.dialer` | - | i64 | std.node's dialer, or 0. For std.node. |
| `node.auto_connect` | b | - | Whether a send or proc.call to a node not connected, but reached before, waits while it is connected again (true at first). |
| `node.set_addr` | i64, r, i64, r | - | Where a node was reached (host, port) and how (TLS's authorities, or null: plain), to reach it again. For std.node. |
| `node.dial_info` | i64 | r | How to reach a node: [name, host or null, port, ca or null], or null. For std.node. |
| `node.dialed` | i64, b, i64 | - | The dialer's try of that number to connect to a node is over (ok or not); nothing if it was over already. For std.node. |
| `node.set_ticktime` | i64 | - | How long, in ms, a connection may hear nothing before it is taken as down; idle ones tick every quarter of it (0: no ticks). 60000 at first. |
| `node.ticktime` | - | i64 | node.set_ticktime's value. |
| `node.written` | i64 | - | The bytes of frames this connection's writer has written, for senders waiting for room. For std.node. |
| `node.take` | r, i64 | r | A frame from a node (the second argument): a message, [0, pid, value], delivered to its process here (null returned), else the frame's value, as node.decode gives it. For std.node. |
| `node.control` | r | - | Act on a control frame from a node: link, unlink, exit, monitor, down, reply, noproc or kill. For std.node. |
| `node.proof` | r, r, r | r | HMAC-SHA-256 of a role and a nonce, keyed by a cookie. For std.node. |
| `node.proof_ok` | r, r, r, r | b | Whether a proof is right, in constant time. For std.node. |
| `env.get` | r, r | r | A value of this process's environment that is a reference, as a copy of its own; the second argument if there is none (E_TYPE for a number: env.get_i, env.get_f). |
| `env.get_i` | r, i64 | i64 | An integer value of the environment, or the second argument if there is none. |
| `env.get_f` | r, f64 | f64 | A float value of the environment, or the second argument if there is none. |
| `env.get_any` | r | r | Any value of the environment, as the only element of a list, keeping its type (tagof tells it); an empty list if there is none. |
| `env.set` | r, r | - | Set a value of the environment: any value a message can be, copied in; every process of the environment sees it at once. Not in a restricted process (E_PERMISSION). |
| `env.set_i` | r, i64 | - | Set an integer value of the environment. |
| `env.set_f` | r, f64 | - | Set a float value of the environment. |
| `env.has` | r | b | Whether the environment has a value of that name. |
| `env.delete` | r | - | Remove a value of the environment. |
| `env.keys` | - | r | The names of the environment's values, as a list. |
| `env.join` | r | - | Belong to the environment of that name from now on (made if there is none; it lasts as long as the VM), as do the processes spawned from now on; "": the program's own again. |
| `env.name` | - | r | The name of this process's environment ("": its program's own). |
| `env.watch` | b | - | Whether this process gets a built-in EnvChange {key} for each value set or deleted in its environment. |
| `env.load` | r | - | Load a file of `name = JSON` lines (${VAR}: the operating system's environment variable) into the environment. |

## Files, the operating system and the network (`fs.*`, `os.*`, `net.*`)

> Generated from `src/native/osio.c`. See [STDLIB.md](STDLIB.md) for how they wait,
> their errors, and the OS-call quota (kind 5).

| Name | Parameters | Results | Description |
|---|---|---|---|
| `fs.open` | r, r | r | Open a file: mode "r", "w" (create or truncate), "a" (append), "r+", "w+", "a+"; add "x" to fail if it exists. |
| `fs.close` | r | - | Close a file now (it is also closed when collected). |
| `fs.read` | r, i64 | r | Read up to n bytes (n <= 0: up to 16 MiB), as a byte buffer; empty at the end of input. |
| `fs.read_line` | r | r | Read a line, without its \n (or \r\n), as a string; null at the end of input. |
| `fs.read_all` | r | r | Read everything up to the end of input, as a byte buffer. |
| `fs.write` | r, r | - | Write all of a string or byte buffer. |
| `fs.seek` | r, i64, i64 | i64 | Move in a file: whence 0 from the start, 1 from here, 2 from the end; returns the new offset. |
| `fs.set_timeout` | r, i64 | - | Give later reads and writes on a pipe or socket a timeout in ms (E_TIMEOUT); negative: none. |
| `fs.set_line_max` | r, i64 | - | Make fs.read_line on this handle refuse a line of more than n bytes (E_RANGE), so that a peer cannot make it read without end; 0: no limit (the default). |
| `fs.stdin` | - | r | The program's standard input. |
| `fs.stdout` | - | r | The program's standard output (the same output as io.print). |
| `fs.stderr` | - | r | The program's standard error. |
| `fs.give` | r | i64 | Hand a file or socket to another process: the handle closes, and the returned ticket (send it) is turned back into a handle by fs.take, once. |
| `fs.take` | i64 | r | Take a handle given with fs.give. |
| `fs.read_file` | r | r | A whole file, as a byte buffer. |
| `fs.write_file` | r, r | - | Create or replace a file with a string or byte buffer. |
| `fs.stat` | r | r | A FileInfo for a path: size, mtime (ns), mode, kind (1 file, 2 directory, 3 link, 4 other). |
| `fs.exists` | r | b | Whether a path exists. |
| `fs.list` | r | r | The names in a directory, sorted, as a list of strings. |
| `fs.mkdir` | r | - | Create a directory. |
| `fs.remove` | r | - | Delete a file. |
| `fs.rmdir` | r | - | Delete an empty directory. |
| `fs.rename` | r, r | - | Rename or move a file or directory. |
| `fs.cwd` | - | r | The current directory. |
| `fs.copy` | r, r | - | Copy a file's contents to a new file, or over one (not its permissions or times). |
| `fs.temp_dir` | - | r | The directory for temporary files: $TMPDIR or /tmp, or Windows' temp directory. |
| `fs.make_temp_dir` | r | r | Make a new directory in the temporary one, named the prefix and random characters, that only its owner can use; returns its path. |
| `path.join` | r, r | r | Two paths joined with a separator, as written; the second if it is absolute (path.normalize tidies). |
| `path.normalize` | r | r | A path without doubled separators, "." names, or ".." after a name it undoes (as Go's filepath.Clean): a/./b/../c is a/c, "" is ".". |
| `path.dirname` | r | r | All but the last name, normalized: a/b/c.txt gives a/b, c.txt gives ".", /a gives /. |
| `path.basename` | r | r | The last name, trailing separators ignored: a/b/ gives b; "" gives "." and a root the separator. |
| `path.ext` | r | r | The last name's extension, with its dot: ".gz" for a.tar.gz, "" for README or .bashrc. |
| `path.stem` | r | r | The last name without its extension: a.tar for a.tar.gz, .bashrc for .bashrc. |
| `path.is_absolute` | r | b | Whether a path starts at a root (/x; on Windows also C:\x, \\server\share and \x). |
| `path.absolute` | r | r | A path from the root: a relative one joined to the current directory, then normalized (links are not followed). |
| `path.sep` | - | r | The separator this system writes: / or (on Windows) \. |
| `os.args` | - | r | The program's arguments (after the program file on the command line), as a list of strings. |
| `os.env` | r | r | An environment variable, or null. |
| `os.environ` | - | r | The whole environment, as a map of strings. |
| `os.exit` | i64 | - | End the whole program now, from any process, with this exit code. |
| `os.trap` | r, i64 | - | Trap a signal, "SIGINT", "SIGTERM" or "SIGHUP": when it comes, process pid gets a Signal{name} message instead of the program ending, once (then trap it again). pid 0 lets it end the program again, and so does the end of pid. E_PERMISSION in a restricted process. |
| `os.platform` | - | r | "macos", "linux", "freebsd", ... or "windows". |
| `os.spawn` | r, i64 | r, r, r, r | Start a command (a list: the program, found on PATH, then its arguments). Pipes: 1 stdin, 2 stdout, 4 stderr, 8 stderr into stdout. Returns the process and its piped streams (null if not piped). |
| `os.wait` | r | i64 | Wait for a command to finish; its exit code (128 + N if killed by signal N). |
| `os.kill` | r, b | - | Stop a command: ask it to terminate, or kill it (true). |
| `os.run` | r | i64, r | Run a command to completion: its exit code and its standard output, as a byte buffer. |
| `net.listen` | r, i64 | r | Listen for TCP connections on a host ("" = all addresses, "127.0.0.1", "::", a name) and port (0: any free one). |
| `net.accept` | r | r | Wait for the next connection; read and write it with fs.read, fs.read_line and fs.write. |
| `net.connect` | r, i64, i64 | r | Connect to a host and port, with a timeout in ms (negative: the OS default). |
| `net.port` | r | i64 | A socket's local port (the one chosen for net.listen port 0). |
| `net.peer` | r | r, i64 | The address and port of a connection's other end. |
| `net.close_write` | r | - | Finish sending on a connection (the other end reads end of input) but keep reading. |
| `net.split` | r | r | A second handle on a connection, with its TLS if it has any, so that one process can read it while another writes. |
| `net.read_frame` | r | r | The bytes of the next frame, a 32-bit little-endian length and that many bytes (up to 64 MiB), or null at the end of input. |
| `net.resolve` | r | r | A host name's addresses, as a list of strings. |
| `tls.available` | - | b | True if a TLS library (OpenSSL or LibreSSL) can be loaded. |
| `tls.connect` | r, r, r | - | Start TLS on a connection as a client: the server's certificate must match the host name and come from an authority in the file named ("": the system's). Then read and write the connection as usual. |
| `tls.accept` | r, r, r | - | Start TLS on a connection as a server, with PEM files of a certificate chain and its key. |
| `tls.version` | r | r | The TLS version a connection uses, such as TLSv1.3. |
| `net.udp` | r, i64 | r | A UDP socket bound to a host ("" = any) and port (0 = any). |
| `net.send_to` | r, r, i64, r | - | Send a datagram (a string or byte buffer) to a host and port. |
| `net.recv_from` | r | r, r, i64 | Wait for a datagram: its bytes, and the sender's address and port. |

## Text and JSON (`text.*`, `json.*`)

> Generated from `src/native/text.c`. See [STDLIB.md](STDLIB.md#text-and-json).

| Name | Parameters | Results | Description |
|---|---|---|---|
| `text.format` | r, r | r | Format with {} placeholders: text.format("{} is {:>5.1f}", [name, x]). Spec: [[fill]align][+][0][width][.precision][type]; types d x X o b f e g s q (quoted). |
| `text.split` | r, r | r | Split on a separator, as a list of strings; an empty separator splits on runs of whitespace (White_Space). |
| `text.join` | r, r | r | Join a list's elements (any values) with a separator. |
| `text.trim` | r | r | Remove whitespace (White_Space) from both ends. |
| `text.trim_start` | r | r | Remove whitespace from the start. |
| `text.trim_end` | r | r | Remove whitespace from the end. |
| `text.find` | r, r, i64 | i64 | The byte offset of the first occurrence at or after an offset, or -1. |
| `text.replace` | r, r, r | r | Replace every occurrence. |
| `regex.compile` | r, r | r | A compiled regular expression, from a pattern and flags ("", or any of i, m, s). It runs in time linear in the text, whatever the pattern. E_REGEX if the pattern is bad. |
| `regex.test` | r, r | b | Whether a regex matches anywhere in a text. |
| `regex.find` | r, r, i64 | r | The first match at or after a byte offset: a list of byte offsets, the start and end of the match and then of each group (-1: it took no part), or null. |
| `regex.groups` | r, r, i64 | r | The first match at or after a byte offset: a list of the text of the match and of each group (null: it took no part), or null. |
| `regex.find_all` | r, r | r | The text of every match, as a list of strings. |
| `regex.split` | r, r | r | A text split at every match, as a list of strings. |
| `regex.replace` | r, r, r, i64 | r, i64 | A text with up to n matches replaced (negative: all), and how many were: $1, ${1} and ${name} in the replacement are groups, and $$ is a dollar sign. |
| `regex.group` | r, r | i64 | The number of a named group, or -1. |
| `regex.names` | r | r | The names of a regex's groups, in order: a list with one entry per group, its name or null. |
| `text.replace_n` | r, r, r, i64 | r, i64 | Replace the first n occurrences (every one, if n < 0), and how many were: Lua's gsub of a plain pattern, but for n < 0. |
| `text.starts_with` | r, r | b | Whether a string starts with a prefix. |
| `text.ends_with` | r, r | b | Whether a string ends with a suffix. |
| `text.intern` | r | r | The one string with this text: the same object as every module's literal of it, now or loaded later, so that identity (beq.r) tests text, as for atoms or symbols. Kept until the VM ends. E_TYPE for a byte buffer, or text with a NUL in it. |
| `text.slice` | r, i64, i64 | r | The bytes [start, end) as a string; negative offsets count from the end; clamped to the string. |
| `text.upper` | r | r | Upper case, by Unicode's full mappings (ß becomes SS). |
| `text.lower` | r | r | Lower case, by Unicode's full mappings (a final Σ becomes ς). |
| `text.ascii_upper` | r | r | ASCII letters to upper case; every other byte unchanged. |
| `text.ascii_lower` | r | r | ASCII letters to lower case; every other byte unchanged. |
| `text.title` | r | r | Title case: in each word, the first cased character to title case and the rest to lower case. |
| `text.fold` | r | r | Unicode case folding (full), for caseless comparison. |
| `text.equal_fold` | r, r | b | Whether two strings are equal ignoring case and canonical equivalence (canonical caseless match). |
| `text.normalize` | r, r | r | Unicode normalization: the form is "NFC", "NFD", "NFKC" or "NFKD". |
| `text.is_normalized` | r, r | b | Whether a string is already in a normalization form ("NFC", "NFD", "NFKC", "NFKD"). |
| `text.graphemes` | r | r | The user-perceived characters (extended grapheme clusters), as a list of strings. |
| `text.next_grapheme` | r, i64 | i64 | The end of the grapheme cluster that starts at a byte offset (-1 at the end), for iterating. |
| `text.words` | r | r | The words, as a list of strings: the segments between word boundaries that hold a letter, digit or ideograph. |
| `text.word_segments` | r | r | Every segment between word boundaries (words, spaces, punctuation), as a list of strings. |
| `text.width` | r | i64 | Columns on a terminal: 2 for wide (East Asian) characters and emoji, 0 for marks and controls. |
| `text.category` | c | r | A character's general category: "Lu", "Nd", ... |
| `text.is_letter` | c | b | Whether a character is a letter (category L*). |
| `text.is_alpha` | c | b | Whether a character is Alphabetic. |
| `text.is_digit` | c | b | Whether a character is a decimal digit (category Nd). |
| `text.is_number` | c | b | Whether a character is a number (category N*). |
| `text.is_space` | c | b | Whether a character is White_Space. |
| `text.is_upper` | c | b | Whether a character is Uppercase. |
| `text.is_lower` | c | b | Whether a character is Lowercase. |
| `text.is_punct` | c | b | Whether a character is punctuation (category P*). |
| `text.is_id_start` | c | b | Whether a character can start an identifier (XID_Start, UAX #31). |
| `text.is_id_continue` | c | b | Whether a character can continue an identifier (XID_Continue, UAX #31). |
| `text.is_emoji` | c | b | Whether a character is Extended_Pictographic. |
| `text.digit_value` | c | i64 | A decimal digit's value, or -1. |
| `text.char_width` | c | i64 | A character's columns on a terminal: 0, 1 or 2. |
| `text.unicode_version` | - | r | The version of Unicode the tables come from, e.g. "17.0.0". |
| `text.repeat` | r, i64 | r | A string repeated n times. |
| `text.lines` | r | r | Split into lines (\n or \r\n), as a list of strings. |
| `text.valid` | r | b | Whether a string or byte buffer is valid UTF-8. |
| `text.length` | r | i64 | The number of characters (an invalid byte counts as one). |
| `text.chars` | r | r | The characters, as a list of chars (invalid bytes: U+FFFD). |
| `text.next` | r, i64 | c, i64 | The character at a byte offset and the offset of the next one (-1 at the end), for iterating. |
| `text.from_chars` | r | r | A string from a list of characters (or code points). |
| `json.parse` | r | r | Parse JSON whose top level is an object (a map) or array (a list). Integers are i64 (BigInt if larger), fractions f64, true/false bool, null null. |
| `json.parse_any` | r | r | Parse any JSON value, returned as the only element of a list (so numbers and booleans keep their types). |
| `json.stringify` | r, i64 | r | JSON for a map, list, array, struct (an object of its fields), string, number or null; indent 0 is compact. |

## Time, hashes, random numbers, encodings and collections

> Generated from `src/native/util.c`. See [STDLIB.md](STDLIB.md#time-and-dates).

| Name | Parameters | Results | Description |
|---|---|---|---|
| `time.now` | - | i64 | The wall clock: nanoseconds since 1970-01-01T00:00:00Z. |
| `time.monotonic` | - | i64 | A clock that never goes backwards, in nanoseconds from an arbitrary start: for measuring durations. |
| `time.format` | i64, i64 | r | A time as ISO 8601 (RFC 3339) at an offset in minutes east of UTC: 2026-10-26T14:05:09.25+01:00, or ...Z for 0. |
| `time.parse` | r | i64 | Parse ISO 8601: a date (2026-10-26), or a date and time with optional seconds, fraction and offset (no offset: UTC). |
| `time.date` | i64, i64 | r | A time as a Date at an offset: year, month 1-12, day, hour, minute, second, nano, weekday (1 Monday - 7 Sunday), yday (1-366), offset. |
| `time.from_date` | r | i64 | The time a Date names (weekday and yday are ignored; other fields out of range carry over). |
| `time.local_offset` | i64 | i64 | The local time zone's offset from UTC, in minutes east, at a time. |
| `hash.crc32` | r | u32 | CRC-32 (as zlib, PNG and Ethernet) of a string or byte buffer. |
| `hash.sha256` | r | r | SHA-256 of a string or byte buffer, as 32 bytes. |
| `hash.siphash` | r, r | u64 | SipHash-2-4 of data with a 16-byte key: a keyed hash that resists hash flooding. |
| `random.seed` | i64 | - | Seed this process's generator, for a repeatable sequence (it starts from OS entropy). |
| `random.int` | i64, i64 | i64 | A uniformly random integer in [lo, hi]. |
| `random.float` | - | f64 | A uniformly random float in [0, 1). |
| `random.bytes` | i64 | r | n bytes from the OS's entropy source: for keys, tokens and nonces. |
| `random.shuffle` | r | - | Shuffle a list in place. |
| `hex.encode` | r | r | Lower-case hex of a string or byte buffer. |
| `hex.decode` | r | r | Bytes from hex (either case). |
| `base64.encode` | r, b | r | Base64 (RFC 4648), padded; with url true, the URL-safe alphabet without padding. |
| `base64.decode` | r | r | Bytes from base64 in either alphabet; padding is optional and whitespace is ignored. |
| `url.encode` | r | r | Percent-encode every byte except A-Z a-z 0-9 - . _ ~ (RFC 3986). |
| `url.decode` | r, b | r | Decode %XX escapes; with plus true, + is a space too (HTML form data). |
| `csv.parse` | r | r | CSV (RFC 4180) as a list of rows, each a list of strings. |
| `csv.format` | r | r | A list of rows as CSV: fields quoted when needed, other values as tostr writes them, rows ending in \n. |
| `list.sort` | r, r | - | Sort a list in place, stably: with a comparator closure cmp(a, b) -> negative, 0 or positive, or null for numbers and strings in natural order. |
| `list.bsearch` | r, r | i64 | Binary search of a sorted list with probe(x) -> negative (x is before), 0 (found) or positive: the index, or -(insertion point) - 1. |
| `map.union` | r, r | r | A new map with the entries of both (b's values win). |
| `map.intersect` | r, r | r | A new map of a's entries whose keys b has too. |
| `map.difference` | r, r | r | A new map of a's entries whose keys b does not have. |
| `math.powmod` | i64, i64, i64 | i64 | b^e mod m, without overflow (e >= 0, m > 0). |
| `math.gcd` | i64, i64 | i64 | Greatest common divisor (of the absolute values). |
| `math.lcm` | i64, i64 | i64 | Least common multiple (E_OVERFLOW if it does not fit). |
| `monitor.on` | - | b | Whether a monitor (--monitor) is watching, so that monitor.log and monitor.event keep what they are given. |
| `monitor.log` | i64, r | - | A line for the monitor's log (GET /api/log), at a level: 0 debug, 1 info, 2 warn, 3 error. Up to 4 KiB is kept, of the last 1,000 entries. Without a monitor, nothing is kept. |
| `monitor.event` | r, r | - | A named event for the monitor's log, with a value kept as JSON (E_JSON if it has no JSON form). Without a monitor, nothing is kept. |

## Vector maths (`vec.*`)

> Generated from `src/native/vec.c`. See [STDLIB.md](STDLIB.md#vector-maths).

| Name | Parameters | Results | Description |
|---|---|---|---|
| `vec.dot` | r, r | f64 | The inner product of two f32 or f64 arrays of one type and length. |
| `vec.norm` | r | f64 | The Euclidean (L2) norm of an f32 or f64 array. |
| `vec.cosine` | r, r | f64 | The cosine of the angle between two arrays: a . b / (|a| |b|), or 0 if either is all zeros. |
| `vec.l2` | r, r | f64 | The Euclidean distance between two arrays. |
| `vec.normalize` | r | r | A new array of the same type, scaled to a norm of 1 (all zeros stay zeros). |
| `vec.add` | r, r | r | A new array of the same type: a + b, element by element. |
| `vec.scale` | r, f64 | r | A new array of the same type: each element times s. |
| `vec.normalize_into` | r, r | - | normalize(a) into dst, an array of a's type and length (which may be a). |
| `vec.add_into` | r, r, r | - | a + b into dst (which may be a or b). |
| `vec.scale_into` | r, r, f64 | - | a times s into dst (which may be a). |
| `vec.dot_rows` | r, i64, r, r, r | - | (matrix, dim, query, rows, out): the inner product of the query with each row of a matrix kept as one array of rows of dim elements, into out (a float array): every row if rows is null, else those an i64 array names, in its order. |
| `vec.cosine_rows` | r, i64, r, r, r | - | As dot_rows, the cosine with each row. |
| `vec.l2_rows` | r, i64, r, r, r | - | As dot_rows, the Euclidean distance to each row. |
| `vec.top_k` | r, i64, r, i64, r, r | r, r | (matrix, dim, query, k, metric, rows) -> (indices, scores): the k rows closest to the query, best first, by "dot" or "cosine" (highest) or "l2" (lowest), among all rows or those rows names; an i64 array of their indices and an f64 array of their scores. Equal scores: the lower row first. |

## Loading modules at run time (`module.*`)

> Generated from `src/native/modload.c`. See [ABI.md](ABI.md#9-loading-modules-at-run-time).

| Name | Parameters | Results | Description |
|---|---|---|---|
| `module.load` | r | - | Load a module (and what it imports) while the program runs: as if the calling module imported it, so found in the program's directory first if the caller is one of the program's own modules, with the same library versions, privacy and verification. Loading a loaded module does nothing. |
| `module.reload` | r | - | Load a new version of a loaded module from its file: calls from other modules go to it from now on, while code already running, closures made from the old version and the old version's calls to itself stay on the old one. Fails with nothing changed if a module using it would not link to the new version (E_LINK_RELOAD, E_LINK_UNDEF). |
| `module.reload_text` | r, r | - | The same, with the new version's assembly text: a program's own compiler or deployment can supply it. |
| `module.purge` | r | i64, i64 | Free the old versions of a module that reloads replaced and that nothing can run now: no process has one of their functions on its stack, or reaches a closure or a suspended coroutine of theirs. Returns how many were freed, and how many were kept (still in use, or not to be checked now: a process is in a blocking native call, or a debugger, profiler or trace is on). Struct types stay, and a pointer into a freed version's data traps. |
| `module.purge_kill` | r | i64, i64, i64 | As module.purge, after killing (E_KILLED) every process but the caller that is still running an old version, as Erlang's code:purge does. Returns how many versions were freed and kept, and how many processes were killed. A version the caller itself holds, or one that a blocking native call or a debugger, profiler or trace makes unsure, is kept, and nobody is killed for it. |
| `module.loaded` | r | b | Whether a module is loaded: the module that name means to the caller, as for module.load. |
| `module.function` | r, r | r | A closure for a function a loaded module exports, to call with calli (its signature is checked then). The module is a name, or a closure of one of its functions, for that closure's version. |
| `module.exports` | r | r | The names of the functions a loaded module exports. |
| `module.handle` | r, r | r | A closure for a function a loaded module exports that always calls its current version: unlike module.function's, it follows module.reload, so it can be kept. Call it with calli. A reload may remove the function or change its signature, which it may not for a module calling it: the handle then raises E_LINK_UNDEF when called, and calls the function again once a later version has it with the handle's signature. |
| `module.watch` | r, b | - | Whether this process is told, by a built-in Reloaded {module} struct, of each new version of a module of that name that a reload brings in; it comes before any message the new version's code sends. |
| `module.of` | r | r, i64 | The name of the module a closure's function is of, and its version's number, which no other version loaded has. |
| `module.current` | r, r | r | A closure for a function that the current version of a closure's module exports: the version a reload has brought in since the closure was made, or the closure's own. E_LINK_UNDEF if it does not export it. |
| `module.upgrade` | r | r | A struct object of a type that a reload changed, as an object of the type its module's current version has under that name: fields that keep their name and type keep their values, new ones start empty. Anything else is returned as it is. |
