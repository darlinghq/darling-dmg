#ifndef DMGDECOMPRESSOR_H
#define DMGDECOMPRESSOR_H
#include <stdint.h>
#include "dmg.h"
#include "Reader.h"
#include <memory>

class DMGDecompressor
{
protected:
	// Compressed data is read from the image in pieces of this size, so that a run does not take a read per few KB
	static const uint32_t DEFAULT_INPUT_BUFFER_SIZE = 64*1024;

	// inputBufferSize is the most that readSome() reads at once
	DMGDecompressor(std::shared_ptr<Reader> reader, uint32_t inputBufferSize = DEFAULT_INPUT_BUFFER_SIZE);
	int readSome(char** ptr);
	// Reads the next count bytes of input in full, and counts them as processed
	void readExactly(void* buf, uint64_t count);
	void processed(int bytes);
	uint64_t readerLength() const { return m_reader->length(); }
public:
	virtual ~DMGDecompressor() {}
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) = 0;
	
	static DMGDecompressor* create(RunType runType, std::shared_ptr<Reader> reader);
private:
	std::shared_ptr<Reader> m_reader;
	uint32_t m_pos;
	uint32_t m_bufSize;
	std::unique_ptr<char[]> m_buf;
};

#endif
