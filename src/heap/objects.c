/* objects.c - construction and operations for each heap object kind. Every
 * size change goes through gc_account so heap statistics and GC triggering
 * stay accurate. Limits trap with E_BAD_ALLOC rather than exhausting the host. */
#include <math.h>
#include "../../include/mlwsvm/mlwsvm.h"

#include "heap.h"
#include "numeric.h"

#define MAX_ELEMS ((int64_t)1 << 31)
/* Elements of a list, array or map, whose storage takes 8 bytes or more for
 * each: fewer on a 32-bit host, for the storage's size to fit a size_t. */
#define MAX_WORDS (SIZE_MAX > UINT32_MAX ? MAX_ELEMS : (int64_t)1 << 26)

const char *obj_kind_name(int kind) {
    static const char *const names[] = {"null", "string", "bytes",  "array",   "struct", "list",
                                        "map",  "closure", "bigint", "decimal", "foreign", "coroutine",
                                        "weak", "share", "block"};
    return kind >= 0 && kind <= OBJ_BLOCK ? names[kind] : "object";
}

static void check_len(Process *p, int64_t n, int64_t max, const char *what) {
    if (n < 0 || n >= max) vm_trap(p, "E_BAD_ALLOC", "invalid %s length %lld", what, (long long)n);
}

/* ---- strings and bytes ---------------------------------------------------- */

/* A string of n bytes, for the caller to fill in (its last byte, after
 * them, is 0). Its hash is computed when first needed (str_hash), since most
 * strings are never a map key. */
ObjString *str_alloc(Process *p, size_t n) {
    check_len(p, (int64_t)n, MAX_ELEMS, "string");
    ObjString *o = (ObjString *)gc_alloc(p, OBJ_STRING, sizeof(ObjString) + n + 1);
    o->len = (uint32_t)n;
    return o;
}

ObjString *str_new(Process *p, const char *s, size_t n) {
    ObjString *o = str_alloc(p, n);
    if (n) memcpy(o->data, s, n);
    return o;
}

/* (A shared string's first hash may come from any of its threads: the same
 * value, whichever writes it.) */
uint32_t str_hash(ObjString *s) {
    uint32_t h = __atomic_load_n(&s->hash, __ATOMIC_RELAXED);
    if (!h) __atomic_store_n(&s->hash, h = hash_string(s->data, s->len), __ATOMIC_RELAXED);
    return h;
}

ObjBytes *bytes_new(Process *p, int64_t len) {
    check_len(p, len, MAX_ELEMS, "bytes");
    if (len > 0 && len <= BYTES_INLINE_MAX) {
        ObjBytes *b = (ObjBytes *)gc_alloc(p, OBJ_BYTES, sizeof(ObjBytes) + (size_t)len);
        b->data = (uint8_t *)(b + 1);
        b->cap = b->len = (uint32_t)len;
        return b;
    }
    ObjBytes *b = (ObjBytes *)gc_alloc(p, OBJ_BYTES, sizeof(ObjBytes));
    if (len) {
        b->data = gc_buf_alloc(p, &b->h, (size_t)len);
        memset(b->data, 0, (size_t)len);
        b->cap = b->len = (uint32_t)len;
        gc_account(p, len);
    }
    return b;
}

static void bytes_reserve(Process *p, ObjBytes *b, uint64_t need) {
    if (need <= b->cap) return;
    check_len(p, (int64_t)need, MAX_ELEMS, "bytes");
    uint64_t nc = b->cap ? b->cap : 16;
    while (nc < need) nc *= 2;
    if (nc >= (uint64_t)MAX_ELEMS) nc = (uint64_t)MAX_ELEMS - 1;
    uint8_t *data = bytes_storage_inline(b) ? NULL : gc_buf_resize(&b->h, b->data, b->cap, (size_t)nc);
    if (!data) {
        data = gc_buf_alloc(p, &b->h, (size_t)nc);
        if (b->cap) memcpy(data, b->data, b->cap);
        if (!bytes_storage_inline(b)) gc_buf_free(p, &b->h, b->data, b->cap);
    }
    b->data = data;
    memset(b->data + b->cap, 0, (size_t)(nc - b->cap));
    uint64_t grown = nc - b->cap;
    b->cap = (uint32_t)nc; /* consistent before accounting, which may trap E_QUOTA */
    gc_account(p, (int64_t)grown);
}

void bytes_append(Process *p, ObjBytes *b, const void *data, size_t n) {
    /* `data` may point into b itself (bufcat buf, buf), so re-derive it after growth. */
    const uint8_t *d = data;
    bool self = b->data && d >= b->data && d < b->data + b->cap;
    size_t off = self ? (size_t)(d - b->data) : 0;
    bytes_reserve(p, b, (uint64_t)b->len + n);
    if (self) data = b->data + off;
    if (n) memmove(b->data + b->len, data, n);
    b->len += (uint32_t)n;
}

void bytes_resize(Process *p, ObjBytes *b, int64_t len) {
    check_len(p, len, MAX_ELEMS, "bytes");
    bytes_reserve(p, b, (uint64_t)len);
    if ((uint32_t)len < b->len) memset(b->data + len, 0, b->len - (uint32_t)len);
    b->len = (uint32_t)len;
}

/* ---- arrays and structs ---------------------------------------------------- */

ObjArray *array_new(Process *p, MlwsType elem, int64_t len) {
    check_len(p, len, MAX_WORDS, "array");
    ObjArray *a = (ObjArray *)gc_alloc(p, OBJ_ARRAY, sizeof(ObjArray) + (size_t)len * sizeof(Word));
    a->elem = (uint8_t)elem;
    a->len = (uint32_t)len;
    return a;
}

ObjStruct *struct_new(Process *p, const StructDef *def) {
    ObjStruct *s = (ObjStruct *)gc_alloc(p, OBJ_STRUCT, sizeof(ObjStruct) + def->nfields * sizeof(Word));
    s->def = def;
    return s;
}

/* ---- lists ------------------------------------------------------------------ */

ObjList *list_new(Process *p, int64_t cap) {
    check_len(p, cap, MAX_WORDS, "list");
    if (cap > 0 && cap <= LIST_INLINE_MAX) {
        ObjList *l = (ObjList *)gc_alloc(p, OBJ_LIST, sizeof(ObjList) + (size_t)cap * (sizeof(Word) + 1));
        l->items = (Word *)(l + 1);
        l->tags = (uint8_t *)(l->items + cap);
        l->cap = (uint32_t)cap;
        return l;
    }
    ObjList *l = (ObjList *)gc_alloc(p, OBJ_LIST, sizeof(ObjList));
    if (cap) {
        l->items = gc_buf_alloc(p, &l->h, (size_t)cap * (sizeof(Word) + 1));
        memset(l->items, 0, (size_t)cap * (sizeof(Word) + 1));
        l->tags = (uint8_t *)(l->items + cap);
        l->cap = (uint32_t)cap;
        gc_account(p, cap * (int64_t)(sizeof(Word) + 1));
    }
    return l;
}

static void list_reserve(Process *p, ObjList *l, uint64_t need) {
    if (need <= l->cap) return;
    check_len(p, (int64_t)need, MAX_WORDS, "list");
    uint64_t nc = l->cap ? l->cap : 8;
    while (nc < need) nc *= 2;
    if (nc >= (uint64_t)MAX_WORDS) nc = (uint64_t)MAX_WORDS - 1;
    Word *items = gc_buf_alloc(p, &l->h, (size_t)nc * (sizeof(Word) + 1));
    uint8_t *tags = (uint8_t *)(items + nc);
    if (l->len) {
        memcpy(items, l->items, (size_t)l->len * sizeof(Word));
        memcpy(tags, l->tags, l->len);
    }
    memset(items + l->len, 0, (size_t)(nc - l->len) * sizeof(Word));
    memset(tags + l->len, 0, (size_t)(nc - l->len));
    if (!list_storage_inline(l)) gc_buf_free(p, &l->h, l->items, (size_t)l->cap * (sizeof(Word) + 1));
    l->items = items;
    l->tags = tags;
    uint64_t grown = nc - l->cap;
    l->cap = (uint32_t)nc; /* consistent before accounting, which may trap E_QUOTA */
    gc_account(p, (int64_t)grown * (int64_t)(sizeof(Word) + 1));
}

void list_grow(Process *p, ObjList *l, uint64_t need) { list_reserve(p, l, need); }

void list_push(Process *p, ObjList *l, Word v, uint8_t tag) {
    list_reserve(p, l, (uint64_t)l->len + 1);
    l->items[l->len] = v;
    l->tags[l->len] = tag;
    l->len++;
    gc_write_word(p, &l->h, v, tag);
}

void list_insert(Process *p, ObjList *l, int64_t at, Word v, uint8_t tag) {
    if (at < 0 || at > (int64_t)l->len)
        vm_trap(p, "E_BOUNDS", "list insert position %lld out of range (length %u)", (long long)at, l->len);
    list_reserve(p, l, (uint64_t)l->len + 1);
    memmove(l->items + at + 1, l->items + at, (l->len - (size_t)at) * sizeof(Word));
    memmove(l->tags + at + 1, l->tags + at, l->len - (size_t)at);
    l->items[at] = v;
    l->tags[at] = tag;
    l->len++;
    gc_write_word(p, &l->h, v, tag);
}

void list_delete(Process *p, ObjList *l, int64_t at) {
    if (at < 0 || at >= (int64_t)l->len)
        vm_trap(p, "E_BOUNDS", "list index %lld out of range (length %u)", (long long)at, l->len);
    memmove(l->items + at, l->items + at + 1, (l->len - (size_t)at - 1) * sizeof(Word));
    memmove(l->tags + at, l->tags + at + 1, l->len - (size_t)at - 1);
    l->len--;
    l->items[l->len].u = 0;
    l->tags[l->len] = T_NONE;
}

void list_resize(Process *p, ObjList *l, int64_t len) {
    check_len(p, len, MAX_WORDS, "list");
    list_reserve(p, l, (uint64_t)len);
    for (uint32_t i = (uint32_t)len; i < l->len; i++) {
        l->items[i].u = 0;
        l->tags[i] = T_NONE;
    }
    l->len = (uint32_t)len;
}

/* ---- maps ------------------------------------------------------------------ */

enum { KC_INT, KC_FLOAT, KC_REF, KC_PTR };

static int key_class(uint8_t tag) {
    if (tag == T_R) return KC_REF;
    if (tag == T_P) return KC_PTR;
    if (tag == T_F32 || tag == T_F64) return KC_FLOAT;
    return KC_INT; /* all integer-class types (and untagged zero) */
}

static uint32_t mix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return (uint32_t)x;
}

uint32_t map_address_hash(const Obj *o) { return mix64((uint64_t)(uintptr_t)o); }

static uint32_t key_hash(Word k, uint8_t tag) {
    switch (key_class(tag)) {
    case KC_FLOAT: {
        if (k.f == 0) return 0; /* +0 and -0 are the same key */
        if (isnan(k.f)) return 1; /* and so is every NaN (key_eq) */
        uint64_t bits;
        memcpy(&bits, &k.f, 8);
        return mix64(bits);
    }
    case KC_REF: {
        Obj *o = k.r;
        if (o && o->kind == OBJ_STRING) return str_hash((ObjString *)o);
        if (o && (o->kind == OBJ_BIG || o->kind == OBJ_DEC)) return num_hash(o); /* by value */
        return map_address_hash(o);
    }
    default: return mix64(k.u);
    }
}

static bool key_eq(Word a, uint8_t at, Word b, uint8_t bt) {
    int ca = key_class(at);
    if (ca != key_class(bt)) return false;
    switch (ca) {
    case KC_FLOAT: return a.f == b.f || (isnan(a.f) && isnan(b.f));
    case KC_REF: {
        Obj *x = a.r, *y = b.r;
        if (x == y) return true;
        if (x && y && x->kind == y->kind && (x->kind == OBJ_BIG || x->kind == OBJ_DEC)) return num_equal(x, y);
        if (!x || !y || x->kind != OBJ_STRING || y->kind != OBJ_STRING) return false;
        const ObjString *sx = (const ObjString *)x, *sy = (const ObjString *)y;
        uint32_t hx = __atomic_load_n(&sx->hash, __ATOMIC_RELAXED), hy = __atomic_load_n(&sy->hash, __ATOMIC_RELAXED);
        return sx->len == sy->len && (!hx || !hy || hx == hy) && memcmp(sx->data, sy->data, sx->len) == 0;
    }
    default: return a.u == b.u;
    }
}

ObjMap *map_new(Process *p) { return (ObjMap *)gc_alloc(p, OBJ_MAP, sizeof(ObjMap)); }

/* Index slot holding the key's entry, or -1. */
static int64_t find_slot(const ObjMap *m, Word key, uint8_t ktag, uint32_t h) {
    if (!m->index_cap) return -1;
    uint32_t mask = m->index_cap - 1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        int32_t e = m->index[i];
        if (e == -1) return -1;
        if (e >= 0) {
            const MapEntry *me = &m->entries[e];
            if (me->hash == h && key_eq(me->key, me->ktag, key, ktag)) return i;
        }
    }
}

/* Like find_slot, and on a miss records the first empty or deleted slot in
 * *ins_slot so map_set can insert without probing a second time. */
static int64_t find_slot_ins(const ObjMap *m, Word key, uint8_t ktag, uint32_t h, int64_t *ins_slot) {
    if (!m->index_cap) {
        *ins_slot = -1;
        return -1;
    }
    uint32_t mask = m->index_cap - 1;
    int64_t first_del = -1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        int32_t e = m->index[i];
        if (e == -1) {
            *ins_slot = first_del >= 0 ? first_del : (int64_t)i;
            return -1;
        }
        if (e >= 0) {
            const MapEntry *me = &m->entries[e];
            if (me->hash == h && key_eq(me->key, me->ktag, key, ktag)) return i;
        } else if (first_del < 0) {
            first_del = (int64_t)i;
        }
    }
}

MapEntry *map_find(ObjMap *m, Word key, uint8_t ktag) {
    int64_t slot = find_slot(m, key, ktag, key_hash(key, ktag));
    return slot < 0 ? NULL : &m->entries[m->index[slot]];
}

uint32_t map_index_cap(uint32_t cap) {
    uint32_t icap = 8;
    while (icap < cap * 2) icap *= 2;
    return icap;
}

void map_reindex(ObjMap *m) {
    memset(m->index, 0xFF, (size_t)m->index_cap * sizeof(int32_t)); /* -1 */
    uint32_t mask = m->index_cap - 1;
    for (uint32_t i = 0; i < m->nentries; i++) {
        uint32_t j = m->entries[i].hash & mask;
        while (m->index[j] != -1) j = (j + 1) & mask;
        m->index[j] = (int32_t)i;
    }
}

/* Compact live entries into a table of `cap` entries and rebuild the index
 * (entries and index live in one contiguous allocation). */
static void map_rebuild(Process *p, ObjMap *m, uint32_t cap) {
    size_t before = obj_footprint(&m->h);
    MapEntry *ne = gc_buf_alloc(p, &m->h, map_storage(cap));
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->nentries; i++)
        if (m->entries[i].live) ne[n++] = m->entries[i];
    if (!map_storage_inline(m)) gc_buf_free(p, &m->h, m->entries, map_storage(m->entry_cap));
    m->entries = ne;
    m->entry_cap = cap;
    m->nentries = n;
    m->index = (int32_t *)(ne + cap);
    m->index_cap = map_index_cap(cap);
    map_reindex(m);
    gc_account(p, (int64_t)obj_footprint(&m->h) - (int64_t)before);
}

void map_reserve(Process *p, ObjMap *m, uint32_t cap) {
    if (cap) map_rebuild(p, m, cap);
}

void map_set(Process *p, ObjMap *m, Word key, uint8_t ktag, Word val, uint8_t vtag) {
    uint32_t h = key_hash(key, ktag);
    int64_t ins = -1;
    int64_t slot = find_slot_ins(m, key, ktag, h, &ins);
    if (slot >= 0) {
        MapEntry *e = &m->entries[m->index[slot]];
        e->val = val;
        e->vtag = vtag;
        gc_write_word(p, &m->h, val, vtag);
        return;
    }
    if (m->nentries == m->entry_cap) {
        uint32_t cap = m->count < m->entry_cap / 2 ? m->entry_cap : (m->entry_cap ? m->entry_cap * 2 : 8);
        if (m->count + 1 >= (uint32_t)MAX_WORDS) vm_trap(p, "E_BAD_ALLOC", "map too large");
        map_rebuild(p, m, cap);
        uint32_t mask = m->index_cap - 1, j = h & mask;
        while (m->index[j] >= 0) j = (j + 1) & mask;
        ins = (int64_t)j;
    }
    uint32_t idx = m->nentries++;
    MapEntry *e = &m->entries[idx];
    e->key = key;
    e->ktag = ktag;
    e->val = val;
    e->vtag = vtag;
    e->hash = h;
    e->live = 1;
    m->count++;
    gc_write_word(p, &m->h, key, ktag);
    gc_write_word(p, &m->h, val, vtag);
    m->index[ins] = (int32_t)idx;
}

static void delete_at(ObjMap *m, MapEntry *e, uint32_t slot) {
    e->live = 0;
    e->key.u = e->val.u = 0;
    e->ktag = e->vtag = T_NONE;
    m->index[slot] = -2;
    m->count--;
}

bool map_delete(ObjMap *m, Word key, uint8_t ktag) {
    int64_t slot = find_slot(m, key, ktag, key_hash(key, ktag));
    if (slot < 0) return false;
    delete_at(m, &m->entries[m->index[slot]], (uint32_t)slot);
    return true;
}

void map_delete_entry(ObjMap *m, MapEntry *e) {
    uint32_t mask = m->index_cap - 1, i = e->hash & mask;
    while (m->index[i] != (int32_t)(e - m->entries)) i = (i + 1) & mask;
    delete_at(m, e, i);
}

ObjList *map_keys(Process *p, ObjMap *m) {
    ObjList *l = list_new(p, m->count);
    for (uint32_t i = 0; i < m->nentries; i++)
        if (m->entries[i].live) list_push(p, l, m->entries[i].key, m->entries[i].ktag);
    return l;
}

/* ---- tostr --------------------------------------------------------------- */

static ObjString *str_utf8(Process *p, uint32_t cp) {
    char buf[4];
    int n;
    if (cp < 0x80) buf[0] = (char)cp, n = 1;
    else if (cp < 0x800) buf[0] = (char)(0xC0 | (cp >> 6)), buf[1] = (char)(0x80 | (cp & 0x3F)), n = 2;
    else if (cp < 0x10000)
        buf[0] = (char)(0xE0 | (cp >> 12)), buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F)),
        buf[2] = (char)(0x80 | (cp & 0x3F)), n = 3;
    else
        buf[0] = (char)(0xF0 | (cp >> 18)), buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F)),
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F)), buf[3] = (char)(0x80 | (cp & 0x3F)), n = 4;
    return str_new(p, buf, (size_t)n);
}

ObjString *value_to_string(Process *p, Word v, MlwsType t) {
    char buf[96];
    switch (t) {
    case T_B: return str_new(p, v.i ? "true" : "false", v.i ? 4 : 5);
    case T_C: return str_utf8(p, (uint32_t)v.u);
    case T_U8: case T_U16: case T_U32: case T_U64: {
        char *at = fmt_u64(buf + 24, v.u);
        return str_new(p, at, (size_t)(buf + 24 - at));
    }
    case T_F32: case T_F64: fmt_double(v.f, buf, sizeof buf); break;
    case T_P:
        if (!v.p) snprintf(buf, sizeof buf, "null");
        else snprintf(buf, sizeof buf, "<ptr seg=%u gen=%u off=%u>", PTR_SEG(v.p), PTR_GEN(v.p), PTR_OFF(v.p));
        break;
    case T_R: {
        Obj *o = v.r;
        if (!o) return str_new(p, "null", 4);
        switch (o->kind) {
        case OBJ_STRING: return (ObjString *)o;
        case OBJ_BYTES: return str_new(p, (const char *)((ObjBytes *)o)->data, ((ObjBytes *)o)->len);
        case OBJ_ARRAY:
            snprintf(buf, sizeof buf, "<array %s[%u]>", type_name((MlwsType)((ObjArray *)o)->elem), ((ObjArray *)o)->len);
            break;
        case OBJ_STRUCT: snprintf(buf, sizeof buf, "<%s>", ((ObjStruct *)o)->def->name); break;
        case OBJ_LIST: snprintf(buf, sizeof buf, "<list len=%u>", ((ObjList *)o)->len); break;
        case OBJ_MAP: snprintf(buf, sizeof buf, "<map len=%u>", ((ObjMap *)o)->count); break;
        case OBJ_CLOSURE: {
            const Function *f = ((ObjClosure *)o)->fn;
            snprintf(buf, sizeof buf, "<closure %.40s.%.40s>", f->mod->m->name, f->name);
            break;
        }
        case OBJ_BIG: case OBJ_DEC: {
            StrBuf nb = {0};
            num_format(&nb, o);
            ObjString *s = str_new(p, nb.s, nb.n);
            sb_free(&nb);
            return s;
        }
        case OBJ_FOREIGN: {
            const ObjForeign *fo = (const ObjForeign *)o;
            snprintf(buf, sizeof buf, "<foreign %.60s%s>", ((const MlwsForeignType *)fo->type)->name, fo->ptr ? "" : " (released)");
            break;
        }
        case OBJ_CORO: {
            static const char *const st[] = {"suspended", "running", "normal", "dead"};
            const ObjCoro *co = (const ObjCoro *)o;
            snprintf(buf, sizeof buf, "<coroutine %.40s %s>", co->fn->fn->name, st[co->status]);
            break;
        }
        case OBJ_WEAK: snprintf(buf, sizeof buf, "<weak%s>", ((const ObjWeak *)o)->target ? "" : " (cleared)"); break;
        default: snprintf(buf, sizeof buf, "<object>"); break;
        }
        break;
    }
    default: { /* the signed integers */
        char *at = fmt_u64(buf + 24, v.i < 0 ? 0 - (uint64_t)v.i : (uint64_t)v.i);
        if (v.i < 0) *--at = '-';
        return str_new(p, at, (size_t)(buf + 24 - at));
    }
    }
    return str_new(p, buf, strlen(buf));
}

/* ---- closures ------------------------------------------------------------------ */

ObjClosure *closure_new(Process *p, struct Function *fn, uint32_t nup) {
    size_t size = sizeof(ObjClosure) + nup * (sizeof(Word) + 1);
    ObjClosure *c = (ObjClosure *)gc_alloc(p, OBJ_CLOSURE, size);
    c->fn = fn;
    c->nup = nup;
    c->tags = (uint8_t *)(c->up + nup);
    return c;
}
