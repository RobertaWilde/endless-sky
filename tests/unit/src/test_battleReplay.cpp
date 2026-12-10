#include "es-test.hpp"

#include "../../../source/BattleReplay.h"
#include "../../../source/ReplayPlayback.h"
#include "../../../source/ReplayTool.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace BattleReplay;
using namespace ReplayPlayback;
using namespace ReplayTool;
namespace fs = std::filesystem;

constexpr std::uint64_t kExpectedTournamentChecksum = 0x156e261da9c707c1ULL;

const char *const kFixtureDirCandidates[] = {
	"unit/data/replays",
	"tests/unit/data/replays"
};

fs::path FixtureDirectory()
{
	if(const char *envDir = std::getenv("ES_REPLAY_FIXTURE_DIR"))
	{
		if(*envDir != '\0')
			return fs::path(envDir);
	}
	const fs::path fromSource = fs::path(__FILE__).parent_path() / ".." / "data" / "replays";
	std::error_code ec;
	if(fs::exists(fromSource, ec))
		return fromSource;
	for(const char *candidate : kFixtureDirCandidates)
		if(fs::exists(candidate, ec))
			return fs::path(candidate);
	return fromSource;
}

std::string ReadTextFile(const fs::path &path)
{
	std::ifstream input(path, std::ios::binary);
	return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

std::string ReadFixture(const std::string &name)
{
	const std::string contents = ReadTextFile(FixtureDirectory() / name);
	REQUIRE_FALSE(contents.empty());
	return contents;
}

std::size_t LineOf(const std::string &text, const std::string &needle)
{
	const std::size_t position = text.find(needle);
	REQUIRE(position != std::string::npos);
	return static_cast<std::size_t>(
		std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(position), '\n')) + 1U;
}

std::string ReplaceAll(std::string text, const std::string &from, const std::string &to)
{
	std::size_t position = 0;
	while((position = text.find(from, position)) != std::string::npos)
	{
		text.replace(position, from.size(), to);
		position += to.size();
	}
	return text;
}

fs::path WriteTempReplay(const std::string &contents)
{
	static std::atomic<unsigned> sequence{0};
	const fs::path directory = fs::temp_directory_path()
		/ ("endless-sky-replay-test-" + std::to_string(sequence.fetch_add(1U)) + '-'
			+ std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
	std::error_code error;
	fs::remove_all(directory, error);
	fs::create_directories(directory, error);
	const fs::path file = directory / "replay.txt";
	std::ofstream output(file, std::ios::binary | std::ios::trunc);
	output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
	return file;
}

const ShipFrameState *FindShipFrame(const FrameState &frame, int id)
{
	for(const ShipFrameState &ship : frame.ships)
		if(ship.id == id)
			return &ship;
	return nullptr;
}

std::string MinimalCurrentReplay()
{
	return
		"battle-replay\n"
		"  schema 2\n"
		"  seed 123\n"
		"  frame-rate 60\n"
		"  arena \"Test Arena\"\n"
		"  ships\n"
		"    ship 1 name \"Test Ship\" faction \"Test\"\n"
		"      position x 10 y 20\n"
		"      heading 90\n"
		"      hull 100\n"
		"      shield 50\n"
		"      energy 10\n"
		"  events\n"
		"    event 0 spawn ship 1\n"
		"    event 10 steer ship 1 heading 90 thrust 1\n"
		"    event 20 fire ship 1 weapon \"Gun\"\n"
		"    event 30 damage target 1 weapon \"Gun\" amount 5\n"
		"    event 40 destroy ship 1\n"
		"  outcome\n"
		"    winner 1\n"
		"    frames 50\n"
		"    checksum 0x01\n";
}

} // namespace


using ReplayTool::RunReplay;


TEST_CASE("Legacy schema 1 tournament replay migrates and reads every field", "[BattleReplay]")
{
	const fs::path legacyPath = FixtureDirectory() / "legacy-tournament-v1.txt";
	const ReadResult result = ReadFile(legacyPath);
	REQUIRE(result.ok());
	CHECK(result.status == Status::Ok);
	CHECK(result.document.sourceVersion == kLegacyVersion);
	CHECK(result.document.schemaVersion == kCurrentVersion);
	REQUIRE(result.document.appliedMigrations.size() == 1);
	CHECK(result.document.appliedMigrations[0] == "replay-schema-v1-to-v2");
	CHECK(result.hasWarnings() == false);

	const ReplayDocument &doc = result.document;
	CHECK(doc.seed == 20261130ULL);
	CHECK(doc.frameRate == 60U);
	CHECK(doc.recordedAt == "2026-11-30T21:14:00+08:00");
	CHECK(doc.arena == "Sigma-17");
	REQUIRE(doc.ships.size() == 2);

	const ShipRecord &aurora = doc.ships[0];
	CHECK(aurora.id == 1);
	CHECK(aurora.name == "Aurora");
	CHECK(aurora.faction == "Republic");
	CHECK(aurora.x == 1200.0);
	CHECK(aurora.y == 800.0);
	CHECK(aurora.heading == 90.0);
	CHECK(aurora.hull == 1000.0);
	CHECK(aurora.shield == 500.0);
	CHECK(aurora.energy == 200.0);
	CHECK(aurora.line == LineOf(ReadFixture("legacy-tournament-v1.txt"), "ship 1 \"Aurora\""));

	const ShipRecord &corsair = doc.ships[1];
	CHECK(corsair.id == 2);
	CHECK(corsair.name == "Corsair");
	CHECK(corsair.faction == "Pirate");
	CHECK(corsair.x == 1260.0);
	CHECK(corsair.y == 820.0);
	CHECK(corsair.heading == 270.0);
	CHECK(corsair.hull == 900.0);
	CHECK(corsair.shield == 300.0);
	CHECK(corsair.energy == 180.0);

	REQUIRE(doc.events.size() == 7);
	CHECK(doc.events[0].frame == 0ULL);
	CHECK(doc.events[0].type == EventType::Spawn);
	CHECK(doc.events[0].shipId == 1);
	CHECK(doc.events[1].type == EventType::Spawn);
	CHECK(doc.events[1].shipId == 2);
	CHECK(doc.events[2].frame == 30ULL);
	CHECK(doc.events[2].type == EventType::Steer);
	CHECK(doc.events[2].shipId == 1);
	CHECK(doc.events[2].heading == 90.0);
	CHECK(doc.events[2].thrust == 1.0);
	CHECK(doc.events[3].frame == 60ULL);
	CHECK(doc.events[3].type == EventType::Fire);
	CHECK(doc.events[3].shipId == 1);
	CHECK(doc.events[3].weapon == "Pulse Cannon");
	CHECK(doc.events[3].weaponIndex == 0);
	CHECK(doc.events[4].frame == 90ULL);
	CHECK(doc.events[4].type == EventType::Damage);
	CHECK(doc.events[4].targetId == 2);
	CHECK(doc.events[4].weapon == "Pulse Cannon");
	CHECK(doc.events[4].amount == 42.0);
	CHECK(doc.events[5].frame == 110ULL);
	CHECK(doc.events[5].type == EventType::Damage);
	CHECK(doc.events[5].targetId == 2);
	CHECK(doc.events[5].amount == 400.0);
	CHECK(doc.events[6].frame == 120ULL);
	CHECK(doc.events[6].type == EventType::Destroy);
	CHECK(doc.events[6].shipId == 2);

	CHECK(doc.outcome.winner == 1);
	CHECK(doc.outcome.frames == 150ULL);
	REQUIRE(doc.outcome.hasChecksum);
	CHECK(doc.outcome.checksum == kExpectedTournamentChecksum);
	CHECK(ComputeRecordingChecksum(doc) == kExpectedTournamentChecksum);

	CHECK(result.Report().find("REPLAY_READ_OK") != std::string::npos);
	CHECK(result.Report().find("replay-schema-v1-to-v2") != std::string::npos);
}


TEST_CASE("Legacy to current migration is canonical and idempotent", "[BattleReplay]")
{
	const std::string legacy = ReadFixture("legacy-tournament-v1.txt");
	const MigrateResult migrated = MigrateToCurrentText(legacy);
	REQUIRE(migrated.ok);
	CHECK(migrated.sourceVersion == kLegacyVersion);
	CHECK(migrated.targetVersion == kCurrentVersion);
	REQUIRE(migrated.appliedSteps.size() == 1);

	const std::string &canonical = migrated.output;
	CHECK(canonical.rfind("battle-replay\n\tschema 2\n", 0) == 0);
	CHECK(canonical.find("frame-rate 60") != std::string::npos);
	CHECK(canonical.find("position x 1200 y 800") != std::string::npos);
	CHECK(canonical.find("ship 1 name \"Aurora\" faction \"Republic\"") != std::string::npos);
	CHECK(canonical.find("event 60 fire ship 1 weapon \"Pulse Cannon\" weapon-index 0") != std::string::npos);
	CHECK(canonical.find("event 90 damage target 2 weapon \"Pulse Cannon\" amount 42") != std::string::npos);
	CHECK(canonical.find("checksum 0x156e261da9c707c1") != std::string::npos);
	CHECK(canonical.find("version 1") == std::string::npos);
	CHECK(canonical.find("\"hull points\"") == std::string::npos);
	CHECK(canonical.find("\"shield points\"") == std::string::npos);
	CHECK(canonical.find("\"frames per second\"") == std::string::npos);
	CHECK(canonical.find("\ttick ") == std::string::npos);
	CHECK(canonical.find(" shoot ") == std::string::npos);
	CHECK(canonical.find(" hit ") == std::string::npos);
	CHECK(canonical.find("\n\t\tticks ") == std::string::npos);

	const ReadResult reread = ReadText(canonical);
	REQUIRE(reread.ok());
	CHECK(reread.document.sourceVersion == kCurrentVersion);
	CHECK(reread.document.canonicalText == canonical);

	const MigrateResult repeated = MigrateToCurrentText(canonical);
	REQUIRE(repeated.ok);
	CHECK(repeated.output == canonical);
	CHECK(repeated.appliedSteps.empty());
}


TEST_CASE("Legacy and current recordings of one battle playback identically", "[ReplayPlayback]")
{
	const ReadResult legacy = ReadFile(FixtureDirectory() / "legacy-tournament-v1.txt");
	const ReadResult current = ReadFile(FixtureDirectory() / "current-tournament-v2.txt");
	REQUIRE(legacy.ok());
	REQUIRE(current.ok());

	const ConsistencyReport legacyVerification = Verify(legacy);
	CHECK(legacyVerification.readOk);
	CHECK(legacyVerification.checksumPresent);
	CHECK(legacyVerification.checksumMatch);
	CHECK(legacyVerification.Consistent());

	const ConsistencyReport currentVerification = Verify(current);
	CHECK(currentVerification.Consistent());

	const PlaybackTrace legacyTrace = Play(legacy.document);
	const PlaybackTrace currentTrace = Play(current.document);
	REQUIRE(legacyTrace.valid);
	REQUIRE(currentTrace.valid);
	CHECK(legacyTrace.frameCount == 150ULL);
	CHECK(legacyTrace.playbackChecksum == currentTrace.playbackChecksum);

	const TraceComparison comparison = CompareTraces(legacyTrace, currentTrace);
	CHECK(comparison.equal);
	CHECK_FALSE(comparison.hasDivergence);
	CHECK(comparison.Report().find("PLAYBACK_TRACES_IDENTICAL") != std::string::npos);

	const PlaybackTrace again = Play(legacy.document);
	const TraceComparison deterministic = CompareTraces(legacyTrace, again);
	CHECK(deterministic.equal);

	REQUIRE(legacyTrace.frames.size() == 150U);
	const ShipFrameState *ship1Frame30 = FindShipFrame(legacyTrace.frames[30], 1);
	const ShipFrameState *ship1Frame31 = FindShipFrame(legacyTrace.frames[31], 1);
	const ShipFrameState *ship1Frame60 = FindShipFrame(legacyTrace.frames[60], 1);
	const ShipFrameState *ship2Frame90 = FindShipFrame(legacyTrace.frames[90], 2);
	const ShipFrameState *ship2Frame110 = FindShipFrame(legacyTrace.frames[110], 2);
	const ShipFrameState *ship2Frame120 = FindShipFrame(legacyTrace.frames[120], 2);
	const ShipFrameState *ship1Frame149 = FindShipFrame(legacyTrace.frames[149], 1);
	REQUIRE(ship1Frame30 != nullptr);
	REQUIRE(ship1Frame31 != nullptr);
	REQUIRE(ship1Frame60 != nullptr);
	REQUIRE(ship2Frame90 != nullptr);
	REQUIRE(ship2Frame110 != nullptr);
	REQUIRE(ship2Frame120 != nullptr);
	REQUIRE(ship1Frame149 != nullptr);
	CHECK(ship1Frame30->x == 1208.0);
	CHECK(ship1Frame31->x == 1216.0);
	CHECK(ship1Frame60->x == 1448.0);
	REQUIRE_FALSE(legacyTrace.frames[60].projectiles.empty());
	CHECK(legacyTrace.frames[60].projectiles[0].x == 1452.0);
	CHECK(legacyTrace.frames[60].projectiles[0].owner == 1);
	CHECK(ship2Frame90->shield == 258.0);
	CHECK(ship2Frame90->hull == 900.0);
	CHECK(ship2Frame110->shield == 0.0);
	CHECK(ship2Frame110->hull == 758.0);
	CHECK_FALSE(ship2Frame120->alive);
	CHECK(ship1Frame149->x == 2160.0);
}


TEST_CASE("Trace comparison localizes the first diverging field and frame", "[ReplayPlayback]")
{
	const std::string v2Text = ReadFixture("current-tournament-v2.txt");
	ReadResult original = ReadText(v2Text);
	REQUIRE(original.ok());

	ReadResult altered = ReadText(v2Text);
	REQUIRE(altered.ok());
	REQUIRE(altered.document.ships.size() == 2);
	altered.document.ships[1].hull = 700.0;

	const PlaybackTrace originalTrace = Play(original.document);
	const PlaybackTrace alteredTrace = Play(altered.document);
	const TraceComparison comparison = CompareTraces(originalTrace, alteredTrace);
	CHECK_FALSE(comparison.equal);
	CHECK(comparison.hasDivergence);
	CHECK(comparison.firstDivergenceFrame == 0ULL);
	bool foundHullDifference = false;
	for(const TraceDifference &difference : comparison.differences)
		if(difference.field == "ships[2].hull")
		{
			foundHullDifference = true;
			CHECK(difference.expected == "900");
			CHECK(difference.actual == "700");
		}
	CHECK(foundHullDifference);
	CHECK(comparison.Report().find("ships[2].hull") != std::string::npos);

	ReadResult shorter = ReadText(v2Text);
	REQUIRE(shorter.ok());
	shorter.document.outcome.frames = 100;
	const PlaybackTrace shorterTrace = Play(shorter.document);
	const TraceComparison lengthComparison = CompareTraces(originalTrace, shorterTrace);
	CHECK_FALSE(lengthComparison.equal);
	CHECK(lengthComparison.Report().find("frames.length") != std::string::npos);
}


TEST_CASE("Read failures locate the exact field, code and source line", "[BattleReplay]")
{
	struct FieldCase {
		std::string name;
		std::string text;
		std::string field;
		IssueCode code;
		std::string lineMarker;
	};

	const std::string base = MinimalCurrentReplay();
	const std::vector<FieldCase> cases = {
		{"empty input", "", "$document", IssueCode::EmptyInput, ""},
		{"missing root", "not-a-replay\n  orphan 1\n", "$root", IssueCode::RootMissing, "not-a-replay"},
		{"missing version", ReplaceAll(base, "  schema 2\n", ""), "schema", IssueCode::VersionMissing, "battle-replay"},
		{"unsupported version", ReplaceAll(base, "schema 2", "schema 9"), "schema", IssueCode::UnsupportedVersion, "schema 9"},
		{"invalid version", ReplaceAll(base, "schema 2", "schema two"), "schema", IssueCode::InvalidVersion, "schema two"},
		{"bad seed", ReplaceAll(base, "seed 123", "seed nope"), "header.seed", IssueCode::FieldType, "seed nope"},
		{"zero frame rate", ReplaceAll(base, "frame-rate 60", "frame-rate 0"), "header.frame-rate", IssueCode::FieldOutOfRange, "frame-rate 0"},
		{"bad hull type", ReplaceAll(base, "hull 100", "hull \"full\""), "ships[0].hull", IssueCode::FieldType, "hull \"full\""},
		{"negative hull", ReplaceAll(base, "hull 100", "hull -5"), "ships[0].hull", IssueCode::FieldOutOfRange, "hull -5"},
		{"bad position x", ReplaceAll(base, "position x 10 y 20", "position x north y 20"),
			"ships[0].position.x", IssueCode::FieldType, "position x north y 20"},
		{"bad heading", ReplaceAll(base, "heading 90", "heading abc"), "ships[0].heading", IssueCode::FieldType, "heading abc"},
		{"bad event frame", ReplaceAll(base, "event 10 steer", "event abc steer"),
			"events[1].frame", IssueCode::FieldType, "event abc steer"},
		{"unknown event type", ReplaceAll(base, "event 20 fire ship 1 weapon \"Gun\"", "event 20 frobnicate ship 1"),
			"events[2].type", IssueCode::UnknownEvent, "frobnicate"},
		{"negative damage amount", ReplaceAll(base, "amount 5", "amount -1"),
			"events[3].amount", IssueCode::FieldOutOfRange, "amount -1"},
		{"missing amount field", ReplaceAll(base, "event 30 damage target 1 weapon \"Gun\" amount 5",
			"event 30 damage target 1 weapon \"Gun\""),
			"events[3].amount", IssueCode::FieldMissing, "event 30 damage"},
		{"thrust out of range", ReplaceAll(base, "thrust 1", "thrust 2"),
			"events[1].thrust", IssueCode::FieldOutOfRange, "thrust 2"},
		{"unknown spawn ship", ReplaceAll(base, "event 0 spawn ship 1", "event 0 spawn ship 9"),
			"events[0].ship", IssueCode::UnknownShip, "spawn ship 9"},
		{"unknown damage target", ReplaceAll(base, "event 30 damage target 1", "event 30 damage target 7"),
			"events[3].target", IssueCode::UnknownShip, "damage target 7"},
		{"bad checksum", ReplaceAll(base, "checksum 0x01", "checksum zz"),
			"outcome.checksum", IssueCode::FieldType, "checksum zz"},
		{"unterminated quote", ReplaceAll(base, "arena \"Test Arena\"", "arena \"Test Arena"),
			"$syntax", IssueCode::UnterminatedQuote, "arena \"Test Arena"},
	};

	for(const FieldCase &testCase : cases)
	{
		INFO("case: " << testCase.name);
		const ReadResult result = ReadText(testCase.text);
		CHECK_FALSE(result.ok());
		const FieldIssue *issue = result.FindIssueForField(testCase.field);
		REQUIRE(issue != nullptr);
		CHECK(issue->code == testCase.code);
		CHECK(issue->codeName == IssueCodeName(testCase.code));
		if(!testCase.lineMarker.empty())
			CHECK(issue->line == LineOf(testCase.text, testCase.lineMarker));
		const std::string report = result.Report();
		CHECK(report.find(testCase.field) != std::string::npos);
		CHECK(report.find(IssueCodeName(testCase.code)) != std::string::npos);
		CHECK(result.FailureReason().find(testCase.field) != std::string::npos);
		const std::vector<const FieldIssue *> eventIssues = result.IssuesForField(testCase.field.substr(0, 8));
		CHECK_FALSE(eventIssues.empty());
	}

	const std::string duplicateShip =
		"battle-replay\n"
		"  schema 2\n"
		"  seed 1\n"
		"  ships\n"
		"    ship 1 name \"A\" faction \"R\"\n"
		"      hull 10\n"
		"    ship 1 name \"B\" faction \"R\"\n"
		"      hull 20\n"
		"  events\n"
		"    event 0 spawn ship 1\n"
		"  outcome\n"
		"    winner 1\n";
	const ReadResult duplicateResult = ReadText(duplicateShip);
	CHECK_FALSE(duplicateResult.ok());
	const FieldIssue *duplicateIssue = duplicateResult.FindIssueForField("ships[1].id");
	REQUIRE(duplicateIssue != nullptr);
	CHECK(duplicateIssue->code == IssueCode::DuplicateId);

	const ReadResult corruptFixture = ReadFile(FixtureDirectory() / "corrupt-field-v1.txt");
	CHECK_FALSE(corruptFixture.ok());
	const FieldIssue *hullIssue = corruptFixture.FindIssueForField("ships[0].hull");
	REQUIRE(hullIssue != nullptr);
	CHECK(hullIssue->code == IssueCode::FieldType);
	CHECK(hullIssue->line == 12U);
	CHECK(corruptFixture.Report().find("ships[0].hull") != std::string::npos);
}


TEST_CASE("Unknown future fields are warnings but known fields still read", "[BattleReplay]")
{
	std::string text = MinimalCurrentReplay();
	text = ReplaceAll(text, "arena \"Test Arena\"\n",
		"  arena \"Test Arena\"\n  future-feature 42\n");
	text = ReplaceAll(text, "      energy 10\n",
		"      energy 10\n      custom-tag \"future-value\"\n");
	text = ReplaceAll(text, "event 10 steer ship 1 heading 90 thrust 1\n",
		"event 10 steer ship 1 heading 90 thrust 1 future-meta \"x\"\n");
	const ReadResult result = ReadText(text);
	REQUIRE(result.ok());
	CHECK(result.hasWarnings());
	CHECK(result.FindIssueForField("header.future-feature") != nullptr);
	CHECK(result.FindIssueForField("ships[0].custom-tag") != nullptr);
	CHECK(result.FindIssueForField("events[1].future-meta") != nullptr);
	CHECK(result.document.seed == 123ULL);
	CHECK(result.document.ships[0].name == "Test Ship");
	CHECK(result.document.events[1].heading == 90.0);
	CHECK(result.document.events[1].thrust == 1.0);
}


TEST_CASE("Read limits and malformed input never crash the reader", "[BattleReplay]")
{
	ReadLimits tight;
	tight.maxLineBytes = 24;
	const ReadResult longLine = ReadText(
		"battle-replay\nschema 2\nseed 1\n" + std::string(128, 'x') + "\n", tight);
	CHECK_FALSE(longLine.ok());
	CHECK(longLine.FirstError()->code == IssueCode::LineTooLong);

	ReadLimits tokenTight;
	tokenTight.maxTokensPerLine = 4;
	const ReadResult manyTokens = ReadText(
		"battle-replay\nschema 2\n"
		"events\n  event 1 steer ship 1 heading 90 thrust 1 extra tokens here\n", tokenTight);
	CHECK_FALSE(manyTokens.ok());
	CHECK(manyTokens.FirstError()->code == IssueCode::TooManyTokens);

	ReadLimits depthTight;
	depthTight.maxDepth = 4;
	std::string deep = "battle-replay\n";
	for(unsigned level = 0; level < 80; ++level)
		deep += std::string(level + 1U, '\t') + "node" + std::to_string(level) + '\n';
	const ReadResult deepResult = ReadText(deep, depthTight);
	CHECK_FALSE(deepResult.ok());
	bool foundDepth = false;
	for(const FieldIssue &issue : deepResult.issues)
		if(issue.code == IssueCode::DepthLimit)
			foundDepth = true;
	CHECK(foundDepth);

	const std::vector<std::string> hostileInputs = {
		"\x00\x01\x02binary garbage",
		"battle-replay\n schema 999999999999999999999999\n",
		"battle-replay\n\tschema 2\n\tseed " + std::string(5000, '9') + "\n",
		std::string(100000, '"'),
		"battle-replay\n\tschema 2\n\tships\n\t\tship 1\n" + std::string(5000, '\t') + "deep\n",
		"battle-replay\r\nschema 2\r\nseed 7\r\n",
		"\xEF\xBB\xBF" "battle-replay\n\tschema 2\n\tseed 7\n",
		"battle-replay\n\tschema 2\n\tseed 1\n\tships\n\t\tship 1 \"A\" \"R\"\n\t\t\thull NaN\n"
	};
	for(const std::string &input : hostileInputs)
	{
		INFO("hostile input size: " << input.size());
		const ReadResult result = ReadText(input);
		(void)result.ok();
	}
}


TEST_CASE("ReadFile reports IO failures and works on temporary files", "[BattleReplay]")
{
	const ReadResult missing = ReadFile(fs::path("/nonexistent/endless-sky-replay-80351.txt"));
	CHECK(missing.status == Status::IoError);
	CHECK_FALSE(missing.ok());
	const FieldIssue *ioIssue = missing.FirstError();
	REQUIRE(ioIssue != nullptr);
	CHECK(ioIssue->code == IssueCode::IoFailure);
	CHECK(missing.Report().find("REPLAY_IO_FAILURE") != std::string::npos);

	const fs::path tempFile = WriteTempReplay(MinimalCurrentReplay());
	const ReadResult loaded = ReadFile(tempFile);
	REQUIRE(loaded.ok());
	CHECK(loaded.document.events.size() == 5);
	std::error_code error;
	fs::remove_all(tempFile.parent_path(), error);
}


TEST_CASE("ReplayTool command handler returns actionable exit codes", "[ReplayTool]")
{
	const fs::path legacy = FixtureDirectory() / "legacy-tournament-v1.txt";
	const fs::path current = FixtureDirectory() / "current-tournament-v2.txt";
	const fs::path corrupt = FixtureDirectory() / "corrupt-field-v1.txt";

	std::ostringstream successOutput;
	const int successCode = RunReplay(legacy.string(), current.string(), successOutput);
	const std::string successText = successOutput.str();
	CHECK(successCode == 0);
	CHECK(successText.find("REPLAY_CONSISTENT") != std::string::npos);
	CHECK(successText.find("PLAYBACK_TRACES_IDENTICAL") != std::string::npos);
	CHECK(successText.find("replay-schema-v1-to-v2") != std::string::npos);
	CHECK(successText.find("0x156e261da9c707c1") != std::string::npos);

	std::ostringstream corruptOutput;
	const int corruptCode = RunReplay(corrupt.string(), "", corruptOutput);
	CHECK(corruptCode == 2);
	const std::string corruptText = corruptOutput.str();
	CHECK(corruptText.find("ships[0].hull") != std::string::npos);
	CHECK(corruptText.find("REPLAY_FIELD_TYPE") != std::string::npos);
	CHECK(corruptText.find("line 12") != std::string::npos);

	std::ostringstream missingOutput;
	const int missingCode = RunReplay("/nonexistent/replay-80351.txt", "", missingOutput);
	CHECK(missingCode == 2);
	CHECK(missingOutput.str().find("REPLAY_IO_FAILURE") != std::string::npos);

	std::ostringstream badAgainstOutput;
	const int badAgainstCode = RunReplay(legacy.string(), corrupt.string(), badAgainstOutput);
	CHECK(badAgainstCode == 4);
	CHECK(badAgainstOutput.str().find("comparison replay could not be read") != std::string::npos);

	std::string alteredV2 = ReadFixture("current-tournament-v2.txt");
	alteredV2 = ReplaceAll(alteredV2, "\t\t\thull 900\n", "\t\t\thull 700\n");
	const fs::path alteredFile = WriteTempReplay(alteredV2);
	std::ostringstream divergeOutput;
	const int divergeCode = RunReplay(legacy.string(), alteredFile.string(), divergeOutput);
	CHECK(divergeCode == 4);
	CHECK(divergeOutput.str().find("PLAYBACK_TRACES_DIVERGE") != std::string::npos);
	CHECK(divergeOutput.str().find("ships[2].hull") != std::string::npos);
	std::error_code error;
	fs::remove_all(alteredFile.parent_path(), error);
}
