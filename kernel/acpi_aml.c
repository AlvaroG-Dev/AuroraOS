// kernel/acpi_aml.c
// Intérprete AML. Ver acpi_aml.h para alcance.
//
// Correcciones respecto a la versión anterior:
//   * PkgLength multi-byte: 4 bits en el primer byte, no 6.
//   * If/While: el Predicate va DENTRO del PkgLength, después de él.
//   * PackageOp: NumElements es 1 byte (no variable).
//   * TermList: ya no aborta ante un opcode desconocido; lo salta.
//   * +20 opcodes nuevos (IndexField, BankField, CreateField, etc.).
//   * _OSI implementado.
//   * OperationRegion (SystemMemory/SystemIO/PCI_Config) usable.

#include "acpi_aml.h"
#include "acpi.h"
#include "heap.h"
#include "io.h"
#include "klog.h"
#include "paging.h"
#include "string.h"
#include "sched.h"
#include "cmdline.h"

// ===========================================================================
// Opcodes AML — referencias: ACPI 6.4 §20.2
// ===========================================================================
// Simple data
#define AML_ZERO_OP 0x00
#define AML_ONE_OP 0x01
#define AML_ALIAS_OP 0x06
#define AML_NAME_OP 0x08
#define AML_BYTE_PREFIX 0x0A
#define AML_WORD_PREFIX 0x0B
#define AML_DWORD_PREFIX 0x0C
#define AML_STRING_PREFIX 0x0D
#define AML_QWORD_PREFIX 0x0E

// Namespace modifiers
#define AML_SCOPE_OP 0x10
#define AML_BUFFER_OP 0x11
#define AML_PACKAGE_OP 0x12
#define AML_VAR_PACKAGE_OP 0x13
#define AML_METHOD_OP 0x14
#define AML_EXTERNAL_OP 0x15

// Extended prefix (0x5B)
#define AML_EXT_OP_PREFIX 0x5B
#define AML_EXT_MUTEX_OP 0x01
#define AML_EXT_EVENT_OP 0x02
#define AML_EXT_COND_REF_OF 0x12
#define AML_EXT_CREATE_FIELD 0x13
#define AML_EXT_LOAD_TABLE 0x1F
#define AML_EXT_LOAD 0x20
#define AML_EXT_STALL 0x21
#define AML_EXT_SLEEP 0x22
#define AML_EXT_ACQUIRE 0x23
#define AML_EXT_SIGNAL 0x24
#define AML_EXT_WAIT 0x25
#define AML_EXT_RESET 0x26
#define AML_EXT_RELEASE 0x27
#define AML_EXT_FROM_BCD 0x28
#define AML_EXT_TO_BCD 0x29
#define AML_EXT_UNLOAD 0x2A
#define AML_EXT_REVISION 0x30
#define AML_EXT_DEBUG 0x31
#define AML_EXT_FATAL 0x32
#define AML_EXT_TIMER 0x33
#define AML_EXT_OPREGION 0x80
#define AML_EXT_FIELD 0x81
#define AML_EXT_DEVICE 0x82
#define AML_EXT_PROCESSOR 0x83
#define AML_EXT_POWERRES 0x84
#define AML_EXT_THERMALZONE 0x85
#define AML_EXT_INDEX_FIELD 0x86
#define AML_EXT_BANK_FIELD 0x87

// Term obj
#define AML_STORE_OP 0x70
#define AML_REF_OF_OP 0x71
#define AML_ADD_OP 0x72
#define AML_CONCAT_OP 0x73
#define AML_SUBTRACT_OP 0x74
#define AML_INCREMENT_OP 0x75
#define AML_DECREMENT_OP 0x76
#define AML_MULTIPLY_OP 0x77
#define AML_DIVIDE_OP 0x78
#define AML_SHIFT_LEFT_OP 0x79
#define AML_SHIFT_RIGHT_OP 0x7A
#define AML_AND_OP 0x7B
#define AML_NAND_OP 0x7C
#define AML_OR_OP 0x7D
#define AML_NOR_OP 0x7E
#define AML_XOR_OP 0x7F
#define AML_NOT_OP 0x80
#define AML_BITWISE_NOT_OP 0x80
#define AML_FIND_SET_LEFT 0x81
#define AML_FIND_SET_RIGHT 0x82
#define AML_DEREF_OF_OP 0x83
#define AML_CONCAT_RES_OP 0x84
#define AML_MOD_OP 0x85
#define AML_NOTIFY_OP 0x86
#define AML_SIZE_OF_OP 0x87
#define AML_INDEX_OP 0x88
#define AML_MATCH_OP 0x89
#define AML_CREATE_DWORD 0x8A
#define AML_CREATE_WORD 0x8B
#define AML_CREATE_BYTE 0x8C
#define AML_CREATE_BITFIELD 0x8D
#define AML_OBJECT_TYPE_OP 0x8E
#define AML_CREATE_QWORD 0x8F
#define AML_LAND_OP 0x90
#define AML_LOR_OP 0x91
#define AML_LNOT_OP 0x92
#define AML_LEQUAL_OP 0x93
#define AML_LGREATER_OP 0x94
#define AML_LLESS_OP 0x95
#define AML_TO_BUFFER_OP 0x96
#define AML_TO_DECSTRING_OP 0x97
#define AML_TO_HEXSTRING_OP 0x98
#define AML_TO_INTEGER_OP 0x99
#define AML_TO_STRING_OP 0x9C
#define AML_COPY_OBJECT_OP 0x9D
#define AML_MID_OP 0x9E
#define AML_CONTINUE_OP 0x9F
#define AML_IF_OP 0xA0
#define AML_ELSE_OP 0xA1
#define AML_WHILE_OP 0xA2
#define AML_NOOP_OP 0xA3
#define AML_RETURN_OP 0xA4
#define AML_BREAK_OP 0xA5
#define AML_BREAKPOINT_OP 0xCC
#define AML_ONES_OP 0xFF

// Métodos y Args/Locals: 0x60..0x6F son Arg0..6, Local0..7
#define AML_LOCAL0_OP 0x60
#define AML_LOCAL7_OP 0x67
#define AML_ARG0_OP 0x68
#define AML_ARG6_OP 0x6E

// Comparison operands (usados por Match)
#define AML_MTR_OP 0x00
#define AML_MEQ_OP 0x01
#define AML_MLE_OP 0x02
#define AML_MLT_OP 0x03
#define AML_MGE_OP 0x04
#define AML_MGT_OP 0x05

// ===========================================================================
// Estado global
// ===========================================================================
#define AML_MAX_NODES 8192
#define AML_EVAL_STACK 512
#define AML_MAX_LOCALS 8
#define AML_MAX_ARGS 7
#define AML_MAX_DEPTH 64         // profundidad de anidamiento de eval
#define AML_WHILE_MAX_ITER 10000 // guardarraíl anti bucles infinitos

static aml_node_t *g_root = NULL;
static aml_node_t *g_node_pool = NULL;
static int g_node_pool_used = 0;
static int g_ready = 0;

// ===========================================================================
// Memoria
// ===========================================================================
static aml_node_t *alloc_node(void) {
  if (!g_node_pool) {
    g_node_pool = (aml_node_t *)kmalloc(sizeof(aml_node_t) * AML_MAX_NODES);
    if (!g_node_pool)
      return NULL;
    memset(g_node_pool, 0, sizeof(aml_node_t) * AML_MAX_NODES);
  }
  if (g_node_pool_used >= AML_MAX_NODES)
    return NULL;
  aml_node_t *n = &g_node_pool[g_node_pool_used++];
  memset(n, 0, sizeof(*n));
  return n;
}

// Arena de evaluación (aml_scratch_begin/end): los temporales de una
// evaluación periódica no se acumulan en el heap.
#define AML_ARENA_SIZE (256 * 1024)
static uint8_t *g_arena;
static size_t g_arena_used;
static int g_arena_on;
static task_t *g_arena_owner; // solo el hilo que abrió el arena lo usa
static volatile int g_arena_busy;

static void *aml_alloc(size_t n) {
  n = (n + 15) & ~(size_t)15;
  if (g_arena_on && g_arena && g_arena_owner == sched_current() &&
      g_arena_used + n <= AML_ARENA_SIZE) {
    void *p = g_arena + g_arena_used;
    g_arena_used += n;
    return p;
  }
  return kmalloc(n);
}

static int in_arena(const void *p) {
  return g_arena && (const uint8_t *)p >= g_arena &&
         (const uint8_t *)p < g_arena + AML_ARENA_SIZE;
}

static void aml_free(void *p) {
  if (p && !in_arena(p))
    kfree(p);
}

void aml_scratch_begin(void) {
  while (__sync_lock_test_and_set(&g_arena_busy, 1))
    sched_yield();
  if (!g_arena)
    g_arena = (uint8_t *)kmalloc(AML_ARENA_SIZE);
  g_arena_used = 0;
  g_arena_owner = sched_current();
  g_arena_on = g_arena != NULL;
}

void aml_scratch_end(void) {
  g_arena_on = 0;
  g_arena_used = 0;
  g_arena_owner = NULL;
  __sync_lock_release(&g_arena_busy);
}

static aml_object_t *alloc_obj(aml_type_t type) {
  aml_object_t *o = (aml_object_t *)aml_alloc(sizeof(aml_object_t));
  if (!o)
    return NULL;
  memset(o, 0, sizeof(*o));
  o->type = type;
  return o;
}

static aml_object_t *make_integer(uint64_t v) {
  aml_object_t *o = alloc_obj(AML_INTEGER);
  if (o)
    o->integer = v;
  return o;
}

static aml_object_t *make_string(const char *s, uint32_t len) {
  aml_object_t *o = alloc_obj(AML_STRING);
  if (!o)
    return NULL;
  o->string.data = (char *)aml_alloc(len + 1);
  if (!o->string.data) {
    aml_free(o);
    return NULL;
  }
  memcpy(o->string.data, s, len);
  o->string.data[len] = '\0';
  o->string.len = len;
  return o;
}

static aml_object_t *make_buffer(const uint8_t *data, uint32_t len) {
  aml_object_t *o = alloc_obj(AML_BUFFER);
  if (!o)
    return NULL;
  o->buffer.data = (uint8_t *)aml_alloc(len ? len : 1);
  if (!o->buffer.data) {
    aml_free(o);
    return NULL;
  }
  if (len && data)
    memcpy(o->buffer.data, data, len);
  o->buffer.len = len;
  return o;
}

static aml_object_t *make_package(uint32_t count) {
  aml_object_t *o = alloc_obj(AML_PACKAGE);
  if (!o)
    return NULL;
  o->package.count = count;
  if (count == 0) {
    o->package.elems = NULL;
    return o;
  }
  o->package.elems =
      (aml_object_t **)aml_alloc(sizeof(aml_object_t *) * count);
  if (!o->package.elems) {
    aml_free(o);
    return NULL;
  }
  memset(o->package.elems, 0, sizeof(aml_object_t *) * count);
  return o;
}

// ===========================================================================
// Namespace
// ===========================================================================
static aml_node_t *find_child(aml_node_t *parent, const char *name) {
  if (!parent)
    return NULL;
  for (aml_node_t *c = parent->children; c; c = c->sibling) {
    if (memcmp(c->name, name, 4) == 0)
      return c;
  }
  return NULL;
}

// Crea/encuentra un nodo por path absoluto tipo "\_SB_.PCI0.RP01".
// Los segmentos de menos de 4 chars se rellenan con '_'.
static aml_node_t *ensure_path(const char *path) {
  if (!g_root)
    return NULL;
  aml_node_t *cur = g_root;
  const char *p = path;
  while (*p == '\\')
    p++;
  while (*p) {
    char name[5] = {'_', '_', '_', '_', '\0'};
    int n = 0;
    while (*p && *p != '.' && n < 4)
      name[n++] = *p++;
    while (*p && *p != '.')
      p++;
    if (n == 0)
      break;
    if (*p == '.')
      p++;
    aml_node_t *child = find_child(cur, name);
    if (!child) {
      child = alloc_node();
      if (!child)
        return NULL;
      memcpy(child->name, name, 5);
      child->parent = cur;
      child->sibling = cur->children;
      cur->children = child;
    }
    cur = child;
  }
  return cur;
}

// Convierte un path normalizado a array de 4-char names. Cuenta segmentos.
static int path_segments(const char *path, char (*out)[5], int max) {
  int n = 0;
  const char *p = path;
  while (*p == '\\' || *p == '^')
    p++;
  while (*p && n < max) {
    char name[5] = {'_', '_', '_', '_', '\0'};
    int k = 0;
    while (*p && *p != '.' && k < 4)
      name[k++] = *p++;
    while (*p && *p != '.')
      p++;
    if (*p == '.')
      p++;
    memcpy(out[n], name, 5);
    n++;
  }
  return n;
}

// Busca un nodo por path absoluto sin crear nada.
static aml_node_t *lookup_path_abs(const char *path) {
  if (!g_root)
    return NULL;
  char segs[32][5];
  int n = path_segments(path, segs, 32);
  aml_node_t *cur = g_root;
  for (int i = 0; i < n; i++) {
    cur = find_child(cur, segs[i]);
    if (!cur)
      return NULL;
  }
  return cur;
}

// ===========================================================================
// PkgLength
// ===========================================================================
// Decodifica un PkgLength desde code[pos]. Actualiza pos tras el PkgLength.
// Devuelve el tamaño total del paquete (PkgLength inclusive).
static uint32_t decode_pkglength(const uint8_t *code, size_t len, size_t *pos) {
  if (*pos >= len)
    return 0;
  uint8_t b0 = code[*pos];
  int extra = (b0 >> 6) & 3;
  if (extra == 0) {
    (*pos)++;
    return (uint32_t)(b0 & 0x3F);
  }
  if (*pos + extra >= len) {
    (*pos)++;
    return 0;
  }
  uint32_t v = b0 & 0x0F;
  (*pos)++;
  for (int i = 0; i < extra; i++) {
    v |= ((uint32_t)code[*pos]) << (4 + i * 8);
    (*pos)++;
  }
  return v;
}

// ===========================================================================
// NameString / NameSeg
// ===========================================================================
// ===========================================================================
// NameString — Referencia a un objeto del namespace.
//
// Gramática AML (ACPI 6.4 §20.2.2):
//
//   NameString := <RootChar NamePath> | <PrefixPath NamePath>
//   NamePath   := NameSeg | DualNamePath | MultiNamePath | NullName
//   PrefixPath := Nothing | '^' PrefixPath
//   RootChar   := '\'
//   DualNamePath  := DualNamePrefix NameSeg NameSeg
//   MultiNamePath := MultiNamePrefix SegCount NameSeg(SegCount)
//   NullName      := 0x00
//
//   DualNamePrefix  := 0x2E
//   MultiNamePrefix := 0x2F
//
// La salida se normaliza a un string con prefijos '^'/'\\' seguidos de
// NameSegs separados por '.'. Ejemplos:
//   "\" + 0x2F 02 "_SB_" "PCI0"    → "\_SB_.PCI0"
//   "^" + 0x2E "PCI0" "HPET"       → "^PCI0.HPET"
//   "ABCD"                          → "ABCD"
//
// Errores:
//   -1  si el buffer de salida es demasiado pequeño
//   -1  si se sale de los límites de `code`
// ===========================================================================
static int read_namestring(const uint8_t *code, size_t len, size_t *pos,
                           char *out, size_t outsz) {
  if (!code || !pos || !out || outsz < 2)
    return -1;

  size_t o = 0;

  // ---------------------------------------------------------------------
  // 1. Prefijos: '\' (RootChar) y '^' (PrefixPath).
  //    Puede haber varios '^' seguidos, y opcionalmente un '\' al final.
  // ---------------------------------------------------------------------
  while (*pos < len && (code[*pos] == '\\' || code[*pos] == '^')) {
    if (o + 2 >= outsz)
      return -1;
    out[o++] = (char)code[(*pos)++];
  }

  if (*pos >= len) {
    // Prefijos sin NamePath. NameString vacío no es válido, pero no
    // dejamos el buffer sin NUL.
    out[o] = '\0';
    return -1;
  }

  // ---------------------------------------------------------------------
  // 2. NullName (0x00). Solo aparece como Target de algunos opcodes,
  //    pero por completitud lo soportamos.
  // ---------------------------------------------------------------------
  if (code[*pos] == 0x00) {
    (*pos)++;
    out[o] = '\0';
    return (int)o;
  }

  // ---------------------------------------------------------------------
  // 3. DualNamePrefix (0x2E): 2 NameSegs seguidos = 8 bytes.
  // ---------------------------------------------------------------------
  if (code[*pos] == 0x2E) {
    (*pos)++;
    for (int seg = 0; seg < 2; seg++) {
      if (*pos + 4 > len)
        return -1;
      if (o + 6 >= outsz) // 4 chars + '.' (o '\0') + margen
        return -1;
      for (int k = 0; k < 4; k++)
        out[o++] = (char)code[(*pos)++];
      if (seg == 0)
        out[o++] = '.';
    }
    out[o] = '\0';
    return (int)o;
  }

  // ---------------------------------------------------------------------
  // 4. MultiNamePrefix (0x2F): SegCount (1 byte) + N NameSegs (4N bytes).
  // ---------------------------------------------------------------------
  if (code[*pos] == 0x2F) {
    (*pos)++;
    if (*pos >= len)
      return -1;
    uint8_t n = code[(*pos)++];
    if (n == 0) {
      // MultiName con 0 segmentos: degenerado. Tratarlo como NullName.
      out[o] = '\0';
      return (int)o;
    }
    for (uint8_t seg = 0; seg < n; seg++) {
      if (*pos + 4 > len)
        return -1;
      if (o + 6 >= outsz)
        return -1;
      for (int k = 0; k < 4; k++)
        out[o++] = (char)code[(*pos)++];
      if (seg + 1 < n)
        out[o++] = '.';
    }
    out[o] = '\0';
    return (int)o;
  }

  // ---------------------------------------------------------------------
  // 5. NameSeg simple: exactamente 4 bytes.
  // ---------------------------------------------------------------------
  if (*pos + 4 > len)
    return -1;
  if (o + 5 >= outsz)
    return -1;
  for (int k = 0; k < 4; k++)
    out[o++] = (char)code[(*pos)++];
  out[o] = '\0';
  return (int)o;
}

// Resuelve un NameString relativo a `scope`, devolviendo el path
// absoluto (con '\' inicial). Maneja ^ y \.
static void resolve_name(aml_node_t *scope, const char *name, char *out,
                         size_t outsz) {
  size_t o = 0;
  const char *p = name;
  aml_node_t *base = scope;

  if (*p == '\\') {
    base = NULL;
    p++;
  } else {
    // Retroceder por cada ^
    while (*p == '^') {
      if (base && base->parent)
        base = base->parent;
      p++;
    }
  }

  out[o++] = '\\';

  // Path del scope base (de arriba hacia abajo)
  if (base && base != g_root) {
    // Recopilar segmentos en orden inverso
    char stack[32][5];
    int depth = 0;
    aml_node_t *n = base;
    while (n && n != g_root && depth < 32) {
      memcpy(stack[depth++], n->name, 4);
      stack[depth - 1][4] = '\0';
      n = n->parent;
    }
    // Escribir al revés
    for (int i = depth - 1; i >= 0; i--) {
      for (int k = 0; k < 4 && o + 1 < outsz; k++)
        out[o++] = stack[i][k];
      if (o + 1 < outsz)
        out[o++] = '.';
    }
  }

  // Añadir el nombre relativo
  while (*p && o + 1 < outsz)
    out[o++] = *p++;
  out[o] = '\0';
}

// ===========================================================================
// Parser: forward decls
// ===========================================================================
typedef struct {
  const uint8_t *data;
  size_t len;
  size_t pos;
  aml_node_t *scope;
} parse_ctx_t;

static aml_object_t *parse_term_arg(parse_ctx_t *c);
static void parse_term_list(parse_ctx_t *c, size_t end_pos);
static void parse_field_list(parse_ctx_t *c, size_t end_pos,
                             aml_node_t *region, uint8_t flags);

// ===========================================================================
// Parseo de elementos sueltos (data objects)
// ===========================================================================
// Forward declaration: method invocations inside data-object expressions must
// consume their encoded arguments so argument bytes are not reinterpreted as
// independent AML opcodes by the surrounding TermList parser.
static int aml_skip_term(parse_ctx_t *c, size_t limit, unsigned depth);

static aml_object_t *parse_data_object(parse_ctx_t *c) {
  if (c->pos >= c->len)
    return make_integer(0);
  uint8_t op = c->data[c->pos];

  switch (op) {
  case AML_ZERO_OP:
    c->pos++;
    return make_integer(0);
  case AML_ONE_OP:
    c->pos++;
    return make_integer(1);
  case AML_ONES_OP:
    c->pos++;
    return make_integer(0xFFFFFFFFFFFFFFFFULL);

  case AML_BYTE_PREFIX: {
    if (c->len - c->pos < 2) {
      c->pos = c->len;
      LOG_WARN("[AML] ByteConst truncado");
      return make_integer(0);
    }
    c->pos++;
    return make_integer(c->data[c->pos++]);
  }
  case AML_WORD_PREFIX: {
    if (c->len - c->pos < 3) {
      c->pos = c->len;
      LOG_WARN("[AML] WordConst truncado");
      return make_integer(0);
    }
    c->pos++;
    uint64_t v = c->data[c->pos] | ((uint64_t)c->data[c->pos + 1] << 8);
    c->pos += 2;
    return make_integer(v);
  }
  case AML_DWORD_PREFIX: {
    if (c->len - c->pos < 5) {
      c->pos = c->len;
      LOG_WARN("[AML] DWordConst truncado");
      return make_integer(0);
    }
    c->pos++;
    uint64_t v = c->data[c->pos] | ((uint64_t)c->data[c->pos + 1] << 8) |
                 ((uint64_t)c->data[c->pos + 2] << 16) |
                 ((uint64_t)c->data[c->pos + 3] << 24);
    c->pos += 4;
    return make_integer(v);
  }
  case AML_QWORD_PREFIX: {
    if (c->len - c->pos < 9) {
      c->pos = c->len;
      LOG_WARN("[AML] QWordConst truncado");
      return make_integer(0);
    }
    c->pos++;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
      v |= ((uint64_t)c->data[c->pos + i]) << (i * 8);
    c->pos += 8;
    return make_integer(v);
  }
  case AML_STRING_PREFIX: {
    c->pos++;
    size_t start = c->pos;
    while (c->pos < c->len && c->data[c->pos] != 0)
      c->pos++;
    size_t n = c->pos - start;
    if (c->pos < c->len)
      c->pos++;
    return make_string((const char *)(c->data + start), (uint32_t)n);
  }

  case AML_BUFFER_OP: {
    c->pos++;
    size_t pkg_start = c->pos;
    size_t outer_len = c->len;
    uint32_t pkglen = decode_pkglength(c->data, outer_len, &c->pos);
    if (!pkglen || pkg_start > outer_len || pkglen > outer_len - pkg_start) {
      LOG_WARN("[AML] Buffer con PkgLength inválido");
      c->pos = outer_len;
      return make_integer(0);
    }
    size_t pkg_end = pkg_start + pkglen;
    if (c->pos > pkg_end) {
      LOG_WARN("[AML] Buffer con PkgLength demasiado corto");
      c->pos = pkg_end;
      return make_integer(0);
    }
    // Limitar el parseo de BufferSize al propio paquete: nunca debe leer
    // bytes pertenecientes al siguiente TermObj si el paquete está truncado.
    c->len = pkg_end;
    aml_object_t *sz = parse_term_arg(c);
    uint64_t n = sz ? aml_to_integer(sz) : 0;
    size_t avail = c->pos < pkg_end ? pkg_end - c->pos : 0;
    if (n > avail)
      n = avail;
    aml_object_t *b = make_buffer(c->data + c->pos, (uint32_t)n);
    c->pos = pkg_end;
    c->len = outer_len;
    return b;
  }

  case AML_PACKAGE_OP:
  case AML_VAR_PACKAGE_OP: {
    c->pos++;
    size_t pkg_start = c->pos;
    size_t outer_len = c->len;
    uint32_t pkglen = decode_pkglength(c->data, outer_len, &c->pos);
    if (!pkglen || pkg_start > outer_len || pkglen > outer_len - pkg_start) {
      LOG_WARN("[AML] Package con PkgLength inválido");
      c->pos = outer_len;
      return make_integer(0);
    }
    size_t pkg_end = pkg_start + pkglen;
    if (c->pos > pkg_end) {
      LOG_WARN("[AML] Package con PkgLength demasiado corto");
      c->pos = pkg_end;
      return make_integer(0);
    }
    c->len = pkg_end;

    uint32_t nelem;
    if (op == AML_PACKAGE_OP) {
      if (c->pos >= pkg_end) {
        c->len = outer_len;
        c->pos = pkg_end;
        LOG_WARN("[AML] Package sin NumElements");
        return make_integer(0);
      }
      nelem = c->data[c->pos++];
    } else {
      aml_object_t *nv = parse_term_arg(c);
      nelem = nv ? (uint32_t)aml_to_integer(nv) : 0;
    }

    aml_object_t *pkg = make_package(nelem);
    if (!pkg) {
      c->pos = pkg_end;
      c->len = outer_len;
      return make_integer(0);
    }

    for (uint32_t i = 0; i < nelem && c->pos < pkg_end; i++) {
      size_t before = c->pos;
      pkg->package.elems[i] = parse_term_arg(c);
      if (!pkg->package.elems[i])
        pkg->package.elems[i] = make_integer(0);
      if (c->pos <= before) {
        LOG_WARN("[AML] Package: TermArg no avanzó; abortando paquete");
        break;
      }
    }
    c->pos = pkg_end;
    c->len = outer_len;
    return pkg;
  }

  default:
    // Referencia a nombre. Devolvemos el nodo si existe, o un
    // integer 0 si no.
    if ((op >= 'A' && op <= 'Z') || op == '_' || op == '\\' || op == '^') {
      char name[256];
      if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
        return make_integer(0);
      char resolved[512];
      resolve_name(c->scope, name, resolved, sizeof(resolved));
      aml_node_t *n = lookup_path_abs(resolved);
      if (n && n->value && n->value->type == AML_METHOD) {
        // A method invocation is NameString followed by ArgCount TermArgs.
        // Leaving those arguments unconsumed was the source of many bogus
        // "unknown opcode" warnings (e.g. ASCII bytes from string arguments).
        for (int i = 0; i < n->value->method.arg_count; ++i) {
          size_t before = c->pos;
          if (!aml_skip_term(c, c->len, 0) || c->pos <= before) {
            LOG_WARN("[AML] no se pudieron consumir argumentos del método %s",
                     name);
            c->pos = c->len;
            break;
          }
        }
        return n->value;
      }
      if (n && n->value)
        return n->value;
      // Aún sin valor (el propio dispositivo que se está leyendo, o uno que
      // viene después): referencia, no un 0 que parezca un número.
      aml_object_t *ref = alloc_obj(AML_REFERENCE);
      if (ref)
        ref->reference = n;
      return ref ? ref : make_integer(0);
    }
    // [FIX CRÍTICO] Opcode desconocido en un data object.
    // Avanzamos 1 byte para evitar bucles infinitos o desincronización.
    LOG_WARN("[AML] parse_data_object: opcode 0x%02x desconocido, saltando",
             op);
    c->pos++;
    return make_integer(0);
  }
}

// Alias de parse_data_object. Reservado por si en el futuro cambia.
static aml_object_t *parse_term_arg(parse_ctx_t *c) {
  return parse_data_object(c);
}

// ===========================================================================
// FieldList (dentro de Field/IndexField/BankField)
// ===========================================================================
// FieldElement := NamedField | ReservedField | AccessField |
// ExtendedAccessField
//   NamedField    := NameSeg PkgLength
//   ReservedField := 0x00 PkgLength
//   AccessField   := 0x01 AccessType AccessAttrib
//   ConnectField  := 0x02 NameString | 0x02 BufferData
//   ExtendedAccess:= 0x03 AccessType ExtendedAccessAttrib AccessLength
// Con `region` (Field normal) cada NamedField crea un nodo AML_FIELD con su
// desplazamiento en bits; sin región (IndexField/BankField) solo se salta.
static void parse_field_list(parse_ctx_t *c, size_t end_pos,
                             aml_node_t *region, uint8_t flags) {
  uint32_t bit = 0;
  uint8_t access = flags & 0x0F;
  while (c->pos < end_pos && c->pos < c->len) {
    uint8_t b = c->data[c->pos];
    if (b == 0x00) {
      c->pos++;
      bit += decode_pkglength(c->data, c->len, &c->pos);
    } else if (b == 0x01) {
      if (c->pos + 1 < c->len)
        access = c->data[c->pos + 1] & 0x0F;
      c->pos += 3; // AccessType + AccessAttrib
    } else if (b == 0x02) {
      c->pos++;
      if (c->pos < c->len && c->data[c->pos] == 0x11) {
        // BufferData
        parse_data_object(c);
      } else {
        char nm[256];
        read_namestring(c->data, c->len, &c->pos, nm, sizeof(nm));
      }
    } else if (b == 0x03) {
      c->pos += 4;
    } else {
      // NamedField: NameSeg + PkgLength
      if (c->pos + 4 > c->len)
        return;
      char nm[5];
      memcpy(nm, c->data + c->pos, 4);
      nm[4] = 0;
      c->pos += 4;
      uint32_t bits = decode_pkglength(c->data, c->len, &c->pos);
      if (region) {
        char resolved[512];
        resolve_name(c->scope, nm, resolved, sizeof(resolved));
        aml_node_t *n = ensure_path(resolved);
        if (n) {
          aml_object_t *o = alloc_obj(AML_FIELD);
          if (o) {
            o->field.region = region;
            o->field.bit_off = bit;
            o->field.bit_len = bits;
            o->field.access = access;
            n->value = o;
          }
        }
      }
      bit += bits;
    }
  }
  if (c->pos > end_pos)
    c->pos = end_pos;
}

// ===========================================================================
// TermList parser: declaraciones a nivel de scope
// ===========================================================================

// ---------------------------------------------------------------------------
// Calcula la longitud de un Predicate (el TermArg que va dentro de If/While)
// sin evaluarlo. Solo reconoce los patrones comunes:
//   - Nombre o método con args (ej: _OSI("..."))
//   - Comparaciones binarias: LEqual/LGreater/LLess/LAnd/LOr
//   - LNot
//   - Integers y prefijos de integer
// Devuelve la longitud en bytes desde `pos`, o 0 si no lo reconoce.
// ---------------------------------------------------------------------------
static size_t skip_predicate(const uint8_t *code, size_t len, size_t pos) {
  size_t start = pos;
  if (pos >= len)
    return 0;
  uint8_t op = code[pos];

  // Nombre simple o método con argumentos (típicamente _OSI).
  if ((op >= 'A' && op <= 'Z') || op == '_' || op == '\\' || op == '^') {
    char name[256];
    size_t p = pos;
    if (read_namestring(code, len, &p, name, sizeof(name)) < 0)
      return 0;
    // Consumir args primitivos (strings, integers) hasta que aparezca
    // un byte que no lo sea.
    int consumed = 0;
    while (p < len && consumed < 7) {
      uint8_t b = code[p];
      if (b == AML_STRING_PREFIX) {
        p++;
        while (p < len && code[p] != 0)
          p++;
        if (p < len)
          p++;
        consumed++;
      } else if (b == AML_ZERO_OP || b == AML_ONE_OP || b == AML_ONES_OP) {
        p++;
        consumed++;
      } else if (b == AML_BYTE_PREFIX) {
        p += 2;
        consumed++;
      } else if (b == AML_WORD_PREFIX) {
        p += 3;
        consumed++;
      } else if (b == AML_DWORD_PREFIX) {
        p += 5;
        consumed++;
      } else if (b == AML_QWORD_PREFIX) {
        p += 9;
        consumed++;
      } else {
        break;
      }
    }
    return p - start;
  }

  // Comparaciones binarias
  if (op == 0x90 || op == 0x91 || op == 0x93 || op == 0x94 || op == 0x95) {
    pos++;
    size_t a = skip_predicate(code, len, pos);
    if (!a)
      return 0;
    pos += a;
    size_t b = skip_predicate(code, len, pos);
    if (!b)
      return 0;
    pos += b;
    return pos - start;
  }

  // LNot
  if (op == 0x92) {
    pos++;
    size_t a = skip_predicate(code, len, pos);
    if (!a)
      return 0;
    return (pos + a) - start;
  }

  // Integers simples
  if (op == AML_ZERO_OP || op == AML_ONE_OP || op == AML_ONES_OP)
    return 1;
  if (op == AML_BYTE_PREFIX)
    return 2;
  if (op == AML_WORD_PREFIX)
    return 3;
  if (op == AML_DWORD_PREFIX)
    return 5;
  if (op == AML_QWORD_PREFIX)
    return 9;

  return 0;
}


// Consume AML executable terms without evaluating them. This is needed when
// parsing module-level If/While blocks: treating Store/Add/etc. as a data
// object advances one byte and makes operand bytes look like opcodes.
static int aml_skip_term(parse_ctx_t *c, size_t limit, unsigned depth);

static int aml_skip_supername(parse_ctx_t *c, size_t limit, unsigned depth) {
  if (c->pos >= limit || c->pos >= c->len || depth > 32) return 0;
  uint8_t op = c->data[c->pos];
  if ((op >= AML_LOCAL0_OP && op <= AML_LOCAL7_OP) ||
      (op >= AML_ARG0_OP && op <= AML_ARG6_OP) || op == 0x00) {
    c->pos++;
    return 1;
  }
  if (op == AML_EXT_OP_PREFIX && c->pos + 1 < limit &&
      c->data[c->pos + 1] == AML_EXT_DEBUG) {
    c->pos += 2;
    return 1;
  }
  if ((op >= 'A' && op <= 'Z') || op == '_' || op == '\\' || op == '^') {
    char nm[256];
    return read_namestring(c->data, limit, &c->pos, nm, sizeof(nm)) >= 0;
  }
  return aml_skip_term(c, limit, depth + 1);
}

// Campo de buffer de un CreateBit/Byte/Word/DWord/QWordField.
static aml_object_t *make_bufffield(aml_object_t *buf, uint8_t op,
                                    uint64_t index) {
  aml_object_t *f = alloc_obj(AML_BUFFFIELD);
  if (!f)
    return NULL;
  f->bfield.target = buf;
  f->bfield.bit_len = op == AML_CREATE_BITFIELD ? 1
                      : op == AML_CREATE_BYTE   ? 8
                      : op == AML_CREATE_WORD   ? 16
                      : op == AML_CREATE_DWORD  ? 32
                                                : 64;
  f->bfield.bit_off =
      (uint32_t)(op == AML_CREATE_BITFIELD ? index : index * 8);
  return f;
}

static int aml_skip_term(parse_ctx_t *c, size_t limit, unsigned depth) {
  if (c->pos >= limit || c->pos >= c->len || depth > 32) return 0;
  size_t start = c->pos;
  uint8_t op = c->data[c->pos];

  if (op == AML_ZERO_OP || op == AML_ONE_OP || op == AML_ONES_OP) {
    c->pos++; return 1;
  }
  if (op == AML_BYTE_PREFIX || op == AML_WORD_PREFIX ||
      op == AML_DWORD_PREFIX || op == AML_QWORD_PREFIX) {
    size_t n = op == AML_BYTE_PREFIX ? 2 : op == AML_WORD_PREFIX ? 3 :
               op == AML_DWORD_PREFIX ? 5 : 9;
    if (start + n > limit || start + n > c->len) return 0;
    c->pos += n; return 1;
  }
  if (op == AML_STRING_PREFIX) {
    c->pos++;
    while (c->pos < limit && c->pos < c->len && c->data[c->pos]) c->pos++;
    if (c->pos < limit && c->pos < c->len) c->pos++;
    return 1;
  }
  if (op == AML_BUFFER_OP || op == AML_PACKAGE_OP || op == AML_VAR_PACKAGE_OP) {
    c->pos++;
    size_t pkg_start = c->pos;
    uint32_t pkglen = decode_pkglength(c->data, limit, &c->pos);
    if (!pkglen || pkg_start > limit || pkglen > limit - pkg_start) return 0;
    c->pos = pkg_start + pkglen; return 1;
  }

  if ((op >= 'A' && op <= 'Z') || op == '_' || op == '\\' || op == '^') {
    char nm[256];
    if (read_namestring(c->data, limit, &c->pos, nm, sizeof(nm)) < 0) return 0;
    char resolved[512];
    resolve_name(c->scope, nm, resolved, sizeof(resolved));
    aml_node_t *n = lookup_path_abs(resolved);
    if (n && n->value && n->value->type == AML_METHOD) {
      for (int i = 0; i < n->value->method.arg_count; ++i)
        if (!aml_skip_term(c, limit, depth + 1)) return 0;
    }
    return c->pos > start;
  }

  switch (op) {
  case AML_STORE_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_REF_OF_OP: case AML_INCREMENT_OP: case AML_DECREMENT_OP:
  case AML_SIZE_OF_OP:
    c->pos++; return aml_skip_supername(c, limit, depth + 1);
  case AML_ADD_OP: case AML_CONCAT_OP: case AML_SUBTRACT_OP:
  case AML_MULTIPLY_OP: case AML_SHIFT_LEFT_OP: case AML_SHIFT_RIGHT_OP:
  case AML_AND_OP: case AML_NAND_OP: case AML_OR_OP: case AML_NOR_OP:
  case AML_XOR_OP: case AML_MOD_OP: case AML_CONCAT_RES_OP: case AML_INDEX_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_DIVIDE_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_NOT_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_LNOT_OP:
    c->pos++; return aml_skip_term(c, limit, depth + 1);
  case AML_LAND_OP: case AML_LOR_OP: case AML_LEQUAL_OP:
  case AML_LGREATER_OP: case AML_LLESS_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1);
  case AML_FIND_SET_LEFT: case AML_FIND_SET_RIGHT:
  case AML_TO_BUFFER_OP: case AML_TO_DECSTRING_OP: case AML_TO_HEXSTRING_OP:
  case AML_TO_INTEGER_OP: case AML_COPY_OBJECT_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_TO_STRING_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_CREATE_BITFIELD: case AML_CREATE_BYTE: case AML_CREATE_WORD:
  case AML_CREATE_DWORD: case AML_CREATE_QWORD:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_MID_OP:
    c->pos++;
    return aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1) &&
           aml_skip_supername(c, limit, depth + 1);
  case AML_RETURN_OP:
    c->pos++; return aml_skip_term(c, limit, depth + 1);
  case AML_NOTIFY_OP:
    c->pos++;
    return aml_skip_supername(c, limit, depth + 1) &&
           aml_skip_term(c, limit, depth + 1);
  case AML_CONTINUE_OP: case AML_BREAK_OP: case AML_NOOP_OP:
  case AML_BREAKPOINT_OP:
    c->pos++; return 1;
  case AML_EXT_OP_PREFIX: {
    c->pos++;
    if (c->pos >= limit) return 0;
    uint8_t ext = c->data[c->pos++];
    switch (ext) {
    case AML_EXT_STALL: case AML_EXT_SLEEP:
      return aml_skip_term(c, limit, depth + 1);
    case AML_EXT_SIGNAL: case AML_EXT_RESET: case AML_EXT_RELEASE:
      return aml_skip_supername(c, limit, depth + 1);
    case AML_EXT_WAIT:
      return aml_skip_supername(c, limit, depth + 1) &&
             aml_skip_term(c, limit, depth + 1);
    case AML_EXT_ACQUIRE:
      if (!aml_skip_supername(c, limit, depth + 1) || c->pos + 2 > limit)
        return 0;
      c->pos += 2; return 1;
    case AML_EXT_CREATE_FIELD:
      return aml_skip_term(c, limit, depth + 1) &&
             aml_skip_term(c, limit, depth + 1) &&
             aml_skip_term(c, limit, depth + 1) &&
             aml_skip_supername(c, limit, depth + 1);
    case AML_EXT_REVISION: case AML_EXT_DEBUG: case AML_EXT_TIMER:
      return 1;
    default: return 0;
    }
  }
  default:
    return 0;
  }
}

static void parse_term_list(parse_ctx_t *c, size_t end_pos) {
  int guard = 0;
  while (c->pos < end_pos && c->pos < c->len) {
    if (++guard > 100000)
      return;
    uint8_t op = c->data[c->pos];

    switch (op) {
    case AML_NAME_OP: {
      c->pos++;
      char name[256];
      if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
        return;
      char resolved[512];
      resolve_name(c->scope, name, resolved, sizeof(resolved));
      aml_node_t *n = ensure_path(resolved);

      size_t before = c->pos;
      aml_object_t *v = parse_term_arg(c);
      size_t after = c->pos;

      if (after < before || after > end_pos) {
        LOG_WARN(
            "[AML] Name('%s') desbordó: before=0x%zx after=0x%zx end=0x%zx",
            name, before, after, end_pos);
        c->pos = end_pos;
        return;
      }

      if (n && v)
        n->value = v;
      break;
    }

    case AML_SCOPE_OP: {
      c->pos++;
      size_t pkg_start = c->pos;
      uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
      size_t scope_end = pkg_start + pkglen;

      char name[256];
      if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
        return;
      char resolved[512];
      resolve_name(c->scope, name, resolved, sizeof(resolved));

      aml_node_t *old_scope = c->scope;
      aml_node_t *n = ensure_path(resolved);
      if (n)
        c->scope = n;
      parse_term_list(c, scope_end);
      c->scope = old_scope;
      c->pos = scope_end;
      break;
    }

    case AML_METHOD_OP: {
      c->pos++;
      size_t pkg_start = c->pos;
      uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
      size_t body_end = pkg_start + pkglen;

      char name[256];
      if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
        return;
      if (c->pos >= body_end) {
        c->pos = body_end;
        break;
      }
      uint8_t flags = c->data[c->pos++];

      char resolved[512];
      resolve_name(c->scope, name, resolved, sizeof(resolved));
      aml_node_t *n = ensure_path(resolved);
      if (n) {
        aml_object_t *m = alloc_obj(AML_METHOD);
        if (m) {
          m->method.code = (uint8_t *)(c->data + c->pos);
          m->method.code_len = (uint32_t)(body_end - c->pos);
          m->method.arg_count = flags & 0x07;
          m->method.flags = flags;
          m->method.scope = n;
          n->value = m;
        }
      }
      c->pos = body_end;
      break;
    }

    case AML_EXT_OP_PREFIX: {
      c->pos++;
      if (c->pos >= c->len)
        return;
      uint8_t ext = c->data[c->pos++];

      switch (ext) {
      case AML_EXT_DEVICE:
      case AML_EXT_THERMALZONE: {
        size_t pkg_start = c->pos;
        uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
        size_t obj_end = pkg_start + pkglen;
        char name[256];
        if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
          return;
        char resolved[512];
        resolve_name(c->scope, name, resolved, sizeof(resolved));
        aml_node_t *old_scope = c->scope;
        aml_node_t *n = ensure_path(resolved);
        if (n) {
          n->value =
              alloc_obj(ext == AML_EXT_DEVICE ? AML_DEVICE : AML_THERMALZONE);
          c->scope = n;
        }
        parse_term_list(c, obj_end);
        c->scope = old_scope;
        c->pos = obj_end;
        break;
      }

      case AML_EXT_PROCESSOR: {
        size_t pkg_start = c->pos;
        uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
        size_t obj_end = pkg_start + pkglen;
        char name[256];
        if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
          return;
        if (c->pos + 6 > obj_end) {
          c->pos = obj_end;
          break;
        }
        c->pos += 6; // ProcID (1) + PblkAddr (4) + PblkLen (1)
        char resolved[512];
        resolve_name(c->scope, name, resolved, sizeof(resolved));
        aml_node_t *old_scope = c->scope;
        aml_node_t *n = ensure_path(resolved);
        if (n) {
          n->value = alloc_obj(AML_PROCESSOR);
          c->scope = n;
        }
        parse_term_list(c, obj_end);
        c->scope = old_scope;
        c->pos = obj_end;
        break;
      }

      case AML_EXT_POWERRES: {
        size_t pkg_start = c->pos;
        uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
        size_t obj_end = pkg_start + pkglen;
        char name[256];
        if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
          return;
        if (c->pos + 2 <= obj_end)
          c->pos += 2; // SystemLevel + ResourceOrder
        char resolved[512];
        resolve_name(c->scope, name, resolved, sizeof(resolved));
        aml_node_t *old_scope = c->scope;
        aml_node_t *n = ensure_path(resolved);
        if (n) {
          n->value = alloc_obj(AML_POWERRES);
          c->scope = n;
        }
        parse_term_list(c, obj_end);
        c->scope = old_scope;
        c->pos = obj_end;
        break;
      }

      case AML_EXT_OPREGION: {
        // DefOpRegion := ExtOpPrefix 0x80 NameString RegionSpace RegionOffset
        // RegionLen. No lleva PkgLength (a diferencia de Field/Device/...).
        char name[256];
        if (read_namestring(c->data, c->len, &c->pos, name, sizeof(name)) < 0)
          return;
        if (c->pos >= c->len)
          break;
        uint8_t space = c->data[c->pos++];
        aml_object_t *off = parse_term_arg(c);
        aml_object_t *len = parse_term_arg(c);

        char resolved[512];
        resolve_name(c->scope, name, resolved, sizeof(resolved));
        aml_node_t *n = ensure_path(resolved);
        if (n) {
          aml_object_t *o = alloc_obj(AML_OPREGION);
          if (o) {
            o->opregion.base = off ? aml_to_integer(off) : 0;
            o->opregion.len = len ? (uint32_t)aml_to_integer(len) : 0;
            o->opregion.buf = NULL; // SystemMemory: se mapea al usarla
            o->opregion.space = space;
            n->value = o;
          }
        }
        break;
      }

      case AML_EXT_FIELD: {
        size_t pkg_start = c->pos;
        uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
        size_t obj_end = pkg_start + pkglen;
        char rname[256];
        read_namestring(c->data, c->len, &c->pos, rname, sizeof(rname));
        uint8_t fflags = 0;
        if (c->pos < obj_end)
          fflags = c->data[c->pos++]; // FieldFlags
        char rres[512];
        resolve_name(c->scope, rname, rres, sizeof(rres));
        parse_field_list(c, obj_end, ensure_path(rres), fflags);
        c->pos = obj_end;
        break;
      }

      case AML_EXT_INDEX_FIELD:
      case AML_EXT_BANK_FIELD: {
        size_t pkg_start = c->pos;
        uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
        size_t obj_end = pkg_start + pkglen;
        char rname[256];
        read_namestring(c->data, c->len, &c->pos, rname, sizeof(rname));
        read_namestring(c->data, c->len, &c->pos, rname, sizeof(rname));
        if (ext == AML_EXT_BANK_FIELD) {
          parse_term_arg(c);
          read_namestring(c->data, c->len, &c->pos, rname, sizeof(rname));
        }
        if (c->pos < obj_end)
          c->pos++; // FieldFlags
        parse_field_list(c, obj_end, NULL, 0);
        c->pos = obj_end;
        break;
      }

      case AML_EXT_MUTEX_OP: {
        char nm[256];
        read_namestring(c->data, c->len, &c->pos, nm, sizeof(nm));
        c->pos++;
        char resolved[512];
        resolve_name(c->scope, nm, resolved, sizeof(resolved));
        aml_node_t *n = ensure_path(resolved);
        if (n && !n->value)
          n->value = alloc_obj(AML_MUTEX);
        break;
      }

      case AML_EXT_EVENT_OP: {
        char nm[256];
        read_namestring(c->data, c->len, &c->pos, nm, sizeof(nm));
        char resolved[512];
        resolve_name(c->scope, nm, resolved, sizeof(resolved));
        aml_node_t *n = ensure_path(resolved);
        if (n && !n->value)
          n->value = alloc_obj(AML_EVENT);
        break;
      }

      default:
        // [FIX] Opcode extendido desconocido.
        // Antes hacíamos 'return' y abortábamos el SSDT entero.
        // Ahora intentamos saltar el paquete asociado y seguir.
        LOG_WARN(
            "[AML] Opcode ext desconocido 0x5B 0x%02x, intentando saltar...",
            ext);
        if (c->pos < c->len) {
          size_t before = c->pos;
          decode_pkglength(c->data, c->len, &c->pos);
          if (c->pos == before)
            c->pos++; // Si no era un pkglen, saltamos 1 byte
        }
        break;
      }
      break;
    }

    case AML_CREATE_BITFIELD:
    case AML_CREATE_BYTE:
    case AML_CREATE_WORD:
    case AML_CREATE_DWORD:
    case AML_CREATE_QWORD: {
      c->pos++;
      aml_object_t *b = parse_term_arg(c);
      aml_object_t *x = parse_term_arg(c);
      char nm[256], resolved[512];
      if (read_namestring(c->data, c->len, &c->pos, nm, sizeof(nm)) < 0)
        return;
      resolve_name(c->scope, nm, resolved, sizeof(resolved));
      aml_node_t *n = ensure_path(resolved);
      if (n && b && b->type == AML_BUFFER)
        n->value = make_bufffield(b, op, x ? aml_to_integer(x) : 0);
      break;
    }

    case AML_EXTERNAL_OP: {
      c->pos++;
      char nm[256];
      if (read_namestring(c->data, c->len, &c->pos, nm, sizeof(nm)) < 0)
        return;
      if (c->pos + 2 <= end_pos)
        c->pos += 2; // Type + ArgCount
      break;
    }

    case AML_ALIAS_OP: {
      c->pos++;
      char a[256], b[256];
      read_namestring(c->data, c->len, &c->pos, a, sizeof(a));
      read_namestring(c->data, c->len, &c->pos, b, sizeof(b));
      break;
    }

    case AML_IF_OP:
    case AML_WHILE_OP: {
      c->pos++;
      size_t pkg_start = c->pos;
      uint32_t pkglen = decode_pkglength(c->data, c->len, &c->pos);
      size_t pkg_end = pkg_start + pkglen;

      size_t pred_start = c->pos;
      size_t pred_len = skip_predicate(c->data, c->len, pred_start);
      if (pred_len == 0) {
        c->pos = pkg_end;
      } else {
        c->pos = pred_start + pred_len;
        parse_term_list(c, pkg_end);
        c->pos = pkg_end;
      }

      if (op == AML_IF_OP && c->pos < end_pos &&
          c->data[c->pos] == AML_ELSE_OP) {
        c->pos++;
        size_t ep_start = c->pos;
        uint32_t eplen = decode_pkglength(c->data, c->len, &c->pos);
        size_t ep_end = ep_start + eplen;
        parse_term_list(c, ep_end);
        c->pos = ep_end;
      }
      break;
    }

    case AML_NOOP_OP:
      c->pos++;
      break;

    default: {
      // Los bloques If/While pueden contener TermOps ejecutables. No
      // pasarlos por parse_data_object: no son DataRefObjects.
      size_t before = c->pos;
      if (!aml_skip_term(c, end_pos, 0) || c->pos <= before ||
          c->pos > end_pos) {
        LOG_WARN("[AML] Scope: término AML no soportado 0x%02x @ 0x%zx; "
                 "se omite el resto del paquete",
                 op, before);
        c->pos = end_pos;
      }
      break;
    }
    }
  }
  c->pos = end_pos;
}

// ===========================================================================
// Intérprete
// ===========================================================================
typedef struct local_var {
  char name[5];
  aml_object_t *val;
  struct local_var *next;
} local_var_t;

typedef struct eval_ctx {
  aml_object_t *locals[AML_MAX_LOCALS];
  aml_object_t *args[AML_MAX_ARGS];
  local_var_t *method_locals; // variables locales creadas con Name()
  aml_node_t *scope;
  int return_set;
  int break_set;
  int continue_set;
  int depth;
  aml_object_t *ret_val;
} eval_ctx_t;

static void local_set(eval_ctx_t *e, const char *name, aml_object_t *v) {
  local_var_t *lv = e->method_locals;
  while (lv) {
    if (memcmp(lv->name, name, 4) == 0) {
      lv->val = v;
      return;
    }
    lv = lv->next;
  }
  lv = (local_var_t *)kmalloc(sizeof(local_var_t));
  if (!lv)
    return;
  memcpy(lv->name, name, 4);
  lv->name[4] = '\0';
  lv->val = v;
  lv->next = e->method_locals;
  e->method_locals = lv;
}

static aml_object_t *local_get(eval_ctx_t *e, const char *name) {
  for (local_var_t *lv = e->method_locals; lv; lv = lv->next)
    if (memcmp(lv->name, name, 4) == 0)
      return lv->val;
  return NULL;
}

static aml_object_t *eval_term(eval_ctx_t *e, const uint8_t *code,
                               size_t code_len, size_t *pos);

static aml_object_t *eval_method(aml_object_t *m, aml_object_t **args,
                                 int nargs, int depth);
static int g_depth_warned;

// ===========================================================================
// Acceso a OperationRegions (campos): memoria, E/S y controlador embebido
// ===========================================================================
static volatile int g_ec_busy;
static int g_ec_state = -1; // -1 sin mirar, 0 no hay EC, 1 listo
static uint16_t g_ec_data = 0x62, g_ec_cmd = 0x66;

void aml_ec_lock(void) {
  while (__sync_lock_test_and_set(&g_ec_busy, 1))
    sched_yield();
}
void aml_ec_unlock(void) { __sync_lock_release(&g_ec_busy); }

static const aml_node_t *find_kind(const aml_node_t *n, const char *prefix,
                                   int depth);
static void diag_path(const aml_node_t *n, char *out, size_t cap);

static void (*g_notify)(const char *path, uint32_t value);
void aml_set_notify_handler(void (*fn)(const char *path, uint32_t value)) {
  g_notify = fn;
}

// Stall (us) y Sleep (ms) de AML, con tope para que un DSDT raro no cuelgue
// el arranque ni el apagado.
static void aml_stall_us(uint64_t us) {
  if (us > 1000)
    us = 1000;
  while (us--)
    inb(0x80); // ~1 us
}
static void aml_sleep_ms(uint64_t ms) {
  if (ms > 500)
    ms = 500;
  if (g_arena_owner != sched_current()) { // arranque o apagado: sin ceder CPU
    while (ms--)
      aml_stall_us(1000);
    return;
  }
  uint64_t end = sched_get_ticks() + ms;
  while (sched_get_ticks() < end)
    sched_yield();
}

// _OSI: mismas respuestas que Linux (drivers/acpi/osi.c + ACPICA): se dice que
// si a las versiones de Windows y a los grupos de caracteristicas, no a Linux.
static int osi_supported(const char *s) {
  static const char *const yes[] = {"Module Device", "Processor Device",
                                    "3.0 _SCP Extensions",
                                    "Processor Aggregator Device"};
  if (!strncmp(s, "Windows ", 8))
    return strcmp(s, "Windows NT") != 0;
  for (unsigned i = 0; i < sizeof(yes) / sizeof(yes[0]); i++)
    if (!strcmp(s, yes[i]))
      return 1;
  return 0;
}

static void ec_setup(void) {
  if (g_ec_state >= 0)
    return;
  g_ec_state = 0;
  char opt[8];
  if (cmdline_get("acpi.ec", opt, sizeof(opt)) && !strcmp(opt, "0"))
    return;
  aml_ec_info_t info;
  if (aml_find_ec(&info) != 0 || !info.found)
    return;
  g_ec_data = info.data_port;
  g_ec_cmd = info.cmd_port;
  g_ec_state = 1;
  /* Como haría el SO: avisar al firmware de que el espacio del EC ya está
   * disponible (_REG(3, 1)); muchos DSDT no leen la batería sin esto. */
  const aml_node_t *ec = find_kind(g_root, "PNP0C09", 0);
  if (ec) {
    char path[110];
    diag_path(ec, path, sizeof(path) - 6);
    size_t l = strlen(path);
    memcpy(path + l, "._REG", 6);
    if (aml_method_exists(path)) {
      uint64_t a[2] = {3, 1};
      aml_eval_int_args(path, a, 2);
    }
  }
}

static int ec_wait(uint8_t mask, int want_set) {
  for (int i = 0; i < 20000; i++) {
    uint8_t st = inb(g_ec_cmd);
    if (st == 0xFF)
      return -1; // bus flotante: no hay EC
    if (!!(st & mask) == want_set)
      return 0;
    inb(0x80); // ~1 us
  }
  return -1;
}

int aml_ec_read(uint8_t addr, uint8_t *val) {
  ec_setup();
  if (g_ec_state != 1)
    return -1;
  int r = -1;
  aml_ec_lock();
  if (!ec_wait(0x02, 0)) {
    outb(g_ec_cmd, 0x80); // RD_EC
    if (!ec_wait(0x02, 0)) {
      outb(g_ec_data, addr);
      if (!ec_wait(0x01, 1)) {
        *val = inb(g_ec_data);
        r = 0;
      }
    }
  }
  aml_ec_unlock();
  return r;
}

int aml_ec_write(uint8_t addr, uint8_t val) {
  ec_setup();
  if (g_ec_state != 1)
    return -1;
  int r = -1;
  aml_ec_lock();
  if (!ec_wait(0x02, 0)) {
    outb(g_ec_cmd, 0x81); // WR_EC
    if (!ec_wait(0x02, 0)) {
      outb(g_ec_data, addr);
      if (!ec_wait(0x02, 0)) {
        outb(g_ec_data, val);
        r = ec_wait(0x02, 0);
      }
    }
  }
  aml_ec_unlock();
  return r;
}

// Lee/escribe `w` bytes (1, 2, 4 u 8) en el desplazamiento `off` de la región.
static int region_rw(aml_node_t *rn, uint64_t off, int w, uint64_t *val,
                     int write) {
  aml_object_t *rg = rn ? rn->value : NULL;
  if (!rg || rg->type != AML_OPREGION)
    return -1;
  if (off + (uint64_t)w > rg->opregion.len)
    return -1;
  uint64_t v = write ? *val : 0;
  switch (rg->opregion.space) {
  case 0: { // SystemMemory
    if (!rg->opregion.buf) {
      uint64_t pb = rg->opregion.base & ~0xFFFULL;
      uint64_t sz = ((rg->opregion.base + rg->opregion.len + 0xFFF) & ~0xFFFULL) - pb;
      uint8_t *m = (uint8_t *)mmio_map(pb, sz, PTE_WRITABLE | PTE_NOCACHE | PTE_NX);
      if (!m)
        return -1;
      rg->opregion.buf = m + (rg->opregion.base - pb);
    }
    volatile uint8_t *p = rg->opregion.buf + off;
    if (write) {
      if (w == 1) *(volatile uint8_t *)p = (uint8_t)v;
      else if (w == 2) *(volatile uint16_t *)p = (uint16_t)v;
      else if (w == 4) *(volatile uint32_t *)p = (uint32_t)v;
      else *(volatile uint64_t *)p = v;
    } else {
      if (w == 1) v = *(volatile uint8_t *)p;
      else if (w == 2) v = *(volatile uint16_t *)p;
      else if (w == 4) v = *(volatile uint32_t *)p;
      else v = *(volatile uint64_t *)p;
    }
    break;
  }
  case 1: { // SystemIO
    uint16_t port = (uint16_t)(rg->opregion.base + off);
    if (write) {
      if (w == 1) outb(port, (uint8_t)v);
      else if (w == 2) outw(port, (uint16_t)v);
      else if (w == 4) outl(port, (uint32_t)v);
      else { outl(port, (uint32_t)v); outl(port + 4, (uint32_t)(v >> 32)); }
    } else {
      if (w == 1) v = inb(port);
      else if (w == 2) v = inw(port);
      else if (w == 4) v = inl(port);
      else v = inl(port) | ((uint64_t)inl(port + 4) << 32);
    }
    break;
  }
  case 3: { // EmbeddedControl: siempre byte a byte
    for (int i = 0; i < w; i++) {
      uint8_t addr = (uint8_t)(rg->opregion.base + off + i);
      if (write) {
        if (aml_ec_write(addr, (uint8_t)(v >> (8 * i))))
          return -1;
      } else {
        uint8_t b;
        if (aml_ec_read(addr, &b))
          return -1;
        v |= (uint64_t)b << (8 * i);
      }
    }
    break;
  }
  default: // PCI_Config, SMBus, CMOS... sin soporte: lee 0
    break;
  }
  if (!write)
    *val = v;
  return 0;
}

static int field_width(const aml_object_t *f) {
  aml_object_t *rg = f->field.region ? f->field.region->value : NULL;
  if (rg && rg->type == AML_OPREGION && rg->opregion.space == 3)
    return 1;
  switch (f->field.access) {
  case 2: return 2;
  case 3: return 4;
  case 4: return 8;
  default: return 1;
  }
}

#define AML_FIELD_MAX_BYTES 256

// Lee los bytes que cubren el campo, alineados a su anchura de acceso.
static int field_bytes(aml_object_t *f, uint8_t *out, uint32_t *nbytes) {
  int w = field_width(f);
  uint32_t first = f->field.bit_off / 8;
  uint32_t last = (f->field.bit_off + f->field.bit_len + 7) / 8; // excl.
  uint32_t a0 = first / w * w;
  uint32_t a1 = (last + w - 1) / w * w;
  if (a1 - a0 > AML_FIELD_MAX_BYTES + 16)
    return -1;
  uint8_t raw[AML_FIELD_MAX_BYTES + 32];
  for (uint32_t o = a0; o < a1; o += w) {
    uint64_t v;
    if (region_rw(f->field.region, o, w, &v, 0))
      return -1;
    for (int i = 0; i < w; i++)
      raw[o - a0 + i] = (uint8_t)(v >> (8 * i));
  }
  // Desplazar al bit 0 del campo.
  uint32_t sh = f->field.bit_off - a0 * 8;
  uint32_t nb = (f->field.bit_len + 7) / 8;
  if (nb > AML_FIELD_MAX_BYTES)
    nb = AML_FIELD_MAX_BYTES;
  for (uint32_t i = 0; i < nb; i++) {
    uint32_t bi = sh + i * 8;
    uint16_t two = raw[bi / 8] | ((uint16_t)raw[bi / 8 + 1] << 8);
    out[i] = (uint8_t)(two >> (bi % 8));
  }
  if (f->field.bit_len % 8)
    out[nb - 1] &= (uint8_t)((1u << (f->field.bit_len % 8)) - 1);
  *nbytes = nb;
  return 0;
}

static aml_object_t *field_read(aml_object_t *f) {
  uint8_t b[AML_FIELD_MAX_BYTES];
  uint32_t n = 0;
  if (field_bytes(f, b, &n))
    return make_integer(0);
  if (f->field.bit_len <= 64) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++)
      v |= (uint64_t)b[i] << (8 * i);
    return make_integer(v);
  }
  return make_buffer(b, n);
}

// Escritura con lectura-modificación-escritura de las unidades que toca.
static void field_write(aml_object_t *f, aml_object_t *val) {
  int w = field_width(f);
  uint8_t src[AML_FIELD_MAX_BYTES];
  memset(src, 0, sizeof(src));
  uint32_t nb = (f->field.bit_len + 7) / 8;
  if (nb > AML_FIELD_MAX_BYTES)
    nb = AML_FIELD_MAX_BYTES;
  if (val && val->type == AML_BUFFER) {
    for (uint32_t i = 0; i < nb && i < val->buffer.len; i++)
      src[i] = val->buffer.data[i];
  } else {
    uint64_t v = aml_to_integer(val);
    for (uint32_t i = 0; i < nb && i < 8; i++)
      src[i] = (uint8_t)(v >> (8 * i));
  }
  uint32_t first = f->field.bit_off / 8;
  uint32_t last = (f->field.bit_off + f->field.bit_len + 7) / 8;
  uint32_t a0 = first / w * w;
  uint32_t a1 = (last + w - 1) / w * w;
  for (uint32_t o = a0; o < a1; o += w) {
    uint64_t cur = 0;
    // Unidad completamente cubierta: no hace falta leerla.
    uint64_t ub0 = (uint64_t)o * 8, ub1 = ub0 + 8 * w;
    int full = ub0 >= f->field.bit_off &&
               ub1 <= (uint64_t)f->field.bit_off + f->field.bit_len;
    if (!full && region_rw(f->field.region, o, w, &cur, 0))
      return;
    for (uint64_t bit = ub0; bit < ub1; bit++) {
      if (bit < f->field.bit_off ||
          bit >= (uint64_t)f->field.bit_off + f->field.bit_len)
        continue;
      uint64_t fb = bit - f->field.bit_off;
      int set = (src[fb / 8] >> (fb % 8)) & 1;
      uint64_t m = 1ULL << (bit - ub0);
      cur = set ? (cur | m) : (cur & ~m);
    }
    region_rw(f->field.region, o, w, &cur, 1);
  }
}

// Copia profunda al heap (para guardar en el namespace desde el arena).
static aml_object_t *clone_heap(aml_object_t *v, int depth) {
  if (!v || !in_arena(v) || depth > 8)
    return v;
  int was = g_arena_on;
  g_arena_on = 0;
  aml_object_t *r = v;
  switch (v->type) {
  case AML_INTEGER: r = make_integer(v->integer); break;
  case AML_STRING: r = make_string(v->string.data, v->string.len); break;
  case AML_BUFFER: r = make_buffer(v->buffer.data, v->buffer.len); break;
  case AML_PACKAGE:
    r = make_package(v->package.count);
    g_arena_on = was;
    for (uint32_t i = 0; r && i < v->package.count; i++)
      r->package.elems[i] = clone_heap(v->package.elems[i], depth + 1);
    g_arena_on = 0;
    break;
  case AML_BUFFFIELD: // campo de un buffer que se queda en el espacio de nombres
    r = make_bufffield(clone_heap(v->bfield.target, depth + 1),
                       AML_CREATE_BITFIELD, v->bfield.bit_off);
    if (r)
      r->bfield.bit_len = v->bfield.bit_len;
    break;
  default: break;
  }
  g_arena_on = was;
  return r;
}

// CreateXxxField: trozo de un buffer con nombre propio. `bits` desde `bit_off`.
static aml_object_t *bufffield_read(aml_object_t *f) {
  aml_object_t *t = f->bfield.target;
  uint32_t off = f->bfield.bit_off, bits = f->bfield.bit_len;
  if (!t || t->type != AML_BUFFER || off + (uint64_t)bits > t->buffer.len * 8ull)
    return make_integer(0);
  if (bits > 64) { // como buffer
    aml_object_t *b = make_buffer(NULL, (bits + 7) / 8);
    if (!b)
      return NULL;
    memset(b->buffer.data, 0, b->buffer.len);
    for (uint32_t i = 0; i < bits; i++)
      if (t->buffer.data[(off + i) / 8] & (1u << ((off + i) & 7)))
        b->buffer.data[i / 8] |= (uint8_t)(1u << (i & 7));
    return b;
  }
  uint64_t v = 0;
  for (uint32_t i = 0; i < bits; i++)
    v |= (uint64_t)((t->buffer.data[(off + i) / 8] >> ((off + i) & 7)) & 1) << i;
  return make_integer(v);
}

static void bufffield_write(aml_object_t *f, aml_object_t *v) {
  aml_object_t *t = f->bfield.target;
  uint32_t off = f->bfield.bit_off, bits = f->bfield.bit_len;
  if (!t || t->type != AML_BUFFER || off + (uint64_t)bits > t->buffer.len * 8ull)
    return;
  int isbuf = v && v->type == AML_BUFFER;
  uint64_t n = isbuf ? 0 : aml_to_integer(v);
  for (uint32_t i = 0; i < bits; i++) {
    int bit = isbuf ? (i / 8 < v->buffer.len &&
                       (v->buffer.data[i / 8] >> (i & 7)) & 1)
                    : (i < 64 && (n >> i) & 1);
    uint8_t m = (uint8_t)(1u << ((off + i) & 7));
    uint8_t *b = &t->buffer.data[(off + i) / 8];
    *b = bit ? (uint8_t)(*b | m) : (uint8_t)(*b & ~m);
  }
}

// Valor de un objeto leído como operando (campos → hardware, Index → elemento).
static aml_object_t *obj_value(aml_object_t *o) {
  if (!o)
    return NULL;
  if (o->type == AML_FIELD)
    return field_read(o);
  if (o->type == AML_BUFFFIELD)
    return bufffield_read(o);
  if (o->type == AML_INDEXREF) {
    aml_object_t *t = o->idxref.target;
    if (t && t->type == AML_PACKAGE && o->idxref.index < t->package.count)
      return obj_value(t->package.elems[o->idxref.index]);
    if (t && t->type == AML_BUFFER && o->idxref.index < t->buffer.len)
      return make_integer(t->buffer.data[o->idxref.index]);
    if (t && t->type == AML_STRING && o->idxref.index < t->string.len)
      return make_integer((uint8_t)t->string.data[o->idxref.index]);
    return make_integer(0);
  }
  return o;
}

// Guarda v en el objeto con nombre `n` (campo → hardware).
static void node_store(aml_node_t *n, aml_object_t *v) {
  if (!n)
    return;
  if (n->value && n->value->type == AML_FIELD) {
    field_write(n->value, v);
    return;
  }
  if (n->value && n->value->type == AML_BUFFFIELD) {
    bufffield_write(n->value, v);
    return;
  }
  n->value = clone_heap(v, 0);
}

// Guarda v en el elemento al que apunta una referencia de Index().
static void indexref_store(aml_object_t *r, aml_object_t *v) {
  if (!r || r->type != AML_INDEXREF)
    return;
  aml_object_t *t = r->idxref.target;
  uint32_t i = r->idxref.index;
  if (t && t->type == AML_PACKAGE && i < t->package.count)
    t->package.elems[i] = in_arena(t) ? v : clone_heap(v, 0);
  else if (t && t->type == AML_BUFFER && i < t->buffer.len)
    t->buffer.data[i] = (uint8_t)aml_to_integer(v);
}

// Busca un nombre desde `scope`. Un NameSeg suelto (sin '\\', '^' ni '.')
// sigue la regla de búsqueda de ACPI: si no está en el scope actual, se
// prueba en cada ancestro hasta la raíz.
static aml_node_t *lookup_scoped(aml_node_t *scope, const char *name) {
  char resolved[512];
  resolve_name(scope, name, resolved, sizeof(resolved));
  aml_node_t *n = lookup_path_abs(resolved);
  if (n || name[0] == '\\' || name[0] == '^' || strlen(name) != 4)
    return n;
  for (aml_node_t *a = scope ? scope->parent : NULL; a; a = a->parent) {
    n = find_child(a, name);
    if (n)
      return n;
  }
  return NULL;
}

static int is_name_lead(uint8_t c) {
  return (c >= 'A' && c <= 'Z') || c == '_' || c == '\\' || c == '^' ||
         c == 0x2E || c == 0x2F;
}

// eval_term es recursivo y las pilas del kernel son de 32 KB: los nombres (256
// bytes cada uno) viven solo en estas funciones hoja, no en su marco.
#define AML_LEAF __attribute__((noinline))

static AML_LEAF int skip_name(const uint8_t *code, size_t code_len,
                              size_t *pos) {
  char nm[256];
  return read_namestring(code, code_len, pos, nm, sizeof(nm));
}

static AML_LEAF aml_node_t *name_node(eval_ctx_t *e, const uint8_t *code,
                                      size_t code_len, size_t *pos) {
  char nm[256];
  if (read_namestring(code, code_len, pos, nm, sizeof(nm)) < 0)
    return NULL;
  return lookup_scoped(e->scope, nm);
}

static AML_LEAF void notify_deliver(const aml_node_t *target, uint32_t value) {
  char path[96];
  diag_path(target, path, sizeof(path));
  g_notify(path, value);
}

static AML_LEAF void store_name(eval_ctx_t *e, const uint8_t *code,
                                size_t code_len, size_t *pos,
                                aml_object_t *v) {
  char nm[256];
  if (read_namestring(code, code_len, pos, nm, sizeof(nm)) < 0)
    return;
  int simple = nm[4] == '\0' && nm[0] != '\\' && nm[0] != '^';
  if (simple) {
    for (local_var_t *lv = e->method_locals; lv; lv = lv->next)
      if (memcmp(lv->name, nm, 4) == 0) {
        if (lv->val && lv->val->type == AML_BUFFFIELD)
          bufffield_write(lv->val, obj_value(v));
        else
          lv->val = v;
        return;
      }
  }
  aml_node_t *n = lookup_scoped(e->scope, nm);
  if (n)
    node_store(n, obj_value(v));
  else if (simple)
    local_set(e, nm, v);
}

// Escribe v en el Target/SuperName que empieza en *pos (y lo consume):
// NullName (0x00), LocalX, ArgX, nombre, Index(), DerefOf() o Debug.
static void store_target(eval_ctx_t *e, const uint8_t *code, size_t code_len,
                         size_t *pos, aml_object_t *v) {
  if (*pos >= code_len)
    return;
  if (!v)
    v = make_integer(0);
  uint8_t tk = code[*pos];
  if (tk == 0x00) {
    (*pos)++;
    return;
  }
  if (tk >= AML_LOCAL0_OP && tk <= AML_LOCAL7_OP) {
    (*pos)++;
    e->locals[tk - AML_LOCAL0_OP] = v;
    return;
  }
  if (tk >= AML_ARG0_OP && tk <= AML_ARG6_OP) {
    (*pos)++;
    aml_object_t *cur = e->args[tk - AML_ARG0_OP];
    if (cur && cur->type == AML_INDEXREF)
      indexref_store(cur, obj_value(v));
    else
      e->args[tk - AML_ARG0_OP] = v;
    return;
  }
  if (tk == AML_EXT_OP_PREFIX && *pos + 1 < code_len &&
      code[*pos + 1] == AML_EXT_DEBUG) {
    *pos += 2;
    return;
  }
  if (is_name_lead(tk)) {
    store_name(e, code, code_len, pos, v);
    return;
  }
  // Index(...), DerefOf(...) u otra expresión que dé una referencia.
  aml_object_t *r = eval_term(e, code, code_len, pos);
  if (r && r->type == AML_INDEXREF)
    indexref_store(r, obj_value(v));
  else if (r && r->type == AML_FIELD)
    field_write(r, obj_value(v));
}

// Resuelve un NameString dentro del scope actual, consultando primero
// las locales del método y luego el namespace global.
static aml_object_t *resolve_and_read(eval_ctx_t *e, const char *name) {
  // ¿Es un Local0-7 o Arg0-6? Se manejan en eval_term directamente, no
  // aquí.
  // Buscar en locales del método primero.
  if (!(name[0] == '\\' || name[0] == '^')) {
    // Nombre simple (4 chars). Buscar en locals.
    if (name[4] == '\0') {
      aml_object_t *lv = local_get(e, name);
      if (lv)
        return lv;
    }
  }
  aml_node_t *n = lookup_scoped(e->scope, name);
  if (!n || !n->value)
    return NULL;
  return n->value;
}

enum { NAME_VALUE, NAME_OSI, NAME_REV, NAME_BAD };
// Lee un NameString y devuelve a qué se refiere (en *kind) y su objeto.
static AML_LEAF aml_object_t *name_object(eval_ctx_t *e, const uint8_t *code,
                                          size_t code_len, size_t *pos,
                                          int *kind) {
  char nm[256];
  *kind = NAME_BAD;
  if (read_namestring(code, code_len, pos, nm, sizeof(nm)) < 0)
    return NULL;
  const char *base = nm[0] == '\\' ? nm + 1 : nm;
  *kind = !strcmp(base, "_OSI")   ? NAME_OSI
          : !strcmp(base, "_REV") ? NAME_REV
                                  : NAME_VALUE;
  return *kind == NAME_VALUE ? resolve_and_read(e, nm) : NULL;
}

// Name (NameString en code+pos, v) dentro de un método.
static AML_LEAF void name_define(eval_ctx_t *e, const uint8_t *code,
                                 size_t code_len, size_t pos,
                                 aml_object_t *v) {
  char nm[256], resolved[512];
  if (read_namestring(code, code_len, &pos, nm, sizeof(nm)) < 0)
    return;
  if (nm[4] == '\0' && nm[0] != '\\' && nm[0] != '^') {
    local_set(e, nm, v);
    return;
  }
  resolve_name(e->scope, nm, resolved, sizeof(resolved));
  aml_node_t *n = lookup_path_abs(resolved);
  if (n)
    n->value = clone_heap(v, 0);
}

// Evalúa un término. Devuelve:
//   - aml_object_t*  valor
//   - NULL           si el término no produjo valor (p.ej. Store)
static aml_object_t *eval_term(eval_ctx_t *e, const uint8_t *code,
                               size_t code_len, size_t *pos) {
  if (*pos >= code_len)
    return NULL;
  // Un método muy anidado se abandona antes que desbordar la pila.
  if (e->depth > AML_MAX_DEPTH || sched_stack_left() < 6 * 1024) {
    if (!g_depth_warned) {
      g_depth_warned = 1;
      LOG_WARN("[AML] metodo demasiado anidado (nivel %d): abandonado", e->depth);
    }
    *pos = code_len;
    return make_integer(0);
  }

  uint8_t op = code[(*pos)++];
  e->depth++;

  aml_object_t *ret = NULL;

  // ---- Locals/Args ----
  if (op >= AML_LOCAL0_OP && op <= AML_LOCAL7_OP) {
    int idx = op - AML_LOCAL0_OP;
    ret = e->locals[idx];
    if (!ret)
      ret = make_integer(0);
    goto done;
  }
  if (op >= AML_ARG0_OP && op <= AML_ARG6_OP) {
    int idx = op - AML_ARG0_OP;
    ret = e->args[idx];
    if (!ret)
      ret = make_integer(0);
    goto done;
  }

  switch (op) {
  case AML_ZERO_OP:
    ret = make_integer(0);
    break;
  case AML_ONE_OP:
    ret = make_integer(1);
    break;
  case AML_ONES_OP:
    ret = make_integer(0xFFFFFFFFFFFFFFFFULL);
    break;

  case AML_BYTE_PREFIX:
    if (*pos < code_len)
      ret = make_integer(code[(*pos)++]);
    else
      ret = make_integer(0);
    break;

  case AML_WORD_PREFIX: {
    uint64_t v = code[*pos] | ((uint64_t)code[*pos + 1] << 8);
    *pos += 2;
    ret = make_integer(v);
    break;
  }
  case AML_DWORD_PREFIX: {
    uint64_t v = code[*pos] | ((uint64_t)code[*pos + 1] << 8) |
                 ((uint64_t)code[*pos + 2] << 16) |
                 ((uint64_t)code[*pos + 3] << 24);
    *pos += 4;
    ret = make_integer(v);
    break;
  }
  case AML_QWORD_PREFIX: {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
      v |= ((uint64_t)code[*pos + i]) << (i * 8);
    *pos += 8;
    ret = make_integer(v);
    break;
  }
  case AML_STRING_PREFIX: {
    size_t start = *pos;
    while (*pos < code_len && code[*pos] != 0)
      (*pos)++;
    size_t n = *pos - start;
    if (*pos < code_len)
      (*pos)++;
    ret = make_string((const char *)(code + start), (uint32_t)n);
    break;
  }

  case AML_RETURN_OP: {
    aml_object_t *v = eval_term(e, code, code_len, pos);
    e->return_set = 1;
    e->ret_val = v ? v : make_integer(0);
    ret = e->ret_val;
    break;
  }

  case AML_STORE_OP: {
    // Orden: TermArg (valor) + SuperName (target)
    aml_object_t *v = eval_term(e, code, code_len, pos);
    if (v && v->type == AML_FIELD)
      v = field_read(v);
    store_target(e, code, code_len, pos, v);
    ret = v;
    break;
  }

  case AML_COPY_OBJECT_OP: {
    aml_object_t *v = obj_value(eval_term(e, code, code_len, pos));
    store_target(e, code, code_len, pos, v);
    ret = v;
    break;
  }

  case AML_INCREMENT_OP:
  case AML_DECREMENT_OP: {
    size_t tpos = *pos;
    aml_object_t *a = eval_term(e, code, code_len, pos);
    uint64_t r = aml_to_integer(a) + (op == AML_INCREMENT_OP ? 1 : (uint64_t)-1);
    ret = make_integer(r);
    *pos = tpos;
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_ADD_OP:
  case AML_SUBTRACT_OP:
  case AML_MULTIPLY_OP:
  case AML_DIVIDE_OP:
  case AML_MOD_OP:
  case AML_SHIFT_LEFT_OP:
  case AML_SHIFT_RIGHT_OP:
  case AML_AND_OP:
  case AML_OR_OP:
  case AML_XOR_OP:
  case AML_NAND_OP:
  case AML_NOR_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    aml_object_t *b = eval_term(e, code, code_len, pos);
    uint64_t av = a ? aml_to_integer(a) : 0;
    uint64_t bv = b ? aml_to_integer(b) : 0;
    uint64_t r = 0;
    switch (op) {
    case AML_ADD_OP:
      r = av + bv;
      break;
    case AML_SUBTRACT_OP:
      r = av - bv;
      break;
    case AML_MULTIPLY_OP:
      r = av * bv;
      break;
    case AML_DIVIDE_OP:
      r = bv ? av / bv : 0;
      break;
    case AML_MOD_OP:
      r = bv ? av % bv : 0;
      break;
    case AML_SHIFT_LEFT_OP:
      r = av << (bv & 63);
      break;
    case AML_SHIFT_RIGHT_OP:
      r = av >> (bv & 63);
      break;
    case AML_AND_OP:
      r = av & bv;
      break;
    case AML_OR_OP:
      r = av | bv;
      break;
    case AML_XOR_OP:
      r = av ^ bv;
      break;
    case AML_NAND_OP:
      r = ~(av & bv);
      break;
    case AML_NOR_OP:
      r = ~(av | bv);
      break;
    }
    ret = make_integer(r);
    if (op == AML_DIVIDE_OP) {
      // Divide (Dividendo, Divisor, Resto, Cociente)
      store_target(e, code, code_len, pos, make_integer(bv ? av % bv : 0));
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_NOT_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    uint64_t av = a ? aml_to_integer(a) : 0;
    uint64_t r = ~av;
    ret = make_integer(r);
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_LNOT_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    uint64_t av = a ? aml_to_integer(a) : 0;
    ret = make_integer(av == 0 ? 1 : 0);
    break;
  }

  case AML_LEQUAL_OP:
  case AML_LGREATER_OP:
  case AML_LLESS_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    aml_object_t *b = eval_term(e, code, code_len, pos);
    uint64_t av = a ? aml_to_integer(a) : 0;
    uint64_t bv = b ? aml_to_integer(b) : 0;
    uint64_t r;
    if (op == AML_LEQUAL_OP)
      r = (av == bv) ? 1 : 0;
    else if (op == AML_LGREATER_OP)
      r = (av > bv) ? 1 : 0;
    else
      r = (av < bv) ? 1 : 0;
    ret = make_integer(r);
    break;
  }

  case AML_LAND_OP:
  case AML_LOR_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    uint64_t av = a ? aml_to_integer(a) : 0;
    if (op == AML_LAND_OP && av == 0) {
      ret = make_integer(0);
    } else if (op == AML_LOR_OP && av != 0) {
      ret = make_integer(1);
    } else {
      aml_object_t *b = eval_term(e, code, code_len, pos);
      uint64_t bv = b ? aml_to_integer(b) : 0;
      ret = make_integer(bv != 0 ? 1 : 0);
    }
    break;
  }

  case AML_SIZE_OF_OP: {
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    uint64_t n = 0;
    if (a) {
      if (a->type == AML_BUFFER)
        n = a->buffer.len;
      else if (a->type == AML_STRING)
        n = a->string.len;
      else if (a->type == AML_PACKAGE)
        n = a->package.count;
    }
    ret = make_integer(n);
    break;
  }

  case AML_TO_INTEGER_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    ret = make_integer(a ? aml_to_integer(a) : 0);
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_TO_BUFFER_OP: {
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    if (a && a->type == AML_BUFFER)
      ret = a;
    else if (a && a->type == AML_STRING)
      ret = make_buffer((const uint8_t *)a->string.data, a->string.len + 1);
    else {
      uint64_t v = a ? aml_to_integer(a) : 0;
      uint8_t b[8];
      for (int k = 0; k < 8; k++)
        b[k] = (uint8_t)(v >> (8 * k));
      ret = make_buffer(b, 8);
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_TO_STRING_OP: {
    // ToString (Buffer, Length, Target)
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    uint64_t lim = aml_to_integer(eval_term(e, code, code_len, pos));
    if (a && a->type == AML_BUFFER) {
      uint32_t n = 0;
      while (n < a->buffer.len && a->buffer.data[n] && n < lim)
        n++;
      ret = make_string((const char *)a->buffer.data, n);
    } else if (a && a->type == AML_STRING) {
      ret = a;
    } else {
      ret = make_string("", 0);
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_TO_DECSTRING_OP:
  case AML_TO_HEXSTRING_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    uint64_t v = a ? aml_to_integer(a) : 0;
    char buf[24];
    int n = 0;
    if (op == AML_TO_DECSTRING_OP) {
      if (v == 0)
        buf[n++] = '0';
      else {
        char tmp[24];
        int t = 0;
        while (v) {
          tmp[t++] = (char)('0' + (v % 10));
          v /= 10;
        }
        while (t > 0)
          buf[n++] = tmp[--t];
      }
    } else {
      static const char hx[] = "0123456789ABCDEF";
      char tmp[24];
      int t = 0;
      if (v == 0)
        tmp[t++] = '0';
      while (v) {
        tmp[t++] = hx[v & 0xF];
        v >>= 4;
      }
      while (t > 0)
        buf[n++] = tmp[--t];
    }
    ret = make_string(buf, (uint32_t)n);
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_CONCAT_OP: {
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    aml_object_t *b = obj_value(eval_term(e, code, code_len, pos));
    if (a && b && a->type == AML_STRING && b->type == AML_STRING) {
      uint32_t n = a->string.len + b->string.len;
      char *s = (char *)kmalloc(n + 1);
      if (s) {
        memcpy(s, a->string.data, a->string.len);
        memcpy(s + a->string.len, b->string.data, b->string.len);
        s[n] = '\0';
        ret = make_string(s, n);
        kfree(s);
      }
    } else {
      uint64_t av = a ? aml_to_integer(a) : 0;
      uint64_t bv = b ? aml_to_integer(b) : 0;
      uint8_t buf[16];
      int i = 0;
      for (int k = 0; k < 8; k++)
        buf[i++] = (uint8_t)(av >> (k * 8));
      for (int k = 0; k < 8; k++)
        buf[i++] = (uint8_t)(bv >> (k * 8));
      ret = make_buffer(buf, 16);
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_CREATE_BITFIELD:
  case AML_CREATE_BYTE:
  case AML_CREATE_WORD:
  case AML_CREATE_DWORD:
  case AML_CREATE_QWORD: {
    // CreateXxxField (Buffer, Índice, Nombre)
    aml_object_t *b = obj_value(eval_term(e, code, code_len, pos));
    aml_object_t *x = eval_term(e, code, code_len, pos);
    size_t name_pos = *pos;
    if (skip_name(code, code_len, pos) < 0)
      break;
    name_define(e, code, code_len, name_pos,
                make_bufffield(b, op, x ? aml_to_integer(x) : 0));
    break;
  }

  case AML_CONCAT_RES_OP: {
    // ConcatenateResTemplate: las dos listas de recursos sin el EndTag de la
    // primera (2 bytes) y con uno solo al final (checksum 0 = no comprobar).
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    aml_object_t *b = obj_value(eval_term(e, code, code_len, pos));
    uint32_t la = a && a->type == AML_BUFFER ? a->buffer.len : 0;
    uint32_t lb = b && b->type == AML_BUFFER ? b->buffer.len : 0;
    la = la >= 2 ? la - 2 : 0;
    lb = lb >= 2 ? lb - 2 : 0;
    uint8_t *t = (uint8_t *)kmalloc(la + lb + 2);
    if (t) {
      if (la)
        memcpy(t, a->buffer.data, la);
      if (lb)
        memcpy(t + la, b->buffer.data, lb);
      t[la + lb] = 0x79;
      t[la + lb + 1] = 0;
      ret = make_buffer(t, la + lb + 2);
      kfree(t);
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_MID_OP: {
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    aml_object_t *idx = eval_term(e, code, code_len, pos);
    aml_object_t *len = eval_term(e, code, code_len, pos);
    uint64_t i = idx ? aml_to_integer(idx) : 0;
    uint64_t l = len ? aml_to_integer(len) : 0;
    if (a && a->type == AML_BUFFER) {
      if (i > a->buffer.len)
        i = a->buffer.len;
      uint64_t avail = a->buffer.len - i;
      if (l > avail)
        l = avail;
      ret = make_buffer(a->buffer.data + i, (uint32_t)l);
    } else if (a && a->type == AML_STRING) {
      if (i > a->string.len)
        i = a->string.len;
      uint64_t avail = a->string.len - i;
      if (l > avail)
        l = avail;
      ret = make_string(a->string.data + i, (uint32_t)l);
    } else {
      ret = make_integer(0);
    }
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_INDEX_OP: {
    // Index (Objeto, Índice, Target) → referencia a un elemento.
    aml_object_t *a = obj_value(eval_term(e, code, code_len, pos));
    aml_object_t *b = eval_term(e, code, code_len, pos);
    aml_object_t *r = alloc_obj(AML_INDEXREF);
    if (r) {
      r->idxref.target = a;
      r->idxref.index = (uint32_t)aml_to_integer(b);
    }
    ret = r ? r : make_integer(0);
    store_target(e, code, code_len, pos, ret);
    break;
  }

  case AML_REF_OF_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    ret = a;
    break;
  }

  case AML_DEREF_OF_OP: {
    aml_object_t *a = eval_term(e, code, code_len, pos);
    ret = obj_value(a);
    break;
  }

  case AML_IF_OP: {
    // PkgLength viene PRIMERO, luego Predicate, luego TermList.
    size_t pkg_start = *pos;
    uint32_t pkglen = decode_pkglength(code, code_len, pos);
    size_t pkg_end = pkg_start + pkglen;

    aml_object_t *cond = eval_term(e, code, code_len, pos);
    uint64_t c = cond ? aml_to_integer(cond) : 0;

    if (c) {
      while (*pos < pkg_end) {
        eval_term(e, code, code_len, pos);
        if (e->return_set || e->break_set)
          break;
      }
      *pos = pkg_end;
    } else {
      *pos = pkg_end;
    }

    // ¿Else?
    if (*pos < code_len && code[*pos] == AML_ELSE_OP) {
      (*pos)++;
      size_t ep_start = *pos;
      uint32_t eplen = decode_pkglength(code, code_len, pos);
      size_t ep_end = ep_start + eplen;
      if (!c) {
        while (*pos < ep_end) {
          eval_term(e, code, code_len, pos);
          if (e->return_set || e->break_set)
            break;
        }
      }
      *pos = ep_end;
    }
    break;
  }

  case AML_WHILE_OP: {
    // PkgLength + Predicate + TermList
    size_t pkg_start = *pos;
    uint32_t pkglen = decode_pkglength(code, code_len, pos);
    size_t pkg_end = pkg_start + pkglen;
    size_t predicate_pos = *pos;

    int iter = 0;
    for (;;) {
      if (++iter > AML_WHILE_MAX_ITER) {
        LOG_WARN("[AML] While sin converger tras %d iteraciones", iter);
        break;
      }
      *pos = predicate_pos;
      aml_object_t *cond = eval_term(e, code, code_len, pos);
      uint64_t c = cond ? aml_to_integer(cond) : 0;
      if (!c) {
        *pos = pkg_end;
        break;
      }

      while (*pos < pkg_end) {
        eval_term(e, code, code_len, pos);
        if (e->return_set) {
          *pos = pkg_end;
          return e->ret_val;
        }
        if (e->break_set) {
          e->break_set = 0;
          *pos = pkg_end;
          break;
        }
        if (e->continue_set) {
          e->continue_set = 0;
          break;
        }
      }
      if (*pos >= pkg_end)
        *pos = pkg_end;
    }
    break;
  }

  case AML_BREAK_OP:
    e->break_set = 1;
    break;

  case AML_CONTINUE_OP:
    e->continue_set = 1;
    break;

  case AML_NOOP_OP:
  case AML_BREAKPOINT_OP:
    break;

  case AML_NOTIFY_OP: {
    // Notify (Object, Value). El aviso se entrega a quien lo haya pedido con
    // aml_set_notify_handler; se llama con el intérprete en marcha, así que
    // solo debe apuntarlo y volver.
    aml_node_t *target = NULL;
    if (*pos < code_len && is_name_lead(code[*pos])) {
      target = name_node(e, code, code_len, pos);
    } else {
      eval_term(e, code, code_len, pos);
    }
    aml_object_t *v = eval_term(e, code, code_len, pos);
    if (target && g_notify)
      notify_deliver(target, (uint32_t)aml_to_integer(v));
    break;
  }

  case AML_EXT_OP_PREFIX: {
    if (op == AML_EXT_OP_PREFIX) {
      uint8_t ext = code[(*pos)++];
      switch (ext) {
      case AML_EXT_MUTEX_OP: {
        // Mutex (Nombre, SyncLevel) dentro de un método.
        skip_name(code, code_len, pos);
        if (*pos < code_len)
          (*pos)++;
        break;
      }
      case AML_EXT_RELEASE: {
        // Release (Mutex). El intérprete es de un solo hilo por llamada:
        // los mutex de AML no se modelan.
        if (*pos < code_len && is_name_lead(code[*pos])) {
          skip_name(code, code_len, pos);
        } else {
          eval_term(e, code, code_len, pos);
        }
        break;
      }
      case AML_EXT_ACQUIRE: {
        // Acquire (Mutex, WordData timeout) → 0 = conseguido.
        if (*pos < code_len && is_name_lead(code[*pos])) {
          skip_name(code, code_len, pos);
        } else {
          eval_term(e, code, code_len, pos);
        }
        *pos += 2;
        if (*pos > code_len)
          *pos = code_len;
        ret = make_integer(0);
        break;
      }
      case AML_EXT_DEBUG: {
        ret = make_integer(0);
        break;
      }
      case AML_EXT_STALL: {
        aml_stall_us(aml_to_integer(eval_term(e, code, code_len, pos)));
        break;
      }
      case AML_EXT_SLEEP: {
        aml_sleep_ms(aml_to_integer(eval_term(e, code, code_len, pos)));
        break;
      }
      case AML_EXT_REVISION: {
        ret = make_integer(2); // ACPI 2.0
        break;
      }
      case AML_EXT_CREATE_FIELD: { // CreateField (Buffer, Bit, NumBits, Nombre)
        aml_object_t *b = obj_value(eval_term(e, code, code_len, pos));
        aml_object_t *x = eval_term(e, code, code_len, pos);
        aml_object_t *w = eval_term(e, code, code_len, pos);
        size_t name_pos = *pos;
        if (skip_name(code, code_len, pos) < 0)
          break;
        aml_object_t *f =
            make_bufffield(b, AML_CREATE_BITFIELD, x ? aml_to_integer(x) : 0);
        if (f)
          f->bfield.bit_len = w ? (uint32_t)aml_to_integer(w) : 0;
        name_define(e, code, code_len, name_pos, f);
        break;
      }
      case AML_EXT_TIMER: {
        ret = make_integer(0);
        break;
      }
      case AML_EXT_FATAL: {
        // Fatal no debería aparecer en métodos evaluables.
        break;
      }
      case AML_EXT_COND_REF_OF: {
        // CondRefOf (Object, Target). Devolvemos 1 si existe.
        aml_object_t *a = NULL;
        if (*pos < code_len && is_name_lead(code[*pos])) {
          int kind;
          a = name_object(e, code, code_len, pos, &kind); // sin invocar métodos
          if (kind == NAME_OSI || kind == NAME_REV)
            a = make_integer(1);
        } else {
          a = eval_term(e, code, code_len, pos);
        }
        ret = make_integer(a != NULL ? 1 : 0);
        store_target(e, code, code_len, pos, a);
        break;
      }
      default:
        // Desconocido: no podemos saber la longitud. Abortar.
        *pos = code_len;
        break;
      }
    }
    break;
  }

  case AML_PACKAGE_OP: {
    size_t pkg_start = *pos;
    uint32_t pkglen = decode_pkglength(code, code_len, pos);
    size_t pkg_end = pkg_start + pkglen;
    uint32_t nelem = 0;
    if (*pos < pkg_end)
      nelem = code[(*pos)++];
    aml_object_t *pkg = make_package(nelem);
    if (pkg) {
      for (uint32_t i = 0; i < nelem && *pos < pkg_end; i++) {
        pkg->package.elems[i] = eval_term(e, code, code_len, pos);
        if (!pkg->package.elems[i])
          pkg->package.elems[i] = make_integer(0);
      }
    }
    *pos = pkg_end;
    ret = pkg;
    break;
  }

  case AML_VAR_PACKAGE_OP: {
    size_t pkg_start = *pos;
    uint32_t pkglen = decode_pkglength(code, code_len, pos);
    size_t pkg_end = pkg_start + pkglen;
    aml_object_t *nv = eval_term(e, code, code_len, pos);
    uint32_t nelem = nv ? (uint32_t)aml_to_integer(nv) : 0;
    aml_object_t *pkg = make_package(nelem);
    if (pkg) {
      for (uint32_t i = 0; i < nelem && *pos < pkg_end; i++) {
        pkg->package.elems[i] = eval_term(e, code, code_len, pos);
        if (!pkg->package.elems[i])
          pkg->package.elems[i] = make_integer(0);
      }
    }
    *pos = pkg_end;
    ret = pkg;
    break;
  }

  case AML_BUFFER_OP: {
    size_t pkg_start = *pos;
    uint32_t pkglen = decode_pkglength(code, code_len, pos);
    size_t pkg_end = pkg_start + pkglen;
    aml_object_t *sz = eval_term(e, code, code_len, pos);
    uint64_t n = sz ? aml_to_integer(sz) : 0;
    size_t avail = (*pos < pkg_end) ? pkg_end - *pos : 0;
    if (n > avail)
      n = avail;
    ret = make_buffer(code + *pos, (uint32_t)n);
    *pos = pkg_end;
    break;
  }

  case AML_NAME_OP: {
    // Name dentro de método: definir local.
    size_t name_pos = *pos;
    if (skip_name(code, code_len, pos) < 0)
      break;
    aml_object_t *v = eval_term(e, code, code_len, pos);
    name_define(e, code, code_len, name_pos, v);
    ret = v;
    break;
  }

  default: {
    // ¿Referencia a un NameString?
    if ((op >= 'A' && op <= 'Z') || op == '_' || op == '\\' || op == '^') {
      (*pos)--; // volver a incluir el primer char
      int kind;
      aml_object_t *v = name_object(e, code, code_len, pos, &kind);
      if (kind == NAME_BAD)
        break;
      if (kind == NAME_OSI) {
        aml_object_t *q = eval_term(e, code, code_len, pos);
        ret = make_integer(osi_supported(aml_to_string(q)) ? ~0ULL : 0);
        break;
      }
      if (kind == NAME_REV) { // revisión ACPI que decimos soportar
        ret = make_integer(2);
        break;
      }
      if (v && v->type == AML_METHOD) {
        // Es un método. Si va seguido de argumentos, los consumimos.
        // Contamos según arg_count del método.
        int nargs = v->method.arg_count;
        aml_object_t *argbuf[AML_MAX_ARGS] = {0};
        for (int i = 0; i < nargs && *pos < code_len; i++) {
          argbuf[i] = eval_term(e, code, code_len, pos);
        }
        ret = eval_method(v, argbuf, nargs, e->depth + 1);
      } else if (v) {
        ret = v->type == AML_FIELD ? field_read(v) : v;
      } else {
        ret = make_integer(0);
      }
      break;
    }
    // Desconocido: no podemos saber la longitud. Abortamos.
    *pos = code_len;
    break;
  }
  }

done:
  e->depth--;
  return ret;
}

static aml_object_t *eval_method(aml_object_t *m, aml_object_t **args,
                                 int nargs, int depth) {
  if (!m || m->type != AML_METHOD)
    return m;
  if (m->method.code_len == 0)
    return make_integer(0);

  eval_ctx_t e;
  memset(&e, 0, sizeof(e));
  e.scope = m->method.scope;
  e.depth = depth;
  for (int i = 0; i < nargs && i < AML_MAX_ARGS; i++)
    e.args[i] = args[i];

  size_t pos = 0;
  while (pos < m->method.code_len) {
    aml_object_t *r = eval_term(&e, m->method.code, m->method.code_len, &pos);
    (void)r;
    if (e.return_set)
      break;
  }

  // Liberar locales del método.
  local_var_t *lv = e.method_locals;
  while (lv) {
    local_var_t *next = lv->next;
    kfree(lv);
    lv = next;
  }

  return e.return_set && e.ret_val ? e.ret_val : make_integer(0);
}

// ===========================================================================
// API pública
// ===========================================================================
static aml_node_t *lookup_path_caller(const char *path) {
  // Reconoce path con o sin '\' inicial.
  return lookup_path_abs(path);
}

aml_object_t *aml_eval(const char *path) {
  if (!g_ready || !g_root || !path)
    return NULL;
  aml_node_t *n = lookup_path_caller(path);
  if (!n || !n->value)
    return NULL;
  if (n->value->type == AML_METHOD)
    return eval_method(n->value, NULL, 0, 0);
  return n->value;
}

aml_object_t *aml_eval_int_args(const char *path, const uint64_t *args,
                                int nargs) {
  if (!g_ready || !g_root || !path)
    return NULL;
  aml_node_t *n = lookup_path_caller(path);
  if (!n || !n->value)
    return NULL;
  if (n->value->type != AML_METHOD)
    return n->value;
  aml_object_t *objs[AML_MAX_ARGS];
  if (nargs > AML_MAX_ARGS)
    nargs = AML_MAX_ARGS;
  for (int i = 0; i < nargs; i++)
    objs[i] = make_integer(args[i]);
  return eval_method(n->value, objs, nargs, 0);
}

aml_object_t *aml_eval_dsm(const char *path, const uint8_t uuid[16],
                           uint64_t rev, uint64_t func) {
  if (!g_ready || !g_root || !path)
    return NULL;
  aml_node_t *n = lookup_path_caller(path);
  if (!n || !n->value || n->value->type != AML_METHOD)
    return NULL;
  aml_object_t *objs[4] = {make_buffer(uuid, 16), make_integer(rev),
                           make_integer(func), make_package(0)};
  return eval_method(n->value, objs, 4, 0);
}

// ---------------------------------------------------------------------------
// Diagnostico de energia: dispositivos de boton/EC/tapa y metodos de GPE.
// Sirve para saber, en hardware real, como llega el evento del boton de
// encendido (fijo, dispositivo PNP0C0C por GPE, EC con _Qxx).
// ---------------------------------------------------------------------------
static void diag_path(const aml_node_t *n, char *out, size_t cap) {
  const aml_node_t *chain[16];
  int depth = 0;
  for (; n && n != g_root && depth < 16; n = n->parent)
    chain[depth++] = n;
  size_t pos = 0;
  for (int i = depth - 1; i >= 0 && pos + 6 < cap; i--) {
    out[pos++] = i == depth - 1 ? '\\' : '.';
    for (int k = 0; k < 4; k++)
      out[pos++] = chain[i]->name[k];
  }
  if (depth == 0 && cap > 1)
    out[pos++] = '\\';
  out[pos] = 0;
}

static int diag_hid_kind(const aml_node_t *n, const char **kind) {
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    if (memcmp(c->name, "_HID", 4) != 0 || !c->value)
      continue;
    if (c->value->type == AML_INTEGER) {
      // EISAID: 0x0C0CD041 = PNP0C0C, etc. (orden de bytes de EISAID).
      switch ((uint32_t)c->value->integer) {
      case 0x0C0CD041: *kind = "PNP0C0C (boton de encendido)"; return 1;
      case 0x0E0CD041: *kind = "PNP0C0E (boton de suspension)"; return 1;
      case 0x0D0CD041: *kind = "PNP0C0D (tapa)"; return 1;
      case 0x090CD041: *kind = "PNP0C09 (EC)"; return 1;
      case 0x0A0CD041: *kind = "PNP0C0A (bateria)"; return 1;
      }
    } else if (c->value->type == AML_STRING && c->value->string.data) {
      const char *s = c->value->string.data;
      if (!strcmp(s, "PNP0C0C")) { *kind = "PNP0C0C (boton de encendido)"; return 1; }
      if (!strcmp(s, "PNP0C0E")) { *kind = "PNP0C0E (boton de suspension)"; return 1; }
      if (!strcmp(s, "PNP0C0D")) { *kind = "PNP0C0D (tapa)"; return 1; }
      if (!strcmp(s, "PNP0C09")) { *kind = "PNP0C09 (EC)"; return 1; }
      if (!strcmp(s, "PNP0C0A")) { *kind = "PNP0C0A (bateria)"; return 1; }
    }
  }
  return 0;
}

static void diag_walk(const aml_node_t *n, int depth) {
  if (depth > 12)
    return;
  const char *kind = NULL;
  char path[96];
  if (n != g_root && diag_hid_kind(n, &kind)) {
    diag_path(n, path, sizeof(path));
    LOG_INFO("[AML] diag: %s en %s", kind, path);
    if (!strcmp(kind, "PNP0C09 (EC)")) {
      char qs[160];
      size_t pos = 0;
      for (const aml_node_t *c = n->children; c; c = c->sibling) {
        if (c->name[0] == '_' && c->name[1] == 'Q' && pos + 6 < sizeof(qs)) {
          memcpy(qs + pos, c->name, 4);
          pos += 4;
          qs[pos++] = ' ';
        }
        if (!memcmp(c->name, "_GPE", 4) && c->value &&
            c->value->type == AML_INTEGER)
          LOG_INFO("[AML] diag:   EC _GPE=%lu", (unsigned long)c->value->integer);
      }
      qs[pos] = 0;
      LOG_INFO("[AML] diag:   EC metodos _Qxx: %s", pos ? qs : "(ninguno)");
    }
  }
  if (n->name[0] == '_' && n->name[1] == 'G' && n->name[2] == 'P' &&
      n->name[3] == 'E') {
    char gs[240];
    size_t pos = 0;
    for (const aml_node_t *c = n->children; c; c = c->sibling) {
      if (c->name[0] == '_' && (c->name[1] == 'L' || c->name[1] == 'E') &&
          pos + 6 < sizeof(gs)) {
        memcpy(gs + pos, c->name, 4);
        pos += 4;
        gs[pos++] = ' ';
      }
    }
    gs[pos] = 0;
    LOG_INFO("[AML] diag: metodos de GPE: %s", pos ? gs : "(ninguno)");
  }
  for (const aml_node_t *c = n->children; c; c = c->sibling)
    diag_walk(c, depth + 1);
}

void aml_diag_power(void) {
  if (!g_ready || !g_root)
    return;
  diag_walk(g_root, 0);
}


// ---------------------------------------------------------------------------
// Controlador embebido: puertos y consultas _Qxx que pulsan el boton.
// Sin ejecutar AML (el interprete no tiene campos de EC): se busca en el
// cuerpo de cada _Qxx un Notify (0x86) cuyo objetivo sea un dispositivo
// PNP0C0C y el valor 0x80.
// ---------------------------------------------------------------------------
static int node_is_kind(const aml_node_t *n, const char *prefix) {
  const char *k = NULL;
  return diag_hid_kind(n, &k) && !strncmp(k, prefix, 7);
}

static const aml_node_t *find_kind(const aml_node_t *n, const char *prefix,
                                   int depth) {
  if (depth > 12)
    return NULL;
  if (n != g_root && node_is_kind(n, prefix))
    return n;
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    const aml_node_t *r = find_kind(c, prefix, depth + 1);
    if (r)
      return r;
  }
  return NULL;
}

// Recoge los nombres (4 letras) de todos los PNP0C0C.
static int collect_buttons(const aml_node_t *n, char (*names)[4], int max,
                           int cnt, int depth) {
  if (depth > 12)
    return cnt;
  if (n != g_root && node_is_kind(n, "PNP0C0C") && cnt < max)
    memcpy(names[cnt++], n->name, 4);
  for (const aml_node_t *c = n->children; c; c = c->sibling)
    cnt = collect_buttons(c, names, max, cnt, depth + 1);
  return cnt;
}

// Lee los puertos de E/S de un _CRS (descriptores 0x47 y 0x4B).
static int crs_ports(aml_object_t *crs, uint16_t *ports, int max) {
  uint32_t len = 0;
  uint8_t *b = aml_to_buffer(crs, &len);
  int n = 0;
  uint32_t i = 0;
  while (b && i < len && n < max) {
    uint8_t tag = b[i];
    if (tag & 0x80) {
      if (i + 3 > len)
        break;
      i += 3u + (b[i + 1] | (b[i + 2] << 8));
      continue;
    }
    uint8_t type = (tag >> 3) & 0xF, sl = tag & 7;
    if (type == 0xF)
      break;
    if (i + 1u + sl > len)
      break;
    if (type == 0x8 && sl >= 7)
      ports[n++] = (uint16_t)(b[i + 2] | (b[i + 3] << 8));
    else if (type == 0x9 && sl >= 3)
      ports[n++] = (uint16_t)(b[i + 1] | (b[i + 2] << 8));
    i += 1u + sl;
  }
  return n;
}

static int hexv(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

// 1 si el cuerpo contiene Notify(<alguno de names>, 0x80).
static int body_notifies_button(const uint8_t *code, uint32_t len,
                                char (*names)[4], int nnames) {
  for (uint32_t i = 0; i + 6 < len; i++) {
    if (code[i] != 0x86)
      continue;
    uint32_t p = i + 1;
    while (p < len && (code[p] == '\\' || code[p] == '^'))
      p++;
    uint32_t segs = 1;
    if (p < len && code[p] == 0x2E) { segs = 2; p++; }
    else if (p < len && code[p] == 0x2F) { if (p + 1 >= len) break; segs = code[p + 1]; p += 2; }
    else if (p < len && code[p] == 0x00) continue;
    if (segs == 0 || p + 4u * segs + 2 > len)
      continue;
    const uint8_t *last = code + p + 4 * (segs - 1);
    uint32_t v = p + 4 * segs;
    int val = -1;
    if (code[v] == 0x0A)
      val = code[v + 1];
    if (val != 0x80)
      continue;
    for (int k = 0; k < nnames; k++)
      if (!memcmp(last, names[k], 4))
        return 1;
  }
  return 0;
}

// Salidas de video ACPI con control de brillo (_BCL + _BCM bajo el mismo
// dispositivo, ACPI 5 B.6): rutas completas en `paths`.
static int collect_backlight(const aml_node_t *n, char (*paths)[96], int max,
                             int cnt, int depth) {
  if (depth > 12 || cnt >= max)
    return cnt;
  int bcl = 0, bcm = 0;
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    if (!c->value || c->value->type != AML_METHOD)
      continue;
    if (!memcmp(c->name, "_BCL", 4))
      bcl = 1;
    else if (!memcmp(c->name, "_BCM", 4))
      bcm = 1;
  }
  if (n != g_root && bcl && bcm)
    diag_path(n, paths[cnt++], 96);
  for (const aml_node_t *c = n->children; c && cnt < max; c = c->sibling)
    cnt = collect_backlight(c, paths, max, cnt, depth + 1);
  return cnt;
}

int aml_find_backlight(char (*paths)[96], int max) {
  if (!g_ready || !g_root || !paths || max <= 0)
    return 0;
  return collect_backlight(g_root, paths, max, 0, 0);
}

int aml_find_battery(char *path, size_t cap) {
  if (!path || cap < 8 || !g_ready || !g_root)
    return -1;
  const aml_node_t *b = find_kind(g_root, "PNP0C0A", 0);
  if (!b)
    return -1;
  diag_path(b, path, cap);
  return 0;
}

// Codifica un identificador EISA ("TOS6208") como lo guarda EisaId() en AML.
static uint32_t eisa_id(const char *s) {
  if (strlen(s) != 7)
    return 0;
  for (int i = 0; i < 3; i++)
    if (s[i] < 'A' || s[i] > 'Z')
      return 0;
  uint32_t v = ((uint32_t)(s[0] - 0x40) & 31) << 26 |
               ((uint32_t)(s[1] - 0x40) & 31) << 21 |
               ((uint32_t)(s[2] - 0x40) & 31) << 16;
  for (int i = 0; i < 4; i++) {
    int h = hexv(s[3 + i]);
    if (h < 0)
      return 0;
    v |= (uint32_t)h << (12 - 4 * i);
  }
  return __builtin_bswap32(v);
}

static const aml_node_t *find_hid(const aml_node_t *n, const char *hid,
                                  uint32_t eisa, int depth) {
  if (depth > 12)
    return NULL;
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    if (!memcmp(c->name, "_HID", 4) && c->value && n != g_root &&
        ((c->value->type == AML_INTEGER && eisa &&
          (uint32_t)c->value->integer == eisa) ||
         (c->value->type == AML_STRING && c->value->string.data &&
          !strcmp(c->value->string.data, hid))))
      return n;
    const aml_node_t *r = find_hid(c, hid, eisa, depth + 1);
    if (r)
      return r;
  }
  return NULL;
}

int aml_find_hid(const char *hid, char *path, size_t cap) {
  if (!hid || !path || cap < 8 || !g_ready || !g_root)
    return -1;
  const aml_node_t *n = find_hid(g_root, hid, eisa_id(hid), 0);
  if (!n)
    return -1;
  diag_path(n, path, cap);
  return 0;
}

// Recorre los dispositivos con ese _HID; *skip cuenta los que faltan por saltar.
static const aml_node_t *find_hid_nth(const aml_node_t *n, const char *hid,
                                      uint32_t eisa, int *skip, int depth) {
  if (depth > 12)
    return NULL;
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    if (!memcmp(c->name, "_HID", 4) && c->value && n != g_root &&
        ((c->value->type == AML_INTEGER && eisa &&
          (uint32_t)c->value->integer == eisa) ||
         (c->value->type == AML_STRING && c->value->string.data &&
          !strcmp(c->value->string.data, hid))) &&
        (*skip)-- == 0)
      return n;
    const aml_node_t *r = find_hid_nth(c, hid, eisa, skip, depth + 1);
    if (r)
      return r;
  }
  return NULL;
}

int aml_find_hid_nth(const char *hid, int nth, char *path, size_t cap) {
  if (!hid || !path || cap < 8 || nth < 0 || !g_ready || !g_root)
    return -1;
  const aml_node_t *n = find_hid_nth(g_root, hid, eisa_id(hid), &nth, 0);
  if (!n)
    return -1;
  diag_path(n, path, cap);
  return 0;
}

int aml_resolve(const char *scope, const char *name, char *path, size_t cap) {
  if (!scope || !name || !path || cap < 8 || !g_ready || !g_root)
    return -1;
  aml_node_t *n = NULL;
  if (name[0] == '\\') {
    n = lookup_path_caller(name);
  } else {
    // Relativo: los '^' suben un nivel; el primer nombre se busca hacia arriba.
    aml_node_t *s = lookup_path_caller(scope);
    int up = 0;
    for (; *name == '^' && s; name++, up = 1)
      s = s->parent;
    while (s && *name) {
      char seg[5] = "____";
      int k = 0;
      for (; *name && *name != '.'; name++)
        if (k < 4)
          seg[k++] = *name;
      if (*name == '.')
        name++;
      n = find_child(s, seg);
      for (aml_node_t *p = s->parent; !n && !up && p; p = p->parent)
        n = find_child(p, seg);
      up = 1;
      s = n;
    }
  }
  if (!n)
    return -1;
  diag_path(n, path, cap);
  return 0;
}

int aml_dsd_prop(const char *dev, const char *prop, uint64_t *vals, int max) {
  static const uint8_t props_uuid[16] = {0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e,
                                         0x8c, 0x4d, 0x8a, 0x91, 0xbc, 0x9b,
                                         0xbf, 0x4a, 0xa3, 0x01};
  char q[140];
  size_t l = strlen(dev);
  if (l + 6 > sizeof(q))
    return -1;
  memcpy(q, dev, l);
  memcpy(q + l, "._DSD", 6);
  aml_object_t *o = lookup_path_caller(q) ? obj_value(aml_eval(q)) : NULL;
  if (!o || o->type != AML_PACKAGE)
    return -1;
  for (uint32_t i = 0; i + 1 < o->package.count; i += 2) {
    aml_object_t *u = obj_value(o->package.elems[i]);
    aml_object_t *t = obj_value(o->package.elems[i + 1]);
    if (!u || !t || u->type != AML_BUFFER || u->buffer.len != 16 ||
        memcmp(u->buffer.data, props_uuid, 16) || t->type != AML_PACKAGE)
      continue;
    if (!prop)
      return 1; // solo se preguntaba si hay propiedades
    for (uint32_t j = 0; j < t->package.count; j++) {
      aml_object_t *kv = obj_value(t->package.elems[j]);
      if (!kv || kv->type != AML_PACKAGE || kv->package.count < 2)
        continue;
      aml_object_t *k = obj_value(kv->package.elems[0]);
      if (!k || k->type != AML_STRING || strcmp(k->string.data, prop))
        continue;
      aml_object_t *v = obj_value(kv->package.elems[1]);
      if (v && v->type == AML_INTEGER) {
        if (max > 0)
          vals[0] = v->integer;
        return 1;
      }
      if (!v || v->type != AML_PACKAGE)
        return -1;
      for (uint32_t m = 0; m < v->package.count && (int)m < max; m++) {
        aml_object_t *x = v->package.elems[m];
        vals[m] = x && x->type == AML_INTEGER ? x->integer : AML_DSD_REF;
      }
      return (int)v->package.count;
    }
  }
  return -1;
}

// 1 si algún _WDG (dispositivos PNP0C14) contiene el GUID en formato binario.
static int wdg_has(const aml_node_t *n, const uint8_t guid[16], int depth) {
  if (depth > 12)
    return 0;
  for (const aml_node_t *c = n->children; c; c = c->sibling) {
    if (!memcmp(c->name, "_WDG", 4) && c->value &&
        c->value->type == AML_BUFFER)
      for (uint32_t i = 0; i + 20 <= c->value->buffer.len; i += 20)
        if (!memcmp(c->value->buffer.data + i, guid, 16))
          return 1;
    if (wdg_has(c, guid, depth + 1))
      return 1;
  }
  return 0;
}

int aml_wmi_has_guid(const uint8_t guid[16]) {
  return g_ready && g_root && wdg_has(g_root, guid, 0);
}

int aml_find_ec(aml_ec_info_t *out) {
  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  if (!g_ready || !g_root)
    return -1;
  const aml_node_t *ec = find_kind(g_root, "PNP0C09", 0);
  if (!ec)
    return -1;
  out->found = 1;
  out->data_port = 0x62;
  out->cmd_port = 0x66;

  char path[96], crs_path[110];
  diag_path(ec, path, sizeof(path));
  strncpy(out->path, path, sizeof(out->path) - 1);
  size_t pl = strlen(path);
  memcpy(crs_path, path, pl);
  memcpy(crs_path + pl, "._CRS", 6);
  uint16_t ports[4];
  int np = crs_ports(aml_eval(crs_path), ports, 4);
  if (np >= 2) {
    out->data_port = ports[0];
    out->cmd_port = ports[1];
    out->crs_ok = 1;
  }

  char names[8][4];
  int nb = collect_buttons(g_root, names, 8, 0, 0);
  for (const aml_node_t *c = ec->children; c; c = c->sibling) {
    if (c->name[0] != '_' || c->name[1] != 'Q' || !c->value ||
        c->value->type != AML_METHOD)
      continue;
    int h = hexv(c->name[2]), l = hexv(c->name[3]);
    if (h < 0 || l < 0)
      continue;
    out->nq++;
    unsigned q = (unsigned)(h * 16 + l);
    if (body_notifies_button(c->value->method.code, c->value->method.code_len,
                             names, nb)) {
      out->power_q[q >> 3] |= (uint8_t)(1u << (q & 7));
      out->power_q_count++;
    }
  }
  return 0;
}

int aml_method_exists(const char *path) {
  if (!g_ready || !g_root || !path)
    return 0;
  aml_node_t *n = lookup_path_caller(path);
  return n && n->value && n->value->type == AML_METHOD;
}

uint64_t aml_to_integer(aml_object_t *obj) {
  if (obj && (obj->type == AML_FIELD || obj->type == AML_INDEXREF ||
              obj->type == AML_BUFFFIELD))
    obj = obj_value(obj);
  if (!obj)
    return 0;
  switch (obj->type) {
  case AML_INTEGER:
    return obj->integer;
  case AML_STRING: {
    const char *s = obj->string.data;
    if (!s)
      return 0;
    while (*s == ' ' || *s == '\t')
      s++;
    int neg = 0;
    if (*s == '-') {
      neg = 1;
      s++;
    } else if (*s == '+')
      s++;
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
      s += 2;
      while (1) {
        char c = *s;
        uint32_t d;
        if (c >= '0' && c <= '9')
          d = c - '0';
        else if (c >= 'a' && c <= 'f')
          d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
          d = c - 'A' + 10;
        else
          break;
        v = (v << 4) | d;
        s++;
      }
    } else {
      while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s - '0');
        s++;
      }
    }
    return neg ? (uint64_t)(-(int64_t)v) : v;
  }
  case AML_BUFFER:
    if (obj->buffer.len >= 1)
      return obj->buffer.data[0];
    return 0;
  default:
    return 0;
  }
}

const char *aml_to_string(aml_object_t *obj) {
  if (!obj || obj->type != AML_STRING)
    return "";
  return obj->string.data;
}

uint8_t *aml_to_buffer(aml_object_t *obj, uint32_t *out_len) {
  if (out_len)
    *out_len = 0;
  if (!obj || obj->type != AML_BUFFER)
    return NULL;
  if (out_len)
    *out_len = obj->buffer.len;
  return obj->buffer.data;
}

int aml_package_count(aml_object_t *pkg) {
  if (!pkg || pkg->type != AML_PACKAGE)
    return 0;
  return (int)pkg->package.count;
}

int aml_get_integer(const char *path, uint64_t *out) {
  aml_object_t *o = aml_eval(path);
  if (!o)
    return -1;
  *out = aml_to_integer(o);
  return 0;
}

int aml_get_package(const char *path, aml_object_t ***elems, uint32_t *count) {
  aml_object_t *o = aml_eval(path);
  if (!o || o->type != AML_PACKAGE)
    return -1;
  *elems = o->package.elems;
  *count = o->package.count;
  return 0;
}

// Busca _S5_/_S4_/_S3_ y devuelve los SLP_TYPa/b.
int aml_find_sleep_state(const char *name, uint8_t *slp_typa,
                         uint8_t *slp_typb) {
  aml_object_t *s = aml_eval(name);
  if (!s || s->type != AML_PACKAGE || s->package.count < 2)
    return -1;
  *slp_typa = (uint8_t)aml_to_integer(s->package.elems[0]);
  *slp_typb = (uint8_t)aml_to_integer(s->package.elems[1]);
  return 0;
}

// ===========================================================================
// Init
// ===========================================================================
extern const uint8_t *acpi_get_dsdt(void);
extern int acpi_get_ssdt_count(void);
extern const uint8_t *acpi_get_ssdt(int i);

int aml_init(void) {
  g_root = alloc_node();
  if (!g_root)
    return -1;
  memcpy(g_root->name, "\\___", 5);
  g_root->parent = NULL;

  const uint8_t *dsdt = acpi_get_dsdt();
  if (!dsdt) {
    LOG_ERR("[AML] DSDT no disponible");
    return -1;
  }

  uint32_t dsdt_len = *(const uint32_t *)(dsdt + 4);
  if (dsdt_len < 36) {
    LOG_ERR("[AML] DSDT demasiado corto (%u)", dsdt_len);
    return -1;
  }

  parse_ctx_t c = {
      .data = dsdt + 36,
      .len = dsdt_len - 36,
      .pos = 0,
      .scope = g_root,
  };
  parse_term_list(&c, c.len);

  int ssdt_count = acpi_get_ssdt_count();
  int ssdt_ok = 0;
  for (int i = 0; i < ssdt_count; i++) {
    LOG_INFO("[AML] Procesando SSDT[%d]...", i);
    const uint8_t *ssdt = acpi_get_ssdt(i);
    if (!ssdt) {
      LOG_WARN("[AML] SSDT[%d] = NULL", i);
      continue;
    }
    uint32_t ssdt_len = *(const uint32_t *)(ssdt + 4);
    LOG_INFO("[AML] SSDT[%d]: sig='%c%c%c%c' len=%u", i, ssdt[0], ssdt[1],
             ssdt[2], ssdt[3], ssdt_len);
    if (ssdt_len < 36) {
      LOG_WARN("[AML] SSDT[%d] len<36", i);
      continue;
    }
    parse_ctx_t sc = {
        .data = ssdt + 36,
        .len = ssdt_len - 36,
        .pos = 0,
        .scope = g_root,
    };
    parse_term_list(&sc, sc.len);
    ssdt_ok++;
    LOG_INFO("[AML] SSDT[%d] OK", i);
  }

  g_ready = 1;
  LOG_INFO("[AML] Namespace construido (%d nodos, %d/%d SSDTs)",
           g_node_pool_used, ssdt_ok, ssdt_count);
  ec_setup(); // _REG del controlador embebido (batería en portátiles)
  if (g_ec_state == 1)
    LOG_INFO("[AML] EC en 0x%x/0x%x: espacio EmbeddedControl activo",
             g_ec_data, g_ec_cmd);
  return 0;
}

void aml_dump_namespace(void) {
  if (!g_root)
    return;
  LOG_INFO("[AML] Namespace raíz con %d nodos", g_node_pool_used);
}