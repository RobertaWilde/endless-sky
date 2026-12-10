# Save Migration Component

`source/SaveMigration.h` and `source/SaveMigration.cpp` provide a dependency-free,
bounded version-migration component for Endless Sky save text. The save system calls
it from `PlayerInfo::Load` before constructing `DataFile`, and `PlayerInfo::Save`
writes the current schema marker with `save-schema-version <version>`.

The component is intentionally separate from gameplay loading. It returns a structured
`Result` or `FileResult` instead of throwing for malformed saves, and every rejection
contains a stable machine-readable code, human-readable message, optional line/field,
and the detected/observed value.

## Schema Paths

The built-in registry defines four schema versions and three adjacent, reversible
steps:

| Path | Transformation |
| --- | --- |
| `1 -> 2` | Add `idle time 0` after `playtime` when absent. |
| `2 -> 3` | Rename legacy capacity keys to `max escort count`, `max escort crew`, and `admin cap`; conflicting duplicate values are rejected. |
| `3 -> 4` | Move a root `credits` value into the `account` block, creating `account` when necessary. |
| `4 -> 1` | Apply the inverse operations in reverse order. |

An unmarked legacy save is interpreted as schema version 1. A requested jump such as
`1 -> 4` plans and applies the complete adjacent chain. Repeated migration of a valid
current document returns `Status::AlreadyCurrent`, does not rewrite the file, and is
idempotent. Explicit lower targets exercise the registered downgrade path.

The migration engine preserves all unknown lines and tokens. Unmodified lines are
emitted byte-for-byte; only modified nodes are canonicalized using the same quoting
rules as `DataWriter`.

## Calling It

```cpp
#include "SaveMigration.h"

using namespace SaveMigration;

// Migrate text in memory.
Result result = MigrateText(saveText);
if(!result.ok())
{
    Logger::Log(result.FailureReason(), Logger::Level::ERROR);
    // Keep the original save and show result.message to the player.
}
else
{
    DataFile migrated(result.output);
}

// Migrate and atomically publish a save file.
FileOptions options;
options.makeBackup = true;
FileResult fileResult = MigrateFile(savePath, options);
```

`PlayerInfo::Load` uses `MigrateFile` with the default current target. On rejection it
logs `FailureReason()` and throws `std::runtime_error`; `LoadPanel::LoadCallback`
catches that exception and shows an in-game dialog without replacing the original file.
Startup loading reports the same reason through the existing top-level error path and
error log.

Custom migration steps can be registered on a `MigrationRegistry` through
`RegisterStep`. The default registry returned by `DefaultRegistry()` is immutable after
construction and is safe for concurrent calls.

## Safety Limits

`Limits` makes the resource bound explicit:

| Limit | Default | Meaning |
| --- | --- | --- |
| `maxInputBytes` | 64 MiB | Maximum accepted save input. |
| `maxOutputBytes` | 128 MiB | Maximum serialized migration output. |
| `maxLineBytes` | 1 MiB | Maximum physical line length. |
| `maxTokenBytes` | 256 KiB | Maximum token length. |
| `maxTokensPerLine` | 4096 | Maximum tokens on one node line. |
| `maxLines` | 500000 | Maximum physical lines/nodes. |
| `maxDepth` | 128 | Maximum indentation stack depth. |
| `maxMemoryBytes` | 192 MiB | Accounted input, document, token, and output memory. |

Every migration uses a local budget. A limit violation returns
`Reason::LimitExceeded`; the component does not continue allocating or transform the
document. The hard caps are configurable for tests or constrained platforms.

Malformed input is classified rather than dereferenced or parsed with unchecked
indices. Representative stable codes include:

| Code | Condition |
| --- | --- |
| `SAVE_MIGRATION_EMPTY` | Empty or whitespace-only input. |
| `SAVE_MIGRATION_UNTERMINATED_QUOTE` | Truncated quoted token. |
| `SAVE_MIGRATION_CONTROL_CHARACTER` | Invalid control byte in save text. |
| `SAVE_MIGRATION_INVALID_VERSION` | Missing value, non-integer, zero, or duplicate marker. |
| `SAVE_MIGRATION_VERSION_UNSUPPORTED` | Declared version above the supported range. |
| `SAVE_MIGRATION_VERSION_MISMATCH` | Marker contradicts schema-specific field layout. |
| `SAVE_MIGRATION_INVALID_FIELD_VALUE` | Non-numeric or conflicting migrated field. |
| `SAVE_MIGRATION_FIELD_OUT_OF_RANGE` | Integer or duration outside the safe range. |
| `SAVE_MIGRATION_INVALID_DATE` | Impossible date values. |
| `SAVE_MIGRATION_MEMORY_LIMIT` / `SAVE_MIGRATION_INPUT_TOO_LARGE` | Resource cap reached. |
| `SAVE_MIGRATION_IO_FAILURE` | File read, temporary write, backup, or atomic replace failed. |

Version validation does not trust a forged marker alone: declared versions are also
checked against the presence of version-specific field layouts. Out-of-range markers
are rejected before migration planning.

## Atomicity and Concurrency

`MigrateText` uses only local state and the immutable default registry. `MigrateFile`
adds:

- A per-canonical-path mutex from a thread-safe path lock table, so concurrent attempts
  on the same save are serialized.
- A unique temporary file in the same directory as the destination.
- Complete migration and writing before publication.
- An optional `.pre-migration.bak` backup.
- Atomic `rename` on POSIX and `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` on Windows.
- Temporary-file cleanup on failure.

Therefore readers either see the previous complete save or the complete migrated
save; they never observe a partially migrated destination. Distinct save files use
distinct locks and temporary names.

## Complexity and Performance

Parsing, validation, feature detection, rule application, and serialization are
linear in the input size apart from a small fixed number of targeted key searches.
The component does not perform repeated full-file migration passes for a version jump;
the planned chain is applied to one bounded document.

On the development container, a approximately 6.3 MiB synthetic save with 20,000 ships
and roughly 260,000 lines was compared against the repository's existing
`DataFile` parse plus `DataWriter` round-trip. Five repeated runs gave migration /
existing-round-trip time ratios of approximately `0.98`, `1.03`, `1.03`, `1.04`, and
`0.99`; the optimized implementation stays below the required `1.2` factor in that
microbenchmark. Absolute timings vary with CPU, storage, and save composition.

## Verification

The repository unit test is `tests/unit/src/test_saveMigration.cpp` and is registered
in `tests/CMakeLists.txt`. With the project dependencies configured, run:

```sh
cmake --build build --target EndlessSkyTests
./build/tests/endless-sky-tests "[SaveMigration]"
```

The implementation was also checked directly with the project's strict C++ options:

```sh
g++ -std=c++20 -Wall -Wextra -Wpedantic -Wold-style-cast -Werror \
  -c source/SaveMigration.cpp -o /tmp/SaveMigration.o
```

The registered concurrency case exercises 1,000 distinct files and 1,000 concurrent
migrations of one shared path. Equivalent local stress runs completed with zero
failures under ThreadSanitizer and AddressSanitizer/UBSan. The migrated text was also
parsed by the real `DataFile` class, recovering the expected version, time, capacity,
and account-credit tokens.
