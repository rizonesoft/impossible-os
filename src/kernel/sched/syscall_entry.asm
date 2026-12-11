; ============================================================================
; syscall_entry.asm -- SYSCALL/SYSRET fast path entry point
;
; On SYSCALL, CPU does:
;   RCX = user RIP, R11 = user RFLAGS
;   CS/SS loaded from MSR_IA32_STAR
;   RFLAGS &= ~FMASK (IF cleared)
;   RIP = LSTAR (this function)
;
; Windows x64 syscall ABI:
;   RAX = service number
;   R10 = arg1 (ntdll: mov r10, rcx before SYSCALL)
;   RDX = arg2, R8 = arg3, R9 = arg4
;
; On SYSRET:
;   RIP = RCX, RFLAGS = (R11 & 0x3C7FD7) | 2
;   CS = STAR[63:48]+16, SS = STAR[63:48]+8
; ============================================================================

section .text
bits 64

; Per-CPU struct offsets (must match struct per_cpu_data in smp.h exactly)
%define PCPU_SYSCALL_RSP0      24       ; gs:24 = kernel stack top
%define PCPU_USER_RSP_SCRATCH  32       ; gs:32 = scratch for user RSP

global syscall_entry
extern syscall_dispatch_fast
extern syscall_bad_return_rip
extern transition_ring_record; fast-path transition ring hook
extern g_transition_ring_active ; transition-ring runtime gate byte (default off)
extern g_mds_verw_active     ; MDS VERW gate byte (TODO-10 S19)
extern g_mds_verw_sel        ; VERW 16-bit selector operand

syscall_entry:
    ; ---- Entry: ring 3 -> ring 0 ----
    ; IF is clear (FMASK). No interrupts until we sti.
    ; GS = user TEB; KERNEL_GS_BASE = per-CPU data.
    swapgs                              ; GS = per-CPU; KERNEL_GS = TEB

    ; Save user RSP to per-CPU scratch area
    mov [gs:PCPU_USER_RSP_SCRATCH], rsp

    ; Load kernel RSP from per-CPU (set by context switch, 16-byte aligned)
    mov rsp, [gs:PCPU_SYSCALL_RSP0]

    ; Build 16-byte-aligned stack frame (11 pushes + 8-byte pad = 96 bytes):
    ; Preserves both SysV and Win64 nonvolatile registers (rbp, rbx, rdi, rsi,
    ; r12-r15) so Win64 native stubs never lose RDI/RSI across SYSCALL/SYSRET.
    ;   [rsp+0x58] user RSP
    ;   [rsp+0x50] rcx (user RIP)
    ;   [rsp+0x48] r11 (user RFLAGS)
    ;   [rsp+0x40] rbp
    ;   [rsp+0x38] rbx
    ;   [rsp+0x30] rdi (Win64 nonvolatile)
    ;   [rsp+0x28] rsi (Win64 nonvolatile)
    ;   [rsp+0x20] r12
    ;   [rsp+0x18] r13
    ;   [rsp+0x10] r14
    ;   [rsp+0x08] r15
    ;   [rsp+0x00] alignment pad (keeps rsp % 16 == 0 before every C call)
    push qword [gs:PCPU_USER_RSP_SCRATCH]
    push rcx                            ; user RIP (CPU saved)
    push r11                            ; user RFLAGS (CPU saved)
    push rbp
    push rbx
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 8

    ; SysV C ABI requires DF=0 on entry. FMASK (SYSCALL_FMASK) already clears DF
    ; on the SYSCALL transition; this cld is defense-in-depth so kernel C / string
    ; ops stay forward-direction even if the mask is ever narrowed.
    cld

    ; ---- transition ring: record SYSCALL entry (IF=0, non-preemptible) ----
    ; Runs BEFORE sti so a timer tick cannot preempt mid-fill and mix slots
    ; on the per-CPU ring. Preserves all five live Win64 syscall registers
    ; (rax, r10, rdx, r8, r9). 5 pushes + 8-byte pad = 48 bytes (0x30).
    cmp byte [rel g_transition_ring_active], 0
    jz .trr_skip_k
    push rax                            ; save service
    push r10                            ; save arg1
    push rdx                            ; save arg2
    push r8                             ; save arg3
    push r9                             ; save arg4
    sub rsp, 8                          ; 16-byte align for call
    xor edi, edi                        ; direction = TRANSITION_DIR_TO_KERNEL (0)
    mov rsi, [rsp+0x80]                 ; user RIP ([base+0x50] + 0x30)
    mov rdx, [rsp+0x88]                 ; user RSP ([base+0x58] + 0x30)
    call transition_ring_record
    add rsp, 8
    pop r9                              ; restore arg4
    pop r8                              ; restore arg3
    pop rdx                             ; restore arg2
    pop r10                             ; restore arg1
    pop rax                             ; restore service
.trr_skip_k:

    ; Safe to enable interrupts now (on kernel stack with saved state)
    sti

    ; Call C dispatcher (rsp % 16 == 0)
    ; syscall_dispatch_fast(number, a1, a2, a3, a4, user_rsp)
    ; SysV x86-64: rdi, rsi, rdx, rcx, r8, r9
    mov rdi, rax                        ; service number
    mov rsi, r10                        ; arg1 (R10 = original RCX from ntdll)
    ; rdx = arg2 (already in place)
    mov rcx, r8                         ; arg3
    mov r8, r9                          ; arg4
    mov r9, [rsp+0x58]                  ; user RSP: arguments five on lie above it

    call syscall_dispatch_fast

    ; RAX = NTSTATUS return value

    ; ---- Exit: ring 0 -> ring 3 ----
    cli                                 ; disable interrupts for sysret

    ; Validate saved user RIP is a canonical lower-half (user) address while
    ; BOTH kernel RSP and kernel GS are still active, and BEFORE recording
    ; TRANSITION_DIR_TO_USER so a rejected return never emits a bogus TO_USER
    ; trace event. A non-canonical RIP (e.g. SYSCALL placed at
    ; 0x00007FFFFFFFFFFE) would fault #GP on SYSRET at CPL 0 with user RSP
    ; and user GS. Runs BEFORE restoring rdi/rsi so scratch use of rdi/rsi
    ; here does not clobber Win64 nonvolatile values.
    mov rdi, [rsp+0x50]
    mov rsi, rdi
    shr rsi, 47
    test rsi, rsi
    jnz .bad_return_rip

    ; ---- transition ring: record SYSCALL exit (IF=0, non-preemptible) ----
    ; Base frame has user RIP at [rsp+0x50], user RSP at [rsp+0x58].
    ; push rax + sub rsp, 8 = 16 bytes (0x10), keeping rsp % 16 == 0.
    cmp byte [rel g_transition_ring_active], 0
    jz .trr_skip_u
    push rax                            ; save NTSTATUS for sysret caller
    sub rsp, 8                          ; 16-byte align for call
    mov edi, 1                          ; direction = TRANSITION_DIR_TO_USER (1)
    mov rsi, [rsp+0x60]                 ; user RIP ([base+0x50] + 0x10)
    mov rdx, [rsp+0x68]                 ; user RSP ([base+0x58] + 0x10)
    call transition_ring_record
    add rsp, 8
    pop rax                             ; restore NTSTATUS
.trr_skip_u:

    ; Drop alignment pad and restore callee-save registers (reverse push order)
    add rsp, 8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbx
    pop rbp
    pop r11                             ; user RFLAGS -> R11 for SYSRET
    and r11, ~0x27000                   ; clear VM/NT/IOPL before SYSRET
    or  r11, 0x202                      ; ensure IF=1 and reserved bit 1
    pop rcx                             ; user RIP -> RCX for SYSRET
    pop rsp                             ; user RSP restored directly

    ; MDS (TODO-10 S19): clear CPU fill/store/load buffers before returning to
    ; ring 3 when the once-per-boot decision latched the gate on. Placed BEFORE
    ; swapgs so the post-swapgs user-GS CPL0 window (before sysret) stays minimal
    ; -- an NMI/MCE in that window runs with user GS. The last kernel-secret
    ; access precedes this; swapgs + sysret load no secret. Operand is RIP-relative
    ; RO data (not GS-relative). ZF clobber harmless -- sysret reloads RFLAGS from R11.
    cmp byte [rel g_mds_verw_active], 0
    jz .no_mds_verw
    verw word [rel g_mds_verw_sel]
.no_mds_verw:

    swapgs                              ; GS = user TEB; KERNEL_GS = per-CPU
    o64 sysret                          ; RIP=RCX, RFLAGS=R11|2, ring 3

.bad_return_rip:
    ; Still on 16-byte-aligned kernel RSP with kernel GS and IF=0 (non-preemptible);
    ; rdi = bad user RIP.
    call syscall_bad_return_rip
.bad_rip_halt:
    cli
    hlt
    jmp .bad_rip_halt
