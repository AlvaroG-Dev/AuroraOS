// user/glibc/apps/hello_glibc/main.c
//
// Primer binario estático compilado con glibc.
// Depende del auxv que process.c construye en setup_arg_block:
//   AT_PHDR, AT_PHNUM, AT_PHENT, AT_PAGESZ, AT_ENTRY, AT_RANDOM, AT_EXECFN.
//
// Si imprime las dos líneas y sale con código 0, el ABI Linux del kernel
// es suficiente para que glibc complete __libc_start_main.

#include <stdio.h>
#include <unistd.h>

int main(void) {
  printf("hello from glibc (pid=%d)\n", (int)getpid());
  fflush(stdout);
  write(1, "glibc: write(2) directo OK\n", 27);
  return 0;
}