// SPDX-License-Identifier: GPL-3.0-or-later

// A read which starts at or past the end returns nothing, however far past it is.

#include "CacheZone.h"
#include "CachedReader.h"
#include "MemoryReader.h"
#include <iostream>
#include <memory>
#include <vector>

int main()
{
	CacheZone zone(8);
	CachedReader reader(std::make_shared<MemoryReader>(std::vector<uint8_t>(10000, 7)), &zone, "test");
	uint8_t buffer[4096];
	// The last offsets are more than 2 and more than 4 GiB past the end.
	for (const uint64_t offset : {uint64_t(10000), uint64_t(10001), uint64_t(3) << 30, uint64_t(5) << 30})
	{
		const int32_t count = reader.read(buffer, sizeof(buffer), offset);
		if (count != 0)
		{
			std::cerr << "FAIL: " << count << " bytes at " << offset << std::endl;
			return 1;
		}
	}
	// A read which reaches past the end is cut off there.
	return reader.read(buffer, sizeof(buffer), 9000) == 1000 && buffer[999] == 7 ? 0 : 1;
}
