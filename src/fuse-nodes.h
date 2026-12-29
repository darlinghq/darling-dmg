// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_FUSE_NODES_H
#define DARLING_DMG_FUSE_NODES_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The files the kernel knows: it names a file by a number it got from a lookup, until it forgets it. A volume can have
// hundreds of thousands, so a node is small: its place in the list is the number, and the path is put together when it
// is needed.
class FuseNodes
{
public:
	static constexpr uint64_t ROOT = 1; // as FUSE_ROOT_ID

	FuseNodes()
		: m_nodes(2), m_buckets(1024)
	{
		m_nodes[ROOT].lookups = 1; // never forgotten
	}

	struct Found
	{
		uint64_t id, generation;
	};

	// The number for a file that a lookup found, and one more use of it by the kernel
	Found lookup(uint64_t parent, std::string_view name)
	{
		uint32_t id = m_buckets[bucket(parent, name)];
		while (id != 0 && !(m_nodes[id].parent == parent && name == m_nodes[id].name.get()))
			id = m_nodes[id].next;
		if (id == 0)
			id = add(parent, name);
		m_nodes[id].lookups++;
		return {id, m_nodes[id].generation};
	}

	void forget(uint64_t id, uint64_t lookups)
	{
		if (id == ROOT || !known(id))
			return;
		Node& node = m_nodes[id];
		node.lookups -= std::min(node.lookups, lookups);
		// A directory stays while something in it is known: the path goes through it
		while (id != ROOT && m_nodes[id].lookups == 0 && m_nodes[id].children == 0)
		{
			const uint64_t parent = m_nodes[id].parent;
			remove(id);
			m_nodes[parent].children--;
			id = parent;
		}
	}

	bool known(uint64_t id) const { return id == ROOT || (id < m_nodes.size() && m_nodes[id].name); }

	// Empty for a number the kernel was never given, or has forgotten
	std::string path(uint64_t id) const
	{
		if (!known(id))
			return {};
		if (id == ROOT)
			return "/";
		size_t length = 0;
		for (uint64_t i = id; i != ROOT; i = m_nodes[i].parent)
			length += 1 + strlen(m_nodes[i].name.get());
		std::string path(length, '/');
		for (uint64_t i = id; i != ROOT; i = m_nodes[i].parent)
		{
			const size_t size = strlen(m_nodes[i].name.get());
			length -= size;
			path.replace(length, size, m_nodes[i].name.get());
			length--;
		}
		return path;
	}

	std::string path(uint64_t parent, std::string_view name) const
	{
		std::string result = path(parent);
		if (result.empty())
			return result;
		if (parent != ROOT)
			result += '/';
		return result.append(name);
	}

	size_t count() const { return m_count; }

private:
	struct Node
	{
		std::unique_ptr<char[]> name; // null for the root and for a free place
		uint64_t lookups = 0;
		uint32_t parent = 0, children = 0;
		uint32_t next = 0; // in the bucket, or of the free places
		uint32_t generation = 0; // a number that is used again is a different file to the kernel
	};

	size_t bucket(uint64_t parent, std::string_view name) const
	{
		return (std::hash<std::string_view>{}(name) ^ (parent * 0x9E3779B97F4A7C15ull >> 20)) & (m_buckets.size() - 1);
	}

	uint32_t add(uint64_t parent, std::string_view name)
	{
		std::unique_ptr<char[]> copy(new char[name.size() + 1]);
		memcpy(copy.get(), name.data(), name.size());
		copy[name.size()] = '\0';
		if (m_count >= m_buckets.size())
			grow();

		uint32_t id = m_free;
		if (id != 0)
			m_free = m_nodes[id].next;
		else
		{
			if (m_nodes.size() > UINT32_MAX)
				throw std::bad_alloc();
			id = uint32_t(m_nodes.size());
			m_nodes.emplace_back();
		}
		Node& node = m_nodes[id];
		uint32_t& first = m_buckets[bucket(parent, name)];
		node.name = std::move(copy);
		node.lookups = 0;
		node.parent = uint32_t(parent);
		node.children = 0;
		node.next = first;
		first = id;
		m_nodes[parent].children++;
		m_count++;
		return id;
	}

	void remove(uint64_t id)
	{
		Node& node = m_nodes[id];
		uint32_t* link = &m_buckets[bucket(node.parent, node.name.get())];
		while (*link != id)
			link = &m_nodes[*link].next;
		*link = node.next;
		node.name.reset();
		node.generation++;
		node.next = m_free;
		m_free = uint32_t(id);
		m_count--;
	}

	void grow()
	{
		m_buckets.assign(m_buckets.size() * 2, 0);
		for (uint32_t id = ROOT + 1; id < m_nodes.size(); id++)
		{
			if (!m_nodes[id].name)
				continue;
			uint32_t& first = m_buckets[bucket(m_nodes[id].parent, m_nodes[id].name.get())];
			m_nodes[id].next = first;
			first = id;
		}
	}

	std::vector<Node> m_nodes;
	std::vector<uint32_t> m_buckets; // a power of two
	uint32_t m_free = 0;
	size_t m_count = 0;
};

#endif
