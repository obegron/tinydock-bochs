// append FILE...: 12 unchanged files of the image, one for each case: is what was
// appended there for a file that was open before, one opened after, and a mapping?
// See Module.tdCacheFiles in the README. Prints ZEROS where not.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>
int main(int c, char **v) { int a = 1; for (int mode = 0; mode < 12 && a < c; mode++, a++) { const char *f = v[a]; struct stat s; stat(f, &s); long n = s.st_size; char b[400000];
  int r = open(f, O_RDONLY); if (mode & 1) read(r, b, 100); if (mode & 2) pread(r, b, 100, n - 100); if ((mode & 12) == 8) sleep(1);
  int w = open(f, O_WRONLY | (mode & 4 ? 0 : O_APPEND)); if (mode & 4) lseek(w, n, SEEK_SET); write(w, "hello", 5); close(w); struct stat t; fstat(r, &t);
  char e[6] = {0}; long k = pread(r, e, 5, n); int r2 = open(f, O_RDONLY); char e2[6] = {0}; long k2 = pread(r2, e2, 5, n); char *m = mmap(0, n + 5, PROT_READ, MAP_SHARED, r2, 0); 
  printf("%d: first %d, tail %d, append %d, wait %d: size %ld at %ld -> %ld, old fd %ld %s, new fd %ld %s, mapping %s\n", mode, mode & 1, !!(mode & 2), !(mode & 4), (mode & 12) == 8, n, n % 4096, (long) t.st_size, k, !strcmp(e, "hello") ? "ok" : "ZEROS", k2, !strcmp(e2, "hello") ? "ok" : "ZEROS", !memcmp(m + n, "hello", 5) ? "ok" : "ZEROS"); } }
