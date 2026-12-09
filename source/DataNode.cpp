/* DataNode.cpp
Copyright (c) 2014 by Michael Zahniser

Endless Sky is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later version.

Endless Sky is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program. If not, see <https://www.gnu.org/licenses/>.
*/

#include "DataNode.h"

#include "DataWriter.h"
#include "Logger.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>

using namespace std;



namespace {
	// Map a decimal token that std::from_chars rejects as out of range to the
	// IEEE-754 result that every platform agrees on. This is only reached for
	// extreme exponents; ordinary save values take the exact fast path below.
	double ParseOutOfRangeNumber(const string &token)
	{
		const bool negative = !token.empty() && token[0] == '-';

		size_t pos = (token[0] == '-' || token[0] == '+') ? 1 : 0;
		size_t mantissaDigits = 0;
		size_t digitsAfterPoint = 0;
		size_t firstSignificant = 0;
		bool foundSignificant = false;

		while(pos < token.size() && token[pos] >= '0' && token[pos] <= '9')
		{
			if(token[pos] != '0' && !foundSignificant)
			{
				foundSignificant = true;
				firstSignificant = mantissaDigits;
			}
			++mantissaDigits;
			++pos;
		}
		if(pos < token.size() && token[pos] == '.')
		{
			++pos;
			while(pos < token.size() && token[pos] >= '0' && token[pos] <= '9')
			{
				if(token[pos] != '0' && !foundSignificant)
				{
					foundSignificant = true;
					firstSignificant = mantissaDigits;
				}
				++mantissaDigits;
				++digitsAfterPoint;
				++pos;
			}
		}

		int64_t exponent = 0;
		if(pos < token.size() && (token[pos] == 'e' || token[pos] == 'E'))
		{
			++pos;
			int64_t exponentSign = 1;
			if(pos < token.size() && (token[pos] == '-' || token[pos] == '+'))
			{
				if(token[pos] == '-')
					exponentSign = -1;
				++pos;
			}
			while(pos < token.size() && token[pos] >= '0' && token[pos] <= '9')
			{
				// Only the sign of a very large exponent matters for the
				// overflow/underflow classification, so saturate instead of
				// risking signed integer overflow on an absurd digit run.
				if(exponent < 1000000)
					exponent = exponent * 10 + (token[pos] - '0');
				++pos;
			}
			exponent *= exponentSign;
		}

		// Order of magnitude of the first significant digit in scientific form.
		const int64_t order = exponent
			+ static_cast<int64_t>(mantissaDigits - 1 - firstSignificant)
			- static_cast<int64_t>(digitsAfterPoint);

		if(order >= 308)
			return copysign(numeric_limits<double>::infinity(), negative ? -1. : 1.);
		return copysign(0., negative ? -1. : 1.);
	}
}



// Construct a DataNode and remember what its parent is.
DataNode::DataNode(const DataNode *parent) noexcept(false)
	: parent(parent)
{
	// To avoid a lot of memory reallocation, have every node start out with
	// capacity for four tokens. This makes file loading slightly faster, at the
	// cost of DataFiles taking up a bit more memory.
	tokens.reserve(4);
}



// Copy constructor.
DataNode::DataNode(const DataNode &other)
	: children(other.children), tokens(other.tokens), lineNumber(other.lineNumber)
{
	Reparent();
}



// Copy assignment operator.
DataNode &DataNode::operator=(const DataNode &other)
{
	if(this == &other)
		return *this;
	children = other.children;
	tokens = other.tokens;
	lineNumber = other.lineNumber;
	Reparent();
	return *this;
}



DataNode::DataNode(DataNode &&other) noexcept
	: children(std::move(other.children)), tokens(std::move(other.tokens)), lineNumber(other.lineNumber)
{
	Reparent();
}



DataNode &DataNode::operator=(DataNode &&other) noexcept
{
	children.swap(other.children);
	tokens.swap(other.tokens);
	lineNumber = other.lineNumber;
	Reparent();
	return *this;
}



// Get the number of tokens in this line of the data file.
int DataNode::Size() const noexcept
{
	return tokens.size();
}



// Get all tokens.
const vector<string> &DataNode::Tokens() const noexcept
{
	return tokens;
}



// Add tokens to the node.
void DataNode::AddToken(const string &token)
{
	tokens.emplace_back(token);
}



// Get the token at the given index. DataFile loading guarantees index 0 always exists.
// If the index is out of range, then this returns an empty string and prints an error.
const string &DataNode::Token(int index) const
{
	static const string ERROR;
	if(static_cast<size_t>(index) >= tokens.size())
	{
		PrintTrace("Requested token index (" + to_string(index) + ") is out of bounds:");
		return ERROR;
	}
	return tokens[index];
}



// Convert the token with the given index to a numerical value.
double DataNode::Value(int index) const
{
	// Check for empty strings and out-of-bounds indices.
	if(static_cast<size_t>(index) >= tokens.size() || tokens[index].empty())
		PrintTrace("Requested token index (" + to_string(index) + ") is out of bounds:");
	else if(!IsNumber(tokens[index]))
		PrintTrace("Cannot convert value \"" + tokens[index] + "\" to a number:");
	else
		return Value(tokens[index]);

	return 0.;
}



// Static helper function for any class which needs to parse string -> number.
double DataNode::Value(const string &token)
{
	// Allowed format: "[+-]?[0-9]*[.]?[0-9]*([eE][+-]?[0-9]*)?".
	if(!IsNumber(token))
	{
		Logger::Log("Cannot convert value \"" + token + "\" to a number.", Logger::Level::WARNING);
		return 0.;
	}

	// Parse through the standard library instead of accumulating the digits in
	// a fixed-width integer and scaling with pow(). from_chars uses the C
	// locale and rounds to the nearest representable double, so every platform
	// and compiler reads the same bits; it also cannot overflow while
	// accumulating a long digit run and is at least as fast as the old path.
	// Strip the leading sign ourselves because from_chars does not accept a
	// leading '+' on every standard library, and apply it to the parsed
	// magnitude (a sign flip is exact).
	const bool negative = !token.empty() && token[0] == '-';
	const char *begin = token.c_str();
	const char *end = begin + token.size();
	if(begin != end && (*begin == '-' || *begin == '+'))
		++begin;
	double value = 0.;
	const from_chars_result result = from_chars(begin, end, value);
	if(result.ec == errc{} && result.ptr == end)
		return negative ? -value : value;

	// Extreme exponents are reported as out of range without writing a value.
	if(result.ec == errc::result_out_of_range)
		return ParseOutOfRangeNumber(token);

	// IsNumber accepts a few empty forms such as "." or "e" that from_chars
	// rejects; preserve the historical zero result, including signed zero.
	return copysign(0., negative ? -1. : 1.);
}



// Check if the token at the given index is a number in a format that this
// class is able to parse.
bool DataNode::IsNumber(int index) const
{
	// Make sure this token exists and is not empty.
	if(static_cast<size_t>(index) >= tokens.size() || tokens[index].empty())
		return false;

	return IsNumber(tokens[index]);
}



bool DataNode::IsNumber(const string &token)
{
	bool hasDecimalPoint = false;
	bool hasExponent = false;
	bool isLeading = true;
	for(const char *it = token.c_str(); *it; ++it)
	{
		// If this is the start of the number or the exponent, it is allowed to
		// be a '-' or '+' sign.
		if(isLeading)
		{
			isLeading = false;
			if(*it == '-' || *it == '+')
				continue;
		}
		// If this is a decimal, it may or may not be allowed.
		if(*it == '.')
		{
			if(hasDecimalPoint || hasExponent)
				return false;
			hasDecimalPoint = true;
		}
		else if(*it == 'e' || *it == 'E')
		{
			if(hasExponent)
				return false;
			hasExponent = true;
			// At the start of an exponent, a '-' or '+' is allowed.
			isLeading = true;
		}
		else if(*it < '0' || *it > '9')
			return false;
	}
	return true;
}



// Convert the token at the given index to a boolean. This returns false
// and prints an error if the index is out of range or the token cannot
// be interpreted as a number.
bool DataNode::BoolValue(int index) const
{
	// Check for empty strings and out-of-bounds indices.
	if(static_cast<size_t>(index) >= tokens.size() || tokens[index].empty())
		PrintTrace("Requested token index (" + to_string(index) + ") is out of bounds:");
	else if(!IsBool(tokens[index]))
		PrintTrace("Cannot convert value \"" + tokens[index] + "\" to a boolean:");
	else
	{
		const string &token = tokens[index];
		return token == "true" || token == "1";
	}

	return false;
}



// Check if the token at the given index is a boolean, i.e. "true"/"1" or "false"/"0"
// as a string.
bool DataNode::IsBool(int index) const
{
	// Make sure this token exists and is not empty.
	if(static_cast<size_t>(index) >= tokens.size() || tokens[index].empty())
		return false;

	return IsBool(tokens[index]);
}



bool DataNode::IsBool(const string &token)
{
	return token == "true" || token == "1" || token == "false" || token == "0";
}



bool DataNode::IsConditionName(const string &token)
{
	// For now check if condition names start with an alphabetic character, and that is all we check for now.
	// Token "'" is required for backwards compatibility (used for illegal tokens).
	// Boolean keywords are not valid conditionNames, so we also check for that.
	return
		!token.empty() &&
		!IsBool(token) &&
		(
			(token == "'") ||
			(token[0] >= 'a' && token[0] <= 'z') ||
			(token[0] >= 'A' && token[0] <= 'Z')
		);
}



// Add a new child. The child's parent must be this node.
void DataNode::AddChild(const DataNode &child)
{
	children.emplace_back(child);
}



// Check if this node has any children.
bool DataNode::HasChildren() const noexcept
{
	return !children.empty();
}



// Iterator to the beginning of the list of children.
list<DataNode>::const_iterator DataNode::begin() const noexcept
{
	return children.begin();
}



// Iterator to the end of the list of children.
list<DataNode>::const_iterator DataNode::end() const noexcept
{
	return children.end();
}



// Print a message followed by a "trace" of this node and its parents.
int DataNode::PrintTrace(const string &message) const
{
	if(!message.empty())
		Logger::Log(message, Logger::Level::WARNING);

	// Recursively print all the parents of this node, so that the user can
	// trace it back to the right point in the file.
	size_t indent = 0;
	if(parent)
		indent = parent->PrintTrace() + 2;
	if(tokens.empty())
		return indent;

	// Convert this node back to tokenized text, with quotes used as necessary.
	string line = !parent ? "" : "L" + to_string(lineNumber) + ": ";
	line.append(string(indent, ' '));
	for(const string &token : tokens)
	{
		if(&token != &tokens.front())
			line += ' ';
		line += DataWriter::Quote(token);
	}
	Logger::Log(line + (message.empty() ? string{} : "\n"), Logger::Level::WARNING);

	// Tell the caller what indentation level we're at now.
	return indent;
}



// Adjust the parent pointers when a copy is made of a DataNode.
void DataNode::Reparent() noexcept
{
	for(DataNode &child : children)
	{
		child.parent = this;
		child.Reparent();
	}
}
