/* HotbarSave.h

Position-preserving serialization and strict validation for the player's
quick-bar (hotbar) slot layout.

The save system calls this component directly:

    HotbarSave::EncodeOptions options;                 // version 2, 4096 B/item
    std::string blob;
    HotbarSave::Error error = HotbarSave::Error::NONE;
    if(!HotbarSave::Serialize(hotbarSlots, blob, options, &error))
        return;                                        // inspect `error`
    SaveWriter.Write("hotbar", blob);                  // opaque bytes

    HotbarSave::DecodeOptions decode;                  // expectedSlots = 0
    HotbarSave::Result result = HotbarSave::Deserialize(blobView, decode);
    if(!result.Ok())
    {
        LogError("hotbar save rejected: "
            + std::string(HotbarSave::ErrorName(result.error))
            + " at offset " + std::to_string(result.errorOffset));
        return;                                        // keep defaults
    }
    hotbarSlots = std::move(result.slots);             // index == slot number

The wire format is a small, bounded binary container (all integers are little
endian):

    offset  size  field
    0       4     magic "ESHB"
    4       1     format version (1 = legacy positional records, 2 = indexed)
    5       1     flags, reserved and must be zero
    6       2     logical slot count (u16, <= MAX_SLOTS)
    8       4     record count (u32)
    12      4     payload byte length (u32)
    16      ...   records
    last 4  4     CRC-32/ISO-HDLC over every preceding byte

Version 2 records are: tag(1 = 0x01), length(u32 = 2 + item bytes),
slot index(u16), item bytes. Empty slots carry no record, so a weapon placed
in slot 3 keeps index 2 and can never collapse into slot 1.

Version 1 (legacy) records are positional: tag(1), length(u32), item bytes;
one record exists for every slot, including zero-length empty slots.

The parser is defensive: every read is bounds checked, counts are clamped to
the fixed capacity before any allocation, duplicate indices and corrupted
checksums are reported as distinct Error values with an observable offset.
All entry points are stateless apart from their arguments, so concurrent
save/load calls on independent objects are race free.
*/

#ifndef ENDLESS_SKY_HOTBAR_SAVE_H_
#define ENDLESS_SKY_HOTBAR_SAVE_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace HotbarSave {

// Wire format versions. CURRENT_VERSION is written by Serialize when no
// explicit EncodeOptions.version is supplied; LEGACY_VERSION is accepted by
// the parser for cross-version saves.
inline constexpr std::uint8_t CURRENT_VERSION = 2;
inline constexpr std::uint8_t LEGACY_VERSION = 1;

// Hard capacity limits. Any claimed count beyond these is rejected before the
// parser allocates slot storage, so peak memory is a fixed bound that does
// not grow with the number of slots declared by a (possibly hostile) file.
inline constexpr std::uint16_t MAX_SLOTS = 64;
inline constexpr std::uint32_t MAX_ITEM_BYTES = 4096;

// Machine-readable rejection reason. The numeric values are part of the
// component contract and must not be reordered.
enum class Error : int {
	NONE = 0,
	TRUNCATED = 1,
	INVALID_MAGIC = 2,
	UNSUPPORTED_VERSION = 3,
	INVALID_HEADER = 4,
	INVALID_RECORD = 5,
	DUPLICATE_FIELD = 6,
	SLOT_OUT_OF_RANGE = 7,
	SLOT_COUNT_MISMATCH = 8,
	CAPACITY_EXCEEDED = 9,
	ITEM_TOO_LARGE = 10,
	CHECKSUM_MISMATCH = 11,
	TRAILING_DATA = 12,
	INVALID_TEXT = 13
};

// Coarse, observer-friendly categories used by the save system to decide
// whether a file is recoverable (e.g. migration) or must be discarded.
enum class ErrorCategory : int {
	NONE = 0,
	BOUNDARY = 1,
	INTEGRITY = 2,
	SCHEMA = 3,
	CAPACITY = 4,
	TEXT = 5
};

// Per-call encoding parameters. Defaults describe the current format.
struct EncodeOptions {
	std::uint8_t version = CURRENT_VERSION;
	std::uint32_t maxItemBytes = MAX_ITEM_BYTES;
};

// Per-call decoding limits. expectedSlots optionally pads the returned
// vector with trailing empty slots (forward compatibility when a newer
// build has more quick-bar cells); maxSlots and maxItemBytes are hard caps
// and are additionally clamped to the component constants.
struct DecodeOptions {
	std::uint16_t expectedSlots = 0;
	std::uint16_t maxSlots = MAX_SLOTS;
	std::uint32_t maxItemBytes = MAX_ITEM_BYTES;
};

// Result of the allocating Deserialize overload. On failure `slots` contains
// the positions recovered before the rejection (if any), `error` is the
// category-specific code and `errorOffset` is the byte offset most closely
// associated with the problem (always <= the input size).
struct Result {
	std::vector<std::string> slots;
	Error error = Error::NONE;
	std::size_t errorOffset = 0;

	bool Ok() const noexcept {
		return error == Error::NONE;
	}

	explicit operator bool() const noexcept {
		return Ok();
	}
};

// Maps a concrete error to its coarse category. Unknown enumerators map to
// ErrorCategory::SCHEMA.
ErrorCategory CategoryOf(Error error) noexcept;

// Stable short identifier for an error, suitable for logs and telemetry
// (e.g. "checksum_mismatch"). Returns "unknown" for an out-of-range value.
const char *ErrorName(Error error) noexcept;

// Serializes `slots` (index 0 is the first quick-bar cell) into `out`.
// Returns true on success; on failure returns false, leaves `out` empty and
// writes the reason to *error when `error` is non-null. The three-argument
// overload uses default EncodeOptions.
bool Serialize(std::span<const std::string> slots, std::string &out,
	Error *error = nullptr);
bool Serialize(std::span<const std::string> slots, std::string &out,
	const EncodeOptions &options, Error *error = nullptr);

// Parses a complete hotbar blob. The one-argument overload uses default
// DecodeOptions. The vector overload replaces `out` with the recovered
// positions (existing contents are released) and returns Ok(); when `error`
// is non-null it receives the rejection code.
Result Deserialize(std::string_view data);
Result Deserialize(std::string_view data, const DecodeOptions &options);
bool Deserialize(std::string_view data, std::vector<std::string> &out,
	Error *error);
bool Deserialize(std::string_view data, std::vector<std::string> &out,
	const DecodeOptions &options, Error *error);

// Validates a blob without exposing the slot vector. Returns true iff the
// blob parses cleanly; *error receives the reason on failure.
bool Validate(std::string_view data, Error *error = nullptr);
bool Validate(std::string_view data, const DecodeOptions &options,
	Error *error = nullptr);

} // namespace HotbarSave

#endif
