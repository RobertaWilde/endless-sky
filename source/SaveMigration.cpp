#include "SaveMigration.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif


using namespace std;

namespace SaveMigration {

namespace {

using Clock = chrono::steady_clock;

constexpr long long kMaximumCapValue = 2'000'000'000LL;
constexpr double kMaximumPlaytimeSeconds = 1.0e12;


double ElapsedMilliseconds(Clock::time_point start)
{
	return chrono::duration<double, milli>(Clock::now() - start).count();
}


Issue MakeIssue(Reason reason, string code, string message, size_t line = 0,
		string field = {}, uint64_t observed = 0)
{
	return Issue{reason, move(code), move(message), line, move(field), observed};
}


class RejectedMigration : public exception {
public:
	explicit RejectedMigration(Issue issue) : issue_(move(issue))
	{
	}

	const Issue &GetIssue() const noexcept
	{
		return issue_;
	}

	const char *what() const noexcept override
	{
		return issue_.message.c_str();
	}


private:
	Issue issue_;
};


[[noreturn]] void Reject(Issue issue)
{
	throw RejectedMigration(move(issue));
}


Result MakeFailure(Status status, Reason reason, string code, string message,
		double elapsed = 0.0, size_t inputBytes = 0)
{
	Result result;
	result.status = status;
	result.reason = reason;
	result.reasonCode = move(code);
	result.message = move(message);
	result.elapsedMilliseconds = elapsed;
	result.inputBytes = inputBytes;
	result.issues.push_back(MakeIssue(reason, result.reasonCode, result.message));
	return result;
}


bool IsSpaceByte(char value) noexcept
{
	return value == ' ' || value == '\t' || value == '\r';
}


bool IsEsNumber(string_view token)
{
	if(token.empty())
		return false;

	bool hasDecimalPoint = false;
	bool hasExponent = false;
	bool leading = true;
	for(char raw : token)
	{
		const unsigned char value = static_cast<unsigned char>(raw);
		if(leading)
		{
			leading = false;
			if(value == '-' || value == '+')
				continue;
		}
		if(value == '.')
		{
			if(hasDecimalPoint || hasExponent)
				return false;
			hasDecimalPoint = true;
		}
		else if(value == 'e' || value == 'E')
		{
			if(hasExponent)
				return false;
			hasExponent = true;
			leading = true;
		}
		else if(value < '0' || value > '9')
			return false;
	}
	return true;
}


bool ParseStrictUInt(string_view token, uint64_t &value)
{
	if(token.empty() || token.size() > 20)
		return false;

	uint64_t result = 0;
	for(char raw : token)
	{
		if(raw < '0' || raw > '9')
			return false;
		const uint64_t digit = static_cast<uint64_t>(raw - '0');
		if(result > UINT64_MAX / 10U)
			return false;
		result *= 10U;
		if(result > UINT64_MAX - digit)
			return false;
		result += digit;
	}
	value = result;
	return true;
}


bool ParseStrictInt64(const string &token, int64_t &value)
{
	if(token.empty() || token.size() > 22)
		return false;

	size_t index = 0;
	bool negative = false;
	if(token[0] == '+' || token[0] == '-')
	{
		negative = token[0] == '-';
		index = 1;
		if(token.size() == 1)
			return false;
	}

	uint64_t magnitude = 0;
	for(; index < token.size(); ++index)
	{
		if(token[index] < '0' || token[index] > '9')
			return false;
		const uint64_t digit = static_cast<uint64_t>(token[index] - '0');
		if(magnitude > static_cast<uint64_t>(INT64_MAX) / 10U)
			return false;
		magnitude *= 10U;
		if(magnitude > static_cast<uint64_t>(INT64_MAX) + static_cast<uint64_t>(negative ? 1 : 0) - digit)
			return false;
		magnitude += digit;
	}

	value = negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
	return true;
}


bool ParseBoundedDouble(const string &token, double &value)
{
	if(!IsEsNumber(token))
		return false;

	errno = 0;
	char *end = nullptr;
	const double parsed = strtod(token.c_str(), &end);
	if(end != token.c_str() + token.size() || errno == ERANGE || !isfinite(parsed))
		return false;
	value = parsed;
	return true;
}


string QuoteToken(const string &text)
{
	const bool hasSpace = text.empty()
		|| ranges::any_of(text, [](unsigned char value) { return isspace(value) != 0; });
	const bool hasDoubleQuote = text.find('"') != string::npos;
	const bool hasBacktick = text.find('`') != string::npos;

	if(hasDoubleQuote)
		return "`" + text + "`";
	if(hasSpace || hasBacktick)
		return "\"" + text + "\"";
	return text;
}


vector<string> TokenizeLine(string_view line, size_t start, const Limits &limits, size_t lineNumber)
{
	vector<string> tokens;
	size_t position = start;

	while(position < line.size())
	{
		while(position < line.size() && IsSpaceByte(line[position]))
			++position;
		if(position >= line.size() || line[position] == '#')
			break;

		char quote = 0;
		if(line[position] == '"' || line[position] == '`')
		{
			quote = line[position];
			++position;
		}

		const size_t tokenStart = position;
		size_t tokenLength = 0;
		if(quote != 0)
		{
			while(position < line.size() && line[position] != quote)
			{
				++position;
			}
			if(position >= line.size())
				Reject(MakeIssue(Reason::UnterminatedQuote, "SAVE_MIGRATION_UNTERMINATED_QUOTE",
					"Truncated quoted token on line " + to_string(lineNumber) + ".",
					lineNumber));
			if(position - tokenStart > limits.maxTokenBytes)
					Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_TOKEN_TOO_LARGE",
						"Token on line " + to_string(lineNumber) + " exceeds the bounded token size.",
						lineNumber));
			tokenLength = position - tokenStart;
			++position;
		}
		else
		{
			while(position < line.size() && line[position] > ' ')
			{
				++position;
			}
			if(position - tokenStart > limits.maxTokenBytes)
					Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_TOKEN_TOO_LARGE",
						"Token on line " + to_string(lineNumber) + " exceeds the bounded token size.",
						lineNumber));
			tokenLength = position - tokenStart;
		}

		if(tokens.size() >= limits.maxTokensPerLine)
			Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_TOO_MANY_TOKENS",
				"Line " + to_string(lineNumber) + " has more tokens than allowed.", lineNumber));
		tokens.emplace_back(line.data() + tokenStart, tokenLength);

		while(position < line.size() && IsSpaceByte(line[position]))
			++position;
		if(position < line.size() && line[position] == '#')
			break;
	}

	return tokens;
}


MigrationDocument ParseDocument(string_view input, const Limits &limits)
{
	if(input.empty())
		Reject(MakeIssue(Reason::EmptyInput, "SAVE_MIGRATION_EMPTY", "Save file is empty."));
	if(input.size() > limits.maxInputBytes)
		Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_INPUT_TOO_LARGE",
			"Save input exceeds the hard input byte limit.", 0, {}, input.size()));

	MigrationDocument document;
	vector<MigrationLine> &lines = document.MutableLines();
	vector<int> indentStack{-1};
	size_t lineNumber = 0;
	size_t nodeCount = 0;
	size_t position = 0;
	if(input.size() >= 3U
		&& static_cast<unsigned char>(input[0]) == 0xEFU
		&& static_cast<unsigned char>(input[1]) == 0xBBU
		&& static_cast<unsigned char>(input[2]) == 0xBFU)
	{
		position = 3;
	}

	while(position < input.size())
	{
		const size_t newline = input.find('\n', position);
		const bool hasNewline = newline != string_view::npos;
		const string_view line = hasNewline ? input.substr(position, newline - position)
			: input.substr(position);
		++lineNumber;

		if(lineNumber > limits.maxLines)
			Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_TOO_MANY_LINES",
				"Save has more lines than the configured hard limit.", lineNumber));
		if(line.size() > limits.maxLineBytes)
			Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_LINE_TOO_LARGE",
				"Line exceeds the configured hard line length.", lineNumber));

		for(char raw : line)
		{
			const unsigned char value = static_cast<unsigned char>(raw);
			if(value < 0x20 && value != '\t' && value != '\r')
				Reject(MakeIssue(Reason::InvalidSyntax, "SAVE_MIGRATION_CONTROL_CHARACTER",
					"Save contains an invalid control character on line " + to_string(lineNumber) + ".",
					lineNumber));
		}

		size_t indent = 0;
		size_t content = 0;
		while(content < line.size() && IsSpaceByte(line[content]))
		{
			++indent;
			++content;
		}

		if(content == line.size() || line[content] == '#')
		{
			lines.push_back(MigrationLine{MigrationLine::Kind::Text, lineNumber, indent,
				line, {}, false});
		}
		else
		{
			while(!indentStack.empty() && indentStack.back() >= static_cast<int>(indent))
				indentStack.pop_back();
			indentStack.push_back(static_cast<int>(indent));
			if(indentStack.size() > limits.maxDepth + 1U)
				Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_DEPTH_TOO_LARGE",
					"Save nesting exceeds the configured hard depth limit.", lineNumber));

			++nodeCount;
			if(nodeCount > limits.maxLines)
				Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_TOO_MANY_NODES",
					"Save has more nodes than the configured hard limit.", lineNumber));

			vector<string> tokens = TokenizeLine(line, content, limits, lineNumber);
			if(tokens.empty())
				Reject(MakeIssue(Reason::InvalidSyntax, "SAVE_MIGRATION_EMPTY_NODE",
					"Node on line " + to_string(lineNumber) + " has no tokens.", lineNumber));

			lines.push_back(MigrationLine{MigrationLine::Kind::Node, lineNumber, indent,
				line, move(tokens), false});
		}

		if(!hasNewline)
			break;
		position = newline + 1;
	}

	return document;
}


size_t DocumentMemoryBytes(const MigrationDocument &document, size_t inputBytes, size_t outputBytes)
{
	size_t total = sizeof(MigrationDocument) + inputBytes + outputBytes;
	for(const MigrationLine &line : document.Lines())
	{
		total += sizeof(MigrationLine);
		total += line.raw.size();
		total += line.tokens.capacity() * sizeof(string);
		for(const string &token : line.tokens)
			total += token.size() + sizeof(string) + 16U;
	}
	return total;
}


size_t CheckMemoryBudget(const MigrationDocument &document, size_t inputBytes, size_t outputBytes,
		const Limits &limits)
{
	const size_t used = DocumentMemoryBytes(document, inputBytes, outputBytes);
	if(used > limits.maxMemoryBytes)
		Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_MEMORY_LIMIT",
			"Migration accounted memory exceeds the hard cap.", 0, {}, used));
	return used;
}


bool IsNode(const MigrationLine &line) noexcept
{
	return line.kind == MigrationLine::Kind::Node && !line.tokens.empty();
}


size_t FindKey(const MigrationDocument &document, string_view key, bool rootOnly = false)
{
	const vector<MigrationLine> &lines = document.Lines();
	for(size_t index = 0; index < lines.size(); ++index)
	{
		const MigrationLine &line = lines[index];
		if(!IsNode(line) || line.tokens[0] != key)
			continue;
		if(rootOnly && line.indentChars != 0)
			continue;
		return index;
	}
	return string::npos;
}


void SetLineKey(MigrationDocument &document, size_t index, string key)
{
	MigrationLine &line = document.MutableLines().at(index);
	line.tokens[0] = move(key);
	line.modified = true;
}


MigrationLine MakeNode(vector<string> tokens, size_t indentChars)
{
	MigrationLine line;
	line.kind = MigrationLine::Kind::Node;
	line.indentChars = indentChars;
	line.tokens = move(tokens);
	line.modified = true;
	return line;
}


void RemoveKey(MigrationDocument &document, string_view key)
{
	vector<MigrationLine> &lines = document.MutableLines();
	for(auto it = lines.begin(); it != lines.end();)
	{
		if(IsNode(*it) && it->tokens[0] == key)
			it = lines.erase(it);
		else
			++it;
	}
}


struct DeclaredVersion {
	uint32_t version = 0;
	size_t line = 0;
};


DeclaredVersion FindDeclaredVersion(const MigrationDocument &document)
{
	optional<DeclaredVersion> result;
	const vector<MigrationLine> &lines = document.Lines();

	auto accept = [&](size_t index, string_view valueText, size_t tokenCount) {
		if(tokenCount != 2 && tokenCount != 4)
			Reject(MakeIssue(Reason::InvalidVersion, "SAVE_MIGRATION_MALFORMED_VERSION",
				"Version marker on line " + to_string(lines[index].lineNumber) + " has invalid tokens.",
				lines[index].lineNumber));
		uint64_t parsed = 0;
		if(!ParseStrictUInt(valueText, parsed))
			Reject(MakeIssue(Reason::InvalidVersion, "SAVE_MIGRATION_INVALID_VERSION",
				"Version marker on line " + to_string(lines[index].lineNumber)
					+ " is not a positive integer.", lines[index].lineNumber));
		if(parsed < kUnversionedLegacyVersion || parsed > kCurrentSchemaVersion)
		{
			const Reason reason = parsed > kCurrentSchemaVersion ? Reason::UnsupportedVersion
				: Reason::InvalidVersion;
			const string code = parsed > kCurrentSchemaVersion
				? "SAVE_MIGRATION_VERSION_UNSUPPORTED" : "SAVE_MIGRATION_INVALID_VERSION";
			Reject(MakeIssue(reason, code,
				"Declared save schema version " + to_string(parsed) + " is outside supported range 1.."
					+ to_string(kCurrentSchemaVersion) + ".",
				lines[index].lineNumber, kVersionKey, parsed));
		}

		if(result.has_value())
			Reject(MakeIssue(Reason::InvalidVersion, "SAVE_MIGRATION_DUPLICATE_VERSION",
				"Multiple save schema version markers were found.", lines[index].lineNumber));
		result = DeclaredVersion{static_cast<uint32_t>(parsed), index};
	};

	for(size_t index = 0; index < lines.size(); ++index)
	{
		const MigrationLine &line = lines[index];
		if(!IsNode(line))
			continue;
		const vector<string> &tokens = line.tokens;
		if(tokens[0] == kVersionKey && tokens.size() >= 2)
			accept(index, tokens[1], tokens.size());
		else if(tokens[0] == "save schema version" && tokens.size() >= 2)
			accept(index, tokens[1], tokens.size());
		else if(tokens.size() >= 4 && tokens[0] == "save" && tokens[1] == "schema"
			&& tokens[2] == "version")
			accept(index, tokens[3], tokens.size());
	}

	if(!result.has_value())
		return DeclaredVersion{kUnversionedLegacyVersion, string::npos};
	return *result;
}


void SetDeclaredVersion(MigrationDocument &document, uint32_t version)
{
	vector<MigrationLine> &lines = document.MutableLines();
	for(size_t index = 0; index < lines.size(); ++index)
	{
		MigrationLine &line = lines[index];
		if(IsNode(line) && line.tokens[0] == kVersionKey)
		{
			if(line.tokens.size() < 2)
				line.tokens.resize(2);
			line.tokens[1] = to_string(version);
			line.modified = true;
			return;
		}
	}

	lines.insert(lines.begin(), MakeNode({string(kVersionKey), to_string(version)}, 0));
}


void ValidateKnownValues(const MigrationDocument &document)
{
	for(const MigrationLine &line : document.Lines())
	{
		if(!IsNode(line) || line.tokens.size() < 2)
			continue;
		const string &key = line.tokens[0];
		const string &value = line.tokens[1];

		if(key == "playtime" || key == "idle time")
		{
			double seconds = 0.0;
			if(!ParseBoundedDouble(value, seconds) || seconds < 0.0 || seconds > kMaximumPlaytimeSeconds)
				Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_INVALID_TIME",
					"Field \"" + key + "\" on line " + to_string(line.lineNumber)
						+ " is not a finite non-negative duration.", line.lineNumber, key));
		}
		else if(key == "max escort count" || key == "max escort crew" || key == "admin cap"
			|| key == "escort count" || key == "escort crew" || key == "admin capacity")
		{
			int64_t parsed = 0;
			if(!ParseStrictInt64(value, parsed) || parsed < 0 || parsed > kMaximumCapValue)
				Reject(MakeIssue(Reason::FieldOutOfRange, "SAVE_MIGRATION_CAP_OUT_OF_RANGE",
					"Field \"" + key + "\" on line " + to_string(line.lineNumber)
						+ " must be an integer in [0, 2000000000].", line.lineNumber, key,
					static_cast<uint64_t>(parsed < 0 ? 0 : parsed)));
		}
		else if(key == "credits")
		{
			int64_t parsed = 0;
			if(!ParseStrictInt64(value, parsed))
				Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_INVALID_CREDITS",
					"Credits on line " + to_string(line.lineNumber) + " is not a valid int64 value.",
					line.lineNumber, key));
		}
		else if(key == "date" && line.tokens.size() >= 4)
		{
			int64_t day = 0, month = 0, year = 0;
			if(!ParseStrictInt64(line.tokens[1], day) || !ParseStrictInt64(line.tokens[2], month)
				|| !ParseStrictInt64(line.tokens[3], year) || day < 1 || day > 31 || month < 1
				|| month > 12 || year < 1 || year > 10000)
				Reject(MakeIssue(Reason::InvalidDate, "SAVE_MIGRATION_INVALID_DATE",
					"Date on line " + to_string(line.lineNumber) + " is outside the supported calendar range.",
					line.lineNumber, key));
		}
	}
}


size_t FindAccountCreditLine(const MigrationDocument &document, size_t accountIndex)
{
	const vector<MigrationLine> &lines = document.Lines();
	if(accountIndex == string::npos || !IsNode(lines[accountIndex]))
		return string::npos;
	const size_t accountIndent = lines[accountIndex].indentChars;
	for(size_t index = accountIndex + 1; index < lines.size(); ++index)
	{
		const MigrationLine &line = lines[index];
		if(IsNode(line) && line.indentChars <= accountIndent)
			break;
		if(IsNode(line) && line.tokens[0] == "credits")
			return index;
	}
	return string::npos;
}


struct SchemaFeatures {
	bool idleTime = false;
	bool currentCapacityFields = false;
	bool legacyCapacityFields = false;
	bool rootCredits = false;
	bool accountCredits = false;
};


SchemaFeatures CollectSchemaFeatures(const MigrationDocument &document)
{
	SchemaFeatures features;
	size_t accountIndex = string::npos;
	for(size_t index = 0; index < document.Lines().size(); ++index)
	{
		const MigrationLine &line = document.Lines()[index];
		if(!IsNode(line))
			continue;
		const string &key = line.tokens[0];
		if(key == "idle time")
			features.idleTime = true;
		else if(key == "max escort count" || key == "max escort crew" || key == "admin cap")
			features.currentCapacityFields = true;
		else if(key == "escort count" || key == "escort crew" || key == "admin capacity")
			features.legacyCapacityFields = true;
		else if(key == "credits" && line.indentChars == 0)
			features.rootCredits = true;
		else if(key == "account" && line.indentChars == 0)
			accountIndex = index;
	}
	features.accountCredits = FindAccountCreditLine(document, accountIndex) != string::npos;
	return features;
}


void ValidateVersionConsistency(const MigrationDocument &document, uint32_t version)
{
	const SchemaFeatures features = CollectSchemaFeatures(document);

	string contradiction;
	if(version <= 1U && (features.idleTime || features.currentCapacityFields || features.accountCredits))
		contradiction = "declared version 1 contains fields introduced by later schema versions";
	else if(version <= 2U && features.currentCapacityFields)
		contradiction = "declared version 2 contains capacity fields introduced in schema version 3";
	else if(version <= 3U && features.accountCredits)
		contradiction = "declared version 3 stores credits inside account, which is the schema 4 layout";
	else if(version >= 4U && (features.legacyCapacityFields || features.rootCredits))
		contradiction = "declared version 4 still contains pre-migration field layouts";

	if(!contradiction.empty())
		Reject(MakeIssue(Reason::VersionMismatch, "SAVE_MIGRATION_VERSION_MISMATCH",
			"Version marker is inconsistent with the save contents: " + contradiction + ".",
			0, kVersionKey, version));
}


void AddIdleTime(MigrationDocument &document)
{
	if(FindKey(document, "idle time") != string::npos)
		return;

	vector<MigrationLine> &lines = document.MutableLines();
	size_t anchor = FindKey(document, "playtime");
	size_t insertAt = lines.size();
	size_t indent = 0;
	if(anchor != string::npos)
	{
		insertAt = anchor + 1;
		indent = lines[anchor].indentChars;
	}
	lines.insert(lines.begin() + static_cast<ptrdiff_t>(insertAt),
		MakeNode({"idle time", "0"}, indent));
}


bool SameFieldValue(const MigrationLine &left, const MigrationLine &right)
{
	if(left.tokens.size() < 2 || right.tokens.size() < 2)
		return false;
	int64_t leftValue = 0;
	int64_t rightValue = 0;
	return ParseStrictInt64(left.tokens[1], leftValue)
		&& ParseStrictInt64(right.tokens[1], rightValue)
		&& leftValue == rightValue;
}


void RenameField(MigrationDocument &document, string_view oldKey, string_view newKey)
{
	size_t oldIndex = FindKey(document, oldKey);
	size_t newIndex = FindKey(document, newKey);
	if(oldIndex == string::npos)
		return;

	vector<MigrationLine> &lines = document.MutableLines();
	if(newIndex != string::npos)
	{
		if(!SameFieldValue(lines[oldIndex], lines[newIndex]))
			Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_CONFLICTING_FIELDS",
				"Both \"" + string(oldKey) + "\" and \"" + string(newKey)
					+ "\" exist with different values; refusing to choose a value.",
				lines[oldIndex].lineNumber, string(newKey)));
		lines.erase(lines.begin() + static_cast<ptrdiff_t>(oldIndex));
		return;
	}

	SetLineKey(document, oldIndex, string(newKey));
}


void MoveRootCreditsToAccount(MigrationDocument &document)
{
	vector<MigrationLine> &lines = document.MutableLines();
	size_t rootCredit = FindKey(document, "credits", true);
	if(rootCredit == string::npos)
		return;
	if(lines[rootCredit].tokens.size() < 2)
		Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_INVALID_CREDITS",
			"Root credits line is missing its value.", lines[rootCredit].lineNumber, "credits"));
	const string value = lines[rootCredit].tokens[1];

	size_t account = FindKey(document, "account", true);
	if(account == string::npos)
	{
		lines[rootCredit].tokens = {"account"};
		lines[rootCredit].modified = true;
		lines.insert(lines.begin() + static_cast<ptrdiff_t>(rootCredit + 1),
			MakeNode({"credits", value}, lines[rootCredit].indentChars + 1));
		return;
	}

	lines.erase(lines.begin() + static_cast<ptrdiff_t>(rootCredit));
	if(rootCredit < account)
		--account;
	account = FindKey(document, "account", true);
	size_t existingCredit = FindAccountCreditLine(document, account);
	if(existingCredit != string::npos)
	{
		if(lines[existingCredit].tokens.size() >= 2 && lines[existingCredit].tokens[1] == value)
			return;
		Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_CONFLICTING_CREDITS",
			"Root and account credits disagree; refusing to merge monetary values.",
			lines[existingCredit].lineNumber, "credits"));
	}

	size_t childIndent = lines[account].indentChars + 1;
	for(size_t index = account + 1; index < lines.size(); ++index)
	{
		if(IsNode(lines[index]) && lines[index].indentChars > lines[account].indentChars)
		{
			childIndent = lines[index].indentChars;
			break;
		}
		if(IsNode(lines[index]) && lines[index].indentChars <= lines[account].indentChars)
			break;
	}
	lines.insert(lines.begin() + static_cast<ptrdiff_t>(account + 1),
		MakeNode({"credits", value}, childIndent));
}


void MoveAccountCreditsToRoot(MigrationDocument &document)
{
	size_t account = FindKey(document, "account", true);
	if(account == string::npos)
		return;
	size_t credit = FindAccountCreditLine(document, account);
	if(credit == string::npos)
		return;
	if(document.Lines()[credit].tokens.size() < 2)
		Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_INVALID_CREDITS",
			"Account credits line is missing its value.", document.Lines()[credit].lineNumber, "credits"));
	const string value = document.Lines()[credit].tokens[1];

	size_t rootCredit = FindKey(document, "credits", true);
	if(rootCredit != string::npos)
	{
		const MigrationLine &root = document.Lines()[rootCredit];
		const MigrationLine &accountCredit = document.Lines()[credit];
		if(!SameFieldValue(root, accountCredit))
			Reject(MakeIssue(Reason::InvalidFieldValue, "SAVE_MIGRATION_CONFLICTING_CREDITS",
				"Root and account credits disagree during downgrade.", accountCredit.lineNumber, "credits"));
		document.MutableLines().erase(document.MutableLines().begin()
			+ static_cast<ptrdiff_t>(credit));
		return;
	}

	vector<MigrationLine> &lines = document.MutableLines();
	lines.erase(lines.begin() + static_cast<ptrdiff_t>(credit));
	if(credit < account)
		--account;

	bool hasRemainingChildren = false;
	for(size_t index = account + 1; index < lines.size(); ++index)
	{
		if(IsNode(lines[index]) && lines[index].indentChars <= lines[account].indentChars)
			break;
		if(IsNode(lines[index]))
		{
			hasRemainingChildren = true;
			break;
		}
	}

	if(!hasRemainingChildren)
	{
		lines[account].tokens = {"credits", value};
		lines[account].modified = true;
	}
	else
	{
		lines.insert(lines.begin() + static_cast<ptrdiff_t>(account),
			MakeNode({"credits", value}, lines[account].indentChars));
	}
}


class PathLockTable {
public:
	shared_ptr<mutex> Acquire(const filesystem::path &path)
	{
		error_code error;
		filesystem::path canonical = filesystem::absolute(path, error);
		string key = error ? path.string() : canonical.lexically_normal().string();

		lock_guard<mutex> guard(tableMutex);
		auto it = locks.find(key);
		if(it == locks.end())
		{
			auto lock = make_shared<mutex>();
			locks.emplace(move(key), lock);
			return lock;
		}
		return it->second;
	}


private:
	mutex tableMutex;
	unordered_map<string, shared_ptr<mutex>> locks;
};


PathLockTable &PathLocks()
{
	static PathLockTable table;
	return table;
}


string MakeTempPath(const filesystem::path &path)
{
	static atomic<uint64_t> counter{0};
	const uint64_t sequence = counter.fetch_add(1, memory_order_relaxed);
	const uint64_t threadValue = hash<thread::id>{}(this_thread::get_id());
	const uint64_t timeValue = static_cast<uint64_t>(
		chrono::steady_clock::now().time_since_epoch().count());

	ostringstream name;
	name << path.string() << ".migration-tmp-" << timeValue << '-' << threadValue << '-'
		<< sequence;
	return name.str();
}


FileResult IoFailureResult(const filesystem::path &path, Reason reason, string code, string message)
{
	FileResult result;
	result.path = path;
	result.status = Status::IoError;
	result.reason = reason;
	result.reasonCode = move(code);
	result.message = move(message);
	result.issues.push_back(MakeIssue(reason, result.reasonCode, result.message));
	return result;
}


#if defined(_WIN32)
bool AtomicReplaceWindows(const filesystem::path &temp, const filesystem::path &target, error_code &error)
{
	const BOOL succeeded = MoveFileExW(temp.wstring().c_str(), target.wstring().c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
	if(succeeded)
		return true;
	error = error_code(static_cast<int>(GetLastError()), system_category());
	return false;
}
#endif

}


bool Result::ok() const noexcept
{
	return status == Status::Ok || status == Status::AlreadyCurrent;
}


string Result::FailureReason() const
{
	if(ok())
		return {};
	string result = reasonCode;
	if(!message.empty())
	{
		result += ": ";
		result += message;
	}
	if(!issues.empty() && issues.front().line != 0)
	{
		result += " (line ";
		result += to_string(issues.front().line);
		result += ')';
	}
	return result;
}


const char *ReasonCode(Reason reason) noexcept
{
	switch(reason)
	{
	case Reason::None: return "SAVE_MIGRATION_OK";
	case Reason::EmptyInput: return "SAVE_MIGRATION_EMPTY";
	case Reason::LimitExceeded: return "SAVE_MIGRATION_LIMIT_EXCEEDED";
	case Reason::InvalidSyntax: return "SAVE_MIGRATION_INVALID_SYNTAX";
	case Reason::UnterminatedQuote: return "SAVE_MIGRATION_UNTERMINATED_QUOTE";
	case Reason::InvalidVersion: return "SAVE_MIGRATION_INVALID_VERSION";
	case Reason::UnsupportedVersion: return "SAVE_MIGRATION_UNSUPPORTED_VERSION";
	case Reason::VersionMismatch: return "SAVE_MIGRATION_VERSION_MISMATCH";
	case Reason::InvalidFieldValue: return "SAVE_MIGRATION_INVALID_FIELD_VALUE";
	case Reason::FieldOutOfRange: return "SAVE_MIGRATION_FIELD_OUT_OF_RANGE";
	case Reason::InvalidDate: return "SAVE_MIGRATION_INVALID_DATE";
	case Reason::IoFailure: return "SAVE_MIGRATION_IO_FAILURE";
	case Reason::InternalError: return "SAVE_MIGRATION_INTERNAL_ERROR";
	}
	return "SAVE_MIGRATION_UNKNOWN";
}


string DescribeResult(const Result &result)
{
	ostringstream output;
	output << ReasonCode(result.reason);
	if(result.ok())
	{
		output << " source=" << result.sourceVersion << " target=" << result.targetVersion
			<< " changed=" << (result.changed ? "yes" : "no")
			<< " bytes=" << result.outputBytes << " elapsed=" << result.elapsedMilliseconds << "ms";
		if(!result.appliedSteps.empty())
		{
			output << " steps=";
			for(size_t i = 0; i < result.appliedSteps.size(); ++i)
			{
				if(i)
					output << ',';
				output << result.appliedSteps[i];
			}
		}
	}
	else if(!result.message.empty())
	{
		output << ": " << result.message;
		if(!result.issues.empty())
		{
			const Issue &issue = result.issues.front();
			if(issue.line != 0)
				output << " [line " << issue.line << ']';
			if(!issue.field.empty())
				output << " [field=" << issue.field << ']';
		}
	}
	return output.str();
}


const vector<MigrationLine> &MigrationDocument::Lines() const noexcept
{
	return lines;
}


vector<MigrationLine> &MigrationDocument::MutableLines() noexcept
{
	return lines;
}


string MigrationDocument::Serialize() const
{
	string output;
	size_t estimated = 0;
	for(const MigrationLine &line : lines)
		estimated += line.raw.size() + line.tokens.size() * 8U;
	output.reserve(estimated);

	for(const MigrationLine &line : lines)
	{
		if(line.kind == MigrationLine::Kind::Text || !line.modified)
			output += line.raw;
		else
		{
			output.append(line.indentChars, '\t');
			for(size_t index = 0; index < line.tokens.size(); ++index)
			{
				if(index != 0)
					output.push_back(' ');
				output += QuoteToken(line.tokens[index]);
			}
		}
		output.push_back('\n');
	}
	return output;
}


size_t MigrationDocument::EstimatedBytes() const
{
	return DocumentMemoryBytes(*this, 0, 0);
}


MigrationRegistry::MigrationRegistry()
{
	RegisterStep(MigrationStep{
		"schema-1-to-2-idle-time", 1, 2,
		[](MigrationDocument &document) { AddIdleTime(document); },
		[](MigrationDocument &document) { RemoveKey(document, "idle time"); }
	});
	RegisterStep(MigrationStep{
		"schema-2-to-3-capacity-field-renames", 2, 3,
		[](MigrationDocument &document)
		{
			RenameField(document, "escort count", "max escort count");
			RenameField(document, "escort crew", "max escort crew");
			RenameField(document, "admin capacity", "admin cap");
		},
		[](MigrationDocument &document)
		{
			RenameField(document, "max escort count", "escort count");
			RenameField(document, "max escort crew", "escort crew");
			RenameField(document, "admin cap", "admin capacity");
		}
	});
	RegisterStep(MigrationStep{
		"schema-3-to-4-account-credits-layout", 3, 4,
		[](MigrationDocument &document) { MoveRootCreditsToAccount(document); },
		[](MigrationDocument &document) { MoveAccountCreditsToRoot(document); }
	});
}


void MigrationRegistry::RegisterStep(MigrationStep step)
{
	steps.push_back(move(step));
}


const vector<MigrationStep> &MigrationRegistry::Steps() const noexcept
{
	return steps;
}


Result MigrationRegistry::Migrate(string_view input, uint32_t targetVersion, const Limits &limits) const
{
	const Clock::time_point started = Clock::now();
	Result result;
	result.targetVersion = targetVersion;
	result.inputBytes = input.size();

	auto failFromIssue = [&](const Issue &issue) {
		result.status = issue.reason == Reason::IoFailure ? Status::IoError : Status::Rejected;
		result.reason = issue.reason;
		result.reasonCode = issue.code.empty() ? ReasonCode(issue.reason) : issue.code;
		result.message = issue.message;
		result.issues.push_back(issue);
		result.elapsedMilliseconds = ElapsedMilliseconds(started);
		return result;
	};

	try
	{
		if(targetVersion < kUnversionedLegacyVersion || targetVersion > kCurrentSchemaVersion)
			Reject(MakeIssue(Reason::UnsupportedVersion, "SAVE_MIGRATION_TARGET_UNSUPPORTED",
				"Requested target schema version " + to_string(targetVersion) + " is not supported."));
		if(input.size() > limits.maxInputBytes)
			Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_INPUT_TOO_LARGE",
				"Save input exceeds the hard input byte limit.", 0, {}, input.size()));

		MigrationDocument document = ParseDocument(input, limits);
		CheckMemoryBudget(document, input.size(), 0, limits);

		const DeclaredVersion declared = FindDeclaredVersion(document);
		const uint32_t sourceVersion = declared.version;
		result.sourceVersion = sourceVersion;

		ValidateKnownValues(document);
		ValidateVersionConsistency(document, sourceVersion);

		if(sourceVersion == targetVersion)
		{
			result.status = Status::AlreadyCurrent;
			result.changed = false;
			result.output = string(input);
			result.outputBytes = result.output.size();
			result.peakAccountedBytes = CheckMemoryBudget(document, input.size(),
				result.output.capacity(), limits);
			result.elapsedMilliseconds = ElapsedMilliseconds(started);
			return result;
		}

		vector<const MigrationStep *> path;
		if(sourceVersion < targetVersion)
		{
			for(uint32_t version = sourceVersion; version < targetVersion; ++version)
			{
				const MigrationStep *found = nullptr;
				for(const MigrationStep &step : steps)
					if(step.lowerVersion == version && step.upperVersion == version + 1U)
						found = &step;
				if(!found)
					Reject(MakeIssue(Reason::InternalError, "SAVE_MIGRATION_MISSING_PATH",
						"No upgrade step exists from schema " + to_string(version) + " to "
							+ to_string(version + 1U) + '.'));
				path.push_back(found);
			}
		}
		else
		{
			for(uint32_t version = sourceVersion; version > targetVersion; --version)
			{
				const MigrationStep *found = nullptr;
				for(const MigrationStep &step : steps)
					if(step.lowerVersion == version - 1U && step.upperVersion == version)
						found = &step;
				if(!found)
					Reject(MakeIssue(Reason::InternalError, "SAVE_MIGRATION_MISSING_PATH",
						"No downgrade step exists from schema " + to_string(version) + " to "
							+ to_string(version - 1U) + '.'));
				path.push_back(found);
			}
		}

		for(const MigrationStep *step : path)
		{
			if(sourceVersion < targetVersion)
			{
				if(step->upgrade)
					step->upgrade(document);
				SetDeclaredVersion(document, step->upperVersion);
				result.appliedSteps.push_back(step->id);
			}
			else
			{
				if(step->downgrade)
					step->downgrade(document);
				SetDeclaredVersion(document, step->lowerVersion);
				result.appliedSteps.push_back(step->id);
			}
		}

		ValidateKnownValues(document);
		ValidateVersionConsistency(document, targetVersion);

		string output = document.Serialize();
		if(output.size() > limits.maxOutputBytes)
			Reject(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_OUTPUT_TOO_LARGE",
				"Migrated output exceeds the hard output byte limit.", 0, {}, output.size()));

		result.peakAccountedBytes = CheckMemoryBudget(document, input.size(), output.capacity(), limits);
		result.status = Status::Ok;
		result.changed = true;
		result.output = move(output);
		result.outputBytes = result.output.size();
		result.elapsedMilliseconds = ElapsedMilliseconds(started);
		return result;
	}
	catch(const RejectedMigration &error)
	{
		return failFromIssue(error.GetIssue());
	}
	catch(const bad_alloc &)
	{
		return failFromIssue(MakeIssue(Reason::LimitExceeded, "SAVE_MIGRATION_ALLOCATION_LIMIT",
			"Migration hit the process allocation limit while respecting the bounded document policy."));
	}
	catch(const exception &error)
	{
		return failFromIssue(MakeIssue(Reason::InternalError, "SAVE_MIGRATION_EXCEPTION",
			string("Migration failed safely: ") + error.what()));
	}
	catch(...)
	{
		return failFromIssue(MakeIssue(Reason::InternalError, "SAVE_MIGRATION_UNKNOWN_EXCEPTION",
			"Migration failed with an unknown exception."));
	}
}


Result MigrationRegistry::Migrate(string_view input, const Limits &limits) const
{
	return Migrate(input, kCurrentSchemaVersion, limits);
}


const MigrationRegistry &DefaultRegistry()
{
	static const MigrationRegistry registry;
	return registry;
}


Result MigrateText(string_view input, const Limits &limits)
{
	return DefaultRegistry().Migrate(input, kCurrentSchemaVersion, limits);
}


Result MigrateText(string_view input, uint32_t targetVersion, const Limits &limits)
{
	return DefaultRegistry().Migrate(input, targetVersion, limits);
}


FileResult MigrateFile(const filesystem::path &path, const FileOptions &options)
{
	FileResult fileResult;
	fileResult.path = path;
	fileResult.targetVersion = options.targetVersion;

	shared_ptr<mutex> pathLock = PathLocks().Acquire(path);
	lock_guard<mutex> guard(*pathLock);

	error_code existsError;
	if(!filesystem::exists(path, existsError) || existsError)
		return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_FILE_NOT_FOUND",
			"Save file does not exist or cannot be accessed: " + path.string());

	string input;
	input.reserve(0);
	ifstream inputFile(path, ios::binary);
	if(!inputFile)
		return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_OPEN_READ_FAILED",
			"Unable to open save file for migration: " + path.string());

	array<char, 8192> buffer{};
	while(inputFile)
	{
		inputFile.read(buffer.data(), static_cast<streamsize>(buffer.size()));
		const streamsize readCount = inputFile.gcount();
		if(readCount > 0)
		{
			const size_t appended = static_cast<size_t>(readCount);
			if(input.size() + appended > options.limits.maxInputBytes)
			{
				FileResult tooLarge;
				static_cast<Result &>(tooLarge) = MakeFailure(Status::Rejected, Reason::LimitExceeded,
					"SAVE_MIGRATION_INPUT_TOO_LARGE", "Save input exceeds the hard input byte limit.",
					0.0, input.size());
				tooLarge.path = path;
				return tooLarge;
			}
			input.append(buffer.data(), appended);
		}
	}
	if(inputFile.bad())
		return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_READ_FAILED",
			"Unable to read the complete save file: " + path.string());

	Result migration = MigrateText(input, options.targetVersion, options.limits);
	static_cast<Result &>(fileResult) = move(migration);
	fileResult.path = path;

	if(!fileResult.ok())
		return fileResult;
	if(fileResult.status == Status::AlreadyCurrent)
	{
		fileResult.bytesWritten = fileResult.inputBytes;
		return fileResult;
	}

	const string tempPath = MakeTempPath(path);
	{
		ofstream tempFile(tempPath, ios::binary | ios::trunc);
		if(!tempFile)
			return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_OPEN_TEMP_FAILED",
				"Unable to create migration temporary file: " + tempPath);
		tempFile.write(fileResult.output.data(), static_cast<streamsize>(fileResult.output.size()));
		tempFile.flush();
		tempFile.close();
		if(!tempFile)
		{
			error_code removeError;
			filesystem::remove(tempPath, removeError);
			return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_WRITE_FAILED",
				"Unable to write the complete migrated save: " + path.string());
		}
	}

	if(options.makeBackup)
	{
		fileResult.backupPath = filesystem::path(path.string() + ".pre-migration.bak");
		ofstream backupFile(fileResult.backupPath, ios::binary | ios::trunc);
		if(!backupFile)
		{
			error_code removeError;
			filesystem::remove(tempPath, removeError);
			return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_BACKUP_FAILED",
				"Unable to create pre-migration backup: " + fileResult.backupPath.string());
		}
		backupFile.write(input.data(), static_cast<streamsize>(input.size()));
		backupFile.flush();
		backupFile.close();
		if(!backupFile)
		{
			error_code removeError;
			filesystem::remove(tempPath, removeError);
			return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_BACKUP_FAILED",
				"Unable to write the complete pre-migration backup.");
		}
	}

	error_code replaceError;
#if defined(_WIN32)
	if(!AtomicReplaceWindows(filesystem::path(tempPath), path, replaceError))
	{
		error_code removeError;
		filesystem::remove(tempPath, removeError);
		return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_REPLACE_FAILED",
			"Atomic save replacement failed: " + replaceError.message());
	}
#else
	filesystem::rename(tempPath, path, replaceError);
	if(replaceError)
	{
		error_code removeError;
		filesystem::remove(tempPath, removeError);
		return IoFailureResult(path, Reason::IoFailure, "SAVE_MIGRATION_REPLACE_FAILED",
			"Atomic save replacement failed: " + replaceError.message());
	}
#endif

	fileResult.bytesWritten = fileResult.outputBytes;
	return fileResult;
}

}
