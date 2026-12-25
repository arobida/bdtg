// Parses every known file under a directory, up to a per-language budget, to collect a PGO profile.
#define BSG_TRAIN
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tree_sitter/api.h>
#include "../csrc/langs.h"
size_t bsg_parse(uint32_t, const uint8_t *, size_t, const uint32_t *, size_t);
static size_t used[BSG_BUILTIN];
static int visit(const char *path, const struct stat *st, int type, struct FTW *f) {
  const char *dot = strrchr(path + f->base, '.');
  if (type != FTW_F || !dot || st->st_size == 0 || st->st_size > 400000) return 0;
  char key[40];
  if (snprintf(key, sizeof key, " %s ", dot + 1) >= (int)sizeof key) return 0;
  for (uint32_t i = 0; i < BSG_BUILTIN; i++) {
    if (!strstr(bsg_exts[i].exts, key)) continue;
    if (used[i] > 6000000) return 0;
    uint8_t *b = malloc(st->st_size);
    FILE *in = fopen(path, "rb");
    if (in) { size_t n = fread(b, 1, st->st_size, in); fclose(in); if (bsg_parse(i, b, n, NULL, 0)) used[i] += n; }
    free(b);
    return 0;
  }
  return 0;
}
int main(int argc, char **argv) {
  if (argc < 2 || nftw(argv[1], visit, 32, FTW_PHYS)) return 1;
  char out[4096];
  snprintf(out, sizeof out, "%s", argv[0]); strcat(out, "ed");  // .../train -> .../trained
  FILE *f = fopen(out, "w");
  for (uint32_t i = 0; i < BSG_BUILTIN; i++) if (used[i] > 200000) {
    fprintf(stderr, "trained %s on %zu KB\n", bsg_exts[i].name, used[i] / 1000);
    fprintf(f, "csrc/langs/%s_parser.c\n", bsg_exts[i].name);
    char s[128]; snprintf(s, sizeof s, "csrc/langs/%s_scanner.c", bsg_exts[i].name);
    FILE *t = fopen(s, "r"); if (t) { fclose(t); fprintf(f, "%s\n", s); }
  }
  return fclose(f);
}
