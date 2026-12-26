#include "MacBinary.h"
#include "SubReader.h"
#include "be.h"
#include "exceptions.h"
#include <stdexcept>

namespace
{
constexpr uint32_t MacBinarySignature = 'mBIN';
}

MacBinary::MacBinary(std::shared_ptr<Reader> reader)
	: m_reader(reader)
{
	if (m_reader->read(&m_header, sizeof(m_header), 0) != sizeof(m_header))
		throw io_error("Error reading MacBinary header");
}

Reader* MacBinary::getDataFork()
{
	uint32_t extraLen = 0;

	if (be(m_header.signature) == MacBinarySignature)
		extraLen = be(m_header.sec_header_len);

	return new SubReader(m_reader, sizeof(m_header) + extraLen, be(m_header.data_len));
}

Reader* MacBinary::getResourceFork()
{
	uint32_t extraLen = 0;

	if (be(m_header.signature) == MacBinarySignature)
		extraLen = be(m_header.sec_header_len);

	extraLen += be(m_header.data_len);
	extraLen = (extraLen+127) / 128 * 128;

	return new SubReader(m_reader, sizeof(m_header) + extraLen, be(m_header.resource_len));
}

std::shared_ptr<Reader> MacBinary::dataFork()
{
	return std::shared_ptr<Reader>(getDataFork());
}

std::shared_ptr<Reader> MacBinary::resourceFork()
{
	return std::shared_ptr<Reader>(getResourceFork());
}

bool MacBinary::isMacBinary(Reader* reader)
{
	MacBinaryHeader header;
	if (reader->read(&header, sizeof(header), 0) != sizeof(header) || header.old_ver != 0 ||
			header.filename_len == 0 || header.filename_len > sizeof(header.filename) ||
			header.zero != 0 || header.zero2 != 0)
		return false;

	const uint64_t secondary = be(header.signature) == MacBinarySignature ? be(header.sec_header_len) : 0;
	const uint64_t dataStart = sizeof(header) + secondary;
	const uint64_t dataLength = be(header.data_len);
	const uint64_t resourceStart = sizeof(header) + ((secondary + dataLength + 127) / 128) * 128;
	const uint64_t resourceLength = be(header.resource_len);
	const uint64_t length = reader->length();
	return dataLength != 0 && dataStart <= length && dataLength <= length - dataStart &&
			resourceStart <= length && resourceLength <= length - resourceStart;
}

