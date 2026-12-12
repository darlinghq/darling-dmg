#!/usr/bin/env python3
"""Regenerate the two checked-in classic HFS fixtures with Debian hfsutils."""

import binascii
import gzip
import os
from pathlib import Path
import struct
import subprocess
import tempfile

SECTOR = 512
EPOCH_DELTA = 2082844800
FIXED_DATE = EPOCH_DELTA + 946684800
CLASSIC_DATE = EPOCH_DELTA - 86400
MDB = 2 * SECTOR


def u16(buffer, offset):
    return struct.unpack_from(">H", buffer, offset)[0]


def u32(buffer, offset):
    return struct.unpack_from(">I", buffer, offset)[0]


def macbinary(name, data, resource, finder=b"TESTdHFS"):
    header = bytearray(128)
    header[1] = len(name)
    header[2:2 + len(name)] = name
    header[65:73] = finder
    struct.pack_into(">IIII", header, 83, len(data), len(resource), FIXED_DATE, FIXED_DATE)
    header[122:124] = b"\x81\x81"
    struct.pack_into(">H", header, 124, binascii.crc_hqx(header[:124], 0))
    return bytes(header) + data + bytes(-len(data) % 128) + resource + bytes(-len(resource) % 128)


def catalog_files(image):
    block_size = u32(image, MDB + 20)
    base = u16(image, MDB + 28) * SECTOR
    # hformat leaves the small seed catalog in one extent.
    start, count = struct.unpack_from(">HH", image, MDB + 150)
    assert count * block_size >= u32(image, MDB + 146)
    tree = base + start * block_size
    node = u32(image, tree + 24)
    while node:
        offset = tree + node * SECTOR
        for record in range(u16(image, offset + 10)):
            key = offset + u16(image, offset + SECTOR - 2 * (record + 1))
            payload = key + ((image[key] + 2) & ~1)
            name = bytes(image[key + 7:key + 7 + image[key + 6]])
            yield image[payload], name, payload
        node = u32(image, offset)


def pattern(length, first):
    return bytes(first + i // SECTOR for i in range(length))


def make_seed(directory):
    def command(*args, input=None, check=True):
        return subprocess.run(args, cwd=directory, input=input, capture_output=True,
                              env={**os.environ, "HOME": str(directory), "TZ": "UTC"},
                              check=check)

    image_path = directory / "seed"
    with image_path.open("wb") as file:
        file.truncate(800 * 1024)
    command("hformat", "-l", "ClassicFixture", "seed")
    command("hmkdir", ":Nested")
    command("hcopy", "-m", "-", ":Nested:Caf\x8e".encode("latin-1"),
            input=macbinary(b"Caf\x8e", b"Classic data\n", b"Classic resource\n"))
    command("hcopy", "-m", "-", ":Nested:Cafe",
            input=macbinary(b"Cafe", b"Plain spelling\n", b"", bytes(8)))
    command("hcopy", "-r", "-", ":Nested:gr\x8fve".encode("latin-1"), input=b"Grave accent\n")
    command("hcopy", "-r", "-", ":Nested:ÂName".encode("mac_roman"), input=b"")
    command("hcopy", "-r", "-", ":Nested:White Space", input=b"")
    command("hcopy", "-r", "-", ":Nested:With/Slash", input=b"Slash\n")
    command("hcopy", "-r", "-", ":Nested:Zero", input=b"")
    command("hcopy", "-m", "-", ":Nested:ResourceOnly",
            input=macbinary(b"ResourceOnly", b"", b"Only a resource\n"))
    command("hcopy", "-m", "-", ":Nested:Large",
            input=macbinary(b"Large", b"", b"L" * 65537))
    command("hcopy", "-m", "-", ":Nested:Collision",
            input=macbinary(b"Collision", b"", b"Hidden by the real name\n"))
    command("hcopy", "-r", "-", ":Nested:Collision#..namedfork#rsrc", input=b"Real filename\n")
    command("hcopy", "-m", "-", ":Nested:Fragmented",
            input=macbinary(b"Fragmented", pattern(1901, 0x31), pattern(2003, 0x51)))

    assert command("hcopy", "-r", b":NESTED:CAF\x83", "-").stdout == b"Classic data\n"
    exported = command("hcopy", "-m", b":Nested:Caf\x8e", "-").stdout
    assert exported[65:73] == b"TESTdHFS"
    assert exported[128:141] == b"Classic data\n"
    assert exported[256:273] == b"Classic resource\n"
    assert command("hcopy", "-r", b":Nested:GR\xe9VE", "-", check=False).returncode != 0
    assert command("hcopy", "-r", ":Nested:âName".encode("mac_roman"), "-", check=False).returncode != 0
    command("hcopy", "-r", ":Nested:White\u00a0Space".encode("mac_roman"), "-")
    command("humount")

    image = bytearray(image_path.read_bytes())
    for mdb in (MDB, len(image) - 2 * SECTOR):
        struct.pack_into(">II", image, mdb + 2, FIXED_DATE, FIXED_DATE)
    for record_type, name, payload in list(catalog_files(image)):
        if record_type == 1:
            struct.pack_into(">II", image, payload + 10, FIXED_DATE, FIXED_DATE)
            if name == b"Nested":
                image[payload + 22] = 0x12
                image[payload + 38] = 0x34
        if record_type == 2:
            modified = CLASSIC_DATE if name == b"Caf\x8e" else FIXED_DATE
            if name == b"Zero":
                modified = 0
            struct.pack_into(">II", image, payload + 44, FIXED_DATE, modified)
    # hfsutils can leave old records (including wall-clock dates) in split-node slack.
    base = u16(image, MDB + 28) * SECTOR
    catalog = base + u16(image, MDB + 150) * SECTOR
    for offset in range(catalog + SECTOR, catalog + u32(image, MDB + 146), SECTOR):
        records = u16(image, offset + 10)
        if records:
            table = offset + SECTOR - 2 * (records + 1)
            free_space = offset + u16(image, table)
            image[free_space:table] = bytes(table - free_space)
    return image


def fragment(image):
    block_size = u32(image, MDB + 20)
    assert block_size == SECTOR
    allocation_base = u16(image, MDB + 28) * SECTOR
    bitmap = u16(image, MDB + 14) * SECTOR
    total = u16(image, MDB + 18)

    def range_bytes(start, blocks):
        begin = allocation_base + start * block_size
        return slice(begin, begin + blocks * block_size)

    def allocated(block):
        return bool(image[bitmap + block // 8] & (0x80 >> (block % 8)))

    def set_allocated(block, value):
        index = bitmap + block // 8
        mask = 0x80 >> (block % 8)
        image[index] = image[index] | mask if value else image[index] & ~mask

    def move_fork(old, new):
        old_start, old_count = old
        data = bytes(image[range_bytes(old_start, old_count)])
        assert len(data) == sum(count * block_size for _, count in new)
        image[range_bytes(old_start, old_count)] = bytes(len(data))
        for block in range(old_start, old_start + old_count):
            set_allocated(block, False)
        offset = 0
        for start, count in new:
            for block in range(start, start + count):
                assert not allocated(block)
                set_allocated(block, True)
            end = offset + block_size * count
            image[range_bytes(start, count)] = data[offset:end]
            offset = end

    file = next(payload for kind, name, payload in catalog_files(image)
                if kind == 2 and name == b"Fragmented")
    cnid = u32(image, file + 20)
    overflow_records = []
    for fork, first_block, inline, destinations in (
        (0, 24, 74, (400, 402, 404, 406)),
        (0xFF, 34, 86, (410, 412, 414, 416)),
    ):
        extents = [(block, 1) for block in destinations]
        move_fork(struct.unpack_from(">HH", image, file + inline), extents)
        struct.pack_into(">H", image, file + first_block, extents[0][0])
        struct.pack_into(">6H", image, file + inline, *(x for record in extents[:3] for x in record))
        overflow_records.append(struct.pack(">BBIH6H", 7, fork, cnid, 3,
                                            extents[3][0], 1, 0, 0, 0, 0))

    old_catalog = struct.unpack_from(">HH", image, MDB + 150)
    assert old_catalog[1] > 4 and file >= range_bytes(old_catalog[0] + 3, 1).start
    catalog_extents = [(420, 1), (422, 1), (424, 1), (426, old_catalog[1] - 3)]
    move_fork(old_catalog, catalog_extents)
    overflow_records.insert(0, struct.pack(">BBIH6H", 7, 0, 4, 3,
                                           *catalog_extents[3], 0, 0, 0, 0))
    free = sum(not allocated(block) for block in range(total))
    for mdb in (MDB, len(image) - 2 * SECTOR):
        struct.pack_into(">H", image, mdb + 34, free)
        struct.pack_into(">6H", image, mdb + 150,
                         *(x for record in catalog_extents[:3] for x in record))

    overflow_header = allocation_base + u16(image, MDB + 134) * block_size
    header_record = overflow_header + u16(image, overflow_header + SECTOR - 2)
    map_record = overflow_header + u16(image, overflow_header + SECTOR - 6)
    assert u16(image, header_record) == 0
    struct.pack_into(">HIIII", image, header_record, 1, 1, len(overflow_records), 1, 1)
    struct.pack_into(">I", image, header_record + 26, u32(image, header_record + 26) - 1)
    image[map_record] |= 0x40
    leaf = overflow_header + SECTOR
    struct.pack_into(">IIbBHH", image, leaf, 0, 0, -1, 1, len(overflow_records), 0)
    offset = 14
    for index, record in enumerate(overflow_records):
        struct.pack_into(">H", image, leaf + SECTOR - 2 * (index + 1), offset)
        image[leaf + offset:leaf + offset + len(record)] = record
        offset += len(record)
    struct.pack_into(">H", image, leaf + SECTOR - 2 * (len(overflow_records) + 1), offset)
    return image


def main():
    directory = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as work:
        image = make_seed(Path(work))
    for name, data in (("classic-hfs", bytes(image)), ("classic-hfs-fragmented", fragment(image))):
        with (directory / f"{name}.img.gz").open("wb") as output:
            with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as compressed:
                compressed.write(data)


if __name__ == "__main__":
    main()
