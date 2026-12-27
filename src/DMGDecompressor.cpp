#include "DMGDecompressor.h"
#include <zlib.h>
#include <bzlib.h>
#include <lzma.h>
#ifdef COMPILE_WITH_LZFSE
	#include <lzfse.h>
#endif
#include "adc.h"
#include <cstring>
#include <memory>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include <iostream>
#include "exceptions.h"
#include <limits>

class DMGDecompressor_Zlib : public DMGDecompressor
{
public:
	DMGDecompressor_Zlib(std::shared_ptr<Reader> reader);
	~DMGDecompressor_Zlib();
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) override;
private:
	virtual int32_t decompress(void* output, int32_t count);
	z_stream m_strm;
};

class DMGDecompressor_Bzip2 : public DMGDecompressor
{
public:
	DMGDecompressor_Bzip2(std::shared_ptr<Reader> reader);
	~DMGDecompressor_Bzip2();
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) override;
private:
	virtual int32_t decompress(void* output, int32_t count);
	bz_stream m_strm;
};

// The run is a stream in the .xz format
class DMGDecompressor_LZMA : public DMGDecompressor
{
public:
	DMGDecompressor_LZMA(std::shared_ptr<Reader> reader);
	~DMGDecompressor_LZMA();
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) override;
private:
	lzma_stream m_strm = LZMA_STREAM_INIT;
};

class DMGDecompressor_ADC : public DMGDecompressor
{
public:
	// The ADC decoder is fed (and consumes) whatever it is given a piece at a time, so its input is kept at the former size
	DMGDecompressor_ADC(std::shared_ptr<Reader> reader) : DMGDecompressor(reader, 8*1024) {}
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) override;
};

class DMGDecompressor_LZFSE : public DMGDecompressor
{
public:
	DMGDecompressor_LZFSE(std::shared_ptr<Reader> reader) : DMGDecompressor(reader, 1) {} // reads its input itself
	virtual int32_t decompress(void* output, int32_t count, int64_t offset) override;
private:
	virtual int32_t decompress(void* output, int32_t outputBytes);
};

DMGDecompressor::DMGDecompressor(std::shared_ptr<Reader> reader, uint32_t inputBufferSize)
	: m_reader(reader), m_pos(0)
{
	// There is no use for a buffer larger than the compressed data
	m_bufSize = std::max<uint64_t>(1, std::min<uint64_t>(inputBufferSize, reader->length()));
	m_buf.reset(new char[m_bufSize]);
}

DMGDecompressor* DMGDecompressor::create(RunType runType, std::shared_ptr<Reader> reader)
{
	switch (runType)
	{
		case RunType::Zlib:
			return new DMGDecompressor_Zlib(reader);
		case RunType::Bzip2:
			return new DMGDecompressor_Bzip2(reader);
		case RunType::LZMA:
			return new DMGDecompressor_LZMA(reader);
		case RunType::ADC:
			return new DMGDecompressor_ADC(reader);
#ifdef COMPILE_WITH_LZFSE
		case RunType::LZFSE:
			return new DMGDecompressor_LZFSE(reader);
#endif
		default:
			return nullptr;
	}
}

int DMGDecompressor::readSome(char** ptr)
{
	*ptr = m_buf.get();
	int rd = m_reader->read(m_buf.get(), m_bufSize, m_pos);
	
	if (rd <= 0)
		throw io_error("DMGDecompressor cannot read from stream");
	
	return rd;
}

void DMGDecompressor::readExactly(void* buf, uint64_t count)
{
	uint64_t done = 0;

	while (done < count)
	{
		const int32_t thistime = std::min<uint64_t>(count - done, std::numeric_limits<int32_t>::max());
		const int32_t rd = m_reader->read(static_cast<char*>(buf) + done, thistime, m_pos + done);

		if (rd <= 0)
			throw io_error("DMGDecompressor cannot read from stream");
		done += rd;
	}
	processed(count);
}

void DMGDecompressor::processed(int bytes)
{
	m_pos += bytes;

#ifdef DEBUG
	//std::cout << "Processed: " << bytes << ", total: " << m_pos << std::endl;
#endif
}

DMGDecompressor_Zlib::DMGDecompressor_Zlib(std::shared_ptr<Reader> reader)
	: DMGDecompressor(reader)
{
	memset(&m_strm, 0, sizeof(m_strm));
	if (inflateInit(&m_strm) != Z_OK)
		throw std::bad_alloc();
}

DMGDecompressor_Zlib::~DMGDecompressor_Zlib()
{
	inflateEnd(&m_strm);
}

int32_t DMGDecompressor_Zlib::decompress(void* output, int32_t count)
{
	int status;
	char* input;
	int bytesRead;
	
#ifdef DEBUG
	//std::cout << "zlib: Asked to provide " << outputBytes << " bytes\n";
#endif

	m_strm.next_out = (uint8_t*) output;
	m_strm.avail_out = count;
	do
	{
		if (m_strm.avail_in == 0)
		{
			bytesRead = readSome(&input);
			if (bytesRead <= 0)
				throw io_error("Error reading zlib stream");
			processed(bytesRead);
			m_strm.next_in = (uint8_t*)input;
			m_strm.avail_in = (uint32_t)bytesRead;
		}
	
		status = inflate(&m_strm, Z_SYNC_FLUSH);
		
		if (status == Z_STREAM_END)
			return count - m_strm.avail_out;
		else if (status < 0)
			return status;
	}
	while (m_strm.avail_out > 0);

	return count;
}

int32_t DMGDecompressor_Zlib::decompress(void* output, int32_t count, int64_t offset)
{
	int32_t done = 0;
	
#ifdef DEBUG
	std::cout << "zlib: Asked to provide " << count << " bytes\n";
#endif

	while (offset > 0)
	{
		char waste[4096];
		int32_t to_read = std::min(int64_t(sizeof(waste)), offset);
		int32_t bytesDecompressed = decompress(waste, to_read);
		if (bytesDecompressed <= 0)
			return bytesDecompressed;
		offset -= bytesDecompressed;
	}
	int32_t bytesDecompressed = decompress((uint8_t*)output+done, count);
	return bytesDecompressed;
}

DMGDecompressor_Bzip2::DMGDecompressor_Bzip2(std::shared_ptr<Reader> reader)
	: DMGDecompressor(reader)
{
	memset(&m_strm, 0, sizeof(m_strm));
	if (BZ2_bzDecompressInit(&m_strm, 0, false) != Z_OK)
		throw std::bad_alloc();
}

DMGDecompressor_Bzip2::~DMGDecompressor_Bzip2()
{
	BZ2_bzDecompressEnd(&m_strm);
}

int32_t DMGDecompressor_Bzip2::decompress(void* output, int32_t count)
{
	int status;
	char* input;
	int bytesRead;
	
#ifdef DEBUG
	//std::cout << "bz2: Asked to provide " << outputBytes << " bytes\n";
#endif

	m_strm.next_out = (char*) output;
	m_strm.avail_out = count;
	do
	{
		if (m_strm.avail_in == 0)
		{
			bytesRead = readSome(&input);
			if (bytesRead <= 0)
				throw io_error("Error reading bz2 stream");
			processed(bytesRead);
			m_strm.next_in = input;
			m_strm.avail_in = (uint32_t)bytesRead;
		}
	
		status = BZ2_bzDecompress(&m_strm);

		if (status == BZ_STREAM_END)
			break;
		else if (status < 0)
			return status;
	}
	while (m_strm.avail_out > 0);

	return count;
}

int32_t DMGDecompressor_Bzip2::decompress(void* output, int32_t count, int64_t offset)
{
	int32_t done = 0;
	
#ifdef DEBUG
	//std::cout << "bz2: Asked to provide " << outputBytes << " bytes\n";
#endif

	while (offset > 0)
	{
		char waste[4096];
		int32_t to_read = std::min(int64_t(sizeof(waste)), offset);
		int32_t bytesDecompressed = decompress(waste, to_read);
		if (bytesDecompressed <= 0)
			return bytesDecompressed;
		offset -= bytesDecompressed;
	}
	int32_t bytesDecompressed = decompress((uint8_t*)output, count);
	return bytesDecompressed;
}

DMGDecompressor_LZMA::DMGDecompressor_LZMA(std::shared_ptr<Reader> reader)
	: DMGDecompressor(reader)
{
	if (lzma_stream_decoder(&m_strm, UINT64_MAX, 0) != LZMA_OK)
		throw std::bad_alloc();
}

DMGDecompressor_LZMA::~DMGDecompressor_LZMA()
{
	lzma_end(&m_strm);
}

int32_t DMGDecompressor_LZMA::decompress(void* output, int32_t count, int64_t offset)
{
	uint8_t waste[4096];
	int32_t done = 0;

	while (done < count)
	{
		const bool skipping = offset > 0;
		const size_t wanted = skipping ? std::min<int64_t>(sizeof(waste), offset) : count - done;

		m_strm.next_out = skipping ? waste : static_cast<uint8_t*>(output) + done;
		m_strm.avail_out = wanted;
		if (m_strm.avail_in == 0)
		{
			char* input;
			const int bytesRead = readSome(&input);
			processed(bytesRead);
			m_strm.next_in = reinterpret_cast<uint8_t*>(input);
			m_strm.avail_in = bytesRead;
		}

		const lzma_ret status = lzma_code(&m_strm, LZMA_RUN);
		if (status != LZMA_OK && status != LZMA_STREAM_END)
			throw io_error("Error decompressing LZMA stream");

		const size_t produced = wanted - m_strm.avail_out;
		if (skipping)
			offset -= produced;
		else
			done += produced;
		if (status == LZMA_STREAM_END)
			break;
	}
	return done;
}

int32_t DMGDecompressor_ADC::decompress(void* output, int32_t count, int64_t offset)
{
	if (offset < 0)
		throw io_error("offset < 0");

	int32_t countLeft = count;
	int nb_read;
	int32_t nb_input_char_used;
	char* inputBuffer;
	int restartIndex = 0;
	int bytes_written;

	uint8_t decrompressBuffer[0x20000 + 0x80]; // 2x maximum lookback + maximum size of a decompressed chunk

	while ( countLeft > 0 )
	{
		nb_read = readSome(&inputBuffer);

		nb_input_char_used = adc_decompress(nb_read, (uint8_t*)inputBuffer, sizeof(decrompressBuffer), (uint8_t* )&decrompressBuffer[0], restartIndex, &bytes_written);

		if (nb_input_char_used <= 0)
			throw io_error("Invalid ADC-compressed data");
		
		if ( bytes_written >= offset+countLeft) {
			memcpy(output, decrompressBuffer+offset, countLeft);
			countLeft = 0;
		}
		else if ( bytes_written >= 0x20000) {
			if (offset < 0x10000) {
				memcpy(output, decrompressBuffer+offset, 0x10000-offset);
				output = ((uint8_t*)output)+0x10000-offset;
				offset = 0;
				countLeft -= 0x10000-offset;
			}else{
				// to copy = 0
				offset -= 0x10000;
			}
			memmove(decrompressBuffer, decrompressBuffer+0x10000, bytes_written - 0x10000); // memory can overlap, so memmove in mandatory
			restartIndex = bytes_written - 0x10000;
		}else{
			restartIndex = bytes_written;
		}

		processed(nb_input_char_used);
	}
	return count;
}

#ifdef COMPILE_WITH_LZFSE

int32_t DMGDecompressor_LZFSE::decompress(void* output, int32_t outputBytes)
{
	// A LZFSE block is decoded from its whole compressed data, which is read in one go
	const uint64_t inputBytes = readerLength();
	std::unique_ptr<char[]> input(new char[inputBytes]);

	readExactly(input.get(), inputBytes);

	size_t out_size = lzfse_decode_buffer((uint8_t *)output, outputBytes, (const uint8_t *)input.get(), inputBytes, nullptr);

	if (out_size == 0)
		throw io_error("DMGDecompressor_LZFSE failed");

	return out_size;
}

int32_t DMGDecompressor_LZFSE::decompress(void* output, int32_t count, int64_t offset)
{
	if (offset < 0 || count < 0 || offset > std::numeric_limits<int32_t>::max() - count)
		throw io_error("Invalid LZFSE read range");
	if (count == 0)
		return 0;
	if (offset == 0)
		return decompress(output, count);

	// The buffer decoder starts at the beginning of the compressed run. Decode
	// the prefix and requested bytes together so the input is read only once.
	const auto end = static_cast<int32_t>(offset + count);
	std::unique_ptr<uint8_t[]> prefix(new uint8_t[end]);
	const auto bytes = decompress(prefix.get(), end);
	if (bytes <= offset)
		return 0;

	const auto copied = static_cast<int32_t>(bytes - offset);
	memcpy(output, prefix.get() + offset, copied);
	return copied;
}

#endif
