// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "Reader.h"
#include "decmpfs.h"
#include <memory>
#include <vector>

// Types 7-12 use either one inline block or a fork with a flat offset table.
class HFSDecmpfsReader final : public Reader
{
public:
	HFSDecmpfsReader(std::shared_ptr<Reader> source, uint64_t size, DecmpfsCompressionType type);
	int32_t read(void* buf, int32_t count, uint64_t offset) override;
	uint64_t length() override { return m_size; }
	void adviseOptimalBlock(uint64_t offset, uint64_t& start, uint64_t& end) override;

private:
	std::shared_ptr<Reader> m_source;
	uint64_t m_size;
	DecmpfsCompressionType m_type;
	std::vector<uint32_t> m_offsets;
};
