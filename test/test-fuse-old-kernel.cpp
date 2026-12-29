// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// darling-dmg as it runs on a kernel that opens directories (before Linux 5.1), and with a volume that fails in ways the
// readers should not: looking at "bad_alloc" or "unknown exception" in the root throws that.

#define main darling_dmg_main
#include "../src/main-fuse.cpp"
#undef main

namespace
{
class FailingVolume : public ReadOnlyVolume
{
public:
	explicit FailingVolume(std::shared_ptr<ReadOnlyVolume> volume) : m_volume(std::move(volume)) {}
	const char* filesystemKind() const override { return m_volume->filesystemKind(); }
	std::string volumeName() override { return m_volume->volumeName(); }
	uint32_t blockSize() const override { return m_volume->blockSize(); }
	void usage(uint64_t& total, uint64_t& free) const override { m_volume->usage(total, free); }
	struct stat stat(const std::string& path) override
	{
		if (path == "/bad_alloc")
			throw std::bad_alloc();
		if (path == "/unknown exception")
			throw 1;
		return m_volume->stat(path);
	}
	std::map<std::string, struct stat> listDirectory(const std::string& path) override { return m_volume->listDirectory(path); }
	std::shared_ptr<Reader> openFile(const std::string& path) override { return m_volume->openFile(path); }
	std::vector<std::string> listXattr(const std::string& path) override { return m_volume->listXattr(path); }
	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) override { return m_volume->getXattr(path, name); }

private:
	std::shared_ptr<ReadOnlyVolume> m_volume;
};
}

int main(int argc, const char** argv)
{
	g_start = [](struct fuse_conn_info* conn) {
		g_openDirectories = true;
		g_volume = std::make_shared<FailingVolume>(g_volume);
		return startCacheExpiry(conn);
	};
	return darling_dmg_main(argc, argv);
}
