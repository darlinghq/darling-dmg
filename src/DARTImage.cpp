// SPDX-License-Identifier: GPL-3.0-or-later
#include "DARTImage.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <vector>
#include <stdint.h>

// Layout of a DART image, as observed on DART images (black-box, public sample files):
//   byte 0: compression (0 run-length, 1 LZH, 2 none); byte 1: source disk type; bytes 2-3: disk size in KB;
//   then a table of big-endian 16-bit compressed lengths, one per chunk (40 entries for 400K and 800K disks,
//   72 for 1440K; a 400K disk has 20 chunks and the other entries are 0);
//   then the chunks. A chunk decodes to 20480 bytes of sectors followed by 480 bytes of sector tags.
// The LZH coding is LZSS over a 4096-byte window with an adaptive Huffman code for literals and match lengths
// and a fixed prefix code for match distances (the public-domain "LZHUF" scheme of Yoshizaki, Okumura and
// Rikitake). The window starts out zero-filled in every chunk.

namespace
{
constexpr uint32_t ChunkData = 20480, ChunkTags = 480, ChunkSize = ChunkData + ChunkTags;
constexpr int Window = 4096, MaxMatch = 60, MinMatch = 3;
constexpr int Symbols = 256 + MaxMatch - MinMatch + 1; // 314
constexpr int Nodes = Symbols * 2 - 1;                  // 627
constexpr int Root = Nodes - 1;
constexpr unsigned HalveAt = 0x8000;

// Match distance prefix code: the high 6 bits of the distance are coded by a canonical prefix code, looked up
// from the next 8 bits; its code lengths come in these groups (code length, number of codes, table entries each).
struct DistanceTable
{
	std::array<uint8_t, 256> code, length;
	DistanceTable()
	{
		static const int groups[][3] = {{3, 1, 32}, {4, 3, 16}, {5, 8, 8}, {6, 12, 4}, {7, 24, 2}, {8, 16, 1}};
		size_t entry = 0;
		uint8_t symbol = 0;
		for (const auto& group : groups)
		{
			for (int i = 0; i < group[1]; i++, symbol++)
				for (int j = 0; j < group[2]; j++, entry++)
				{
					code[entry] = symbol;
					length[entry] = group[0];
				}
		}
	}
};

class BitReader
{
public:
	BitReader(const std::vector<uint8_t>& data) : m_data(data) {}
	unsigned bit()
	{
		if (m_left == 0)
		{
			if (m_next >= m_data.size())
				throw io_error("Truncated DART chunk");
			m_current = m_data[m_next++];
			m_left = 8;
		}
		return (m_current >> --m_left) & 1;
	}
	unsigned bits(int count)
	{
		unsigned value = 0;
		while (count-- > 0)
			value = value << 1 | bit();
		return value;
	}
private:
	const std::vector<uint8_t>& m_data;
	size_t m_next = 0;
	unsigned m_current = 0;
	int m_left = 0;
};

// Adaptive Huffman code over the 314 literal/length symbols. Leaves are numbered Nodes..Nodes+Symbols-1 in
// the parent table, as in the scheme's reference description.
class AdaptiveCode
{
public:
	AdaptiveCode()
	{
		for (int i = 0; i < Symbols; i++)
		{
			m_freq[i] = 1;
			m_child[i] = i + Nodes;
			m_parent[i + Nodes] = i;
		}
		for (int i = 0, j = Symbols; j <= Root; i += 2, j++)
		{
			m_freq[j] = m_freq[i] + m_freq[i + 1];
			m_child[j] = i;
			m_parent[i] = m_parent[i + 1] = j;
		}
		m_freq[Nodes] = 0xffff;
		m_parent[Root] = 0;
	}

	int decode(BitReader& in)
	{
		int node = m_child[Root];
		while (node < Nodes)
			node = m_child[node + in.bit()];
		node -= Nodes;
		update(node);
		return node;
	}

private:
	void rebuild()
	{
		int j = 0;
		for (int i = 0; i < Nodes; i++)
		{
			if (m_child[i] >= Nodes)
			{
				m_freq[j] = (m_freq[i] + 1) / 2;
				m_child[j++] = m_child[i];
			}
		}
		for (int i = 0, j2 = Symbols; j2 < Nodes; i += 2, j2++)
		{
			const unsigned sum = m_freq[i] + m_freq[i + 1];
			int k = j2 - 1;
			while (sum < m_freq[k])
				k--;
			k++;
			std::copy_backward(m_freq + k, m_freq + j2, m_freq + j2 + 1);
			std::copy_backward(m_child + k, m_child + j2, m_child + j2 + 1);
			m_freq[k] = sum;
			m_child[k] = i;
		}
		for (int i = 0; i < Nodes; i++)
		{
			const int k = m_child[i];
			m_parent[k] = i;
			if (k < Nodes)
				m_parent[k + 1] = i;
		}
	}

	void update(int symbol)
	{
		if (m_freq[Root] == HalveAt)
			rebuild();
		int node = m_parent[symbol + Nodes];
		do
		{
			const unsigned count = ++m_freq[node];
			int next = node + 1;
			if (count > m_freq[next])
			{
				while (count > m_freq[next + 1])
					next++;
				m_freq[node] = m_freq[next];
				m_freq[next] = count;
				const int a = m_child[node];
				m_parent[a] = next;
				if (a < Nodes)
					m_parent[a + 1] = next;
				const int b = m_child[next];
				m_child[next] = a;
				m_parent[b] = node;
				if (b < Nodes)
					m_parent[b + 1] = node;
				m_child[node] = b;
				node = next;
			}
			node = m_parent[node];
		} while (node != 0);
	}

	unsigned m_freq[Nodes + 1];
	int m_parent[Nodes + Symbols];
	int m_child[Nodes];
};

void decodeChunk(const std::vector<uint8_t>& packed, uint8_t* out)
{
	static const DistanceTable distances;
	BitReader in(packed);
	AdaptiveCode code;
	std::array<uint8_t, Window> window{};
	int at = Window - MaxMatch;
	uint32_t done = 0;
	auto emit = [&](uint8_t byte) {
		out[done++] = byte;
		window[at] = byte;
		at = (at + 1) & (Window - 1);
	};

	while (done < ChunkSize)
	{
		const int symbol = code.decode(in);
		if (symbol < 256)
		{
			emit(symbol);
			continue;
		}
		unsigned index = in.bits(8);
		const unsigned high = distances.code[index] << 6;
		for (int extra = distances.length[index] - 2; extra > 0; extra--)
			index = index << 1 | in.bit();
		const int start = (at - int(high | (index & 0x3f)) - 1) & (Window - 1);
		const int length = symbol - 255 + MinMatch - 1;
		// A match that reaches past the end of the chunk is cut off there.
		for (int i = 0; i < length && done < ChunkSize; i++)
			emit(window[(start + i) & (Window - 1)]);
	}
}
}

std::shared_ptr<Reader> openDARTImage(const std::shared_ptr<Reader>& file)
{
	uint8_t header[4];
	if (file->read(header, sizeof(header), 0) != sizeof(header))
		return nullptr;
	const unsigned compression = header[0], sizeKB = header[2] << 8 | header[3];
	const size_t entries = sizeKB == 1440 ? 72 : (sizeKB == 400 || sizeKB == 800) ? 40 : 0;
	const size_t chunks = sizeKB * 1024 / ChunkData;
	// The fields are few and small, so the chunk length table must account for the whole file as well.
	if (compression > 2 || entries == 0)
		return nullptr;
	std::vector<uint8_t> table(entries * 2);
	if (file->read(table.data(), table.size(), sizeof(header)) != int32_t(table.size()))
		return nullptr;
	uint64_t total = 0;
	std::vector<uint32_t> lengths(entries);
	for (size_t i = 0; i < entries; i++)
	{
		lengths[i] = table[2 * i] << 8 | table[2 * i + 1];
		if (lengths[i] > ChunkSize || (i >= chunks && lengths[i] != 0))
			return nullptr;
		total += lengths[i];
	}
	const uint64_t first = sizeof(header) + table.size();
	if (file->length() != first + total)
		return nullptr;
	if (compression != 1)
		throw function_not_implemented_error("Only LZH-compressed DART images are supported");

	std::vector<uint8_t> disk(sizeKB * 1024);
	std::vector<uint8_t> chunk, decoded(ChunkSize);
	uint64_t offset = first;
	for (size_t i = 0; i < chunks; i++)
	{
		chunk.resize(lengths[i]);
		if (file->read(chunk.data(), chunk.size(), offset) != int32_t(chunk.size()))
			throw io_error("Truncated DART image");
		offset += chunk.size();
		decodeChunk(chunk, decoded.data());
		std::copy(decoded.begin(), decoded.begin() + ChunkData, disk.begin() + i * ChunkData);
	}
	return std::make_shared<MemoryReader>(std::move(disk));
}
