#ifndef UNICHAR_H
#define UNICHAR_H
#include <string>
#include <vector>
#include <unicode/umachine.h>
#include "hfsplus.h"
#include "be.h"

std::string UnicharToString(uint16_t length, const unichar* string);
uint16_t foldHFSPlus(uint16_t codeUnit);
// The form in which HFS+ stores a name: decomposed, except for the characters TN1150 exempts. False if ICU fails.
bool decomposeHFSPlus(const std::vector<UChar>& name, std::vector<UChar>& result);
std::string storedNameHFSPlus(const std::string& name);
bool EqualNoCase(const HFSString& str1, const std::string& str2);
bool EqualCase(const HFSString& str1, const std::string& str2);
// Returns the length of the string in unichars. Above maxLength, what is in out is not complete.
size_t StringToUnichar(const std::string& in, unichar* out, size_t maxLength /* in unichars */);

// An HFS+ name holds at most 255 units; a larger length (damaged or crafted volume) is cut to that.
inline std::string UnicharToString(const HFSString& str)
{
	uint16_t length = be(str.length);
	return UnicharToString(length > 255 ? 255 : length, str.string);
}

#endif
