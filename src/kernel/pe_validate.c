/* ============================================================================
 * pe_validate.c -- PE32+ header and section-table validation
 *
 * Every check the loader makes on file bytes before it maps a page: the DOS,
 * PE, COFF and optional headers (pe_validate) and the image layout and each
 * section's virtual and raw ranges (pe_preflight). Kept apart from pe.c so it
 * builds with nothing but klog, which is what lets tools/fuzz run it on the
 * host under AddressSanitizer.
 * ============================================================================ */

#include "kernel/pe.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "kernel/le_bytes.h"

/* ---- Error strings ------------------------------------------------------ */

const char *pe_strerror(int err)
{
    switch (err) {
    case PE_OK:               return "ok";
    case PE_ERR_BAD_DOS:      return "bad DOS header";
    case PE_ERR_BAD_SIG:      return "bad PE signature";
    case PE_ERR_NOT_AMD64:    return "unsupported machine (not AMD64)";
    case PE_ERR_NOT_PE32PLUS: return "not PE32+ optional header";
    case PE_ERR_ALLOC:        return "memory allocation or address-space limit failed";
    case PE_ERR_BAD_LAYOUT:   return "invalid section or header layout";
    case PE_ERR_IMPORTS:      return "import resolution failed";
    case PE_ERR_NOT_EXE:      return "not a program (a DLL or a non-executable image)";
    default:                  return "unknown PE error";
    }
}

/* ---- Validation --------------------------------------------------------- */

pe_validate_result_t pe_validate(const uint8_t *data, uint64_t size)
{
    pe_validate_result_t r;
    r.ok = 0;
    r.err = ENOEXEC;
    r.pe_err = PE_ERR_BAD_DOS;
    r.dos = (const uint8_t *)0;
    r.coff = (const uint8_t *)0;
    r.opt = (const uint8_t *)0;
    r.sections = (const uint8_t *)0;
    r.num_sections = 0;

    if (!data || size < sizeof(pe_dos_header_t)) {
        klog(LOG_DEBUG, "pe", "Too small for DOS header (%u bytes)", size);
        return r;
    }

    /* ---- DOS Header (byte pointer only; never dereference typed struct) ---- */
    const uint8_t *dos = data;
    if (le16_at(PE_FIELD(dos, pe_dos_header_t, e_magic)) != PE_DOS_MAGIC) {
        klog(LOG_DEBUG, "pe", "Bad MZ magic: 0x%x",
             (uint64_t)le16_at(PE_FIELD(dos, pe_dos_header_t, e_magic)));
        return r;
    }

    uint32_t lfanew = le32_at(PE_FIELD(dos, pe_dos_header_t, e_lfanew));
    if (lfanew < sizeof(pe_dos_header_t)) {
        klog(LOG_DEBUG, "pe", "e_lfanew too small: 0x%x", (uint64_t)lfanew);
        return r;
    }

    /* PE signature (4 bytes) + COFF header (20 bytes) must fit */
    uint64_t pe_hdr_end = (uint64_t)lfanew + PE_SIGNATURE_SIZE + sizeof(pe_coff_header_t);
    if (pe_hdr_end > size) {
        r.pe_err = PE_ERR_BAD_SIG;
        klog(LOG_DEBUG, "pe", "Truncated at PE signature (need %u, have %u)",
             pe_hdr_end, size);
        return r;
    }

    /* ---- PE Signature ---- */
    uint32_t pe_sig = le32_at(data + lfanew);
    if (pe_sig != PE_SIGNATURE) {
        r.pe_err = PE_ERR_BAD_SIG;
        klog(LOG_DEBUG, "pe", "Bad PE signature: 0x%x", (uint64_t)pe_sig);
        return r;
    }

    /* ---- COFF Header (byte pointer -- e_lfanew may be odd) ---- */
    const uint8_t *coff = data + lfanew + PE_SIGNATURE_SIZE;
    uint16_t machine = le16_at(PE_FIELD(coff, pe_coff_header_t, Machine));
    if (machine != PE_MACHINE_AMD64) {
        r.pe_err = PE_ERR_NOT_AMD64;
        if (machine == PE_MACHINE_I386) {
            klog(LOG_DEBUG, "pe", "32-bit PE (i386) rejected -- PE32+ only");
        } else {
            klog(LOG_WARN, "pe", "Unsupported Machine: 0x%x",
                 (uint64_t)machine);
        }
        return r;
    }

    uint16_t num_sections = le16_at(PE_FIELD(coff, pe_coff_header_t, NumberOfSections));
    uint16_t opt_hdr_size = le16_at(
        PE_FIELD(coff, pe_coff_header_t, SizeOfOptionalHeader));

    /* The PE32+ optional header is a fixed 112-byte prefix through
     * NumberOfRvaAndSizes, then that many data directories (Microsoft PE
     * format, "Optional Header (Image Only)"); a header with fewer than 16
     * directories is valid and shorter than the C structure. */
    if (opt_hdr_size < PE_OPT64_FIXED_SIZE) {
        r.pe_err = PE_ERR_NOT_PE32PLUS;
        klog(LOG_DEBUG, "pe",
             "SizeOfOptionalHeader too small: %u (need %u)",
             (uint64_t)opt_hdr_size, (uint64_t)PE_OPT64_FIXED_SIZE);
        return r;
    }

    /* ---- Optional Header (byte pointer) ---- */
    uint64_t opt_offset = (uint64_t)lfanew + PE_SIGNATURE_SIZE + sizeof(pe_coff_header_t);
    if (opt_offset + opt_hdr_size > size) {
        r.pe_err = PE_ERR_NOT_PE32PLUS;
        klog(LOG_DEBUG, "pe", "Truncated at optional header");
        return r;
    }

    const uint8_t *opt = data + opt_offset;
    uint16_t magic = le16_at(PE_FIELD(opt, pe_optional_header64_t, Magic));

    if (magic == PE_OPT_MAGIC_PE32) {
        r.pe_err = PE_ERR_NOT_PE32PLUS;
        klog(LOG_DEBUG, "pe",
             "32-bit Optional Header (0x10B) rejected -- PE32+ only");
        return r;
    }
    if (magic != PE_OPT_MAGIC_PE32PLUS) {
        r.pe_err = PE_ERR_NOT_PE32PLUS;
        klog(LOG_DEBUG, "pe", "Bad Optional Header Magic: 0x%x",
             (uint64_t)magic);
        return r;
    }

    /* The declared directories must lie inside the declared header. */
    {
        uint32_t ndirs = le32_at(PE_FIELD(opt, pe_optional_header64_t, NumberOfRvaAndSizes));

        if ((uint64_t)PE_OPT64_FIXED_SIZE + (uint64_t)ndirs * sizeof(pe_data_directory_t) >
            opt_hdr_size) {
            r.pe_err = PE_ERR_NOT_PE32PLUS;
            klog(LOG_DEBUG, "pe", "%u data directories do not fit SizeOfOptionalHeader %u",
                 (uint64_t)ndirs, (uint64_t)opt_hdr_size);
            return r;
        }
    }

    /* ---- Section Headers (byte pointer) ---- */
    uint64_t sec_offset = opt_offset + opt_hdr_size;
    uint64_t sec_end = sec_offset +
        (uint64_t)num_sections * sizeof(pe_section_header_t);
    if (sec_end > size) {
        r.pe_err = PE_ERR_BAD_LAYOUT;
        klog(LOG_DEBUG, "pe",
             "Truncated at section headers (need %u, have %u)",
             sec_end, size);
        return r;
    }

    const uint8_t *sections = data + sec_offset;

    /* ---- Success ---- */
    r.ok = 1;
    r.err = 0;
    r.pe_err = PE_OK;
    r.dos = dos;
    r.coff = coff;
    r.opt = opt;
    r.sections = sections;
    r.num_sections = num_sections;

    /* DEBUG: one exec validates the same bytes when it claims and when it
     * loads; the load's own line is the one record at INFO. */
    klog(LOG_DEBUG, "pe",
         "Valid PE32+ -- %u sections, entry RVA 0x%x, ImageBase 0x%x",
         (uint64_t)num_sections,
         (uint64_t)le32_at(PE_FIELD(opt, pe_optional_header64_t, AddressOfEntryPoint)),
         le64_at(PE_FIELD(opt, pe_optional_header64_t, ImageBase)));

    return r;
}

int pe_preflight(const uint8_t *data, uint64_t size, pe_validate_result_t *vout,
                 pe_image_layout_t *out)
{
    pe_validate_result_t v = pe_validate(data, size);
    *vout = v;
    if (!v.ok)
        return -1;
    /* Preflight admits a process image, so the file must be a program before
     * its entry and layout are judged: a DLL's entry is DllMain, called with
     * the attach convention (and a resource-only DLL has none), an image
     * without EXECUTABLE_IMAGE is one the linker marked unusable, a SYSTEM
     * image is a system file such as a driver rather than a program, and only
     * the native, GUI and console subsystems start with process state; an EFI
     * application expects an image handle and system table (Microsoft PE
     * format, "Characteristics" and "Windows Subsystem"). */
    {
        uint16_t chars = le16_at(v.coff + PE_COFF_CHARS_OFF);
        uint16_t subsystem = le16_at(PE_FIELD(v.opt, pe_optional_header64_t, Subsystem));
        if (!(chars & PE_FILE_EXECUTABLE_IMAGE) || (chars & (PE_FILE_DLL | PE_FILE_SYSTEM)) ||
            (subsystem != PE_SUBSYSTEM_NATIVE && subsystem != PE_SUBSYSTEM_WINDOWS_GUI &&
             subsystem != PE_SUBSYSTEM_WINDOWS_CUI)) {
            klog(LOG_DEBUG, "pe", "Not a program: Characteristics 0x%x, Subsystem %u",
                 (uint64_t)chars, (uint64_t)subsystem);
            vout->pe_err = PE_ERR_NOT_EXE;
            return -1;
        }
    }

    uint64_t image_base = le64_at(PE_FIELD(v.opt, pe_optional_header64_t, ImageBase));
    uint32_t size_of_image = le32_at(
        PE_FIELD(v.opt, pe_optional_header64_t, SizeOfImage));
    uint32_t size_of_headers = le32_at(
        PE_FIELD(v.opt, pe_optional_header64_t, SizeOfHeaders));
    uint32_t entry_rva = le32_at(
        PE_FIELD(v.opt, pe_optional_header64_t, AddressOfEntryPoint));
    uint32_t num_rva_sizes = le32_at(
        PE_FIELD(v.opt, pe_optional_header64_t, NumberOfRvaAndSizes));
    if (num_rva_sizes > PE_NUM_DATA_DIRS)
        num_rva_sizes = PE_NUM_DATA_DIRS;   /* only the 16 defined are used */

    /* ---- Pre-flight validation ---- */

    if (image_base < PE_MIN_IMAGE_BASE) {
        vout->pe_err = PE_ERR_BAD_LAYOUT;
        klog(LOG_DEBUG, "pe",
             "ImageBase 0x%x inside the low identity map (below 0x%x) -- rejected",
             image_base, (uint64_t)PE_MIN_IMAGE_BASE);
        return -1;
    }

    uint64_t image_end = image_base + size_of_image;
    if (image_end < image_base) {
        vout->pe_err = PE_ERR_ALLOC;
        klog(LOG_ERROR, "pe", "ImageBase + SizeOfImage overflow");
        return -1;
    }

    if (size_of_image > PE_MAX_IMAGE_SIZE) {
        vout->pe_err = PE_ERR_ALLOC;
        klog(LOG_ERROR, "pe", "SizeOfImage %u exceeds maximum %u",
             (uint64_t)size_of_image, (uint64_t)PE_MAX_IMAGE_SIZE);
        return -1;
    }

    if (size_of_headers > size_of_image) {
        vout->pe_err = PE_ERR_BAD_LAYOUT;
        klog(LOG_ERROR, "pe", "SizeOfHeaders %u > SizeOfImage %u",
             (uint64_t)size_of_headers, (uint64_t)size_of_image);
        return -1;
    }

    {
        uint64_t sec_table_end = (uint64_t)(v.sections - data) +
                                 (uint64_t)v.num_sections * sizeof(pe_section_header_t);
        if ((uint64_t)size_of_headers > size ||
            (uint64_t)size_of_headers < sec_table_end) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe",
                 "SizeOfHeaders %u invalid for section table end %u / file size %u",
                 (uint64_t)size_of_headers, sec_table_end, size);
            return -1;
        }
    }

    if (entry_rva >= size_of_image) {
        vout->pe_err = PE_ERR_BAD_LAYOUT;
        klog(LOG_ERROR, "pe",
             "Entry RVA 0x%x outside SizeOfImage 0x%x",
             (uint64_t)entry_rva, (uint64_t)size_of_image);
        return -1;
    }

    if (v.num_sections > PE_MAX_SECTIONS) {
        vout->pe_err = PE_ERR_BAD_LAYOUT;
        klog(LOG_ERROR, "pe", "Too many sections: %u (max %u)",
             (uint64_t)v.num_sections, (uint64_t)PE_MAX_SECTIONS);
        return -1;
    }

    /* Validate each section fits within SizeOfImage AND its raw-data
     * range fits within the file. Doing both in 64-bit arithmetic
     * before any copy prevents uint32 wraparound (raw_ptr + raw_sz
     * overflowing past 4 GiB) from smuggling a section whose raw
     * bytes lie outside the input buffer. */
    {
        uint16_t s;
        int entry_in_exec = 0;
        for (s = 0; s < v.num_sections; s++) {
            uint32_t sec_rva = le32_at(
                PE_SECTION_FIELD(v.sections, s, VirtualAddress));
            uint32_t sec_vsize = le32_at(
                PE_SECTION_FIELD(v.sections, s, VirtualSize));
            uint32_t raw_ptr = le32_at(
                PE_SECTION_FIELD(v.sections, s, PointerToRawData));
            uint32_t raw_sz = le32_at(
                PE_SECTION_FIELD(v.sections, s, SizeOfRawData));
            uint32_t chars = le32_at(
                PE_SECTION_FIELD(v.sections, s, Characteristics));
            uint64_t sec_end = (uint64_t)sec_rva + (sec_vsize ? sec_vsize : raw_sz);
            uint64_t raw_end = (uint64_t)raw_ptr + raw_sz;

            if (sec_end < sec_rva || sec_end > size_of_image) {
                vout->pe_err = PE_ERR_BAD_LAYOUT;
                klog(LOG_ERROR, "pe",
                     "Section %u RVA 0x%x + VSize 0x%x exceeds SizeOfImage 0x%x",
                     (uint64_t)s, (uint64_t)sec_rva,
                     (uint64_t)sec_vsize, (uint64_t)size_of_image);
                return -1;
            }
            if (raw_sz != 0 && (raw_end < raw_ptr || raw_end > size)) {
                vout->pe_err = PE_ERR_BAD_LAYOUT;
                klog(LOG_ERROR, "pe",
                     "Section %u raw 0x%x + 0x%x exceeds file size 0x%x",
                     (uint64_t)s, (uint64_t)raw_ptr,
                     (uint64_t)raw_sz, size);
                return -1;
            }
            if (entry_rva >= sec_rva && (uint64_t)entry_rva < sec_end &&
                (chars & PE_SCN_MEM_EXECUTE) != 0)
                entry_in_exec = 1;
        }
        if (!entry_in_exec) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe",
                 "Entry RVA 0x%x is not inside an executable section",
                 (uint64_t)entry_rva);
            return -1;
        }
    }

    /* ---- Image layout (PE/COFF spec, Optional Header Windows-Specific
     * Fields and Section Table): SectionAlignment a power of two no smaller
     * than a page, FileAlignment a power of two in [512, 64 KiB] no larger
     * than SectionAlignment, ImageBase a multiple of 64 KiB, and the sections
     * "in ascending order and adjacent", each at a multiple of
     * SectionAlignment. pe_load maps the headers' and every section's whole
     * aligned span, so an accepted image has every page below SizeOfImage
     * mapped and any RVA the file names inside it is readable. Windows refuses
     * an image with a gap the same way. Images with SectionAlignment below a
     * page (the "low alignment" form, file mapped as is) are not loaded. */
    {
        uint32_t sa = le32_at(PE_FIELD(v.opt, pe_optional_header64_t, SectionAlignment));
        uint32_t fa = le32_at(PE_FIELD(v.opt, pe_optional_header64_t, FileAlignment));
        uint64_t next, mapped;
        uint16_t s;

        if (sa < PE_PAGE_SIZE || (sa & (sa - 1)) != 0) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe", "SectionAlignment 0x%x is not a power of two of at least 0x%x",
                 (uint64_t)sa, (uint64_t)PE_PAGE_SIZE);
            return -1;
        }
        if (fa < 512 || fa > 0x10000 || (fa & (fa - 1)) != 0 || fa > sa) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe", "FileAlignment 0x%x invalid for SectionAlignment 0x%x",
                 (uint64_t)fa, (uint64_t)sa);
            return -1;
        }
        if ((image_base & 0xFFFFu) != 0) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe", "ImageBase 0x%x is not a multiple of 64 KiB", image_base);
            return -1;
        }
        mapped = pe_align_up(size_of_image, sa);
        if (mapped > PE_MAX_IMAGE_SIZE || image_base + mapped < image_base) {
            vout->pe_err = PE_ERR_ALLOC;
            klog(LOG_ERROR, "pe", "Aligned image size 0x%x exceeds the maximum", mapped);
            return -1;
        }
        if (image_base > PE_MAX_IMAGE_END - mapped) {
            vout->pe_err = PE_ERR_ALLOC;
            klog(LOG_ERROR, "pe", "Image 0x%x+0x%x runs past the user address space",
                 image_base, mapped);
            return -1;
        }
        /* Reject overlap with reserved mmap (4-5 GiB) and MMIO (9-10 GiB) VA
         * windows so later allocator calls cannot overwrite PE pages or BSS. */
        if ((image_base < PE_RESERVED_MMAP_END &&
             image_base + mapped > PE_RESERVED_MMAP_START) ||
            (image_base < PE_RESERVED_MMIO_END &&
             image_base + mapped > PE_RESERVED_MMIO_START)) {
            vout->pe_err = PE_ERR_ALLOC;
            klog(LOG_ERROR, "pe",
                 "Image 0x%x+0x%x overlaps reserved mmap/MMIO VA window",
                 image_base, mapped);
            return -1;
        }
        next = pe_align_up(size_of_headers, sa);
        for (s = 0; s < v.num_sections; s++) {
            uint32_t rva = le32_at(PE_SECTION_FIELD(v.sections, s, VirtualAddress));
            uint32_t span = pe_section_span(v.sections, s);

            if (rva != next) {
                vout->pe_err = PE_ERR_BAD_LAYOUT;
                klog(LOG_ERROR, "pe",
                     "Section %u at RVA 0x%x, expected 0x%x: sections must be ascending and adjacent",
                     (uint64_t)s, (uint64_t)rva, next);
                return -1;
            }
            next = pe_align_up((uint64_t)rva + span, sa);
        }
        if (next != mapped) {
            vout->pe_err = PE_ERR_BAD_LAYOUT;
            klog(LOG_ERROR, "pe", "Sections end at 0x%x but SizeOfImage rounds to 0x%x",
                 next, mapped);
            return -1;
        }
        out->section_alignment = sa;
        out->mapped_size = (uint32_t)mapped;
    }

    out->image_base = image_base;
    out->size_of_image = size_of_image;
    out->size_of_headers = size_of_headers;
    out->entry_rva = entry_rva;
    out->num_rva_sizes = num_rva_sizes;
    return 0;
}

/* ---- Import table walk ---------------------------------------------- */

/* Read the DLL name at `rva` to its NUL in one pass: back each page through
 * ops->ensure_readable as the scan reaches it (a NUL before a page boundary
 * leaves the next page untouched, so a short name never backs an adjacent
 * demand-zero page). At most `max - 1` characters. Returns the length, or
 * (uint32_t)-1 when a page cannot be backed or the NUL is not within `max`
 * bytes: the caller refuses both. A walk reads at most PE_MAX_IMPORT_DLLS. */
static uint32_t pe_read_name(const uint8_t *image, const pe_import_ops_t *ops,
                             uint32_t rva, uint32_t max)
{
    uint32_t off = 0;

    while (off < max) {
        uint32_t cur = rva + off;
        uint32_t chunk = PE_PAGE_SIZE - (cur & (PE_PAGE_SIZE - 1u));
        uint32_t i;
        if (chunk > max - off)
            chunk = max - off;
        if (ops->ensure_readable && !ops->ensure_readable(ops->ctx, cur, chunk))
            return (uint32_t)-1;
        for (i = 0; i < chunk; i++) {
            if (image[cur + i] == 0)
                return off + i;
        }
        off += chunk;
    }
    return (uint32_t)-1;
}

/* The walk's two records of image bytes, in pages of bits from
 * ops->name_seen_page: PE_SEEN_READ, the name bytes it has read, and
 * PE_SEEN_WRITTEN, the bytes its IAT writes have changed. Both pages of a chunk
 * are asked for and cleared the first time the walk reaches the chunk. */
enum { PE_SEEN_READ, PE_SEEN_WRITTEN };

typedef struct pe_name_seen {
    const pe_import_ops_t *ops;
    uint8_t got[PE_NAME_SEEN_CHUNKS / 8u];  /* the chunks reached (both pages cleared) this walk */
    uint32_t chunk;                         /* the chunk `page` covers, or ~0 */
    uint8_t *page[2];                       /* its PE_SEEN_READ and PE_SEEN_WRITTEN pages */
    uint32_t readable;                      /* the image page last found readable, or ~0 */
} pe_name_seen_t;

/* The `map` page of bits for image byte `at`, both pages of its chunk asked
 * for and cleared the first time the walk reaches it; with `peek`, NULL for a
 * chunk not yet reached, whose bytes are all unread and unwritten. NULL too
 * when the caller has no page to give. */
static uint8_t *pe_seen_page(pe_name_seen_t *st, uint32_t at, int peek, int map)
{
    uint32_t c = at / PE_NAME_SEEN_CHUNK;
    int first = !((st->got[c >> 3] >> (c & 7u)) & 1u);

    if (c == st->chunk)
        return st->page[map];
    if (first && peek)
        return (uint8_t *)0;
    st->chunk = ~0u;
    st->page[PE_SEEN_READ] = st->ops->name_seen_page(st->ops->ctx, c);
    st->page[PE_SEEN_WRITTEN] = st->ops->name_seen_page(st->ops->ctx, c + PE_NAME_SEEN_CHUNKS);
    if (!st->page[PE_SEEN_READ] || !st->page[PE_SEEN_WRITTEN])
        return (uint8_t *)0;
    if (first) {
        for (uint32_t k = 0; k < PE_PAGE_SIZE; k++) {
            st->page[PE_SEEN_READ][k] = 0;
            st->page[PE_SEEN_WRITTEN][k] = 0;
        }
        st->got[c >> 3] |= (uint8_t)(1u << (c & 7u));
    }
    st->chunk = c;
    return st->page[map];
}

#define PE_SEEN_BIT(at) (1u << ((at) & 7u))
#define PE_SEEN_BYTE(page, at) ((page)[((at) % PE_NAME_SEEN_CHUNK) >> 3])

/* Mark [rva, rva + len) in `map`. -1 when a page of bits cannot be had. */
static int pe_mark(pe_name_seen_t *st, uint32_t rva, uint32_t len, int map)
{
    for (uint32_t x = rva; x - rva < len; x++) {
        uint8_t *page = pe_seen_page(st, x, 0, map);
        if (!page)
            return -1;
        PE_SEEN_BYTE(page, x) |= (uint8_t)PE_SEEN_BIT(x);
    }
    return 0;
}

/* Whether any byte of [rva, rva + len) is marked in `map`. */
static int pe_any(pe_name_seen_t *st, uint32_t rva, uint32_t len, int map)
{
    for (uint32_t x = rva; x - rva < len; x++) {
        uint8_t *page = pe_seen_page(st, x, 1, map);
        if (page && (PE_SEEN_BYTE(page, x) & PE_SEEN_BIT(x)))
            return 1;
    }
    return 0;
}

/* Check the function name at `rva`: nonempty and ended by a NUL inside the
 * image. Each byte read is marked and never read again: a name that reaches a
 * marked byte runs into a name already found terminated (and no IAT write may
 * land on one since), so it is terminated too, and a record named by any
 * number of lookup entries is read once. A walk therefore reads at most
 * SizeOfImage name bytes, whatever the records share. Pages are backed as the
 * scan reaches them (ensure_readable). 0 when the name is good, -1 when it is
 * empty, unterminated or unreadable, runs into a byte an IAT write changed,
 * or a page of bits cannot be had; the caller refuses the walk then, so the
 * marks of a bad name never vouch for another. */
static int pe_check_func_name(const uint8_t *image, pe_name_seen_t *st,
                              uint32_t rva, uint32_t end)
{
    const pe_import_ops_t *ops = st->ops;
    uint32_t at = rva;

    while (at < end) {
        uint32_t chunk = PE_PAGE_SIZE - (at & (PE_PAGE_SIZE - 1u)), i;
        uint8_t *page = pe_seen_page(st, at, 0, PE_SEEN_READ);
        const uint8_t *wpage = page ? st->page[PE_SEEN_WRITTEN] : (const uint8_t *)0;

        if (!page)
            return -1;
        if (PE_SEEN_BYTE(page, at) & PE_SEEN_BIT(at))
            break;
        if (chunk > end - at)
            chunk = end - at;
        /* A page found readable stays so for the walk (the image is not
         * running), so names packed on one page take its check once. */
        if (ops->ensure_readable && st->readable != at / PE_PAGE_SIZE) {
            if (!ops->ensure_readable(ops->ctx, at, chunk))
                return -1;
            st->readable = at / PE_PAGE_SIZE;
        }
        /* A 4 KiB image page lies inside one chunk of bits. */
        for (i = 0; i < chunk; i++) {
            uint32_t x = at + i;
            if (PE_SEEN_BYTE(page, x) & PE_SEEN_BIT(x))
                break;
            if (PE_SEEN_BYTE(wpage, x) & PE_SEEN_BIT(x))
                return -1;              /* an IAT write changed it */
            PE_SEEN_BYTE(page, x) |= (uint8_t)PE_SEEN_BIT(x);
            if (image[x] == 0)
                return x == rva ? -1 : 0;
        }
        at += i;
        if (i < chunk)
            break;
    }
    if (at >= end)
        return -1;                      /* no NUL before the image ends */
    return image[rva] == 0 ? -1 : 0;    /* read before: only an empty name fails */
}

static int pe_walk_dll_imports(const uint8_t *image, uint32_t size_of_image,
                               const uint8_t *desc, const pe_import_ops_t *ops,
                               uint64_t *thunk_budget, pe_name_seen_t *seen)
{
    uint32_t name_rva = le32_at(PE_FIELD(desc, pe_import_descriptor_t, Name));
    uint32_t oft_rva  = le32_at(PE_FIELD(desc, pe_import_descriptor_t, OriginalFirstThunk));
    uint32_t ft_rva   = le32_at(PE_FIELD(desc, pe_import_descriptor_t, FirstThunk));
    uint32_t name_max, name_len, int_rva, resolved = 0, stubbed = 0, idx;
    uint64_t lt_page;                   /* the lookup-table page last checked readable */
    const char *dll_name;
    const void *dll;

    /* Room for at least one character and the NUL. Subtraction form: the RVA
     * is the file's, and `name_rva + 2` wraps at UINT32_MAX. */
    if (name_rva >= size_of_image || size_of_image - name_rva < 2) {
        klog(LOG_DEBUG, "pe", "Import DLL name RVA 0x%x outside image",
             (uint64_t)name_rva);
        return -1;
    }
    /* The NUL must lie inside the image and within PE_MAX_NAME_LEN characters. */
    name_max = size_of_image - name_rva;
    if (name_max > PE_MAX_NAME_LEN + 1u) name_max = PE_MAX_NAME_LEN + 1u;
    name_len = pe_read_name(image, ops, name_rva, name_max);
    dll_name = (const char *)(image + name_rva);
    if (name_len == 0 || name_len == (uint32_t)-1) {
        klog(LOG_DEBUG, "pe", "Import DLL name at RVA 0x%x unreadable, empty or unterminated",
             (uint64_t)name_rva);
        return -1;
    }
    /* Read as the file holds it, and marked, so no IAT write may unterminate
     * it while the walk still names it. */
    if (pe_any(seen, name_rva, name_len + 1u, PE_SEEN_WRITTEN)) {
        klog(LOG_DEBUG, "pe", "Import DLL name at RVA 0x%x was changed by an IAT write",
             (uint64_t)name_rva);
        return -1;
    }
    if (pe_mark(seen, name_rva, name_len + 1u, PE_SEEN_READ) != 0)
        return -1;                      /* no page of bits: the caller sees why */

    dll = ops->find_dll(ops->ctx, dll_name);

    /* With no INT, the IAT is both the source and the destination. */
    int_rva = (oft_rva != 0) ? oft_rva : ft_rva;
    if (int_rva >= size_of_image || ft_rva >= size_of_image) {
        klog(LOG_DEBUG, "pe", "Import thunk RVA outside image for '%s'", dll_name);
        return -1;
    }

    /* Every table this walk reads ends only at a complete zero terminator inside
     * the image: a lookup table, record or descriptor list that runs past the
     * image, past its cap, or into a truncated or unterminated record refuses the
     * walk. A short success would load the image with an import left unbound. */
    lt_page = ~(uint64_t)0;
    for (idx = 0; ; idx++) {
        uint64_t int_offset = int_rva + (uint64_t)idx * PE_THUNK64_SIZE;
        uint64_t iat_offset = ft_rva + (uint64_t)idx * PE_THUNK64_SIZE;
        uint64_t thunk_val;
        uint32_t ssdt_idx = (uint32_t)-1;

        /* The lookup table must reach its zero terminator inside the image, and
         * every nonzero entry needs a whole IAT slot: running off either end is a
         * malformed table, never a short success with an import left unbound. */
        if (int_offset + PE_THUNK64_SIZE > size_of_image) {
            klog(LOG_DEBUG, "pe", "Import lookup table for '%s' runs past the image", dll_name);
            return -1;
        }
        /* The table is read upward, so a page is checked once: when an entry
         * first reaches it (both pages of an entry that straddles two). */
        if (ops->ensure_readable &&
            ((int_offset / PE_PAGE_SIZE) != lt_page ||
             ((int_offset + PE_THUNK64_SIZE - 1) / PE_PAGE_SIZE) != lt_page)) {
            if (!ops->ensure_readable(ops->ctx, (uint32_t)int_offset, PE_THUNK64_SIZE))
                return -1;
            lt_page = (int_offset + PE_THUNK64_SIZE - 1) / PE_PAGE_SIZE;
        }
        /* An entry an IAT write has changed is not the file's: a zero written
         * there would end the table early and drop the imports after it. */
        if (pe_any(seen, (uint32_t)int_offset, PE_THUNK64_SIZE, PE_SEEN_WRITTEN)) {
            klog(LOG_DEBUG, "pe", "Import lookup entry %u for '%s' was changed by an IAT write",
                 (uint64_t)idx, dll_name);
            return -1;
        }
        thunk_val = le64_at(image + int_offset);
        if (thunk_val == 0)
            break;
        if (idx == PE_MAX_THUNKS_PER_DLL) {
            klog(LOG_DEBUG, "pe", "Import lookup table for '%s' exceeds %u entries",
                 dll_name, (uint64_t)PE_MAX_THUNKS_PER_DLL);
            return -1;
        }
        if (iat_offset + PE_THUNK64_SIZE > size_of_image) {
            klog(LOG_DEBUG, "pe", "IAT for '%s' runs past the image", dll_name);
            return -1;
        }
        /* Every import is charged before it is looked up or written, by name
         * or by ordinal: see the thunk budget in pe_walk_imports. */
        if (*thunk_budget == 0) {
            klog(LOG_DEBUG, "pe", "Import %u for '%s' is past the thunk budget",
                 (uint64_t)idx, dll_name);
            return -1;
        }
        (*thunk_budget)--;

        /* No per-thunk klog: a file can present PE_MAX_THUNKS_PER_DLL thunks
         * in each of PE_MAX_IMPORT_DLLS descriptors, and a synchronous serial
         * line per thunk would stall exec for minutes. Outcomes are summed. */
        if (thunk_val & PE_ORDINAL_FLAG64) {
            /* Bits 62-16 of an ordinal thunk are reserved zero (PE/COFF). */
            if (thunk_val & PE_THUNK64_ORDINAL_RESERVED) {
                klog(LOG_DEBUG, "pe", "Ordinal thunk %u for '%s' sets reserved bits",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            stubbed++;   /* import by ordinal is not resolved yet */
        } else {
            /* Import by name: bits 30-0 are the RVA of IMAGE_IMPORT_BY_NAME and bits
             * 62-31 are reserved zero (PE/COFF "Import Lookup Table"). Test the whole
             * thunk before narrowing it, or junk above bit 30 aliases a valid name. */
            if (thunk_val & PE_THUNK64_NAME_RESERVED) {
                klog(LOG_DEBUG, "pe", "Import thunk %u for '%s' sets reserved bits",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            uint32_t hint_rva = (uint32_t)thunk_val;
            const char *func;
            /* The record is the 2-byte Hint, at least one character and the NUL. */
            if (hint_rva >= size_of_image || size_of_image - hint_rva < 3) {
                klog(LOG_DEBUG, "pe", "Import name record %u for '%s' outside image",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            if (pe_any(seen, hint_rva, PE_IMPORT_HINT_SIZE, PE_SEEN_WRITTEN) ||
                pe_check_func_name(image, seen, hint_rva + PE_IMPORT_HINT_SIZE, size_of_image) != 0) {
                klog(LOG_DEBUG, "pe", "Import name %u for '%s' unreadable, empty or unterminated",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            func = (const char *)(image + hint_rva + PE_IMPORT_HINT_SIZE);
            /* A well-formed name the DLL does not export is stubbed, not refused.
             * The lookup's compares end at the export's name, so a long name
             * named by many entries costs no more than a short one. */
            if (dll)
                ssdt_idx = ops->lookup(ops->ctx, dll, func);
            if (ssdt_idx != (uint32_t)-1) resolved++;
            else stubbed++;
        }

        /* A slot over a name already read would rewrite a name the walk has
         * vouched for: a linker never emits one. */
        if (pe_any(seen, (uint32_t)iat_offset, PE_THUNK64_SIZE, PE_SEEN_READ)) {
            klog(LOG_DEBUG, "pe", "Import %u for '%s' has its IAT slot over an import name",
                 (uint64_t)idx, dll_name);
            return -1;
        }
        /* Descriptors may share an IAT (a linker merges identical thunk
         * arrays), and then each writes the same values. A write that would
         * change a byte an earlier one installed would erase a binding the
         * walk has counted as resolved: refused. */
        uint64_t value = ssdt_idx != (uint32_t)-1 ? (uint64_t)ssdt_idx : PE_STUB_THUNK_ADDR;
        for (uint32_t b = 0; b < PE_THUNK64_SIZE; b++) {
            if (pe_any(seen, (uint32_t)iat_offset + b, 1, PE_SEEN_WRITTEN) &&
                image[iat_offset + b] != (uint8_t)(value >> (b * 8))) {
                klog(LOG_DEBUG, "pe", "Import %u for '%s' rewrites an IAT slot another import filled",
                     (uint64_t)idx, dll_name);
                return -1;
            }
        }
        /* An unmapped IAT page means the import was not installed: a write
         * failure, never a silent success. */
        if (pe_mark(seen, (uint32_t)iat_offset, PE_THUNK64_SIZE, PE_SEEN_WRITTEN) != 0)
            return -1;
        /* An IAT page that cannot be written fails the load: stop at the
         * first one rather than retrying every later slot against it. */
        if (!ops->write_iat(ops->ctx, (uint32_t)iat_offset, value)) {
            klog(LOG_WARN, "pe", "pe: import %u from %s: IAT write failed (%u resolved before it)",
                 (uint64_t)idx, dll_name, (uint64_t)resolved);
            return -1;
        }
    }

    klog(LOG_INFO, "pe", "pe: resolved %u imports from %s (%u stubbed)",
         (uint64_t)resolved, dll_name, (uint64_t)stubbed);
    return (int)resolved;
}

int pe_walk_imports(const uint8_t *image, uint32_t size_of_image,
                    uint32_t import_rva, uint32_t import_size,
                    const pe_import_ops_t *ops, uint32_t *dlls_out)
{
    uint32_t dll_count = 0;
    int total = 0;
    /* Every import, by name or by ordinal, is charged one IAT slot. Each
     * import a linker emits has its own 8-byte slot inside the image, so a
     * valid image never has more than SizeOfImage / 8; descriptors that share
     * one lookup table and replay its IAT writes (64 x 4,096 page translations
     * and writes from 64 KiB of tables) are refused once they exceed it. */
    uint64_t thunk_budget = size_of_image / PE_THUNK64_SIZE;
    pe_name_seen_t seen;

    if (dlls_out) *dlls_out = 0;
    /* Only the RVA says whether there is an import table, and only the image
     * bounds the walk: the declared size neither ends the list nor refuses one
     * whose descriptors and terminator all lie inside the image. The Windows
     * loader reads the table the same way. */
    (void)import_size;
    if (import_rva == 0)
        return 0;
    /* Names are read through it, each function-name byte once (pe_check_func_name). */
    if (!ops->name_seen_page || size_of_image > PE_MAX_IMAGE_SIZE) {
        klog(LOG_DEBUG, "pe", "Import walk has no name map, or the image is too large for one");
        return -1;
    }
    seen.ops = ops;
    seen.chunk = ~0u;
    seen.readable = ~0u;
    seen.page[PE_SEEN_READ] = seen.page[PE_SEEN_WRITTEN] = (uint8_t *)0;
    for (uint32_t k = 0; k < sizeof seen.got; k++)
        seen.got[k] = 0;

    for (;;) {
        /* The list ends at its terminator, which must lie inside the image (as
         * the Windows loader reads it: the declared size does not end the list). */
        uint64_t off = import_rva + (uint64_t)dll_count * sizeof(pe_import_descriptor_t);
        const uint8_t *desc;
        int n;

        if (off + sizeof(pe_import_descriptor_t) > size_of_image) {
            klog(LOG_DEBUG, "pe", "Import descriptor list runs past the image");
            return -1;
        }
        if (ops->ensure_readable &&
            !ops->ensure_readable(ops->ctx, (uint32_t)off, sizeof(pe_import_descriptor_t)))
            return -1;
        if (pe_any(&seen, (uint32_t)off, sizeof(pe_import_descriptor_t), PE_SEEN_WRITTEN)) {
            klog(LOG_DEBUG, "pe", "Import descriptor %u was changed by an IAT write",
                 (uint64_t)dll_count);
            return -1;
        }
        desc = image + off;
        /* A zero Name and FirstThunk end the list, whatever the other fields
         * hold. A descriptor with exactly one of them zero is refused: the
         * Windows loader (`while (Name && FirstThunk)`) treats it as the end and
         * silently drops every descriptor after it, and a linker never emits
         * one, so refusing it loses no valid image and binds no import half way
         * (a zero Name would read the DOS header as a DLL name, a zero FirstThunk
         * would write the IAT over it). */
        {
            uint32_t name_rva = le32_at(PE_FIELD(desc, pe_import_descriptor_t, Name));
            uint32_t ft_rva   = le32_at(PE_FIELD(desc, pe_import_descriptor_t, FirstThunk));
            if (name_rva == 0 && ft_rva == 0)
                break;
            if (name_rva == 0 || ft_rva == 0) {
                klog(LOG_DEBUG, "pe", "Import descriptor %u has a zero %s",
                     (uint64_t)dll_count, name_rva == 0 ? "Name" : "FirstThunk");
                return -1;
            }
        }
        if (dll_count == PE_MAX_IMPORT_DLLS) {
            klog(LOG_DEBUG, "pe", "Import descriptor list exceeds %u DLLs",
                 (uint64_t)PE_MAX_IMPORT_DLLS);
            return -1;
        }
        n = pe_walk_dll_imports(image, size_of_image, desc, ops, &thunk_budget, &seen);
        if (n < 0) {
            klog(LOG_ERROR, "pe",
                 "Malformed import descriptor %u -- aborting import resolution",
                 (uint64_t)dll_count);
            return -1;
        }
        total += n;
        dll_count++;
    }

    klog(LOG_INFO, "pe", "pe: import resolution complete -- %u DLLs, %u total resolved",
         (uint64_t)dll_count, (uint64_t)total);
    if (dlls_out) *dlls_out = dll_count;
    return total;
}
