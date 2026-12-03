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

    klog(LOG_INFO, "pe",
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

/* Bounded string length: the length up to max, or max when no NUL is found. */
/* Read the name at `rva` to its NUL in one pass: back each page through
 * ops->ensure_readable as the scan reaches it (a NUL before a page boundary
 * leaves the next page untouched, so a short name never backs an adjacent
 * demand-zero page), and charge the bytes read to the walk's budget. At most
 * `max - 1` characters. Returns the length, or (uint32_t)-1 when a page cannot
 * be backed or the NUL is not within `max` bytes or the budget: the caller
 * refuses all three. */
static uint32_t pe_read_name(const uint8_t *image, const pe_import_ops_t *ops,
                             uint32_t rva, uint32_t max, uint64_t *budget)
{
    uint32_t off = 0;

    if (*budget < max)
        max = (uint32_t)*budget;
    while (off < max) {
        uint32_t cur = rva + off;
        uint32_t chunk = PE_PAGE_SIZE - (cur & (PE_PAGE_SIZE - 1u));
        uint32_t i;
        if (chunk > max - off)
            chunk = max - off;
        if (ops->ensure_readable && !ops->ensure_readable(ops->ctx, cur, chunk))
            return (uint32_t)-1;
        for (i = 0; i < chunk; i++) {
            if (image[cur + i] == 0) {
                *budget -= (uint64_t)off + i + 1u;
                return off + i;
            }
        }
        off += chunk;
    }
    return (uint32_t)-1;
}

/* Name records already read in this walk: the PE format lets any number of
 * lookup entries name one hint/name record, from one DLL or several, so a
 * record is read and charged once, and every later entry that names it reuses
 * the read (and the export lookup, when it names the same DLL). Direct-mapped
 * by record; an entry evicted by another record is read and charged again. */
#define PE_NAME_MEMO 32u
typedef struct pe_name_memo {
    uint32_t    rva_plus1;              /* 0: empty */
    uint32_t    ssdt_idx;               /* the lookup in `dll` */
    const void *dll;
} pe_name_memo_t;

static int pe_walk_dll_imports(const uint8_t *image, uint32_t size_of_image,
                               const uint8_t *desc, const pe_import_ops_t *ops,
                               uint64_t *budget, uint64_t *thunk_budget, pe_name_memo_t *memo)
{
    uint32_t name_rva = le32_at(PE_FIELD(desc, pe_import_descriptor_t, Name));
    uint32_t oft_rva  = le32_at(PE_FIELD(desc, pe_import_descriptor_t, OriginalFirstThunk));
    uint32_t ft_rva   = le32_at(PE_FIELD(desc, pe_import_descriptor_t, FirstThunk));
    uint32_t name_max, name_len, int_rva, resolved = 0, stubbed = 0, write_failed = 0, idx;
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
    name_len = pe_read_name(image, ops, name_rva, name_max, budget);
    dll_name = (const char *)(image + name_rva);
    if (name_len == 0 || name_len == (uint32_t)-1) {
        klog(LOG_DEBUG, "pe", "Import DLL name at RVA 0x%x unreadable, empty, unterminated or past the name budget",
             (uint64_t)name_rva);
        return -1;
    }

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
            pe_name_memo_t *m = &memo[(hint_rva >> 1) % PE_NAME_MEMO];
            const char *func;
            uint32_t func_max;
            /* The record is the 2-byte Hint, at least one character and the NUL. */
            if (hint_rva >= size_of_image || size_of_image - hint_rva < 3) {
                klog(LOG_DEBUG, "pe", "Import name record %u for '%s' outside image",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            if (m->rva_plus1 == hint_rva + 1u) {
                /* Read and charged already; only the export lookup depends
                 * on the DLL. */
                if (m->dll != dll) {
                    m->ssdt_idx = dll ? ops->lookup(ops->ctx, dll,
                                                    (const char *)(image + hint_rva + PE_IMPORT_HINT_SIZE))
                                      : (uint32_t)-1;
                    m->dll = dll;
                }
                ssdt_idx = m->ssdt_idx;
                goto named;
            }
            /* The >= 3 check above keeps this subtraction from underflowing. */
            func_max = size_of_image - hint_rva - PE_IMPORT_HINT_SIZE;
            if (func_max > PE_MAX_NAME_LEN + 1u) func_max = PE_MAX_NAME_LEN + 1u;
            name_len = pe_read_name(image, ops, hint_rva + PE_IMPORT_HINT_SIZE, func_max, budget);
            func = (const char *)(image + hint_rva + PE_IMPORT_HINT_SIZE);
            if (name_len == 0 || name_len == (uint32_t)-1) {
                klog(LOG_DEBUG, "pe", "Import name %u for '%s' unreadable, empty, unterminated or past the name budget",
                     (uint64_t)idx, dll_name);
                return -1;
            }
            /* A well-formed name the DLL does not export is stubbed, not refused. */
            if (dll)
                ssdt_idx = ops->lookup(ops->ctx, dll, func);
            m->rva_plus1 = hint_rva + 1u;
            m->ssdt_idx = ssdt_idx;
            m->dll = dll;
named:
            if (ssdt_idx != (uint32_t)-1) resolved++;
            else stubbed++;
        }

        /* An unmapped IAT page means the import was not installed: a write
         * failure, never a silent success. */
        if (!ops->write_iat(ops->ctx, (uint32_t)iat_offset,
                            ssdt_idx != (uint32_t)-1 ? (uint64_t)ssdt_idx
                                                     : PE_STUB_THUNK_ADDR))
            write_failed++;
    }

    if (write_failed) {
        klog(LOG_WARN, "pe",
             "pe: resolved %u imports from %s (%u stubbed, %u IAT writes failed)",
             (uint64_t)resolved, dll_name, (uint64_t)stubbed, (uint64_t)write_failed);
        return -1;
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
    /* Every name byte the walk reads is charged here. Distinct names fit inside
     * the image, and a record named by several lookup entries is read once
     * (the memo below), whichever DLLs name it, so an image that shares records does not spend it;
     * a table that cycles more long records than the memo holds through its
     * 262,144 thunks would otherwise scan over 1 GiB, and is refused once it
     * has read as many name bytes as the image holds. */
    uint64_t name_budget = size_of_image;
    pe_name_memo_t memo[PE_NAME_MEMO];
    /* And every import, by name or by ordinal, is charged one IAT slot. Each
     * import a linker emits has its own 8-byte slot inside the image, so a
     * valid image never has more than SizeOfImage / 8; descriptors that share
     * one lookup table and replay its IAT writes (64 x 4,096 page translations
     * and writes from 64 KiB of tables) are refused once they exceed it. */
    uint64_t thunk_budget = size_of_image / PE_THUNK64_SIZE;

    for (uint32_t k = 0; k < PE_NAME_MEMO; k++)
        memo[k].rva_plus1 = 0;
    if (dlls_out) *dlls_out = 0;
    /* Only the RVA says whether there is an import table, and only the image
     * bounds the walk: the declared size neither ends the list nor refuses one
     * whose descriptors and terminator all lie inside the image. The Windows
     * loader reads the table the same way. */
    (void)import_size;
    if (import_rva == 0)
        return 0;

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
        n = pe_walk_dll_imports(image, size_of_image, desc, ops, &name_budget, &thunk_budget, memo);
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
