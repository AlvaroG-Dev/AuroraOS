; "Otro sistema" de prueba: codigo de MBR que escribe un marcador por COM1 y VGA.
BITS 16
ORG 0x7C00
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al
    mov dx, 0x3F8
    mov al, 1
    out dx, al
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 3
    out dx, al
    mov si, msg
.l: lodsb
    test al, al
    jz .done
    mov dx, 0x3FD
.w: in al, dx
    test al, 0x20
    jz .w
    mov dx, 0x3F8
    mov al, [si-1]
    out dx, al
    jmp .l
.done:
    cli
    hlt
    jmp .done
msg: db 13, 10, "GRUB-FAKE: OTRO-SISTEMA-ARRANCADO dl=ok", 13, 10, 0
times 446-($-$$) db 0
