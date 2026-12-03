<!-- docs: covers=todo/10-platform-services/TODO-07-win32-pe-loader.md sources=src/kernel/pe.c,src/kernel/pe_validate.c,include/kernel/pe.h,src/kernel/exec.c,include/kernel/exec.h,src/kernel/sched/syscall_fast.c,src/kernel/sched/syscall_entry.asm,include/kernel/gdt.h,src/kernel/test/test_exec.c,user/test/test_loader_pe.c reviewed=2026-12-03T22:55 order=7 -->
# Win32 PE Loader

## What is it?

The PE loader is what lets Impossible OS run Windows programs natively: it reads a 64-bit PE32+ executable, maps its sections into a new process, binds its imports and starts it in user mode. The kernel half already works for simple images: validation, fixed-base section mapping and import binding ship today. What is missing is the user-mode half that makes a compiled Windows program actually run: relocations, imports that can be called, and a Windows C runtime. This roadmap's nine sections are all still open; the kernel pieces shipped under the [Binary Format System](../kernel/binary-format-system.md) roadmap instead.

## How does it work?

**Today.** A file reaches the loader through the ordinary exec path: `SYS_EXEC` runs `task_exec()`, which reads the file and hands it to `exec_load_fmt()`. That picks the loader by the file's magic bytes: `7F ELF` for ELF, `EIF!` for [EIF](../kernel/eif-executable-format.md) and `MZ` for PE ([`exec.c`](../../src/kernel/exec.c)). There is no "PE first, ELF second" probing; each format is recognised by its own header.

```mermaid
flowchart LR
    A[SYS_EXEC] --> B[task_exec]
    B --> C[exec_load_fmt: match magic]
    C -->|MZ| D[pe_validate]
    D --> E[pe_load: map sections at ImageBase]
    E --> F[bind imports to SSDT slots]
    F --> G[register module and .pdata]
    G --> H[ring-3 entry, RCX = PEB]
```

- **Validation.** `pe_validate()` accepts only AMD64 (`0x8664`) images with a PE32+ optional header (`0x20B`); 32-bit images are rejected. `pe_preflight()` then holds the image to the PE/COFF layout rules: `SectionAlignment` a power of two of at least 4 KiB, `FileAlignment` a power of two from 512 bytes to 64 KiB and no larger, `ImageBase` a multiple of 64 KiB, and the sections in ascending order and adjacent, each at a multiple of `SectionAlignment`, ending where `SizeOfImage` rounds to. Windows refuses an image with a gap the same way. Images with `SectionAlignment` below a page (the low-alignment form) are not loaded. Both live in [`pe_validate.c`](../../src/kernel/pe_validate.c), which the host fuzzer runs ([Fuzzing](../infrastructure/development-tooling.md#fuzzing-untrusted-input-parsers)); structures are in [`pe.h`](../../include/kernel/pe.h).
- **Mapping.** `pe_load()` ([`pe.c`](../../src/kernel/pe.c)) maps the headers' and each section's whole aligned span at the image's own `ImageBase`, so every page below `SizeOfImage` is mapped and no RVA the file names can land on an unmapped page. Bytes past a section's data read as zero, file bytes past its size are not loaded, and non-code sections are no-execute. Before 2026-11-11 only each section's own pages were mapped, and an import directory placed in a gap made `exec` fault in the kernel. The header pages are read-only data and never executable, as on Windows. A failed load unmaps every page it mapped and frees the frame of a page whose mapping failed. Limits: the whole aligned image lies between 4 GiB and the end of the user half (`PE_MIN_IMAGE_BASE` and `PE_MAX_IMAGE_END`, from [`memmap.h`](../../include/kernel/mm/memmap.h)), because the low 4 GiB is the identity map over kernel memory and anything higher is kernel or non-canonical; before 2026-11-11 only a 16 MiB floor applied, so a crafted `ImageBase` could map file bytes over kernel pages. Up to 96 sections and a 256 MiB mapped image. The file itself is capped lower: `SYS_EXEC` stages it in kernel heap and refuses anything over 512 KiB (`EXEC_KMALLOC_STAGE_MAX`); the 16 MiB `EXEC_MAX_IMAGE_SIZE` bounds only what the format dispatcher accepts ([`exec.h`](../../include/kernel/exec.h)).
- **Imports.** `pe_walk_imports()` (in `pe_validate.c`; the loader supplies the export tables and the page-aware IAT write) walks the import directory for up to 64 DLLs and 4,096 names each. Every function-name byte is read at most once per walk (a map of the bytes already read), so records that many imports share, from one DLL or several, load as they do on Windows and the work stays linear in the image; a DLL name may be up to 4,096 characters, a function name as long as the image allows. A by-name import found in a built-in table is written into the IAT as that function's **SSDT service number**, not as an address; anything else, including every import by ordinal, is written as 0.
- **Exception data.** The `.pdata` table is recorded with the module so [kernel exception dispatch](../kernel/exception-dispatch-seh.md) can unwind through it, and the module is added to the PEB loader lists.
- **Launch.** The new thread enters ring 3 with RCX pointing at the [PEB](../kernel/peb-teb-user-abi.md).

**System calls.** The `SYSCALL` fast path is already set up: `STAR`, `LSTAR` and `FMASK` are programmed in [`syscall_fast.c`](../../src/kernel/sched/syscall_fast.c) with the entry stub in [`syscall_entry.asm`](../../src/kernel/sched/syscall_entry.asm), and the GDT already puts user data (`0x18`) just below user code (`0x20`), the order `SYSRET` needs ([`gdt.h`](../../include/kernel/gdt.h)). `INT 0x80` and `INT 0x2E` still work too.

## What are its interfaces?

| Interface | Status |
| --- | --- |
| `pe_validate()`, `pe_load()`, PE32+ structures in `pe.h` | Shipped |
| Built-in import tables for `kernel32.dll` (14 names) and `ntdll.dll` (96 `Nt*` names) | Shipped; see [Win32 API Surface](win32-api-surface.md) |
| `SYSCALL`/`SYSRET` entry, `STAR`/`LSTAR`/`FMASK` | Shipped |
| Base relocations, ASLR | Planned |
| TLS directory, delay-load and bound imports, ordinal imports | Not handled |
| `crt0_pe.asm`, `kernel32_stub.c`, `libcrt.a` | Planned |

## How do I use it?

The loader is exercised by the kernel suite (`make test-exec`, which checks PE structure sizes, validation of good and bad images, section mapping, module registration and the `ImageBase` floor in [`test_exec.c`](../../src/kernel/test/test_exec.c)) and by a hand-assembled PE that exits with status 0 ([`test_loader_pe.c`](../../user/test/test_loader_pe.c)). A normal compiled Windows program cannot run yet: its calls through the IAT would jump to a service number or to 0.

## What is not implemented yet?

- [Fix Ring-3 User-Mode Execution](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#1-fix-ring-3-user-mode-execution): the MSR setup and GDT order are done; PE programs using `SYSCALL` directly is not yet proven
- [Windows x64 Syscall ABI](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#2-windows-x64-syscall-abi)
- [PE Header Structures](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#3-pe-header-structures) and [PE Loader Core](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#4-pe-loader-core): shipped in `pe.h` and `pe.c`. A failed `pe_load_ex` unmaps every page it mapped, and exec claims the preferred span before it replaces the caller, so a taken span refuses the exec instead of ending the caller.
- [Base Relocations](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#5-base-relocations), including loading a relocatable image at an alternate base when its preferred span is taken
- [Import Resolution](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#6-import-resolution): callable stubs instead of service numbers, and a clean failure for a missing import
- [PE Execution](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#7-pe-execution), [EXE Format Precedence](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#8-exe-format-precedence) and the [Minimal User-Mode Runtime](../../todo/10-platform-services/TODO-07-win32-pe-loader.md#9-minimal-user-mode-runtime)

## How does it compare with Windows 11 and Linux?

Windows 11 loads images in user mode with `ntdll`'s `Ldr*` routines, rebases them for ASLR, resolves imports against real DLLs and enters the kernel through `KiSystemCall64`. Linux runs PE programs only through Wine, which loads them in user space on top of the ELF system. Impossible OS loads PE32+ in the kernel as a first-class format beside ELF and EIF; today it maps and binds images but cannot yet run a compiled Windows program.

## See also

- [Native Win32 Execution and PE Loader roadmap](../../todo/10-platform-services/TODO-07-win32-pe-loader.md)
- [Binary Format System](../kernel/binary-format-system.md)
- [Win32 API Surface](win32-api-surface.md)
- [PEB, TEB and the User-Mode ABI](../kernel/peb-teb-user-abi.md)
- [Native API and the SSDT](../kernel/native-api-ssdt.md)
