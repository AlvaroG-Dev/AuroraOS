// kernel/random.c — CSPRNG del kernel. Ver random.h.
#include "random.h"
#include "cpu.h"
#include "klog.h"
#include "sha256.h"
#include "spinlock.h"
#include "string.h"
#include "test.h"

static spinlock_t g_rng_lock;
static uint8_t g_key[32];
static uint64_t g_ctr;
static volatile uint64_t g_acc[8]; // entropía pendiente (se escribe desde IRQ)
static volatile uint32_t g_acc_n;
static uint32_t g_calls;
static int g_inited;
static int g_hw_rdseed, g_hw_rdrand;

// ---------------------------------------------------------------------------
// ChaCha20 (RFC 8439): un bloque de 64 bytes.
// ---------------------------------------------------------------------------
#define ROTL32(v, n) (((v) << (n)) | ((v) >> (32 - (n))))
#define QR(a, b, c, d)                                                         \
  do {                                                                         \
    a += b; d ^= a; d = ROTL32(d, 16);                                         \
    c += d; b ^= c; b = ROTL32(b, 12);                                         \
    a += b; d ^= a; d = ROTL32(d, 8);                                          \
    c += d; b ^= c; b = ROTL32(b, 7);                                          \
  } while (0)

static void chacha20_block(const uint8_t key[32], uint32_t counter,
                           const uint32_t nonce[3], uint8_t out[64]) {
  uint32_t s[16], x[16];
  s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
  for (int i = 0; i < 8; i++) {
    s[4 + i] = (uint32_t)key[4 * i] | (uint32_t)key[4 * i + 1] << 8 |
               (uint32_t)key[4 * i + 2] << 16 | (uint32_t)key[4 * i + 3] << 24;
  }
  s[12] = counter;
  s[13] = nonce[0]; s[14] = nonce[1]; s[15] = nonce[2];
  for (int i = 0; i < 16; i++)
    x[i] = s[i];
  for (int r = 0; r < 10; r++) {
    QR(x[0], x[4], x[8], x[12]);
    QR(x[1], x[5], x[9], x[13]);
    QR(x[2], x[6], x[10], x[14]);
    QR(x[3], x[7], x[11], x[15]);
    QR(x[0], x[5], x[10], x[15]);
    QR(x[1], x[6], x[11], x[12]);
    QR(x[2], x[7], x[8], x[13]);
    QR(x[3], x[4], x[9], x[14]);
  }
  for (int i = 0; i < 16; i++)
    x[i] += s[i];
  memcpy(out, x, 64); // x86 ya es little-endian
}

// ---------------------------------------------------------------------------
// Fuentes de hardware (detectadas por CPUID; sin ellas, solo jitter/eventos)
// ---------------------------------------------------------------------------
static inline uint64_t rdtsc64(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

static int hw_draw(uint64_t *v) {
  for (int i = 0; i < 16; i++) {
    unsigned char ok;
    uint64_t r;
    if (g_hw_rdseed) {
      __asm__ volatile("rdseed %0; setc %1" : "=r"(r), "=qm"(ok)::"cc");
    } else if (g_hw_rdrand) {
      __asm__ volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok)::"cc");
    } else {
      return 0;
    }
    if (ok) {
      *v = r;
      return 1;
    }
    __asm__ volatile("pause");
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Pool
// ---------------------------------------------------------------------------
void random_add_entropy(uint64_t v) {
  uint32_t n = __atomic_fetch_add(&g_acc_n, 1, __ATOMIC_RELAXED);
  uint64_t t = rdtsc64();
  uint64_t old = g_acc[n & 7];
  old = ((old << 7) | (old >> 57)) ^ v ^ (t * 0x9E3779B97F4A7C15ULL);
  g_acc[n & 7] = old; // carrera tolerada: solo añade mezcla
}

// Con g_rng_lock tomado: funde la entropía pendiente en la clave.
static void fold_locked(uint64_t extra) {
  sha256_ctx_t c;
  uint8_t dig[32];
  uint64_t acc[8];
  for (int i = 0; i < 8; i++)
    acc[i] = g_acc[i];
  sha256_init(&c);
  sha256_update(&c, g_key, 32);
  sha256_update(&c, (const uint8_t *)acc, sizeof(acc));
  sha256_update(&c, (const uint8_t *)&extra, 8);
  sha256_update(&c, (const uint8_t *)&g_ctr, 8);
  sha256_final(&c, dig);
  memcpy(g_key, dig, 32);
  g_acc_n = 0;
  memset(dig, 0, sizeof(dig));
}

void random_init(void) {
  unsigned long fl = spin_lock_irqsave(&g_rng_lock);
  if (g_inited) {
    spin_unlock_irqrestore(&g_rng_lock, fl);
    return;
  }
  g_inited = 1;
  spin_unlock_irqrestore(&g_rng_lock, fl);

  uint32_t a, b, c, d;
  cpuid(1, 0, &a, &b, &c, &d);
  g_hw_rdrand = (c >> 30) & 1;
  cpuid(0, 0, &a, &b, &c, &d);
  if (a >= 7) {
    cpuid(7, 0, &a, &b, &c, &d);
    g_hw_rdseed = (b >> 18) & 1;
  }

  // Jitter de TSC: 1024 medidas del tiempo de un trabajo dependiente de memoria.
  static volatile uint64_t scratch[64];
  uint64_t jit = 0;
  for (int i = 0; i < 1024; i++) {
    uint64_t t0 = rdtsc64();
    for (int k = 0; k < 16; k++)
      scratch[(t0 + k) & 63] += t0 ^ jit;
    uint64_t dt = rdtsc64() - t0;
    jit = ((jit << 5) | (jit >> 59)) ^ dt;
    random_add_entropy(dt ^ ((uint64_t)i << 32));
  }

  int hw_ok = 0;
  uint64_t first = 0;
  for (int i = 0; i < 8; i++) {
    uint64_t v;
    if (hw_draw(&v)) {
      if (i == 0)
        first = v;
      else if (v != first)
        hw_ok = 1; // descarta fuentes rotas que devuelven siempre lo mismo
      random_add_entropy(v);
    }
  }
  if (!hw_ok) {
    g_hw_rdseed = g_hw_rdrand = 0;
  }

  fl = spin_lock_irqsave(&g_rng_lock);
  fold_locked(jit);
  spin_unlock_irqrestore(&g_rng_lock, fl);
  LOG_INFO("[SEC] random: ChaCha20, RDSEED=%d RDRAND=%d (%s)", g_hw_rdseed,
           g_hw_rdrand,
           hw_ok ? "semilla hardware + jitter" : "solo jitter TSC y eventos");
}

int random_hw_seeded(void) { return g_hw_rdseed || g_hw_rdrand; }

void random_bytes(void *buf, size_t n) {
  if (!g_inited)
    random_init();
  uint8_t *out = (uint8_t *)buf;
  while (n) {
    uint8_t blk[64];
    uint32_t nonce[3];
    uint64_t hw = 0;
    int have_hw = 0;
    if (((g_calls + 1) & 63) == 0)
      have_hw = hw_draw(&hw);

    unsigned long fl = spin_lock_irqsave(&g_rng_lock);
    g_calls++;
    if (have_hw)
      random_add_entropy(hw);
    if (g_acc_n >= 64 || have_hw)
      fold_locked(rdtsc64());
    nonce[0] = (uint32_t)g_ctr;
    nonce[1] = (uint32_t)(g_ctr >> 32);
    nonce[2] = 0;
    g_ctr++;
    chacha20_block(g_key, 0, nonce, blk);
    // Lo que pase de 32 bytes sale de los bloques siguientes de la misma clave, ya sin
    // el cerrojo.
    uint8_t key[32];
    if (n > 32)
      memcpy(key, g_key, 32);
    memcpy(g_key, blk, 32); // borrado rápido de clave: la salida no revela la clave
    spin_unlock_irqrestore(&g_rng_lock, fl);

    size_t c = n < 32 ? n : 32;
    memcpy(out, blk + 32, c);
    out += c;
    n -= c;
    if (n) {
      for (uint32_t k = 1; n && k < 256; k++) {
        c = n < 64 ? n : 64;
        if (c == 64) {
          chacha20_block(key, k, nonce, out);
        } else {
          chacha20_block(key, k, nonce, blk);
          memcpy(out, blk, c);
        }
        out += c;
        n -= c;
      }
      memset(key, 0, sizeof(key));
      __asm__ volatile("" : : "r"(key) : "memory");
    }
    memset(blk, 0, sizeof(blk));
    __asm__ volatile("" : : "r"(blk) : "memory");
  }
}

uint64_t random_u64(void) {
  uint64_t v;
  random_bytes(&v, sizeof(v));
  return v;
}
uint32_t random_u32(void) {
  uint32_t v;
  random_bytes(&v, sizeof(v));
  return v;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
static void random_selftest(void) {
  // Vector de RFC 8439 §2.3.2 (clave 00..1f, contador 1).
  uint8_t key[32], out[64];
  for (int i = 0; i < 32; i++)
    key[i] = (uint8_t)i;
  uint32_t nonce[3] = {0x09000000, 0x4a000000, 0};
  chacha20_block(key, 1, nonce, out);
  static const uint8_t exp[16] = {0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15,
                                  0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4};
  TEST_ASSERT(memcmp(out, exp, 16) == 0, "chacha20: vector RFC 8439");

  // Sin repeticiones en 512 bloques de 32 bytes.
  static uint8_t blocks[512][32];
  int dup = 0;
  for (int i = 0; i < 512; i++) {
    random_bytes(blocks[i], 32);
    for (int j = 0; j < i; j++)
      if (memcmp(blocks[i], blocks[j], 32) == 0)
        dup++;
  }
  TEST_ASSERT(dup == 0, "random: sin bloques repetidos");

  // Equilibrio de bits en 8 KiB: entre 48% y 52%.
  static uint8_t big[8192];
  random_bytes(big, sizeof(big));
  uint32_t ones = 0;
  for (size_t i = 0; i < sizeof(big); i++)
    for (uint8_t b = big[i]; b; b &= (uint8_t)(b - 1))
      ones++;
  uint32_t total = (uint32_t)sizeof(big) * 8;
  TEST_ASSERT(ones > total * 48 / 100 && ones < total * 52 / 100,
              "random: bits equilibrados");

  // Tamaños no múltiplos de 32 y el relleno final.
  uint8_t tail[37];
  memset(tail, 0, sizeof(tail));
  random_bytes(tail, sizeof(tail));
  int nz = 0;
  for (size_t i = 33; i < sizeof(tail); i++)
    nz |= tail[i];
  TEST_ASSERT(nz != 0, "random: cola de 37 bytes rellenada");
}
REGISTER_TEST("random: chacha20 y CSPRNG", random_selftest);
