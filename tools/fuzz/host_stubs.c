/* Host definitions of the kernel services a fuzzed parser calls.
 *
 * Only what a parser's validation path needs and nothing it could depend on
 * for correctness: klog prints nothing (its lock and serial I/O have no
 * bearing on the parse). A target that needs more adds it here, never a copy
 * of the parser.
 */
#include <stdarg.h>

#include "kernel/klog.h"
#include "registry.h"

void klog(log_level_t level, const char *subsystem, const char *fmt, ...)
{
    (void)level; (void)subsystem; (void)fmt;
}

/* nls_cp.c, which folds names, reads the machine's code pages from the registry. A host
 * has none, and no name is folded by them. */
long RegOpenKeyEx(HKEY key, const char *sub, uint32_t options, uint32_t access, HKEY *out)
{
    (void)key; (void)sub; (void)options; (void)access; (void)out;
    return -1;
}

long RegCreateKeyEx(HKEY key, const char *sub, uint32_t reserved, const char *cls, uint32_t options,
                    uint32_t access, void *security, HKEY *out, uint32_t *disposition)
{
    (void)key; (void)sub; (void)reserved; (void)cls; (void)options;
    (void)access; (void)security; (void)out; (void)disposition;
    return -1;
}

long RegCloseKey(HKEY key) { (void)key; return -1; }
long RegGetDword(HKEY key, const char *name, uint32_t *value) { (void)key; (void)name; (void)value; return -1; }
void reg_default_dword(HKEY key, const char *name, uint32_t value) { (void)key; (void)name; (void)value; }
