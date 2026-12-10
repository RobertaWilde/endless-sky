/* ReplayPlayback.h

Deterministic, event sourced playback for BattleReplay documents.

The player is a small fixed timestep battle model: recorded spawn /
steer / fire / damage / destroy events are applied in frame order, ships
integrate along their recorded heading with a fixed speed and projectiles
move on straight lines. Every frame is snapshotted and hashed with a
version independent canonical encoding, so a migrated schema 1 recording
and a native schema 2 recording of the same battle produce byte identical
frame traces.

Verify compares the recomputed recording checksum (see
BattleReplay::ComputeRecordingChecksum) with the checksum embedded by the
old recorder and reports the first frame where two playbacks diverge,
including the affected state field.
*/

#pragma once

#include "BattleReplay.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>


namespace ReplayPlayback {

inline constexpr double kShipSpeedPerFrame = 8.0;
inline constexpr double kProjectileSpeedPerFrame = 12.0;
inline constexpr std::uint32_t kProjectileLifetimeFrames = 60;
inline constexpr std::size_t kMaxDifferences = 64;


struct ShipFrameState {
	int id = 0;
	double x = 0.0;
	double y = 0.0;
	double heading = 0.0;
	double hull = 0.0;
	double shield = 0.0;
	double energy = 0.0;
	double thrust = 0.0;
	bool alive = true;
};


struct ProjectileFrameState {
	int id = 0;
	int owner = 0;
	std::string weapon;
	double x = 0.0;
	double y = 0.0;
	double heading = 0.0;
	std::uint32_t life = 0;
	bool alive = true;
};


struct FrameState {
	std::uint64_t frame = 0;
	std::vector<ShipFrameState> ships;
	std::vector<ProjectileFrameState> projectiles;
	std::uint64_t hash = 0;
};


struct PlayOptions {
	std::uint64_t maxFrames = 20'000'000ULL;
	bool snapshotFrames = true;
};


struct PlaybackTrace {
	bool valid = false;
	bool truncated = false;
	std::uint64_t frameCount = 0;
	int winner = 0;
	std::uint64_t recordingChecksum = 0;
	std::uint64_t playbackChecksum = 0;
	std::vector<FrameState> frames;
	std::string error;
};


struct TraceDifference {
	std::uint64_t frame = 0;
	std::string field;
	std::string expected;
	std::string actual;
	std::string Describe() const;
};


struct TraceComparison {
	bool equal = false;
	std::uint64_t frameCountA = 0;
	std::uint64_t frameCountB = 0;
	std::uint64_t firstDivergenceFrame = 0;
	bool hasDivergence = false;
	std::vector<TraceDifference> differences;

	std::string Report() const;
};


struct ConsistencyReport {
	bool readOk = false;
	bool playbackValid = false;
	bool checksumPresent = false;
	bool checksumMatch = false;
	std::uint64_t recordedChecksum = 0;
	std::uint64_t recomputedChecksum = 0;
	std::uint64_t playbackChecksum = 0;
	std::uint64_t frameCount = 0;
	int winner = 0;
	std::vector<BattleReplay::FieldIssue> issues;
	PlaybackTrace trace;

	// True only when the replay was read cleanly, played to completion and
	// the embedded recording checksum matches the recomputed one.
	bool Consistent() const noexcept;
	std::string Report() const;
};


// Play a normalized document. The document must already have passed
// BattleReplay::ReadText (callers may still play best effort documents).
PlaybackTrace Play(const BattleReplay::ReplayDocument &document, const PlayOptions &options = {});

// Full compatibility verification for a ReadResult: read diagnostics,
// checksum verification and deterministic playback.
ConsistencyReport Verify(const BattleReplay::ReadResult &read, const PlayOptions &options = {});

// Compare two traces frame by frame and ship/projectile field by field.
TraceComparison CompareTraces(const PlaybackTrace &first, const PlaybackTrace &second);

// Normalize an angle to [0, 360).
double NormalizeHeading(double heading) noexcept;

// Exact axis aligned direction vectors; arbitrary headings use trig.
void HeadingVector(double headingDegrees, double &dx, double &dy) noexcept;


}
