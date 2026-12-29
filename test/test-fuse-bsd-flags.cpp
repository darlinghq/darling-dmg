// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// Darling asks for the attribute with a file's BSD flags at every stat(). No image has it, so the answer must not cost a
// look at the volume, while every other attribute is still read from there.

#define main darling_dmg_main
#include "../src/main-fuse.cpp"
#undef main

namespace
{
int g_questions = 0;

class CountingVolume : public ReadOnlyVolume
{
public:
	const char* filesystemKind() const override { return "apfs"; }
	std::string volumeName() override { return ""; }
	uint32_t blockSize() const override { return 4096; }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override { totalBytes = freeBytes = 0; }
	struct stat stat(const std::string&) override { ++g_questions; return {}; }
	std::map<std::string, struct stat> listDirectory(const std::string&) override { ++g_questions; return {}; }
	std::shared_ptr<Reader> openFile(const std::string&) override { ++g_questions; return nullptr; }
	std::vector<std::string> listXattr(const std::string&) override { ++g_questions; return {}; }
	std::vector<uint8_t> getXattr(const std::string&, const std::string&) override { ++g_questions; return {1, 2, 3}; }
	bool xattrsAreComplete() const override { return m_complete; }
	bool m_complete = false;
};

int check(const char* what, int result, int expected, int questions)
{
	if (result == expected && g_questions == questions)
		return 0;
	std::cerr << "FAIL: " << what << " returned " << result << " after " << g_questions << " questions to the volume\n";
	return 1;
}
}

int main()
{
	const auto volume = std::make_shared<CountingVolume>();
	g_volume = volume;
	char buffer[64];
	int failed = 0;
	failed |= check("flags of a file", hfs_getxattr("/x", "user.darling.bsdflags", buffer, 4), -ENODATA, 0);
	failed |= check("flags of the root", hfs_getxattr("/", "user.darling.bsdflags", buffer, 4), -ENODATA, 0);
	failed |= check("size of the flags", hfs_getxattr("/x", "user.darling.bsdflags", nullptr, 0), -ENODATA, 0);
	failed |= check("another attribute", hfs_getxattr("/x", "user.com.example", buffer, sizeof(buffer)), 3, 1);
	failed |= check("a longer name", hfs_getxattr("/x", "user.darling.bsdflags2", buffer, sizeof(buffer)), 3, 2);
	// Whether the volume has all attributes itself: the same answer for each file, without a question about it. On a
	// volume that says no the name is an attribute as any other (which this one has).
	volume->m_complete = true;
	failed |= check("complete attributes", hfs_getxattr("/x", "darling.volume.xattrs", buffer, sizeof(buffer)), 1, 2);
	volume->m_complete = false;
	failed |= check("incomplete attributes", hfs_getxattr("/x", "darling.volume.xattrs", buffer, sizeof(buffer)), 3, 3);
	return failed;
}
