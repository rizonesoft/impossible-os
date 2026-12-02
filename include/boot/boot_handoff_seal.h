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

/* Return 1 if a legacy fallback COM candidate [candidate_port .. candidate_port+7]
 * overlaps a System I/O SPCR register block [skipped_base .. skipped_base+7]
 * that boot_spcr_io_layout_ok() just rejected (e.g. COM1 advertised with
 * non-byte DWord access). Prevents the fallback probe from issuing prohibited
 * byte outb() writes to a UART whose GAS layout was explicitly refused. */
static inline int boot_spcr_fallback_port_overlaps(
    unsigned char spcr_skipped,
    unsigned char spcr_addr_space,
    unsigned long long spcr_base,
    unsigned short candidate_port)
{
    unsigned long long cand_lo;
    unsigned long long cand_hi;
    unsigned long long skip_hi;

    if (!spcr_skipped || spcr_addr_space != 1u || spcr_base > 0xFFFFULL)
        return 0;

    cand_lo = (unsigned long long)candidate_port;
    cand_hi = cand_lo + 7ULL;
    skip_hi = spcr_base + 7ULL;
    return (cand_lo <= skip_hi && spcr_base <= cand_hi) ? 1 : 0;
}

typedef int (*boot_serial_probe_fn)(void *ctx, unsigned short port);

/* Select a legacy fallback COM port (COM1 0x3F8, then COM2 0x2F8), skipping
 * any candidate whose 8-port I/O window overlaps a rejected System I/O SPCR
 * entry before invoking probe_fn. Returns the selected port or 0 if none. */
static inline unsigned short boot_serial_select_fallback_port(
    unsigned char spcr_skipped,
    unsigned char spcr_addr_space,
    unsigned long long spcr_base,
    boot_serial_probe_fn probe_fn,
    void *ctx)
{
    static const unsigned short candidates[2] = { 0x03F8u, 0x02F8u };
    unsigned int i;

    if (!probe_fn)
        return 0u;

    for (i = 0u; i < 2u; i++) {
        if (boot_spcr_fallback_port_overlaps(spcr_skipped, spcr_addr_space,
                                             spcr_base, candidates[i]))
            continue;
        if (probe_fn(ctx, candidates[i]))
            return candidates[i];
    }
    return 0u;
}

#endif /* BOOT_HANDOFF_SEAL_H */
