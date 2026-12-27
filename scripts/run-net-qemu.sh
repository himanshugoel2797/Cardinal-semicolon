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
#   BOOT_WAIT=20    max seconds to wait for the service/NIC to come up
#   ECHO_WAIT=15    max seconds to keep retrying the UDP echo probe
#   WAIT_PATTERN=regex serial marker to wait for (default CoreNetDebug enabled)
#   DEVICE_WAIT_PATTERN=regex NIC registration marker (default CoreNetwork Registered Device)
#   CORE_NETDEBUG_PATTERN=regex CoreNetDebug ready marker (always required)
#   LOG=path        serial log file (default build/net-serial.log)
#   QEMU_LOG=path   QEMU stderr log (default $LOG.qemu)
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
ECHO_WAIT="${ECHO_WAIT:-15}"
WAIT_PATTERN="${WAIT_PATTERN:-\[CoreNetDebug\] enabled}"
DEVICE_WAIT_PATTERN="${DEVICE_WAIT_PATTERN:-\[CoreNetwork\] Registered Device}"
CORE_NETDEBUG_PATTERN="${CORE_NETDEBUG_PATTERN:-\[CoreNetDebug\] enabled}"
LOG="${LOG:-$REPO_ROOT/build/net-serial.log}"
QEMU_LOG="${QEMU_LOG:-${LOG}.qemu}"
EXTRA="${EXTRA:-}"

[ -f "$ISO" ] || { echo "error: net-test ISO not found: $ISO (build the 'net-image' target first)" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null || { echo "error: qemu-system-x86_64 not installed" >&2; exit 1; }
command -v python3 >/dev/null || { echo "error: python3 needed for UDP echo check" >&2; exit 1; }

if [ "$HOST_PORT" = "$UPLOAD_PORT" ]; then
  echo "error: HOST_PORT and UPLOAD_PORT must differ (both are $HOST_PORT)" >&2
  exit 1
fi

check_udp_port() {
  local port="$1" var="$2"
  if ! python3 - "$port" "$var" <<'PY'
import socket, sys
try:
    port = int(sys.argv[1])
    if not (0 < port < 65536):
        raise ValueError("out of range")
except ValueError as e:
    print(f"error: {sys.argv[2]} must be a UDP port in 1..65535 (got {sys.argv[1]!r}: {e})", file=sys.stderr)
    sys.exit(1)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    s.bind(("127.0.0.1", port))
except OSError as e:
    print(f"error: {sys.argv[2]} UDP port 127.0.0.1:{port} is unavailable ({e}); "
          f"set {sys.argv[2]} to a free port", file=sys.stderr)
    sys.exit(1)
finally:
    s.close()
PY
  then
    exit 1
  fi
}
check_udp_port "$HOST_PORT" HOST_PORT
check_udp_port "$UPLOAD_PORT" UPLOAD_PORT

accel_args=()
if [ "$ACCEL" = kvm ] || { [ "$ACCEL" = auto ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; }; then
  accel_args=(-accel kvm -cpu host)
  echo "[run-net] using KVM acceleration"
else
  accel_args=(-accel tcg -cpu qemu64,+sse2)
  echo "[run-net] using TCG (software) emulation"
fi

mkdir -p "$(dirname "$LOG")" "$(dirname "$QEMU_LOG")"
: > "$LOG"
: > "$QEMU_LOG"

qpid=""
tmp_blob=""
cleanup() {
  if [ -n "${qpid:-}" ]; then
    kill "$qpid" 2>/dev/null || true
    wait "$qpid" 2>/dev/null || true
    qpid=""
  fi
  if [ -n "${tmp_blob:-}" ]; then
    rm -f "$tmp_blob"
    tmp_blob=""
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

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
  $EXTRA >"$QEMU_LOG" 2>&1 &
qpid=$!

# Return 0 (and print diagnostics) if QEMU exited or the guest panicked,
# 1 if it is still alive and healthy.
qemu_check() {
  if ! kill -0 "$qpid" 2>/dev/null; then
    local st=0
    wait "$qpid" 2>/dev/null || st=$?
    qpid=""
    echo "[run-net] FAIL: qemu exited early (status $st)" >&2
    if [ -s "$QEMU_LOG" ]; then
      echo "----- qemu stderr -----" >&2
      tail -40 "$QEMU_LOG" >&2
    fi
    if [ -s "$LOG" ]; then
      echo "----- serial tail -----" >&2
      tail -60 "$LOG" >&2
    fi
    return 0
  fi
  if grep -aq "PANIC" "$LOG" 2>/dev/null; then
    echo "[run-net] FAIL: guest panic detected" >&2
    tail -60 "$LOG" >&2
    return 0
  fi
  return 1
}

echo "[run-net] waiting up to ${BOOT_WAIT}s for /${WAIT_PATTERN}/, /${DEVICE_WAIT_PATTERN}/, and /${CORE_NETDEBUG_PATTERN}/..."
deadline=$((SECONDS + BOOT_WAIT))
ready=0
while [ "$SECONDS" -lt "$deadline" ]; do
  if qemu_check; then exit 1; fi
  if grep -aqE "$WAIT_PATTERN" "$LOG" 2>/dev/null && \
     grep -aqE "$DEVICE_WAIT_PATTERN" "$LOG" 2>/dev/null && \
     grep -aqE "$CORE_NETDEBUG_PATTERN" "$LOG" 2>/dev/null; then
    ready=1
    break
  fi
  sleep 0.25
done

if [ "$ready" -ne 1 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-net] FAIL: service/NIC did not come up (boot hang/panic?)" >&2
  grep -aqE "$WAIT_PATTERN" "$LOG" 2>/dev/null || echo "[run-net] missing serial marker: /$WAIT_PATTERN/" >&2
  grep -aqE "$DEVICE_WAIT_PATTERN" "$LOG" 2>/dev/null || echo "[run-net] missing NIC marker: /$DEVICE_WAIT_PATTERN/" >&2
  grep -aqE "$CORE_NETDEBUG_PATTERN" "$LOG" 2>/dev/null || echo "[run-net] missing CoreNetDebug marker: /$CORE_NETDEBUG_PATTERN/" >&2
  tail -60 "$LOG" >&2
  exit 1
fi

echo "[run-net] sending UDP echo (retrying up to ${ECHO_WAIT}s) to 127.0.0.1:${HOST_PORT} -> guest 10.0.2.15:1337"
py_status=0
python3 - "$HOST_PORT" "$ECHO_WAIT" <<'PY' || py_status=$?
import socket, sys, time

port = int(sys.argv[1])
wait_s = float(sys.argv[2])
payload = b"cardinal-network-echo-selftest"
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(0.5)
deadline = time.monotonic() + wait_s
last_err = None
try:
    while time.monotonic() < deadline:
        s.sendto(payload, ("127.0.0.1", port))
        try:
            data, addr = s.recvfrom(4096)
        except socket.timeout as e:
            last_err = e
            continue
        except OSError as e:
            last_err = e
            time.sleep(0.1)
            continue
        if data == payload:
            print(f"ECHO_OK {data!r} from {addr}")
            sys.exit(0)
        last_err = f"unexpected payload {data!r}"
finally:
    s.close()
print(f"ECHO_FAIL {last_err!r}")
sys.exit(1)
PY
echo "----- network-relevant serial lines -----"
grep -aE "VirtioNet|CoreNetwork|CoreNetDebug|Registered Device|Package Received|PANIC" "$LOG" | tail -40 || true
echo "-----------------------------------------"
if [ "$py_status" -ne 0 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-net] RESULT: FAIL" >&2
  exit 1
fi

echo "[run-net] testing reliable blob upload (RDT) to 127.0.0.1:${UPLOAD_PORT} -> guest 10.0.2.15:1338"
tmp_blob="$(mktemp)"
printf 'cardinal rdt network selftest payload 0123456789abcdef\n' > "$tmp_blob"
upload_status=0
upload_out="$(python3 "$REPO_ROOT/scripts/cardinal-net.py" upload 127.0.0.1 --port "$UPLOAD_PORT" --name net-selftest.txt --file "$tmp_blob" --timeout 2 --retries 4 2>&1)" || upload_status=$?
echo "$upload_out"
if [ "$upload_status" -ne 0 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-net] RESULT: FAIL (RDT upload failed)" >&2
  exit 1
fi
if ! python3 - "$upload_out" "$LOG" "net-selftest.txt" <<'PY'
import re, sys
out, log_path, name = sys.argv[1], sys.argv[2], sys.argv[3]
m = re.search(r"digest=0x([0-9a-fA-F]+)", out)
if not m:
    sys.exit(1)
host_digest = int(m.group(1), 16)
with open(log_path, "rb") as f:
    data = f.read().decode("latin-1")
pat = re.compile(r"upload complete: name='" + re.escape(name) +
                 r"'[^\r\n]*digest=0x([0-9a-fA-F]+)")
if not any(int(g, 16) == host_digest for g in pat.findall(data)):
    sys.exit(1)
PY
then
  if qemu_check; then exit 1; fi
  echo "[run-net] RESULT: FAIL (guest did not report matching upload digest)" >&2
  grep -a "CoreNetDebug" "$LOG" | tail -20 >&2 || true
  exit 1
fi
digest="$(printf '%s\n' "$upload_out" | sed -n 's/.*digest=0x\([0-9a-fA-F]*\).*/\1/p' | tail -1)"
echo "[run-net] guest confirmed upload digest=0x${digest} (numeric match)"
echo "[run-net] RESULT: PASS"
exit 0
