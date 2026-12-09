/* test_hotbarSave.cpp

Acceptance suite for HotbarSave: position-preserving quick-bar slot
serialization, strict rejection of truncated/tampered/duplicate saves,
fixed memory bounds, cross-version migration, deterministic concurrent use
and the 1.1x performance budget against the ordered text representation.
*/

#include "es-test.hpp"

#include "../../../source/HotbarSave.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using HotbarSave::Error;
using HotbarSave::ErrorCategory;

// Wire framing constants (implementation detail of HotbarSave).
constexpr std::size_t kHeaderSize = 16;
constexpr std::size_t kChecksumSize = 4;

// Canonical regression layout: cell 0 empty, cell 1 "Laser", cell 2 empty,
// cell 3 "Laser" (duplicate item), cell 4 "Rocket", cell 5 empty. This is
// the exact byte vector produced by the reference wire format (57 bytes,
// CRC-32 in the final four bytes).
const std::vector<std::string> CANONICAL_SLOTS = {
	"", "Laser", "", "Laser", "Rocket", ""
};

const std::string CANONICAL_HEX =
	"45534842020006000300000025000000"
	"010700000001004c61736572"
	"010700000003004c61736572"
	"01080000000400526f636b6574"
	"038a2d8e";

std::string HexEncode(const std::string &bytes) {
	static const char digits[] = "0123456789abcdef";
	std::string out;
	out.reserve(bytes.size() * 2);
	for(unsigned char value : bytes) {
		out.push_back(digits[value >> 4]);
		out.push_back(digits[value & 0x0F]);
	}
	return out;
}

std::uint32_t TestCrc32(std::string_view data) {
	std::uint32_t crc = 0xFFFFFFFFU;
	for(unsigned char byte : data) {
		crc ^= byte;
		for(int bit = 0; bit < 8; ++bit)
			crc = (crc & 1U) ? (0xEDB88320U ^ (crc >> 1)) : (crc >> 1);
	}
	return ~crc;
}

void AppendCrc(std::string &blob) {
	const std::uint32_t crc = TestCrc32(std::string_view(blob));
	blob.push_back(static_cast<char>(crc & 0xFFU));
	blob.push_back(static_cast<char>((crc >> 8) & 0xFFU));
	blob.push_back(static_cast<char>((crc >> 16) & 0xFFU));
	blob.push_back(static_cast<char>((crc >> 24) & 0xFFU));
}

void AppendU32LE(std::string &blob, std::uint32_t value) {
	blob.push_back(static_cast<char>(value & 0xFFU));
	blob.push_back(static_cast<char>((value >> 8) & 0xFFU));
	blob.push_back(static_cast<char>((value >> 16) & 0xFFU));
	blob.push_back(static_cast<char>((value >> 24) & 0xFFU));
}

// Recomputes the trailing checksum after a deliberate payload mutation so
// that the targeted structural/semantic error (not checksum) is reached.
void FixChecksum(std::string &blob) {
	REQUIRE(blob.size() >= 4);
	blob.resize(blob.size() - 4);
	AppendCrc(blob);
}

// The pre-component "existing implementation" shape: a line-oriented text
// save with an explicit index prefix, built through streams and parsed with
// getline/stoul. It is the performance baseline for the 1.1x budget.
std::string LegacyTextEncode(const std::vector<std::string> &slots) {
	std::ostringstream output;
	for(std::size_t index = 0; index < slots.size(); ++index)
		output << index << ':' << slots[index] << '\n';
	return output.str();
}

std::vector<std::string> LegacyTextDecode(const std::string &text) {
	std::vector<std::string> slots;
	std::istringstream input(text);
	std::string line;
	while(std::getline(input, line)) {
		const std::size_t colon = line.find(':');
		if(colon == std::string::npos)
			continue;
		const std::size_t index = static_cast<std::size_t>(
			std::stoul(line.substr(0, colon)));
		if(index >= slots.size())
			slots.resize(index + 1);
		slots[index] = line.substr(colon + 1);
	}
	return slots;
}

double MedianMilliseconds(std::vector<double> samples) {
	std::sort(samples.begin(), samples.end());
	return samples[samples.size() / 2];
}

} // namespace

TEST_CASE("Hotbar slots survive an exact round trip", "[hotbarsave][roundtrip]") {
	std::string data;
	Error error = Error::NONE;

	SECTION("a hotbar with empty slots and duplicate items") {
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, data, &error));
		REQUIRE(error == Error::NONE);
		REQUIRE(data.size() > 20);
		REQUIRE(HexEncode(data) == CANONICAL_HEX);

		const HotbarSave::Result result = HotbarSave::Deserialize(data);
		REQUIRE(result.Ok());
		REQUIRE(result.error == Error::NONE);
		REQUIRE(result.errorOffset <= data.size());
		REQUIRE_FALSE(result.slots.empty());
		REQUIRE(result.slots == CANONICAL_SLOTS);
		REQUIRE(result.slots.size() == 6);
		REQUIRE(result.slots[1] == "Laser");
		REQUIRE(result.slots[3] == "Laser");
		REQUIRE(result.slots[4] == "Rocket");
	}

	SECTION("the original bug: a weapon in cell three stays in cell three") {
		const std::vector<std::string> weaponBar = {
			"", "", "Pulse Rifle", "", "", ""
		};
		std::string blob;
		REQUIRE(HotbarSave::Serialize(weaponBar, blob));
		const HotbarSave::Result result = HotbarSave::Deserialize(blob);
		REQUIRE(result.Ok());
		REQUIRE(result.slots.size() == weaponBar.size());
		REQUIRE(result.slots[2] == "Pulse Rifle");
		REQUIRE(result.slots[0].empty());
		REQUIRE(result.slots[1].empty());
		REQUIRE(result.slots[3].empty());
		REQUIRE(result.slots == weaponBar);
	}

	SECTION("an all-empty hotbar keeps every cell") {
		for(const std::size_t count : {std::size_t{1}, std::size_t{6}, std::size_t{HotbarSave::MAX_SLOTS}}) {
			const std::vector<std::string> emptyBar(count);
			std::string blob;
			REQUIRE(HotbarSave::Serialize(emptyBar, blob));
			const HotbarSave::Result result = HotbarSave::Deserialize(blob);
			REQUIRE(result.Ok());
			REQUIRE(result.slots.size() == count);
			for(const std::string &cell : result.slots)
				REQUIRE(cell.empty());
		}
	}

	SECTION("every supported index round trips with distinct and repeated items") {
		std::vector<std::string> full(HotbarSave::MAX_SLOTS);
		for(std::size_t index = 0; index < full.size(); ++index)
			full[index] = "Item-" + std::to_string(index % 7);
		full[0] = "First";
		full[63] = "Last";
		std::string blob;
		REQUIRE(HotbarSave::Serialize(full, blob));
		const HotbarSave::Result result = HotbarSave::Deserialize(blob);
		REQUIRE(result.Ok());
		REQUIRE(result.slots == full);
	}

	SECTION("an empty slot list is a valid empty save") {
		const std::vector<std::string> none;
		std::string blob;
		REQUIRE(HotbarSave::Serialize(none, blob));
		REQUIRE(blob.size() == kHeaderSize + kChecksumSize);
		REQUIRE(HotbarSave::Validate(blob));
		const HotbarSave::Result result = HotbarSave::Deserialize(blob);
		REQUIRE(result.Ok());
		REQUIRE(result.slots.empty());
	}

	SECTION("the vector output overload and Validate agree with Result") {
		std::string blob;
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, blob));
		std::vector<std::string> out;
		Error parseError = Error::INVALID_MAGIC;
		REQUIRE(HotbarSave::Deserialize(blob, out, &parseError));
		REQUIRE(parseError == Error::NONE);
		REQUIRE(out == CANONICAL_SLOTS);
		REQUIRE(HotbarSave::Validate(blob, &parseError));
		REQUIRE(parseError == Error::NONE);
	}

	SECTION("error names and categories are stable") {
		REQUIRE(std::string(HotbarSave::ErrorName(Error::NONE)) == "none");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::TRUNCATED)) == "truncated");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::INVALID_MAGIC)) == "invalid_magic");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::UNSUPPORTED_VERSION)) == "unsupported_version");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::INVALID_HEADER)) == "invalid_header");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::INVALID_RECORD)) == "invalid_record");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::DUPLICATE_FIELD)) == "duplicate_field");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::SLOT_OUT_OF_RANGE)) == "slot_out_of_range");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::SLOT_COUNT_MISMATCH)) == "slot_count_mismatch");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::CAPACITY_EXCEEDED)) == "capacity_exceeded");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::ITEM_TOO_LARGE)) == "item_too_large");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::CHECKSUM_MISMATCH)) == "checksum_mismatch");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::TRAILING_DATA)) == "trailing_data");
		REQUIRE(std::string(HotbarSave::ErrorName(Error::INVALID_TEXT)) == "invalid_text");
		REQUIRE(HotbarSave::CategoryOf(Error::NONE) == ErrorCategory::NONE);
		REQUIRE(HotbarSave::CategoryOf(Error::TRUNCATED) == ErrorCategory::BOUNDARY);
		REQUIRE(HotbarSave::CategoryOf(Error::TRAILING_DATA) == ErrorCategory::BOUNDARY);
		REQUIRE(HotbarSave::CategoryOf(Error::CHECKSUM_MISMATCH) == ErrorCategory::INTEGRITY);
		REQUIRE(HotbarSave::CategoryOf(Error::CAPACITY_EXCEEDED) == ErrorCategory::CAPACITY);
		REQUIRE(HotbarSave::CategoryOf(Error::ITEM_TOO_LARGE) == ErrorCategory::CAPACITY);
		REQUIRE(HotbarSave::CategoryOf(Error::INVALID_TEXT) == ErrorCategory::TEXT);
		REQUIRE(HotbarSave::CategoryOf(Error::DUPLICATE_FIELD) == ErrorCategory::SCHEMA);
		REQUIRE(HotbarSave::CategoryOf(Error::SLOT_OUT_OF_RANGE) == ErrorCategory::SCHEMA);
		REQUIRE(HotbarSave::CategoryOf(static_cast<Error>(99)) == ErrorCategory::SCHEMA);
		REQUIRE(std::string(HotbarSave::ErrorName(static_cast<Error>(99))) == "unknown");
	}
}

TEST_CASE("HotbarSave fills missing tail slots without shifting positions", "[hotbarsave][migration]") {
	const std::vector<std::string> saved = {
		"", "Laser", "", "Laser", "Rocket", "", ""
	};
	std::string data;
	REQUIRE(HotbarSave::Serialize(saved, data));

	HotbarSave::DecodeOptions options;
	options.expectedSlots = 8;
	const HotbarSave::Result result = HotbarSave::Deserialize(data, options);
	REQUIRE(result.Ok());
	REQUIRE(result.slots.size() == 8);
	REQUIRE(result.slots.back().empty());
	REQUIRE(result.slots[1] == "Laser");
	REQUIRE(result.slots[3] == "Laser");
	REQUIRE(result.slots[4] == "Rocket");
	for(std::size_t index = 0; index < result.slots.size(); ++index) {
		REQUIRE(result.slots[index] ==
			(index < saved.size() ? saved[index] : std::string()));
	}

	// Default options keep the declared seven-cell grid exactly.
	const HotbarSave::Result exact = HotbarSave::Deserialize(data);
	REQUIRE(exact.Ok());
	REQUIRE(exact.slots.size() == saved.size());
	REQUIRE(exact.slots == saved);
}

TEST_CASE("HotbarSave reads legacy ordered slot files", "[hotbarsave][migration]") {
	const std::vector<std::string> legacySlots = {
		"", "Laser", "", "Rocket", "Rocket", ""
	};
	HotbarSave::EncodeOptions legacyOptions;
	legacyOptions.version = HotbarSave::LEGACY_VERSION;

	std::string legacy;
	Error error = Error::NONE;
	REQUIRE(HotbarSave::Serialize(legacySlots, legacy, legacyOptions, &error));
	REQUIRE(error == Error::NONE);
	REQUIRE(legacy.size() > 16);
	REQUIRE(static_cast<unsigned char>(legacy[0]) == 'E');
	REQUIRE(static_cast<unsigned char>(legacy[4]) == HotbarSave::LEGACY_VERSION);

	const HotbarSave::Result migrated = HotbarSave::Deserialize(legacy);
	REQUIRE(migrated.Ok());
	REQUIRE(migrated.slots == legacySlots);
	REQUIRE(migrated.slots[1] == "Laser");
	REQUIRE(migrated.slots[3] == "Rocket");
	REQUIRE(migrated.slots[4] == "Rocket");

	// A legacy save can also be padded to a newer, larger bar.
	HotbarSave::DecodeOptions padded;
	padded.expectedSlots = 12;
	const HotbarSave::Result paddedResult = HotbarSave::Deserialize(legacy, padded);
	REQUIRE(paddedResult.Ok());
	REQUIRE(paddedResult.slots.size() == 12);
	REQUIRE(paddedResult.slots[5].empty());
	REQUIRE(paddedResult.slots[11].empty());

	// An unknown future version is rejected as a schema error at the version byte.
	std::string future = legacy;
	future[4] = 9;
	FixChecksum(future);
	const HotbarSave::Result rejected = HotbarSave::Deserialize(future);
	REQUIRE_FALSE(rejected.Ok());
	REQUIRE(rejected.error == Error::UNSUPPORTED_VERSION);
	REQUIRE(rejected.errorOffset == 4);
	REQUIRE(HotbarSave::CategoryOf(rejected.error) == ErrorCategory::SCHEMA);
}

TEST_CASE("HotbarSave rejects truncated bytes at every prefix", "[hotbarsave][corruption][bounds]") {
	const std::string blob = [&] {
		std::string value;
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, value));
		return value;
	}();
	REQUIRE(blob.size() == 57);

	for(std::size_t length = 0; length < blob.size(); ++length) {
		const std::string_view prefix(blob.data(), length);
		const HotbarSave::Result result = HotbarSave::Deserialize(prefix);
		REQUIRE_FALSE(result.Ok());
		REQUIRE(result.error == Error::TRUNCATED);
		REQUIRE(result.errorOffset <= length);
		REQUIRE(HotbarSave::Validate(prefix) == false);

		std::vector<std::string> out;
		Error vectorError = Error::NONE;
		REQUIRE_FALSE(HotbarSave::Deserialize(prefix, out, &vectorError));
		REQUIRE(vectorError == Error::TRUNCATED);
	}

	// Empty and one-byte inputs must never crash or read out of bounds.
	REQUIRE(HotbarSave::Deserialize(std::string_view()).error == Error::TRUNCATED);
	const char oneByte = 'E';
	REQUIRE(HotbarSave::Deserialize(std::string_view(&oneByte, 1)).error == Error::TRUNCATED);
}

TEST_CASE("HotbarSave rejects manually modified bytes", "[hotbarsave][corruption][integrity]") {
	const std::string original = [&] {
		std::string value;
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, value));
		return value;
	}();

	// Every single-byte flip must be rejected; the parser must never accept
	// a tampered save and must stay within the input bounds.
	for(std::size_t offset = 0; offset < original.size(); ++offset) {
		std::string mutated = original;
		mutated[offset] = static_cast<char>(static_cast<unsigned char>(mutated[offset]) ^ 0xFFU);
		const HotbarSave::Result result = HotbarSave::Deserialize(mutated);
		REQUIRE_FALSE(result.Ok());
		REQUIRE(result.error != Error::NONE);
		REQUIRE(result.errorOffset <= mutated.size());
	}

	// Flipping a checksum byte is reported as an integrity failure at the
	// CRC field, with the observable INTEGRITY category.
	for(std::size_t crcOffset = 53; crcOffset < 57; ++crcOffset) {
		std::string tampered = original;
		tampered[crcOffset] = static_cast<char>(static_cast<unsigned char>(tampered[crcOffset]) ^ 0x01U);
		const HotbarSave::Result result = HotbarSave::Deserialize(tampered);
		REQUIRE(result.error == Error::CHECKSUM_MISMATCH);
		REQUIRE(result.errorOffset == 53);
		REQUIRE(HotbarSave::CategoryOf(result.error) == ErrorCategory::INTEGRITY);
	}

	// A flipped magic byte is an invalid-magic schema error.
	std::string badMagic = original;
	badMagic[0] = 'X';
	const HotbarSave::Result magicResult = HotbarSave::Deserialize(badMagic);
	REQUIRE(magicResult.error == Error::INVALID_MAGIC);
	REQUIRE(magicResult.errorOffset == 0);
}

TEST_CASE("HotbarSave rejects duplicate slot fields", "[hotbarsave][schema]") {
	std::string blob;
	REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, blob));

	// Point the second "Laser" record (record 2 starts at offset 28; its
	// u16 index sits at offsets 33..34) at index 1, which already holds a
	// "Laser" record. Recompute the CRC so the duplicate check is reached.
	REQUIRE(blob[33] == '\x03');
	blob[33] = '\x01';
	FixChecksum(blob);
	const HotbarSave::Result duplicate = HotbarSave::Deserialize(blob);
	REQUIRE_FALSE(duplicate.Ok());
	REQUIRE(duplicate.error == Error::DUPLICATE_FIELD);
	REQUIRE(HotbarSave::CategoryOf(duplicate.error) == ErrorCategory::SCHEMA);

	// A header claiming more records than cells is also a duplicate/count
	// inconsistency and is rejected at the record-count field.
	std::string inflated;
	{
		std::string valid;
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, valid));
		inflated = valid;
	}
	// recordCount u32 lives at offset 8; 3 -> 7.
	inflated[8] = '\x07';
	FixChecksum(inflated);
	const HotbarSave::Result countResult = HotbarSave::Deserialize(inflated);
	REQUIRE(countResult.error == Error::DUPLICATE_FIELD);
	REQUIRE(countResult.errorOffset == 8);
}

TEST_CASE("HotbarSave rejects out-of-range and malformed fields", "[hotbarsave][schema][bounds]") {
	std::string blob;
	REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, blob));

	SECTION("an index beyond the declared slot count") {
		std::string badIndex = blob;
		badIndex[33] = static_cast<char>(HotbarSave::MAX_SLOTS);
		badIndex[34] = '\0';
		FixChecksum(badIndex);
		const HotbarSave::Result result = HotbarSave::Deserialize(badIndex);
		REQUIRE(result.error == Error::SLOT_OUT_OF_RANGE);
		REQUIRE(HotbarSave::CategoryOf(result.error) == ErrorCategory::SCHEMA);
	}

	SECTION("an unknown record tag") {
		std::string badTag = blob;
		badTag[16] = '\x02';
		FixChecksum(badTag);
		const HotbarSave::Result result = HotbarSave::Deserialize(badTag);
		REQUIRE(result.error == Error::INVALID_RECORD);
		REQUIRE(result.errorOffset == 16);
	}

	SECTION("a nonzero reserved flag byte") {
		std::string badFlags = blob;
		badFlags[5] = '\x01';
		FixChecksum(badFlags);
		const HotbarSave::Result result = HotbarSave::Deserialize(badFlags);
		REQUIRE(result.error == Error::INVALID_HEADER);
		REQUIRE(result.errorOffset == 5);
	}

	SECTION("trailing bytes after the declared container") {
		std::string trailing = blob;
		trailing.push_back('\x00');
		const HotbarSave::Result result = HotbarSave::Deserialize(trailing);
		REQUIRE(result.error == Error::TRAILING_DATA);
		REQUIRE(result.errorOffset == blob.size());
	}

	SECTION("a record length exceeding the payload") {
		std::string badLength = blob;
		// First record length u32 at offset 17; inflate its low byte.
		badLength[17] = static_cast<char>(0xFF);
		FixChecksum(badLength);
		const HotbarSave::Result result = HotbarSave::Deserialize(badLength);
		REQUIRE((result.error == Error::TRUNCATED || result.error == Error::INVALID_RECORD));
	}

	SECTION("an embedded NUL in an item is invalid text") {
		std::string withNul;
		{
			const std::string nulItem("Sword\0Edge", 10);
			const std::vector<std::string> nulSlots = {nulItem};
			REQUIRE_FALSE(HotbarSave::Serialize(nulSlots, withNul));
			REQUIRE(withNul.empty());
		}
		// Craft a valid container whose item bytes contain NUL.
		std::string crafted;
		crafted.append("ESHB", 4);
		crafted.push_back('\x02');
		crafted.push_back('\x00');
		crafted.push_back('\x01'); // slot count = 1 (u16 low)
		crafted.push_back('\x00');
		crafted.push_back('\x01'); // record count = 1
		crafted.push_back('\x00'); crafted.push_back('\x00'); crafted.push_back('\x00');
		const std::uint32_t payload = 7U + 6U; // record header 7 + "Sword\0" length... use 6 bytes
		crafted.push_back(static_cast<char>(payload & 0xFFU));
		crafted.push_back(static_cast<char>((payload >> 8) & 0xFFU));
		crafted.push_back(static_cast<char>((payload >> 16) & 0xFFU));
		crafted.push_back(static_cast<char>((payload >> 24) & 0xFFU));
		crafted.push_back('\x01'); // tag
		const std::uint32_t recordLength = 2U + 6U;
		crafted.push_back(static_cast<char>(recordLength & 0xFFU));
		crafted.push_back(static_cast<char>((recordLength >> 8) & 0xFFU));
		crafted.push_back(static_cast<char>((recordLength >> 16) & 0xFFU));
		crafted.push_back(static_cast<char>((recordLength >> 24) & 0xFFU));
		crafted.push_back('\x00'); // index 0
		crafted.push_back('\x00');
		crafted.append("Sword\0", 6);
		AppendCrc(crafted);
		const HotbarSave::Result result = HotbarSave::Deserialize(crafted);
		REQUIRE(result.error == Error::INVALID_TEXT);
		REQUIRE(HotbarSave::CategoryOf(result.error) == ErrorCategory::TEXT);
	}
}

TEST_CASE("HotbarSave enforces fixed capacity bounds", "[hotbarsave][bounds]") {
	SECTION("more than MAX_SLOTS on write") {
		std::vector<std::string> tooMany(HotbarSave::MAX_SLOTS + 1);
		std::string data;
		Error error = Error::NONE;
		REQUIRE_FALSE(HotbarSave::Serialize(tooMany, data, &error));
		REQUIRE(error == Error::CAPACITY_EXCEEDED);
		REQUIRE(data.empty());
	}

	SECTION("an item larger than MAX_ITEM_BYTES on write") {
		std::vector<std::string> tooLarge(1);
		tooLarge[0].assign(HotbarSave::MAX_ITEM_BYTES + 1U, 'x');
		std::string data;
		Error error = Error::NONE;
		REQUIRE_FALSE(HotbarSave::Serialize(tooLarge, data, &error));
		REQUIRE(error == Error::ITEM_TOO_LARGE);
	}

	SECTION("exactly MAX_ITEM_BYTES is accepted") {
		std::vector<std::string> exact(1);
		exact[0].assign(HotbarSave::MAX_ITEM_BYTES, 'y');
		std::string data;
		REQUIRE(HotbarSave::Serialize(exact, data));
		const HotbarSave::Result result = HotbarSave::Deserialize(data);
		REQUIRE(result.Ok());
		REQUIRE(result.slots[0].size() == HotbarSave::MAX_ITEM_BYTES);
	}

	SECTION("decode options cap the accepted grid") {
		std::string blob;
		REQUIRE(HotbarSave::Serialize(CANONICAL_SLOTS, blob));
		HotbarSave::DecodeOptions strict;
		strict.maxSlots = 3;
		const HotbarSave::Result result = HotbarSave::Deserialize(blob, strict);
		REQUIRE(result.error == Error::CAPACITY_EXCEEDED);
		REQUIRE(result.errorOffset == 6);

		HotbarSave::DecodeOptions impossible;
		impossible.expectedSlots = 64;
		impossible.maxSlots = 1;
		const HotbarSave::Result configured = HotbarSave::Deserialize(blob, impossible);
		REQUIRE(configured.error == Error::CAPACITY_EXCEEDED);
		REQUIRE(configured.errorOffset == 0);
	}

	SECTION("hostile count fields never drive unbounded allocation") {
		// Header with slotCount=65535, recordCount=0xFFFFFFFF and a huge
		// payload length, but only a handful of bytes present.
		std::string hostile;
		hostile.append("ESHB", 4);
		hostile.push_back('\x02');
		hostile.push_back('\x00');
		hostile.push_back('\xFF'); hostile.push_back('\xFF'); // slotCount
		hostile.push_back('\xFF'); hostile.push_back('\xFF'); hostile.push_back('\xFF'); hostile.push_back('\xFF'); // recordCount
		hostile.push_back('\xFF'); hostile.push_back('\xFF'); hostile.push_back('\xFF'); hostile.push_back('\x7F'); // payload ~2GB
		hostile.push_back('\x00'); hostile.push_back('\x00'); hostile.push_back('\x00'); hostile.push_back('\x00');
		const HotbarSave::Result result = HotbarSave::Deserialize(hostile);
		REQUIRE_FALSE(result.Ok());
		REQUIRE(result.slots.size() <= HotbarSave::MAX_SLOTS);
		REQUIRE(result.errorOffset <= hostile.size());

		// A structurally minimal header claiming 65 slots (beyond the fixed
		// cap) with a valid checksum is rejected at the slot-count field.
		std::string claimed;
		claimed.append("ESHB", 4);
		claimed.push_back('\x02');
		claimed.push_back('\x00');
		claimed.push_back(static_cast<char>(HotbarSave::MAX_SLOTS + 1U));
		claimed.push_back('\x00');
		AppendU32LE(claimed, 0); // record count
		AppendU32LE(claimed, 0); // payload
		AppendCrc(claimed);
		const HotbarSave::Result capped = HotbarSave::Deserialize(claimed);
		REQUIRE(capped.error == Error::CAPACITY_EXCEEDED);
		REQUIRE(capped.errorOffset == 6);
		REQUIRE(capped.slots.empty());
	}
}

TEST_CASE("HotbarSave is deterministic and safe under concurrent use", "[hotbarsave][concurrency]") {
	const std::vector<std::string> slots = CANONICAL_SLOTS;
	std::string reference;
	Error setupError = Error::NONE;
	REQUIRE(HotbarSave::Serialize(slots, reference, &setupError));
	REQUIRE(setupError == Error::NONE);

	unsigned threadCount = std::thread::hardware_concurrency();
	threadCount = std::max(2U, threadCount);
	threadCount = std::min(threadCount, 64U);

	std::atomic<bool> failed{false};
	std::atomic<unsigned long long> rounds{0};
	constexpr int kRoundsPerThread = 1000;

	auto worker = [&]() {
		for(int round = 0; round < kRoundsPerThread; ++round) {
			std::string blob;
			Error error = Error::NONE;
			if(!HotbarSave::Serialize(slots, blob, &error) || error != Error::NONE) {
				failed.store(true, std::memory_order_relaxed);
				return;
			}
			// Deterministic encoding: every thread must reproduce the exact
			// shared reference bytes, ruling out ordering drift.
			if(blob != reference) {
				failed.store(true, std::memory_order_relaxed);
				return;
			}
			const HotbarSave::Result result = HotbarSave::Deserialize(blob);
			if(!result.Ok() || result.slots != slots) {
				failed.store(true, std::memory_order_relaxed);
				return;
			}
			std::vector<std::string> out;
			if(!HotbarSave::Deserialize(blob, out, &error) || error != Error::NONE || out != slots) {
				failed.store(true, std::memory_order_relaxed);
				return;
			}
			rounds.fetch_add(1, std::memory_order_relaxed);
		}
	};

	std::vector<std::thread> threads;
	threads.reserve(threadCount);
	for(unsigned index = 0; index < threadCount; ++index)
		threads.emplace_back(worker);
	for(std::thread &thread : threads)
		thread.join();

	REQUIRE_FALSE(failed.load());
	REQUIRE(rounds.load() == static_cast<unsigned long long>(threadCount) * kRoundsPerThread);
}

TEST_CASE("HotbarSave is not slower than the ordered text representation", "[hotbarsave][performance]") {
	std::vector<std::string> slots = {
		"", "Laser Rifle Mk.III", "", "Plasma Cannon", "Rocket Pod",
		"", "Shield Booster", "Repair Drone", "Energy Cell", "Railgun",
		"", "Fuel Scoop"
	};
	constexpr int kRoundsPerBatch = 8000;
	constexpr int kBatches = 5;
	volatile std::size_t sink = 0;

	auto timeBinary = [&]() -> double {
		std::string blob;
		const auto start = std::chrono::steady_clock::now();
		for(int iteration = 0; iteration < kRoundsPerBatch; ++iteration) {
			REQUIRE(HotbarSave::Serialize(slots, blob));
			const HotbarSave::Result result = HotbarSave::Deserialize(blob);
			REQUIRE(result.Ok());
			sink += blob.size() + result.slots.size();
		}
		const auto end = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::milli>(end - start).count();
	};

	auto timeText = [&]() -> double {
		const auto start = std::chrono::steady_clock::now();
		for(int iteration = 0; iteration < kRoundsPerBatch; ++iteration) {
			const std::string encoded = LegacyTextEncode(slots);
			std::vector<std::string> decoded = LegacyTextDecode(encoded);
			REQUIRE(decoded == slots);
			sink += encoded.size() + decoded.size();
		}
		const auto end = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::milli>(end - start).count();
	};

	// Warm up both paths, then compare medians of several batches so scheduling
	// noise on a shared machine cannot flip the budget.
	timeBinary();
	timeText();
	std::vector<double> binarySamples;
	std::vector<double> textSamples;
	binarySamples.reserve(kBatches);
	textSamples.reserve(kBatches);
	for(int batch = 0; batch < kBatches; ++batch) {
		binarySamples.push_back(timeBinary());
		textSamples.push_back(timeText());
	}
	const double binaryTime = MedianMilliseconds(binarySamples);
	const double textTime = MedianMilliseconds(textSamples);

	INFO("binary_ms=" << binaryTime << " text_ms=" << textTime
		<< " ratio=" << (binaryTime / textTime) << " sink=" << sink);
	REQUIRE(sink > 0);
	REQUIRE(binaryTime <= textTime * 1.1);
}
