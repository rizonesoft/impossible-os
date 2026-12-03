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

/* The verdict when the table walk returned no valid SPCR. A table that
 * carried the SPCR signature but failed its length, readability or checksum
 * check still names a console the loader can neither drive nor rule out, so
 * it blocks legacy COM probing exactly as an unusable valid table does; only
 * a firmware with no SPCR header at all leaves COM1/COM2 to the probe. */
static inline int boot_spcr_lookup_verdict(int saw_damaged_spcr)
{
    return saw_damaged_spcr ? BOOT_SPCR_BLOCKS_LEGACY : BOOT_SPCR_ABSENT;
}

/* One root-table entry in a lookup for a signature. `readable` is how many
 * bytes from the entry's address are mapped, counted up to the 36-byte SDT
 * header; `sig_matches` and `table_ok` (length in range, whole table mapped,
 * checksum good) are read only when the bytes they need are. A signature
 * whose four bytes read as the one sought makes the entry that table, so a
 * header or body that does not read is DAMAGED, never skipped as absent. */
enum boot_sdt_entry_verdict {
    BOOT_SDT_ENTRY_SKIP    = 0,  /* another table, or nothing readable to tell */
    BOOT_SDT_ENTRY_DAMAGED = 1,  /* the sought table, not usable */
    BOOT_SDT_ENTRY_MATCH   = 2   /* the sought table, usable */
};

static inline int boot_sdt_entry_verdict(unsigned int readable, int sig_matches, int table_ok)
{
    if (readable < 4u || !sig_matches)
        return BOOT_SDT_ENTRY_SKIP;
    if (readable < 36u || !table_ok)
        return BOOT_SDT_ENTRY_DAMAGED;
    return BOOT_SDT_ENTRY_MATCH;
}

/* Bytes from p, at most len, that can be read without a fault (the loader
 * asks its live page tables; a test supplies a fixture). */
typedef unsigned long (*boot_readable_prefix_fn)(void *ctx, const void *p, unsigned long len);

#define BOOT_SDT_HDR_LEN 36u
#define BOOT_SDT_MAX_LEN (1024u * 1024u)

/* The whole per-entry decision of an ACPI lookup for `sig` at table `t`:
 * the signature once its four bytes read, then a 36-byte header, a length
 * in [36, 1 MiB], every byte of that length readable, and a zero checksum. */
static inline int boot_sdt_entry_classify(const unsigned char *t, const char sig[4],
                                          boot_readable_prefix_fn readable, void *ctx)
{
    unsigned long avail = readable(ctx, t, BOOT_SDT_HDR_LEN);
    int sig_ok = avail >= 4u && t[0] == (unsigned char)sig[0] && t[1] == (unsigned char)sig[1] &&
                 t[2] == (unsigned char)sig[2] && t[3] == (unsigned char)sig[3];
    int table_ok = 0;

    if (sig_ok && avail >= BOOT_SDT_HDR_LEN) {
        unsigned int len = (unsigned int)t[4] | ((unsigned int)t[5] << 8) |
                           ((unsigned int)t[6] << 16) | ((unsigned int)t[7] << 24);
        if (len >= BOOT_SDT_HDR_LEN && len <= BOOT_SDT_MAX_LEN && readable(ctx, t, len) == len) {
            unsigned char sum = 0;
            unsigned int i;
            for (i = 0; i < len; i++)
                sum = (unsigned char)(sum + t[i]);
            table_ok = (sum == 0);
        }
    }
    return boot_sdt_entry_verdict((unsigned int)avail, sig_ok, table_ok);
}

/* Damaged candidates one lookup checksums before it gives up: a root that
 * names one damaged 1 MiB table many times would otherwise checksum it once
 * per reference (a 1 MiB XSDT holds 131,067 of them), before the first
 * serial line. A real root names a table once. */
#define BOOT_SDT_DAMAGED_MAX 4u

/* The root walk of an ACPI lookup for `sig` over `count` entries of
 * `entry_size` (4 or 8) bytes, each a table address: the first table that
 * classifies as a match, or NULL. *damaged is set when a damaged `sig` table
 * was passed over, and when BOOT_SDT_DAMAGED_MAX of them end the walk early,
 * so an unread later entry still suppresses legacy probing. */
static inline const unsigned char *boot_sdt_find(const unsigned char *entries, unsigned long count,
                                                 unsigned int entry_size, const char sig[4],
                                                 boot_readable_prefix_fn readable, void *ctx,
                                                 int *damaged)
{
    unsigned int seen_damaged = 0u;
    unsigned long i;

    for (i = 0; i < count; i++) {
        unsigned long long addr = 0;
        unsigned int b;
        int v;

        for (b = 0; b < entry_size; b++)
            addr |= (unsigned long long)entries[i * entry_size + b] << (b * 8u);
        if (addr == 0)
            continue;
        v = boot_sdt_entry_classify((const unsigned char *)(unsigned long)addr, sig, readable, ctx);
        if (v == BOOT_SDT_ENTRY_MATCH)
            return (const unsigned char *)(unsigned long)addr;
        if (v == BOOT_SDT_ENTRY_DAMAGED) {
            if (damaged)
                *damaged = 1;
            if (++seen_damaged >= BOOT_SDT_DAMAGED_MAX)
                break;
        }
    }
    return (const unsigned char *)0;
}

typedef int (*boot_serial_probe_fn)(void *ctx, unsigned short port);

/* The UART input clock an SPCR table declares (ACPI SPCR revision 3+:
 * UartClkFreq, 4 bytes at offset 76, after the PCI segment at 75), or
 * BOOT_SPCR_UART_CLOCK_UNKNOWN when the table is older, shorter than 80 bytes
 * or reports 0 (indeterminate): no divisor can be derived for a UART the
 * firmware chose, which may be a 14.7456 MHz part that 1.8432 MHz arithmetic
 * would drive eight times too fast. The standard clock is for a UART found by
 * probing, with no table (a NULL table). */
#define BOOT_SPCR_STD_UART_CLOCK 1843200u
#define BOOT_SPCR_UART_CLOCK_UNKNOWN 0xFFFFFFFFu
#define BOOT_SPCR_UART_CLOCK_OFF 76u
#define BOOT_SPCR_PRECISE_BAUD_OFF 80u
static inline unsigned int boot_spcr_le32(const unsigned char *c)
{
    return (unsigned int)c[0] | ((unsigned int)c[1] << 8) |
           ((unsigned int)c[2] << 16) | ((unsigned int)c[3] << 24);
}
static inline unsigned int boot_spcr_uart_clock(const unsigned char *table, unsigned int len)
{
    unsigned int clk;
    if (!table)
        return BOOT_SPCR_STD_UART_CLOCK;
    if (len < BOOT_SPCR_UART_CLOCK_OFF + 4u || table[8] < 3u)
        return BOOT_SPCR_UART_CLOCK_UNKNOWN;
    clk = boot_spcr_le32(table + BOOT_SPCR_UART_CLOCK_OFF);
    return clk ? clk : BOOT_SPCR_UART_CLOCK_UNKNOWN;
}

/* The precise baud rate of an SPCR revision 4+ table (4 bytes at offset 80;
 * when non-zero it overrides the legacy baud code, which then reads 0), or 0
 * when the table is older, too short or leaves it 0. */
static inline unsigned int boot_spcr_precise_baud(const unsigned char *table, unsigned int len)
{
    if (!table || len < BOOT_SPCR_PRECISE_BAUD_OFF + 4u || table[8] < 4u)
        return 0u;
    return boot_spcr_le32(table + BOOT_SPCR_PRECISE_BAUD_OFF);
}

/* The 16550 divisor latch value for `baud` from input clock `clk`: of the
 * two divisors around clk / (16 * baud), the one whose rate is nearer the
 * requested baud (20 MHz at 115200: 11, 1.4% slow, not 10, 8.5% fast),
 * clamped to 1..0xFFFF; 0 for baud 0 or an unknown clock (keep the
 * firmware's divisor). */
static inline unsigned int boot_uart_divisor(unsigned int clk, unsigned int baud)
{
    unsigned long long unit, lo, hi, err_lo, err_hi;
    if (baud == 0u || clk == BOOT_SPCR_UART_CLOCK_UNKNOWN)
        return 0u;
    unit = 16ULL * (unsigned long long)baud;
    lo = (unsigned long long)clk / unit;
    hi = lo + 1ULL;
    if (lo == 0ULL)
        return 1u;
    /* |clk/(16 d) - baud| = |clk - d unit| / (16 d); compare the two by
     * cross-multiplying the denominators. */
    err_lo = (unsigned long long)clk - lo * unit;        /* lo * unit <= clk */
    err_hi = hi * unit - (unsigned long long)clk;        /* hi * unit >  clk */
    if (err_hi * lo < err_lo * hi)
        lo = hi;
    return lo > 0xFFFFULL ? 0xFFFFu : (unsigned int)lo;
}

/* Whether a byte may go to the UART now (THRE set). rd(ctx, reg) reads
 * register `reg` (5 = LSR). While the transmitter is believed dead (*dead) one
 * look is taken, so a dead UART costs a read a byte and a slow one that drains
 * later (300 baud with a full FIFO outlasts any spin budget) is used again;
 * otherwise up to `budget` looks, after which *dead is set. Flow control (the
 * SPCR flow-control byte) is not honoured yet: it is owned by the serial
 * driver roadmap's 16550 cleanup. */
/* The handoff's serial word: the configured UART's port whenever one is
 * configured, even after the loader's last transmit wait expired, because the
 * UART may drain before the trampoline writes; 0 when none is configured.
 * After an expired wait BOOT_HANDOFF_PORT_STALLED (byte 2 of the word, which
 * handoff.asm reads) asks the trampoline for one look before its first byte
 * instead of a whole budget, as the loader does; a byte that goes out clears
 * it. */
#define BOOT_HANDOFF_PORT_STALLED 0x10000u
static inline unsigned int boot_handoff_serial_port(int configured, int tx_timed_out,
                                                    unsigned short port)
{
    if (!configured)
        return 0u;
    return (unsigned int)port | (tx_timed_out ? BOOT_HANDOFF_PORT_STALLED : 0u);
}

#define BOOT_UART_LSR_THRE 0x20u
typedef unsigned int (*boot_uart_reg_read_fn)(void *ctx, unsigned int reg);
static inline int boot_uart_tx_gate(boot_uart_reg_read_fn rd, void *ctx, unsigned long budget,
                                    unsigned char *dead)
{
    unsigned long looks = *dead ? 1ul : budget;
    while (looks--) {
        if (rd(ctx, 5u) & BOOT_UART_LSR_THRE) {
            *dead = 0u;
            return 1;
        }
    }
    *dead = 1u;
    return 0;
}

/* The divisor to program for `baud` on a UART of clock `clk` whose divisor
 * latch reads `current`: 0 (keep the firmware's) for baud 0, or for an unknown
 * clock when the firmware has programmed a divisor; an unknown clock with an
 * unprogrammed (zero) latch falls back to the standard clock. */
static inline unsigned int boot_uart_pick_divisor(unsigned int clk, unsigned int baud,
                                                  unsigned int current)
{
    if (baud == 0u)
        return 0u;
    if (clk == BOOT_SPCR_UART_CLOCK_UNKNOWN)
        return current ? 0u : boot_uart_divisor(BOOT_SPCR_STD_UART_CLOCK, baud);
    return boot_uart_divisor(clk, baud);
}

/* The 16550 register writes that set a UART to 8N1 with FIFOs, interrupts off
 * and `divisor` (0 keeps the latch): LCR first, with DLAB clear, because a
 * firmware may leave DLAB set and offset 1 is then the divisor's high byte,
 * not IER. Fills off[] and val[] (at least 8 entries) and returns the count. */
#define BOOT_UART_LCR_8N1  0x03u
#define BOOT_UART_LCR_DLAB 0x80u
static inline unsigned int boot_uart_init_writes(unsigned int divisor, unsigned char *off,
                                                 unsigned char *val)
{
    unsigned int n = 0;
    off[n] = 3u; val[n++] = BOOT_UART_LCR_8N1;            /* DLAB clear */
    off[n] = 1u; val[n++] = 0x00u;                         /* IER: interrupts off */
    if (divisor != 0u) {
        off[n] = 3u; val[n++] = BOOT_UART_LCR_DLAB;
        off[n] = 0u; val[n++] = (unsigned char)(divisor & 0xFFu);
        off[n] = 1u; val[n++] = (unsigned char)((divisor >> 8) & 0xFFu);
        off[n] = 3u; val[n++] = BOOT_UART_LCR_8N1;        /* DLAB clear again */
    }
    off[n] = 2u; val[n++] = 0xC7u;                         /* FIFO on, cleared */
    off[n] = 4u; val[n++] = 0x0Bu;                         /* DTR, RTS, OUT2 */
    return n;
}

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
