# darling-dmg

This project allows ordinary users to directly mount OS X disk images under Linux via FUSE. darling-dmg is part of Darling - http://www.darlinghq.org

Without darling-dmg, the only way to do this would be to manually extract the DMG file, become root and mount the HFS+ filesystem as root. This is slow, wasteful and may even crash your system. The project's author has seen the Linux HFS+ implementation cause kernel crashes.

## Supported file types

* DMG (UDIF) files containing an Apple Disk Image.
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

Writing, DOS 3.3 file systems, Pascal file systems, and 2IMG nibble data are not supported. Access is read-only.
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

### Accessing resource forks

MFS, ProDOS, HFS, HFS+, and HFSX mounts expose Finder information as `com.apple.FinderInfo` and resource forks up to 64 KiB as `com.apple.ResourceFork`. To read a resource fork directly, open the literal path `/original/filename#..namedfork#rsrc`. The Linux build lists these paths in their directory; a mount made under Darling does not, as a directory listing on macOS does not name forks.

For resource forks larger than 64 KiB, Darling's guest `getxattr()` can read an on-demand AppleDouble companion at `/original/._filename`. This requires Darling's AppleDouble xattr fallback. If that path already belongs to a catalog entry or exceeds the filesystem's filename limit, use the literal resource fork path.

### Reusability

Some people have had success with using darling-dmg as a library for their own use.

