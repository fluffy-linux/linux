#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# root-device-paths: with no initramfs, the kernel mounts a root that is
# a btrfs file system on two devices, the other device named by its path
# in the root's mount options (rootflags=device=/dev/vdb).
#
# btrfs mounts a file system on several devices only once it has scanned
# them all.  With an initramfs, udev or "btrfs device scan" does that
# before the root is mounted; without one, only the mount itself can,
# through its device= option, which opens the device by its path.  So the
# path has to exist where prepare_namespace() (init/do_mounts.c) mounts
# the root from: the initial root's /dev, which devtmpfs must be mounted
# on by then.
#
# run.sh builds an x86_64 kernel from this tree in OUT (allnoconfig with
# the options in config, beside this script), makes the file system on
# two disk images (mkfs.btrfs, metadata and data mirrored on both, so
# neither mounts without the other), and boots the kernel on them under
# QEMU (with KVM when /dev/kvm can be opened).  It passes when the kernel
# says it mounted its root.  The file system is empty, so the boot then
# ends in "No working init found", which is not part of the test.
#
# Usage: tools/testing/root-device-paths/run.sh [OUT]
#        (from the top of the tree; OUT: ./root-device-paths.out)
# Needs: an x86_64 compiler for the kernel, mkfs.btrfs, qemu-system-x86_64.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
src="$(cd "$here/../../.." && pwd)"
out="$(realpath -m "${1:-root-device-paths.out}")"
mkdir -p "$out"

# The kernel.  Kconfig leaves out an option whose dependencies are not
# met without a word, so each of config's must be in .config as written.
make -C "$src" O="$out" ARCH=x86_64 KCONFIG_ALLCONFIG="$here/config" allnoconfig > "$out/build.log"
grep '^CONFIG_' "$here/config" | while read -r want
do
	if ! grep -qx "$want" "$out/.config"
	then
		echo "root-device-paths: .config lacks $want" >&2
		exit 1
	fi
done
make -C "$src" O="$out" ARCH=x86_64 -j"$(nproc)" bzImage >> "$out/build.log"

# The file system, on two sparse images.
rm -f "$out/root-a.img" "$out/root-b.img"
truncate -s 256M "$out/root-a.img" "$out/root-b.img"
mkfs.btrfs -q -L root-device-paths -m raid1 -d raid1 "$out/root-a.img" "$out/root-b.img"

kvm=()
if test -r /dev/kvm && test -w /dev/kvm
then
	kvm=(-enable-kvm)
fi
# The root is /dev/vda, the other device /dev/vdb by path.  panic=-1 and
# -no-reboot: the panic at the end of the boot stops QEMU.
timeout 120 qemu-system-x86_64 "${kvm[@]}" -m 256 -nographic -no-reboot \
	-kernel "$out/arch/x86/boot/bzImage" \
	-append "console=ttyS0 root=/dev/vda rootfstype=btrfs rootflags=device=/dev/vdb ro panic=-1" \
	-drive "file=$out/root-a.img,format=raw,if=virtio" \
	-drive "file=$out/root-b.img,format=raw,if=virtio" \
	< /dev/null > "$out/console.log" 2>&1 || true

if grep -q 'VFS: Mounted root (btrfs filesystem)' "$out/console.log"
then
	echo "root-device-paths: ok"
	exit 0
fi
echo "root-device-paths: the root was not mounted; the console's end ($out/console.log):" >&2
tail -n 15 "$out/console.log" >&2
exit 1
