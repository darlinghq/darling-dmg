// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_TEST_TEMP_PATH_H
#define DARLING_DMG_TEST_TEMP_PATH_H

#include <cstdlib>
#include <string>

inline std::string testTempPath(const char* name)
{
	const char* dir = std::getenv("TMPDIR");
	return std::string(dir && *dir ? dir : ".") + "/" + name;
}

#endif
