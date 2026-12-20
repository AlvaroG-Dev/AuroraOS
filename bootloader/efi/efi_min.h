// bootloader/efi_min.h
// Definiciones mínimas de UEFI para el bootloader de Aurora OS.
// Autocontenido: no depende de gnu-efi ni de ninguna librería externa.
// Compatible con clang -target x86_64-pc-windows-msvc (MS ABI nativo).
#ifndef BOOTLOADER_EFI_MIN_H
#define BOOTLOADER_EFI_MIN_H

#include "../include/kernel_boot_info.h"
#include <stddef.h>
#include <stdint.h>

#if __SIZEOF_WCHAR_T__ != 2
#error "Este fichero requiere -fshort-wchar (wchar_t de 16 bits)"
#endif

/* ---- Tipos base ---- */
typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int8_t INT8;
typedef int16_t INT16;
typedef int32_t INT32;
typedef int64_t INT64;
typedef char CHAR8;
typedef uint16_t CHAR16;
typedef uint8_t BOOLEAN;
typedef uint64_t UINTN;
typedef int64_t INTN;
typedef void VOID;

#ifndef TRUE
#define TRUE ((BOOLEAN)1)
#endif
#ifndef FALSE
#define FALSE ((BOOLEAN)0)
#endif

typedef UINT64 EFI_STATUS;
typedef VOID *EFI_HANDLE;
typedef UINT64 EFI_PHYSICAL_ADDRESS;
typedef UINT64 EFI_VIRTUAL_ADDRESS;

/* ---- EFI_STATUS helpers ---- */
#define EFI_SUCCESS 0ULL
#define EFI_LOAD_ERROR 0x8000000000000001ULL
#define EFI_INVALID_PARAMETER 0x8000000000000002ULL
#define EFI_UNSUPPORTED 0x8000000000000003ULL
#define EFI_BAD_BUFFER_SIZE 0x8000000000000004ULL
#define EFI_BUFFER_TOO_SMALL 0x8000000000000005ULL
#define EFI_NOT_READY 0x8000000000000006ULL
#define EFI_DEVICE_ERROR 0x8000000000000007ULL
#define EFI_WRITE_PROTECTED 0x8000000000000008ULL
#define EFI_OUT_OF_RESOURCES 0x8000000000000009ULL
#define EFI_NO_MEDIA 0x800000000000000CULL
#define EFI_MEDIA_CHANGED 0x800000000000000DULL
#define EFI_NOT_FOUND 0x800000000000000EULL
#define EFI_ACCESS_DENIED 0x800000000000000FULL
#define EFI_TIMEOUT 0x8000000000000012ULL
#define EFI_ABORTED 0x8000000000000015ULL
#define EFI_VOLUME_CORRUPTED 0x800000000000000AULL

#define EFI_ERROR(status) (((INT64)(status)) < 0)

/* ---- GUID ---- */
typedef struct {
  UINT32 Data1;
  UINT16 Data2;
  UINT16 Data3;
  UINT8 Data4[8];
} EFI_GUID;

typedef struct {
  UINT64 Signature;
  UINT32 Revision;
  UINT32 HeaderSize;
  UINT32 CRC32;
  UINT32 Reserved;
} EFI_TABLE_HEADER;

/* ---- Memoria ---- */
typedef UINT32 EFI_MEMORY_TYPE;
#define EfiReservedMemoryType 0
#define EfiLoaderCode 1
#define EfiLoaderData 2
#define EfiBootServicesCode 3
#define EfiBootServicesData 4
#define EfiRuntimeServicesCode 5
#define EfiRuntimeServicesData 6
#define EfiConventionalMemory 7
#define EfiUnusableMemory 8
#define EfiACPIReclaimMemory 9
#define EfiACPIMemoryNVS 10
#define EfiMemoryMappedIO 11
#define EfiMemoryMappedIOPortSpace 12
#define EfiPalCode 13
#define EfiPersistentMemory 14
#define EfiMaxMemoryType 15

typedef UINT32 EFI_ALLOCATE_TYPE;
#define AllocateAnyPages 0
#define AllocateMaxAddress 1
#define AllocateAddress 2
#define MaxAllocateType 3

typedef struct {
  UINT32 Type;
  UINT32 Pad;
  EFI_PHYSICAL_ADDRESS PhysicalStart;
  EFI_VIRTUAL_ADDRESS VirtualStart;
  UINT64 NumberOfPages;
  UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
  EFI_GUID VendorGuid;
  VOID *VendorTable;
} EFI_CONFIGURATION_TABLE;

/* ---- Simple Text Input Protocol ---- */
typedef struct {
  UINT16 ScanCode;
  CHAR16 UnicodeChar;
} EFI_INPUT_KEY;
typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
  EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This,
                      BOOLEAN ExtendedVerification);
  EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This,
                              EFI_INPUT_KEY *Key);
  VOID *WaitForKey;
};

/* ---- Simple Text Output Protocol ---- */
typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

typedef EFI_STATUS (*EFI_TEXT_RESET_FN)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This,
                                        BOOLEAN ExtendedVerification);
typedef EFI_STATUS (*EFI_TEXT_STRING_FN)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This,
                                         CHAR16 *String);

struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
  EFI_TEXT_RESET_FN Reset;
  EFI_TEXT_STRING_FN OutputString;
  VOID *TestString;
  VOID *QueryMode;
  VOID *SetMode;
  EFI_STATUS (*SetAttribute)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This,
                             UINTN Attribute);
  EFI_STATUS (*ClearScreen)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This);
  EFI_STATUS (*SetCursorPosition)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This,
                                  UINTN Column, UINTN Row);
  EFI_STATUS (*EnableCursor)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This,
                             BOOLEAN Visible);
  VOID *Mode;
};

/* ---- Loaded Image Protocol ---- */
typedef struct {
  UINT32 Revision;
  EFI_HANDLE ParentHandle;
  VOID *SystemTable;
  EFI_HANDLE DeviceHandle;
  VOID *FilePath;
  VOID *Reserved;
  UINT32 LoadOptionsSize;
  VOID *LoadOptions;
  VOID *ImageBase;
  UINT64 ImageSize;
  UINT32 ImageCodeType;
  UINT32 ImageDataType;
  VOID *Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

/* ---- EFI_TIME / EFI_FILE_INFO (para GetInfo) ---- */
typedef struct {
  UINT16 Year;
  UINT8 Month;
  UINT8 Day;
  UINT8 Hour;
  UINT8 Minute;
  UINT8 Second;
  UINT8 Pad1;
  UINT32 Nanosecond;
  INT16 TimeZone;
  UINT8 Daylight;
  UINT8 Pad2;
} EFI_TIME;

typedef struct {
  UINT64 Size;
  UINT64 FileSize;
  UINT64 PhysicalSize;
  EFI_TIME CreateTime;
  EFI_TIME LastAccessTime;
  EFI_TIME ModificationTime;
  UINT64 Attribute;
  CHAR16 FileName[]; /* variable-length */
} EFI_FILE_INFO;

/* ---- File Protocol ---- */
typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
typedef EFI_FILE_PROTOCOL EFI_FILE;

typedef EFI_STATUS (*EFI_FILE_OPEN_FN)(EFI_FILE_PROTOCOL *This,
                                       EFI_FILE_PROTOCOL **NewHandle,
                                       CHAR16 *FileName, UINT64 OpenMode,
                                       UINT64 Attributes);
typedef EFI_STATUS (*EFI_FILE_CLOSE_FN)(EFI_FILE_PROTOCOL *This);
typedef EFI_STATUS (*EFI_FILE_READ_FN)(EFI_FILE_PROTOCOL *This,
                                       UINTN *BufferSize, VOID *Buffer);
typedef EFI_STATUS (*EFI_FILE_SET_POSITION_FN)(EFI_FILE_PROTOCOL *This,
                                               UINT64 Position);
typedef EFI_STATUS (*EFI_FILE_GET_INFO_FN)(EFI_FILE_PROTOCOL *This,
                                           EFI_GUID *InformationType,
                                           UINTN *BufferSize, VOID *Buffer);

struct _EFI_FILE_PROTOCOL {
  UINT64 Revision;
  EFI_FILE_OPEN_FN Open;
  EFI_FILE_CLOSE_FN Close;
  VOID *Delete;
  EFI_FILE_READ_FN Read;
  VOID *Write;
  VOID *GetPosition;
  EFI_FILE_SET_POSITION_FN SetPosition;
  EFI_FILE_GET_INFO_FN GetInfo; /* antes VOID* */
  VOID *SetInfo;
  VOID *Flush;
  VOID *OpenEx;
  VOID *ReadEx;
  VOID *WriteEx;
  VOID *FlushEx;
};

#define EFI_FILE_MODE_READ 0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE 0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE 0x8000000000000000ULL

/* ---- Simple File System Protocol ---- */
typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
typedef EFI_STATUS (*EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_OPEN_VOLUME)(
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_PROTOCOL **Root);

struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
  UINT64 Revision;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_OPEN_VOLUME OpenVolume;
};

/* ---- Graphics Output Protocol ---- */
typedef struct {
  UINT32 Version;
  UINT32 HorizontalResolution;
  UINT32 VerticalResolution;
  UINT32 PixelFormat;
  struct {
    UINT32 RedMask, GreenMask, BlueMask, ReservedMask;
  } PixelInformation;
  UINT32 PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
  UINT32 MaxMode;
  UINT32 Mode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
  UINTN SizeOfInfo;
  EFI_PHYSICAL_ADDRESS FrameBufferBase;
  UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
  VOID *QueryMode;
  VOID *SetMode;
  VOID *Blt;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

/* ---- Boot Services typedefs ---- */
typedef EFI_STATUS (*EFI_ALLOCATE_PAGES_FN)(EFI_ALLOCATE_TYPE Type,
                                            EFI_MEMORY_TYPE MemoryType,
                                            UINTN Pages,
                                            EFI_PHYSICAL_ADDRESS *Memory);
typedef EFI_STATUS (*EFI_GET_MEMORY_MAP_FN)(UINTN *MemoryMapSize,
                                            EFI_MEMORY_DESCRIPTOR *MemoryMap,
                                            UINTN *MapKey,
                                            UINTN *DescriptorSize,
                                            UINT32 *DescriptorVersion);
typedef EFI_STATUS (*EFI_ALLOCATE_POOL_FN)(EFI_MEMORY_TYPE PoolType, UINTN Size,
                                           VOID **Buffer);
typedef EFI_STATUS (*EFI_FREE_POOL_FN)(VOID *Buffer);
typedef EFI_STATUS (*EFI_STALL_FN)(UINTN Microseconds);
typedef EFI_STATUS (*EFI_EXIT_BOOT_SERVICES_FN)(EFI_HANDLE ImageHandle,
                                                UINTN MapKey);
typedef EFI_STATUS (*EFI_LOCATE_PROTOCOL_FN)(EFI_GUID *Protocol,
                                             VOID *Registration,
                                             VOID **Interface);
typedef EFI_STATUS (*EFI_OPEN_PROTOCOL_FN)(EFI_HANDLE Handle,
                                           EFI_GUID *Protocol, VOID **Interface,
                                           EFI_HANDLE AgentHandle,
                                           EFI_HANDLE ControllerHandle,
                                           UINT32 Attributes);
typedef EFI_STATUS (*EFI_HANDLE_PROTOCOL_FN)(EFI_HANDLE Handle,
                                             EFI_GUID *Protocol,
                                             VOID **Interface);
typedef EFI_STATUS (*EFI_LOCATE_HANDLE_BUFFER_FN)(UINT32 SearchType,
                                                  EFI_GUID *Protocol,
                                                  VOID *SearchKey,
                                                  UINTN *NoHandles,
                                                  EFI_HANDLE **Buffer);
typedef EFI_STATUS (*EFI_FREE_PAGES_FN)(EFI_PHYSICAL_ADDRESS Memory,
                                        UINTN Pages);

#define ByProtocol 2

/* ---- Boot Services ---- */
typedef struct {
  EFI_TABLE_HEADER Hdr;
  VOID *RaiseTPL;
  VOID *RestoreTPL;
  EFI_ALLOCATE_PAGES_FN AllocatePages;
  EFI_FREE_PAGES_FN FreePages;
  EFI_GET_MEMORY_MAP_FN GetMemoryMap;
  EFI_ALLOCATE_POOL_FN AllocatePool;
  EFI_FREE_POOL_FN FreePool;
  VOID *CreateEvent;
  VOID *SetTimer;
  VOID *WaitForEvent;
  VOID *SignalEvent;
  VOID *CloseEvent;
  VOID *CheckEvent;
  VOID *InstallProtocolInterface;
  VOID *ReinstallProtocolInterface;
  VOID *UninstallProtocolInterface;
  EFI_HANDLE_PROTOCOL_FN HandleProtocol;
  VOID *Reserved;
  VOID *RegisterProtocolNotify;
  VOID *LocateHandle;
  VOID *LocateDevicePath;
  VOID *InstallConfigurationTable;
  EFI_STATUS (*LoadImage)(BOOLEAN BootPolicy, EFI_HANDLE ParentImageHandle,
                          VOID *DevicePath, VOID *SourceBuffer,
                          UINTN SourceSize, EFI_HANDLE *ImageHandle);
  EFI_STATUS (*StartImage)(EFI_HANDLE ImageHandle, UINTN *ExitDataSize,
                           CHAR16 **ExitData);
  VOID *Exit;
  VOID *UnloadImage;
  EFI_EXIT_BOOT_SERVICES_FN ExitBootServices;
  VOID *GetNextMonotonicCount;
  EFI_STALL_FN Stall;
  VOID *SetWatchdogTimer;
  VOID *ConnectController;
  VOID *DisconnectController;
  EFI_OPEN_PROTOCOL_FN OpenProtocol;
  VOID *CloseProtocol;
  VOID *OpenProtocolInformation;
  VOID *ProtocolsPerHandle;
  EFI_LOCATE_HANDLE_BUFFER_FN LocateHandleBuffer;
  EFI_LOCATE_PROTOCOL_FN LocateProtocol;
  VOID *InstallMultipleProtocolInterfaces;
  VOID *UninstallMultipleProtocolInterfaces;
  VOID *CalculateCrc32;
  VOID *CopyMem;
  VOID *SetMem;
  VOID *CreateEventEx;
} EFI_BOOT_SERVICES;

/* ---- System Table ---- */
typedef struct {
  EFI_TABLE_HEADER Hdr;
  CHAR16 *FirmwareVendor;
  UINT32 FirmwareRevision;
  EFI_HANDLE ConsoleInHandle;
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;
  EFI_HANDLE ConsoleOutHandle;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
  EFI_HANDLE StandardErrorHandle;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
  VOID *RuntimeServices;
  EFI_BOOT_SERVICES *BootServices;
  UINTN NumberOfTableEntries;
  EFI_CONFIGURATION_TABLE *ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* ---- Constantes adicionales ---- */
#define EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL 0x01
#define EFI_OPEN_PROTOCOL_GET_PROTOCOL 0x02

/* ---- Globals ---- */
extern EFI_SYSTEM_TABLE *gST;
extern EFI_BOOT_SERVICES *gBS;
extern EFI_HANDLE gImageHandle;

/* ---- GUIDs (definidos en efi_main.c) ---- */
extern const EFI_GUID gEfiLoadedImageProtocolGuid;
extern const EFI_GUID gEfiSimpleFileSystemProtocolGuid;
extern const EFI_GUID gEfiGraphicsOutputProtocolGuid;
extern const EFI_GUID gEfiFileInfoGuid;

/* ---- Helpers (definidos en efi_main.c) ---- */
void zero_mem(VOID *dst, UINTN n);
void copy_mem(VOID *dst, const VOID *src, UINTN n);
int compare_mem(const VOID *a, const VOID *b, UINTN n);
int str_cmp_16(const CHAR16 *a, const CHAR16 *b);
void efi_print(const CHAR16 *fmt, ...);

#endif /* BOOTLOADER_EFI_MIN_H */