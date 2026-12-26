/*
 * BeBox emulator - shared folder sync on volumes BeOS (or damage) left in
 * unusual states: the sync must stay inside the folder, end, and lose
 * nothing that either side still has.
 * Copyright 2026, the BeBox emulator authors. MIT License.
 *
 *   sync-tests WORKDIR [TEST]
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
#include <climits>
#include <functional>
#include <map>
#include <pthread.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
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


std::string
Leaf(const std::string& path)
{
	return path.substr(path.rfind('/') + 1);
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
	struct stat st;
	if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
		return "(not a file)";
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


// BeOS deleted a folder that the host has since moved elsewhere, with a
// link in its place: nothing at the link's target is deleted.
void
TestDeleteThroughLink(const std::string& work)
{
	Share share(work, "link");
	mkdir((share.folder + "/sub").c_str(), 0755);
	mkdir((share.folder + "/sub/deeper").c_str(), 0755);
	WriteText(share.folder + "/sub/f.txt", "precious");
	WriteText(share.folder + "/sub/deeper/g.txt", "precious too");
	WriteText(share.folder + "/gone.txt", "deleted in BeOS");
	SharedFolder shared(share.folder, share.image);
	std::string report, error;
	Check(shared.Prepare(report, error), "link: folder shared");
	mkdir(share.Outside().c_str(), 0755);
	rename((share.folder + "/sub").c_str(),
		(share.Outside() + "/sub").c_str());
	Check(symlink((share.Outside() + "/sub").c_str(),
		(share.folder + "/sub").c_str()) == 0, "link: sub is a link");
	BfsWriter::Node root = FolderNode("link");	// BeOS deleted it all
	Rewrite(share.image, root);
	bool synced = shared.Sync(report, error);
	Check(synced && !Exists(share.folder + "/gone.txt"), "link: synced ("
		+ report + error + ")");
	Check(ReadText(share.Outside() + "/sub/f.txt") == "precious"
		&& ReadText(share.Outside() + "/sub/deeper/g.txt") == "precious too",
		"link: nothing deleted at the link's target");
}

// A snapshot cut off (version 2: its end line; version 1, written by 1.2
// and 1.3: as far as it shows) or without the root's record is refused, and both files are kept; a
// whole version 1 snapshot (an upgrade) still syncs.
void
TestSnapshotCut(const std::string& work)
{
	struct Case {
		const char* name;
		std::function<std::string(const std::string&)> change;
		bool syncs;
	} cases[] = {
		{ "whole", [](const std::string& text) { return text; }, true },
		{ "header only", [](const std::string& text) {
			return text.substr(0, text.find('\n') + 1); }, false },
		{ "no end line", [](const std::string& text) {
			return text.substr(0, text.rfind("end\t")); }, false },
		{ "wrong count", [](const std::string& text) {
			return text.substr(0, text.rfind("end\t")) + "end\t2\n"; },
			false },
		{ "cut in a line", [](const std::string& text) {
			return text.substr(0, text.size() - 12); }, false },
		{ "no records", [](const std::string& text) {
			return text.substr(0, text.find('\n') + 1) + "end\t0\n"; },
			false },
		{ "no root record", [](const std::string& text) {
			// the root's line out, the count to match
			size_t root = text.find("\nD\t\t") + 1;
			std::string rest = text.substr(0, root)
				+ text.substr(text.find('\n', root) + 1);
			size_t end = rest.rfind("end\t");
			u64 count = strtoull(rest.c_str() + end + 4, nullptr, 10);
			return rest.substr(0, end) + "end\t" + std::to_string(count - 1)
				+ "\n"; }, false },
		{ "version 1", [](const std::string& text) {
			std::string old = text.substr(0, text.rfind("end\t"));
			old[20] = '1';
			return old; }, true },
		{ "version 1 header only", [](const std::string& text) {
			std::string old = text.substr(0, text.find('\n') + 1);
			old[20] = '1';
			return old; }, false },
	};
	for (const Case& test : cases) {
		std::string what = std::string("snapshot ") + test.name + ": ";
		Share share(work, "snapshot");
		WriteText(share.folder + "/a.txt", "a");
		WriteText(share.folder + "/b.txt", "b");
		std::string report, error;
		{
			SharedFolder shared(share.folder, share.image);
			shared.Prepare(report, error);
		}
		// BeOS edited a.txt and deleted b.txt
		BfsWriter::Node root = FolderNode("snapshot");
		root.children.push_back(TextNode("a.txt", "edited in BeOS"));
		Rewrite(share.image, root);
		std::string text = ReadText(share.image + ".snapshot");
		WriteText(share.image + ".snapshot", test.change(text));
		SharedFolder shared(share.folder, share.image);
		bool prepared = shared.Prepare(report, error);
		if (test.syncs) {
			Check(prepared && ReadText(share.folder + "/a.txt")
				== "edited in BeOS" && !Exists(share.folder + "/b.txt")
				&& !Exists(share.folder + "/a.txt (BeBox)"),
				what + "synced (" + report + error + ")");
		} else {
			Check(!prepared && ReadText(share.folder + "/a.txt") == "a"
				&& Exists(share.folder + "/b.txt"), what + "refused ("
				+ error.substr(0, 60) + "...)");
			Check(Exists(share.image) && ReadText(share.image + ".snapshot")
				== test.change(text), what + "volume and snapshot kept");
		}
	}
}

// Synced files get the mode BeOS gave them less the host's umask, as
// files the host creates do.
void
TestPermissions(const std::string& work)
{
	for (mode_t mask : { (mode_t)022, (mode_t)077 }) {
		auto octal = [](int value) {
			char text[16];
			snprintf(text, sizeof(text), "0%o", value);
			return std::string(text);
		};
		std::string what = "permissions (umask " + octal(mask) + "): ";
		Share share(work, "permissions");
		SharedFolder shared(share.folder, share.image);
		std::string report, error;
		shared.Prepare(report, error);
		BfsWriter::Node root = FolderNode("permissions");
		root.children.push_back(TextNode("m666", "a", 0666));
		root.children.push_back(TextNode("m777", "b", 0777));
		root.children.push_back(TextNode("m400", "c", 0400));
		Rewrite(share.image, root);
		mode_t old = umask(mask);
		bool synced = shared.Sync(report, error);
		umask(old);
		auto mode = [&](const char* name) {
			struct stat st;
			return stat((share.folder + "/" + name).c_str(), &st) == 0
				? (int)(st.st_mode & 07777) : -1;
		};
		Check(synced && mode("m666") == (int)(0666 & ~mask)
			&& mode("m777") == (int)(0777 & ~mask)
			&& mode("m400") == (int)(0600 & ~mask), what + "0666 -> "
			+ octal(mode("m666")) + ", 0777 -> " + octal(mode("m777"))
			+ ", 0400 -> " + octal(mode("m400")));
	}
}


// Any name BeOS can have syncs (the temporary file's name is short), and
// only the exact shape of a temporary file is kept from BeOS.
void
TestNames(const std::string& work)
{
	Share share(work, "names");
	WriteText(share.folder + "/notes.bebox-sync.backup", "a user's file");
	mkdir((share.folder + "/x.bebox-sync.abcdef").c_str(), 0755);
	WriteText(share.folder + "/x.bebox-sync.abcdef/inside.txt", "inside");
	WriteText(share.folder + "/.bebox-sync-0123abcd", "left over");
	mkdir((share.folder + "/.bebox-sync-89abcdef").c_str(), 0755);
	SharedFolder shared(share.folder, share.image);
	std::string report, error;
	Check(shared.Prepare(report, error), "names: folder shared");
	std::vector<BfsReader::Entry> entries;
	BfsReader::ListFromImage(share.image, "/", entries, error);
	std::set<std::string> names;
	for (const auto& entry : entries)
		names.insert(entry.name);
	Check(names.count("notes.bebox-sync.backup") == 1
		&& names.count("x.bebox-sync.abcdef") == 1
		&& names.count(".bebox-sync-89abcdef") == 1
		&& names.count(".bebox-sync-0123abcd") == 0,
		"names: only a left over temporary file is not shared");
	std::vector<u8> inside;
	Check(BfsReader::ExtractFromImage(share.image,
		"/x.bebox-sync.abcdef/inside.txt", inside, error)
		&& inside.size() == 6, "names: the folder's file shared");

	BfsWriter::Node root = FolderNode("names");
	for (int length : { 237, 238, 244, 245, 255 })
		root.children.push_back(TextNode(std::string(length, 'n'),
			std::to_string(length)));
	Rewrite(share.image, root);
	bool synced = shared.Sync(report, error);
	bool all = true;
	for (int length : { 237, 238, 244, 245, 255 }) {
		all = all && ReadText(share.folder + "/" + std::string(length, 'n'))
			== std::to_string(length);
	}
	Check(synced && all, "names: names of 237 to 255 bytes synced ("
		+ error + ")");
}

// A file changed on both sides whose name is too long for " (BeBox)":
// the copy's name is shortened, whole UTF-8 characters only.
void
TestLongConflict(const std::string& work)
{
	Share share(work, "conflict");
	std::string name;
	for (int i = 0; i < 125; i++)
		name += "\xc3\xa9";		// é: 250 bytes
	name += ".txt";
	WriteText(share.folder + "/" + name, "host");
	SharedFolder shared(share.folder, share.image);
	std::string report, error;
	shared.Prepare(report, error);
	WriteText(share.folder + "/" + name, "host, edited");
	BfsWriter::Node root = FolderNode("conflict");
	root.children.push_back(TextNode(name, "BeOS, edited"));
	Rewrite(share.image, root);
	bool synced = shared.Sync(report, error);
	std::string copy;
	if (DIR* dir = opendir(share.folder.c_str())) {
		while (struct dirent* entry = readdir(dir)) {
			std::string found = entry->d_name;
			if (found.find("(BeBox)") != std::string::npos)
				copy = found;
		}
		closedir(dir);
	}
	bool whole = true;		// no character cut in two
	for (size_t i = 0; i < copy.size(); ) {
		u8 c = copy[i];
		size_t length = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : 0;
		if (length == 0 || i + length > copy.size()
			|| (length == 2 && ((u8)copy[i + 1] & 0xc0) != 0x80)) {
			whole = false;
			break;
		}
		i += length;
	}
	Check(synced && !copy.empty() && copy.size() <= 255 && whole
		&& ReadText(share.folder + "/" + copy) == "BeOS, edited"
		&& ReadText(share.folder + "/" + name) == "host, edited",
		"conflict: copy of a long name (" + std::to_string(copy.size())
			+ " bytes) " + error);
}

// Names in a folder, but "." and "..".
std::set<std::string>
List(const std::string& folder)
{
	std::set<std::string> names;
	if (DIR* dir = opendir(folder.c_str())) {
		while (struct dirent* entry = readdir(dir)) {
			std::string name = entry->d_name;
			if (name != "." && name != "..")
				names.insert(name);
		}
		closedir(dir);
	}
	return names;
}


bool
IsFolder(const std::string& path)
{
	struct stat st;
	return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}


// BeOS put a folder where the host has a file, or a file where it has a
// folder: an unchanged one is replaced, a changed one (or a link) stays
// and BeOS's is "NAME (BeBox)". A sync tried again makes no second copy.
void
TestFolderAndFile(const std::string& work)
{
	enum Host { kUnchanged, kChanged, kLink };
	for (bool folderOnBeOS : { true, false }) {
		for (Host host : { kUnchanged, kChanged, kLink }) {
			if (!folderOnBeOS && host == kLink)
				continue;
			for (int variant = 0; variant < 3; variant++) {
				// a sync that works, fails, or a long name that fails
				bool failing = variant > 0;
				bool longName = variant == 2;
				if (longName && host != kChanged)
					continue;
				std::string name = longName ? std::string(250, 'n') : "x";
				std::string what = std::string(folderOnBeOS
					? "folder for a " : "file for a ")
					+ (host == kUnchanged ? "unchanged " : host == kChanged
						? "changed " : "")
					+ (host == kLink ? "link" : folderOnBeOS ? "file"
						: "folder")
					+ (failing ? ", the sync failing" : "")
					+ (longName ? ", a long name" : "") + ": ";
				Share share(work, "replace");
				const std::string x = share.folder + "/" + name;
				WriteText(share.folder + "/gone.txt", "deleted in BeOS");
				if (folderOnBeOS)
					WriteText(x, "host file");
				else {
					mkdir(x.c_str(), 0755);
					WriteText(x + "/f.txt", "in the host folder");
				}
				SharedFolder shared(share.folder, share.image);
				std::string report, error;
				shared.Prepare(report, error);
				if (host == kChanged) {
					if (folderOnBeOS)
						WriteText(x, "host file, edited");
					else
						WriteText(x + "/new.txt", "new on the host");
				} else if (host == kLink) {
					unlink(x.c_str());
					mkdir(share.Outside().c_str(), 0755);
					symlink(share.Outside().c_str(), x.c_str());
				}
				BfsWriter::Node root = FolderNode("replace");
				if (folderOnBeOS) {
					BfsWriter::Node folder = FolderNode(name);
					folder.children.push_back(TextNode("inner.txt",
						"from BeOS"));
					root.children.push_back(folder);
				} else
					root.children.push_back(TextNode(name, "BeOS file"));
				if (failing)	// a name the host cannot have
					root.children.push_back(TextNode("a/b", "refused"));
				Rewrite(share.image, root);
				bool synced = shared.Sync(report, error);
				std::string told = report + error;
				bool again = failing && !shared.Sync(report, error);
				std::string toldAgain = report + error;
				std::set<std::string> names = List(share.folder);
				bool temporaries = false;
				for (const std::string& name : names)
					temporaries |= name.compare(0, 12, ".bebox-sync-") == 0;
				Check(synced == !failing && (!failing || again)
					&& !temporaries, what + "synced as expected ("
					+ error.substr(0, 80) + ")");
				std::string copy = share.folder + "/"
					+ name.substr(0, 255 - 8) + " (BeBox)";
				bool replaced = host == kUnchanged && !failing;
				if (folderOnBeOS) {
					std::string folder = replaced || host == kUnchanged
						? x : copy;
					Check(IsFolder(folder)
						&& ReadText(folder + "/inner.txt") == "from BeOS",
						what + "BeOS's folder at " + Leaf(folder));
					if (host == kChanged)
						Check(ReadText(x) == "host file, edited", what
							+ "the host's file kept");
					if (host == kUnchanged && failing)
						Check(ReadText(copy) == "host file", what
							+ "the host's file put back as a copy");
					if (host == kLink)
						Check(List(share.Outside()).empty(), what
							+ "nothing through the link");
				} else {
					if (replaced)
						Check(ReadText(x) == "BeOS file", what
							+ "BeOS's file in place of the folder");
					else {
						Check(IsFolder(x) && ReadText(copy) == "BeOS file",
							what + "BeOS's file as a copy beside the folder");
					}
					if (host == kChanged)
						Check(ReadText(x + "/new.txt") == "new on the host",
							what + "the host's new file kept");
				}
				// the user is told of a copy made, once
				bool copyMade = Exists(copy);
				std::string copyName = Leaf(copy);
				Check(!copyMade || told.find(copyName) != std::string::npos,
					what + "the copy reported");
				if (copyMade && host == kUnchanged && folderOnBeOS)
					Check(told.find("host's version kept") != std::string::npos,
						what + "reported as the host's version");
				if (failing)
					Check(toldAgain.find(copyName) == std::string::npos,
						what + "not reported again when tried again");
				size_t copies = 0;
				for (const std::string& name : names)
					copies += name.find("(BeBox") != std::string::npos;
				Check(copies <= 1, what + std::to_string(copies)
					+ " copies");
				Check(Exists(share.folder + "/gone.txt") == failing,
					what + (failing ? "nothing deleted" : "BeOS's deletion "
						"made"));
			}
		}
	}
}

int sFlushes = 0;


void
CountFlush()
{
	sFlushes++;
}


// The host's disk has what a sync wrote before the volume is deleted; a
// file system without fsync is not a write error.
void
TestFlush(const std::string& work)
{
	void (*original)() = SharedFolder::sFlushHost;
	SharedFolder::sFlushHost = CountFlush;
	for (bool changes : { true, false }) {
		Share share(work, "flush");
		WriteText(share.folder + "/a.txt", "a");
		SharedFolder shared(share.folder, share.image);
		std::string report, error;
		shared.Prepare(report, error);
		BfsWriter::Node root = FolderNode("flush");
		root.children.push_back(TextNode("a.txt", changes ? "edited" : "a"));
		if (changes)
			Rewrite(share.image, root);
		sFlushes = 0;
		bool synced = shared.Sync(report, error);
		Check(synced && sFlushes == (changes ? 1 : 0) && !Exists(share.image),
			std::string("flush: ") + (changes ? "changes" : "no changes")
				+ ", " + std::to_string(sFlushes) + " flush(es) before the "
				"volume is deleted");
	}
	SharedFolder::sFlushHost = original;

	int pipeEnds[2];
	Check(pipe(pipeEnds) == 0 && FlushToDisk(pipeEnds[1], "a pipe"),
		"flush: nothing to flush to (EINVAL) is no error");
	close(pipeEnds[0]);
	close(pipeEnds[1]);
	Check(!FlushToDisk(pipeEnds[1], "closed"), "flush: a real error is one");
}

// Runs 'work' on a thread with a stack of 'size' bytes (as the app's job
// thread: 256 KB on Haiku).
void
OnSmallStack(size_t size, const std::function<void()>& work)
{
	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, size);
	pthread_t thread;
	auto run = [](void* data) -> void* {
		(*(const std::function<void()>*)data)();
		return nullptr;
	};
	if (pthread_create(&thread, &attributes, run, (void*)&work) == 0)
		pthread_join(thread, nullptr);
	else
		Check(false, "deep: a thread to run on");
	pthread_attr_destroy(&attributes);
}


// Folders as deep as a BeOS path allows (512 levels of one letter), on the
// host and on the volume, shared and synced from a thread with a small
// stack.
void
TestDeepFolders(const std::string& work)
{
	Share share(work, "deep");
	// as deep as the host's paths allow too (Haiku: 1024 bytes), room
	// left for a temporary file's name
	char* real = realpath(share.folder.c_str(), nullptr);
	int room = (int)(PATH_MAX - 1 - (real != nullptr ? strlen(real)
		: share.folder.size()) - 40) / 2;
	free(real);
	const int kLevels = std::min(500, room);
	std::string path = share.folder;
	for (int i = 0; i < kLevels; i++) {
		path += "/d";
		mkdir(path.c_str(), 0755);
	}
	WriteText(path + "/bottom.txt", "host");
	bool prepared = false, synced = false;
	std::string report, error;
	SharedFolder shared(share.folder, share.image);
	OnSmallStack(256 << 10, [&]() {
		prepared = shared.Prepare(report, error);
	});
	Check(prepared, "deep: " + std::to_string(kLevels) + " host folders shared ("
		+ error + ")");

	// BeOS made a file at the bottom
	BfsWriter::Node root = FolderNode("deep");
	BfsWriter::Node* node = &root;
	for (int i = 0; i < kLevels; i++) {
		node->children.push_back(FolderNode("d"));
		node = &node->children.back();
	}
	node->children.push_back(TextNode("bottom.txt", "host"));
	node->children.push_back(TextNode("beos.txt", "from BeOS"));
	Rewrite(share.image, root);
	OnSmallStack(256 << 10, [&]() {
		synced = shared.Sync(report, error);
	});
	Check(synced && ReadText(path + "/beos.txt") == "from BeOS",
		"deep: " + std::to_string(kLevels) + " folders on the volume synced ("
		+ error + ")");

	// deeper on the host than BeOS can go: shared without those (where
	// the host's paths allow it)
	if (room < 520) {
		printf("skip: deep: more than 512 levels (paths of %d bytes)\n",
			PATH_MAX);
		return;
	}
	Share deeper(work, "deeper");
	path = deeper.folder;
	for (int i = 0; i < 520; i++) {
		path += "/d";
		mkdir(path.c_str(), 0755);
	}
	SharedFolder more(deeper.folder, deeper.image);
	error.clear();
	OnSmallStack(256 << 10, [&]() {
		prepared = more.Prepare(report, error);
	});
	Check(prepared && report.find("not shared") != std::string::npos,
		"deep: 520 host folders shared but the deepest (" + report + error
		+ ")");
}

// Attributes as Haiku keeps them: on the node a path leads to, links
// followed (BNode(path)).
class LinkFollowingAttributes : public HostAttributes {
public:
	virtual bool Read(const std::string& path,
		std::vector<BfsAttribute>& attributes)
	{
		attributes = store[Real(path)];
		return true;
	}

	virtual bool Write(const std::string& path,
		const std::vector<BfsAttribute>& attributes)
	{
		store[Real(path)] = attributes;
		return true;
	}

	static std::string Real(const std::string& path)
	{
		char* real = realpath(path.c_str(), nullptr);
		std::string result = real != nullptr ? real : path;
		free(real);
		return result;
	}

	std::map<std::string, std::vector<BfsAttribute> > store;
};


// BeOS changed only a file's attributes, and the host has put a link in
// the file's place: nothing is written at the link's target. A shared
// folder that is itself a link still gets its attributes.
void
TestAttributesThroughLink(const std::string& work)
{
	Share share(work, "attributes");
	mkdir(share.Outside().c_str(), 0755);
	const std::string target = share.Outside() + "/target.txt";
	WriteText(target, "text");
	WriteText(share.folder + "/a.txt", "text");
	// the shared folder is reached through a link
	std::string linked = work + "/attributes-link";
	unlink(linked.c_str());
	symlink(LinkFollowingAttributes::Real(share.folder).c_str(),
		linked.c_str());

	LinkFollowingAttributes attributes;
	BfsAttribute type = { "BEOS:TYPE", 0x4d494d53,
		std::vector<u8>({ 't', 'e', 'x', 't', '/', 'p', 0 }) };
	attributes.store[LinkFollowingAttributes::Real(share.folder + "/a.txt")]
		.push_back(type);
	attributes.store[LinkFollowingAttributes::Real(share.folder)]
		.push_back(type);
	SharedFolder shared(linked, share.image, &attributes);
	std::string report, error;
	bool prepared = shared.Prepare(report, error);
	Check(prepared, "attributes: shared (" + error + ")");
	attributes.store.clear();
	unlink((share.folder + "/a.txt").c_str());
	symlink(LinkFollowingAttributes::Real(target).c_str(),
		(share.folder + "/a.txt").c_str());

	// The volume as it was, but BeOS changed the attributes of a.txt and
	// of the folder (as if: the snapshot has other ones).
	std::string snapshot = ReadText(share.image + ".snapshot");
	std::string changed;
	size_t position = 0;
	while (position < snapshot.size()) {
		size_t end = snapshot.find('\n', position);
		if (end == std::string::npos)
			end = snapshot.size();
		std::string line = snapshot.substr(position, end - position);
		position = end + 1;
		if (line.compare(0, 3, "D\t\t") == 0
			|| line.compare(0, 9, "F\t/a.txt\t") == 0)
			line = line.substr(0, line.rfind('\t')) + "\t1";
		changed += line + "\n";
	}
	WriteText(share.image + ".snapshot", changed);
	bool synced = shared.Sync(report, error);
	Check(synced, "attributes: synced (" + report + error + ")");
	Check(attributes.store[LinkFollowingAttributes::Real(target)].empty(),
		"attributes: nothing written at the link's target");
	Check(!attributes.store[LinkFollowingAttributes::Real(share.folder)]
		.empty(), "attributes: the linked shared folder got its own");
}

// What a sync changes on the host is flushed before the volume goes,
// also when it only made folders or wrote attributes, and folders made
// are reported (attributes are not: Tracker changes them all the time);
// the trash folders a sync makes and removes again count for nothing.
void
TestFoldersAndAttributes(const std::string& work)
{
	void (*original)() = SharedFolder::sFlushHost;
	SharedFolder::sFlushHost = CountFlush;
	BfsAttribute type = { "BEOS:TYPE", 0x4d494d53,
		std::vector<u8>({ 't', 'e', 'x', 't', '/', 'p', 0 }) };

	enum Kind { kFolders, kTrash, kFileAttributes, kFolderAttributes,
		kFailing };
	const char* names[] = { "only folders", "only the empty trash",
		"only a file's attributes", "only the folder's attributes",
		"folders, the sync failing" };
	for (Kind kind : { kFolders, kTrash, kFileAttributes, kFolderAttributes,
			kFailing }) {
		std::string what = std::string("flush, ") + names[kind] + ": ";
		Share share(work, "made");
		LinkFollowingAttributes attributes;
		if (kind == kFileAttributes || kind == kFolderAttributes) {
			WriteText(share.folder + "/a.txt", "a");
			std::string path = kind == kFileAttributes
				? share.folder + "/a.txt" : share.folder;
			attributes.store[LinkFollowingAttributes::Real(path)]
				.push_back(type);
		}
		SharedFolder shared(share.folder, share.image, &attributes);
		std::string report, error;
		shared.Prepare(report, error);
		if (kind == kFileAttributes || kind == kFolderAttributes) {
			// BeOS changed the attributes: the snapshot has other ones
			std::string snapshot = ReadText(share.image + ".snapshot");
			std::string changed;
			size_t position = 0;
			while (position < snapshot.size()) {
				size_t end = snapshot.find('\n', position);
				if (end == std::string::npos)
					end = snapshot.size();
				std::string line = snapshot.substr(position, end - position);
				position = end + 1;
				if ((kind == kFolderAttributes
						&& line.compare(0, 3, "D\t\t") == 0)
					|| (kind == kFileAttributes
						&& line.compare(0, 9, "F\t/a.txt\t") == 0))
					line = line.substr(0, line.rfind('\t')) + "\t1";
				changed += line + "\n";
			}
			WriteText(share.image + ".snapshot", changed);
		} else {
			BfsWriter::Node root = FolderNode("made");
			if (kind == kTrash) {
				BfsWriter::Node home = FolderNode("home");
				BfsWriter::Node desktop = FolderNode("Desktop");
				desktop.children.push_back(FolderNode("Trash"));
				home.children.push_back(desktop);
				root.children.push_back(home);
			} else {
				BfsWriter::Node outer = FolderNode("outer");
				BfsWriter::Node inner = FolderNode("inner");
				inner.children.push_back(FolderNode("innermost"));
				outer.children.push_back(inner);
				root.children.push_back(outer);
				if (kind == kFailing)	// a name the host cannot have
					root.children.push_back(TextNode("a/b", "refused"));
			}
			Rewrite(share.image, root);
		}
		sFlushes = 0;
		attributes.store.clear();
		bool synced = shared.Sync(report, error);
		Check(synced == (kind != kFailing), what + "synced as expected ("
			+ error.substr(0, 60) + ")");
		int flushes = kind == kTrash ? 0 : 1;
		Check(sFlushes == flushes, what + std::to_string(sFlushes)
			+ " flush(es), " + std::to_string(flushes) + " expected");
		if (kind == kFolders) {
			Check(IsFolder(share.folder + "/outer/inner/innermost")
				&& report.find("0 file(s) and 3 folder(s) from BeOS")
					!= std::string::npos, what + "reported (" + report + ")");
		} else if (kind == kFailing) {
			Check(IsFolder(share.folder + "/outer/inner/innermost"),
				what + "the folders made");
		} else {
			Check(report.empty(), what + "nothing reported (" + report + ")");
			if (kind == kTrash)
				Check(!Exists(share.folder + "/home"), what
					+ "no trash folders left");
			else
				Check(!attributes.store.empty(), what + "attributes written");
		}
	}
	SharedFolder::sFlushHost = original;
}
}	// namespace


int
main(int argc, char** argv)
{
	std::string work = argc > 1 ? argv[1] : "/tmp";
	// a test's name as the second argument: that one only
	std::string only = argc > 2 ? argv[2] : "";
	umask(022);
	const struct {
		const char* name;
		void (*run)(const std::string&);
	} tests[] = {
		{ "loop", TestFolderLoop },
		{ "link", TestDeleteThroughLink },
		{ "snapshot", TestSnapshotCut },
		{ "permissions", TestPermissions },
		{ "names", TestNames },
		{ "conflict", TestLongConflict },
		{ "replace", TestFolderAndFile },
		{ "flush", TestFlush },
		{ "deep", TestDeepFolders },
		{ "attributes", TestAttributesThroughLink },
		{ "made", TestFoldersAndAttributes },
	};
	for (const auto& test : tests) {
		if (only.empty() || only == test.name)
			test.run(work);
	}
	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
