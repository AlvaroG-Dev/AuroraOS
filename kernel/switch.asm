; kernel/switch.asm
; Context switch + trampoline para Aurora OS SMP

%define TASK_OFF_RSP        0x00
%define TASK_OFF_FPU_STATE  0x18
%define TASK_OFF_CR3        0x20
%define TASK_OFF_ON_CPU     0x274
%define TASK_OFF_FS_BASE    0x2A0
%define TASK_OFF_GS_BASE    0x2A8
%define TASK_OFF_FS_SEL     0x2B0
%define USER_DS_RING3       0x2B

%define MSR_FS_BASE 0xC0000100
%define MSR_KERNEL_GS_BASE 0xC0000102

section .text
bits 64

global task_switch

; task_switch(task_t *old_task [rdi], task_t *new_task [rsi], spinlock_t *lock [rdx])
task_switch:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15

    mov [rdi + TASK_OFF_RSP], rsp

    ; [gs_base] La base de %gs de userland de old_task está en
    ; MSR_KERNEL_GS_BASE mientras estamos en el kernel (swapgs): guardarla.
    push rdx
    mov ecx, MSR_KERNEL_GS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rdi + TASK_OFF_GS_BASE], rax
    ; [fs_sel] Selector de %fs de userland (WoW64 carga el TLS de 32 bits con
    ; set_thread_area + mov %fs). Si no es 0, la base efectiva es la del
    ; descriptor: guardarla de MSR_FS_BASE para restaurarla igual.
    xor eax, eax
    mov ax, fs
    mov [rdi + TASK_OFF_FS_SEL], ax
    test ax, ax
    jz .fs_sel_saved
    mov ecx, MSR_FS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rdi + TASK_OFF_FS_BASE], rax
.fs_sel_saved:
    pop rdx

    mov rax, [rdi + TASK_OFF_FPU_STATE]
    test rax, rax
    jz .skip_fxsave
    fxsave64 [rax]
.skip_fxsave:

    ; Publicar el nuevo propietario de la CPU ANTES de soltar sched_lock.
    ;
    ; La versión anterior liberaba sched_lock mientras new_task seguía
    ; con on_cpu=0 y old_task seguía con on_cpu=1. En SMP otra CPU podía
    ; observar una transición incompleta entre current_task/state/on_cpu.
    ; En particular, new_task ya estaba publicado como TASK_RUNNING en
    ; sched.c, pero todavía no estaba publicado como "en CPU".
    ;
    ; Orden correcto:
    ;   1) new->on_cpu = 1 mientras sched_lock sigue cogido.
    ;   2) liberar sched_lock.
    ;   3) cambiar a la pila de new.
    ;   4) old->on_cpu = 0 ya desde la pila de new.
    ;
    ; Así ninguna CPU puede seleccionar new durante la transición y old
    ; permanece protegido hasta que hemos abandonado su stack.
    mov eax, 1
    xchg eax, [rsi + TASK_OFF_ON_CPU]

    test rdx, rdx
    jz .skip_unlock
    mov dword [rdx], 0
.skip_unlock:

    mov rax, [rsi + TASK_OFF_FPU_STATE]
    test rax, rax
    jz .skip_fxrstor
    fxrstor64 [rax]
.skip_fxrstor:

    mov rsp, [rsi + TASK_OFF_RSP]

    ; Ya estamos ejecutando sobre la pila de new_task. A partir de aquí
    ; old_task ya no está siendo usado por esta CPU y puede publicarse
    ; como libre para que otra CPU lo seleccione.
    xor eax, eax
    xchg eax, [rdi + TASK_OFF_ON_CPU]

    mov rax, [rsi + TASK_OFF_CR3]
    test rax, rax
    jz .skip_cr3
    mov rcx, cr3
    cmp rax, rcx
    je .skip_cr3
    mov cr3, rax
.skip_cr3:

    ; ------------------------------------------------------------------
    ; [fs_base] Escribir SIEMPRE, con validación de canonicidad.
    ;
    ; Si el valor de [rsi + TASK_OFF_FS_BASE] es no canónico (cae en
    ; el hueco 0x00008000_00000000 .. 0xFFFF7FFF_FFFFFFFF),
    ; wrmsr(MSR_FS_BASE) dispara #GP(0) y tumba el kernel. El valor
    ; viene de arch_prctl(ARCH_SET_FS) de userspace: lo saneamos aquí
    ; como red de seguridad.
    ;
    ; Canónico = (bits 63..48 == 0 y bit 47 == 0)
    ;          | (bits 63..48 == 0xFFFF y bit 47 == 1)
    ; ------------------------------------------------------------------
    mov rdx, [rsi + TASK_OFF_FS_BASE]
    mov r8, rdx
    shr r8, 47
    test r8b, 1
    jz .fs_ts_low             ; bit 47 == 0
    ; bit 47 == 1 → exigir bits 63..48 == 0xFFFF
    mov r8, rdx
    shr r8, 48
    cmp r8, 0xFFFF
    je .fs_ts_ok
    jmp .fs_ts_zero
.fs_ts_low:
    mov r8, rdx
    shr r8, 48
    test r8, r8
    jz .fs_ts_ok
.fs_ts_zero:
    ; Valor no canónico: forzar 0 y limpiar el task_t. Log 'F' por COM1.
    push rax
    mov al, 'F'
    mov dx, 0x3F8
    out dx, al
    pop rax
    xor edx, edx
    mov [rsi + TASK_OFF_FS_BASE], rdx
.fs_ts_ok:
    ; Selector de %fs de new_task (gdt_load_tls ya puso sus TLS en la GDT de
    ; esta CPU y lo validó). Antes de escribir la base: cargar el selector
    ; la pisa.
    mov ax, [rsi + TASK_OFF_FS_SEL]
    mov fs, ax
    mov rax, rdx
    shr rdx, 32
    mov ecx, MSR_FS_BASE
    wrmsr

    ; Verificación: leer el MSR de vuelta y comparar.
    push rdx
    mov ecx, MSR_FS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    pop rdx
    cmp rax, [rsi + TASK_OFF_FS_BASE]
    je .fs_ok
    ; mismatch: log por serial
    push rax
    push rdx
    mov al, '!'
    mov dx, 0x3F8
    out dx, al
    pop rdx
    pop rax
.fs_ok:

    ; [gs_base] La de new_task, para cuando vuelva a userland (swapgs).
    ; ARCH_SET_GS solo acepta direcciones de usuario canónicas.
    mov rax, [rsi + TASK_OFF_GS_BASE]
    mov rdx, rax
    shr rdx, 32
    mov ecx, MSR_KERNEL_GS_BASE
    wrmsr

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx

    ret

global task_jump_to
task_jump_to:
    mov rax, [rdi + TASK_OFF_FPU_STATE]
    test rax, rax
    jz .skip_fxrstor_jump
    fxrstor64 [rax]
.skip_fxrstor_jump:

    mov rsp, [rdi + TASK_OFF_RSP]

    mov rax, [rdi + TASK_OFF_CR3]
    test rax, rax
    jz .skip_cr3_jump
    mov rcx, cr3
    cmp rax, rcx
    je .skip_cr3_jump
    mov cr3, rax
.skip_cr3_jump:

    ; ------------------------------------------------------------------
    ; [fs_base] Idem, validación de canonicidad antes de wrmsr.
    ; Registro base aquí es rdi (task_jump_to solo recibe new_task).
    ; ------------------------------------------------------------------
    mov rdx, [rdi + TASK_OFF_FS_BASE]
    mov r8, rdx
    shr r8, 47
    test r8b, 1
    jz .fs_j_low
    mov r8, rdx
    shr r8, 48
    cmp r8, 0xFFFF
    je .fs_j_ok
    jmp .fs_j_zero
.fs_j_low:
    mov r8, rdx
    shr r8, 48
    test r8, r8
    jz .fs_j_ok
.fs_j_zero:
    push rax
    mov al, 'J'
    mov dx, 0x3F8
    out dx, al
    pop rax
    xor edx, edx
    mov [rdi + TASK_OFF_FS_BASE], rdx
.fs_j_ok:
    xor eax, eax
    mov fs, ax
    mov rax, rdx
    shr rdx, 32
    mov ecx, MSR_FS_BASE
    wrmsr

    mov rax, [rdi + TASK_OFF_GS_BASE]
    mov rdx, rax
    shr rdx, 32
    mov ecx, MSR_KERNEL_GS_BASE
    wrmsr

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx

    ret

global task_trampoline
extern task_entry_wrapper

task_trampoline:
    sti
    mov rdi, r12
    call task_entry_wrapper
.hang:
    hlt
    jmp .hang

extern fpu_use_xsave
extern fork_child_start
global user_fork_return

; Continúa la ejecución en userland a partir del frame construido por
; sched_create_forked_user_task().
user_fork_return:
    ; Mitades altas de YMM a cero: no heredar las de otra tarea.
    cmp dword [rel fpu_use_xsave], 0
    je .no_vzu
    vzeroupper
.no_vzu:
    mov ax, USER_DS_RING3
    mov ds, ax
    mov es, ax

    ; Primer paso del hijo, ya en su espacio de memoria (CLONE_CHILD_SETTID).
    ; Puede fallar una pagina y dormir: con IRQ y guardando XMM/MXCSR/x87, que
    ; son los heredados del padre.
    push rbp
    mov rbp, rsp
    sub rsp, 512
    and rsp, -16
    fxsave64 [rsp]
    sti
    call fork_child_start
    cli
    fxrstor64 [rsp]
    mov rsp, rbp
    pop rbp

    pop r11
    pop r10
    pop r9
    pop r8
    pop rax
    pop rcx
    pop rdx
    pop rsi
    pop rdi

    swapgs                    ; %gs de userland (gs_base de la tarea)
    iretq

global user_trampoline

user_trampoline:
    mov ax, USER_DS_RING3
    mov ds, ax
    mov es, ax

    xor rax, rax
    xor rbx, rbx
    xor rcx, rcx
    xor rdx, rdx
    xor rsi, rsi
    xor rdi, rdi
    xor rbp, rbp
    xor r8,  r8
    xor r9,  r9
    xor r10, r10
    xor r11, r11
    xor r12, r12
    xor r13, r13
    xor r14, r14
    xor r15, r15

    swapgs                    ; %gs de userland (gs_base de la tarea)
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits