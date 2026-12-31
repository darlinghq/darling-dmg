// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_HFS_FREE_SPACE_H
#define DARLING_DMG_HFS_FREE_SPACE_H

#include <algorithm>
#include <cstdint>
#include <vector>

namespace HFSWrite
{
class FreeSpace
{
public:
	void reset(uint32_t blocks, const std::vector<uint8_t>& used, const std::vector<uint8_t>& committed)
	{
		m_blocks = blocks;
		m_groups = 1;
		while (uint64_t(m_groups) * GroupBlocks < blocks)
			m_groups *= 2;
		m_runs.assign(2 * m_groups, {});
		refresh(0, blocks, used, committed);
	}

	void refresh(uint32_t start, uint32_t count, const std::vector<uint8_t>& used,
		const std::vector<uint8_t>& committed)
	{
		if (!count)
			return;
		uint32_t first = m_groups + start / GroupBlocks;
		uint32_t last = m_groups + (start + count - 1) / GroupBlocks;
		const uint32_t padded = m_blocks / 8 + (m_blocks % 8 != 0);
		for (uint32_t group = first; group <= last; ++group)
		{
			const uint32_t begin = (group - m_groups) * GroupBlocks / 8;
			Run run{};
			for (uint32_t j = 0; j < GroupBlocks / 8; ++j)
			{
				uint8_t bits = begin + j < padded ? used[begin + j] | committed[begin + j] : 0xff;
				if (begin + j + 1 == padded && m_blocks % 8)
					bits |= 0xff >> (m_blocks % 8);
				const auto& byte = byteRuns()[bits];
				run = join(run, byte, j * 8, 8);
			}
			m_runs[group] = run;
		}
		for (uint32_t span = GroupBlocks; first > 1; span *= 2)
		{
			first /= 2;
			last /= 2;
			for (uint32_t group = first; group <= last; ++group)
				m_runs[group] = join(m_runs[group * 2], m_runs[group * 2 + 1], span, span);
		}
	}

	uint32_t longest() const { return m_runs[1].best; }

	uint32_t find(uint32_t count, const std::vector<uint8_t>& used, const std::vector<uint8_t>& committed) const
	{
		uint32_t index = 1, start = 0, span = m_groups * GroupBlocks;
		while (index < m_groups)
		{
			span /= 2;
			index *= 2;
			const auto& left = m_runs[index];
			if (left.best >= count)
				continue;
			if (left.suffix + m_runs[index + 1].prefix >= count)
				return start + span - left.suffix;
			start += span;
			++index;
		}
		uint32_t run = 0;
		const uint32_t end = std::min(start + GroupBlocks, m_blocks);
		for (uint32_t i = start; i < end; ++i)
		{
			const uint8_t mask = 0x80 >> (i % 8);
			if ((used[i / 8] | committed[i / 8]) & mask)
				run = 0;
			else if (++run == count)
				return i + 1 - count;
		}
		return m_blocks;
	}

private:
	static constexpr uint32_t GroupBlocks = 512;
	struct Run { uint32_t prefix = 0, suffix = 0, best = 0; };

	static Run join(const Run& a, const Run& b, uint32_t leftSize, uint32_t rightSize)
	{
		Run result;
		result.prefix = a.prefix == leftSize ? leftSize + b.prefix : a.prefix;
		result.suffix = b.suffix == rightSize ? rightSize + a.suffix : b.suffix;
		result.best = std::max(std::max(a.best, b.best), a.suffix + b.prefix);
		return result;
	}

	static const std::vector<Run>& byteRuns()
	{
		static const auto runs = [] {
			std::vector<Run> result(256);
			for (unsigned bits = 0; bits < 256; ++bits)
			{
				Run& run = result[bits];
				for (unsigned i = 0; i < 8; ++i)
				{
					if (bits & (0x80 >> i))
						run.suffix = 0;
					else
					{
						if (run.prefix == i)
							++run.prefix;
						run.best = std::max(run.best, ++run.suffix);
					}
				}
			}
			return result;
		}();
		return runs;
	}

	uint32_t m_blocks = 0, m_groups = 0;
	std::vector<Run> m_runs;
};
}

#endif
