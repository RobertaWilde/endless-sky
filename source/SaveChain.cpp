#include "SaveChain.h"

#include "DataFile.h"
#include "DataNode.h"
#include "DataWriter.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std;

namespace {
	constexpr uint64_t VERSION = 2;
	constexpr size_t SNAPSHOT_HEADER_SIZE = 24;
	constexpr size_t PATCH_HEADER_SIZE = 72;
	constexpr size_t CHUNK_MIN = 512;
	constexpr size_t CHUNK_MAX = 8192;
	constexpr uint64_t CHUNK_MASK = 0x7ff;
	const string SNAPSHOT_MAGIC = "ESSNAP01";
	const string PATCH_MAGIC = "ESDPATCH";
	const string MANIFEST_MARKER = "\"save chain\"\n";
	const char COPY = 0;
	const char INSERT = 1;

	uint64_t RotateLeft(uint64_t value, int amount)
	{
		return (value << amount) | (value >> (64 - amount));
	}



	uint64_t Mix(uint64_t value)
	{
		value ^= value >> 33;
		value *= 0xff51afd7ed558ccdULL;
		value ^= value >> 33;
		value *= 0xc4ceb9fe1a85ec53ULL;
		value ^= value >> 33;
		return value;
	}



	uint64_t HashData(string_view data)
	{
		uint64_t hash = 0x9e3779b97f4a7c15ULL;
		size_t i = 0;
		while(i + 8 <= data.size())
		{
			uint64_t word;
			memcpy(&word, data.data() + i, 8);
			hash ^= word;
			hash *= 0xbf58476d1ce4e5b9ULL;
			hash = RotateLeft(hash, 27);
			i += 8;
		}
		if(i + 4 <= data.size())
		{
			uint32_t word;
			memcpy(&word, data.data() + i, 4);
			hash ^= static_cast<uint64_t>(word) << 32;
			hash *= 0x94d049bb133111ebULL;
			i += 4;
		}
		while(i < data.size())
		{
			hash ^= static_cast<uint64_t>(static_cast<unsigned char>(data[i])) << 56;
			hash *= 0xbf58476d1ce4e5b9ULL;
			++i;
		}
		hash ^= static_cast<uint64_t>(data.size());
		return Mix(hash);
	}



	const array<uint64_t, 256> &GearTable()
	{
		static const array<uint64_t, 256> TABLE = [] {
			array<uint64_t, 256> table{};
			uint64_t state = 0x243f6a8885a308d3ULL;
			for(uint64_t &value : table)
			{
				state += 0x9e3779b97f4a7c15ULL;
				uint64_t mixed = state;
				mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
				mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
				value = mixed ^ (mixed >> 31);
			}
			return table;
		}();
		return TABLE;
	}



	vector<SaveChain::Chunk> IndexChunks(string_view data)
	{
		vector<SaveChain::Chunk> chunks;
		if(data.empty())
			return chunks;

		const array<uint64_t, 256> &gear = GearTable();
		uint64_t hash = 0;
		size_t start = 0;
		for(size_t i = 0; i < data.size(); ++i)
		{
			hash = (hash << 1) + gear[static_cast<unsigned char>(data[i])];
			size_t length = i + 1 - start;
			if(length >= CHUNK_MAX || (length >= CHUNK_MIN && (hash & CHUNK_MASK) == 0))
			{
				string_view chunk = data.substr(start, length);
				chunks.push_back({start, length, HashData(chunk)});
				start = i + 1;
				hash = 0;
			}
		}
		if(start < data.size())
		{
			string_view chunk = data.substr(start);
			chunks.push_back({start, chunk.size(), HashData(chunk)});
		}
		return chunks;
	}



	class DeltaBuilder {
	public:
		explicit DeltaBuilder(string_view newData) : newData(newData)
		{
		}

		void Copy(uint64_t source, uint64_t length)
		{
			if(length == 0)
				return;
			if(!commands.empty())
			{
				auto &last = commands.back();
				if(last.type == COPY && last.source + last.length == source)
				{
					last.length += length;
					return;
				}
			}
			commands.push_back({COPY, source, length, 0});
		}

		void Insert(size_t offset, size_t length)
		{
			if(length == 0)
				return;
			if(!commands.empty())
			{
				auto &last = commands.back();
				if(last.type == INSERT && last.offset + last.length == offset)
				{
					last.length += length;
					return;
				}
			}
			commands.push_back({INSERT, 0, length, offset});
		}

	public:
		struct Command {
			char type;
			uint64_t source;
			uint64_t length;
			size_t offset;
		};

		string_view newData;
		vector<Command> commands;
	};



	string HexName(uint64_t value)
	{
		string result(16, '0');
		for(int i = 15; i >= 0; --i)
		{
			unsigned digit = static_cast<unsigned>(value & 0xf);
			result[static_cast<size_t>(i)] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + digit - 10);
			value >>= 4;
		}
		return result;
	}



	void AppendU64(string &out, uint64_t value)
	{
		for(int i = 0; i < 8; ++i)
			out.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
	}



	bool ReadU64(const string &data, size_t &position, uint64_t &value)
	{
		if(position > data.size() || data.size() - position < 8)
			return false;
		value = 0;
		for(int i = 0; i < 8; ++i)
			value |= static_cast<uint64_t>(static_cast<unsigned char>(data[position + static_cast<size_t>(i)]))
				<< (i * 8);
		position += 8;
		return true;
	}



	bool ParseU64(const string &token, uint64_t &value)
	{
		if(token.empty())
			return false;
		auto begin = token.data();
		auto end = begin + token.size();
		auto result = from_chars(begin, end, value);
		return result.ec == errc{} && result.ptr == end;
	}



	bool IsSafeFileName(const string &name)
	{
		return !name.empty() && name.find('/') == string::npos && name.find('\\') == string::npos
			&& name != "." && name != "..";
	}



	bool ReadFileBytes(const filesystem::path &path, string &data, string *error)
	{
		ifstream file(path, ios::binary);
		if(!file)
		{
			if(error)
				*error = "Unable to open \"" + path.string() + "\".";
			return false;
		}
		data.assign(istreambuf_iterator<char>{file}, istreambuf_iterator<char>{});
		if(!file.eof() && file.fail())
		{
			if(error)
				*error = "Unable to read \"" + path.string() + "\".";
			return false;
		}
		return true;
	}



	bool WriteFileBytes(const filesystem::path &path, const string &data, string *error)
	{
		ofstream file(path, ios::binary | ios::trunc);
		if(!file)
		{
			if(error)
				*error = "Unable to open \"" + path.string() + "\" for writing.";
			return false;
		}
		file.write(data.data(), static_cast<streamsize>(data.size()));
		file.flush();
		if(!file)
		{
			if(error)
				*error = "Unable to write \"" + path.string() + "\".";
			return false;
		}
		return true;
	}



	bool ReplaceFile(const filesystem::path &from, const filesystem::path &to, string *error)
	{
		error_code ec;
		filesystem::rename(from, to, ec);
		if(!ec)
			return true;

#ifdef _WIN32
		// Some platforms do not replace an existing destination with rename.
		filesystem::remove(to, ec);
		ec.clear();
		filesystem::rename(from, to, ec);
		if(!ec)
			return true;
#endif
		if(error)
			*error = "Unable to replace \"" + to.string() + "\": " + ec.message();
		return false;
	}



	bool WriteAtomic(const filesystem::path &path, const string &data, string *error)
	{
		filesystem::path temporary = path;
		temporary += ".tmp";
		if(!WriteFileBytes(temporary, data, error))
			return false;
		if(!ReplaceFile(temporary, path, error))
		{
			error_code ignored;
			filesystem::remove(temporary, ignored);
			return false;
		}
		return true;
	}



	bool EnsureDirectory(const filesystem::path &path, string *error)
	{
		error_code ec;
		filesystem::create_directories(path, ec);
		if(ec)
		{
			if(error)
				*error = "Unable to create \"" + path.string() + "\": " + ec.message();
			return false;
		}
		return true;
	}



	bool IsChainManifest(const filesystem::path &path)
	{
		ifstream file(path, ios::binary);
		if(!file)
			return false;
		string prefix(MANIFEST_MARKER.size(), '\0');
		file.read(prefix.data(), static_cast<streamsize>(prefix.size()));
		return file.gcount() == static_cast<streamsize>(prefix.size()) && prefix == MANIFEST_MARKER;
	}



	string EncodeSnapshot(const string &data, uint64_t checksum)
	{
		string out;
		out.reserve(SNAPSHOT_HEADER_SIZE + data.size());
		out.append(SNAPSHOT_MAGIC);
		AppendU64(out, static_cast<uint64_t>(data.size()));
		AppendU64(out, checksum);
		out.append(data);
		return out;
	}



	bool DecodeSnapshot(const string &encoded, uint64_t expectedSize, uint64_t expectedChecksum,
		string &data, string *error)
	{
		if(encoded.size() < SNAPSHOT_HEADER_SIZE || encoded.compare(0, SNAPSHOT_MAGIC.size(), SNAPSHOT_MAGIC) != 0)
		{
			if(error)
				*error = "Snapshot header is invalid.";
			return false;
		}
		size_t position = SNAPSHOT_MAGIC.size();
		uint64_t size = 0;
		uint64_t checksum = 0;
		if(!ReadU64(encoded, position, size) || !ReadU64(encoded, position, checksum))
		{
			if(error)
				*error = "Snapshot header is truncated.";
			return false;
		}
		if(size != expectedSize || checksum != expectedChecksum)
		{
			if(error)
				*error = "Snapshot metadata does not match its manifest entry.";
			return false;
		}
		data.assign(encoded, position, encoded.size() - position);
		if(data.size() != expectedSize || HashData(data) != expectedChecksum)
		{
			if(error)
				*error = "Snapshot checksum mismatch.";
			return false;
		}
		return true;
	}



	void EncodePatch(uint64_t sequence, uint64_t baseSequence, const string &oldData,
		uint64_t baseChecksum, const vector<SaveChain::Chunk> &oldChunks, const string &newData,
		const vector<SaveChain::Chunk> &newChunks, uint64_t newChecksum, string &patch)
	{
		unordered_map<uint64_t, size_t> oldByHash;
		oldByHash.reserve(oldChunks.size());
		for(size_t i = 0; i < oldChunks.size(); ++i)
			oldByHash.emplace(oldChunks[i].hash, i);

		DeltaBuilder builder(newData);
		for(const auto &chunk : newChunks)
		{
			bool matched = false;
			auto it = oldByHash.find(chunk.hash);
			if(it != oldByHash.end())
			{
				const auto &candidate = oldChunks[it->second];
				matched = candidate.length == chunk.length
					&& memcmp(oldData.data() + candidate.offset, newData.data() + chunk.offset, chunk.length) == 0;
				if(matched)
					builder.Copy(candidate.offset, candidate.length);
			}
			if(!matched)
				builder.Insert(chunk.offset, chunk.length);
		}

		patch.clear();
		patch.reserve(PATCH_HEADER_SIZE + newData.size());
		patch.append(PATCH_MAGIC);
		AppendU64(patch, VERSION);
		AppendU64(patch, sequence);
		AppendU64(patch, baseSequence);
		AppendU64(patch, static_cast<uint64_t>(oldData.size()));
		AppendU64(patch, baseChecksum);
		AppendU64(patch, static_cast<uint64_t>(newData.size()));
		AppendU64(patch, newChecksum);
		AppendU64(patch, static_cast<uint64_t>(builder.commands.size()));
		for(const auto &command : builder.commands)
		{
			patch.push_back(command.type);
			if(command.type == COPY)
			{
				AppendU64(patch, command.length);
				AppendU64(patch, command.source);
			}
			else
			{
				AppendU64(patch, command.length);
				patch.append(builder.newData.data() + command.offset, static_cast<size_t>(command.length));
			}
		}
	}



	bool ApplyPatch(const string &oldData, const string &patch, uint64_t expectedSequence,
		uint64_t expectedBaseSequence, string &newData, string *error)
	{
		if(patch.size() < PATCH_HEADER_SIZE || patch.compare(0, PATCH_MAGIC.size(), PATCH_MAGIC) != 0)
		{
			if(error)
				*error = "Patch header is invalid.";
			return false;
		}

		size_t position = PATCH_MAGIC.size();
		uint64_t version = 0;
		uint64_t sequence = 0;
		uint64_t baseSequence = 0;
		uint64_t baseSize = 0;
		uint64_t baseChecksum = 0;
		uint64_t newSize = 0;
		uint64_t newChecksum = 0;
		uint64_t commandCount = 0;
		if(!ReadU64(patch, position, version) || !ReadU64(patch, position, sequence)
				|| !ReadU64(patch, position, baseSequence) || !ReadU64(patch, position, baseSize)
				|| !ReadU64(patch, position, baseChecksum) || !ReadU64(patch, position, newSize)
				|| !ReadU64(patch, position, newChecksum) || !ReadU64(patch, position, commandCount))
		{
			if(error)
				*error = "Patch header is truncated.";
			return false;
		}
		if(version != VERSION || sequence != expectedSequence || baseSequence != expectedBaseSequence
				|| baseSize != oldData.size())
		{
			if(error)
				*error = "Patch sequence or size does not match its chain entry.";
			return false;
		}
		if(HashData(oldData) != baseChecksum)
		{
			if(error)
				*error = "Patch base checksum mismatch.";
			return false;
		}
		if(commandCount > numeric_limits<size_t>::max())
		{
			if(error)
				*error = "Patch command count is too large.";
			return false;
		}

		if(newSize > numeric_limits<size_t>::max())
		{
			if(error)
				*error = "Patch output size is too large.";
			return false;
		}
		newData.clear();
		newData.reserve(static_cast<size_t>(newSize));
		for(size_t i = 0; i < static_cast<size_t>(commandCount); ++i)
		{
			if(position >= patch.size())
			{
				if(error)
					*error = "Patch command stream is truncated.";
				return false;
			}
			char type = patch[position++];
			uint64_t length = 0;
			if(!ReadU64(patch, position, length))
			{
				if(error)
					*error = "Patch command length is missing.";
				return false;
			}
			if(type == COPY)
			{
				uint64_t source = 0;
				if(!ReadU64(patch, position, source))
				{
					if(error)
						*error = "Patch copy source is missing.";
					return false;
				}
				if(source > oldData.size() || length > oldData.size() - source)
				{
					if(error)
						*error = "Patch copy range is out of bounds.";
					return false;
				}
				newData.append(oldData, static_cast<size_t>(source), static_cast<size_t>(length));
			}
			else if(type == INSERT)
			{
				if(length > patch.size() - position)
				{
					if(error)
						*error = "Patch insert range is out of bounds.";
					return false;
				}
				newData.append(patch, position, static_cast<size_t>(length));
				position += static_cast<size_t>(length);
			}
			else
			{
				if(error)
					*error = "Patch contains an unknown command.";
				return false;
			}
			if(newData.size() > newSize)
			{
				if(error)
					*error = "Patch produced more data than expected.";
				return false;
			}
		}
		if(position != patch.size())
		{
			if(error)
				*error = "Patch contains trailing command data.";
			return false;
		}
		if(newData.size() != newSize || HashData(newData) != newChecksum)
		{
			if(error)
				*error = "Patch output checksum mismatch.";
			return false;
		}
		return true;
	}



}



namespace {
	struct CacheEntry {
		uint64_t applied = 0;
		filesystem::path snapshotPath;
		size_t patchCount = 0;
		uint64_t checksum = 0;
		uint64_t age = 0;
		string data;
		vector<SaveChain::Chunk> chunks;
	};

	mutex cacheMutex;
	map<string, CacheEntry> cache;
	uint64_t cacheAge = 0;
	constexpr size_t CACHE_LIMIT = 3;



	string CacheKey(const filesystem::path &path)
	{
		return path.lexically_normal().string();
	}



	bool CacheMatches(const CacheEntry &entry, const SaveChain::ChainInfo &info)
	{
		if(entry.applied != info.applied || entry.snapshotPath != info.snapshotPath
				|| entry.patchCount != info.patches.size())
			return false;
		if(!filesystem::exists(entry.snapshotPath))
			return false;
		for(const auto &patch : info.patches)
			if(!filesystem::exists(patch.path))
				return false;
		return true;
	}



	void StoreCache(const string &key, const SaveChain::ChainInfo &info, const string &data,
		uint64_t checksum, const vector<SaveChain::Chunk> &chunks)
	{
		CacheEntry entry;
		entry.applied = info.applied;
		entry.snapshotPath = info.snapshotPath;
		entry.patchCount = info.patches.size();
		entry.checksum = checksum;
		entry.age = ++cacheAge;
		entry.data = data;
		entry.chunks = chunks;
		cache[key] = std::move(entry);

		if(cache.size() > CACHE_LIMIT)
		{
			auto oldest = min_element(cache.begin(), cache.end(),
				[](const auto &a, const auto &b) { return a.second.age < b.second.age; });
			if(oldest != cache.end() && oldest->first != key)
				cache.erase(oldest);
		}
	}



	string EncodeManifest(const SaveChain::ChainInfo &info)
	{
		DataWriter out;
		out.Write("save chain");
		out.BeginChild();
		out.Write("version", info.version);
		out.Write("applied", info.applied);
		out.Write("snapshot");
		out.BeginChild();
		out.Write("sequence", info.snapshotSequence);
		out.Write("file", info.snapshotPath.filename().string());
		out.Write("size", info.snapshotSize);
		out.Write("checksum", info.snapshotChecksum);
		out.EndChild();
		for(const auto &patch : info.patches)
		{
			out.Write("patch");
			out.BeginChild();
			out.Write("sequence", patch.sequence);
			out.Write("file", patch.path.filename().string());
			out.Write("size", patch.size);
			out.Write("checksum", patch.checksum);
			out.EndChild();
		}
		out.EndChild();
		return out.SaveToString();
	}



	void RemoveOldChainFiles(const filesystem::path &directory, const filesystem::path &keepSnapshot,
		const vector<filesystem::path> &keepPatches)
	{
		error_code ec;
		if(!filesystem::is_directory(directory, ec))
			return;
		for(const auto &entry : filesystem::directory_iterator(directory, ec))
		{
			if(!entry.is_regular_file(ec))
				continue;
			const filesystem::path &file = entry.path();
			string name = file.filename().string();
			bool obsolete = name.ends_with(".tmp")
				|| (name.starts_with("snapshot-") && name.ends_with(".ess"))
				|| (name.starts_with("patch-") && name.ends_with(".esp"));
			if(!obsolete)
				continue;
			if(file == keepSnapshot)
				continue;
			if(find(keepPatches.begin(), keepPatches.end(), file) != keepPatches.end())
				continue;
			filesystem::remove(file, ec);
		}
	}



}



SaveChain::SaveChain(filesystem::path path)
	: SaveChain(std::move(path), Options{})
{
}



SaveChain::SaveChain(filesystem::path path, Options options)
	: path(std::move(path)), options(std::move(options))
{
}



bool SaveChain::Write(const string &data, string *error) const
{
	lock_guard<mutex> lock(cacheMutex);
	string errorBuffer;
	if(!error)
		error = &errorBuffer;
	*error = "";

	const uint64_t newChecksum = HashData(data);
	const bool hasManifest = filesystem::exists(path);

	if(hasManifest && IsChainManifest(path))
	{
		ChainInfo info;
		if(!LoadInfo(info, error))
			return Recover(nullptr, data, newChecksum, IndexChunks(data), error);

		const string *oldData = nullptr;
		const vector<Chunk> *oldChunks = nullptr;
		uint64_t oldChecksum = 0;
		if(!GetCurrent(info, oldData, oldChunks, oldChecksum, error))
			return Recover(&info, data, newChecksum, IndexChunks(data), error);

		if(oldChecksum == newChecksum)
			return true;
		return CommitPatch(info, data, IndexChunks(data), newChecksum, error);
	}

	if(hasManifest)
	{
		string oldData;
		if(!ReadFileBytes(path, oldData, error))
			return false;
		return Initialize(oldData, true, data, newChecksum, IndexChunks(data), error);
	}

	return Initialize("", false, data, newChecksum, IndexChunks(data), error);
}



bool SaveChain::Read(string &data, string *error) const
{
	return ReadFile(path, data, error);
}



bool SaveChain::Info(ChainInfo &info, string *error) const
{
	if(!filesystem::exists(path) || !IsChainManifest(path))
	{
		if(error)
			*error = "\"" + path.string() + "\" is not a chained save.";
		return false;
	}
	return LoadInfo(info, error);
}



bool SaveChain::ReadFile(const filesystem::path &path, string &data, string *error)
{
	string errorBuffer;
	if(!error)
		error = &errorBuffer;
	*error = "";
	data.clear();

	if(!filesystem::exists(path))
	{
		*error = "Save file \"" + path.string() + "\" does not exist.";
		return false;
	}

	if(!IsChainManifest(path))
		return ReadFileBytes(path, data, error);

	SaveChain chain(path);
	ChainInfo info;
	if(!chain.LoadInfo(info, error))
		return false;
	uint64_t checksum = 0;
	vector<Chunk> chunks;
	if(!chain.Materialize(info, data, checksum, chunks, error))
		return false;
	lock_guard<mutex> lock(cacheMutex);
	StoreCache(CacheKey(path), info, data, checksum, chunks);
	return true;
}



bool SaveChain::Copy(const filesystem::path &from, const filesystem::path &to, string *error)
{
	if(from == to)
		return true;
	if(filesystem::exists(to) || filesystem::is_directory(ChainDirectory(to)))
		if(!Delete(to, error))
			return false;

	// Chained saves are immutable between writes. Cloning their files with
	// hard links is nearly free and gives the copy its own chain directories,
	// so compaction of either save cannot affect the other.
	if(filesystem::exists(from) && IsChainManifest(from))
	{
		ChainInfo info;
		SaveChain source(from);
		if(!source.LoadInfo(info, error))
			return false;
		string manifest;
		if(!ReadFileBytes(from, manifest, error))
			return false;
		const filesystem::path sourceDirectory = ChainDirectory(from);
		const filesystem::path destinationDirectory = ChainDirectory(to);
		if(!EnsureDirectory(destinationDirectory, error))
			return false;

		bool copied = true;
		error_code ec;
		for(const auto &entry : filesystem::directory_iterator(sourceDirectory, ec))
		{
			if(!entry.is_regular_file(ec))
				continue;
			const filesystem::path destination = destinationDirectory / entry.path().filename();
			filesystem::create_hard_link(entry.path(), destination, ec);
			if(ec)
			{
				ec.clear();
				filesystem::copy_file(entry.path(), destination,
					filesystem::copy_options::overwrite_existing, ec);
			}
			if(ec)
			{
				copied = false;
				break;
			}
		}
		if(!copied || !WriteAtomic(to, manifest, error))
		{
			Delete(to);
			if(error && error->empty())
				*error = "Unable to clone save chain \""
					+ from.string() + "\".";
			return false;
		}
		return true;
	}

	string data;
	if(!ReadFile(from, data, error))
		return false;
	SaveChain target(to);
	return target.Write(data, error);
}



bool SaveChain::Move(const filesystem::path &from, const filesystem::path &to, string *error)
{
	if(from == to)
		return true;
	if(!filesystem::exists(from))
	{
		if(error)
			*error = "Save file \"" + from.string() + "\" does not exist.";
		return false;
	}

	error_code ec;
	filesystem::remove(to, ec);
	if(!ReplaceFile(from, to, error))
		return false;

	const filesystem::path fromDirectory = ChainDirectory(from);
	const filesystem::path toDirectory = ChainDirectory(to);
	if(filesystem::is_directory(fromDirectory, ec))
	{
		filesystem::remove_all(toDirectory, ec);
		ec.clear();
		filesystem::rename(fromDirectory, toDirectory, ec);
		if(ec)
		{
			// Roll the manifest back so a failed move does not leave the
			// destination pointing at a missing chain.
			filesystem::rename(to, from, ec);
			if(error)
				*error = "Unable to move save chain directory.";
			return false;
		}
	}
	return true;
}



bool SaveChain::Delete(const filesystem::path &path, string *error)
{
	error_code manifestError;
	filesystem::remove(path, manifestError);
	filesystem::path temporary = path;
	temporary += ".tmp";
	error_code temporaryError;
	filesystem::remove(temporary, temporaryError);
	error_code directoryError;
	filesystem::remove_all(ChainDirectory(path), directoryError);
	if(manifestError || temporaryError || directoryError)
	{
		if(error)
			*error = "Unable to delete \"" + path.string() + "\".";
		return false;
	}
	return true;
}



bool SaveChain::Exists(const filesystem::path &path)
{
	return filesystem::exists(path);
}



filesystem::path SaveChain::ChainDirectory(const filesystem::path &path)
{
	filesystem::path directory = path;
	directory += ".chain";
	return directory;
}



const filesystem::path &SaveChain::Path() const
{
	return path;
}



bool SaveChain::LoadInfo(ChainInfo &info, string *error) const
{
	info = {};
	DataFile file(path);
	bool found = false;
	bool hasVersion = false;
	bool hasApplied = false;
	bool hasSnapshotSequence = false;
	bool hasSnapshotFile = false;
	bool hasSnapshotSize = false;
	bool hasSnapshotChecksum = false;
	for(const DataNode &node : file)
	{
		if(node.Token(0) != "save chain")
			continue;
		found = true;
		for(const DataNode &child : node)
		{
			const string &key = child.Token(0);
			if(key == "version" && child.Size() >= 2)
			{
				if(!ParseU64(child.Token(1), info.version))
					goto malformed;
				hasVersion = true;
			}
			else if(key == "applied" && child.Size() >= 2)
			{
				if(!ParseU64(child.Token(1), info.applied))
					goto malformed;
				hasApplied = true;
			}
			else if(key == "snapshot")
			{
				for(const DataNode &field : child)
				{
					const string &fieldKey = field.Token(0);
					if(fieldKey == "sequence" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), info.snapshotSequence))
							goto malformed;
						hasSnapshotSequence = true;
					}
					else if(fieldKey == "file" && field.Size() >= 2)
					{
						if(!IsSafeFileName(field.Token(1)))
							goto invalid;
						info.snapshotPath = ChainDirectory(path) / field.Token(1);
						hasSnapshotFile = true;
					}
					else if(fieldKey == "size" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), info.snapshotSize))
							goto malformed;
						hasSnapshotSize = true;
					}
					else if(fieldKey == "checksum" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), info.snapshotChecksum))
							goto malformed;
						hasSnapshotChecksum = true;
					}
				}
			}
			else if(key == "patch")
			{
				PatchInfo patch;
				bool hasPatchSequence = false;
				bool hasPatchFile = false;
				bool hasPatchSize = false;
				bool hasPatchChecksum = false;
				for(const DataNode &field : child)
				{
					const string &fieldKey = field.Token(0);
					if(fieldKey == "sequence" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), patch.sequence))
							goto malformed;
						hasPatchSequence = true;
					}
					else if(fieldKey == "file" && field.Size() >= 2)
					{
						if(!IsSafeFileName(field.Token(1)))
							goto invalid;
						patch.path = ChainDirectory(path) / field.Token(1);
						hasPatchFile = true;
					}
					else if(fieldKey == "size" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), patch.size))
							goto malformed;
						hasPatchSize = true;
					}
					else if(fieldKey == "checksum" && field.Size() >= 2)
					{
						if(!ParseU64(field.Token(1), patch.checksum))
							goto malformed;
						hasPatchChecksum = true;
					}
				}
				if(!hasPatchSequence || !hasPatchFile || !hasPatchSize || !hasPatchChecksum)
					goto malformed;
				info.patches.push_back(std::move(patch));
			}
		}
		break;
	}

	if(!found)
	{
		if(error)
			*error = "Save chain manifest is missing its header.";
		return false;
	}
	if(!hasVersion || !hasApplied || !hasSnapshotSequence || !hasSnapshotFile
			|| !hasSnapshotSize || !hasSnapshotChecksum)
		goto malformed;
	if(info.version != VERSION)
	{
		if(error)
			*error = "Unsupported save chain version.";
		return false;
	}
	if(info.snapshotPath.empty())
	{
		if(error)
			*error = "Save chain manifest has no snapshot.";
		return false;
	}
	if(info.applied < info.snapshotSequence)
	{
		if(error)
			*error = "Save chain applied sequence precedes its snapshot.";
		return false;
	}
	return true;

invalid:
	if(error)
		*error = "Save chain manifest contains an unsafe file name.";
	return false;

malformed:
	if(error)
		*error = "Save chain manifest is incomplete or malformed.";
	return false;
}



bool SaveChain::Materialize(const ChainInfo &info, string &data, uint64_t &checksum,
	vector<Chunk> &chunks, string *error) const
{
	string snapshotFile;
	if(!ReadFileBytes(info.snapshotPath, snapshotFile, error))
		return false;
	if(snapshotFile.size() != SNAPSHOT_HEADER_SIZE + info.snapshotSize)
	{
		if(error)
			*error = "Snapshot file size does not match its manifest entry.";
		return false;
	}
	if(!DecodeSnapshot(snapshotFile, info.snapshotSize, info.snapshotChecksum, data, error))
		return false;

	uint64_t expected = info.snapshotSequence;
	for(const auto &patch : info.patches)
	{
		// A duplicate or stale chain entry must not be applied twice.
		if(patch.sequence <= expected)
			continue;
		if(patch.sequence > info.applied)
		{
			if(error)
				*error = "Save chain lists patch " + to_string(patch.sequence)
					+ " after applied sequence " + to_string(info.applied) + ".";
			return false;
		}
		if(patch.sequence != expected + 1)
		{
			if(error)
				*error = "Save chain is broken: expected patch " + to_string(expected + 1)
					+ " but found " + to_string(patch.sequence) + ".";
			return false;
		}

		string patchFile;
		if(!ReadFileBytes(patch.path, patchFile, error))
		{
			if(error)
				*error += " Patch chain is broken.";
			return false;
		}
		if(patchFile.size() != patch.size || HashData(patchFile) != patch.checksum)
		{
			if(error)
				*error = "Patch " + to_string(patch.sequence) + " failed its integrity check.";
			return false;
		}

		string next;
		if(!ApplyPatch(data, patchFile, patch.sequence, expected, next, error))
		{
			if(error)
				*error = "Unable to apply patch " + to_string(patch.sequence) + ": " + *error;
			return false;
		}
		data = std::move(next);
		expected = patch.sequence;
	}

	if(expected != info.applied)
	{
		if(error)
			*error = "Save chain is incomplete: applied sequence is " + to_string(info.applied)
				+ " but replay stopped at " + to_string(expected) + ".";
		return false;
	}

	// Read the checksum directly from the final data, rather than trusting the
	// last patch header alone.
	checksum = HashData(data);
	chunks = IndexChunks(data);
	return true;
}



bool SaveChain::Initialize(const string &oldData, bool hasOldData, const string &newData,
	uint64_t newChecksum, const vector<Chunk> &newChunks, string *error) const
{
	const filesystem::path directory = ChainDirectory(path);
	if(!EnsureDirectory(directory, error))
		return false;

	ChainInfo info;
	info.version = VERSION;
	info.applied = 0;
	info.snapshotSequence = 0;

	string snapshotData = hasOldData ? oldData : newData;
	uint64_t snapshotChecksum = hasOldData ? HashData(oldData) : newChecksum;
	info.snapshotChecksum = snapshotChecksum;
	info.snapshotSize = snapshotData.size();
	info.snapshotPath = directory / ("snapshot-0-" + HexName(snapshotChecksum) + ".ess");
	if(!WriteAtomic(info.snapshotPath, EncodeSnapshot(snapshotData, snapshotChecksum), error))
		return false;

	if(hasOldData && snapshotChecksum != newChecksum)
	{
		vector<Chunk> oldChunks = IndexChunks(oldData);
		string patch;
		EncodePatch(1, 0, oldData, snapshotChecksum, oldChunks, newData, newChunks, newChecksum, patch);
		PatchInfo patchInfo;
		patchInfo.sequence = 1;
		patchInfo.size = patch.size();
		patchInfo.checksum = HashData(patch);
		patchInfo.path = directory / "patch-1.esp";
		if(!WriteAtomic(patchInfo.path, patch, error))
			return false;
		info.applied = 1;
		info.patches.push_back(patchInfo);
	}

	if(!WriteAtomic(path, EncodeManifest(info), error))
		return false;
	RemoveOldChainFiles(directory, info.snapshotPath,
		info.patches.empty() ? vector<filesystem::path>{}
			: vector<filesystem::path>{info.patches.front().path});
	StoreCache(CacheKey(path), info, newData, newChecksum, newChunks);
	return true;
}



bool SaveChain::Recover(const ChainInfo *broken, const string &data, uint64_t checksum,
	const vector<Chunk> &chunks, string *error) const
{
	const filesystem::path directory = ChainDirectory(path);
	if(!EnsureDirectory(directory, error))
		return false;

	ChainInfo info;
	info.version = VERSION;
	info.applied = broken ? broken->applied + 1 : 1;
	info.snapshotSequence = info.applied;
	info.snapshotChecksum = checksum;
	info.snapshotSize = data.size();
	info.snapshotPath = directory / ("snapshot-" + to_string(info.applied) + "-"
		+ HexName(checksum) + ".ess");
	if(!WriteAtomic(info.snapshotPath, EncodeSnapshot(data, checksum), error))
		return false;
	if(!WriteAtomic(path, EncodeManifest(info), error))
		return false;
	RemoveOldChainFiles(directory, info.snapshotPath, {});
	StoreCache(CacheKey(path), info, data, checksum, chunks);
	return true;
}



bool SaveChain::CommitPatch(const ChainInfo &info, const string &data,
	const vector<Chunk> &chunks, uint64_t checksum, string *error) const
{
	const string *oldData = nullptr;
	const vector<Chunk> *oldChunks = nullptr;
	uint64_t oldChecksum = 0;
	if(!GetCurrent(info, oldData, oldChunks, oldChecksum, error))
		return false;

	const uint64_t sequence = info.applied + 1;
	string patch;
	EncodePatch(sequence, info.applied, *oldData, oldChecksum, *oldChunks, data, chunks, checksum, patch);
	PatchInfo patchInfo;
	patchInfo.sequence = sequence;
	patchInfo.size = patch.size();
	patchInfo.checksum = HashData(patch);
	patchInfo.path = ChainDirectory(path) / ("patch-" + to_string(sequence) + ".esp");
	if(!WriteAtomic(patchInfo.path, patch, error))
		return false;

	ChainInfo next = info;
	next.applied = sequence;
	next.patches.push_back(patchInfo);
	if(!WriteAtomic(path, EncodeManifest(next), error))
		return false;

	StoreCache(CacheKey(path), next, data, checksum, chunks);

	const uint64_t patchBytes = [&next]() {
		uint64_t total = 0;
		for(const auto &patch : next.patches)
			total += patch.size;
		return total;
	}();
	const bool shouldCompact = (options.compactAfterPatches > 0
			&& next.patches.size() >= static_cast<size_t>(options.compactAfterPatches))
		|| (options.compactAfterPatchBytes > 0 && patchBytes >= options.compactAfterPatchBytes);
	if(shouldCompact)
	{
		string compactError;
		if(!Compact(next, data, checksum, &compactError))
		{
			// The patch and manifest were already committed. Leaving the old
			// snapshot and patch chain in place keeps the save readable, even
			// if compaction failed.
			if(error)
				*error = "Save committed, but compaction was deferred: " + compactError;
		}
	}
	return true;
}



bool SaveChain::Compact(const ChainInfo &info, const string &data, uint64_t checksum,
	string *error) const
{
	const filesystem::path directory = ChainDirectory(path);
	ChainInfo next;
	next.version = VERSION;
	next.applied = info.applied;
	next.snapshotSequence = info.applied;
	next.snapshotChecksum = checksum;
	next.snapshotSize = data.size();
	next.snapshotPath = directory / ("snapshot-" + to_string(info.applied) + "-"
		+ HexName(checksum) + ".ess");

	try
	{
		if(!WriteAtomic(next.snapshotPath, EncodeSnapshot(data, checksum), error))
			return false;
		if(options.compactionHook)
			options.compactionHook(CompactionStage::SNAPSHOT_WRITTEN);
		if(options.compactionHook)
			options.compactionHook(CompactionStage::BEFORE_MANIFEST_COMMIT);
		if(!WriteAtomic(path, EncodeManifest(next), error))
			return false;
		if(options.compactionHook)
			options.compactionHook(CompactionStage::MANIFEST_COMMITTED);
	}
	catch(const exception &exception)
	{
		if(error)
			*error = exception.what();
		return false;
	}
	catch(...)
	{
		if(error)
			*error = "Injected compaction failure.";
		return false;
	}

	RemoveOldChainFiles(directory, next.snapshotPath, {});
	try
	{
		if(options.compactionHook)
			options.compactionHook(CompactionStage::CLEANUP_COMPLETE);
	}
	catch(...)
	{
		// Cleanup failing only leaves harmless orphan files behind.
	}

	StoreCache(CacheKey(path), next, data, checksum, IndexChunks(data));
	return true;
}



bool SaveChain::GetCurrent(const ChainInfo &info, const string *&data, const vector<Chunk> *&chunks,
	uint64_t &checksum, string *error) const
{
	const string key = CacheKey(path);
	auto it = cache.find(key);
	if(it != cache.end() && CacheMatches(it->second, info))
	{
		it->second.age = ++cacheAge;
		data = &it->second.data;
		chunks = &it->second.chunks;
		checksum = it->second.checksum;
		return true;
	}

	string loaded;
	vector<Chunk> loadedChunks;
	uint64_t loadedChecksum = 0;
	if(!Materialize(info, loaded, loadedChecksum, loadedChunks, error))
		return false;

	CacheEntry entry;
	entry.applied = info.applied;
	entry.snapshotPath = info.snapshotPath;
	entry.patchCount = info.patches.size();
	entry.checksum = loadedChecksum;
	entry.age = ++cacheAge;
	entry.data = std::move(loaded);
	entry.chunks = std::move(loadedChunks);
	cache[key] = std::move(entry);

	if(cache.size() > CACHE_LIMIT)
	{
		auto oldest = min_element(cache.begin(), cache.end(),
			[](const auto &a, const auto &b) { return a.second.age < b.second.age; });
		if(oldest != cache.end() && oldest->first != key)
			cache.erase(oldest);
	}

	auto stored = cache.find(key);
	data = &stored->second.data;
	chunks = &stored->second.chunks;
	checksum = stored->second.checksum;
	return true;
}
