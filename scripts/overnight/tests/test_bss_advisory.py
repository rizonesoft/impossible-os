#!/usr/bin/env python3
"""section-manifest.py carries the kernel image placement sensor as an ADVISORY.

`scripts/overnight/bss-headroom.py` is the build's placement gate and, read
through the manifest, the advisory a kernel-touching section sees before it
implements. Both directions are pinned: a well-placed image adds no gate line
(the value is lost if it cries wolf), a misplaced one does, and a missing
artifact is never a finding. The sensor's own selftest holds the refusal
controls (straddling the user window, landing in OVMF's MEMFD, breaking the
fixed VMA-LMA offset).
"""
import importlib.util
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
MANIFEST = HERE.parent / "section-manifest.py"

HDR = ("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
       "#define MM_KERNEL_PHYS_BASE   0x{phys:016x}ULL\n")


def _mod():
    spec = importlib.util.spec_from_file_location("section_manifest", MANIFEST)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _root(d, phys_start, phys_end, base=0x2000000):
    r = pathlib.Path(d)
    (r / "user").mkdir()
    (r / "build").mkdir()
    (r / "include" / "kernel" / "mm").mkdir(parents=True)
    (r / "include" / "kernel" / "mm" / "memmap_boot.h").write_text(HDR.format(phys=base))
    (r / "user/user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")
    (r / "build/kernel.map").write_text(
        f"{phys_start:016x} T __kernel_phys_start\n"
        f"{phys_end:016x} B __kernel_phys_end\n"
        f"{phys_start + 0xffffffff80000000:016x} T __kernel_start\n")
    return r


def test_placed_image_is_known_and_quiet():
    m = _mod()
    with tempfile.TemporaryDirectory() as d:
        h = m._bss_headroom_advisory(_root(d, 0x2000000, 0x26fe000))
        assert h and h.get("known") and not h.get("tight") and not h.get("collided"), h


def test_straddling_image_is_flagged():
    m = _mod()
    with tempfile.TemporaryDirectory() as d:
        h = m._bss_headroom_advisory(_root(d, 0x700000, 0xdfe000, base=0x700000))
        assert h and h.get("known") and h.get("collided"), h


def test_sensor_selftest_is_green():
    r = subprocess.run([sys.executable, str(HERE.parent / "bss-headroom.py"), "--selftest"],
                       capture_output=True, text=True, timeout=60)  # deadline: the selftest is pure
    assert r.returncode == 0, r.stdout + r.stderr


def test_missing_map_is_not_a_finding():
    m = _mod()
    with tempfile.TemporaryDirectory() as d:
        h = m._bss_headroom_advisory(pathlib.Path(d))
        assert h is None or (h.get("ok") and not h.get("known")), h


if __name__ == "__main__":
    test_placed_image_is_known_and_quiet()
    test_straddling_image_is_flagged()
    test_sensor_selftest_is_green()
    test_missing_map_is_not_a_finding()
    print("PASS: kernel image placement advisory")
