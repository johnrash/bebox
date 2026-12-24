/*
 * BeBox emulator - the BFS reader on damaged volumes.
 * Copyright 2026, the BeBox emulator authors. MIT License.
 *
 * The reader parses volumes that the guest writes (the shared folder's,
 * read back at every sync) and disk images from anywhere (boot ROM
 * extraction). This writes a small volume, then reads it again and again
 * with a few bytes changed where the reader looks (superblock, inodes,
 * B+tree nodes, block run arrays), walking it as a sync does. Run under
 * the sanitizers (make check): a memory error, a hang or a huge read or
 * allocation is a bug. The seed is fixed, so a failure repeats.
 *
 *   bfs-fuzz [iterations [seed]]
 */

#include "core/storage/BfsReader.h"
#include "core/storage/BfsWriter.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <algorithm>
#include <set>
#include <string>
#include <vector>

using namespace bebox;

namespace {

const u64 kVolumeSize = 8ull << 20;
// No read of a sane volume is this long; a damaged one must not make
// the reader ask for more (or allocate as much).
const size_t kLongestRead = 1u << 20;


BfsWriter::Node
File(const std::string& name, u64 size)
{
	BfsWriter::Node node;
	node.name = name;
	node.size = size;
	node.modified = 1700000000;
	node.read = [name, size](u64 offset, void* buffer, size_t length) {
		u8* bytes = (u8*)buffer;
		for (size_t i = 0; i < length; i++)
			bytes[i] = (u8)(name.size() + offset + i);
		return true;
	};
	return node;
}


BfsWriter::Node
Directory(const std::string& name)
{
	BfsWriter::Node node;
	node.name = name;
	node.directory = true;
	node.permissions = 0755;
	return node;
}


struct Medium {
	std::vector<u8> bytes;
	std::vector<std::pair<u64, size_t> >* reads = nullptr;
	u64 readBytes = 0;
	bool tooLong = false;

	bool Read(u64 offset, void* buffer, size_t length)
	{
		if (length > kLongestRead) {
			tooLong = true;
			return false;
		}
		readBytes += length;
		if (reads != nullptr)
			reads->push_back(std::make_pair(offset, length));
		if (offset > bytes.size() || length > bytes.size() - offset)
			return false;
		memcpy(buffer, bytes.data() + offset, length);
		return true;
	}
};


// What a sync does with the volume: every directory, inode, attribute
// and file, depth first, each inode once. Returns the entries seen.
int
Walk(Medium& medium)
{
	BfsReader reader([&medium](u64 offset, void* buffer, size_t length) {
		return medium.Read(offset, buffer, length);
	});
	std::vector<u64> volumes = reader.FindVolumes(std::vector<u64>());
	if (volumes.empty() || !reader.Mount(volumes[0]))
		return 0;
	int seen = 0;
	std::set<u64> visited;
	std::vector<std::pair<u64, int> > pending;
	pending.push_back(std::make_pair(reader.RootBlock(), 0));
	std::vector<u8> buffer(64 << 10);
	while (!pending.empty() && seen < 5000) {
		u64 block = pending.back().first;
		int depth = pending.back().second;
		pending.pop_back();
		if (!visited.insert(block).second)
			continue;
		seen++;
		BfsReader::Stat stat;
		if (!reader.StatInode(block, stat))
			continue;
		std::vector<BfsAttribute> attributes;
		reader.ReadAttributes(block, attributes);
		if (stat.directory) {
			BfsReader::RawEntries entries;
			if (depth < 8 && reader.ListBlock(block, entries)) {
				for (const auto& entry : entries)
					pending.push_back(std::make_pair(entry.second, depth + 1));
			}
			continue;
		}
		u64 size = std::min<u64>(stat.size, 1 << 20);
		for (u64 offset = 0; offset < size; offset += buffer.size()) {
			size_t length = (size_t)std::min<u64>(buffer.size(),
				size - offset);
			if (!reader.ReadAt(block, offset, buffer.data(), length))
				break;
		}
	}
	// by path, as the boot ROM extraction and bebox-img do
	std::vector<BfsReader::Entry> entries;
	std::string error;
	reader.ListDirectory("/", entries, error);
	std::vector<u8> data;
	reader.ReadFile("/dir/sub/file 3", data, error);
	reader.ReadFile("/attributed", data, error);
	return seen;
}

}	// namespace


int
main(int argc, char** argv)
{
	int iterations = argc > 1 ? atoi(argv[1]) : 3000;
	unsigned seed = argc > 2 ? (unsigned)strtoul(argv[2], nullptr, 0)
		: 0xbeb0c5;

	BfsWriter::Node root = Directory("root");
	BfsWriter::Node dir = Directory("dir");
	BfsWriter::Node sub = Directory("sub");
	for (int i = 0; i < 6; i++)
		sub.children.push_back(File("file " + std::to_string(i), i * 700));
	dir.children.push_back(sub);
	BfsWriter::Node many = Directory("many");
	for (int i = 0; i < 300; i++)	// a B+tree of several nodes
		many.children.push_back(File("entry " + std::to_string(i), 1));
	root.children.push_back(dir);
	root.children.push_back(many);
	BfsWriter::Node attributed = File("attributed", 5000);
	attributed.attributes.push_back({ "BEOS:TYPE", 0x4d494d53,
		std::vector<u8>({ 'a', '/', 'b', 0 }) });
	attributed.attributes.push_back({ "big", 0x52415754,
		std::vector<u8>(3000, 0x5a) });	// in the attribute directory
	root.children.push_back(attributed);
	root.children.push_back(File("large", 300 << 10));	// indirect runs

	Medium medium;
	medium.bytes.resize(kVolumeSize);
	std::string error;
	if (!BfsWriter::Write([&medium](u64 offset, const void* buffer,
			size_t length) {
			if (offset + length > medium.bytes.size())
				return false;
			memcpy(medium.bytes.data() + offset, buffer, length);
			return true;
		}, kVolumeSize, "Fuzz", root, error)) {
		fprintf(stderr, "bfs-fuzz: cannot write the volume: %s\n",
			error.c_str());
		return 1;
	}

	// where the reader looks on the intact volume
	std::vector<std::pair<u64, size_t> > reads;
	medium.reads = &reads;
	int intact = Walk(medium);
	medium.reads = nullptr;
	u64 intactBytes = medium.readBytes;
	// each structure read (superblock, inode, tree node, run array) once,
	// all as likely to be damaged
	std::map<u64, size_t> regions;
	for (const auto& read : reads)
		regions[read.first] = std::max(regions[read.first], read.second);
	std::vector<std::pair<u64, size_t> > spots(regions.begin(),
		regions.end());
	if (intact < 300 || spots.empty()) {
		fprintf(stderr, "bfs-fuzz: the intact volume reads wrong (%d "
			"entries)\n", intact);
		return 1;
	}

	std::mt19937 random(seed);
	const u64 interesting[] = { 0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff,
		0x8000, 0xffff, 0x10000, 0x7fffffff, 0x80000000, 0xffffffff,
		0xffffffffffffffffull, 0x8000000000000000ull, 2048, 4096, 65536 };
	int failures = 0;
	auto started = std::chrono::steady_clock::now();
	for (int i = 0; i < iterations; i++) {
		// a few changes, undone afterwards
		std::vector<std::pair<u64, u8> > undo;
		int changes = 1 + (int)(random() % 6);
		for (int c = 0; c < changes; c++) {
			// a field (aligned to its size) of one of the structures,
			// mostly in their headers; the superblock (the first region)
			// often, everything depends on it
			const auto& region = random() % 8 == 0 ? spots[0]
				: spots[random() % spots.size()];
			int kind = (int)(random() % 4);
			int width = kind == 0 ? 1 : 1 << (random() % 4);	// 1..8
			size_t span = std::min<size_t>(region.second,
				random() % 4 != 0 ? 256 : 4096);
			u64 at = region.first + (random() % span & ~(u64)(width - 1));
			u64 value = kind == 0 ? random()
				: kind == 1 ? interesting[random()
					% (sizeof(interesting) / sizeof(interesting[0]))]
				: kind == 2 ? (u64)random() << 32 | random()
				: (u64)(random() % 64);
			for (int b = 0; b < width && at + b < medium.bytes.size(); b++) {
				u8& byte = medium.bytes[at + b];
				undo.push_back(std::make_pair(at + b, byte));
				// big endian, as the volume
				byte = (u8)(value >> ((width - 1 - b) * 8));
			}
		}
		medium.readBytes = 0;
		medium.tooLong = false;
		auto start = std::chrono::steady_clock::now();
		Walk(medium);
		double seconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now() - start).count();
		// a walk of the intact volume reads intactBytes
		if (medium.tooLong || medium.readBytes > intactBytes * 64
			|| seconds > 2.0) {
			failures++;
			if (failures <= 10) {
				printf("FAILED: iteration %d (seed %#x): %s, %llu bytes "
					"read, %.2f s\n", i, seed, medium.tooLong
						? "a read longer than 1 MB" : "too much work",
					(unsigned long long)medium.readBytes, seconds);
			}
		}
		for (auto it = undo.rbegin(); it != undo.rend(); ++it)
			medium.bytes[it->first] = it->second;
	}
	double total = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - started).count();
	printf("%d damaged volumes read in %.1f s (seed %#x), %d entries and %d "
		"structures on the intact one\n", iterations, total, seed, intact,
		(int)spots.size());
	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}
