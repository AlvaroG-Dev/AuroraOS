// kernel/acpi_aml.h
#ifndef KERNEL_ACPI_AML_H
#define KERNEL_ACPI_AML_H

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Intérprete AML mínimo para ACPI.
//
// Soporta lo necesario para:
//   - _PSS (Performance Supported States)
//   - _PCT (Performance Control)
//   - _PPC (Performance Present Capabilities)
//   - _S5_ (Soft Off), _S4_ (Hibernate), _S3_ (Suspend)
//   - _STA, _HID, _UID, _CRS (parcial)
//
// NO soporta (documentado):
//   - OperationRegions no-SystemMemory (SMBus, PCI_Config, ...)
//   - metodos de GPE (los _Qxx del EC y Notify si: ver acpi_hotkeys.c)
//   - Some advanced opcodes
// ---------------------------------------------------------------------------

typedef struct aml_object aml_object_t;
typedef struct aml_node aml_node_t;

typedef enum {
  AML_UNINITIALIZED = 0,
  AML_INTEGER,
  AML_STRING,
  AML_BUFFER,
  AML_PACKAGE,
  AML_FIELD,
  AML_DEVICE,
  AML_EVENT,
  AML_METHOD,
  AML_MUTEX,
  AML_OPREGION,
  AML_POWERRES,
  AML_PROCESSOR,
  AML_THERMALZONE,
  AML_BUFFFIELD,
  AML_REFERENCE,
  AML_ALIAS,
  AML_INDEXREF, // resultado de Index(): elemento de package/buffer
} aml_type_t;

struct aml_object {
  aml_type_t type;
  union {
    uint64_t integer;
    struct {
      char *data;
      uint32_t len;
    } string;
    struct {
      uint8_t *data;
      uint32_t len;
    } buffer;
    struct {
      aml_object_t **elems;
      uint32_t count;
    } package;
    struct {
      uint8_t *code;
      uint32_t code_len;
      uint8_t arg_count;
      uint8_t flags;
      aml_node_t *scope;
    } method;
    struct {
      uint64_t base;
      uint32_t len;
      uint8_t *buf;   // SystemMemory mapeada (perezoso)
      uint8_t space;  // 0 memoria, 1 E/S, 2 PCI, 3 EC, ...
    } opregion;
    struct {
      aml_node_t *region; // nodo de la OperationRegion
      uint32_t bit_off;
      uint32_t bit_len;
      uint8_t access; // AccessType: 0 Any, 1 Byte, 2 Word, 3 DWord, 4 QWord
    } field;
    struct {
      aml_object_t *target; // package o buffer
      uint32_t index;
    } idxref;
    struct {
      aml_object_t *target; // buffer
      uint32_t bit_off, bit_len;
    } bfield; // CreateXxxField
    aml_node_t *reference;
  };
};

struct aml_node {
  char name[5]; // 4-char ACPI name + NUL
  aml_object_t *value;
  aml_node_t *parent;
  aml_node_t *children;
  aml_node_t *sibling;
};

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
int aml_init(void);            // parsea DSDT + SSDTs, construye namespace
void aml_dump_namespace(void); // debug

// ---------------------------------------------------------------------------
// API de evaluación
// ---------------------------------------------------------------------------

// Evalúa un path (con o sin '\' inicial) y devuelve el objeto.
// Si el nodo es un método, lo ejecuta. El resultado es del intérprete,
// no lo liberes.
aml_object_t *aml_eval(const char *path);

// Igual que aml_eval, pero pasa `nargs` argumentos enteros (Arg0..) al
// metodo (p. ej. \_PTS(5)). Si el nodo no es un metodo devuelve su valor.
aml_object_t *aml_eval_int_args(const char *path, const uint64_t *args,
                                int nargs);
// _DSM (metodo especifico del dispositivo): UUID en orden binario, revision y
// funcion, sin datos (Arg3 es un paquete vacio).
aml_object_t *aml_eval_dsm(const char *path, const uint8_t uuid[16],
                           uint64_t rev, uint64_t func);
// Registra en el log los dispositivos de boton/EC/tapa y los metodos de GPE
// del espacio de nombres (diagnostico del boton de encendido).
void aml_diag_power(void);
// Controlador embebido (PNP0C09): puertos de datos/comandos (de _CRS, o
// 0x62/0x66 si no se pueden leer) y el mapa de consultas _Qxx cuyo cuerpo
// hace Notify(<PNP0C0C>, 0x80), es decir, las que son el boton de encendido.
typedef struct {
  int found;
  char path[96];         // ruta ACPI del dispositivo
  uint16_t data_port, cmd_port;
  int crs_ok;            // puertos leidos de _CRS
  int nq;                // numero de metodos _Qxx
  uint8_t power_q[32];   // bitmap de consultas que notifican al boton
  int power_q_count;
} aml_ec_info_t;
int aml_find_ec(aml_ec_info_t *out);
// Controlador embebido: lectura/escritura de un registro (RD_EC/WR_EC). Las
// transacciones se serializan con un cerrojo que también toma el sondeo del
// botón de encendido. 0 si OK.
int aml_ec_read(uint8_t addr, uint8_t *val);
int aml_ec_write(uint8_t addr, uint8_t val);
void aml_ec_lock(void);
void aml_ec_unlock(void);
// Evaluaciones periódicas (batería): los objetos temporales van a un arena
// que se vacía en aml_scratch_end(). Copiar los resultados antes.
void aml_scratch_begin(void);
void aml_scratch_end(void);
// Batería de control (PNP0C0A): ruta del dispositivo en `path`. 0 si existe.
int aml_find_battery(char *path, size_t cap);

// Salidas de video con brillo (_BCL+_BCM): rutas ACPI, hasta `max`. Devuelve cuantas.
int aml_find_backlight(char (*paths)[96], int max);

// Avisos Notify(objeto, valor) de los metodos que se evaluen. `fn` se llama con
// el interprete en marcha: debe apuntar el aviso y volver, sin evaluar AML.
void aml_set_notify_handler(void (*fn)(const char *path, uint32_t value));

// Primer dispositivo cuyo _HID es `hid` ("TOS6208", como texto o EISA): ruta en
// `path`. 0 si existe.
int aml_find_hid(const char *hid, char *path, size_t cap);

// El `nth` (desde 0) dispositivo con ese _HID, sin mirar _STA. 0 si existe.
int aml_find_hid_nth(const char *hid, int nth, char *path, size_t cap);

// Ruta absoluta de `name` (absoluta, o relativa a `scope` con las reglas de
// ACPI: '^' y busqueda hacia arriba). 0 si existe.
int aml_resolve(const char *scope, const char *name, char *path, size_t cap);

// Propiedad de _DSD (UUID de propiedades de dispositivo) del dispositivo `dev`:
// copia hasta `max` valores en `vals` y devuelve cuantos tiene, o -1 si no
// existe. Las referencias a objetos (reset-gpios...) salen como AML_DSD_REF.
// Con prop NULL dice solo si hay propiedades (1) o no (-1).
#define AML_DSD_REF (~0ull)
int aml_dsd_prop(const char *dev, const char *prop, uint64_t *vals, int max);

// 1 si el firmware declara ese GUID de WMI (16 bytes, orden de _WDG).
int aml_wmi_has_guid(const uint8_t guid[16]);

// 1 si `path` existe y es un metodo.
int aml_method_exists(const char *path);

// Helpers
uint64_t aml_to_integer(aml_object_t *obj);
const char *aml_to_string(aml_object_t *obj);
uint8_t *aml_to_buffer(aml_object_t *obj, uint32_t *out_len);
int aml_package_count(aml_object_t *pkg);

// Conveniencia
int aml_get_integer(const char *path, uint64_t *out);
int aml_get_package(const char *path, aml_object_t ***elems, uint32_t *count);

// Busca el objeto _S5_ (o _S4_, _S3_) y devuelve SLP_TYPa y SLP_TYPb.
// Devuelve 0 si OK, -1 si no se encuentra.
int aml_find_sleep_state(const char *name, uint8_t *slp_typa,
                         uint8_t *slp_typb);

#endif