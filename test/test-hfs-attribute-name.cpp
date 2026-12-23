// SPDX-License-Identifier: GPL-3.0-or-later

// Lookups of extended attribute names around the 127 UTF-16 units which an
// attribute key holds. Build with -fsanitize=address,undefined to see accesses
// outside the key. An argument runs one case only.

#include "CacheZone.h"
#include "HFSAttributeBTree.h"
#include "HFSBTreeNode.h"
#include "hfs-btree-image.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <vector>

namespace
{
constexpr uint16_t NodeSize = 1024;
constexpr uint32_t File = 5;

// The only record of a node: the key of an attribute of the file, then the data
void putRecord(uint8_t* node, const std::u16string& name, const std::vector<uint8_t>& data)
{
	uint8_t* record = node + sizeof(BTNodeDescriptor);
	const uint16_t keyLength = 12 + 2 * name.size();
	put16(node + 10, 1);
	put16(node + NodeSize - 2, sizeof(BTNodeDescriptor));
	put16(record, keyLength);
	put32(record + 4, File);
	put16(record + 12, name.size());
	for (size_t i = 0; i < name.size(); i++)
		put16(record + 14 + 2 * i, name[i]);
	std::copy(data.begin(), data.end(), record + 2 + keyLength);
}

// An index node above one leaf, so that the lookup compares the name. The leaf
// holds the attribute, with the value "v". Without a name, the root node is past
// the end of the tree, so that any search of it throws.
std::vector<uint8_t> makeTree(const std::u16string& name)
{
	std::vector<uint8_t> tree(3 * NodeSize);

	tree[8] = uint8_t(NodeKind::kBTHeaderNode);
	uint8_t* header = &tree[sizeof(BTNodeDescriptor)];
	put16(header + offsetof(BTHeaderRec, treeDepth), 2);
	put16(header + offsetof(BTHeaderRec, nodeSize), NodeSize);
	put32(header + offsetof(BTHeaderRec, rootNode), name.empty() ? 3 : 1);

	std::vector<uint8_t> child(4), value(18);
	put32(child.data(), 2);
	tree[NodeSize + 8] = uint8_t(NodeKind::kBTIndexNode);
	putRecord(&tree[NodeSize], u"a", child);

	put32(value.data(), kHFSPlusAttrInlineData);
	put32(&value[12], 1);
	value[16] = 'v';
	tree[2 * NodeSize + 8] = uint8_t(NodeKind::kBTLeafNode);
	putRecord(&tree[2 * NodeSize], name, value);
	return tree;
}

std::string repeat(const char* text, size_t count)
{
	std::string result;
	while (count--)
		result += text;
	return result;
}
}

int main(int argc, char** argv)
{
	int failures = 0, run = 0;
	// Looks the name up in a tree which stores it. A name which is too long for a key has
	// nothing stored and must be rejected before the tree is searched: ICU does the writes
	// past the key, so only this shows them to a build whose ICU has no sanitizer.
	const auto check = [&](const std::string& caseName, const std::string& name, const std::u16string& stored) {
		if (argc > 1 && caseName != argv[1])
			return;
		++run;
		CacheZone zone(16);
		HFSAttributeBTree tree(std::make_shared<MemoryFork>(makeTree(stored)), &zone);
		std::vector<uint8_t> value;
		bool ok;
		try
		{
			const bool found = tree.getattr(File, name, value);
			ok = found != stored.empty() && (!found || value == std::vector<uint8_t>{'v'});
			std::fprintf(stderr, "%s %s: %s\n", ok ? "ok  " : "FAIL", caseName.c_str(), found ? "found" : "no such attribute");
		}
		catch (const std::exception& error)
		{
			ok = false;
			std::fprintf(stderr, "FAIL %s: %s\n", caseName.c_str(), error.what());
		}
		failures += !ok;
	};

	// U+00E9 is two bytes of UTF-8 and one unit; U+1F600 is four bytes and two units
	check("units-127", repeat("a", 127), std::u16string(127, u'a'));
	check("units-128", repeat("a", 128), u"");
	check("units-254", repeat("a", 254), u"");
	check("units-300", repeat("a", 300), u"");
	check("two-byte-127", repeat("\u00e9", 127), std::u16string(127, u'\u00e9'));
	check("two-byte-128", repeat("\u00e9", 128), u"");
	std::u16string pairs;
	for (int i = 0; i < 63; i++)
		pairs += u"\U0001F600";
	check("surrogates-127", repeat("\U0001F600", 63) + "a", pairs + u"a");
	check("surrogates-128", repeat("\U0001F600", 64), u"");

	return failures || !run ? 1 : 0;
}
