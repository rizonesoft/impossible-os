/* ============================================================================
 * ahci_error.c -- What the registry says of each port: its drive, its error counts
 *
 * A change to the registry calls whoever watches the key, which is work for a thread.
 * The interrupt that sees a drive come or go only counts it in the port. Each second
 * the system's worker thread compares every port with what the registry last took, and
 * writes what differs. It notes it as told when all of it has been written, so what
 * fails in one run is written by the next.
 * ============================================================================ */

#include "kernel/drivers/ahci_internal.h"
#include "kernel/sched/kworker.h"
#include "libc/string.h"
#include "registry.h"

static struct ahci_told s_told[AHCI_MAX_PORTS];

/* What is told of a port: one state of it. (The port itself is too large for a stack.) */
struct port_state {
    int port_num, active, atapi;
    uint32_t changes;
    uint64_t bytes;
    char model[sizeof(((struct ahci_port *)0)->model)];
    char serial[sizeof(((struct ahci_port *)0)->serial)];
    struct ahci_error_counters errors;
};

static long open_port_key(const struct port_state *port, const char *name, HKEY *key)
{
    char path[48];

    snprintf(path, sizeof(path), "HARDWARE\\AHCI\\Port%d\\%s", port->port_num, name);
    return RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, (char *)0, 0, KEY_ALL_ACCESS, (void *)0, key, (uint32_t *)0);
}

static long write_drive(const struct port_state *port)
{
    HKEY key;
    long rc = open_port_key(port, "HotPlug", &key);

    if (rc != 0)
        return rc;
    if (port->active) {
        rc = RegSetString(key, "Model", port->model);
        if (rc == 0)
            rc = RegSetString(key, "Serial", port->serial);
        if (rc == 0)
            rc = RegSetDword(key, "SizeMB", (uint32_t)(port->bytes >> 20));
        if (rc == 0)
            rc = RegSetString(key, "Type", port->atapi ? "ATAPI" : "SATA");
    }
    if (rc == 0)
        rc = RegSetString(key, "Event", port->active ? "Inserted" : "Removed");
    RegCloseKey(key);
    return rc;
}

static long write_errors(const struct port_state *port)
{
    HKEY key;
    long rc = open_port_key(port, "Errors", &key);

    if (rc != 0)
        return rc;
    rc = RegSetDword(key, "FatalErrors", port->errors.fatal_errors);
    if (rc == 0)
        rc = RegSetDword(key, "NonfatalErrors", port->errors.nonfatal_errors);
    if (rc == 0)
        rc = RegSetDword(key, "CrcErrors", port->errors.crc_errors);
    if (rc == 0)
        rc = RegSetDword(key, "LinkResets", port->errors.link_resets);
    if (rc == 0)
        rc = RegSetDword(key, "CmdFailures", port->errors.cmd_failures);
    RegCloseKey(key);
    return rc;
}

/* Bring the registry level with one port, in use or not. One caller at a time: a thread. */
void ahci_tell_port(const struct ahci_port *port, struct ahci_told *told)
{
    struct port_state now;
    uint64_t flags;

    /* The interrupt that changes the port runs on this CPU: this is one state of it. */
    flags = local_irq_save();
    now.port_num = (int)port->port_num;
    now.active = port->active;
    now.atapi = port->is_atapi;
    now.changes = port->changes;
    now.bytes = port->sectors * port->sector_size;
    __builtin_memcpy(now.model, port->model, sizeof(now.model));
    __builtin_memcpy(now.serial, port->serial, sizeof(now.serial));
    now.errors = port->errors;
    local_irq_restore(flags);

    if (now.changes != told->changes && write_drive(&now) == 0)
        told->changes = now.changes;
    if ((!told->counted || __builtin_memcmp(&now.errors, &told->errors, sizeof(now.errors)) != 0) &&
        write_errors(&now) == 0) {
        told->errors = now.errors;
        told->counted = 1;
    }
}

static void tell_ports(void *ctx)
{
    int i;

    (void)ctx;
    for (i = 0; i < num_ports_total; i++)
        ahci_tell_port(&ports[i], &s_told[i]);
}

void ahci_start_registry_jobs(void)
{
    if (initialized && kworker_register(tell_ports, (void *)0, 1000u) < 0)
        klog(LOG_WARN, "ahci", "no room among the periodic jobs: the registry is not told of the ports");
}
