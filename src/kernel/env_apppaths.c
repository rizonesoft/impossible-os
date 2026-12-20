/* ============================================================================
 * env_apppaths.c -- App Paths registry-based executable lookup (TODO-22 s17)
 *
 * See include/kernel/env_apppaths.h for the contract and security posture.
 * Arch-neutral: depends only on env (elevation gate) + registry; no
 * gdt/idt/msr/cpuid. Post-Phase-3 code (no POST16). Holds no locks and does no
 * allocation: all state lives in caller buffers and the registry. An entry's two
 * values (default + "Path") are written in one registry step and read in one.
 * ============================================================================ */

#include "kernel/env_apppaths.h"
#include "kernel/env.h"        /* env_is_secure_context */
#include "registry.h"

/* Longest subkey path this module assembles: base + '\\' + name + ".exe" + NUL.
 * APP_PATHS_BASE is 51 chars; APP_PATHS_NAME_MAX is 255; 51+1+255+4+1 = 312. */
#define APP_PATHS_SUBKEY_MAX  320u

static uint32_t ap_strlen(const char *s)
{
    uint32_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* Build "SOFTWARE\...\App Paths\{name}" into `out` (size APP_PATHS_SUBKEY_MAX),
 * appending ".exe" when `name` carries no '.'. Rejects an empty / over-long name
 * or one containing a path separator (a single subkey component only -- anything
 * with '\' or '/' would traverse out of the App Paths container). Returns
 * ERROR_SUCCESS or ERROR_INVALID_PARAMETER. */
static long ap_build_subkey(const char *name, char *out, uint32_t out_size)
{
    uint32_t nlen = 0;
    int has_dot = 0;
    uint32_t blen, need, o, i;
    const char *base = APP_PATHS_BASE;

    if (!name || !out)
        return ERROR_INVALID_PARAMETER;

    for (const char *p = name; *p; ++p) {
        char c = *p;
        if (c == '\\' || c == '/')
            return ERROR_INVALID_PARAMETER;
        if (c == '.')
            has_dot = 1;
        nlen++;
        if (nlen > APP_PATHS_NAME_MAX)
            return ERROR_INVALID_PARAMETER;
    }
    if (nlen == 0)
        return ERROR_INVALID_PARAMETER;

    /* The FINAL subkey component ("{name}" or "{name}.exe") must satisfy the
     * registry's per-component limit. A dotless name whose ".exe"-appended form
     * would exceed it is rejected here rather than failing opaquely (or being
     * silently truncated to the wrong key) inside RegCreateKeyEx/RegOpenKeyEx --
     * so a dotless name is effectively capped at REG_MAX_KEY_NAME - 4. */
    if (nlen + (has_dot ? 0u : 4u) > (uint32_t)REG_MAX_KEY_NAME)
        return ERROR_INVALID_PARAMETER;

    blen = ap_strlen(base);
    need = blen + 1u + nlen + (has_dot ? 0u : 4u) + 1u;   /* base '\' name [.exe] NUL */
    if (need > out_size)
        return ERROR_INVALID_PARAMETER;

    o = 0;
    for (i = 0; i < blen; ++i)
        out[o++] = base[i];
    out[o++] = '\\';
    for (i = 0; i < nlen; ++i)
        out[o++] = name[i];
    if (!has_dot) {
        out[o++] = '.';
        out[o++] = 'e';
        out[o++] = 'x';
        out[o++] = 'e';
    }
    out[o] = '\0';
    return ERROR_SUCCESS;
}

/* One string of an entry into `out`, with its NUL; with no room, only its size. */
static reg_get_t ap_get(const char *value_name, char *out, uint32_t out_size)
{
    return (reg_get_t){ .name = value_name, .flags = RRF_RT_STRING, .data = out_size ? out : (char *)0,
                        .size = out ? out_size : 0u, .rc = ERROR_FILE_NOT_FOUND };
}

/* How reading it went: a size with nothing given is ERROR_MORE_DATA. */
static long ap_got(const reg_get_t *g, uint32_t *needed)
{
    *needed = g->rc == ERROR_SUCCESS || g->rc == ERROR_MORE_DATA ? g->size : 0u;
    return g->rc == ERROR_SUCCESS && !g->data ? ERROR_MORE_DATA : g->rc;
}

long app_paths_lookup(struct task *caller, const char *name,
                      char *out_path, uint32_t out_path_size,
                      uint32_t *out_path_needed,
                      char *out_additional, uint32_t out_add_size,
                      uint32_t *out_add_needed)
{
    char subkey[APP_PATHS_SUBKEY_MAX];
    HKEY roots[2];
    int nroots, i, hklm_only, found;
    long rc;

    if (out_path_needed)
        *out_path_needed = 0;
    if (out_add_needed)
        *out_add_needed = 0;

    rc = ap_build_subkey(name, subkey, sizeof subkey);
    if (rc != ERROR_SUCCESS)
        return rc;

    /* Root precedence bound to caller elevation. A NULL caller has no identity to
     * trust, so it fails closed to HKLM-only alongside genuinely elevated callers
     * (env_is_secure_context(NULL) returns 0, hence the explicit NULL test). A
     * normal <= Medium caller gets the Windows HKCU-first order. */
    hklm_only = (caller == (struct task *)0) || env_is_secure_context(caller);
    if (hklm_only) {
        roots[0] = HKEY_LOCAL_MACHINE;
        nroots = 1;
    } else {
        roots[0] = HKEY_CURRENT_USER;
        roots[1] = HKEY_LOCAL_MACHINE;
        nroots = 2;
    }

    for (i = 0; i < nroots; ++i) {
        /* Both in one hold: the Path is the one registered with this executable. */
        reg_get_t entry[2] = { ap_get((const char *)0, out_path, out_path_size),
                               ap_get("Path", out_additional, out_add_size) };
        uint32_t need, anp;
        long arc;

        /* Nobody asked for the Path: one value is looked up. */
        rc = reg_get_values(roots[i], subkey, entry, out_additional || out_add_needed ? 2u : 1u);
        if (rc == ERROR_SUCCESS)
            rc = ap_got(&entry[0], &need);
        else
            need = 0;
        arc = ap_got(&entry[1], &anp);
        /* The entry that has an executable gives its Path, whether or not either fits:
         * the two results do not depend on each other. */
        found = rc == ERROR_SUCCESS || rc == ERROR_MORE_DATA;
        if (out_additional && out_add_size > 0 && (!found || arc != ERROR_SUCCESS))
            out_additional[0] = '\0';
        if (rc == ERROR_FILE_NOT_FOUND)
            continue;                         /* not in this root -- try next */

        /* Found, or a hard result (MORE_DATA / ACCESS_DENIED / ...). A present
         * entry that will not fit, or an inaccessible one, is returned as-is --
         * never downgraded to a lower-precedence root or to not-found. */
        if (out_path_needed)
            *out_path_needed = need;
        if (found && out_add_needed)
            *out_add_needed = anp;
        return rc;
    }

    return ERROR_FILE_NOT_FOUND;
}

long app_paths_register(struct task *caller, HKEY root, const char *name,
                        const char *full_path, const char *additional_path)
{
    char subkey[APP_PATHS_SUBKEY_MAX];
    long rc;

    if (!full_path)
        return ERROR_INVALID_PARAMETER;
    if (root != HKEY_LOCAL_MACHINE && root != HKEY_CURRENT_USER)
        return ERROR_INVALID_PARAMETER;

    rc = ap_build_subkey(name, subkey, sizeof subkey);
    if (rc != ERROR_SUCCESS)
        return rc;

    /* Machine-wide (HKLM) registration requires a PROVEN elevated caller; this is
     * the API-level authorization boundary until registry DACL enforcement lands
     * (reg_check_access is currently always-grant, and predefined roots carry
     * implicit full access, so nothing below this gate would refuse the write).
     * env_is_proven_elevated (NOT env_is_secure_context) is the authorization
     * predicate: it requires the token's authoritative IsElevated flag AND a
     * High+ integrity level, denying a NULL, identity-less, malformed-token,
     * IsElevated-clear, or below-High caller -- a fail-closed authorization gate,
     * so an inconsistent token cannot be authorized to write machine-wide state. */
    if (root == HKEY_LOCAL_MACHINE && !env_is_proven_elevated(caller))
        return ERROR_ACCESS_DENIED;

    /* One step, so no lookup meets this executable with another's Path. With none
     * given the old one goes: a repair must not retain a stale search directory. */
    {
        const reg_put_t entry[] = {
            reg_put_string((const char *)0 /* default value */, full_path),
            reg_put_string("Path", additional_path),
        };

        return reg_put_values(root, subkey, entry, 2u);
    }
}
