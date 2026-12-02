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

/* Compute a conservative I/O-port extent (in bytes) for a rejected ACPI SPCR
 * System I/O entry covering 8 registers at the advertised register stride.
 * Returns 0 when the extent cannot be bounded safely (unsupported interface
 * type, unknown access_size > 4, or stride > 8), which tells the fallback
 * selector to suppress ambiguous System I/O probes conservatively. */
static inline unsigned long long boot_spcr_rejected_io_span(
    unsigned char interface_type,
    unsigned char bit_width,
    unsigned char bit_offset,
    unsigned char access_size)
{
    unsigned long long access_bytes = 1ULL;
    unsigned long long width_bytes = 1ULL;
    unsigned long long stride;

    if (interface_type != 0u && interface_type != 1u)
        return 0ULL;

    switch (access_size) {
    case 0u:
        access_bytes = (bit_width == 0u) ? 1ULL : (((unsigned long long)bit_width + 7ULL) / 8ULL);
        break;
    case 1u: access_bytes = 1ULL; break;
    case 2u: access_bytes = 2ULL; break;
    case 3u: access_bytes = 4ULL; break;
    case 4u: access_bytes = 8ULL; break;
    default: return 0ULL; /* unknown access size */
    }

    if (bit_width != 0u || bit_offset != 0u) {
        unsigned long long end_bit = (unsigned long long)bit_offset +
                                     (unsigned long long)(bit_width ? bit_width : 8u);
        width_bytes = (end_bit + 7ULL) / 8ULL;
    }

    stride = (access_bytes > width_bytes) ? access_bytes : width_bytes;
    if (stride == 0ULL || stride > 8ULL)
        return 0ULL;
    return 8ULL * stride;
}

/* Full SPCR entry acceptance check (interface_type + GAS I/O layout).
 * Returns 1 if the entry is a compatible 16550 byte-addressed I/O UART.
 * Returns 0 on rejection and writes the conservative I/O exclusion span into
 * *out_reject_span (0 = unbounded/unknown, suppressing ambiguous I/O probes). */
static inline int boot_spcr_entry_ok(unsigned char interface_type,
                                     unsigned char addr_space,
                                     unsigned char bit_width,
                                     unsigned char bit_offset,
                                     unsigned char access_size,
                                     unsigned long long base_addr,
                                     unsigned long long *out_reject_span)
{
    if (out_reject_span)
        *out_reject_span = 0ULL;

    if ((interface_type == 0u || interface_type == 1u) &&
        boot_spcr_io_layout_ok(addr_space, bit_width, bit_offset,
                               access_size, base_addr))
        return 1;

    if (out_reject_span) {
        *out_reject_span = boot_spcr_rejected_io_span(
            interface_type, bit_width, bit_offset, access_size);
    }
    return 0;
}

/* Complete raw-buffer SPCR table-length + entry check used by serial_spcr_probe().
 * Checks table != NULL and table_length >= 52 BEFORE reading ANY byte at
 * offsets 36..51 (interface_type at 36, GAS at 40..51), so a checksum-valid
 * short table ending at an unmapped page boundary can never overread at any
 * optimization level.
 *   - table_length < 52: GAS is absent; *out_skipped = 0, returns 0.
 *   - 52 <= table_length < 60: GAS is complete, baud_rate (byte 58) missing;
 *     rejects for console use, sets *out_skipped = 1, *out_addr_space,
 *     *out_base_addr, and *out_reject_span so fallback skips the I/O range.
 *   - table_length >= 60: delegates to boot_spcr_entry_ok(); on rejection sets
 *     *out_skipped = 1 and outputs the GAS exclusion fields. Returns 1 only
 *     when accepted. */
static inline int boot_spcr_check_table(const unsigned char *table,
                                        unsigned int table_length,
                                        unsigned char *out_addr_space,
                                        unsigned long long *out_base_addr,
                                        unsigned char *out_skipped,
                                        unsigned long long *out_reject_span)
{
    unsigned char interface_type;
    unsigned char addr_space;
    unsigned char bit_width;
    unsigned char bit_offset;
    unsigned char access_size;
    unsigned long long base_addr;
    unsigned int b;

    if (out_addr_space)
        *out_addr_space = 0u;
    if (out_base_addr)
        *out_base_addr = 0ULL;
    if (out_skipped)
        *out_skipped = 0u;
    if (out_reject_span)
        *out_reject_span = 0ULL;

    if (!table || table_length < 52u)
        return 0;

    interface_type = table[36];
    addr_space     = table[40];
    bit_width      = table[41];
    bit_offset     = table[42];
    access_size    = table[43];
    base_addr      = 0ULL;
    for (b = 0u; b < 8u; b++)
        base_addr |= (unsigned long long)table[44u + b] << (b * 8u);

    if (out_addr_space)
        *out_addr_space = addr_space;
    if (out_base_addr)
        *out_base_addr = base_addr;

    if (table_length < 60u) {
        if (out_skipped)
            *out_skipped = 1u;
        if (out_reject_span)
            *out_reject_span = boot_spcr_rejected_io_span(
                interface_type, bit_width, bit_offset, access_size);
        return 0;
    }

    if (boot_spcr_entry_ok(interface_type, addr_space, bit_width, bit_offset,
                           access_size, base_addr, out_reject_span))
        return 1;

    if (out_skipped)
        *out_skipped = 1u;
    return 0;
}

/* Return 1 if a legacy fallback COM candidate [candidate_port .. candidate_port+7]
 * overlaps a rejected System I/O SPCR register block [spcr_base .. spcr_base+spcr_span-1]
 * (or if spcr_span == 0, meaning the rejected System I/O device extent is unknown
 * and fallback I/O probing must be suppressed conservatively). */
static inline int boot_spcr_fallback_port_overlaps(
    unsigned char spcr_skipped,
    unsigned char spcr_addr_space,
    unsigned long long spcr_base,
    unsigned long long spcr_span,
    unsigned short candidate_port)
{
    unsigned long long cand_lo;
    unsigned long long cand_hi;
    unsigned long long skip_hi;

    if (!spcr_skipped || spcr_addr_space != 1u)
        return 0;

    cand_lo = (unsigned long long)candidate_port;
    cand_hi = cand_lo + 7ULL;
    /* A rejected System I/O device starting strictly above [cand_lo..cand_hi]
     * cannot overlap this legacy COM window even when its extent is unknown. */
    if (spcr_base > cand_hi)
        return 0;
    if (spcr_span == 0ULL)
        return 1; /* base <= cand_hi with unknown extent: suppress conservatively */

    skip_hi = (spcr_span - 1ULL <= 0xFFFFULL - spcr_base)
                  ? (spcr_base + spcr_span - 1ULL)
                  : 0xFFFFULL;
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
    unsigned long long spcr_span,
    boot_serial_probe_fn probe_fn,
    void *ctx)
{
    static const unsigned short candidates[2] = { 0x03F8u, 0x02F8u };
    unsigned int i;

    if (!probe_fn)
        return 0u;

    for (i = 0u; i < 2u; i++) {
        if (boot_spcr_fallback_port_overlaps(spcr_skipped, spcr_addr_space,
                                             spcr_base, spcr_span,
                                             candidates[i]))
            continue;
        if (probe_fn(ctx, candidates[i]))
            return candidates[i];
    }
    return 0u;
}

#endif /* BOOT_HANDOFF_SEAL_H */
