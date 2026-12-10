#include "BattleReplay.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_map>
#include <utility>


namespace BattleReplay {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;


std::uint64_t Fnv1a64(std::string_view bytes, std::uint64_t hash = kFnvOffsetBasis) noexcept
{
	for(char byte : bytes)
	{
		hash ^= static_cast<unsigned char>(byte);
		hash *= kFnvPrime;
	}
	return hash;
}


bool IsDecimalDigit(char ch) noexcept
{
	return ch >= '0' && ch <= '9';
}


// Strict unsigned decimal integer. Unlike std::stoull this never accepts
// leading whitespace, signs other than an explicit '+', or trailing junk.
bool ParseUnsignedDecimal(std::string_view text, std::uint64_t &out) noexcept
{
	if(text.empty())
		return false;
	std::size_t index = 0;
	if(text[index] == '+')
		++index;
	if(index == text.size() || !IsDecimalDigit(text[index]))
		return false;
	std::uint64_t value = 0;
	for(; index < text.size(); ++index)
	{
		const char ch = text[index];
		if(!IsDecimalDigit(ch))
			return false;
		const unsigned digit = static_cast<unsigned>(ch - '0');
		if(value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10ULL)
			return false;
		value = value * 10ULL + digit;
	}
	out = value;
	return true;
}


bool ParseChecksumToken(const std::string &token, std::uint64_t &out) noexcept
{
	if(token.rfind("0x", 0) == 0 || token.rfind("0X", 0) == 0)
	{
		const std::string digits = token.substr(2);
		if(digits.empty() || digits.size() > 16)
			return false;
		std::uint64_t value = 0;
		for(char ch : digits)
		{
			unsigned digit = 0;
			if(ch >= '0' && ch <= '9')
				digit = static_cast<unsigned>(ch - '0');
			else if(ch >= 'a' && ch <= 'f')
				digit = static_cast<unsigned>(ch - 'a' + 10);
			else if(ch >= 'A' && ch <= 'F')
				digit = static_cast<unsigned>(ch - 'A' + 10);
			else
				return false;
			value = (value << 4) | digit;
		}
		out = value;
		return true;
	}
	return ParseUnsignedDecimal(token, out);
}


// Strict C locale floating point parser with the same grammar accepted by
// the replay text format (optional sign, decimal fraction, optional exponent).
bool ParseStrictDouble(std::string_view text, double &out) noexcept
{
	if(text.empty())
		return false;
	std::size_t index = 0;
	if(text[index] == '+' || text[index] == '-')
		++index;
	bool hasDigit = false;
	while(index < text.size() && IsDecimalDigit(text[index]))
	{
		hasDigit = true;
		++index;
	}
	if(index < text.size() && text[index] == '.')
	{
		++index;
		while(index < text.size() && IsDecimalDigit(text[index]))
		{
			hasDigit = true;
			++index;
		}
	}
	if(!hasDigit)
		return false;
	if(index < text.size() && (text[index] == 'e' || text[index] == 'E'))
	{
		++index;
		if(index < text.size() && (text[index] == '+' || text[index] == '-'))
			++index;
		if(index == text.size() || !IsDecimalDigit(text[index]))
			return false;
		while(index < text.size() && IsDecimalDigit(text[index]))
			++index;
	}
	auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
	return ec == std::errc() && ptr == text.data() + text.size();
}


std::string FormatNumber(double value)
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


std::string EscapeQuoted(std::string_view value)
{
	std::string escaped;
	escaped.reserve(value.size() + 2);
	for(char ch : value)
	{
		if(ch == '"' || ch == '\\')
		{
			escaped.push_back('\\');
			escaped.push_back(ch);
		}
		else if(ch == '\n')
		{
			escaped.push_back('\\');
			escaped.push_back('n');
		}
		else if(ch == '\t')
		{
			escaped.push_back('\\');
			escaped.push_back('t');
		}
		else
			escaped.push_back(ch);
	}
	return escaped;
}


std::string Quote(std::string_view value)
{
	return "\"" + EscapeQuoted(value) + "\"";
}


struct RawLine {
	std::size_t number = 0;
	std::size_t indent = 0;
	std::vector<std::string> tokens;
	bool comment = false;
	bool blank = false;
};


struct ParseNode {
	std::string key;
	std::vector<std::string> args;
	std::size_t line = 0;
	std::vector<ParseNode> children;
};


struct LoadContext {
	const ReadLimits &limits;
	std::vector<FieldIssue> issues;
	bool tooManyIssues = false;

	explicit LoadContext(const ReadLimits &limits_) : limits(limits_) {}

	void Add(Severity severity, IssueCode code, std::string field, std::string message,
		std::size_t line, std::string expected = {}, std::string observed = {},
		std::string token = {})
	{
		if(issues.size() >= limits.maxIssues)
		{
			if(!tooManyIssues)
			{
				tooManyIssues = true;
				FieldIssue overflow;
				overflow.severity = Severity::Error;
				overflow.code = IssueCode::TooManyIssues;
				overflow.codeName = IssueCodeName(IssueCode::TooManyIssues);
				overflow.field = "$document";
				overflow.message = "too many diagnostics; further field errors were suppressed";
				issues.push_back(std::move(overflow));
			}
			return;
		}
		FieldIssue issue;
		issue.severity = severity;
		issue.code = code;
		issue.codeName = IssueCodeName(code);
		issue.field = std::move(field);
		issue.message = std::move(message);
		issue.expected = std::move(expected);
		issue.observed = std::move(observed);
		issue.token = std::move(token);
		issue.line = line;
		issues.push_back(std::move(issue));
	}

	bool HasErrors() const noexcept
	{
		for(const FieldIssue &issue : issues)
			if(issue.severity == Severity::Error)
				return true;
		return false;
	}
};


bool TokenizeLine(const std::string &line, std::size_t lineNumber, RawLine &raw, LoadContext &ctx)
{
	if(line.size() > ctx.limits.maxLineBytes)
	{
		ctx.Add(Severity::Error, IssueCode::LineTooLong, "$syntax",
			"line exceeds the maximum allowed length", lineNumber,
			std::to_string(ctx.limits.maxLineBytes), std::to_string(line.size()));
		return false;
	}
	std::size_t index = 0;
	while(index < line.size())
	{
		const char ch = line[index];
		if(ch == ' ' || ch == '\t')
		{
			++index;
			continue;
		}
		if(ch == '"')
		{
			++index;
			std::string value;
			bool closed = false;
			while(index < line.size())
			{
				const char current = line[index];
				if(current == '"')
				{
					closed = true;
					++index;
					break;
				}
				if(current == '\\' && index + 1 < line.size())
				{
					const char escaped = line[index + 1];
					if(escaped == '"' || escaped == '\\')
						value.push_back(escaped);
					else if(escaped == 'n')
						value.push_back('\n');
					else if(escaped == 't')
						value.push_back('\t');
					else
						value.push_back(escaped);
					index += 2;
					continue;
				}
				value.push_back(current);
				++index;
			}
			if(!closed)
			{
				ctx.Add(Severity::Error, IssueCode::UnterminatedQuote, "$syntax",
					"unterminated quoted string", lineNumber, "closing '\"'", line.substr(index));
				return false;
			}
			raw.tokens.push_back(std::move(value));
		}
		else
		{
			const std::size_t start = index;
			while(index < line.size() && line[index] != ' ' && line[index] != '\t')
				++index;
			raw.tokens.push_back(line.substr(start, index - start));
		}
		if(raw.tokens.size() > ctx.limits.maxTokensPerLine)
		{
			ctx.Add(Severity::Error, IssueCode::TooManyTokens, "$syntax",
				"line contains more tokens than allowed", lineNumber,
				std::to_string(ctx.limits.maxTokensPerLine), std::to_string(raw.tokens.size()));
			return false;
		}
	}
	return !raw.tokens.empty();
}


std::vector<RawLine> SplitLines(std::string_view text, LoadContext &ctx)
{
	std::vector<RawLine> lines;
	std::size_t start = 0;
	std::size_t lineNumber = 0;
	while(start <= text.size())
	{
		++lineNumber;
		std::size_t end = text.find('\n', start);
		std::string_view view = text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
		if(view.size() >= 3
			&& static_cast<unsigned char>(view[0]) == 0xEF
			&& static_cast<unsigned char>(view[1]) == 0xBB
			&& static_cast<unsigned char>(view[2]) == 0xBF)
		{
			view.remove_prefix(3);
		}
		if(!view.empty() && view.back() == '\r')
			view.remove_suffix(1);

		RawLine raw;
		raw.number = lineNumber;
		std::size_t indent = 0;
		while(indent < view.size() && (view[indent] == ' ' || view[indent] == '\t'))
		{
			if(view[indent] == '\t')
				raw.indent = (raw.indent / 8U + 1U) * 8U;
			else
				++raw.indent;
			++indent;
		}
		if(indent == view.size())
			raw.blank = true;
		else if(view[indent] == '#')
			raw.comment = true;
		else
		{
			const std::string line(view);
			TokenizeLine(line, lineNumber, raw, ctx);
		}
		lines.push_back(std::move(raw));
		if(end == std::string_view::npos)
			break;
		start = end + 1;
	}
	if(lines.size() > ctx.limits.maxLines)
	{
		ctx.Add(Severity::Error, IssueCode::TooManyLines, "$document",
			"recording contains more lines than allowed", 1,
			std::to_string(ctx.limits.maxLines), std::to_string(lines.size()));
	}
	return lines;
}


// Build the indentation tree for a run of sibling lines at `indent`.
std::vector<ParseNode> BuildLevel(const std::vector<RawLine> &lines, std::size_t &pos,
	std::size_t indent, std::size_t depth, LoadContext &ctx)
{
	std::vector<ParseNode> result;
	while(pos < lines.size())
	{
		const RawLine &raw = lines[pos];
		if(raw.blank || raw.comment)
		{
			++pos;
			continue;
		}
		if(raw.indent < indent)
			break;
		if(raw.indent > indent)
		{
			ctx.Add(Severity::Error, IssueCode::InvalidToken, "$structure",
				"indented line has no parent node", raw.number);
			++pos;
			continue;
		}
		if(raw.tokens.empty())
		{
			++pos;
			continue;
		}
		ParseNode node;
		node.key = raw.tokens.front();
		node.args.assign(raw.tokens.begin() + 1, raw.tokens.end());
		node.line = raw.number;
		++pos;

		std::size_t look = pos;
		while(look < lines.size() && (lines[look].blank || lines[look].comment))
			++look;
		if(look < lines.size() && lines[look].indent > indent)
		{
			if(depth + 1 > ctx.limits.maxDepth)
			{
				ctx.Add(Severity::Error, IssueCode::DepthLimit, node.key,
					"nesting depth exceeds the allowed maximum", node.line,
					std::to_string(ctx.limits.maxDepth), std::to_string(depth + 1));
			}
			else
			{
				const std::size_t childIndent = lines[look].indent;
				node.children = BuildLevel(lines, pos, childIndent, depth + 1, ctx);
			}
		}
		result.push_back(std::move(node));
	}
	return result;
}


const ParseNode *FindChild(const ParseNode &node, std::string_view key)
{
	for(const ParseNode &child : node.children)
		if(child.key == key)
			return &child;
	return nullptr;
}


const ParseNode *FindChild(const std::vector<ParseNode> &nodes, std::string_view key)
{
	for(const ParseNode &node : nodes)
		if(node.key == key)
			return &node;
	return nullptr;
}


ParseNode MakeNode(std::string key, std::vector<std::string> args, std::size_t line)
{
	ParseNode node;
	node.key = std::move(key);
	node.args = std::move(args);
	node.line = line;
	return node;
}


// Schema 1 -> schema 2 tree migration. Field paths and source lines are
// preserved so diagnostics still point at the original recording.
ParseNode UpgradeOutcomeBlock(const ParseNode &block)
{
	ParseNode result = MakeNode("outcome", block.args, block.line);
	for(const ParseNode &child : block.children)
	{
		if(child.key == "ticks")
			result.children.push_back(MakeNode("frames", child.args, child.line));
		else
			result.children.push_back(child);
	}
	return result;
}


ParseNode UpgradeShipsBlock(const ParseNode &block, LoadContext &ctx)
{
	ParseNode result = MakeNode("ships", block.args, block.line);
	for(const ParseNode &ship : block.children)
	{
		ParseNode upgraded;
		upgraded.key = "ship";
		upgraded.line = ship.line;
		if(!ship.args.empty())
		{
			upgraded.args.push_back(ship.args[0]);
			if(ship.args.size() >= 2)
			{
				upgraded.args.push_back("name");
				upgraded.args.push_back(ship.args[1]);
			}
			if(ship.args.size() >= 3)
			{
				upgraded.args.push_back("faction");
				upgraded.args.push_back(ship.args[2]);
			}
			for(std::size_t i = 3; i < ship.args.size(); ++i)
				upgraded.args.push_back(ship.args[i]);
		}
		for(const ParseNode &field : ship.children)
		{
			if(field.key == "position" && field.args.size() >= 2)
			{
				upgraded.children.push_back(MakeNode("position",
					{"x", field.args[0], "y", field.args[1]}, field.line));
			}
			else if(field.key == "hull points")
				upgraded.children.push_back(MakeNode("hull", field.args, field.line));
			else if(field.key == "shield points")
				upgraded.children.push_back(MakeNode("shield", field.args, field.line));
			else
				upgraded.children.push_back(field);
		}
		result.children.push_back(std::move(upgraded));
	}
	if(result.children.size() > ctx.limits.maxShips)
		ctx.Add(Severity::Error, IssueCode::TooManyRecords, "ships",
			"recording contains more ships than allowed", block.line,
			std::to_string(ctx.limits.maxShips), std::to_string(result.children.size()));
	return result;
}


ParseNode UpgradeEventsBlock(const ParseNode &block, LoadContext &ctx)
{
	ParseNode result = MakeNode("events", block.args, block.line);
	for(const ParseNode &event : block.children)
	{
		ParseNode upgraded;
		upgraded.key = "event";
		upgraded.line = event.line;
		if(event.args.size() < 2)
		{
			upgraded.args = event.args;
			result.children.push_back(std::move(upgraded));
			continue;
		}
		const std::string &frame = event.args[0];
		const std::string &verb = event.args[1];
		std::vector<std::string> args;
		args.push_back(frame);
		if(verb == "spawn" && event.args.size() >= 3)
		{
			args.insert(args.end(), {"spawn", "ship", event.args[2]});
		}
		else if(verb == "steer" && event.args.size() >= 5)
		{
			args.insert(args.end(), {"steer", "ship", event.args[2],
				"heading", event.args[3], "thrust", event.args[4]});
		}
		else if(verb == "shoot" && event.args.size() >= 4)
		{
			args.insert(args.end(), {"fire", "ship", event.args[2],
				"weapon", event.args[3]});
			if(event.args.size() >= 5)
				args.insert(args.end(), {"weapon-index", event.args[4]});
		}
		else if(verb == "hit" && event.args.size() >= 5)
		{
			args.insert(args.end(), {"damage", "target", event.args[2],
				"weapon", event.args[3], "amount", event.args[4]});
		}
		else if(verb == "destroy" && event.args.size() >= 3)
		{
			args.insert(args.end(), {"destroy", "ship", event.args[2]});
		}
		else
		{
			// Unknown verb or arity mismatch: preserve the tokens so the
			// canonical loader can localize the bad event type/field.
			args = event.args;
		}
		upgraded.args = std::move(args);
		result.children.push_back(std::move(upgraded));
	}
	if(result.children.size() > ctx.limits.maxEvents)
		ctx.Add(Severity::Error, IssueCode::TooManyRecords, "events",
			"recording contains more events than allowed", block.line,
			std::to_string(ctx.limits.maxEvents), std::to_string(result.children.size()));
	return result;
}


ParseNode UpgradeLegacyRoot(const ParseNode &root, LoadContext &ctx)
{
	ParseNode upgraded;
	upgraded.key = kRootKey;
	upgraded.line = root.line;
	upgraded.children.push_back(MakeNode(kVersionKey, {std::to_string(kCurrentVersion)}, root.line));
	for(const ParseNode &child : root.children)
	{
		if(child.key == kVersionKey || child.key == kLegacyVersionKey)
			continue;
		if(child.key == "ships")
			upgraded.children.push_back(UpgradeShipsBlock(child, ctx));
		else if(child.key == "events")
			upgraded.children.push_back(UpgradeEventsBlock(child, ctx));
		else if(child.key == "outcome")
			upgraded.children.push_back(UpgradeOutcomeBlock(child));
		else if(child.key == "frames per second")
			upgraded.children.push_back(MakeNode("frame-rate", child.args, child.line));
		else if(child.key == "recorded at")
			upgraded.children.push_back(MakeNode("recorded-at", child.args, child.line));
		else
			upgraded.children.push_back(child);
	}
	return upgraded;
}


bool RequireInteger(const std::vector<std::string> &args, const std::string &name,
	std::size_t eventIndex, std::size_t line, LoadContext &ctx, int &out)
{
	for(std::size_t i = 2; i + 1 < args.size(); i += 2)
	{
		if(args[i] != name)
			continue;
		std::uint64_t value = 0;
		const std::string path = "events[" + std::to_string(eventIndex) + "]." + name;
		if(!ParseUnsignedDecimal(args[i + 1], value) || value > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
		{
			ctx.Add(Severity::Error, IssueCode::FieldType, path,
				"field must be a non negative integer", line, "integer", args[i + 1], args[i + 1]);
			return false;
		}
		out = static_cast<int>(value);
		return true;
	}
	// Positional fallback is handled by the caller grammar; named fields are
	// required in canonical events.
	const std::string path = "events[" + std::to_string(eventIndex) + "]." + name;
	ctx.Add(Severity::Error, IssueCode::FieldMissing, path,
		"required field is missing", line, name);
	return false;
}


bool RequireDouble(const std::vector<std::string> &args, const std::string &name,
	std::size_t eventIndex, std::size_t line, LoadContext &ctx, double &out,
	double minimum, double maximum)
{
	for(std::size_t i = 2; i + 1 < args.size(); i += 2)
	{
		if(args[i] != name)
			continue;
		double value = 0.0;
		const std::string path = "events[" + std::to_string(eventIndex) + "]." + name;
		if(!ParseStrictDouble(args[i + 1], value) || !std::isfinite(value))
		{
			ctx.Add(Severity::Error, IssueCode::FieldType, path,
				"field must be a finite number", line, "number", args[i + 1], args[i + 1]);
			return false;
		}
		if(value < minimum || value > maximum)
		{
			ctx.Add(Severity::Error, IssueCode::FieldOutOfRange, path,
				"value is outside the allowed range", line,
				"[" + FormatNumber(minimum) + ", " + FormatNumber(maximum) + "]", args[i + 1], args[i + 1]);
			return false;
		}
		out = value;
		return true;
	}
	const std::string path = "events[" + std::to_string(eventIndex) + "]." + name;
	ctx.Add(Severity::Error, IssueCode::FieldMissing, path,
		"required field is missing", line, name);
	return false;
}


std::string NamedValue(const std::vector<std::string> &args, const std::string &name)
{
	for(std::size_t i = 2; i + 1 < args.size(); i += 2)
		if(args[i] == name)
			return args[i + 1];
	return {};
}


EventType ParseEventType(const std::string &name)
{
	if(name == "spawn")
		return EventType::Spawn;
	if(name == "steer")
		return EventType::Steer;
	if(name == "fire")
		return EventType::Fire;
	if(name == "damage")
		return EventType::Damage;
	if(name == "destroy")
		return EventType::Destroy;
	return EventType::Unknown;
}


void LoadShips(const ParseNode &root, ReplayDocument &doc, LoadContext &ctx,
	std::unordered_map<int, std::size_t> &shipIndexById)
{
	const ParseNode *shipsBlock = FindChild(root, "ships");
	if(!shipsBlock)
	{
		ctx.Add(Severity::Error, IssueCode::FieldMissing, "ships",
			"required 'ships' block is missing", root.line, "ships block");
		return;
	}
	std::size_t shipOrdinal = 0;
	for(const ParseNode &shipNode : shipsBlock->children)
	{
		if(shipNode.key != "ship")
		{
			ctx.Add(Severity::Warning, IssueCode::UnknownField, "ships[" + std::to_string(shipOrdinal) + "]",
				"unexpected node inside 'ships' block", shipNode.line, "ship");
			continue;
		}
		if(doc.ships.size() >= ctx.limits.maxShips)
		{
			ctx.Add(Severity::Error, IssueCode::TooManyRecords, "ships",
				"recording contains more ships than allowed", shipNode.line,
				std::to_string(ctx.limits.maxShips));
			return;
		}
		ShipRecord ship;
		ship.line = shipNode.line;
		const std::string idPath = "ships[" + std::to_string(shipOrdinal) + "].id";
		if(shipNode.args.empty())
		{
			ctx.Add(Severity::Error, IssueCode::FieldMissing, idPath,
				"ship requires a numeric id", shipNode.line, "id");
		}
		else
		{
			std::uint64_t id = 0;
			if(!ParseUnsignedDecimal(shipNode.args[0], id)
				|| id > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
			{
				ctx.Add(Severity::Error, IssueCode::FieldType, idPath,
					"ship id must be a non negative integer", shipNode.line, "integer", shipNode.args[0]);
			}
			else
			{
				ship.id = static_cast<int>(id);
				if(shipIndexById.find(ship.id) != shipIndexById.end())
				{
					ctx.Add(Severity::Error, IssueCode::DuplicateId, idPath,
						"duplicate ship id", shipNode.line, "unique id", std::to_string(ship.id),
						std::to_string(ship.id));
				}
				else
					shipIndexById.emplace(ship.id, doc.ships.size());
			}
		}
		for(std::size_t i = 1; i + 1 < shipNode.args.size(); i += 2)
		{
			if(shipNode.args[i] == "name")
				ship.name = shipNode.args[i + 1];
			else if(shipNode.args[i] == "faction")
				ship.faction = shipNode.args[i + 1];
			else
				ctx.Add(Severity::Warning, IssueCode::UnknownField,
					"ships[" + std::to_string(shipOrdinal) + "]." + shipNode.args[i],
					"unknown ship descriptor field; ignored", shipNode.line);
		}
		for(const ParseNode &field : shipNode.children)
		{
			const std::string prefix = "ships[" + std::to_string(shipOrdinal) + "].";
			if(field.key == "position")
			{
				std::string xToken;
				std::string yToken;
				for(std::size_t i = 0; i + 1 < field.args.size(); i += 2)
				{
					if(field.args[i] == "x")
						xToken = field.args[i + 1];
					else if(field.args[i] == "y")
						yToken = field.args[i + 1];
					else
						ctx.Add(Severity::Warning, IssueCode::UnknownField, prefix + "position." + field.args[i],
							"unknown position component; ignored", field.line);
				}
				double x = 0.0;
				double y = 0.0;
				if(xToken.empty() || !ParseStrictDouble(xToken, x) || !std::isfinite(x) || std::abs(x) > 1.0e9)
					ctx.Add(Severity::Error, IssueCode::FieldType, prefix + "position.x",
						"position x must be a finite number within +/-1e9", field.line, "number", xToken, xToken);
				else
					ship.x = x;
				if(yToken.empty() || !ParseStrictDouble(yToken, y) || !std::isfinite(y) || std::abs(y) > 1.0e9)
					ctx.Add(Severity::Error, IssueCode::FieldType, prefix + "position.y",
						"position y must be a finite number within +/-1e9", field.line, "number", yToken, yToken);
				else
					ship.y = y;
			}
			else if(field.key == "heading")
			{
				double value = 0.0;
				if(!ParseStrictDouble(field.args.empty() ? std::string_view{} : field.args[0], value)
					|| !std::isfinite(value) || std::abs(value) > 1.0e7)
					ctx.Add(Severity::Error, IssueCode::FieldType, prefix + "heading",
						"heading must be a finite angle", field.line, "number",
						field.args.empty() ? "" : field.args[0]);
				else
					ship.heading = value;
			}
			else if(field.key == "hull" || field.key == "shield" || field.key == "energy")
			{
				double value = 0.0;
				const std::string &token = field.args.empty() ? std::string{} : field.args[0];
				if(!ParseStrictDouble(token, value) || !std::isfinite(value))
					ctx.Add(Severity::Error, IssueCode::FieldType, prefix + field.key,
						"resource value must be a finite number", field.line, "number", token, token);
				else if(value < 0.0 || value > 1.0e15)
					ctx.Add(Severity::Error, IssueCode::FieldOutOfRange, prefix + field.key,
						"resource value must be a finite number in [0, 1e15]", field.line,
						"[0, 1e15]", token, token);
				else if(field.key == "hull")
					ship.hull = value;
				else if(field.key == "shield")
					ship.shield = value;
				else
					ship.energy = value;
			}
			else
			{
				ctx.Add(Severity::Warning, IssueCode::UnknownField, prefix + field.key,
					"unknown ship snapshot field; ignored", field.line);
			}
		}
		doc.ships.push_back(std::move(ship));
		++shipOrdinal;
	}
}


void LoadEvents(const ParseNode &root, ReplayDocument &doc, LoadContext &ctx,
	const std::unordered_map<int, std::size_t> &shipIndexById)
{
	const ParseNode *eventsBlock = FindChild(root, "events");
	if(!eventsBlock)
	{
		ctx.Add(Severity::Error, IssueCode::FieldMissing, "events",
			"required 'events' block is missing", root.line, "events block");
		return;
	}
	std::size_t eventOrdinal = 0;
	std::uint64_t previousFrame = 0;
	bool hasPreviousFrame = false;
	for(const ParseNode &eventNode : eventsBlock->children)
	{
		if(eventNode.key != "event")
		{
			ctx.Add(Severity::Error, IssueCode::InvalidToken, "events[" + std::to_string(eventOrdinal) + "]",
				"event nodes must use the 'event' key after migration", eventNode.line, "event", eventNode.key);
			++eventOrdinal;
			continue;
		}
		if(doc.events.size() >= ctx.limits.maxEvents)
		{
			ctx.Add(Severity::Error, IssueCode::TooManyRecords, "events",
				"recording contains more events than allowed", eventNode.line,
				std::to_string(ctx.limits.maxEvents));
			return;
		}
		ReplayEvent event;
		event.index = eventOrdinal;
		event.line = eventNode.line;
		const std::string indexPrefix = "events[" + std::to_string(eventOrdinal) + "]";
		if(eventNode.args.size() < 2)
		{
			ctx.Add(Severity::Error, IssueCode::FieldMissing, indexPrefix + ".frame",
				"event requires a frame number and a type", eventNode.line, "frame type");
			doc.events.push_back(std::move(event));
			++eventOrdinal;
			continue;
		}
		std::uint64_t frame = 0;
		if(!ParseUnsignedDecimal(eventNode.args[0], frame) || frame > 100'000'000ULL)
		{
			ctx.Add(Severity::Error, IssueCode::FieldType, indexPrefix + ".frame",
				"event frame must be a non negative integer <= 100000000", eventNode.line,
				"integer", eventNode.args[0], eventNode.args[0]);
		}
		else
		{
			event.frame = frame;
			if(hasPreviousFrame && frame < previousFrame)
				ctx.Add(Severity::Warning, IssueCode::EventOrder, indexPrefix + ".frame",
					"event frames are not non decreasing; playback stabilizes by frame", eventNode.line,
					">= " + std::to_string(previousFrame), std::to_string(frame));
			previousFrame = frame;
			hasPreviousFrame = true;
		}
		event.typeName = eventNode.args[1];
		event.type = ParseEventType(event.typeName);
		if(event.type == EventType::Unknown)
		{
			ctx.Add(Severity::Error, IssueCode::UnknownEvent, indexPrefix + ".type",
				"unknown replay event type", eventNode.line,
				"spawn, steer, fire, damage or destroy", event.typeName, event.typeName);
		}
		// Diagnose malformed named pairs (a key without its value).
		for(std::size_t i = 2; i < eventNode.args.size(); i += 2)
		{
			if(i + 1 >= eventNode.args.size())
			{
				ctx.Add(Severity::Error, IssueCode::FieldMissing, indexPrefix + "." + eventNode.args[i],
					"named event field is missing its value", eventNode.line, "value");
				break;
			}
		}
		switch(event.type)
		{
		case EventType::Spawn:
			if(RequireInteger(eventNode.args, "ship", eventOrdinal, eventNode.line, ctx, event.shipId)
				&& shipIndexById.find(event.shipId) == shipIndexById.end())
				ctx.Add(Severity::Error, IssueCode::UnknownShip, indexPrefix + ".ship",
					"event references a ship id that is not declared in the 'ships' block", eventNode.line,
					"declared ship id", std::to_string(event.shipId));
			break;
		case EventType::Steer:
			if(RequireInteger(eventNode.args, "ship", eventOrdinal, eventNode.line, ctx, event.shipId)
				&& shipIndexById.find(event.shipId) == shipIndexById.end())
				ctx.Add(Severity::Error, IssueCode::UnknownShip, indexPrefix + ".ship",
					"event references an unknown ship id", eventNode.line,
					"declared ship id", std::to_string(event.shipId));
			RequireDouble(eventNode.args, "heading", eventOrdinal, eventNode.line, ctx, event.heading, -1.0e7, 1.0e7);
			RequireDouble(eventNode.args, "thrust", eventOrdinal, eventNode.line, ctx, event.thrust, 0.0, 1.0);
			break;
		case EventType::Fire:
			if(RequireInteger(eventNode.args, "ship", eventOrdinal, eventNode.line, ctx, event.shipId)
				&& shipIndexById.find(event.shipId) == shipIndexById.end())
				ctx.Add(Severity::Error, IssueCode::UnknownShip, indexPrefix + ".ship",
					"event references an unknown ship id", eventNode.line,
					"declared ship id", std::to_string(event.shipId));
			event.weapon = NamedValue(eventNode.args, "weapon");
			if(event.weapon.empty())
				ctx.Add(Severity::Error, IssueCode::FieldMissing, indexPrefix + ".weapon",
					"fire event requires a weapon name", eventNode.line, "weapon");
			{
				const std::string indexToken = NamedValue(eventNode.args, "weapon-index");
				if(!indexToken.empty())
				{
					std::uint64_t weaponIndex = 0;
					if(ParseUnsignedDecimal(indexToken, weaponIndex)
						&& weaponIndex <= static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
						event.weaponIndex = static_cast<int>(weaponIndex);
					else
						ctx.Add(Severity::Error, IssueCode::FieldType, indexPrefix + ".weapon-index",
							"weapon index must be a non negative integer", eventNode.line, "integer", indexToken);
				}
			}
			break;
		case EventType::Damage:
			if(RequireInteger(eventNode.args, "target", eventOrdinal, eventNode.line, ctx, event.targetId)
				&& shipIndexById.find(event.targetId) == shipIndexById.end())
				ctx.Add(Severity::Error, IssueCode::UnknownShip, indexPrefix + ".target",
					"damage event references an unknown target ship id", eventNode.line,
					"declared ship id", std::to_string(event.targetId));
			event.weapon = NamedValue(eventNode.args, "weapon");
			RequireDouble(eventNode.args, "amount", eventOrdinal, eventNode.line, ctx, event.amount, 0.0, 1.0e15);
			break;
		case EventType::Destroy:
			if(RequireInteger(eventNode.args, "ship", eventOrdinal, eventNode.line, ctx, event.shipId)
				&& shipIndexById.find(event.shipId) == shipIndexById.end())
				ctx.Add(Severity::Error, IssueCode::UnknownShip, indexPrefix + ".ship",
					"destroy event references an unknown ship id", eventNode.line,
					"declared ship id", std::to_string(event.shipId));
			{
				const std::string byToken = NamedValue(eventNode.args, "by");
				if(!byToken.empty())
				{
					std::uint64_t attacker = 0;
					if(ParseUnsignedDecimal(byToken, attacker)
						&& attacker <= static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
					{
						event.attackerId = static_cast<int>(attacker);
						if(shipIndexById.find(event.attackerId) == shipIndexById.end())
							ctx.Add(Severity::Warning, IssueCode::UnknownShip, indexPrefix + ".by",
								"destroy event names an attacker id not declared in the 'ships' block",
								eventNode.line, "declared ship id", std::to_string(event.attackerId));
					}
					else
						ctx.Add(Severity::Error, IssueCode::FieldType, indexPrefix + ".by",
							"attacker id must be a non negative integer", eventNode.line, "integer", byToken);
				}
			}
			break;
		case EventType::Unknown:
			break;
		}
		// Warn about named fields this event type does not understand.
		static const std::map<std::string, std::vector<std::string>> knownFields = {
			{"spawn", {"ship"}},
			{"steer", {"ship", "heading", "thrust"}},
			{"fire", {"ship", "weapon", "weapon-index"}},
			{"damage", {"target", "weapon", "amount"}},
			{"destroy", {"ship", "by"}}
		};
		auto known = knownFields.find(event.typeName);
		if(known != knownFields.end())
		{
			for(std::size_t i = 2; i + 1 < eventNode.args.size(); i += 2)
			{
				const std::string &key = eventNode.args[i];
				bool recognized = false;
				for(const std::string &allowed : known->second)
					if(key == allowed)
					{
						recognized = true;
						break;
					}
				if(!recognized)
					ctx.Add(Severity::Warning, IssueCode::UnknownField, indexPrefix + "." + key,
						"field is not used by this event type; ignored", eventNode.line);
			}
		}
		doc.events.push_back(std::move(event));
		++eventOrdinal;
	}
}


void LoadOutcome(const ParseNode &root, ReplayDocument &doc, LoadContext &ctx,
	const std::unordered_map<int, std::size_t> &shipIndexById)
{
	const ParseNode *outcomeBlock = FindChild(root, "outcome");
	if(!outcomeBlock)
		return;
	doc.outcome.line = outcomeBlock->line;
	for(const ParseNode &field : outcomeBlock->children)
	{
		if(field.key == "winner")
		{
			if(field.args.empty())
			{
				ctx.Add(Severity::Error, IssueCode::FieldMissing, "outcome.winner",
					"winner requires a ship id", field.line, "id");
				continue;
			}
			std::uint64_t winner = 0;
			if(!ParseUnsignedDecimal(field.args[0], winner)
				|| winner > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
				ctx.Add(Severity::Error, IssueCode::FieldType, "outcome.winner",
					"winner must be a non negative integer", field.line, "integer", field.args[0]);
			else
			{
				doc.outcome.winner = static_cast<int>(winner);
				if(winner != 0 && shipIndexById.find(doc.outcome.winner) == shipIndexById.end())
					ctx.Add(Severity::Warning, IssueCode::UnknownShip, "outcome.winner",
						"outcome winner is not a declared ship id", field.line, "declared ship id",
						std::to_string(winner));
			}
		}
		else if(field.key == "frames" || field.key == "ticks")
		{
			std::uint64_t frames = 0;
			if(field.args.empty() || !ParseUnsignedDecimal(field.args[0], frames) || frames > 100'000'000ULL)
				ctx.Add(Severity::Error, IssueCode::FieldType, "outcome.frames",
					"frame count must be an integer in [0, 100000000]", field.line, "integer",
					field.args.empty() ? "" : field.args[0]);
			else
				doc.outcome.frames = frames;
		}
		else if(field.key == "checksum")
		{
			if(field.args.empty())
			{
				ctx.Add(Severity::Error, IssueCode::FieldMissing, "outcome.checksum",
					"checksum requires a value", field.line, "hex or decimal checksum");
				continue;
			}
			doc.outcome.checksumText = field.args[0];
			std::uint64_t checksum = 0;
			if(!ParseChecksumToken(field.args[0], checksum))
				ctx.Add(Severity::Error, IssueCode::FieldType, "outcome.checksum",
					"checksum must be a hex (0x..) or decimal uint64 value", field.line,
					"uint64 checksum", field.args[0], field.args[0]);
			else
			{
				doc.outcome.hasChecksum = true;
				doc.outcome.checksum = checksum;
			}
		}
		else
		{
			ctx.Add(Severity::Warning, IssueCode::UnknownField, "outcome." + field.key,
				"unknown outcome field; ignored", field.line);
		}
	}
}


void LoadHeader(const ParseNode &root, ReplayDocument &doc, LoadContext &ctx)
{
	auto loadScalar = [&](const std::string &key, const std::string &path, auto &&apply)
	{
		const ParseNode *node = FindChild(root, key);
		if(!node)
			return;
		if(node->args.empty())
		{
			ctx.Add(Severity::Error, IssueCode::FieldMissing, path,
				"field requires a value", node->line, "value");
			return;
		}
		apply(node->args[0], node->line, path);
	};
	loadScalar("seed", "header.seed", [&](const std::string &token, std::size_t line, const std::string &path)
	{
		std::uint64_t seed = 0;
		if(!ParseUnsignedDecimal(token, seed))
			ctx.Add(Severity::Error, IssueCode::FieldType, path, "seed must be a non negative integer",
				line, "integer", token, token);
		else
			doc.seed = seed;
	});
	loadScalar("frame-rate", "header.frame-rate", [&](const std::string &token, std::size_t line, const std::string &path)
	{
		std::uint64_t rate = 0;
		if(!ParseUnsignedDecimal(token, rate) || rate < 1 || rate > 240)
			ctx.Add(Severity::Error, IssueCode::FieldOutOfRange, path,
				"frame rate must be an integer in [1, 240]", line, "[1, 240]", token, token);
		else
			doc.frameRate = static_cast<std::uint32_t>(rate);
	});
	loadScalar("recorded-at", "header.recorded-at", [&](const std::string &token, std::size_t, const std::string &)
	{
		doc.recordedAt = token;
	});
	loadScalar("arena", "header.arena", [&](const std::string &token, std::size_t, const std::string &)
	{
		doc.arena = token;
	});
	for(const ParseNode &child : root.children)
	{
		if(child.key == kVersionKey || child.key == kLegacyVersionKey || child.key == "ships"
			|| child.key == "events" || child.key == "outcome" || child.key == "seed"
			|| child.key == "frame-rate" || child.key == "recorded-at" || child.key == "arena")
			continue;
		ctx.Add(Severity::Warning, IssueCode::UnknownField, "header." + child.key,
			"unknown replay header field; ignored", child.line);
	}
}


ReadResult BuildResultFromTree(std::vector<ParseNode> roots, std::uint32_t detectedVersion,
	std::vector<std::string> migrations, LoadContext &ctx, std::size_t inputBytes)
{
	ReadResult result;
	result.inputBytes = inputBytes;
	const ParseNode &root = roots.front();
	ReplayDocument doc;
	doc.sourceVersion = detectedVersion;
	doc.schemaVersion = kCurrentVersion;
	doc.appliedMigrations = std::move(migrations);
	LoadHeader(root, doc, ctx);
	std::unordered_map<int, std::size_t> shipIndexById;
	LoadShips(root, doc, ctx, shipIndexById);
	LoadEvents(root, doc, ctx, shipIndexById);
	LoadOutcome(root, doc, ctx, shipIndexById);
	result.issues = std::move(ctx.issues);
	result.document = std::move(doc);
	if(result.FirstError() != nullptr)
	{
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	result.document.canonicalText = SerializeCurrent(result.document);
	result.status = Status::Ok;
	return result;
}


} // namespace


const char *IssueCodeName(IssueCode code) noexcept
{
	switch(code)
	{
	case IssueCode::None: return "REPLAY_OK";
	case IssueCode::EmptyInput: return "REPLAY_EMPTY_INPUT";
	case IssueCode::InputTooLarge: return "REPLAY_INPUT_TOO_LARGE";
	case IssueCode::LineTooLong: return "REPLAY_LINE_TOO_LONG";
	case IssueCode::TooManyTokens: return "REPLAY_TOO_MANY_TOKENS";
	case IssueCode::TooManyLines: return "REPLAY_TOO_MANY_LINES";
	case IssueCode::DepthLimit: return "REPLAY_DEPTH_LIMIT";
	case IssueCode::UnterminatedQuote: return "REPLAY_UNTERMINATED_QUOTE";
	case IssueCode::InvalidToken: return "REPLAY_INVALID_TOKEN";
	case IssueCode::RootMissing: return "REPLAY_ROOT_MISSING";
	case IssueCode::VersionMissing: return "REPLAY_VERSION_MISSING";
	case IssueCode::UnsupportedVersion: return "REPLAY_UNSUPPORTED_VERSION";
	case IssueCode::InvalidVersion: return "REPLAY_INVALID_VERSION";
	case IssueCode::FieldMissing: return "REPLAY_FIELD_MISSING";
	case IssueCode::FieldType: return "REPLAY_FIELD_TYPE";
	case IssueCode::FieldOutOfRange: return "REPLAY_FIELD_OUT_OF_RANGE";
	case IssueCode::DuplicateId: return "REPLAY_DUPLICATE_ID";
	case IssueCode::UnknownShip: return "REPLAY_UNKNOWN_SHIP";
	case IssueCode::UnknownEvent: return "REPLAY_UNKNOWN_EVENT";
	case IssueCode::UnknownField: return "REPLAY_UNKNOWN_FIELD";
	case IssueCode::EventOrder: return "REPLAY_EVENT_ORDER";
	case IssueCode::TooManyIssues: return "REPLAY_TOO_MANY_ISSUES";
	case IssueCode::TooManyRecords: return "REPLAY_TOO_MANY_RECORDS";
	case IssueCode::IoFailure: return "REPLAY_IO_FAILURE";
	case IssueCode::InternalError: return "REPLAY_INTERNAL_ERROR";
	}
	return "REPLAY_INTERNAL_ERROR";
}


const char *EventTypeName(EventType type) noexcept
{
	switch(type)
	{
	case EventType::Spawn: return "spawn";
	case EventType::Steer: return "steer";
	case EventType::Fire: return "fire";
	case EventType::Damage: return "damage";
	case EventType::Destroy: return "destroy";
	case EventType::Unknown: return "unknown";
	}
	return "unknown";
}


std::string FieldIssue::Format() const
{
	std::ostringstream out;
	out << '[' << (severity == Severity::Error ? "ERROR" : "WARN") << ' ' << codeName << ']';
	if(line != 0)
		out << " line " << line;
	out << " field '" << field << "'";
	out << ": " << message;
	if(!expected.empty())
		out << " (expected " << expected;
	if(!observed.empty())
		out << ", observed '" << observed << "'";
	if(!expected.empty() || !observed.empty())
		out << ')';
	return out.str();
}


bool ReadResult::ok() const noexcept
{
	return status == Status::Ok;
}


bool ReadResult::hasWarnings() const noexcept
{
	for(const FieldIssue &issue : issues)
		if(issue.severity == Severity::Warning)
			return true;
	return false;
}


const FieldIssue *ReadResult::FirstError() const noexcept
{
	for(const FieldIssue &issue : issues)
		if(issue.severity == Severity::Error)
			return &issue;
	return nullptr;
}


std::vector<const FieldIssue *> ReadResult::IssuesForField(std::string_view fieldPrefix) const
{
	std::vector<const FieldIssue *> matches;
	for(const FieldIssue &issue : issues)
		if(issue.field.rfind(fieldPrefix, 0) == 0)
			matches.push_back(&issue);
	return matches;
}


const FieldIssue *ReadResult::FindIssueForField(std::string_view field) const
{
	for(const FieldIssue &issue : issues)
		if(issue.field == field)
			return &issue;
	return nullptr;
}


std::string ReadResult::FailureReason() const
{
	if(ok())
		return {};
	if(const FieldIssue *first = FirstError())
		return first->Format();
	return errorCode + ": replay could not be read";
}


std::string ReadResult::Report() const
{
	std::ostringstream out;
	out << "Battle replay report";
	if(!path.empty())
		out << " for " << path.string();
	out << '\n';
	if(!document.sourceVersion)
		out << "Schema: unversioned input\n";
	else
		out << "Schema: v" << document.sourceVersion
			<< (document.sourceVersion == kCurrentVersion ? " (current)" : " -> v" + std::to_string(kCurrentVersion))
			<< '\n';
	if(!document.appliedMigrations.empty())
	{
		out << "Migrations applied:";
		for(const std::string &step : document.appliedMigrations)
			out << ' ' << step;
		out << '\n';
	}
	std::size_t errors = 0;
	std::size_t warnings = 0;
	for(const FieldIssue &issue : issues)
	{
		if(issue.severity == Severity::Error)
			++errors;
		else
			++warnings;
		out << issue.Format() << '\n';
	}
	out << "Summary: " << errors << " error(s), " << warnings << " warning(s)\n";
	if(!ok())
		out << "RESULT: REPLAY_READ_FAILED: " << FailureReason() << '\n';
	else
		out << "RESULT: REPLAY_READ_OK (" << document.ships.size() << " ships, "
			<< document.events.size() << " events)\n";
	return out.str();
}


ReadResult ReadText(std::string_view text, const ReadLimits &limits)
{
	LoadContext ctx(limits);
	ReadResult rejected;
	rejected.inputBytes = text.size();
	if(text.empty())
	{
		ctx.Add(Severity::Error, IssueCode::EmptyInput, "$document",
			"replay text is empty", 0);
		rejected.issues = std::move(ctx.issues);
		rejected.status = Status::Rejected;
		rejected.errorCode = IssueCodeName(IssueCode::EmptyInput);
		rejected.message = rejected.FirstError() ? rejected.FirstError()->Format() : "";
		return rejected;
	}
	if(text.size() > limits.maxInputBytes)
	{
		ctx.Add(Severity::Error, IssueCode::InputTooLarge, "$document",
			"replay exceeds the maximum input size", 1,
			std::to_string(limits.maxInputBytes), std::to_string(text.size()));
		rejected.issues = std::move(ctx.issues);
		rejected.status = Status::Rejected;
		rejected.errorCode = IssueCodeName(IssueCode::InputTooLarge);
		rejected.message = rejected.FirstError() ? rejected.FirstError()->Format() : "";
		return rejected;
	}
	std::vector<RawLine> lines = SplitLines(text, ctx);
	if(ctx.HasErrors())
	{
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	std::size_t pos = 0;
	std::vector<ParseNode> roots = BuildLevel(lines, pos, 0, 0, ctx);
	if(ctx.HasErrors())
	{
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	const ParseNode *root = FindChild(roots, kRootKey);
	if(!root)
	{
		const std::size_t line = roots.empty() ? 1 : roots.front().line;
		const std::string observed = roots.empty() ? "<empty>" : roots.front().key;
		ctx.Add(Severity::Error, IssueCode::RootMissing, "$root",
			"recording must start with a 'battle-replay' root node", line, kRootKey, observed, observed);
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	if(roots.size() > 1)
		ctx.Add(Severity::Warning, IssueCode::UnknownField, "$root",
			"multiple root nodes; only the first 'battle-replay' is used", roots[1].line);

	const ParseNode *versionNode = FindChild(*root, kVersionKey);
	const ParseNode *legacyVersionNode = versionNode ? nullptr : FindChild(*root, kLegacyVersionKey);
	const ParseNode *effectiveVersionNode = versionNode ? versionNode : legacyVersionNode;
	if(!effectiveVersionNode || effectiveVersionNode->args.empty())
	{
		ctx.Add(Severity::Error, IssueCode::VersionMissing, kVersionKey,
			"recording is missing its schema version ('schema 1' or 'schema 2')", root->line,
			"schema <1|2>");
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	std::uint64_t versionValue = 0;
	const std::string &versionToken = effectiveVersionNode->args[0];
	if(!ParseUnsignedDecimal(versionToken, versionValue))
	{
		ctx.Add(Severity::Error, IssueCode::InvalidVersion, effectiveVersionNode->key,
			"schema version must be an integer", effectiveVersionNode->line, "1 or 2", versionToken, versionToken);
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}
	if(versionValue != kLegacyVersion && versionValue != kCurrentVersion)
	{
		ctx.Add(Severity::Error, IssueCode::UnsupportedVersion, effectiveVersionNode->key,
			"no compatibility migration is registered for this replay schema version",
			effectiveVersionNode->line, "1 or 2", std::to_string(versionValue), versionToken);
		ReadResult result;
		result.inputBytes = text.size();
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		if(const FieldIssue *first = result.FirstError())
		{
			result.errorCode = first->codeName;
			result.message = first->Format();
		}
		return result;
	}

	std::vector<std::string> migrations;
	std::vector<ParseNode> canonicalRoots;
	if(versionValue == kLegacyVersion)
	{
		canonicalRoots.push_back(UpgradeLegacyRoot(*root, ctx));
		migrations.push_back("replay-schema-v1-to-v2");
	}
	else
	{
		canonicalRoots.push_back(*root);
	}
	return BuildResultFromTree(std::move(canonicalRoots), static_cast<std::uint32_t>(versionValue),
		std::move(migrations), ctx, text.size());
}


ReadResult ReadFile(const std::filesystem::path &path, const ReadLimits &limits)
{
	ReadResult result;
	result.path = path;
	std::error_code ec;
	const std::uintmax_t fileSize = std::filesystem::file_size(path, ec);
	if(ec)
	{
		LoadContext ctx(limits);
		ctx.Add(Severity::Error, IssueCode::IoFailure, "$file",
			"cannot stat replay file: " + ec.message(), 0, "readable file", path.string());
		result.issues = std::move(ctx.issues);
		result.status = Status::IoError;
		result.errorCode = IssueCodeName(IssueCode::IoFailure);
		result.message = result.FirstError() ? result.FirstError()->Format() : "cannot read replay file";
		return result;
	}
	if(fileSize > limits.maxInputBytes)
	{
		LoadContext ctx(limits);
		ctx.Add(Severity::Error, IssueCode::InputTooLarge, "$file",
			"replay file exceeds the maximum input size", 1,
			std::to_string(limits.maxInputBytes), std::to_string(fileSize));
		result.issues = std::move(ctx.issues);
		result.status = Status::Rejected;
		result.errorCode = IssueCodeName(IssueCode::InputTooLarge);
		result.message = result.FirstError() ? result.FirstError()->Format() : "replay too large";
		return result;
	}
	std::ifstream input(path, std::ios::binary);
	if(!input)
	{
		LoadContext ctx(limits);
		const int error = errno;
		ctx.Add(Severity::Error, IssueCode::IoFailure, "$file",
			std::string("cannot open replay file: ") + std::strerror(error), 0,
			"readable file", path.string());
		result.issues = std::move(ctx.issues);
		result.status = Status::IoError;
		result.errorCode = IssueCodeName(IssueCode::IoFailure);
		result.message = result.FirstError() ? result.FirstError()->Format() : "cannot open replay file";
		return result;
	}
	std::string content(static_cast<std::size_t>(fileSize), '\0');
	if(fileSize != 0)
	{
		input.read(content.data(), static_cast<std::streamsize>(fileSize));
		if(!input)
		{
			LoadContext ctx(limits);
			ctx.Add(Severity::Error, IssueCode::IoFailure, "$file",
				"failed while reading replay file (short read or IO error)", 0,
				std::to_string(fileSize) + " bytes", std::to_string(input.gcount()));
			result.issues = std::move(ctx.issues);
			result.status = Status::IoError;
			result.errorCode = IssueCodeName(IssueCode::IoFailure);
			result.message = result.FirstError() ? result.FirstError()->Format() : "failed reading replay";
			return result;
		}
	}
	ReadResult textResult = ReadText(content, limits);
	textResult.path = path;
	return textResult;
}


MigrateResult MigrateToCurrentText(std::string_view text, const ReadLimits &limits)
{
	ReadResult read = ReadText(text, limits);
	MigrateResult result;
	result.sourceVersion = read.document.sourceVersion;
	result.targetVersion = kCurrentVersion;
	result.issues = read.issues;
	result.report = read.Report();
	if(!read.ok())
	{
		result.ok = false;
		return result;
	}
	result.ok = true;
	result.output = read.document.canonicalText;
	result.appliedSteps = read.document.appliedMigrations;
	return result;
}


std::string SerializeCurrent(const ReplayDocument &document)
{
	std::string out;
	out += kRootKey;
	out.push_back('\n');
	out += '\t';
	out += kVersionKey;
	out.push_back(' ');
	out += std::to_string(kCurrentVersion);
	out.push_back('\n');
	out += '\t';
	out += "seed ";
	out += std::to_string(document.seed);
	out.push_back('\n');
	out += '\t';
	out += "frame-rate ";
	out += std::to_string(document.frameRate);
	out.push_back('\n');
	if(!document.recordedAt.empty())
	{
		out += "\trecorded-at ";
		out += Quote(document.recordedAt);
		out.push_back('\n');
	}
	if(!document.arena.empty())
	{
		out += "\tarena ";
		out += Quote(document.arena);
		out.push_back('\n');
	}
	out += "\tships\n";
	for(const ShipRecord &ship : document.ships)
	{
		out += "\t\tship ";
		out += std::to_string(ship.id);
		out += " name ";
		out += Quote(ship.name);
		out += " faction ";
		out += Quote(ship.faction);
		out.push_back('\n');
		out += "\t\t\tposition x ";
		out += FormatNumber(ship.x);
		out += " y ";
		out += FormatNumber(ship.y);
		out.push_back('\n');
		out += "\t\t\theading ";
		out += FormatNumber(ship.heading);
		out.push_back('\n');
		out += "\t\t\thull ";
		out += FormatNumber(ship.hull);
		out.push_back('\n');
		out += "\t\t\tshield ";
		out += FormatNumber(ship.shield);
		out.push_back('\n');
		out += "\t\t\tenergy ";
		out += FormatNumber(ship.energy);
		out.push_back('\n');
	}
	out += "\tevents\n";
	for(const ReplayEvent &event : document.events)
	{
		out += "\t\tevent ";
		out += std::to_string(event.frame);
		out.push_back(' ');
		out += EventTypeName(event.type);
		switch(event.type)
		{
		case EventType::Spawn:
			out += " ship ";
			out += std::to_string(event.shipId);
			break;
		case EventType::Steer:
			out += " ship ";
			out += std::to_string(event.shipId);
			out += " heading ";
			out += FormatNumber(event.heading);
			out += " thrust ";
			out += FormatNumber(event.thrust);
			break;
		case EventType::Fire:
			out += " ship ";
			out += std::to_string(event.shipId);
			out += " weapon ";
			out += Quote(event.weapon);
			if(event.weaponIndex >= 0)
			{
				out += " weapon-index ";
				out += std::to_string(event.weaponIndex);
			}
			break;
		case EventType::Damage:
			out += " target ";
			out += std::to_string(event.targetId);
			out += " weapon ";
			out += Quote(event.weapon);
			out += " amount ";
			out += FormatNumber(event.amount);
			break;
		case EventType::Destroy:
			out += " ship ";
			out += std::to_string(event.shipId);
			if(event.attackerId != 0)
			{
				out += " by ";
				out += std::to_string(event.attackerId);
			}
			break;
		case EventType::Unknown:
			if(!event.typeName.empty())
				out += ' ' + event.typeName;
			break;
		}
		out.push_back('\n');
	}
	out += "\toutcome\n";
	out += "\t\twinner ";
	out += std::to_string(document.outcome.winner);
	out.push_back('\n');
	out += "\t\tframes ";
	out += std::to_string(document.outcome.frames);
	out.push_back('\n');
	if(document.outcome.hasChecksum)
	{
		out += "\t\tchecksum ";
		out += FormatChecksum(document.outcome.checksum);
		out.push_back('\n');
	}
	return out;
}


std::string FormatChecksum(std::uint64_t checksum)
{
	static const char digits[] = "0123456789abcdef";
	std::string result = "0x";
	for(int shift = 60; shift >= 0; shift -= 4)
		result.push_back(digits[(checksum >> shift) & 0xFU]);
	// Strip leading zero nibbles but keep at least one digit.
	std::size_t firstNonZero = 2;
	while(firstNonZero + 1 < result.size() && result[firstNonZero] == '0')
		++firstNonZero;
	return "0x" + result.substr(firstNonZero);
}


std::uint64_t ComputeRecordingChecksum(const ReplayDocument &document)
{
	std::string canonical;
	canonical += kChecksumHashSpec;
	canonical.push_back('\n');
	canonical += "seed=" + std::to_string(document.seed) + '\n';
	canonical += "frame-rate=" + std::to_string(document.frameRate) + '\n';
	canonical += "arena=" + document.arena + '\n';

	std::vector<const ShipRecord *> sortedShips;
	sortedShips.reserve(document.ships.size());
	for(const ShipRecord &ship : document.ships)
		sortedShips.push_back(&ship);
	std::sort(sortedShips.begin(), sortedShips.end(), [](const ShipRecord *left, const ShipRecord *right)
	{
		return left->id < right->id;
	});
	for(const ShipRecord *ship : sortedShips)
	{
		canonical += "S|";
		canonical += std::to_string(ship->id);
		canonical += '|' + ship->name + '|' + ship->faction + '|';
		canonical += FormatNumber(ship->x) + '|' + FormatNumber(ship->y) + '|'
			+ FormatNumber(ship->heading) + '|' + FormatNumber(ship->hull) + '|'
			+ FormatNumber(ship->shield) + '|' + FormatNumber(ship->energy);
		canonical.push_back('\n');
	}
	for(const ReplayEvent &event : document.events)
	{
		canonical += "E|";
		canonical += std::to_string(event.index);
		canonical += '|' + std::to_string(event.frame) + '|' + EventTypeName(event.type) + '|';
		switch(event.type)
		{
		case EventType::Spawn:
			canonical += "spawn|" + std::to_string(event.shipId);
			break;
		case EventType::Steer:
			canonical += "steer|" + std::to_string(event.shipId) + '|'
				+ FormatNumber(event.heading) + '|' + FormatNumber(event.thrust);
			break;
		case EventType::Fire:
			canonical += "fire|" + std::to_string(event.shipId) + '|' + event.weapon + '|'
				+ std::to_string(event.weaponIndex);
			break;
		case EventType::Damage:
			canonical += "damage|" + std::to_string(event.targetId) + '|' + event.weapon + '|'
				+ FormatNumber(event.amount);
			break;
		case EventType::Destroy:
			canonical += "destroy|" + std::to_string(event.shipId) + '|'
				+ std::to_string(event.attackerId);
			break;
		case EventType::Unknown:
			canonical += event.typeName;
			break;
		}
		canonical.push_back('\n');
	}
	canonical += "O|" + std::to_string(document.outcome.winner) + '|'
		+ std::to_string(document.outcome.frames) + '\n';
	return Fnv1a64(canonical);
}


} // namespace BattleReplay
