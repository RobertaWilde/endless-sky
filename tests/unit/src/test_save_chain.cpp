#include "es-test.hpp"

#include "../../../source/SaveChain.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
	class TempDirectory {
	public:
		TempDirectory()
		{
			static std::uint64_t counter = 0;
			root = std::filesystem::temp_directory_path()
				/ ("endless-sky-savechain-" + std::to_string(++counter));
			std::filesystem::remove_all(root);
			std::filesystem::create_directories(root);
		}

		~TempDirectory()
		{
			std::error_code error;
			std::filesystem::remove_all(root, error);
		}

		TempDirectory(const TempDirectory &) = delete;
		TempDirectory &operator=(const TempDirectory &) = delete;

		std::filesystem::path root;
	};

	std::string MakeSaveData(int version, std::size_t size = 64 * 1024)
	{
		std::string data;
		data.reserve(size);
		for(std::size_t i = 0; i < size; ++i)
			data.push_back(static_cast<char>('a' + ((i + static_cast<std::size_t>(version) * 7) % 26)));
		data += "\n";
		return data;
	}

	void RequireChainRead(const std::filesystem::path &path, const std::string &expected)
	{
		std::string data;
		std::string error;
		REQUIRE( SaveChain::ReadFile(path, data, &error) );
		REQUIRE( data == expected );
	}
}



TEST_CASE( "SaveChain writes snapshots and patches", "[savechain][replay]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Pilot Name.txt";
	SaveChain::Options options;
	options.compactAfterPatches = 100;
	SaveChain chain(path, options);

	const std::string version0 = MakeSaveData(0);
	const std::string version1 = MakeSaveData(1);
	const std::string version2 = MakeSaveData(2);
	REQUIRE( chain.Write(version0) );
	REQUIRE( chain.Write(version1) );
	REQUIRE( chain.Write(version2) );

	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	CHECK( info.applied == 2 );
	CHECK( info.snapshotSequence == 0 );
	CHECK( info.patches.size() == 2 );
	CHECK( std::filesystem::exists(info.snapshotPath) );
	for(const auto &patch : info.patches)
		CHECK( std::filesystem::exists(patch.path) );
	RequireChainRead(path, version2);

	// A save with no changes must not create a duplicate patch.
	REQUIRE( chain.Write(version2) );
	REQUIRE( chain.Info(info) );
	CHECK( info.applied == 2 );
	CHECK( info.patches.size() == 2 );
}



TEST_CASE( "SaveChain detects a broken patch chain", "[savechain][corruption]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Broken.txt";
	SaveChain chain(path);
	REQUIRE( chain.Write("first\n") );
	REQUIRE( chain.Write("second\n") );
	REQUIRE( chain.Write("third\n") );

	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	REQUIRE( info.patches.size() == 2 );
	std::filesystem::remove(info.patches.front().path);

	std::string data;
	std::string error;
	CHECK_FALSE( SaveChain::ReadFile(path, data, &error) );
	CHECK( (error.find("broken") != std::string::npos
		|| error.find("Unable to open") != std::string::npos) );
}



TEST_CASE( "SaveChain ignores duplicate patch entries", "[savechain][duplicate]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Duplicate.txt";
	SaveChain chain(path);
	REQUIRE( chain.Write("version 0\n") );
	REQUIRE( chain.Write("version 1\n") );
	REQUIRE( chain.Write("version 2\n") );

	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	REQUIRE( info.patches.size() == 2 );

	// Duplicate the first patch entry in the manifest. Replay tracks the
	// applied sequence and must skip the repeated sequence number.
	std::ifstream input(path);
	std::string manifest((std::istreambuf_iterator<char>{input}), std::istreambuf_iterator<char>{});
	REQUIRE_FALSE( manifest.empty() );
	const std::string marker = "\tpatch\n";
	std::size_t first = manifest.find(marker);
	REQUIRE( first != std::string::npos );
	std::size_t next = manifest.find(marker, first + marker.size());
	REQUIRE( next != std::string::npos );
	std::string block = manifest.substr(first, next - first);
	manifest.insert(next, block);
	{
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		output << manifest;
	}

	RequireChainRead(path, "version 2\n");
}



TEST_CASE( "SaveChain survives an interrupted compaction", "[savechain][compaction]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Compact.txt";
	SaveChain::Options options;
	options.compactAfterPatches = 2;
	options.compactionHook = [](SaveChain::CompactionStage stage) {
		if(stage == SaveChain::CompactionStage::BEFORE_MANIFEST_COMMIT)
			throw std::runtime_error("injected compaction failure");
	};
	SaveChain chain(path, options);

	REQUIRE( chain.Write("version 0\n") );
	REQUIRE( chain.Write("version 1\n") );
	std::string warning;
	REQUIRE( chain.Write("version 2\n", &warning) );
	CHECK( warning.find("Save committed") != std::string::npos );
	RequireChainRead(path, "version 2\n");

	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	CHECK( info.applied == 2 );
	CHECK( info.snapshotSequence == 0 );
	CHECK( info.patches.size() == 2 );

	// A later save retries a clean compaction and leaves only a new snapshot.
	options.compactionHook = {};
	SaveChain retry(path, options);
	REQUIRE( retry.Write("version 3\n") );
	REQUIRE( retry.Info(info) );
	CHECK( info.applied == 3 );
	CHECK( info.snapshotSequence == 3 );
	CHECK( info.patches.empty() );
	RequireChainRead(path, "version 3\n");
}



TEST_CASE( "SaveChain recovers when a snapshot is deleted", "[savechain][snapshot]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "MissingSnapshot.txt";
	SaveChain chain(path);
	REQUIRE( chain.Write("version 0\n") );
	REQUIRE( chain.Write("version 1\n") );

	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	std::filesystem::remove(info.snapshotPath);

	std::string data;
	std::string error;
	CHECK_FALSE( SaveChain::ReadFile(path, data, &error) );
	CHECK( (error.find("snapshot") != std::string::npos
		|| error.find("Unable to open") != std::string::npos) );

	REQUIRE( chain.Write("version 2\n") );
	REQUIRE( chain.Info(info) );
	CHECK( info.applied == 2 );
	CHECK( info.snapshotSequence == 2 );
	CHECK( info.patches.empty() );
	RequireChainRead(path, "version 2\n");
}



TEST_CASE( "SaveChain upgrades a legacy full save", "[savechain][legacy]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Legacy.txt";
	{
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		output << "pilot Legacy Pilot\n";
	}

	SaveChain chain(path);
	REQUIRE( chain.Write("pilot Legacy Pilot\ncredits 100\n") );
	SaveChain::ChainInfo info;
	REQUIRE( chain.Info(info) );
	CHECK( info.applied == 1 );
	CHECK( info.snapshotSequence == 0 );
	CHECK( info.patches.size() == 1 );
	RequireChainRead(path, "pilot Legacy Pilot\ncredits 100\n");
}



TEST_CASE( "SaveChain snapshots are independent of later compaction", "[savechain][copy]" )
{
	TempDirectory temporary;
	std::filesystem::path source = temporary.root / "Source.txt";
	std::filesystem::path snapshot = temporary.root / "Snapshot.txt";
	SaveChain::Options options;
	options.compactAfterPatches = 2;
	SaveChain chain(source, options);
	REQUIRE( chain.Write("version 0\n") );
	REQUIRE( chain.Write("version 1\n") );
	std::string error;
	REQUIRE( SaveChain::Copy(source, snapshot, &error) );
	RequireChainRead(snapshot, "version 1\n");

	// Compact the source. The copied snapshot must retain the files it
	// references even though they were hard-linked.
	REQUIRE( chain.Write("version 2\n") );
	RequireChainRead(source, "version 2\n");
	RequireChainRead(snapshot, "version 1\n");
}



TEST_CASE( "SaveChain incremental write of a 50 MB save", "[savechain][performance]" )
{
	TempDirectory temporary;
	std::filesystem::path path = temporary.root / "Large.txt";
	SaveChain::Options options;
	options.compactAfterPatches = 1000;
	SaveChain chain(path, options);

	std::string data;
	data.reserve(50 * 1024 * 1024);
	for(std::size_t line = 0; data.size() < 50 * 1024 * 1024; ++line)
	{
		data += "condition mission-";
		data += std::to_string(line);
		data += " value ";
		data += std::to_string(line * 17);
		data += "\n";
	}
	REQUIRE( chain.Write(data) );

	const std::size_t firstChange = data.size() / 3;
	const std::size_t secondChange = data.size() * 2 / 3;
	data[firstChange] = data[firstChange] == 'x' ? 'y' : 'x';
	data[secondChange] = data[secondChange] == 'x' ? 'y' : 'x';

	using Clock = std::chrono::steady_clock;
	const auto start = Clock::now();
	REQUIRE( chain.Write(data) );
	const auto elapsed = Clock::now() - start;

	std::string roundTrip;
	REQUIRE( chain.Read(roundTrip) );
	REQUIRE( roundTrip == data );

#ifdef NDEBUG
	CHECK( std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() <= 100 );
#else
	WARN( "Incremental 50 MB save took "
		<< std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms." );
#endif
}
