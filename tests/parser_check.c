// Print a hash of the tree for each file named on stdin as "LANGUAGE_ID PATH".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
size_t bsg_parse(uint32_t, const uint8_t *, size_t, const uint32_t *, size_t);
void bsg_take(uint8_t *, size_t);
int main(void) {
  char line[4200], path[4096];
  uint32_t lang;
  while (fgets(line, sizeof line, stdin)) {
    if (sscanf(line, "%u %4095[^\n]", &lang, path) != 2) return 1;
    FILE *f = fopen(path, "rb");
    if (!f) continue;
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    rewind(f);
    uint8_t *src = malloc(len + 1);
    len = fread(src, 1, len, f);
    fclose(f);
    size_t n = bsg_parse(lang, src, len, NULL, 0);
    uint64_t *nodes = calloc(n + 1, 32), h = n;
    bsg_take((uint8_t *)nodes, n);
    for (size_t i = 0; i < n * 4; i++) { h = (h ^ nodes[i]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    printf("%016llx %zu %s\n", (unsigned long long)h, n, line);
    free(nodes);
    free(src);
  }
}
