/* natives.c - built-in native (host) functions callable with `ncall`.
 * docs/NATIVES.md is generated from this table by `mlwsvm doc natives`. */
#include <inttypes.h>
#include <math.h>

#include "../platform/platform.h"
#include "../heap/heap.h"
#include "../heap/numeric.h"
#include "../vm/vm.h"

static void out_str(Process *p, const char *s) { proc_write(p, s, strlen(s)); }

static void n_print_i(Process *p, Word *a, Word *r) {
    (void)r;
    char buf[24], *end = buf + sizeof buf, *at = fmt_i64(end, a[0].i);
    proc_write(p, at, (size_t)(end - at));
}

static void n_print_u(Process *p, Word *a, Word *r) {
    (void)r;
    char buf[24], *end = buf + sizeof buf, *at = fmt_u64(end, a[0].u);
    proc_write(p, at, (size_t)(end - at));
}

static void n_print_hex(Process *p, Word *a, Word *r) {
    (void)r;
    char buf[32];
    snprintf(buf, sizeof buf, "0x%" PRIx64, a[0].u);
    out_str(p, buf);
}

static void n_print_f(Process *p, Word *a, Word *r) {
    (void)r;
    char buf[64];
    fmt_double(a[0].f, buf, sizeof buf);
    out_str(p, buf);
}

/* A string or byte buffer argument's bytes; traps on anything else. */
static const char *text_arg(Process *p, Word a, const char *fn, uint32_t *len) {
    Obj *o = a.r;
    if (!o) vm_trap(p, "E_NULL", "%s of null", fn);
    if (o->kind == OBJ_STRING) {
        *len = ((ObjString *)o)->len;
        return ((ObjString *)o)->data;
    }
    if (o->kind == OBJ_BYTES) {
        *len = ((ObjBytes *)o)->len;
        return (const char *)bytes_data((ObjBytes *)o);
    }
    vm_trap(p, "E_TYPE", "%s needs a string or byte buffer, got %s", fn, obj_kind_name(o->kind));
}

static void n_print_s(Process *p, Word *a, Word *r) {
    (void)r;
    if (!a[0].r) {
        out_str(p, "null");
        return;
    }
    uint32_t n;
    const char *s = text_arg(p, a[0], "io.print_s", &n);
    proc_write(p, s, n);
}

static void n_print_c(Process *p, Word *a, Word *r) {
    (void)r;
    uint32_t cp = (uint32_t)a[0].u;
    char buf[4];
    int n;
    if (cp < 0x80) buf[0] = (char)cp, n = 1;
    else if (cp < 0x800) buf[0] = (char)(0xC0 | (cp >> 6)), buf[1] = (char)(0x80 | (cp & 0x3F)), n = 2;
    else if (cp < 0x10000)
        buf[0] = (char)(0xE0 | (cp >> 12)), buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F)), buf[2] = (char)(0x80 | (cp & 0x3F)),
        n = 3;
    else
        buf[0] = (char)(0xF0 | (cp >> 18)), buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F)),
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F)), buf[3] = (char)(0x80 | (cp & 0x3F)), n = 4;
    proc_write(p, buf, (size_t)n);
}

static void n_print_b(Process *p, Word *a, Word *r) {
    (void)r;
    out_str(p, a[0].i ? "true" : "false");
}

static void n_print_p(Process *p, Word *a, Word *r) {
    (void)r;
    char buf[64];
    uint64_t v = a[0].p;
    if (!v) snprintf(buf, sizeof buf, "null");
    else snprintf(buf, sizeof buf, "<ptr seg=%u gen=%u off=%u>", PTR_SEG(v), PTR_GEN(v), PTR_OFF(v));
    out_str(p, buf);
}

static void n_nl(Process *p, Word *a, Word *r) {
    (void)a;
    (void)r;
    out_str(p, "\n");
}

static void n_flush(Process *p, Word *a, Word *r) {
    (void)a;
    (void)r;
    proc_write_line_out(p);
    vm_flush(p->vm);
}

static void n_now_ns(Process *p, Word *a, Word *r) {
    (void)p;
    (void)a;
    r[0].i = (int64_t)plat_now_ns();
}

static void n_str_len(Process *p, Word *a, Word *r) {
    uint32_t n;
    text_arg(p, a[0], "str.len", &n);
    r[0].i = n;
}

static void n_str_byte(Process *p, Word *a, Word *r) {
    uint32_t n;
    const char *s = text_arg(p, a[0], "str.byte", &n);
    if (a[1].i < 0 || a[1].i >= (int64_t)n)
        vm_trap(p, "E_BOUNDS", "str.byte index %lld out of range (length %u)", (long long)a[1].i, n);
    r[0].i = (uint8_t)s[a[1].i];
}

static void n_gc_collect(Process *p, Word *a, Word *r) {
    (void)a;
    (void)r;
    p->gc_pending = true; /* runs at the next instruction boundary */
    p->gc_major_req = true; /* of the whole heap */
}

static void n_gc_heap_bytes(Process *p, Word *a, Word *r) {
    (void)a;
    r[0].i = (int64_t)p->heap_bytes;
}

static void n_proc_count(Process *p, Word *a, Word *r) {
    (void)a;
    r[0].i = (int64_t)p->vm->live;
}

static void n_gc_shared_bytes(Process *p, Word *a, Word *r) {
    (void)a;
    r[0].i = (int64_t)p->shared_bytes;
}

static void n_gc_collections(Process *p, Word *a, Word *r) {
    (void)a;
    r[0].i = (int64_t)p->gc_count;
}

static void n_weak_ref(Process *p, Word *a, Word *r) {
    if (!a[0].r) vm_trap(p, "E_NULL", "weak.ref of null");
    ObjWeak *w = (ObjWeak *)gc_alloc(p, OBJ_WEAK, sizeof(ObjWeak));
    w->target = a[0].r;
    r[0].r = &w->h;
}

/* ---- decimals ---- */

static const Obj *dec_arg(Process *p, Word w, const char *fn) {
    const Obj *o = w.r;
    if (!o || o->kind != OBJ_DEC) vm_trap(p, "E_TYPE", "%s needs a decimal, not %s", fn, o ? obj_kind_name(o->kind) : "null");
    return o;
}

static void n_dec_round(Process *p, Word *a, Word *r) {
    static const char *const MODES[] = {"half_even", "half_up", "half_down", "down", "up", "floor", "ceiling"};
    const Obj *x = dec_arg(p, a[0], "dec.round");
    const Obj *m = a[2].r;
    int mode = NUM_HALF_EVEN;
    if (m) {
        if (m->kind != OBJ_STRING) vm_trap(p, "E_TYPE", "dec.round: the mode is a string");
        const ObjString *s = (const ObjString *)m;
        for (mode = 0; mode < 7 && strcmp(s->data, MODES[mode]); mode++) {}
        if (mode == 7)
            vm_trap(p, "E_BOUNDS", "dec.round: no rounding mode '%s' (half_even, half_up, half_down, down, up, floor, ceiling)", s->data);
    }
    r[0].r = num_round(p, x, a[1].i, mode);
}

static void n_dec_scale(Process *p, Word *a, Word *r) {
    r[0].i = -(int64_t)((const ObjDec *)dec_arg(p, a[0], "dec.scale"))->exp;
}

static void n_weak_get(Process *p, Word *a, Word *r) {
    Obj *o = a[0].r;
    if (!o) vm_trap(p, "E_NULL", "weak.get of null");
    if (o->kind != OBJ_WEAK) vm_trap(p, "E_TYPE", "weak.get needs a weak reference, not a %s", obj_kind_name(o->kind));
    r[0].r = ((ObjWeak *)o)->target;
}

static void n_weak_map(Process *p, Word *a, Word *r) {
    (void)r;
    Obj *o = a[0].r;
    if (!o) vm_trap(p, "E_NULL", "weak.map of null");
    if (o->kind != OBJ_MAP) vm_trap(p, "E_TYPE", "weak.map needs a map, not a %s", obj_kind_name(o->kind));
    if (a[1].i < 0 || a[1].i > (MAP_WEAK_KEYS | MAP_WEAK_VALUES))
        vm_trap(p, "E_RANGE", "weak.map: mode %lld is not 0 to 3", (long long)a[1].i);
    ((ObjMap *)o)->weak = (uint8_t)a[1].i;
}

static void n_gc_finalize(Process *p, Word *a, Word *r) {
    (void)r;
    Obj *o = a[0].r, *fn = a[1].r;
    if (!o || !fn) vm_trap(p, "E_NULL", "gc.finalize of null");
    if (o->kind == OBJ_STRING || o->kind == OBJ_BIG || o->kind == OBJ_DEC)
        vm_trap(p, "E_TYPE", "gc.finalize: a %s is a value, and has no end to wait for", obj_kind_name(o->kind));
    if (fn->kind != OBJ_CLOSURE) vm_trap(p, "E_TYPE", "gc.finalize: expected a closure");
    const MFunc *mf = ((ObjClosure *)fn)->fn->mf;
    if (mf->nparams != 1 || !type_is_ref((MlwsType)mf->params[0]))
        vm_trap(p, "E_TYPE", "gc.finalize: the closure must take the object, one reference");
    ObjWeak *w = (ObjWeak *)gc_alloc(p, OBJ_WEAK, sizeof(ObjWeak));
    w->target = o;
    w->fn = fn;
    VEC_PUSH(p->fin_young, &w->h);
}

/* A native may run code (as list.sort's comparator does): when one ran, the
 * instruction that called it reloads the frames and register banks. */
static void run_held(Process *p, Word *r) {
    uint32_t n = proc_run_finalizers(p);
    if (n) p->reentered = true;
    if (r) r[0].i = n;
}

static void n_gc_hold_finalizers(Process *p, Word *a, Word *r) {
    (void)r;
    if (a[0].i != 0 && a[0].i != 1) vm_trap(p, "E_RANGE", "gc.hold_finalizers: %lld is not 0 or 1", (long long)a[0].i);
    p->fin_held = a[0].i == 1;
    if (!p->fin_held) run_held(p, NULL); /* those that waited: now */
}

static void n_gc_run_finalizers(Process *p, Word *a, Word *r) {
    (void)a;
    run_held(p, r);
}

static void n_foreign_release(Process *p, Word *a, Word *r) {
    (void)r;
    Obj *o = a[0].r;
    if (!o || o->kind != OBJ_FOREIGN) vm_trap(p, "E_TYPE", "foreign.release needs a foreign handle");
    foreign_finalize(p, o); /* idempotent: the handle forgets its pointer */
}

static void n_ffi_little_endian(Process *p, Word *a, Word *r) {
    (void)p;
    (void)a;
    r[0].i = !MLWS_BIG_ENDIAN;
}

static void n_test_fail(Process *p, Word *a, Word *r) {
    (void)r;
    ObjString *s = a[0].r;
    vm_trap(p, "E_ASSERT", "%s", s ? s->data : "test failure");
}

#define MATH1(name, fn)                                                        \
    static void n_##name(Process *p, Word *a, Word *r) {                       \
        (void)p;                                                               \
        r[0].f = fn(a[0].f);                                                   \
    }
#define MATH2(name, fn)                                                        \
    static void n_##name(Process *p, Word *a, Word *r) {                       \
        (void)p;                                                               \
        r[0].f = fn(a[0].f, a[1].f);                                           \
    }
MATH1(sin, sin)
MATH1(cos, cos)
MATH1(tan, tan)
MATH1(asin, asin)
MATH1(acos, acos)
MATH1(atan, atan)
MATH1(exp, exp)
MATH1(log, log)
MATH1(log2, log2)
MATH1(log10, log10)
MATH2(atan2, atan2)
MATH2(pow, pow)
MATH2(hypot, hypot)

#define F1 1, {T_F64}, 1, {T_F64}
#define F2 2, {T_F64, T_F64}, 1, {T_F64}

/* Built-in natives leave the foreign-native fields (flags, data, lib) zero. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
static const NativeDef BUILTINS[] = {
    {"io.print_i", 1, {T_I64}, 0, {0}, n_print_i, "Print a signed integer."},
    {"io.print_u", 1, {T_U64}, 0, {0}, n_print_u, "Print an unsigned integer."},
    {"io.print_hex", 1, {T_U64}, 0, {0}, n_print_hex, "Print an integer in hexadecimal with a 0x prefix."},
    {"io.print_f", 1, {T_F64}, 0, {0}, n_print_f, "Print a float in the fewest digits that read back as the same float: plain from 1e-4 up to 1e16, with an exponent outside it."},
    {"io.print_s", 1, {T_R}, 0, {0}, n_print_s, "Print a string or byte buffer (null prints `null`)."},
    {"io.print_c", 1, {T_C}, 0, {0}, n_print_c, "Print a character (UTF-8 encoded)."},
    {"io.print_b", 1, {T_B}, 0, {0}, n_print_b, "Print `true` or `false`."},
    {"io.print_p", 1, {T_P}, 0, {0}, n_print_p, "Print a pointer for debugging."},
    {"io.nl", 0, {0}, 0, {0}, n_nl, "Print a newline."},
    {"io.flush", 0, {0}, 0, {0}, n_flush, "Write out the program's buffered standard output now, with the calling process's unfinished line (output otherwise goes out a whole line at a time). Output is also flushed when the VM is idle, at exit, and before anything is written to standard error."},
    {"time.now_ns", 0, {0}, 1, {T_I64}, n_now_ns, "Monotonic clock in nanoseconds (the same as time.monotonic)."},
    {"str.len", 1, {T_R}, 1, {T_I64}, n_str_len, "Length of a string or byte buffer in bytes (same as the len instruction)."},
    {"str.byte", 2, {T_R, T_I64}, 1, {T_U8}, n_str_byte, "Byte at an index of a string (bounds checked)."},
    {"test.fail", 1, {T_R}, 0, {0}, n_test_fail, "Trap with E_ASSERT and the given message."},
    {"foreign.release", 1, {T_R}, 0, {0}, n_foreign_release, "Release a foreign handle now: run its finalizer (an extension's, or the tag's .ffi_free function) once; later uses see a released handle."},
    {"ffi.sizeof", 1, {T_R}, 1, {T_I64}, n_ffi_sizeof, "The size in bytes of a .cstruct (by name), as C lays it out on this host: for malloc and memcpy."},
    {"ffi.little_endian", 0, {0}, 1, {T_B}, n_ffi_little_endian, "True if C stores numbers little-endian on this host (VM memory is little-endian on every host): how to lay out a byte buffer that C reads as numbers."},
    {"ffi.async_callback", 2, {T_R, T_I64}, 1, {T_R}, n_ffi_async_callback, "A C function pointer for an async .callback type (by name) whose calls, from any thread, become Callback{name, args} messages to a process. Keep the handle while C may call it."},
    {"gc.collect", 0, {0}, 0, {0}, n_gc_collect, "Request a collection of the whole heap; it runs before the next instruction."},
    {"gc.heap_bytes", 0, {0}, 1, {T_I64}, n_gc_heap_bytes, "Bytes currently allocated on this process's heap (live and not yet collected)."},
    {"gc.collections", 0, {0}, 1, {T_I64}, n_gc_collections, "Number of garbage collections so far in this process."},
    {"gc.shared_bytes", 0, {0}, 1, {T_I64}, n_gc_shared_bytes, "Bytes of the large strings this process shares with others: they are sent by reference, and counted in each holder's heap."},
    {"gc.finalize", 2, {T_R, T_R}, 0, {0}, n_gc_finalize, "Call a closure with an object, once, after a collection finds nothing else holds it; the closure must not hold the object itself. It runs in this process between two instructions (or when it calls gc.run_finalizers, if it holds them), cannot wait, and what it throws is dropped. Strings, BigInts and decimals are values and cannot be finalized."},
    {"gc.hold_finalizers", 1, {T_I64}, 0, {0}, n_gc_hold_finalizers, "1: this process's finalizers wait, once their objects are found dead, until it calls gc.run_finalizers, so they never interrupt it. 0: they run between instructions again, and those waiting run now."},
    {"gc.run_finalizers", 0, {0}, 1, {T_I64}, n_gc_run_finalizers, "Call the finalizers waiting to run, and those their own collections find, now; returns how many ran (0 inside a finalizer)."},
    {"dec.round", 3, {T_R, T_I64, T_R}, 1, {T_R}, n_dec_round, "A decimal rounded to n fractional digits (negative: to tens, hundreds, ...), with exactly that many: dec.round(2.345d, 2, null) is 2.34, of 2.5d it is 2.50. The mode: null or \"half_even\" (a tie goes to the even digit, as division rounds), \"half_up\" (away from zero), \"half_down\", \"down\" (toward zero), \"up\", \"floor\" or \"ceiling\"."},
    {"dec.scale", 1, {T_R}, 1, {T_I64}, n_dec_scale, "A decimal's fractional digits as written or computed: 2 for 1.50d, 0 for 15d, -1 for 1.5e2d (150)."},
    {"weak.ref", 1, {T_R}, 1, {T_R}, n_weak_ref, "A weak reference to an object: it does not keep the object alive. Strings, BigInts and decimals are values, and it holds them like any other value."},
    {"weak.get", 1, {T_R}, 1, {T_R}, n_weak_get, "What a weak reference refers to, or null once a collection has found nothing else holds it."},
    {"weak.map", 2, {T_R, T_I64}, 0, {0}, n_weak_map, "Make a map weak: 1 weak keys (a value is held only while its key lives, even if the value refers to the key), 2 weak values, 3 both, 0 neither. An entry goes when a collection finds a weak key or value dead. Strings, BigInts, decimals and non-references are held as in any map."},
    {"proc.count", 0, {0}, 1, {T_I64}, n_proc_count, "Number of processes currently alive in the VM (including this one)."},
    {"math.sin", F1, n_sin, "Sine (radians)."},
    {"math.cos", F1, n_cos, "Cosine (radians)."},
    {"math.tan", F1, n_tan, "Tangent (radians)."},
    {"math.asin", F1, n_asin, "Arc sine."},
    {"math.acos", F1, n_acos, "Arc cosine."},
    {"math.atan", F1, n_atan, "Arc tangent."},
    {"math.atan2", F2, n_atan2, "atan2(y, x)."},
    {"math.exp", F1, n_exp, "e raised to x."},
    {"math.log", F1, n_log, "Natural logarithm."},
    {"math.log2", F1, n_log2, "Base-2 logarithm."},
    {"math.log10", F1, n_log10, "Base-10 logarithm."},
    {"math.pow", F2, n_pow, "x raised to y."},
    {"math.hypot", F2, n_hypot, "sqrt(x*x + y*y) without undue overflow."},
};

const NativeDef *natives_builtin_table(size_t *n) {
    *n = sizeof BUILTINS / sizeof BUILTINS[0];
    return BUILTINS;
}

void natives_register_builtin(VM *vm) {
    for (size_t i = 0; i < sizeof BUILTINS / sizeof BUILTINS[0]; i++) vm_register_native(vm, &BUILTINS[i]);
    natives_register_os(vm);
    natives_register_text(vm);
    natives_register_util(vm);
    natives_register_vec(vm);
    natives_register_proc(vm);
    natives_register_modules(vm);
}
