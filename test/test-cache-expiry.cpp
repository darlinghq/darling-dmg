// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// Blocks that nobody uses leave the cache and their memory goes back to the system; readers never notice.

#include "CacheZone.h"
#include "CachedReader.h"
#include "MemoryReader.h"
#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

using std::chrono::milliseconds;

static std::atomic<int> failures{0};

static void check(bool ok, const char* what)
{
	std::cout << (ok ? "PASS: " : "FAIL: ") << what << std::endl;
	if (!ok)
		failures++;
}

static bool waitFor(const std::function<bool()>& condition)
{
	for (int i = 0; i < 1000; i++)
	{
		if (condition())
			return true;
		std::this_thread::sleep_for(milliseconds(10));
	}
	return false;
}

static void fill(CacheZone& zone, uint64_t tag, uint64_t first, uint64_t count)
{
	std::vector<uint8_t> block(CacheZone::BLOCK_SIZE);
	for (uint64_t i = first; i < first + count; i++)
	{
		std::fill(block.begin(), block.end(), uint8_t(i * 7 + tag));
		zone.store(tag, i, block.data(), block.size());
	}
}

static bool holds(CacheZone& zone, uint64_t tag, uint64_t first, uint64_t count)
{
	std::vector<uint8_t> block(CacheZone::BLOCK_SIZE);
	for (uint64_t i = first; i < first + count; i++)
	{
		if (zone.get(tag, i, block.data(), 0, block.size()) != block.size())
			return false;
		if (block != std::vector<uint8_t>(block.size(), uint8_t(i * 7 + tag)))
			return false;
	}
	return true;
}

int main()
{
	{
		CacheZone zone(1000);
		fill(zone, 0, 0, 1500);
		std::this_thread::sleep_for(milliseconds(300));
		check(zone.size() == 1000 && holds(zone, 0, 500, 1000), "without a limit of their age, blocks stay");
		check(zone.residentBlocks() == 1000, "a new block takes the place of the oldest one");
		zone.setMaxBlocks(100);
		check(zone.size() == 100 && holds(zone, 0, 1400, 100), "a smaller zone keeps the newest blocks");
		zone.setMaxBlocks(0);
		fill(zone, 0, 0, 1);
		check(zone.size() == 0, "a zone without room keeps nothing");
	}
	{
		CacheZone zone(1000);
		fill(zone, 0, 0, 1000);
		zone.expireAfter(milliseconds(200));
		check(waitFor([&] { return zone.size() == 0; }), "unused blocks leave the cache");
		check(waitFor([&] { return zone.residentBlocks() == 0; }), "their memory is given back");

		fill(zone, 1, 0, 1000);
		check(holds(zone, 1, 0, 1000), "the zone works again after everything expired");
		check(waitFor([&] { return zone.residentBlocks() == 0; }), "and becomes empty a second time");

		// A short last block is filled up with zeros, also where another block was before
		const uint8_t byte = 9;
		uint8_t block[CacheZone::BLOCK_SIZE];
		zone.store(2, 0, &byte, 1);
		check(zone.get(2, 0, block, 0, sizeof(block)) == sizeof(block) && block[0] == 9 && block[1] == 0
			&& block[sizeof(block) - 1] == 0, "the rest of a short block is zero");
	}
	{
		CacheZone zone(1000);
		zone.expireAfter(milliseconds(1000));
		fill(zone, 0, 0, 1000);
		bool kept = true;
		const bool rest = waitFor([&] { kept = kept && holds(zone, 0, 10, 10); return zone.size() == 10; });
		check(kept && rest, "blocks in use stay while the others go");
	}
	{
		// Several readers of one file, with blocks that expire all the time and a zone that is too small for the file
		std::vector<uint8_t> data(3 << 20);
		for (size_t i = 0; i < data.size(); i++)
			data[i] = uint8_t(i * 31 + (i >> 12));
		CacheZone zone(400);
		zone.expireAfter(milliseconds(1));
		std::atomic<int> wrong{0};
		std::vector<std::thread> threads;
		for (unsigned t = 0; t < 4; t++)
		{
			threads.emplace_back([&, t] {
				CachedReader reader(std::make_shared<MemoryReader>(data), &zone, "file");
				std::vector<uint8_t> buffer(20000);
				uint32_t random = t + 1;
				for (int i = 0; i < 3000; i++)
				{
					random = random * 1664525 + 1013904223;
					const uint64_t offset = random % (data.size() - buffer.size());
					if (reader.read(buffer.data(), buffer.size(), offset) != int32_t(buffer.size())
							|| !std::equal(buffer.begin(), buffer.end(), data.begin() + offset))
						wrong++;
					if (i % 100 == 0)
						std::this_thread::sleep_for(milliseconds(3));
				}
			});
		}
		for (auto& thread : threads)
			thread.join();
		check(wrong == 0, "readers get the right data while blocks expire");
	}
	return failures ? 1 : 0;
}
