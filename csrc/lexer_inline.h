// Replaces the macros that generated lexers are written in, so that stepping over ASCII text is a
// pointer increment instead of an indirect call per character. Include after "tree_sitter/parser.h".
#ifndef BSG_LEXER_INLINE_H_
#define BSG_LEXER_INLINE_H_

typedef struct { uint32_t bytes, row, column; } BsgLength;
// The prefix of tree-sitter's private `Lexer`; csrc/fast.c asserts that the layouts agree.
typedef struct {
  char data[56];
  BsgLength current, token_start, token_end;
  const uint32_t *ranges;  // TSRange: start point, end point, start byte, end byte
  const char *chunk;
  void *payload, *read;
  uint32_t encoding;
  void *decode;
  void *log_payload, *log;
  uint32_t range_count, range_index, chunk_start, chunk_size, lookahead_size;
  bool did_get_column;
  uint32_t column;
  bool column_valid;
} BsgLexer;

static inline bool bsg_lexer_eof(const TSLexer *l) { return l->eof(l); }

// Text that can be stepped over without help: `p` is the lookahead, `end` the last usable byte.
#define BSG_LOAD()                                                                            \
  p = pe = NULL;                                                                              \
  if (bl->chunk && bl->encoding == 0 && bl->lookahead_size == 1 && bl->range_index < bl->range_count) { \
    uint32_t stop = bl->ranges[bl->range_index * 6 + 5] - bl->chunk_start;                    \
    if (stop > bl->chunk_size) stop = bl->chunk_size;                                         \
    p = (const uint8_t *)bl->chunk + (bl->current.bytes - bl->chunk_start);                   \
    pe = (const uint8_t *)bl->chunk + stop;                                                   \
  }

// Write back the steps taken since the last sync, and the token end recorded among them.
#define BSG_SYNC()                                                                            \
  if (accepted) {                                                                             \
    bl->token_end = bl->current;                                                              \
    bl->token_end.bytes += accepted_at;                                                       \
    bl->token_end.column += accepted_at;                                                      \
    accepted = false;                                                                         \
  }                                                                                           \
  bl->current.bytes += steps;                                                                 \
  bl->current.column += steps;                                                                \
  bl->column += steps;                                                                        \
  steps = 0;                                                                                  \
  lexer->lookahead = lookahead;

#ifndef BSG_REFERENCE
#undef START_LEXER
#define START_LEXER()                                                                         \
  bool result = false, skip = false, accepted = false;                                        \
  __attribute__((unused)) bool eof = false;                                                   \
  int32_t lookahead = lexer->lookahead;                                                       \
  BsgLexer *bl = (BsgLexer *)lexer;                                                           \
  const uint8_t *p, *pe;                                                                      \
  uint32_t steps = 0, accepted_at = 0;                                                        \
  BSG_LOAD()                                                                                  \
  goto start;                                                                                 \
  next_state:                                                                                 \
  if (__builtin_expect(p && p + 1 < pe && lookahead != '\n' && p[1] < 0x80, 1)) {             \
    p++;                                                                                      \
    steps++;                                                                                  \
    lookahead = *p;                                                                           \
    if (skip) {                                                                               \
      BSG_SYNC()                                                                              \
      bl->token_start = bl->current;                                                          \
    }                                                                                         \
  } else {                                                                                    \
    BSG_SYNC()                                                                                \
    lexer->advance(lexer, skip);                                                              \
    lookahead = lexer->lookahead;                                                             \
    BSG_LOAD()                                                                                \
  }                                                                                           \
  start:                                                                                      \
  skip = false;

#undef ACCEPT_TOKEN
#define ACCEPT_TOKEN(symbol_value)                                                            \
  result = true;                                                                              \
  lexer->result_symbol = symbol_value;                                                        \
  if (bl->range_index == 0) {                                                                 \
    accepted = true;                                                                          \
    accepted_at = steps;                                                                      \
  } else {                                                                                    \
    BSG_SYNC()                                                                                \
    lexer->mark_end(lexer);                                                                   \
  }

#undef END_STATE
#define END_STATE()                                                                           \
  {                                                                                           \
    BSG_SYNC()                                                                                \
    return result;                                                                            \
  }

// Generated code starts every state with `eof = lexer->eof(lexer);`. Only a zero lookahead can be the
// end of input, so skip the call otherwise.
#define eof(l) result_symbol, eof = lookahead == 0 && bsg_lexer_eof(l)
#endif

#endif
