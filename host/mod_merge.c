/* (hookshot) Two mods' copies of a shared game file, merged into one at the start, so that two mods that each add GameData
   flags or message labels both work, and so does a mod's message archive with the build's PC wording (texts/, host/texts.c),
   which a mod's archive replaced before. host/mods.c asks for each such file and serves the result in the winner's place.

   - GameData/GameDataList.<version>.byml.zs (BYML v7): the base is the game's file. Each enabled mod's changes against it are
     applied in the list's order (the winner last): in every Data.<Type> array the entries are keyed by Hash; one the game
     lacks is added, one that differs replaces the game's (a later mod wins), one a mod lacks stays (no deletes). Other keys
     (MetaData, a Data member that is no array of entries): the last mod's value where it differs from the game's. Added
     entries go at the array's end in the mods' order, except in an array the game keeps sorted by Hash (Bool64bitKey,
     String16, String32, WString16Array in 1.1.0), which stays sorted.
   - Mals/<language>.sarc.zs (SARC of MSBT): each mod's changes are found against the game's archive (what the mod was made from)
     and applied onto texts/<name> when the build made one, else onto the game's, so a mod that still carries the console's
     wording does not undo the PC wording. Per inner file: one equal to the game's is skipped, a new one is added; an MSBT
     that differs merges per label (a label new or different from the game's is taken, a later mod wins); any other inner
     file, or an MSBT this cannot read, is replaced whole (a later mod wins).
   The result goes to the game folder's modcache/merge/<path> (zstd raw blocks, as modcache/rsizetable.zs) with a list of
   its inputs' sizes and times beside it, and is reused while they are the same. A file that does not parse is not merged:
   the winner's file is served as before, and the log says why. HOS_MOD_MERGE=0: no merging.

   The formats, written back byte for byte as the game's tools write them (the game's 1.1.0 files read and written give the
   same bytes):
   - BYML: "BY" (big-endian) or "YB", u16 version, u32 offsets of the key table, the string table and the root. A table:
     0xC2, u24 count, count + 1 u32 offsets from the table, the strings with their 0, padded to 4. Then the 64-bit values and
     binary data (u32 size, the bytes, padded to 4) in the order the containers first reach them, then the containers, each
     once (equal containers are written once and shared), depth first. A container: its type, u24 count, then an array
     (0xC0) the types padded to 4 and u32 values; a dictionary (0xC1) {u24 key index, u8 type, u32 value} sorted by key; a
     hash map (0x20 u32 keys, 0x21 u64 keys) {key, u32 value} sorted, then the types padded to 4.
   - SARC (little-endian): "SARC", u16 0x14, u16 BOM, u32 file size, u32 data offset, u16 version, u16 0; "SFAT", u16 0xC,
     u16 count, u32 hash key, nodes {u32 name hash, u32 0x01000000 | name offset / 4, u32 start, u32 end} sorted by hash;
     "SFNT", u16 8, u16 0, the names with their 0, padded to 4; the data, the start and each file aligned to the archive's
     alignment (8 in the game's: the largest power of two its data offset is a multiple of).
   - MSBT (little-endian): "MsgStdBn", u16 BOM, ..., u16 section count at 0xE, u32 file size at 0x12; sections {magic, u32
     size, 8 zero bytes, the body, 0xAB to 16}: LBL1 (u32 bucket count, {u32 count, u32 offset} a bucket, then each
     bucket's labels {u8 length, the name, u32 message index} in message order; a label's bucket is its hash, h * 0x492 +
     byte, modulo the count), TXT2 (u32 count, u32 offsets, the texts), ATR1 (u32 count, u32 size, the attributes). */
#include "mod_merge.h"
#ifndef HOOKSHOT_ENV_H   /* (env_value_off: the switches' one rule) */
#include "../gpu/vk/compat/hookshot_env.h"
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/types.h>
#define make_dir(p) mkdir(p, 0777)
#endif

void hos_log(const char *fmt, ...);
int64_t hos_now_ns(void);
uint8_t *hos_zs_read(const char *path, size_t *n, size_t limit);   /* zs.c */
int hos_zs_write(const char *path, const uint8_t *data, size_t n);

/* ---- one merge's memory (an arena, freed at its end), its strings and its first error */
typedef struct Chunk { struct Chunk *next; size_t used, cap, pad; } Chunk;   /* (the data follows: 32 bytes in, 16-aligned) */
typedef struct Str { const char *s; uint32_t len, kidx, sidx, kmark, smark; uint64_t h; } Str;   /* (one per text: interned) */
typedef struct {
    Chunk *chunks;
    Str **pool;
    size_t pool_cap, pool_n;
    uint32_t gen;   /* (the writer's marks) */
    int bad;
    char *why;
    size_t why_cap;
    int added, changed, labels, whole;   /* (what the merge did, for the log) */
} Ctx;

static int fail(Ctx *c, const char *fmt, ...) {
    if (!c->bad) {
        c->bad = 1;
        if (c->why && c->why_cap) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(c->why, c->why_cap, fmt, ap);
            va_end(ap);
        }
    }
    return 0;
}

static void *arena(Ctx *c, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!n) n = 16;
    if (!c->chunks || c->chunks->used + n > c->chunks->cap) {
        const size_t cap = n > (1u << 20) ? n : (1u << 20);
        Chunk *k = (Chunk *)malloc(sizeof *k + cap);
        if (!k) {
            fail(c, "out of memory");
            return NULL;
        }
        k->next = c->chunks, k->used = 0, k->cap = cap;
        c->chunks = k;
    }
    void *p = (uint8_t *)(c->chunks + 1) + c->chunks->used;
    c->chunks->used += n;
    memset(p, 0, n);
    return p;
}

/* a bigger copy of an arena array (the old one stays until the end) */
static void *arena_grow(Ctx *c, void *old, size_t old_bytes, size_t new_bytes) {
    void *p = arena(c, new_bytes);
    if (p && old_bytes) memcpy(p, old, old_bytes);
    return p;
}

static void ctx_free(Ctx *c) {
    while (c->chunks) {
        Chunk *k = c->chunks;
        c->chunks = k->next;
        free(k);
    }
    free(c->pool);
    c->pool = NULL;
}

static uint64_t hash_bytes(const void *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    return h;
}
static uint64_t mix(uint64_t h, uint64_t x) {
    h = (h ^ x) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 31);
}

/* the one Str for a text: equal texts are the same pointer in a merge, across all its files */
static Str *intern(Ctx *c, const char *s, size_t len) {
    if ((c->pool_n + 1) * 2 > c->pool_cap) {
        const size_t cap = c->pool_cap ? c->pool_cap * 2 : 4096;
        Str **t = (Str **)calloc(cap, sizeof *t);
        if (!t) {
            fail(c, "out of memory");
            return NULL;
        }
        for (size_t i = 0; i < c->pool_cap; i++)
            if (c->pool[i]) {
                size_t j = c->pool[i]->h & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = c->pool[i];
            }
        free(c->pool);
        c->pool = t, c->pool_cap = cap;
    }
    const uint64_t h = hash_bytes(s, len);
    for (size_t i = h & (c->pool_cap - 1);; i = (i + 1) & (c->pool_cap - 1)) {
        Str *e = c->pool[i];
        if (!e) {
            if (!(e = (Str *)arena(c, sizeof *e))) return NULL;
            e->s = s, e->len = (uint32_t)len, e->h = h;
            c->pool[i] = e;
            c->pool_n++;
            return e;
        }
        if (e->h == h && e->len == len && !memcmp(e->s, s, len)) return e;
    }
}
static int str_order(const Str *a, const Str *b) {   /* (by their bytes, as the writer sorts them) */
    const int r = memcmp(a->s, b->s, a->len < b->len ? a->len : b->len);
    return r ? r : (a->len > b->len) - (a->len < b->len);
}
static int str_order_q(const void *a, const void *b) { return str_order(*(Str *const *)a, *(Str *const *)b); }

/* ---- an output buffer (malloc'd: a result goes to the caller) */
typedef struct { uint8_t *p; size_t n, cap; int be, bad; } Buf;
static void buf_put(Buf *o, const void *s, size_t k) {
    if (o->bad) return;
    if (o->n + k > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 65536;
        while (cap < o->n + k) cap *= 2;
        uint8_t *p = (uint8_t *)realloc(o->p, cap);
        if (!p) {
            o->bad = 1;
            return;
        }
        o->p = p, o->cap = cap;
    }
    if (k) memcpy(o->p + o->n, s, k);
    o->n += k;
}
static void put_u(Buf *o, uint64_t v, int bytes) {   /* (in the buffer's byte order) */
    uint8_t b[8];
    for (int i = 0; i < bytes; i++) b[o->be ? bytes - 1 - i : i] = (uint8_t)(v >> (8 * i));
    buf_put(o, b, (size_t)bytes);
}
static void put_pad(Buf *o, size_t align, uint8_t fill) {
    while (o->n % align && !o->bad) buf_put(o, &fill, 1);
}
static void set_u(Buf *o, size_t at, uint64_t v, int bytes) {
    if (o->bad) return;
    for (int i = 0; i < bytes; i++) o->p[at + (size_t)(o->be ? bytes - 1 - i : i)] = (uint8_t)(v >> (8 * i));
}
static uint32_t rd16le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* ======== BYML */
enum { T_STR = 0xA0, T_BIN = 0xA1, T_ARR = 0xC0, T_DICT = 0xC1, T_TABLE = 0xC2, T_MAP32 = 0x20, T_MAP64 = 0x21, T_BOOL = 0xD0,
       T_INT = 0xD1, T_FLOAT = 0xD2, T_U32 = 0xD3, T_I64 = 0xD4, T_U64 = 0xD5, T_F64 = 0xD6, T_NULL = 0xFF };
static int is_container(unsigned t) { return t == T_ARR || t == T_DICT || t == T_MAP32 || t == T_MAP64; }
static int is_wide(unsigned t) { return t == T_BIN || t == T_I64 || t == T_U64 || t == T_F64; }

typedef struct Node Node;
typedef struct { uint32_t n; const uint8_t *p; } Bin;
typedef struct {
    uint8_t t;
    union { uint64_t q; Str *s; Node *c; Bin *b; } u;   /* (q: a number's bits, as the file has them) */
} Val;
struct Node {
    uint8_t t, hashed, busy;
    uint32_t n;
    Str **keys;     /* (a dictionary's, sorted by their bytes) */
    uint64_t *hk;   /* (a hash map's, sorted) */
    Val *v;
    uint64_t h;
    uint32_t cgen, vgen, off;   /* (the writer's) */
    Node *rep;                  /* (the writer's: the first container equal to this one) */
};
typedef struct { Node *root; int be; uint32_t version; } Doc;

static Node *node_new(Ctx *c, unsigned t, uint32_t n) {
    Node *d = (Node *)arena(c, sizeof *d);
    if (!d) return NULL;
    d->t = (uint8_t)t, d->n = n;
    d->v = (Val *)arena(c, sizeof *d->v * (n ? n : 1));
    if (t == T_DICT) d->keys = (Str **)arena(c, sizeof *d->keys * (n ? n : 1));
    if (t == T_MAP32 || t == T_MAP64) d->hk = (uint64_t *)arena(c, sizeof *d->hk * (n ? n : 1));
    return c->bad ? NULL : d;
}

static uint64_t node_hash(Node *d);
static uint64_t val_hash(const Val *v) {
    if (v->t == T_STR) return mix(v->t, v->u.s->h);
    if (is_container(v->t)) return node_hash(v->u.c);
    if (v->t == T_BIN) return mix(v->t, mix(v->u.b->n, hash_bytes(v->u.b->p, v->u.b->n)));
    return mix(v->t, v->u.q);
}
static uint64_t node_hash(Node *d) {
    if (d->hashed) return d->h;
    uint64_t h = mix(d->t, d->n);
    for (uint32_t i = 0; i < d->n; i++) {
        if (d->keys) h = mix(h, d->keys[i]->h);
        if (d->hk) h = mix(h, d->hk[i]);
        h = mix(h, val_hash(&d->v[i]));
    }
    d->h = h, d->hashed = 1;
    return h;
}
static int node_eq(Node *a, Node *b);
static int val_eq(const Val *a, const Val *b) {   /* (written as the same bytes) */
    if (a->t != b->t) return 0;
    if (a->t == T_STR) return a->u.s == b->u.s;
    if (is_container(a->t)) return node_eq(a->u.c, b->u.c);
    if (a->t == T_BIN) return a->u.b->n == b->u.b->n && !memcmp(a->u.b->p, b->u.b->p, a->u.b->n);
    return a->u.q == b->u.q;
}
static int node_eq(Node *a, Node *b) {
    if (a == b) return 1;
    if (a->t != b->t || a->n != b->n || node_hash(a) != node_hash(b)) return 0;
    for (uint32_t i = 0; i < a->n; i++) {
        if (a->keys && a->keys[i] != b->keys[i]) return 0;
        if (a->hk && a->hk[i] != b->hk[i]) return 0;
        if (!val_eq(&a->v[i], &b->v[i])) return 0;
    }
    return 1;
}

/* -- reading */
typedef struct {
    Ctx *c;
    const uint8_t *b;
    size_t n;
    int be;
    Str **keys, **strs;
    uint32_t nkeys, nstrs;
    uint32_t *memo_off;   /* (the containers read so far, by offset + 1: a container two values share is read once) */
    Node **memo_node;
    size_t memo_cap, memo_n;
} Reader;

static uint64_t rd(const Reader *r, size_t o, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) v |= (uint64_t)r->b[o + (size_t)(r->be ? bytes - 1 - i : i)] << (8 * i);
    return v;
}
static Node *memo_get(const Reader *r, uint32_t off) {
    if (!r->memo_cap) return NULL;
    for (size_t i = (off * 0x9E3779B1u) & (r->memo_cap - 1);; i = (i + 1) & (r->memo_cap - 1)) {
        if (!r->memo_off[i]) return NULL;
        if (r->memo_off[i] == off + 1) return r->memo_node[i];
    }
}
static int memo_put(Reader *r, uint32_t off, Node *d) {
    if ((r->memo_n + 1) * 2 > r->memo_cap) {
        const size_t cap = r->memo_cap ? r->memo_cap * 2 : 1024;
        uint32_t *ko = (uint32_t *)calloc(cap, sizeof *ko);
        Node **kn = (Node **)calloc(cap, sizeof *kn);
        if (!ko || !kn) {
            free(ko), free(kn);
            return fail(r->c, "out of memory");
        }
        for (size_t i = 0; i < r->memo_cap; i++)
            if (r->memo_off[i]) {
                size_t j = ((r->memo_off[i] - 1) * 0x9E3779B1u) & (cap - 1);
                while (ko[j]) j = (j + 1) & (cap - 1);
                ko[j] = r->memo_off[i], kn[j] = r->memo_node[i];
            }
        free(r->memo_off), free(r->memo_node);
        r->memo_off = ko, r->memo_node = kn, r->memo_cap = cap;
    }
    size_t i = (off * 0x9E3779B1u) & (r->memo_cap - 1);
    while (r->memo_off[i]) i = (i + 1) & (r->memo_cap - 1);
    r->memo_off[i] = off + 1, r->memo_node[i] = d;
    r->memo_n++;
    return 1;
}

static int read_table(Reader *r, uint32_t off, Str ***out, uint32_t *count) {
    *out = NULL, *count = 0;
    if (!off) return 1;
    if ((size_t)off + 4 > r->n || r->b[off] != T_TABLE) return fail(r->c, "BYML: no string table at 0x%x", off);
    const uint32_t k = (uint32_t)rd(r, off + 1, 3);
    if ((size_t)off + 4 + 4 * (size_t)k > r->n) return fail(r->c, "BYML: a string table past the end");
    Str **t = (Str **)arena(r->c, sizeof *t * (k ? k : 1));
    if (!t) return 0;
    for (uint32_t i = 0; i < k; i++) {
        const size_t s = off + (size_t)rd(r, off + 4 + 4 * (size_t)i, 4);
        const uint8_t *z = s < r->n ? (const uint8_t *)memchr(r->b + s, 0, r->n - s) : NULL;
        if (!z) return fail(r->c, "BYML: a string past the end");
        if (!(t[i] = intern(r->c, (const char *)r->b + s, (size_t)(z - (r->b + s))))) return 0;
    }
    *out = t, *count = k;
    return 1;
}

static Node *read_node(Reader *r, uint32_t off, int depth);
static int read_val(Reader *r, unsigned t, uint32_t raw, Val *out, int depth) {
    out->t = (uint8_t)t;
    switch (t) {
    case T_STR:
        if (raw >= r->nstrs) return fail(r->c, "BYML: string %u of %u", raw, r->nstrs);
        out->u.s = r->strs[raw];
        return 1;
    case T_ARR: case T_DICT: case T_MAP32: case T_MAP64:
        if (!(out->u.c = read_node(r, raw, depth + 1))) return 0;
        out->t = out->u.c->t;   /* (the container's own type, as written back) */
        return 1;
    case T_BOOL: case T_INT: case T_FLOAT: case T_U32: case T_NULL:
        out->u.q = raw;
        return 1;
    case T_I64: case T_U64: case T_F64:
        if ((size_t)raw + 8 > r->n) return fail(r->c, "BYML: a 64-bit value past the end");
        out->u.q = rd(r, raw, 8);
        return 1;
    case T_BIN: {
        if ((size_t)raw + 4 > r->n) return fail(r->c, "BYML: binary data past the end");
        const uint32_t k = (uint32_t)rd(r, raw, 4);
        if ((size_t)raw + 4 + k > r->n) return fail(r->c, "BYML: binary data past the end");
        Bin *bin = (Bin *)arena(r->c, sizeof *bin);
        if (!bin) return 0;
        bin->n = k, bin->p = r->b + raw + 4;
        out->u.b = bin;
        return 1;
    }
    default:
        return fail(r->c, "BYML: value type 0x%02x", t);
    }
}

static Node *read_node(Reader *r, uint32_t off, int depth) {
    if (depth > 64) return fail(r->c, "BYML: containers nested deeper than 64"), (Node *)NULL;
    Node *d = memo_get(r, off);
    if (d) return d->busy ? (fail(r->c, "BYML: a container holds itself"), (Node *)NULL) : d;
    if ((size_t)off + 4 > r->n) return fail(r->c, "BYML: a container past the end"), (Node *)NULL;
    const unsigned t = r->b[off];
    const uint32_t k = (uint32_t)rd(r, off + 1, 3);
    const size_t ksz = t == T_MAP64 ? 8 : 4;
    size_t need;
    if (t == T_ARR) need = 4 + (((size_t)k + 3) & ~(size_t)3) + 4 * (size_t)k;
    else if (t == T_DICT) need = 4 + 8 * (size_t)k;
    else if (t == T_MAP32 || t == T_MAP64) need = 4 + (size_t)k * (ksz + 4) + k;
    else return fail(r->c, "BYML: container type 0x%02x at 0x%x", t, off), (Node *)NULL;
    if (off + need > r->n) return fail(r->c, "BYML: a container past the end"), (Node *)NULL;
    if (!(d = node_new(r->c, t, k)) || !memo_put(r, off, d)) return NULL;
    d->busy = 1;
    for (uint32_t i = 0; i < k; i++) {
        unsigned vt;
        uint32_t raw;
        if (t == T_ARR) {
            vt = r->b[off + 4 + i];
            raw = (uint32_t)rd(r, off + 4 + (((size_t)k + 3) & ~(size_t)3) + 4 * (size_t)i, 4);
        } else if (t == T_DICT) {
            const size_t p = off + 4 + 8 * (size_t)i;
            const uint32_t key = (uint32_t)rd(r, p, 3);
            if (key >= r->nkeys) return fail(r->c, "BYML: key %u of %u", key, r->nkeys), (Node *)NULL;
            d->keys[i] = r->keys[key];
            vt = r->b[p + 3];
            raw = (uint32_t)rd(r, p + 4, 4);
        } else {
            const size_t p = off + 4 + (size_t)i * (ksz + 4);
            d->hk[i] = rd(r, p, (int)ksz);
            vt = r->b[off + 4 + (size_t)k * (ksz + 4) + i];
            raw = (uint32_t)rd(r, p + ksz, 4);
        }
        if (!read_val(r, vt, raw, &d->v[i], depth)) return NULL;
    }
    d->busy = 0;
    /* (the keys in order, as the writer puts them: a file written otherwise is sorted here, so equal containers compare equal) */
    for (uint32_t i = 1; i < k; i++)
        for (uint32_t j = i; j > 0 && (d->keys ? str_order(d->keys[j - 1], d->keys[j]) > 0 : d->hk && d->hk[j - 1] > d->hk[j]); j--) {
            const Val tv = d->v[j];
            d->v[j] = d->v[j - 1], d->v[j - 1] = tv;
            if (d->keys) {
                Str *ts = d->keys[j];
                d->keys[j] = d->keys[j - 1], d->keys[j - 1] = ts;
            } else {
                const uint64_t th = d->hk[j];
                d->hk[j] = d->hk[j - 1], d->hk[j - 1] = th;
            }
        }
    return d;
}

static int byml_read(Ctx *c, const uint8_t *b, size_t n, Doc *doc) {
    memset(doc, 0, sizeof *doc);
    if (n < 16 || !((b[0] == 'B' && b[1] == 'Y') || (b[0] == 'Y' && b[1] == 'B'))) return fail(c, "not a BYML file");
    Reader r = {0};
    r.c = c, r.b = b, r.n = n, r.be = b[0] == 'B';
    doc->be = r.be;
    doc->version = (uint32_t)rd(&r, 2, 2);
    const uint32_t ko = (uint32_t)rd(&r, 4, 4), so = (uint32_t)rd(&r, 8, 4), ro = (uint32_t)rd(&r, 12, 4);
    if (read_table(&r, ko, &r.keys, &r.nkeys) && read_table(&r, so, &r.strs, &r.nstrs) && ro) doc->root = read_node(&r, ro, 0);
    free(r.memo_off), free(r.memo_node);
    return !c->bad;
}

/* -- writing */
typedef struct { uint8_t t; uint64_t q; const Bin *b; uint64_t h; uint32_t off; } Wide;
typedef struct {
    Ctx *c;
    Buf o;
    uint32_t g;
    Str **keys, **strs;
    size_t nkeys, ckeys, nstrs, cstrs;
    Node **order;
    size_t norder, corder;
    Node **reps;   /* (the containers written, by their hash: an equal one is written once) */
    size_t reps_cap, reps_n;
    Wide *wides;   /* (the 64-bit values and binary data, each once, in the order met) */
    size_t nwides, cwides;
    int32_t *widx;
    size_t widx_cap;
} Writer;

#define PUSH(w, arr, n, cap, x)                                                                  \
    do {                                                                                         \
        if ((n) == (cap)) {                                                                      \
            const size_t nc_ = (cap) ? (cap) * 2 : 64;                                           \
            void *np_ = realloc((arr), nc_ * sizeof *(arr));                                     \
            if (!np_) {                                                                          \
                (w)->o.bad = 1;                                                                  \
                break;                                                                           \
            }                                                                                    \
            (arr) = np_, (cap) = nc_;                                                            \
        }                                                                                        \
        (arr)[(n)++] = (x);                                                                      \
    } while (0)

static void collect(Writer *w, Node *d) {
    if (d->cgen == w->g) return;
    d->cgen = w->g;
    for (uint32_t i = 0; i < d->n; i++) {
        if (d->keys && d->keys[i]->kmark != w->g) {
            d->keys[i]->kmark = w->g;
            PUSH(w, w->keys, w->nkeys, w->ckeys, d->keys[i]);
        }
        const Val *v = &d->v[i];
        if (v->t == T_STR && v->u.s->smark != w->g) {
            v->u.s->smark = w->g;
            PUSH(w, w->strs, w->nstrs, w->cstrs, v->u.s);
        } else if (is_container(v->t)) {
            collect(w, v->u.c);
        }
    }
}

static uint64_t wide_hash(const Val *v) {
    return v->t == T_BIN ? mix(v->t, mix(v->u.b->n, hash_bytes(v->u.b->p, v->u.b->n))) : mix(v->t, v->u.q);
}
static int wide_eq(const Wide *e, const Val *v) {
    if (e->t != v->t) return 0;
    return v->t == T_BIN ? e->b->n == v->u.b->n && !memcmp(e->b->p, v->u.b->p, v->u.b->n) : e->q == v->u.q;
}
static Wide *wide_find(Writer *w, const Val *v, uint64_t h) {
    if (!w->widx_cap) return NULL;
    for (size_t i = h & (w->widx_cap - 1);; i = (i + 1) & (w->widx_cap - 1)) {
        if (w->widx[i] < 0) return NULL;
        Wide *e = &w->wides[w->widx[i]];
        if (e->h == h && wide_eq(e, v)) return e;
    }
}
static void wide_add(Writer *w, const Val *v) {
    const uint64_t h = wide_hash(v);
    if (wide_find(w, v, h)) return;
    if ((w->nwides + 1) * 2 > w->widx_cap) {
        const size_t cap = w->widx_cap ? w->widx_cap * 2 : 1024;
        int32_t *t = (int32_t *)malloc(cap * sizeof *t);
        if (!t) {
            w->o.bad = 1;
            return;
        }
        memset(t, 0xff, cap * sizeof *t);
        for (size_t i = 0; i < w->nwides; i++) {
            size_t j = w->wides[i].h & (cap - 1);
            while (t[j] >= 0) j = (j + 1) & (cap - 1);
            t[j] = (int32_t)i;
        }
        free(w->widx);
        w->widx = t, w->widx_cap = cap;
    }
    const Wide e = {v->t, v->t == T_BIN ? 0 : v->u.q, v->t == T_BIN ? v->u.b : NULL, h, 0};
    const size_t at = w->nwides;
    PUSH(w, w->wides, w->nwides, w->cwides, e);
    if (w->o.bad) return;
    size_t j = h & (w->widx_cap - 1);
    while (w->widx[j] >= 0) j = (j + 1) & (w->widx_cap - 1);
    w->widx[j] = (int32_t)at;
}

/* the containers in the order written: depth first, each content once (byml7.py visit) */
static void visit(Writer *w, Node *d) {
    if (d->vgen == w->g) return;
    d->vgen = w->g;
    const uint64_t h = node_hash(d);
    if (w->reps_cap) {
        for (size_t i = h & (w->reps_cap - 1); w->reps[i]; i = (i + 1) & (w->reps_cap - 1))
            if (node_hash(w->reps[i]) == h && node_eq(w->reps[i], d)) {
                d->rep = w->reps[i];
                return;
            }
    }
    if ((w->reps_n + 1) * 2 > w->reps_cap) {
        const size_t cap = w->reps_cap ? w->reps_cap * 2 : 4096;
        Node **t = (Node **)calloc(cap, sizeof *t);
        if (!t) {
            w->o.bad = 1;
            return;
        }
        for (size_t i = 0; i < w->reps_cap; i++)
            if (w->reps[i]) {
                size_t j = w->reps[i]->h & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = w->reps[i];
            }
        free(w->reps);
        w->reps = t, w->reps_cap = cap;
    }
    size_t i = h & (w->reps_cap - 1);
    while (w->reps[i]) i = (i + 1) & (w->reps_cap - 1);
    w->reps[i] = d, w->reps_n++;
    d->rep = d;
    PUSH(w, w->order, w->norder, w->corder, d);
    for (uint32_t k = 0; k < d->n && !w->o.bad; k++) {
        if (is_container(d->v[k].t)) visit(w, d->v[k].u.c);
        else if (is_wide(d->v[k].t)) wide_add(w, &d->v[k]);
    }
}

static size_t put_table(Writer *w, Str **items, size_t n) {
    if (!n) return 0;
    const size_t start = w->o.n;
    put_u(&w->o, T_TABLE, 1);
    put_u(&w->o, n, 3);
    size_t pos = 4 + 4 * (n + 1);
    for (size_t i = 0; i < n; i++) put_u(&w->o, pos, 4), pos += items[i]->len + 1;
    put_u(&w->o, pos, 4);
    for (size_t i = 0; i < n; i++) buf_put(&w->o, items[i]->s, items[i]->len), buf_put(&w->o, "", 1);
    put_pad(&w->o, 4, 0);
    return start;
}

static uint32_t raw_of(Writer *w, const Val *v) {
    if (is_container(v->t)) return v->u.c->rep->off;
    if (is_wide(v->t)) {
        const Wide *e = wide_find(w, v, wide_hash(v));
        return e ? e->off : 0;
    }
    if (v->t == T_STR) return v->u.s->sidx;
    if (v->t == T_NULL) return 0;
    return (uint32_t)v->u.q;
}
static size_t node_size(const Node *d) {
    if (d->t == T_ARR) return 4 + (((size_t)d->n + 3) & ~(size_t)3) + 4 * (size_t)d->n;
    if (d->t == T_DICT) return 4 + 8 * (size_t)d->n;
    return 4 + (size_t)d->n * (d->t == T_MAP64 ? 12 : 8) + (((size_t)d->n + 3) & ~(size_t)3);
}

static uint8_t *byml_write(Ctx *c, const Doc *doc, size_t *out_n) {
    static uint32_t gens;   /* (the marks of each write: one start's merges run on one thread) */
    Writer w = {0};
    w.c = c, w.o.be = doc->be, w.g = ++gens;
    if (doc->root) collect(&w, doc->root);
    if (w.nkeys) qsort(w.keys, w.nkeys, sizeof *w.keys, str_order_q);
    if (w.nstrs) qsort(w.strs, w.nstrs, sizeof *w.strs, str_order_q);
    for (size_t i = 0; i < w.nkeys; i++) w.keys[i]->kidx = (uint32_t)i;
    for (size_t i = 0; i < w.nstrs; i++) w.strs[i]->sidx = (uint32_t)i;
    static const uint8_t zero16[16];
    buf_put(&w.o, zero16, 16);
    const size_t ko = put_table(&w, w.keys, w.nkeys), so = put_table(&w, w.strs, w.nstrs);
    if (doc->root) visit(&w, doc->root);
    for (size_t i = 0; i < w.nwides; i++) {
        Wide *e = &w.wides[i];
        e->off = (uint32_t)w.o.n;
        if (e->t == T_BIN) {
            put_u(&w.o, e->b->n, 4);
            buf_put(&w.o, e->b->p, e->b->n);
            put_pad(&w.o, 4, 0);
        } else {
            put_u(&w.o, e->q, 8);
        }
    }
    size_t pos = w.o.n;
    const size_t ro = doc->root ? pos : 0;
    for (size_t i = 0; i < w.norder; i++) w.order[i]->off = (uint32_t)pos, pos += node_size(w.order[i]);
    if (pos > 0xFFFFFFFFu) w.o.bad = 1;
    for (size_t i = 0; i < w.norder && !w.o.bad; i++) {
        const Node *d = w.order[i];
        put_u(&w.o, d->t, 1);
        put_u(&w.o, d->n, 3);
        if (d->t == T_ARR) {
            for (uint32_t k = 0; k < d->n; k++) put_u(&w.o, d->v[k].t, 1);
            put_pad(&w.o, 4, 0);
            for (uint32_t k = 0; k < d->n; k++) put_u(&w.o, raw_of(&w, &d->v[k]), 4);
        } else if (d->t == T_DICT) {
            for (uint32_t k = 0; k < d->n; k++) {
                put_u(&w.o, d->keys[k]->kidx, 3);
                put_u(&w.o, d->v[k].t, 1);
                put_u(&w.o, raw_of(&w, &d->v[k]), 4);
            }
        } else {
            for (uint32_t k = 0; k < d->n; k++) {
                put_u(&w.o, d->hk[k], d->t == T_MAP64 ? 8 : 4);
                put_u(&w.o, raw_of(&w, &d->v[k]), 4);
            }
            for (uint32_t k = 0; k < d->n; k++) put_u(&w.o, d->v[k].t, 1);
            put_pad(&w.o, 4, 0);
        }
    }
    if (!w.o.bad) {
        w.o.p[0] = doc->be ? 'B' : 'Y', w.o.p[1] = doc->be ? 'Y' : 'B';
        set_u(&w.o, 2, doc->version, 2);
        set_u(&w.o, 4, ko, 4);
        set_u(&w.o, 8, so, 4);
        set_u(&w.o, 12, ro, 4);
    }
    free(w.keys), free(w.strs), free(w.order), free(w.reps), free(w.wides), free(w.widx);
    if (w.o.bad) {
        free(w.o.p);
        fail(c, "out of memory writing BYML");
        return NULL;
    }
    *out_n = w.o.n;
    return w.o.p;
}

/* -- the GameData list's merge */
static Val *dict_get(const Node *d, const Str *k) {
    if (!d || d->t != T_DICT) return NULL;
    for (uint32_t i = 0; i < d->n; i++)
        if (d->keys[i] == k) return &d->v[i];
    return NULL;
}

/* the keys of the dictionaries, each once, sorted */
static Str **union_keys(Ctx *c, Node *const *dicts, int k, uint32_t *out_n) {
    size_t total = 0;
    for (int i = 0; i < k; i++) total += dicts[i] ? dicts[i]->n : 0;
    Str **all = (Str **)arena(c, sizeof *all * (total ? total : 1));
    if (!all) return NULL;
    size_t n = 0;
    for (int i = 0; i < k; i++)
        for (uint32_t j = 0; dicts[i] && j < dicts[i]->n; j++) all[n++] = dicts[i]->keys[j];
    if (n) qsort(all, n, sizeof *all, str_order_q);
    size_t u = 0;
    for (size_t i = 0; i < n; i++)
        if (!u || all[u - 1] != all[i]) all[u++] = all[i];
    *out_n = (uint32_t)u;
    return all;
}

static int entry_hash(const Node *e, const Str *hash_key, uint64_t *h) {
    const Val *v = e->t == T_DICT ? dict_get(e, hash_key) : NULL;
    if (!v || !(v->t == T_INT || v->t == T_U32 || v->t == T_I64 || v->t == T_U64)) return 0;
    *h = v->u.q;
    return 1;
}
static int entry_array(const Val *v, const Str *hash_key) {   /* (an array of dictionaries that each have a Hash) */
    uint64_t h;
    if (v->t != T_ARR) return 0;
    for (uint32_t i = 0; i < v->u.c->n; i++)
        if (v->u.c->v[i].t != T_DICT || !entry_hash(v->u.c->v[i].u.c, hash_key, &h)) return 0;
    return 1;
}

/* a map of hash -> index (open addressing, int32 values, -1 empty) */
typedef struct { uint64_t *k; int32_t *v; size_t cap; } HashIdx;
static int hidx_init(Ctx *c, HashIdx *m, size_t n) {
    m->cap = 16;
    while (m->cap < n * 2 + 2) m->cap *= 2;
    m->k = (uint64_t *)arena(c, sizeof *m->k * m->cap);
    m->v = (int32_t *)arena(c, sizeof *m->v * m->cap);
    if (!m->k || !m->v) return 0;
    memset(m->v, 0xff, sizeof *m->v * m->cap);
    return 1;
}
static int32_t *hidx_slot(HashIdx *m, uint64_t h) {   /* (the value for h, -1 when it has none: set it to add it) */
    for (size_t i = mix(0, h) & (m->cap - 1);; i = (i + 1) & (m->cap - 1))
        if (m->v[i] < 0 || m->k[i] == h) {
            m->k[i] = h;
            return &m->v[i];
        }
}

/* one Data.<Type> array: the game's (or none) with the mods' arrays applied */
static Node *merge_entries(Ctx *c, Node *base, Node *const *mods, int k, const Str *hash_key) {
    const uint32_t nb = base ? base->n : 0;
    size_t total = 0;
    for (int i = 0; i < k; i++) total += mods[i]->n;
    uint64_t *bh = (uint64_t *)arena(c, sizeof *bh * (nb ? nb : 1));
    Val *res = (Val *)arena(c, sizeof *res * (nb ? nb : 1));
    uint8_t *replaced = (uint8_t *)arena(c, nb ? nb : 1);
    Val *add = (Val *)arena(c, sizeof *add * (total ? total : 1));
    uint64_t *addh = (uint64_t *)arena(c, sizeof *addh * (total ? total : 1));
    HashIdx bi, ai;
    if (!bh || !res || !replaced || !add || !addh || !hidx_init(c, &bi, nb) || !hidx_init(c, &ai, total)) return NULL;
    int sorted = 1;
    for (uint32_t i = 0; i < nb; i++) {
        entry_hash(base->v[i].u.c, hash_key, &bh[i]);
        res[i] = base->v[i];
        int32_t *s = hidx_slot(&bi, bh[i]);
        if (*s < 0) *s = (int32_t)i;   /* (the first of the game's entries with a hash) */
        if (i && bh[i] < bh[i - 1]) sorted = 0;
    }
    uint32_t nadd = 0, nrep = 0;
    for (int m = 0; m < k; m++)
        for (uint32_t i = 0; i < mods[m]->n; i++) {
            const Val *e = &mods[m]->v[i];
            uint64_t h = 0;
            entry_hash(e->u.c, hash_key, &h);
            int32_t *b = hidx_slot(&bi, h);
            if (*b >= 0) {   /* (the game has it: taken where it differs from the game's, a later mod over an earlier) */
                if (!node_eq(e->u.c, base->v[*b].u.c)) {
                    nrep += !replaced[*b];
                    replaced[*b] = 1, res[*b] = *e;
                }
                continue;
            }
            *b = -1;   /* (hidx_slot claimed the slot: give it back) */
            int32_t *a = hidx_slot(&ai, h);
            if (*a >= 0) {
                add[*a] = *e;
            } else {
                *a = (int32_t)nadd;
                add[nadd] = *e, addh[nadd++] = h;
            }
        }
    c->added += (int)nadd, c->changed += (int)nrep;
    if (!nadd && !nrep) return base ? base : k ? mods[k - 1] : NULL;
    Node *out = node_new(c, T_ARR, nb + nadd);
    if (!out) return NULL;
    if (sorted) {   /* (the game's array sorted by hash: the added entries in their places, stable) */
        for (uint32_t i = 1; i < nadd; i++)
            for (uint32_t j = i; j > 0 && addh[j - 1] > addh[j]; j--) {
                const Val tv = add[j];
                const uint64_t th = addh[j];
                add[j] = add[j - 1], addh[j] = addh[j - 1];
                add[j - 1] = tv, addh[j - 1] = th;
            }
        for (uint32_t i = 0, j = 0, o = 0; o < nb + nadd; o++)
            out->v[o] = j < nadd && (i >= nb || addh[j] < bh[i]) ? add[j++] : res[i++];
    } else {
        for (uint32_t i = 0; i < nb; i++) out->v[i] = res[i];
        for (uint32_t j = 0; j < nadd; j++) out->v[nb + j] = add[j];
    }
    return out;
}

/* a key that is not merged entry by entry: the last mod's value where it differs from the game's */
static const Val *last_differing(const Val *game, const Val *const *mods, int k) {
    const Val *v = game;
    for (int i = 0; i < k; i++)
        if (mods[i] && (!game || !val_eq(mods[i], game))) v = mods[i];
    return v;
}

static Node *merge_dict(Ctx *c, Node *game, Node *const *mods, int k, int depth) {
    Node **all = (Node **)arena(c, sizeof *all * (size_t)(k + 1));
    const Val **mv = (const Val **)arena(c, sizeof *mv * (size_t)(k ? k : 1));
    Node **arrs = (Node **)arena(c, sizeof *arrs * (size_t)(k ? k : 1));
    if (!all || !mv || !arrs) return NULL;
    all[0] = game;
    for (int i = 0; i < k; i++) all[i + 1] = mods[i];
    uint32_t nk = 0;
    Str **keys = union_keys(c, all, k + 1, &nk);
    Node *out = keys ? node_new(c, T_DICT, nk) : NULL;
    const Str *hash_key = intern(c, "Hash", 4), *data_key = intern(c, "Data", 4);
    if (!out || !hash_key || !data_key) return NULL;
    for (uint32_t i = 0; i < nk; i++) {
        const Val *gv = dict_get(game, keys[i]);
        int dicts = gv && gv->t == T_DICT, entries = !gv || entry_array(gv, hash_key), present = 0;
        for (int m = 0; m < k; m++) {
            mv[m] = dict_get(mods[m], keys[i]);
            if (!mv[m]) continue;
            dicts &= mv[m]->t == T_DICT, entries &= entry_array(mv[m], hash_key);
            if (entries) arrs[present] = mv[m]->u.c;
            present++;
        }
        out->keys[i] = keys[i];
        if (!depth && keys[i] == data_key && dicts) {   /* (Data: each type's array) */
            Node **sub = (Node **)arena(c, sizeof *sub * (size_t)(k ? k : 1));
            int ns = 0;
            for (int m = 0; sub && m < k; m++)
                if (mv[m]) sub[ns++] = mv[m]->u.c;
            out->v[i].t = T_DICT;
            if (!sub || !(out->v[i].u.c = merge_dict(c, gv->u.c, sub, ns, depth + 1))) return NULL;
        } else if (depth && entries) {   /* (Data.<Type>: entries by Hash) */
            out->v[i].t = T_ARR;
            if (!(out->v[i].u.c = merge_entries(c, gv ? gv->u.c : NULL, arrs, present, hash_key))) return NULL;
        } else {
            out->v[i] = *last_differing(gv, mv, k);
        }
    }
    return out;
}

uint8_t *hos_merge_gamedata(const uint8_t *game, size_t game_n, const uint8_t *const *mods, const size_t *mods_n, int n,
                            size_t *out_n, char *why, size_t why_cap) {
    Ctx c = {0};
    c.why = why, c.why_cap = why_cap;
    uint8_t *out = NULL;
    Doc g;
    Doc *md = (Doc *)arena(&c, sizeof *md * (size_t)(n ? n : 1));
    Node **roots = (Node **)arena(&c, sizeof *roots * (size_t)(n ? n : 1));
    if (md && roots && byml_read(&c, game, game_n, &g)) {
        if (!g.root || g.root->t != T_DICT || !dict_get(g.root, intern(&c, "Data", 4))) fail(&c, "the game's file is not a GameData list");
        for (int i = 0; i < n && !c.bad; i++) {
            if (!byml_read(&c, mods[i], mods_n[i], &md[i])) {
                char was[200];
                snprintf(was, sizeof was, "%s", why ? why : "");
                c.bad = 0;
                fail(&c, "mod %d: %s", i + 1, was);
            } else if (!md[i].root || md[i].root->t != T_DICT) {
                fail(&c, "mod %d: not a GameData list", i + 1);
            }
            roots[i] = md[i].root;
        }
        Doc r = g;
        if (!c.bad && (r.root = merge_dict(&c, g.root, roots, n, 0)) != NULL) out = byml_write(&c, &r, out_n);
    }
    if (why && c.bad && !why[0]) snprintf(why, why_cap, "cannot be read");
    ctx_free(&c);
    return c.bad ? (free(out), (uint8_t *)NULL) : out;
}

uint8_t *hos_byml_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap) {
    Ctx c = {0};
    c.why = why, c.why_cap = why_cap;
    Doc d;
    uint8_t *out = byml_read(&c, b, n, &d) ? byml_write(&c, &d, out_n) : NULL;
    ctx_free(&c);
    return out;
}

/* ======== MSBT */
typedef struct { const uint8_t *label, *text, *attr; uint32_t llen, tn; } Msg;
typedef struct {
    uint8_t head[0x20];
    uint32_t buckets, atr_size;
    int atr;
    char order[3];   /* (the sections in the file's order: L, T, A) */
    int nsec;
    Msg *m;
    uint32_t n, cap;
} Msbt;

static int msbt_read(Ctx *c, const uint8_t *b, size_t n, Msbt *m) {
    memset(m, 0, sizeof *m);
    if (n < 0x20 || memcmp(b, "MsgStdBn", 8) || rd16le(b + 8) != 0xFEFF) return fail(c, "not a little-endian MSBT");
    memcpy(m->head, b, 0x20);
    const uint8_t *lbl = NULL, *txt = NULL, *atr = NULL;
    size_t lbl_n = 0, txt_n = 0, atr_n = 0;
    for (size_t off = 0x20; off + 16 <= n;) {
        const size_t sz = rd32le(b + off + 4);
        if (sz > n - off - 16) return fail(c, "an MSBT section past the end");
        const uint8_t *body = b + off + 16;
        char kind;
        if (!memcmp(b + off, "LBL1", 4) && !lbl) lbl = body, lbl_n = sz, kind = 'L';
        else if (!memcmp(b + off, "TXT2", 4) && !txt) txt = body, txt_n = sz, kind = 'T';
        else if (!memcmp(b + off, "ATR1", 4) && !atr) atr = body, atr_n = sz, kind = 'A';
        else return fail(c, "MSBT section %.4s", (const char *)b + off);
        m->order[m->nsec++] = kind;
        off += 16 + ((sz + 15) & ~(size_t)15);
    }
    if (!lbl || !txt || txt_n < 4 || lbl_n < 4) return fail(c, "an MSBT without labels or texts");
    const uint32_t cnt = rd32le(txt);
    if (4 + 4 * (size_t)cnt > txt_n) return fail(c, "MSBT texts past the end");
    m->cap = cnt ? cnt : 1;
    if (!(m->m = (Msg *)arena(c, sizeof *m->m * m->cap))) return 0;
    m->n = cnt;
    for (uint32_t i = 0; i < cnt; i++) {
        const size_t s = rd32le(txt + 4 + 4 * (size_t)i), e = i + 1 < cnt ? rd32le(txt + 8 + 4 * (size_t)i) : txt_n;
        if (s > e || e > txt_n) return fail(c, "MSBT text %u out of place", i);
        m->m[i].text = txt + s, m->m[i].tn = (uint32_t)(e - s);
    }
    if (atr) {   /* (fixed-size attributes only: one with strings after them is not merged) */
        if (atr_n < 8 || rd32le(atr) != cnt || 8 + (size_t)cnt * rd32le(atr + 4) != atr_n) return fail(c, "MSBT attributes with strings");
        m->atr = 1, m->atr_size = rd32le(atr + 4);
        for (uint32_t i = 0; i < cnt; i++) m->m[i].attr = atr + 8 + (size_t)i * m->atr_size;
    }
    m->buckets = rd32le(lbl);
    if (!m->buckets) return fail(c, "MSBT with no label buckets");   /* (a label added to it would have none to go in) */
    if (4 + 8 * (size_t)m->buckets > lbl_n) return fail(c, "MSBT label buckets past the end");
    for (uint32_t g = 0; g < m->buckets; g++) {
        const uint32_t k = rd32le(lbl + 4 + 8 * (size_t)g);
        size_t p = rd32le(lbl + 8 + 8 * (size_t)g);
        for (uint32_t j = 0; j < k; j++) {
            if (p + 1 > lbl_n || p + 1 + lbl[p] + 4 > lbl_n) return fail(c, "an MSBT label past the end");
            const uint32_t len = lbl[p], idx = rd32le(lbl + p + 1 + len);
            if (idx >= cnt || m->m[idx].label) return fail(c, "MSBT label for message %u", idx);
            m->m[idx].label = lbl + p + 1, m->m[idx].llen = len;
            p += 1 + len + 4;
        }
    }
    for (uint32_t i = 0; i < cnt; i++)
        if (!m->m[i].label) return fail(c, "MSBT message %u has no label", i);
    return 1;
}

static void msbt_section(Buf *o, const char *magic, const Buf *body) {
    static const uint8_t zero8[8];
    buf_put(o, magic, 4);
    put_u(o, body->n, 4);
    buf_put(o, zero8, 8);
    buf_put(o, body->p, body->n);
    put_pad(o, 16, 0xAB);
}

static uint8_t *msbt_write(Ctx *c, const Msbt *m, size_t *out_n) {
    Buf o = {0}, s = {0};
    uint32_t *bucket = (uint32_t *)arena(c, sizeof *bucket * (m->n ? m->n : 1));
    uint32_t *count = (uint32_t *)arena(c, sizeof *count * ((size_t)m->buckets + 1));
    uint32_t *at = (uint32_t *)arena(c, sizeof *at * ((size_t)m->buckets + 1));
    uint32_t *sorted = (uint32_t *)arena(c, sizeof *sorted * (m->n ? m->n : 1));
    if (!bucket || !count || !at || !sorted) return NULL;
    for (uint32_t i = 0; i < m->n; i++) {
        uint32_t h = 0;
        for (uint32_t j = 0; j < m->m[i].llen; j++) h = h * 0x492u + m->m[i].label[j];
        bucket[i] = h % m->buckets;
        count[bucket[i]]++;
    }
    for (uint32_t g = 0, k = 0; g < m->buckets; g++) at[g] = k, k += count[g];
    for (uint32_t i = 0; i < m->n; i++) sorted[at[bucket[i]]++] = i;   /* (by bucket, each in message order) */
    buf_put(&o, m->head, 0x20);
    for (int sec = 0; sec < m->nsec; sec++) {
        s.n = 0;
        if (m->order[sec] == 'L') {
            put_u(&s, m->buckets, 4);
            size_t pos = 4 + 8 * (size_t)m->buckets;
            for (uint32_t g = 0, k = 0; g < m->buckets; g++) {
                put_u(&s, count[g], 4), put_u(&s, pos, 4);
                for (uint32_t j = 0; j < count[g]; j++, k++) pos += 1 + m->m[sorted[k]].llen + 4;
            }
            for (uint32_t k = 0; k < m->n; k++) {
                const Msg *e = &m->m[sorted[k]];
                put_u(&s, e->llen, 1);
                buf_put(&s, e->label, e->llen);
                put_u(&s, sorted[k], 4);
            }
            msbt_section(&o, "LBL1", &s);
        } else if (m->order[sec] == 'T') {
            put_u(&s, m->n, 4);
            size_t pos = 4 + 4 * (size_t)m->n;
            for (uint32_t i = 0; i < m->n; i++) put_u(&s, pos, 4), pos += m->m[i].tn;
            for (uint32_t i = 0; i < m->n; i++) buf_put(&s, m->m[i].text, m->m[i].tn);
            msbt_section(&o, "TXT2", &s);
        } else {
            put_u(&s, m->n, 4), put_u(&s, m->atr_size, 4);
            for (uint32_t i = 0; i < m->n; i++) buf_put(&s, m->m[i].attr, m->atr_size);
            msbt_section(&o, "ATR1", &s);
        }
    }
    free(s.p);
    set_u(&o, 0x0E, (uint64_t)m->nsec, 2);
    set_u(&o, 0x12, o.n, 4);
    if (o.bad || s.bad) {
        free(o.p);
        fail(c, "out of memory writing MSBT");
        return NULL;
    }
    *out_n = o.n;
    return o.p;
}

static int32_t msbt_find(const Msbt *m, const Msg *e) {
    for (uint32_t i = 0; i < m->n; i++)
        if (m->m[i].llen == e->llen && !memcmp(m->m[i].label, e->label, e->llen)) return (int32_t)i;
    return -1;
}
static int msg_same(const Msbt *a, const Msg *x, const Msbt *b, const Msg *y) {
    if (x->tn != y->tn || memcmp(x->text, y->text, x->tn)) return 0;
    if (a->atr && b->atr && a->atr_size == b->atr_size && memcmp(x->attr, y->attr, a->atr_size)) return 0;
    return 1;
}
/* a label set in m: its text (and its attributes where both have them alike) replaced, or the message added */
static int msbt_set(Ctx *c, Msbt *m, const Msbt *from, const Msg *e) {
    const int32_t i = msbt_find(m, e);
    Msg *d;
    if (i >= 0) {
        d = &m->m[i];
    } else {
        if (m->n == m->cap) {
            Msg *t = (Msg *)arena_grow(c, m->m, sizeof *m->m * m->n, sizeof *m->m * (size_t)m->cap * 2);
            if (!t) return 0;
            m->m = t, m->cap *= 2;
        }
        d = &m->m[m->n++];
        d->label = e->label, d->llen = e->llen;
        if (m->atr && !(d->attr = (const uint8_t *)arena(c, m->atr_size ? m->atr_size : 1))) return 0;   /* (zeros) */
    }
    d->text = e->text, d->tn = e->tn;
    if (m->atr && from->atr && from->atr_size == m->atr_size) d->attr = e->attr;
    return 1;
}

uint8_t *hos_msbt_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap) {
    Ctx c = {0};
    c.why = why, c.why_cap = why_cap;
    Msbt m;
    uint8_t *out = msbt_read(&c, b, n, &m) ? msbt_write(&c, &m, out_n) : NULL;
    ctx_free(&c);
    return out;
}

/* ======== SARC */
typedef struct { const uint8_t *name, *p; uint32_t nlen, hash; size_t n; Msbt *msbt; int parsed, dirty; } SFile;
typedef struct { uint32_t key, align, version; SFile *f; uint32_t n, cap; } Sarc;

static uint32_t sarc_hash(const uint8_t *s, uint32_t n, uint32_t key) {
    uint32_t h = 0;
    for (uint32_t i = 0; i < n; i++) h = h * key + (uint32_t)(int32_t)(signed char)s[i];
    return h;
}

static int sarc_read(Ctx *c, const uint8_t *b, size_t n, Sarc *s) {
    memset(s, 0, sizeof *s);
    if (n < 0x20 || memcmp(b, "SARC", 4) || rd16le(b + 6) != 0xFEFF) return fail(c, "not a little-endian SARC");
    const size_t hs = rd16le(b + 4), data = rd32le(b + 12);
    s->version = rd16le(b + 16);
    if (hs + 12 > n || memcmp(b + hs, "SFAT", 4) || data > n) return fail(c, "SARC: no file table");
    const uint32_t count = rd16le(b + hs + 6);
    s->key = rd32le(b + hs + 8);
    const size_t nodes = hs + rd16le(b + hs + 4), sfnt = nodes + 16 * (size_t)count;
    if (sfnt + 8 > n || memcmp(b + sfnt, "SFNT", 4)) return fail(c, "SARC: no name table");
    const size_t names = sfnt + rd16le(b + sfnt + 4);
    s->align = 4;   /* (the files' alignment: what the data offset is a multiple of, 4 to 128) */
    while (s->align < 128 && data % (s->align * 2) == 0) s->align *= 2;
    s->cap = count ? count : 1;
    if (!(s->f = (SFile *)arena(c, sizeof *s->f * s->cap))) return 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = b + nodes + 16 * (size_t)i;
        const uint32_t attr = rd32le(e + 4), lo = rd32le(e + 8), hi = rd32le(e + 12);
        if (!(attr >> 24)) return fail(c, "SARC: a file without a name");
        const size_t at = names + (size_t)(attr & 0xFFFF) * 4;
        const uint8_t *z = at < data ? (const uint8_t *)memchr(b + at, 0, data - at) : NULL;
        if (!z || lo > hi || hi > n - data) return fail(c, "SARC: file %u out of place", i);
        SFile *f = &s->f[s->n++];
        f->name = b + at, f->nlen = (uint32_t)(z - (b + at)), f->hash = rd32le(e);
        f->p = b + data + lo, f->n = hi - lo;
    }
    return 1;
}

static int sfile_order(const void *a, const void *b) {
    const SFile *x = (const SFile *)a, *y = (const SFile *)b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    const int r = memcmp(x->name, y->name, x->nlen < y->nlen ? x->nlen : y->nlen);
    return r ? r : (x->nlen > y->nlen) - (x->nlen < y->nlen);
}

static uint8_t *sarc_write(Ctx *c, Sarc *s, size_t *out_n) {
    for (uint32_t i = 0; i < s->n; i++) s->f[i].hash = sarc_hash(s->f[i].name, s->f[i].nlen, s->key);
    if (s->n) qsort(s->f, s->n, sizeof *s->f, sfile_order);
    Buf o = {0};
    buf_put(&o, "SARC", 4);
    put_u(&o, 0x14, 2), put_u(&o, 0xFEFF, 2), put_u(&o, 0, 4), put_u(&o, 0, 4), put_u(&o, s->version, 2), put_u(&o, 0, 2);
    buf_put(&o, "SFAT", 4);
    put_u(&o, 0xC, 2), put_u(&o, s->n, 2), put_u(&o, s->key, 4);
    size_t name_at = 0, data_at = 0;
    for (uint32_t i = 0; i < s->n; i++) {
        if (name_at / 4 > 0xFFFF) {
            free(o.p);
            fail(c, "SARC: names past what the table can point at");
            return NULL;
        }
        put_u(&o, s->f[i].hash, 4), put_u(&o, 0x01000000u | (uint32_t)(name_at / 4), 4);
        data_at = (data_at + s->align - 1) / s->align * s->align;
        put_u(&o, data_at, 4), put_u(&o, data_at + s->f[i].n, 4);
        data_at += s->f[i].n;
        name_at += (s->f[i].nlen + 1 + 3) & ~(size_t)3;
    }
    buf_put(&o, "SFNT", 4);
    put_u(&o, 8, 2), put_u(&o, 0, 2);
    for (uint32_t i = 0; i < s->n; i++) {
        buf_put(&o, s->f[i].name, s->f[i].nlen);
        buf_put(&o, "", 1);
        put_pad(&o, 4, 0);
    }
    put_pad(&o, s->align, 0);
    const size_t data = o.n;
    for (uint32_t i = 0; i < s->n; i++) {
        while ((o.n - data) % s->align && !o.bad) buf_put(&o, "", 1);
        buf_put(&o, s->f[i].p, s->f[i].n);
    }
    set_u(&o, 8, o.n, 4);
    set_u(&o, 12, data, 4);
    if (o.bad || o.n > 0xFFFFFFFFu) {
        free(o.p);
        fail(c, "out of memory writing SARC");
        return NULL;
    }
    *out_n = o.n;
    return o.p;
}

static SFile *sarc_find(Sarc *s, const uint8_t *name, uint32_t nlen) {
    for (uint32_t i = 0; i < s->n; i++)
        if (s->f[i].nlen == nlen && !memcmp(s->f[i].name, name, nlen)) return &s->f[i];
    return NULL;
}
static SFile *sarc_add(Ctx *c, Sarc *s, const SFile *f) {
    if (s->n == s->cap) {
        SFile *t = (SFile *)arena_grow(c, s->f, sizeof *s->f * s->n, sizeof *s->f * (size_t)s->cap * 2);
        if (!t) return NULL;
        s->f = t, s->cap *= 2;
    }
    SFile *d = &s->f[s->n++];
    *d = *f;
    d->msbt = NULL, d->parsed = d->dirty = 0;
    return d;
}
static Msbt *sfile_msbt(Ctx *c, SFile *f) {   /* (parsed once; NULL when it is not an MSBT this reads) */
    if (!f->parsed) {
        f->parsed = 1;
        Msbt *m = (Msbt *)arena(c, sizeof *m);
        if (!m) return NULL;
        const int was_bad = c->bad;
        char *const why = c->why;
        c->why = NULL;   /* (an inner file this cannot read is replaced whole, not an error) */
        if (msbt_read(c, f->p, f->n, m)) f->msbt = m;
        if (!was_bad) c->bad = 0;
        c->why = why;
    }
    return f->msbt;
}
static int ends_with(const uint8_t *s, uint32_t n, const char *tail) {
    const size_t t = strlen(tail);
    return n >= t && !memcmp(s + n - t, tail, t);
}

uint8_t *hos_merge_mals(const uint8_t *game, size_t game_n, const uint8_t *base, size_t base_n, const uint8_t *const *mods,
                        const size_t *mods_n, int n, size_t *out_n, char *why, size_t why_cap) {
    Ctx c = {0};
    c.why = why, c.why_cap = why_cap;
    Sarc g, r, m;
    uint8_t *out = NULL;
    if (!base) base = game, base_n = game_n;
    if (!sarc_read(&c, game, game_n, &g)) goto done;
    if (!sarc_read(&c, base, base_n, &r)) goto done;
    for (int k = 0; k < n; k++) {
        if (!sarc_read(&c, mods[k], mods_n[k], &m)) {
            char was[200];
            snprintf(was, sizeof was, "%s", why ? why : "");
            c.bad = 0;
            fail(&c, "mod %d: %s", k + 1, was);
            goto done;
        }
        for (uint32_t i = 0; i < m.n; i++) {
            SFile *f = &m.f[i], *gf = sarc_find(&g, f->name, f->nlen), *rf = sarc_find(&r, f->name, f->nlen);
            if (gf && gf->n == f->n && !memcmp(gf->p, f->p, f->n)) continue;   /* (the game's as it is: no change) */
            if (!rf && !(rf = sarc_add(&c, &r, gf ? gf : f))) goto done;   /* (new: a file the base has not) */
            if (!gf) {
                rf->p = f->p, rf->n = f->n, rf->msbt = NULL, rf->parsed = rf->dirty = 0;
                c.whole++;
                continue;
            }
            Msbt *gm = ends_with(f->name, f->nlen, ".msbt") ? sfile_msbt(&c, gf) : NULL;
            Msbt *mm = gm ? sfile_msbt(&c, f) : NULL;
            Msbt *rm = mm ? sfile_msbt(&c, rf) : NULL;
            if (c.bad) goto done;
            if (!rm) {   /* (not an MSBT this merges: the mod's whole, a later mod over an earlier) */
                rf->p = f->p, rf->n = f->n, rf->msbt = NULL, rf->parsed = rf->dirty = 0;
                c.whole++;
                continue;
            }
            for (uint32_t j = 0; j < mm->n; j++) {   /* (each label the mod changed or added against the game's) */
                const int32_t at = msbt_find(gm, &mm->m[j]);
                if (at >= 0 && msg_same(gm, &gm->m[at], mm, &mm->m[j])) continue;
                if (!msbt_set(&c, rm, mm, &mm->m[j])) goto done;
                rf->dirty = 1;
                c.labels++;
            }
        }
    }
    for (uint32_t i = 0; i < r.n; i++)
        if (r.f[i].dirty) {
            size_t k = 0;
            uint8_t *b = msbt_write(&c, r.f[i].msbt, &k), *keep = b ? (uint8_t *)arena(&c, k) : NULL;
            if (keep) memcpy(keep, b, k);
            free(b);
            if (!keep) goto done;
            r.f[i].p = keep, r.f[i].n = k;
        }
    out = sarc_write(&c, &r, out_n);
done:
    if (why && c.bad && !why[0]) snprintf(why, why_cap, "cannot be read");
    ctx_free(&c);
    return c.bad ? (free(out), (uint8_t *)NULL) : out;
}

uint8_t *hos_sarc_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap) {
    Ctx c = {0};
    c.why = why, c.why_cap = why_cap;
    Sarc s;
    uint8_t *out = sarc_read(&c, b, n, &s) ? sarc_write(&c, &s, out_n) : NULL;
    ctx_free(&c);
    return out;
}

/* ======== the files: what mods.c asks */
int hos_mod_merge_kind(const char *key) {
    const size_t n = strlen(key);
    if (!strncmp(key, "gamedata/gamedatalist.", 22) && !strchr(key + 9, '/') && n > 8 && !strcmp(key + n - 8, ".byml.zs"))
        return HOS_MERGE_GAMEDATA;
    if (!strncmp(key, "mals/", 5) && key[5] && !strchr(key + 5, '/') && n > 13 && !strcmp(key + n - 8, ".sarc.zs"))
        return HOS_MERGE_MALS;
    return 0;
}

int hos_mod_merge_on(void) {
    const char *e = getenv("HOS_MOD_MERGE");
    return !(e && env_value_off(e));
}

/* The merge's version, the inputs' list's first line: a Hookshot whose merge writes another file merges again rather
   than serve the file an older one cached. Raise it with any change to what a merge writes. */
#define MERGE_VERSION 1

/* "path<TAB>size<TAB>time" of a file, appended to the inputs' list; 0 when it is not there */
static int input_line(char **text, size_t *at, size_t *cap, const char *path) {
    struct stat st;
    if (!path || stat(path, &st)) return 0;
    const size_t need = strlen(path) + 64;
    if (*at + need >= *cap) {
        const size_t nc = (*cap + need) * 2;
        char *t = (char *)realloc(*text, nc);
        if (!t) return 0;
        *text = t, *cap = nc;
    }
    *at += (size_t)snprintf(*text + *at, *cap - *at, "%s\t%lld\t%lld\n", path, (long long)st.st_size, (long long)st.st_mtime);
    return 1;
}

static char *read_small(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *s = (char *)malloc(1 << 16);
    const size_t k = s ? fread(s, 1, (1 << 16) - 1, f) : 0;
    fclose(f);
    if (s) s[k] = 0;
    return s;
}

static void make_dirs(const char *path) {   /* (each folder of path: those there already stay) */
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    for (size_t i = 1; dir[i]; i++)
        if (dir[i] == '/' || dir[i] == '\\') {
            const char sep = dir[i];
            dir[i] = 0;
            make_dir(dir);
            dir[i] = sep;
        }
}

int hos_mod_merge_file(const char *rel, const char *game, const char *texts, const char *const *mods, int n,
                       const char *cache_dir, char *out, size_t cap) {
    char key[1024];
    snprintf(key, sizeof key, "%s", rel);
    for (char *p = key; *p; p++) *p = *p == '\\' ? '/' : (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    const int kind = hos_mod_merge_kind(key);
    if (!kind || n < 1) return 0;
    const int64_t t0 = hos_now_ns();
    snprintf(out, cap, "%smerge/%s", cache_dir, rel);
    char inputs_path[1100];
    snprintf(inputs_path, sizeof inputs_path, "%s.inputs", out);
    /* the inputs as they are now: the game's file, the texts' base, each mod's, in order */
    size_t list_cap = 64;
    char *list = (char *)malloc(list_cap);
    size_t at = list ? (size_t)snprintf(list, list_cap, "hookshot mod merge %d\n", MERGE_VERSION) : 0;
    int ok = list && input_line(&list, &at, &list_cap, game) && (!texts || input_line(&list, &at, &list_cap, texts));
    for (int i = 0; i < n && ok; i++) ok = input_line(&list, &at, &list_cap, mods[i]);
    if (!ok) {
        hos_log("mods: merge: %s: an input cannot be read: the last mod's file is served", rel);
        free(list);
        return 0;
    }
    char *was = read_small(inputs_path);
    const size_t wn = was ? strlen(was) : 0;
    if (was && wn == at + 7 && !memcmp(was, list, at)) {   /* (the inputs as last time: its result, or its verdict) */
        const int merged = !strcmp(was + at, "merged\n");
        FILE *f = merged ? fopen(out, "rb") : NULL;
        if (f) fclose(f);
        if (f || !strcmp(was + at, "winner\n")) {
            hos_log("mods: merge: %s: %s, as at the last start", rel, merged ? "the merged file reused" : "the last mod's file is the merge");
            free(was), free(list);
            return merged;
        }
    }
    free(was);
    /* read, merge, write */
    size_t gn = 0, tn = 0;
    uint8_t *g = hos_zs_read(game, &gn, 256u << 20), *t = texts ? hos_zs_read(texts, &tn, 256u << 20) : NULL;
    uint8_t **m = (uint8_t **)calloc((size_t)n, sizeof *m);
    size_t *mn = (size_t *)calloc((size_t)n, sizeof *mn);
    char why[256] = "";
    uint8_t *res = NULL;
    size_t rn = 0;
    if (!g || (texts && !t) || !m || !mn) {
        snprintf(why, sizeof why, "cannot read %s", !g ? game : texts && !t ? texts : "(out of memory)");
    } else {
        for (int i = 0; i < n && !why[0]; i++)
            if (!(m[i] = hos_zs_read(mods[i], &mn[i], 256u << 20))) snprintf(why, sizeof why, "cannot read %s", mods[i]);
    }
    if (!why[0]) {
        res = kind == HOS_MERGE_GAMEDATA
                  ? hos_merge_gamedata(g, gn, (const uint8_t *const *)m, mn, n, &rn, why, sizeof why)
                  : hos_merge_mals(g, gn, t, tn, (const uint8_t *const *)m, mn, n, &rn, why, sizeof why);
        if (!res && !why[0]) snprintf(why, sizeof why, "cannot be merged");
    }
    int served = 0;
    const char *verdict = NULL;
    if (res && rn == mn[n - 1] && !memcmp(res, m[n - 1], rn)) {
        verdict = "winner\n";
        hos_log("mods: merge: %s: the same as the last mod's file, served as it is", rel);
    } else if (res) {
        make_dirs(out);
        if ((served = hos_zs_write(out, res, rn)) != 0) verdict = "merged\n";
        else hos_log("mods: merge: %s: cannot write %s: the last mod's file is served", rel, out);
    } else {
        hos_log("mods: merge: %s: %s: not merged, the last mod's file is served", rel, why);
    }
    if (verdict) {   /* (what the next start compares) */
        FILE *f = fopen(inputs_path, "wb");
        if (f) {
            fwrite(list, 1, at, f);
            fputs(verdict, f);
            fclose(f);
        }
    }
    if (served)
        hos_log("mods: merge: %s: %d mods%s merged into %s, %.0f ms", rel, n, texts ? " and the PC wording" : "", out,
                (double)(hos_now_ns() - t0) / 1e6);
    free(g), free(t), free(list);
    for (int i = 0; m && i < n; i++) free(m[i]);
    free(m), free(mn), free(res);
    return served;
}
