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
// holds the attribute, with the value "v".
std::vector<uint8_t> makeTree(const std::u16string& name)
{
	std::vector<uint8_t> tree(3 * NodeSize);

	tree[8] = uint8_t(NodeKind::kBTHeaderNode);
	uint8_t* header = &tree[sizeof(BTNodeDescriptor)];
	put16(header + offsetof(BTHeaderRec, treeDepth), 2);
	put16(header + offsetof(BTHeaderRec, nodeSize), NodeSize);
	put32(header + offsetof(BTHeaderRec, rootNode), 1);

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
	// Looks the name up in a tree which stores the given one
	const auto check = [&](const std::string& caseName, const std::u16string& stored, const std::string& name, bool there) {
		if (argc > 1 && caseName != argv[1])
			return;
		++run;
		CacheZone zone(16);
		HFSAttributeBTree tree(std::make_shared<MemoryFork>(makeTree(stored)), &zone);
		std::vector<uint8_t> value;
		const bool found = tree.getattr(File, name, value);
		const bool ok = found == there && (!found || value == std::vector<uint8_t>{'v'});
		std::fprintf(stderr, "%s %s: %s\n", ok ? "ok  " : "FAIL", caseName.c_str(), found ? "found" : "no such attribute");
		failures += !ok;
	};

	// The names which are too long are stored as well: a lookup which goes on to the tree finds
	// them, with or without a sanitizer, as ICU does the writes past the key
	// U+00E9 is two bytes of UTF-8 and one unit; U+1F600 is four bytes and two units
	const std::u16string longest(127, u'a');
	check("units-127", longest, repeat("a", 127), true);
	check("units-128", std::u16string(128, u'a'), repeat("a", 128), false);
	check("units-254", std::u16string(254, u'a'), repeat("a", 254), false);
	check("units-300", std::u16string(300, u'a'), repeat("a", 300), false);
	check("two-byte-127", std::u16string(127, u'\u00e9'), repeat("\u00e9", 127), true);
	check("two-byte-128", std::u16string(128, u'\u00e9'), repeat("\u00e9", 128), false);
	std::u16string pairs;
	for (int i = 0; i < 63; i++)
		pairs += u"\U0001F600";
	check("surrogates-127", pairs + u"a", repeat("\U0001F600", 63) + "a", true);
	check("surrogates-128", pairs + u"\U0001F600", repeat("\U0001F600", 64), false);

	return failures || !run ? 1 : 0;
}
