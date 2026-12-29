#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "update_delta.h"

static unsigned char *read_file(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  long n = -1;
  if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
  unsigned char *data = NULL;
  if (n >= 0 && fseek(f, 0, SEEK_SET) == 0) {
    data = malloc(n ? (size_t)n : 1);
    if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
      free(data);
      data = NULL;
    }
  }
  fclose(f);
  if (data) *size = (size_t)n;
  return data;
}

static unsigned char *installed(void *ctx, const char *relative, size_t *size) {
  const char *root = ctx;
  char path[4096];
  int n = snprintf(path, sizeof(path), "%s/%s", root, relative);
  return n >= 0 && (size_t)n < sizeof(path) ? read_file(path, size) : NULL;
}

static int write_made(void *ctx, const unsigned char *data, size_t size) {
  return fwrite(data, 1, size, ctx) == size;
}

int main(int argc, char **argv) {
  if (argc != 5) return 2;
  size_t length = 0;
  unsigned char *delta = read_file(argv[2], &length);
  FILE *out = fopen(argv[3], "wb");
  if (!delta || !out) {
    if (out) fclose(out);
    free(delta);
    return 2;
  }
  const char *error = ud_apply(delta, length, installed, argv[1], write_made, out,
                               (uint64_t)strtoull(argv[4], NULL, 10));
  int closed = fclose(out);
  free(delta);
  if (error) fprintf(stderr, "%s\n", error);
  return error || closed != 0;
}
