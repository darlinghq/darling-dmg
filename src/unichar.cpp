#include "unichar.h"
#include <iconv.h>
#include <unicode/unistr.h>
#include <unicode/uchar.h>
#include <unicode/ucnv.h>
#include <unicode/errorcode.h>
#include <unicode/unorm2.h>
#include <unicode/unorm.h>
#include <algorithm>
#include <cassert>
#include <iostream>
#include <stdexcept>
#include <vector>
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

namespace
{
bool afterUnicode21(UChar32 c)
{
	UVersionInfo version;
	u_charAge(c, version);
	return version[0] > 2 || (version[0] == 2 && version[1] > 1);
}

uint16_t foldNonASCII(uint16_t c, const UNormalizer2* decomposer)
{
	// Directional and joining marks are ignored.
	if ((c >= 0x200c && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) ||
		(c >= 0x206a && c <= 0x206f) || c == 0xfeff)
		return 0;

	// The capital Georgian letters of that time had the later Mkhedruli letters as their lowercase.
	if (c >= 0x10a0 && c <= 0x10c5)
		return c + 0x30;

	// Capitals without a lowercase letter in TN1150: letterlike and circled ones, Latin YR, and four Cyrillic ones.
	if ((c >= 0x2100 && c <= 0x214f) || (c >= 0x24b6 && c <= 0x24cf) ||
		c == 0x01a6 || c == 0x04d4 || c == 0x04d8 || c == 0x04e0 || c == 0x04e8)
		return c;

	const UChar32 lower = u_tolower(c);
	if (lower == c || lower > 0xffff || afterUnicode21(c) || afterUnicode21(lower))
		return c;

	// Names are stored decomposed, so the characters which have a decomposition are not folded.
	UErrorCode error = U_ZERO_ERROR;
	UChar parts[8];
	if (unorm2_getRawDecomposition(decomposer, c, parts, 8, &error) >= 0)
		return c;
	return lower;
}
}

// TN1150 folds case with a table of the Unicode 2 era. This is the same mapping as a rule over the Unicode character
// data. The order of every code point was compared with fsck.hfsplus, used as a black box, and agrees. The checksum
// of the whole mapping is in the test (HFSWrite-names), as another ICU version must not change it: the order of the
// catalog depends on it.
uint16_t foldHFSPlus(uint16_t c)
{
	if (!c)
		return 0xffff;
	if (c < 0x80)
		return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;

	static const std::vector<uint16_t> table = [] {
		UErrorCode error = U_ZERO_ERROR;
		const UNormalizer2* decomposer = unorm2_getNFCInstance(&error);
		if (U_FAILURE(error))
			throw std::runtime_error("No Unicode data for the order of HFS+ names");
		std::vector<uint16_t> result(0x10000);
		for (uint32_t i = 0x80; i < result.size(); ++i)
			result[i] = foldNonASCII(i, decomposer);
		return result;
	}();
	return table[c];
}

bool decomposeHFSPlus(const std::vector<UChar>& input, std::vector<UChar>& result)
{
	// TN1150. Segments exempt from decomposition are also canonical ordering boundaries.
	const auto exempt = [&](size_t i) {
		return (input[i] >= 0x2000 && input[i] <= 0x2fff) ||
			(input[i] >= 0xf900 && input[i] <= 0xfaff) ||
			(input[i] == 0xd87e && i + 1 < input.size() && input[i + 1] <= 0xddff);
	};
	result.clear();
	for (size_t i = 0; i < input.size();)
	{
		if (exempt(i))
		{
			const bool pair = input[i] == 0xd87e;
			result.push_back(input[i++]);
			if (pair)
				result.push_back(input[i++]);
			continue;
		}
		size_t end = i + 1;
		while (end < input.size() && !exempt(end))
			++end;
		// No character becomes longer than four in this version
		std::vector<UChar> segment((end - i) * 4);
		UErrorCode status = U_ZERO_ERROR;
		const int32_t n = unorm_normalize(input.data() + i, end - i, UNORM_NFD, UNORM_UNICODE_3_2,
			segment.data(), segment.size(), &status);
		if (U_FAILURE(status))
			return false;
		result.insert(result.end(), segment.begin(), segment.begin() + n);
		i = end;
	}
	return true;
}

std::string storedNameHFSPlus(const std::string& name)
{
	if (std::all_of(name.begin(), name.end(), [](unsigned char c) { return c < 0x80; }))
		return name;
	const UnicodeString text = UnicodeString::fromUTF8(name);
	std::vector<UChar> parts;
	if (!decomposeHFSPlus(std::vector<UChar>(text.getBuffer(), text.getBuffer() + text.length()), parts))
		return name;
	std::string result;
	UnicodeString(parts.data(), parts.size()).toUTF8String(result);
	return result;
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
