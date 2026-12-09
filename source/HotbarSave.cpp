/* HotbarSave.cpp

See HotbarSave.h for the wire format and the contract this implementation
satisfies. The parser is a single bounded pass: it never indexes into the
input without a preceding bounds check, never allocates according to an
untrusted count before validating it against the fixed capacity, and keeps
all per-call state on the stack or in caller-owned objects. There are no
mutable global tables, which makes every entry point safe to call
concurrently from multiple threads on independent saves.
*/

#include "HotbarSave.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace HotbarSave {

namespace {

constexpr char MAGIC[4] = {'E', 'S', 'H', 'B'};
constexpr std::size_t MAGIC_SIZE = 4;
constexpr std::size_t HEADER_SIZE = 16;
constexpr std::size_t CHECKSUM_SIZE = 4;
constexpr std::uint8_t RECORD_TAG = 0x01;

// Builds the standard CRC-32/ISO-HDLC lookup table at compile time
// (polynomial 0xEDB88320, reflected), so no runtime initialization and
// no shared mutable state is involved.
constexpr std::uint32_t CrcTableEntry(std::uint32_t index) {
	std::uint32_t value = index;
	for(int bit = 0; bit < 8; ++bit)
		value = (value & 1U) ? (0xEDB88320U ^ (value >> 1)) : (value >> 1);
	return value;
}

template<std::size_t... Indices>
constexpr std::array<std::uint32_t, 256> MakeCrcTable(std::index_sequence<Indices...>) {
	return {CrcTableEntry(Indices)...};
}

constexpr std::array<std::uint32_t, 256> CRC_TABLE =
	MakeCrcTable(std::make_index_sequence<256>{});

std::uint32_t Crc32(std::string_view data) noexcept {
	std::uint32_t crc = 0xFFFFFFFFU;
	for(const unsigned char byte : data)
		crc = (crc >> 8) ^ CRC_TABLE[(crc ^ static_cast<std::uint32_t>(byte)) & 0xFFU];
	return ~crc;
}

void AppendU16(std::string &out, std::uint16_t value) {
	out.push_back(static_cast<char>(value & 0xFFU));
	out.push_back(static_cast<char>((value >> 8) & 0xFFU));
}

void AppendU32(std::string &out, std::uint32_t value) {
	out.push_back(static_cast<char>(value & 0xFFU));
	out.push_back(static_cast<char>((value >> 8) & 0xFFU));
	out.push_back(static_cast<char>((value >> 16) & 0xFFU));
	out.push_back(static_cast<char>((value >> 24) & 0xFFU));
}

std::uint16_t ReadU16(std::string_view data, std::size_t offset) {
	const auto first = static_cast<unsigned char>(data[offset]);
	const auto second = static_cast<unsigned char>(data[offset + 1]);
	return static_cast<std::uint16_t>(first | (static_cast<std::uint16_t>(second) << 8));
}

bool ReadU32(std::string_view data, std::size_t offset, std::uint32_t &value) {
	if(offset > data.size() || data.size() - offset < 4)
		return false;
	const auto byteAt = [&](std::size_t index) -> std::uint32_t {
		return static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + index]));
	};
	value = byteAt(0) | (byteAt(1) << 8) | (byteAt(2) << 16) | (byteAt(3) << 24);
	return true;
}

std::uint32_t EffectiveItemCap(std::uint32_t configured) noexcept {
	return std::min(configured, MAX_ITEM_BYTES);
}

std::uint16_t EffectiveSlotCap(std::uint16_t configured) noexcept {
	return std::min(configured, MAX_SLOTS);
}

bool SerializeImpl(std::span<const std::string> slots, std::string &out,
	const EncodeOptions &options, Error *error) {
	if(error != nullptr)
		*error = Error::NONE;
	out.clear();

	if(slots.size() > MAX_SLOTS) {
		if(error != nullptr)
			*error = Error::CAPACITY_EXCEEDED;
		return false;
	}
	if(options.version != CURRENT_VERSION && options.version != LEGACY_VERSION) {
		if(error != nullptr)
			*error = Error::UNSUPPORTED_VERSION;
		return false;
	}

	const std::uint32_t itemCap = EffectiveItemCap(options.maxItemBytes);
	const bool indexed = options.version == CURRENT_VERSION;

	// Validate every entry before emitting anything and total the payload so
	// the output buffer can be reserved once. The validation order (length
	// cap before content checks, slots in index order) is part of the
	// observable error contract.
	std::uint32_t recordCount = 0;
	std::uint32_t payloadSize = 0;
	for(const std::string &item : slots) {
		if(item.size() > itemCap) {
			if(error != nullptr)
				*error = Error::ITEM_TOO_LARGE;
			return false;
		}
		if(item.find('\0') != std::string::npos) {
			if(error != nullptr)
				*error = Error::INVALID_TEXT;
			return false;
		}
		const std::uint32_t length = static_cast<std::uint32_t>(item.size());
		if(indexed) {
			if(!item.empty()) {
				++recordCount;
				// tag(1) + length(4) + index(2) + payload
				payloadSize += 7U + length;
			}
		} else {
			// Legacy records are positional and keep one record per slot,
			// including zero-length empty slots.
			++recordCount;
			payloadSize += 5U + length;
		}
	}

	const std::size_t totalSize = HEADER_SIZE + CHECKSUM_SIZE + payloadSize;
	out.reserve(out.size() + totalSize);

	out.append(MAGIC, MAGIC_SIZE);
	out.push_back(static_cast<char>(options.version));
	out.push_back('\0'); // flags / reserved
	AppendU16(out, static_cast<std::uint16_t>(slots.size()));
	AppendU32(out, recordCount);
	AppendU32(out, payloadSize);

	if(indexed) {
		for(std::size_t index = 0; index < slots.size(); ++index) {
			const std::string &item = slots[index];
			if(item.empty())
				continue;
			out.push_back(static_cast<char>(RECORD_TAG));
			AppendU32(out, static_cast<std::uint32_t>(item.size()) + 2U);
			AppendU16(out, static_cast<std::uint16_t>(index));
			out.append(item);
		}
	} else {
		for(const std::string &item : slots) {
			out.push_back(static_cast<char>(RECORD_TAG));
			AppendU32(out, static_cast<std::uint32_t>(item.size()));
			out.append(item);
		}
	}

	AppendU32(out, Crc32(out));
	return true;
}

Result DeserializeImpl(std::string_view data, const DecodeOptions &options) {
	Result result;

	auto reject = [&](Error code, std::size_t offset) -> Result {
		return Result{std::move(result.slots), code, offset};
	};

	// A complete header is 16 bytes; shorter inputs are truncations.
	if(data.size() < HEADER_SIZE)
		return reject(Error::TRUNCATED, data.size());

	for(std::size_t index = 0; index < MAGIC_SIZE; ++index) {
		if(static_cast<unsigned char>(data[index]) != static_cast<unsigned char>(MAGIC[index]))
			return reject(Error::INVALID_MAGIC, index);
	}

	const std::uint8_t version = static_cast<std::uint8_t>(
		static_cast<unsigned char>(data[4]));
	if(version != CURRENT_VERSION && version != LEGACY_VERSION)
		return reject(Error::UNSUPPORTED_VERSION, 4);

	if(static_cast<unsigned char>(data[5]) != 0)
		return reject(Error::INVALID_HEADER, 5);

	const std::uint16_t slotCount = ReadU16(data, 6);
	std::uint32_t recordCount = 0;
	std::uint32_t payloadSize = 0;
	ReadU32(data, 8, recordCount);
	ReadU32(data, 12, payloadSize);

	// The declared container must be exactly the input: header + payload +
	// CRC. Any short read is truncation; any extra byte is trailing data.
	const std::size_t expectedTotal =
		static_cast<std::size_t>(payloadSize) + HEADER_SIZE + CHECKSUM_SIZE;
	if(data.size() < expectedTotal)
		return reject(Error::TRUNCATED, data.size());
	if(data.size() > expectedTotal)
		return reject(Error::TRAILING_DATA, expectedTotal);

	std::uint32_t storedCrc = 0;
	const std::size_t crcOffset = static_cast<std::size_t>(payloadSize) + HEADER_SIZE;
	ReadU32(data, crcOffset, storedCrc);
	if(Crc32(data.substr(0, crcOffset)) != storedCrc)
		return reject(Error::CHECKSUM_MISMATCH, crcOffset);

	const std::uint16_t maxSlots = EffectiveSlotCap(options.maxSlots);
	if(options.expectedSlots > maxSlots)
		return reject(Error::CAPACITY_EXCEEDED, 0);
	if(slotCount > maxSlots)
		return reject(Error::CAPACITY_EXCEEDED, 6);

	const bool indexed = version == CURRENT_VERSION;
	if(indexed) {
		// More records than declared cells means a duplicated/corrupt count.
		if(static_cast<std::uint32_t>(slotCount) < recordCount)
			return reject(Error::DUPLICATE_FIELD, 8);
	} else if(static_cast<std::uint32_t>(slotCount) != recordCount) {
		// Legacy files carry exactly one positional record per slot.
		return reject(Error::SLOT_COUNT_MISMATCH, 8);
	}

	const std::uint32_t itemCap = EffectiveItemCap(options.maxItemBytes);

	// Materialize the declared grid up front. Every header slot therefore
	// has a corresponding output cell, including entirely empty hotbars,
	// and expectedSlots can extend the tail for newer clients. The count is
	// already bounded to MAX_SLOTS, so this allocation is a fixed cap.
	const std::size_t gridSize =
		std::max<std::size_t>(slotCount, options.expectedSlots);
	result.slots.resize(gridSize);

	// One flag per supported cell; the 64-byte table is stack resident and
	// indexed only after the index has been range checked.
	std::array<bool, MAX_SLOTS> seen{};
	const std::size_t recordsEnd =
		static_cast<std::size_t>(payloadSize) + HEADER_SIZE;
	std::size_t cursor = HEADER_SIZE;

	for(std::uint64_t record = 0; record < recordCount; ++record) {
		if(recordsEnd - cursor < 5)
			return reject(Error::TRUNCATED, cursor);

		const unsigned char tag = static_cast<unsigned char>(data[cursor]);
		std::uint32_t recordLength = 0;
		ReadU32(data, cursor + 1, recordLength);
		const std::size_t afterLengthPrefix = cursor + 5;

		if(recordsEnd - afterLengthPrefix < static_cast<std::size_t>(recordLength))
			return reject(Error::TRUNCATED, afterLengthPrefix);
		if(tag != RECORD_TAG)
			return reject(Error::INVALID_RECORD, cursor);

		std::uint16_t index = 0;
		std::size_t itemLength = 0;
		std::size_t itemStart = afterLengthPrefix;

		if(indexed) {
			// Indexed record: tag(1) length(4) index(2) item.
			if(recordLength < 2)
				return reject(Error::INVALID_RECORD, cursor);
			index = ReadU16(data, afterLengthPrefix);
			itemLength = static_cast<std::size_t>(recordLength) - 2;
			itemStart = afterLengthPrefix + 2;
		} else {
			// Legacy record: the ordinal position is the slot index.
			index = static_cast<std::uint16_t>(record);
			itemLength = recordLength;
			itemStart = afterLengthPrefix;
		}

		if(index >= slotCount)
			return reject(Error::SLOT_OUT_OF_RANGE, afterLengthPrefix);
		if(itemLength > itemCap)
			return reject(Error::ITEM_TOO_LARGE, itemStart);
		if(seen[index])
			return reject(Error::DUPLICATE_FIELD, afterLengthPrefix);
		if(itemLength != 0 &&
			std::memchr(data.data() + itemStart, '\0', itemLength) != nullptr)
			return reject(Error::INVALID_TEXT, itemStart);

		result.slots[index].assign(data.data() + itemStart, itemLength);
		seen[index] = true;
		cursor = itemStart + itemLength;
	}

	// The records must consume exactly the declared payload.
	if(cursor != recordsEnd)
		return reject(Error::INVALID_RECORD, cursor);

	return result;
}

} // namespace

ErrorCategory CategoryOf(Error error) noexcept {
	switch(error) {
	case Error::NONE:
		return ErrorCategory::NONE;
	case Error::TRUNCATED:
	case Error::TRAILING_DATA:
		return ErrorCategory::BOUNDARY;
	case Error::CHECKSUM_MISMATCH:
		return ErrorCategory::INTEGRITY;
	case Error::CAPACITY_EXCEEDED:
	case Error::ITEM_TOO_LARGE:
		return ErrorCategory::CAPACITY;
	case Error::INVALID_TEXT:
		return ErrorCategory::TEXT;
	case Error::INVALID_MAGIC:
	case Error::UNSUPPORTED_VERSION:
	case Error::INVALID_HEADER:
	case Error::INVALID_RECORD:
	case Error::DUPLICATE_FIELD:
	case Error::SLOT_OUT_OF_RANGE:
	case Error::SLOT_COUNT_MISMATCH:
		return ErrorCategory::SCHEMA;
	}
	return ErrorCategory::SCHEMA;
}

const char *ErrorName(Error error) noexcept {
	switch(error) {
	case Error::NONE:
		return "none";
	case Error::TRUNCATED:
		return "truncated";
	case Error::INVALID_MAGIC:
		return "invalid_magic";
	case Error::UNSUPPORTED_VERSION:
		return "unsupported_version";
	case Error::INVALID_HEADER:
		return "invalid_header";
	case Error::INVALID_RECORD:
		return "invalid_record";
	case Error::DUPLICATE_FIELD:
		return "duplicate_field";
	case Error::SLOT_OUT_OF_RANGE:
		return "slot_out_of_range";
	case Error::SLOT_COUNT_MISMATCH:
		return "slot_count_mismatch";
	case Error::CAPACITY_EXCEEDED:
		return "capacity_exceeded";
	case Error::ITEM_TOO_LARGE:
		return "item_too_large";
	case Error::CHECKSUM_MISMATCH:
		return "checksum_mismatch";
	case Error::TRAILING_DATA:
		return "trailing_data";
	case Error::INVALID_TEXT:
		return "invalid_text";
	}
	return "unknown";
}

bool Serialize(std::span<const std::string> slots, std::string &out, Error *error) {
	return SerializeImpl(slots, out, EncodeOptions{}, error);
}

bool Serialize(std::span<const std::string> slots, std::string &out,
	const EncodeOptions &options, Error *error) {
	return SerializeImpl(slots, out, options, error);
}

Result Deserialize(std::string_view data) {
	return DeserializeImpl(data, DecodeOptions{});
}

Result Deserialize(std::string_view data, const DecodeOptions &options) {
	return DeserializeImpl(data, options);
}

bool Deserialize(std::string_view data, std::vector<std::string> &out, Error *error) {
	return Deserialize(data, out, DecodeOptions{}, error);
}

bool Deserialize(std::string_view data, std::vector<std::string> &out,
	const DecodeOptions &options, Error *error) {
	Result parsed = DeserializeImpl(data, options);
	out = std::move(parsed.slots);
	if(error != nullptr)
		*error = parsed.error;
	return parsed.Ok();
}

bool Validate(std::string_view data, Error *error) {
	return Validate(data, DecodeOptions{}, error);
}

bool Validate(std::string_view data, const DecodeOptions &options, Error *error) {
	const Result parsed = DeserializeImpl(data, options);
	if(error != nullptr)
		*error = parsed.error;
	return parsed.Ok();
}

} // namespace HotbarSave
