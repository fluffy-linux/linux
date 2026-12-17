#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0
#
# squashfs-mounts' init (run.sh): each case below, in order; the first
# that fails stops the test.  "squashfs-mounts: ok" when all pass.
/bin/busybox --install -s /bin
export PATH=/bin
mkdir -p /dev /proc /sys /tmp /m
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t debugfs debugfs /sys/kernel/debug
mount -t tmpfs tmpfs /tmp
modprobe squashfs || fail "modprobe squashfs"

fail() {
	echo "squashfs-mounts: FAIL: $*"
	end
}

# end: the coverage, if the kernel keeps any, onto the second disk (a
# tar archive of fs/squashfs's .gcda files), then QEMU's exit.
end() {
	g=$(find /sys/kernel/debug/gcov -type d -path '*/fs/squashfs' 2>/dev/null | head -n 1)
	if test -n "$g"
	then
		mkdir -p /tmp/gcov
		for f in "$g"/*.gcda
		do
			cat "$f" > /tmp/gcov/"${f##*/}"
		done
		(cd /tmp/gcov && tar cf /dev/vda *.gcda)
	fi
	sync
	reboot -f
}

# check DIR IMAGE: the files under DIR are IMAGE's (their SHA-256).
check() {
	(cd "$1" && sha256sum -c -s "/img/$2.sha256") || fail "$1: files differ from $2's"
}

# fail_under FUNCTION: failslab fails the next slab allocation made with
# FUNCTION on the stack by a task whose /proc/self/make-it-fail is 1.
# FUNCTION ends where the next symbol starts (addresses compared as
# strings of 16 hex digits: a module's symbols are not in order).
fail_under() {
	set -- $(awk -v f="$1" '
		NR == FNR { if ($3 == f) s = $1; next }
		$1 > s && (e == "" || $1 < e) { e = $1 }
		END { if (s != "" && e != "") print "0x" s, "0x" e }' /proc/kallsyms /proc/kallsyms)
	test $# = 2 || fail "no symbol for failslab"
	d=/sys/kernel/debug/failslab
	echo "$1" > $d/require-start
	echo "$2" > $d/require-end
	echo 32 > $d/stacktrace-depth
	echo N > $d/ignore-gfp-wait
	echo Y > $d/task-filter
	echo 1 > $d/interval
	echo 100 > $d/probability
	echo 1 > $d/times
	echo 0 > $d/verbose
}

# A file of IMAGE's that is not a whole number of blocks: its end is a
# fragment, read through the fragment cache.
small_file() {
	awk '{ print $2; exit }' "/img/$1.sha256"
}

# mounts IMAGE N: IMAGE mounted N times, on /m/1 ... /m/N, by a task on
# CPU 0 (which decompresses the tables a mount reads); each mount is a
# loop device and a superblock of its own.
mounts() {
	i=1
	while test $i -le $2
	do
		mkdir -p /m/$i
		taskset -c 0 mount -o loop,ro -t squashfs "/img/$1.sqfs" /m/$i || fail "mount $1 on /m/$i"
		i=$((i + 1))
	done
}

unmount_all() {
	for d in /m/*
	do
		umount "$d" && rmdir "$d"
	done
}

# zstd_workspaces: the zstd decompressors there are (vmalloc()ed).
zstd_workspaces() {
	grep -c zstd_init /proc/vmallocinfo
}

cpus=$(nproc)
test $cpus -gt 1 || fail "one CPU"

echo "squashfs-mounts: case: every file reads back"
for i in zstd zstd64k zstd1m xz xzdict gzip
do
	mount -o loop,ro -t squashfs /img/$i.sqfs /m || fail "mount $i"
	check /m $i
	umount /m
done

echo "squashfs-mounts: case: mounts share each CPU's decompressor"
# 64 mounts of one image, each read on a CPU of its own (mounts I with
# I <= CPUS by CPU I - 1): one decompressor per CPU, not per mount.
# Another block size has its own; all go with the last mount.
test "$(zstd_workspaces)" = 0 || fail "zstd decompressors before any mount"
mounts zstd 64
test "$(zstd_workspaces)" = 1 || fail "$(zstd_workspaces) zstd decompressors after 64 mounts by one CPU"
i=1
while test $i -le $cpus
do
	taskset -c $((i - 1)) cat "/m/$i/$(small_file zstd)" > /dev/null || fail "read on CPU $((i - 1))"
	i=$((i + 1))
done
test "$(zstd_workspaces)" = $cpus || fail "$(zstd_workspaces) zstd decompressors for $cpus CPUs and 64 mounts"
mkdir -p /m/64k
mount -o loop,ro -t squashfs /img/zstd64k.sqfs /m/64k || fail "mount zstd64k"
test "$(zstd_workspaces)" = $((cpus + 1)) || fail "no decompressor of its own for another block size"
unmount_all
test "$(zstd_workspaces)" = 0 || fail "$(zstd_workspaces) zstd decompressors after the last unmount"

echo "squashfs-mounts: case: a mount's caches cost nothing until it is read"
# 64 mounts: their caches' buffers (4K each: of the metadata cache, 8
# blocks of 8K, and the fragment cache, 3 blocks of 128K, 112 a mount)
# are allocated as the caches are filled.  Mounting fills one metadata
# block (the root inode's); reading a small file, one fragment.
buffers() {
	awk '$1 == "kmalloc-4k" { print $2 }' /proc/slabinfo
}
b0=$(buffers)
mounts zstd 64
b1=$(buffers)
test $((b1 - b0)) -lt $((64 * 8)) || fail "$((b1 - b0)) cache buffers for 64 mounts not read"
i=1
while test $i -le 64
do
	cat "/m/$i/$(small_file zstd)" > /dev/null || fail "read /m/$i"
	i=$((i + 1))
done
b2=$(buffers)
test $((b2 - b1)) -ge $((64 * 32)) || fail "$((b2 - b1)) cache buffers for a fragment of each of 64 mounts"
unmount_all

echo "squashfs-mounts: case: readers on every CPU at once"
# Every file of 16 mounts read back by four readers on each CPU at
# once, all of them while their CPUs make their first decompressors.
mounts zstd 16
c=0
while test $c -lt $cpus
do
	for r in 1 2 3 4
	do
		taskset -c $c sh -c '
			i='$r'
			while test $i -le 16
			do
				(cd /m/$i && sha256sum -c -s /img/zstd.sha256) || echo "/m/$i on CPU '$c'" >> /tmp/readers.failed
				i=$((i + 4))
			done' &
	done
	c=$((c + 1))
done
wait
test -e /tmp/readers.failed && fail "files differ: $(cat /tmp/readers.failed)"
test "$(zstd_workspaces)" = $cpus || fail "$(zstd_workspaces) zstd decompressors for $cpus CPUs"
unmount_all

echo "squashfs-mounts: case: many readers in a CPU's first decompression"
# Sixteen readers on one CPU, each of another mount, held until all are
# there, then let go at once: those that find the CPU with no
# decompressor all make one, and the first to install its own is used,
# the others' freed.  Twenty times, with fresh decompressors each time,
# of 1 MiB blocks (the largest, and the slowest to make), and slices of
# 50 us, so that a reader is often taken off the CPU while it makes one.
echo HRTICK > /sys/kernel/debug/sched/features
slice=$(cat /sys/kernel/debug/sched/base_slice_ns)
echo 50000 > /sys/kernel/debug/sched/base_slice_ns
round=1
while test $round -le 20
do
	mounts zstd1m 16
	rm -f /tmp/go
	i=1
	while test $i -le 16
	do
		taskset -c 1 sh -c '
			while ! test -e /tmp/go; do :; done
			cat /m/'$i'/'"$(small_file zstd1m)"' > /dev/null || echo "/m/'$i'" >> /tmp/readers.failed' &
		i=$((i + 1))
	done
	touch /tmp/go
	wait
	test -e /tmp/readers.failed && fail "reads failed: $(cat /tmp/readers.failed)"
	test "$(zstd_workspaces)" = 2 || fail "$(zstd_workspaces) zstd decompressors on 2 CPUs"
	unmount_all
	round=$((round + 1))
done
echo $slice > /sys/kernel/debug/sched/base_slice_ns
echo NO_HRTICK > /sys/kernel/debug/sched/features

echo "squashfs-mounts: case: a block that doesn't decompress"
# corrupt's first data block: whichever file has it fails to read (EIO)
# and the kernel says so; the others read back.
mount -o loop,ro -t squashfs /img/corrupt.sqfs /m || fail "mount corrupt"
if (cd /m && sha256sum -c -s /img/corrupt.sha256) 2> /dev/null
then
	fail "every file of corrupt read back"
fi
dmesg | grep -q 'zstd decompression failed, data probably corrupt' || fail "no word of the corrupt block"
umount /m

echo "squashfs-mounts: case: an allocation failure in a CPU's first decompression"
# A fresh set of decompressors (mounted by CPU 0); a read on CPU 1, whose
# first decompressor cannot be made, fails with -ENOMEM and no more: the
# read after it makes it.
mounts zstd 1
f=$(small_file zstd)
taskset -c 0 stat "/m/1/$f" > /dev/null || fail "stat"
fail_under squashfs_decompress
taskset -c 1 sh -c 'echo 1 > /proc/self/make-it-fail && exec cat "$1"' sh "/m/1/$f" > /dev/null 2>&1
test "$(cat /sys/kernel/debug/failslab/times)" = 0 || fail "no allocation failed"
taskset -c 1 cat "/m/1/$f" > /dev/null || fail "the read after the allocation failure failed"
check /m/1 zstd
unmount_all

echo "squashfs-mounts: case: allocation failures while a mount sets up its decompressors"
# A mount with no decompressors to share (the first of its kind), and
# one whose compressor options can't be read for lack of memory: each
# fails to mount, and the next attempt mounts.
mkdir -p /m/1
for f in "squashfs_decompressor_create zstd" "squashfs_xz_comp_opts xzdict"
do
	set -- $f
	fail_under $1
	if (echo 1 > /proc/self/make-it-fail && exec mount -o loop,ro -t squashfs /img/$2.sqfs /m/1) > /dev/null 2>&1
	then
		fail "$2 mounted under an allocation failure in $1"
	fi
	test "$(cat /sys/kernel/debug/failslab/times)" = 0 || fail "no allocation failed in $1"
	mount -o loop,ro -t squashfs /img/$2.sqfs /m/1 || fail "mount $2 after an allocation failure"
	check /m/1 $2
	umount /m/1
done
rmdir /m/1

echo "squashfs-mounts: case: an allocation failure in a cache fill is not kept"
# The file's inode is read first (stat), so the read below fills a cache
# entry (the fragment's, or the fragment table's metadata) under
# squashfs_cache_get, whose first allocation fails.  The block was never
# bad, so a read after that, the page cache's own retry or the next
# read(), must read it again and succeed, not get the failure back from
# the cache.
mount -o loop,ro -t squashfs /img/zstd.sqfs /m || fail "mount"
f=$(small_file zstd)
stat "/m/$f" > /dev/null || fail "stat"
fail_under squashfs_cache_get
(echo 1 > /proc/self/make-it-fail && exec cat "/m/$f") > /dev/null 2>&1
test "$(cat /sys/kernel/debug/failslab/times)" = 0 || fail "no allocation failed"
cat "/m/$f" > /dev/null || fail "the read after the allocation failure failed"
check /m zstd
umount /m

echo "squashfs-mounts: case: the shrinker frees the buffers no one holds"
# Every file of 64 fresh mounts read: their caches' buffers, counted by
# the shrinker.  drop_caches runs the shrinkers until they free little:
# all go (no one holds an entry), and every file reads back again.  So
# again, with memory running short instead: the page cache filled with
# reads of a disk twice the size of memory (sparse: zeros), so that
# kswapd reclaims all along, and shrinks.
cache_buffers() {
	awk '{ n += $2 } END { print n + 0 }' /sys/kernel/debug/shrinker/squashfs-cache-*/count
}
read_all() {
	i=1
	while test $i -le 64
	do
		check /m/$i zstd
		i=$((i + 1))
	done
}
mounts zstd 64
read_all
n=$(cache_buffers)
test "$n" -ge $((64 * 32)) || fail "$n cache buffers counted for 64 mounts read"
echo 2 > /proc/sys/vm/drop_caches
test "$(cache_buffers)" = 0 || fail "$(cache_buffers) of $n cache buffers left after drop_caches"
read_all
unmount_all
mounts zstd 64
read_all
n=$(cache_buffers)
dd if=/dev/vdb of=/dev/null bs=1M 2> /dev/null || fail "dd failed"
left=$(cache_buffers)
echo "squashfs-mounts: $left of $n cache buffers left with memory short"
test "$left" -lt "$n" || fail "all $n cache buffers left with memory short"
read_all
unmount_all

echo "squashfs-mounts: case: unloading"
rmmod squashfs || fail "rmmod squashfs"

echo "squashfs-mounts: ok"
end
