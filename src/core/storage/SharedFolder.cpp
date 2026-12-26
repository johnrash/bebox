/*
 * BeBox emulator - a host folder shared with BeOS as a SCSI disk.
 * Copyright 2026, the BeBox emulator authors. MIT License.
 */
#include "SharedFolder.h"

#include "BfsReader.h"
#include "DiskImage.h"
#include "Qcow2Image.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <ctime>
#include <memory>
#include <set>
#include <unordered_map>

namespace bebox {

void (*SharedFolder::sFlushHost)() = ::sync;

namespace {

// Folders as deep as a BeOS path allows (1024 bytes: 512 levels of one
// letter); deeper ones are not shared.
const int kMaxDepth = 512;

// Sharing and syncing go down the folders recursively: they run on a
// thread of their own with a stack for that, whatever thread calls them
// (a job thread on Haiku has 256 KB; 16 MB is Haiku's most).
const size_t kWorkStack = 16 << 20;

bool
OnOwnStack(const std::function<bool()>& work)
{
	struct Job {
		const std::function<bool()>* work;
		bool result;
	} job = { &work, false };
	pthread_attr_t attributes;
	pthread_t thread;
	if (pthread_attr_init(&attributes) != 0)
		return work();
	bool started = pthread_attr_setstacksize(&attributes, kWorkStack) == 0
		&& pthread_create(&thread, &attributes, [](void* data) -> void* {
			Job* job = (Job*)data;
			job->result = (*job->work)();
			return nullptr;
		}, &job) == 0;
	pthread_attr_destroy(&attributes);
	if (!started)
		return work();
	pthread_join(thread, nullptr);
	return job.result;
}

constexpr u32
Code(const char (&c)[5])
{
	return ((u32)(u8)c[0] << 24) | ((u32)(u8)c[1] << 16)
		| ((u32)(u8)c[2] << 8) | (u32)(u8)c[3];
}


bool
HostIsLittleEndian()
{
	u16 value = 1;
	return *(u8*)&value == 1;
}


s64
ModifiedNs(const struct stat& st)
{
	return (s64)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
}


u64
HashAttributes(std::vector<BfsAttribute> attributes)
{
	std::sort(attributes.begin(), attributes.end(),
		[](const BfsAttribute& a, const BfsAttribute& b) {
			return a.name < b.name;
		});
	u64 hash = 14695981039346656037ull;
	auto mix = [&hash](const void* data, size_t length) {
		const u8* bytes = (const u8*)data;
		for (size_t i = 0; i < length; i++)
			hash = (hash ^ bytes[i]) * 1099511628211ull;
	};
	for (const BfsAttribute& attribute : attributes) {
		mix(attribute.name.data(), attribute.name.size() + 1);
		mix(&attribute.type, sizeof(attribute.type));
		u64 size = attribute.data.size();
		mix(&size, sizeof(size));
		mix(attribute.data.data(), attribute.data.size());
	}
	return hash;
}


std::string
Escape(const std::string& text)
{
	std::string result;
	for (char c : text) {
		if (c == '\\')
			result += "\\\\";
		else if (c == '\t')
			result += "\\t";
		else if (c == '\n')
			result += "\\n";
		else
			result += c;
	}
	return result;
}


std::string
Unescape(const std::string& text)
{
	std::string result;
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] == '\\' && i + 1 < text.size()) {
			char c = text[++i];
			result += c == 't' ? '\t' : c == 'n' ? '\n' : c;
		} else
			result += text[i];
	}
	return result;
}


std::string
Leaf(const std::string& path)
{
	size_t slash = path.find_last_of('/');
	return slash == std::string::npos ? path : path.substr(slash + 1);
}


// Files being synced back: ".bebox-sync-" and 8 hexadecimal digits, in
// the target's folder, renamed over the target when complete. Short, so
// that any name BeOS can have can be synced; one an interrupted sync
// left behind is not shared with BeOS (only that exact shape, and only
// files). 1.3 named them NAME.bebox-sync.XXXXXX: as a user's file can be
// named like that, those are shared.
const char kTemporaryPrefix[] = ".bebox-sync-";
const size_t kTemporaryLength = sizeof(kTemporaryPrefix) - 1 + 8;


bool
IsSyncTemporary(const std::string& name)
{
	if (name.size() != kTemporaryLength
		|| name.compare(0, sizeof(kTemporaryPrefix) - 1, kTemporaryPrefix)
			!= 0)
		return false;
	for (size_t i = sizeof(kTemporaryPrefix) - 1; i < name.size(); i++) {
		if (!isdigit((unsigned char)name[i])
			&& (name[i] < 'a' || name[i] > 'f'))
			return false;
	}
	return true;
}


// A new file of its own in 'folder' (never one of the host's, nor through
// a link), created with 'mode' less the umask, as open() does.
int
CreateTemporary(const std::string& folder, mode_t mode, std::string& path)
{
	// unique by O_EXCL; the number only makes a clash unlikely
	static u32 sCounter = (u32)getpid() * 2654435761u ^ (u32)time(nullptr);
	for (int attempt = 0; attempt < 100; attempt++) {
		char name[32];
		sCounter = sCounter * 1664525u + 1013904223u;
		snprintf(name, sizeof(name), "%s%08x", kTemporaryPrefix,
			(unsigned)sCounter);
		path = folder + "/" + name;
		int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
			mode);
		if (fd >= 0 || errno != EEXIST)
			return fd;
	}
	errno = EEXIST;
	return -1;
}


// A single file name: not empty, not "." or "..", no '/' and no NUL.
bool
IsPlainName(const std::string& name)
{
	return !name.empty() && name != "." && name != ".."
		&& name.find('/') == std::string::npos
		&& name.find('\0') == std::string::npos;
}


// The folder 'relative' (from 'folder') is in, opened name by name
// without following a link (-1 if a link or no folder is on the way):
// what is done through it stays inside the shared folder, also when the
// host changes the folders meanwhile.
int
OpenParent(const std::string& folder, const std::string& relative)
{
	int fd = open(folder.c_str(), O_RDONLY | O_DIRECTORY);
	size_t start = 1;
	size_t slash = relative.find('/', start);
	while (fd >= 0 && slash != std::string::npos) {
		std::string name = relative.substr(start, slash - start);
		int next = name.empty() || name == "." || name == ".." ? -1
			: openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		close(fd);
		fd = next;
		start = slash + 1;
		slash = relative.find('/', start);
	}
	return fd;
}


// A name for a message: control characters as '?'.
std::string
Printable(const std::string& name)
{
	std::string text;
	for (char c : name)
		text += (unsigned char)c < 0x20 ? '?' : c;
	return text;
}


// "NAME (BeBox)", numbered when that exists too. A name too long for the
// host (255 bytes) is shortened, never in the middle of a UTF-8
// character. With 'reuseFolder', a folder of such a name that is there
// already (from a sync tried before) is the one.
std::string
ConflictName(const std::string& path, bool reuseFolder = false)
{
	size_t slash = path.find_last_of('/');
	std::string folder = slash == std::string::npos ? std::string()
		: path.substr(0, slash + 1);
	std::string leaf = slash == std::string::npos ? path
		: path.substr(slash + 1);
	auto named = [&](const std::string& suffix) {
		size_t keep = leaf.size();
		if (keep + suffix.size() > 255) {
			keep = 255 - suffix.size();
			while (keep > 0 && ((u8)leaf[keep] & 0xc0) == 0x80)
				keep--;
		}
		return folder + leaf.substr(0, keep) + suffix;
	};
	std::string base = named(" (BeBox)");
	for (int i = 1; i < 1000; i++) {
		std::string name = i == 1 ? base
			: named(" (BeBox " + std::to_string(i) + ")");
		struct stat st;
		if (lstat(name.c_str(), &st) != 0
			|| (reuseFolder && S_ISDIR(st.st_mode)))
			return name;
	}
	return base;
}

}	// namespace


SharedFolder::SharedFolder(const std::string& folder, const std::string& image,
	HostAttributes* attributes)
	:
	fFolder(folder),
	fImage(image),
	fAttributes(attributes),
	fTooDeep(0)
{
	while (fFolder.size() > 1 && fFolder.back() == '/')
		fFolder.pop_back();
}


void
SharedFolder::SwapAttribute(u32 type, std::vector<u8>& data)
{
	size_t element = 0;
	size_t limit = data.size();
	switch (type) {
		case Code("SHRT"):
		case Code("USHT"):
			element = 2;
			break;
		case Code("LONG"):
		case Code("ULNG"):
		case Code("FLOT"):
		case Code("RECT"):
		case Code("BPNT"):
		case Code("APPF"):
			element = 4;
			break;
		case Code("LLNG"):
		case Code("ULLG"):
		case Code("DBLE"):
		case Code("OFFT"):
			element = 8;
			break;
		case Code("TIME"):
			element = data.size() == 8 ? 8 : 4;
			break;
		case Code("APPV"):
			// version_info: five uint32, then two strings
			element = 4;
			limit = std::min<size_t>(limit, 20);
			break;
		default:
			return;
	}
	for (size_t i = 0; i + element <= limit; i += element)
		std::reverse(data.begin() + i, data.begin() + i + element);
}


std::vector<BfsAttribute>
SharedFolder::_HostAttributes(const std::string& path)
{
	std::vector<BfsAttribute> attributes;
	struct stat st;
	if (path != fFolder
		&& (lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode)))
		return attributes;
	if (fAttributes == nullptr || !fAttributes->Read(path, attributes))
		return std::vector<BfsAttribute>();
	if (HostIsLittleEndian()) {
		for (BfsAttribute& attribute : attributes)
			SwapAttribute(attribute.type, attribute.data);
	}
	return attributes;
}


// True when something was written.
bool
SharedFolder::_WriteHostAttributes(const std::string& path,
	std::vector<BfsAttribute> attributes)
{
	if (fAttributes == nullptr || attributes.empty())
		return false;
	// never through a link the host has put in place of a file or a folder
	// (the attribute calls follow links); the shared folder itself may be
	// one
	struct stat st;
	if (path != fFolder
		&& (lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode)))
		return false;
	if (HostIsLittleEndian()) {
		for (BfsAttribute& attribute : attributes)
			SwapAttribute(attribute.type, attribute.data);
	}
	fAttributes->Write(path, attributes);
	return true;
}


// #pragma mark - building the volume


bool
SharedFolder::_ScanFolder(const std::string& relative, BfsWriter::Node& node,
	u64& bytes, int depth, std::string& error)
{
	std::string path = fFolder + relative;
	DIR* dir = opendir(path.c_str());
	if (dir == nullptr) {
		error = "cannot read the folder " + path;
		return false;
	}
	std::vector<std::string> names;
	while (struct dirent* entry = readdir(dir)) {
		std::string name = entry->d_name;
		if (name != "." && name != ".." && name.size() <= 255)
			names.push_back(name);
	}
	closedir(dir);
	std::sort(names.begin(), names.end());

	for (const std::string& name : names) {
		std::string childRelative = relative + "/" + name;
		std::string full = fFolder + childRelative;
		struct stat st;
		if (lstat(full.c_str(), &st) != 0)
			continue;
		BfsWriter::Node child;
		child.name = name;
		child.permissions = st.st_mode & 07777;
		child.modified = st.st_mtim.tv_sec;
		child.created = st.st_mtim.tv_sec;
		Record record;
		record.hostModified = ModifiedNs(st);
		if (S_ISDIR(st.st_mode)) {
			if (depth + 1 >= kMaxDepth) {
				fTooDeep++;
				continue;
			}
			child.directory = true;
			record.directory = true;
			child.attributes = _HostAttributes(full);
			if (!_ScanFolder(childRelative, child, bytes, depth + 1, error))
				return false;
		} else if (S_ISREG(st.st_mode) && !IsSyncTemporary(name)) {
			child.size = (u64)st.st_size;
			record.hostSize = child.size;
			child.attributes = _HostAttributes(full);
			child.read = [full](u64 offset, void* buffer, size_t length) {
				int fd = open(full.c_str(), O_RDONLY);
				if (fd < 0)
					return false;
				size_t done = 0;
				bool ok = true;
				while (done < length) {
					ssize_t got = pread(fd, (u8*)buffer + done, length - done,
						(off_t)(offset + done));
					if (got < 0 && errno == EINTR)
						continue;
					if (got < 0)
						ok = false;
					if (got <= 0)
						break;
					done += (size_t)got;
				}
				close(fd);
				// a file that shrank meanwhile reads as zeros (an error
				// fails the volume: "cannot read NAME")
				memset((u8*)buffer + done, 0, length - done);
				return ok;
			};
		} else
			continue;		// symbolic links and special files stay out
		bytes += (child.size + 2 * BfsWriter::kBlockSize) & ~(u64)2047;
		for (const BfsAttribute& attribute : child.attributes)
			bytes += attribute.data.size() + BfsWriter::kBlockSize;
		fRecords.push_back(std::make_pair(childRelative, record));
		node.children.push_back(std::move(child));
	}
	return true;
}


// The snapshot entries: what the volume holds as written.
void
SharedFolder::_Record(const std::string& relative,
	const BfsWriter::Node& node)
{
	std::unordered_map<std::string, size_t> index;
	for (size_t i = 0; i < fRecords.size(); i++)
		index[fRecords[i].first] = i;
	std::function<void(const std::string&, const BfsWriter::Node&)> record
		= [&](const std::string& parent, const BfsWriter::Node& directory) {
		for (const BfsWriter::Node& child : directory.children) {
			std::string childRelative = parent + "/" + child.name;
			auto found = index.find(childRelative);
			if (found != index.end()) {
				Record& entry = fRecords[found->second].second;
				entry.bfsModified = child.storedModified;
				entry.bfsSize = child.size;
				entry.attributesHash = HashAttributes(child.attributes);
			}
			if (child.directory)
				record(childRelative, child);
		}
	};
	record(relative, node);
}


bool
SharedFolder::_Build(std::string& error)
{
	struct stat st;
	if (stat(fFolder.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
		error = "the shared folder " + fFolder + " does not exist";
		return false;
	}
	fRecords.clear();
	BfsWriter::Node root;
	root.directory = true;
	root.name = Leaf(fFolder);
	root.permissions = st.st_mode & 07777;
	root.modified = root.created = st.st_mtim.tv_sec;
	root.attributes = _HostAttributes(fFolder);
	u64 bytes = 0;
	fTooDeep = 0;
	if (!_ScanFolder("", root, bytes, 0, error))
		return false;

	// room to grow: twice the content and 512 MB, at least 1 GB
	u64 size = std::max<u64>(1ull << 30, bytes * 2 + (512ull << 20));
	size = (size + (1 << 20) - 1) & ~(u64)((1 << 20) - 1);
	unlink(fImage.c_str());
	if (!Qcow2Image::Create(fImage, size, error))
		return false;
	std::unique_ptr<DiskImage> image = DiskImage::Open(fImage, false, error);
	if (!image)
		return false;
	std::string name = root.name.substr(0, 31);
	if (!BfsWriter::Write([&image](u64 offset, const void* buffer,
				size_t length) {
				return image->Write(offset, buffer, length);
			}, size, name, root, error)) {
		image.reset();
		unlink(fImage.c_str());
		return false;
	}
	image->Flush();
	_Record("", root);
	Record rootRecord;
	rootRecord.directory = true;
	rootRecord.attributesHash = HashAttributes(root.attributes);
	fRecords.push_back(std::make_pair(std::string(), rootRecord));
	if (!_SaveSnapshot()) {
		error = "cannot write " + fImage + ".snapshot";
		return false;
	}
	return true;
}


// Written next to the old one, then renamed: a snapshot is whole or the
// old one.
bool
SharedFolder::_SaveSnapshot()
{
	std::string path = fImage + ".snapshot";
	std::string temporary = path + ".new";
	FILE* file = fopen(temporary.c_str(), "w");
	if (file == nullptr)
		return false;
	// version 2: an end line with the number of records (a cut off
	// snapshot is not mistaken for a whole one)
	fprintf(file, "BeBox shared folder 2\t%s\n", Escape(fFolder).c_str());
	for (const auto& item : fRecords) {
		const Record& record = item.second;
		fprintf(file, "%c\t%s\t%llu\t%lld\t%lld\t%llu\t%llu\n",
			record.directory ? 'D' : 'F', Escape(item.first).c_str(),
			(unsigned long long)record.hostSize,
			(long long)record.hostModified, (long long)record.bfsModified,
			(unsigned long long)record.bfsSize,
			(unsigned long long)record.attributesHash);
	}
	fprintf(file, "end\t%zu\n", fRecords.size());
	// on the disk before it replaces the old one (a host crash leaves
	// one or the other, not an empty file)
	bool ok = fflush(file) == 0 && !ferror(file)
		&& FlushToDisk(fileno(file), temporary);
	ok = fclose(file) == 0 && ok;
	if (!ok || rename(temporary.c_str(), path.c_str()) != 0) {
		unlink(temporary.c_str());
		return false;
	}
	return true;
}


bool
SharedFolder::_LoadSnapshot()
{
	fRecords.clear();
	std::string path = fImage + ".snapshot";
	FILE* file = fopen(path.c_str(), "r");
	if (file == nullptr)
		return false;
	std::string text;
	char buffer[65536];
	size_t got;
	while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0)
		text.append(buffer, got);
	bool readError = ferror(file) != 0;
	fclose(file);
	// Version 2 ends with "end\tCOUNT". Version 1 (1.2, 1.3) has no end
	// line: whole as far as it can tell, every line complete and the
	// folder's own record there.
	int version = text.compare(0, 22, "BeBox shared folder 2\t") == 0 ? 2
		: text.compare(0, 22, "BeBox shared folder 1\t") == 0 ? 1 : 0;
	size_t position = text.find('\n');
	if (readError || version == 0 || position == std::string::npos
		|| text.back() != '\n')
		return false;
	fSnapshotFolder = Unescape(text.substr(22, position - 22));
	position++;
	bool ended = false;
	bool root = false;
	bool bad = false;
	auto number = [](const std::string& field, u64& value) {
		char* end = nullptr;
		errno = 0;
		value = strtoull(field.c_str(), &end, 10);
		return !field.empty() && errno == 0 && *end == '\0';
	};
	auto signedNumber = [](const std::string& field, s64& value) {
		char* end = nullptr;
		errno = 0;
		value = strtoll(field.c_str(), &end, 10);
		return !field.empty() && errno == 0 && *end == '\0';
	};
	while (position < text.size()) {
		size_t end = text.find('\n', position);
		std::string line = text.substr(position, end - position);
		position = end + 1;
		std::vector<std::string> fields;
		size_t start = 0;
		for (;;) {
			size_t tab = line.find('\t', start);
			fields.push_back(line.substr(start, tab == std::string::npos
				? std::string::npos : tab - start));
			if (tab == std::string::npos)
				break;
			start = tab + 1;
		}
		u64 count;
		if (version == 2 && fields.size() == 2 && fields[0] == "end") {
			ended = number(fields[1], count) && count == fRecords.size()
				&& position == text.size();
			break;
		}
		Record record;
		if (fields.size() != 7 || (fields[0] != "D" && fields[0] != "F")
			|| !number(fields[2], record.hostSize)
			|| !signedNumber(fields[3], record.hostModified)
			|| !signedNumber(fields[4], record.bfsModified)
			|| !number(fields[5], record.bfsSize)
			|| !number(fields[6], record.attributesHash)) {
			bad = true;
			break;
		}
		record.directory = fields[0] == "D";
		std::string name = Unescape(fields[1]);
		root = root || (name.empty() && record.directory);
		fRecords.push_back(std::make_pair(name, record));
	}
	// every snapshot has the root's record (the writer puts it first)
	bool whole = !bad && root && (version == 1 || ended);
	if (!whole) {
		fRecords.clear();
		return false;
	}
	return true;
}


namespace {

std::string
UnreadableSnapshot(const std::string& folder, const std::string& image)
{
	return "The record of the shared folder " + folder + " (" + image
		+ ".snapshot) cannot be read, so the changes BeOS made on its "
		"volume (" + image + ") cannot be copied to the folder. Both files "
		"are kept and the folder is not shared this time. To get the "
		"changes, copy them from the volume (bebox-img ls and bebox-img "
		"extract read it). To share the folder again and drop the changes "
		"not yet copied, delete " + image + ".snapshot.";
}

}	// namespace


bool
SharedFolder::Prepare(std::string& report, std::string& error)
{
	return OnOwnStack([&]() { return _Prepare(report, error); });
}


bool
SharedFolder::_Prepare(std::string& report, std::string& error)
{
	report.clear();
	struct stat st;
	bool leftOver = stat((fImage + ".snapshot").c_str(), &st) == 0
		&& stat(fImage.c_str(), &st) == 0;
	if (leftOver) {
		if (!_LoadSnapshot()) {
			// Without the snapshot the volume cannot be synced, and a new
			// one would replace BeOS's changes on it: both are kept, and
			// the folder is not shared until the user decides.
			error = UnreadableSnapshot(fFolder, fImage);
			return false;
		}
		std::string syncReport;
		std::string syncError;
		if (!_SyncBack(syncReport, syncError)) {
			// not cleanly unmounted: BeOS gets the volume back to repair
			if (_LoadSnapshot()) {
				report = syncError;
				return true;
			}
		} else
			report = syncReport;
	}
	if (!_Build(error))
		return false;
	if (fTooDeep > 0) {
		if (!report.empty())
			report += " ";
		report += "Shared folder \"" + Leaf(fFolder) + "\": "
			+ std::to_string(fTooDeep) + " folder(s) more than "
			+ std::to_string(kMaxDepth) + " levels deep are not shared "
			"(BeOS cannot open them).";
	}
	return true;
}


// #pragma mark - syncing back


bool
SharedFolder::Sync(std::string& report, std::string& error)
{
	return OnOwnStack([&]() { return _SyncBack(report, error); });
}


bool
SharedFolder::_SyncBack(std::string& report, std::string& error)
{
	report.clear();
	if (!_LoadSnapshot()) {
		struct stat st;
		error = stat((fImage + ".snapshot").c_str(), &st) == 0
			? UnreadableSnapshot(fFolder, fImage)
			: "no snapshot of the shared folder " + fFolder;
		return false;
	}
	std::unique_ptr<DiskImage> image = DiskImage::Open(fImage, true, error);
	if (!image)
		return false;
	std::string currentFolder = fFolder;
	fFolder = fSnapshotFolder;
	bool result = _Sync(*image, report, error);
	fFolder = currentFolder;
	image.reset();
	if (result) {
		unlink((fImage + ".snapshot").c_str());
		unlink(fImage.c_str());
	}
	return result;
}


bool
SharedFolder::_Sync(DiskImage& volume, std::string& report,
	std::string& error)
{
	DiskImage* image = &volume;
	BfsReader reader([&image](u64 offset, void* buffer, size_t length) {
		return image->Read(offset, buffer, length);
	});
	std::vector<u64> volumes = reader.FindVolumes(std::vector<u64>());
	if (volumes.empty() || !reader.Mount(volumes[0])) {
		error = "the shared volume of " + fFolder + " is damaged";
		return false;
	}
	if (!reader.IsClean()) {
		error = "BeOS did not shut down cleanly: the changes to the shared "
			"folder " + fFolder + " come back at the next power on, after "
			"BeOS has repaired the volume.";
		return false;
	}

	std::map<std::string, Record> records(fRecords.begin(), fRecords.end());
	std::set<std::string> seen;
	int copied = 0;		// files
	int folders = 0;	// made on the host
	int deleted = 0;
	// attributes written (Tracker changes them often: not reported, but
	// flushed like the rest)
	int attributesWritten = 0;
	auto writeAttributes = [&](const std::string& path,
			const std::vector<BfsAttribute>& list) {
		if (_WriteHostAttributes(path, list)) {
			attributesWritten++;
			return true;
		}
		return false;
	};
	std::vector<std::string> conflicts;		// BeOS's version as a copy
	std::vector<std::string> hostCopies;	// the host's version as a copy
	// what could not be read from the volume or written to the folder
	std::vector<std::string> failures;
	size_t failureCount = 0;
	auto failed = [&failures, &failureCount](const std::string& what,
			int code) {
		// the first ones tell (a damaged volume may give millions)
		if (failures.size() < 10)
			failures.push_back(code != 0 ? what + ": " + strerror(code)
				: what);
		failureCount++;
	};
	std::vector<u8> buffer(1 << 20);
	// A damaged volume may list a folder inside itself (a loop) or one
	// inode under many names: each inode is taken once, folders no
	// deeper than BeOS's paths allow, and no more data than the volume
	// holds.
	std::set<u64> inodes;
	inodes.insert(reader.RootBlock());
	u64 dataLeft = volume.Size();

	// BeOS replaced a file by a folder: the host's file, set aside until
	// the sync has worked (then deleted, else put back as a copy)
	std::vector<std::pair<std::string, std::string> > setAside;
	// BeOS replaced a folder by a file: the file, written beside the
	// host's folder, takes its place once the folder is deleted
	struct Deferred {
		std::string temporary;
		std::string host;
		std::string relative;
		s64 modified;
		std::vector<BfsAttribute> attributes;
	};
	std::vector<Deferred> deferred;

	// 'relative': the path on the volume (and in the snapshot); 'hostDir':
	// the host folder it goes to (another for a conflict)
	std::function<void(u64, const std::string&, const std::string&, int)> walk
		= [&](u64 directory, const std::string& relative,
			const std::string& hostDir, int depth) {
		BfsReader::RawEntries entries;
		if (!reader.ListBlock(directory, entries)) {
			failed("cannot read the directory " + (relative.empty() ? "/"
				: relative) + " on the volume", 0);
			return;
		}
		for (const auto& item : entries) {
			// one name of the folder, nothing that leads out of it (BeOS
			// makes no such names; a damaged volume may have them)
			if (!IsPlainName(item.first)) {
				failed("the name \"" + Printable(item.first) + "\" in "
					+ (relative.empty() ? "/" : relative) + " on the volume "
					"cannot be a file name on the host", 0);
				continue;
			}
			std::string childRelative = relative + "/" + item.first;
			std::string host = hostDir + "/" + item.first;
			BfsReader::Stat stat;
			std::vector<BfsAttribute> attributes;
			if (!inodes.insert(item.second).second) {
				failed(childRelative + " on the volume is also somewhere "
					"else (a damaged volume)", 0);
				continue;
			}
			if (!reader.StatInode(item.second, stat)) {
				failed("cannot read " + childRelative + " on the volume", 0);
				continue;
			}
			if (stat.directory ? depth >= kMaxDepth : stat.size > dataLeft) {
				failed("cannot read " + childRelative + " on the volume "
					"(damaged)", 0);
				continue;
			}
			if (!stat.directory)
				dataLeft -= stat.size;
			reader.ReadAttributes(item.second, attributes);
			u64 hash = HashAttributes(attributes);
			seen.insert(childRelative);
			auto record = records.find(childRelative);
			struct stat hostStat;
			bool hostExists = lstat(host.c_str(), &hostStat) == 0;
			if (stat.directory) {
				if (hostExists && !S_ISDIR(hostStat.st_mode)) {
					// A file or a link on the host where BeOS has a folder
					// (never written through). A file unchanged since
					// power on: BeOS deleted it and made the folder, which
					// replaces it. Else BeOS's folder is "NAME (BeBox)".
					std::string temporary;
					int fd = -1;
					bool unchanged = S_ISREG(hostStat.st_mode)
						&& record != records.end()
						&& !record->second.directory
						&& (u64)hostStat.st_size == record->second.hostSize
						&& ModifiedNs(hostStat) == record->second.hostModified;
					if (unchanged) {
						fd = CreateTemporary(hostDir, 0600, temporary);
						if (fd >= 0)
							close(fd);
					}
					if (fd >= 0 && rename(host.c_str(), temporary.c_str())
							== 0) {
						setAside.push_back(std::make_pair(temporary, host));
						hostExists = false;
					} else {
						if (fd >= 0)
							unlink(temporary.c_str());
						host = ConflictName(host, true);
						hostExists = lstat(host.c_str(), &hostStat) == 0;
						if (!hostExists)	// not one a sync made before
							conflicts.push_back(Leaf(host));
						if (hostExists && !S_ISDIR(hostStat.st_mode)) {
							failed(host + " is not a folder on the host", 0);
							continue;
						}
					}
				}
				bool wroteAttributes = false;
				if (!hostExists) {
					if (mkdir(host.c_str(), (stat.mode & 0777) | 0700) != 0) {
						failed(host, errno);
						continue;
					}
					folders++;
					wroteAttributes = writeAttributes(host, attributes);
				} else if (record == records.end()
					|| record->second.attributesHash != hash)
					writeAttributes(host, attributes);
				Record& done = records[childRelative];
				done.directory = true;
				done.attributesHash = hash;
				walk(item.second, childRelative, host, depth + 1);
				// Tracker gives every volume a trash: leave it out while it
				// is empty
				if (!hostExists && (childRelative == "/home"
						|| childRelative == "/home/Desktop"
						|| childRelative == "/home/Desktop/Trash")
					&& rmdir(host.c_str()) == 0) {
					folders--;		// as if never made
					if (wroteAttributes)
						attributesWritten--;
				}
				continue;
			}
			bool changed = record == records.end()
				|| record->second.directory
				|| record->second.bfsModified != stat.modified
				|| record->second.bfsSize != stat.size;
			if (!changed) {
				if (record->second.attributesHash != hash) {
					writeAttributes(host, attributes);
					record->second.attributesHash = hash;
				}
				continue;
			}
			// a folder unchanged since power on where BeOS has a file:
			// BeOS deleted it and made the file, which replaces it once
			// the folder's files are deleted (below)
			bool replacesFolder = hostExists && S_ISDIR(hostStat.st_mode)
				&& record != records.end() && record->second.directory
				&& ModifiedNs(hostStat) == record->second.hostModified;
			std::string target = host;
			if (!replacesFolder && hostExists && (record == records.end()
					|| (u64)hostStat.st_size != record->second.hostSize
					|| ModifiedNs(hostStat) != record->second.hostModified)) {
				// changed on both sides: the host keeps its version
				target = ConflictName(host);
			}
			// a new file of its own beside the target, renamed over the
			// target when complete
			std::string temporary;
			int fd = CreateTemporary(target.substr(0, target.rfind('/')),
				(stat.mode & 0777) | 0600, temporary);
			if (fd < 0) {
				failed(target, errno);
				continue;
			}
			bool readOk = true;
			int writeError = 0;
			for (u64 offset = 0; offset < stat.size; ) {
				size_t length = (size_t)std::min<u64>(buffer.size(),
					stat.size - offset);
				if (!reader.ReadAt(item.second, offset, buffer.data(),
						length)) {
					readOk = false;
					break;
				}
				ssize_t written = write(fd, buffer.data(), length);
				if (written != (ssize_t)length) {
					writeError = written < 0 ? errno : ENOSPC;
					break;
				}
				offset += length;
			}
			if (close(fd) != 0 && writeError == 0)
				writeError = errno;
			if (readOk && writeError == 0 && replacesFolder) {
				deferred.push_back({ temporary, host, childRelative,
					stat.modified, attributes });
				copied++;
				Record& done = records[childRelative];
				done.directory = false;
				done.bfsModified = stat.modified;
				done.bfsSize = stat.size;
				done.attributesHash = hash;
				continue;
			}
			if (readOk && writeError == 0
				&& rename(temporary.c_str(), target.c_str()) != 0)
				writeError = errno;
			if (!readOk || writeError != 0) {
				unlink(temporary.c_str());
				if (!readOk)
					failed("cannot read " + childRelative + " on the volume", 0);
				else
					failed(target, writeError);
				continue;
			}
			struct timeval times[2];
			times[0].tv_sec = times[1].tv_sec
				= (time_t)BfsWriter::FromBfsTime(stat.modified);
			times[0].tv_usec = times[1].tv_usec = 0;
			utimes(target.c_str(), times);
			_WriteHostAttributes(target, attributes);	// a new file: copied
			copied++;
			if (target != host)
				conflicts.push_back(Leaf(target));
			// as synced (a conflict leaves the host's file as it was)
			Record& done = records[childRelative];
			if (target == host && lstat(host.c_str(), &hostStat) == 0) {
				done.hostSize = (u64)hostStat.st_size;
				done.hostModified = ModifiedNs(hostStat);
			}
			done.directory = false;
			done.bfsModified = stat.modified;
			done.bfsSize = stat.size;
			done.attributesHash = hash;
		}
	};
	walk(reader.RootBlock(), "", fFolder, 0);
	if (reader.ReadLimitReached())
		failed("the volume is damaged (reading it does not end)", 0);

	// the folder's own attributes (Tracker's window state, for one)
	std::vector<BfsAttribute> rootAttributes;
	reader.ReadAttributes(reader.RootBlock(), rootAttributes);
	auto rootRecord = records.find("");
	if (rootRecord != records.end()
		&& rootRecord->second.attributesHash != HashAttributes(rootAttributes))
		writeAttributes(fFolder, rootAttributes);

	// the copies made, for the user: "changed on both sides, BeOS's
	// version kept as "a (BeBox)" and 2 more; ..."
	auto copiesText = [&]() {
		auto list = [](const std::vector<std::string>& names) {
			std::string text = "\"" + names[0] + "\"";
			if (names.size() > 1)
				text += " and " + std::to_string(names.size() - 1) + " more";
			return text;
		};
		std::string text;
		if (!conflicts.empty())
			text = "changed on both sides, BeOS's version kept as "
				+ list(conflicts);
		if (!hostCopies.empty()) {
			text += text.empty() ? "" : "; ";
			text += "the host's version kept as " + list(hostCopies);
		}
		return text;
	};
	auto failedText = [&]() {
		std::string text = "Not all of BeOS's changes to the shared folder "
			+ fFolder + " could be made (" + failures[0];
		if (failureCount > 1)
			text += ", and " + std::to_string(failureCount - 1) + " more";
		text += "). ";
		std::string copies = copiesText();
		if (!copies.empty()) {
			copies[0] = (char)toupper((unsigned char)copies[0]);
			text += copies + ". ";
		}
		return text + "The volume is kept; the sync is tried again at the "
			"next power on.";
	};

	// anything changed on the host (to flush)
	auto hostChanged = [&]() {
		return copied > 0 || folders > 0 || deleted > 0
			|| attributesWritten > 0 || !conflicts.empty()
			|| !hostCopies.empty() || !setAside.empty();
	};

	// a file written beside its place: there, or as a copy
	auto place = [&](const Deferred& file, bool asCopy) {
		std::string target = file.host;
		if (asCopy || rename(file.temporary.c_str(), target.c_str()) != 0) {
			target = ConflictName(file.host);
			if (rename(file.temporary.c_str(), target.c_str()) != 0) {
				// copied again from the volume (kept) next time
				failed(target, errno);
				unlink(file.temporary.c_str());
				records[file.relative].bfsSize = ~(u64)0;
				return;
			}
			conflicts.push_back(Leaf(target));
		}
		struct timeval times[2];
		times[0].tv_sec = times[1].tv_sec
			= (time_t)BfsWriter::FromBfsTime(file.modified);
		times[0].tv_usec = times[1].tv_usec = 0;
		utimes(target.c_str(), times);
		_WriteHostAttributes(target, file.attributes);
	};

	if (!failures.empty()) {
		// The host's files set aside go back (as copies: BeOS's folder
		// is in their place), BeOS's files waiting for a folder to go
		// are copies beside it.
		for (const auto& item : setAside) {
			std::string copy = ConflictName(item.second);
			if (rename(item.first.c_str(), copy.c_str()) == 0)
				hostCopies.push_back(Leaf(copy));
		}
		for (const Deferred& file : deferred)
			place(file, true);
		// No deletions: what was not seen may still be on the volume, and
		// a file BeOS moved may not be at its new place yet. The volume
		// stays (BeOS gets it back at the next power on); the snapshot
		// takes what went to the folder, so that the next sync does not
		// take it for a conflict.
		// what did reach the host is on its disk before the snapshot
		// says so (else the next sync takes it as there)
		if (hostChanged())
			sFlushHost();
		fRecords.assign(records.begin(), records.end());
		_SaveSnapshot();
		error = failedText();
		return false;
	}

	// deleted in BeOS: files unchanged on the host since power on, then
	// emptied directories (deepest first)
	std::vector<std::string> gone;
	for (const auto& item : records) {
		if (!item.first.empty() && seen.count(item.first) == 0)
			gone.push_back(item.first);
	}
	std::sort(gone.begin(), gone.end(), [](const std::string& a,
			const std::string& b) {
		return a.size() > b.size();
	});
	for (const std::string& relative : gone) {
		const Record& record = records[relative];
		struct stat hostStat;
		// never through a link the host has put in place of a folder
		int parent = OpenParent(fFolder, relative);
		if (parent < 0)
			continue;
		std::string leaf = Leaf(relative);
		if (fstatat(parent, leaf.c_str(), &hostStat, AT_SYMLINK_NOFOLLOW)
				== 0) {
			if (record.directory) {
				if (S_ISDIR(hostStat.st_mode)
					&& unlinkat(parent, leaf.c_str(), AT_REMOVEDIR) == 0)
					deleted++;
			} else if ((u64)hostStat.st_size == record.hostSize
				&& ModifiedNs(hostStat) == record.hostModified
				&& unlinkat(parent, leaf.c_str(), 0) == 0)
				deleted++;
		}
		close(parent);
	}
	// what BeOS replaced: the host's files set aside are deleted, folders
	// now empty give their place to BeOS's files
	for (const auto& item : setAside) {
		if (unlink(item.first.c_str()) == 0)
			deleted++;
	}
	for (const Deferred& file : deferred) {
		if (rmdir(file.host.c_str()) == 0)
			deleted++;
		place(file, false);
	}
	if (failureCount > 0) {
		// a file could not be put in place: it is a temporary file still
		// (the volume is kept, the sync tried again)
		error = failedText();
		if (hostChanged())
			sFlushHost();
		fRecords.assign(records.begin(), records.end());
		_SaveSnapshot();
		return false;
	}

	// The volume is deleted next: what came from it, and the deletions,
	// on the host's disk first (else a host crash could lose BeOS's
	// changes from both places).
	if (hostChanged())
		sFlushHost();

	if (copied > 0 || folders > 0 || deleted > 0 || !conflicts.empty()) {
		report = "Shared folder \"" + Leaf(fFolder) + "\": "
			+ std::to_string(copied) + " file(s)";
		if (folders > 0)
			report += " and " + std::to_string(folders) + " folder(s)";
		report += " from BeOS, " + std::to_string(deleted) + " removed";
		std::string copies = copiesText();
		if (!copies.empty())
			report += "; " + copies;
		report += ".";
	}
	return true;
}

}	// namespace bebox
