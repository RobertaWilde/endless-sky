#include "es-test.hpp"

#include "../../../source/SaveMigration.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace SaveMigration;
namespace fs = std::filesystem;

std::string ReadFile(const fs::path &path)
{
	std::ifstream input(path, std::ios::binary);
	return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

void WriteFile(const fs::path &path, const std::string &contents)
{
	std::ofstream output(path, std::ios::binary | std::ios::trunc);
	output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

bool Contains(const std::string &text, const std::string &needle)
{
	return text.find(needle) != std::string::npos;
}

bool ContainsRootLine(const std::string &text, const std::string &line)
{
	return text.rfind(line + "\n", 0) == 0 || text.find("\n" + line + "\n") != std::string::npos;
}

const std::string &LegacySave()
{
	static const std::string save =
		"pilot \"Ada\" \"Lovelace\"\n"
		"date 16 11 3013\n"
		"playtime 1234567.5\n"
		"\"escort count\" 6\n"
		"\"escort crew\" 1000\n"
		"\"admin capacity\" 25\n"
		"credits 987654321\n"
		"ship \"My Ship\"\n"
		"\tname \"My Ship\"\n"
		"\tsprite \"ships/my-ship\"\n"
		"conditions\n"
		"\t\"hours played\" 500\n";
	return save;
}

fs::path TestDirectory()
{
	static std::atomic<unsigned> sequence{0};
	const fs::path directory = fs::temp_directory_path()
		/ ("endless-sky-save-migration-" + std::to_string(sequence.fetch_add(1)) + "-"
			+ std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
	std::error_code error;
	fs::remove_all(directory, error);
	fs::create_directories(directory, error);
	return directory;
}

}

TEST_CASE( "SaveMigration upgrade, skip, repeat, and downgrade paths", "[SaveMigration]" )
{
	const Result upgraded = MigrateText(LegacySave(), kCurrentSchemaVersion);
	REQUIRE(upgraded.ok());
	REQUIRE(upgraded.status == Status::Ok);
	CHECK(upgraded.sourceVersion == kUnversionedLegacyVersion);
	CHECK(upgraded.targetVersion == kCurrentSchemaVersion);
	CHECK(upgraded.appliedSteps.size() == 3);
	CHECK(upgraded.output.rfind("save-schema-version 4\n", 0) == 0);
	CHECK(Contains(upgraded.output, "\"idle time\" 0\n"));
	CHECK(Contains(upgraded.output, "\"max escort count\" 6\n"));
	CHECK(Contains(upgraded.output, "\"max escort crew\" 1000\n"));
	CHECK(Contains(upgraded.output, "\"admin cap\" 25\n"));
	CHECK(Contains(upgraded.output, "account\n\tcredits 987654321\n"));
	CHECK(Contains(upgraded.output, "playtime 1234567.5\n"));
	CHECK(Contains(upgraded.output, "\tsprite \"ships/my-ship\"\n"));
	CHECK_FALSE(Contains(upgraded.output, "\"escort count\""));
	CHECK_FALSE(Contains(upgraded.output, "\"admin capacity\""));
	CHECK_FALSE(ContainsRootLine(upgraded.output, "credits 987654321"));

	const Result repeated = MigrateText(upgraded.output, kCurrentSchemaVersion);
	REQUIRE(repeated.ok());
	CHECK(repeated.status == Status::AlreadyCurrent);
	CHECK_FALSE(repeated.changed);
	CHECK(repeated.output == upgraded.output);
	CHECK(repeated.appliedSteps.empty());

	const Result withBom = MigrateText(std::string("\xEF\xBB\xBF") + LegacySave(), kCurrentSchemaVersion);
	REQUIRE(withBom.ok());
	CHECK(withBom.output.rfind("save-schema-version 4\n", 0) == 0);
	CHECK(Contains(withBom.output, "\"max escort count\" 6\n"));

	const Result secondRepeat = MigrateText(repeated.output);
	REQUIRE(secondRepeat.ok());
	CHECK(secondRepeat.status == Status::AlreadyCurrent);
	CHECK(secondRepeat.output == upgraded.output);

	const Result v2 = MigrateText(LegacySave(), 2);
	REQUIRE(v2.ok());
	CHECK(Contains(v2.output, "save-schema-version 2\n"));
	CHECK(Contains(v2.output, "\"idle time\" 0\n"));
	CHECK(Contains(v2.output, "\"escort count\" 6\n"));

	const Result v3 = MigrateText(v2.output, 3);
	REQUIRE(v3.ok());
	CHECK(Contains(v3.output, "save-schema-version 3\n"));
	CHECK(Contains(v3.output, "\"max escort count\" 6\n"));
	CHECK(Contains(v3.output, "credits 987654321\n"));

	const Result skipped = MigrateText(v3.output, 4);
	REQUIRE(skipped.ok());
	CHECK(skipped.output == upgraded.output);

	const Result downgraded = MigrateText(upgraded.output, 1);
	REQUIRE(downgraded.ok());
	CHECK(downgraded.status == Status::Ok);
	CHECK(downgraded.sourceVersion == 4);
	CHECK(downgraded.targetVersion == 1);
	CHECK(downgraded.appliedSteps.size() == 3);
	CHECK(Contains(downgraded.output, "save-schema-version 1\n"));
	CHECK(Contains(downgraded.output, "\"escort count\" 6\n"));
	CHECK(Contains(downgraded.output, "\"escort crew\" 1000\n"));
	CHECK(Contains(downgraded.output, "\"admin capacity\" 25\n"));
	CHECK(Contains(downgraded.output, "credits 987654321\n"));
	CHECK_FALSE(Contains(downgraded.output, "\"idle time\""));
	CHECK_FALSE(Contains(downgraded.output, "\"max escort count\""));
	CHECK_FALSE(Contains(downgraded.output, "account\n"));

	const Result repeatedDowngrade = MigrateText(downgraded.output, 1);
	REQUIRE(repeatedDowngrade.ok());
	CHECK(repeatedDowngrade.status == Status::AlreadyCurrent);
	CHECK(repeatedDowngrade.output == downgraded.output);

	const Result roundTrip = MigrateText(downgraded.output, 4);
	REQUIRE(roundTrip.ok());
	CHECK(roundTrip.output == upgraded.output);
}

TEST_CASE( "SaveMigration rejects truncated, tampered, and forged saves with reasons", "[SaveMigration]" )
{
	struct Case {
		std::string name;
		std::string input;
		Reason reason;
		std::string code;
	};

	const std::vector<Case> cases = {
		{"empty", "", Reason::EmptyInput, "SAVE_MIGRATION_EMPTY"},
		{"truncated quote", "pilot \"Ada\n", Reason::UnterminatedQuote,
			"SAVE_MIGRATION_UNTERMINATED_QUOTE"},
		{"malformed version", "save-schema-version abc\npilot A B\n", Reason::InvalidVersion,
			"SAVE_MIGRATION_INVALID_VERSION"},
		{"forged future version", "save-schema-version 999\npilot A B\n",
			Reason::UnsupportedVersion, "SAVE_MIGRATION_VERSION_UNSUPPORTED"},
		{"forged inconsistent version", "save-schema-version 4\n\"escort count\" 6\ncredits 1\n",
			Reason::VersionMismatch, "SAVE_MIGRATION_VERSION_MISMATCH"},
		{"tampered credits", LegacySave() + "credits not-a-number\n",
			Reason::InvalidFieldValue, "SAVE_MIGRATION_INVALID_CREDITS"},
		{"out-of-range capacity",
			"save-schema-version 2\n\"max escort count\" 999999999999999999999\n",
			Reason::FieldOutOfRange, "SAVE_MIGRATION_CAP_OUT_OF_RANGE"},
		{"invalid date", "date 32 13 3013\n", Reason::InvalidDate, "SAVE_MIGRATION_INVALID_DATE"},
		{"control character", std::string("pilot A \x01 B\n"), Reason::InvalidSyntax,
			"SAVE_MIGRATION_CONTROL_CHARACTER"}
	};

	for(const Case &testCase : cases)
	{
		INFO(testCase.name);
		const Result result = MigrateText(testCase.input);
		CHECK_FALSE(result.ok());
		CHECK(result.status == Status::Rejected);
		CHECK(result.reason == testCase.reason);
		CHECK(result.reasonCode == testCase.code);
		CHECK_FALSE(result.FailureReason().empty());
		CHECK_FALSE(result.issues.empty());
	}

	Limits memoryLimits;
	memoryLimits.maxInputBytes = 1024U * 1024U;
	memoryLimits.maxMemoryBytes = 4096U;
	const Result memoryResult = MigrateText(LegacySave(), 4, memoryLimits);
	CHECK_FALSE(memoryResult.ok());
	CHECK(memoryResult.reason == Reason::LimitExceeded);
	CHECK(memoryResult.reasonCode == "SAVE_MIGRATION_MEMORY_LIMIT");

	Limits lineLimits;
	lineLimits.maxLineBytes = 16;
	const Result lineResult = MigrateText("pilot " + std::string(100, 'x') + "\n", 4, lineLimits);
	CHECK_FALSE(lineResult.ok());
	CHECK(lineResult.reason == Reason::LimitExceeded);
}

TEST_CASE( "SaveMigration file rejection leaves the original file untouched", "[SaveMigration]" )
{
	const fs::path directory = TestDirectory();
	const fs::path savePath = directory / "corrupt.txt";
	const std::string corrupt = "pilot \"Ada\n";
	WriteFile(savePath, corrupt);

	FileOptions options;
	options.makeBackup = false;
	const FileResult result = MigrateFile(savePath, options);
	CHECK_FALSE(result.ok());
	CHECK(result.status == Status::Rejected);
	CHECK(result.reason == Reason::UnterminatedQuote);
	CHECK(ReadFile(savePath) == corrupt);

	std::error_code error;
	size_t temporaryFiles = 0;
	for(const fs::directory_entry &entry : fs::directory_iterator(directory, error))
		if(entry.path().filename().string().find(".migration-tmp-") != std::string::npos)
			++temporaryFiles;
	CHECK(temporaryFiles == 0);
	fs::remove_all(directory, error);
}

TEST_CASE( "SaveMigration supports one thousand concurrent migrations without partial files",
	"[SaveMigration][concurrency]" )
{
	const fs::path directory = TestDirectory();
	const std::string expected = MigrateText(LegacySave(), 4).output;
	constexpr int threadCount = 1000;

	std::vector<fs::path> paths;
	paths.reserve(threadCount);
	for(int index = 0; index < threadCount; ++index)
	{
		paths.push_back(directory / ("save-" + std::to_string(index) + ".txt"));
		WriteFile(paths.back(), LegacySave());
	}

	std::vector<FileResult> results(static_cast<size_t>(threadCount));
	std::vector<std::thread> threads;
	threads.reserve(threadCount);
	for(int index = 0; index < threadCount; ++index)
	{
		threads.emplace_back([&, index] {
			FileOptions options;
			options.makeBackup = false;
			results[static_cast<size_t>(index)] = MigrateFile(paths[static_cast<size_t>(index)], options);
		});
	}
	for(std::thread &thread : threads)
		thread.join();

	for(int index = 0; index < threadCount; ++index)
	{
		INFO("distinct save " << index);
		REQUIRE(results[index].ok());
		CHECK(results[index].status == Status::Ok);
		CHECK(results[index].output == expected);
		CHECK(ReadFile(paths[index]) == expected);
	}

	std::error_code error;
	size_t temporaryFiles = 0;
	for(const fs::directory_entry &entry : fs::directory_iterator(directory, error))
		if(entry.path().filename().string().find(".migration-tmp-") != std::string::npos)
			++temporaryFiles;
	CHECK(temporaryFiles == 0);

	const fs::path sharedPath = directory / "shared.txt";
	WriteFile(sharedPath, LegacySave());
	std::vector<FileResult> sharedResults(static_cast<size_t>(threadCount));
	std::vector<std::thread> sharedThreads;
	sharedThreads.reserve(threadCount);
	for(int index = 0; index < threadCount; ++index)
	{
		sharedThreads.emplace_back([&, index] {
			FileOptions options;
			options.makeBackup = false;
			sharedResults[static_cast<size_t>(index)] = MigrateFile(sharedPath, options);
		});
	}
	for(std::thread &thread : sharedThreads)
		thread.join();

	for(const FileResult &result : sharedResults)
		REQUIRE(result.ok());
	CHECK(ReadFile(sharedPath) == expected);

	temporaryFiles = 0;
	for(const fs::directory_entry &entry : fs::directory_iterator(directory, error))
		if(entry.path().filename().string().find(".migration-tmp-") != std::string::npos)
			++temporaryFiles;
	CHECK(temporaryFiles == 0);

	fs::remove_all(directory, error);
}
