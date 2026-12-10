#include "ReplayTool.h"

#include "BattleReplay.h"
#include "ReplayPlayback.h"

#include <exception>
#include <iostream>
#include <string>


namespace ReplayTool {

namespace {

void PrintFinalStates(std::ostream &out, const BattleReplay::ReplayDocument &document,
	const ReplayPlayback::PlaybackTrace &trace)
{
	if(trace.frames.empty())
		return;
	const ReplayPlayback::FrameState &last = trace.frames.back();
	out << "Final state at frame " << last.frame << ":\n";
	for(const ReplayPlayback::ShipFrameState &state : last.ships)
	{
		std::string name;
		std::string faction;
		for(const BattleReplay::ShipRecord &record : document.ships)
		{
			if(record.id == state.id)
			{
				name = record.name;
				faction = record.faction;
				break;
			}
		}
		out << "  ship " << state.id;
		if(!name.empty())
			out << ' ' << name;
		if(!faction.empty())
			out << " (" << faction << ')';
		out << ": pos=(" << state.x << ", " << state.y << ") heading=" << state.heading
			<< " hull=" << state.hull << " shield=" << state.shield
			<< " energy=" << state.energy << " alive=" << (state.alive ? "yes" : "no") << '\n';
	}
	std::size_t activeProjectiles = 0;
	for(const ReplayPlayback::ProjectileFrameState &projectile : last.projectiles)
		if(projectile.alive)
			++activeProjectiles;
	out << "Active projectiles: " << activeProjectiles << '\n';
}


int RunOne(const std::string &replayPath, std::ostream &out,
	BattleReplay::ReadResult &readResult, ReplayPlayback::ConsistencyReport &report)
{
	readResult = BattleReplay::ReadFile(replayPath);
	out << readResult.Report();
	if(!readResult.ok())
	{
		out << "The replay was rejected. Fix the field reported above (field path and line)\n"
			<< "and re-record or re-export the tournament material.\n";
		return 2;
	}
	report = ReplayPlayback::Verify(readResult);
	out << '\n' << report.Report();
	PrintFinalStates(out, readResult.document, report.trace);
	if(!report.Consistent())
		return 3;
	return 0;
}


} // namespace


int RunReplay(const std::string &replayPath, const std::string &againstPath, std::ostream &output)
{
	try
	{
		output << "=== Endless Sky battle replay compatibility check ===\n";
		output << "Replay: " << replayPath << '\n';

		BattleReplay::ReadResult primaryRead;
		ReplayPlayback::ConsistencyReport primaryReport;
		const int primaryExit = RunOne(replayPath, output, primaryRead, primaryReport);
		if(primaryExit != 0)
			return primaryExit;

		if(!againstPath.empty())
		{
			output << "\n--- Cross version trace comparison ---\n";
			output << "Comparison replay: " << againstPath << '\n';
			BattleReplay::ReadResult againstRead = BattleReplay::ReadFile(againstPath);
			output << againstRead.Report();
			if(!againstRead.ok())
			{
				output << "The comparison replay could not be read at the reported field.\n";
				return 4;
			}
			ReplayPlayback::PlaybackTrace primaryTrace = primaryReport.trace;
			ReplayPlayback::PlaybackTrace againstTrace = ReplayPlayback::Play(againstRead.document);
			const ReplayPlayback::TraceComparison comparison =
				ReplayPlayback::CompareTraces(primaryTrace, againstTrace);
			output << '\n' << comparison.Report();
			if(!comparison.equal)
				return 4;
		}

		output << "\nCompatibility result: the recording is readable by the current version,\n"
			<< "its legacy fields were migrated and the played process matches the recorded checksum.\n";
		return 0;
	}
	catch(const std::exception &error)
	{
		output << "FATAL: replay verification failed with an unexpected error: " << error.what() << '\n';
		return 1;
	}
}


} // namespace ReplayTool
