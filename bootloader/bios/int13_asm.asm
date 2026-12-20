; bootloader/bios/int13_asm.asm
BITS 32

section .text
global rm_int13_read
global rm_int13_write

extern gdt_desc   ; GDT definida en stage2.asm

; Las variables que toca el codigo de modo real viven en memoria baja fija:
; con DS=0 solo se alcanzan direcciones < 64 KiB y stage2 puede crecer mas.
saved_esp    equ 0x0560
drive_byte   equ 0x0564
status_byte  equ 0x0565
rm_si_val    equ 0x0566
rm_idt_desc  equ 0x0568      ; 6 bytes
dap          equ 0x0570      ; 16 bytes
dap_count    equ dap + 2
dap_offset   equ dap + 4
dap_segment  equ dap + 6
dap_lba      equ dap + 8
ah_byte      equ 0x0530      ; 0x42 lectura / 0x43 escritura
ic_regs      equ 0x0540      ; eax ebx ecx edx esi edi flags (7 dwords)

rm_int13_write:
    mov byte [ah_byte], 0x43
    jmp rm_int13_common
rm_int13_read:
    mov byte [ah_byte], 0x42
rm_int13_common:
    push ebp
    mov  ebp, esp
    push ebx
    push esi
    push edi
    pushfd
    cli

    mov [saved_esp], esp
    mov word  [rm_idt_desc], 0x03FF
    mov dword [rm_idt_desc + 2], 0

    ; Preparar DAP (Disk Address Packet) en memoria segura
    ; [ebp + 8]  = drive (uint8_t)
    ; [ebp + 12] = lba (uint32_t)
    ; [ebp + 16] = count (uint16_t)
    ; [ebp + 20] = buf (void *, dirección física < 1MB)
    mov eax, [ebp + 20]      ; buf
    mov edx, eax
    and eax, 0x0F
    mov [dap_offset], ax     ; offset = buf & 0x0F
    shr edx, 4
    mov [dap_segment], dx    ; segment = (buf >> 4) & 0xFFFF

    mov ax, [ebp + 16]       ; count
    mov [dap_count], ax

    mov eax, [ebp + 12]      ; lba
    mov dword [dap_lba], eax
    mov dword [dap_lba + 4], 0

    mov byte [dap], 0x10
    mov byte [dap + 1], 0

    mov al, [ebp + 8]
    mov [drive_byte], al

    ; 1. Transición PM32 -> PM16
    ; Salto FAR al selector de código de 16 bits (0x08 en stage2 GDT)
    jmp 0x08:pm16_entry

BITS 16
pm16_entry:
    ; 2. Cargar selectores de datos de 16 bits (0x30 en stage2 GDT, límite 64KB)
    mov ax, 0x30
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00

    ; 3. Desactivar Modo Protegido (CR0.PE = 0)
    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax

    ; 4. Salto FAR a Modo Real puro (16 bits)
    jmp 0x0000:rm_entry

rm_entry:
    ; 5. Inicializar segmentos reales a base 0
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00

    ; 6. Restaurar IDT de Modo Real (base 0, límite 0x3FF)
    lidt [rm_idt_desc]

    ; 7. Ejecutar lectura INT 13h extensión (AH=0x42)
    sti
    mov ah, [ah_byte]
    xor al, al
    mov dl, [drive_byte]
    mov si, dap
    int 0x13
    cli

    ; 8. Verificar éxito via Carry Flag (CF)
    jc .fail
    mov byte [status_byte], 0
    jmp .done

.fail:
    mov al, ah
    test al, al
    jnz .save_err
    mov al, 1
.save_err:
    mov [status_byte], al

.done:
    ; 9. Recargar GDT original de stage2
    lgdt [gdt_desc]

    ; 10. Reactivar Modo Protegido (CR0.PE = 1)
    mov eax, cr0
    or  eax, 1
    mov cr0, eax

    ; 11. Salto FAR a selector 16-bit de PM (0x08)
    jmp 0x08:pm16_ret

pm16_ret:
    ; 12. Cargar segmentos de datos 32-bit (0x18)
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; 13. Salto FAR a selector 32-bit de PM (0x10)
    jmp dword 0x10:pm32_ret

BITS 32
pm32_ret:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    mov esp, [saved_esp]

    popfd
    pop edi
    pop esi
    pop ebx
    pop ebp

    movzx eax, byte [status_byte]
    test eax, eax
    jz .ok
    mov eax, -1
    ret
.ok:
    xor eax, eax
    ret




; ---------------------------------------------------------------------------
; uint32_t rm_intcall(uint32_t vec, uint32_t *regs)
;   Ejecuta INT vec en modo real con eax,ebx,ecx,edx,esi,edi de regs[0..5];
;   al volver deja los mismos registros y los flags en regs[6]. regs < 1 MiB.
; ---------------------------------------------------------------------------
BITS 32
global rm_intcall
rm_intcall:
    push ebp
    mov  ebp, esp
    push ebx
    push esi
    push edi
    pushfd
    cli
    mov [saved_esp], esp
    mov word  [rm_idt_desc], 0x03FF
    mov dword [rm_idt_desc + 2], 0
    mov eax, [ebp + 8]
    mov [ic_int + 1], al
    mov esi, [ebp + 12]
    mov edi, ic_regs
    mov ecx, 7
    cld
    rep movsd
    jmp 0x08:ic_pm16

BITS 16
ic_pm16:
    mov ax, 0x30
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00
    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax
    jmp 0x0000:ic_rm

ic_rm:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00
    lidt [rm_idt_desc]
    mov eax, [ic_regs + 0]
    mov ebx, [ic_regs + 4]
    mov ecx, [ic_regs + 8]
    mov edx, [ic_regs + 12]
    mov esi, [ic_regs + 16]
    mov edi, [ic_regs + 20]
    sti
ic_int:
    int 0x00
    cli
    mov [ic_regs + 0], eax
    mov [ic_regs + 4], ebx
    mov [ic_regs + 8], ecx
    mov [ic_regs + 12], edx
    mov [ic_regs + 16], esi
    mov [ic_regs + 20], edi
    pushfd
    pop eax
    mov [ic_regs + 24], eax
    xor ax, ax
    mov ds, ax
    lgdt [gdt_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp 0x08:ic_pm16_ret

ic_pm16_ret:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    jmp dword 0x10:ic_pm32_ret

BITS 32
ic_pm32_ret:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, [saved_esp]
    lea ebp, [esp + 16]
    mov esi, ic_regs
    mov edi, [ebp + 12]
    mov ecx, 7
    cld
    rep movsd
    popfd
    pop edi
    pop esi
    pop ebx
    pop ebp
    xor eax, eax
    ret

; ---------------------------------------------------------------------------
; void rm_chain(uint32_t drive, uint32_t si)
;   Vuelve a modo real en modo texto 80x25 y salta a 0000:7C00 (sector ya
;   cargado alli) con DL = unidad y SI = si (entrada de particion para los
;   sectores de arranque de particion). No vuelve.
; ---------------------------------------------------------------------------
global rm_chain
rm_chain:
    push ebp
    mov  ebp, esp
    cli
    mov eax, [ebp + 8]
    mov [drive_byte], al
    mov eax, [ebp + 12]
    mov [rm_si_val], ax
    mov word  [rm_idt_desc], 0x03FF
    mov dword [rm_idt_desc + 2], 0
    jmp 0x08:ch_pm16

BITS 16
ch_pm16:
    mov ax, 0x30
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00
    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax
    jmp 0x0000:ch_rm

ch_rm:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0x7C00
    lidt [rm_idt_desc]
    mov ax, 0x0003
    int 0x10
    mov dl, [drive_byte]
    mov si, [rm_si_val]
    xor ax, ax
    xor bx, bx
    xor cx, cx
    sti
    jmp 0x0000:0x7C00

BITS 32
section .note.GNU-stack noalloc noexec nowrite progbits
