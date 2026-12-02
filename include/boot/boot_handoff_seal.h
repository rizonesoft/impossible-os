/* ============================================================================
 * boot_handoff_seal.h -- pure shared helpers for boot_info v26 body sealing
 *                        and ACPI SPCR I/O register layout validation.
 *
 * Header-only with standard C11 built-in integer types (no UEFI or kernel
 * typedefs) so src/boot/uefi/bootx64.c and SUITE=boot unit tests execute
 * the exact same production logic.
 * ============================================================================ */

#ifndef BOOT_HANDOFF_SEAL_H
#define BOOT_HANDOFF_SEAL_H

/* Bitwise Castagnoli CRC-32C (reflected polynomial 0x82F63B78).
 * Produces the identical digest to kernel kcrc32c() / kcrc32c_cont()
 * (src/kernel/kchecksum.c) without needing a lookup table pre-EBS. */
static inline unsigned int boot_handoff_crc32c_bitwise(const unsigned char *data,
                                                       unsigned long len)
{
    unsigned int crc = 0xFFFFFFFFu;
    unsigned long i;
    int b;

    if (!data)
        return 0u;

    for (i = 0u; i < len; i++) {
        crc ^= (unsigned int)data[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Seal a boot_info buffer in place: zero the 4-byte body_crc32c slot at
 * crc_offset and the 4-byte _body_crc_pad slot at pad_offset, compute the
 * Castagnoli CRC-32C over all total_len bytes, and store the little-endian
 * 32-bit digest at crc_offset. Returns the computed digest (0 if bounds are
 * invalid). */
static inline unsigned int boot_handoff_seal_bytes(unsigned char *buf,
                                                   unsigned long total_len,
                                                   unsigned long crc_offset,
                                                   unsigned long pad_offset)
{
    unsigned int crc;

    if (!buf || total_len < 8u ||
        crc_offset > total_len - 4u ||
        pad_offset > total_len - 4u)
        return 0u;

    buf[crc_offset + 0u] = 0u;
    buf[crc_offset + 1u] = 0u;
    buf[crc_offset + 2u] = 0u;
    buf[crc_offset + 3u] = 0u;
    buf[pad_offset + 0u] = 0u;
    buf[pad_offset + 1u] = 0u;
    buf[pad_offset + 2u] = 0u;
    buf[pad_offset + 3u] = 0u;

    crc = boot_handoff_crc32c_bitwise(buf, total_len);

    buf[crc_offset + 0u] = (unsigned char)(crc & 0xFFu);
    buf[crc_offset + 1u] = (unsigned char)((crc >> 8) & 0xFFu);
    buf[crc_offset + 2u] = (unsigned char)((crc >> 16) & 0xFFu);
    buf[crc_offset + 3u] = (unsigned char)((crc >> 24) & 0xFFu);
    return crc;
}

/* Validate an ACPI SPCR Generic Address Structure for 16550 byte-addressed
 * I/O-port UART access before the bootloader issues any outb().
 *
 * Requires:
 *   - System I/O address space (addr_space == 1)
 *   - Byte register layout at bit offset 0:
 *       bit_offset == 0,
 *       bit_width == 8 (or 0 = legacy unspecified),
 *       access_size == 1 (Byte) or 0 (legacy undefined -> byte for 8-bit I/O)
 *   - Base address in [1 .. 0xFFF8] (8-port register block stays in 16-bit I/O)
 *   - Below 0x1000: only canonical ISA COM1..COM4 (0x3F8, 0x2F8, 0x3E8, 0x2E8)
 *     so fixed legacy hardware (motherboard ISA < 0x100, ATA 0x1F0/0x170,
 *     VGA, PCI CONFIG_ADDRESS 0x0CF8) is never probed
 *   - At or above 0x1000: 8-byte aligned PCI/SuperIO I/O base.
 *
 * Returns 1 if safe and compatible with 8-bit inb/outb 16550 access, 0 otherwise. */
static inline int boot_spcr_io_layout_ok(unsigned char addr_space,
                                         unsigned char bit_width,
                                         unsigned char bit_offset,
                                         unsigned char access_size,
                                         unsigned long long base_addr)
{
    unsigned short port;

    if (addr_space != 1u)
        return 0;
    if (bit_offset != 0u)
        return 0;
    if (bit_width != 8u && bit_width != 0u)
        return 0;
    if (access_size != 0u && access_size != 1u)
        return 0;
    if (base_addr == 0ULL || base_addr > 0xFFF8ULL)
        return 0;

    port = (unsigned short)base_addr;
    if (port < 0x1000u) {
        return (port == 0x03F8u || port == 0x02F8u ||
                port == 0x03E8u || port == 0x02E8u) ? 1 : 0;
    }
    return ((port & 7u) == 0u) ? 1 : 0;
}

/* SPCR interface types the loader drives with 8-bit inb/outb: full 16550 (0),
 * 16450 subset (1), and the 16550 described by its Generic Address Structure
 * (0x12, ACPI_DBG2_16550_WITH_GAS); the layout check decides whether that GAS
 * describes registers the driver can actually reach. */
static inline int boot_spcr_type_ok(unsigned char interface_type)
{
    return interface_type == 0u || interface_type == 1u || interface_type == 0x12u;
}

/* Full SPCR entry acceptance check (interface_type + GAS I/O layout).
 * Returns 1 if the entry is a compatible 16550 byte-addressed I/O UART. */
static inline int boot_spcr_entry_ok(unsigned char interface_type,
                                     unsigned char addr_space,
                                     unsigned char bit_width,
                                     unsigned char bit_offset,
                                     unsigned char access_size,
                                     unsigned long long base_addr)
{
    return boot_spcr_type_ok(interface_type) &&
           boot_spcr_io_layout_ok(addr_space, bit_width, bit_offset,
                                  access_size, base_addr);
}

/* What a firmware SPCR table (signature and checksum already verified) tells
 * the serial fallback. One rule, no extent arithmetic: firmware that names an
 * I/O-space console the loader cannot drive (truncated, an unknown type, a
 * register layout wider than a byte, an unsafe port) may have put it on any
 * legacy COM window, so the loader probes no legacy port at all and reports
 * the console EXCLUDED. Only a table that proves its console is outside
 * System I/O space leaves COM1/COM2 probing alone. */
enum boot_spcr_verdict {
    BOOT_SPCR_ABSENT        = 0,  /* no table: probe COM1, then COM2 */
    BOOT_SPCR_USABLE        = 1,  /* drive the named I/O port */
    BOOT_SPCR_BLOCKS_LEGACY = 2,  /* unusable I/O-space (or unknown-space) console: probe nothing */
    BOOT_SPCR_NOT_IO        = 3,  /* console outside System I/O: legacy probing unaffected */
};

/* Classify a raw SPCR table of table_length bytes. No byte at or past
 * table_length is read: the address-space byte (40) only when length >= 41,
 * the rest of the GAS (41..51) and the baud byte (58) only when length >= 60.
 * *out_base receives the GAS base address whenever the table holds bytes
 * 44..51 (length >= 52), whatever the verdict (for the diagnostic line), else 0. */
static inline int boot_spcr_check_table(const unsigned char *table,
                                        unsigned int table_length,
                                        unsigned long long *out_base)
{
    unsigned long long base_addr = 0ULL;
    unsigned int b;

    if (out_base)
        *out_base = 0ULL;
    if (!table)
        return BOOT_SPCR_ABSENT;
    if (table_length >= 52u) {
        for (b = 0u; b < 8u; b++)
            base_addr |= (unsigned long long)table[44u + b] << (b * 8u);
        if (out_base)
            *out_base = base_addr;   /* for the diagnostic, whatever the verdict */
    }
    if (table_length < 41u)
        return BOOT_SPCR_BLOCKS_LEGACY;
    if (table[40] != 1u)
        return BOOT_SPCR_NOT_IO;
    if (table_length < 60u)
        return BOOT_SPCR_BLOCKS_LEGACY;

    return boot_spcr_entry_ok(table[36], table[40], table[41], table[42],
                              table[43], base_addr)
               ? BOOT_SPCR_USABLE : BOOT_SPCR_BLOCKS_LEGACY;
}

typedef int (*boot_serial_probe_fn)(void *ctx, unsigned short port);

/* The UART input clock an SPCR table declares (ACPI SPCR revision 3+:
 * UartClkFreq, 4 bytes at offset 88), or the standard 16550 1.8432 MHz when
 * the table is older, too short, or reports 0 ("not provided"). */
#define BOOT_SPCR_STD_UART_CLOCK 1843200u
static inline unsigned int boot_spcr_uart_clock(const unsigned char *table, unsigned int len)
{
    unsigned int clk;
    if (!table || len < 92u || table[8] < 3u)
        return BOOT_SPCR_STD_UART_CLOCK;
    clk = (unsigned int)table[88] | ((unsigned int)table[89] << 8) |
          ((unsigned int)table[90] << 16) | ((unsigned int)table[91] << 24);
    return clk ? clk : BOOT_SPCR_STD_UART_CLOCK;
}

/* The 16550 divisor latch value for `baud` from input clock `clk`
 * (clk / (16 * baud)), clamped to 1..0xFFFF; 0 for baud 0 (keep the
 * firmware's divisor). */
static inline unsigned int boot_uart_divisor(unsigned int clk, unsigned int baud)
{
    unsigned long long d;
    if (baud == 0u)
        return 0u;
    d = (unsigned long long)clk / (16ULL * (unsigned long long)baud);
    if (d == 0ULL)
        return 1u;
    return d > 0xFFFFULL ? 0xFFFFu : (unsigned int)d;
}

/* Select a legacy fallback COM port (COM1 0x3F8, then COM2 0x2F8). When the
 * SPCR verdict blocks legacy probing, probe_fn is never called and 0 is
 * returned. Returns the selected port or 0 if none. */
static inline unsigned short boot_serial_select_fallback_port(
    int spcr_verdict,
    boot_serial_probe_fn probe_fn,
    void *ctx)
{
    static const unsigned short candidates[2] = { 0x03F8u, 0x02F8u };
    unsigned int i;

    if (!probe_fn || spcr_verdict == BOOT_SPCR_BLOCKS_LEGACY)
        return 0u;
    for (i = 0u; i < 2u; i++) {
        if (probe_fn(ctx, candidates[i]))
            return candidates[i];
    }
    return 0u;
}

#endif /* BOOT_HANDOFF_SEAL_H */
