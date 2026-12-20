/* "Otro sistema" EFI de prueba: escribe un marcador por COM1 y por la consola y sale. */
typedef unsigned long long UINTN;
typedef unsigned short CHAR16;
typedef struct { void *a; long long (*OutputString)(void *, CHAR16 *); } TXT;
typedef struct { char hdr[24]; void *fw; unsigned int rev; void *h1; void *in; void *h2; TXT *out; } ST;
static void ser(const char *s) {
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    __asm__ volatile("outb %0, %1" : : "a"(c), "Nd"((unsigned short)0x3F8));
  }
}
long long efi_main(void *h, ST *st) {
  (void)h;
  ser("\r\nEFI-FAKE: OTRO-SISTEMA-ARRANCADO\r\n");
  static CHAR16 m[] = {'F','A','K','E',' ','O','S','\r','\n',0};
  st->out->OutputString(st->out, m);
  for (volatile int i = 0; i < 50000000; i++) {}
  return 0;
}
