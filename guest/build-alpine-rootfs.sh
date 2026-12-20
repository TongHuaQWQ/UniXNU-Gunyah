#!/bin/sh
# Reproducible 256 MiB persistent Alpine Linux (aarch64) ext4 rootfs builder
# for UniXNU-Gunyah (virtio-blk + virtio-net + headless dropbear SSH).
#
# Usage:
#   ./guest/build-alpine-rootfs.sh <path/to/vm_id_ed25519.pub> [output.ext4]
set -eu

PUBKEY_FILE="${1:-}"
OUT_IMG="${2:-alpine-rootfs.ext4}"
ALPINE_VER="3.21.3"
SCHEME="https"
MIRROR_HOST="${ALPINE_MIRROR_HOST:-dl-cdn.alpinelinux.org}"
ROOTFS_URL="${SCHEME}://${MIRROR_HOST}/alpine/v3.21/releases/aarch64/alpine-minirootfs-${ALPINE_VER}-aarch64.tar.gz"
MAIN_MIRROR="${SCHEME}://${MIRROR_HOST}/alpine/v3.21/main/aarch64"

if [ -z "$PUBKEY_FILE" ] || [ ! -f "$PUBKEY_FILE" ]; then
    echo "Usage: $0 <path/to/vm_id_ed25519.pub> [output.ext4]" >&2
    exit 1
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/rootfs"
curl -fsSL "$ROOTFS_URL" -o "$WORK/minirootfs.tar.gz"
tar -xzf "$WORK/minirootfs.tar.gz" -C "$WORK/rootfs"

python3 - "$WORK/rootfs" "$MAIN_MIRROR" <<'PY'
import io, sys, tarfile, urllib.request, zlib
from pathlib import Path

root, mirror = Path(sys.argv[1]), sys.argv[2]

def fetch_streams(url):
    data = urllib.request.urlopen(url, timeout=20).read()
    streams, pos = [], 0
    while pos < len(data):
        d = zlib.decompressobj(16 + zlib.MAX_WBITS)
        streams.append(d.decompress(data[pos:]))
        pos += len(data[pos:]) - len(d.unused_data)
    return streams

idx = ""
for s in fetch_streams(f"{mirror}/APKINDEX.tar.gz"):
    with tarfile.open(fileobj=io.BytesIO(s)) as tf:
        if "APKINDEX" in tf.getnames():
            idx = tf.extractfile("APKINDEX").read().decode("utf-8", "replace")
            break

pkgs, cur = {}, {}
for line in idx.splitlines():
    if not line:
        if "P" in cur: pkgs[cur["P"]] = cur
        cur = {}
    elif ":" in line:
        k, v = line.split(":", 1)
        cur[k] = v

for name in ("dropbear", "dropbear-scp", "utmps-libs", "skalibs-libs"):
    if name not in pkgs: continue
    ver = pkgs[name]["V"]
    streams = fetch_streams(f"{mirror}/{name}-{ver}.apk")
    with tarfile.open(fileobj=io.BytesIO(streams[-1])) as tf:
        for m in tf.getmembers():
            if not m.name.startswith("."):
                tf.extract(m, root, filter="tar")
PY

mkdir -p "$WORK/rootfs/root/.ssh" "$WORK/rootfs/etc/dropbear"
cp "$PUBKEY_FILE" "$WORK/rootfs/root/.ssh/authorized_keys"
chmod 700 "$WORK/rootfs/root/.ssh"
chmod 600 "$WORK/rootfs/root/.ssh/authorized_keys"

echo "uke-alpine" > "$WORK/rootfs/etc/hostname"
printf "nameserver 223.5.5.5\nnameserver 8.8.8.8\n" > "$WORK/rootfs/etc/resolv.conf"
printf "http://%s/alpine/v3.21/main\nhttp://%s/alpine/v3.21/community\n" "$MIRROR_HOST" "$MIRROR_HOST" \
    > "$WORK/rootfs/etc/apk/repositories"

cat > "$WORK/rootfs/sbin/uke-init" <<'EOF'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TERM=xterm-256color

mount -t proc proc /proc 2>/dev/null || true
mount -t sysfs sysfs /sys 2>/dev/null || true
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/shm /run /tmp /mnt /mnt/mac /etc/dropbear
mount -t devpts devpts /dev/pts 2>/dev/null || true
mount -t tmpfs tmpfs /run 2>/dev/null || true
mount -t tmpfs tmpfs /tmp 2>/dev/null || true
mount -t cgroup2 none /sys/fs/cgroup 2>/dev/null || true
mount -t 9p -o trans=virtio,version=9p2000.L,msize=65536 hostshare /mnt/mac 2>/dev/null || true
mount -o remount,rw / 2>/dev/null || true
hostname -F /etc/hostname 2>/dev/null || hostname uke-alpine

for tok in $(cat /proc/cmdline 2>/dev/null); do
  case "$tok" in
    uke_epoch=*) date -s "@${tok#uke_epoch=}" >/dev/null 2>&1 || true ;;
  esac
done

ip link set lo up 2>/dev/null || true
if [ -d /sys/class/net/eth0 ]; then
  ip link set eth0 up 2>/dev/null || true
  ip addr add 10.0.2.15/24 dev eth0 2>/dev/null || true
  ip route add default via 10.0.2.2 dev eth0 2>/dev/null || true
fi

if [ -x /usr/sbin/dropbear ]; then
  [ -f /etc/dropbear/dropbear_ed25519_host_key ] || /usr/bin/dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key >/dev/null 2>&1 || true
  /usr/sbin/dropbear -R -B -p 22 >/dev/null 2>&1 || true
fi

if grep -q 'uke.daemon=1' /proc/cmdline 2>/dev/null; then
  echo "UKE_DAEMON_READY ssh=root@10.0.2.15" > /dev/kmsg 2>/dev/null || true
  trap 'sync; mount -o remount,ro / 2>/dev/null || true; poweroff -f' TERM INT
  while true; do sleep 60; done
fi

[ -c /dev/ttyS0 ] && exec </dev/ttyS0 >/dev/ttyS0 2>&1
/bin/sh
sync; mount -o remount,ro / 2>/dev/null || true; poweroff -f
EOF
chmod 0755 "$WORK/rootfs/sbin/uke-init"

rm -f "$OUT_IMG"
truncate -s 256M "$OUT_IMG"
fakeroot /sbin/mkfs.ext4 -q -F -L alpine-root -d "$WORK/rootfs" "$OUT_IMG"
echo "Built persistent rootfs: $OUT_IMG (256 MiB)"
