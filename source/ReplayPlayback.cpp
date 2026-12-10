#include "ReplayPlayback.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <unordered_map>
#include <utility>


namespace ReplayPlayback {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr double kPi = 3.14159265358979323846;


std::uint64_t Fnv1a64(std::string_view bytes, std::uint64_t hash = kFnvOffsetBasis) noexcept
{
	for(char byte : bytes)
	{
		hash ^= static_cast<unsigned char>(byte);
		hash *= kFnvPrime;
	}
	return hash;
}


std::string CanonicalNumber(double value)
{
	if(value == 0.0)
		return "0";
	if(value == static_cast<double>(static_cast<std::int64_t>(value))
		&& value >= -9'000'000'000'000'000.0 && value <= 9'000'000'000'000'000.0)
		return std::to_string(static_cast<std::int64_t>(value));
	char buffer[64];
	auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general, 17);
	if(result.ec != std::errc())
		return "0";
	return std::string(buffer, static_cast<std::size_t>(result.ptr - buffer));
}


struct RuntimeShip {
	ShipFrameState state;
};


struct RuntimeProjectile {
	ProjectileFrameState state;
};


std::string FrameCanonicalBytes(std::uint64_t frame, const std::vector<RuntimeShip> &ships,
	const std::vector<RuntimeProjectile> &projectiles)
{
	std::string bytes;
	bytes += "frame=" + std::to_string(frame) + '\n';
	std::vector<const ShipFrameState *> sortedShips;
	sortedShips.reserve(ships.size());
	for(const RuntimeShip &ship : ships)
		sortedShips.push_back(&ship.state);
	std::sort(sortedShips.begin(), sortedShips.end(), [](const ShipFrameState *left, const ShipFrameState *right)
	{
		return left->id < right->id;
	});
	for(const ShipFrameState *ship : sortedShips)
	{
		bytes += "S|" + std::to_string(ship->id) + '|'
			+ CanonicalNumber(ship->x) + '|' + CanonicalNumber(ship->y) + '|'
			+ CanonicalNumber(ship->heading) + '|' + CanonicalNumber(ship->hull) + '|'
			+ CanonicalNumber(ship->shield) + '|' + CanonicalNumber(ship->energy) + '|'
			+ CanonicalNumber(ship->thrust) + '|' + (ship->alive ? "1" : "0") + '\n';
	}
	std::vector<const ProjectileFrameState *> sortedProjectiles;
	sortedProjectiles.reserve(projectiles.size());
	for(const RuntimeProjectile &projectile : projectiles)
		sortedProjectiles.push_back(&projectile.state);
	std::sort(sortedProjectiles.begin(), sortedProjectiles.end(),
		[](const ProjectileFrameState *left, const ProjectileFrameState *right)
	{
		return left->id < right->id;
	});
	for(const ProjectileFrameState *projectile : sortedProjectiles)
	{
		bytes += "P|" + std::to_string(projectile->id) + '|' + std::to_string(projectile->owner) + '|'
			+ projectile->weapon + '|' + CanonicalNumber(projectile->x) + '|'
			+ CanonicalNumber(projectile->y) + '|' + CanonicalNumber(projectile->heading) + '|'
			+ std::to_string(projectile->life) + '|' + (projectile->alive ? "1" : "0") + '\n';
	}
	return bytes;
}


bool NearEqual(double left, double right) noexcept
{
	return std::abs(left - right) <= 1.0e-9;
}


std::string NumberForDifference(double value)
{
	return CanonicalNumber(value);
}


void AddDifference(std::vector<TraceDifference> &differences, std::uint64_t frame,
	std::string field, std::string expected, std::string actual)
{
	if(differences.size() >= kMaxDifferences)
		return;
	TraceDifference difference;
	difference.frame = frame;
	difference.field = std::move(field);
	difference.expected = std::move(expected);
	difference.actual = std::move(actual);
	differences.push_back(std::move(difference));
}


} // namespace


double NormalizeHeading(double heading) noexcept
{
	if(!std::isfinite(heading))
		return 0.0;
	double normalized = std::fmod(heading, 360.0);
	if(normalized < 0.0)
		normalized += 360.0;
	if(normalized == 360.0)
		normalized = 0.0;
	return normalized;
}


void HeadingVector(double headingDegrees, double &dx, double &dy) noexcept
{
	const double heading = NormalizeHeading(headingDegrees);
	if(heading == 0.0)
	{
		dx = 0.0;
		dy = 1.0;
	}
	else if(heading == 90.0)
	{
		dx = 1.0;
		dy = 0.0;
	}
	else if(heading == 180.0)
	{
		dx = 0.0;
		dy = -1.0;
	}
	else if(heading == 270.0)
	{
		dx = -1.0;
		dy = 0.0;
	}
	else
	{
		const double radians = heading * kPi / 180.0;
		dx = std::sin(radians);
		dy = std::cos(radians);
	}
}


std::string TraceDifference::Describe() const
{
	std::ostringstream out;
	out << "frame " << frame << " field '" << field << "': expected " << expected
		<< ", actual " << actual;
	return out.str();
}


std::string TraceComparison::Report() const
{
	std::ostringstream out;
	out << "Trace comparison: " << frameCountA << " frame(s) vs " << frameCountB << " frame(s)\n";
	if(equal)
	{
		out << "RESULT: PLAYBACK_TRACES_IDENTICAL (process consistent across schema versions)\n";
		return out.str();
	}
	out << "RESULT: PLAYBACK_TRACES_DIVERGE at first divergence frame " << firstDivergenceFrame << '\n';
	for(const TraceDifference &difference : differences)
		out << "  - " << difference.Describe() << '\n';
	if(differences.size() >= kMaxDifferences)
		out << "  - further differences suppressed\n";
	return out.str();
}


bool ConsistencyReport::Consistent() const noexcept
{
	return readOk && playbackValid && checksumPresent && checksumMatch;
}


std::string ConsistencyReport::Report() const
{
	std::ostringstream out;
	out << "Read status: " << (readOk ? "OK" : "FAILED") << '\n';
	if(!issues.empty())
	{
		for(const BattleReplay::FieldIssue &issue : issues)
			out << issue.Format() << '\n';
	}
	out << "Recording checksum: recorded=" << BattleReplay::FormatChecksum(recordedChecksum)
		<< " recomputed=" << BattleReplay::FormatChecksum(recomputedChecksum) << '\n';
	out << "Checksum verification: "
		<< (!checksumPresent ? "ABSENT" : (checksumMatch ? "MATCH" : "MISMATCH")) << '\n';
	out << "Playback: " << frameCount << " frame(s), playback checksum="
		<< BattleReplay::FormatChecksum(playbackChecksum) << ", winner " << winner << '\n';
	if(trace.truncated)
		out << "Warning: playback truncated at the configured frame limit\n";
	if(Consistent())
		out << "RESULT: REPLAY_CONSISTENT (old recording plays with the same process)\n";
	else if(!readOk)
		out << "RESULT: REPLAY_NOT_PLAYABLE (read errors must be fixed at the reported fields)\n";
	else if(!checksumPresent)
		out << "RESULT: REPLAY_PLAYED_WITHOUT_RECORDED_CHECKSUM\n";
	else if(!checksumMatch)
		out << "RESULT: REPLAY_PROCESS_INCONSISTENT (checksum mismatch; fields were misread or the recording is altered)\n";
	else
		out << "RESULT: REPLAY_PLAYBACK_INVALID\n";
	return out.str();
}


PlaybackTrace Play(const BattleReplay::ReplayDocument &document, const PlayOptions &options)
{
	PlaybackTrace trace;
	trace.recordingChecksum = BattleReplay::ComputeRecordingChecksum(document);
	trace.winner = document.outcome.winner;

	std::vector<RuntimeShip> ships;
	ships.reserve(document.ships.size());
	std::unordered_map<int, std::size_t> shipPosition;
	shipPosition.reserve(document.ships.size() * 2 + 1);
	for(const BattleReplay::ShipRecord &record : document.ships)
	{
		RuntimeShip runtime;
		runtime.state.id = record.id;
		runtime.state.x = record.x;
		runtime.state.y = record.y;
		runtime.state.heading = NormalizeHeading(record.heading);
		runtime.state.hull = record.hull;
		runtime.state.shield = record.shield;
		runtime.state.energy = record.energy;
		runtime.state.thrust = 0.0;
		runtime.state.alive = true;
		shipPosition.emplace(record.id, ships.size());
		ships.push_back(std::move(runtime));
	}

	std::vector<RuntimeProjectile> projectiles;
	int nextProjectileId = 0;

	std::vector<const BattleReplay::ReplayEvent *> orderedEvents;
	orderedEvents.reserve(document.events.size());
	for(const BattleReplay::ReplayEvent &event : document.events)
		orderedEvents.push_back(&event);
	std::stable_sort(orderedEvents.begin(), orderedEvents.end(),
		[](const BattleReplay::ReplayEvent *left, const BattleReplay::ReplayEvent *right)
	{
		if(left->frame != right->frame)
			return left->frame < right->frame;
		return left->index < right->index;
	});

	std::uint64_t maxEventFrame = 0;
	for(const BattleReplay::ReplayEvent &event : document.events)
		maxEventFrame = std::max(maxEventFrame, event.frame);
	std::uint64_t frameCount = document.outcome.frames;
	if(maxEventFrame + 1 > frameCount)
		frameCount = maxEventFrame + 1;
	if(frameCount > options.maxFrames)
	{
		frameCount = options.maxFrames;
		trace.truncated = true;
	}

	std::uint64_t playbackHash = kFnvOffsetBasis;
	std::size_t eventPointer = 0;
	for(std::uint64_t frame = 0; frame < frameCount; ++frame)
	{
		while(eventPointer < orderedEvents.size() && orderedEvents[eventPointer]->frame == frame)
		{
			const BattleReplay::ReplayEvent &event = *orderedEvents[eventPointer];
			++eventPointer;
			const int primaryShipId = event.type == BattleReplay::EventType::Damage
				? event.targetId : event.shipId;
			auto shipIt = shipPosition.find(primaryShipId);
			auto targetIt = shipPosition.find(event.targetId);
			switch(event.type)
			{
			case BattleReplay::EventType::Spawn:
				if(shipIt != shipPosition.end())
					ships[shipIt->second].state.alive = true;
				break;
			case BattleReplay::EventType::Steer:
				if(shipIt != shipPosition.end())
				{
					ShipFrameState &ship = ships[shipIt->second].state;
					ship.heading = NormalizeHeading(event.heading);
					ship.thrust = std::max(0.0, std::min(1.0, event.thrust));
				}
				break;
			case BattleReplay::EventType::Fire:
				if(shipIt != shipPosition.end())
				{
					const ShipFrameState &ship = ships[shipIt->second].state;
					RuntimeProjectile projectile;
					projectile.state.id = ++nextProjectileId;
					projectile.state.owner = ship.id;
					projectile.state.weapon = event.weapon;
					projectile.state.x = ship.x;
					projectile.state.y = ship.y;
					projectile.state.heading = ship.heading;
					projectile.state.life = kProjectileLifetimeFrames;
					projectile.state.alive = true;
					projectiles.push_back(std::move(projectile));
				}
				break;
			case BattleReplay::EventType::Damage:
				if(targetIt != shipPosition.end())
				{
					ShipFrameState &target = ships[targetIt->second].state;
					const double absorbed = std::min(target.shield, event.amount);
					target.shield -= absorbed;
					target.hull = std::max(0.0, target.hull - (event.amount - absorbed));
				}
				break;
			case BattleReplay::EventType::Destroy:
				if(shipIt != shipPosition.end())
					ships[shipIt->second].state.alive = false;
				break;
			case BattleReplay::EventType::Unknown:
				break;
			}
		}
		// Events on later frames are left for subsequent iterations. Events
		// with a frame below the current one cannot occur because the loop
		// visits every frame and the sweep consumes exact matches.

		for(RuntimeShip &runtime : ships)
		{
			ShipFrameState &ship = runtime.state;
			if(!ship.alive || ship.thrust == 0.0)
				continue;
			double dx = 0.0;
			double dy = 0.0;
			HeadingVector(ship.heading, dx, dy);
			const double step = kShipSpeedPerFrame * ship.thrust;
			ship.x += step * dx;
			ship.y += step * dy;
		}
		for(RuntimeProjectile &runtime : projectiles)
		{
			ProjectileFrameState &projectile = runtime.state;
			if(!projectile.alive)
				continue;
			double dx = 0.0;
			double dy = 0.0;
			HeadingVector(projectile.heading, dx, dy);
			projectile.x += kProjectileSpeedPerFrame * dx;
			projectile.y += kProjectileSpeedPerFrame * dy;
			if(projectile.life > 0)
				--projectile.life;
			if(projectile.life == 0)
				projectile.alive = false;
		}

		if(options.snapshotFrames)
		{
			FrameState frameState;
			frameState.frame = frame;
			frameState.ships.reserve(ships.size());
			for(const RuntimeShip &runtime : ships)
				frameState.ships.push_back(runtime.state);
			std::sort(frameState.ships.begin(), frameState.ships.end(),
				[](const ShipFrameState &left, const ShipFrameState &right)
			{
				return left.id < right.id;
			});
			frameState.projectiles.reserve(projectiles.size());
			for(const RuntimeProjectile &runtime : projectiles)
				frameState.projectiles.push_back(runtime.state);
			std::sort(frameState.projectiles.begin(), frameState.projectiles.end(),
				[](const ProjectileFrameState &left, const ProjectileFrameState &right)
			{
				return left.id < right.id;
			});
			const std::string canonical = FrameCanonicalBytes(frame, ships, projectiles);
			frameState.hash = Fnv1a64(canonical);
			playbackHash = Fnv1a64(canonical, playbackHash);
			trace.frames.push_back(std::move(frameState));
		}
	}
	trace.frameCount = frameCount;
	trace.playbackChecksum = playbackHash;
	trace.valid = true;
	return trace;
}


ConsistencyReport Verify(const BattleReplay::ReadResult &read, const PlayOptions &options)
{
	ConsistencyReport report;
	report.readOk = read.ok();
	report.issues = read.issues;
	if(read.ok())
	{
		const BattleReplay::ReplayDocument &document = read.document;
		report.checksumPresent = document.outcome.hasChecksum;
		report.recordedChecksum = document.outcome.checksum;
		report.recomputedChecksum = BattleReplay::ComputeRecordingChecksum(document);
		report.checksumMatch = report.checksumPresent
			&& report.recordedChecksum == report.recomputedChecksum;
		report.trace = Play(document, options);
		report.playbackValid = report.trace.valid;
		report.frameCount = report.trace.frameCount;
		report.playbackChecksum = report.trace.playbackChecksum;
		report.winner = report.trace.winner;
	}
	return report;
}


TraceComparison CompareTraces(const PlaybackTrace &first, const PlaybackTrace &second)
{
	TraceComparison comparison;
	comparison.frameCountA = first.frameCount;
	comparison.frameCountB = second.frameCount;
	if(!first.valid || !second.valid)
	{
		comparison.hasDivergence = true;
		comparison.firstDivergenceFrame = 0;
		AddDifference(comparison.differences, 0, "$trace", "valid playback",
			first.valid && second.valid ? "valid" : "invalid playback trace");
		comparison.equal = false;
		return comparison;
	}
	if(first.frameCount != second.frameCount)
	{
		comparison.hasDivergence = true;
		comparison.firstDivergenceFrame = 0;
		AddDifference(comparison.differences, 0, "frames.length",
			std::to_string(first.frameCount), std::to_string(second.frameCount));
	}
	const std::size_t commonFrames = static_cast<std::size_t>(
		std::min({first.frameCount, second.frameCount,
			static_cast<std::uint64_t>(first.frames.size()),
			static_cast<std::uint64_t>(second.frames.size())}));
	for(std::size_t index = 0; index < commonFrames; ++index)
	{
		const FrameState &frameA = first.frames[index];
		const FrameState &frameB = second.frames[index];
		if(frameA.hash == frameB.hash)
			continue;
		if(!comparison.hasDivergence)
		{
			comparison.hasDivergence = true;
			comparison.firstDivergenceFrame = frameA.frame;
		}
		std::unordered_map<int, const ShipFrameState *> shipsB;
		shipsB.reserve(frameB.ships.size() * 2 + 1);
		for(const ShipFrameState &ship : frameB.ships)
			shipsB.emplace(ship.id, &ship);
		for(const ShipFrameState &shipA : frameA.ships)
		{
			auto it = shipsB.find(shipA.id);
			const std::string prefix = "ships[" + std::to_string(shipA.id) + "].";
			if(it == shipsB.end())
			{
				AddDifference(comparison.differences, frameA.frame, prefix + "present", "present", "missing");
				continue;
			}
			const ShipFrameState &shipB = *it->second;
			auto checkDouble = [&](const char *field, double valueA, double valueB)
			{
				if(!NearEqual(valueA, valueB))
					AddDifference(comparison.differences, frameA.frame, prefix + field,
						NumberForDifference(valueA), NumberForDifference(valueB));
			};
			checkDouble("x", shipA.x, shipB.x);
			checkDouble("y", shipA.y, shipB.y);
			checkDouble("heading", shipA.heading, shipB.heading);
			checkDouble("hull", shipA.hull, shipB.hull);
			checkDouble("shield", shipA.shield, shipB.shield);
			checkDouble("energy", shipA.energy, shipB.energy);
			checkDouble("thrust", shipA.thrust, shipB.thrust);
			if(shipA.alive != shipB.alive)
				AddDifference(comparison.differences, frameA.frame, prefix + "alive",
					shipA.alive ? "true" : "false", shipB.alive ? "true" : "false");
		}
		std::unordered_map<int, const ProjectileFrameState *> projectilesB;
		projectilesB.reserve(frameB.projectiles.size() * 2 + 1);
		for(const ProjectileFrameState &projectile : frameB.projectiles)
			projectilesB.emplace(projectile.id, &projectile);
		for(const ProjectileFrameState &projectileA : frameA.projectiles)
		{
			auto it = projectilesB.find(projectileA.id);
			const std::string prefix = "projectiles[" + std::to_string(projectileA.id) + "].";
			if(it == projectilesB.end())
			{
				AddDifference(comparison.differences, frameA.frame, prefix + "present", "present", "missing");
				continue;
			}
			const ProjectileFrameState &projectileB = *it->second;
			if(!NearEqual(projectileA.x, projectileB.x))
				AddDifference(comparison.differences, frameA.frame, prefix + "x",
					NumberForDifference(projectileA.x), NumberForDifference(projectileB.x));
			if(!NearEqual(projectileA.y, projectileB.y))
				AddDifference(comparison.differences, frameA.frame, prefix + "y",
					NumberForDifference(projectileA.y), NumberForDifference(projectileB.y));
			if(projectileA.life != projectileB.life)
				AddDifference(comparison.differences, frameA.frame, prefix + "life",
					std::to_string(projectileA.life), std::to_string(projectileB.life));
			if(projectileA.alive != projectileB.alive)
				AddDifference(comparison.differences, frameA.frame, prefix + "alive",
					projectileA.alive ? "true" : "false", projectileB.alive ? "true" : "false");
		}
		if(comparison.differences.size() >= kMaxDifferences)
			break;
	}
	comparison.equal = !comparison.hasDivergence;
	return comparison;
}


} // namespace ReplayPlayback
