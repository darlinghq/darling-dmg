// SPDX-License-Identifier: GPL-3.0-or-later

// The FUSE operations must never answer ENOSYS: Linux takes it to mean that the file system does not have the
// operation at all, and stops asking. After one open() answered that way, no file of the mount is opened again.

#define main darling_dmg_main
#include "../src/main-fuse.cpp"
#undef main

namespace
{
// Every operation meets something the reader does not implement.
class UnsupportedVolume : public ReadOnlyVolume
{
public:
	const char* filesystemKind() const override { return "hfs"; }
	std::string volumeName() override { return ""; }
	uint32_t blockSize() const override { return 512; }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override { totalBytes = freeBytes = 0; }
	struct stat stat(const std::string&) override { fail(); }
	std::map<std::string, struct stat> listDirectory(const std::string&) override { fail(); }
	std::shared_ptr<Reader> openFile(const std::string&) override { fail(); }
	std::vector<std::string> listXattr(const std::string&) override { fail(); }
	std::vector<uint8_t> getXattr(const std::string&, const std::string&) override { fail(); }

private:
	[[noreturn]] static void fail() { throw function_not_implemented_error("not supported"); }
};
}

int main()
{
	g_volume = std::make_shared<UnsupportedVolume>();
	struct fuse_file_info info{};
	struct stat st;
	char buffer[64];
	const struct
	{
		const char* operation;
		int result;
	} results[] = {
		{"getattr", hfs_getattr("/x", &st)},
		{"open", hfs_open("/x", &info)},
		{"readlink", hfs_readlink("/x", buffer, sizeof(buffer))},
		{"readdir", hfs_readdir("/", nullptr, nullptr, 0, &info)},
		{"getxattr", hfs_getxattr("/x", "user.x", buffer, sizeof(buffer))},
		{"listxattr", hfs_listxattr("/x", buffer, sizeof(buffer))},
	};
	int failed = 0;
	for (const auto& result : results)
	{
		if (result.result != -ENOTSUP)
		{
			std::cerr << "FAIL: " << result.operation << " returned " << result.result << std::endl;
			failed = 1;
		}
	}
	return failed;
}
