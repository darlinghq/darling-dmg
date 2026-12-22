#include "HFSZlibReader.h"
#include <cstring>
#include <stdexcept>
#include <algorithm>
#include "exceptions.h"
#include "be.h"

// HFS+ compresses data in 64KB blocks
static const unsigned int RUN_LENGTH = 64*1024;

// Compressed data is read from the parent reader in pieces of this size
static const uint32_t INPUT_BUFFER_SIZE = 64*1024;

// Enough for a file of 64 GB; the count comes from the image and sizes an allocation
static const uint32_t MAX_RUNS = 1024*1024;

HFSZlibReader::HFSZlibReader(std::shared_ptr<Reader> parent, uint64_t uncompressedSize, bool singleRun)
: m_reader(parent), m_uncompressedSize(uncompressedSize)
{
	// read the compression table (little endian)
	// uint32_t numEntries
	// uint32_t offsets[(num_entries+1)*2] (offset, length)
	//
	// Each offset points to the start of a 64 KB block
	
	if (!singleRun)
	{
		uint32_t numEntries;

		if (m_reader->read(&numEntries, sizeof(numEntries), 0) != sizeof(numEntries))
			throw io_error("Short read of compression map");
		
		numEntries = le(numEntries);
		// Every 64 KB of the file is looked up in this table, so it has to cover the whole size.
		if (numEntries > MAX_RUNS || uncompressedSize > uint64_t(numEntries) * RUN_LENGTH)
			throw io_error("Compression map does not match the file size");
		std::vector<uint32_t> entries((numEntries+1) * 2);
		
		if (m_reader->read(entries.data(), sizeof(uint32_t) * entries.size(), sizeof(numEntries)) != int32_t(sizeof(uint32_t) * entries.size()))
			throw io_error("Short read of compression map entries");
		
		for (size_t i = 0; i < numEntries+1; i++)
			m_offsets.push_back(std::make_pair(le(entries[i*2]), le(entries[i*2+1])));
	}
	else
	{
		// This branch is only used for zlib data stored within extended attributes.
		// In this case, the reader here is a MemoryReader with a small amount of data,
		// thus it is OK to cast the length to uint32_t.
		// It is a single run, so it holds at most one run's worth of the file.
		if (uncompressedSize > RUN_LENGTH)
			throw io_error("Inline compressed data for more than one run");
		m_offsets.push_back(std::pair<uint32_t,uint32_t>(0, m_reader->length()));
	}
	
	zlibInit();
}

HFSZlibReader::~HFSZlibReader()
{
	zlibExit();
}

void HFSZlibReader::adviseOptimalBlock(uint64_t offset, uint64_t& blockStart, uint64_t& blockEnd)
{
	blockStart = offset & ~uint64_t(RUN_LENGTH-1);
	blockEnd = std::min(blockStart + RUN_LENGTH, length());
}

void HFSZlibReader::zlibInit()
{
	memset(&m_strm, 0, sizeof(m_strm));
	if (inflateInit(&m_strm) != Z_OK)
		throw std::bad_alloc();
}

void HFSZlibReader::zlibExit()
{
	inflateEnd(&m_strm);
	m_inputPos = 0;
	m_lastEnd = 0;
}

// Returns the compressed data of a run from m_inputPos on, as much of it as is buffered (at most the rest of the run).
// The buffer keeps what was read, because decompressing a run takes several calls, each of which continues where
// the previous one stopped.
const uint8_t* HFSZlibReader::compressedInput(int runIndex, uint32_t& available)
{
	const uint64_t runLength = m_offsets[runIndex].second;
	const uint64_t remaining = runLength > m_inputPos ? runLength - m_inputPos : 0;

	if (m_inputBufferRun != runIndex || m_inputPos < m_inputBufferStart || m_inputPos >= m_inputBufferStart + m_inputBuffer.size())
	{
		const uint32_t toRead = std::min<uint64_t>(remaining, INPUT_BUFFER_SIZE);
		int32_t rd = 0;

		m_inputBuffer.resize(toRead);
		if (toRead > 0)
			rd = std::max<int32_t>(0, m_reader->read(m_inputBuffer.data(), toRead, m_inputPos + m_offsets[runIndex].first));
		m_inputBuffer.resize(rd);
		m_inputBufferRun = runIndex;
		m_inputBufferStart = m_inputPos;
	}

	// The buffer starts at m_inputPos or covers it, unless the read failed
	const uint64_t bufferOffset = m_inputPos - m_inputBufferStart;
	if (bufferOffset >= m_inputBuffer.size())
	{
		available = 0;
		return nullptr;
	}
	available = std::min<uint64_t>(remaining, m_inputBuffer.size() - bufferOffset);
	return &m_inputBuffer[bufferOffset];
}

int32_t HFSZlibReader::readRun(int runIndex, void* buf, int32_t count, uint64_t offset)
{
	// The table comes from the image. A block is at most one run, stored or deflated, and lies inside the data.
	const uint64_t runStart = m_offsets[runIndex].first, runLength = m_offsets[runIndex].second;
	if (runLength > compressBound(RUN_LENGTH) || runStart + runLength > m_reader->length())
		throw io_error("Compressed block outside its data");

	// We're in a different run or we're skipping back in the run, so we can't resume anything
	if (runIndex != m_lastRun || offset < m_lastEnd)
	{
		zlibExit();
		zlibInit();
		m_lastEnd = 0;
		m_inputPos = 0;
		m_lastUncompressed = false;
	}
	
	// We're skipping forward in the current run. Waste decompress the data in between.
	if (m_lastEnd < offset)
	{
		char waste[16*1024];
		
		while (m_lastEnd < offset)
		{
			int thistime = std::min<uint64_t>(sizeof(waste), offset - m_lastEnd);
			if (readRun(runIndex, waste, thistime, m_lastEnd) <= 0)
				throw io_error("Compressed data ends early");
		}
	}
	
	// Decompress
	int32_t done = 0;
	
	while (done < count)
	{
		int status, thistime;
		uint32_t available = 0;
		const uint8_t* input = nullptr;
		
		thistime = count - done;
  
		if (!m_lastUncompressed)
			input = compressedInput(runIndex, available);
		
		// Special handling for uncompressed blocks
		if (m_lastUncompressed || (done == 0 && available > 0 && m_inputPos==0 && (input[0] & 0xf) == 0xf))
		{
			if (!m_lastUncompressed)
				m_inputPos++;
			
			count = std::min<uint64_t>(count, runLength > offset + 1 ? runLength - offset - 1 : 0);
			int32_t read = m_reader->read(buf, count, m_inputPos + m_offsets[runIndex].first);
			m_inputPos += read;
			
			m_lastEnd += read;
			m_lastUncompressed = true;
			m_lastRun = runIndex;
			return read;
		}
		
		m_strm.next_in = const_cast<Bytef*>(input);
		m_strm.next_out = ((Bytef*) buf) + done;
		m_strm.avail_in = available;
		m_strm.avail_out = thistime;
		
		status = inflate(&m_strm, Z_SYNC_FLUSH);
		
		// A preset dictionary is never supplied, so asking for one again would loop.
		if (status < 0 || status == Z_NEED_DICT)
			throw io_error("Inflate error");
		
		done += thistime - m_strm.avail_out;
		m_inputPos += available - m_strm.avail_in;
		
		if (status == Z_STREAM_END)
			break;
	}
	
	m_lastEnd += done;
	m_lastRun = runIndex;
	
	return done;
}


int32_t HFSZlibReader::read(void* buf, int32_t count, uint64_t offset)
{
	int32_t done = 0;
	
	// Compare before subtracting: past the end, the difference would turn into a large count.
	if (count <= 0 || offset >= m_uncompressedSize)
		return 0;
	count = std::min<uint64_t>(count, m_uncompressedSize - offset);
	
	while (done < count)
	{
		uint64_t runOffset = 0;
		uint32_t thisTime, read;
		const int runIndex = (offset+done) / RUN_LENGTH;
		
		// runOffset only relevant in first run
		if (done == 0)
			runOffset = offset % RUN_LENGTH;
		
		thisTime = std::min<uint32_t>(RUN_LENGTH, count-done);
		read = readRun(runIndex, static_cast<char*>(buf) + done, thisTime, runOffset);
		
		if (read != thisTime)
			throw io_error("Short read from readRun");
		
		done += read;
	}
	
	return done;
}

uint64_t HFSZlibReader::length()
{
	return m_uncompressedSize;
}
