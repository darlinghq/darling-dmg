/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Lubos Dolezel */
/*
 * What a floppy recorded track by track (a MOOF image) holds, for an emulated floppy drive.
 *
 * This is Darling's own private interface. While such an image is attached, the root of its volume answers getxattr
 * for the two attributes below. They are not listed, so nothing that copies files copies them, and no other image has
 * them. The answers are what is on the disk: nothing is corrected, left out or put in order.
 *
 * All integers are big-endian.
 */
#ifndef DARLING_DMG_FLOPPY_TRACKS_H
#define DARLING_DMG_FLOPPY_TRACKS_H

/* The disk: DARLING_FLOPPY_DISK_SIZE bytes. */
#define DARLING_FLOPPY_DISK_XATTR "org.darlinghq.floppy.disk"
/* One side of one cylinder; printf arguments: cylinder and side, both from 0. ENODATA outside the disk. */
#define DARLING_FLOPPY_TRACK_XATTR_FORMAT "org.darlinghq.floppy.track.%u.%u"

enum {
	/* The disk */
	DARLING_FLOPPY_DISK_VERSION = 0,     /* byte: DARLING_FLOPPY_VERSION */
	DARLING_FLOPPY_DISK_ENCODING = 1,    /* byte: DARLING_FLOPPY_GCR or DARLING_FLOPPY_MFM */
	DARLING_FLOPPY_DISK_CYLINDERS = 2,   /* byte */
	DARLING_FLOPPY_DISK_SIDES = 3,       /* byte */
	DARLING_FLOPPY_DISK_PROTECTED = 4,   /* byte: 1 if the original disk was write protected */
	DARLING_FLOPPY_DISK_SIZE = 8,        /* the rest is zero */

	DARLING_FLOPPY_VERSION = 1,
	DARLING_FLOPPY_GCR = 0,
	DARLING_FLOPPY_MFM = 1,

	/* The track: this header, then its fields in the order in which they pass the head. EIO if it would be longer than
	 * DARLING_FLOPPY_TRACK_MAXIMUM, which no track of a real disk is. */
	DARLING_FLOPPY_TRACK_CELLS = 0,      /* long: length of the revolution in bit cells; 0: nothing is recorded */
	DARLING_FLOPPY_TRACK_COUNT = 4,      /* word: number of entries */
	DARLING_FLOPPY_TRACK_HEADER = 6,
	DARLING_FLOPPY_TRACK_MAXIMUM = 65536,

	/* One entry: an address field and the data field after it, or a data field that no address field introduces */
	DARLING_FLOPPY_SECTOR_POSITION = 0,  /* long: cell in which it starts */
	DARLING_FLOPPY_SECTOR_FLAGS = 4,     /* byte: DARLING_FLOPPY_HAS_... and ..._GOOD */
	DARLING_FLOPPY_SECTOR_TRACK = 5,     /* byte: cylinder, side and number as the address field says */
	DARLING_FLOPPY_SECTOR_SIDE = 6,      /* byte */
	DARLING_FLOPPY_SECTOR_NUMBER = 7,    /* byte: from 0 (GCR) or 1 (MFM) */
	DARLING_FLOPPY_SECTOR_FORMAT = 8,    /* byte: GCR format byte, 0 for MFM */
	DARLING_FLOPPY_SECTOR_MARK = 9,      /* byte: data mark, 0 without a data field */
	DARLING_FLOPPY_SECTOR_TAGS = 10,     /* 12 bytes: GCR tags, 0 for MFM */
	DARLING_FLOPPY_SECTOR_LENGTH = 22,   /* word: bytes of data that follow; 0 if they could not be decoded */
	DARLING_FLOPPY_SECTOR_DATA = 24,

	DARLING_FLOPPY_HAS_ADDRESS = 0x01,
	DARLING_FLOPPY_ADDRESS_ENCODING_GOOD = 0x02,
	DARLING_FLOPPY_ADDRESS_CHECKSUM_GOOD = 0x04,
	DARLING_FLOPPY_ADDRESS_END_GOOD = 0x08,  /* the end mark (bit slip bytes); always set for MFM, which has none */
	DARLING_FLOPPY_HAS_DATA = 0x10,
	DARLING_FLOPPY_DATA_ENCODING_GOOD = 0x20,
	DARLING_FLOPPY_DATA_CHECKSUM_GOOD = 0x40,
	DARLING_FLOPPY_DATA_END_GOOD = 0x80,
};

#endif
