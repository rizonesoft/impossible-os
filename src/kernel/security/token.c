/* ============================================================================
 * token.c -- ACCESS_TOKEN Ob type registration and token creation
 *
 * ACCESS_TOKEN Ob type registration and token creation helpers.
 * ============================================================================ */

#include "kernel/security/token.h"
#include "kernel/security/generic_mapping.h"
#include "kernel/ob/ob.h"
#include "kernel/quota/quota.h"   /* canonical per-user quota block */
#include "kernel/klog.h"

extern void *memcpy(void *dst, const void *src, size_t n);

/* --- Callbacks ----------------------------------------------------------- */

static void token_on_delete(void *body)
{
    ACCESS_TOKEN *tok = (ACCESS_TOKEN *)body;

    /* Token SID/ACL pointers reference either static well-known SIDs
     * or kmalloc'd copies.  Deep-free of dynamic allocations will be
     * added when per-user SID allocation is implemented. */

    /* Release this token's claim on the shared per-user quota block. The block
     * itself outlives the token whenever another token (or a live process)
     * still references it -- which is the point of sharing it. */
    if (tok && tok->QuotaBlock) {
        quota_block_deref(tok->QuotaBlock);
        tok->QuotaBlock = (struct quota_block *)0;
    }
}

/* Attach the canonical per-user quota block for `tok`'s owner SID.
 *
 * Every token for a SID must reach the SAME block: minting a fresh block per
 * token would hand each new token lineage its own full budget, so a user could
 * bypass a per-user limit simply by acquiring another token. Acquisition can
 * fail (allocation, malformed SID); the token is still usable for access
 * checks, and the process retains its own process-level block, so a NULL here
 * degrades the aggregate rather than the security decision. */
static void token_attach_quota(ACCESS_TOKEN *tok)
{
    if (!tok || !tok->UserSid) {
        if (tok)
            tok->QuotaBlock = (struct quota_block *)0;
        return;
    }
    /* RtlLengthSid derives the length from the SID's OWN SubAuthorityCount, so
     * it bounds the copy only for a well-formed SID. That is true of every SID
     * reaching a token today (well-known statics, or kernel-side callers of
     * SeCreateUserToken), but ACCESS_TOKEN stores UserSid as a bare pointer
     * with no recorded extent, so a short buffer claiming 15 sub-authorities
     * could not be detected here. Recording a validated length in the token is
     * owned by the security reference monitor's ACCESS_TOKEN work. */
    tok->QuotaBlock = quota_user_block_acquire(tok->UserSid,
                                               RtlLengthSid(tok->UserSid));
    if (!tok->QuotaBlock)
        klog(LOG_WARN, "security",
             "token: per-user quota block unavailable; user aggregate degraded");
}

static const GENERIC_MAPPING s_token_mapping = {
    .GenericRead    = 0x0002000Au,          /* READ_CONTROL, duplicate, query */
    .GenericWrite   = 0x000200E0u,          /* READ_CONTROL and the adjustments */
    .GenericExecute = 0x00020000u,
    .GenericAll     = TOKEN_ALL_ACCESS,
};

/* --- Type registration --------------------------------------------------- */

void ob_token_type_init(void)
{
    extern const OBJECT_TYPE *ObpTokenType;

    ObpTokenType = ob_create_type(&(OBJECT_TYPE){
        .name      = "Token",
        .body_size = sizeof(ACCESS_TOKEN),
        .on_close  = NULL,
        .on_delete = token_on_delete,
        .on_open   = NULL,
        .on_parse  = NULL,
        .generic   = &s_token_mapping,
    });

    if (!ObpTokenType)
        klog(LOG_ERROR, "security", "Failed to register ObpTokenType");
}

/* --- Helper: add a privilege to a token ---------------------------------- */

static void token_add_priv(ACCESS_TOKEN *tok, const LUID *luid, uint32_t attrs)
{
    if (tok->PrivilegeCount >= TOKEN_MAX_PRIVS)
        return;
    tok->Privileges[tok->PrivilegeCount].Luid = *luid;
    tok->Privileges[tok->PrivilegeCount].Attributes = attrs;
    tok->PrivilegeCount++;
}

/* --- Helper: add a group to a token -------------------------------------- */

static void token_add_group(ACCESS_TOKEN *tok, const SID *sid, uint32_t attrs)
{
    if (tok->GroupCount >= TOKEN_MAX_GROUPS)
        return;
    tok->Groups[tok->GroupCount].Sid = (SID *)sid;
    tok->Groups[tok->GroupCount].Attributes = attrs;
    tok->GroupCount++;
}

/* --- SeCreateSystemToken ------------------------------------------------- */

ACCESS_TOKEN *SeCreateSystemToken(void)
{
    ACCESS_TOKEN *tok;
    uint32_t enabled = SE_PRIVILEGE_ENABLED | SE_PRIVILEGE_ENABLED_BY_DEFAULT;

    tok = (ACCESS_TOKEN *)ob_alloc_object(ObpTokenType);
    if (!tok)
        return (ACCESS_TOKEN *)0;

    tok->UserSid          = (SID *)SeLocalSystemSid;
    tok->PrimaryGroup     = (SID *)SeBuiltinAdministratorsSid;
    tok->DefaultDacl      = (ACL *)0;
    tok->TokenType        = TokenPrimary;
    tok->ImpersonationLevel = SecurityImpersonation;
    tok->TokenId          = NtAllocateLocallyUniqueId();
    tok->AuthenticationId = (LUID){ 999, 0 };  /* SYSTEM_LUID */
    tok->ModifiedId       = NtAllocateLocallyUniqueId();
    tok->SessionId        = 0;
    tok->IntegrityLevelSid = (SID *)SeILSystem;
    tok->IntegrityPolicy  = TOKEN_MANDATORY_POLICY_NO_WRITE_UP;
    tok->IsElevated       = 1;
    tok->LinkedTokenId    = (LUID){ 0, 0 };
    tok->ElevationType    = TokenElevationTypeDefault;
    tok->RestrictedSids   = (SID *)0;
    tok->RestrictedSidCount = 0;
    tok->Flags            = 0;

    /* Groups */
    token_add_group(tok, SeBuiltinAdministratorsSid,
                    SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                    SE_GROUP_MANDATORY | SE_GROUP_OWNER);
    token_add_group(tok, SeWorldSid,
                    SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                    SE_GROUP_MANDATORY);

    /* All well-known privileges enabled */
    token_add_priv(tok, &SeCreateTokenPrivilege, enabled);
    token_add_priv(tok, &SeAssignPrimaryTokenPrivilege, enabled);
    token_add_priv(tok, &SeLockMemoryPrivilege, enabled);
    token_add_priv(tok, &SeIncreaseQuotaPrivilege, enabled);
    token_add_priv(tok, &SeTcbPrivilege, enabled);
    token_add_priv(tok, &SeSecurityPrivilege, enabled);
    token_add_priv(tok, &SeTakeOwnershipPrivilege, enabled);
    token_add_priv(tok, &SeLoadDriverPrivilege, enabled);
    token_add_priv(tok, &SeSystemProfilePrivilege, enabled);
    token_add_priv(tok, &SeSystemtimePrivilege, enabled);
    token_add_priv(tok, &SeProfileSingleProcessPrivilege, enabled);
    token_add_priv(tok, &SeIncreaseBasePriorityPrivilege, enabled);
    token_add_priv(tok, &SeCreatePagefilePrivilege, enabled);
    token_add_priv(tok, &SeBackupPrivilege, enabled);
    token_add_priv(tok, &SeRestorePrivilege, enabled);
    token_add_priv(tok, &SeShutdownPrivilege, enabled);
    token_add_priv(tok, &SeDebugPrivilege, enabled);
    token_add_priv(tok, &SeAuditPrivilege, enabled);
    token_add_priv(tok, &SeChangeNotifyPrivilege, enabled);
    token_add_priv(tok, &SeUndockPrivilege, enabled);
    token_add_priv(tok, &SeManageVolumePrivilege, enabled);
    token_add_priv(tok, &SeImpersonatePrivilege, enabled);
    token_add_priv(tok, &SeCreateGlobalPrivilege, enabled);
    token_add_priv(tok, &SeCreateSymbolicLinkPrivilege, enabled);

    token_attach_quota(tok);

    klog(LOG_INFO, "security", "SYSTEM token created: %u groups, %u privileges, IL=System",
         (uint64_t)tok->GroupCount, (uint64_t)tok->PrivilegeCount);

    return tok;
}

/* --- SeCreateUserToken --------------------------------------------------- */

ACCESS_TOKEN *SeCreateUserToken(const SID *user_sid, int admin)
{
    ACCESS_TOKEN *tok;
    uint32_t enabled = SE_PRIVILEGE_ENABLED | SE_PRIVILEGE_ENABLED_BY_DEFAULT;
    uint32_t disabled = SE_PRIVILEGE_ENABLED_BY_DEFAULT;  /* present but not enabled */

    if (!user_sid)
        return (ACCESS_TOKEN *)0;

    tok = (ACCESS_TOKEN *)ob_alloc_object(ObpTokenType);
    if (!tok)
        return (ACCESS_TOKEN *)0;

    tok->UserSid          = (SID *)user_sid;
    tok->PrimaryGroup     = (SID *)SeBuiltinUsersSid;
    tok->DefaultDacl      = (ACL *)0;
    tok->TokenType        = TokenPrimary;
    tok->ImpersonationLevel = SecurityImpersonation;
    tok->TokenId          = NtAllocateLocallyUniqueId();
    tok->AuthenticationId = NtAllocateLocallyUniqueId();
    tok->ModifiedId       = NtAllocateLocallyUniqueId();
    tok->SessionId        = 1;
    tok->IntegrityPolicy  = TOKEN_MANDATORY_POLICY_NO_WRITE_UP;
    tok->RestrictedSids   = (SID *)0;
    tok->RestrictedSidCount = 0;
    tok->Flags            = 0;

    /* Groups: everyone + interactive + builtin users */
    token_add_group(tok, SeWorldSid,
                    SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                    SE_GROUP_MANDATORY);
    token_add_group(tok, SeInteractiveSid,
                    SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                    SE_GROUP_MANDATORY);
    token_add_group(tok, SeBuiltinUsersSid,
                    SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                    SE_GROUP_MANDATORY);

    if (admin) {
        /* Admin user: High IL, elevated, admin group */
        tok->IntegrityLevelSid = (SID *)SeILHigh;
        tok->IsElevated        = 1;
        tok->ElevationType     = TokenElevationTypeFull;

        token_add_group(tok, SeBuiltinAdministratorsSid,
                        SE_GROUP_ENABLED | SE_GROUP_ENABLED_BY_DEFAULT |
                        SE_GROUP_MANDATORY | SE_GROUP_OWNER);

        /* Admin privileges: some enabled, some disabled by default */
        token_add_priv(tok, &SeChangeNotifyPrivilege, enabled);
        token_add_priv(tok, &SeShutdownPrivilege, enabled);
        token_add_priv(tok, &SeUndockPrivilege, enabled);
        token_add_priv(tok, &SeIncreaseBasePriorityPrivilege, enabled);
        token_add_priv(tok, &SeBackupPrivilege, disabled);
        token_add_priv(tok, &SeRestorePrivilege, disabled);
        token_add_priv(tok, &SeLoadDriverPrivilege, disabled);
        token_add_priv(tok, &SeDebugPrivilege, disabled);
        token_add_priv(tok, &SeSystemtimePrivilege, disabled);
        token_add_priv(tok, &SeSecurityPrivilege, disabled);
        token_add_priv(tok, &SeTakeOwnershipPrivilege, disabled);
        token_add_priv(tok, &SeManageVolumePrivilege, disabled);
        token_add_priv(tok, &SeImpersonatePrivilege, disabled);
        token_add_priv(tok, &SeCreateGlobalPrivilege, disabled);
        token_add_priv(tok, &SeCreateSymbolicLinkPrivilege, disabled);
    } else {
        /* Standard user: Medium IL, not elevated */
        tok->IntegrityLevelSid = (SID *)SeILMedium;
        tok->IsElevated        = 0;
        tok->ElevationType     = TokenElevationTypeDefault;

        /* Standard privileges */
        token_add_priv(tok, &SeChangeNotifyPrivilege, enabled);
        token_add_priv(tok, &SeShutdownPrivilege, enabled);
        token_add_priv(tok, &SeUndockPrivilege, enabled);
    }

    tok->LinkedTokenId = (LUID){ 0, 0 };

    token_attach_quota(tok);

    klog(LOG_DEBUG, "security", "User token created: admin=%d, %u groups, %u privs, IL=%s",
         (uint64_t)admin, (uint64_t)tok->GroupCount, (uint64_t)tok->PrivilegeCount,
         admin ? "High" : "Medium");

    return tok;
}

/* ============================================================================
 * Token mutation functions
 * ============================================================================ */

/* --- NtDuplicateToken ---------------------------------------------------- */

ACCESS_TOKEN *NtDuplicateToken(const ACCESS_TOKEN *existing,
                               uint32_t desired_access,
                               int effective_only,
                               TOKEN_TYPE new_type)
{
    ACCESS_TOKEN *dup;
    uint32_t i, j;

    (void)desired_access;

    if (!existing)
        return (ACCESS_TOKEN *)0;

    dup = (ACCESS_TOKEN *)ob_alloc_object(ObpTokenType);
    if (!dup)
        return (ACCESS_TOKEN *)0;

    /* Copy scalar fields */
    dup->UserSid          = existing->UserSid;
    dup->PrimaryGroup     = existing->PrimaryGroup;
    dup->DefaultDacl      = existing->DefaultDacl;
    dup->TokenType        = new_type;
    dup->ImpersonationLevel = existing->ImpersonationLevel;
    dup->TokenId          = NtAllocateLocallyUniqueId();  /* new unique ID */
    dup->AuthenticationId = existing->AuthenticationId;
    dup->ModifiedId       = NtAllocateLocallyUniqueId();
    dup->SessionId        = existing->SessionId;
    dup->IntegrityLevelSid = existing->IntegrityLevelSid;
    dup->IntegrityPolicy  = existing->IntegrityPolicy;
    dup->IsElevated       = existing->IsElevated;
    dup->LinkedTokenId    = existing->LinkedTokenId;
    dup->ElevationType    = existing->ElevationType;
    dup->RestrictedSids   = existing->RestrictedSids;
    dup->RestrictedSidCount = existing->RestrictedSidCount;
    dup->Flags            = existing->Flags;

    /* Share the source's per-user block rather than acquiring a new one. Both
     * routes reach the same canonical block for a given SID, but taking a
     * reference on the one already resolved skips a registry lookup on the
     * hot path -- every process creation duplicates a token. The caller holds
     * `existing`, so its block is live here. A source that failed to acquire a
     * block (NULL) propagates as NULL; ref is a no-op on NULL. */
    dup->QuotaBlock = existing->QuotaBlock;
    quota_block_ref(dup->QuotaBlock);

    /* Copy groups -- strip disabled if effective_only */
    j = 0;
    for (i = 0; i < existing->GroupCount && j < TOKEN_MAX_GROUPS; i++) {
        if (effective_only &&
            !(existing->Groups[i].Attributes & SE_GROUP_ENABLED))
            continue;
        dup->Groups[j] = existing->Groups[i];
        j++;
    }
    dup->GroupCount = j;

    /* Copy privileges -- strip disabled if effective_only */
    j = 0;
    for (i = 0; i < existing->PrivilegeCount && j < TOKEN_MAX_PRIVS; i++) {
        if (effective_only &&
            !(existing->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED))
            continue;
        dup->Privileges[j] = existing->Privileges[i];
        j++;
    }
    dup->PrivilegeCount = j;

    return dup;
}

/* --- Adjusting privileges and groups -------------------------------------- */

/* Adjusts privs[0..*count) and returns whether every one asked for is there. */
static int privileges_adjust(LUID_AND_ATTRIBUTES *privs, uint32_t *count, int disable_all,
                             const LUID_AND_ATTRIBUTES *new_state, uint32_t new_count)
{
    uint32_t i, j, k;
    int all_found = 1;

    for (i = 0; disable_all && i < *count; i++)
        privs[i].Attributes &= ~SE_PRIVILEGE_ENABLED;

    for (j = 0; !disable_all && j < new_count; j++) {
        for (i = 0; i < *count; i++)
            if (RtlEqualLuid(&privs[i].Luid, &new_state[j].Luid))
                break;
        if (i == *count) {
            all_found = 0;
        } else if (new_state[j].Attributes & SE_PRIVILEGE_REMOVED) {
            for (k = i; k + 1 < *count; k++)
                privs[k] = privs[k + 1];
            (*count)--;
        } else if (new_state[j].Attributes & SE_PRIVILEGE_ENABLED) {
            privs[i].Attributes |= SE_PRIVILEGE_ENABLED;
        } else {
            privs[i].Attributes &= ~SE_PRIVILEGE_ENABLED;
        }
    }
    return all_found;
}

uint32_t SeTokenPrivilegesBefore(const ACCESS_TOKEN *token, int disable_all,
                                 const LUID_AND_ATTRIBUTES *new_state, uint32_t new_count,
                                 LUID_AND_ATTRIBUTES before[TOKEN_MAX_PRIVS])
{
    LUID_AND_ATTRIBUTES after[TOKEN_MAX_PRIVS];
    uint32_t i, j = 0, n = 0, left = token->PrivilegeCount;

    memcpy(after, token->Privileges, left * sizeof(after[0]));
    (void)privileges_adjust(after, &left, disable_all, new_state, new_count);
    /* What is left is in the order it was. */
    for (i = 0; i < token->PrivilegeCount; i++) {
        int kept = j < left && RtlEqualLuid(&after[j].Luid, &token->Privileges[i].Luid);

        /* One removed is not to be had back. */
        if (kept && after[j].Attributes != token->Privileges[i].Attributes)
            before[n++] = token->Privileges[i];
        if (kept)
            j++;
    }
    return n;
}

int32_t NtAdjustPrivilegesToken(ACCESS_TOKEN *token, int disable_all,
                                const LUID_AND_ATTRIBUTES *new_state,
                                uint32_t new_count)
{
    int all_found;

    if (!token)
        return STATUS_INVALID_HANDLE;
    if (!disable_all && !new_state)
        return STATUS_INVALID_PARAMETER;

    all_found = privileges_adjust(token->Privileges, &token->PrivilegeCount, disable_all, new_state, new_count);
    token->ModifiedId = NtAllocateLocallyUniqueId();
    return all_found ? STATUS_SUCCESS : STATUS_NOT_ALL_ASSIGNED;
}

static uint32_t group_enable(uint32_t attributes, int enable)
{
    /* A deny-only group is never enabled again. */
    if (enable && (attributes & SE_GROUP_USE_FOR_DENY_ONLY))
        return attributes;
    return enable ? attributes | SE_GROUP_ENABLED : attributes & ~SE_GROUP_ENABLED;
}

/* The attributes `group` has once the adjustment is made. */
static uint32_t group_adjusted(const SID_AND_ATTRIBUTES *group, int reset_to_default,
                               const SID_AND_ATTRIBUTES *new_state, uint32_t new_count)
{
    uint32_t attributes = group->Attributes, j;

    if (reset_to_default)
        return (attributes & SE_GROUP_USE_FOR_DENY_ONLY)
                   ? attributes
                   : group_enable(attributes, (attributes & (SE_GROUP_ENABLED_BY_DEFAULT | SE_GROUP_MANDATORY)) != 0);
    for (j = 0; j < new_count; j++)
        if (RtlEqualSid(group->Sid, new_state[j].Sid))
            attributes = group_enable(attributes, (new_state[j].Attributes & SE_GROUP_ENABLED) != 0);
    return attributes;
}

int32_t SeTokenGroupsCheck(const ACCESS_TOKEN *token, int reset_to_default,
                           const SID_AND_ATTRIBUTES *new_state, uint32_t new_count)
{
    uint32_t i, j;

    for (i = 0; i < token->GroupCount; i++) {
        const SID_AND_ATTRIBUTES *g = &token->Groups[i];

        for (j = 0; !reset_to_default && (g->Attributes & SE_GROUP_USE_FOR_DENY_ONLY) && j < new_count; j++)
            if ((new_state[j].Attributes & SE_GROUP_ENABLED) && RtlEqualSid(g->Sid, new_state[j].Sid))
                return STATUS_CANT_ENABLE_DENY_ONLY;
        if ((g->Attributes & SE_GROUP_MANDATORY) && (g->Attributes & SE_GROUP_ENABLED) &&
            !(group_adjusted(g, reset_to_default, new_state, new_count) & SE_GROUP_ENABLED))
            return STATUS_CANT_DISABLE_MANDATORY;
    }
    return STATUS_SUCCESS;
}

uint32_t SeTokenGroupsBefore(const ACCESS_TOKEN *token, int reset_to_default,
                             const SID_AND_ATTRIBUTES *new_state, uint32_t new_count,
                             SID_AND_ATTRIBUTES before[TOKEN_MAX_GROUPS])
{
    uint32_t i, n = 0;

    for (i = 0; i < token->GroupCount; i++)
        if (group_adjusted(&token->Groups[i], reset_to_default, new_state, new_count) != token->Groups[i].Attributes)
            before[n++] = token->Groups[i];
    return n;
}

int32_t NtAdjustGroupsToken(ACCESS_TOKEN *token, int reset_to_default,
                             const SID_AND_ATTRIBUTES *new_state,
                             uint32_t new_count)
{
    uint32_t i, j;
    int32_t st;

    if (!token)
        return STATUS_INVALID_HANDLE;
    if (!reset_to_default && !new_state)
        return STATUS_INVALID_PARAMETER;
    st = SeTokenGroupsCheck(token, reset_to_default, new_state, new_count);
    if (st != STATUS_SUCCESS)
        return st;

    for (i = 0; i < token->GroupCount; i++)
        token->Groups[i].Attributes = group_adjusted(&token->Groups[i], reset_to_default, new_state, new_count);
    token->ModifiedId = NtAllocateLocallyUniqueId();

    for (j = 0; !reset_to_default && j < new_count; j++) {
        for (i = 0; i < token->GroupCount; i++)
            if (RtlEqualSid(token->Groups[i].Sid, new_state[j].Sid))
                break;
        if (i == token->GroupCount)
            return STATUS_NOT_ALL_ASSIGNED;
    }
    return STATUS_SUCCESS;
}

/* ============================================================================
 * Token query functions
 * ============================================================================ */


/* --- NtOpenProcessToken -------------------------------------------------- */

int32_t NtOpenProcessToken(ACCESS_TOKEN *process_token, HANDLE_TABLE *ht,
                           uint32_t desired_access, HANDLE *out_handle)
{
    HANDLE h;

    if (!process_token || !ht || !out_handle)
        return STATUS_INVALID_PARAMETER;

    h = ObpAllocateHandle(ht, process_token, desired_access, 0);
    if (h == INVALID_HANDLE_VALUE)
        return STATUS_INVALID_HANDLE;

    *out_handle = h;
    return STATUS_SUCCESS;
}

/* --- NtOpenThreadToken --------------------------------------------------- */

int32_t NtOpenThreadToken(ACCESS_TOKEN *impersonation_token, HANDLE_TABLE *ht,
                          uint32_t desired_access, HANDLE *out_handle)
{
    HANDLE h;

    if (!ht || !out_handle)
        return STATUS_INVALID_PARAMETER;

    if (!impersonation_token)
        return STATUS_NO_TOKEN;

    h = ObpAllocateHandle(ht, impersonation_token, desired_access, 0);
    if (h == INVALID_HANDLE_VALUE)
        return STATUS_INVALID_HANDLE;

    *out_handle = h;
    return STATUS_SUCCESS;
}

/* A record of `head` bytes that starts with a SID pointer, and the SID after it. */
static int32_t reply_sid(const SID *sid, uint32_t head, uint32_t attributes,
                         void *buf, uint32_t buf_len, uint64_t base, uint32_t *ret_len)
{
    uint32_t len = sid ? RtlLengthSid(sid) : 0;

    if (ret_len)
        *ret_len = head + len;
    if (!buf || buf_len < head + len)
        return STATUS_BUFFER_TOO_SMALL;
    *(uint64_t *)buf = sid ? base + head : 0;
    if (head == sizeof(SID_AND_ATTRIBUTES))
        ((SID_AND_ATTRIBUTES *)buf)->Attributes = attributes;
    if (len)
        memcpy((uint8_t *)buf + head, sid, len);
    return STATUS_SUCCESS;
}

/* --- NtQueryInformationToken --------------------------------------------- */

int32_t NtQueryInformationToken(const ACCESS_TOKEN *token,
                                TOKEN_INFORMATION_CLASS info_class,
                                void *buf, uint32_t buf_len, uint64_t base,
                                uint32_t *ret_len)
{
    uint32_t needed;

    if (!token)
        return STATUS_INVALID_HANDLE;

    /* A NULL output buffer is a length query: force buf_len to 0 so every
     * class returns STATUS_BUFFER_TOO_SMALL (with ret_len set) instead of
     * dereferencing NULL on the write path (buf_len >= needed + buf == NULL
     * would otherwise fault in the kernel). */
    if (!buf)
        buf_len = 0;

    switch (info_class) {

    case TokenUser:
        return reply_sid(token->UserSid, sizeof(SID_AND_ATTRIBUTES), 0, buf, buf_len, base, ret_len);

    case TokenIntegrityLevel:
        return reply_sid(token->IntegrityLevelSid, sizeof(SID_AND_ATTRIBUTES),
                         SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED, buf, buf_len, base, ret_len);

    case TokenOwner:
        return reply_sid(token->UserSid, sizeof(SID *), 0, buf, buf_len, base, ret_len);

    case TokenPrimaryGroup:
        return reply_sid(token->PrimaryGroup, sizeof(SID *), 0, buf, buf_len, base, ret_len);

    case TokenGroups: {
        uint32_t at = TOKEN_GROUPS_HEADER + token->GroupCount * (uint32_t)sizeof(SID_AND_ATTRIBUTES);
        uint32_t i;

        for (needed = at, i = 0; i < token->GroupCount; i++)
            needed += RtlLengthSid(token->Groups[i].Sid);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(uint32_t *)buf = token->GroupCount;
        for (i = 0; i < token->GroupCount; i++) {
            SID_AND_ATTRIBUTES *g = (SID_AND_ATTRIBUTES *)((uint8_t *)buf + TOKEN_GROUPS_HEADER) + i;
            uint32_t len = RtlLengthSid(token->Groups[i].Sid);

            g->Sid = (SID *)(uintptr_t)(base + at);
            g->Attributes = token->Groups[i].Attributes;
            memcpy((uint8_t *)buf + at, token->Groups[i].Sid, len);
            at += len;
        }
        return STATUS_SUCCESS;
    }

    case TokenPrivileges: {
        needed = sizeof(uint32_t) + token->PrivilegeCount * sizeof(LUID_AND_ATTRIBUTES);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(uint32_t *)buf = token->PrivilegeCount;
        memcpy((uint8_t *)buf + sizeof(uint32_t), token->Privileges,
               token->PrivilegeCount * sizeof(LUID_AND_ATTRIBUTES));
        return STATUS_SUCCESS;
    }

    case TokenDefaultDacl: {
        uint32_t len = token->DefaultDacl ? token->DefaultDacl->AclSize : 0;

        needed = (uint32_t)sizeof(ACL *) + len;
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(uint64_t *)buf = len ? base + sizeof(ACL *) : 0;
        if (len)
            memcpy((uint8_t *)buf + sizeof(ACL *), token->DefaultDacl, len);
        return STATUS_SUCCESS;
    }

    case TokenTypeInfo: {
        needed = sizeof(TOKEN_TYPE);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(TOKEN_TYPE *)buf = token->TokenType;
        return STATUS_SUCCESS;
    }

    case TokenImpersonationLevelInfo: {
        needed = sizeof(SECURITY_IMPERSONATION_LEVEL);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(SECURITY_IMPERSONATION_LEVEL *)buf = token->ImpersonationLevel;
        return STATUS_SUCCESS;
    }

    case TokenStatistics: {
        /* Return TokenId, AuthenticationId, ModifiedId, GroupCount, PrivilegeCount */
        needed = 3 * sizeof(LUID) + 2 * sizeof(uint32_t);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        {
            uint8_t *p = (uint8_t *)buf;
            memcpy(p, &token->TokenId, sizeof(LUID)); p += sizeof(LUID);
            memcpy(p, &token->AuthenticationId, sizeof(LUID)); p += sizeof(LUID);
            memcpy(p, &token->ModifiedId, sizeof(LUID)); p += sizeof(LUID);
            *(uint32_t *)p = token->GroupCount; p += sizeof(uint32_t);
            *(uint32_t *)p = token->PrivilegeCount;
        }
        return STATUS_SUCCESS;
    }

    case TokenElevationTypeInfo: {
        needed = sizeof(TOKEN_ELEVATION_TYPE);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(TOKEN_ELEVATION_TYPE *)buf = token->ElevationType;
        return STATUS_SUCCESS;
    }

    case TokenLinkedToken: {
        needed = sizeof(LUID);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(LUID *)buf = token->LinkedTokenId;
        return STATUS_SUCCESS;
    }

    case TokenIsElevatedInfo: {
        needed = sizeof(uint32_t);
        if (ret_len) *ret_len = needed;
        if (!buf || buf_len < needed) return STATUS_BUFFER_TOO_SMALL;
        *(uint32_t *)buf = token->IsElevated;
        return STATUS_SUCCESS;
    }

    default:
        return STATUS_INVALID_INFO_CLASS;
    }
}
