# darling-dmg

This project allows ordinary users to directly mount OS X disk images under Linux via FUSE. darling-dmg is part of Darling - http://www.darlinghq.org

Without darling-dmg, the only way to do this would be to manually extract the DMG file, become root and mount the HFS+ filesystem as root. This is slow, wasteful and may even crash your system. The project's author has seen the Linux HFS+ implementation cause kernel crashes.

## Supported file types

* DMG (UDIF) files containing an Apple Disk Image.
* Version 3 sparse images with chained indexes, and sparse bundles with XML property lists.
* Disk Copy 6 (NDIF) images with stored, zero-filled, or ADC-compressed chunks. The resource fork may be embedded
  in MacBinary, stored in the Linux `user.com.apple.ResourceFork` extended attribute, or kept in an AppleDouble
  `._name` companion. KenCode compression is recognized but is not supported.
* Apple Disk Images containing an MFS, classic HFS (Mac OS Standard), HFS+, or HFSX file system.
* Apple DiskCopy 4.2 floppy images containing an MFS, ProDOS, HFS, or HFS+ file system, including
  MacBinary-wrapped images.
* 2IMG images in ProDOS block order, or 140 KB images in DOS 3.3 sector order, including MacBinary-wrapped images.
* MOOF floppy images containing MFS, ProDOS, HFS, or HFS+, including MacBinary-wrapped images. The reader
  supports 400 KB and 800 KB GCR and 1.44 MB MFM disks from bit or flux tracks.
* Raw MFS, ProDOS, and classic HFS volumes, and MFS, ProDOS, or classic HFS partitions in disks with an Apple
  Partition Map. ProDOS seedling, sapling, tree, extended, directory, and Pascal-area entries are read.
* HFS+/HFSX file systems (incl. file systems embedded within HFS).
* Read-only APFS file systems, including APFS in UDIF images, when built with the APFS reader.
* ISO 9660 file systems with Joliet or Rock Ridge names, on their own, in UDIF images or in partitioned disks. A disc which also has an HFS volume opens that one.

The MFS and classic HFS readers interpret names as MacRoman and timestamps as UTC wall time. MFS is flat: Finder's
apparent folders are desktop metadata, not file-system directories, so all of its files appear at the volume root.
The ProDOS reader preserves GS/OS case bits, reads nested directories and both forks of extended files, and presents
Pascal-area entries as contiguous plain files.

This means, darling-dmg can mount DMG files or unpacked DMG files or a single partition carved out of the latter.

FUSE mounts are read-only by default. The standalone Linux program can also mount eligible HFS+ and HFSX images writable.
DOS 3.3 file systems, Pascal file systems, and 2IMG nibble data are unsupported.
MOOF Twiggy and 720 KB disks are unsupported. Reads of missing or damaged sectors return I/O errors.
Files on copy-protected disks are readable where their sectors decode, provided the volume metadata can be read.

## Build Requirements

| Dependency | Required version     | Notes                              |
|------------|----------------------|------------------------------------|
| GCC/Clang  | >5 (GCC), >3 (Clang) | Compiler with C++11 support        |
| CMake      | 3.10                 | Build system                       |
| pkg-config |                      | Library-agnostic package detection |
| OpenSSL    |                      | Base64 decoding                    |
| Bzip2      |                      | Decompression                      |
| Zlib       |                      | Decompression                      |
| liblzma    |                      | Decompression                      |
| FUSE       | 2.x (not 3.x)        | Userspace filesystem support       |
| libicu     |                      | Unicode support                    |
| libxml2    |                      | XML (property list) parsing        |

`darling-dmg` requires a C++11-capable compiler, CMake >3.10 and `make` alongside the remaining dependencies mentioned above. Below are common ways to install library dependencies.

Clone recursively to include the APFS reader, or run `git submodule update --init --recursive` before configuring. CMake enables APFS when the bundled source is present on the first configure. For an existing build that has APFS disabled, run `cmake -U APFS_FUSE_SOURCE_DIR -S . -B build` to rediscover the source. Set `APFS_FUSE_SOURCE_DIR` to an external apfs-fuse source directory to use that version, or set it to an empty string to disable APFS.

HFS+ and HFSX files using LZBITMAP (decmpfs types 13 and 14) require the APFS reader for its decoder.
Apple-framed LZ4 (types 15 and 16) is available only inside Darling, through its libcompression.
Standalone builds do not require libcompression.

On Fedora (and derivatives):

```bash
sudo dnf install fuse-devel bzip2-devel libicu-devel libxml2-devel openssl-devel xz-devel zlib-devel pkgconf
```

On Debian (and derivatives):

```bash
sudo apt-get install libfuse-dev libbz2-dev libicu-dev liblzma-dev libxml2-dev libssl-dev libz-dev pkg-config
```

On Alpine Linux:

```bash
sudo apk add fuse-dev bzip2-dev icu-dev libxml2-dev openssl-dev xz-dev zlib-dev pkgconf
```

## Usage

```
darling-dmg <file-to-mount> <where-to-mount> [FUSE arguments]
```

### Writable mounts on Linux

```sh
darling-dmg image.sparseimage mountpoint -o rw
```

Writable mounts support raw files, sparse images, and sparse bundles containing
an unjournaled, clean HFS+ or HFSX volume which this program wrote last. A
volume that another system wrote to, macOS included, is mounted read-only.
Volumes containing decmpfs-compressed files require a read-only mount. The backing image must be writable by the mounting user. The mount helper first
checks the volume through a read-only descriptor. If it refuses writing, it
prints the reason and requests a read-only kernel mount. A conflicting image
lock causes the mount to fail with `EBUSY`. Omit `-o rw` for the
existing read-only mount. A writable mount excludes other darling-dmg mounts of
the same image with an advisory file lock. Sparse bundles use their token file.
Read-only mounts can share an image.

Writable mounts use the on-disk file IDs as inode numbers. An open file survives
unlink or replacement by rename until its last handle is released. Linux checks
permissions using the volume's ownership and mode via `default_permissions`.
The formatter can set the root folder's UID and GID. The test image maker
assigns those to the invoking user. Existing volumes keep their recorded
permissions.

The kernel revalidates writable names and attributes on lookup. This keeps
case variants, size, and timestamps current. Linux can treat a rename between
two spellings of the same inode as a no-op before it reaches FUSE. Use an
intermediate name to change the spelling in that case. Directory handles
use a snapshot for enumeration. Names are returned in NFC where it preserves the TN1150
catalog key. Exceptional names keep their round-trippable spelling. A colon in
a mounted name represents a slash on disk. Linux extended attributes use the
`user.` namespace, including `user.com.apple.FinderInfo` and
`user.com.apple.ResourceFork`. The latter exposes forks up to 64 KiB.

Writable mounts use big writes and the kernel page cache for shared mappings.
Writeback caching is disabled. A write does not normally synchronize the
volume. The first change persists the in-use flag, and allocation pressure may
publish pending changes to reclaim blocks. File and directory `fsync` synchronize
pending changes. Closing a file reports a prior I/O failure through FUSE's
`flush` operation. The single request loop also synchronizes pending changes on
a timer five seconds after the first unpublished change. It serializes
requests, timer flushes and shutdown through the session mutex. Slow backing
I/O can delay a flush's completion.

Unmounting or sending SIGTERM, SIGINT, or SIGHUP closes the volume and publishes
its clean header if all writes succeed. After an image I/O failure, reads can
continue where the image is readable and further writes fail. A failure during
close or an abrupt stop can leave the volume in use. See the interruption
limits below.

### Accessing resource forks

Read-only MFS, ProDOS, HFS, HFS+, and HFSX mounts expose Finder information as `com.apple.FinderInfo` and resource forks up to 64 KiB as `com.apple.ResourceFork`. To read a resource fork directly, open the literal path `/original/filename#..namedfork#rsrc`. The Linux build lists these paths in their directory; a mount made under Darling does not, as a directory listing on macOS does not name forks.

For resource forks larger than 64 KiB, Darling's guest `getxattr()` can read an on-demand AppleDouble companion at `/original/._filename`. This requires Darling's AppleDouble xattr fallback. If that path already belongs to a catalog entry or exceeds the filesystem's filename limit, use the literal resource fork path.

### Reusability

Some people have had success with using darling-dmg as a library for their own use.


## Writing HFS+ and HFSX images from the library

Use `WritableStore::create` to create a raw file, sparse image, or sparse bundle. Pass
it to `writePartitionMap` to get the byte range of a single HFS+ partition in a
GPT or Apple Partition Map, or choose the entire disk. Pass the range to
`HFSWriteVolume::format`. Format takes a UTF-8 volume name and defaults to
case-insensitive HFS+ with 4096-byte allocation blocks. Request a case-sensitive
volume to create HFSX. All formatted volumes are unjournaled. The tested
volume sizes run from 1 MiB to 2 TiB. The block store allocates backing space
as data is written.

Use `HFSWriteVolume::open` to open an existing image for writing. The API
provides directory and file operations, symlinks, file hard links, reads and
writes for both forks, file metadata, extended attributes, and free space
queries. Paths are absolute and use a colon to represent an on-disk slash.
Callers resolve symlinks in path traversal and enforce access using the
calling process's credentials. Names can use up to 255 UTF-16 units after
decomposition. HFS+ case-insensitive comparison uses an approximation of
TN1150's historical folding table. HFSX uses binary key order.

A second writer gets `EBUSY`. The library also refuses journaled, locked,
inconsistent, and uncleanly unmounted volumes with `EROFS`. The
`lastMountedVersion` code `dDMG` identifies volumes written by this library. Any
other code there means that another system wrote last, and the library refuses the
volume with `EROFS`. `StorageError::code().value()`
gives the POSIX error number.

File gaps read as zeros and consume HFS+ allocation blocks. Extended
attributes up to 3500 bytes are inline. Larger attributes use attribute forks,
with a 1 MiB limit through the xattr API. Finder information and resource
forks use their catalog fields. The fork I/O API can access larger resource
forks. Catalog, extents overflow, and attributes trees are each limited to
256 MiB and 1,048,576 leaf records.

Format allocates contiguous space for all four special files. Metadata grows
in clumps and is updated in place. The extents overflow file can use up to
eight extents, since it must be located without consulting itself. The catalog
and attributes files can use overflow extent records. A free-run index built
from the allocation bitmap finds space for individual allocations. Blocks
and tree nodes freed since the last flush are held until publication.

Call `close()` explicitly to report write and sync errors. Before the first
mutation, the writer persists the primary header's in-use flag. Flush writes
file data and newly allocated nodes before changing reachable tree nodes. It
writes modified nodes and bitmap blocks, then publishes the primary header.
When a special fork grows, a dirty header publishes the new geometry before
an existing node can point beyond the old fork end. The alternate header is
updated for special-file layout changes and at close.

An interruption can leave a partly updated tree, allocation map, or pair of
volume headers. A file or directory changed since the preceding flush may be
missing or partially updated. In-place file writes can leave partial file
data. The volume stays marked as in use and can only be read from then on. To
write again, copy its files to a new image, for instance with
`hdiutil create -srcfolder`.

Sparse images default to 1 MiB bands and store the virtual size as a 64-bit
sector count. The first index has 1008 entries and each continuation has 1010.
The reader accepts bands in any order and limits the index to 65,536
continuations and about four million populated bands. Sparse bundles use
`Info.plist`, `Info.bckup`, `token`, and hexadecimal names in `bands`.
Both formats support growth and keep writes of zeros to absent bands sparse.
The image command library can package these volumes as writable, read-only
or zlib-compressed UDIF images.

Build tests with `-DWITH_DMG_TESTS=ON`. The writer suite uses `fsck.hfsplus`
if it is available on PATH or supplied via `-DDMG_FSCK_HFSPLUS=/path/to/fsck.hfsplus`.
`-DDMG_LONG_WRITE_TESTS=ON` adds the large-volume fill, Unicode ordering,
reproducer matrix, fragmented metadata, and performance tests, and increases
the number of fixed seeds and operations.


On a Linux host with FUSE access, the optional mount test uses ordinary file
tools, Python 3, and a raw image made by the test image maker. It skips if FUSE
is unavailable.

```sh
test/test-fuse-write.sh build/darling-dmg build/FuseWriteImage
```


## hdiutil in Darling

```sh
hdiutil create -size 64m -fs HFS+ -volname Example image
hdiutil create -srcfolder Folder -fs HFSX archive
hdiutil create -size 128m -type SPARSEBUNDLE -layout NONE bundle
hdiutil attach -mountpoint /Volumes/Example image.dmg
hdiutil detach /Volumes/Example
hdiutil convert archive.dmg -format UDRW -o writable
```

`create` accepts `-size` in 512-byte sectors or with the suffixes
`b`, `k`, `m`, `g`, `t`, `p`, and `e`. It also accepts
`-megabytes` and `-sectors`. It creates unjournaled HFS+ and
case-sensitive HFS+ or HFSX. The available layouts are `NONE` for a bare
volume, `SPUD` for an Apple Partition Map, and `GPTSPUD` for GPT.
The default file system is HFS+, where current macOS versions use APFS.
Without a source folder the image is UDRW, a plain disk. `SPARSE` creates a
sparse image and `SPARSEBUNDLE` creates a sparse bundle. With `-srcfolder`
the default is UDZO, and `-format` selects another format.

Folder import includes the contents, hard links, symlinks, modes,
ownership, timestamps, extended attributes, Finder information, and
resource forks. Creation times are used when the source reports them.
When no size is supplied, the importer estimates the space required for the
files, attributes, and filesystem metadata. Special source files such as
devices and FIFOs are refused. The writer supports up to 1 MiB per general
extended attribute. Larger resource forks can be streamed on Darwin
through its resource-fork attribute interface.

`create` and `convert` also accept `-ov`, `-plist`, `-quiet`, and
`-verbose`. Without `-ov`, an existing destination causes an error.
Failed creation or conversion discards the staged new image. `create -attach`
attaches the image after publication. `convert` accepts `UDRW`, `UDRO`,
`UDZO`, `UDSP`, and `UDSB`. Resize is outside this implementation.

`attach` tries a writable mount on eligible images produced by the writer.
`-readonly` requests a read-only mount and `-readwrite` reports the reason
if the image can only be mounted read-only. The mount point, browsing, and
plist options use the existing attach path. `detach` waits for a writable
mount to release its image lock and verifies its clean volume headers. With
`-force` it waits a few seconds only, as files which are still open keep the
volume in use until they are closed.

BSD flags set in the guest are kept in the catalog, except `UF_HIDDEN` and
`UF_COMPRESSED`. The ownership recorded in the volume applies on a writable
mount, where macOS ignores it by default.

With `-DWITH_DMG_TESTS=ON`, the Linux suite exercises the image command
library without a guest or kernel mount. `-DDMG_LONG_WRITE_TESTS=ON` also
registers the full 25-direction conversion matrix. For the real Linux mount
test, a third argument can name a runner that executes its arguments as a
different, non-root user. This part requires the host's FUSE `allow_other`
support. The script checks access denial on a private file and reads
through the same mount after the owner makes the file public.
