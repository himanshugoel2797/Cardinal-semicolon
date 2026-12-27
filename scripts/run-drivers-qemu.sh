#!/usr/bin/env bash
#
# Boot the driver-port test ISO in QEMU with all newly ported C drivers attached
# (NVMe, virtio-blk, e1000, virtio-input, virtio-rng, virtio-console, HDAudio),
# verify each driver's bring-up log, and exercise the e1000 network path with the
# CoreNetDebug UDP echo + RDT upload test.
#
#   cmake --build build --target drivers-image   # -> build/ISO/os-drivers.iso
#   ./scripts/run-drivers-qemu.sh
#
# Env overrides: ISO, MEM, MACHINE, ACCEL, SMP, HOST_PORT, UPLOAD_PORT, BOOT_WAIT,
# LOG, CONSOLE_OUT, EXTRA.
set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ISO="${ISO:-$REPO_ROOT/build/ISO/os-drivers.iso}"
MEM="${MEM:-1024}"
MACHINE="${MACHINE:-q35}"
ACCEL="${ACCEL:-auto}"
SMP="${SMP:-2}"
HOST_PORT="${HOST_PORT:-1337}"
UPLOAD_PORT="${UPLOAD_PORT:-1338}"
BOOT_WAIT="${BOOT_WAIT:-30}"
LOG="${LOG:-$REPO_ROOT/build/drivers-serial.log}"
CONSOLE_OUT="${CONSOLE_OUT:-$REPO_ROOT/build/virtio-console.out}"
EXTRA="${EXTRA:-}"

[ -f "$ISO" ] || { echo "error: drivers-test ISO not found: $ISO (build the 'drivers-image' target first)" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 1; }
command -v python3 >/dev/null || { echo "error: python3 needed for UDP echo check" >&2; exit 1; }

accel_args=()
if [ "$ACCEL" = kvm ] || { [ "$ACCEL" = auto ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; }; then
  accel_args=(-accel kvm -cpu host)
  echo "[run-drivers] using KVM acceleration"
else
  accel_args=(-accel tcg -cpu qemu64,+sse2)
  echo "[run-drivers] using TCG (software) emulation"
fi

mkdir -p "$(dirname "$LOG")" "$(dirname "$CONSOLE_OUT")"
: > "$LOG"
: > "$CONSOLE_OUT"

nvme_img="$(mktemp)"
blk_img="$(mktemp)"
truncate -s 16M "$nvme_img"
truncate -s 16M "$blk_img"

qemu-system-x86_64 \
  -machine "$MACHINE" \
  "${accel_args[@]}" \
  -m "$MEM" -smp "$SMP" \
  -cdrom "$ISO" -boot d \
  -vga std -display none \
  -no-reboot -no-shutdown \
  -serial file:"$LOG" \
  -drive "file=$nvme_img,if=none,id=nvme0,format=raw" \
  -device nvme,serial=deadbeef,drive=nvme0 \
  -drive "file=$blk_img,if=none,id=blk0,format=raw" \
  -device virtio-blk-pci,drive=blk0 \
  -netdev "user,id=n0,hostfwd=udp:127.0.0.1:${HOST_PORT}-10.0.2.15:1337,hostfwd=udp:127.0.0.1:${UPLOAD_PORT}-10.0.2.15:1338" \
  -device e1000,netdev=n0 \
  -device virtio-keyboard-pci \
  -device virtio-tablet-pci \
  -device virtio-rng-pci \
  -chardev "file,id=vc0,path=$CONSOLE_OUT" \
  -device virtio-serial-pci \
  -device virtconsole,chardev=vc0 \
  -audiodev none,id=snd0 \
  -device ich9-intel-hda \
  -device hda-duplex,audiodev=snd0 \
  $EXTRA >/dev/null 2>&1 &
qpid=$!
cleanup() { kill "$qpid" 2>/dev/null || true; wait "$qpid" 2>/dev/null || true; rm -f "$nvme_img" "$blk_img"; }
trap cleanup EXIT

echo "[run-drivers] waiting up to ${BOOT_WAIT}s for service stack..."
deadline=$((SECONDS + BOOT_WAIT))
while [ "$SECONDS" -lt "$deadline" ]; do
  if grep -q "\[CoreNetDebug\] enabled" "$LOG" 2>/dev/null && \
     grep -q "\[e1000e\] registered" "$LOG" 2>/dev/null && \
     grep -q "\[HDAudio\] registered with CoreAudio as" "$LOG" 2>/dev/null; then
    break
  fi
  sleep 0.25
done
sleep 1

fail=0
check_log() {
  local desc="$1" pat="$2"
  if grep -aqE "$pat" "$LOG"; then
    echo "[run-drivers] PASS: $desc"
  else
    echo "[run-drivers] FAIL: $desc (missing /$pat/)" >&2
    fail=1
  fi
}

check_log "NVMe controller ready" "\[NVMe\] controller ready"
check_log "NVMe namespace registered with CoreStorage" "\[NVMe\] nvme[0-9]+n[0-9]+ registered with CoreStorage"
check_log "virtio-blk registered with CoreStorage" "\[VirtioBlk\] registered vblk0 with CoreStorage"
check_log "e1000e registered with CoreNetwork" "\[e1000e\] registered"
check_log "virtio-input keyboard" "\[VirtioInput\] registered keyboard with CoreInput"
check_log "virtio-input pointer" "\[VirtioInput\] registered pointer with CoreInput"
check_log "virtio-rng entropy read" "\[VirtioRng\] up; read"
check_log "virtio-console up" "\[VirtioConsole\] up: cols="
check_log "HDAudio controller ready" "\[HDAudio\] controller ready"
check_log "HDAudio CoreAudio registration" "\[HDAudio\] registered with CoreAudio as"

if grep -aq "virtio-console up" "$CONSOLE_OUT"; then
  echo "[run-drivers] PASS: virtio-console banner reached chardev"
else
  echo "[run-drivers] FAIL: virtio-console banner not in $CONSOLE_OUT" >&2
  fail=1
fi

echo "[run-drivers] sending UDP echo via e1000 to 127.0.0.1:${HOST_PORT} -> guest 10.0.2.15:1337"
set +e
python3 - "$HOST_PORT" <<'PY'
import socket, sys
port = int(sys.argv[1])
payload = b"cardinal-driver-e1000-echo"
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(3.0)
s.sendto(payload, ("127.0.0.1", port))
try:
    data, addr = s.recvfrom(4096)
except Exception as e:
    print(f"ECHO_FAIL {e!r}")
    sys.exit(1)
if data != payload:
    print(f"ECHO_MISMATCH sent={payload!r} got={data!r}")
    sys.exit(1)
print(f"ECHO_OK {data!r} from {addr}")
PY
py_status=$?
set -e
if [ "$py_status" -ne 0 ]; then
  echo "[run-drivers] FAIL: UDP echo via e1000" >&2
  fail=1
else
  echo "[run-drivers] PASS: UDP echo via e1000"
fi

echo "[run-drivers] testing RDT upload via e1000 to 127.0.0.1:${UPLOAD_PORT}"
tmp_blob="$(mktemp)"
printf 'cardinal driver network selftest payload 0123456789abcdef\n' > "$tmp_blob"
set +e
upload_out="$(python3 "$REPO_ROOT/scripts/cardinal-net.py" upload 127.0.0.1 --port "$UPLOAD_PORT" --name driver-net-selftest.txt --file "$tmp_blob" --timeout 2 --retries 4 2>&1)"
upload_status=$?
set -e
rm -f "$tmp_blob"
echo "$upload_out"
if [ "$upload_status" -ne 0 ]; then
  echo "[run-drivers] FAIL: RDT upload via e1000" >&2
  fail=1
else
  digest="$(printf '%s\n' "$upload_out" | sed -n 's/.*digest=0x\([0-9a-f]*\).*/\1/p' | tail -1)"
  if [ -n "$digest" ] && grep -aq "upload complete: name='driver-net-selftest.txt'.*digest=0x${digest}" "$LOG"; then
    echo "[run-drivers] PASS: RDT upload digest confirmed by guest"
  else
    echo "[run-drivers] FAIL: guest did not confirm RDT upload digest" >&2
    fail=1
  fi
fi

echo "----- driver log excerpt -----"
grep -aE "\[NVMe\]|\[VirtioBlk\]|\[e1000e\]|\[VirtioInput\]|\[VirtioRng\]|\[VirtioConsole\]|\[HDAudio\]|CoreNetDebug|PANIC" "$LOG" | tail -80 || true
echo "------------------------------"

if [ "$fail" -ne 0 ]; then
  echo "[run-drivers] RESULT: FAIL" >&2
  exit 1
fi
echo "[run-drivers] RESULT: PASS"
exit 0
