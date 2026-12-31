#include "unichar.h"
#include <iconv.h>
#include <unicode/unistr.h>
#include <unicode/uchar.h>
#include <unicode/ucnv.h>
#include <unicode/errorcode.h>
#include <cassert>
#include <iostream>
using icu::UnicodeString;
UConverter *g_utf16be;

static void InitConverter() __attribute__((constructor));
static void ExitConverter() __attribute__((destructor));

std::string UnicharToString(uint16_t length, const unichar* string)
{
	std::string result;
	UErrorCode error = U_ZERO_ERROR;

	UnicodeString str((char*) string, length*2, g_utf16be, error);
	
	assert(U_SUCCESS(error));
	str.toUTF8String(result);

	return result;
}

uint16_t foldHFSPlus(uint16_t c)
{
	if (!c)
		return 0xffff;
	if (c < 0x80)
		return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
	if ((c >= 0x200c && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) ||
		(c >= 0x206a && c <= 0x206f) || c == 0xfeff)
		return 0;

	// TN1150 uses a historical repertoire. The ordering probes cover these
	// Georgian, symbol and letter exceptions without importing a fold table.
	if (c >= 0x10a0 && c <= 0x10c5)
		return c + 0x30;
	if ((c >= 0x2100 && c <= 0x214f) || (c >= 0x24b6 && c <= 0x24cf) ||
		c == 0x01a6 || c == 0x04d8 || c == 0x04e8)
		return c;

	// An approximation: TN1150 folds case with a fixed table of the Unicode 2.1 era. For the rest of its
	// characters use the lowercase pairs which existed in Unicode 2.1.
	const UChar32 lower = u_tolower(c);
	if (lower == c || lower > 0xffff)
		return c;
	UVersionInfo age, lowerAge;
	u_charAge(c, age);
	u_charAge(lower, lowerAge);
	const auto later = [](const UVersionInfo& version) {
		return version[0] > 2 || (version[0] == 2 && version[1] > 1);
	};
	return later(age) || later(lowerAge) ? c : lower;
}

bool EqualNoCase(const HFSString& str1, const std::string& str2)
{
	const uint16_t length = be(str1.length);
	if (length > 255)
		return false;
	const UnicodeString query = UnicodeString::fromUTF8(str2);
	int32_t i = 0, j = 0;
	while (i < length || j < query.length())
	{
		uint16_t left = 0, right = 0;
		while (!left && i < length)
			left = foldHFSPlus(be(str1.string[i++]));
		while (!right && j < query.length())
			right = foldHFSPlus(query.charAt(j++));
		if (left != right)
			return false;
	}
	return true;
}

bool EqualCase(const HFSString& str1, const std::string& str2)
{
	UErrorCode error = U_ZERO_ERROR;
	UnicodeString ustr = UnicodeString::fromUTF8(str2);
	UnicodeString ustr2 = UnicodeString((char*)str1.string, be(str1.length)*2, g_utf16be, error);
	
	assert(U_SUCCESS(error));
	
	return ustr == ustr2;
}

size_t StringToUnichar(const std::string& in, unichar* out, size_t maxLength)
{
	UErrorCode error = U_ZERO_ERROR;
	UnicodeString str = UnicodeString::fromUTF8(in);
	// extract() returns the length which was needed, also when it did not fit
	auto bytes = str.extract((char*) out, maxLength*sizeof(unichar), g_utf16be, error);
	
	assert(U_SUCCESS(error) || error == U_BUFFER_OVERFLOW_ERROR);
	
	return bytes / sizeof(unichar);
}

void InitConverter()
{
	UErrorCode error = U_ZERO_ERROR;
	g_utf16be = ucnv_open("UTF-16BE", &error);
	
	assert(U_SUCCESS(error));
}

void ExitConverter()
{
	ucnv_close(g_utf16be);
}
