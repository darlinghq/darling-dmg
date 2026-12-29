#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Lubos Dolezel
# test-fuse-mount.sh <darling-dmg> <image> <program>...: mounts the image and runs the programs on the mount point, each
# twice, because the kernel answers much of the second run itself. 77 where FUSE cannot be used.
[ -w /dev/fuse ] && command -v fusermount > /dev/null || { echo "no FUSE here"; exit 77; }
program=$1 image=$2
shift 2
work=$(mktemp -d) || exit 1
mkdir "$work/mount"
"$program" "$image" "$work/mount" -f 2> "$work/errors" &
server=$!
finish() {
	fusermount -u "$work/mount" 2> /dev/null
	wait $server
	rm -f "$work/errors"
	rmdir "$work/mount" "$work"
}
tries=0
while ! mountpoint -q "$work/mount"; do
	tries=$((tries + 1))
	if [ $tries -gt 100 ] || ! kill -0 $server 2> /dev/null; then
		cat "$work/errors"
		grep -q "fusermount: \|not permitted\|failed to open" "$work/errors" && result=77 || result=1
		kill $server 2> /dev/null
		finish
		exit $result
	fi
	sleep 0.1
done
result=0
for run in 1 2; do
	for test in "$@"; do
		"$test" "$work/mount" || { echo "run $run of $test failed"; result=1; }
	done
done
finish
exit $result
