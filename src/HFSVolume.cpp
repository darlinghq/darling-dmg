#include "HFSVolume.h"
#include <cstring>
#include <stdexcept>
#include "be.h"
#include "HFSFork.h"
#include "HFSCatalogBTree.h"
#include "HFSExtentsOverflowBTree.h"
#include "HFSAttributeBTree.h"
#include "SubReader.h"
#include "exceptions.h"

HFSVolume::HFSVolume(std::shared_ptr<Reader> reader)
: m_reader(reader), m_embeddedReader(nullptr),
  m_fileZone(6400), m_btreeZone(6400)
{
	static_assert(sizeof(HFSPlusVolumeHeader) >= sizeof(HFSMasterDirectoryBlock), "Bad read is about to happen");
	
	if (m_reader->read(&m_header, sizeof(m_header), 1024) != sizeof(m_header))
		throw io_error("Cannot read volume header");
	
	if (be(m_header.signature) == HFS_SIGNATURE)
	{
		HFSMasterDirectoryBlock block;
		std::memcpy(&block, &m_header, sizeof(block));
		processEmbeddedHFSPlus(block);
	}
	
	if (be(m_header.signature) != HFSP_SIGNATURE && be(m_header.signature) != HFSX_SIGNATURE)
		throw io_error("Invalid HFS+/HFSX signature");

	// TN1150. Fork readers use the allocation block size as their divisor.
	const uint32_t blockSize = be(m_header.blockSize);
	if (blockSize < 512 || (blockSize & (blockSize - 1)))
		throw io_error("Invalid HFS+ allocation block size");

	std::shared_ptr<HFSFork> fork (new HFSFork(this, m_header.extentsFile));
	m_overflowExtents.reset(new HFSExtentsOverflowBTree(fork, &m_btreeZone));
	
	if (m_header.attributesFile.logicalSize != 0)
	{
		fork.reset(new HFSFork(this, m_header.attributesFile, kHFSAttributesFileID));
		m_attributes.reset(new HFSAttributeBTree(fork, &m_btreeZone, this));
	}
}

HFSVolume::~HFSVolume() = default;

void HFSVolume::processEmbeddedHFSPlus(const HFSMasterDirectoryBlock& block)
{
	uint32_t blockSize = be(block.drAlBlkSiz);
	uint64_t offset, length;

	if (be(block.drEmbedSigWord) != HFSP_SIGNATURE && be(block.drEmbedSigWord) != HFSX_SIGNATURE)
		throw function_not_implemented_error("Original HFS is not supported");

	const uint32_t firstBlock = be(block.drEmbedExtent.startBlock);
	const uint32_t blocks = be(block.drEmbedExtent.blockCount);
	const uint32_t totalBlocks = be(block.drNmAlBlks);
	if (!blockSize || blockSize % 512 != 0 || firstBlock + blocks > totalBlocks)
		throw io_error("Invalid HFS wrapper extent");

	offset = uint64_t(blockSize) * firstBlock + 512ULL * be(block.drAlBlSt);
	length = uint64_t(blockSize) * blocks;
	const uint64_t imageLength = m_reader->length();
	if (length < 1024 + sizeof(m_header) || offset > imageLength || length > imageLength - offset)
		throw io_error("HFS wrapper extent is outside the volume");
	
#ifdef DEBUG
	std::cout << "HFS+ partition is embedded at offset: " << offset << ", length: " << length << std::endl;
#endif
	
	m_embeddedReader.reset(new SubReader(m_reader, offset, length));
	m_reader = m_embeddedReader;
	
	if (m_reader->read(&m_header, sizeof(m_header), 1024) != sizeof(m_header))
		throw io_error("Cannot read embedded HFS+/HFSX volume header");
}

bool HFSVolume::isHFSPlus(std::shared_ptr<Reader> reader)
{
	HFSPlusVolumeHeader header;
	if (reader->read(&header, sizeof(header), 1024) != sizeof(header))
		return false;
	
	if (be(header.signature) == HFS_SIGNATURE)
	{
		HFSMasterDirectoryBlock block;
		std::memcpy(&block, &header, sizeof(block));
		return be(block.drEmbedSigWord) == HFSP_SIGNATURE || be(block.drEmbedSigWord) == HFSX_SIGNATURE;
	}
	
	return be(header.signature) == HFSP_SIGNATURE || be(header.signature) == HFSX_SIGNATURE;
}

void HFSVolume::itemCounts(uint32_t& files, uint32_t& folders) const
{
	files = be(m_header.fileCount);
	folders = be(m_header.folderCount);
}

uint32_t HFSVolume::lastMountedVersion() const
{
	return be(m_header.lastMountedVersion);
}

uint32_t HFSVolume::blockSize() const
{
	return be(m_header.blockSize);
}

bool HFSVolume::isHFSX() const
{
	return be(m_header.signature) == HFSX_SIGNATURE;
}

void HFSVolume::usage(uint64_t& totalBytes, uint64_t& freeBytes) const
{
	totalBytes = uint64_t(be(m_header.blockSize)) * be(m_header.totalBlocks);
	freeBytes = uint64_t(be(m_header.blockSize)) * be(m_header.freeBlocks);
}

HFSCatalogBTree* HFSVolume::rootCatalogTree()
{
	std::shared_ptr<HFSFork> fork (new HFSFork(this, m_header.catalogFile, kHFSCatalogFileID));
	HFSCatalogBTree* btree = new HFSCatalogBTree(fork, this, &m_btreeZone);
	
	return btree;
}

std::string HFSVolume::volumeName()
{
	std::unique_ptr<HFSCatalogBTree> catalog(rootCatalogTree());
	return catalog->volumeName();
}
