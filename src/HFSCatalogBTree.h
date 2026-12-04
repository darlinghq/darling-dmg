#ifndef HFSCATALOGBTREE_H
#define HFSCATALOGBTREE_H
#include "HFSBTree.h"
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <ctime>
#include "hfsplus.h"
#include "HFSBTreeNode.h"
#include "CacheZone.h"
#include <memory>

class HFSCatalogBTree : protected HFSBTree
{
public:
	// using HFSBTree::HFSBTree;
	HFSCatalogBTree(std::shared_ptr<HFSFork> fork, HFSVolume* volume, CacheZone* zone);

	int listDirectory(const std::string& path, std::map<std::string, std::shared_ptr<HFSPlusCatalogFileOrFolder>>& contents);
	
	std::shared_ptr<HFSPlusCatalogFileOrFolder> findHFSPlusCatalogFileOrFolderForParentIdAndName(HFSCatalogNodeID parentID, const std::string &elem);


	int stat(std::string path, HFSPlusCatalogFileOrFolder* s);
	int openFile(const std::string& path, std::shared_ptr<Reader>& forkOut, bool resourceFork = false);

	bool isCaseSensitive() const;

	// The volume's name as stored: the name of the root folder, UTF-8. HFS+ names may contain '/' (which POSIX
	// paths show as ':'); it is returned unchanged.
	std::string volumeName();
	
	// Debug only
	void dumpTree() const;

	static time_t appleToUnixTime(uint32_t apple);
protected:
	std::string readSymlink(HFSPlusCatalogFile* file);

private:
	void appendNameAndHFSPlusCatalogFileOrFolderFromLeafForParentId(std::shared_ptr<HFSBTreeNode> leafNodePtr, HFSCatalogNodeID cnid, std::map<std::string, std::shared_ptr<HFSPlusCatalogFileOrFolder>>& map);
	void appendNameAndHFSPlusCatalogFileOrFolderFromLeafForParentIdAndName(std::shared_ptr<HFSBTreeNode> leafNodePtr, HFSCatalogNodeID cnid, const std::string& name, std::map<std::string, std::shared_ptr<HFSPlusCatalogFileOrFolder>>& map);

static int caseInsensitiveComparator(const Key* indexKey, const Key* desiredKey);
	static int caseSensitiveComparator(const Key* indexKey, const Key* desiredKey);
	static int idOnlyComparator(const Key* indexKey, const Key* desiredKey);
	static void fixEndian(HFSPlusCatalogFileOrFolder& ff);
	static void replaceChars(std::string& str, char oldChar, char newChar);
	
	void dumpTree(int nodeIndex, int depth) const;
private:
	HFSVolume* m_volume;
	HFSCatalogNodeID m_hardLinkDirID;
	// Records found by stat(), by normalised path; emptied when it reaches this many
	static const size_t MAX_STAT_CACHE_ENTRIES = 65536;
	std::unordered_map<std::string, HFSPlusCatalogFileOrFolder> m_statCache;
};

#endif

