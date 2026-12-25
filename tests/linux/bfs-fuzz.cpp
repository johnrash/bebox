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
 * allocation is a bug. Two of its files are read through an indirect and
 * a double indirect run array. With a work folder, it then syncs damaged
 * volumes to a shared folder: a sync that does not end in seconds, makes
 * more folders or data than the volume has, writes outside the folder or
 * leaves temporary files is a bug too. The seed is fixed, so a failure
 * repeats.
 *
 *   bfs-fuzz [iterations [seed [WORKDIR [syncs]]]]
 */

#include "core/storage/BfsReader.h"
#include "core/storage/BfsWriter.h"
#include "core/storage/DiskImage.h"
#include "core/storage/Qcow2Image.h"
#include "core/storage/SharedFolder.h"

#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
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


// The file at 'inode' (its data in one run, as BfsWriter writes it) read
// through run arrays at block 'spare' instead: an indirect array of one
// block runs, or double indirect arrays of the 4 block runs BFS uses.
bool
Fragment(std::vector<u8>& bytes, u64 inode, bool doubleIndirect, u64 spare)
{
	const u32 kBlock = BfsWriter::kBlockSize;
	u8* p = &bytes[inode * kBlock];
	u32 agShift = LoadBE32(&bytes[76]);
	auto blockOf = [agShift](const u8* run) {
		return ((u64)LoadBE32(run) << agShift) + LoadBE16(run + 4);
	};
	auto putRun = [agShift](u8* run, u64 block, u16 length) {
		u32 group = (u32)(block >> agShift);
		StoreBE32(run, group);
		StoreBE16(run + 4, (u16)(block - ((u64)group << agShift)));
		StoreBE16(run + 6, length);
	};
	u64 start = blockOf(p + 72);
	u32 length = LoadBE16(p + 78);
	if (length == 0 || LoadBE16(p + 86) != 0
		|| (spare + 8) * kBlock > bytes.size())
		return false;		// not one run
	memset(p + 72, 0, 96);
	StoreBE64(p + 168, 0);
	u8* array = &bytes[spare * kBlock];
	memset(array, 0, 8 * kBlock);
	if (!doubleIndirect) {
		if ((u64)length * 8 > 4 * kBlock)
			return false;
		for (u32 i = 0; i < length; i++)
			putRun(array + i * 8, start + i, 1);
		putRun(p + 176, spare, 4);
		StoreBE64(p + 184, (u64)length * kBlock);
		return true;
	}
	u32 runs = (length + 3) / 4;
	for (u32 i = 0; i < runs; i++)
		putRun(array + i * 8, start + i * 4, 4);	// the inner array
	putRun(array + 4 * kBlock, spare, 4);			// the outer one
	memset(p + 176, 0, 16);
	putRun(p + 192, spare + 4, 4);
	StoreBE64(p + 200, (u64)runs * 4 * kBlock);
	return true;
}


// What a sync does with the volume: every directory, inode, attribute
// and file, depth first, each inode once. Returns the entries seen.
int
Walk(Medium& medium, std::vector<u64>* inodes = nullptr)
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
		if (inodes != nullptr)
			inodes->push_back(block);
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

// Damage that the structures make likely to matter, besides random
// fields: an inode number in a directory swapped for another (a folder
// inside itself, one file under two names), a run's length or a stream's
// range in an inode set to an extreme.
struct Mutator {
	std::vector<u64> inodes;		// inode blocks
	std::vector<u64> references;	// offsets where one is stored
	std::vector<std::pair<u64, size_t> > spots;

	void Find(const std::vector<u8>& bytes)
	{
		std::set<u64> known(inodes.begin(), inodes.end());
		size_t end = std::min<size_t>(bytes.size(), 32u << 20);
		for (size_t i = 0; i + 8 <= end; i++) {
			if (known.count(LoadBE64(&bytes[i])) != 0)
				references.push_back(i);
		}
	}

	void Damage(std::vector<u8>& bytes, std::mt19937& random,
		std::vector<std::pair<u64, u8> >* undo = nullptr) const
	{
		u64 at;
		int width;
		u64 value;
		int kind = (int)(random() % 4);
		if (kind == 0 && !references.empty()) {
			at = references[random() % references.size()];
			width = 8;
			value = inodes[random() % inodes.size()];
		} else if (kind == 1 && !inodes.empty()) {
			static const u32 kLengths[] = { 78, 86, 94, 102, 182, 198 };
			static const u32 kRanges[] = { 168, 184, 200, 208 };
			u64 inode = inodes[random() % inodes.size()]
				* BfsWriter::kBlockSize;
			if (random() % 2 == 0) {
				at = inode + kLengths[random() % 6];
				width = 2;
				value = random() % 2 == 0 ? 0xffff : random() & 0xffff;
			} else {
				at = inode + kRanges[random() % 4];
				width = 8;
				value = random() % 2 == 0 ? ~(u64)0 >> (random() % 40)
					: (u64)random() << (random() % 24);
			}
		} else {
			const auto& region = spots[random() % spots.size()];
			width = 1 << (random() % 4);
			size_t span = std::min<size_t>(region.second,
				random() % 4 != 0 ? 256 : 4096);
			at = region.first + (random() % span & ~(u64)(width - 1));
			value = random() % 3 == 0 ? (u64)random() << 32 | random()
				: random() % 2 == 0 ? (u64)(random() % 64)
				: ~(u64)0 >> (random() % 64);
		}
		for (int b = 0; b < width && at + b < bytes.size(); b++) {
			if (undo != nullptr)
				undo->push_back(std::make_pair(at + b, bytes[at + b]));
			bytes[at + b] = (u8)(value >> ((width - 1 - b) * 8));
		}
	}
};


// #pragma mark - whole syncs


std::string sWork;


void
Runaway(int)
{
	const char text[] = "FAILED: a sync did not end\n";
	ssize_t written = write(1, text, sizeof(text) - 1);
	(void)written;
	_exit(1);
}


struct Tally {
	int folders = 0;
	u64 bytes = 0;
	int temporaries = 0;
	int other = 0;		// links, files outside
};


void
Count(const std::string& path, Tally& tally)
{
	DIR* dir = opendir(path.c_str());
	if (dir == nullptr)
		return;
	while (struct dirent* entry = readdir(dir)) {
		std::string name = entry->d_name;
		if (name == "." || name == "..")
			continue;
		std::string full = path + "/" + name;
		struct stat st;
		if (lstat(full.c_str(), &st) != 0)
			continue;
		if (name.compare(0, 12, ".bebox-sync-") == 0)
			tally.temporaries++;
		if (S_ISDIR(st.st_mode)) {
			tally.folders++;
			Count(full, tally);
		} else if (S_ISREG(st.st_mode))
			tally.bytes += (u64)st.st_size;
		else
			tally.other++;
	}
	closedir(dir);
}


void
WriteHostFile(const std::string& path, const std::string& text)
{
	FILE* file = fopen(path.c_str(), "w");
	if (file != nullptr) {
		fwrite(text.data(), 1, text.size(), file);
		fclose(file);
	}
}


// Damaged volumes synced to a shared folder, from the same start each
// time: a host folder, its snapshot, and BeOS's changes on the volume.
int
FuzzSyncs(const std::string& work, int iterations, unsigned seed)
{
	std::string folder = work + "/fuzz-share";
	std::string start = work + "/fuzz-start";
	std::string outside = work + "/fuzz-outside";
	std::string image = work + "/fuzz-share.qcow2";
	auto shell = [](const std::string& command) {
		return system(command.c_str()) == 0;
	};
	shell("rm -rf '" + folder + "' '" + start + "' '" + outside + "' '"
		+ image + "' '" + image + ".snapshot'");
	mkdir(folder.c_str(), 0755);
	mkdir(outside.c_str(), 0755);
	mkdir((folder + "/sub").c_str(), 0755);
	mkdir((folder + "/sub/deeper").c_str(), 0755);
	WriteHostFile(folder + "/a.txt", "host a");
	WriteHostFile(folder + "/b.txt", "host b");
	WriteHostFile(folder + "/sub/c.txt", "host c");
	WriteHostFile(folder + "/sub/deeper/d.txt", "host d");
	WriteHostFile(folder + "/large", std::string(300 << 10, 'h'));
	WriteHostFile(folder + "/double", std::string(300 << 10, 'h'));
	std::string report, error;
	{
		SharedFolder share(folder, image);
		if (!share.Prepare(report, error)) {
			fprintf(stderr, "bfs-fuzz: cannot share: %s\n", error.c_str());
			return 1;
		}
	}
	std::string snapshot;
	{
		std::ifstream in(image + ".snapshot");
		snapshot.assign((std::istreambuf_iterator<char>(in)),
			std::istreambuf_iterator<char>());
	}
	u64 volumeSize;
	{
		std::unique_ptr<DiskImage> disk = DiskImage::Open(image, true, error);
		volumeSize = disk ? disk->Size() : 0;
	}
	shell("cp -a '" + folder + "' '" + start + "'");

	// BeOS's changes: a.txt edited, b.txt deleted, a new folder, the two
	// large files rewritten (read through run arrays)
	BfsWriter::Node root = Directory("fuzz-share");
	root.children.push_back(File("a.txt", 300));
	BfsWriter::Node sub = Directory("sub");
	BfsWriter::Node deeper = Directory("deeper");
	deeper.children.push_back(File("d.txt", 6));
	sub.children.push_back(File("c.txt", 6));
	sub.children.push_back(deeper);
	root.children.push_back(sub);
	BfsWriter::Node fresh = Directory("new");
	fresh.children.push_back(File("e.txt", 1000));
	root.children.push_back(fresh);
	root.children.push_back(File("large", 300 << 10));
	root.children.push_back(File("double", 300 << 10));
	const u64 kPrefix = 32ull << 20;	// where the writer puts it all
	std::vector<u8> volume(kPrefix);
	bool beyond = false;
	if (!BfsWriter::Write([&](u64 offset, const void* buffer,
			size_t length) {
			if (offset + length > kPrefix) {
				beyond = true;
				return true;
			}
			memcpy(volume.data() + offset, buffer, length);
			return true;
		}, volumeSize, "fuzz-share", root, error) || beyond
		|| !Fragment(volume, root.children[3].inodeBlock, false,
			(24ull << 20) / BfsWriter::kBlockSize)
		|| !Fragment(volume, root.children[4].inodeBlock, true,
			(24ull << 20) / BfsWriter::kBlockSize + 8)) {
		fprintf(stderr, "bfs-fuzz: cannot write the sync volume\n");
		return 1;
	}

	auto syncOnce = [&](const std::vector<u8>& bytes, double& seconds) {
		shell("rm -rf '" + folder + "' && cp -a '" + start + "' '"
			+ folder + "'");
		WriteHostFile(image + ".snapshot", snapshot);
		unlink(image.c_str());
		std::string error;
		Qcow2Image::Create(image, volumeSize, error);
		{
			std::unique_ptr<DiskImage> disk = DiskImage::Open(image, false,
				error);
			for (u64 page = 0; disk && page < bytes.size(); page += 4096) {
				const u8* p = bytes.data() + page;
				if (std::any_of(p, p + 4096, [](u8 b) { return b != 0; }))
					disk->Write(page, p, 4096);
			}
		}
		SharedFolder share(folder, image);
		std::string report;
		alarm(60);
		auto begin = std::chrono::steady_clock::now();
		bool synced = share.Sync(report, error);
		seconds = std::chrono::duration<double>(
			std::chrono::steady_clock::now() - begin).count();
		alarm(0);
		return synced;
	};

	signal(SIGALRM, Runaway);
	double seconds;
	bool intactSynced = syncOnce(volume, seconds);
	Tally intact;
	Count(folder, intact);
	std::vector<u8> large;
	{
		std::ifstream in(folder + "/large");
		large.assign((std::istreambuf_iterator<char>(in)),
			std::istreambuf_iterator<char>());
	}
	bool content = large.size() == (300u << 10);
	for (size_t i = 0; content && i < large.size(); i++)
		content = large[i] == (u8)(5 + i);
	struct stat st;
	if (!intactSynced || !content || stat((folder + "/b.txt").c_str(), &st)
			== 0 || stat((folder + "/new/e.txt").c_str(), &st) != 0) {
		fprintf(stderr, "bfs-fuzz: the intact sync went wrong (%s)\n",
			error.c_str());
		return 1;
	}

	// where the reader looks on the volume: the structures
	Medium medium;
	medium.bytes = volume;
	std::vector<std::pair<u64, size_t> > reads;
	medium.reads = &reads;
	Mutator mutator;
	Walk(medium, &mutator.inodes);
	std::map<u64, size_t> regions;
	for (const auto& read : reads)
		regions[read.first] = std::max(regions[read.first], read.second);
	mutator.spots.assign(regions.begin(), regions.end());
	mutator.Find(volume);

	std::mt19937 random(seed);
	int failures = 0;
	auto started = std::chrono::steady_clock::now();
	for (int i = 0; i < iterations; i++) {
		std::vector<u8> damaged = volume;
		int changes = 1 + (int)(random() % 4);
		for (int c = 0; c < changes; c++)
			mutator.Damage(damaged, random);
		syncOnce(damaged, seconds);
		Tally tally;
		Count(folder, tally);
		Tally beyond;
		Count(outside, beyond);
		const char* wrong = seconds > 5 ? "too slow"
			: tally.folders > intact.folders + 8 ? "too many folders"
			: tally.bytes > intact.bytes + volumeSize / 1024 ? "too much data"
			: tally.temporaries > 0 ? "temporary files left"
			: tally.other > 0 || beyond.folders + beyond.bytes > 0
				? "something outside or a link" : nullptr;
		if (wrong != nullptr) {
			failures++;
			if (failures <= 10)
				printf("FAILED: sync %d (seed %#x): %s (%.2f s, %d folders, "
					"%llu bytes)\n", i, seed, wrong, seconds, tally.folders,
					(unsigned long long)tally.bytes);
		}
	}
	double total = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - started).count();
	printf("%d damaged volumes synced in %.1f s (seed %#x)\n", iterations,
		total, seed);
	shell("rm -rf '" + folder + "' '" + start + "' '" + outside + "' '"
		+ image + "' '" + image + ".snapshot'");
	return failures;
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
	root.children.push_back(File("double", 300 << 10));	// double indirect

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
	u64 spare = kVolumeSize / 2 / BfsWriter::kBlockSize;
	if (!Fragment(medium.bytes, root.children[3].inodeBlock, false, spare)
		|| !Fragment(medium.bytes, root.children[4].inodeBlock, true,
			spare + 8)) {
		fprintf(stderr, "bfs-fuzz: cannot make the run arrays\n");
		return 1;
	}

	// the files read through run arrays read right
	{
		BfsReader reader([&medium](u64 offset, void* buffer, size_t length) {
			return medium.Read(offset, buffer, length);
		});
		bool right = reader.Mount(0);
		for (const char* name : { "/large", "/double" }) {
			std::vector<u8> data;
			right = right && reader.ReadFile(name, data, error)
				&& data.size() == (300u << 10);
			for (size_t i = 0; right && i < data.size(); i++)
				right = data[i] == (u8)(strlen(name) - 1 + i);
		}
		if (!right) {
			fprintf(stderr, "bfs-fuzz: the run arrays read wrong\n");
			return 1;
		}
	}

	// where the reader looks on the intact volume
	std::vector<std::pair<u64, size_t> > reads;
	medium.reads = &reads;
	Mutator mutator;
	int intact = Walk(medium, &mutator.inodes);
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
	mutator.spots = spots;
	mutator.Find(medium.bytes);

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
			if (random() % 3 == 0) {
				mutator.Damage(medium.bytes, random, &undo);
				continue;
			}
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
	if (argc > 3) {
		sWork = argv[3];
		failures += FuzzSyncs(sWork, argc > 4 ? atoi(argv[4]) : 300, seed);
	}
	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}
