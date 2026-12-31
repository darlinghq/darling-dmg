// SPDX-License-Identifier: GPL-3.0-or-later

// Apple DART images (LZH form). The test builds the images itself with an encoder written for it, over a classic
// HFS fixture: the fixture, 20480 bytes of sectors and 480 bytes of tags at a time, zero-padded to a floppy size.
// The coding is the public-domain LZHUF scheme (adaptive Huffman over literals/lengths, fixed prefix code for
// distances, 4096-byte window, zero-filled at the start of each chunk). That real DART files use it was checked
// by decoding two real 1440K images and getting HFS volumes that fsck.hfs accepts (not included here).

#include "TempPath.h"
#include "DiskImage.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr int Window = 4096, MaxMatch = 60, MinMatch = 3, Symbols = 314, Nodes = 627, Root = 626;
constexpr uint32_t ChunkData = 20480, ChunkSize = 20960;

void check(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

struct Model
{
	unsigned freq[Nodes + 1];
	int parent[Nodes + Symbols], child[Nodes];
	Model()
	{
		for (int i = 0; i < Symbols; i++)
		{
			freq[i] = 1;
			child[i] = i + Nodes;
			parent[i + Nodes] = i;
		}
		for (int i = 0, j = Symbols; j <= Root; i += 2, j++)
		{
			freq[j] = freq[i] + freq[i + 1];
			child[j] = i;
			parent[i] = parent[i + 1] = j;
		}
		freq[Nodes] = 0xffff;
		parent[Root] = 0;
	}
	void rebuild()
	{
		int j = 0;
		for (int i = 0; i < Nodes; i++)
			if (child[i] >= Nodes)
			{
				freq[j] = (freq[i] + 1) / 2;
				child[j++] = child[i];
			}
		for (int i = 0, j2 = Symbols; j2 < Nodes; i += 2, j2++)
		{
			const unsigned sum = freq[i] + freq[i + 1];
			int k = j2 - 1;
			while (sum < freq[k])
				k--;
			k++;
			std::copy_backward(freq + k, freq + j2, freq + j2 + 1);
			std::copy_backward(child + k, child + j2, child + j2 + 1);
			freq[k] = sum;
			child[k] = i;
		}
		for (int i = 0; i < Nodes; i++)
		{
			parent[child[i]] = i;
			if (child[i] < Nodes)
				parent[child[i] + 1] = i;
		}
	}
	void update(int symbol)
	{
		if (freq[Root] == 0x8000)
			rebuild();
		int node = parent[symbol + Nodes];
		do
		{
			const unsigned count = ++freq[node];
			int next = node + 1;
			if (count > freq[next])
			{
				while (count > freq[next + 1])
					next++;
				freq[node] = freq[next];
				freq[next] = count;
				const int a = child[node], b = child[next];
				parent[a] = next;
				if (a < Nodes)
					parent[a + 1] = next;
				child[next] = a;
				parent[b] = node;
				if (b < Nodes)
					parent[b + 1] = node;
				child[node] = b;
				node = next;
			}
			node = parent[node];
		} while (node != 0);
	}
};

struct BitWriter
{
	Bytes out;
	int used = 8;
	void bit(unsigned value)
	{
		if (used == 8)
		{
			out.push_back(0);
			used = 0;
		}
		out.back() |= value << (7 - used++);
	}
	void bits(unsigned value, int count)
	{
		while (count-- > 0)
			bit(value >> count & 1);
	}
};

// The distance code, built from its definition: code lengths 3..8 with 1, 3, 8, 12, 24 and 16 codes.
void putDistance(BitWriter& out, unsigned distance)
{
	static const int groups[][2] = {{3, 1}, {4, 3}, {5, 8}, {6, 12}, {7, 24}, {8, 16}};
	unsigned high = distance >> 6, first = 0;
	unsigned code = 0;
	for (const auto& group : groups)
	{
		if (high < first + group[1])
		{
			// canonical code: the length-L codes follow the previous ones, shifted up by one bit
			out.bits(code + (high - first), group[0]);
			out.bits(distance & 0x3f, 6);
			return;
		}
		code = (code + group[1]) << 1;
		first += group[1];
	}
	check(false, "distance out of range");
}

Bytes encodeChunk(const uint8_t* data, bool useMatches)
{
	BitWriter out;
	Model model;
	std::array<uint8_t, Window> window{};
	int at = Window - MaxMatch;
	auto put = [&](int symbol) {
		// The path from the leaf up to the root, written root first.
		std::vector<unsigned> path;
		// A symbol's leaf is the tree node its symbol-number-plus-Nodes entry points to.
		int node = model.parent[symbol + Nodes];
		while (node != Root)
		{
			const int up = model.parent[node];
			path.push_back(model.child[up] == node ? 0 : 1);
			node = up;
		}
		for (auto it = path.rbegin(); it != path.rend(); ++it)
			out.bit(*it);
		model.update(symbol);
	};
	for (uint32_t done = 0; done < ChunkSize;)
	{
		int best = 0;
		unsigned bestDistance = 0;
		if (useMatches)
		{
			for (int start = 0; start < Window; start++)
			{
				if (window[start] != data[done])
					continue;
				// A match may run into the bytes it produces, as the decoder reads them back.
				const int back = ((at - start) & (Window - 1)) == 0 ? Window : ((at - start) & (Window - 1));
				int length = 0;
				while (length < MaxMatch && done + length < ChunkSize
						&& (length < back ? window[(start + length) & (Window - 1)] : data[done + length - back])
							== data[done + length])
					length++;
				if (length > best && length >= MinMatch)
				{
					best = length;
					bestDistance = (at - start - 1) & (Window - 1);
				}
			}
		}
		if (best >= MinMatch)
		{
			put(255 + best - MinMatch + 1);
			putDistance(out, bestDistance);
			for (int i = 0; i < best; i++, done++)
			{
				window[at] = data[done];
				at = (at + 1) & (Window - 1);
			}
		}
		else
		{
			put(data[done]);
			window[at] = data[done];
			at = (at + 1) & (Window - 1);
			done++;
		}
	}
	return out.out;
}

Bytes makeDART(const Bytes& hfs, unsigned sizeKB, bool useMatches)
{
	const size_t entries = sizeKB == 1440 ? 72 : 40;
	const size_t chunks = sizeKB * 1024 / ChunkData;
	Bytes disk(sizeKB * 1024);
	check(hfs.size() <= disk.size(), "fixture larger than the floppy");
	std::copy(hfs.begin(), hfs.end(), disk.begin());
	Bytes image = {1, 4, uint8_t(sizeKB >> 8), uint8_t(sizeKB)};
	Bytes body;
	image.resize(4 + entries * 2);
	for (size_t i = 0; i < chunks; i++)
	{
		Bytes plain(ChunkSize, 0);
		std::copy(disk.begin() + i * ChunkData, disk.begin() + (i + 1) * ChunkData, plain.begin());
		const Bytes packed = encodeChunk(plain.data(), useMatches);
		check(packed.size() <= ChunkSize, "chunk grew");
		image[4 + 2 * i] = packed.size() >> 8;
		image[5 + 2 * i] = packed.size();
		body.insert(body.end(), packed.begin(), packed.end());
	}
	image.insert(image.end(), body.begin(), body.end());
	return image;
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int fd = mkstemp(&m_path[0]);
		check(fd >= 0, "cannot create temporary image");
		const bool written = write(fd, data.data(), data.size()) == ssize_t(data.size());
		close(fd);
		if (!written)
		{
			unlink(m_path.c_str());
			check(false, "cannot write temporary image");
		}
	}
	~TempImage() { unlink(m_path.c_str()); }
	const char* path() const { return m_path.c_str(); }
private:
	std::string m_path = testTempPath("dart-test-XXXXXX");
};

void expectOpens(const Bytes& file, const std::string& name)
{
	const TempImage temporary(file);
	DiskImage image;
	openDiskImage(temporary.path(), image);
	check(image.volumeName() == "ClassicFixture" && partitionScheme(image).empty(), name + ": volume");
	const auto fork = image.openVolume()->openFile("/Nested/Café");
	std::string content(64, 0);
	content.resize(std::max(fork->read(&content[0], content.size(), 0), 0));
	check(content == "Classic data\n", name + ": file content");
}

template <typename Error>
void expectError(const Bytes& file, const std::string& message, const std::string& name)
{
	const TempImage temporary(file);
	DiskImage image;
	try
	{
		openDiskImage(temporary.path(), image);
	}
	catch (const Error& error)
	{
		check(error.what() == message, name + ": " + error.what());
		return;
	}
	check(false, name + ": opened");
}

// The 800K fixture as a 400K volume: its files lie in the first half, so fewer allocation blocks and the alternate
// master directory block at the new end are all that changes.
Bytes shrinkTo400K(const Bytes& hfs)
{
	Bytes disk(hfs.begin(), hfs.begin() + 400 * 1024);
	const auto reduce = [&](size_t offset, unsigned by) {
		const unsigned value = (disk[offset] << 8 | disk[offset + 1]) - by;
		disk[offset] = value >> 8;
		disk[offset + 1] = value;
	};
	reduce(1024 + 18, 800); // drNmAlBlks, 512 byte blocks
	reduce(1024 + 34, 800); // drFreeBks
	std::copy(disk.begin() + 1024, disk.begin() + 1536, disk.end() - 1024);
	return disk;
}

void run(const Bytes& hfs)
{
	const Bytes literals = makeDART(hfs, 800, false);
	const Bytes matched = makeDART(hfs, 800, true);
	check(matched.size() < literals.size(), "the matches did not shrink the image");
	expectOpens(literals, "literals only");
	expectOpens(matched, "with matches");
	const Bytes small = makeDART(shrinkTo400K(hfs), 400, true);
	expectOpens(small, "400K");

	const std::string unsupported = "Unsupported file format";
	Bytes extra = small;
	extra[4 + 20 * 2 + 1] = 1;
	extra.push_back(0);
	expectError<function_not_implemented_error>(extra, unsupported, "400K image with a 21st chunk");
	Bytes bad = matched;
	bad.push_back(0);
	expectError<function_not_implemented_error>(bad, unsupported, "trailing bytes");
	bad = matched;
	bad.pop_back();
	expectError<function_not_implemented_error>(bad, unsupported, "short image");
	bad = matched;
	bad[2] = 0;
	bad[3] = 123;
	expectError<function_not_implemented_error>(bad, unsupported, "unknown disk size");
	bad = matched;
	bad[0] = 3;
	expectError<function_not_implemented_error>(bad, unsupported, "unknown compression");
	bad = matched;
	bad[0] = 0;
	expectError<function_not_implemented_error>(bad, "Only LZH-compressed DART images are supported", "run-length");
	bad = matched;
	bad[4] = 0xff;
	bad[5] = 0xff;
	expectError<function_not_implemented_error>(bad, unsupported, "chunk longer than a chunk can be");

	// A chunk of all-ones bytes is not a valid code stream: it stops before the chunk is complete.
	Bytes stream = makeDART(Bytes(1024), 800, false);
	const size_t table = 4 + 40 * 2;
	const size_t length = stream[4] << 8 | stream[5];
	std::fill(stream.begin() + table, stream.begin() + table + length / 2, uint8_t(0xff));
	const TempImage temporary(stream);
	DiskImage image;
	try
	{
		openDiskImage(temporary.path(), image);
		check(false, "damaged chunk opened");
	}
	catch (const function_not_implemented_error&)
	{
		// the damaged chunk may decode to garbage with no HFS volume; that is also a refusal
	}
	catch (const io_error&)
	{
	}
}
}

int main(int argc, char** argv)
{
	try
	{
		check(argc == 2, "usage: test-dart classic-hfs.img.gz");
		gzFile input = gzopen(argv[1], "rb");
		check(input != nullptr, "cannot open the HFS fixture");
		Bytes hfs, chunk(32768);
		int count;
		while ((count = gzread(input, chunk.data(), chunk.size())) > 0)
			hfs.insert(hfs.end(), chunk.begin(), chunk.begin() + count);
		gzclose(input);
		check(count == 0 && !hfs.empty(), "cannot read the HFS fixture");
		run(hfs);
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS" << std::endl;
	return 0;
}
