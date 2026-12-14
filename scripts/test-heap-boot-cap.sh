#!/usr/bin/env bash
# =============================================================================
# test-heap-boot-cap.sh -- Two-boot persisted nondefault heap_max_mib regression
#
# Patches cmdline=heap_max_mib=<cap_mib> (default 32) + test=1 + test_suite=mm
# into the system disk's EFI boot.conf (matching bootx64.c's cmdline forwarding
# contract), verifies the patched boot.conf on disk, boots build/system-disk.img
# TWICE headless under QEMU (-smp 2), and requires positive evidence on BOTH boots:
#   - Early Phase 0 cap: 'Kernel heap: ... max <cap_mib> MiB'
#   - Positive IXFS mount (and no read-only fallback)
#   - Canonical test_runner summary: '=== N tests passed, 0 failed, ..., 0 leaked, 0 quota-leaked'
#   - Zero panics / BUGCHECK / STOP 0x
# Restores boot.conf and reaps QEMU cleanly on exit/signal.
#
# Usage: bash scripts/test-heap-boot-cap.sh [cap_mib]
# =============================================================================
set -euo pipefail

CAP_MIB="${1:-32}"
case "$CAP_MIB" in
    ''|*[!0-9]*) echo "test-heap-boot-cap: cap_mib must be an integer 1..256" >&2; exit 2 ;;
esac
if [ "$CAP_MIB" -lt 1 ] || [ "$CAP_MIB" -gt 256 ]; then
    echo "test-heap-boot-cap: cap_mib must be in 1..256 (got $CAP_MIB)" >&2
    exit 2
fi

TIMEOUT="${TIMEOUT:-60}"
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(dirname "$SCRIPT_DIR")"
DISK="$PROJECT/build/system-disk.img"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
OVMF_VARS_CP="$PROJECT/build/heap-boot-cap-ovmf-vars.fd"
QEMU_PID=""
SUMMARY_RE='=== [0-9]+ tests? passed, [0-9]+ (failed|FAILED)'
CLEAN_SUMMARY_RE='=== [1-9][0-9]* tests? passed, 0 failed, [0-9]+ skipped, [0-9]+ pending, 0 leaked, 0 quota-leaked'

cd "$PROJECT"

if [ ! -f "$OVMF_CODE" ] && [ -f /usr/share/OVMF/OVMF_CODE.fd ]; then
    OVMF_CODE=/usr/share/OVMF/OVMF_CODE.fd
    OVMF_VARS=/usr/share/OVMF/OVMF_VARS.fd
fi

if [ ! -s "$DISK" ]; then
    echo "test-heap-boot-cap: $DISK missing -- run scripts/build.sh first" >&2
    exit 1
fi

EFI_OFFSET="$(grep -E '^EFI_OFFSET=[0-9]+$' "$DISK.info" 2>/dev/null | cut -d= -f2 || true)"
if [ -z "$EFI_OFFSET" ]; then
    echo "test-heap-boot-cap: missing EFI_OFFSET in $DISK.info" >&2
    exit 1
fi

. "$SCRIPT_DIR/lib/boot-conf-lock.sh"
boot_conf_lock_hold "$PROJECT" 9 || exit 1

reap_qemu() {
    local grace=0
    if [ -n "${QEMU_PID:-}" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill -TERM "$QEMU_PID" 2>/dev/null || true
        while kill -0 "$QEMU_PID" 2>/dev/null && [ "$grace" -lt 20 ]; do
            sleep 0.1
            grace=$((grace + 1))
        done
        if kill -0 "$QEMU_PID" 2>/dev/null; then
            kill -KILL "$QEMU_PID" 2>/dev/null || true
        fi
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    QEMU_PID=""
}

cleanup() {
    local ec=$?
    reap_qemu
    rm -f "$OVMF_VARS_CP"
    boot_conf_restore "$PROJECT" || { [ "$ec" -eq 0 ] && ec=1; }
    exit "$ec"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

ACCEL_ARGS="-accel tcg -cpu Haswell"
if [ -c /dev/kvm ] && [ -w /dev/kvm ] && [ -z "${FORCE_TCG:-}" ]; then
    ACCEL_ARGS="-accel kvm -cpu host"
fi

# Patch heap_max_mib through cmdline= (bootx64.c forwards extension args via cmdline).
bash "$SCRIPT_DIR/patch-boot-conf.sh" cmdline "heap_max_mib=${CAP_MIB}" test 1 test_suite mm

# Verify the patched boot.conf on disk before launching QEMU.
if ! mtype -i "${DISK}@@${EFI_OFFSET}" ::/EFI/ImpossibleOS/boot.conf | grep -q "^cmdline=heap_max_mib=${CAP_MIB}$"; then
    echo "test-heap-boot-cap: patched boot.conf missing cmdline=heap_max_mib=${CAP_MIB}" >&2
    exit 1
fi

for boot_n in 1 2; do
    LOG="$PROJECT/build/heap-boot-cap-${boot_n}.log"
    rm -f "$LOG"
    cp "$OVMF_VARS" "$OVMF_VARS_CP"
    echo "[HEAP-CAP] Boot ${boot_n}/2 with persisted cmdline=heap_max_mib=${CAP_MIB}..."

    "$QEMU_BIN" \
        $ACCEL_ARGS \
        -smp 2 \
        -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
        -drive if=pflash,format=raw,file="$OVMF_VARS_CP" \
        -drive id=disk0,file="$DISK",format=raw,if=none \
        -device ich9-ahci,id=ahci0 \
        -device ide-hd,drive=disk0,bus=ahci0.0 \
        -m 512M \
        -serial file:"$LOG" \
        -display none \
        -device rtl8139,netdev=net0 \
        -netdev user,id=net0 \
        -device virtio-tablet-pci \
        -rtc base=localtime \
        -no-reboot &
    QEMU_PID=$!

    elapsed=0
    while [ "$elapsed" -lt "$TIMEOUT" ]; do
        if [ -f "$LOG" ] && grep -qE "$SUMMARY_RE" "$LOG"; then
            break
        fi
        if ! kill -0 "$QEMU_PID" 2>/dev/null; then
            break
        fi
        sleep 1
        elapsed=$((elapsed + 1))
    done

    reap_qemu

    if [ ! -f "$LOG" ] || ! grep -q "Kernel heap:.*max ${CAP_MIB} MiB" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: expected 'max ${CAP_MIB} MiB' in $LOG" >&2
        exit 1
    fi
    if ! grep -qiE "IXFS.*mount|mounted.*IXFS" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: missing positive IXFS mount log in $LOG" >&2
        exit 1
    fi
    if grep -qiE "IXFS.*read-only|IXFS.*mount.*failed" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: IXFS degraded to read-only or failed mount ($LOG)" >&2
        exit 1
    fi
    if ! grep -qE "TEST-SCOPE:.*suite=mm" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: missing canonical TEST-SCOPE suite=mm record in $LOG" >&2
        exit 1
    fi
    if ! grep -qE "$CLEAN_SUMMARY_RE" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: missing clean nonempty test_runner summary in $LOG" >&2
        exit 1
    fi
    for req_suite in \
        "Heap: oversized 256 KiB alloc & krealloc growth" \
        "Heap: max cap enforcement & HeapMaxMiB registry" \
        "Heap: concurrent growth race & PMM rollback" \
        "Heap: PMM run-refusal matrix & caller isolation" \
        "Heap: 2-CPU IPI concurrent kmalloc/kfree" \
        "Heap: krealloc shrink returns tail & capped reuse" \
        "Heap: two PASSIVE_LEVEL competing segment publishers race"; do
        if ! grep -qF "$req_suite" "$LOG"; then
            echo "[HEAP-CAP] FAIL boot ${boot_n}: mandatory suite missing from log: $req_suite" >&2
            exit 1
        fi
    done
    if grep -qE "SKIP:.*(tight-rounding|cap-race|simultaneous-grower|two-publisher|PMM run-refusal|shrink-and-reuse|no second online CPU|Treap best-fit)" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: mandatory heap checkpoint skipped ($LOG)" >&2
        exit 1
    fi
    if grep -qE "BUGCHECK|STOP 0x" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: kernel panic detected in $LOG" >&2
        exit 1
    fi
    echo "[HEAP-CAP] Boot ${boot_n}/2 OK (cmdline heap_max_mib=${CAP_MIB} persisted, IXFS mounted, SUITE=mm clean)"
done

echo "PASS: persisted cmdline heap_max_mib=${CAP_MIB} verified across two boots"
