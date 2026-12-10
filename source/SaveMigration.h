/* SaveMigration.h

Versioned, bounded migration for Endless Sky save files.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>


namespace SaveMigration {

inline constexpr std::uint32_t kCurrentSchemaVersion = 4;
inline constexpr std::uint32_t kUnversionedLegacyVersion = 1;
inline constexpr char kVersionKey[] = "save-schema-version";


enum class Status : unsigned char {
	Ok,
	AlreadyCurrent,
	Rejected,
	IoError
};


enum class Reason : unsigned char {
	None = 0,
	EmptyInput,
	LimitExceeded,
	InvalidSyntax,
	UnterminatedQuote,
	InvalidVersion,
	UnsupportedVersion,
	VersionMismatch,
	InvalidFieldValue,
	FieldOutOfRange,
	InvalidDate,
	IoFailure,
	InternalError
};


struct Limits {
	std::size_t maxInputBytes = 64U * 1024U * 1024U;
	std::size_t maxOutputBytes = 128U * 1024U * 1024U;
	std::size_t maxLineBytes = 1U * 1024U * 1024U;
	std::size_t maxTokenBytes = 256U * 1024U;
	std::size_t maxTokensPerLine = 4096U;
	std::size_t maxLines = 500000U;
	std::size_t maxDepth = 128U;
	std::size_t maxMemoryBytes = 192U * 1024U * 1024U;
};


struct Issue {
	Reason reason = Reason::None;
	std::string code;
	std::string message;
	std::size_t line = 0;
	std::string field;
	std::uint64_t observed = 0;
};


struct Result {
	Status status = Status::Rejected;
	Reason reason = Reason::None;
	std::string reasonCode;
	std::string message;
	std::uint32_t sourceVersion = 0;
	std::uint32_t targetVersion = kCurrentSchemaVersion;
	bool changed = false;
	std::string output;
	std::vector<std::string> appliedSteps;
	std::vector<Issue> issues;
	std::size_t inputBytes = 0;
	std::size_t outputBytes = 0;
	std::size_t peakAccountedBytes = 0;
	double elapsedMilliseconds = 0.0;

	bool ok() const noexcept;
	std::string FailureReason() const;
};


struct FileOptions {
	Limits limits;
	std::uint32_t targetVersion = kCurrentSchemaVersion;
	bool makeBackup = true;
};


struct FileResult : Result {
	std::filesystem::path path;
	std::filesystem::path backupPath;
	std::size_t bytesWritten = 0;
};


struct MigrationLine {
	enum class Kind : unsigned char {
		Node,
		Text
	};

	Kind kind = Kind::Node;
	std::size_t lineNumber = 0;
	std::size_t indentChars = 0;
	std::string_view raw;
	std::vector<std::string> tokens;
	bool modified = false;
};


class MigrationDocument {
public:
	const std::vector<MigrationLine> &Lines() const noexcept;
	std::vector<MigrationLine> &MutableLines() noexcept;

	std::string Serialize() const;
	std::size_t EstimatedBytes() const;


private:
	std::vector<MigrationLine> lines;
};


using DocumentTransform = std::function<void(MigrationDocument &)>;


struct MigrationStep {
	std::string id;
	std::uint32_t lowerVersion = kUnversionedLegacyVersion;
	std::uint32_t upperVersion = kCurrentSchemaVersion;
	DocumentTransform upgrade;
	DocumentTransform downgrade;
};


class MigrationRegistry {
public:
	MigrationRegistry();

	void RegisterStep(MigrationStep step);
	Result Migrate(std::string_view input, std::uint32_t targetVersion, const Limits &limits) const;
	Result Migrate(std::string_view input, const Limits &limits = {}) const;
	const std::vector<MigrationStep> &Steps() const noexcept;


private:
	std::vector<MigrationStep> steps;
};


const MigrationRegistry &DefaultRegistry();
Result MigrateText(std::string_view input, const Limits &limits = {});
Result MigrateText(std::string_view input, std::uint32_t targetVersion, const Limits &limits = {});
FileResult MigrateFile(const std::filesystem::path &path, const FileOptions &options = {});

const char *ReasonCode(Reason reason) noexcept;
std::string DescribeResult(const Result &result);


}
