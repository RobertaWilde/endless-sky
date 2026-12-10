#include "OutfitAttributeComparison.h"

#include "StringInterner.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

using namespace std;

namespace {
	// This must match Outfit's fixed-point representation.
	constexpr int64_t ATTRIBUTE_SCALE = 10000;
	using AttributeEntry = pair<const char *, int64_t>;



	string EquipmentName(const Outfit *outfit)
	{
		if(!outfit)
			return "<null>";
		if(!outfit->DisplayName().empty())
			return outfit->DisplayName();
		if(!outfit->TrueName().empty())
			return outfit->TrueName();
		return "<unnamed>";
	}



	void AddIssue(vector<ComparisonIssue> &issues, ComparisonIssueCode code,
		string attribute, string equipment, string message)
	{
		issues.emplace_back(ComparisonIssue{
			code, std::move(attribute), std::move(equipment), std::move(message)});
	}



	bool CheckedMultiply(int64_t lhs, int64_t rhs, int64_t &result)
	{
		if(!lhs || !rhs)
		{
			result = 0;
			return true;
		}

		constexpr int64_t MAX = numeric_limits<int64_t>::max();
		constexpr int64_t MIN = numeric_limits<int64_t>::min();
		if(lhs > 0)
		{
			if(rhs > 0)
			{
				if(lhs > MAX / rhs)
					return false;
			}
			else if(rhs < MIN / lhs)
				return false;
		}
		else
		{
			if(rhs > 0)
			{
				if(lhs < MIN / rhs)
					return false;
			}
			else if(rhs < MAX / lhs)
				return false;
		}

		result = lhs * rhs;
		return true;
	}



	bool CheckedAdd(int64_t lhs, int64_t rhs, int64_t &result)
	{
		constexpr int64_t MAX = numeric_limits<int64_t>::max();
		constexpr int64_t MIN = numeric_limits<int64_t>::min();
		if((rhs > 0 && lhs > MAX - rhs) || (rhs < 0 && lhs < MIN - rhs))
			return false;

		result = lhs + rhs;
		return true;
	}



	class AttributeStore {
	public:
		using iterator = vector<AttributeEntry>::iterator;
		using const_iterator = vector<AttributeEntry>::const_iterator;

		iterator begin() { return entries.begin(); }
		iterator end() { return entries.end(); }
		const_iterator begin() const { return entries.begin(); }
		const_iterator end() const { return entries.end(); }

		void Reserve(size_t count)
		{
			entries.reserve(count);
		}

		bool Add(const Outfit &outfit, int64_t count, string &badAttribute, string &reason)
		{
			for(const auto &[name, value] : outfit.Precise())
			{
				int64_t product = 0;
				if(!CheckedMultiply(value, count, product))
				{
					badAttribute = name;
					reason = "multiplying its value by " + to_string(count) + " overflows";
					return false;
				}

				iterator it = Find(name);
				if(it != entries.end() && !strcmp(it->first, name))
				{
					int64_t sum = 0;
					if(!CheckedAdd(it->second, product, sum))
					{
						badAttribute = name;
						reason = "adding its value to the existing total overflows";
						return false;
					}
				}
			}

			for(const auto &[name, value] : outfit.Precise())
			{
				const int64_t product = value * count;
				iterator it = Find(name);
				if(it == entries.end() || strcmp(it->first, name) != 0)
					entries.emplace(it, name, product);
				else
					it->second += product;
			}
			return true;
		}

		int64_t Get(const char *attribute) const
		{
			const const_iterator it = Find(attribute);
			return it != entries.end() && !strcmp(it->first, attribute) ? it->second : 0;
		}

	private:
		iterator Find(const char *attribute)
		{
			return lower_bound(entries.begin(), entries.end(), attribute,
				[](const AttributeEntry &entry, const char *key)
				{
					return strcmp(entry.first, key) < 0;
				});
		}

		const_iterator Find(const char *attribute) const
		{
			return lower_bound(entries.begin(), entries.end(), attribute,
				[](const AttributeEntry &entry, const char *key)
				{
					return strcmp(entry.first, key) < 0;
				});
		}

		vector<AttributeEntry> entries;
	};



	bool ValidateOutfit(const Outfit *outfit, const string &context, bool requireDefined,
		vector<ComparisonIssue> &issues)
	{
		if(!outfit)
		{
			AddIssue(issues, ComparisonIssueCode::MissingEquipment, {}, context,
				"A null outfit pointer was supplied.");
			return false;
		}

		if(requireDefined && !outfit->IsDefined())
		{
			AddIssue(issues, ComparisonIssueCode::InvalidEquipmentData, {}, EquipmentName(outfit),
				"The outfit has not been loaded from game data.");
			return false;
		}

		const char *previous = nullptr;
		bool valid = true;
		for(const auto &[name, value] : outfit->Precise())
		{
			if(!name || !*name)
			{
				AddIssue(issues, ComparisonIssueCode::InvalidEquipmentData, {}, EquipmentName(outfit),
					"The outfit contains an empty attribute name.");
				valid = false;
			}
			else if(previous && strcmp(previous, name) >= 0)
			{
				AddIssue(issues, ComparisonIssueCode::InvalidEquipmentData, name, EquipmentName(outfit),
					"The outfit contains duplicate or unordered attribute data.");
				valid = false;
			}
			previous = name;
		}
		return valid;
	}



	struct PreparedChange {
		const Outfit *outfit = nullptr;
		int64_t count = 0;
	};



	bool FindPointer(const vector<const Outfit *> &items, const Outfit *outfit)
	{
		return find(items.begin(), items.end(), outfit) != items.end();
	}



	int64_t EquippedCount(const vector<EquippedOutfit> &equipped, const Outfit *outfit)
	{
		for(const EquippedOutfit &item : equipped)
			if(item.outfit == outfit)
				return item.count;
		return 0;
	}



	int64_t ChangedCount(const vector<PreparedChange> &changes, const Outfit *outfit)
	{
		for(const PreparedChange &change : changes)
			if(change.outfit == outfit)
				return change.count;
		return 0;
	}



	int64_t SetPieceCount(const OutfitSetBonus &set, const vector<EquippedOutfit> &equipped,
		const vector<PreparedChange> &changes)
	{
		int64_t count = 0;
		for(const Outfit *member : set.members)
		{
			int64_t total = 0;
			if(!CheckedAdd(EquippedCount(equipped, member), ChangedCount(changes, member), total))
				continue;
			if(total > 0)
				++count;
		}
		return count;
	}



	bool ValidateSet(const OutfitSetBonus &set, vector<ComparisonIssue> &issues,
		const vector<string> &setNames, const ComparisonOptions &options)
	{
		if(set.name.empty())
		{
			AddIssue(issues, ComparisonIssueCode::InvalidSetDefinition, {}, "<unnamed set>",
				"A set bonus must have a non-empty name.");
			return false;
		}
		if(find(setNames.begin(), setNames.end(), set.name) != setNames.end())
		{
			AddIssue(issues, ComparisonIssueCode::DuplicateSetDefinition, {}, set.name,
				"Another set bonus already uses this name.");
			return false;
		}
		if(set.requiredCount <= 0 || set.requiredCount > static_cast<int64_t>(set.members.size()))
		{
			AddIssue(issues, ComparisonIssueCode::InvalidSetDefinition, {}, set.name,
				"The required piece count must be positive and no greater than the number of set members.");
			return false;
		}

		vector<const Outfit *> members;
		for(const Outfit *member : set.members)
		{
			if(!member)
			{
				AddIssue(issues, ComparisonIssueCode::MissingEquipment, {}, set.name,
					"The set contains a null outfit pointer.");
				return false;
			}
			if(find(members.begin(), members.end(), member) != members.end())
			{
				AddIssue(issues, ComparisonIssueCode::DuplicateSetMember, {}, set.name,
					"The set contains the same outfit more than once.");
				return false;
			}
			if(!ValidateOutfit(member, "set member in \"" + set.name + "\"",
					options.requireDefinedOutfits, issues))
				return false;
			members.push_back(member);
		}
		return ValidateOutfit(&set.effect, "effect of set \"" + set.name + "\"", false, issues);
	}



	const ComparedAttribute *FindAttribute(const vector<ComparedAttribute> &attributes, string_view name)
	{
		for(const ComparedAttribute &attribute : attributes)
			if(attribute.attribute == name)
				return &attribute;
		return nullptr;
	}



	const char *FindAttributeKey(const Outfit &outfit, const char *name)
	{
		const auto begin = outfit.Precise().begin();
		const auto end = outfit.Precise().end();
		const auto it = lower_bound(begin, end, name,
			[](const AttributeEntry &entry, const char *key)
			{
				return strcmp(entry.first, key) < 0;
			});
		return it != end && !strcmp(it->first, name) ? it->first : nullptr;
	}



	void AppendAttributes(const AttributeStore &before, const AttributeStore &after,
		bool includeUnchanged, vector<ComparedAttribute> &result)
	{
		auto bit = before.begin();
		auto ait = after.begin();
		while(bit != before.end() || ait != after.end())
		{
			ComparedAttribute attribute;
			if(ait == after.end() || (bit != before.end() && strcmp(bit->first, ait->first) < 0))
			{
				attribute.attribute = bit->first;
				attribute.before = static_cast<double>(bit->second) / ATTRIBUTE_SCALE;
				attribute.beforePrecise = bit->second;
				attribute.beforePresent = true;
				++bit;
			}
			else if(bit == before.end() || strcmp(ait->first, bit->first) < 0)
			{
				attribute.attribute = ait->first;
				attribute.after = static_cast<double>(ait->second) / ATTRIBUTE_SCALE;
				attribute.afterPrecise = ait->second;
				attribute.afterPresent = true;
				++ait;
			}
			else
			{
				attribute.attribute = bit->first;
				attribute.before = static_cast<double>(bit->second) / ATTRIBUTE_SCALE;
				attribute.after = static_cast<double>(ait->second) / ATTRIBUTE_SCALE;
				attribute.beforePrecise = bit->second;
				attribute.afterPrecise = ait->second;
				attribute.beforePresent = true;
				attribute.afterPresent = true;
				++bit;
				++ait;
			}
			attribute.delta = attribute.after - attribute.before;
			if(includeUnchanged || attribute.beforePresent != attribute.afterPresent ||
					attribute.beforePrecise != attribute.afterPrecise)
				result.emplace_back(std::move(attribute));
		}
	}



	void AppendDelta(const Outfit &baseline, bool baselineValid, const AttributeStore &delta,
		const ComparisonOptions &options, vector<ComparisonIssue> &issues,
		vector<ComparedAttribute> &attributes)
	{
		for(const AttributeEntry &entry : delta)
		{
			ComparedAttribute attribute;
			attribute.attribute = entry.first;
			if(!baselineValid)
				continue;

			const char *baselineKey = FindAttributeKey(baseline, entry.first);
			attribute.beforePresent = baselineKey != nullptr;
			if(attribute.beforePresent)
			{
				attribute.beforePrecise = baseline.GetPrecise(baselineKey);
				attribute.before = static_cast<double>(attribute.beforePrecise) / ATTRIBUTE_SCALE;
			}

			int64_t afterPrecise = 0;
			if(!CheckedAdd(attribute.beforePrecise, entry.second, afterPrecise))
			{
				AddIssue(issues, ComparisonIssueCode::Overflow, entry.first, {},
					"Calculating \"" + string(entry.first) + "\" overflows.");
				continue;
			}

			attribute.afterPrecise = afterPrecise;
			attribute.after = static_cast<double>(afterPrecise) / ATTRIBUTE_SCALE;
			attribute.afterPresent = true;
			attribute.delta = attribute.after - attribute.before;
			if(attribute.beforePresent != attribute.afterPresent ||
					attribute.beforePrecise != attribute.afterPrecise)
				attributes.emplace_back(std::move(attribute));
		}

		for(const string &name : options.requiredAttributes)
		{
			if(name.empty() || FindAttribute(attributes, name) || !baselineValid)
				continue;

			const char *key = FindAttributeKey(baseline, name.c_str());
			if(!key)
				continue;
			const int64_t value = baseline.GetPrecise(key);
			ComparedAttribute attribute;
			attribute.attribute = key;
			attribute.before = attribute.after = static_cast<double>(value) / ATTRIBUTE_SCALE;
			attribute.beforePresent = attribute.afterPresent = true;
			attribute.beforePrecise = attribute.afterPrecise = value;
			attributes.emplace_back(std::move(attribute));
		}

		for(const ComparisonOptions::Limit &limit : options.limits)
		{
			if(limit.attribute.empty() || FindAttribute(attributes, limit.attribute) || !baselineValid)
				continue;

			const char *key = FindAttributeKey(baseline, limit.attribute.c_str());
			if(!key)
				continue;
			const int64_t value = baseline.GetPrecise(key);
			ComparedAttribute attribute;
			attribute.attribute = key;
			attribute.before = attribute.after = static_cast<double>(value) / ATTRIBUTE_SCALE;
			attribute.beforePresent = attribute.afterPresent = true;
			attribute.beforePrecise = attribute.afterPrecise = value;
			attributes.emplace_back(std::move(attribute));
		}
	}



	void ValidateResult(bool isAutomaton,
		const ComparisonOptions &options, vector<ComparisonIssue> &issues,
		vector<ComparedAttribute> &attributes)
	{
		for(const ComparedAttribute &attribute : attributes)
		{
			const bool changed = attribute.beforePresent != attribute.afterPresent ||
				attribute.beforePrecise != attribute.afterPrecise;
			if(!changed)
				continue;

			const optional<int64_t> minimum = Outfit::LowerLimitPrecise(string(attribute.attribute), isAutomaton);
			if(minimum.has_value())
			{
				if(attribute.afterPrecise < minimum.value())
					AddIssue(issues, ComparisonIssueCode::BelowMinimum, string(attribute.attribute), {},
						"The resulting value of " + string(attribute.attribute) + " is below its minimum of "
						+ to_string(static_cast<double>(minimum.value()) / ATTRIBUTE_SCALE) + '.');
			}
		}

		for(const ComparisonOptions::Limit &limit : options.limits)
		{
			if(limit.attribute.empty())
			{
				AddIssue(issues, ComparisonIssueCode::InvalidLimit, {}, {},
					"A comparison limit has an empty attribute name.");
				continue;
			}
			if((limit.minimum.has_value() && !isfinite(limit.minimum.value())) ||
					(limit.maximum.has_value() && !isfinite(limit.maximum.value())) ||
					(limit.minimum.has_value() && limit.maximum.has_value() &&
						limit.minimum.value() > limit.maximum.value()))
			{
				AddIssue(issues, ComparisonIssueCode::InvalidLimit, limit.attribute, {},
					"The configured comparison limit is invalid.");
				continue;
			}

			const ComparedAttribute *attribute = FindAttribute(attributes, limit.attribute);
			const double value = attribute ? attribute->after : 0.;
			if(limit.minimum.has_value() && value < limit.minimum.value())
				AddIssue(issues, ComparisonIssueCode::BelowMinimum, limit.attribute, {},
					"The resulting value of " + limit.attribute + " is below the configured minimum.");
			if(limit.maximum.has_value() && value > limit.maximum.value())
				AddIssue(issues, ComparisonIssueCode::AboveMaximum, limit.attribute, {},
					"The resulting value of " + limit.attribute + " is above the configured maximum.");
		}

		for(const string &name : options.requiredAttributes)
		{
			if(name.empty())
			{
				AddIssue(issues, ComparisonIssueCode::InvalidAttribute, {}, {},
					"A required attribute has an empty name.");
				continue;
			}
			if(!FindAttribute(attributes, name))
			{
				AddIssue(issues, ComparisonIssueCode::MissingAttribute, name, {},
					"The required attribute is present in neither the current nor the proposed loadout.");
				attributes.emplace_back(ComparedAttribute{StringInterner::Intern(name)});
			}
		}
	}



	AttributeComparisonResult Finish(const AttributeStore &before, const AttributeStore &after,
		const vector<ComparedSet> &sets, const ComparisonOptions &options,
		vector<ComparisonIssue> issues)
	{
		AttributeComparisonResult result;
		AppendAttributes(before, after, options.includeUnchangedAttributes, result.attributes);
		ValidateResult(after.Get("automaton") != 0, options, issues, result.attributes);
		result.sets = sets;
		result.issues = std::move(issues);
		result.accepted = result.issues.empty();
		return result;
	}
}



const ComparedAttribute *AttributeComparisonResult::Find(string_view attribute) const
{
	return FindAttribute(attributes, attribute);
}



double AttributeComparisonResult::Before(string_view attribute, double fallback) const
{
	const ComparedAttribute *found = Find(attribute);
	return found && found->beforePresent ? found->before : fallback;
}



double AttributeComparisonResult::After(string_view attribute, double fallback) const
{
	const ComparedAttribute *found = Find(attribute);
	return found && found->afterPresent ? found->after : fallback;
}



double AttributeComparisonResult::Delta(string_view attribute, double fallback) const
{
	const ComparedAttribute *found = Find(attribute);
	return found ? found->delta : fallback;
}



AttributeComparisonResult OutfitAttributeComparison::Compare(const Outfit &baseline,
	const std::vector<OutfitChange> &changes, const ComparisonOptions &options)
{
	vector<ComparisonIssue> issues;
	const bool baselineValid = (options.requireDefinedOutfits || options.includeUnchangedAttributes)
		? ValidateOutfit(&baseline, "baseline attributes", options.requireDefinedOutfits, issues)
		: true;

	if(!options.includeUnchangedAttributes)
	{
		size_t expectedAttributes = options.requiredAttributes.size() + options.limits.size();
		for(const OutfitChange &change : changes)
			if(change.outfit)
				expectedAttributes += static_cast<size_t>(
					distance(change.outfit->Precise().begin(), change.outfit->Precise().end()));

		AttributeStore delta;
		delta.Reserve(expectedAttributes);

		for(size_t i = 0; i < changes.size(); ++i)
		{
			const OutfitChange &change = changes[i];
			if(!ValidateOutfit(change.outfit, "proposed change", options.requireDefinedOutfits, issues))
				continue;
			if(!change.count || change.count == numeric_limits<int64_t>::min())
			{
				AddIssue(issues, ComparisonIssueCode::InvalidCount, {}, EquipmentName(change.outfit),
					"An outfit change must have a non-zero count in the supported range.");
				continue;
			}
			bool duplicate = false;
			for(size_t j = 0; j < i; ++j)
				if(changes[j].outfit == change.outfit)
					duplicate = true;
			if(duplicate)
			{
				AddIssue(issues, ComparisonIssueCode::DuplicateEquipment, {}, EquipmentName(change.outfit),
					"The same outfit appears in more than one change. Combine the counts into one change.");
				continue;
			}

			string badAttribute;
			string reason;
			if(!delta.Add(*change.outfit, change.count, badAttribute, reason))
				AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, EquipmentName(change.outfit),
					"Calculating \"" + badAttribute + "\" for \"" + EquipmentName(change.outfit)
					+ "\" failed because " + reason + '.');
		}

		AttributeComparisonResult result;
		result.attributes.reserve(expectedAttributes);
		AppendDelta(baseline, baselineValid, delta, options, issues, result.attributes);
		int64_t automaton = baselineValid ? baseline.GetPrecise("automaton") : 0;
		CheckedAdd(automaton, delta.Get("automaton"), automaton);
		ValidateResult(automaton != 0, options, issues, result.attributes);
		result.issues = std::move(issues);
		result.accepted = result.issues.empty();
		return result;
	}

	AttributeStore before;
	if(baselineValid)
	{
		string badAttribute;
		string reason;
		if(!before.Add(baseline, 1, badAttribute, reason))
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, "baseline attributes",
				"Calculating \"" + badAttribute + "\" for the baseline failed because " + reason + '.');
	}

	AttributeStore after = before;
	vector<const Outfit *> seen;
	for(const OutfitChange &change : changes)
	{
		if(!ValidateOutfit(change.outfit, "proposed change", options.requireDefinedOutfits, issues))
			continue;
		if(!change.count || change.count == numeric_limits<int64_t>::min())
		{
			AddIssue(issues, ComparisonIssueCode::InvalidCount, {}, EquipmentName(change.outfit),
				"An outfit change must have a non-zero count in the supported range.");
			continue;
		}
		if(FindPointer(seen, change.outfit))
		{
			AddIssue(issues, ComparisonIssueCode::DuplicateEquipment, {}, EquipmentName(change.outfit),
				"The same outfit appears in more than one change. Combine the counts into one change.");
			continue;
		}
		seen.push_back(change.outfit);

		string badAttribute;
		string reason;
		if(!after.Add(*change.outfit, change.count, badAttribute, reason))
		{
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, EquipmentName(change.outfit),
				"Calculating \"" + badAttribute + "\" for \"" + EquipmentName(change.outfit)
				+ "\" failed because " + reason + '.');
		}
	}

	return Finish(before, after, {}, options, std::move(issues));
}



AttributeComparisonResult OutfitAttributeComparison::Replace(const Outfit &baseline,
	const Outfit *removed, const Outfit *added, const ComparisonOptions &options)
{
	vector<OutfitChange> changes;
	if(removed)
		changes.push_back(OutfitChange{removed, -1});
	if(added)
		changes.push_back(OutfitChange{added, 1});
	return Compare(baseline, changes, options);
}



AttributeComparisonResult OutfitAttributeComparison::CompareLoadout(const Outfit *baseAttributes,
	const std::vector<EquippedOutfit> &equipped, const std::vector<OutfitChange> &changes,
	const std::vector<OutfitSetBonus> &setBonuses, const ComparisonOptions &options)
{
	vector<ComparisonIssue> issues;
	AttributeStore before;
	if(baseAttributes && ValidateOutfit(baseAttributes, "base attributes", options.requireDefinedOutfits, issues))
	{
		string badAttribute;
		string reason;
		if(!before.Add(*baseAttributes, 1, badAttribute, reason))
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, "base attributes",
				"Calculating \"" + badAttribute + "\" for the base attributes failed because " + reason + '.');
	}

	vector<EquippedOutfit> validEquipped;
	vector<const Outfit *> seen;
	for(const EquippedOutfit &item : equipped)
	{
		if(!ValidateOutfit(item.outfit, "equipped outfit", options.requireDefinedOutfits, issues))
			continue;
		if(item.count <= 0)
		{
			AddIssue(issues, ComparisonIssueCode::InvalidCount, {}, EquipmentName(item.outfit),
				"An equipped outfit must have a positive count.");
			continue;
		}
		if(FindPointer(seen, item.outfit))
		{
			AddIssue(issues, ComparisonIssueCode::DuplicateEquipment, {}, EquipmentName(item.outfit),
				"The same outfit appears in more than one equipped entry. Combine the counts into one entry.");
			continue;
		}
		seen.push_back(item.outfit);

		string badAttribute;
		string reason;
		if(!before.Add(*item.outfit, item.count, badAttribute, reason))
		{
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, EquipmentName(item.outfit),
				"Calculating \"" + badAttribute + "\" for \"" + EquipmentName(item.outfit)
				+ "\" failed because " + reason + '.');
			continue;
		}
		validEquipped.push_back(item);
	}

	AttributeStore after = before;
	vector<PreparedChange> prepared;
	seen.clear();
	for(const OutfitChange &change : changes)
	{
		if(!ValidateOutfit(change.outfit, "proposed change", options.requireDefinedOutfits, issues))
			continue;
		if(!change.count || change.count == numeric_limits<int64_t>::min())
		{
			AddIssue(issues, ComparisonIssueCode::InvalidCount, {}, EquipmentName(change.outfit),
				"An outfit change must have a non-zero count in the supported range.");
			continue;
		}
		if(FindPointer(seen, change.outfit))
		{
			AddIssue(issues, ComparisonIssueCode::DuplicateEquipment, {}, EquipmentName(change.outfit),
				"The same outfit appears in more than one change. Combine the counts into one change.");
			continue;
		}
		seen.push_back(change.outfit);

		AttributeStore candidate = after;
		string badAttribute;
		string reason;
		if(!candidate.Add(*change.outfit, change.count, badAttribute, reason))
		{
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, EquipmentName(change.outfit),
				"Calculating \"" + badAttribute + "\" for \"" + EquipmentName(change.outfit)
				+ "\" failed because " + reason + '.');
			continue;
		}

		int64_t resultingCount = 0;
		if(!CheckedAdd(EquippedCount(validEquipped, change.outfit), change.count, resultingCount))
		{
			AddIssue(issues, ComparisonIssueCode::Overflow, {}, EquipmentName(change.outfit),
				"The resulting equipped count overflows.");
			continue;
		}
		if(resultingCount < 0)
		{
			AddIssue(issues, ComparisonIssueCode::RemovalExceedsEquipped, {}, EquipmentName(change.outfit),
				"The change removes more copies than are currently installed.");
			continue;
		}

		after = std::move(candidate);
		prepared.push_back(PreparedChange{change.outfit, change.count});
	}

	vector<ComparedSet> sets;
	vector<OutfitSetBonus> validSets;
	vector<string> setNames;
	for(const OutfitSetBonus &set : setBonuses)
	{
		if(!ValidateSet(set, issues, setNames, options))
			continue;

		const int64_t beforeCount = SetPieceCount(set, validEquipped, {});
		const int64_t afterCount = SetPieceCount(set, validEquipped, prepared);
		sets.push_back(ComparedSet{set.name, beforeCount, afterCount,
			beforeCount >= set.requiredCount, afterCount >= set.requiredCount});
		validSets.push_back(set);
		setNames.push_back(set.name);
	}

	AttributeStore beforeWithSets = before;
	for(size_t i = 0; i < validSets.size(); ++i)
	{
		const OutfitSetBonus &set = validSets[i];
		const ComparedSet &state = sets[i];
		if(!state.activeBefore)
			continue;
		string badAttribute;
		string reason;
		if(!beforeWithSets.Add(set.effect, 1, badAttribute, reason))
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, set.name,
				"Applying set \"" + set.name + "\" failed because " + reason + '.');
	}

	AttributeStore afterWithSets = after;
	for(size_t i = 0; i < validSets.size(); ++i)
	{
		const OutfitSetBonus &set = validSets[i];
		const ComparedSet &state = sets[i];
		if(!state.activeAfter)
			continue;
		string badAttribute;
		string reason;
		if(!afterWithSets.Add(set.effect, 1, badAttribute, reason))
			AddIssue(issues, ComparisonIssueCode::Overflow, badAttribute, set.name,
				"Applying set \"" + set.name + "\" failed because " + reason + '.');
	}

	return Finish(beforeWithSets, afterWithSets, sets, options, std::move(issues));
}



AttributeComparisonResult OutfitAttributeComparison::Compare(const std::vector<EquippedOutfit> &equipped,
	const std::vector<OutfitChange> &changes, const std::vector<OutfitSetBonus> &setBonuses,
	const ComparisonOptions &options)
{
	return CompareLoadout(nullptr, equipped, changes, setBonuses, options);
}
