#!/usr/bin/env bash
# =============================================================================
# test-heap-boot-cap.sh -- Two-boot persisted nondefault heap_max_mib regression
#
# Patches heap_max_mib=<cap_mib> (default 32) + test=1 + test_suite=mm into the
# system disk's boot.conf, boots build/system-disk.img TWICE headless under
# QEMU (-smp 2), and verifies on BOTH boots:
#   - Early Phase 0 cap: 'Kernel heap: ... max <cap_mib> MiB'
#   - Writable IXFS mount (no read-only fallback)
#   - SUITE=mm completes with zero failures and zero panics
# Restores boot.conf and reaps QEMU cleanly on exit/signal.
#
# Usage: bash scripts/test-heap-boot-cap.sh [cap_mib]
# =============================================================================
set -euo pipefail

CAP_MIB="${1:-32}"
TIMEOUT="${TIMEOUT:-60}"
QEMU_BIN="${QEMU_BIN:-qemu-system-x86_64}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(dirname "$SCRIPT_DIR")"
DISK="$PROJECT/build/system-disk.img"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
OVMF_VARS_CP="$PROJECT/build/heap-boot-cap-ovmf-vars.fd"
QEMU_PID=""

cd "$PROJECT"

if [ ! -f "$OVMF_CODE" ] && [ -f /usr/share/OVMF/OVMF_CODE.fd ]; then
    OVMF_CODE=/usr/share/OVMF/OVMF_CODE.fd
    OVMF_VARS=/usr/share/OVMF/OVMF_VARS.fd
fi

if [ ! -s "$DISK" ]; then
    echo "test-heap-boot-cap: $DISK missing -- run scripts/build.sh first" >&2
    exit 1
fi

. "$SCRIPT_DIR/lib/boot-conf-lock.sh"
boot_conf_lock_hold "$PROJECT" 9 || exit 1

cleanup() {
    local ec=$?
    if [ -n "${QEMU_PID:-}" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    rm -f "$OVMF_VARS_CP"
    boot_conf_restore "$PROJECT" || { [ "$ec" -eq 0 ] && ec=1; }
    exit "$ec"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

ACCEL_ARGS="-accel tcg"
if [ -c /dev/kvm ] && [ -w /dev/kvm ] && [ -z "${FORCE_TCG:-}" ]; then
    ACCEL_ARGS="-accel kvm -cpu host"
fi

bash "$SCRIPT_DIR/patch-boot-conf.sh" heap_max_mib "$CAP_MIB" test 1 test_suite mm

for boot_n in 1 2; do
    LOG="$PROJECT/build/heap-boot-cap-${boot_n}.log"
    rm -f "$LOG"
    cp "$OVMF_VARS" "$OVMF_VARS_CP"
    echo "[HEAP-CAP] Boot ${boot_n}/2 with persisted heap_max_mib=${CAP_MIB}..."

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
        if [ -f "$LOG" ] && grep -q "TEST SUITE COMPLETE" "$LOG"; then
            break
        fi
        if ! kill -0 "$QEMU_PID" 2>/dev/null; then
            break
        fi
        sleep 1
        elapsed=$((elapsed + 1))
    done

    if kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    QEMU_PID=""

    if [ ! -f "$LOG" ] || ! grep -q "Kernel heap:.*max ${CAP_MIB} MiB" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: expected 'max ${CAP_MIB} MiB' in $LOG" >&2
        exit 1
    fi
    if ! grep -q "TEST SUITE COMPLETE" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: SUITE=mm did not complete within ${TIMEOUT}s ($LOG)" >&2
        exit 1
    fi
    if grep -qE "IXFS.*read-only|mount.*failed" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: IXFS did not mount writable ($LOG)" >&2
        exit 1
    fi
    if grep -qE "FAIL:|FAILED|BUGCHECK|STOP 0x" "$LOG"; then
        echo "[HEAP-CAP] FAIL boot ${boot_n}: test failure or panic in $LOG" >&2
        exit 1
    fi
    echo "[HEAP-CAP] Boot ${boot_n}/2 OK (max ${CAP_MIB} MiB persisted, writable IXFS, SUITE=mm passed)"
done

echo "PASS: persisted heap_max_mib=${CAP_MIB} verified across two boots"
