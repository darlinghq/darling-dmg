#include "DMGDisk.h"
#include <algorithm>
#include <stdexcept>
#include <unistd.h>
#include "be.h"
#include <iostream>
#include <cstring>
#include <memory>
#include <sstream>
#include "DMGPartition.h"
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "CachedReader.h"
#include "SubReader.h"
#include "ResourceFork.h"
#include "exceptions.h"

size_t DMGDisk::cachedBlocks(uint64_t memory)
{
	// 1/128 of the memory of the machine, between 32 and 160 MB: a mounted image keeps what it uses until it was
	// unused for a while (see main-fuse.cpp), also when memory is short, unlike the page cache above it. A smaller cache makes the first read of a file slower, as compressed
	// runs are expanded again; what was read once comes from the page cache. 32 MB hold on to the runs being read.
	const uint64_t blocks = memory / 128 / CacheZone::BLOCK_SIZE;
	return size_t(std::min<uint64_t>(std::max<uint64_t>(blocks, 8000), 40000));
}

static uint64_t physicalMemory()
{
	const long pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
	return pages > 0 && pageSize > 0 ? uint64_t(pages) * uint64_t(pageSize) : UINT64_MAX; // unknown: the full size
}

DMGDisk::DMGDisk(std::shared_ptr<Reader> reader)
	: m_reader(reader), m_kolyXML(nullptr, xmlFreeDoc), m_zone(cachedBlocks(physicalMemory()))
{
	uint64_t offset = m_reader->length();

	if (offset < 512)
		throw io_error("File to small to be a DMG");

	offset -= 512;

	if (m_reader->read(&m_udif, sizeof(m_udif), offset) != sizeof(m_udif))
		throw io_error("Cannot read the KOLY block");

	if (be(m_udif.fUDIFSignature) != UDIF_SIGNATURE)
		throw io_error("Invalid KOLY block signature");
	
	loadKoly(m_udif);
}

DMGDisk::~DMGDisk() = default;

bool DMGDisk::isDMG(std::shared_ptr<Reader> reader)
{
	const uint64_t length = reader->length();
	if (length < 512)
		return false;
	const uint64_t offset = length - 512;
	decltype(UDIFResourceFile::fUDIFSignature) sig = 0;

	reader->read(&sig, sizeof(sig), offset);
	return be(sig) == UDIF_SIGNATURE;
}

void DMGDisk::loadKoly(const UDIFResourceFile& koly)
{
	std::unique_ptr<char[]> xmlData;
	uint64_t offset, length;
	bool simpleWayOK = false;

	offset = be(koly.fUDIFXMLOffset);
	length = be(koly.fUDIFXMLLength);

	if (length == 0 && koly.fUDIFRsrcForkLength != 0)
		loadResourceFork(koly);
	else
	{
		const uint64_t trailer = m_reader->length() - sizeof(koly);
		if (!length || length > 32 * 1024 * 1024 || offset > trailer || length > trailer - offset)
			throw io_error("Invalid UDIF property list range");
		xmlData.reset(new char[length]);
		if (m_reader->read(xmlData.get(), length, offset) != int32_t(length))
			throw io_error("Short read of UDIF property list");
		m_kolyXML.reset(xmlReadMemory(xmlData.get(), length, nullptr, nullptr, XML_PARSE_NONET));
		if (!m_kolyXML || (m_kolyXML->intSubset && m_kolyXML->intSubset->children))
			throw io_error("Invalid UDIF property list");
	}

//#if 0 // Asian copies of OS X put crap UTF characters into XML data making type/name parsing unreliable
	std::unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> xpathContext(
		xmlXPathNewContext(m_kolyXML.get()), xmlXPathFreeContext);

	// select all partition dictionaries with partition ID >= 0
	std::unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> xpathObj(
		xmlXPathEvalExpression((const xmlChar*) "/plist/dict/key[text()='resource-fork']/following-sibling::dict[1]/key[text()='blkx']"
			"/following-sibling::array[1]/dict[key[text()='ID']/following-sibling::string[1][text() >= 0]]", xpathContext.get()),
		xmlXPathFreeObject);

	if (xpathObj && xpathObj->nodesetval)
		simpleWayOK = loadPartitionElements(xpathContext.get(), xpathObj->nodesetval);
//#else
	
	if (!simpleWayOK)
	{
		std::shared_ptr<Reader> rm1, r1;
		PartitionedDisk* pdisk;

		rm1 = readerForKolyBlock(-1);

		if (rm1)
		{
			if (AppleDisk::isAppleDisk(rm1))
			{
				r1 = readerForKolyBlock(0); // TODO: this is not always partition 0
				pdisk = new AppleDisk(rm1, r1);
			}
			else if (GPTDisk::isGPTDisk(rm1))
			{
				r1 = readerForKolyBlock(1);
				if (!r1)
					throw io_error("Missing GPT partition table");
				pdisk = new GPTDisk(rm1, r1);
			}
			else
				throw function_not_implemented_error("Unknown partition table type");

			m_partitions = pdisk->partitions();

			delete pdisk;
		}	
	}
//#endif
}

static std::string base64Encode(const std::vector<uint8_t>& data)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string result;

	for (size_t i = 0; i < data.size(); i += 3)
	{
		uint32_t bits = data[i] << 16;
		if (i + 1 < data.size())
			bits |= data[i + 1] << 8;
		if (i + 2 < data.size())
			bits |= data[i + 2];
		result += digits[(bits >> 18) & 63];
		result += digits[(bits >> 12) & 63];
		result += i + 1 < data.size() ? digits[(bits >> 6) & 63] : '=';
		result += i + 2 < data.size() ? digits[bits & 63] : '=';
	}
	return result;
}

// Resource types and names are Mac OS Roman; the block tables' names are ASCII, and anything else becomes '?'
static std::string asciiOnly(const std::string& text)
{
	std::string result = text;

	for (char& c : result)
	{
		if (c < ' ' || c > '~')
			c = '?';
	}
	return result;
}

// Turns the resource fork into the "resource-fork" dictionary that a newer image has as its XML property list
void DMGDisk::loadResourceFork(const UDIFResourceFile& koly)
{
	const uint64_t offset = be(koly.fUDIFRsrcForkOffset), length = be(koly.fUDIFRsrcForkLength);

	if (offset > m_reader->length() || length > m_reader->length() - offset)
		throw io_error("The resource fork of the image is outside of the file");

	ResourceFork fork(std::make_shared<SubReader>(m_reader, offset, length));
	auto text = [](xmlNodePtr parent, const char* element, const std::string& content) {
		return xmlNewTextChild(parent, nullptr, BAD_CAST element, BAD_CAST content.c_str());
	};

	m_kolyXML.reset(xmlNewDoc(BAD_CAST "1.0"));
	xmlNodePtr plist = xmlNewNode(nullptr, BAD_CAST "plist");
	xmlDocSetRootElement(m_kolyXML.get(), plist);
	xmlNodePtr root = xmlNewChild(plist, nullptr, BAD_CAST "dict", nullptr);
	text(root, "key", "resource-fork");
	xmlNodePtr types = xmlNewChild(root, nullptr, BAD_CAST "dict", nullptr);
	xmlNodePtr array = nullptr;
	uint32_t type = 0;

	for (const ResourceFork::Entry& entry : fork.entries())
	{
		if (!array || entry.type != type)
		{
			type = entry.type;
			const char name[] = { char(type >> 24), char(type >> 16), char(type >> 8), char(type) };
			text(types, "key", asciiOnly(std::string(name, 4)));
			array = xmlNewChild(types, nullptr, BAD_CAST "array", nullptr);
		}

		if (!entry.data)
			throw io_error("Cannot read a resource of the image");
		// a length beyond the fork is a damaged image, not a reason to allocate it
		if (entry.data->length() > length)
			throw io_error("A resource of the image is longer than its resource fork");

		std::vector<uint8_t> data(entry.data->length());
		if (!data.empty() && entry.data->read(data.data(), data.size(), 0) != int32_t(data.size()))
			throw io_error("Short read of a resource of the image");

		xmlNodePtr dict = xmlNewChild(array, nullptr, BAD_CAST "dict", nullptr);
		text(dict, "key", "Data");
		text(dict, "data", base64Encode(data));
		text(dict, "key", "ID");
		text(dict, "string", std::to_string(int16_t(entry.id)));
		text(dict, "key", "Name");
		text(dict, "string", asciiOnly(entry.name));
	}
}

bool DMGDisk::loadPartitionElements(xmlXPathContextPtr xpathContext, xmlNodeSetPtr nodes)
{
	for (int i = 0; i < nodes->nodeNr; i++)
	{
		xmlXPathObjectPtr xpathObj;
		Partition part{};

		if (nodes->nodeTab[i]->type != XML_ELEMENT_NODE)
			continue;

		xpathContext->node = nodes->nodeTab[i];

		// Prefer the CFName entry; images without one (older ones, for instance) carry the name in Name.
		// A string() expression always yields a result, so test for an empty string, not for a missing result.
		xpathObj = xmlXPathEvalExpression((const xmlChar*) "string(key[text()='CFName']/following-sibling::string)", xpathContext);

		if (!xpathObj || !xpathObj->stringval || !*xpathObj->stringval)
		{
			xmlXPathFreeObject(xpathObj);
			xpathObj = xmlXPathEvalExpression((const xmlChar*) "string(key[text()='Name']/following-sibling::string)", xpathContext);
		}

		if (!xpathObj || !xpathObj->stringval)
		{
			xmlXPathFreeObject(xpathObj);
			throw io_error("Invalid XML data, partition Name key not found");
		}

		if (BLKXTable* table = loadBLKXTableForPartition(i))
		{
			part.offset = be(table->firstSectorNumber) * 512;
			part.size = be(table->sectorCount) * 512;
			operator delete(table); // Allocated with operator new(size) in loadBLKXTableForPartition.
		}

		const bool parsed = parseNameAndType((const char*) xpathObj->stringval, part.name, part.type);
		xmlXPathFreeObject(xpathObj);
		if (!parsed && m_partitions.empty())
			return false;
		m_partitions.push_back(part);
	}
	
	return true;
}

bool DMGDisk::parseNameAndType(const std::string& nameAndType, std::string& name, std::string& type)
{
	// Format: "Apple (Apple_partition_map : 1)"
	size_t paren = nameAndType.find('(');
	size_t colon, space;

	if (paren == std::string::npos)
	{
		// No "(Type : N)" part, e.g. "Whole_Disk": the whole string is the name, the type is unknown (empty).
		name = nameAndType;
		type.clear();
		return true;
	}

	name = nameAndType.substr(0, paren-1);
	colon = nameAndType.find(':', paren);

	if (colon == std::string::npos)
		return false;

	type = nameAndType.substr(paren+1, (colon - paren) - 1);
	space = type.rfind(' ');
	
	if (space != std::string::npos && space == type.length()-1)
		type.resize(type.length() - 1); // remove space at the end
	
	return true;
}

BLKXTable* DMGDisk::loadBLKXTableForPartition(int index)
{
	xmlXPathContextPtr xpathContext;
	xmlXPathObjectPtr xpathObj;
	char expr[300];
	BLKXTable* rv = nullptr;

	sprintf(expr, "string(/plist/dict/key[text()='resource-fork']/following-sibling::dict[1]/key[text()='blkx']"
		"/following-sibling::array[1]/dict[key[text()='ID']/following-sibling::*[1][number(text()) = %d]]/key[text()='Data']/following-sibling::data)", index);

	xpathContext = xmlXPathNewContext(m_kolyXML.get());
	xpathObj = xmlXPathEvalExpression((const xmlChar*) expr, xpathContext);

	if (xpathObj && xpathObj->stringval && *xpathObj->stringval)
	{
		// load data from base64; a table that does not decode or is shorter than its runs is unusable
		std::vector<uint8_t> data;

		if (base64Decode((char*)xpathObj->stringval, data) && data.size() >= sizeof(BLKXTable))
		{
			const BLKXTable* table = reinterpret_cast<const BLKXTable*>(data.data());
			if ((data.size() - sizeof(BLKXTable)) / sizeof(BLKXRun) >= be(table->blocksRunCount))
			{
				rv = static_cast<BLKXTable*>(operator new(data.size()));
				memcpy(rv, data.data(), data.size());
			}
		}
	}

	xmlXPathFreeObject(xpathObj);
	xmlXPathFreeContext(xpathContext);
	
	return rv;
}

bool DMGDisk::resource(const std::string& type, int id, std::vector<uint8_t>& data)
{
	// Resource types are four printable characters (one of them may be a space); anything else cannot be
	// looked up through an XPath string literal and is not a resource type.
	if (type.size() != 4 || type.find_first_of("'\"") != std::string::npos)
		return false;

	std::string expr = "string(/plist/dict/key[text()='resource-fork']/following-sibling::dict[1]/key[text()='" + type
		+ "']/following-sibling::array[1]/dict[key[text()='ID']/following-sibling::string[1][text()='" + std::to_string(id)
		+ "']]/key[text()='Data']/following-sibling::data[1])";

	xmlXPathContextPtr xpathContext = xmlXPathNewContext(m_kolyXML.get());
	xmlXPathObjectPtr xpathObj = xmlXPathEvalExpression((const xmlChar*) expr.c_str(), xpathContext);
	bool found = false;

	data.clear();
	if (xpathObj && xpathObj->stringval && *xpathObj->stringval)
		found = base64Decode((char*) xpathObj->stringval, data);

	xmlXPathFreeObject(xpathObj);
	xmlXPathFreeContext(xpathContext);
	return found;
}

// Base64 (RFC 4648) as plists store <data>: whitespace anywhere is ignored, '=' padding ends the data.
bool DMGDisk::base64Decode(const std::string& input, std::vector<uint8_t>& output)
{
	uint32_t bits = 0;
	int bitCount = 0;

	output.clear();
	for (char c : input)
	{
		int value;
		if (c >= 'A' && c <= 'Z')
			value = c - 'A';
		else if (c >= 'a' && c <= 'z')
			value = c - 'a' + 26;
		else if (c >= '0' && c <= '9')
			value = c - '0' + 52;
		else if (c == '+')
			value = 62;
		else if (c == '/')
			value = 63;
		else if (c == '=')
			break;
		else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')
			continue;
		else
			return false;

		bits = (bits << 6) | value;
		bitCount += 6;
		if (bitCount >= 8)
		{
			bitCount -= 8;
			output.push_back(uint8_t(bits >> bitCount));
		}
	}
	return true;
}

std::shared_ptr<Reader> DMGDisk::readerForPartition(int index)
{
	if (index < 0 || size_t(index) >= m_partitions.size())
		throw io_error("Invalid UDIF partition number");
	// Partition data tables are numbered from -1 up; a damaged image may lack the one asked for.
	const int lastTableID = int(m_partitions.size()) + 256;

	for (int i = -1; i <= lastTableID; i++)
	{
		BLKXTable* table = loadBLKXTableForPartition(i);
		
		if (!table)
			continue;
		
		if (be(table->firstSectorNumber)*512 == m_partitions[index].offset)
		{
			std::stringstream partName;
			uint64_t l = m_reader->length();
			uint32_t data_offset = be(m_udif.fUDIFDataForkOffset);

			partName << "part-" << index;

			if (data_offset) {
				std::shared_ptr<Reader> r(new SubReader(m_reader,
					data_offset,
					m_reader->length() - data_offset));

				return std::shared_ptr<Reader>(
						new CachedReader(std::shared_ptr<Reader>(new DMGPartition(r, table)), &m_zone, partName.str())
						);
			} else {
				return std::shared_ptr<Reader>(
						new CachedReader(std::shared_ptr<Reader>(new DMGPartition(m_reader, table)), &m_zone, partName.str())
						);
			}
		}
		
		operator delete(table); // allocated with operator new(size) in loadBLKXTableForPartition
	}

	throw io_error("No usable partition data in the image");
}

std::shared_ptr<Reader> DMGDisk::readerForDiskStart()
{
	BLKXTable* table = loadBLKXTableForPartition(-1);
	if (!table || be(table->firstSectorNumber) != 0)
	{
		operator delete(table);
		return nullptr;
	}

	std::shared_ptr<Reader> data = m_reader;
	const uint64_t dataOffset = be(m_udif.fUDIFDataForkOffset);
	if (dataOffset)
		data.reset(new SubReader(m_reader, dataOffset, m_reader->length() - dataOffset));
	return std::make_shared<DMGPartition>(data, table);
}

std::shared_ptr<Reader> DMGDisk::readerForKolyBlock(int index)
{
	BLKXTable* table = loadBLKXTableForPartition(index);
	if (!table)
		return nullptr;
	return std::shared_ptr<Reader>(new DMGPartition(m_reader, table));
}
