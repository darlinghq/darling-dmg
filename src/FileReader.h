#ifndef FILEREADER_H
#define FILEREADER_H
#include "Reader.h"
#include <string>

class FileReader : public Reader
{
public:
	FileReader(const std::string& path);
	explicit FileReader(int fd);
	~FileReader();
	
	int32_t read(void* buf, int32_t count, uint64_t offset) override;
	uint64_t length() override;
	bool isDirectory() const;
	int duplicateDescriptor(int minimum = 0) const;
private:
	int m_fd;
};

#endif
