#include "ulib.h"

int main() {
  // Example:
  // printf("pid = %d\n", getpid());
  uint64_t t0 = uptime();
  sleep(1);
  uint64_t t1 = uptime();

  // printf("uptime: %llu ms\n", (unsigned long long)(t1 - t0));
  if (t1 - t0 < 1000) {
    kputc('E');
    return -1;
  } else if (t1 - t0 > 1100) {
    kputc('L');
    return -1;
  } else {
    kputc('O');
  }
  return 0;
}
