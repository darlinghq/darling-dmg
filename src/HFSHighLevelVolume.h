#ifndef HFSHIGHLEVELVOLUME_H
#define HFSHIGHLEVELVOLUME_H
#include <memory>
#include <sys/stat.h>
#include <vector>
#include <string>
#include "HFSReadOnlyVolume.h"
#include "HFSVolume.h"
#include "HFSCatalogBTree.h"

struct decmpfs_disk_header;

// HFSHighLevelVolume wraps HFSVolume to provide a more high-level approach to the filesystem.
// It transparently decompresses compressed files (decmpfs) and translates HFS+ file information
// to well-known Unix-like types.
class HFSHighLevelVolume : public HFSReadOnlyVolume
{
public:
	HFSHighLevelVolume(std::shared_ptr<HFSVolume> volume);

	uint32_t lastMountedVersion() const { return m_volume->lastMountedVersion(); }
	inline bool isHFSX() const { return m_volume->isHFSX(); }
	inline uint64_t volumeSize() const { return m_volume->volumeSize(); }

	const char* filesystemKind() const override { return "hfs"; }
	std::string volumeName() override { return m_volume->volumeName(); }
	uint32_t blockSize() const override { return m_volume->blockSize(); }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override { m_volume->usage(totalBytes, freeBytes); }
	bool itemCounts(uint32_t& files, uint32_t& folders) const override { m_volume->itemCounts(files, folders); return true; }

	// See exceptions.h for the list of possible exceptions
	std::map<std::string, struct stat> listDirectory(const std::string& path) override;
	std::vector<std::string> listXattr(const std::string& path) override;
	std::vector<uint8_t> getXattr(const std::string& path, const std::string& xattrName) override;
private:
	struct stat statPath(const std::string& path) override;
	std::shared_ptr<Reader> openPath(const std::string& path) override;
	std::shared_ptr<Reader> resourceFork(const std::string& path) override;
	std::shared_ptr<Reader> resourceFork(const HFSPlusCatalogFile& file);
	void hfs_nativeToStat(const HFSPlusCatalogFileOrFolder& ff, struct stat* stat, bool resourceFork = false);
	void hfs_nativeToStat_decmpfs(const HFSPlusCatalogFileOrFolder& ff, struct stat* stat, bool resourceFork = false);
	decmpfs_disk_header* get_decmpfs(HFSCatalogNodeID cnid, std::vector<uint8_t>& holder);
private:
	std::shared_ptr<HFSVolume> m_volume;
	std::unique_ptr<HFSCatalogBTree> m_tree;
};

#endif
