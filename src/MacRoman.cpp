// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "MacRoman.h"
#include "exceptions.h"
#include <unicode/uchar.h>
#include <unicode/ucnv.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>

MacRoman::MacRoman()
{
	UErrorCode status = U_ZERO_ERROR;
	std::unique_ptr<UConverter, decltype(&ucnv_close)> converter(ucnv_open("macintosh", &status), ucnv_close);
	if (U_FAILURE(status))
		throw io_error("Cannot open the MacRoman converter");

	for (size_t byte = 0; byte < m_decode.size(); ++byte)
	{
		const char encoded = char(byte);
		const char* start = &encoded;
		const auto decoded = ucnv_getNextUChar(converter.get(), &start, start + 1, &status);
		if (U_FAILURE(status))
			throw io_error("Cannot decode the MacRoman character set");
		m_decode[byte] = decoded;
		m_encode.emplace(decoded, char(byte));
	}
	for (size_t byte = 0; byte < m_decode.size(); ++byte)
	{
		const auto lower = m_encode.find(u_tolower(m_decode[byte]));
		// QUIRK: Classic RelString keeps later Roman capitals distinct, as Apple documents in
		// https://preserve.mactech.com/articles/develop/issue_06/p72-79_Mac_Q_A.html.
		// Black-box hcopy lookups identified the byte ranges and the equivalence of both spaces.
		// ClassicHFSReadPathTest checks both rules against a generated classic volume.
		const bool separateCapital = byte == 0xd9 || (byte >= 0xe5 && byte <= 0xef) ||
				(byte >= 0xf1 && byte <= 0xf4);
		m_fold[byte] = !separateCapital && lower != m_encode.end() ? lower->second : char(byte);
	}
	m_fold[0xca] = ' ';
}

const MacRoman& MacRoman::instance()
{
	static const MacRoman encoding;
	return encoding;
}

std::string MacRoman::decode(const std::string& bytes) const
{
	icu::UnicodeString unicode;
	for (const unsigned char byte : bytes)
		unicode.append(m_decode[byte]);
	std::string utf8;
	unicode.toUTF8String(utf8);
	return utf8;
}

bool MacRoman::encodeComponent(const std::string& utf8, size_t maximumBytes, std::string& bytes) const
{
	if (utf8.empty() || utf8.size() > 4 * maximumBytes || utf8 == "." || utf8 == "..")
		return false;
	bytes.clear();
	const int32_t length = utf8.size();
	for (int32_t offset = 0; offset < length;)
	{
		UChar32 scalar;
		U8_NEXT(utf8.data(), offset, length, scalar);
		const auto encoded = m_encode.find(scalar == ':' ? '/' : scalar);
		if (scalar <= 0 || encoded == m_encode.end() || bytes.size() == maximumBytes)
			return false;
		bytes.push_back(encoded->second);
	}
	return true;
}

std::string MacRoman::fold(std::string bytes) const
{
	for (char& byte : bytes)
		byte = m_fold[uint8_t(byte)];
	return bytes;
}
