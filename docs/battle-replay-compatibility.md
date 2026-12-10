# Battle Replay Compatibility

This document describes the versioned battle replay format, the migration
path for recordings made by the previous release, the deterministic
playback/consistency checks, and the field level diagnostics used when a
recording cannot be read.

The implementation is split into three dependency free C++20 modules:

- `source/BattleReplay.h`, `source/BattleReplay.cpp` — format parser,
  schema detection and migration, typed document model, bounded limits,
  field path diagnostics, canonical serialization and the recording
  checksum.
- `source/ReplayPlayback.h`, `source/ReplayPlayback.cpp` — deterministic
  fixed timestep player, per frame state traces and trace comparison.
- `source/ReplayTool.h`, `source/ReplayTool.cpp` — headless command used
  by `endless-sky --replay <path> [--replay-against <path>]` and by the
  unit tests.

The modules only use the C++ standard library, so they compile with the
project's strict flags (`-Wall -pedantic-errors -Wold-style-cast`, and
`-fno-rtti` for the test target).

## Problem statement

Tournament reviews depend on battle replay files recorded by the previous
release. The new release changed the replay schema (renamed header and ship
fields, restructured `position`, renamed event verbs and named arguments).
A strict reader for the new schema rejected every old recording at the
first unknown token, so the materials could not be opened at all and the
failure did not say which field was wrong.

The compatibility layer provides three guarantees:

1. Old schema 1 recordings are migrated to schema 2 and play back with the
   same process as a native schema 2 recording of the same battle.
2. Every legacy field is read into the normalized model with its original
   value and source location.
3. Any read failure returns a structured issue with the logical field
   path (for example `events[12].amount`), the 1 based source line and a
   stable machine readable code.

## File format

Replay files are UTF-8 text in the same line oriented, tab indented style
as Endless Sky data files. `#` starts a full line comment, blank lines are
ignored, tokens are separated by whitespace and double quoted strings may
contain spaces and the escapes `\"`, `\\`, `\n` and `\t`.

### Current schema (version 2)

```text
battle-replay
	schema 2
	seed 20261130
	frame-rate 60
	recorded-at "2026-11-30T21:14:00+08:00"
	arena "Sigma-17"
	ships
		ship 1 name "Aurora" faction "Republic"
			position x 1200 y 800
			heading 90
			hull 1000
			shield 500
			energy 200
	events
		event 0 spawn ship 1
		event 30 steer ship 1 heading 90 thrust 1
		event 60 fire ship 1 weapon "Pulse Cannon" weapon-index 0
		event 90 damage target 2 weapon "Pulse Cannon" amount 42
		event 120 destroy ship 2
	outcome
		winner 1
		frames 150
		checksum 0x156e261da9c707c1
```

### Legacy schema (version 1)

The previous release used `version 1`, spaced field names and positional
event arguments:

| Schema 1 (old) | Schema 2 (current) |
| --- | --- |
| `version 1` | `schema 2` |
| `"frames per second" <n>` | `frame-rate <n>` |
| `"recorded at" <text>` | `recorded-at <text>` |
| `ship <id> "<name>" "<faction>"` | `ship <id> name "<name>" faction "<faction>"` |
| `position <x> <y>` | `position x <x> y <y>` |
| `"hull points" <n>` | `hull <n>` |
| `"shield points" <n>` | `shield <n>` |
| `tick <f> spawn <id>` | `event <f> spawn ship <id>` |
| `tick <f> steer <id> <heading> <thrust>` | `event <f> steer ship <id> heading <h> thrust <t>` |
| `tick <f> shoot <id> "<weapon>" <index>` | `event <f> fire ship <id> weapon "<weapon>" weapon-index <i>` |
| `tick <f> hit <target> "<weapon>" <amount>` | `event <f> damage target <t> weapon "<w>" amount <a>` |
| `tick <f> destroy <id>` | `event <f> destroy ship <id>` |
| `outcome / ticks <n>` | `outcome / frames <n>` |

The migration is a registered tree transform with the step id
`replay-schema-v1-to-v2`. It preserves every original line number, so a
diagnostic produced after migration still points at the old recording's
line. Unknown fields and future schema additions are reported as warnings
with their field path instead of rejecting the file.

## Reading and field localization

`BattleReplay::ReadText` and `BattleReplay::ReadFile` return a
`ReadResult` containing the normalized `ReplayDocument`, all
`FieldIssue` diagnostics and the canonical schema 2 text.

Each `FieldIssue` carries:

- `codeName` — stable code such as `REPLAY_FIELD_TYPE`,
  `REPLAY_FIELD_OUT_OF_RANGE`, `REPLAY_FIELD_MISSING`,
  `REPLAY_UNKNOWN_SHIP`, `REPLAY_UNSUPPORTED_VERSION` or
  `REPLAY_UNTERMINATED_QUOTE`;
- `field` — logical path into the model, e.g. `header.seed`,
  `ships[2].hull`, `events[12].amount`, `outcome.checksum` or `$syntax`;
- `line` — 1 based source line (unchanged by migration);
- `expected` / `observed` / `token` — the constraint and offending value;
- `severity` — `Error` (rejects the replay) or `Warning` (keeps reading).

`ReadResult::Report()` renders the complete diagnosis, for example:

```text
[ERROR REPLAY_FIELD_TYPE] line 12 field 'ships[0].hull': resource value must be a finite number (expected number, observed 'full')
Summary: 1 error(s), 0 warning(s)
RESULT: REPLAY_READ_FAILED: [ERROR REPLAY_FIELD_TYPE] line 12 field 'ships[0].hull': ...
```

`ReadResult::FindIssueForField("events[12].amount")` and
`IssuesForField("events[")` support programmatic localization. Parsing is
bounded by `ReadLimits` (input bytes, line and token sizes, line count,
nesting depth, ship/event counts and diagnostic count) so truncated or
hostile recordings cannot drive unbounded allocation or recursion.

## Deterministic playback and process consistency

`ReplayPlayback::Play` interprets the normalized event stream on a fixed
frame grid:

- `spawn` activates a declared ship;
- `steer` sets the recorded heading (normalized to `[0, 360)`) and thrust;
- `fire` creates a projectile at the ship's position;
- `damage` applies shield absorption first and then hull damage;
- `destroy` marks the ship inactive;
- ships integrate at 8 units/frame and projectiles at 12 units/frame along
  the recorded heading. Cardinal headings (0/90/180/270) use exact unit
  vectors, so axis aligned tournament replays are bit reproducible.

Every frame snapshots sorted ship and projectile state and computes an
FNV-1a 64 frame hash; the running hash over all canonical frame bytes is
the playback checksum. `CompareTraces` compares two traces frame by frame
and field by field (double tolerance 1e-9) and reports the first
divergence frame plus paths such as `ships[2].hull`.

The recording checksum (`BattleReplay::ComputeRecordingChecksum`) is an
FNV-1a 64 hash over a version independent canonical encoding of the
normalized header, sorted ship snapshots, ordered events and outcome. The
old recorder embedded it in `outcome checksum`; the new reader recomputes
it from the migrated document. A match proves the legacy fields were read
and migrated without changing the battle process. The checked in paired
fixtures `tests/unit/data/replays/legacy-tournament-v1.txt` and
`current-tournament-v2.txt` describe the same battle and both carry
`0x156e261da9c707c1`; migrating and playing the legacy file produces a
frame trace byte identical to the native schema 2 file.

## Command line

```sh
# Migrate, diagnose, verify checksum and play one old recording.
endless-sky --replay tests/unit/data/replays/legacy-tournament-v1.txt

# Also compare the played trace against a current schema 2 export.
endless-sky \
  --replay tests/unit/data/replays/legacy-tournament-v1.txt \
  --replay-against tests/unit/data/replays/current-tournament-v2.txt
```

Exit codes: `0` compatible and consistent; `1` unexpected failure; `2` the
replay could not be read (field report printed); `3` played but checksum
or process inconsistent; `4` the comparison replay is unreadable or the
traces diverge.

## Tests

The Catch2 suite `tests/unit/src/test_battleReplay.cpp` is registered in
`tests/CMakeLists.txt` and covers:

- every legacy field and event argument after v1 -> v2 migration;
- canonical serialization and migration idempotency;
- identical traces and hand computed frame states for the paired
  tournament fixtures;
- checksum agreement with an independent FNV oracle constant;
- divergence localization to frame and `ships[2].hull`;
- a table of malformed recordings asserting exact field path, code and
  source line for empty input, missing/unsupported/invalid version, bad
  types, out of range values, missing fields, unknown events and ship
  references, duplicate ids and unterminated quotes;
- warnings for unknown forward compatible fields;
- size/depth/token limits and a hostile input fuzz set;
- file IO failures and temporary files;
- the `ReplayTool` command handler exit codes and report contents.

With Catch2 available through CMake/CPM the normal target builds and runs
it via `ctest` (the `unit` test target). In an environment without the
game's SDL dependencies the suite was also compiled directly against the
Catch2 v3 amalgamated header with the project flags:

```sh
g++ -std=c++20 -O1 -g -Wall -Wextra -Wpedantic -pedantic-errors \
    -Wold-style-cast -fno-rtti \
    -I tests/unit/include -I <catch2-include> \
    tests/unit/src/test_battleReplay.cpp \
    source/BattleReplay.cpp source/ReplayPlayback.cpp source/ReplayTool.cpp \
    catch_amalgamated.cpp -o /tmp/test_battle_replay -pthread
/tmp/test_battle_replay
# All tests passed (514 assertions in 9 test cases)
```

The same binary under `-fsanitize=address,undefined` reports no
diagnostics.
