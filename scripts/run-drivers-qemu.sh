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
# ECHO_WAIT, LOG, QEMU_LOG, CONSOLE_OUT, EXTRA.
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
ECHO_WAIT="${ECHO_WAIT:-15}"
LOG="${LOG:-$REPO_ROOT/build/drivers-serial.log}"
QEMU_LOG="${QEMU_LOG:-${LOG}.qemu}"
CONSOLE_OUT="${CONSOLE_OUT:-$REPO_ROOT/build/virtio-console.out}"
EXTRA="${EXTRA:-}"

[ -f "$ISO" ] || { echo "error: drivers-test ISO not found: $ISO (build the 'drivers-image' target first)" >&2; exit 1; }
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
  echo "[run-drivers] using KVM acceleration"
else
  accel_args=(-accel tcg -cpu qemu64,+sse2)
  echo "[run-drivers] using TCG (software) emulation"
fi

mkdir -p "$(dirname "$LOG")" "$(dirname "$QEMU_LOG")" "$(dirname "$CONSOLE_OUT")"
: > "$LOG"
: > "$QEMU_LOG"
: > "$CONSOLE_OUT"

qpid=""
nvme_img=""
blk_img=""
tmp_blob=""
cleanup() {
  if [ -n "${qpid:-}" ]; then
    kill "$qpid" 2>/dev/null || true
    wait "$qpid" 2>/dev/null || true
    qpid=""
  fi
  if [ -n "${nvme_img:-}" ]; then rm -f "$nvme_img"; fi
  if [ -n "${blk_img:-}" ]; then rm -f "$blk_img"; fi
  if [ -n "${tmp_blob:-}" ]; then rm -f "$tmp_blob"; fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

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
  $EXTRA >"$QEMU_LOG" 2>&1 &
qpid=$!

# Return 0 (and print diagnostics) if QEMU exited or the guest panicked,
# 1 if it is still alive and healthy.
qemu_check() {
  if ! kill -0 "$qpid" 2>/dev/null; then
    local st=0
    wait "$qpid" 2>/dev/null || st=$?
    qpid=""
    echo "[run-drivers] FAIL: qemu exited early (status $st)" >&2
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
    echo "[run-drivers] FAIL: guest panic detected" >&2
    tail -60 "$LOG" >&2
    return 0
  fi
  return 1
}

# Patterns checked below. Wait until all of them are present (or deadline)
# instead of guessing with a fixed sleep. e1000e prints "[e1000e] registered"
# before its RX poll task is created, so the echo probe below also retries.
EXPECTED_MARKERS=(
  '\[NVMe\] controller ready'
  '\[NVMe\] nvme[0-9]+n[0-9]+ registered with CoreStorage'
  '\[VirtioBlk\] registered vblk0 with CoreStorage'
  '\[e1000e\] registered'
  '\[VirtioInput\] registered keyboard with CoreInput'
  '\[VirtioInput\] registered pointer with CoreInput'
  '\[VirtioRng\] up; read'
  '\[VirtioConsole\] up: cols='
  '\[HDAudio\] controller ready'
  '\[HDAudio\] registered with CoreAudio as'
  '\[CoreNetDebug\] enabled'
)

all_markers_present() {
  local pat
  for pat in "${EXPECTED_MARKERS[@]}"; do
    grep -aqE "$pat" "$LOG" 2>/dev/null || return 1
  done
  grep -aq "virtio-console up" "$CONSOLE_OUT" 2>/dev/null || return 1
  return 0
}

echo "[run-drivers] waiting up to ${BOOT_WAIT}s for service stack and driver markers..."
deadline=$((SECONDS + BOOT_WAIT))
ready=0
while [ "$SECONDS" -lt "$deadline" ]; do
  if qemu_check; then exit 1; fi
  if all_markers_present; then
    ready=1
    break
  fi
  sleep 0.25
done
if [ "$ready" -ne 1 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-drivers] warning: not all expected markers appeared within ${BOOT_WAIT}s; reporting individual results" >&2
fi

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

echo "[run-drivers] sending UDP echo (retrying up to ${ECHO_WAIT}s) via e1000 to 127.0.0.1:${HOST_PORT} -> guest 10.0.2.15:1337"
py_status=0
python3 - "$HOST_PORT" "$ECHO_WAIT" <<'PY' || py_status=$?
import socket, sys, time

port = int(sys.argv[1])
wait_s = float(sys.argv[2])
payload = b"cardinal-driver-e1000-echo"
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
if [ "$py_status" -ne 0 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-drivers] FAIL: UDP echo via e1000" >&2
  fail=1
else
  echo "[run-drivers] PASS: UDP echo via e1000"
fi

echo "[run-drivers] testing RDT upload via e1000 to 127.0.0.1:${UPLOAD_PORT}"
tmp_blob="$(mktemp)"
printf 'cardinal driver network selftest payload 0123456789abcdef\n' > "$tmp_blob"
upload_status=0
upload_out="$(python3 "$REPO_ROOT/scripts/cardinal-net.py" upload 127.0.0.1 --port "$UPLOAD_PORT" --name driver-net-selftest.txt --file "$tmp_blob" --timeout 2 --retries 4 2>&1)" || upload_status=$?
echo "$upload_out"
if [ "$upload_status" -ne 0 ]; then
  if qemu_check; then exit 1; fi
  echo "[run-drivers] FAIL: RDT upload via e1000" >&2
  fail=1
elif ! python3 - "$upload_out" "$LOG" "driver-net-selftest.txt" <<'PY'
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
  echo "[run-drivers] FAIL: guest did not confirm RDT upload digest" >&2
  fail=1
else
  echo "[run-drivers] PASS: RDT upload digest confirmed by guest (numeric match)"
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
