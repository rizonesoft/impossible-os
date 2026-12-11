/* ============================================================================
 * nt_token.c -- NT token syscall SSDT handlers
 *
 * Wires 9 NtXxx token operations into the SSDT (0x00B0-0x00B7 + 0x00C3):
 * Token open, query, set, adjust privileges/groups, and LUID allocation.
 *
 * Handlers resolve HANDLE arguments to process/thread/token objects via the
 * OB handle table, then delegate to library functions in token.c and
 * luid.c.  Token creation/derivation and SRM access check live in a later
 * token-lifecycle slot.
 *
 * Scope-gap: thread-level impersonation tokens are not yet implemented
 * (struct thread has no impersonation_token field).  NtOpenThreadToken
 * returns the owning process's primary token as the thread token.  Full
 * impersonation support is tracked on the security-reference-monitor
 * impersonation roadmap (process/thread token assignment).
 * ============================================================================ */

#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/sched/task.h"
#include "kernel/ob/ob.h"
#include "kernel/security/token.h"
#include "kernel/security/luid.h"
#include "kernel/security/privileges.h"  /* SePrivilegeCheckToken, PRIVILEGE_SET */
#include "kernel/nt/zw.h"                 /* ssdt_previous_mode */
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/klog.h"

extern void *memcpy(void *dst, const void *src, size_t n);

/* ACCESS_TOKEN library entry points (defined in token.c) */
extern int32_t NtOpenProcessToken(ACCESS_TOKEN *process_token, HANDLE_TABLE *ht,
                                  uint32_t desired_access, HANDLE *out_handle);
extern int32_t NtOpenThreadToken(ACCESS_TOKEN *impersonation_token,
                                 HANDLE_TABLE *ht, uint32_t desired_access,
                                 HANDLE *out_handle);
/* OB type for tokens (registered during ob_init) */
extern const OBJECT_TYPE *ObpTokenType;

/* task_from_handle is file-static in nt_process.c; duplicate the simple
 * PID-based resolver here.  Canonical process handle encoding matches
 * nt_process.c: CURRENT_PROCESS (-2) or the PID cast from int32_t. */
static struct task *resolve_process_handle(HANDLE h)
{
    uint32_t pid;

    if (h == CURRENT_PROCESS || h == 0)
        return task_current();
    pid = (uint32_t)(uint64_t)(int32_t)h;
    if (pid >= task_count())
        return (struct task *)0;
    return task_get_by_pid(pid);
}

/* Resolve a thread handle.  CURRENT_THREAD returns the current thread;
 * otherwise the handle encodes TID within the current process. */
static struct thread *resolve_thread_handle(HANDLE h, struct task **out_task)
{
    struct task *cur = task_current();
    uint32_t tid;

    if (h == CURRENT_THREAD || h == 0) {
        if (out_task) *out_task = cur;
        return thread_current();
    }
    tid = (uint32_t)(uint64_t)(int32_t)h;
    if (tid >= cur->num_threads)
        return (struct thread *)0;
    if (out_task) *out_task = cur;
    return &cur->threads[tid];
}

/* Resolve a token handle from the current task's handle table.  Verifies
 * the handle is a Token object (via OB type check) and that a ring-3 caller's
 * handle was opened with the `need` rights before returning. The
 * caller drops the reference with ObDereferenceObject(). */
static NTSTATUS resolve_token_handle(HANDLE h, uint32_t need, ACCESS_TOKEN **out)
{
    HANDLE_TABLE_ENTRY *entry;
    OBJECT_HEADER *hdr;
    void *object;

    if (h == INVALID_HANDLE_VALUE || h == 0)
        return STATUS_INVALID_HANDLE;

    entry = ObpLookupHandle(&task_current()->handle_table, h);
    object = entry ? entry->object : (void *)0;
    if (!object)
        return STATUS_INVALID_HANDLE;

    hdr = OB_HEADER_FROM_BODY(object);
    if (hdr->type != ObpTokenType)
        return STATUS_INVALID_HANDLE;
    if (ssdt_previous_mode() == SSDT_USER_MODE && (need & ~entry->granted_access))
        return STATUS_ACCESS_DENIED;
    if (ObReferenceObjectSafe(object) != 0)
        return STATUS_INVALID_HANDLE;

    *out = (ACCESS_TOKEN *)object;
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* NtOpenProcessToken (SSDT 0x00B0)                                        */
/*                                                                          */
/* a1 = HANDLE ProcessHandle                                               */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = HANDLE* TokenHandle (out)                                          */
/* ======================================================================== */

static NTSTATUS NtOpenProcessToken_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE process_handle = (HANDLE)(int32_t)a1;
    uint32_t desired_access = (uint32_t)a2;
    HANDLE *out = (HANDLE *)a3;
    struct task *proc;
    ACCESS_TOKEN *tok;
    NTSTATUS st;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    proc = resolve_process_handle(process_handle);
    if (!proc)
        return STATUS_INVALID_HANDLE;

    tok = PsReferencePrimaryToken(proc);
    if (!tok)
        return STATUS_NO_TOKEN;
    if (proc != task_current() &&
        !SeSubjectMayOpenToken((const struct access_token *)tok, desired_access, ssdt_previous_mode()))
        st = STATUS_ACCESS_DENIED;
    else
        st = (NTSTATUS)NtOpenProcessToken(tok, &task_current()->handle_table, desired_access, out);
    PsDereferencePrimaryToken(tok);
    return st;
}

/* ======================================================================== */
/* NtOpenProcessTokenEx (SSDT 0x00B1)                                      */
/*                                                                          */
/* a1 = HANDLE ProcessHandle                                               */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = uint32_t HandleAttributes (ignored -- no inherit support yet)      */
/* a4 = HANDLE* TokenHandle (out)                                          */
/* ======================================================================== */

static NTSTATUS NtOpenProcessTokenEx_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4)
{
    /* HandleAttributes (a3) would control inherit/audit flags; not yet
     * supported by ObpAllocateHandle's simple interface.  Delegate to the
     * plain open path which uses default attributes. */
    (void)a3;
    return NtOpenProcessToken_handler(a1, a2, a4);
}

/* ======================================================================== */
/* NtOpenThreadToken (SSDT 0x00B2)                                         */
/*                                                                          */
/* a1 = HANDLE ThreadHandle                                                */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = BOOLEAN OpenAsSelf (ignored -- requires thread impersonation)      */
/* a4 = HANDLE* TokenHandle (out)                                          */
/*                                                                          */
/* Impersonation tokens are per-thread in Windows; our threads do not yet  */
/* have an impersonation slot (see the SRM impersonation roadmap).  Fall   */
/* back to the owning process's primary token, which matches Windows       */
/* behavior when no impersonation is active.                               */
/* ======================================================================== */

static NTSTATUS NtOpenThreadToken_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                          uint64_t a4)
{
    HANDLE thread_handle = (HANDLE)(int32_t)a1;
    uint32_t desired_access = (uint32_t)a2;
    HANDLE *out = (HANDLE *)a4;
    struct task *owner_task = (struct task *)0;
    struct thread *thr;
    ACCESS_TOKEN *tok;
    HANDLE h;
    NTSTATUS st;

    (void)a3;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    thr = resolve_thread_handle(thread_handle, &owner_task);
    if (!thr || !owner_task)
        return STATUS_INVALID_HANDLE;

    /* Fall back to primary token when no thread impersonation is set */
    tok = (ACCESS_TOKEN *)owner_task->token;
    if (!tok)
        return STATUS_NO_TOKEN;

    st = ProbeForWriteIfUser(out, sizeof(HANDLE), 1);
    if (!NT_SUCCESS(st))
        return st;
    st = (NTSTATUS)NtOpenThreadToken(tok, &task_current()->handle_table,
                                     desired_access, &h);
    if (!NT_SUCCESS(st))
        return st;
    st = nt_put(out, &h, sizeof(h));
    if (!NT_SUCCESS(st))
        (void)ObpFreeHandle(&task_current()->handle_table, h);
    return st;
}

/* ======================================================================== */
/* NtOpenThreadTokenEx (SSDT 0x00B3)                                       */
/*                                                                          */
/* a1 = HANDLE ThreadHandle                                                */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = BOOLEAN OpenAsSelf                                                 */
/* a4 = uint32_t HandleAttributes (ignored)                                */
/* a5 = HANDLE* TokenHandle (out)                                          */
/* ======================================================================== */

static NTSTATUS NtOpenThreadTokenEx_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4, uint64_t a5)
{
    (void)a4;  /* HandleAttributes */
    return NtOpenThreadToken_handler(a1, a2, a3, a5);
}

/* ======================================================================== */
/* NtQueryInformationToken (SSDT 0x00B4)                                   */
/*                                                                          */
/* a1 = HANDLE TokenHandle                                                 */
/* a2 = TOKEN_INFORMATION_CLASS InfoClass                                  */
/* a3 = void* Buffer (out)                                                 */
/* a4 = uint32_t Length                                                    */
/* a5 = uint32_t* ReturnLength (out)                                       */
/* ======================================================================== */

#define TOKEN_REPLY_MAX 4096u   /* what kmalloc serves */

static NTSTATUS NtQueryInformationToken_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                uint64_t a4, uint64_t a5)
{
    HANDLE token_handle = (HANDLE)(int32_t)a1;
    TOKEN_INFORMATION_CLASS info_class = (TOKEN_INFORMATION_CLASS)a2;
    void *buf = (void *)a3;
    uint32_t buf_len = (uint32_t)a4;
    uint32_t *ret_len = (uint32_t *)a5;
    uint8_t *out = (uint8_t *)0;
    uint32_t needed = 0;
    ACCESS_TOKEN *tok;
    NTSTATUS st, put = STATUS_SUCCESS;

    st = resolve_token_handle(token_handle, TOKEN_QUERY, &tok);
    if (!NT_SUCCESS(st))
        return st;

    st = (NTSTATUS)NtQueryInformationToken(tok, info_class, (void *)0, 0, 0, &needed);
    if (st == STATUS_BUFFER_TOO_SMALL && buf && buf_len >= needed) {
        out = needed <= TOKEN_REPLY_MAX ? kmalloc_zeroed(needed) : (void *)0;
        st = out ? (NTSTATUS)NtQueryInformationToken(tok, info_class, out, needed,
                                                     (uint64_t)(uintptr_t)buf, &needed)
                 : STATUS_INSUFFICIENT_RESOURCES;
    }
    ObDereferenceObject(tok);
    if (NT_SUCCESS(st))
        put = nt_put(buf, out, needed);
    /* The length is worth having when the buffer was too small for it. */
    if (NT_SUCCESS(put) && needed)
        put = nt_put_u32(ret_len, needed);
    if (out)
        kfree(out);
    return NT_SUCCESS(put) ? st : put;
}

/* ======================================================================== */
/* NtSetInformationToken (SSDT 0x00B5)                                     */
/*                                                                          */
/* a1 = HANDLE TokenHandle                                                 */
/* a2 = TOKEN_INFORMATION_CLASS InfoClass                                  */
/* a3 = void* Buffer (in)                                                  */
/* a4 = uint32_t Length                                                    */
/*                                                                          */
/* Windows permits setting only a small subset of token information        */
/* classes; the rest are read-only and return STATUS_INVALID_INFO_CLASS.   */
/* We support TokenIntegrityLevel (write to IntegrityLevelSid); other      */
/* classes that require ownership-transfer of SIDs/ACLs (Owner, Primary-   */
/* Group, DefaultDacl) are rejected because the callee-owned-buffer        */
/* contract needs per-token heap allocation (token-mutation roadmap).      */
/* ======================================================================== */

static NTSTATUS NtSetInformationToken_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                              uint64_t a4)
{
    HANDLE token_handle = (HANDLE)(int32_t)a1;
    TOKEN_INFORMATION_CLASS info_class = (TOKEN_INFORMATION_CLASS)a2;
    const void *buf = (const void *)a3;
    uint32_t buf_len = (uint32_t)a4;
    ACCESS_TOKEN *tok;
    NTSTATUS st;

    if (!buf || buf_len == 0)
        return STATUS_INVALID_PARAMETER;

    st = resolve_token_handle(token_handle, TOKEN_ADJUST_DEFAULT, &tok);
    if (!NT_SUCCESS(st))
        return st;
    ObDereferenceObject(tok);

    /* All settable info classes (TokenOwner, TokenPrimaryGroup,
     * TokenDefaultDacl, TokenIntegrityLevel) require deep-copying the
     * input payload into token-owned storage to avoid caller-buffer
     * lifetime/TOCTOU bugs.  Deep-copy with bounded SID/ACL validation
     * and safe replacement of existing token fields is tracked under the
     * ACCESS_TOKEN mutation API roadmap.  All classes currently reject
     * with STATUS_INVALID_INFO_CLASS, the correct NT response
     * when a class cannot be set; readers use NtQueryInformationToken. */
    (void)info_class;
    return STATUS_INVALID_INFO_CLASS;
}

/* ======================================================================== */
/* NtAdjustPrivilegesToken (SSDT 0x00B6)                                   */
/*                                                                          */
/* a1 = HANDLE TokenHandle                                                 */
/* a2 = BOOLEAN DisableAllPrivileges                                       */
/* a3 = TOKEN_PRIVILEGES* NewState                                         */
/* a4 = uint32_t BufferLength (size of PreviousState buffer)               */
/* a5 = TOKEN_PRIVILEGES* PreviousState (out, optional)                    */
/* a6 = uint32_t* ReturnLength (out)                                       */
/* ======================================================================== */

/* One adjustment at a time: what PreviousState says is what the call changes. */
static DEFINE_SPINLOCK(s_adjust_lock);

/* What PreviousState and ReturnLength point at can be written, before the token
 * changes. No record is longer than `most`. */
static NTSTATUS adjust_probe(void *prev_state, uint32_t buf_len, uint32_t most, uint32_t *ret_len)
{
    NTSTATUS st;

    if (!prev_state)
        return STATUS_SUCCESS;
    st = ProbeForWriteIfUser(prev_state, buf_len < most ? buf_len : most, 4);
    if (NT_SUCCESS(st) && ret_len)
        st = ProbeForWriteIfUser(ret_len, sizeof(*ret_len), 4);
    return st;
}

static NTSTATUS NtAdjustPrivilegesToken_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                                uint64_t a4, uint64_t a5, uint64_t a6)
{
    HANDLE token_handle = (HANDLE)(int32_t)a1;
    int disable_all = (uint8_t)a2 != 0;
    const TOKEN_PRIVILEGES *new_state = (const TOKEN_PRIVILEGES *)a3;
    uint32_t buf_len = (uint32_t)a4;
    TOKEN_PRIVILEGES *prev_state = (TOKEN_PRIVILEGES *)a5;
    uint32_t *ret_len = (uint32_t *)a6;
    ACCESS_TOKEN *tok;
    uint32_t count = 0, before = 0, needed = 0;
    const uint32_t header = __builtin_offsetof(TOKEN_PRIVILEGES, Privileges);
    int told = 0;
    LUID_AND_ATTRIBUTES want[TOKEN_MAX_PRIVS], prev[TOKEN_MAX_PRIVS];
    NTSTATUS st = STATUS_SUCCESS, got;
    uint64_t irqf;

    if (!disable_all) {
        if (!new_state)
            st = STATUS_INVALID_PARAMETER;
        else
            st = nt_get(&count, &new_state->PrivilegeCount, sizeof(count));
        /* A token cannot hold more than TOKEN_MAX_PRIVS entries anyway. */
        if (NT_SUCCESS(st) && count > TOKEN_MAX_PRIVS)
            st = STATUS_INVALID_PARAMETER;
        if (NT_SUCCESS(st))
            st = nt_get(want, new_state->Privileges, (uint64_t)count * sizeof(want[0]));
    }
    got = resolve_token_handle(token_handle, TOKEN_ADJUST_PRIVILEGES | (prev_state ? TOKEN_QUERY : 0), &tok);
    if (!NT_SUCCESS(got))
        return got;
    if (!NT_SUCCESS(st)) {
        ObDereferenceObject(tok);
        return st;
    }

    st = adjust_probe(prev_state, buf_len, header + sizeof(prev), ret_len);
    if (!NT_SUCCESS(st)) {
        ObDereferenceObject(tok);
        return st;
    }

    spin_lock_irqsave(&s_adjust_lock, &irqf);
    if (prev_state) {
        before = SeTokenPrivilegesBefore(tok, disable_all, want, count, prev);
        needed = header + before * (uint32_t)sizeof(prev[0]);
        told = buf_len >= needed;
        if (!told)
            st = STATUS_BUFFER_TOO_SMALL;
    }
    if (NT_SUCCESS(st))
        st = (NTSTATUS)NtAdjustPrivilegesToken(tok, disable_all, want, count);
    spin_unlock_irqrestore(&s_adjust_lock, irqf);

    /* The change is made: a place that went since it was probed is passed by. */
    if (prev_state)
        (void)nt_put_u32(ret_len, needed);
    if (told) {
        (void)nt_put(&prev_state->PrivilegeCount, &before, sizeof(before));
        (void)nt_put(prev_state->Privileges, prev, (uint64_t)before * sizeof(prev[0]));
    }
    ObDereferenceObject(tok);
    return st;
}

/* ======================================================================== */
/* NtAdjustGroupsToken (SSDT 0x00B7)                                       */
/*                                                                          */
/* a1 = HANDLE TokenHandle                                                 */
/* a2 = BOOLEAN ResetToDefault                                             */
/* a3 = TOKEN_GROUPS* NewState                                             */
/* a4 = uint32_t BufferLength                                              */
/* a5 = TOKEN_GROUPS* PreviousState (out, optional)                        */
/* a6 = uint32_t* ReturnLength (out)                                       */
/* ======================================================================== */

/* TOKEN_GROUPS mirror struct (not defined in token.h yet) */
typedef struct {
    uint32_t           GroupCount;
    SID_AND_ATTRIBUTES Groups[1];  /* flexible */
} TOKEN_GROUPS;
_Static_assert(__builtin_offsetof(TOKEN_GROUPS, Groups) == TOKEN_GROUPS_HEADER,
               "TOKEN_GROUPS entries start at offset 8");

/* A groups request: what is asked for, its SIDs, and what it changes. */
struct group_request {
    SID_AND_ATTRIBUTES want[TOKEN_MAX_GROUPS];
    SID_AND_ATTRIBUTES prev[TOKEN_MAX_GROUPS];
    uint32_t           sids[TOKEN_MAX_GROUPS][SID_MAX_SIZE / sizeof(uint32_t)];
};

static NTSTATUS group_request_read(struct group_request *r, const TOKEN_GROUPS *from, uint32_t *count)
{
    NTSTATUS st = nt_get(count, &from->GroupCount, sizeof(*count));
    uint32_t i;

    if (NT_SUCCESS(st) && *count > TOKEN_MAX_GROUPS)
        st = STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(st))
        st = nt_get(r->want, from->Groups, (uint64_t)*count * sizeof(r->want[0]));
    for (i = 0; NT_SUCCESS(st) && i < *count; i++) {
        SID *sid = (SID *)(void *)r->sids[i];
        const uint8_t *src = (const uint8_t *)r->want[i].Sid;
        uint8_t subs;

        if (!src)
            return STATUS_INVALID_PARAMETER;
        st = nt_get(sid, src, 8);
        if (!NT_SUCCESS(st))
            return st;
        subs = sid->SubAuthorityCount;
        if (sid->Revision != SID_REVISION || subs > SID_MAX_SUB_AUTHORITIES)
            return STATUS_INVALID_PARAMETER;
        st = nt_get(r->sids[i] + 2, src + 8, subs * sizeof(uint32_t));
        r->want[i].Sid = sid;
    }
    return st;
}

/* The record of `n` entries, its SIDs after them. */
static NTSTATUS groups_put(TOKEN_GROUPS *to, const SID_AND_ATTRIBUTES *prev, uint32_t n)
{
    uint32_t at = TOKEN_GROUPS_HEADER + n * (uint32_t)sizeof(prev[0]), i;
    NTSTATUS st = nt_put(&to->GroupCount, &n, sizeof(n));

    for (i = 0; NT_SUCCESS(st) && i < n; i++) {
        SID_AND_ATTRIBUTES g;
        uint32_t len = RtlLengthSid(prev[i].Sid);

        __builtin_memset(&g, 0, sizeof(g));
        g.Sid = (SID *)(void *)((uint8_t *)to + at);
        g.Attributes = prev[i].Attributes;
        st = nt_put(&to->Groups[i], &g, sizeof(g));
        if (NT_SUCCESS(st))
            st = nt_put(g.Sid, prev[i].Sid, len);
        at += len;
    }
    return st;
}

static NTSTATUS NtAdjustGroupsToken_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4, uint64_t a5, uint64_t a6)
{
    HANDLE token_handle = (HANDLE)(int32_t)a1;
    int reset_to_default = (uint8_t)a2 != 0;
    const TOKEN_GROUPS *new_state = (const TOKEN_GROUPS *)a3;
    uint32_t buf_len = (uint32_t)a4;
    TOKEN_GROUPS *prev_state = (TOKEN_GROUPS *)a5;
    uint32_t *ret_len = (uint32_t *)a6;
    struct group_request *r;
    ACCESS_TOKEN *tok;
    uint32_t count = 0, before = 0, needed = 0, i;
    int told = 0;
    NTSTATUS st = STATUS_SUCCESS, got;
    uint64_t irqf;

    got = resolve_token_handle(token_handle, TOKEN_ADJUST_GROUPS | (prev_state ? TOKEN_QUERY : 0), &tok);
    if (!NT_SUCCESS(got))
        return got;
    r = kmalloc(sizeof(*r));
    if (!r)
        st = STATUS_INSUFFICIENT_RESOURCES;
    else if (!reset_to_default)
        st = new_state ? group_request_read(r, new_state, &count) : STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(st))
        st = adjust_probe(prev_state, buf_len, TOKEN_GROUPS_HEADER + sizeof(r->prev) + sizeof(r->sids), ret_len);
    if (NT_SUCCESS(st)) {
        spin_lock_irqsave(&s_adjust_lock, &irqf);
        st = (NTSTATUS)SeTokenGroupsCheck(tok, reset_to_default, r->want, count);
        if (NT_SUCCESS(st) && prev_state) {
            before = SeTokenGroupsBefore(tok, reset_to_default, r->want, count, r->prev);
            needed = TOKEN_GROUPS_HEADER + before * (uint32_t)sizeof(r->prev[0]);
            for (i = 0; i < before; i++)
                needed += RtlLengthSid(r->prev[i].Sid);
            told = buf_len >= needed;
            if (!told)
                st = STATUS_BUFFER_TOO_SMALL;
        }
        if (NT_SUCCESS(st))
            st = (NTSTATUS)NtAdjustGroupsToken(tok, reset_to_default, r->want, count);
        spin_unlock_irqrestore(&s_adjust_lock, irqf);
        if (needed)
            (void)nt_put_u32(ret_len, needed);
        if (told)
            (void)groups_put(prev_state, r->prev, before);
    }
    if (r)
        kfree(r);
    ObDereferenceObject(tok);
    return st;
}

/* ======================================================================== */
/* NtAllocateLocallyUniqueId (SSDT 0x00C3)                                 */
/*                                                                          */
/* a1 = LUID* Luid (out)                                                   */
/* ======================================================================== */

static NTSTATUS NtAllocateLocallyUniqueId_handler(uint64_t a1)
{
    LUID *out = (LUID *)a1;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    *out = NtAllocateLocallyUniqueId();
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* NtPrivilegeCheck (SSDT 0x00BF)                                           */
/*                                                                          */
/* a1 = HANDLE ClientToken                                                 */
/* a2 = PRIVILEGE_SET* RequiredPrivileges (in/out: USED_FOR_ACCESS marks)   */
/* a3 = BOOLEAN* Result (out)                                              */
/*                                                                          */
/* Checks the ClientToken's token (NOT the caller's effective token) against */
/* the requested privileges. The variable-length RequiredPrivileges span is  */
/* copied into a fixed kernel scratch before use: PrivilegeCount is part of   */
/* this syscall's correctness contract, so the primitive must never read      */
/* past a validated span. The generic ring-3 pointer-probe boundary and the   */
/* ClientToken handle-rights (TOKEN_QUERY) check are the systemic NT trust-    */
/* boundary gap owned by TODO-12 native-api-ssdt (NT ring-3 trust boundary).  */
/* ======================================================================== */

static NTSTATUS NtPrivilegeCheck_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE client_token = (HANDLE)(int32_t)a1;
    PRIVILEGE_SET *user_ps = (PRIVILEGE_SET *)a2;
    uint8_t *result = (uint8_t *)a3;
    ACCESS_TOKEN *tok;
    uint32_t count, span;
    NTSTATUS st;
    /* Fixed scratch large enough for the header + the maximum privilege count;
     * zero-initialized so a shrinking/racing caller count can never expose stale
     * stack to the privilege scan. */
    uint8_t buf[sizeof(PRIVILEGE_SET) +
                TOKEN_MAX_PRIVS * sizeof(LUID_AND_ATTRIBUTES)] = { 0 };
    PRIVILEGE_SET *ps = (PRIVILEGE_SET *)buf;

    if (!user_ps || !result)
        return STATUS_INVALID_PARAMETER;

    /* Bound the count BEFORE the span multiply so it cannot overflow: with
     * count <= TOKEN_MAX_PRIVS the span is at most sizeof(buf). */
    count = user_ps->PrivilegeCount;
    if (count > TOKEN_MAX_PRIVS)
        return STATUS_INVALID_PARAMETER;

    st = resolve_token_handle(client_token, TOKEN_QUERY, &tok);
    if (!NT_SUCCESS(st))
        return st;

    span = (uint32_t)sizeof(PRIVILEGE_SET) +
           count * (uint32_t)sizeof(LUID_AND_ATTRIBUTES);
    memcpy(ps, user_ps, span);

    /* Pin the count to the validated value we sized the copy from: the memcpy
     * re-copied the header (a concurrent SMP mutation could have enlarged the
     * caller's PrivilegeCount after the check), so the scan must trust `count`,
     * not the freshly-copied header field, or it would read past the copied
     * entries. */
    ps->PrivilegeCount = count;

    /* access_mode is the caller's previous mode: a KernelMode caller (0) is
     * trusted, a UserMode caller (1) must actually hold the privileges. */
    if (SePrivilegeCheckToken((struct access_token *)tok, ps,
                              ssdt_previous_mode()))
        *result = 1;
    else
        *result = 0;
    ObDereferenceObject(tok);

    /* Propagate the SE_PRIVILEGE_USED_FOR_ACCESS marks back to the caller. */
    memcpy(user_ps, ps, span);

    return STATUS_SUCCESS;
}

/* ---- SSDT Registration -------------------------------------------------- */

void nt_token_register_ssdt(void)
{
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenProcessToken, NtOpenProcessToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenProcessTokenEx, NtOpenProcessTokenEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenThreadToken, NtOpenThreadToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenThreadTokenEx, NtOpenThreadTokenEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryInformationToken, NtQueryInformationToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetInformationToken, NtSetInformationToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtAdjustPrivilegesToken, NtAdjustPrivilegesToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtAdjustGroupsToken, NtAdjustGroupsToken_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtAllocateLocallyUniqueId, NtAllocateLocallyUniqueId_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtPrivilegeCheck, NtPrivilegeCheck_handler));

    klog(LOG_INFO, "nt",
         "NT token: 10 handlers registered (open/query/adjust + LUID + privcheck)");
}
