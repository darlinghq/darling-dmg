// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_MAC_ROMAN_H
#define DARLING_DMG_MAC_ROMAN_H

#include <array>
#include <map>
#include <string>
#include <unicode/utypes.h>

class MacRoman
{
public:
	static const MacRoman& instance();

	std::string decode(const std::string& bytes) const;
	bool encodeComponent(const std::string& utf8, size_t maximumBytes, std::string& bytes) const;
	std::string fold(std::string bytes) const;

private:
	MacRoman();

	std::array<UChar32, 256> m_decode;
	std::array<char, 256> m_fold;
	std::map<UChar32, char> m_encode;
};

#endif
