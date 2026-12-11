#include "MemoryReader.h"
#include <algorithm>
#include <cstring>
#include <utility>

MemoryReader::MemoryReader(const uint8_t* start, size_t length)
{
	if (length != 0)
		m_data.assign(start, start + length);
}

MemoryReader::MemoryReader(std::vector<uint8_t> data)
	: m_data(std::move(data))
{
}

int32_t MemoryReader::read(void* buf, int32_t count, uint64_t offset)
{
	if (count <= 0 || offset >= m_data.size())
		return 0;

	count = static_cast<int32_t>(std::min<uint64_t>(count, m_data.size() - offset));
	memcpy(buf, m_data.data() + offset, count);
	return count;
}

uint64_t MemoryReader::length()
{
	return m_data.size();
}
