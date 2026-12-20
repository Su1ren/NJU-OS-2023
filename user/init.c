#include "ulib.h"

int main() {
  if (kill(12345) != -1) {
    kputc('F');
    return -1;
  }
  kputc('K');
  kill(getpid());
  kputc('!'); // kill(self) 成功时不应返回到这里
  return -1;
}
