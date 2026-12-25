/*
 * BeBox emulator - shared folder sync on volumes BeOS (or damage) left in
 * unusual states: the sync must stay inside the folder, end, and lose
 * nothing that either side still has.
 * Copyright 2026, the BeBox emulator authors. MIT License.
 *
 *   sync-tests WORKDIR
 */

#include "core/storage/BfsReader.h"
#include "core/storage/BfsWriter.h"
#include "core/storage/DiskImage.h"
#include "core/storage/SharedFolder.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace bebox;

namespace {

int sFailures = 0;


void
Check(bool ok, const std::string& what)
{
	printf("%s: %s\n", ok ? "ok" : "FAILED", what.c_str());
	if (!ok)
		sFailures++;
}


bool
Exists(const std::string& path)
{
	struct stat st;
	return lstat(path.c_str(), &st) == 0;
}


void
WriteText(const std::string& path, const std::string& text)
{
	std::ofstream(path) << text;
}


std::string
ReadText(const std::string& path)
{
	std::ifstream in(path);
	return std::string((std::istreambuf_iterator<char>(in)),
		std::istreambuf_iterator<char>());
}


BfsWriter::Node
TextNode(const std::string& name, const std::string& text, u32 mode = 0644)
{
	BfsWriter::Node node;
	node.name = name;
	node.size = text.size();
	node.permissions = mode;
	node.modified = 1800000000;
	node.read = [text](u64 offset, void* buffer, size_t length) {
		memcpy(buffer, text.data() + offset, length);
		return true;
	};
	return node;
}


BfsWriter::Node
FolderNode(const std::string& name)
{
	BfsWriter::Node node;
	node.name = name;
	node.directory = true;
	node.permissions = 0755;
	node.modified = 1800000000;
	return node;
}


// A shared folder 'name' in 'work', emptied, with its volume image.
struct Share {
	std::string folder;
	std::string image;

	Share(const std::string& work, const std::string& name)
		:
		folder(work + "/" + name),
		image(work + "/" + name + ".qcow2")
	{
		system(("rm -rf '" + folder + "' '" + folder + "-outside' '"
			+ image + "' '" + image + ".snapshot'").c_str());
		mkdir(folder.c_str(), 0755);
	}

	std::string Outside() const { return folder + "-outside"; }
};


// The guest's volume replaced by 'root', as BeOS would have left it,
// then changed by 'patch' (damage).
bool
Rewrite(const std::string& image, BfsWriter::Node& root,
	std::function<void(std::vector<u8>&)> patch = nullptr)
{
	std::string error;
	std::unique_ptr<DiskImage> disk = DiskImage::Open(image, false, error);
	if (!disk)
		return false;
	std::vector<u8> bytes(disk->Size());
	if (!BfsWriter::Write([&bytes](u64 offset, const void* buffer,
				size_t length) {
				if (offset + length > bytes.size())
					return false;
				memcpy(bytes.data() + offset, buffer, length);
				return true;
			}, bytes.size(), root.name, root, error))
		return false;
	if (patch)
		patch(bytes);
	// only the part BfsWriter uses (the volume is mostly empty)
	size_t used = bytes.size();
	while (used > 0 && bytes[used - 1] == 0)
		used--;
	return disk->Write(0, bytes.data(), (used + 4095) & ~(size_t)4095)
		&& disk->Flush();
}


int
CountFolders(const std::string& path)
{
	int count = 0;
	DIR* dir = opendir(path.c_str());
	if (dir == nullptr)
		return 0;
	while (struct dirent* entry = readdir(dir)) {
		std::string name = entry->d_name;
		if (name == "." || name == "..")
			continue;
		std::string full = path + "/" + name;
		struct stat st;
		if (lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
			count += 1 + CountFolders(full);
	}
	closedir(dir);
	return count;
}


// Replaces each big endian u64 'from' (B+tree values: inode blocks) in
// the part of the volume BfsWriter fills.
int
Replace64(std::vector<u8>& bytes, u64 from, u64 to)
{
	int count = 0;
	size_t end = std::min<size_t>(bytes.size(), 64u << 20);
	for (size_t i = 0; i + 8 <= end; i++) {
		if (LoadBE64(&bytes[i]) == from) {
			StoreBE64(&bytes[i], to);
			count++;
		}
	}
	return count;
}


// #pragma mark - tests


// Folders that list their own parent (a damaged volume): the sync makes
// each folder once, ends, and deletes nothing.
void
TestFolderLoop(const std::string& work)
{
	Share share(work, "loop");
	WriteText(share.folder + "/keep.txt", "keep");
	SharedFolder shared(share.folder, share.image);
	std::string report, error;
	Check(shared.Prepare(report, error), "loop: folder shared");
	BfsWriter::Node root = FolderNode("loop");
	BfsWriter::Node d = FolderNode("d");
	d.children.push_back(TextNode("file.txt", "copy me"));
	d.children.push_back(FolderNode("back"));
	d.children.push_back(FolderNode("again"));
	root.children.push_back(d);
	int patched = 0;
	Rewrite(share.image, root, [&](std::vector<u8>& bytes) {
		u64 self = root.children[0].inodeBlock;
		patched = Replace64(bytes, root.children[0].children[1].inodeBlock,
			self) + Replace64(bytes,
				root.children[0].children[2].inodeBlock, self);
	});
	Check(patched >= 2, "loop: two folders lead back");
	alarm(120);		// an endless sync fails the test
	auto start = std::chrono::steady_clock::now();
	bool synced = shared.Sync(report, error);
	double seconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - start).count();
	alarm(0);
	int folders = CountFolders(share.folder);
	Check(!synced && seconds < 10 && folders <= 3, "loop: refused after "
		+ std::to_string(folders) + " folders, " + std::to_string(seconds)
		+ " s (" + error + ")");
	Check(ReadText(share.folder + "/d/file.txt") == "copy me"
		&& Exists(share.folder + "/keep.txt"), "loop: the file once, "
		"nothing deleted");
	Check(Exists(share.image) && Exists(share.image + ".snapshot"),
		"loop: volume kept");
}

}	// namespace


int
main(int argc, char** argv)
{
	std::string work = argc > 1 ? argv[1] : "/tmp";
	umask(022);
	TestFolderLoop(work);
	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
