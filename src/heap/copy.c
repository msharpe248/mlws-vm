/* copy.c - deep copy of a value from one process's heap into another's, used
 * for messages and spawn arguments. The object graph is copied preserving
 * sharing and cycles (an old->new table) without recursion (a worklist).
 * Constant-pool strings are immortal and shared rather than copied. Raw
 * pointers are process-local, so meeting one traps E_TYPE in the sender.
 *
 * It takes three steps. The plan finds the objects, breadth first, gives each
 * its place, and lists where each reference in them will point, in the order
 * they are read. Then what will hold them is allocated: one block for all the
 * small objects, of just their size, and an object of its own for each large
 * one. The build then goes through the same objects in the same order, so it
 * takes each reference from the list, and looks nothing up.
 *
 * All that can trap is in the plan, before anything is allocated (but holds on
 * shared strings, complete in themselves). Its tables are per-thread scratch,
 * not on the C stack, so a trap partway through leaks nothing. */
#include "heap.h"
#include "numeric.h"

/* Where a copy is: an address; or, until it is allocated, its offset in the
 * block, or its number among the large ones. */
typedef uintptr_t Place;
#define IN_BLOCK 1u /* offset | 1: offsets are multiples of 16 */
#define LARGE 2u    /* number << 2 | 2 */
#define PLACE_KIND 3u

typedef struct {
    Obj *old;
    Place to;
    uint32_t gen; /* matches CopyState.gen when occupied (avoids O(cap) memset) */
} CopySlot;

typedef struct {
    Obj *old;
    Place to;
    size_t size; /* copy_size's */
} CopyPair;

struct CopyState {
    CopySlot *slots; /* open-addressing map old -> copy */
    size_t cap, n;
    uint32_t gen;
    VEC(CopyPair) work; /* the objects, in the order found */
    VEC(Place) refs;    /* what their references will be, in the order read */
    VEC(Obj *) large;   /* the copies not in the block (first the originals) */
    unsigned char *block;
    size_t used;        /* the block's bytes */
    uint64_t bytes;     /* its objects' footprints */
};
/* Scratch of more entries than this is not kept after a huge message. */
#define SCRATCH_KEEP 32768

static MLWS_THREAD_LOCAL struct CopyState *tls_copy;
/* msg_copy_soft: where a copy that cannot be made goes, instead of a trap in
 * the sender, and why. */
static MLWS_THREAD_LOCAL jmp_buf *soft_jb;
static MLWS_THREAD_LOCAL char soft_why[256];

static MLWS_NORETURN void refuse(Process *from, const char *code, const char *msg) {
    if (soft_jb) {
        snprintf(soft_why, sizeof soft_why, "%s: %s", code, msg);
        VM_LONGJMP(*soft_jb, 1);
    }
    vm_trap(from, code, "%s", msg);
}

static uint32_t ptr_hash(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 29;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 32;
    return (uint32_t)x;
}

static void table_grow(struct CopyState *cs) {
    size_t nc = cs->cap ? cs->cap * 2 : 64;
    CopySlot *ns = xcalloc(nc, sizeof *ns);
    for (size_t i = 0; i < cs->cap; i++) {
        if (cs->slots[i].gen != cs->gen) continue;
        size_t j = ptr_hash(cs->slots[i].old) & (nc - 1);
        while (ns[j].gen == cs->gen) j = (j + 1) & (nc - 1);
        ns[j] = cs->slots[i];
    }
    free(cs->slots);
    cs->slots = ns;
    cs->cap = nc;
}

/* o's slot, or the free one for it. */
static CopySlot *table_slot(struct CopyState *cs, const Obj *o) {
    size_t i = ptr_hash(o) & (cs->cap - 1);
    while (cs->slots[i].gen == cs->gen && cs->slots[i].old != o) i = (i + 1) & (cs->cap - 1);
    return &cs->slots[i];
}

static void no_pointer(Process *from, uint8_t tag) {
    if (tag == T_P) refuse(from, "E_TYPE", "pointers cannot be sent to another process (they are process-local)");
}
/* The first of n tags, from the i-th on, that is tag; n if none. (Most lists
 * are short, and most tags of a long one are all alike.) */
static inline uint32_t next_tag(const uint8_t *tags, uint32_t i, uint32_t n, uint8_t tag) {
    for (uint32_t end = n - i > 8 ? i + 8 : n; i < end; i++)
        if (tags[i] == tag) return i;
    if (i == n) return n;
    const uint8_t *t = memchr(tags + i, tag, n - i);
    return t ? (uint32_t)(t - tags) : n;
}
static void no_pointers(Process *from, const uint8_t *tags, uint32_t n) {
    if (next_tag(tags, 0, n, T_P) < n) no_pointer(from, T_P);
}
static inline void copy_words(Word *to, const Word *from, uint32_t n) {
    if (n > 8) memcpy(to, from, (size_t)n * sizeof(Word));
    else
        for (uint32_t i = 0; i < n; i++) to[i] = from[i];
}
static inline void copy_tags(uint8_t *to, const uint8_t *from, uint32_t n) {
    if (n > 8) memcpy(to, from, n);
    else
        for (uint32_t i = 0; i < n; i++) to[i] = from[i];
}

/* The entries a map's copy has room for: as many as the map, for its table to
 * be copied as it is, unless entries were deleted, or most were never used. */
static bool map_as_is(const ObjMap *m) {
    return m->nentries == m->count && (m->entry_cap <= 8 || m->count > m->entry_cap / 4);
}
static uint32_t map_copy_cap(const ObjMap *m) {
    if (!m->count) return 0;
    if (map_as_is(m)) return m->entry_cap;
    uint32_t cap = 8;
    while (cap < m->count) cap *= 2;
    return cap;
}

/* The size of o's copy, with what o keeps in a buffer right after it. What
 * cannot be sent traps here: a kind, or a pointer. */
static size_t copy_size(Process *from, const Obj *o) {
    switch (o->kind) {
    case OBJ_STRING: return sizeof(ObjString) + ((const ObjString *)o)->len + 1;
    case OBJ_BYTES: return sizeof(ObjBytes) + ((const ObjBytes *)o)->len;
    case OBJ_ARRAY: {
        const ObjArray *a = (const ObjArray *)o;
        no_pointer(from, a->elem);
        return sizeof(ObjArray) + (size_t)a->len * sizeof(Word);
    }
    case OBJ_STRUCT: {
        const StructDef *def = ((const ObjStruct *)o)->def;
        no_pointers(from, def->types, def->nfields);
        return sizeof(ObjStruct) + def->nfields * sizeof(Word);
    }
    case OBJ_LIST: {
        const ObjList *l = (const ObjList *)o;
        no_pointers(from, l->tags, l->len);
        return sizeof(ObjList) + (size_t)l->len * (sizeof(Word) + 1);
    }
    case OBJ_MAP: return sizeof(ObjMap) + map_storage(map_copy_cap((const ObjMap *)o));
    case OBJ_CLOSURE: {
        const ObjClosure *cl = (const ObjClosure *)o;
        no_pointers(from, cl->tags, cl->nup);
        return sizeof(ObjClosure) + cl->nup * (sizeof(Word) + 1);
    }
    case OBJ_BIG: case OBJ_DEC: return num_footprint(o); /* immutable, but heaps never share objects */
    case OBJ_FOREIGN:
        refuse(from, "E_TYPE", "foreign handles cannot be sent to another process (they are process-local)");
    case OBJ_CORO:
        refuse(from, "E_TYPE", "coroutines cannot be sent to another process (they are process-local)");
    case OBJ_WEAK:
        refuse(from, "E_TYPE", "weak references cannot be sent to another process (they are process-local)");
    default: {
        char m[64];
        snprintf(m, sizeof m, "cannot copy object kind %d", o->kind);
        refuse(from, "E_INTERNAL", m);
    }
    }
}

/* ---- the plan ---- */

/* Where o's copy will be: o itself, if it is shared; else its place, given
 * now if it is new. */
static Place plan(Process *from, Process *to, struct CopyState *cs, Obj *o) {
    if (!o) return 0;
    if (o->kind == OBJ_STRING && gc_share(from, to, (ObjString *)o)) return (Place)o;
    if (o->flags & OBJF_IMMORTAL) return (Place)o;
    if ((cs->n + 1) * 2 > cs->cap) table_grow(cs);
    CopySlot *s = table_slot(cs, o);
    if (s->gen == cs->gen) return s->to;
    size_t size = copy_size(from, o), n = (size + 15) & ~(size_t)15;
    Place at;
    if (from->vm->slabs && size <= GC_SMALL_MAX && cs->used + n <= GC_BLOCK_MAX) {
        at = (Place)cs->used | IN_BLOCK;
        cs->used += n;
        cs->bytes += size;
    } else {
        at = (Place)cs->large.n << 2 | LARGE;
        VEC_PUSH(cs->large, o);
    }
    *s = (CopySlot){o, at, cs->gen};
    cs->n++;
    CopyPair pr = {o, at, size};
    VEC_PUSH(cs->work, pr);
    return at;
}

static void plan_ref(Process *from, Process *to, struct CopyState *cs, Obj *o) {
    Place at = plan(from, to, cs, o);
    VEC_PUSH(cs->refs, at);
}

/* The references of o, in the order build_refs reads them. */
static void plan_refs(Process *from, Process *to, struct CopyState *cs, const Obj *o) {
    switch (o->kind) {
    case OBJ_ARRAY: {
        const ObjArray *a = (const ObjArray *)o;
        if (a->elem == T_R)
            for (uint32_t i = 0; i < a->len; i++) plan_ref(from, to, cs, a->data[i].r);
        break;
    }
    case OBJ_STRUCT: {
        const ObjStruct *s = (const ObjStruct *)o;
        if (s->def->has_refs)
            for (uint32_t i = 0; i < s->def->nfields; i++)
                if (type_is_ref(s->def->types[i])) plan_ref(from, to, cs, s->fields[i].r);
        break;
    }
    case OBJ_LIST: {
        const ObjList *l = (const ObjList *)o;
        for (uint32_t i = 0; (i = next_tag(l->tags, i, l->len, T_R)) < l->len; i++) plan_ref(from, to, cs, l->items[i].r);
        break;
    }
    case OBJ_CLOSURE: {
        const ObjClosure *cl = (const ObjClosure *)o;
        for (uint32_t i = 0; i < cl->nup; i++)
            if (cl->tags[i] == T_R) plan_ref(from, to, cs, cl->up[i].r);
        break;
    }
    case OBJ_MAP: {
        const ObjMap *m = (const ObjMap *)o;
        for (uint32_t i = 0; i < m->nentries; i++) {
            const MapEntry *e = &m->entries[i];
            if (!e->live) continue;
            no_pointer(from, e->ktag);
            no_pointer(from, e->vtag);
            if (e->ktag == T_R) plan_ref(from, to, cs, e->key.r);
            if (e->vtag == T_R) plan_ref(from, to, cs, e->val.r);
        }
        break;
    }
    default: break;
    }
}

/* ---- allocation ---- */

/* A copy of o outside the block, of its size but empty: made as any object of
 * to's, so that a trap (to's quota, in msg_copy_soft) finds a whole one. */
static Obj *new_large(Process *to, const Obj *o) {
    switch (o->kind) {
    case OBJ_STRING: return &str_alloc(to, ((const ObjString *)o)->len)->h;
    case OBJ_BYTES: return &bytes_new(to, ((const ObjBytes *)o)->len)->h;
    case OBJ_ARRAY: return &array_new(to, (MlwsType)((const ObjArray *)o)->elem, ((const ObjArray *)o)->len)->h;
    case OBJ_STRUCT: return &struct_new(to, ((const ObjStruct *)o)->def)->h;
    case OBJ_LIST: return &list_new(to, ((const ObjList *)o)->len)->h;
    case OBJ_MAP: {
        ObjMap *m = map_new(to);
        map_reserve(to, m, map_copy_cap((const ObjMap *)o));
        return &m->h;
    }
    case OBJ_CLOSURE: return &closure_new(to, ((const ObjClosure *)o)->fn, ((const ObjClosure *)o)->nup)->h;
    default: { /* OBJ_BIG, OBJ_DEC */
        size_t size = num_footprint(o);
        Obj *c = gc_alloc_unaccounted(to, o->kind, size);
        memcpy((char *)c + sizeof(Obj), (const char *)o + sizeof(Obj), size - sizeof(Obj)); /* (its size, for obj_footprint) */
        gc_account(to, (int64_t)size);
        return c;
    }
    }
}

/* The same in the block, its buffer right after it. */
static Obj *new_in_block(const struct CopyState *cs, uint32_t off, const Obj *o, size_t size) {
    Obj *c = gc_block_obj(cs->block, off, o->kind, size);
    switch (o->kind) {
    case OBJ_BYTES: {
        ObjBytes *b = (ObjBytes *)c;
        b->len = b->cap = ((const ObjBytes *)o)->len;
        b->data = b->cap ? (uint8_t *)(b + 1) : NULL;
        break;
    }
    case OBJ_LIST: {
        ObjList *l = (ObjList *)c;
        l->len = l->cap = ((const ObjList *)o)->len;
        l->items = l->cap ? (Word *)(l + 1) : NULL;
        l->tags = l->cap ? (uint8_t *)(l->items + l->cap) : NULL;
        break;
    }
    case OBJ_MAP: {
        ObjMap *m = (ObjMap *)c;
        memset((char *)m + sizeof(Obj), 0, sizeof *m - sizeof(Obj));
        m->entry_cap = map_copy_cap((const ObjMap *)o);
        if (!m->entry_cap) break;
        m->index_cap = map_index_cap(m->entry_cap);
        m->entries = (MapEntry *)(m + 1);
        m->index = (int32_t *)(m->entries + m->entry_cap);
        break;
    }
    case OBJ_CLOSURE: {
        ObjClosure *cl = (ObjClosure *)c;
        cl->nup = ((const ObjClosure *)o)->nup;
        cl->tags = (uint8_t *)(cl->up + cl->nup);
        break;
    }
    default: break;
    }
    return c;
}

/* ---- the build ---- */

static Obj *placed(const struct CopyState *cs, Place at) {
    switch (at & PLACE_KIND) {
    case IN_BLOCK: return (Obj *)(cs->block + (at - IN_BLOCK));
    case LARGE: return cs->large.v[at >> 2];
    default: return (Obj *)at;
    }
}

static bool has_address_key(Word k) { /* a reference hashed by its address */
    const Obj *o = k.r;
    return o && o->kind != OBJ_STRING && o->kind != OBJ_BIG && o->kind != OBJ_DEC;
}

/* Fill in c, the copy of o, from o and the references planned from *ref on. */
static void build(const struct CopyState *cs, const Obj *o, Obj *c, size_t *ref) {
#define NEXT_REF() placed(cs, cs->refs.v[(*ref)++])
    switch (o->kind) {
    case OBJ_STRING: {
        const ObjString *s = (const ObjString *)o;
        ObjString *ns = (ObjString *)c;
        ns->len = s->len;
        ns->hash = s->hash; /* (its own process's string: no other thread writes it) */
        memcpy(ns->data, s->data, (size_t)s->len + 1);
        break;
    }
    case OBJ_BYTES: {
        const ObjBytes *b = (const ObjBytes *)o;
        if (b->len) memcpy(((ObjBytes *)c)->data, b->data, b->len);
        break;
    }
    case OBJ_ARRAY: {
        const ObjArray *a = (const ObjArray *)o;
        ObjArray *na = (ObjArray *)c;
        na->elem = a->elem;
        na->len = a->len;
        if (a->elem != T_R) memcpy(na->data, a->data, (size_t)a->len * sizeof(Word));
        else
            for (uint32_t i = 0; i < a->len; i++) na->data[i] = (Word){.r = NEXT_REF()};
        break;
    }
    case OBJ_STRUCT: {
        const ObjStruct *s = (const ObjStruct *)o;
        ObjStruct *ns = (ObjStruct *)c;
        ns->def = s->def;
        copy_words(ns->fields, s->fields, s->def->nfields);
        if (s->def->has_refs)
            for (uint32_t i = 0; i < s->def->nfields; i++)
                if (type_is_ref(s->def->types[i])) ns->fields[i] = (Word){.r = NEXT_REF()};
        break;
    }
    case OBJ_LIST: {
        const ObjList *l = (const ObjList *)o;
        ObjList *nl = (ObjList *)c;
        nl->len = l->len;
        copy_words(nl->items, l->items, l->len);
        copy_tags(nl->tags, l->tags, l->len);
        for (uint32_t i = 0; (i = next_tag(l->tags, i, l->len, T_R)) < l->len; i++) nl->items[i] = (Word){.r = NEXT_REF()};
        break;
    }
    case OBJ_CLOSURE: {
        const ObjClosure *cl = (const ObjClosure *)o;
        ObjClosure *nc = (ObjClosure *)c;
        nc->fn = cl->fn;
        copy_words(nc->up, cl->up, cl->nup);
        copy_tags(nc->tags, cl->tags, cl->nup);
        for (uint32_t i = 0; i < cl->nup; i++)
            if (cl->tags[i] == T_R) nc->up[i] = (Word){.r = NEXT_REF()};
        break;
    }
    case OBJ_MAP: { /* its entries' hashes hold, but for keys hashed by their address */
        const ObjMap *m = (const ObjMap *)o;
        ObjMap *nm = (ObjMap *)c;
        nm->weak = m->weak;
        nm->count = nm->nentries = m->count;
        if (!m->count) break;
        bool moved = false;
        MapEntry *ne = nm->entries;
        for (uint32_t i = 0; i < m->nentries; i++) {
            const MapEntry *e = &m->entries[i];
            if (!e->live) continue;
            *ne = *e;
            if (e->ktag == T_R) {
                ne->key = (Word){.r = NEXT_REF()};
                if (has_address_key(e->key)) { /* (the copy itself may not be built yet) */
                    ne->hash = map_address_hash(ne->key.r);
                    moved = true;
                }
            }
            if (e->vtag == T_R) ne->val = (Word){.r = NEXT_REF()};
            ne++;
        }
        if (moved || !map_as_is(m)) map_reindex(nm);
        else memcpy(nm->index, m->index, (size_t)m->index_cap * sizeof(int32_t));
        break;
    }
    default: { /* OBJ_BIG, OBJ_DEC */
        memcpy((char *)c + sizeof(Obj), (const char *)o + sizeof(Obj), num_footprint(o) - sizeof(Obj));
        break;
    }
    }
#undef NEXT_REF
}

Word msg_copy(Process *from, Process *to, Word v, uint8_t tag) {
    no_pointer(from, tag);
    if (!type_is_ref(tag) || !v.r) return v;
    Obj *root = v.r;
    size_t ref = 0;
    if (root->kind == OBJ_STRING && gc_share(from, to, (ObjString *)root)) return v;
    if (root->flags & OBJF_IMMORTAL) return v;
    /* Fast path for leaf root objects: nothing to plan. */
    if (root->kind == OBJ_STRING || root->kind == OBJ_BYTES || root->kind == OBJ_BIG || root->kind == OBJ_DEC ||
        (root->kind == OBJ_ARRAY && ((const ObjArray *)root)->elem != T_R)) {
        copy_size(from, root); /* (for what it refuses) */
        Obj *c = new_large(to, root);
        build(NULL, root, c, &ref);
        return (Word){.r = c};
    }
    if (!tls_copy) tls_copy = xcalloc(1, sizeof(struct CopyState));
    struct CopyState *cs = tls_copy;
    if (++cs->gen == 0) {
        cs->gen = 1;
        if (cs->cap) memset(cs->slots, 0, cs->cap * sizeof *cs->slots);
    }
    cs->n = cs->work.n = cs->refs.n = cs->large.n = cs->used = 0;
    cs->bytes = 0;
    Place at = plan(from, to, cs, root);
    for (size_t i = 0; i < cs->work.n; i++) plan_refs(from, to, cs, cs->work.v[i].old);

    if (cs->work.n == 1 && at & IN_BLOCK) { /* a block of one is no better than the object */
        cs->used = 0;
        cs->work.v[0].to = at = LARGE;
        for (size_t i = 0; i < cs->refs.n; i++)
            if (cs->refs.v[i] == IN_BLOCK) cs->refs.v[i] = LARGE; /* (it holds itself) */
        VEC_PUSH(cs->large, root);
    }
    for (size_t i = 0; i < cs->large.n; i++) cs->large.v[i] = new_large(to, cs->large.v[i]);
    if (cs->used) cs->block = gc_block_new(cs->used);
    for (size_t i = 0; i < cs->work.n; i++) {
        const CopyPair *pr = &cs->work.v[i];
        Obj *c = (pr->to & PLACE_KIND) == LARGE
                     ? placed(cs, pr->to)
                     : new_in_block(cs, (uint32_t)(pr->to - IN_BLOCK), pr->old, pr->size);
        build(cs, pr->old, c, &ref);
    }
    Word out = {.r = placed(cs, at)};
    if (cs->used) gc_block_give(to, cs->block, cs->bytes, cs->work.n - cs->large.n);
    if (cs->cap > SCRATCH_KEEP * 2) {
        free(cs->slots);
        cs->slots = NULL;
        cs->cap = 0;
    }
    if (cs->work.cap > SCRATCH_KEEP) VEC_FREE(cs->work);
    if (cs->refs.cap > SCRATCH_KEEP) VEC_FREE(cs->refs);
    if (cs->large.cap > SCRATCH_KEEP) VEC_FREE(cs->large);
    return out;
}

/* A copy for a tool, which neither the stopped sender nor the tool may trap
 * in: what cannot be copied (a pointer, a coroutine, a foreign handle, a weak
 * reference), or does not fit in to's heap, is false, with why. to's own jb is
 * used meanwhile, so a trap in it (its heap quota) lands here too. */
bool msg_copy_soft(Process *from, Process *to, Word *v, uint8_t tag, char *why, size_t n) {
    jmp_buf jb;
    jmp_buf *outer = to->jb;
    volatile bool ok = false;
    soft_why[0] = 0;
    soft_jb = &jb;
    to->jb = &jb;
    if (!VM_SETJMP(jb)) {
        *v = msg_copy(from, to, *v, tag);
        ok = true;
    } else if (!soft_why[0]) {
        snprintf(soft_why, sizeof soft_why, "E_QUOTA: it does not fit in the formatter's heap");
    }
    soft_jb = NULL;
    to->jb = outer;
    if (!ok) snprintf(why, n, "%s", soft_why);
    return ok;
}

void copy_state_free(void) {
    struct CopyState *cs = tls_copy;
    if (!cs) return;
    free(cs->slots);
    VEC_FREE(cs->work);
    VEC_FREE(cs->refs);
    VEC_FREE(cs->large);
    free(cs);
    tls_copy = NULL;
}
