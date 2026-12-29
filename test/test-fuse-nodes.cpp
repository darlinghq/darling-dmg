// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// The numbers by which the kernel names files: when they are the same, when they are forgotten, and their paths

#include <cstdlib>
#include <iostream>
#include <set>
#include "fuse-nodes.h"

#define CHECK(condition) \
	do { if (!(condition)) { std::cerr << __LINE__ << ": " << #condition << std::endl; exit(1); } } while (0)

int main()
{
	const uint64_t root = FuseNodes::ROOT;
	{
		FuseNodes nodes;
		CHECK(nodes.path(root) == "/" && nodes.path(root, "a") == "/a");
		const uint64_t a = nodes.lookup(root, "a").id, b = nodes.lookup(a, "b").id, c = nodes.lookup(b, "c d").id;
		CHECK(nodes.path(a) == "/a" && nodes.path(b) == "/a/b" && nodes.path(c) == "/a/b/c d" && nodes.path(b, "x") == "/a/b/x");
		CHECK(nodes.lookup(a, "b").id == b); // the second use
		CHECK(nodes.lookup(root, "b").id != b);
		CHECK(nodes.count() == 4);

		// The kernel can forget a directory before what is in it
		nodes.forget(a, 1);
		nodes.forget(b, 2);
		CHECK(nodes.path(c) == "/a/b/c d" && nodes.count() == 4);
		nodes.forget(c, 1);
		CHECK(nodes.count() == 1 && !nodes.known(a) && !nodes.known(b) && !nodes.known(c));
		CHECK(nodes.path(c).empty() && nodes.path(c, "x").empty());
		CHECK(nodes.path(0).empty() && nodes.path(1000).empty());

		// A number is used again, with another generation
		const FuseNodes::Found again = nodes.lookup(root, "z");
		CHECK((again.id == a || again.id == b || again.id == c) && again.generation == 1);
		nodes.forget(root, 1);
		nodes.forget(again.id, 100);
		nodes.forget(again.id, 1);
		CHECK(nodes.path(root) == "/" && nodes.count() == 1);
	}
	{
		// Many, so that the table grows, and half of them forgotten in between
		FuseNodes nodes;
		std::set<uint64_t> ids;
		uint64_t directories[50];
		for (int d = 0; d < 50; d++)
			ids.insert(directories[d] = nodes.lookup(root, "directory" + std::to_string(d)).id);
		std::vector<uint64_t> files;
		for (int i = 0; i < 20000; i++)
			files.push_back(nodes.lookup(directories[i % 50], std::to_string(i)).id);
		ids.insert(files.begin(), files.end());
		CHECK(ids.size() == 20050 && nodes.count() == 20050);
		for (int i = 0; i < 20000; i += 2)
			nodes.forget(files[i], 1);
		CHECK(nodes.count() == 10050);
		for (int i = 20000; i < 40000; i++)
			nodes.lookup(directories[i % 50], std::to_string(i));
		for (int i = 1; i < 20000; i += 2)
		{
			CHECK(nodes.path(files[i]) == "/directory" + std::to_string(i % 50) + "/" + std::to_string(i));
			CHECK(nodes.lookup(directories[i % 50], std::to_string(i)).id == files[i]);
		}
		CHECK(nodes.count() == 30050);
	}
	return 0;
}
