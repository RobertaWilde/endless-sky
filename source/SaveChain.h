#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>



// A save file stored as one base snapshot plus a chain of incremental patches.
// The manifest (the normal .txt save path) stores the applied sequence number,
// the snapshot identity and the ordered patch list. Patches are replayed from
// the snapshot whenever the save is read.
class SaveChain {
public:
	struct PatchInfo {
		std::uint64_t sequence = 0;
		std::uint64_t size = 0;
		std::uint64_t checksum = 0;
		std::filesystem::path path;
	};

	struct ChainInfo {
		std::uint64_t version = 0;
		std::uint64_t applied = 0;
		std::uint64_t snapshotSequence = 0;
		std::uint64_t snapshotSize = 0;
		std::uint64_t snapshotChecksum = 0;
		std::filesystem::path snapshotPath;
		std::vector<PatchInfo> patches;
	};

	// A content-defined chunk used while computing a binary delta.
	struct Chunk {
		std::size_t offset = 0;
		std::size_t length = 0;
		std::uint64_t hash = 0;
	};

	enum class CompactionStage {
		SNAPSHOT_WRITTEN,
		BEFORE_MANIFEST_COMMIT,
		MANIFEST_COMMITTED,
		CLEANUP_COMPLETE
	};

	struct Options {
		// Compact after this many patches. Zero or a negative value disables
		// count-based compaction.
		int compactAfterPatches = 32;
		// Also compact if the patch chain grows beyond this many bytes.
		std::uint64_t compactAfterPatchBytes = 16ULL * 1024ULL * 1024ULL;
		// Test hook for injecting failures at the transaction boundaries of
		// compaction. Exceptions are treated as a failed compaction attempt.
		std::function<void(CompactionStage)> compactionHook;
	};


public:
	explicit SaveChain(std::filesystem::path path);
	SaveChain(std::filesystem::path path, Options options);

	// Write a complete logical save. The first write creates a snapshot;
	// subsequent writes append only a patch. An unchanged write is a no-op.
	bool Write(const std::string &data, std::string *error = nullptr) const;
	// Replay the snapshot and patch chain into a complete logical save.
	bool Read(std::string &data, std::string *error = nullptr) const;
	// Read only the chain metadata from the manifest.
	bool Info(ChainInfo &info, std::string *error = nullptr) const;

	// Read either a chained save or a legacy full-text save.
	static bool ReadFile(const std::filesystem::path &path, std::string &data,
		std::string *error = nullptr);
	// Copy a save as a new, self-contained chain. Chain files are immutable
	// between writes, so chained sources can be cloned with hard links.
	static bool Copy(const std::filesystem::path &from, const std::filesystem::path &to,
		std::string *error = nullptr);
	// Move a save and its chain directory together.
	static bool Move(const std::filesystem::path &from, const std::filesystem::path &to,
		std::string *error = nullptr);
	// Delete the manifest and the associated chain directory.
	static bool Delete(const std::filesystem::path &path, std::string *error = nullptr);

	static bool Exists(const std::filesystem::path &path);
	static std::filesystem::path ChainDirectory(const std::filesystem::path &path);

	const std::filesystem::path &Path() const;


private:
	bool LoadInfo(ChainInfo &info, std::string *error) const;
	bool Materialize(const ChainInfo &info, std::string &data, std::uint64_t &checksum,
		std::vector<Chunk> &chunks, std::string *error) const;
	bool Initialize(const std::string &oldData, bool hasOldData, const std::string &newData,
		std::uint64_t newChecksum, const std::vector<Chunk> &newChunks, std::string *error) const;
	bool Recover(const ChainInfo *broken, const std::string &data, std::uint64_t checksum,
		const std::vector<Chunk> &chunks, std::string *error) const;
	bool CommitPatch(const ChainInfo &info, const std::string &data,
		const std::vector<Chunk> &chunks, std::uint64_t checksum, std::string *error) const;
	bool Compact(const ChainInfo &info, const std::string &data, std::uint64_t checksum,
		std::string *error) const;
	bool GetCurrent(const ChainInfo &info, const std::string *&data, const std::vector<Chunk> *&chunks,
		std::uint64_t &checksum, std::string *error) const;


private:
	std::filesystem::path path;
	Options options;
};
