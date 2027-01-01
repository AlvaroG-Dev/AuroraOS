; kernel/uaccess_asm.asm
;
; Primitivas de uaccess con soporte de fixup.
;
; Cada símbolo `..._fault` marca la dirección de la instrucción que
; puede fallar. La tabla de fixups (uaccess_faults.asm) asocia cada
; `..._fault` con el `..._fixup` correspondiente.
;
[BITS 64]

section .text

; ---------------------------------------------------------------------------
; long raw_cmpxchg_user_u32(uint32_t *uaddr, uint32_t old, uint32_t new,
;                           uint32_t *cur)
; CAS atomico sobre memoria de usuario (futex PI). *cur = valor que habia.
; 0 = hecho (mirar *cur == old para saber si se cambio), -EFAULT si falla.
; ---------------------------------------------------------------------------
global raw_cmpxchg_user_u32
global raw_cmpxchg_user_u32_fault
global raw_cmpxchg_user_u32_fixup

raw_cmpxchg_user_u32:
    mov eax, esi
    stac
raw_cmpxchg_user_u32_fault:
    lock cmpxchg [rdi], edx
    clac
    mov [rcx], eax
    xor eax, eax
    ret

raw_cmpxchg_user_u32_fixup:
    clac
    mov rax, -14
    ret

; ---------------------------------------------------------------------------
; long raw_copy_{from,to}_user(void *dst, const void *src, size_t n)
; 0 = todo copiado; distinto de 0 = fallo a medias.
;
; Por debajo de 64 bytes (punteros, estructuras: casi todas las llamadas) van
; palabras sueltas, que `rep` tarda decenas de ciclos en arrancar. Por encima,
; `rep movsq`, rapido tambien en las CPU sin ERMS. Cada etiqueta _fN marca un acceso que
; puede fallar y esta en la tabla de uaccess_faults.asm (hasta 16 bytes detras).
; ---------------------------------------------------------------------------
%macro RAW_COPY 1
global %1
global %1_f1
global %1_f2
global %1_f3
global %1_f4
global %1_f5
global %1_f6
global %1_fixup

align 16
%1:
    stac
    cmp rdx, 64
    jae %%grande
    mov ecx, edx
    shr ecx, 3
    jz %%cola
%%palabra:
%1_f1:
    mov rax, [rsi]
    mov [rdi], rax
    add rsi, 8
    add rdi, 8
    dec ecx
    jnz %%palabra
%%cola:
    test dl, 4
    jz %%dos
%1_f2:
    mov eax, [rsi]
    mov [rdi], eax
    add rsi, 4
    add rdi, 4
%%dos:
    test dl, 2
    jz %%uno
%1_f3:
    mov ax, [rsi]
    mov [rdi], ax
    add rsi, 2
    add rdi, 2
%%uno:
    test dl, 1
    jz %%fin
%1_f4:
    mov al, [rsi]
    mov [rdi], al
%%fin:
    clac
    xor eax, eax
    ret
%%grande:
    mov rcx, rdx
    shr rcx, 3
%1_f5:
    rep movsq
    mov ecx, edx
    and ecx, 7
%1_f6:
    rep movsb
    clac
    xor eax, eax
    ret
%1_fixup:
    clac
    mov eax, 1
    ret
%endmacro

RAW_COPY raw_copy_from_user
RAW_COPY raw_copy_to_user

; ---------------------------------------------------------------------------
; long raw_strncpy_from_user(char *dst, const char *src, size_t max)
; ---------------------------------------------------------------------------
global raw_strncpy_from_user
global raw_strncpy_from_user_fault
global raw_strncpy_from_user_fixup
global raw_strncpy_from_user_loop
global raw_strncpy_from_user_done
global raw_strncpy_from_user_empty

raw_strncpy_from_user:
    push rdi
    push rsi
    push rbx
    mov rbx, rdx            ; rbx = max
    test rbx, rbx
    jz raw_strncpy_from_user_empty
    xor rax, rax            ; i = 0
    dec rbx                 ; rbx = max-1
    stac
raw_strncpy_from_user_loop:
raw_strncpy_from_user_fault:
    mov dl, [rsi + rax]
    test dl, dl
    jz raw_strncpy_from_user_done
    mov [rdi + rax], dl
    inc rax
    cmp rax, rbx
    jb raw_strncpy_from_user_loop
raw_strncpy_from_user_done:
    mov byte [rdi + rax], 0
    clac
    pop rbx
    pop rsi
    pop rdi
    ret
raw_strncpy_from_user_empty:
    clac
    mov byte [rdi], 0
    xor rax, rax
    pop rbx
    pop rsi
    pop rdi
    ret

raw_strncpy_from_user_fixup:
    clac
    mov rax, -14            ; -EFAULT
    pop rbx
    pop rsi
    pop rdi
    ret

section .note.GNU-stack noalloc noexec nowrite progbits