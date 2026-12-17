#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# squashfs-mounts: squashfs images on loop devices, read back file for
# file (their SHA-256), with the cases test.sh (beside this script) names
# one by one.
#
# run.sh builds an x86_64 kernel from this tree in OUT (allnoconfig with
# the options in config, beside this script, and those of EXTRA, a file
# of more options, if given), makes the images (mksquashfs) of parts of
# this tree, and boots the kernel under QEMU (four CPUs; with KVM when
# /dev/kvm can be opened) on an initramfs of busybox, test.sh as its
# init, and the images.  It passes when test.sh says so and the kernel
# reports no bug, warning, KASAN or lockdep report.  A kernel built with
# CONFIG_GCOV_KERNEL leaves fs/squashfs's coverage in OUT/gcov.
#
# Usage: tools/testing/squashfs-mounts/run.sh [OUT [EXTRA]]
#        (from the top of the tree; OUT: ./squashfs-mounts.out)
# Needs: an x86_64 compiler for the kernel, depmod (kmod), a static
# busybox (BUSYBOX, or busybox on the PATH), mksquashfs (squashfs-tools)
# and qemu-system-x86_64.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
src="$(cd "$here/../../.." && pwd)"
out="$(realpath -m "${1:-squashfs-mounts.out}")"
extra="${2:-}"
busybox="$(realpath "${BUSYBOX:-$(command -v busybox)}")"
mkdir -p "$out"

# The kernel.  Kconfig leaves out an option whose dependencies are not
# met without a word, so each option asked for must be in .config as
# written.
cat "$here/config" ${extra:+"$extra"} > "$out/config"
make -C "$src" O="$out" ARCH=x86_64 KCONFIG_ALLCONFIG="$out/config" allnoconfig > "$out/build.log"
grep '^CONFIG_' "$out/config" | while read -r want
do
	if ! grep -qx "$want" "$out/.config"
	then
		echo "squashfs-mounts: .config lacks $want" >&2
		exit 1
	fi
done
make -C "$src" O="$out" ARCH=x86_64 -j"$(nproc)" bzImage modules >> "$out/build.log"

# The initramfs: busybox, test.sh as /init, and the images, each with the
# SHA-256 of its files (sha256sum -c's list, paths relative to its top).
rm -rf "$out/initramfs" "$out/gcov"
mkdir -p "$out/initramfs/bin" "$out/initramfs/img"
cp "$busybox" "$out/initramfs/bin/busybox"
cp "$here/test.sh" "$out/initramfs/init"
# (The modules' dependencies by depmod itself: the tree's depmod.sh
# looks for them where Fluffy installs them.)
make -C "$src" O="$out" ARCH=x86_64 INSTALL_MOD_PATH="$out/initramfs" DEPMOD=true modules_install >> "$out/build.log"
depmod -b "$out/initramfs" "$(make -s -C "$src" O="$out" ARCH=x86_64 kernelrelease)"
image() { # NAME DIR MKSQUASHFS-OPTIONS...
	local name=$1 dir=$2
	shift 2
	mksquashfs "$dir" "$out/initramfs/img/$name.sqfs" -noappend -all-root -quiet -no-progress "$@" > /dev/null
	(cd "$dir" && find . -type f | LC_ALL=C sort | xargs sha256sum) > "$out/initramfs/img/$name.sha256"
}
# The same files with other compressors, block sizes and options: each
# of these has decompressors of its own.
image zstd "$src/fs/squashfs" -comp zstd
image zstd64k "$src/fs/squashfs" -comp zstd -b 65536
image xz "$src/fs/squashfs" -comp xz
image xzdict "$src/fs/squashfs" -comp xz -Xdict-size 50%
image gzip "$src/fs/squashfs" -comp gzip
image zstd1m "$src/fs/squashfs" -comp zstd -b 1M
# And a copy of zstd's with its first data block (just past the 96 bytes
# of the superblock) zeroed: that block doesn't decompress.
cp "$out/initramfs/img/zstd.sqfs" "$out/initramfs/img/corrupt.sqfs"
cp "$out/initramfs/img/zstd.sha256" "$out/initramfs/img/corrupt.sha256"
dd if=/dev/zero of="$out/initramfs/img/corrupt.sqfs" bs=1 seek=96 count=64 conv=notrunc status=none
(cd "$out/initramfs" && find . | cpio -o -H newc --quiet | gzip -1) > "$out/initramfs.cpio.gz"

# The disk test.sh leaves the coverage on (a tar archive), if any; and
# one twice the size of memory, of zeros, that it reads.
rm -f "$out/gcov.tar" "$out/zeros.img"
truncate -s 64M "$out/gcov.tar"
truncate -s 4G "$out/zeros.img"

kvm=()
if test -r /dev/kvm && test -w /dev/kvm
then
	kvm=(-enable-kvm -cpu host)
fi
# test.sh ends with reboot -f, which -no-reboot turns into QEMU's exit.
# The console's lines end in CR LF: the CRs go.
{
	timeout 1800 qemu-system-x86_64 "${kvm[@]}" -smp 4 -m 2048 -nographic -no-reboot \
		-kernel "$out/arch/x86/boot/bzImage" -initrd "$out/initramfs.cpio.gz" \
		-append "console=ttyS0 panic=-1 oops=panic" \
		-drive "file=$out/gcov.tar,format=raw,if=virtio" \
		-drive "file=$out/zeros.img,format=raw,if=virtio,readonly=on" \
		< /dev/null 2>&1 || true
} | tr -d '\r' > "$out/console.log"

if tar tf "$out/gcov.tar" > /dev/null 2>&1
then
	mkdir -p "$out/gcov"
	tar xf "$out/gcov.tar" -C "$out/gcov"
fi
if grep -E 'BUG:|WARNING:|KASAN|possible recursive locking|circular locking|inconsistent lock state|suspicious RCU' "$out/console.log" >&2
then
	echo "squashfs-mounts: the kernel reported the above ($out/console.log)" >&2
	exit 1
fi
# (The kernel's messages may break into test.sh's lines.)
if grep -q 'squashfs-mounts: ok' "$out/console.log" && ! grep -q 'squashfs-mounts: FAIL' "$out/console.log"
then
	echo "squashfs-mounts: ok"
	exit 0
fi
echo "squashfs-mounts: failed; the console's end ($out/console.log):" >&2
tail -n 25 "$out/console.log" >&2
exit 1
