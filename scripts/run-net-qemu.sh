#!/usr/bin/env bash
#
# Boot the network-test ISO in QEMU with a virtio-net NIC on QEMU user-mode
# networking, then send a UDP datagram to CoreNetDebug's echo port (1337) and
# verify the guest's CoreNetwork stack echoes it back.
#
#   cmake --build build --target net-image     # -> build/ISO/os-net.iso
#   ./scripts/run-net-qemu.sh
#
# Env overrides:
#   ISO=path        net-test ISO   (default build/ISO/os-net.iso)
#   MEM=512         guest RAM (MiB)
#   MACHINE=q35     qemu machine
#   ACCEL=auto|kvm|tcg
#   SMP=2           guest CPU count
#   HOST_PORT=1337  host UDP port forwarded to guest 10.0.2.15:1337
#   UPLOAD_PORT=1338 host UDP port forwarded to guest 10.0.2.15:1338
#   BOOT_WAIT=20    max seconds to wait for the service to come up
#   WAIT_PATTERN=regex serial marker to wait for (default CoreNetDebug enabled)
#   LOG=path        serial log file (default build/net-serial.log)
#   EXTRA="..."     extra qemu args
set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ISO="${ISO:-$REPO_ROOT/build/ISO/os-net.iso}"
MEM="${MEM:-512}"
MACHINE="${MACHINE:-q35}"
ACCEL="${ACCEL:-auto}"
SMP="${SMP:-2}"
HOST_PORT="${HOST_PORT:-1337}"
UPLOAD_PORT="${UPLOAD_PORT:-1338}"
BOOT_WAIT="${BOOT_WAIT:-20}"
WAIT_PATTERN="${WAIT_PATTERN:-\[CoreNetDebug\] enabled}"
LOG="${LOG:-$REPO_ROOT/build/net-serial.log}"
EXTRA="${EXTRA:-}"

[ -f "$ISO" ] || { echo "error: net-test ISO not found: $ISO (build the 'net-image' target first)" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 1; }
command -v python3 >/dev/null || { echo "error: python3 needed for UDP echo check" >&2; exit 1; }

accel_args=()
if [ "$ACCEL" = kvm ] || { [ "$ACCEL" = auto ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; }; then
  accel_args=(-accel kvm -cpu host)
  echo "[run-net] using KVM acceleration"
else
  accel_args=(-accel tcg -cpu qemu64,+sse2)
  echo "[run-net] using TCG (software) emulation"
fi

mkdir -p "$(dirname "$LOG")"
: > "$LOG"

qemu-system-x86_64 \
  -machine "$MACHINE" \
  "${accel_args[@]}" \
  -m "$MEM" -smp "$SMP" \
  -cdrom "$ISO" -boot d \
  -vga std -display none \
  -no-reboot -no-shutdown \
  -serial file:"$LOG" \
  -netdev "user,id=n0,hostfwd=udp:127.0.0.1:${HOST_PORT}-10.0.2.15:1337,hostfwd=udp:127.0.0.1:${UPLOAD_PORT}-10.0.2.15:1338" \
  -device virtio-net-pci,netdev=n0 \
  $EXTRA >/dev/null 2>&1 &
qpid=$!
cleanup() { kill "$qpid" 2>/dev/null || true; wait "$qpid" 2>/dev/null || true; }
trap cleanup EXIT

echo "[run-net] waiting up to ${BOOT_WAIT}s for /${WAIT_PATTERN}/..."
deadline=$((SECONDS + BOOT_WAIT))
while [ "$SECONDS" -lt "$deadline" ]; do
  if grep -aqE "$WAIT_PATTERN" "$LOG" 2>/dev/null; then
    break
  fi
  sleep 0.25
done

if ! grep -aqE "$WAIT_PATTERN" "$LOG" 2>/dev/null; then
  echo "[run-net] FAIL: service did not come up (boot hang/panic?)" >&2
  tail -60 "$LOG" >&2
  exit 1
fi

echo "[run-net] sending UDP echo to 127.0.0.1:${HOST_PORT} -> guest 10.0.2.15:1337"
set +e
python3 - "$HOST_PORT" <<'PY'
import socket, sys
port = int(sys.argv[1])
payload = b"cardinal-network-echo-selftest"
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
PY_STATUS=$?
set -e
echo "----- network-relevant serial lines -----"
grep -aE "VirtioNet|CoreNetwork|CoreNetDebug|Registered Device|Package Received|PANIC" "$LOG" | tail -40 || true
echo "-----------------------------------------"
if [ "$PY_STATUS" -ne 0 ]; then
  echo "[run-net] RESULT: FAIL" >&2
  exit 1
fi

echo "[run-net] testing reliable blob upload (RDT) to 127.0.0.1:${UPLOAD_PORT} -> guest 10.0.2.15:1338"
tmp_blob="$(mktemp)"
trap 'rm -f "$tmp_blob"; cleanup' EXIT
printf 'cardinal rdt network selftest payload 0123456789abcdef\n' > "$tmp_blob"
set +e
upload_out="$(python3 "$REPO_ROOT/scripts/cardinal-net.py" upload 127.0.0.1 --port "$UPLOAD_PORT" --name net-selftest.txt --file "$tmp_blob" --timeout 2 --retries 4 2>&1)"
upload_status=$?
set -e
echo "$upload_out"
if [ "$upload_status" -ne 0 ]; then
  echo "[run-net] RESULT: FAIL (RDT upload failed)" >&2
  exit 1
fi
digest="$(printf '%s\n' "$upload_out" | sed -n 's/.*digest=0x\([0-9a-f]*\).*/\1/p' | tail -1)"
if [ -z "$digest" ] || ! grep -aq "upload complete: name='net-selftest.txt'.*digest=0x${digest}" "$LOG"; then
  echo "[run-net] RESULT: FAIL (guest did not report matching upload digest)" >&2
  grep -a "CoreNetDebug" "$LOG" | tail -20 >&2 || true
  exit 1
fi
echo "[run-net] guest confirmed upload digest=0x${digest}"
echo "[run-net] RESULT: PASS"
exit 0
