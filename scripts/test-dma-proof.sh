#!/usr/bin/env bash
# test-dma-proof.sh -- device DMA after the higher-half jump (the higher-half relocation).
#
# The kernel runs linked high, so an image buffer or a stack buffer is no
# longer its own bus address; every descriptor goes through mm_virt_to_dma().
# The ordinary suite attaches only AHCI and a tablet nobody touches, so this
# boots the MM suite with the devices that prove the rest:
#   - virtio-blk (serial IPOS-DMA-PROOF, discard on), once with indirect
#     descriptors and once without: GET_ID, reads into image and direct-map
#     stack buffers, a flush from the stack, a discard on this disk only;
#   - a USB mass-storage disk on xHCI: the same three reads;
#   - the virtio tablet, fed absolute events over QMP: an event arrives in its
#     image buffer, every buffer is handed back, and more events arrive than
#     there are buffers, so a recycled descriptor is proved to work too (the
#     tablet starts after the suite, so this is read from the boot log).
# Each proof test SKIPs without its device; here a SKIP is a failure.
#
# Usage: bash scripts/test-dma-proof.sh     (exit 0 = every leg proved)
set -u
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$REPO_ROOT/build/dma-proof"
mkdir -p "$OUT"
# One proof at a time: the disks, sockets and logs below are shared, so a
# second proof refuses before it touches any of them.
exec 9> "$OUT/.lock"
if ! flock -n 9; then
    echo "DMA proof: another proof is running (build/dma-proof/.lock)"
    exit 1
fi
SERIAL_ID="IPOS-DMA-PROOF"   # HH_PROOF_SERIAL in test_highhalf.c: only this disk is discarded

# Two 16 MiB scratch disks whose block 0 carries a recognisable pattern.
python3 - "$OUT" <<'PY'
import os, sys
out = sys.argv[1]
for name, seed in (("vblk.img", 0x5A), ("usb.img", 0xC3)):
    block0 = bytes((seed + i * 7) & 0xFF for i in range(512))
    with open(os.path.join(out, name), "wb") as f:
        f.write(block0)
        f.truncate(16 * 1024 * 1024)
PY

# Feeds absolute tablet events over QMP until QEMU closes the socket or the
# backstop passes. It execs, so the caller's $! is the injector itself, which
# the caller ends as soon as the suite returns (a suite refused before QEMU
# started never opens the socket, so only the wrapper can end that wait).
# pdeathsig.py ties it to this wrapper even when the wrapper is SIGKILLed (no
# trap runs then), and 9>&- keeps the proof lock from outliving the wrapper in
# the injector.
inject() {
    exec python3 "$REPO_ROOT/scripts/pdeathsig.py" --parent "$$" -- python3 - "$1" 9>&- <<'PY'
import json, socket, sys, time
# The suite's build and its whole run (TIMEOUT may exceed any fixed window)
# come before the tablet starts, so the injector keeps going until QEMU
# closes the socket or the wrapper ends it when the suite returns; the hour
# is only a backstop.
path, backstop = sys.argv[1], time.monotonic() + 3600
sock = None
while time.monotonic() < backstop:
    try:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(2)
        sock.connect(path)
        break
    except OSError:
        sock = None
        time.sleep(0.2)
if sock is None:
    sys.exit(0)

def handshake_recv():
    # QEMU may be slow to greet or to acknowledge; a 2 s read timeout here
    # is a wait, not the end, until the backstop.
    while time.monotonic() < backstop:
        try:
            return sock.recv(4096)
        except socket.timeout:
            continue
    raise OSError("QMP never answered")

try:
    handshake_recv()
    sock.sendall(b'{"execute":"qmp_capabilities"}\n')
    handshake_recv()
    x = 0
    while time.monotonic() < backstop:
        x = (x + 997) % 32767
        ev = {"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x}},
            {"type": "abs", "data": {"axis": "y", "value": 32767 - x}}]}}
        sock.sendall((json.dumps(ev) + "\n").encode())
        try:
            if not sock.recv(4096):
                break
        except socket.timeout:
            pass  # QEMU answers each command; a slow reply only delays the next event
        time.sleep(0.2)
except OSError:
    pass  # the socket closes when the boot ends: that is this feeder's normal exit
PY
}

fail=0
for indirect in on off; do
    qmp="$OUT/qmp-$indirect.sock"
    rm -f "$qmp"
    extra="-drive id=vb,file=$OUT/vblk.img,format=raw,if=none,discard=unmap"
    extra="$extra -device virtio-blk-pci,drive=vb,serial=$SERIAL_ID,discard=on,indirect_desc=$indirect"
    extra="$extra -device qemu-xhci,id=pxhci -drive id=us,file=$OUT/usb.img,format=raw,if=none"
    extra="$extra -device usb-storage,bus=pxhci.0,drive=us"
    extra="$extra -qmp unix:$qmp,server=on,wait=off"
    # test.sh copies its own serial log here while it still holds the image,
    # so another run's log (build/test.log is shared) can never be read.
    raw="$OUT/raw-$indirect.log"
    rm -f "$raw"
    inject "$qmp" &
    injector=$!
    trap 'kill "$injector" 2>/dev/null; wait "$injector" 2>/dev/null; exit 130' INT TERM
    TEST_QEMU_EXTRA="$extra" TEST_LOG_COPY="$raw" TEST_LINGER_SECS=40 \
        TEST_LINGER_FOR="virtio-input: a handed-back event buffer completed again" \
        bash "$REPO_ROOT/scripts/test.sh" SUITE=mm QUIET=0 > "$OUT/run-$indirect.txt" 2>&1
    rc=$?
    # The boot it served is over: end the injector now and reap it.
    kill "$injector" 2>/dev/null
    wait "$injector" 2>/dev/null
    trap - INT TERM
    log="$OUT/serial-$indirect.log"
    if [ ! -f "$raw" ]; then
        echo "indirect_desc=$indirect: FAIL, the suite left no log (rc=$rc, see $OUT/run-$indirect.txt)"
        fail=1
        continue
    fi
    sed 's/\x1b\[[0-9;]*m//g' "$raw" > "$log"
    check() {   # check <description> <extended regex>
        if grep -qE "$2" "$log"; then
            echo "  ok   [$indirect] $1"
        else
            echo "  FAIL [$indirect] $1"
            fail=1
        fi
    }
    echo "indirect_desc=$indirect (suite rc=$rc, log $log)"
    if [ "$rc" -ne 0 ]; then
        echo "  FAIL [$indirect] the suite exited $rc"
        fail=1
    fi
    # The descriptor mode under test is the one the disk negotiated.
    if [ "$indirect" = on ]; then
        check "virtio-blk negotiated indirect descriptors" "virtio: Negotiated F_RING_INDIRECT_DESC"
    elif grep -q "virtio: Negotiated F_RING_INDIRECT_DESC" "$log"; then
        echo "  FAIL [$indirect] virtio-blk negotiated indirect descriptors with indirect_desc=off"
        fail=1
    else
        echo "  ok   [$indirect] virtio-blk runs without indirect descriptors"
    fi
    check "suite passed with no failures" "tests passed, 0 failed"
    for t in "proof virtio-blk :: GET_ID completes" \
             "proof virtio-blk :: the image buffer holds the block" \
             "proof virtio-blk :: the stack buffer holds the block" \
             "proof virtio-blk :: a flush whose request lives on the direct-map stack completes" \
             "proof virtio-blk :: a discard on the proof disk completes" \
             "proof USB mass storage :: the image buffer holds the sector" \
             "proof USB mass storage :: the stack buffer holds the sector"; do
        check "$t" "\\[ OK \\] TEST: HigherHalf: $t"
    done
    check "a tablet event arrived in its image buffer and the buffer was handed back" \
        "virtio-input: first event received .*, buffer handed back"
    check "a handed-back tablet buffer completed again (a recycled descriptor)" \
        "virtio-input: a handed-back event buffer completed again"
    if grep -q "virtio-input: .* event buffers could not be requeued" "$log"; then
        echo "  FAIL [$indirect] a tablet event buffer was not handed back"
        fail=1
    fi
    if grep -qE "HigherHalf: proof [^:]* :: SKIP" "$log"; then
        echo "  FAIL [$indirect] a proof test skipped:"
        grep -E "HigherHalf: proof [^:]* :: SKIP" "$log" | sed 's/^/         /'
        fail=1
    fi
done
[ "$fail" -eq 0 ] && echo "DMA proof: PASS" || echo "DMA proof: FAIL"
exit "$fail"
