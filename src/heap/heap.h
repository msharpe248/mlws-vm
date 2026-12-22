/* heap.h - per-process garbage-collected heap: allocation, collection and the
 * operations on each object kind.
 *
 * Collection only ever happens between instructions (interp.c checks
 * Process.gc_pending), so C code may hold unrooted object pointers for the
 * duration of one instruction or native call. */
#ifndef MLWSVM_HEAP_H
#define MLWSVM_HEAP_H

#include "../vm/vm.h"

/* ---- allocation and collection (gc.c) ------------------------------------ */

#define GC_SMALL_MAX 2048 /* the largest object from the chunks */
/* The kinds that always own memory besides themselves (a list, a map or a
 * byte buffer comes to when it gets a buffer: gc_buf_alloc). */
#define GC_OWNER_KINDS (1u << OBJ_FOREIGN | 1u << OBJ_CORO)

Obj *gc_alloc_slow(Process *p, uint8_t kind, size_t size);
/* A new object, zeroed and linked. The fast path takes the next bytes of the
 * hole being allocated into (gc.c), if the object fits there, owns nothing
 * besides itself, and keeps the heap below both the next collection's
 * threshold and the heap quota (Process.alloc_limit, 0 under GC stress). */
static inline Obj *gc_alloc(Process *p, uint8_t kind, size_t size) {
    size_t n = (size + 15) & ~(size_t)15;
    unsigned char *b = p->bump;
    if (__builtin_expect(size <= GC_SMALL_MAX && !((1u << kind) & GC_OWNER_KINDS) &&
                             (uintptr_t)p->bump_lim - (uintptr_t)b >= n, 1)) {
        p->bump = b + n;
        p->heap_bytes += size;
        Obj *o = (Obj *)b;
        o->kind = kind;
        o->slab = (uint16_t)(n / 16);
        o->off = (uint32_t)(b - p->bump_base);
        p->young_plain_bytes += size;
        p->objects_allocated++;
        return o;
    }
    return gc_alloc_slow(p, kind, size);
}
/* Linked but not yet charged: call gc_account(p, size) once temporaries are freed. */
Obj *gc_alloc_unaccounted(Process *p, uint8_t kind, size_t size);
void gc_account(Process *p, int64_t delta);           /* external buffer growth */
void *gc_buf_alloc(Process *p, Obj *o, size_t n); /* o's own buffer, not zeroed */
void gc_buf_free(Process *p, const Obj *o, void *b, size_t n); /* n: as allocated */
void *gc_buf_resize(const Obj *o, void *b, size_t n, size_t to); /* a large buffer, by realloc; else NULL */
void gc_collect(Process *p);
uint64_t gc_heap_peak(const Process *p); /* the heap's largest size so far */
struct LModule;
/* Whether p could still run code of lm, a replaced version (vm_purge; the world stopped). */
bool gc_holds_code(Process *p, const struct LModule *lm, uint32_t own_global);
/* The first of n line marks (0 or 1) from i on that is set, or that is not; n if
 * there is none. Eight at a time, without a call to memchr: where small objects
 * come and go, most holes are a few lines long. */
static inline uint32_t gc_find_line(const uint8_t *lines, uint32_t n, uint32_t i, bool set) {
    const uint64_t flip = set ? 0 : 0x0101010101010101u;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, lines + i, 8);
        word_le(&w);
        if ((w ^= flip)) return i + (uint32_t)__builtin_ctzll(w) / 8;
    }
    while (i < n && lines[i] != set) i++;
    return i;
}
/* The chunks' size, their lines, and the lines old objects were on at the
 * last collection (--stats: how fragmented they are). */
void gc_chunk_usage(const Process *p, uint64_t *bytes, uint64_t *lines, uint64_t *used);

/* The write barrier. An old object that is given a young one is remembered,
 * so that the next minor collection finds the young one from it: every store
 * of a reference into an existing object (a field, an element, a capture, a
 * map entry, a coroutine's context) calls gc_write after it, or gc_touch
 * when what was stored is not known. An object just allocated is young and
 * needs neither. */
void gc_remember(Process *p, Obj *o);
static inline bool gc_young(const Obj *v) { return v && !(v->flags & (OBJF_OLD | OBJF_IMMORTAL)); }
static inline void gc_write(Process *p, Obj *o, const Obj *v) {
    if (__builtin_expect((o->flags & (OBJF_OLD | OBJF_REMEMBERED)) == OBJF_OLD, 0) && gc_young(v)) gc_remember(p, o);
}
static inline void gc_write_word(Process *p, Obj *o, Word w, uint8_t tag) {
    if (type_is_ref((MlwsType)tag)) gc_write(p, o, w.r);
}
static inline void gc_touch(Process *p, Obj *o) {
    if ((o->flags & (OBJF_OLD | OBJF_REMEMBERED)) == OBJF_OLD) gc_remember(p, o);
}
void heap_free_all(Process *p);
/* Messages: free a detached object list, or link one into p's heap. */
void gc_free_list(Obj *list);
void gc_adopt(Process *p, Obj *list, uint64_t bytes, uint64_t nobjs);
/* A block of n bytes for the small objects of one message, in p's heap once
 * gc_block_give is called (which may trap E_QUOTA, if p is running). Each is
 * made at a multiple of 16 bytes with gc_block_obj, and owns nothing. */
#define GC_BLOCK_MAX (16u << 20)
unsigned char *gc_block_new(size_t n);
Obj *gc_block_obj(unsigned char *block, uint32_t off, uint8_t kind, size_t size);
void gc_block_give(Process *p, unsigned char *block, uint64_t bytes, uint64_t nobjs);
void heap_release_foreign(Process *p); /* finalize every foreign handle now (files, sockets, C resources) */
/* A string at least this long is sent by reference, not copied (gc_share). */
#define GC_SHARE_MIN 4096
bool gc_share(Process *from, Process *to, ObjString *s); /* true: `to` now holds s itself */
bool gc_slabs_enabled(void); /* the small-object allocator is on (not under ASan) */
size_t obj_footprint(const Obj *o);

/* Handles let raw memory refer to GC objects: an i64 id kept as a root. */
int64_t handle_new(Process *p, Obj *o);
Obj *handle_get(Process *p, int64_t h);
void handle_free(Process *p, int64_t h);

/* ---- objects (objects.c) -------------------------------------------------- */

ObjString *str_new(Process *p, const char *s, size_t n);
ObjString *str_alloc(Process *p, size_t n); /* to fill in */
uint32_t str_hash(ObjString *s);
ObjBytes *bytes_new(Process *p, int64_t len);
void bytes_append(Process *p, ObjBytes *b, const void *data, size_t n);
void bytes_resize(Process *p, ObjBytes *b, int64_t len);
ObjArray *array_new(Process *p, MlwsType elem, int64_t len);
ObjStruct *struct_new(Process *p, const StructDef *def);
/* Lists made with a capacity up to this keep their storage in their own
 * allocation, which stays within the largest small object (GC_SMALL_MAX):
 * one allocation instead of two. */
#define LIST_INLINE_MAX 24
/* As short a byte buffer is one allocation too. */
#define BYTES_INLINE_MAX 224
ObjList *list_new(Process *p, int64_t cap);
void list_push(Process *p, ObjList *l, Word v, uint8_t tag);
void list_grow(Process *p, ObjList *l, uint64_t need); /* capacity for need elements (may collect, or trap) */
void list_insert(Process *p, ObjList *l, int64_t at, Word v, uint8_t tag);
void list_delete(Process *p, ObjList *l, int64_t at);
void list_resize(Process *p, ObjList *l, int64_t len);
ObjMap *map_new(Process *p);
/* A table for cap entries takes this many bytes, entries first. */
uint32_t map_index_cap(uint32_t cap);
static inline size_t map_storage(uint32_t cap) {
    return cap ? (size_t)cap * sizeof(MapEntry) + (size_t)map_index_cap(cap) * sizeof(int32_t) : 0;
}
void map_reserve(Process *p, ObjMap *m, uint32_t cap); /* an empty map's storage */
void map_reindex(ObjMap *m); /* the index, from the entries and their hashes */
uint32_t map_address_hash(const Obj *o); /* the hash of a key that is not a value (a string or number) */
MapEntry *map_find(ObjMap *m, Word key, uint8_t ktag);
void map_set(Process *p, ObjMap *m, Word key, uint8_t ktag, Word val, uint8_t vtag);
bool map_delete(ObjMap *m, Word key, uint8_t ktag);
void map_delete_entry(ObjMap *m, MapEntry *e); /* without comparing keys: a collection, whose dead keys may be anything */
ObjList *map_keys(Process *p, ObjMap *m);
ObjClosure *closure_new(Process *p, struct Function *fn, uint32_t nup);

/* A printable representation of a value (`tostr`). */
ObjString *value_to_string(Process *p, Word v, MlwsType t);

#endif
