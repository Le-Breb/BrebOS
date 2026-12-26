extern interrupt_handler

; Exit from a syscall and resume user program
; [esp + 0] = call function ret addr
; [esp + 4] = cpu_state_t*
; [esp + 8] = stack_state_t*
global resume_user_process_asm_
resume_user_process_asm_:
.prepare_jump:
    mov eax, [esp + 08] ; get stack_state ptr

    ;push ss
    mov ebx, [eax + 20]
    push ebx
	;push esp
    mov ebx, [eax + 16]
    push ebx
	;push eflags
	mov ebx, [eax + 12]
	push ebx
    ; push cs
    mov ebx, [eax + 08]
    push ebx
    ; push eip
    mov ebx, [eax + 04]
    push ebx

.restore_regs:
    mov eax, [esp + 24] ; get cpu_state ptr

    mov es, word [eax + 32]
    mov fs, word [eax + 36]
    mov ebx, [eax + 04]
    mov ecx, [eax + 08]
    mov edx, [eax + 12]
    mov esi, [eax + 16]
    mov edi, [eax + 20]
    mov ebp, [eax + 24]
    mov ds, word [eax + 28]     ; DS last: the loads above go through it
    mov eax, [ss:eax + 00]

.jump:
	iret

; Exit from an interrupt and resume a syscall handler
; [esp + 0] = call function ret addr
; [esp + 4] = cpu_state_t*
; [esp + 8] = stack_state_t*
global resume_syscall_handler_asm_
resume_syscall_handler_asm_:
    mov eax, [esp + 08] ; get stack_state ptr
    mov ecx, [esp + 04] ; get cpu_state ptr

.set_new_stack:
    mov esp, [eax + 16]

.prepare_jump:
	;push eflags
	mov ebx, [eax + 12]
	push ebx
    ; push cs
    mov ebx, [eax + 08]
    push ebx
    ; push eip
    mov ebx, [eax + 04]
    push ebx

.restore_regs:
    mov es, word [ecx + 32]
    mov fs, word [ecx + 36]
    mov eax, [ecx + 00]
    mov ebx, [ecx + 04]
    mov edx, [ecx + 12]
    mov esi, [ecx + 16]
    mov edi, [ecx + 20]
    mov ebp, [ecx + 24]
    mov ds, word [ecx + 28]     ; DS last: the loads above go through it
    mov ecx, [ss:ecx + 08]

.jump:
    iret

global disable_interrupts_asm_
disable_interrupts_asm_:
    cli
    ret

global enable_interrupts_asm_
enable_interrupts_asm_:
    sti
    ret

; load_idt - Loads the interrupt descriptor table (IDT).
; stack: [esp + 4] the address of the first entry in the IDT
;        [esp    ] the return address
global load_idt_asm_
load_idt_asm_:
    mov     eax, [esp+4]    ; load the address of the IDT into register eax
    lidt    [eax]           ; load the IDT
    ret                     ; return to the calling function

%macro save_regs 0
    push    ebp
    push    edi
    push    esi
    push    edx
    push    ecx
    push    ebx
    push    eax
%endmacro

%macro restore_regs 0
    pop     eax
    pop     ebx
    pop     ecx
    pop     edx
    pop     esi
    pop     edi
    pop     ebp
%endmacro

common_interrupt_handler:               ; the common parts of the generic interrupt handler
    ; save the registers (segments end up after ebp in cpu_state_t)
    push    fs
    push    es
    push    ds
    save_regs

    ; Interrupt gates don't clear DF, and code compiled for the kernel expects it cleared (rep movs/stos)
    cld

    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax

    ; push kesp, i.e. ESP value before the interrupt was fired. Useful when CPU doesn't push ESP (nor SS) because the
    ; interrupt did not involve a privilege level change
    mov eax, esp
    add eax, 60
    push eax

    ; call the C function
    call    interrupt_handler

    ; pop kesp
    add esp, 4

    ; restore the registers
    restore_regs
    pop     ds
    pop     es
    pop     fs

    ; restore the esp
    add     esp, 8

    ; return to the code that got interrupted
    iret

; One stub per vector. The CPU pushes an error code itself for some exceptions; push 0 for the others
%assign i 0
%rep 256
interrupt_handler_%[i]_asm_:
%if !(i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30)
    push    dword 0
%endif
    push    dword i                     ; push the interrupt number
    jmp     common_interrupt_handler    ; jump to the common handler
%assign i i+1
%endrep

; Address of each stub, indexed by vector
section .rodata
global interrupt_handlers_asm_
interrupt_handlers_asm_:
%assign i 0
%rep 256
    dd      interrupt_handler_%[i]_asm_
%assign i i+1
%endrep
section .text
