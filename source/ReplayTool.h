/* ReplayTool.h

Headless command line entry point for the battle replay compatibility
workflow. Endless Sky's main() routes `--replay <path>` here before the
graphical engine starts; the same function is exercised by the unit tests
through an output stream.
*/

#pragma once

#include <ostream>
#include <string>


namespace ReplayTool {

// Loads and migrates replayPath, verifies its checksum and plays it back.
// When againstPath is non empty, the trace is also compared against that
// second recording (for example a re-exported schema 2 file of the same
// battle). Returns a process exit code:
//   0 - read, migration, checksum and optional trace comparison all pass
//   1 - unexpected internal failure
//   2 - the replay could not be read (field level diagnosis printed)
//   3 - the replay played but the process/checksum is inconsistent
//   4 - the optional comparison replay could not be read or diverged
int RunReplay(const std::string &replayPath, const std::string &againstPath, std::ostream &output);


}
