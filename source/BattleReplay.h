/* BattleReplay.h

Versioned, field-locating reader and migrator for Endless Sky battle
replay recordings.

The battle replay format is a line oriented, tab indented text dialect
close to the data file syntax used by the rest of the game:

	battle-replay
		schema 2
		seed 20261101
		ships
			ship 1 name "Aurora" faction "Republic"
				position x 1200 y 800
				heading 90
				hull 1000
		events
			event 60 fire ship 1 weapon "Pulse Cannon"
		outcome
			checksum 123456789

Recordings produced by the previous release use schema version 1 with
different field names and event verbs. ReadText / ReadFile detect the
version, apply the ordered schema migration and return the normalized
current document. Every rejection carries a structured FieldIssue with
the logical field path (for example "events[12].amount"), the source
line and the offending token, so a failed open can be diagnosed to the
exact field instead of failing with an opaque parser error.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>


namespace BattleReplay {

inline constexpr std::uint32_t kLegacyVersion = 1;
inline constexpr std::uint32_t kCurrentVersion = 2;
inline constexpr char kRootKey[] = "battle-replay";
inline constexpr char kVersionKey[] = "schema";
inline constexpr char kLegacyVersionKey[] = "version";
inline constexpr char kChecksumHashSpec[] = "endless-sky-battle-replay-event-checksum-v1";


enum class Status : unsigned char {
	Ok,
	Rejected,
	IoError
};


enum class Severity : unsigned char {
	Error,
	Warning
};


// Stable machine readable codes. The strings returned by IssueCode are
// part of the diagnostic contract used by the CLI and by tooling.
enum class IssueCode : unsigned char {
	None = 0,
	EmptyInput,
	InputTooLarge,
	LineTooLong,
	TooManyTokens,
	TooManyLines,
	DepthLimit,
	UnterminatedQuote,
	InvalidToken,
	RootMissing,
	VersionMissing,
	UnsupportedVersion,
	InvalidVersion,
	FieldMissing,
	FieldType,
	FieldOutOfRange,
	DuplicateId,
	UnknownShip,
	UnknownEvent,
	UnknownField,
	EventOrder,
	TooManyIssues,
	TooManyRecords,
	IoFailure,
	InternalError
};


struct ReadLimits {
	std::size_t maxInputBytes = 256U * 1024U * 1024U;
	std::size_t maxLineBytes = 1U * 1024U * 1024U;
	std::size_t maxTokensPerLine = 4096U;
	std::size_t maxLines = 2'000'000U;
	std::size_t maxDepth = 64U;
	std::size_t maxShips = 65'536U;
	std::size_t maxEvents = 5'000'000U;
	std::size_t maxIssues = 1024U;
};


// One localized diagnostic. `field` is a logical path into the replay
// model, e.g. "ships[2].hull" or "events[17].args.heading". `line` is
// the 1 based line number in the original recording (preserved across
// migration).
struct FieldIssue {
	Severity severity = Severity::Error;
	IssueCode code = IssueCode::None;
	std::string codeName;
	std::string field;
	std::string message;
	std::string expected;
	std::string observed;
	std::string token;
	std::size_t line = 0;

	std::string Format() const;
};


struct ShipRecord {
	int id = 0;
	std::string name;
	std::string faction;
	double x = 0.0;
	double y = 0.0;
	double heading = 0.0;
	double hull = 0.0;
	double shield = 0.0;
	double energy = 0.0;
	std::size_t line = 0;
};


enum class EventType : unsigned char {
	Unknown = 0,
	Spawn,
	Steer,
	Fire,
	Damage,
	Destroy
};


struct ReplayEvent {
	std::size_t index = 0;
	std::size_t line = 0;
	std::uint64_t frame = 0;
	EventType type = EventType::Unknown;
	std::string typeName;

	int shipId = 0;
	int targetId = 0;
	int attackerId = 0;
	int weaponIndex = -1;
	double heading = 0.0;
	double thrust = 0.0;
	double amount = 0.0;
	std::string weapon;
};


struct OutcomeRecord {
	int winner = 0;
	std::uint64_t frames = 0;
	bool hasChecksum = false;
	std::uint64_t checksum = 0;
	std::string checksumText;
	std::size_t line = 0;
};


struct ReplayDocument {
	std::uint32_t sourceVersion = 0;
	std::uint32_t schemaVersion = kCurrentVersion;
	std::uint64_t seed = 0;
	std::uint32_t frameRate = 60;
	std::string recordedAt;
	std::string arena;
	std::vector<ShipRecord> ships;
	std::vector<ReplayEvent> events;
	OutcomeRecord outcome;
	std::vector<std::string> appliedMigrations;
	// Canonical schema 2 text serialized from the normalized model.
	std::string canonicalText;
};


struct ReadResult {
	Status status = Status::Rejected;
	std::string errorCode;
	std::string message;
	std::filesystem::path path;
	ReplayDocument document;
	std::vector<FieldIssue> issues;
	std::size_t inputBytes = 0;

	bool ok() const noexcept;
	bool hasWarnings() const noexcept;
	const FieldIssue *FirstError() const noexcept;
	std::vector<const FieldIssue *> IssuesForField(std::string_view fieldPrefix) const;
	const FieldIssue *FindIssueForField(std::string_view field) const;

	// One line, machine friendly failure summary, empty when ok.
	std::string FailureReason() const;
	// Full multi line report with every diagnostic and its field path.
	std::string Report() const;
};


struct MigrateResult {
	bool ok = false;
	std::uint32_t sourceVersion = 0;
	std::uint32_t targetVersion = kCurrentVersion;
	std::string output;
	std::vector<std::string> appliedSteps;
	std::vector<FieldIssue> issues;
	std::string report;
};


const char *IssueCodeName(IssueCode code) noexcept;
const char *EventTypeName(EventType type) noexcept;

// Read and normalize a replay from text. Never throws on malformed
// input; allocation failures outside the bounded limits are not caught.
ReadResult ReadText(std::string_view text, const ReadLimits &limits = {});

// Read and normalize a replay file. IO failures are reported as
// Status::IoError with a REPLAY_IO_FAILURE issue instead of throwing.
ReadResult ReadFile(const std::filesystem::path &path, const ReadLimits &limits = {});

// Migrate raw replay text to canonical schema 2 text. This is the
// text only form of the compatibility path used by ReadText.
MigrateResult MigrateToCurrentText(std::string_view text, const ReadLimits &limits = {});

// Serialize a normalized document as canonical schema 2 replay text.
std::string SerializeCurrent(const ReplayDocument &document);

// FNV-1a 64 checksum over the version independent canonical event
// stream. Recordings embed this value in "outcome checksum"; the new
// player recomputes it from the migrated document to prove the old
// fields were read and migrated without changing the battle process.
std::uint64_t ComputeRecordingChecksum(const ReplayDocument &document);

// Format a checksum the way it appears in replay files (0x prefix,
// lower case hex).
std::string FormatChecksum(std::uint64_t checksum);


}
