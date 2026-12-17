#!/usr/bin/env bash
# Build the dhara kernel module, boot it in QEMU with a busybox initramfs,
# load it, run the user-space functional + stress tests against /dev/dhara,
# unload it, and fail on any kernel warning in dmesg.
#
# Nothing is loaded into the host kernel. The guest kernel is a stock
# Ubuntu "generic" kernel whose image and headers are downloaded with
# apt-get download and unpacked into .qemu/ (no packages are installed).
#
# Requirements (Ubuntu/Debian): build-essential qemu-system-x86 busybox-static
# cpio, and apt sources that carry linux-image-unsigned-*-generic.
#
# Usage: scripts/qemu_test.sh            (KVM is used when /dev/kvm is usable)
#   KVER=6.8.0-90-generic scripts/qemu_test.sh   to pin a kernel version
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=${WORK:-$ROOT/.qemu}
mkdir -p "$WORK"
cd "$ROOT"

log() { printf '\n==> %s\n' "$*"; }

# ---------------------------------------------------------------- kernel
if [ -z "${KVER:-}" ]; then
	KVER=$(apt-cache depends linux-headers-generic 2>/dev/null |
		sed -n 's/.*Depends: linux-headers-\(.*-generic\)$/\1/p' | head -1)
fi
[ -n "$KVER" ] || { echo "could not determine a generic kernel version"; exit 1; }
KBASE=${KVER%-generic}
KROOT=$WORK/kroot-$KVER
VMLINUZ=$KROOT/boot/vmlinuz-$KVER
KDIR=$KROOT/usr/src/linux-headers-$KVER

if [ ! -f "$VMLINUZ" ] || [ ! -d "$KDIR" ]; then
	log "fetching kernel $KVER (image + headers, unpacked locally)"
	mkdir -p "$WORK/debs" "$KROOT"
	(cd "$WORK/debs" && apt-get download \
		"linux-image-unsigned-$KVER" \
		"linux-headers-$KVER" \
		"linux-headers-$KBASE")
	for deb in "$WORK"/debs/*"$KBASE"*.deb; do
		dpkg-deb -x "$deb" "$KROOT"
	done
	rm -rf "$WORK/debs"
fi
echo "guest kernel: $VMLINUZ"

# ---------------------------------------------------------------- build
log "building kernel module (-Werror)"
make -C kernel KDIR="$KDIR" clean >/dev/null
make -C kernel KDIR="$KDIR" 2>&1 | tee "$WORK/kbuild.log"
if grep -E ':[0-9]+:[0-9]+: (warning|error):' "$WORK/kbuild.log"; then
	echo "kernel build produced warnings"; exit 1
fi
modinfo kernel/dhara.ko | grep -E '^(vermagic|parm|description):'

log "building static user-space tools"
make tools STATIC=1

# ---------------------------------------------------------------- initramfs
log "building initramfs"
IRD=$WORK/initramfs
rm -rf "$IRD"
mkdir -p "$IRD"/{bin,sbin,dev,proc,sys,tmp,root}
BUSYBOX=$(command -v busybox)
file "$BUSYBOX" | grep -q 'statically linked' || { echo "need busybox-static"; exit 1; }
cp "$BUSYBOX" "$IRD/bin/busybox"
for app in sh mount cat ls grep echo insmod rmmod lsmod dmesg poweroff sleep test true false uname sync head; do
	ln -sf busybox "$IRD/bin/$app"
done
cp kernel/dhara.ko tools/dhara_ctl tools/dhara_stress "$IRD/root/"

cat > "$IRD/init" <<'INIT'
#!/bin/sh
export PATH=/bin:/sbin:/root
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
dmesg -n 1
cd /root
fail=0
step() { echo; echo "---- $*"; }

step "uname: $(uname -r)"

step "module parameter validation: capacity=0 must be rejected"
if insmod dhara.ko capacity=0 2>/dev/null; then echo "FAIL capacity=0 accepted"; fail=1; rmmod dhara; else echo "ok rejected"; fi

for cap in 64 16; do
	step "insmod dhara.ko capacity=$cap"
	insmod dhara.ko capacity=$cap || { echo "FAIL insmod"; fail=1; continue; }
	test -c /dev/dhara && echo "ok /dev/dhara is a char device" || { echo "FAIL no /dev/dhara"; fail=1; }
	echo "sysfs capacity=$(cat /sys/class/dhara/dhara/capacity) count=$(cat /sys/class/dhara/dhara/count)"
	[ "$(cat /sys/class/dhara/dhara/capacity)" = "$cap" ] || { echo "FAIL sysfs capacity"; fail=1; }

	step "dhara_ctl smoke test"
	dhara_ctl capacity
	dhara_ctl write 3 100
	dhara_ctl read 3 || fail=1
	dhara_ctl stats

	step "dhara_stress (capacity=$cap)"
	if [ $cap = 64 ]; then n=100000; else n=20000; fi
	dhara_stress -n $n || fail=1
	echo "sysfs after stress: written=$(cat /sys/class/dhara/dhara/packets_written) read=$(cat /sys/class/dhara/dhara/packets_read) hwm=$(cat /sys/class/dhara/dhara/high_watermark)"

	step "rmmod dhara"
	rmmod dhara || { echo "FAIL rmmod"; fail=1; }
	test -e /dev/dhara && { echo "FAIL /dev/dhara still present"; fail=1; } || echo "ok /dev/dhara removed"
done

step "dmesg (dhara lines)"
dmesg | grep -i dhara
step "dmesg check"
if dmesg | grep -E 'WARNING:|BUG:|Oops|Call Trace|general protection|INFO: task .* blocked|refcount_t|use-after-free'; then
	echo "FAIL kernel warnings found"; fail=1
else
	echo "QEMU_TEST_DMESG_CLEAN"
fi

[ $fail = 0 ] && echo "QEMU_TEST_RESULT=PASS" || echo "QEMU_TEST_RESULT=FAIL"
sync
poweroff -f
INIT
chmod +x "$IRD/init"
(cd "$IRD" && find . | cpio -o -H newc --quiet | gzip -1) > "$WORK/initramfs.cpio.gz"

# ---------------------------------------------------------------- boot
ACCEL=(-accel tcg)
if [ -w /dev/kvm ]; then ACCEL=(-enable-kvm -cpu host); fi
log "booting QEMU (${ACCEL[*]})"
set +e
timeout "${QEMU_TIMEOUT:-900}" qemu-system-x86_64 "${ACCEL[@]}" \
	-m 1024 -smp 4 -nographic -no-reboot \
	-kernel "$VMLINUZ" -initrd "$WORK/initramfs.cpio.gz" \
	-append "console=ttyS0 panic=-1 loglevel=4" \
	2>&1 | tee "$WORK/qemu.log"
set -e

grep -q 'QEMU_TEST_DMESG_CLEAN' "$WORK/qemu.log" || { echo "dmesg check did not pass"; exit 1; }
[ "$(grep -c 'DHARA STRESS PASSED' "$WORK/qemu.log")" = 2 ] || { echo "stress test did not pass twice"; exit 1; }
grep -q 'QEMU_TEST_RESULT=PASS' "$WORK/qemu.log" || { echo "QEMU test FAILED"; exit 1; }
log "QEMU test PASSED (log: $WORK/qemu.log)"
