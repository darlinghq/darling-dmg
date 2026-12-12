// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_HFS_READ_ONLY_VOLUME_H
#define DARLING_DMG_HFS_READ_ONLY_VOLUME_H

#include "ReadOnlyVolume.h"

class HFSReadOnlyVolume : public ReadOnlyVolume
{
public:
	struct stat stat(const std::string& path) final;
	std::shared_ptr<Reader> openFile(const std::string& path) final;

protected:
	static constexpr uint64_t MaxResourceXattr = 64 * 1024;
	std::vector<uint8_t> readResourceForkXattr(const std::string& path, const std::shared_ptr<Reader>& fork);

private:
	virtual struct stat statPath(const std::string& path) = 0;
	virtual std::shared_ptr<Reader> openPath(const std::string& path) = 0;
	virtual std::shared_ptr<Reader> resourceFork(const std::string& path) = 0;
	std::shared_ptr<Reader> openSidecar(const std::string& path);
	bool hasCatalogPath(const std::string& path);
};

#endif
