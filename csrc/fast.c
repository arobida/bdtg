// A fast path for tree-sitter's parse loop, included by shim.c after the runtime.
//
// tree-sitter always parses through a graph-structured stack, because a grammar may need several
// candidate parses at once and because trees must support later edits. Most text needs neither. While
// there is exactly one candidate and one possible action, this file runs a plain LR parser on an array.
// At a conflict it pushes the array onto the real stack and lets the runtime's own functions take
// over until one candidate is left. From the first syntax error on, the runtime does everything. The
// resulting tree is the same either way.
// Fields that only matter for re-parsing after an edit are not maintained.

#include "lexer_inline.h"
#define SAME(field, theirs) _Static_assert(offsetof(BsgLexer, field) == offsetof(Lexer, theirs), #field)
SAME(current, current_position);
SAME(token_end, token_end_position);
SAME(ranges, included_ranges);
SAME(chunk, chunk);
SAME(encoding, input.encoding);
SAME(range_count, included_range_count);
SAME(lookahead_size, lookahead_size);
SAME(column, column_data.value);
SAME(column_valid, column_data.valid);
_Static_assert(sizeof(TSRange) == 24 && offsetof(TSRange, end_byte) == 20, "TSRange layout");
_Static_assert(TSInputEncodingUTF8 == 0, "UTF-8 is encoding 0");

enum { ACT_NONE, ACT_SHIFT, ACT_REDUCE, ACT_SLOW };

// Direct-mapped cache of parse table lookups, which are linear searches for most states.
#define ACT_SLOTS 8192
typedef struct {
  uint32_t key;    // state << 16 | symbol
  uint16_t lang;   // language id + 1; 0 marks an empty slot
  uint16_t kind;
  union { TSParseAction action; TSStateId next; };
} ActSlot;
static _Thread_local ActSlot act_slots[ACT_SLOTS];

typedef struct {
  Subtree tree;
  Length end;       // position after this entry
  TSStateId state;  // state after this entry
} Entry;
#define ENTRIES 8192
static _Thread_local Entry entries[ENTRIES];

typedef struct {
  TSParser *p;
  const TSLanguage *lang;
  uint16_t lang_key;
  ActSlot *slots;
  Arena *arena;
  Entry *e;
  uint32_t lo, hi;   // live entries; the real stack continues below `lo`
  Length pos;        // end of the top entry
  TSStateId state;   // state of the top entry
} Fast;

static __attribute__((noinline)) void fill_slot(Fast *f, ActSlot *s, TSStateId state, TSSymbol symbol) {
  s->key = (uint32_t)state << 16 | symbol;
  s->lang = f->lang_key;
  uint16_t v = ts_language_lookup(f->lang, state, symbol);
  if (symbol >= f->lang->token_count) { s->next = v; return; }
  const TSParseActionEntry *entry = &f->lang->parse_actions[v];
  const TSParseAction *actions = (const TSParseAction *)(entry + 1);
  s->kind = v ? ACT_SLOW : ACT_NONE;
  // The runtime ignores repetition shifts, so an entry with one other action is no conflict.
  uint32_t real = 0;
  for (uint32_t i = 0; i < entry->entry.count; i++) {
    if (actions[i].type == TSParseActionTypeShift && actions[i].shift.repetition) continue;
    real++;
    s->action = actions[i];
  }
  if (real != 1) return;
  if (s->action.type == TSParseActionTypeShift) s->kind = ACT_SHIFT;
  if (s->action.type == TSParseActionTypeReduce) s->kind = ACT_REDUCE;
}

static inline ActSlot *look_up(Fast *f, TSStateId state, TSSymbol symbol) {
  uint32_t key = (uint32_t)state << 16 | symbol;
  ActSlot *s = &f->slots[(key * 0x9E3779B1u) >> 19];
  if (__builtin_expect(s->key != key || s->lang != f->lang_key, 0)) fill_slot(f, s, state, symbol);
  return s;
}

static inline void *fast_alloc(Arena *a, size_t n) {
  size_t r = (n + 15) & ~(size_t)15;
  char *p = a->cur;
  if (__builtin_expect((size_t)(a->end - p) >= r + HDR && p, 1)) a->cur = p + r + HDR;
  else p = arena_slow(r + HDR);
  *(size_t *)p = r;
  return p + HDR;
}

// Hand the entries back to the real stack.
static void spill(Fast *f) {
  for (uint32_t i = f->lo; i < f->hi; i++) ts_stack_push(f->p->stack, 0, f->e[i].tree, false, f->e[i].state);
  f->lo = f->hi = ENTRIES / 2;
}

// Move the top node of the real stack below the entries. False when it is ambiguous or special.
static bool pull(Fast *f) {
  Stack *stack = f->p->stack;
  StackHead *head = array_get(&stack->heads, 0);
  StackNode *node = head->node;
  if (node->link_count != 1 || !node->links[0].subtree.ptr || f->lo == 0) return false;
  StackLink link = node->links[0];
  f->e[--f->lo] = (Entry) { .tree = link.subtree, .end = node->position, .state = node->state };
  if (node->ref_count == 1) {
    if (stack->node_pool.size < MAX_NODE_POOL_SIZE) array_push(&stack->node_pool, node);
    else ts_free(node);
  } else {
    node->ref_count--;
    ts_subtree_retain(link.subtree);
    stack_node_retain(link.node);
  }
  head->node = link.node;
  return true;
}

static inline Subtree new_parent(Fast *f, const TSParseAction *a, const Entry *kids, uint32_t n) {
  const TSLanguage *lang = f->lang;
  TSSymbol symbol = a->reduce.symbol;
  Subtree *children = fast_alloc(f->arena, ts_subtree_alloc_size(n));
  SubtreeHeapData *d = (SubtreeHeapData *)(children + n);
  TSSymbolMetadata meta = lang->symbol_metadata[symbol];
  memset(d, 0, sizeof *d);
  d->ref_count = 1;
  d->symbol = symbol;
  d->child_count = n;
  d->visible = meta.visible;
  d->named = meta.named;
  d->production_id = a->reduce.production_id;
  const TSSymbol *aliases = ts_language_alias_sequence(lang, a->reduce.production_id);
  uint32_t structural = 0, visible = 0, named = 0, descendants = 0, cost = 0;
  int32_t precedence = a->reduce.dynamic_precedence;
  bool external = false;
  for (uint32_t i = 0; i < n; i++) {
    Subtree c = kids[i].tree;
    children[i] = c;
    if (i == 0) { d->padding = ts_subtree_padding(c); d->size = ts_subtree_size(c); }
    TSSymbol alias = 0;
    bool extra, shown, is_named;
    if (c.data.is_inline) {
      extra = c.data.extra; shown = c.data.visible; is_named = c.data.named;
      if (c.data.is_missing) cost += ts_subtree_error_cost(c);
    } else {
      const SubtreeHeapData *h = c.ptr;
      extra = h->extra; shown = h->visible; is_named = h->named;
      cost += ts_subtree_error_cost(c);
      external |= h->has_external_tokens;
      if (h->child_count) { precedence += h->dynamic_precedence; descendants += h->visible_descendant_count; }
    }
    if (!extra) {
      if (aliases && ts_subtree_symbol(c) != 0) alias = aliases[structural];
      structural++;
    }
    if (alias) {
      descendants++; visible++;
      if (ts_language_symbol_metadata(lang, alias).named) named++;
    } else if (shown) {
      descendants++; visible++;
      if (is_named) named++;
    } else if (!c.data.is_inline && c.ptr->child_count) {
      visible += c.ptr->visible_child_count;
      named += c.ptr->named_child_count;
    }
  }
  if (n > 1) {
    // Everything after the first child's padding, up to the end of the last child.
    Length start = length_sub(kids[0].end, d->size);
    if (d->size.extent.row > 0) {
      // Not recoverable by subtraction: columns restart on each row.
      Length size = d->size;
      for (uint32_t i = 1; i < n; i++) size = length_add(size, ts_subtree_total_size(children[i]));
      d->size = size;
    } else {
      d->size = length_sub(kids[n - 1].end, start);
    }
  }
  d->error_cost = cost;
  d->visible_child_count = visible;
  d->named_child_count = named;
  d->visible_descendant_count = descendants;
  d->dynamic_precedence = precedence;
  d->has_external_tokens = external;
  return (Subtree) { .ptr = d };
}

// Apply a reduction. False, with nothing changed for the parser, when it needs the real stack.
static inline bool reduce(Fast *f, const TSParseAction *a, bool ends_extra) {
  uint32_t i = f->hi, need = a->reduce.child_count;
  while (need) {
    if (i == f->lo && !pull(f)) return false;
    if (!ts_subtree_extra(f->e[--i].tree)) need--;
  }
  uint32_t last = f->hi;
  while (last > i && ts_subtree_extra(f->e[last - 1].tree)) last--;
  if (f->hi + 1 >= ENTRIES) return false;
  Subtree parent = new_parent(f, a, &f->e[i], last - i);

  TSStateId below;
  Length start;
  if (i > f->lo) { below = f->e[i - 1].state; start = f->e[i - 1].end; }
  else {
    StackNode *node = array_get(&f->p->stack->heads, 0)->node;
    below = node->state; start = node->position;
  }
  TSStateId next = look_up(f, below, a->reduce.symbol)->next;
  if (ends_extra && next == below) ((SubtreeHeapData *)parent.ptr)->extra = true;
  Length end = last > i ? f->e[last - 1].end : start;
  // Comments and the like after the last child go back on top of the parent.
  uint32_t extras = f->hi - last;
  if (extras) memmove(&f->e[i + 1], &f->e[last], extras * sizeof(Entry));
  f->e[i] = (Entry) { .tree = parent, .end = end, .state = next };
  for (uint32_t k = 1; k <= extras; k++) f->e[i + k].state = next;
  f->hi = i + 1 + extras;
  f->state = next;
  return true;
}

// Position the lexer at `at`, as ts_lexer_reset followed by ts_lexer_start would.
static inline void seek_lexer(Lexer *l, Length at) {
  if (l->included_range_count != 1 || l->current_included_range_index != 0 || at.bytes == 0 || !l->chunk ||
      at.bytes < l->chunk_start || at.bytes >= l->chunk_start + l->chunk_size ||
      at.bytes < l->included_ranges[0].start_byte || at.bytes >= l->included_ranges[0].end_byte) {
    ts_lexer_reset(l, at);
    ts_lexer_start(l);
    return;
  }
  if (at.bytes != l->current_position.bytes) l->column_data = (ColumnData) { 0, false };
  l->current_position = l->token_start_position = at;
  l->token_end_position = LENGTH_UNDEFINED;
  l->data.result_symbol = 0;
  l->did_get_column = false;
  uint8_t c = (uint8_t)l->chunk[at.bytes - l->chunk_start];
  if (c < 0x80) { l->data.lookahead = c; l->lookahead_size = 1; }
  else ts_lexer__get_lookahead(l);
}

typedef enum { LEX_TOKEN, LEX_NOTHING, LEX_SLOW } LexResult;

// ts_parser__lex without its error handling: LEX_SLOW asks the runtime to lex this token instead.
static inline LexResult lex(Fast *f, Subtree *out) {
  TSParser *self = f->p;
  const TSLanguage *lang = f->lang;
  TSLexerMode mode = ts_language_lex_mode_for_state(lang, f->state);
  if (mode.lex_state == (uint16_t)-1) return LEX_NOTHING;
  Lexer *l = &self->lexer;
  Length at = f->pos;
  uint32_t unused = 0, state_len = 0;
  bool external = false, changed = false;
  seek_lexer(l, at);
  if (mode.external_lex_state != 0) {
    Length start = l->current_position;
    ColumnData column = l->column_data;
    Subtree token = array_get(&self->stack->heads, 0)->last_external_token;
    ts_parser__external_scanner_deserialize(self, token);
    bool found = ts_parser__external_scanner_scan(self, mode.external_lex_state);
    if (self->has_scanner_error) return LEX_SLOW;
    if (found) {
      ts_lexer_finish(l, &unused);
      state_len = ts_parser__external_scanner_serialize(self);
      changed = !ts_external_scanner_state_eq(ts_subtree_external_scanner_state(token), l->debug_buffer, state_len);
      external = true;
      if (l->token_end_position.bytes <= start.bytes && !changed) {
        // An empty token that is an extra would repeat forever, so the runtime ignores it.
        TSSymbol empty = lang->external_scanner.symbol_map[l->data.result_symbol];
        if (ts_language_next_state(lang, f->state, empty) == f->state) external = false;
      }
    }
    if (!external) {
      seek_lexer(l, start);
      l->column_data = column;
    }
  }
  if (!external) {
    if (!lang->lex_fn(&l->data, mode.lex_state)) return LEX_SLOW;
    ts_lexer_finish(l, &unused);
  }
  bool keyword = false;
  TSSymbol symbol = l->data.result_symbol;
  Length padding = length_sub(l->token_start_position, at);
  Length size = length_sub(l->token_end_position, l->token_start_position);
  if (external) symbol = lang->external_scanner.symbol_map[symbol];
  else if (symbol == lang->keyword_capture_token && symbol != 0) {
    uint32_t end = l->token_end_position.bytes;
    seek_lexer(l, l->token_start_position);
    keyword = lang->keyword_lex_fn(&l->data, 0);
    if (keyword && l->token_end_position.bytes == end) {
      TSSymbol k = l->data.result_symbol;
      if (look_up(f, f->state, k)->kind != ACT_NONE || ts_language_is_reserved_word(lang, f->state, k)) symbol = k;
    }
  }
  *out = ts_subtree_new_leaf(&self->tree_pool, symbol, padding, size, 0, f->state, external, false, keyword, lang);
  if (external) {
    MutableSubtree m = ts_subtree_to_mut_unsafe(*out);
    ts_external_scanner_state_init(&m.ptr->external_scanner_state, l->debug_buffer, state_len);
    m.ptr->has_external_scanner_state_change = changed;
  }
  return LEX_TOKEN;
}

// Parse until something needs the runtime. Returns the token in hand, or null when the next one has
// not been read. The real stack is up to date on return.
static Subtree run_fast(Fast *f) {
  TSParser *self = f->p;
  StackHead *head = array_get(&self->stack->heads, 0);
  f->state = head->node->state;
  f->pos = head->node->position;
  f->lo = f->hi = ENTRIES / 2;
  Subtree token = NULL_SUBTREE;
  for (;;) {
    Subtree external = array_get(&self->stack->heads, 0)->last_external_token;
    if (self->token_cache.token.ptr && self->token_cache.byte_index == f->pos.bytes) {
      TableEntry entry;
      token = ts_parser__get_cached_token(self, f->state, f->pos.bytes, external, &entry);
    }
    if (!token.ptr) {
      LexResult r = lex(f, &token);
      if (r == LEX_SLOW) break;
      if (r == LEX_NOTHING) {
        // The end of a multi-token extra: reduce whatever comes next, then read on.
        ActSlot *s = look_up(f, f->state, ts_builtin_sym_end);
        if (s->kind != ACT_REDUCE) break;
        TSParseAction a = s->action;
        if (!reduce(f, &a, true)) break;
        continue;
      }
      ts_parser__set_cached_token(self, f->pos.bytes, external, token);
    }
    TSSymbol symbol = ts_subtree_symbol(token);
    if (symbol >= f->lang->token_count) break;  // error tokens
    ActSlot *s;
    while ((s = look_up(f, f->state, symbol))->kind == ACT_REDUCE) {
      TSParseAction a = s->action;  // `reduce` may evict the slot
      if (!reduce(f, &a, false)) goto out;
    }
    if (s->kind != ACT_SHIFT) break;
    if (f->hi >= ENTRIES - 1) break;
    bool extra = s->action.shift.extra;
    TSStateId next = extra ? f->state : s->action.shift.state;
    if (extra != ts_subtree_extra(token)) {
      MutableSubtree m = ts_subtree_make_mut(&self->tree_pool, token);
      ts_subtree_set_extra(&m, extra);
      token = ts_subtree_from_mut(m);
    }
    f->pos = length_add(f->pos, ts_subtree_total_size(token));
    f->state = next;
    f->e[f->hi++] = (Entry) { .tree = token, .end = f->pos, .state = next };
    if (ts_subtree_has_external_tokens(token)) ts_stack_set_last_external_token(self->stack, 0, token);
    token = NULL_SUBTREE;
  }
out:
  spill(f);
  return token;
}

// ts_parser__advance for a fresh parse, optionally starting with a token already read.
static bool advance_slow(TSParser *self, StackVersion version, Subtree lookahead) {
  const TSLanguage *lang = self->language;
  TSStateId state = ts_stack_state(self->stack, version);
  uint32_t position = ts_stack_position(self->stack, version).bytes;
  Subtree last_external_token = ts_stack_last_external_token(self->stack, version);
  TableEntry entry = { .action_count = 0 };
  if (lookahead.ptr) ts_language_table_entry(lang, state, ts_subtree_symbol(lookahead), &entry);
  else lookahead = ts_parser__get_cached_token(self, state, position, last_external_token, &entry);
  bool needs_lex = !lookahead.ptr;
  for (;;) {
    if (needs_lex) {
      needs_lex = false;
      lookahead = ts_parser__lex(self, version, state);
      if (self->has_scanner_error) return false;
      if (lookahead.ptr) {
        ts_parser__set_cached_token(self, position, last_external_token, lookahead);
        ts_language_table_entry(lang, state, ts_subtree_symbol(lookahead), &entry);
      } else {
        ts_language_table_entry(lang, state, ts_builtin_sym_end, &entry);
      }
    }
    bool did_reduce = false;
    StackVersion last_reduction = STACK_VERSION_NONE;
    for (uint32_t i = 0; i < entry.action_count; i++) {
      TSParseAction action = entry.actions[i];
      switch (action.type) {
        case TSParseActionTypeShift:
          if (action.shift.repetition) break;
          ts_parser__shift(self, version, action.shift.extra ? state : action.shift.state, lookahead, action.shift.extra);
          return true;
        case TSParseActionTypeReduce: {
          StackVersion v = ts_parser__reduce(
            self, version, action.reduce.symbol, action.reduce.child_count, action.reduce.dynamic_precedence,
            action.reduce.production_id, entry.action_count > 1, lookahead.ptr == NULL
          );
          did_reduce = true;
          if (v != STACK_VERSION_NONE) last_reduction = v;
          break;
        }
        case TSParseActionTypeAccept:
          ts_parser__accept(self, version, lookahead);
          return true;
        case TSParseActionTypeRecover:
          ts_parser__recover(self, version, lookahead);
          return true;
      }
    }
    if (last_reduction != STACK_VERSION_NONE) {
      ts_stack_renumber_version(self->stack, last_reduction, version);
      state = ts_stack_state(self->stack, version);
      if (!lookahead.ptr) needs_lex = true;
      else ts_language_table_entry(lang, state, ts_subtree_leaf_symbol(lookahead), &entry);
      continue;
    }
    if (did_reduce) {
      if (lookahead.ptr) ts_subtree_release(&self->tree_pool, lookahead);
      ts_stack_halt(self->stack, version);
      return true;
    }
    if (
      ts_subtree_is_keyword(lookahead) && ts_subtree_symbol(lookahead) != lang->keyword_capture_token &&
      !ts_language_is_reserved_word(lang, state, ts_subtree_symbol(lookahead))
    ) {
      ts_language_table_entry(lang, state, lang->keyword_capture_token, &entry);
      if (entry.action_count > 0) {
        MutableSubtree m = ts_subtree_make_mut(&self->tree_pool, lookahead);
        ts_subtree_set_symbol(&m, lang->keyword_capture_token, lang);
        lookahead = ts_subtree_from_mut(m);
        continue;
      }
    }
    if (state == ERROR_STATE) {
      ts_parser__recover(self, version, lookahead);
      return true;
    }
    if (ts_parser__breakdown_top_of_stack(self, version)) {
      state = ts_stack_state(self->stack, version);
      ts_subtree_release(&self->tree_pool, lookahead);
      needs_lex = true;
      continue;
    }
    ts_stack_pause(self->stack, version, lookahead);
    return true;
  }
}

// Parse a whole buffer. The tree is unbalanced, which only affects hidden repetition nodes.
// Returns a null subtree when a scanner fails.
static Subtree parse_all(TSParser *self, uint16_t lang_key, TSInput input) {
  Fast f = { .p = self, .lang = self->language, .lang_key = lang_key, .slots = act_slots, .arena = &arena, .e = entries };
  ts_lexer_set_input(&self->lexer, input);
  ts_parser__external_scanner_create(self);
  if (self->has_scanner_error) return NULL_SUBTREE;
  uint32_t position = 0, last_position = 0, version_count = 0;
  do {
    Subtree token = NULL_SUBTREE;
    // After an error the runtime counts progress token by token to choose between recoveries, so the
    // rest of such a file is left to it.
    if (ts_stack_version_count(self->stack) == 1 && !self->finished_tree.ptr && ts_stack_is_active(self->stack, 0) &&
        ts_stack_error_cost(self->stack, 0) == 0) {
      token = run_fast(&f);
      // Decides below which candidate moves next when a token is empty.
      last_position = ts_stack_position(self->stack, 0).bytes;
    }
    for (StackVersion v = 0; version_count = ts_stack_version_count(self->stack), v < version_count; v++) {
      while (ts_stack_is_active(self->stack, v)) {
        bool ok = advance_slow(self, v, token);
        token = NULL_SUBTREE;
        if (!ok) return NULL_SUBTREE;
        position = ts_stack_position(self->stack, v).bytes;
        if (position > last_position || (v > 0 && position == last_position)) { last_position = position; break; }
      }
    }
    unsigned cost = ts_parser__condense_stack(self);
    if (self->finished_tree.ptr && ts_subtree_error_cost(self->finished_tree) < cost) break;
  } while (version_count != 0);
  return self->finished_tree;
}
