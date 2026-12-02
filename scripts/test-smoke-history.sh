#!/usr/bin/env bash
# ============================================================================
# test-smoke-history.sh -- cascade-failure fixture for the boot-error
#                          history ring (consumer half).
#
# Intentional sequence:
#   1. 3x boot an image whose kernel.exe is deleted (each boot fatals at
#      load_kernel with BOOT_ERR_KERNEL_NOT_FOUND).
#   2. 1x boot an image whose kernel.exe is not an ELF (BOOT_ERR_ELF_CORRUPT).
#   3. 1x boot the clean image with alloc_fail_test=1 (BOOT_ERR_ALLOC_FAIL,
#      0x0008): no QEMU memory size exhausts the buffer tiers for a 32 MiB-
#      capped kernel, so a loader seam makes every tier find no free span and
#      the real load_kernel branch and fatal persistence run.
#   4. 1x boot the canonical clean image.
#   5. Assert the clean boot's serial log contains:
#        - "Recent boot history (N attempts):" with N >= 6
#        - 3 lines with src=bl-kernel  err=0x0003  (KERNEL_NOT_FOUND)
#        - 1 line with src=bl-kernel  err=0x0001  (ELF_CORRUPT)
#        - each fatal boot's own sequence rendered with its reason, 0x0008
#          for the allocation-exhaustion boot
#        - 1 line with src=ebs-enter, src=ebs-success or src=kernel-Phase3 (the clean boot)
#
# The OVMF_VARS pflash file is preserved across all 6 boots so the
# NVRAM ring + cookie accumulate correctly.  Each fatal boot increments
# the cookie by 1 (boot_fatal append) but does NOT add the EBS-success
# sentinel because it never reaches that path.  The final clean boot
# adds the EBS-success + kernel-Phase3 entries.
#
# Usage:  bash scripts/test-smoke-history.sh
#
# Exit codes:
#   0 = PASS (cascade visible in final boot serial)
#   1 = FAIL (build error, QEMU error, or expected log line missing)
#
# Requirements:
#   mtools (mcopy/mdel)  -- corrupts the kernel.exe on a copied disk
#   qemu-system-x86_64
#   OVMF firmware at /usr/share/OVMF/OVMF_{CODE,VARS}_4M.fd
# ============================================================================

set -euo pipefail

case "${1:-}" in
    -h|--help)
        cat <<'EOF'
test-smoke-history.sh -- cascade-failure boot-error history fixture

Usage:
  bash scripts/test-smoke-history.sh        Boot 3x corrupt + 1x clean, assert ring

Behavior:
  Builds the OS, makes a corrupt copy of system-disk.img, runs 3 QEMU
  boots with the corrupt image (each expected to fatal), then 1 boot
  with the canonical clean image, and asserts the cascade ring is
  visible in the final boot's klog block.

Environment:
  TIMEOUT_SEC    QEMU per-boot wait budget (default: 25; corrupt boots
                 typically fatal within ~3s, clean boot within ~3s).

Artifacts:
  build/smoke-history.{1,2,3}.log    raw serial captures of corrupt boots
  build/smoke-history.clean.log      serial capture of the final clean boot
  build/smoke-history.OVMF_VARS.fd   shared NVRAM pflash (accumulates across boots)
  build/smoke-history.corrupt.img    corrupt-kernel disk copy
  build/smoke-history.malformed.img  non-ELF-kernel disk copy
EOF
        exit 0
        ;;
esac

GREEN='\033[0;32m'
RED='\033[0;31m'
DIM='\033[0;90m'
CYAN='\033[0;36m'
NC='\033[0m'

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
# Hold .boot-conf.lock for the run: it boots build/system-disk.img itself, so
# no other run may patch, reset, rebuild or delete it meanwhile
# (scripts/lib/boot-conf-lock.sh).
. "$REPO_ROOT/scripts/lib/boot-conf-lock.sh"
boot_conf_lock_hold "$REPO_ROOT" 9 || exit 1
BUILD="$REPO_ROOT/build"

CLEAN_DISK="$BUILD/system-disk.img"
CORRUPT_DISK="$BUILD/smoke-history.corrupt.img"
MALFORMED_DISK="$BUILD/smoke-history.malformed.img"
OVMF_CODE="/usr/share/OVMF/OVMF_CODE_4M.fd"
OVMF_VARS_SRC="/usr/share/OVMF/OVMF_VARS_4M.fd"
OVMF_VARS_RUN="$BUILD/smoke-history.OVMF_VARS.fd"
TIMEOUT_SEC="${TIMEOUT_SEC:-25}"

echo -e "${CYAN}══════════════════════════════════════════════════${NC}"
echo -e "${CYAN}  Boot-Error History Cascade Smoke Fixture${NC}"
echo -e "${CYAN}══════════════════════════════════════════════════${NC}"

# ---- Preflight ----
if ! command -v mcopy >/dev/null || ! command -v mdel >/dev/null; then
    echo -e "${RED}FAIL: mtools not installed (need mcopy + mdel)${NC}"
    exit 1
fi
if ! command -v qemu-system-x86_64 >/dev/null; then
    echo -e "${RED}FAIL: qemu-system-x86_64 not on PATH${NC}"
    exit 1
fi
if [ ! -f "$OVMF_CODE" ] || [ ! -f "$OVMF_VARS_SRC" ]; then
    echo -e "${RED}FAIL: OVMF firmware missing at /usr/share/OVMF/${NC}"
    exit 1
fi

# Build if disk image is absent.  Don't auto-rebuild on every run --
# the producer-side build is the smoke test's job; this fixture is
# additive and assumes a fresh build/system-disk.img already exists.
if [ ! -f "$CLEAN_DISK" ]; then
    echo -e "${DIM}  build/system-disk.img not found; running build...${NC}"
    bash "$SCRIPT_DIR/build.sh"
fi

# ---- Corrupt-disk preparation ----
echo -e "${CYAN}[1/5]${NC} Preparing corrupt-kernel disk image..."
cp "$CLEAN_DISK" "$CORRUPT_DISK"
# Delete \boot\kernel.exe on the EFI partition (offset 1 MiB = LBA
# 0x800 * 512 B).  load_kernel falls through the 3-path search and
# fatals with BOOT_ERR_KERNEL_NOT_FOUND.
if ! mdel -i "$CORRUPT_DISK@@1M" ::/boot/kernel.exe 2>&1; then
    echo -e "${RED}  FAIL: mdel could not delete /boot/kernel.exe${NC}"
    exit 1
fi
echo -e "  ${DIM}deleted /boot/kernel.exe on $CORRUPT_DISK${NC}"
# A kernel.exe that is long enough for an ELF header but is not an ELF:
# load_kernel refuses it with BOOT_ERR_ELF_CORRUPT.
cp "$CORRUPT_DISK" "$MALFORMED_DISK"
NOT_ELF="$BUILD/smoke-history.not-elf.bin"
head -c 8192 /dev/zero | tr '\0' 'A' > "$NOT_ELF"
if ! mcopy -o -i "$MALFORMED_DISK@@1M" "$NOT_ELF" ::/boot/kernel.exe 2>&1; then
    echo -e "${RED}  FAIL: mcopy could not write the malformed /boot/kernel.exe${NC}"
    exit 1
fi
echo -e "  ${DIM}wrote a non-ELF /boot/kernel.exe on $MALFORMED_DISK${NC}"
# The clean kernel, with alloc_fail_test=1 in boot.conf: every kernel-buffer
# tier finds no free span, so load_kernel takes its real BOOT_ERR_ALLOC_FAIL
# (0x0008) branch and the fatal path persists that reason.
ALLOCFAIL_DISK="$BUILD/smoke-history.allocfail.img"
cp "$CLEAN_DISK" "$ALLOCFAIL_DISK"
ALLOC_CONF="$BUILD/smoke-history.allocfail.conf"
if ! mcopy -o -i "$ALLOCFAIL_DISK@@1M" ::EFI/ImpossibleOS/boot.conf "$ALLOC_CONF" 2>&1; then
    echo -e "${RED}  FAIL: mcopy could not read boot.conf from $ALLOCFAIL_DISK${NC}"
    exit 1
fi
sed -i -E '/^[[:space:]]*alloc_fail_test[[:space:]]*=/d' "$ALLOC_CONF"
printf 'alloc_fail_test=1\n' >> "$ALLOC_CONF"
if ! mcopy -o -i "$ALLOCFAIL_DISK@@1M" "$ALLOC_CONF" ::EFI/ImpossibleOS/boot.conf 2>&1; then
    echo -e "${RED}  FAIL: mcopy could not write the alloc_fail_test boot.conf${NC}"
    exit 1
fi
echo -e "  ${DIM}armed alloc_fail_test=1 on $ALLOCFAIL_DISK${NC}"

# ---- Shared NVRAM pflash for all 6 boots ----
cp "$OVMF_VARS_SRC" "$OVMF_VARS_RUN"
echo -e "  ${DIM}NVRAM pflash: $OVMF_VARS_RUN (shared across all 6 boots)${NC}"

# ---- Helper: run one boot, return immediately when serial shows
#               either fatal or success markers ----
# A fatal boot ($3 = fatal) is stopped only once the loader prints its
# history append line, which comes after both NVRAM writes (ring, then
# cookie): stopping QEMU on an earlier fatal marker could cut a correct
# guest off between the diagnostic and the write.
run_one_boot() {
    local disk="$1"
    local serial_log="$2"
    local mode="${3:-clean}"
    local done_re="Boot complete in\|BOOT FATAL\|Kernel ELF\|kernel.exe.*not found\|BOOT_ERR_"
    if [ "$mode" = fatal ]; then
        # The full record, through the four reason digits: the loader prints
        # it in several serial writes, so a bare prefix can match mid-line.
        done_re="\[BOOT\] history: append seq=[0-9][0-9]* src=0x[0-9A-F]\{4\} err=0x[0-9A-F]\{4\}"
    fi
    local kvm_flags=()
    if [ -c /dev/kvm ] && [ -w /dev/kvm ]; then
        kvm_flags=(-enable-kvm -cpu host)
    fi

    > "$serial_log"
    qemu-system-x86_64 \
        -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE" \
        -drive "if=pflash,format=raw,file=$OVMF_VARS_RUN" \
        -drive "id=disk0,file=$disk,format=raw,if=none" \
        -device "ich9-ahci,id=ahci0" \
        -device "ide-hd,drive=disk0,bus=ahci0.0" \
        -m 2G \
        -serial file:"$serial_log" \
        -no-reboot \
        -no-shutdown \
        -display none \
        "${kvm_flags[@]}" \
        &
    local qpid=$!

    local i
    for i in $(seq 1 "$TIMEOUT_SEC"); do
        sleep 1
        # Stop early on fatal-path or successful-boot markers.
        if grep -q "$done_re" "$serial_log" 2>/dev/null; then
            break
        fi
        if ! kill -0 "$qpid" 2>/dev/null; then
            break
        fi
    done
    if kill -0 "$qpid" 2>/dev/null; then
        kill "$qpid" 2>/dev/null || true
        wait "$qpid" 2>/dev/null || true
    fi
}

# Each fatal boot's own committed append line: "<seq> <err>" for the last
# "[BOOT] history: append seq=N src=0xS err=0xE" in its log. The final ring
# is then checked boot by boot, so two boots whose reasons were swapped
# cannot pass on totals.
append_of() {
    sed 's/\x1b\[[0-9;]*m//g' "$1" \
        | sed -nE 's/.*\[BOOT\] history: append seq=([0-9]+) src=0x[0-9A-F]{4} err=0x([0-9A-F]{4}).*/\1 \2/p' \
        | tail -1
}
FATAL_SEQS=""   # "seq:expected-err" per fatal boot, in boot order

# ---- 3 corrupt boots ----
for i in 1 2 3; do
    echo -e "${CYAN}[2/5]${NC} Corrupt boot $i/3..."
    run_one_boot "$CORRUPT_DISK" "$BUILD/smoke-history.$i.log" fatal
    if grep -q "BOOT FATAL\|Kernel ELF\|kernel.exe.*not found" "$BUILD/smoke-history.$i.log"; then
        echo -e "  ${GREEN}fatal-path observed (expected)${NC}"
    else
        echo -e "  ${RED}FAIL: corrupt boot $i did not fatal -- aborting${NC}"
        exit 1
    fi
    rec=$(append_of "$BUILD/smoke-history.$i.log")
    if [ -z "$rec" ]; then
        echo -e "  ${RED}FAIL: corrupt boot $i committed no history append -- aborting${NC}"
        exit 1
    fi
    FATAL_SEQS="$FATAL_SEQS ${rec% *}:0003"
done

# ---- 1 malformed-kernel boot ----
echo -e "${CYAN}[2/5]${NC} Malformed-kernel boot..."
run_one_boot "$MALFORMED_DISK" "$BUILD/smoke-history.malformed.log" fatal
if grep -q "BOOT FATAL\|Kernel ELF" "$BUILD/smoke-history.malformed.log"; then
    echo -e "  ${GREEN}fatal-path observed (expected)${NC}"
else
    echo -e "  ${RED}FAIL: malformed-kernel boot did not fatal -- aborting${NC}"
    exit 1
fi
rec=$(append_of "$BUILD/smoke-history.malformed.log")
if [ -z "$rec" ]; then
    echo -e "  ${RED}FAIL: malformed-kernel boot committed no history append -- aborting${NC}"
    exit 1
fi
FATAL_SEQS="$FATAL_SEQS ${rec% *}:0001"

# ---- 1 allocation-exhaustion boot ----
echo -e "${CYAN}[2/5]${NC} Allocation-exhaustion boot..."
run_one_boot "$ALLOCFAIL_DISK" "$BUILD/smoke-history.allocfail.log" fatal
if ! grep -q "alloc_fail_test -- the kernel buffer finds no free span" "$BUILD/smoke-history.allocfail.log" \
        || ! grep -q "BOOT FATAL" "$BUILD/smoke-history.allocfail.log"; then
    echo -e "  ${RED}FAIL: allocation-exhaustion boot did not take the seam and fatal -- aborting${NC}"
    exit 1
fi
echo -e "  ${GREEN}fatal-path observed (expected)${NC}"
rec=$(append_of "$BUILD/smoke-history.allocfail.log")
if [ -z "$rec" ]; then
    echo -e "  ${RED}FAIL: allocation-exhaustion boot committed no history append -- aborting${NC}"
    exit 1
fi
FATAL_SEQS="$FATAL_SEQS ${rec% *}:0008"

# ---- 1 clean boot ----
echo -e "${CYAN}[3/5]${NC} Clean boot (final)..."
run_one_boot "$CLEAN_DISK" "$BUILD/smoke-history.clean.log"
if ! grep -q "Boot complete in\|C:\\\\>" "$BUILD/smoke-history.clean.log"; then
    echo -e "  ${RED}FAIL: clean boot did not complete${NC}"
    echo -e "${DIM}  Serial log: $BUILD/smoke-history.clean.log${NC}"
    exit 1
fi
echo -e "  ${GREEN}clean boot completed${NC}"

# ---- Assertions on the final boot's serial log ----
echo -e "${CYAN}[4/5]${NC} Asserting cascade ring is visible..."
LOG="$BUILD/smoke-history.clean.log"
fail=0

if ! grep -q "Recent boot history" "$LOG"; then
    echo -e "  ${RED}MISSING: \"Recent boot history\" header${NC}"
    fail=1
fi

# Count entries in the ring block (lines after the header).
n_attempts=$(grep -E "Recent boot history \([0-9]+ attempts\)" "$LOG" | sed -E 's/.*\(([0-9]+) attempts\).*/\1/' | tail -1 || true)
if [ -z "$n_attempts" ] || [ "$n_attempts" -lt 6 ]; then
    echo -e "  ${RED}MISSING: at least 6 attempts in ring (got: ${n_attempts:-0})${NC}"
    fail=1
fi

# Three corrupt boots should each have a bl-kernel fatal entry; the
# clean boot should add ebs-enter (ebs-success on older loaders) or kernel-Phase3. The kernel file
# was deleted, so each entry must carry KERNEL_NOT_FOUND (0x0003): a loader
# that persisted another reason for a missing file would still count as
# src=bl-kernel, and a reason that is wrong for the cause is the bug this
# history exists to catch.
n_bl_kernel=$(grep -cE "src=bl-kernel err=0x0003" "$LOG" || true)
if [ "$n_bl_kernel" -lt 3 ]; then
    echo -e "  ${RED}MISSING: 3 src=bl-kernel err=0x0003 (KERNEL_NOT_FOUND) entries (got: $n_bl_kernel)${NC}"
    grep -E "src=bl-kernel" "$LOG" | sed 's/^/    /' || true
    fail=1
fi

n_bl_elf=$(grep -cE "src=bl-kernel err=0x0001" "$LOG" || true)
if [ "$n_bl_elf" -lt 1 ]; then
    echo -e "  ${RED}MISSING: 1 src=bl-kernel err=0x0001 (ELF_CORRUPT) entry (got: $n_bl_elf)${NC}"
    grep -E "src=bl-kernel" "$LOG" | sed 's/^/    /' || true
    fail=1
fi

# Boot by boot: the record each fatal boot committed is rendered with that
# boot's own reason (KERNEL_NOT_FOUND for a missing file, ELF_CORRUPT for
# the malformed one, ALLOC_FAIL for the exhausted buffer tiers).
for pair in $FATAL_SEQS; do
    seq=${pair%%:*}
    want=${pair##*:}
    got=$(sed 's/\x1b\[[0-9;]*m//g' "$LOG" | sed -nE "s/.* seq=${seq} .*src=bl-kernel err=0x([0-9A-F]{4}).*/\\1/p" | tail -1)
    if [ "$got" != "$want" ]; then
        echo -e "  ${RED}MISMATCH: boot seq=$seq rendered err=0x${got:-none}, expected src=bl-kernel err=0x$want${NC}"
        fail=1
    fi
done

n_clean_sentinel=$(grep -cE "src=ebs-enter|src=ebs-success|src=kernel-Phase3" "$LOG" || true)
if [ "$n_clean_sentinel" -lt 1 ]; then
    echo -e "  ${RED}MISSING: clean-boot sentinel entry${NC}"
    fail=1
fi

# ---- Verdict ----
echo -e "${CYAN}[5/5]${NC} Verdict..."
if [ "$fail" -ne 0 ]; then
    echo -e "${RED}══════════════════════════════════════════════════${NC}"
    echo -e "${RED}  CASCADE FIXTURE FAILED${NC}"
    echo -e "${RED}══════════════════════════════════════════════════${NC}"
    echo -e "${DIM}  Final clean-boot log: $LOG${NC}"
    echo -e "${DIM}  Corrupt-boot logs: $BUILD/smoke-history.{1,2,3,malformed}.log${NC}"
    exit 1
fi
echo -e "${GREEN}══════════════════════════════════════════════════${NC}"
echo -e "${GREEN}  CASCADE FIXTURE PASSED${NC}"
echo -e "${GREEN}══════════════════════════════════════════════════${NC}"
echo -e "  ${DIM}$n_attempts attempts in ring; $n_bl_kernel missing-kernel + $n_bl_elf malformed-kernel fatals + 1 allocation-exhaustion fatal + $n_clean_sentinel clean sentinel${NC}"
exit 0
