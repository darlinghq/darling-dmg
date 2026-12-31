#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Lubos Dolezel

set -eu

if [ ! -c /dev/fuse ] || [ ! -r /dev/fuse ] || [ ! -w /dev/fuse ] || ! command -v fusermount >/dev/null; then
	echo "SKIP: FUSE is unavailable"
	exit 77
fi
case "$#" in
	2) exec timeout -k 3s 57s "$0" "$1" "$2" "" --timed ;;
	3) exec timeout -k 3s 57s "$0" "$1" "$2" "$3" --timed ;;
	4) [ "$4" = --timed ] || exit 1 ;;
	*) echo "Usage: $0 <darling-dmg> <image maker> [second-user runner]" >&2; exit 1 ;;
esac

workspace=$(mktemp -d "${TMPDIR:-.}/fuse-write.XXXXXXXX")
image=$workspace/raw.img
mount=$workspace/mount
source=$workspace/source
server=
check="test setup"
cleanup()
{
	result=$?
	trap - EXIT HUP INT TERM
	if [ "$result" -ne 0 ]; then
		echo "FAIL $check" >&2
		if [ -f "$workspace/server.log" ]; then
			cat "$workspace/server.log" >&2
		fi
	fi
	if mountpoint -q "$mount"; then
		fusermount -u "$mount" || fusermount -uz "$mount"
	fi
	if [ -n "$server" ]; then
		kill "$server" 2>/dev/null || :
		wait "$server" 2>/dev/null || :
	fi
	if ! mountpoint -q "$mount"; then
		rm -rf -- "$workspace"
	fi
	exit "$result"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir "$mount" "$source"

ok()
{
	echo "ok $check"
}
mount_image()
{
	"$dmg" "$image" "$mount" -f -o "$1" >"$workspace/server.log" 2>&1 &
	server=$!
	i=0
	until mountpoint -q "$mount"; do
		kill -0 "$server"
		i=$((i + 1))
		[ "$i" -lt 100 ]
		sleep .05
	done
}
unmount_image()
{
	fusermount -u "$mount"
	wait "$server"
	server=
}
dmg=$1
maker=$2
check="create and mount writable image"
"$maker" "$image" 128
if [ -n "$3" ]; then
	chmod 0755 "$workspace"
	mount_image rw,allow_other
else
	mount_image rw
fi
ok

check="owner and umask"
(umask 027; printf 'private\n' > "$mount/permissions")
[ "$(stat -c %u "$mount/permissions")" = "$(id -u)" ]
[ "$(stat -c %a "$mount/permissions")" = 640 ]
ok
check="second-user permissions"
if [ -n "$3" ]; then
	other=$("$3" id -u)
	[ "$other" -ne 0 ] && [ "$other" -ne "$(id -u)" ]
	chmod 600 "$mount/permissions"
	"$3" python3 -c 'import errno, os, sys
for mask in (os.O_RDONLY, os.O_WRONLY):
    try:
        os.close(os.open(sys.argv[1], mask))
    except OSError as error:
        assert error.errno == errno.EACCES
    else:
        raise AssertionError("private file was accessible")' "$mount/permissions"
	chmod 644 "$mount/permissions"
	[ "$("$3" cat "$mount/permissions")" = private ]
	ok
else
	echo "SKIP $check (runner not supplied)"
fi

compare_files()
{
	if ! diff "$@" > "$workspace/diff"; then
		head -n 20 "$workspace/diff"
		printf '%s diff lines in total\n' "$(wc -l < "$workspace/diff")"
		return 1
	fi
}

check="cp -a, 2000 files and a 50 MiB file"
python3 - "$source" <<'PY'
import os
import sys
root = sys.argv[1]
for folder in range(20):
    directory = os.path.join(root, 'dir%02d' % folder)
    os.mkdir(directory)
    for i in range(100):
        with open(os.path.join(directory, 'file%03d' % i), 'w') as stream:
            stream.write('%d:%d\n' % (folder, i))
with open(os.path.join(root, 'large'), 'wb') as stream:
    stream.truncate(50 * 1024 * 1024)
    for offset in range(0, 50 * 1024 * 1024, 1024 * 1024):
        stream.seek(offset)
        stream.write(bytes(range(256)) * 16)
PY
cp -a "$source" "$mount/tree"
compare_files -r "$source" "$mount/tree"
[ "$(stat -c %s "$mount/tree/large")" -eq 52428800 ]
ok

check="dd at random offsets"
python3 - "$workspace" <<'PY'
import os
import random
import sys
rng = random.Random(427)
with open(os.path.join(sys.argv[1], 'offsets'), 'w') as stream:
    for block in rng.sample(range(12800), 24):
        stream.write('%d\n' % block)
with open(os.path.join(sys.argv[1], 'block'), 'wb') as stream:
    stream.write(bytes(rng.randrange(256) for _ in range(4096)))
PY
while read -r block; do
	dd if="$workspace/block" of="$mount/tree/large" bs=4096 seek="$block" conv=notrunc status=none
	dd if="$workspace/block" of="$source/large" bs=4096 seek="$block" conv=notrunc status=none
done < "$workspace/offsets"
cmp "$source/large" "$mount/tree/large"
ok

check="mv"
mv "$mount/tree/dir00/file000" "$mount/renamed"
[ "$(cat "$mount/renamed")" = 0:0 ]
[ ! -e "$mount/tree/dir00/file000" ]
mv "$mount/RENAMED" "$mount/ReNamed-new"
[ "$(cat "$mount/renamed-NEW")" = 0:0 ]
ok
check="ln and ln -s"
ln "$mount/ReNamed-new" "$mount/hard"
ln -s ReNamed-new "$mount/soft"
[ "$(stat -c %i "$mount/hard")" = "$(stat -c %i "$mount/ReNamed-new")" ]
[ "$(readlink "$mount/soft")" = ReNamed-new ]
cmp "$mount/hard" "$mount/soft"
ok
check="chmod and touch -d"
chmod 640 "$mount/hard"
touch -d @1450000000 "$mount/hard"
[ "$(stat -c %a "$mount/ReNamed-new")" = 640 ]
[ "$(stat -c %Y "$mount/ReNamed-new")" = 1450000000 ]
ok
check="truncate"
cp "$mount/hard" "$mount/resized"
truncate -s 4097 "$mount/resized"
[ "$(stat -c %s "$mount/resized")" = 4097 ]
truncate -s 2 "$mount/resized"
[ "$(cat "$mount/resized")" = "0:" ]
ok
check="setfattr and getfattr"
if command -v setfattr >/dev/null && command -v getfattr >/dev/null; then
	setfattr -n user.fuse_write -v persisted "$mount/resized"
	[ "$(getfattr --only-values -n user.fuse_write "$mount/resized")" = persisted ]
	ok
else
	echo "SKIP $check"
fi

check="unlink while open, replace an open file, and mmap write"
python3 - "$mount" <<'PY'
import mmap
import os
import sys
root = sys.argv[1]
name = os.path.join(root, 'open-file')
with open(name, 'w+b', buffering=0) as f:
    f.write(b'initial')
    os.unlink(name)
    assert not os.path.lexists(name)
    f.seek(0)
    assert f.read() == b'initial'
    f.seek(0)
    f.write(b'updated')
    f.seek(0)
    assert f.read() == b'updated'
name = os.path.join(root, 'replaced')
replacement = os.path.join(root, 'replacement')
with open(name, 'w+b', buffering=0) as previous:
    previous.write(b'old')
    with open(replacement, 'wb') as new:
        new.write(b'new')
    os.replace(replacement, name)
    previous.seek(0)
    assert previous.read() == b'old'
    previous.seek(0)
    previous.write(b'OLD')
    with open(name, 'rb') as current:
        assert current.read() == b'new'
name = os.path.join(root, 'mapped')
with open(name, 'w+b', buffering=0) as f:
    f.truncate(8192)
    with mmap.mmap(f.fileno(), 8192, access=mmap.ACCESS_WRITE) as mapping:
        mapping[4094:4103] = b'FUSE mmap'
        mapping.flush()
    os.fsync(f.fileno())
with open(name, 'rb') as f:
    f.seek(4094)
    assert f.read(9) == b'FUSE mmap'
PY
ok

check="git init and commit 200 files"
if command -v git >/dev/null; then
	git init -q "$mount/repo"
	i=0
	while [ "$i" -lt 200 ]; do
		echo "$i" > "$mount/repo/file$i"
		i=$((i + 1))
	done
	git -C "$mount/repo" add .
	git -C "$mount/repo" -c user.name="FUSE test" -c user.email=fuse@localhost commit -qm test
	[ "$(git -C "$mount/repo" ls-tree --name-only HEAD | wc -l)" -eq 200 ]
	ok
else
	echo "SKIP $check"
fi
check="sqlite3 write"
if command -v sqlite3 >/dev/null; then
	sqlite3 "$mount/test.db" 'create table test (value); insert into test values (42);'
	[ "$(sqlite3 "$mount/test.db" 'select value from test;')" = 42 ]
	ok
else
	echo "SKIP $check"
fi
check="df"
df -k "$mount"
ok

manifest()
{
	python3 - "$mount" >"$1" <<'PY'
import hashlib
import os
import stat
import sys
root = sys.argv[1]
links = {}
for path, dirs, files in os.walk(root):
    dirs.sort()
    for name in sorted(dirs + files):
        full = os.path.join(path, name)
        rel = os.path.relpath(full, root)
        st = os.lstat(full)
        metadata = (st.st_mode, st.st_uid, st.st_gid, int(st.st_mtime))
        if stat.S_ISLNK(st.st_mode):
            content = os.readlink(full)
        elif stat.S_ISREG(st.st_mode):
            digest = hashlib.sha256()
            with open(full, 'rb') as stream:
                while True:
                    data = stream.read(1024 * 1024)
                    if not data:
                        break
                    digest.update(data)
            first_path = links.setdefault(st.st_ino, rel)
            content = (st.st_size, st.st_nlink, first_path, digest.hexdigest())
        else:
            content = None
        print(rel, metadata, content)
PY
}
check="clean unmount"
manifest "$workspace/expected"
unmount_image
ok
check="fsck.hfsplus"
if command -v fsck.hfsplus >/dev/null; then
	fsck.hfsplus -n -f -d "$image" > "$workspace/fsck.log" 2>&1 || { cat "$workspace/fsck.log"; exit 1; }
	grep -q 'appears to be OK' "$workspace/fsck.log"
	ok
else
	echo "SKIP $check"
fi
check="read-only remount and persistence"
mount_image ro
manifest "$workspace/actual"
compare_files -u "$workspace/expected" "$workspace/actual"
if command -v setfattr >/dev/null && command -v getfattr >/dev/null; then
	[ "$(getfattr --only-values -n user.fuse_write "$mount/resized")" = persisted ]
fi
python3 - "$mount/must-not-write" <<'PY_RO'
import errno
import os
import sys
try:
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT)
except OSError as error:
    assert error.errno == errno.EROFS
else:
    os.close(fd)
    raise AssertionError('read-only image accepted a write')
PY_RO
unmount_image
ok
