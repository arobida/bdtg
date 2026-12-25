// bsg: parse with tree-sitter, then flatten the visible tree into 32-byte preorder records
// that Blood walks without any further FFI calls.
//
// The whole runtime is one translation unit so that (a) subtree internals are reachable and
// (b) every ts_malloc is inlined onto a per-thread arena that is reset once per file.
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct Chunk { struct Chunk *next; size_t cap; } Chunk;
typedef struct FreeCell { struct FreeCell *next; } FreeCell;
#define CLASSES 65
typedef struct {
  char *cur, *end;
  Chunk *head;   // newest chunk
  FreeCell *free_cells[CLASSES];
} Arena;
static _Thread_local Arena arena;

#define HDR 16
#define CHUNK_MIN (4u << 20)

static void *arena_slow(size_t need) {
  size_t cap = need + sizeof(Chunk) + 16;
  if (cap < CHUNK_MIN) cap = CHUNK_MIN;
  Chunk *c = malloc(cap);
  if (!c) abort();
  c->next = arena.head; c->cap = cap; arena.head = c;
  char *base = (char *)(((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15);
  arena.end = (char *)c + cap;
  arena.cur = base + need;
  return base;
}
// Blocks are [16-byte header: rounded size][payload].
static inline void *bsg_malloc(size_t n) {
  size_t r = (n + 15) & ~(size_t)15;
  if (r == 0) r = 16;
  size_t cls = r >> 4;
  if (cls < CLASSES && arena.free_cells[cls]) {
    FreeCell *f = arena.free_cells[cls];
    arena.free_cells[cls] = f->next;
    return f;
  }
  size_t need = r + HDR;
  char *p = arena.cur;
  if ((size_t)(arena.end - p) >= need && p) arena.cur = p + need;
  else p = arena_slow(need);
  *(size_t *)p = r;
  return p + HDR;
}
static inline void bsg_free(void *p) {
  if (!p) return;
  size_t cls = *(size_t *)((char *)p - HDR) >> 4;
  if (cls < CLASSES) {
    ((FreeCell *)p)->next = arena.free_cells[cls];
    arena.free_cells[cls] = p;
  }
}
static inline void *bsg_calloc(size_t a, size_t b) {
  if (b && a > SIZE_MAX / b) abort();
  void *p = bsg_malloc(a * b);
  memset(p, 0, a * b);
  return p;
}
static inline void *bsg_realloc(void *p, size_t n) {
  if (!p) return bsg_malloc(n);
  size_t old = *(size_t *)((char *)p - HDR);
  if (n <= old) return p;
  size_t r = (n + 15) & ~(size_t)15;
  if ((char *)p + old == arena.cur && (size_t)(arena.end - (char *)p) >= r) {
    arena.cur = (char *)p + r;
    *(size_t *)((char *)p - HDR) = r;
    return p;
  }
  void *q = bsg_malloc(n);
  memcpy(q, p, old);
  bsg_free(p);
  return q;
}
// Keep one chunk (the newest, usually the largest) for the next file.
static void arena_reset(void) {
  Chunk *c = arena.head;
  if (!c) return;
  Chunk *rest = c->next;
  while (rest) { Chunk *n = rest->next; free(rest); rest = n; }
  c->next = NULL;
  if (c->cap > (64u << 20)) { free(c); memset(&arena, 0, sizeof arena); return; }
  memset(arena.free_cells, 0, sizeof arena.free_cells);
  arena.cur = (char *)(((uintptr_t)(c + 1) + 15) & ~(uintptr_t)15);
  arena.end = (char *)c + c->cap;
}

#define ts_malloc bsg_malloc
#define ts_calloc bsg_calloc
#define ts_realloc bsg_realloc
#define ts_free bsg_free
#include "../vendor/tree-sitter/src/lib.c"

#include "langs.h"
#include "fast.c"

typedef struct {
  uint32_t start, end;
  uint32_t parent;    // index, UINT32_MAX for root
  uint32_t next;      // preorder index just past this subtree
  uint16_t kind, field;
  uint16_t flags;     // see F_*
  uint16_t pad;
  uint32_t children;  // visible child count
  uint32_t pad2;
} BsgNode;
_Static_assert(sizeof(BsgNode) == 32, "Blood reads 32-byte nodes");
enum { F_NAMED = 1, F_EXTRA = 2, F_ERROR = 4, F_MISSING = 8, F_HAS_ERROR = 16 };

// Children still to visit. A frame belongs to the visible record `node`, or to one of its hidden
// descendants, whose children are listed as the visible node's own.
typedef struct {
  const Subtree *next, *end;
  const TSSymbol *aliases;
  const TSFieldMapEntry *fm, *fm_end;
  uint32_t structural;
  uint32_t pos;       // byte offset where the next child's padding begins
  uint32_t node;
  uint16_t field;     // field inherited from a hidden ancestor
  bool visible;       // frame belongs to a visible node: close it on pop
  bool first;         // the next child's padding is the parent's own, already skipped
} Frame;

static _Thread_local struct {
  const TSLanguage *lang;
  Subtree root;       // tree waiting for bsg_take, owned by the arena
  Frame *st;
  size_t st_cap;
} out;

static inline void emit(BsgNode *n, Subtree t, TSSymbol sym, bool named, uint32_t start, uint32_t end, uint32_t ix, uint32_t parent, uint16_t field) {
  uint16_t flags;
  if (t.data.is_inline) {
    flags = (uint16_t)((t.data.extra ? F_EXTRA : 0) | (t.data.is_missing ? F_MISSING | F_HAS_ERROR : 0));
  } else {
    flags = (uint16_t)((t.ptr->extra ? F_EXTRA : 0) | (t.ptr->symbol == ts_builtin_sym_error ? F_ERROR : 0) |
      (t.ptr->is_missing ? F_MISSING : 0) | (ts_subtree_error_cost(t) > 0 ? F_HAS_ERROR : 0));
  }
  *n = (BsgNode){ .start = start, .end = end, .parent = parent, .next = ix + 1, .kind = sym, .field = field,
    .flags = (uint16_t)(flags | (named ? F_NAMED : 0)) };
}

static inline void open_frame(Frame *f, const TSLanguage *lang, Subtree t, uint32_t pos, uint32_t node, uint16_t field, bool visible) {
  uint32_t prod = t.ptr->production_id;
  f->next = ts_subtree_children(t);
  f->end = f->next + t.ptr->child_count;
  f->aliases = ts_language_alias_sequence(lang, prod);
  ts_language_field_map(lang, prod, &f->fm, &f->fm_end);
  f->structural = 0;
  f->pos = pos;
  f->node = node;
  f->field = field;
  f->visible = visible;
  f->first = true;
}

// Write the visible nodes under `root` in preorder. `v` has room for all of them, by the runtime's
// own count of visible descendants; `cap` guards against that count ever being wrong.
static size_t flatten(const TSLanguage *lang, Subtree root, BsgNode *v, size_t cap) {
  uint32_t start = ts_subtree_padding(root).bytes;
  if (cap == 0) return 0;
  emit(v, root, ts_language_public_symbol(lang, ts_subtree_symbol(root)), ts_subtree_named(root),
    start, start + ts_subtree_size(root).bytes, 0, UINT32_MAX, 0);
  uint32_t n = 1;
  size_t sp = 0;
  Frame *st = out.st;
  if (!st) {
    out.st_cap = 1024;
    st = out.st = malloc(out.st_cap * sizeof(Frame));
    if (!st) abort();
  }
  if (ts_subtree_child_count(root)) open_frame(&st[sp++], lang, root, start, 0, 0, true);
  while (sp) {
    Frame *f = &st[sp - 1];
    if (f->next == f->end) {
      if (f->visible) v[f->node].next = n;
      sp--;
      continue;
    }
    Subtree c = *f->next++;
    uint32_t from, to;
    TSSymbol sym;
    bool extra, shown, named;
    if (c.data.is_inline) {
      from = f->pos + (f->first ? 0 : c.data.padding_bytes);
      to = from + c.data.size_bytes;
      sym = c.data.symbol; extra = c.data.extra; shown = c.data.visible; named = c.data.named;
    } else {
      from = f->pos + (f->first ? 0 : c.ptr->padding.bytes);
      to = from + c.ptr->size.bytes;
      sym = c.ptr->symbol; extra = c.ptr->extra; shown = c.ptr->visible; named = c.ptr->named;
    }
    f->first = false;
    f->pos = to;
    uint16_t field = 0;
    if (!extra) {
      TSSymbol alias = f->aliases ? f->aliases[f->structural] : 0;
      field = f->field;
      for (const TSFieldMapEntry *m = f->fm; m < f->fm_end; m++) {
        if (!m->inherited && m->child_index == f->structural) { field = m->field_id; break; }
      }
      f->structural++;
      if (alias && sym != 0) { sym = alias; shown = true; named = ts_language_symbol_metadata(lang, alias).named; }
    }
    uint32_t owner = f->node;
    bool parent = !c.data.is_inline && c.ptr->child_count > 0;
    if (parent && sp + 1 >= out.st_cap) {
      out.st_cap *= 2;
      st = out.st = realloc(st, out.st_cap * sizeof(Frame));
      if (!st) abort();
    }
    if (shown) {
      if (n >= cap) return cap + 1;
      emit(&v[n], c, ts_language_public_symbol(lang, sym), named, from, to, n, owner, field);
      v[owner].children++;
      if (parent) open_frame(&st[sp++], lang, c, from, n, 0, true);
      n++;
    } else if (parent && c.ptr->visible_child_count) {
      open_frame(&st[sp++], lang, c, from, owner, field, false);
    }
  }
  return n;
}

#define MAX_CUSTOM 64
static const TSLanguage *custom[MAX_CUSTOM];
static uint32_t custom_count;

static const TSLanguage *get_lang(uint32_t lang) {
  if (lang < BSG_BUILTIN) return bsg_builtin[lang]();
  return lang - BSG_BUILTIN < custom_count ? custom[lang - BSG_BUILTIN] : NULL;
}

// Load a user grammar. Call only during single-threaded startup. Returns its language id, or
// 0xFFFFFFFF: cannot open, 0xFFFFFFFE: no such symbol, 0xFFFFFFFD: incompatible ABI, 0xFFFFFFFC: too many.
uint32_t bsg_load(const char *path, const char *symbol) {
  if (custom_count == MAX_CUSTOM) return 0xFFFFFFFCu;
  void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!lib) return 0xFFFFFFFFu;
  const TSLanguage *(*f)(void) = (const TSLanguage *(*)(void))dlsym(lib, symbol);
  if (!f) return 0xFFFFFFFEu;
  const TSLanguage *l = f();
  uint32_t v = l ? ts_language_abi_version(l) : 0;
  if (v < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION || v > TREE_SITTER_LANGUAGE_VERSION) return 0xFFFFFFFDu;
  custom[custom_count] = l;
  return BSG_BUILTIN + custom_count++;
}

uint32_t bsg_kind_count(uint32_t lang) { return ts_language_symbol_count(get_lang(lang)); }
uint32_t bsg_field_count(uint32_t lang) { return ts_language_field_count(get_lang(lang)); }
// 1 named, 2 anonymous, 4 supertype/auxiliary
uint32_t bsg_kind_type(uint32_t lang, uint32_t id) {
  switch (ts_language_symbol_type(get_lang(lang), (TSSymbol)id)) {
    case TSSymbolTypeRegular: return 1;
    case TSSymbolTypeAnonymous: return 2;
    default: return 4;
  }
}
uint32_t bsg_kind_id(uint32_t lang, const uint8_t *name, size_t len, bool named) {
  return ts_language_symbol_for_name(get_lang(lang), (const char *)name, (uint32_t)len, named);
}
uint32_t bsg_field_id(uint32_t lang, const uint8_t *name, size_t len) {
  return ts_language_field_id_for_name(get_lang(lang), (const char *)name, (uint32_t)len);
}
static uint32_t copy_name(const char *s, uint8_t *dst, size_t cap) {
  size_t n = s ? strlen(s) : 0;
  if (n > cap) n = cap;
  if (n) memcpy(dst, s, n);
  return (uint32_t)n;
}
uint32_t bsg_kind_name(uint32_t lang, uint32_t id, uint8_t *dst, size_t cap) {
  return copy_name(ts_language_symbol_name(get_lang(lang), (TSSymbol)id), dst, cap);
}
uint32_t bsg_field_name(uint32_t lang, uint32_t id, uint8_t *dst, size_t cap) {
  return copy_name(ts_language_field_name_for_id(get_lang(lang), (TSFieldId)id), dst, cap);
}

// Parse `src` and return the node count; bsg_take then writes the records out. Both run on the
// calling thread with no Blood suspension point between them. 0 means the parse failed.
// `ranges` holds six u32 per included range: start byte, end byte, start row, start column,
// end row, end column. Empty means the whole buffer.
size_t bsg_parse(uint32_t lang, const uint8_t *src, size_t len, const uint32_t *ranges, size_t range_words) {
  const TSLanguage *l = get_lang(lang);
  if (!l || len >= UINT32_MAX) return 0;
  arena_reset();
  TSParser *p = ts_parser_new();
  size_t n = 0;
  if (ts_parser_set_language(p, l)) {
    bool ok = true;
    size_t rc = range_words / 6;
    if (rc) {
      TSRange *r = bsg_malloc(rc * sizeof(TSRange));
      for (size_t i = 0; i < rc; i++, ranges += 6) {
        r[i] = (TSRange){ .start_byte = ranges[0], .end_byte = ranges[1],
          .start_point = { ranges[2], ranges[3] }, .end_point = { ranges[4], ranges[5] } };
      }
      ok = ts_parser_set_included_ranges(p, r, (uint32_t)rc);
    }
    TSStringInput text = { (const char *)src, (uint32_t)len };
#ifdef BSG_REFERENCE  // tests/parser_check.py compares against the runtime's own parse loop
    TSTree *tree = ok ? ts_parser_parse_string(p, NULL, (const char *)src, (uint32_t)len) : NULL;
    Subtree root = tree ? tree->root : NULL_SUBTREE;
    (void)text;
#else
    Subtree root = ok ? parse_all(p, (uint16_t)(lang + 1), (TSInput) { &text, ts_string_input_read, TSInputEncodingUTF8, NULL }) : NULL_SUBTREE;
#endif
    if (root.ptr) {
      n = 1 + (size_t)ts_subtree_visible_descendant_count(root);
      out.root = root;
      out.lang = l;
    }
    p->finished_tree = NULL_SUBTREE;  // the arena reclaims it; walking it to free nodes is wasted work
  }
  ts_parser_delete(p);  // scanners may own system-malloc state
  return n;
}
void bsg_take(uint8_t *dst, size_t count) {
  if (count == 0) return;
  // A mismatch would leave records Blood trusts uninitialised, so stop instead.
  if (flatten(out.lang, out.root, (BsgNode *)dst, count) != count) abort();
}

// tree-sitter's S-expression for `src`, copied into `dst`; returns its full length.
size_t bsg_sexp(uint32_t lang, const uint8_t *src, size_t len, uint8_t *dst, size_t cap) {
  const TSLanguage *l = get_lang(lang);
  if (!l || len >= UINT32_MAX) return 0;
  arena_reset();
  TSParser *p = ts_parser_new();
  size_t n = 0;
  TSTree *t = ts_parser_set_language(p, l) ? ts_parser_parse_string(p, NULL, (const char *)src, (uint32_t)len) : NULL;
  if (t) {
    char *s = ts_node_string(ts_tree_root_node(t));
    n = strlen(s);
    memcpy(dst, s, n < cap ? n : cap);
  }
  ts_parser_delete(p);
  return n;
}
