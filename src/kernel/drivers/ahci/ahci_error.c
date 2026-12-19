/* ============================================================================
 * ahci_error.c -- AHCI error counter flush to Registry
 * ============================================================================ */

#include "kernel/drivers/ahci_internal.h"
#include "registry.h"
#include "libc/string.h"
#include "kernel/sched/kworker.h"

/* Open HKLM\HARDWARE\AHCI\Port<n>\<name>. A thread; the caller closes the key. */
long ahci_open_port_key(const struct ahci_port *port, const char *name, HKEY *key)
{
    char path[48];

    snprintf(path, sizeof(path), "HARDWARE\\AHCI\\Port%d\\%s", (int)port->port_num, name);
    return RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, (char *)0, 0, KEY_ALL_ACCESS, (void *)0, key, (uint32_t *)0);
}

/* The key is opened for each write: one that could not be opened, or has been deleted,
 * is there again the next time. */
void ahci_write_port_errors(const struct ahci_port *port)
{
    HKEY key;

    if (ahci_open_port_key(port, "Errors", &key) != 0)
        return;
    RegSetDword(key, "FatalErrors", port->errors.fatal_errors);
    RegSetDword(key, "NonfatalErrors", port->errors.nonfatal_errors);
    RegSetDword(key, "CrcErrors", port->errors.crc_errors);
    RegSetDword(key, "LinkResets", port->errors.link_resets);
    RegSetDword(key, "CmdFailures", port->errors.cmd_failures);
    RegCloseKey(key);
}

static void ahci_flush_error_counters(void *ctx)
{
    int i;

    (void)ctx;
    for (i = 0; i < num_ports_total; i++)
        if (ports[i].active)
            ahci_write_port_errors(&ports[i]);
}

static void ahci_write_hotplug(void *ctx)
{
    (void)ctx;
    ahci_hotplug_write_pending();
}

/* What AHCI writes to the registry is work of the system's worker thread, which runs
 * with a desktop and without one. */
void ahci_start_registry_jobs(void)
{
    if (!initialized)
        return;
    if (kworker_register(ahci_write_hotplug, (void *)0, 1000u) < 0 ||
        kworker_register(ahci_flush_error_counters, (void *)0, 4000u) < 0)
        klog(LOG_WARN, "ahci", "no room among the periodic jobs: port changes or error counts stay unwritten");
}
