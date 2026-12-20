// privro_test: MAP_PRIVATE de solo lectura ve lo que otro proceso escribe en el
// fichero (Linux: page cache compartida hasta la primera escritura). Wine mapea
// asi la memoria de sesion de wineserver.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int ok, bad;
#define CHECK(c, m) do { if (c) { ok++; printf("  ok  %s\n", m); } else { bad++; printf("  FALLO %s\n", m); } } while (0)

// Uso: privro_test [directorio] (por omision /tmp; con /data prueba ext2).
int main(int argc, char **argv) {
    // privro_test --touch FICHERO SEG: mapea MAP_PRIVATE, lee todas las paginas
    // y espera (para medir cuanta memoria cuestan N procesos con la misma lib).
    if (argc == 4 && !strcmp(argv[1], "--touch")) {
        int f = open(argv[2], O_RDONLY);
        off_t sz = f >= 0 ? lseek(f, 0, SEEK_END) : -1;
        unsigned char *m = sz > 0 ? mmap(NULL, sz, PROT_READ, MAP_PRIVATE, f, 0) : MAP_FAILED;
        if (m == MAP_FAILED) { perror("touch"); return 1; }
        unsigned sum = 0;
        for (off_t i = 0; i < sz; i += 4096) sum += m[i];
        printf("touch %s %ld KiB sum %u\n", argv[2], (long)(sz >> 10), sum);
        fflush(stdout);
        sleep(atoi(argv[3]));
        return 0;
    }
    char path[256];
    snprintf(path, sizeof(path), "%s/privroXXXXXX", argc > 1 ? argv[1] : "/tmp");
    int fd = mkstemp(path);
    unlink(path);
    if (fd < 0 || ftruncate(fd, 3 * 4096)) { perror("tmp"); return 1; }
    volatile unsigned *w = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile unsigned *r = mmap(NULL, 3 * 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(w != MAP_FAILED && r != MAP_FAILED, "mmap");
    w[0] = 1;
    CHECK(r[0] == 1, "lectura inicial");
    w[0] = 2;
    CHECK(r[0] == 2, "ve escritura posterior (misma pagina ya leida)");
    pid_t p = fork();
    if (p == 0) { w[1024] = 77; _exit(0); }
    waitpid(p, NULL, 0);
    CHECK(r[1024] == 77, "ve escritura de otro proceso");
    volatile unsigned *r2 = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 4096);
    CHECK(r2 != MAP_FAILED && r2[0] == 77, "con offset");
    p = fork();
    if (p == 0) { _exit(r[0] == 2 ? 0 : 1); }
    int st; waitpid(p, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "hijo hereda la vista");
    CHECK(mprotect((void *)r, 4096, PROT_READ | PROT_WRITE) == 0, "mprotect escritura");
    ((unsigned *)r)[0] = 5;
    CHECK(w[0] == 2, "escribir la privada no toca el fichero");
    w[0] = 9;
    CHECK(r[0] == 5, "la privada ya es copia");
    CHECK(r[1024] == 77, "resto sigue igual");
    char buf[8];
    if (pread(fd, buf, 4, 0) != 4) bad++;
    CHECK(*(unsigned *)buf == 9, "pread coherente");
    // MAP_PRIVATE escribible (Wine mapea asi sus vistas): COW por pagina.
    volatile unsigned *pw = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(pw != MAP_FAILED && pw[0] == 9, "privada RW lee el fichero");
    w[0] = 10;
    CHECK(pw[0] == 10, "privada RW ve escritura posterior");
    pw[0] = 11;
    CHECK(w[0] == 10, "escribir privada RW no toca el fichero");
    w[0] = 12; w[1024] = 13;
    CHECK(pw[0] == 11 && pw[1024] == 13, "pagina copiada fija, la otra sigue compartida");
    p = fork();
    if (p == 0) { pw[2048] = 1; _exit(pw[0] == 11 && w[2048] == 0 ? 0 : 1); }
    waitpid(p, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork + COW en el hijo");
    CHECK(pw[2048] == 0, "el padre no ve la copia del hijo");
    CHECK(munmap((void *)pw, 3 * 4096) == 0, "munmap");
    // Biblioteca tipica: fichero con final parcial, solo MAP_PRIVATE, dos
    // procesos; write() posterior se ve en paginas sin copiar.
    {
        char p2[256];
        snprintf(p2, sizeof(p2), "%s/privlibXXXXXX", argc > 1 ? argv[1] : "/tmp");
        int lf = mkstemp(p2);
        static unsigned char data[2 * 4096 + 100];
        for (unsigned i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i * 7 + 3);
        CHECK(lf >= 0 && write(lf, data, sizeof(data)) == (ssize_t)sizeof(data), "lib: crear");
        close(lf);
        lf = open(p2, O_RDONLY);
        unsigned char *a = mmap(NULL, 3 * 4096, PROT_READ, MAP_PRIVATE, lf, 0);
        unsigned char *b = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, lf, 0);
        CHECK(a != MAP_FAILED && b != MAP_FAILED, "lib: mmap");
        CHECK(memcmp(a, data, sizeof(data)) == 0, "lib: contenido");
        int z = 1;
        for (unsigned i = sizeof(data); i < 3 * 4096; i++) if (a[i]) z = 0;
        CHECK(z, "lib: final de pagina a ceros");
        b[5] = 0xAA; b[2 * 4096 + 50] = 0xBB;
        CHECK(a[5] == data[5] && a[2 * 4096 + 50] == data[2 * 4096 + 50], "lib: COW no toca la otra vista");
        p = fork();
        if (p == 0) {
            unsigned char *c = mmap(NULL, 3 * 4096, PROT_READ, MAP_PRIVATE, lf, 0);
            _exit(c != MAP_FAILED && memcmp(c, data, sizeof(data)) == 0 && b[5] == 0xAA ? 0 : 1);
        }
        waitpid(p, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "lib: otro proceso ve el fichero intacto");
        unsigned char rb[16];
        CHECK(pread(lf, rb, 16, 0) == 16 && memcmp(rb, data, 16) == 0, "lib: pread intacto");
        int wf = open(p2, O_WRONLY);
        unsigned char nv = 0x5C;
        CHECK(wf >= 0 && pwrite(wf, &nv, 1, 4096 + 9) == 1, "lib: pwrite");
        CHECK(a[4096 + 9] == 0x5C && b[4096 + 9] == 0x5C, "lib: vistas ven el write()");
        CHECK(b[5] == 0xAA, "lib: pagina copiada no cambia");
        close(wf);
        munmap(a, 3 * 4096); munmap(b, 3 * 4096);
        close(lf);
        unlink(p2);
    }
    printf("PRIVRO-TEST: %d ok, %d fallos%s\n", ok, bad, bad ? "" : " ALL PASS");
    return bad != 0;
}
