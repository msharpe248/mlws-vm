/* object.h - layouts of garbage-collected heap objects and struct types.
 *
 * Every object starts with an Obj header and lives on its owning process's
 * heap list. String constants from module constant pools are IMMORTAL: shared,
 * read-only, and never on a heap list. */
#ifndef MLWSVM_OBJECT_H
#define MLWSVM_OBJECT_H

#include "../core/types.h"

/* Object kinds; also the values returned by the `typeof` instruction. */
enum {
    OBJ_NULL = 0, /* typeof only: a null reference */
    OBJ_STRING = 1,
    OBJ_BYTES = 2,
    OBJ_ARRAY = 3,
    OBJ_STRUCT = 4,
    OBJ_LIST = 5,
    OBJ_MAP = 6,
    OBJ_CLOSURE = 7,
    OBJ_BIG = 8,
    OBJ_DEC = 9,
    OBJ_FOREIGN = 10, /* a C resource owned by native code (docs/EXTENDING.md) */
    OBJ_CORO = 11,    /* a coroutine (ObjCoro, in vm/vm.h) */
    OBJ_WEAK = 12,    /* a weak reference, or a gc.finalize record (ObjWeak) */
    OBJ_SHARE = 13,   /* in a message on its way: a hold on a shared string (ObjShare); never reaches a program */
    OBJ_BLOCK = 14,   /* the same: the message's small objects (gc.c, Chunk) */
};

#define OBJF_IMMORTAL 0x01
#define OBJF_MARK 0x02
#define OBJF_BORROWED 0x04 /* a foreign handle to a pointer C still owns: never finalized */
#define OBJF_OLD 0x08        /* survived a collection: a minor collection neither marks nor frees it (gc.c) */
#define OBJF_REMEMBERED 0x10 /* old, and written since the last collection (Process.remset) */
#define OBJF_VERIFY 0x20     /* reached by gc_verify's walk */
#define OBJF_OWNS 0x40       /* in the chunks, and owns memory besides itself: on an owner list (gc.c) */
#define OBJF_SHARED 0x80     /* with IMMORTAL: a large string several heaps hold, counted in Obj.off (gc.c) */

typedef struct Obj {
    uint8_t kind;
    uint8_t flags;
    uint16_t slab; /* its size in 16-byte granules, if it is in its process's chunks (gc.c); 0: from malloc */
    uint32_t off;  /* in the chunks: its offset in its chunk */
    struct Obj *next; /* heap list (objects from malloc) */
} Obj;

/* Immutable UTF-8 (by convention) byte string, NUL-terminated for C. */
typedef struct {
    Obj h;
    uint32_t len;
    uint32_t hash;
    char data[];
} ObjString;

/* Mutable, growable byte buffer. Its bytes are right after it if it was made
 * with a small length (bytes_new), or sent; else a buffer (gc_buf_alloc). */
typedef struct {
    Obj h;
    uint32_t len, cap;
    uint8_t *data;
} ObjBytes;
/* Its bytes, never NULL (an empty buffer may have no storage, and memcpy and
 * memcmp take no NULL even for 0 bytes). */
static inline uint8_t *bytes_data(ObjBytes *b) { return b->data ? b->data : (uint8_t *)""; }

static inline bool bytes_storage_inline(const ObjBytes *b) { return b->data == (const uint8_t *)(b + 1); }

/* Fixed-length array; every element is one Word of type `elem`. */
typedef struct {
    Obj h;
    uint8_t elem; /* MlwsType */
    uint32_t len;
    Word data[];
} ObjArray;

/* A struct type declared with .struct, owned by its loaded module. */
typedef struct StructDef {
    const char *name;
    const char *module;
    uint32_t nfields;
    uint8_t has_refs;  /* non-zero if any field holds a GC reference (gc.c) */
    uint64_t ref_mask; /* for nfields <= 64: bit k set iff field k is a reference */
    char **fields;
    uint8_t *types; /* MlwsType per field */
} StructDef;

static inline void struct_def_init_refs(StructDef *d) {
    uint64_t m = 0;
    uint8_t any = 0;
    for (uint32_t i = 0; i < d->nfields; i++) {
        if (type_is_ref(d->types[i])) {
            any = 1;
            if (i < 64) m |= (uint64_t)1 << i;
        }
    }
    d->has_refs = any;
    d->ref_mask = m;
}

typedef struct {
    Obj h;
    const StructDef *def;
    Word fields[];
} ObjStruct;

/* Growable list of dynamically typed values (each with a type tag). Its
 * storage is cap items, then cap tags: right after the list itself if it was
 * made with a small capacity (list_new), else a buffer (gc_buf_alloc). */
typedef struct {
    Obj h;
    uint32_t len, cap;
    Word *items;
    uint8_t *tags; /* items + cap */
} ObjList;

/* The list's storage is in its own allocation, freed with it. */
static inline bool list_storage_inline(const ObjList *l) { return l->items == (const Word *)(l + 1); }

typedef struct {
    Word key, val;
    uint32_t hash;
    uint8_t ktag, vtag;
    uint8_t live;
} MapEntry;

/* Insertion-ordered hash map: entries in order, plus an open-addressing index,
 * in one buffer (right after the map itself, in one that was sent). */
typedef struct {
    Obj h;
    uint32_t count;      /* live entries */
    uint32_t nentries;   /* used entry slots, including deleted ones */
    uint32_t entry_cap;
    MapEntry *entries;
    int32_t *index;      /* -1 empty, -2 deleted, else entry number */
    uint32_t index_cap;  /* power of two */
    uint8_t weak;        /* MAP_WEAK_*: what does not keep its entry alive (gc.c) */
} ObjMap;

static inline bool map_storage_inline(const ObjMap *m) { return m->entries == (const MapEntry *)(m + 1); }

#define MAP_WEAK_KEYS 1
#define MAP_WEAK_VALUES 2

struct Function;

/* A function value: code plus captured values (UP[0..nup-1]), each with a tag. */
typedef struct {
    Obj h;
    struct Function *fn;
    uint32_t nup;
    uint8_t *tags; /* points just past up[] */
    Word up[];
} ObjClosure;

const char *obj_kind_name(int kind);

/* A reference that does not keep its target alive: the collector sets target
 * to NULL when nothing else does (gc.c). With fn, a gc.finalize record: when
 * the target is found dead, it is kept for one more call, of fn. */
typedef struct {
    Obj h;
    Obj *target;
    Obj *fn;
} ObjWeak;

typedef struct {
    Obj h;
    ObjString *s;
} ObjShare;

/* A foreign handle: an opaque C pointer with a typed finalizer. MLWSVM code
 * can hold one as a reference but cannot see or forge the pointer, and it
 * cannot leave its process. */
typedef struct {
    Obj h;
    const void *type; /* const MlwsForeignType * (include/mlwsvm/mlwsvm.h) */
    void *ptr;        /* NULL once released */
    struct ExtLib *lib;
} ObjForeign;

#endif
