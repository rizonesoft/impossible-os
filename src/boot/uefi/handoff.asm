; ============================================================================
; handoff.asm -- the loader's last instructions before the kernel
;
; A position-independent blob that bootx64.c copies into a page it allocated
; below 4 GiB, then calls. Everything it touches after loading CR3 (itself,
; its argument block, the kernel boot stack, the HHDM probe frame and the
; kernel entry) lies below 4 GiB, which the loader's page tables identity-map.
; The loader image may not: firmware can load it above 4 GiB, so no loader
; instruction may run after the switch.
;
; In:  RDI = argument block (struct bl_handoff_args in bootx64.c), inside the
;            same low page. Never returns.
; Steps: CLI (the firmware IDT may be unmapped once CR3 changes), move to the
; kernel boot stack, load CR3, check that the direct map aliases the probe
; frame, report on the UART, call the kernel entry with RDI = magic and
; RSI = boot_info.
; ============================================================================

BITS 64

%define A_ENTRY  0
%define A_BINFO  8
%define A_STACK  16
%define A_CR3    24
%define A_PROBE  32
%define A_HHDM   40
%define A_PORT   48
%define A_STALL  50     ; byte 2 of the serial word: BOOT_HANDOFF_PORT_STALLED
%define A_KSTACK 56     ; the stack top through the direct map

%define PROBE_A  0x48484D4450524F42
%define MAGIC    0x55454649
%define TX_SPINS 100000
%define CR4_PGE  (1 << 7)

section .rodata

global bl_handoff_tramp_start:data hidden
global bl_handoff_tramp_end:data hidden

align 16
bl_handoff_tramp_start:
    cli
    mov     r15, rdi
    mov     rsp, [r15 + A_STACK]
    xor     ebp, ebp
    ; Clear CR4.PGE first: a CR3 load leaves global translations cached, so a
    ; firmware global mapping (an NX one over the kernel entry, say) could
    ; outlive the switch. Clearing PGE drops every TLB entry, global ones too
    ; (Intel SDM Vol. 3A 4.10.4.1); the kernel sets its own CR4 later.
    lea     rsi, [rel msg_cr3]      ; POST16_BL_HANDOFF_CR3: about to switch
    call    tramp_puts
    mov     rax, cr4
    and     rax, ~CR4_PGE
    mov     cr4, rax
    mov     rax, [r15 + A_CR3]
    mov     cr3, rax
    lea     rsi, [rel msg_cr3_ok]   ; POST16_BL_HANDOFF_CR3_OK: running on it
    call    tramp_puts

    mov     r8, [r15 + A_PROBE]
    test    r8, r8
    jz      .enter
    mov     r9, [r15 + A_HHDM]
    add     r9, r8
    mov     rax, PROBE_A
    mov     [r8], rax
    cmp     [r9], rax
    jne     .fail
    not     rax
    mov     [r8], rax
    cmp     [r9], rax
    jne     .fail
    lea     rsi, [rel msg_ok]
    call    tramp_puts

.enter:
    lea     rsi, [rel msg_enter]
    call    tramp_puts
    mov     rax, [r15 + A_ENTRY]
    mov     rsi, [r15 + A_BINFO]
    mov     edi, MAGIC
    mov     rsp, [r15 + A_KSTACK]   ; the top through the direct map: 16-byte
    xor     ebp, ebp                ; aligned, so the callee starts at
    call    rax                     ; RSP % 16 == 8 (SysV), linked high
.hang:
    cli
    hlt
    jmp     .hang

.fail:
    lea     rsi, [rel msg_fail]
    call    tramp_puts
    jmp     .hang

; RSI = NUL-terminated string; the port is at [r15 + A_PORT] (0 = none).
; Each byte waits a bounded time for the transmitter; the first exhausted
; budget clears the port, so no byte is written to a full transmitter and no
; later byte waits again. When the loader's last wait expired (A_STALL) the
; first byte gets one look, as serial_early_putchar gives a stalled UART, and
; a byte that goes out restores whole budgets.
tramp_puts:
    movzx   r10d, word [r15 + A_PORT]
    test    r10d, r10d
    jz      .done
.next:
    movzx   ecx, byte [rsi]
    test    ecx, ecx
    jz      .done
    lea     edx, [r10d + 5]
    mov     r11d, TX_SPINS
    cmp     byte [r15 + A_STALL], 0
    je      .wait
    mov     r11d, 1                 ; stalled at handoff: one look
.wait:
    in      al, dx
    test    al, 0x20
    jnz     .send
    dec     r11d
    jnz     .wait
    mov     word [r15 + A_PORT], 0  ; the UART stopped draining: stay silent
    jmp     .done                   ; from here on, as the loader does
.send:
    mov     byte [r15 + A_STALL], 0 ; it drained: whole budgets again
    mov     edx, r10d
    mov     eax, ecx
    out     dx, al
    inc     rsi
    jmp     .next
.done:
    ret

msg_ok:   db "[BOOT] HHDM: direct map verified (identity == alias)", 13, 10, 0
msg_fail: db "[FAIL] HHDM: identity vs direct-map readback mismatch -- halting", 13, 10, 0
msg_cr3:    db "[BOOT] POST 0xB068", 10, 0  ; POST16_BL_HANDOFF_CR3: loading the kernel's CR3
msg_cr3_ok: db "[BOOT] POST 0xB069", 10, 0  ; POST16_BL_HANDOFF_CR3_OK: the trampoline runs on it
msg_enter: db "[BOOT] POST 0xB067", 10, 0   ; POST16_BL_KIMAGE_ENTER: entering the high kernel

align 8
bl_handoff_tramp_end:
