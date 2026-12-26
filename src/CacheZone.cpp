#include "CacheZone.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

// Blocks in one area of memory (1 MB)
static const uint32_t AREA_BLOCKS = 256;
// The most blocks that expire while the lock is held once
static const size_t EXPIRY_BATCH = 256;

static void* mapMemory(void* address, size_t bytes)
{
	return mmap(address, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | (address ? MAP_FIXED : 0), -1, 0);
}

CacheZone::CacheZone(size_t maxBlocks)
: m_maxBlocks(maxBlocks)
{
}

CacheZone::~CacheZone()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stopping = true;
	}
	m_wakeExpiry.notify_all();
	if (m_expiry.joinable())
		m_expiry.join();

	for (uint8_t* area : m_areas)
		munmap(area, size_t(AREA_BLOCKS) * BLOCK_SIZE);
}

void CacheZone::setMaxBlocks(size_t max)
{
	std::lock_guard<std::mutex> lock(m_mutex);

	m_maxBlocks = max;
	evictCache(max);
}

size_t CacheZone::maxBlocks() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_maxBlocks;
}

float CacheZone::hitRate() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return float(m_hits) / float(m_queries);
}

size_t CacheZone::size() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_cache.size();
}

size_t CacheZone::residentBlocks() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_cache.size() + m_usedSlots.size();
}

uint64_t CacheZone::tagId(const std::string& tag)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_tags.emplace(tag, m_tags.size()).first->second;
}

uint8_t* CacheZone::slotData(uint32_t slot) const
{
	return m_areas[slot / AREA_BLOCKS] + size_t(slot % AREA_BLOCKS) * BLOCK_SIZE;
}

// A free place for a block, if possible one that has memory already
uint32_t CacheZone::takeSlot()
{
	for (std::vector<uint32_t>* slots : {&m_usedSlots, &m_emptySlots})
	{
		if (!slots->empty())
		{
			const uint32_t slot = slots->back();
			slots->pop_back();
			return slot;
		}
	}

	if (m_nextSlot == m_areas.size() * AREA_BLOCKS)
	{
		m_areas.reserve(m_areas.size() + 1);
		void* area = mapMemory(nullptr, size_t(AREA_BLOCKS) * BLOCK_SIZE);
		if (area == MAP_FAILED)
			throw std::bad_alloc();
		m_areas.push_back(static_cast<uint8_t*>(area));
	}
	return m_nextSlot++;
}

void CacheZone::store(uint64_t tag, uint64_t blockId, const uint8_t* data, size_t bytes)
{
	CacheKey key = CacheKey(blockId, tag);
	std::lock_guard<std::mutex> lock(m_mutex);

#ifdef DEBUG
	std::cout << "CacheZone::store(): blockId=" << blockId << ", bytes=" << bytes << std::endl;
#endif

	// A block that is cached already holds the same data (the volumes are read-only); it only counts as used now.
	auto it = m_cache.find(key);
	if (it != m_cache.end())
	{
		m_cacheAge.splice(m_cacheAge.end(), m_cacheAge, it->second.itAge);
		it->second.lastUse = Clock::now();
		return;
	}

	if (m_maxBlocks == 0)
		return;
	// Make room first, so that the new block takes the place of the oldest one
	evictCache(m_maxBlocks - 1);

	const uint32_t slot = takeSlot();
	uint8_t* block = slotData(slot);
	memcpy(block, data, bytes);
	memset(block + bytes, 0, BLOCK_SIZE - bytes);

	m_cacheAge.push_back(key);
	m_cache.emplace(key, CacheEntry{--m_cacheAge.end(), Clock::now(), slot});

	if (m_cache.size() == 1)
		m_wakeExpiry.notify_all();
}

size_t CacheZone::get(uint64_t tag, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes)
{
	CacheKey key = CacheKey(blockId, tag);
	std::lock_guard<std::mutex> lock(m_mutex);
	auto it = m_cache.find(key);

#ifdef DEBUG
	std::cout << "CacheZone::get(): blockId=" << blockId << ", offset=" << offset << ", maxBytes=" << maxBytes << std::endl;
#endif
	
	m_queries++;
	
	if (it == m_cache.end())
		return 0;
	
	maxBytes = std::min(size_t(BLOCK_SIZE) - offset, maxBytes);
	memcpy(data, slotData(it->second.slot) + offset, maxBytes);
	
	m_cacheAge.splice(m_cacheAge.end(), m_cacheAge, it->second.itAge);
	it->second.lastUse = Clock::now();
	m_hits++;
	
	return maxBytes;
}

void CacheZone::evictCache(size_t blocks)
{
	while (m_cache.size() > blocks)
	{
		auto oldest = m_cache.find(m_cacheAge.front());
		m_usedSlots.push_back(oldest->second.slot);
		m_cache.erase(oldest);
		m_cacheAge.pop_front();
	}
}

void CacheZone::expireAfter(std::chrono::milliseconds age)
{
	std::lock_guard<std::mutex> lock(m_mutex);

	if (m_expiry.joinable() || age.count() <= 0)
		return;
	m_age = age;
	m_expiry = std::thread(&CacheZone::expireBlocks, this);
}

// Gives the memory of free slots back, and sorts them. Called without the lock: nobody else knows these slots now.
// False if the system refuses.
bool CacheZone::releaseSlots(std::vector<uint32_t>& slots)
{
	const uintptr_t pageMask = uintptr_t(sysconf(_SC_PAGESIZE)) - 1;
	std::vector<std::pair<uint8_t*, uint8_t*>> ranges;

	std::sort(slots.begin(), slots.end());
	{
		std::lock_guard<std::mutex> lock(m_mutex); // m_areas can grow
		for (uint32_t slot : slots)
		{
			uint8_t* data = slotData(slot);
			if (!ranges.empty() && ranges.back().second == data)
				ranges.back().second += BLOCK_SIZE;
			else
				ranges.emplace_back(data, data + BLOCK_SIZE);
		}
	}

	bool released = true;
	for (const auto& range : ranges)
	{
		// Pages that are larger than a block can only go when all of their blocks do
		const uintptr_t start = (uintptr_t(range.first) + pageMask) & ~pageMask;
		const uintptr_t end = uintptr_t(range.second) & ~pageMask;

		// New memory in the same place drops the old pages at once. madvise() is only a hint: on macOS, and so in
		// Darling, no advice promises that the pages leave the process now.
		if (start < end && mapMemory(reinterpret_cast<void*>(start), end - start) == MAP_FAILED)
			released = false;
	}
	return released;
}

void CacheZone::expireBlocks()
{
	std::unique_lock<std::mutex> lock(m_mutex);

	while (!m_stopping)
	{
		if (m_cache.empty() && m_usedSlots.empty())
		{
			m_wakeExpiry.wait(lock);
			continue;
		}

		const Clock::time_point now = Clock::now();
		std::vector<uint32_t> slots;

		while (!m_cacheAge.empty() && slots.size() < EXPIRY_BATCH)
		{
			auto oldest = m_cache.find(m_cacheAge.front());
			if (now - oldest->second.lastUse < m_age)
				break;
			slots.push_back(oldest->second.slot);
			m_cache.erase(oldest);
			m_cacheAge.pop_front();
		}
		// Slots that setMaxBlocks() left
		while (!m_usedSlots.empty() && slots.size() < EXPIRY_BATCH)
		{
			slots.push_back(m_usedSlots.back());
			m_usedSlots.pop_back();
		}

		if (slots.empty())
		{
			// Until the oldest block is due, but not more often than four times in the period
			const Clock::time_point due = m_cache.find(m_cacheAge.front())->second.lastUse + m_age;
			m_wakeExpiry.wait_until(lock, std::max(due, now + m_age / 4), [this] { return m_stopping; });
			continue;
		}

		lock.unlock();
		const bool released = releaseSlots(slots);
		lock.lock();
		// After a failure it is unknown what is mapped there, so these slots are not used again
		if (released)
			m_emptySlots.insert(m_emptySlots.end(), slots.begin(), slots.end());
	}
}
