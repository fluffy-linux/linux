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
fail_under() {
	set -- $(awk -v f="$1" '$3 == f { print "0x" $1; getline; print "0x" $1; exit }' /proc/kallsyms)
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
}

# A file of IMAGE's that is not a whole number of blocks: its end is a
# fragment, read through the fragment cache.
small_file() {
	awk '{ print $2; exit }' "/img/$1.sha256"
}

echo "squashfs-mounts: case: every file reads back"
mount -o loop,ro -t squashfs /img/zstd.sqfs /m || fail "mount"
check /m zstd
umount /m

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

echo "squashfs-mounts: ok"
end
