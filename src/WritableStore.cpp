// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "WritableStore.h"
#include "FileReader.h"
#include "be.h"
#include <libxml/parser.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#ifdef __linux__
#include <linux/falloc.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

namespace
{
constexpr int32_t SparseHeaderSize = 4096;
constexpr uint64_t SectorSize = 512;
constexpr uint64_t MaxLength = std::numeric_limits<off_t>::max();

struct Descriptor
{
	explicit Descriptor(int fd) : fd(fd) {}
	~Descriptor() { if (fd >= 0) close(fd); }
	Descriptor(const Descriptor&) = delete;
	Descriptor& operator=(const Descriptor&) = delete;
	const int fd;
};

[[noreturn]] void fail(const char* operation)
{
	throw StorageError(errno, operation);
}

int opened(int fd, const char* operation)
{
	if (fd < 0)
		fail(operation);
	return fd;
}

uint64_t fileLength(int fd, bool regular = true)
{
	struct stat info;
	if (fstat(fd, &info) < 0)
		fail("Stat image");
	if ((regular && !S_ISREG(info.st_mode)) || info.st_size < 0)
		throw StorageError(EIO, "Invalid backing file");
	return info.st_size;
}

void lockImage(int fd, int mode)
{
	int result;
	do result = flock(fd, mode | LOCK_NB); while (result < 0 && errno == EINTR);
	if (result < 0)
	{
		if (errno == EWOULDBLOCK)
			throw StorageError(EBUSY, "Image is locked (EBUSY)");
		// A reader needs no lock where the file system has none: then nothing can write to the image either.
		const bool none = errno == ENOLCK || errno == ENOSYS || errno == EINVAL || errno == ENOTSUP || errno == EOPNOTSUPP;
		if (none && mode == LOCK_SH)
			return;
		// NFS gives EBADF: it has no exclusive lock for a descriptor which was opened for reading.
		if (none || errno == EBADF)
			throw StorageError(EROFS, "The image cannot be locked for writing on its file system");
		fail("Lock image");
	}
}

void syncFile(int fd)
{
	int result;
	do result = fsync(fd); while (result < 0 && errno == EINTR);
	if (result < 0)
		fail("Flush image");
}

void resizeFile(int fd, uint64_t length)
{
	if (length > MaxLength)
		throw StorageError(EFBIG, "Image exceeds the backing file size limit");
	if (ftruncate(fd, length) < 0)
		fail("Resize image");
}

int32_t readFile(int fd, void* data, int32_t count, uint64_t offset)
{
	int32_t done = 0;
	while (done < count)
	{
		const auto n = pread(fd, static_cast<char*>(data) + done, count - done, offset + done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			fail("Read image");
		if (!n)
			break;
		done += n;
	}
	return done;
}

void writeFile(int fd, const void* data, int32_t count, uint64_t offset)
{
	int32_t done = 0;
	while (done < count)
	{
		const auto n = pwrite(fd, static_cast<const char*>(data) + done, count - done, offset + done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			fail("Write image");
		if (!n)
			throw StorageError(EIO, "Short image write");
		done += n;
	}
}

class RawStore : public WritableStore
{
public:
	explicit RawStore(int fd, std::shared_ptr<void> lock = {})
		: m_fd(fd), m_lock(std::move(lock)), m_size(fileLength(fd))
	{
		if (!m_lock)
			lockImage(fd, LOCK_EX);
	}
	int32_t read(void* data, int32_t count, uint64_t offset) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (count <= 0 || offset >= m_size)
			return 0;
		return readFile(m_fd.fd, data, std::min<uint64_t>(count, m_size - offset), offset);
	}
	uint64_t length() override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_size;
	}
	void write(const void* data, int32_t count, uint64_t offset) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (count < 0 || offset > m_size || uint64_t(count) > m_size - offset)
			throw StorageError(ENOSPC, "Write outside image");
		writeFile(m_fd.fd, data, count, offset);
	}
	void zero(uint64_t offset, uint64_t count) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (offset > m_size || count > m_size - offset)
			throw StorageError(ENOSPC, "Zero range outside image");
#ifdef __linux__
		// Deallocate full host blocks where the backing filesystem supports holes.
		if (count >= 4096)
		{
			int result;
			do result = fallocate(m_fd.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, count);
			while (result < 0 && errno == EINTR);
			if (!result)
				return;
			if (errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL)
				fail("Clear backing file range");
		}
#endif
		static const char bytes[262144]{};
		while (count)
		{
			const int32_t n = std::min<uint64_t>(count, sizeof(bytes));
			writeFile(m_fd.fd, bytes, n, offset);
			offset += n;
			count -= n;
		}
	}
	void grow(uint64_t bytes) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (bytes < m_size)
			throw StorageError(EINVAL, "Cannot shrink image");
		resizeFile(m_fd.fd, bytes);
		m_size = bytes;
	}
	void flush() override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		syncFile(m_fd.fd);
	}
private:
	Descriptor m_fd;
	std::shared_ptr<void> m_lock;
	std::mutex m_mutex;
	uint64_t m_size;
};

bool allZeros(const char* data, int32_t count)
{
	static const char zeros[4096] = {};
	while (count)
	{
		const int32_t chunk = std::min<int32_t>(count, sizeof(zeros));
		if (memcmp(data, zeros, chunk) != 0)
			return false;
		data += chunk;
		count -= chunk;
	}
	return true;
}

class BandedStore : public WritableStore
{
public:
	int32_t read(void* data, int32_t count, uint64_t offset) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (count <= 0 || offset >= m_size)
			return 0;
		count = std::min<uint64_t>(count, m_size - offset);
		for (int32_t done = 0; done < count;)
		{
			const uint64_t within = offset % m_bandSize;
			const int32_t n = std::min<uint64_t>(count - done, m_bandSize - within);
			char* dest = static_cast<char*>(data) + done;
			const int32_t read = readBand(offset / m_bandSize, within, dest, n);
			memset(dest + read, 0, n - read);
			done += n;
			offset += n;
		}
		return count;
	}
	uint64_t length() override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_size;
	}
	void write(const void* data, int32_t count, uint64_t offset) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!writable())
			throw StorageError(EROFS, "Read-only image");
		if (count < 0 || offset > m_size || uint64_t(count) > m_size - offset)
			throw StorageError(ENOSPC, "Write outside image");
		for (int32_t done = 0; done < count;)
		{
			const uint64_t within = offset % m_bandSize;
			const int32_t n = std::min<uint64_t>(count - done, m_bandSize - within);
			writeBand(offset / m_bandSize, within, static_cast<const char*>(data) + done, n);
			done += n;
			offset += n;
		}
	}
	void grow(uint64_t bytes) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!writable())
			throw StorageError(EROFS, "Read-only image");
		if (bytes < m_size || !bytes || bytes % SectorSize)
			throw StorageError(EINVAL, "Invalid sparse image length");
		if (bytes != m_size)
		{
			growImage(bytes);
			m_size = bytes;
		}
	}
	void flush() override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (writable())
			syncImage();
	}
protected:
	uint64_t m_size = 0, m_bandSize = 0;
private:
	virtual bool writable() const = 0;
	virtual int32_t readBand(uint64_t band, uint64_t offset, char* data, int32_t count) = 0;
	virtual void writeBand(uint64_t band, uint64_t offset, const char* data, int32_t count) = 0;
	virtual void growImage(uint64_t size) = 0;
	virtual void syncImage() = 0;
	std::mutex m_mutex;
};

class SparseStore : public BandedStore
{
public:
	SparseStore(std::shared_ptr<Reader> reader, std::shared_ptr<WritableStore> file)
		: m_reader(std::move(reader)), m_file(std::move(file))
	{
		// The layout was observed in images made by macOS 10.14.4.
		const uint64_t physical = m_reader->length();
		if (physical > MaxLength)
			throw StorageError(EFBIG, "Sparse image exceeds the file limit");
		readIndex(0, physical);
		const uint64_t sectors = word<uint64_t>(28);
		const uint32_t hasBands = word<uint32_t>(12);
		m_bandSize = uint64_t(word<uint32_t>(8)) * SectorSize;
		if (word<uint32_t>(4) != 3 || hasBands > 1 || !sectors ||
			sectors > MaxLength / SectorSize || word<uint32_t>(16) != uint32_t(sectors) || !m_bandSize)
			throw StorageError(EIO, "Invalid sparse image geometry");
		m_size = sectors * SectorSize;
		const uint64_t bands = (m_size - 1) / m_bandSize + 1;
		for (;;)
		{
			const bool first = m_indexOffset == 0;
			const uint64_t next = word<uint64_t>(first ? 20 : 12);
			if (next && (next < slotOffset(slotCount()) || next > physical ||
				physical - next < SparseHeaderSize))
				throw StorageError(EIO, "Invalid sparse image index chain");

			for (uint32_t slot = 0; slot < slotCount(); ++slot)
			{
				const uint32_t band = word<uint32_t>(tableOffset() + slot * 4);
				if (!band)
					continue;
				const uint64_t at = slotOffset(slot);
				if (!hasBands || band > bands || at >= physical || (next && at >= next) ||
					m_slots.size() >= MaxBands || !m_slots.emplace(band - 1, at).second)
					throw StorageError(EIO, "Invalid or duplicate sparse image band");
			}
			if (!next)
				break;
			// A successor can only start after the entire preceding slot area.
			if (m_indexNumber == MaxIndexes)
				throw StorageError(EFBIG, "Sparse image index chain exceeds the reader limit");
			readIndex(next, physical);
			if (word<uint32_t>(4) != m_indexNumber++ || word<uint32_t>(8) != 1)
				throw StorageError(EIO, "Invalid sparse image index number");
		}
	}
	static std::array<char, SparseHeaderSize> header(uint64_t size, uint64_t bandSize)
	{
		if (!size || size % SectorSize || !bandSize || bandSize % SectorSize ||
			size > MaxLength || bandSize / SectorSize > UINT32_MAX ||
			(size - 1) / bandSize >= UINT32_MAX)
			throw StorageError(EINVAL, "Invalid sparse image geometry");
		std::array<char, SparseHeaderSize> bytes{};
		memcpy(bytes.data(), "sprs", 4);
		put(bytes, 4, uint32_t(3));
		put(bytes, 8, uint32_t(bandSize / SectorSize));
		put(bytes, 16, uint32_t(size / SectorSize));
		put(bytes, 28, size / SectorSize);
		return bytes;
	}
private:
	using Index = std::array<char, SparseHeaderSize>;
	static constexpr size_t MaxBands = 4 * 1024 * 1024;
	static constexpr uint32_t MaxIndexes = 65536;

	bool writable() const override { return bool(m_file); }
	uint32_t tableOffset() const { return m_indexOffset ? 56 : 64; }
	uint32_t slotCount() const { return (SparseHeaderSize - tableOffset()) / 4; }

	template<typename T> T word(size_t offset) const
	{
		T value;
		memcpy(&value, m_index.data() + offset, sizeof(value));
		return be(value);
	}

	template<typename T> static void put(Index& index, size_t offset, T value)
	{
		value = be(value);
		memcpy(index.data() + offset, &value, sizeof(value));
	}

	void readIndex(uint64_t offset, uint64_t physical)
	{
		if (offset > physical || physical - offset < SparseHeaderSize ||
			m_reader->read(m_index.data(), m_index.size(), offset) != SparseHeaderSize ||
			memcmp(m_index.data(), "sprs", 4))
			throw StorageError(EIO, "Invalid sparse image index block");
		m_indexOffset = offset;
	}

	uint64_t slotOffset(uint32_t slot) const
	{
		const uint64_t base = m_indexOffset + SparseHeaderSize;
		if (slot > (MaxLength - base) / m_bandSize)
			throw StorageError(EFBIG, "Sparse image band offset exceeds the file limit");
		return base + uint64_t(slot) * m_bandSize;
	}

	int32_t readBand(uint64_t band, uint64_t offset, char* data, int32_t count) override
	{
		const auto slot = m_slots.find(band);
		if (slot == m_slots.end())
			return 0;
		const uint64_t length = m_reader->length();
		if (slot->second >= length)
			throw StorageError(EIO, "Sparse image band is outside the file");
		if (offset >= length - slot->second)
			return 0;
		const int32_t n = m_reader->read(data, count, slot->second + offset);
		if (n < 0 || n > count)
			throw StorageError(EIO, "Cannot read sparse image band");
		return n;
	}

	void writeBand(uint64_t band, uint64_t offset, const char* data, int32_t count) override
	{
		const auto slot = m_slots.find(band);
		if (slot != m_slots.end())
		{
			const uint64_t base = slot->second;
			if (offset + count > MaxLength - base)
				throw StorageError(EFBIG, "Sparse image band exceeds the file limit");
			const uint64_t at = base + offset;
			if (m_file->length() < at + count)
				m_file->grow(at + count);
			m_file->write(data, count, at);
			return;
		}
		if (allZeros(data, count))
			return;
		if (band >= UINT32_MAX || m_slots.size() >= MaxBands)
			throw StorageError(EFBIG, "Sparse image band exceeds the writer limit");

		uint32_t freeSlot = m_freeSlot;
		while (freeSlot < slotCount() && word<uint32_t>(tableOffset() + freeSlot * 4))
			++freeSlot;
		uint64_t next = 0, begin = 0;
		if (freeSlot == slotCount())
		{
			if (m_indexNumber == MaxIndexes)
				throw StorageError(EFBIG, "Sparse image index chain exceeds the writer limit");
			next = slotOffset(freeSlot);
			if (next > MaxLength - SparseHeaderSize)
				throw StorageError(EFBIG, "Sparse image index exceeds the file limit");
			begin = next + SparseHeaderSize;
		}
		else
			begin = slotOffset(freeSlot);
		if (m_bandSize > MaxLength - begin)
			throw StorageError(EFBIG, "Sparse image band exceeds the file limit");

		const auto inserted = m_slots.emplace(band, begin);
		try
		{
			const uint64_t end = begin + m_bandSize;
			const uint64_t oldLength = m_file->length();
			if (oldLength < end)
				m_file->grow(end);
			if (oldLength > begin)
				m_file->zero(begin, std::min(oldLength, end) - begin);
			m_file->write(data, count, begin + offset);

			if (next)
			{
				Index index{};
				memcpy(index.data(), "sprs", 4);
				put(index, 4, m_indexNumber);
				put(index, 8, uint32_t(1));
				put(index, 56, uint32_t(band + 1));
				m_file->write(index.data(), index.size(), next);
				const uint64_t link = be(next);
				m_file->write(&link, sizeof(link), m_indexOffset + (m_indexOffset ? 12 : 20));
				m_index = index;
				m_indexOffset = next;
				++m_indexNumber;
				m_freeSlot = 1;
			}
			else
			{
				if (!m_indexOffset && !word<uint32_t>(12))
				{
					const uint32_t present = be(uint32_t(1));
					m_file->write(&present, sizeof(present), 12);
					put(m_index, 12, uint32_t(1));
				}
				const auto field = tableOffset() + freeSlot * 4;
				const uint32_t entry = be(uint32_t(band + 1));
				m_file->write(&entry, sizeof(entry), m_indexOffset + field);
				put(m_index, field, uint32_t(band + 1));
				m_freeSlot = freeSlot + 1;
			}
		}
		catch (...)
		{
			m_slots.erase(inserted.first);
			throw;
		}
	}

	void growImage(uint64_t bytes) override
	{
		header(bytes, m_bandSize);
		std::array<char, 20> fields{};
		if (m_reader->read(fields.data(), fields.size(), 16) != int32_t(fields.size()))
			throw StorageError(EIO, "Cannot read sparse image size");
		const uint64_t sectors = be(bytes / SectorSize);
		const uint32_t low = be(uint32_t(bytes / SectorSize));
		memcpy(fields.data(), &low, sizeof(low));
		memcpy(fields.data() + 12, &sectors, sizeof(sectors));
		m_file->write(fields.data(), fields.size(), 16);
		if (!m_indexOffset)
			memcpy(m_index.data() + 16, fields.data(), fields.size());
	}
	void syncImage() override { m_file->flush(); }

	std::shared_ptr<Reader> m_reader;
	std::shared_ptr<WritableStore> m_file;
	Index m_index;
	uint64_t m_indexOffset = 0;
	uint32_t m_indexNumber = 0, m_freeSlot = 0;
	std::map<uint32_t, uint64_t> m_slots;
};

std::string xmlText(xmlNode* node)
{
	if (!node || !node->children || node->children->next || node->children->type != XML_TEXT_NODE)
		throw StorageError(EIO, "Invalid sparse bundle property");
	return reinterpret_cast<const char*>(node->children->content);
}

uint64_t decimal(const std::string& text)
{
	uint64_t number = 0;
	if (text.empty())
		throw StorageError(EIO, "Missing sparse bundle number");
	for (char ch : text)
	{
		if (ch < '0' || ch > '9' || number > (MaxLength - (ch - '0')) / 10)
			throw StorageError(EIO, "Invalid sparse bundle number");
		number = number * 10 + (ch - '0');
	}
	return number;
}

bool element(xmlNode* node, const char* name)
{
	return node && node->type == XML_ELEMENT_NODE && xmlStrEqual(node->name, BAD_CAST name);
}

xmlNode* nextElement(xmlNode* node)
{
	for (; node && node->type != XML_ELEMENT_NODE; node = node->next) {}
	return node;
}

class BundleStore : public BandedStore
{
public:
	BundleStore(int directory, bool write, bool create, uint64_t size, uint64_t bandSize,
		std::shared_ptr<void> lock = {})
		: m_directory(directory), m_write(write), m_lock(std::move(lock))
	{
		if (m_write && !m_lock)
		{
			m_token.reset(new Descriptor(opened(openat(directory, "token",
				O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0644),
				"Open writable sparse bundle token")));
			fileLength(m_token->fd);
			lockImage(m_token->fd, LOCK_EX);
		}
		if (m_write && faccessat(directory, ".", W_OK | X_OK, 0) < 0)
			fail("Sparse bundle directory is not writable");
		if (create)
		{
			if (mkdirat(directory, "bands", 0755) < 0)
				fail("Create sparse bundle bands directory");
			m_bandSize = bandSize;
			m_size = size;
			writeInfo(size, true);
		}
		else
			readInfo();
		m_bands.reset(new Descriptor(opened(openat(directory, "bands",
			O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), "Open sparse bundle bands directory")));
		if (m_write && faccessat(m_bands->fd, ".", W_OK | X_OK, 0) < 0)
			fail("Sparse bundle bands directory is not writable");
	}
private:
	bool writable() const override { return m_write; }

	void readInfo()
	{
		// Sparse bundles made by macOS 10.14.4 have these properties. Never resolve external XML entities.
		Descriptor fd(opened(openat(m_directory.fd, "Info.plist", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC),
			"Open sparse bundle property list"));
		const uint64_t length = fileLength(fd.fd);
		if (!length || length > 65536)
			throw StorageError(EIO, "Invalid sparse bundle property list length");
		std::string bytes(length, '\0');
		if (readFile(fd.fd, &bytes[0], bytes.size(), 0) != int32_t(bytes.size()))
			throw StorageError(EIO, "Short sparse bundle property list");
		std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(xmlReadMemory(bytes.data(), bytes.size(),
			"Info.plist", nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
		if (!doc || (doc->intSubset && doc->intSubset->children))
			throw StorageError(EIO, "Invalid sparse bundle property list");
		xmlNode* root = xmlDocGetRootElement(doc.get());
		xmlNode* dict = element(root, "plist") ? nextElement(root->children) : nullptr;
		if (!element(dict, "dict") || nextElement(dict->next))
			throw StorageError(EIO, "Invalid sparse bundle dictionary");
		unsigned seen = 0;
		for (xmlNode* key = nextElement(dict->children); key;)
		{
			xmlNode* value = nextElement(key->next);
			if (!element(key, "key") || !value)
				throw StorageError(EIO, "Invalid sparse bundle dictionary entry");
			const std::string name = xmlText(key);
			unsigned field = 0;
			if (name == "size" && element(value, "integer"))
			{
				m_size = decimal(xmlText(value));
				field = 1;
			}
			else if (name == "band-size" && element(value, "integer"))
			{
				m_bandSize = decimal(xmlText(value));
				field = 2;
			}
			else if (name == "bundle-backingstore-version" && element(value, "integer") && xmlText(value) == "1")
				field = 4;
			else if (name == "diskimage-bundle-type" && element(value, "string") &&
				xmlText(value) == "com.apple.diskimage.sparsebundle")
				field = 8;
			if (seen & field)
				throw StorageError(EIO, "Duplicate sparse bundle property");
			seen |= field;
			key = nextElement(value->next);
		}
		if (seen != 15 || !m_size || m_size % SectorSize || !m_bandSize || m_bandSize % SectorSize)
			throw StorageError(EIO, "Unsupported sparse bundle properties");
	}
	void writeInfo(uint64_t bytes, bool create)
	{
		const std::string text = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			"<plist version=\"1.0\"><dict>\n"
			"<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>\n"
			"<key>band-size</key><integer>" + std::to_string(m_bandSize) + "</integer>\n"
			"<key>bundle-backingstore-version</key><integer>1</integer>\n"
			"<key>diskimage-bundle-type</key><string>com.apple.diskimage.sparsebundle</string>\n"
			"<key>size</key><integer>" + std::to_string(bytes) + "</integer>\n"
			"</dict></plist>\n";
		for (const char* name : {"Info.bckup", "Info.plist"})
		{
			if (create)
			{
				Descriptor fd(opened(openat(m_directory.fd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644),
					"Create sparse bundle property list"));
				writeFile(fd.fd, text.data(), text.size(), 0);
				continue;
			}
			const std::string staging = std::string(name) + ".new";
			Descriptor fd(opened(openat(m_directory.fd, staging.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
				0644), "Create replacement sparse bundle property list"));
			try
			{
				writeFile(fd.fd, text.data(), text.size(), 0);
				syncFile(fd.fd);
				if (renameat(m_directory.fd, staging.c_str(), m_directory.fd, name) < 0)
					fail("Replace sparse bundle property list");
			}
			catch (...)
			{
				unlinkat(m_directory.fd, staging.c_str(), 0);
				throw;
			}
		}
	}
	static std::string bandName(uint64_t band)
	{
		char name[17];
		snprintf(name, sizeof(name), "%llx", static_cast<unsigned long long>(band));
		return name;
	}
	int32_t readBand(uint64_t band, uint64_t offset, char* data, int32_t count) override
	{
		Descriptor fd(openat(m_bands->fd, bandName(band).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
		if (fd.fd < 0 && errno == ENOENT)
			return 0;
		opened(fd.fd, "Open sparse bundle band");
		if (fileLength(fd.fd) > m_bandSize)
			throw StorageError(EIO, "Oversized sparse bundle band");
		return readFile(fd.fd, data, count, offset);
	}
	void writeBand(uint64_t band, uint64_t offset, const char* data, int32_t count) override
	{
		const auto name = bandName(band);
		const int flags = O_RDWR | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC;
		int bandFd = openat(m_bands->fd, name.c_str(), flags);
		if (bandFd < 0 && errno == ENOENT)
		{
			if (allZeros(data, count))
				return;
			bandFd = openat(m_bands->fd, name.c_str(), flags | O_CREAT | O_EXCL, 0644);
		}
		Descriptor fd(opened(bandFd, "Open sparse bundle band for writing"));
		if (fileLength(fd.fd) > m_bandSize)
			throw StorageError(EIO, "Oversized sparse bundle band");
		m_unsynced.insert(band);
		writeFile(fd.fd, data, count, offset);
	}
	void growImage(uint64_t size) override
	{
		if (size > MaxLength)
			throw StorageError(EFBIG, "Sparse bundle is too large");
		writeInfo(size, false);
	}
	void syncImage() override
	{
		for (auto band = m_unsynced.begin(); band != m_unsynced.end();)
		{
			Descriptor file(opened(openat(m_bands->fd, bandName(*band).c_str(),
				O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC), "Open sparse bundle band for flush"));
			fileLength(file.fd);
			syncFile(file.fd);
			band = m_unsynced.erase(band);
		}
		syncFile(m_bands->fd);
		for (const char* name : {"Info.bckup", "Info.plist"})
		{
			Descriptor info(openat(m_directory.fd, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
			if (info.fd < 0 && errno == ENOENT && name[5] == 'b')
				continue;
			opened(info.fd, "Open sparse bundle property list for flush");
			fileLength(info.fd);
			syncFile(info.fd);
		}
		syncFile(m_directory.fd);
	}

	Descriptor m_directory;
	bool m_write;
	std::shared_ptr<void> m_lock;
	std::unique_ptr<Descriptor> m_bands, m_token;
	std::set<uint64_t> m_unsynced;
};
}

void WritableStore::zero(uint64_t offset, uint64_t count)
{
	const uint64_t size = length();
	if (offset > size || count > size - offset)
		throw StorageError(ENOSPC, "Zero range outside image");
	static const char bytes[262144]{};
	while (count)
	{
		const int32_t n = std::min<uint64_t>(count, sizeof(bytes));
		write(bytes, n, offset);
		offset += n;
		count -= n;
	}
}

std::shared_ptr<WritableStore> WritableStore::create(const std::string& path, StoreFormat format,
	uint64_t length, uint64_t bandSize)
{
	if (length > MaxLength)
		throw StorageError(EFBIG, "Image exceeds the backing file size limit");
	if (format != StoreFormat::Raw && format != StoreFormat::SparseImage && format != StoreFormat::SparseBundle)
		throw StorageError(EINVAL, "Unknown image format");
	if (format == StoreFormat::SparseBundle)
	{
		if (!bandSize)
			bandSize = 8 * 1024 * 1024;
		if (!length || length % SectorSize || bandSize % SectorSize || bandSize > MaxLength)
			throw StorageError(EINVAL, "Invalid sparse bundle geometry");
		if (mkdir(path.c_str(), 0755) < 0)
			fail("Create sparse bundle");
		return std::make_shared<BundleStore>(
			opened(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), "Open new sparse bundle"),
			true, true, length, bandSize);
	}

	std::array<char, SparseHeaderSize> header{};
	if (format == StoreFormat::SparseImage)
	{
		if (!length)
			throw StorageError(EINVAL, "Empty sparse image");
		if (!bandSize)
			bandSize = 1024 * 1024;
		header = SparseStore::header(length, bandSize);
	}
	auto file = std::make_shared<RawStore>(opened(::open(path.c_str(),
		O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644), "Create image"));
	if (format == StoreFormat::Raw)
	{
		file->grow(length);
		return file;
	}
	file->grow(header.size());
	file->write(header.data(), header.size(), 0);
	return std::make_shared<SparseStore>(file, file);
}

std::shared_ptr<WritableStore> WritableStore::open(const std::string& path)
{
	StoreFormat format;
	return open(path, format);
}

std::shared_ptr<WritableStore> WritableStore::open(const std::string& path, StoreFormat& format)
{
	struct stat info;
	if (stat(path.c_str(), &info) < 0)
		fail("Find image");
	if (S_ISDIR(info.st_mode))
	{
		format = StoreFormat::SparseBundle;
		return std::make_shared<BundleStore>(opened(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC),
			"Open sparse bundle"), true, false, 0, 0);
	}
	auto file = std::make_shared<RawStore>(opened(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC),
		"Open image for writing"));
	char magic[4];
	if (file->read(magic, sizeof(magic), 0) == sizeof(magic) && !memcmp(magic, "sprs", 4))
	{
		format = StoreFormat::SparseImage;
		return std::make_shared<SparseStore>(file, file);
	}
	format = StoreFormat::Raw;
	return file;
}

namespace
{
void sameImage(int first, int second)
{
	struct stat a, b;
	if (fstat(first, &a) || fstat(second, &b))
		fail("Stat image");
	if (a.st_dev != b.st_dev || a.st_ino != b.st_ino)
		throw StorageError(ESTALE, "Image was replaced during open");
}
}

std::shared_ptr<WritableStore> WritableStore::openChecked(const std::string& path, const Admission& admit,
	int expectedDescriptor)
{
	auto original = std::make_shared<Descriptor>(
		opened(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC), "Open image"));
	if (expectedDescriptor >= 0)
		sameImage(original->fd, expectedDescriptor);
	struct stat info;
	if (fstat(original->fd, &info) != 0)
		fail("Stat image");
	if (S_ISDIR(info.st_mode))
	{
		auto token = std::make_shared<Descriptor>(opened(openat(original->fd, "token",
			O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC), "Open sparse bundle token"));
		fileLength(token->fd);
		lockImage(token->fd, LOCK_EX);
		admit(openSparseBundle(original->fd), StoreFormat::SparseBundle);
		if (faccessat(original->fd, "token", W_OK, 0))
			fail("Sparse bundle token is not writable");
		return std::make_shared<BundleStore>(
			opened(fcntl(original->fd, F_DUPFD_CLOEXEC, 0), "Duplicate bundle directory"),
			true, false, 0, 0, token);
	}
	fileLength(original->fd);
	lockImage(original->fd, LOCK_EX);
	auto file = std::make_shared<FileReader>(original->fd);
	auto sparse = openSparseImage(file);
	admit(sparse ? sparse : file, sparse ? StoreFormat::SparseImage : StoreFormat::Raw);
	Descriptor writable(opened(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC), "Open image for writing"));
	sameImage(original->fd, writable.fd);
	auto raw = std::make_shared<RawStore>(
		opened(fcntl(writable.fd, F_DUPFD_CLOEXEC, 0), "Duplicate writable image"), original);
	return sparse ? std::make_shared<SparseStore>(raw, raw) : std::shared_ptr<WritableStore>(raw);
}

std::shared_ptr<Reader> openSparseImage(const std::shared_ptr<Reader>& file)
{
	char magic[4];
	if (file->read(magic, sizeof(magic), 0) != sizeof(magic) || memcmp(magic, "sprs", 4))
		return nullptr;
	return std::make_shared<SparseStore>(file, nullptr);
}

std::shared_ptr<Reader> openSparseBundle(int directory)
{
	return std::make_shared<BundleStore>(opened(fcntl(directory, F_DUPFD_CLOEXEC, 0), "Duplicate sparse bundle directory"),
		false, false, 0, 0);
}

std::shared_ptr<void> lockImageForMount(int fd, bool directory, bool exclusive)
{
	std::unique_ptr<Descriptor> lock(new Descriptor(opened(directory ?
		openat(fd, "token", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) :
		fcntl(fd, F_DUPFD_CLOEXEC, 0), "Open image mount lock")));
	if (directory)
		fileLength(lock->fd);
	lockImage(lock->fd, exclusive ? LOCK_EX : LOCK_SH);
	return std::shared_ptr<Descriptor>(std::move(lock));
}
