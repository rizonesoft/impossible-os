#!/usr/bin/env python3
"""scripts/brand_contract.py: the icon and cursor contract Impossible Brand draws against.

Each test copies the contract's real inputs into a fixture tree, changes one thing,
and checks that the published contract follows it or that generation refuses it,
naming what is wrong. The validators are exercised with small synthetic files.
"""
from __future__ import annotations

import atexit
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from unittest import mock
import zlib

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("brand_contract", ROOT / "scripts" / "brand_contract.py")
bc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(bc)

CURSORS = sorted(p for p in (ROOT / "resources" / "cursors").iterdir() if p.is_file() and p.name != "COPYING")


_HEADER_TEMPLATE: Path | None = None


def _header_template() -> Path:
    global _HEADER_TEMPLATE
    if _HEADER_TEMPLATE is None:
        tpl = Path(tempfile.mkdtemp(prefix="brand-contract-hdrs-"))
        atexit.register(shutil.rmtree, tpl, True)
        shutil.copytree(ROOT / "include", tpl / "include")
        (tpl / "tools").mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / "tools" / "stb_image.h", tpl / "tools" / "stb_image.h")
        for hdr in (ROOT / "src").rglob("*.h"):
            rel = hdr.relative_to(ROOT)
            (tpl / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(hdr, tpl / rel)
        _HEADER_TEMPLATE = tpl
    return _HEADER_TEMPLATE


def _copy_or_link(src: Path, dst: Path) -> None:
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy(src, dst)


def make_tree(base: Path) -> Path:
    root = base / "repo"
    tpl = _header_template()
    for sub in ("include", "tools", "src"):
        if (tpl / sub).exists():
            shutil.copytree(tpl / sub, root / sub, copy_function=_copy_or_link, dirs_exist_ok=True)
    for rel in bc.INPUTS.values():
        dst = root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.exists():
            dst.unlink()
        shutil.copy(ROOT / rel, dst)
    shutil.copytree(ROOT / "resources" / "icons" / "src", root / "resources" / "icons" / "src")
    cursors = root / "resources" / "cursors"
    cursors.mkdir(parents=True)
    make = (ROOT / "Makefile").read_text()
    for src in bc._makefile_list(make, "CURSOR_SRCS"):
        shutil.copy(ROOT / src, root / src)
    return root


def _host_pids_with_token(token: str) -> list[int]:
    """Return host PIDs whose /proc/<pid>/cmdline has token as an exact NUL-delimited argv entry
    (never matching inside a wrapper's python -c source code)."""
    needle = token.encode("utf-8")
    me = os.getpid()
    found = []
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        pid = int(name)
        if pid == me:
            continue
        try:
            if needle in Path(f"/proc/{name}/cmdline").read_bytes().split(b"\0"):
                found.append(pid)
        except OSError:
            continue
    return found


def _host_pids_after_kill(token: str, timeout: float = 2.0) -> list[int]:
    """The PIDs still carrying token once a SIGKILL has had time to land: a killed process stays
    in /proc with its argv until the kernel finishes its exit, and an orphaned grandchild (the
    process-group fallback) is reaped by init on its own schedule, so an immediate scan races it."""
    import time
    deadline = time.monotonic() + timeout
    pids = _host_pids_with_token(token)
    while pids and time.monotonic() < deadline:
        time.sleep(0.02)
        pids = _host_pids_with_token(token)
    return pids


def edit(root: Path, rel: str, old: str, new: str, count: int = 1) -> None:
    path = root / rel
    text = path.read_text()
    assert old in text, (rel, old)
    path.write_text(text.replace(old, new, count))


def generate(root: Path) -> dict:
    return bc.generate(bc.Tree(root))


def refused(test: unittest.TestCase, root: Path, *needles: str) -> str:
    with test.assertRaises(bc.ContractError) as ctx:
        generate(root)
    test.assertNotIsInstance(ctx.exception, bc.ToolchainError)
    message = str(ctx.exception)
    for needle in needles:
        test.assertIn(needle, message)
    return message


def entry(contract: dict, name: str, provider: str) -> dict:
    found = [i for i in contract["icons"] if i["name"] == name and i["provider"] == provider]
    assert len(found) == 1, (name, provider, found)
    return found[0]


def xcursor(frames: list, extra: bytes = b"", toc_type: int = 0xFFFD0002) -> bytes:
    """frames: [(nominal, width, height, xhot, yhot, chunk_type)]; pixels are zero."""
    header = 16 + 12 * len(frames)
    toc, body, pos = b"", b"", header
    for nominal, w, h, hx, hy, ctype in frames:
        toc += struct.pack("<III", toc_type, nominal, pos)
        chunk = struct.pack("<IIIIIIIII", 36, ctype, nominal, 1, w, h, hx, hy, 0) + b"\0" * (w * h * 4)
        body += chunk
        pos += len(chunk)
    return struct.pack("<IIII", 0x72756358, 16, 0x10000, len(frames)) + toc + body + extra


IMG = 0xFFFD0002


class ContractGeneration(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="brand-contract-"))
        self.root = make_tree(self.tmp)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def literal(self, name: str) -> None:
        (self.root / "src" / "apps").mkdir(parents=True, exist_ok=True)
        (self.root / "src" / "apps" / "fixture.c").write_text(f'void f(void) {{ icon_get_by_name("{name}"); }}\n')

    def test_two_runs_are_byte_identical_and_the_repository_contract_is_current(self):
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True):
            first = bc.dumps(generate(self.root))
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True):
            second = bc.dumps(generate(self.root))
        self.assertEqual(first, second)
        # The committed contract against the whole repository (every caller under src/ and user/),
        # not the fixture, which copies only the fixed inputs.
        self.assertEqual(bc.dumps(generate(ROOT)), (ROOT / bc.CONTRACT).read_text())

    def test_a_literal_request_turns_wired_once_registered(self):
        self.literal("printer")
        printer = entry(generate(self.root), "printer", "colour")
        self.assertEqual(printer["missing"], ["irespack", "kernel_table"])
        self.assertFalse(printer["wired"])
        shutil.copy(self.root / "resources/icons/src/computer.svg", self.root / "resources/icons/src/printer.svg")
        edit(self.root, "include/icon_store.h", "    ICON_CONTROL_PANEL,\n", "    ICON_CONTROL_PANEL,\n    ICON_PRINTER,\n")
        edit(self.root, "src/kernel/icon_store.c", '"control_panel"\n', '"control_panel", "printer"\n')
        edit(self.root, "tools/irespack.c", '"control_panel",\n', '"control_panel", "printer",\n')
        printer = entry(generate(self.root), "printer", "colour")
        self.assertTrue(printer["wired"])
        self.assertEqual(printer["missing"], [])

    def test_glyph_names_are_glyphs_and_the_settings_pair_stays_two_entries(self):
        contract = generate(self.root)
        self.assertEqual(entry(contract, "cut", "glyph")["sources"], ["kernel_table"])
        colour = entry(contract, "settings", "colour")
        self.assertEqual(colour["used_for"], "The Settings app")
        self.assertNotIn("used_for", entry(contract, "settings", "glyph"))
        edit(self.root, "include/icon_store.h", "    ICON_CONTROL_PANEL,\n", "    ICON_CONTROL_PANEL,\n    ICON_SETTINGS_APP,\n")
        edit(self.root, "src/kernel/icon_store.c", '"control_panel"\n', '"control_panel", "settings"\n')
        edit(self.root, "tools/irespack.c", '"control_panel",\n', '"control_panel", "settings",\n')
        colour = entry(generate(self.root), "settings", "colour")
        self.assertEqual(colour["missing"], ["lookup"])
        self.assertEqual(colour["lookup"], "glyph")

    def test_a_spec_only_row_is_a_colour_entry_from_spec(self):
        self.assertEqual(entry(generate(self.root), "folder_downloads", "colour")["sources"], ["spec"])

    def test_an_enum_slot_without_a_name_is_refused(self):
        edit(self.root, "include/icon_store.h", "    ICON_CONTROL_PANEL,\n", "    ICON_CONTROL_PANEL,\n    ICON_SCANNER,\n")
        refused(self, self.root, "ICON_SCANNER", "zero-filled")

    def test_a_name_repeated_within_one_half_is_refused_naming_both(self):
        edit(self.root, "include/icon_store.h", "    ICON_CONTROL_PANEL,\n", "    ICON_CONTROL_PANEL,\n    ICON_AGAIN,\n")
        edit(self.root, "src/kernel/icon_store.c", '"control_panel"\n', '"control_panel", "folder_open"\n')
        refused(self, self.root, "ICON_FOLDER_OPEN", "ICON_AGAIN")

    def test_a_glyph_without_a_codepoint_is_refused(self):
        edit(self.root, "include/icon_store.h", "    ICON_FULLSCREEN,\n", "    ICON_FULLSCREEN,\n    ICON_RULER,\n")
        edit(self.root, "src/kernel/icon_store.c", '"pin", "clipboard", "fullscreen",', '"pin", "clipboard", "fullscreen", "ruler",')
        refused(self, self.root, "has no codepoint for ICON_RULER")

    def test_colour_names_longer_than_the_packer_keeps_are_refused(self):
        self.literal("n" * 63)
        generate(self.root)
        self.literal("n" * 64)
        refused(self, self.root, "64 bytes")

    def test_size_count_limits(self):
        sixteen = ", ".join(str(s) for s in range(1, 17))
        edit(self.root, "tools/irespack.c", "16, 24, 32, 48, 64, 72, 96, 128, 256", sixteen)
        self.assertEqual(len(generate(self.root)["sizes"]), 16)
        edit(self.root, "tools/irespack.c", sixteen, sixteen + ", 17")
        refused(self, self.root, "supported_sizes holds 17")

    def test_the_wire_format_caps_sizes_at_255(self):
        for rel, old in (("tools/irespack.c", "#define MAX_SIZES       16"), ("src/kernel/icon_store.c", "#define IRES_MAX_SIZES      16")):
            edit(self.root, rel, old, old.replace("16", "256"))
        edit(self.root, "src/kernel/icon_store.c", "static uint8_t      ires_size_count;", "static uint16_t     ires_size_count;")
        edit(self.root, "tools/irespack.c", '"folder_closed", "folder_open",\n    "file_default", "exe_default",\n    "dll_default", "text_file",\n'
             '    "computer", "recycle_bin_empty", "recycle_bin_full",\n    "control_panel",\n', '"folder_closed",\n')
        sizes = ", ".join(str(s) for s in range(1, 256))
        edit(self.root, "tools/irespack.c", "16, 24, 32, 48, 64, 72, 96, 128, 256", sizes)
        self.assertEqual(generate(self.root)["limits"]["ires_sizes"], 255)
        edit(self.root, "tools/irespack.c", sizes, sizes + ", 256")
        refused(self, self.root, "overflow")
        # Independently verify wire_sizes (255) bounds limits["ires_sizes"] when all other limits >= 256.
        base_ext = bc._compile_extractors(bc.Tree(ROOT))
        base_ext["pack"]["max_sizes"] = 256
        base_ext["pack"]["icon_data_sizes_len"] = 256
        base_ext["pack"]["size_count"] = 256
        base_ext["pack"]["supported_sizes"] = list(range(1, 257))
        base_ext["pack"]["accepted_icons"] = ["folder_closed", None]
        base_ext["pack"]["size_table_bytes"] = 256 * base_ext["pack"]["size_elem_bytes"]
        base_ext["pack"]["per_icon_sizes_bytes"] = 256 * base_ext["pack"]["wire_layout"][28]
        base_ext["icon"]["ires_max_sizes"] = 256
        base_ext["icon"]["ires_sizes_len"] = 256
        base_ext["icon"]["ires_icon_sizes_len"] = 256
        base_ext["icon"]["ires_size_count_max"] = 65535
        with mock.patch.object(bc, "_compile_extractors", return_value=base_ext):
            refused(self, self.root, "1 to 255 fit")

    def test_zero_and_unsorted_sizes_are_refused(self):
        edit(self.root, "tools/irespack.c", "16, 24, 32,", "0, 24, 32,")
        refused(self, self.root, "supported_sizes")

    def test_more_accepted_names_than_max_icons_are_refused(self):
        names = ", ".join(f'"extra_{i}"' for i in range(55))
        edit(self.root, "tools/irespack.c", '"control_panel",\n', f'"control_panel", {names},\n')
        refused(self, self.root, "MAX_ICONS")

    def test_the_name_table_buffer_binds_before_the_offset_limit(self):
        edit(self.root, "tools/irespack.c", "#define MAX_NAME_LEN    64", "#define MAX_NAME_LEN    65")
        names = ", ".join(f'"{chr(97 + i // 26)}{chr(97 + i % 26)}' + "x" * 62 + '"' for i in range(64))
        text = (self.root / "tools/irespack.c").read_text()
        text = re.sub(r"(accepted_icons\[\]\s*=\s*\{).*?(NULL)", lambda m: f"{m.group(1)}\n    {names},\n    {m.group(2)}", text, flags=re.S)
        (self.root / "tools/irespack.c").write_text(text)
        refused(self, self.root, "4160 name-table bytes; 4096 fit")

    def test_a_full_pack_over_the_loader_limit_is_refused(self):
        edit(self.root, "tools/irespack.c", "96, 128, 256", "96, 128, 256, 1024, 2048")
        refused(self, self.root, "the loader accepts")

    def test_limits_are_read_from_their_sources(self):
        edit(self.root, "tools/irespack.c", "#define MAX_ICONS       64", "#define MAX_ICONS       70")
        edit(self.root, "tools/mkfs-ixfs.c", "#define IXFS_MAX_NAME        252", "#define IXFS_MAX_NAME        200")
        limits = generate(self.root)["limits"]
        self.assertEqual((limits["pack_icons"], limits["guest_name_bytes"]), (70, 199))

    def test_a_token_missing_from_one_theme_is_refused(self):
        tokens = json.loads((self.root / "docs/design/tokens.json").read_text())
        del tokens["color"]["themes"]["light"]["card_bg"]
        (self.root / "docs/design/tokens.json").write_text(json.dumps(tokens))
        refused(self, self.root, "'light'", "card_bg")

    def test_token_values_are_published_in_svg_order(self):
        values = generate(self.root)["tokens"]["values"]["card_bg"]
        self.assertEqual(values["dark"], "#FFFFFF0D")

    def test_cursor_shapes_must_map_to_installed_files(self):
        edit(self.root, "include/cursor.h", "    CURSOR_COUNT", "    CURSOR_ZOOM,\n    CURSOR_COUNT")
        refused(self, self.root, "CURSOR_ZOOM")

    def test_a_mapped_cursor_file_missing_from_cursor_srcs_is_refused(self):
        edit(self.root, "Makefile", " \\\n               resources/cursors/not-allowed", "")
        refused(self, self.root, "CURSOR_FORBIDDEN")

    def test_a_kernel_only_directory_change_is_refused(self):
        edit(self.root, "src/kernel/drivers/cursor.c", '"C:\\\\Impossible\\\\System\\\\Cursors\\\\text"',
             '"C:\\\\Impossible\\\\Cursors\\\\text"')
        refused(self, self.root, "CURSOR_TEXT", "CURSOR_GUEST_DIR")

    def cursor_src(self, name: str) -> None:
        shutil.copy(ROOT / "resources/cursors/default", self.root / "resources/cursors" / name)
        edit(self.root, "Makefile", "resources/cursors/not-allowed", f"resources/cursors/not-allowed resources/cursors/{name}")

    def test_case_only_cursor_names_collide(self):
        self.cursor_src("Pointer")
        refused(self, self.root, "Pointer", "same guest file")

    def test_a_backslash_cursor_name_is_refused(self):
        self.cursor_src("arrow\\\\left")
        refused(self, self.root, "one guest path component")

    def test_guest_name_length(self):
        self.cursor_src("c" * 251)
        generate(self.root)
        self.cursor_src("d" * 252)
        refused(self, self.root, "252-byte name")

    def test_a_shipped_icon_outside_the_profile_is_refused(self):
        edit(self.root, "resources/icons/src/computer.svg", "</svg>", "<mask id=\"m\"/></svg>")
        refused(self, self.root, "computer.svg", "mask")

    def test_the_packer_list_must_end_in_one_null(self):
        edit(self.root, "tools/irespack.c", '    "control_panel",\n    NULL', '    NULL,\n    "control_panel"')
        refused(self, self.root, "exactly one NULL")

    def test_a_changed_frame_selection_refuses_until_the_rule_follows(self):
        driver = "src/kernel/drivers/cursor.c"
        text = (self.root / driver).read_text()
        parse = text.index("static int xcur_parse(")
        head, tail = text[:parse], text[parse:]
        (self.root / driver).write_text(head + tail.replace("if (diff < best_diff)", "if (diff <= best_diff)", 1))
        refused(self, self.root, "xcur_parse() changed")
        # A change that keeps every comparison but alters the winner (stop at the first eligible frame).
        (self.root / driver).write_text(head + tail.replace("found_any = 1;", "found_any = 1;\n            break;", 1))
        refused(self, self.root, "xcur_parse() changed")
        (self.root / driver).write_text(text.replace("&decoded[i]) == 0", "&decoded[0]) == 0"))
        refused(self, self.root, "cursor_init() changed")
        (self.root / driver).write_text(text.replace("gfx_surface_destroy_ex(&decoded[i]);", ""))
        refused(self, self.root, "cursor_init() changed")

    def test_loader_and_packer_behaviour_is_pinned(self):
        store = (self.root / "src/kernel/icon_store.c").read_text()
        edit(self.root, "src/kernel/icon_store.c", "size > IRES_MAX_FILE_BYTES", "size >= IRES_MAX_FILE_BYTES")
        refused(self, self.root, "ires_load() changed")
        (self.root / "src/kernel/icon_store.c").write_text(store)
        edit(self.root, "tools/irespack.c", "#define SIZE_COUNT (sizeof(supported_sizes) / sizeof(supported_sizes[0]))",
             "#define SIZE_COUNT 8")
        refused(self, self.root, "SIZE_COUNT (8) must equal the length")

    def test_wire_constants_and_the_size_count_macro(self):
        edit(self.root, "tools/irespack.c", "#define IRES_VERSION    1", "#define IRES_VERSION    2")
        refused(self, self.root, "disagree on IRES_VERSION")
        edit(self.root, "tools/irespack.c", "#define IRES_VERSION    2", "#define IRES_VERSION    1")
        edit(self.root, "tools/irespack.c", "sizeof(supported_sizes[0]))", "sizeof(supported_sizes[0])) - 1")
        refused(self, self.root, "SIZE_COUNT must be fully parenthesised")
        edit(self.root, "tools/irespack.c", "(sizeof(supported_sizes) / sizeof(supported_sizes[0])) - 1",
             "((sizeof(supported_sizes) / sizeof(supported_sizes[0])) - 1)")
        refused(self, self.root, "SIZE_COUNT (8) must equal the length")

    def test_forms_the_reader_does_not_model_are_refused(self):
        cases = [
            ("tools/irespack.c", "    uint32_t magic;         /* 0x53455249 = \"IRES\" */\n",
             "    uint32_t magic;         /* 0x53455249 = \"IRES\" */\n    uint16_t extra;\n", "define ires_header_t differently"),
            ("tools/irespack.c", "supported_sizes[] = {", "supported_sizes[10] = {", "supported_sizes must be unique, ascending"),
            ("Makefile", "CURSOR_GUEST_DIR := Impossible/System/Cursors\n",
             "CURSOR_GUEST_DIR := Impossible/System/Cursors\nCURSOR_SRCS += resources/cursors/COPYING\n", "CURSOR_SRCS must be assigned"),
        ]
        for rel, old, new, needle in cases:
            original = (self.root / rel).read_text()
            edit(self.root, rel, old, new)
            refused(self, self.root, needle)
            (self.root / rel).write_text(original)
        generate(self.root)

    def test_preprocessor_and_make_forms_are_refused(self):
        cases = [
            ("include/cursor.h", "#define CURSOR_MAX_SIZE  48", "#define CURSOR_MAX_SIZE  48\n#undef CURSOR_MAX_SIZE\n#define CURSOR_MAX_SIZE 16",
             "actively #undef'd"),
            ("include/cursor.h", "#define CURSOR_MAX_SIZE  48", "#ifdef SMALL\n#define CURSOR_MAX_SIZE  48\n#endif",
             "CURSOR_MAX_SIZE"),
            ("Makefile", "## sysroot-cursors:", "sysroot-cursors: CURSOR_SRCS := resources/cursors/default\n## sysroot-cursors:",
             "CURSOR_SRCS must be assigned"),
            ("src/kernel/icon_store.c", "system_icon_t icon_get_by_name(const char *name)\n{",
             "system_icon_t icon_get_by_name(const char *name)\n{\n    (void)0;", "icon_get_by_name() changed"),
        ]
        for rel, old, new, needle in cases:
            original = (self.root / rel).read_text()
            edit(self.root, rel, old, new)
            refused(self, self.root, needle)
            (self.root / rel).write_text(original)
        generate(self.root)

    def test_arithmetic_is_limited_to_forms_c_and_python_agree_on(self):
        # Parenthesised constant arithmetic in C now evaluates to the exact compiled value.
        packer = (self.root / "tools/irespack.c").read_text()
        edit(self.root, "tools/irespack.c", "    16, 24, 32,", "    (16 + 0), 24, 32,")
        self.assertEqual(generate(self.root)["sizes"][0], 16)
        (self.root / "tools/irespack.c").write_text(packer)

        cases = [
            ("src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24", "#define XCUR_TARGET_SIZE 12 + 12",
             "fully parenthesised"),
            ("src/kernel/icon_store.c", "#define IRES_COLOR_COUNT    (ICON_COLOR_COUNT - ICON_MONO_COUNT)",
             "#define IRES_COLOR_COUNT    (ICON_COLOR_COUNT - ICON_MONO_COUNT - 1)", "IRES_COLOR_COUNT must equal"),
            ("tools/irespack.c", "#define SIZE_COUNT (sizeof(supported_sizes) / sizeof(supported_sizes[0]))",
             "#if 0\n#define SIZE_COUNT (sizeof(supported_sizes) / sizeof(supported_sizes[0]))\n#endif", "SIZE_COUNT"),
            ("Makefile", "CURSOR_GUEST_DIR := Impossible/System/Cursors",
             "ifeq ($(NEVER),yes)\nCURSOR_GUEST_DIR := Impossible/System/Cursors\nendif", "inside a Make conditional"),
        ]
        for rel, old, new, needle in cases:
            original = (self.root / rel).read_text()
            edit(self.root, rel, old, new)
            refused(self, self.root, needle)
            (self.root / rel).write_text(original)
        generate(self.root)
        # Whitelist grammar and layout/extent digest pins have been removed.
        for removed in ("int_expr", "LAYOUT_PINS", "EXTENT_PINS", "DECLARATIONS"):
            self.assertFalse(hasattr(bc, removed), removed)

    def test_extents_widths_and_spellings_c_reads_differently(self):
        # Octal literal yields its exact compiled value (016 == 14), never stale 16.
        packer = (self.root / "tools/irespack.c").read_text()
        edit(self.root, "tools/irespack.c", "    16, 24, 32,", "    016, 24, 32,")
        self.assertEqual(generate(self.root)["sizes"][0], 14)
        (self.root / "tools/irespack.c").write_text(packer)

        # Continued line comment splices out folder_closed and folder_open in C; the contract reflects compiled truth.
        edit(self.root, "tools/irespack.c", '    "folder_closed", "folder_open",', '    // note \\\n    "folder_closed", "folder_open",')
        contract = generate(self.root)
        self.assertIn("irespack", entry(contract, "folder_closed", "colour")["missing"])
        self.assertIn("irespack", entry(contract, "folder_open", "colour")["missing"])
        (self.root / "tools/irespack.c").write_text(packer)

        cases = [
            ("src/kernel/icon_store.c", "static uint16_t     ires_sizes[IRES_MAX_SIZES];", "static uint16_t     ires_sizes[1];", "ires_sizes"),
            ("tools/irespack.c", "    } sizes[MAX_SIZES];", "    } sizes[1];", "icon_data_t.sizes[] holds 1"),
            ("src/kernel/drivers/cursor.c", "#define XCUR_MAX_FILE    (512 * 1024)",
             "#define XCUR_MAX_FILE    (0x10000 * 0x10000 + 524288)", "integer-overflow"),
        ]
        for rel, old, new, needle in cases:
            original = (self.root / rel).read_text()
            edit(self.root, rel, old, new)
            refused(self, self.root, needle)
            (self.root / rel).write_text(original)
        for rel, old in (("tools/irespack.c", "#define IRES_VERSION    1"), ("src/kernel/icon_store.c", "#define IRES_VERSION        1")):
            edit(self.root, rel, old, old.replace("1", "65536"))
        refused(self, self.root, "IRES_VERSION", "overflow")

    def test_shipped_sources_codepoints_and_conditional_calls(self):
        source = (self.root / "resources/icons/src/computer.svg").read_text()
        (self.root / "resources/icons/src/computer.svg").write_text(
            re.sub(r'fill="#[0-9A-Fa-f]+"', 'fill="var(--accent)"', source, count=1))
        refused(self, self.root, "computer.svg", "literal colours only")        # the OS converter renders it as written
        (self.root / "resources/icons/src/computer.svg").write_text(source)
        codepoints = (self.root / "include/generated/fluent_codepoints.h").read_text()
        edit(self.root, "include/generated/fluent_codepoints.h", "0xf33a,", "0x100000000,")
        refused(self, self.root, "constant-conversion")
        (self.root / "include/generated/fluent_codepoints.h").write_text(codepoints)
        (self.root / "src/apps").mkdir(parents=True, exist_ok=True)
        (self.root / "src/apps/disabled.c").write_text('#if 0\nvoid f(void) { icon_get_by_name("printer"); }\n#endif\n')
        refused(self, self.root, "conditional block")

    def test_clean_checkout_stale_compile_db_and_missing_toolchain(self):
        # Clean checkout (no compile_commands.json) succeeds identically.
        self.assertFalse((self.root / "compile_commands.json").exists())
        clean = generate(self.root)
        # Stale / bogus compile_commands.json cannot poison or break extraction.
        (self.root / "compile_commands.json").write_text('[{"directory": "/nonexistent", "file": "src/kernel/icon_store.c", "arguments": ["false"]}]')
        self.assertEqual(generate(self.root), clean)
        # Missing toolchain raises ToolchainError explicitly (never masked as a refusal).
        with mock.patch.object(bc, "_which_bounded", return_value=None):
            with self.assertRaises(bc.ToolchainError):
                generate(self.root)

    def test_plus_zero_macros_redefs_width_narrowing_cutoff_and_context(self):
        # P1: + 0 unparenthesised macros are refused for both CURSOR_MAX_SIZE and SIZE_COUNT.
        cur_h = (self.root / "include/cursor.h").read_text()
        edit(self.root, "include/cursor.h", "#define CURSOR_MAX_SIZE  48", "#define CURSOR_MAX_SIZE  48 + 0")
        refused(self, self.root, "CURSOR_MAX_SIZE must be fully parenthesised")
        (self.root / "include/cursor.h").write_text(cur_h)

        packer = (self.root / "tools/irespack.c").read_text()
        edit(self.root, "tools/irespack.c", "#define SIZE_COUNT (sizeof(supported_sizes) / sizeof(supported_sizes[0]))",
             "#define SIZE_COUNT 9 + 0")
        refused(self, self.root, "SIZE_COUNT must be fully parenthesised")
        (self.root / "tools/irespack.c").write_text(packer)

        # P2: __OPTIMIZE__ production context is preserved from Makefile (-O2).
        cur_c = (self.root / "src/kernel/drivers/cursor.c").read_text()
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#ifdef __OPTIMIZE__\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 32)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P2: Redefining a contract macro after its consumer function is refused.
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24", "#define XCUR_TARGET_SIZE 32")
        (self.root / "src/kernel/drivers/cursor.c").write_text(
            (self.root / "src/kernel/drivers/cursor.c").read_text() + "\n#undef XCUR_TARGET_SIZE\n#define XCUR_TARGET_SIZE 24\n")
        refused(self, self.root, "XCUR_TARGET_SIZE", "late #undef")
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P2: Narrowing ires_size_entry_t.width to uint8_t on BOTH sides is refused (256 overflows uint8_t).
        store = (self.root / "src/kernel/icon_store.c").read_text()
        edit(self.root, "tools/irespack.c", "    uint16_t width;\n    uint16_t height;\n} ires_size_entry_t;",
             "    uint8_t width;\n    uint16_t height;\n} ires_size_entry_t;")
        edit(self.root, "src/kernel/icon_store.c", "    uint16_t width;\n    uint16_t height;\n} ires_size_entry_t;",
             "    uint8_t width;\n    uint16_t height;\n} ires_size_entry_t;")
        refused(self, self.root, "compiler refused extractor TU")
        (self.root / "tools/irespack.c").write_text(packer)
        (self.root / "src/kernel/icon_store.c").write_text(store)

        # P2: Narrowing loader ires_sizes[] element type from uint16_t to uint8_t is refused.
        edit(self.root, "src/kernel/icon_store.c", "static uint16_t     ires_sizes[IRES_MAX_SIZES];",
             "static uint8_t      ires_sizes[IRES_MAX_SIZES];")
        refused(self, self.root, "1 to 255")
        (self.root / "src/kernel/icon_store.c").write_text(store)

        # P3: Equivalent decimal and signed (-1) spellings of XCUR_DIST_CUTOFF compile to 0xFFFFFFFF.
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_DIST_CUTOFF 0xffffffffu",
             "#define XCUR_DIST_CUTOFF 4294967295u")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["distance_cutoff"], 0xFFFFFFFF)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_DIST_CUTOFF 0xffffffffu",
             "#define XCUR_DIST_CUTOFF (-1)")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["distance_cutoff"], 0xFFFFFFFF)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P1: Narrowing icon_data_t.sizes[].byte_count to uint16_t is refused (256*256*4 overflows uint16_t).
        edit(self.root, "tools/irespack.c", "        uint32_t byte_count;", "        uint16_t byte_count;")
        refused(self, self.root, "byte_count", "cannot hold pixel payloads")
        (self.root / "tools/irespack.c").write_text(packer)

        # P2: Production __SSP_STRONG__ preprocessing flag is preserved from Makefile.
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#ifdef __SSP_STRONG__\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 32)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P2: Indirect macro redefinition (XCUR_TARGET_SIZE -> PREFERRED redefined after xcur_parse) is refused.
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#define PREFERRED 32\n#define XCUR_TARGET_SIZE PREFERRED")
        (self.root / "src/kernel/drivers/cursor.c").write_text(
            (self.root / "src/kernel/drivers/cursor.c").read_text() + "\n#undef PREFERRED\n#define PREFERRED 24\n")
        refused(self, self.root, "PREFERRED", "late #undef")
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P2: _Bool size_count on packer (or both sides) is refused at compile time by _Generic.
        edit(self.root, "tools/irespack.c", "    uint8_t  size_count;", "    _Bool    size_count;")
        refused(self, self.root, "compiler refused extractor TU")
        (self.root / "tools/irespack.c").write_text(packer)

        # P1: Late macro definition (direct or via late #include <sys/param.h>) after consumer code is refused.
        edit(self.root, "tools/irespack.c", "#define IRES_NAME_TABLE_MAX 4096",
             "enum { TABLE_BYTES = 64 };\n#define IRES_NAME_TABLE_MAX TABLE_BYTES")
        (self.root / "tools/irespack.c").write_text(
            (self.root / "tools/irespack.c").read_text() + "\n#define TABLE_BYTES 4096\n")
        refused(self, self.root, "late #define TABLE_BYTES")
        (self.root / "tools/irespack.c").write_text(packer)

        edit(self.root, "tools/irespack.c", "#define IRES_NAME_TABLE_MAX 4096",
             "enum { MAXPATHLEN = 64 };\n#define IRES_NAME_TABLE_MAX MAXPATHLEN")
        (self.root / "tools/irespack.c").write_text(
            (self.root / "tools/irespack.c").read_text() + "\n#include <sys/param.h>\n")
        refused(self, self.root, "late #define")
        (self.root / "tools/irespack.c").write_text(packer)

        # P1: Widened uint16_t size_count header still refuses 256 sizes while loader ires_size_count is uint8_t,
        # and accepts 256 once loader storage is also widened to uint16_t.
        for rel, old in (("tools/irespack.c", "#define MAX_SIZES       16"), ("src/kernel/icon_store.c", "#define IRES_MAX_SIZES      16")):
            edit(self.root, rel, old, old.replace("16", "256"))
        for rel in ("tools/irespack.c", "src/kernel/icon_store.c"):
            edit(self.root, rel, "    uint8_t  size_count;", "    uint16_t size_count;")
        edit(self.root, "tools/irespack.c", '"folder_closed", "folder_open",\n    "file_default", "exe_default",\n    "dll_default", "text_file",\n'
             '    "computer", "recycle_bin_empty", "recycle_bin_full",\n    "control_panel",\n', '"folder_closed",\n')
        sizes256 = ", ".join(str(s) for s in range(1, 257))
        edit(self.root, "tools/irespack.c", "16, 24, 32, 48, 64, 72, 96, 128, 256", sizes256)
        # First with narrow uint8_t loader storage (using a clean uint8_t cap clamp so icon_store compiles):
        edit(self.root, "src/kernel/icon_store.c", "#define IRES_MAX_SIZES      256", "#define IRES_MAX_SIZES      255")
        refused(self, self.root, "1 to 255 fit")
        edit(self.root, "src/kernel/icon_store.c", "#define IRES_MAX_SIZES      255", "#define IRES_MAX_SIZES      256")
        edit(self.root, "src/kernel/icon_store.c", "static uint8_t      ires_size_count;", "static uint16_t     ires_size_count;")
        self.assertEqual(generate(self.root)["limits"]["ires_sizes"], 256)
        (self.root / "tools/irespack.c").write_text(packer)
        (self.root / "src/kernel/icon_store.c").write_text(store)

        # P1 & P2: Same-size reduced-precision wire/packer fields (unsigned _BitInt(17), signed _BitInt(9)) are refused.
        edit(self.root, "src/kernel/icon_store.c", "    uint32_t data_offset;", "    unsigned _BitInt(17) data_offset;")
        refused(self, self.root, "compiler refused extractor TU")
        (self.root / "src/kernel/icon_store.c").write_text(store)

        edit(self.root, "tools/irespack.c", "        int      width;", "        signed _BitInt(9) width;")
        refused(self, self.root, "compiler refused extractor TU")
        (self.root / "tools/irespack.c").write_text(packer)

        # P2: Extractor include search path matches production in BOTH working tree and --staged
        # (<include/cursor.h> is absent; tracked <libs/lz4/lz4.h> is present; build-time generated headers are refused).
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#if __has_include(<include/cursor.h>)\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 24)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#if __has_include(<boot_proto_sha.h>)\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif")
        refused(self, self.root, "build-time generated header", "boot_proto_sha.h")
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             '#define GEN "boot_proto_sha.h"\n#if __has_include(GEN)\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif')
        refused(self, self.root, "boot_proto_sha.h")
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             '#if __has_include(<libs/lz4/lz4.h>) && __has_include("../../libs/lz4/lz4.h")\n'
             '#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif')
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 32)
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertEqual(bc.generate(bc.Tree(self.root, staged=True))["cursors"]["rules"]["target_size"], 32)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P2: Location-dependent __LINE__ macro is refused.
        edit(self.root, "tools/irespack.c", "#define IRES_NAME_TABLE_MAX 4096",
             "#define IRES_NAME_TABLE_MAX (__LINE__ < 300 ? 64 : 4096)")
        refused(self, self.root, "__LINE__/__COUNTER__")
        (self.root / "tools/irespack.c").write_text(packer)

        # P2: Target-specific HOST_CC addition on $(BUILD_DIR)/tools/mkfs-ixfs reaches mkfs extraction.
        mk_orig = (self.root / "Makefile").read_text()
        mkfs_orig = (self.root / "tools/mkfs-ixfs.c").read_text()
        edit(self.root, "Makefile", "$(BUILD_DIR)/tools/mkfs-ixfs: tools/mkfs-ixfs.c",
             "$(BUILD_DIR)/tools/mkfs-ixfs: HOST_CC += -DTEST_MKFS_MAX=100\n$(BUILD_DIR)/tools/mkfs-ixfs: tools/mkfs-ixfs.c")
        edit(self.root, "tools/mkfs-ixfs.c", "#define IXFS_MAX_NAME        252",
             "#ifdef TEST_MKFS_MAX\n#define IXFS_MAX_NAME        TEST_MKFS_MAX\n#else\n#define IXFS_MAX_NAME        252\n#endif")
        self.assertEqual(generate(self.root)["limits"]["guest_name_bytes"], 99)
        (self.root / "Makefile").write_text(mk_orig)
        (self.root / "tools/mkfs-ixfs.c").write_text(mkfs_orig)

        # P1: __INCLUDE_LEVEL__ == 0 AND __FILE__ == "tools/irespack.c" match production directly.
        edit(self.root, "tools/irespack.c", "#define IRES_NAME_TABLE_MAX 4096",
             "#if __INCLUDE_LEVEL__ > 0\n#define IRES_NAME_TABLE_MAX 4096\n#else\n#define IRES_NAME_TABLE_MAX 64\n#endif")
        refused(self, self.root, "64 fit")
        (self.root / "tools/irespack.c").write_text(packer)

        edit(self.root, "tools/irespack.c", "#define IRES_NAME_TABLE_MAX 4096",
             '#define IRES_NAME_TABLE_MAX (sizeof(__FILE__) == sizeof("tools/irespack.c") ? 64 : 4096)')
        refused(self, self.root, "64 fit")
        (self.root / "tools/irespack.c").write_text(packer)

        # P1: scalar_storage_order("big-endian") on packer ires_header_t is refused by wire-specimen comparison.
        edit(self.root, "tools/irespack.c", "typedef struct __attribute__((packed)) {",
             'typedef struct __attribute__((packed, scalar_storage_order("big-endian"))) {')
        refused(self, self.root, "incompatible byte order")
        (self.root / "tools/irespack.c").write_text(packer)

        # P2: Target-specific KERNEL_TU_FLAGS additions on $(BUILD_DIR)/kernel/drivers/cursor.o reach extraction.
        mk_orig = (self.root / "Makefile").read_text()
        edit(self.root, "Makefile", "KERNEL_TU_FLAGS = $(CFLAGS)",
             "$(BUILD_DIR)/kernel/drivers/cursor.o: KERNEL_TU_FLAGS += -DTEST_TU_TARGET=32\nKERNEL_TU_FLAGS = $(CFLAGS)")
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24",
             "#ifdef TEST_TU_TARGET\n#define XCUR_TARGET_SIZE 32\n#else\n#define XCUR_TARGET_SIZE 24\n#endif")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 32)
        (self.root / "Makefile").write_text(mk_orig)
        (self.root / "src/kernel/drivers/cursor.c").write_text(cur_c)

        # P3: Isolate loader_size_count_max with every other size limit at >= 256.
        base_ext = bc._compile_extractors(bc.Tree(self.root))
        base_ext["pack"]["max_sizes"] = 256
        base_ext["pack"]["icon_data_sizes_len"] = 256
        base_ext["pack"]["size_count"] = 256
        base_ext["pack"]["supported_sizes"] = list(range(1, 257))
        base_ext["pack"]["accepted_icons"] = ["folder_closed", None]
        base_ext["pack"]["size_table_bytes"] = 256 * base_ext["pack"]["size_elem_bytes"]
        base_ext["pack"]["per_icon_sizes_bytes"] = 256 * base_ext["pack"]["wire_layout"][28]
        wl = list(base_ext["pack"]["wire_layout"])
        wl[20] = 65535  # ires_header_t.size_count max = uint16_t
        base_ext["pack"]["wire_layout"] = tuple(wl)
        base_ext["icon"]["wire_layout"] = tuple(wl)
        base_ext["icon"]["ires_max_sizes"] = 256
        base_ext["icon"]["ires_sizes_len"] = 256
        base_ext["icon"]["ires_icon_sizes_len"] = 256
        base_ext["icon"]["ires_size_count_max"] = 255
        with mock.patch.object(bc, "_compile_extractors", return_value=base_ext):
            refused(self, self.root, "1 to 255 fit")
        base_ext["icon"]["ires_size_count_max"] = 65535
        with mock.patch.object(bc, "_compile_extractors", return_value=base_ext):
            self.assertEqual(generate(self.root)["limits"]["ires_sizes"], 256)

    def test_parallel_compiler_failure_reaps_sibling_process_groups(self):
        # P3: Both sibling failure (with an exited wrapper leaving a sleeping grandchild) and
        # enclosing process-group SIGKILL (including setsid-detached workers) terminate all descendants.
        import signal
        import sys
        import time
        import uuid
        wrapper_pidfile = self.tmp / "wrapper.pid"
        child_pidfile = self.tmp / "child.pid"
        tok_sib = f"bc_sib_{uuid.uuid4().hex}"
        fake_fail = self.tmp / "fake_fail.sh"
        fake_sleep = self.tmp / "fake_sleep.sh"
        fake_fail.write_text(
            f"#!/bin/sh\ni=0\nwhile [ ! -f '{child_pidfile}' ] && [ $i -lt 50 ]; do sleep 0.05; i=$((i+1)); done\nsleep 0.1\nexit 1\n"
        )
        fake_sleep.write_text(
            f"#!/bin/sh\necho $$ > '{wrapper_pidfile}'\n"
            f"'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_sib}' &\n"
            f"echo $! > '{child_pidfile}'\nexit 0\n"
        )
        fake_fail.chmod(0o755)
        fake_sleep.chmod(0o755)
        real_tu_spec = bc._tu_spec
        def patched_spec(snap, env, kind, *args, **kwargs):
            cc, flags = real_tu_spec(snap, env, kind, *args, **kwargs)
            if kind == "icon":
                return [str(fake_fail)], []
            if kind == "packer":
                return [str(fake_sleep)], []
            return cc, flags
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True), \
             mock.patch.object(bc, "_tu_spec", side_effect=patched_spec), \
             mock.patch.object(bc, "_check_macro_redefinitions", return_value="mock-pre"), \
             mock.patch.object(bc, "_check_gen_header_canary", return_value=None), \
             mock.patch.object(bc, "_preprocessed_enum_members", return_value=["ICON_MONO_COUNT"]):
            with self.assertRaises(bc.ContractError):
                bc._compile_extractors(bc.Tree(self.root))
        self.assertTrue(wrapper_pidfile.exists(), "sleeper wrapper was never launched")
        self.assertTrue(child_pidfile.exists(), "sleeper descendant was never launched")
        self.assertEqual(_host_pids_after_kill(tok_sib), [], "sibling descendant survived cancellation")

        # Enclosing process-group SIGKILL (matching lane_bus._run_gate_pgroup) also kills BOTH
        # ordinary children AND setsid()-detached workers atomically when PID namespaces are active.
        if bc._resolve_pidns_tools()[0] == "pidns":
            enc_child = self.tmp / "enc_child.pid"
            tok_enc = f"bc_enc_{uuid.uuid4().hex}"
            tok_enc_det = f"bc_enc_det_{uuid.uuid4().hex}"
            enc_py = (
                f"import subprocess, sys, time\n"
                f"subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)', {tok_enc!r}])\n"
                f"subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)', {tok_enc_det!r}], start_new_session=True)\n"
                f"open({str(enc_child)!r}, 'w').write('ready')\n"
                f"time.sleep(30)\n"
            )
            runner = subprocess.Popen(
                [sys.executable, "-c",
                 f"import importlib.util, sys; s=importlib.util.spec_from_file_location('bc', '{ROOT / 'scripts/brand_contract.py'}'); "
                 f"m=importlib.util.module_from_spec(s); s.loader.exec_module(m); m._run_bounded([sys.executable, '-c', {enc_py!r}], timeout=30)"],
                start_new_session=True,
            )
            try:
                deadline = time.monotonic() + 5
                while (not enc_child.exists() or not _host_pids_with_token(tok_enc_det)) and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertTrue(enc_child.exists(), "enclosing descendant never started")
                self.assertTrue(_host_pids_with_token(tok_enc_det), "detached enclosing worker never started")
                os.killpg(runner.pid, signal.SIGKILL)
                runner.wait(timeout=5)
                t_dead = time.monotonic() + 2.0
                while (_host_pids_with_token(tok_enc) or _host_pids_with_token(tok_enc_det)) and time.monotonic() < t_dead:
                    time.sleep(0.02)
                self.assertEqual(_host_pids_after_kill(tok_enc), [])
                self.assertEqual(_host_pids_after_kill(tok_enc_det), [])
            finally:
                if runner.poll() is None:
                    try:
                        os.killpg(runner.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    runner.wait(timeout=5)

        # P3: Non-UTF-8 child process name is still discovered and killed cleanly.
        bad_pid = self.tmp / "nonutf8.pid"
        tok_nonutf8 = f"bc_nonutf8_{uuid.uuid4().hex}"
        nonutf8_py = (
            f"import ctypes, os, time\n"
            f"ctypes.CDLL('libc.so.6').prctl(15, b'bc\\xffchild\\x00', 0, 0, 0)\n"
            f"open('{bad_pid}', 'w').write('ready')\n"
            f"time.sleep(30)\n"
        )
        sup = bc._spawn_supervised([sys.executable, "-c", nonutf8_py, tok_nonutf8])
        try:
            deadline = time.monotonic() + 5
            while not bad_pid.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(bad_pid.exists(), "non-UTF-8 child never started")
        finally:
            bc._reap_process_tree(sup)
        self.assertEqual(_host_pids_after_kill(tok_nonutf8), [])

        # P3: Fork-during-cancellation: wrapper continuously forks short-lived sleepers while alive
        # (bounded to 50 iterations); cancellation terminates all late-forked children atomically.
        fork_log = self.tmp / "forked.pids"
        tok_fork = f"bc_fork_{uuid.uuid4().hex}"
        fork_sh = self.tmp / "fork_loop.sh"
        fork_sh.write_text(
            f"#!/bin/sh\ni=0\nwhile [ $i -lt 50 ]; do '{sys.executable}' -c 'import time; time.sleep(30)' '{tok_fork}' & "
            f"echo $! >> '{fork_log}'; sleep 0.02; i=$((i+1)); done\n"
        )
        fork_sh.chmod(0o755)
        sup2 = bc._spawn_supervised([str(fork_sh)])
        try:
            deadline = time.monotonic() + 5
            while (not fork_log.exists() or len(fork_log.read_text().splitlines()) < 3) and time.monotonic() < deadline:
                time.sleep(0.02)
            self.assertTrue(fork_log.exists(), "fork loop never spawned children")
        finally:
            bc._reap_process_tree(sup2)
        self.assertEqual(_host_pids_after_kill(tok_fork), [])

        # P2: sysroot-icons Makefile recipe propagates packer failure and never copies stale build/icons.ires.
        mk_build = self.tmp / "mk_fail_build"
        (mk_build / "tools").mkdir(parents=True, exist_ok=True)
        (mk_build / "sysroot/Impossible/Icons").mkdir(parents=True, exist_ok=True)
        (mk_build / "sysroot/.dirs-stamp").write_text("")
        (mk_build / "icons.ires").write_bytes(b"STALE")
        fake_pack = mk_build / "tools/irespack"
        fake_pack.write_text("#!/bin/sh\nexit 1\n")
        fake_pack.chmod(0o755)
        r = subprocess.run(
            ["make", "-s", "-o", "host-tools", f"BUILD_DIR={mk_build}", f"ICON_SRCS={ROOT / 'resources/icons/src/computer.svg'}",
             f"{mk_build}/sysroot/Impossible/Icons/icons.ires"],
            cwd=ROOT, capture_output=True, text=True, timeout=60,
        )
        self.assertNotEqual(r.returncode, 0, "sysroot-icons must fail when irespack exits non-zero")
        self.assertFalse((mk_build / "sysroot/Impossible/Icons/icons.ires").exists(), "stale icons.ires was copied")

    def test_reversed_order_parallel_compiler_failure_cancels_stalled_first_sibling(self):
        # P2: When the first launched compiler stalls and a later compiler fails immediately,
        # concurrent draining cancels and reaps the stalled first compiler without waiting for the deadline.
        import sys
        import time
        import uuid
        child_pidfile = self.tmp / "rev_child.pid"
        tok_rev = f"bc_rev_{uuid.uuid4().hex}"
        fake_stall = self.tmp / "rev_stall.sh"
        fake_fail = self.tmp / "rev_fail.sh"
        fake_stall.write_text(
            f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_rev}' &\necho $! > '{child_pidfile}'\nwait\n"
        )
        fake_fail.write_text(
            f"#!/bin/sh\ni=0\nwhile [ ! -f '{child_pidfile}' ] && [ $i -lt 50 ]; do sleep 0.05; i=$((i+1)); done\nexit 1\n"
        )
        fake_stall.chmod(0o755)
        fake_fail.chmod(0o755)
        real_tu_spec = bc._tu_spec
        def patched_spec(snap, env, kind, *args, **kwargs):
            if kind == "icon":
                return [str(fake_stall)], []
            if kind == "packer":
                return [str(fake_fail)], []
            return [str(fake_stall)], []
        t0 = time.monotonic()
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True), \
             mock.patch.object(bc, "_tu_spec", side_effect=patched_spec), \
             mock.patch.object(bc, "_check_macro_redefinitions", return_value="mock-pre"), \
             mock.patch.object(bc, "_check_gen_header_canary", return_value=None), \
             mock.patch.object(bc, "_preprocessed_enum_members", return_value=["ICON_MONO_COUNT"]):
            with self.assertRaises(bc.ContractError):
                bc._compile_extractors(bc.Tree(self.root))
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 5.0, f"later compiler failure was masked by stalled first compiler ({elapsed:.2f}s)")
        self.assertTrue(child_pidfile.exists(), "stalled first compiler descendant never started")
        self.assertEqual(_host_pids_after_kill(tok_rev), [])

        # P2: Invalid UTF-8 diagnostics from a failing compiler with a stalled sibling must fail fast
        # without raising UnicodeDecodeError or waiting for ThreadPoolExecutor to drain the stalled sibling.
        bad_utf8_child = self.tmp / "utf8_stall.pid"
        tok_utf8 = f"bc_utf8_{uuid.uuid4().hex}"
        fake_stall2 = self.tmp / "utf8_stall.sh"
        fake_utf8_fail = self.tmp / "utf8_fail.sh"
        fake_stall2.write_text(
            f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_utf8}' &\necho $! > '{bad_utf8_child}'\nwait\n"
        )
        fake_utf8_fail.write_text(
            f"#!/bin/sh\ni=0\nwhile [ ! -f '{bad_utf8_child}' ] && [ $i -lt 50 ]; do sleep 0.05; i=$((i+1)); done\n"
            f"printf '\\377\\376 bad diag\\n' >&2\nexit 1\n"
        )
        fake_stall2.chmod(0o755)
        fake_utf8_fail.chmod(0o755)
        def patched_utf8(snap, env, kind, *args, **kwargs):
            if kind == "icon":
                return [str(fake_stall2)], []
            if kind == "packer":
                return [str(fake_utf8_fail)], []
            return [str(fake_stall2)], []
        t0 = time.monotonic()
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True), \
             mock.patch.object(bc, "_tu_spec", side_effect=patched_utf8), \
             mock.patch.object(bc, "_check_macro_redefinitions", return_value="mock-pre"), \
             mock.patch.object(bc, "_check_gen_header_canary", return_value=None), \
             mock.patch.object(bc, "_preprocessed_enum_members", return_value=["ICON_MONO_COUNT"]):
            with self.assertRaises(bc.ContractError) as ctx:
                bc._compile_extractors(bc.Tree(self.root))
        self.assertLess(time.monotonic() - t0, 5.0)
        self.assertIn("\ufffd", str(ctx.exception))
        self.assertIn("bad diag", str(ctx.exception))
        self.assertTrue(bad_utf8_child.exists())
        self.assertEqual(_host_pids_after_kill(tok_utf8), [])

        # P2: Partial executor submission failure (e.g. 2nd thread creation raises RuntimeError)
        # cancels and reaps the stalled first compiler before ThreadPoolExecutor shuts down.
        import concurrent.futures as cf
        sub_child = self.tmp / "sub_stall.pid"
        tok_sub = f"bc_sub_{uuid.uuid4().hex}"
        fake_sub_stall = self.tmp / "sub_stall.sh"
        fake_sub_stall.write_text(
            f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_sub}' &\necho $! > '{sub_child}'\nwait\n"
        )
        fake_sub_stall.chmod(0o755)
        real_submit = cf.ThreadPoolExecutor.submit
        calls = [0]
        def failing_second_submit(pool_self, *a, **kw):
            calls[0] += 1
            if calls[0] == 2:
                raise RuntimeError("simulated thread creation failure")
            return real_submit(pool_self, *a, **kw)
        def patched_sub(snap, env, kind, *args, **kwargs):
            if kind == "icon":
                return [str(fake_sub_stall)], []
            return ["/bin/sleep", "30"], []
        t0 = time.monotonic()
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True), \
             mock.patch.object(bc, "_tu_spec", side_effect=patched_sub), \
             mock.patch.object(bc, "_check_macro_redefinitions", return_value="mock-pre"), \
             mock.patch.object(bc, "_check_gen_header_canary", return_value=None), \
             mock.patch.object(bc, "_preprocessed_enum_members", return_value=["ICON_MONO_COUNT"]), \
             mock.patch.object(cf.ThreadPoolExecutor, "submit", failing_second_submit):
            with self.assertRaises(RuntimeError):
                bc._compile_extractors(bc.Tree(self.root))
        self.assertLess(time.monotonic() - t0, 5.0)
        self.assertEqual(_host_pids_after_kill(tok_sub), [])

        # P2: Staged snapshot preparation honours the shared extraction deadline.
        with self.assertRaises(bc.ContractError) as ctx_dl:
            bc._snapshot_for_compile(bc.Tree(self.root, staged=True), self.tmp / "snap_dl", deadline=time.monotonic() - 1.0)
        self.assertIn("deadline exceeded", str(ctx_dl.exception))

        # P2: A failing or successful wrapper that leaves a long-lived sleeping child (even with
        # redirected streams) must return immediately and reap its surviving descendant instead of
        # blocking until the sleeper exits.
        for label, rc_val in (("fail_leak", 1), ("ok_leak", 0)):
            leak_pidfile = self.tmp / f"{label}.pid"
            tok_leak = f"bc_leak_{label}_{uuid.uuid4().hex}"
            fake_leak = self.tmp / f"{label}.sh"
            fake_leak.write_text(
                f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_leak}' >/dev/null 2>&1 &\n"
                f"echo $! > '{leak_pidfile}'\nexit {rc_val}\n"
            )
            fake_leak.chmod(0o755)
            t0 = time.monotonic()
            rc, _, _ = bc._run_bounded([str(fake_leak)], timeout=30, label=label)
            self.assertEqual(rc, rc_val)
            self.assertLess(time.monotonic() - t0, 5.0)
            self.assertTrue(leak_pidfile.exists())
            self.assertEqual(_host_pids_after_kill(tok_leak), [])

        # P2: Staged Tree reads (before and after extraction) respect the shared gate deadline.
        expired_tree = bc.Tree(self.root, staged=True, deadline=time.monotonic() - 1.0)
        with self.assertRaises(bc.ContractError) as ctx_rb:
            expired_tree.read_bytes("Makefile")
        self.assertIn("deadline exceeded", str(ctx_rb.exception))
        with self.assertRaises(bc.ContractError) as ctx_gr:
            expired_tree.files_containing("icon_get_by_name", ("src",), (".c",))
        self.assertIn("deadline exceeded", str(ctx_gr.exception))
        with self.assertRaises(bc.ContractError) as ctx_ex:
            expired_tree.exists("Makefile")
        self.assertIn("deadline exceeded", str(ctx_ex.exception))

        # P2: Live staged git wrapper leaving a background helper returns promptly and reaps
        # the helper under Tree.read_bytes (inherited-stdout exit reaping requires PID namespaces).
        gh_modes = (("inherited", ""), ("redirected", ">/dev/null 2>&1")) if bc._resolve_pidns_tools()[0] == "pidns" else (("redirected", ">/dev/null 2>&1"),)
        for mode, redir in gh_modes:
            fake_bin = self.tmp / f"fake_git_{mode}"
            fake_bin.mkdir(exist_ok=True)
            helper_pidfile = self.tmp / f"git_helper_{mode}.pid"
            tok_gh = f"bc_gh_{mode}_{uuid.uuid4().hex}"
            fake_git = fake_bin / "git"
            fake_git.write_text(
                f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_gh}' {redir} &\n"
                f"echo $! > '{helper_pidfile}'\nprintf 'PAYLOAD'\nexit 0\n"
            )
            fake_git.chmod(0o755)
            old_path = os.environ.get("PATH", "")
            t0 = time.monotonic()
            with mock.patch.dict(os.environ, {"PATH": f"{fake_bin}:{old_path}"}):
                got = bc.Tree(self.root, staged=True, deadline=time.monotonic() + 5.0).read_bytes("Makefile")
            self.assertEqual(got, b"PAYLOAD")
            self.assertLess(time.monotonic() - t0, 3.0)
            self.assertTrue(helper_pidfile.exists())
            self.assertEqual(_host_pids_after_kill(tok_gh), [])

        # P1: Final worker discovery (_worker_pending_contract / _worker_git_dirs) honours the
        # shared gate deadline even when git rev-parse stalls.
        stall_bin = self.tmp / "fake_git_stall"
        stall_bin.mkdir(exist_ok=True)
        stall_pidfile = self.tmp / "git_stall.pid"
        tok_gst = f"bc_gst_{uuid.uuid4().hex}"
        stall_git = stall_bin / "git"
        stall_git.write_text(
            f"#!/bin/sh\necho $$ > '{stall_pidfile}'\nexec '{sys.executable}' -c 'import time; time.sleep(30)' '{tok_gst}'\n"
        )
        stall_git.chmod(0o755)
        old_path = os.environ.get("PATH", "")
        t0 = time.monotonic()
        with mock.patch.dict(os.environ, {"PATH": f"{stall_bin}:{old_path}"}):
            with self.assertRaises(bc.ContractError) as ctx_wd:
                bc._worker_pending_contract(self.root, b"{}", deadline=time.monotonic() + 0.4)
        self.assertIn("timed out", str(ctx_wd.exception))
        self.assertLess(time.monotonic() - t0, 3.0)
        self.assertEqual(_host_pids_after_kill(tok_gst), [])

        # P2: Failed or malformed git rev-parse discovery runs git ONCE and never falls back to
        # lanes.worker_protected_auth (which would run an unsupervised subprocess.run).
        for label, resp in (("nonzero", (128, "", "not a git repo")), ("malformed", (0, "only-one-line\n", ""))):
            calls = []
            def fake_run(cmd, *a, **kw):
                calls.append(cmd)
                return resp
            lanes_mod = bc._import_lanes()
            with mock.patch.object(bc, "_run_bounded", side_effect=fake_run), \
                 mock.patch.object(lanes_mod, "worker_protected_auth", side_effect=AssertionError("must not call lanes on failed discovery")):
                self.assertIsNone(bc._worker_pending_contract(self.root, b"{}", deadline=time.monotonic() + 5.0))
            self.assertEqual(len(calls), 1, f"{label}: expected exactly 1 git rev-parse call, got {len(calls)}")

        # P2: Tree.prefetch loads staged blobs in ONE git cat-file --batch call and preserves
        # missing-blob failures without issuing per-file git show calls for cached blobs.
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "Makefile", "resources/cursors/default"], check=True)
        st_tree = bc.Tree(self.root, staged=True, deadline=time.monotonic() + 10.0)
        batch_calls = []
        real_rbb = bc._run_bounded_bytes
        def spy_rbb(cmd, *a, **kw):
            batch_calls.append(cmd)
            return real_rbb(cmd, *a, **kw)
        with mock.patch.object(bc, "_run_bounded_bytes", side_effect=spy_rbb):
            st_tree.prefetch(["Makefile", "resources/cursors/default", "no/such/blob"])
            self.assertEqual(len(batch_calls), 1, "prefetch must use one git cat-file --batch call")
            self.assertEqual(st_tree.read_bytes("Makefile"), (self.root / "Makefile").read_bytes())
            self.assertEqual(st_tree.read_bytes("resources/cursors/default"), (self.root / "resources/cursors/default").read_bytes())
            self.assertEqual(len(batch_calls), 1, "prefetched blobs must hit Tree._cache with 0 extra git calls")
            with self.assertRaises(bc.ContractError) as ctx_miss:
                st_tree.read_bytes("no/such/blob")
            self.assertIn("missing from the index", str(ctx_miss.exception))

    def test_extractor_preserves_production_header_order_and_blocks_transitive_gen_probes(self):
        # P2: Original source must see its exact production header environment before extractor
        # declarations are appended (defining a macro conditional on CURSOR_MAX_SIZE before
        # #include <cursor.h> must match production, not a pre-injected cursor.h).
        orig_cur = (self.root / "src/kernel/drivers/cursor.c").read_text()
        edit(
            self.root, "src/kernel/drivers/cursor.c",
            '#include "cursor.h"',
            '#ifndef CURSOR_MAX_SIZE\n#define BC_TEST_PREFERRED 32\n#else\n#define BC_TEST_PREFERRED 24\n#endif\n#include "cursor.h"',
        )
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24", "#define XCUR_TARGET_SIZE BC_TEST_PREFERRED")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 32)
        (self.root / "src/kernel/drivers/cursor.c").write_text(orig_cur)

        # P2: A transitive helper header probing a build-time generated header (build_info.h)
        # via __has_include must be refused in BOTH clean and --staged modes.
        helper = self.root / "include/bc_gen_probe_helper.h"
        helper.write_text(
            "#if __has_include(<build_info.h>)\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"
        )
        edit(
            self.root, "src/kernel/drivers/cursor.c",
            '#include "cursor.h"',
            '#include "cursor.h"\n#include "bc_gen_probe_helper.h"',
        )
        edit(self.root, "src/kernel/drivers/cursor.c", "#define XCUR_TARGET_SIZE 24", "#define XCUR_TARGET_SIZE BC_HELPER_TARGET")
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_st:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_st.exception))

        # P2: Stringifying macro argument in __has_include(BC_STR(build_info.h)), aliased
        # __has_include, token-pasted JOIN(__has_,include), and char-literal+comment-preceded
        # probes must ALL be refused in BOTH clean and --staged modes by the compiler canary check.
        probe_variants = (
            ("stringified",
             "#define BC_STR(x) #x\n"
             "#if __has_include(BC_STR(build_info.h))\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"),
            ("aliased",
             "#define BC_HAS __has_include\n"
             "#define BC_STR(x) #x\n"
             "#if BC_HAS(BC_STR(build_info.h))\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"),
            ("token-pasted",
             "#define BC_JOIN(a, b) a##b\n"
             "#define BC_HAS BC_JOIN(__has_, include)\n"
             "#define BC_STR(x) #x\n"
             "#if BC_HAS(BC_STR(build_info.h))\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"),
            ("char-literal-comment",
             "enum { BC_QUOTE = '\"' }; // don't forget\n"
             "#if __has_include(\"build_info.h\")\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"),
            ("relative-via-src-kernel",
             "#if __has_include(\"../../include/build_info.h\")\n#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"),
        )
        for _label, body in probe_variants:
            helper.write_text(body)
            refused(self, self.root, "build_info.h")
            subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
            with self.assertRaises(bc.ContractError) as ctx_v:
                bc.generate(bc.Tree(self.root, staged=True))
            self.assertIn("build_info.h", str(ctx_v.exception))

        # P2: Unrelated tracked headers sharing a generated basename (e.g. mbedtls build_info.h)
        # must be preserved in both clean and canary mirrors so combined probes still fail.
        mbed_hdr = self.root / "src/libs/mbedtls/include/mbedtls/build_info.h"
        mbed_hdr.parent.mkdir(parents=True, exist_ok=True)
        mbed_hdr.write_text("/* tracked third-party header */\n")
        helper.write_text(
            "#if __has_include(<build_info.h>) && __has_include(<libs/mbedtls/include/mbedtls/build_info.h>)\n"
            "#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"
        )
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_mb:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_mb.exception))

        # P2: Tracked non-.h compiler-visible inputs under src/ (e.g. .inc tables) must be
        # preserved in staged snapshots and mirrors so combined generated-header + .inc probes fail.
        inc_file = self.root / "src/boot/uefi/bsod_font_body.inc"
        inc_file.parent.mkdir(parents=True, exist_ok=True)
        inc_file.write_text("/* tracked .inc input */\n")
        helper.write_text(
            "#if __has_include(<build_info.h>) && __has_include(<boot/uefi/bsod_font_body.inc>)\n"
            "#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"
        )
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_inc:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_inc.exception))

        # P2: Tracked headers outside include/src/tools/libs (e.g. user/include/abi_numbers.h)
        # must also be preserved in staged snapshots and mirrors so combined probes fail.
        user_hdr = self.root / "user/include/abi_numbers.h"
        user_hdr.parent.mkdir(parents=True, exist_ok=True)
        user_hdr.write_text("#define ABI_NUMBERS_H 1\n")
        helper.write_text(
            "#if __has_include(<build_info.h>) && __has_include(<../user/include/abi_numbers.h>)\n"
            "#define BC_HELPER_TARGET 32\n#else\n#define BC_HELPER_TARGET 24\n#endif\n"
        )
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_usr:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_usr.exception))
        helper.write_text("#define BC_HELPER_TARGET 24\n")

        # P2: Relative generated-header probe from tools/irespack.c (e.g. "../include/build_info.h")
        # must stay inside the real-directory mirror and be refused in both working-tree and --staged modes.
        pack_orig = (self.root / "tools/irespack.c").read_text()
        edit(self.root, "tools/irespack.c", "#define IRES_VERSION    1",
             '#if __has_include("../include/build_info.h")\n#define IRES_VERSION    2\n#else\n#define IRES_VERSION    1\n#endif')
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_rel_pack:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_rel_pack.exception))
        (self.root / "tools/irespack.c").write_text(pack_orig)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)

        # P2: Tracked files under .claude/ (e.g. .claude/agents/checks-runner.md) must remain
        # visible in mirrors so combined tracked + generated-header probes fail in both modes.
        claude_tracked = self.root / ".claude/agents/checks-runner.md"
        claude_tracked.parent.mkdir(parents=True, exist_ok=True)
        claude_tracked.write_text("# tracked agent doc\n")
        edit(self.root, "tools/irespack.c", "#define IRES_VERSION    1",
             '#if __has_include("../.claude/agents/checks-runner.md") && __has_include("../include/build_info.h")\n'
             '#define IRES_VERSION    2\n#else\n#define IRES_VERSION    1\n#endif')
        refused(self, self.root, "build_info.h")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        with self.assertRaises(bc.ContractError) as ctx_claude:
            bc.generate(bc.Tree(self.root, staged=True))
        self.assertIn("build_info.h", str(ctx_claude.exception))
        (self.root / "tools/irespack.c").write_text(pack_orig)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)

        # P2: TMPDIR pointing inside the working checkout must not cause recursive mirror expansion.
        repo_tmp = self.root / "tmp"
        repo_tmp.mkdir(parents=True, exist_ok=True)
        old_tmpdir = os.environ.get("TMPDIR")
        old_tempdir = tempfile.tempdir
        try:
            os.environ["TMPDIR"] = str(repo_tmp)
            tempfile.tempdir = str(repo_tmp)
            self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 24)
        finally:
            if old_tmpdir is None:
                os.environ.pop("TMPDIR", None)
            else:
                os.environ["TMPDIR"] = old_tmpdir
            tempfile.tempdir = old_tempdir

        # P2: Location-sensitive compiler builtins (e.g. __builtin_LINE()) with a bounded range
        # excluding both sampled #line locations must be refused in the reachable macro closure.
        helper.write_text(
            "#define BC_HELPER_TARGET ((__builtin_LINE() >= 390 && __builtin_LINE() <= 410) ? 32 : 24)\n"
        )
        refused(self, self.root, "__builtin_")

        # P2: Indirect AND token-pasted location-/counter-dependent macros (__LINE__, __COUNTER__,
        # JOIN(__LI,NE__), JOIN(__COU,NTER__)) must be refused by the transitive macro closure.
        helper.write_text("#define BC_HELPER_TARGET ((__LINE__ < 600) ? 32 : 24)\n")
        refused(self, self.root, "__LINE__")
        helper.write_text(
            "#define BC_JOIN2(a, b) a##b\n"
            "#define BC_HELPER_TARGET ((BC_JOIN2(__LI, NE__) >= 300 && BC_JOIN2(__LI, NE__) <= 499) ? 32 : 24)\n"
        )
        refused(self, self.root, "token pasting")
        for join_def, join_ref, needle in (
            ("BC_JOIN2", "BC_JOIN2", "token pasting"),
            ("$BC_JOIN2", "$BC_JOIN2", "non-ASCII, UCN, or dollar"),
            ("\u0394BC_JOIN2", "\u0394BC_JOIN2", "non-ASCII, UCN, or dollar"),
            ("\u0394BC_JOIN2", "\\u0394BC_JOIN2", "non-ASCII, UCN, or dollar"),
            ("J\u0301OIN", "J\u0301OIN", "non-ASCII, UCN, or dollar"),
        ):
            helper.write_text(
                f"#define {join_def}(a, b) a %:%: b\n"
                f"#define BC_HELPER_TARGET (({join_ref}(__LI, NE__) >= 300 && {join_ref}(__LI, NE__) <= 499) ? 32 : 24)\n"
            )
            refused(self, self.root, needle)
        helper.write_text(
            "#define BC_JOIN2(a, b) a##b\n"
            "#define BC_HELPER_TARGET (24 + BC_JOIN2(__COU, NTER__))\n"
        )
        refused(self, self.root, "token pasting")

        # P2: _literal_names stays strictly O(n) on both repeated incomplete calls in inactive C
        # and repeated complete literal calls, and accepts all C whitespace (including \f and \v).
        import time
        (self.root / "src/apps").mkdir(parents=True, exist_ok=True)
        scale_c = self.root / "src/apps/bc_literal_scale.c"
        scale_c.write_text(
            "#if 0\n" + ("icon_get_by_name(\n" * 2000) + "#endif\n"
            "void f(void) {\n" + ('    (void)icon_get_by_name("computer");\n' * 2000)
            + '    (void)icon_get_by_name\f("missing_ff");\n'
            + '    (void)icon_get_by_name\v("missing_vt");\n'
            + "}\n"
        )
        t0 = time.monotonic()
        lits = bc._literal_names(bc.Tree(self.root))
        self.assertIn("computer", lits)
        self.assertIn("missing_ff", lits)
        self.assertIn("missing_vt", lits)
        self.assertLess(time.monotonic() - t0, 0.5, "_literal_names must stay O(n)")
        scale_c.unlink()

        # P2: Linear comment stripper and function-definition scanner handle 16,000 repeated
        # unmatched /*x prefixes AND 8,000 repeated incomplete declarations in O(n) time across
        # both _first_consumer_line and function_body.
        import time
        helper.write_text(
            '#include  \t /* ok */ "cursor.h"\n'
            '#if __has_include( \t /* ok */ "cursor.h" )\n'
            '#define BC_HELPER_TARGET 24\n'
            '#endif\n'
        )
        big_c = self.tmp / "big_comment_str.c"
        big_c.write_text(
            'static const char *s = "' + ("/*x" * 16000) + '";\n'
            '#if 0\n' + ("static int xcur_parse(\n" * 8000) + ';\n'
            + ("xcur_parse(){}" * 32000) + '\n#endif\n'
            'static int xcur_parse(int x) { return x; }\n'
        )
        big_text = big_c.read_text()
        match_calls = [0]
        real_fn_re = bc._FN_PREFIX_RE

        class CountingPattern:
            def match(self, s):
                match_calls[0] += 1
                return real_fn_re.match(s)

        with mock.patch.object(bc, "_FN_PREFIX_RE", CountingPattern()):
            line_no = bc._first_consumer_line(big_c, "big_comment_str.c", ("xcur_parse",))
            body = bc.function_body(bc.strip_c_comments(big_text), "xcur_parse", "big_comment_str.c")
        self.assertEqual(line_no, 8006)
        self.assertEqual(body, "static int xcur_parse(int x) { return x; }")
        # O(n) bound: at most one regex prefix match per '{' across both passes (linear in input size).
        self.assertLessEqual(match_calls[0], 2 * big_text.count("{") + 4, "function signature matching must stay O(n)")
        self.assertEqual(generate(self.root)["cursors"]["rules"]["target_size"], 24)

    def test_tu_cache_reuses_unchanged_tus_and_invalidates_on_edit(self):
        # P2: Unchanged TUs are reused from _TU_EXTRACT_CACHE (0 compiler spawns on repeat),
        # while editing a header invalidates only the affected TU(s).
        spawned = []
        real_spawn = bc._spawn_supervised
        def tracking_spawn(cmd, *args, **kwargs):
            if "-c" in cmd:
                spawned.append(cmd)
            return real_spawn(cmd, *args, **kwargs)
        with mock.patch.dict(bc._TU_EXTRACT_CACHE, {}, clear=True):
            with mock.patch.object(bc, "_spawn_supervised", side_effect=tracking_spawn):
                first = generate(self.root)
            self.assertEqual(len(spawned), 4, "cold cache must compile all 4 TUs")
            spawned.clear()
            with mock.patch.object(bc, "_spawn_supervised", side_effect=tracking_spawn):
                second = generate(self.root)
            self.assertEqual(len(spawned), 0, "warm cache must compile 0 unchanged TUs")
            self.assertEqual(first, second)
            edit(self.root, "include/cursor.h", "#define CURSOR_MAX_SIZE  48", "#define CURSOR_MAX_SIZE  64")
            with mock.patch.object(bc, "_spawn_supervised", side_effect=tracking_spawn):
                third = generate(self.root)
            self.assertEqual(len(spawned), 1, "editing include/cursor.h must recompile only the cursor TU")
            self.assertEqual(third["cursors"]["rules"]["max_axis"], 64)

    def test_a_padded_make_value_is_refused(self):
        edit(self.root, "Makefile", "CURSOR_GUEST_DIR := Impossible/System/Cursors\n",
             "CURSOR_GUEST_DIR := Impossible/System/Cursors  \n")
        refused(self, self.root, "CURSOR_GUEST_DIR must be one word")

    def test_missing_brand_artifacts_fail_the_gate_and_the_dispatch(self):
        (self.root / "scripts").mkdir(exist_ok=True)
        shutil.copy(ROOT / "scripts/brand_contract.py", self.root / "scripts/brand_contract.py")
        shutil.copy(ROOT / "scripts/brand_contract_gate.sh", self.root / "scripts/brand_contract_gate.sh")
        bc.main(["--root", str(self.root)])
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertIn("ERRORS=0", self.run_dispatch(staged=True))
        # Gate and checker kept, both data files dropped: the gate fails.
        subprocess.run(["git", "-C", str(self.root), "rm", "-q", "--cached", "docs/design/brand-contract.json",
                        "docs/design/svg-profile.json"], check=True)
        self.assertIn("ERRORS=1", self.run_dispatch(staged=True))
        # Only the gate kept (checker and data files gone): the gate itself fails (it used to pass).
        subprocess.run(["git", "-C", str(self.root), "rm", "-q", "--cached", "scripts/brand_contract.py"], check=True)
        out = self.run_dispatch(staged=True)
        self.assertIn("ERRORS=1", out)
        self.assertIn("lacks scripts/brand_contract.py", out)
        # Only the checker kept (no gate, no data files): the dispatch fails.
        subprocess.run(["git", "-C", str(self.root), "add", "scripts/brand_contract.py"], check=True)
        subprocess.run(["git", "-C", str(self.root), "rm", "-q", "--cached", "scripts/brand_contract_gate.sh"], check=True)
        out = self.run_dispatch(staged=True)
        self.assertIn("ERRORS=1", out)
        self.assertIn("not scripts/brand_contract_gate.sh", out)

    def test_the_fallback_theme_must_exist(self):
        tokens = json.loads((self.root / "docs/design/tokens.json").read_text())
        tokens["color"]["default_theme"] = "absent"
        (self.root / "docs/design/tokens.json").write_text(json.dumps(tokens))
        refused(self, self.root, "default_theme 'absent'")

    def test_literal_arguments_must_be_one_literal(self):
        (self.root / "src/apps").mkdir(parents=True, exist_ok=True)
        (self.root / "src/apps/split.c").write_text('void f(void) { icon_get_by_name("folder_" "closed"); }\n')
        refused(self, self.root, "exactly one plain string literal")
        for arg in ('("printer")', '"\\160rinter"'):
            (self.root / "src/apps/split.c").write_text(f"void f(void) {{ icon_get_by_name({arg}); }}\n")
            refused(self, self.root, "icon_get_by_name")
        (self.root / "src/apps/split.c").unlink()
        edit(self.root, "src/kernel/icon_store.c", "/* ---- Internal: load IRES file from VFS ---- */",
             'static void probe(void) { (void)icon_get_by_name("scanner"); }\n/* ---- Internal: load IRES file from VFS ---- */')
        self.assertEqual(entry(generate(self.root), "scanner", "colour")["sources"], ["literal"])

    def test_icon_enum_aliases_and_holes_are_refused(self):
        header = (self.root / "include/icon_store.h").read_text()
        edit(self.root, "include/icon_store.h", "    ICON_COPY,", "    ICON_COPY = ICON_CUT,")
        refused(self, self.root, "ICON_COPY", "shares a slot")
        (self.root / "include/icon_store.h").write_text(header.replace("    ICON_PASTE,", "    ICON_PASTE = 3,"))
        refused(self, self.root, "without a member")

    def test_crlf_sources_generate_the_same_contract(self):
        lf = bc.dumps(generate(self.root))
        for rel in ("Makefile", "src/kernel/icon_store.c", "tools/irespack.c", "include/cursor.h"):
            path = self.root / rel
            path.write_bytes(path.read_bytes().replace(b"\n", b"\r\n"))
        self.assertEqual(bc.dumps(generate(self.root)), lf)

    def test_concurrent_writers_each_publish_a_whole_file(self):
        (self.root / "docs/design").mkdir(parents=True, exist_ok=True)
        cmd = ["python3", str(ROOT / "scripts/brand_contract.py"), "--root", str(self.root)]
        procs = [subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, start_new_session=True)
                 for _ in range(4)]
        try:
            results = [(p.wait(timeout=300), p.stderr.read()) for p in procs]
        finally:
            for p in procs:
                if p.poll() is None:
                    os.killpg(p.pid, 9)
        self.assertEqual([rc for rc, _ in results], [0, 0, 0, 0], results)
        self.assertEqual(bc.main(["--root", str(self.root), "--check"]), 0)
        self.assertEqual(list((self.root / "docs/design").glob(".brand-contract-*")), [])
        published = self.root / bc.CONTRACT
        os.chmod(published, 0o644)
        bc.main(["--root", str(self.root)])
        self.assertEqual(published.stat().st_mode & 0o777, 0o644)          # regeneration keeps the mode

    def test_check_compares_bytes(self):
        (self.root / "docs/design").mkdir(parents=True, exist_ok=True)
        bc.main(["--root", str(self.root)])
        path = self.root / bc.CONTRACT
        data = json.loads(path.read_text())
        path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")          # same values, other formatting
        with _capture_stderr() as err:
            self.assertEqual(bc.main(["--root", str(self.root), "--check"]), 1)
        self.assertIn("differs from the generated bytes", err.getvalue())

    def run_dispatch(self, staged: bool) -> tuple:
        """Run lint.sh's own brand-contract dispatch block against the fixture repository."""
        lint = (ROOT / "scripts/lint.sh").read_text()
        block = lint[lint.index("# BEGIN brand-contract dispatch"):lint.index("# END brand-contract dispatch")]
        script = ('RED=""; NC=""; ERRORS=0; REPO_ROOT="$1"; LINT_GATE_SCOPE_STAGED="$2"\n'
                  + block + '\necho "ERRORS=$ERRORS"\n')
        proc = subprocess.run(["bash", "-c", script, "dispatch", str(self.root), "1" if staged else "0"],
                              capture_output=True, text=True, timeout=120)
        return proc.stdout + proc.stderr

    def test_lint_dispatch_judges_one_snapshot(self):
        (self.root / "scripts").mkdir(exist_ok=True)
        shutil.copy(ROOT / "scripts/brand_contract.py", self.root / "scripts/brand_contract.py")
        bc.main(["--root", str(self.root)])
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertIn("ERRORS=1", self.run_dispatch(staged=True))          # contract staged, no gate anywhere
        shutil.copy(ROOT / "scripts/brand_contract_gate.sh", self.root / "scripts/brand_contract_gate.sh")
        out = self.run_dispatch(staged=True)                               # gate only in the working tree
        self.assertIn("ERRORS=1", out)
        self.assertIn("not scripts/brand_contract_gate.sh", out)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertIn("ERRORS=0", self.run_dispatch(staged=True))
        edit(self.root, "tools/irespack.c", "96, 128, 256", "96, 128")      # a stale contract staged
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertIn("ERRORS=1", self.run_dispatch(staged=True))

    def test_cursor_enum_aliases_and_gaps_are_refused(self):
        header = (self.root / "include/cursor.h").read_text()
        edit(self.root, "include/cursor.h", "CURSOR_HAND,", "CURSOR_HAND = CURSOR_ARROW,")
        refused(self, self.root, "CURSOR_HAND", "shares a slot")
        (self.root / "include/cursor.h").write_text(header.replace("CURSOR_HAND,", "CURSOR_HAND = 2,"))
        refused(self, self.root, "slot(s) [1]")

    def test_a_huge_declared_count_is_refused_without_building_it(self):
        import time
        start = time.monotonic()
        edit(self.root, "include/icon_store.h", "ICON_TOTAL_COUNT = ICON_COLOR_COUNT", "ICON_TOTAL_COUNT = 2000000000")
        refused(self, self.root, "system_icon_t")
        self.assertLess(time.monotonic() - start, 5)

    def test_a_missing_comma_in_the_name_table_is_refused(self):
        edit(self.root, "src/kernel/icon_store.c", '"pin", "clipboard"', '"pin" "clipboard"')
        refused(self, self.root, "icon_names[] has no name for ICON_CONTROL_PANEL")

    def test_a_required_source_must_be_a_direct_child(self):
        (self.root / "resources/icons/src/archive").mkdir()
        (self.root / "resources/icons/src/computer.svg").rename(self.root / "resources/icons/src/archive/computer.svg")
        refused(self, self.root, "'computer' has no source")

    def test_the_checker_runs_from_a_copy_against_the_index(self):
        bc.main(["--root", str(self.root)])
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        copy = self.tmp / "checker-copy.py"
        shutil.copy(ROOT / "scripts/brand_contract.py", copy)       # what Check 30 runs under the gate
        proc = subprocess.run(["python3", str(copy), "--root", str(self.root), "--check", "--staged"],
                              capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def gate(self, *scope):
        proc = subprocess.run(["bash", str(ROOT / "scripts/brand_contract_gate.sh"), str(self.root), *scope],
                              capture_output=True, text=True, timeout=120)
        return proc.returncode, proc.stdout + proc.stderr

    def test_the_gate_never_passes_by_absence(self):
        (self.root / "scripts").mkdir(exist_ok=True)
        shutil.copy(ROOT / "scripts/brand_contract.py", self.root / "scripts/brand_contract.py")
        bc.main(["--root", str(self.root)])
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertEqual(self.gate("--staged")[0], 0)
        (self.root / "scripts/brand_contract.py").unlink()                     # working copy gone, index intact
        self.assertEqual(self.gate("--staged")[0], 0)
        subprocess.run(["git", "-C", str(self.root), "rm", "-q", "--cached", "scripts/brand_contract.py"], check=True)
        rc, out = self.gate("--staged")                                        # contract staged, checker not
        self.assertEqual(rc, 1, out)
        self.assertIn("lacks scripts/brand_contract.py", out)
        edit(self.root, "tools/irespack.c", "96, 128, 256", "96, 128")
        shutil.copy(ROOT / "scripts/brand_contract.py", self.root / "scripts/brand_contract.py")
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        self.assertEqual(self.gate("--staged")[0], 1)                          # stale contract staged

    def test_the_cursor_install_follows_the_guest_directory_variable(self):
        build = self.tmp / "build"
        def make(*extra):
            proc = subprocess.Popen(["make", "-s", "sysroot-cursors", f"BUILD_DIR={build}", *extra], cwd=ROOT,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
            try:
                out, err = proc.communicate(timeout=300)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, 9)
                raise
            self.assertEqual(proc.returncode, 0, (out + err).decode(errors="replace"))
        expected = sorted([f["name"] for f in generate(ROOT)["cursors"]["files"]] + [".stamp"])
        make()
        self.assertEqual(sorted(os.listdir(build / "sysroot/Impossible/System/Cursors")), expected)
        make("CURSOR_GUEST_DIR=Impossible/Cursors2")       # existing sysroot, old stamp present
        self.assertEqual(sorted(os.listdir(build / "sysroot/Impossible/Cursors2")), expected)

    def test_a_missing_input_names_its_path(self):
        (self.root / "tools/irespack.c").unlink()
        refused(self, self.root, "tools/irespack.c")

    def test_check_names_the_first_stale_path(self):
        (self.root / "docs/design").mkdir(parents=True, exist_ok=True)
        self.assertEqual(bc.main(["--root", str(self.root)]), 0)
        self.assertEqual(bc.main(["--root", str(self.root), "--check"]), 0)
        edit(self.root, "tools/irespack.c", "96, 128, 256", "96, 128")
        with _capture_stderr() as err:
            self.assertEqual(bc.main(["--root", str(self.root), "--check"]), 1)
        self.assertIn("stale at $.sizes", err.getvalue())

    def test_staged_ignores_an_unstaged_edit(self):
        bc.main(["--root", str(self.root)])
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        subprocess.run(["git", "-C", str(self.root), "add", "-A"], check=True)
        edit(self.root, "tools/irespack.c", "96, 128, 256", "96, 128")
        self.assertEqual(bc.main(["--root", str(self.root), "--check", "--staged"]), 0)
        with _capture_stderr():
            self.assertEqual(bc.main(["--root", str(self.root), "--check"]), 1)


class _capture_stderr:
    def __enter__(self):
        import io
        import sys
        self._old, self._buf = sys.stderr, io.StringIO()
        sys.stderr = self._buf
        return self._buf

    def __exit__(self, *exc):
        import sys
        sys.stderr = self._old
        return False


CONTRACT = json.loads((ROOT / bc.CONTRACT).read_text())
SVG_HEAD = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 48 48" width="48" height="48">'


def svg(body: str, head: str = "") -> str:
    return head + SVG_HEAD + body + "</svg>"


class SvgProfile(unittest.TestCase):
    def ok(self, text):
        bc.validate_svg(text, CONTRACT)

    def bad(self, text, needle):
        with self.assertRaises(bc.ContractError) as ctx:
            bc.validate_svg(text, CONTRACT)
        self.assertIn(needle, str(ctx.exception))

    def test_local_references_reuse_and_clips_are_accepted(self):
        self.ok(svg('<defs><symbol id="a"><path d="M0 0L4 4"/></symbol><clipPath id="c"><rect width="4" height="4"/></clipPath>'
                    '<linearGradient id="g"><stop offset="0" stop-color="#fff"/><stop offset="1" stop-color="var(--accent)"/></linearGradient></defs>'
                    '<use href="#a"/><use href="#a"/><g clip-path="url(#c)"><rect width="4" height="4" fill="url(#g)"/></g>'
                    '<rect width="1" height="1" fill="var(--card_bg)"/>'))

    def test_references_and_paint_are_checked(self):
        self.bad(svg('<use href="other.svg#a"/>'), "same-document")
        self.bad(svg('<g clip-path="red"/>'), "clip-path")
        self.bad(svg('<defs><linearGradient id="g"/></defs><g clip-path="url(#g)"/>'), "not clipPath")
        self.bad(svg('<rect fill="url(#nope)"/>'), "does not resolve")
        self.bad(svg('<rect fill="var(--no_such_token)"/>'), "unknown token")
        self.bad(svg('<defs><linearGradient id="g"/></defs><use href="#g"/>'), "resolves to <linearGradient>")
        self.bad(svg('<defs><linearGradient id="g" href="#p"/></defs><path id="p" d="M0 0"/>'), "'href' is outside")

    def test_duplicate_ids_are_refused_in_either_order(self):
        self.bad(svg('<defs><linearGradient id="x"/></defs><path id="x" d="M0 0"/>'), "duplicate id 'x'")
        self.bad(svg('<path id="x" d="M0 0"/><defs><linearGradient id="x"/></defs>'), "duplicate id 'x'")

    def test_cycles_through_use_and_clip_are_refused(self):
        self.bad(svg('<g id="a"><use href="#a"/></g>'), "cycle")
        self.bad(svg('<defs><clipPath id="c"><use href="#g"/></clipPath></defs><g id="g" clip-path="url(#c)"><path d="M0 0"/></g>'), "cycle")
        self.ok(svg('<defs><clipPath id="c"><rect width="2" height="2"/></clipPath></defs>'
                    '<g clip-path="url(#c)"/><g clip-path="url(#c)"/>'))

    def test_use_depth(self):
        chain = '<defs><path id="u0" d="M0 0"/>' + "".join(f'<g id="u{i}"><use href="#u{i - 1}"/></g>' for i in range(1, 9)) + "</defs>"
        self.ok(svg(chain + '<use href="#u7"/>'))
        self.bad(svg(chain + '<use href="#u8"/>'), "nest deeper than 8")

    def test_path_commands_count_implicit_repetitions(self):
        self.assertEqual(bc.path_commands("M0 0 L1 1 L2 2"), bc.path_commands("M0 0 1 1 2 2"))
        self.assertEqual(bc.path_commands("M0 0a1 1 0 01 1 1"), 2)
        explicit = "M0 0" + " L1 1" * 65535
        implicit = "M0 0" + " 1 1" * 65535
        self.ok(svg(f'<path d="{explicit}"/>'))
        self.ok(svg(f'<path d="{implicit}"/>'))
        self.bad(svg(f'<path d="{explicit} L2 2"/>'), "65536 geometry commands")
        self.bad(svg(f'<path d="{implicit} 2 2"/>'), "65536 geometry commands")
        points = " ".join(["1,1"] * 65536)
        self.ok(svg(f'<polyline points="{points}"/>'))
        self.bad(svg(f'<polyline points="{points} 2,2"/>'), "geometry commands")

    def test_use_instances_and_clip_applications_are_charged(self):
        clip = "M0 0" + " L1 1" * 1023

        def groups(n):
            return '<g clip-path="url(#c)"/>' * n
        head = f'<defs><clipPath id="c"><path d="{clip}"/></clipPath></defs>'
        self.ok(svg(head + groups(64)))
        self.bad(svg(head + groups(65)), "geometry commands")
        sym = f'<defs><symbol id="s"><path d="{clip}"/></symbol></defs>'
        self.bad(svg(sym + '<use href="#s"/>' * 65), "geometry commands")

    def test_the_prolog_admits_only_an_xml_declaration(self):
        self.ok('<?xml version="1.0" encoding="UTF-8"?>' + svg('<rect fill="#f00"/>'))
        self.bad('<?xml version="1.0" encoding="UTF-16"?>' + svg('<rect fill="#f00"/>'), "encoding 'UTF-16'")
        self.bad('<?xml-stylesheet type="text/css" href="data:text/css,rect{fill:green}"?>' + svg('<rect fill="#f00"/>'), "prolog")
        self.bad('<!DOCTYPE svg [<!ENTITY x "y">]>' + svg('<rect/>'), "prolog")

    def test_referenced_gradients_and_their_stops_are_charged(self):
        def doc(stops):
            return svg('<defs><linearGradient id="g">' + '<stop offset="0" stop-color="#fff"/>' * stops +
                       '</linearGradient></defs><rect width="4" height="4" fill="url(#g)"/>')
        self.ok(doc(4093))                     # svg + rect + gradient + 4093 stops = 4096
        self.bad(doc(4094), "4096 elements")

    def test_inherited_gradient_paint_is_charged_per_shape(self):
        grad = '<defs><linearGradient id="g">' + '<stop offset="0" stop-color="#fff"/>' * 100 + '</linearGradient></defs>'
        rects = '<rect width="1" height="1"/>' * 40
        self.ok(svg(grad + f'<g fill="url(#g)">{rects}</g>'))                    # svg + g + 40 * (rect + gradient + 100 stops) = 4082
        self.bad(svg(grad + f'<g fill="url(#g)">{rects}<rect/></g>'), "4096 elements")   # 4184
        self.ok(svg(grad + f'<g fill="url(#g)">{rects * 3}</g>'.replace("<rect ", '<rect fill="#000" ')))  # overridden

    def test_cdata_is_refused_and_comments_are_never_resolved(self):
        self.bad(svg('<![CDATA[ fill="var(--unknown)" ]]><rect/>'), "CDATA")
        # A comment cannot hold `--` (XML), so the attribute-shaped text is the part to keep untouched.
        text = svg('<!-- sample: fill="#fff" stroke="none" --><rect fill="var(--accent)"/>')
        self.ok(text)
        out = bc.resolve_paint(text, CONTRACT)
        self.assertIn('<!-- sample: fill="#fff" stroke="none" -->', out)
        self.assertIn('fill="#60CDFF"', out)

    def test_resolve_paint_leaves_other_attribute_values_alone(self):
        text = svg("""<g id="fill='var(--accent)'"><rect fill="var(--accent)"/></g>""")
        out = bc.resolve_paint(text, CONTRACT)
        self.assertIn("""id="fill='var(--accent)'\"""", out)
        self.assertIn('fill="#60CDFF"', out)

    def test_geometry_scanners_are_linear_and_positional(self):
        import time
        start = time.monotonic()
        self.bad(svg('<polygon points="' + "1" * 5000 + 'x"/>'), "points must")
        self.bad(svg('<polygon points="' + "1 " * 20000 + '1,"/>'), "points must")
        self.assertLess(time.monotonic() - start, 5)
        for d in ("M,0,,0", "M0,,0", "M0 0,", "M0 0, L1 1"):
            self.bad(svg(f'<path d="{d}"/>'), "comma")
        self.ok(svg('<path d="M0,0 1,1L2-2"/>'))
        self.bad(svg('<defs><path d="L1 1"/></defs>'), "moveto")       # unused definitions are checked too

    def test_long_clip_chains_do_not_exhaust_the_stack(self):
        n = 1500
        clips = [f'<clipPath id="c{i}"><rect width="1" height="1" clip-path="url(#c{i + 1})"/></clipPath>' for i in range(n)]
        clips.append(f'<clipPath id="c{n}"><rect width="1" height="1"/></clipPath>')
        for order in (clips, list(reversed(clips))):
            self.ok(svg("<defs>" + "".join(order) + '</defs><g clip-path="url(#c0)"/>'))

    def test_raw_scanners_cover_every_start_tag(self):
        self.bad(svg('<rect xmlns:a·b="urn:x" fill="var(--accent)"/>'), "ASCII")
        self.bad(svg('<path d="M٠ ٠"/>'), "path data")
        self.bad(svg('<polygon points="1.2.3 4"/>'), "points must")
        self.ok(svg('<!-- example: <example:shape/> <![CDATA[ x ]]> --><rect width="1" height="1"/>'))

    def test_hostile_svg_stays_linear(self):
        import time
        start = time.monotonic()
        body = '<defs><g id="s">' + '<rect width="1" height="1"/>' * 50 + "</g></defs>"
        uses = "".join(f'<use href="#s" fill="#{i:06x}"/>' for i in range(78))        # 78 distinct fills: 1 + 78 * 52 = 4057
        self.ok(svg(body + uses))
        self.bad(svg(body + uses + '<use href="#s" fill="#123456"/>'), "4096 elements")
        self.bad("<!--" * 20000 + svg("<rect/>"), "unterminated")
        self.assertLess(time.monotonic() - start, 5)
        # Malformed markup: 40,000 `<` in a row is rejected in well under a second (measured: the
        # linear scan takes under 1 ms; the earlier quadratic one took about 3 s here).
        begin = time.monotonic()
        with self.assertRaises(bc.ContractError):
            bc.validate_svg(svg("<" * 40000), CONTRACT)
        self.assertLess(time.monotonic() - begin, 1.0)

    def test_prefixed_elements_are_refused(self):
        self.bad(svg('<x:rect xmlns:x="http://www.w3.org/2000/svg" fill="var(--accent)"/>'), "namespace prefixes")

    def test_geometry_must_parse_completely(self):
        self.bad(svg('<path d="L 1 1"/>'), "moveto")
        self.bad(svg('<polygon points="foo 1,2 bar 3,4"/>'), "points must be numbers")
        self.ok(svg('<polygon points="1,2 3,4 5 6"/>'))

    def test_entity_checks_read_only_real_paint_values(self):
        self.ok(svg('<!-- sample fill="&#35;fff" --><rect fill="#fff"/>'))
        self.ok(svg('<rect id="fill&#61;x" fill="#fff"/>'))
        self.bad(svg('<rect fill="&#35;fff"/>'), "character and entity references")

    def test_padded_paint_is_refused(self):
        self.bad(svg('<rect fill=" var(--accent) "/>'), "no leading or trailing spaces")

    def test_geometry_costs_come_from_the_profile(self):
        rects = svg('<rect width="1" height="1"/>' * 3000)
        light = json.loads(json.dumps(CONTRACT))
        light["profile"]["limits"]["elements"] = 100000          # only the command budget is in play
        bc.validate_svg(rects, light)                            # 3000 * 5 = 15000 commands
        heavy = json.loads(json.dumps(light))
        heavy["profile"]["geometry_cost"]["rect"] = 25
        with self.assertRaises(bc.ContractError):
            bc.validate_svg(rects, heavy)                        # 3000 * 25 = 75000 > 65536
        bad = json.loads(json.dumps(CONTRACT["profile"]))
        bad["geometry_cost"]["path"] = "explicit letters only"
        with self.assertRaises(bc.ContractError):
            bc.check_geometry_costs(bad)

    def test_both_href_spellings_together_are_refused(self):
        self.bad(svg('<defs><symbol id="a"><path d="M0 0"/></symbol></defs>'
                     '<use xmlns:xlink="http://www.w3.org/1999/xlink" href="#a" xlink:href="other.svg#a"/>'), "both href")

    def test_the_root_must_be_svg(self):
        self.bad('<rect xmlns="http://www.w3.org/2000/svg" width="4" height="4"/>', "not <svg>")

    def test_references_in_paint_values_are_refused(self):
        self.bad(svg('<rect fill="var(--&#97;ccent)"/>'), "character and entity references")
        self.bad(svg('<rect fill="&#35;fff"/>'), "character and entity references")

    def test_forbidden_elements_and_attributes(self):
        self.bad(svg('<text>hi</text>'), "<text>")
        self.bad(svg('<rect style="fill:red"/>'), "'style'")

    def test_resolve_paint_uses_svg_order(self):
        out = bc.resolve_paint(svg('<rect width="4" height="4" fill="var(--card_bg)"/>'), CONTRACT)
        self.assertIn('fill="#FFFFFF0D"', out)

    def test_resolve_paint_touches_only_paint_values(self):
        text = svg('<!-- var(--no_such_token) --><path id="var(--accent)" d="M0 0"/><rect fill="var(--accent)"/>'
                   '<defs><linearGradient id="g"><stop offset="0" stop-color="var(--accent)"/></linearGradient></defs>')
        out = bc.resolve_paint(text, CONTRACT)
        self.assertIn('id="var(--accent)"', out)
        self.assertIn("<!-- var(--no_such_token) -->", out)
        self.assertIn('fill="#60CDFF"', out)
        self.assertIn('stop-color="#60CDFF"', out)


class Xcursor(unittest.TestCase):
    rules = CONTRACT["cursors"]["rules"]

    def bad(self, data, needle, rules=None):
        with self.assertRaises(bc.ContractError) as ctx:
            bc.validate_xcursor(data, rules or self.rules)
        self.assertIn(needle, str(ctx.exception))

    def test_every_shipped_cursor_passes(self):
        for path in CURSORS:
            if path.name in {f["name"] for f in CONTRACT["cursors"]["files"]}:
                bc.validate_xcursor(path.read_bytes(), self.rules)

    def test_selection_mirrors_the_current_loader(self):
        self.assertEqual(bc.validate_xcursor(xcursor([(24, 24, 24, 1, 1, IMG)]), self.rules)["width"], 24)
        self.assertEqual(bc.validate_xcursor(xcursor([(32, 32, 32, 1, 1, IMG)]), self.rules)["width"], 32)
        picked = bc.validate_xcursor(xcursor([(24, 32, 32, 1, 1, IMG), (32, 24, 24, 1, 1, IMG)]), self.rules)
        self.assertEqual(picked["width"], 32)
        self.assertEqual(bc.validate_xcursor(xcursor([(24, 48, 48, 1, 1, IMG)]), self.rules)["width"], 48)
        self.bad(xcursor([(24, 49, 1, 0, 0, IMG), (32, 24, 24, 1, 1, IMG)]), "per axis")
        first = bc.validate_xcursor(xcursor([(24, 20, 20, 1, 1, IMG), (24, 24, 24, 1, 1, IMG)]), self.rules)
        self.assertEqual(first["width"], 20)
        self.bad(xcursor([(24, 257, 1, 0, 0, IMG)]), "per axis")
        self.assertEqual(bc.validate_xcursor(xcursor([(0xffffffff, 24, 24, 1, 1, IMG)]), self.rules)["width"], 24)
        picked = bc.validate_xcursor(xcursor([(0x80000010, 32, 32, 1, 1, IMG), (25, 24, 24, 1, 1, IMG)]), self.rules)
        self.assertEqual(picked["width"], 24)
        # A signed -1 would be only 25 away from 24 and beat 64.
        picked = bc.validate_xcursor(xcursor([(0xffffffff, 32, 32, 1, 1, IMG), (64, 24, 24, 1, 1, IMG)]), self.rules)
        self.assertEqual(picked["width"], 24)
        self.bad(xcursor([(10023, 24, 24, 1, 1, IMG)]), "selects no frame", dict(self.rules, distance_cutoff=9999))
        self.bad(xcursor([(24, 24, 24, 1, 1, 0x12345)]), "not an image")

    def test_hotspots_and_all_frame_rules(self):
        self.bad(xcursor([(24, 24, 24, 24, 1, IMG)]), "hotspot")
        self.bad(xcursor([(24, 24, 24, 1, 1, IMG), (48, 48, 48, 60, 1, IMG)]), "hotspot")
        self.bad(xcursor([(24, 24, 24, 1, 1, IMG), (512, 512, 512, 1, 1, IMG)]), "per axis")

    def test_the_selected_frame_must_lie_in_the_read_prefix(self):
        data = xcursor([(48, 48, 48, 1, 1, IMG), (24, 24, 24, 1, 1, IMG)])
        self.bad(data, "the bytes the loader reads", dict(self.rules, read_prefix_bytes=len(data) - 100))
        self.bad(data, "the bytes the loader reads", dict(self.rules, read_prefix_bytes=len(data) - 24 * 24 * 4 - 20))

    def test_both_kernel_buffers_bound_the_frame(self):
        rules = dict(self.rules, target_size=64, max_axis=64, frame_pixels=min(64 * 64, 48 * 48), save_under=48)
        self.bad(xcursor([(64, 64, 64, 1, 1, IMG)]), "does not fit", rules)


class ProtectedWorkerContract(unittest.TestCase):
    def test_worker_pending_contract_requires_matching_claim_base_and_hash(self):
        import hashlib
        from unittest import mock

        base_bytes = b'{"version": 1}\n'
        new_content = '{"version": 2}\n'
        base_sha256 = hashlib.sha256(base_bytes).hexdigest()
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            gdir = root / ".git"
            gdir.mkdir()
            entry = {
                "path": bc.CONTRACT,
                "base_sha256": base_sha256,
                "content": new_content,
                "claim_id": "claim-1",
                "base_sha": "a" * 40,
            }
            bc._write_protected_edit_file(gdir / "protected-edits.json", entry)

            with mock.patch.object(bc, "_worker_git_dir", return_value=gdir):
                # Unauthorized worker gets None.
                with mock.patch.object(bc, "_worker_lane_authorized_for_contract", return_value=None):
                    self.assertIsNone(bc._worker_pending_contract(root, base_bytes))
                # Matching claim_id, base_sha, and base_sha256 returns pending bytes.
                with mock.patch.object(bc, "_worker_lane_authorized_for_contract", return_value=("lane-14", "claim-1", "a" * 40)):
                    self.assertEqual(bc._worker_pending_contract(root, base_bytes), new_content.encode("utf-8"))
                    # Mismatched base_sha256 returns None.
                    self.assertIsNone(bc._worker_pending_contract(root, b'{"version": 99}\n'))
                # Different claim_id returns None (no stale cross-claim leakage).
                with mock.patch.object(bc, "_worker_lane_authorized_for_contract", return_value=("lane-14", "claim-2", "a" * 40)):
                    self.assertIsNone(bc._worker_pending_contract(root, base_bytes))
                # Supported rebase onto a newer main base with unchanged brand-contract.json (matching base_sha256)
                # preserves the claim-bound pending request.
                with mock.patch.object(bc, "_worker_lane_authorized_for_contract", return_value=("lane-14", "claim-1", "b" * 40)):
                    self.assertEqual(bc._worker_pending_contract(root, base_bytes), new_content.encode("utf-8"))


class SubreaperShimReaper(unittest.TestCase):
    def test_pidns_supervision_requires_unshare_and_bounds_cold_probe(self):
        import sys
        import threading
        import time
        import uuid
        from unittest import mock

        # Missing unshare/setpriv or unshare refused with EPERM (CI container without user
        # namespaces) falls back cleanly to process-group supervision instead of failing.
        with mock.patch.object(bc, "_PIDNS_PREFIX_CACHE", bc._UNSET), \
             mock.patch.object(bc, "_which_bounded", return_value=None):
            self.assertEqual(bc._pidns_prefix(), [])
        with mock.patch.object(bc, "_PIDNS_PREFIX_CACHE", bc._UNSET), \
             mock.patch.object(bc, "_which_bounded", side_effect=lambda n, **kw: "/usr/bin/unshare" if n == "unshare" else None):
            self.assertEqual(bc._pidns_prefix(), [])

        # Simulated CI container where unshare exits 1 with "Operation not permitted":
        # falls back to process_group=0, runs commands cleanly, and reaps timed-out
        # wrapper + sleeping grandchild trees via os.killpg with zero survivors.
        with tempfile.TemporaryDirectory() as td_eperm:
            fake_unshare = Path(td_eperm) / "unshare"
            fake_unshare.write_text("#!/bin/sh\necho 'unshare: unshare failed: Operation not permitted' >&2\nexit 1\n")
            fake_unshare.chmod(0o755)
            tok_pg = f"bc_pgroup_fallback_{uuid.uuid4().hex}"
            pg_wrapper = Path(td_eperm) / "pg_wrap.sh"
            pg_wrapper.write_text(
                f"#!/bin/sh\n'{sys.executable}' -c 'import time; time.sleep(30)' '{tok_pg}' &\nwait\n"
            )
            pg_wrapper.chmod(0o755)
            saved_cache_pg = bc._PIDNS_PREFIX_CACHE
            bc._PIDNS_PREFIX_CACHE = bc._UNSET
            try:
                with mock.patch.dict(os.environ, {"PATH": f"{td_eperm}:{os.environ.get('PATH', '')}"}), \
                     mock.patch.dict(bc._TOOL_CACHE, {}, clear=True):
                    tools_pg = bc._resolve_pidns_tools()
                    self.assertEqual(tools_pg[0], "pgroup")
                    rc_ok, out_ok, _ = bc._run_bounded(["echo", "pgroup-ok"], timeout=10, label="pgroup-ok")
                    self.assertEqual(rc_ok, 0)
                    self.assertEqual(out_ok.strip(), "pgroup-ok")
                    with self.assertRaises(bc.ContractError):
                        bc._run_bounded([str(pg_wrapper)], timeout=60, deadline=time.monotonic() + 0.25, label="pgroup-reap")
                self.assertEqual(_host_pids_after_kill(tok_pg), [], "pgroup fallback leaked grandchild after timeout")
            finally:
                bc._PIDNS_PREFIX_CACHE = saved_cache_pg

        # Cold _pidns_prefix() resolves unshare+setpriv+sh when PID namespaces are supported.
        with mock.patch.object(bc, "_PIDNS_PREFIX_CACHE", bc._UNSET), \
             mock.patch.object(bc, "_which_bounded", side_effect=lambda n, **kw: f"/usr/bin/{n}"), \
             mock.patch.object(bc, "_probe_unshare_supported", return_value=True):
            prefix = bc._pidns_prefix()
        self.assertIn("/usr/bin/unshare", prefix)
        self.assertIn("--pdeathsig", prefix)

        # Tight deadlines below _MIN_LAUNCH_BUDGET_S (e.g. 1ms) are refused BEFORE both
        # _which_bounded AND Popen in both bounded runners.
        for runner in (bc._run_bounded, bc._run_bounded_bytes):
            with mock.patch.object(bc, "_PIDNS_PREFIX_CACHE", bc._UNSET), \
                 mock.patch.object(bc, "_which_bounded", side_effect=AssertionError("must not lookup under tight budget")), \
                 mock.patch.object(bc.subprocess, "Popen", side_effect=AssertionError("must not spawn under tight budget")):
                t0 = time.monotonic()
                with self.assertRaises(bc.ContractError) as ctx_t:
                    runner(["true"], timeout=60, deadline=t0 + 0.001, label="tight-1ms")
                elapsed = time.monotonic() - t0
            self.assertIn("deadline exceeded", str(ctx_t.exception))
            self.assertLess(elapsed, 0.001)

        # Admitted cold _which_bounded lookup exceeding 55ms deadline is bounded by the daemon
        # launch worker in BOTH runners, never poisons _PIDNS_PREFIX_CACHE, and subsequent
        # supervised commands still succeed.
        for runner in (bc._run_bounded, bc._run_bounded_bytes):
            lookup_done = threading.Event()

            def slow_which(name, **_kw):
                try:
                    time.sleep(0.10)
                    return f"/usr/bin/{name}"
                finally:
                    lookup_done.set()

            with mock.patch.object(bc, "_PIDNS_PREFIX_CACHE", bc._UNSET), \
                 mock.patch.object(bc, "_which_bounded", side_effect=slow_which), \
                 mock.patch.object(bc.subprocess, "Popen", side_effect=AssertionError("must not spawn after cancel")):
                try:
                    t0 = time.monotonic()
                    with self.assertRaises(bc.ContractError) as ctx_w:
                        runner(["true"], timeout=60, deadline=t0 + 0.055, label="slow-which")
                    elapsed = time.monotonic() - t0
                finally:
                    self.assertTrue(lookup_done.wait(timeout=2.0), "slow lookup worker did not finish")
            self.assertIn("timed out", str(ctx_w.exception))
            self.assertLess(elapsed, 0.075, f"cold lookup overran deadline ({elapsed:.3f}s)")
        rc_post, _, _ = bc._run_bounded(["true"], timeout=10, label="post-slow-which")
        self.assertEqual(rc_post, 0)

        # Late completion with a slow 300ms proc.wait() keeps blocking cleanup off the caller
        # thread and uses proc.kill() directly so no real host PID can ever be signaled even
        # if an assertion fails or cleanup times out.
        reaped_ev = threading.Event()
        late_kills = []

        class LateSlowReapProc:
            pid = 999993
            stdin = stdout = stderr = None
            def kill(self):
                late_kills.append((self.pid, __import__("signal").SIGKILL))
            def wait(self, timeout=None):
                time.sleep(0.30)
                reaped_ev.set()
                return 0

        def late_popen(*_a, **_kw):
            time.sleep(0.065)
            return LateSlowReapProc()

        with mock.patch.object(bc.subprocess, "Popen", side_effect=late_popen):
            try:
                t0 = time.monotonic()
                with self.assertRaises(bc.ContractError):
                    bc._run_bounded(["true"], timeout=60, deadline=t0 + 0.055, label="late-reap")
                elapsed = time.monotonic() - t0
            finally:
                self.assertTrue(reaped_ev.wait(timeout=2.0), "daemon worker did not finish late cleanup")
        self.assertLess(elapsed, 0.075, f"caller ran blocking late cleanup ({elapsed:.3f}s)")
        self.assertEqual(late_kills, [(999993, __import__("signal").SIGKILL)])

        # Cold Make discovery (_makefile_build_env) and explicit executable paths both bound
        # stalled individual filesystem stat/access calls on deadline-bounded workers.
        with tempfile.TemporaryDirectory() as td:
            mk_root = Path(td)
            (mk_root / "Makefile").write_text("HOST_CC := cc\nOBJCOPY := llvm-objcopy\n")
            stat_done_mk = threading.Event()

            real_isfile = os.path.isfile

            def slow_isfile_mk(path):
                if "/slow_mount_bc" not in str(path):
                    return real_isfile(path)
                try:
                    time.sleep(0.12)
                    return False
                finally:
                    stat_done_mk.set()

            with mock.patch.dict(os.environ, {"PATH": "/slow_mount_bc"}), \
                 mock.patch.dict(bc._TOOL_CACHE, {}, clear=True), \
                 mock.patch.dict(bc._MAKE_ENV_CACHE, {}, clear=True), \
                 mock.patch.object(bc.os.path, "isfile", side_effect=slow_isfile_mk):
                try:
                    t0 = time.monotonic()
                    with self.assertRaises(bc.ContractError) as ctx_mk:
                        bc._makefile_build_env(mk_root, deadline=t0 + 0.055)
                    elapsed_mk = time.monotonic() - t0
                finally:
                    self.assertTrue(stat_done_mk.wait(timeout=2.0))
            self.assertIn("deadline exceeded", str(ctx_mk.exception))
            self.assertLess(elapsed_mk, 0.085, f"stalled Make stat overran deadline ({elapsed_mk:.3f}s)")

            stat_done_exp = threading.Event()

            def slow_isfile_exp(_path):
                try:
                    time.sleep(0.12)
                    return False
                finally:
                    stat_done_exp.set()

            with mock.patch.object(bc.os.path, "isfile", side_effect=slow_isfile_exp):
                try:
                    t0 = time.monotonic()
                    with self.assertRaises(bc.ContractError) as ctx_exp:
                        bc._which_bounded("/slow_mount_bc/clang-19", deadline=t0 + 0.055)
                    elapsed_exp = time.monotonic() - t0
                finally:
                    self.assertTrue(stat_done_exp.wait(timeout=2.0))
            self.assertIn("deadline exceeded", str(ctx_exp.exception))
            self.assertLess(elapsed_exp, 0.085, f"stalled explicit path stat overran deadline ({elapsed_exp:.3f}s)")

        # Launch delay exceeding command timeout (150ms) but shorter than outer deadline (450ms)
        # must time out at the command timeout in BOTH bounded runners.
        for runner in (bc._run_bounded, bc._run_bounded_bytes):
            launch_done = threading.Event()

            class DummyProc:
                pid = 999994
                stdin = stdout = stderr = None
                def kill(self): pass
                def wait(self, timeout=None): return 0

            def slow_launch(*_a, **_kw):
                try:
                    time.sleep(0.25)
                    return DummyProc()
                finally:
                    launch_done.set()

            with mock.patch.object(bc.subprocess, "Popen", side_effect=slow_launch):
                try:
                    t0 = time.monotonic()
                    with self.assertRaises(bc.ContractError) as ctx_to:
                        runner(["true"], timeout=0.15, deadline=t0 + 0.45, label="cmd-timeout")
                    elapsed_to = time.monotonic() - t0
                finally:
                    self.assertTrue(launch_done.wait(timeout=2.0))
            self.assertIn("timed out", str(ctx_to.exception))
            self.assertLess(elapsed_to, 0.20, f"startup exceeded command timeout ({elapsed_to:.3f}s)")

        # Deterministic cancellation at the lock boundary leaves _PIDNS_PREFIX_CACHE unset and
        # waits for actual worker done.set() completion (no sleep heuristic).
        real_event = threading.Event
        captured_done = []

        def tracking_event():
            ev = real_event()
            captured_done.append(ev)
            return ev

        pause_enter = threading.Event()
        pause_release = threading.Event()

        def paused_which(name, **_kw):
            if name == "sh":
                pause_enter.set()
                pause_release.wait(timeout=2.0)
            return f"/usr/bin/{name}"

        saved_cache = bc._PIDNS_PREFIX_CACHE
        bc._PIDNS_PREFIX_CACHE = bc._UNSET
        try:
            with mock.patch.object(bc.threading, "Event", side_effect=tracking_event), \
                 mock.patch.object(bc, "_which_bounded", side_effect=paused_which), \
                 mock.patch.object(bc.subprocess, "Popen", side_effect=AssertionError("must not spawn after cancel")):
                t0 = time.monotonic()
                with self.assertRaises(bc.ContractError):
                    bc._run_bounded(["true"], timeout=60, deadline=t0 + 0.06, label="atomic-cache")
                self.assertTrue(pause_enter.is_set(), "worker did not reach final lookup before cancel")
                pause_release.set()
                self.assertTrue(captured_done, "no worker completion event captured")
                self.assertTrue(captured_done[-1].wait(timeout=2.0), "worker did not finish cancellation")
            self.assertIs(bc._PIDNS_PREFIX_CACHE, bc._UNSET, "cancelled worker published supervisor cache")
        finally:
            bc._PIDNS_PREFIX_CACHE = saved_cache

        # Subreaper regression: pre-setpriv startup delay (parent exits BEFORE setpriv installs
        # PDEATHSIG, with Popen return delayed past parent exit so ordinary timeout cleanup cannot
        # kill the wrapper first) must NOT execute the compilable workload; unguarded control DOES.
        with tempfile.TemporaryDirectory() as td_sr:
            sr_dir = Path(td_sr)
            marker_file = sr_dir / "workload_ran"
            ctrl_marker = sr_dir / "ctrl_ran"
            delayed_setpriv = sr_dir / "setpriv"
            real_setpriv = bc._which_bounded("setpriv")
            delayed_setpriv.write_text(f"#!/bin/sh\nsleep 0.35\nexec '{real_setpriv}' \"$@\"\n")
            delayed_setpriv.chmod(0o755)
            tok_sr = f"bc_subreaper_{uuid.uuid4().hex}"
            wl_code = f"open({str(marker_file)!r}, 'w').write('ran'); import time; time.sleep(30)"
            ctrl_code = f"open({str(ctrl_marker)!r}, 'w').write('ran')"
            r_ctrl = subprocess.run([sys.executable, "-c", ctrl_code], timeout=5)
            self.assertEqual(r_ctrl.returncode, 0)
            self.assertTrue(ctrl_marker.exists(), "control workload did not execute")
            cli_script = sr_dir / "cli.py"
            cli_script.write_text(
                f"import importlib.util, os, subprocess, sys, time\n"
                f"os.environ['PATH'] = {str(sr_dir)!r} + ':' + os.environ.get('PATH', '')\n"
                f"s = importlib.util.spec_from_file_location('bc', {str(ROOT / 'scripts/brand_contract.py')!r})\n"
                f"m = importlib.util.module_from_spec(s); s.loader.exec_module(m)\n"
                f"real_popen = subprocess.Popen\n"
                f"def delayed_return_popen(*a, **kw):\n"
                f"    p = real_popen(*a, **kw)\n"
                f"    time.sleep(0.25)\n"
                f"    return p\n"
                f"m.subprocess.Popen = delayed_return_popen\n"
                f"try:\n"
                f"    m._run_bounded([sys.executable, '-c', {wl_code!r}, {tok_sr!r}], timeout=60, deadline=time.monotonic() + 0.08, label='pre-setpriv')\n"
                f"except m.ContractError:\n"
                f"    pass\n"
            )
            sr_code = (
                f"import ctypes, os, subprocess, sys, time\n"
                f"assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0\n"
                f"p = subprocess.Popen([sys.executable, {str(cli_script)!r}])\n"
                f"p.wait(timeout=5)\n"
                f"deadline = time.monotonic() + 2.0\n"
                f"while time.monotonic() < deadline:\n"
                f"    try:\n"
                f"        pid, _ = os.waitpid(-1, os.WNOHANG)\n"
                f"        if pid == 0:\n"
                f"            time.sleep(0.02)\n"
                f"    except ChildProcessError:\n"
                f"        break\n"
            )
            r_sr = subprocess.run([sys.executable, "-c", sr_code], timeout=10)
            self.assertEqual(r_sr.returncode, 0)
            self.assertFalse(marker_file.exists(), "workload ran despite parent dying before setpriv")
            self.assertEqual(_host_pids_after_kill(tok_sr), [])

        # Complete CLI process exit under a timed-out supervised worker (including delayed Popen
        # return before CLI shutdown) leaves zero surviving children.
        tok_cli = f"bc_cli_exit_{uuid.uuid4().hex}"
        cli_code = (
            f"import importlib.util, subprocess, sys, time\n"
            f"s = importlib.util.spec_from_file_location('bc', {str(ROOT / 'scripts/brand_contract.py')!r})\n"
            f"m = importlib.util.module_from_spec(s); s.loader.exec_module(m)\n"
            f"real_popen = subprocess.Popen\n"
            f"def delayed_popen(*a, **kw):\n"
            f"    p = real_popen(*a, **kw)\n"
            f"    time.sleep(0.25)\n"
            f"    return p\n"
            f"m.subprocess.Popen = delayed_popen\n"
            f"try:\n"
            f"    m._run_bounded([sys.executable, '-c', 'import time; time.sleep(30)', {tok_cli!r}], "
            f"timeout=60, deadline=time.monotonic() + 0.08, label='cli-exit')\n"
            f"except m.ContractError:\n"
            f"    pass\n"
        )
        t_cli0 = time.monotonic()
        r_cli = subprocess.run([sys.executable, "-c", cli_code], timeout=5)
        cli_elapsed = time.monotonic() - t_cli0
        self.assertEqual(r_cli.returncode, 0)
        self.assertLess(cli_elapsed, 0.8)
        self.assertEqual(_host_pids_after_kill(tok_cli), [])

        # BaseException (KeyboardInterrupt) interrupting _spawn_supervised's done.wait()
        # while Popen is delayed marks the job cancelled so the worker kills the late proc.
        kb_reaped = threading.Event()
        kb_kills = []

        class KbLateProc:
            pid = 999995
            stdin = stdout = stderr = None
            def kill(self):
                kb_kills.append((self.pid, __import__("signal").SIGKILL))
            def wait(self, timeout=None):
                kb_reaped.set()
                return 0

        def kb_late_popen(*_a, **_kw):
            time.sleep(0.08)
            return KbLateProc()

        real_ev = threading.Event

        class InterruptingEvent:
            def __init__(self):
                self._ev = real_ev()
            def set(self):
                self._ev.set()
            def is_set(self):
                return self._ev.is_set()
            def wait(self, timeout=None):
                time.sleep(0.01)
                raise KeyboardInterrupt("simulated ctrl-c during launch")

        with mock.patch.object(bc.subprocess, "Popen", side_effect=kb_late_popen), \
             mock.patch.object(bc.threading, "Event", InterruptingEvent):
            try:
                with self.assertRaises(KeyboardInterrupt):
                    bc._spawn_supervised(["true"], deadline=time.monotonic() + 2.0)
            finally:
                self.assertTrue(kb_reaped.wait(timeout=2.0), "late proc was not killed after KeyboardInterrupt")
        self.assertEqual(kb_kills, [(999995, __import__("signal").SIGKILL)])

    def test_mirror_tree_skips_concurrent_workspaces_worktrees_and_enforces_flat_dir_deadline(self):
        from unittest import mock

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Tracked .claude agent file MUST be mirrored; embedded .claude/worktrees MUST be skipped.
            (root / ".claude/agents").mkdir(parents=True)
            (root / ".claude/agents/checks-runner.md").write_text("# ok\n")
            (root / ".claude/worktrees/w1/build").mkdir(parents=True)
            (root / ".claude/worktrees/w1/build/big.o").write_text("artifact")
            # Simulated concurrent extraction workspace (with .brand_contract_tmp marker) is skipped,
            # while a tracked source directory named brand-contract-ext-* is preserved.
            (root / "tmp/brand-contract-ext-worker1/clean_snap").mkdir(parents=True)
            (root / "tmp/brand-contract-ext-worker1/.brand_contract_tmp").write_text("")
            (root / "tmp/brand-contract-ext-worker1/clean_snap/marker").write_text("w1")
            (root / "include/brand-contract-ext-common").mkdir(parents=True)
            (root / "include/brand-contract-ext-common/options.h").write_text("#define OPT 1\n")
            os.symlink("build_info.h", root / "include/alias.h")
            work2 = root / "tmp/brand-contract-ext-worker2"
            work2.mkdir(parents=True)
            dst = work2 / "clean_snap"

            bc._mirror_tree(root, dst, {"include/build_info.h"}, prune_dir=work2)
            self.assertTrue((dst / ".claude/agents/checks-runner.md").is_symlink())
            self.assertFalse((dst / ".claude/worktrees").exists())
            self.assertFalse((dst / "tmp/brand-contract-ext-worker1").exists())
            self.assertFalse((dst / "tmp/brand-contract-ext-worker2").exists())
            self.assertTrue((dst / "include/brand-contract-ext-common/options.h").is_symlink())
            self.assertTrue((dst / "include/alias.h").is_symlink())
            self.assertEqual(os.readlink(dst / "include/alias.h"), "build_info.h")

            # Staged snapshot exports skip-worktree tracked entries (--ignore-skip-worktree-bits).
            git_repo = root / "git_skip_wt"
            git_repo.mkdir()
            subprocess.run(["git", "-C", str(git_repo), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(git_repo), "config", "user.email", "t@t"], check=True)
            subprocess.run(["git", "-C", str(git_repo), "config", "user.name", "t"], check=True)
            (git_repo / "include").mkdir()
            (git_repo / "include/kept.h").write_text("#define KEPT 1\n")
            subprocess.run(["git", "-C", str(git_repo), "add", "include/kept.h"], check=True)
            subprocess.run(["git", "-C", str(git_repo), "update-index", "--skip-worktree", "include/kept.h"], check=True)
            snap_out = bc._snapshot_for_compile(bc.Tree(git_repo, staged=True), root / "snap_work")
            self.assertTrue((snap_out / "include/kept.h").is_file())

            # push_macro / pop_macro restoring a bounded __builtin_LINE() helper is refused by
            # _check_macro_redefinitions (historical #define bodies are preserved across #undef).
            pm_root = root / "pm_src"
            pm_root.mkdir()
            (pm_root / "helper.h").write_text(
                "#define HELPER (__builtin_LINE() > 10 && __builtin_LINE() < 500 ? 32 : 24)\n"
                "#pragma push_macro(\"HELPER\")\n"
                "#undef HELPER\n"
                "#define HELPER 24\n"
                "#pragma pop_macro(\"HELPER\")\n"
            )
            (pm_root / "tu.c").write_text(
                "#include \"helper.h\"\n"
                "#define XCUR_TARGET_SIZE HELPER\n"
                "int cursor_init(void) { return XCUR_TARGET_SIZE; }\n"
            )
            cc = bc._find_tool(("clang-19", "clang", "gcc"), "C compiler")
            with self.assertRaises(bc.ContractError) as ctx_pm:
                bc._check_macro_redefinitions([cc], [f"-I{pm_root}"], pm_root / "tu.c", "tu.c", pm_root, ("cursor_init",), set())
            self.assertIn("__builtin_", str(ctx_pm.exception))

            # Extraction-level deadline check: charge simulated time for BOTH symlink creation
            # and TemporaryDirectory teardown (unlink) inside _compile_extractors, proving the
            # caller receives ContractError within the shared deadline.
            flat_src = root / "flat_src"
            flat_src.mkdir()
            (flat_src / "Makefile").write_text("GENERATED_HDRS := include/build_info.h\n")
            for i in range(600):
                (flat_src / f"f{i:04d}.h").write_text("")
            sim_now = [0.0]
            real_symlink = os.symlink
            real_unlink = os.unlink

            def timed_symlink(*args, **kwargs):
                sim_now[0] += 0.001
                return real_symlink(*args, **kwargs)

            def timed_unlink(*args, **kwargs):
                sim_now[0] += 0.0005
                return real_unlink(*args, **kwargs)

            fake_env = {
                "HOST_CC": "cc", "OBJCOPY": "llvm-objcopy",
                "GENERATED_HDRS": "include/build_info.h", "BUILD_DIR": "build",
            }
            budget = 0.25
            tree = bc.Tree(flat_src, deadline=budget)
            with mock.patch.object(bc, "_makefile_build_env", return_value=fake_env), \
                 mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_now[0]), \
                 mock.patch.object(os, "symlink", side_effect=timed_symlink), \
                 mock.patch.object(os, "unlink", side_effect=timed_unlink):
                with self.assertRaises(bc.ContractError) as ctx:
                    bc._compile_extractors(tree)
            self.assertIn("deadline exceeded", str(ctx.exception))
            self.assertLessEqual(sim_now[0], budget)

            # Downstream expiration after mirror completion: mirror finishes in ~0.12s (120 files),
            # downstream work advances clock to work_deadline, and teardown of the single mirror
            # still completes within the caller's total budget.
            mid_src = root / "mid_src"
            mid_src.mkdir()
            (mid_src / "Makefile").write_text("GENERATED_HDRS := include/build_info.h\n")
            for i in range(120):
                (mid_src / f"m{i:04d}.h").write_text("")
            sim_now2 = [0.0]

            def timed_symlink2(*args, **kwargs):
                sim_now2[0] += 0.001
                return real_symlink(*args, **kwargs)

            def timed_unlink2(*args, **kwargs):
                sim_now2[0] += 0.0005
                return real_unlink(*args, **kwargs)

            def fake_check_macro(*args, **kwargs):
                # Consume up to the passed work_deadline, then fail as a timeout.
                dl = kwargs.get("deadline")
                if dl is not None:
                    sim_now2[0] = max(sim_now2[0], dl)
                raise bc.ContractError("downstream deadline exceeded")

            budget2 = 0.50
            tree2 = bc.Tree(mid_src, deadline=budget2)
            with mock.patch.object(bc, "_makefile_build_env", return_value=fake_env), \
                 mock.patch.object(bc, "_find_tool", return_value="/usr/bin/true"), \
                 mock.patch.object(bc, "_tu_spec", return_value=(["cc"], [])), \
                 mock.patch.object(bc, "_check_macro_redefinitions", side_effect=fake_check_macro), \
                 mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_now2[0]), \
                 mock.patch.object(os, "symlink", side_effect=timed_symlink2), \
                 mock.patch.object(os, "unlink", side_effect=timed_unlink2):
                with self.assertRaises(bc.ContractError) as ctx2:
                    bc._compile_extractors(tree2)
            self.assertIn("deadline exceeded", str(ctx2.exception))
            self.assertLessEqual(sim_now2[0], budget2)

            # Staged snapshot teardown reserve: export creates 100 tracked files (0.10s), Make
            # discovery times out at work_deadline, and removing snap stays within budget; same
            # when Make succeeds, mirror creates 100 links (0.10s), and downstream times out
            # leaving both snap and mirror to remove.
            for stage_fail in ("make", "downstream"):
                sim_s = [0.0]

                def fake_snap(_tree, work_dir, *, deadline=None):
                    snap_dir = work_dir / "snap"
                    snap_dir.mkdir(parents=True, exist_ok=True)
                    (snap_dir / "Makefile").write_text("GENERATED_HDRS := include/build_info.h\n")
                    for idx in range(100):
                        (snap_dir / f"s{idx:04d}.h").write_text("")
                        sim_s[0] += 0.001
                    return snap_dir

                def timed_symlink_s(*args, **kwargs):
                    sim_s[0] += 0.001
                    return real_symlink(*args, **kwargs)

                def timed_unlink_s(*args, **kwargs):
                    sim_s[0] += 0.0005
                    return real_unlink(*args, **kwargs)

                def fake_make_s(_snap, *, deadline=None):
                    if stage_fail == "make":
                        if deadline is not None:
                            sim_s[0] = max(sim_s[0], deadline)
                        raise bc.ContractError("make deadline exceeded")
                    return fake_env

                def fake_check_s(*args, **kwargs):
                    dl = kwargs.get("deadline")
                    if dl is not None:
                        sim_s[0] = max(sim_s[0], dl)
                    raise bc.ContractError("downstream deadline exceeded")

                s_budget = 0.50
                s_tree = bc.Tree(mid_src, staged=True, deadline=s_budget)
                with mock.patch.object(bc, "_snapshot_for_compile", side_effect=fake_snap), \
                     mock.patch.object(bc, "_makefile_build_env", side_effect=fake_make_s), \
                     mock.patch.object(bc, "_find_tool", return_value="/usr/bin/true"), \
                     mock.patch.object(bc, "_tu_spec", return_value=(["cc"], [])), \
                     mock.patch.object(bc, "_check_macro_redefinitions", side_effect=fake_check_s), \
                     mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_s[0]), \
                     mock.patch.object(os, "symlink", side_effect=timed_symlink_s), \
                     mock.patch.object(os, "unlink", side_effect=timed_unlink_s):
                    with self.assertRaises(bc.ContractError) as ctx_s:
                        bc._compile_extractors(s_tree)
                self.assertIn("deadline exceeded", str(ctx_s.exception))
                self.assertLessEqual(sim_s[0], s_budget)

            # Stalled supervisor cancellation must stay within the absolute deadline across both
            # SIGTERM and post-SIGKILL wait phases and never restart waits on repeated cleanup.
            sim_r = [0.0]
            killed_sigs = []

            class FakeStalledProc:
                pid = 424242
                stdout = None
                stderr = None
                returncode = None

                def poll(self):
                    return None

                def communicate(self, input=None, timeout=None):
                    if timeout is not None:
                        sim_r[0] += timeout
                    raise subprocess.TimeoutExpired(["fake"], timeout or 0)

                def wait(self, timeout=None):
                    if timeout is not None:
                        sim_r[0] += timeout
                    raise subprocess.TimeoutExpired(["fake"], timeout or 0)

            r_budget = 4.0
            with mock.patch.object(bc, "_spawn_supervised", return_value=FakeStalledProc()), \
                 mock.patch.object(os, "kill", side_effect=lambda p, s: killed_sigs.append((p, s))), \
                 mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_r[0]):
                with self.assertRaises(bc.ContractError) as ctx_r:
                    bc._run_bounded(["fake"], timeout=60, deadline=r_budget, label="stalled-sup")
            self.assertIn("timed out", str(ctx_r.exception))
            self.assertLessEqual(sim_r[0], r_budget + 1e-6)
            self.assertTrue(any(sig == __import__("signal").SIGKILL for _, sig in killed_sigs))

            # Delayed spawn (0.12s with 0.20s budget) in BOTH _run_bounded and _run_bounded_bytes
            # recomputes the communication budget after spawn and stays within the deadline.
            for runner in (bc._run_bounded, bc._run_bounded_bytes):
                sim_d = [0.0]

                class DelayedProc:
                    pid = 424243
                    stdout = None
                    stderr = None
                    returncode = None
                    def poll(self): return None
                    def communicate(self, input=None, timeout=None):
                        if timeout is not None: sim_d[0] += timeout
                        raise subprocess.TimeoutExpired(["fake"], timeout or 0)
                    def wait(self, timeout=None):
                        if timeout is not None: sim_d[0] += timeout
                        raise subprocess.TimeoutExpired(["fake"], timeout or 0)

                def delayed_spawn2(*_a, **_kw):
                    sim_d[0] += 0.12
                    return DelayedProc()

                with mock.patch.object(bc, "_spawn_supervised", side_effect=delayed_spawn2), \
                     mock.patch.object(os, "kill", lambda _p, _s: None), \
                     mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_d[0]):
                    with self.assertRaises(bc.ContractError):
                        runner(["fake"], timeout=60, deadline=0.20, label="delayed-spawn")
                self.assertLessEqual(sim_d[0], 0.20 + 1e-6)

            # Real stalled-supervisor escalation with a multithreaded worker:
            # worker signals readiness AFTER starting all 32 threads; in PID-namespace mode it also
            # detaches via start_new_session=True, and O(1) SIGKILL kills the worker and all threads
            # within the teardown budget (in pgroup fallback mode, stays in the supervised group).
            import signal
            import sys
            import time
            import uuid
            use_pidns = bc._resolve_pidns_tools()[0] == "pidns"
            threads_ready = root / "threads.ready"
            tok_det = f"bc_det_{uuid.uuid4().hex}"
            worker_py = (
                "import threading, time\n"
                "ev = threading.Event()\n"
                "started = []\n"
                "def _w():\n"
                "    started.append(1)\n"
                "    ev.wait(60)\n"
                "for _ in range(32):\n"
                "    threading.Thread(target=_w, daemon=True).start()\n"
                "while len(started) < 32:\n"
                "    time.sleep(0.005)\n"
                f"open({str(threads_ready)!r}, 'w').write('ready')\n"
                "time.sleep(60)\n"
            )
            detach_kw = ", start_new_session=True" if use_pidns else ""
            real_proc = bc._spawn_supervised([
                sys.executable, "-c",
                f"import subprocess, sys, time; "
                f"subprocess.Popen([sys.executable, '-c', {worker_py!r}, {tok_det!r}]{detach_kw}); "
                f"time.sleep(60)",
            ])
            try:
                t_wait = time.monotonic() + 5.0
                while (not threads_ready.exists() or not _host_pids_with_token(tok_det)) and time.monotonic() < t_wait:
                    time.sleep(0.02)
                self.assertTrue(threads_ready.exists(), "32-thread worker never finished starting threads")
                self.assertTrue(_host_pids_with_token(tok_det), "worker argv token not visible")
                os.kill(real_proc.pid, signal.SIGSTOP)
                t_reap0 = time.monotonic()
                bc._reap_process_trees([real_proc], timeout=0.05, deadline=t_reap0 + 0.05)
                reap_elapsed = time.monotonic() - t_reap0
                self.assertLess(reap_elapsed, 0.10)
                t_dead = time.monotonic() + 2.0
                while _host_pids_with_token(tok_det) and time.monotonic() < t_dead:
                    time.sleep(0.02)
                self.assertEqual(_host_pids_after_kill(tok_det), [], "worker survived escalation")
            finally:
                try:
                    os.kill(real_proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                for pid in _host_pids_with_token(tok_det):
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except OSError:
                        pass

            # Source/flag preparation exhausting work_deadline on the 5th rebase call (first
            # compiler-loop rebase, after the 4 preprocessing rebases) triggers the pre-launch
            # check immediately before _spawn_supervised with zero compilers launched.
            prep_src = root / "prep_src"
            for rel in (bc.INPUTS["icon_store"], bc.INPUTS["irespack"],
                        bc.INPUTS["cursor_driver"], bc.INPUTS["mkfs"],
                        bc.INPUTS["icon_header"], bc.INPUTS["cursor_header"]):
                p = prep_src / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("/* stub */\n")
            (prep_src / "Makefile").write_text("GENERATED_HDRS :=\n")
            sim_p = [0.019]
            prep_launched = []
            rebase_calls = [0]
            real_rebase = bc._rebase_flags_to_snap

            def slow_rebase(*args, **kwargs):
                rebase_calls[0] += 1
                if rebase_calls[0] == 5:
                    sim_p[0] += 0.003
                return real_rebase(*args, **kwargs)

            bc._TU_EXTRACT_CACHE.clear()
            prep_env = {"HOST_CC": "cc", "OBJCOPY": "llvm-objcopy", "GENERATED_HDRS": "", "BUILD_DIR": "build"}
            prep_tree = bc.Tree(prep_src, deadline=0.020)
            with mock.patch.object(bc, "_makefile_build_env", return_value=prep_env), \
                 mock.patch.object(bc, "_find_tool", return_value="/usr/bin/true"), \
                 mock.patch.object(bc, "_tu_spec", return_value=(["cc"], [])), \
                 mock.patch.object(bc, "_check_macro_redefinitions", return_value="d"), \
                 mock.patch.object(bc, "_preprocessed_enum_members", return_value=["A"]), \
                 mock.patch.object(bc, "_rebase_flags_to_snap", side_effect=slow_rebase), \
                 mock.patch.object(bc, "_spawn_supervised", side_effect=lambda *a, **kw: prep_launched.append(a)), \
                 mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_p[0]):
                with self.assertRaises(bc.ContractError) as ctx_p:
                    bc._compile_extractors(prep_tree)
            self.assertEqual(rebase_calls[0], 5)
            self.assertIn("before launching extractor TU", str(ctx_p.exception))
            self.assertEqual(prep_launched, [])

            # Delayed-spawn parallel compiler batch stops launching once work_deadline expires
            # and reaps already-launched supervisors without starting remaining TUs.
            batch_src = root / "batch_src"
            for rel in (bc.INPUTS["icon_store"], bc.INPUTS["irespack"],
                        bc.INPUTS["cursor_driver"], bc.INPUTS["mkfs"],
                        bc.INPUTS["icon_header"], bc.INPUTS["cursor_header"]):
                p = batch_src / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("/* stub */\n")
            (batch_src / "Makefile").write_text("GENERATED_HDRS :=\n")
            sim_b = [0.0]
            launched = []
            reaped_batches = []

            class BatchProc:
                def __init__(self, pid):
                    self.pid = pid
                    self.stdout = None
                    self.stderr = None
                    self.returncode = 0
                def poll(self): return None
                def wait(self, timeout=None): return 0

            def fake_batch_spawn(*_a, **_kw):
                sim_b[0] += 0.012
                p = BatchProc(6000 + len(launched))
                launched.append(p)
                return p

            bc._TU_EXTRACT_CACHE.clear()
            batch_env = {"HOST_CC": "cc", "OBJCOPY": "llvm-objcopy", "GENERATED_HDRS": "", "BUILD_DIR": "build"}
            batch_tree = bc.Tree(batch_src, deadline=0.020)
            with mock.patch.object(bc, "_makefile_build_env", return_value=batch_env), \
                 mock.patch.object(bc, "_find_tool", return_value="/usr/bin/true"), \
                 mock.patch.object(bc, "_tu_spec", return_value=(["cc"], [])), \
                 mock.patch.object(bc, "_check_macro_redefinitions", return_value="d"), \
                 mock.patch.object(bc, "_preprocessed_enum_members", return_value=["A"]), \
                 mock.patch.object(bc, "_spawn_supervised", side_effect=fake_batch_spawn), \
                 mock.patch.object(bc, "_reap_process_trees", side_effect=lambda ps, **kw: reaped_batches.append(list(ps))), \
                 mock.patch.object(bc.time, "monotonic", side_effect=lambda: sim_b[0]):
                with self.assertRaises(bc.ContractError) as ctx_b:
                    bc._compile_extractors(batch_tree)
            self.assertIn("deadline exceeded", str(ctx_b.exception))
            self.assertEqual(len(launched), 2)
            self.assertTrue(reaped_batches and len(reaped_batches[0]) == 2)


if __name__ == "__main__":
    unittest.main()
