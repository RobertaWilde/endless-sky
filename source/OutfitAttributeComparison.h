#pragma once

#include "Outfit.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>



// A single item that is currently installed. Counts are positive.
struct EquippedOutfit {
	const Outfit *outfit = nullptr;
	int64_t count = 1;
};



// A proposed change to an outfit loadout. A positive count installs items and
// a negative count removes them.
struct OutfitChange {
	const Outfit *outfit = nullptr;
	int64_t count = 1;
};



// A set bonus that is active when at least the required number of distinct
// member outfits are installed. Applied attributes are added once per active
// set.
struct OutfitSetBonus {
	std::string name;
	std::vector<const Outfit *> members;
	int64_t requiredCount = 0;
	Outfit effect;
};



enum class ComparisonIssueCode {
	MissingEquipment,
	InvalidCount,
	DuplicateEquipment,
	InvalidEquipmentData,
	Overflow,
	RemovalExceedsEquipped,
	BelowMinimum,
	AboveMaximum,
	MissingAttribute,
	InvalidAttribute,
	InvalidLimit,
	InvalidSetDefinition,
	DuplicateSetDefinition,
	DuplicateSetMember,
};



struct ComparisonIssue {
	ComparisonIssueCode code = ComparisonIssueCode::InvalidEquipmentData;
	std::string attribute;
	std::string equipment;
	std::string message;
};



struct ComparedAttribute {
	std::string_view attribute;
	double before = 0.;
	double after = 0.;
	double delta = 0.;
	bool beforePresent = false;
	bool afterPresent = false;
	// Exact values in Outfit's fixed-point representation.
	int64_t beforePrecise = 0;
	int64_t afterPrecise = 0;
};



struct ComparedSet {
	std::string name;
	int64_t beforeCount = 0;
	int64_t afterCount = 0;
	bool activeBefore = false;
	bool activeAfter = false;
};



// Optional validation rules. Limits are expressed in the same units that
// Outfit::Get() returns. Any rejected comparison still returns the calculated
// values, so a caller can display the would-be result alongside the rejection.
struct ComparisonOptions {
	std::vector<std::string> requiredAttributes;
	struct Limit {
		std::string attribute;
		std::optional<double> minimum;
		std::optional<double> maximum;
	};
	std::vector<Limit> limits;
	// Real game data always comes from Outfit::Load(). This can be enabled to
	// reject placeholder or otherwise undefined outfit records.
	bool requireDefinedOutfits = false;
	// By default only attributes whose value changes are returned. Enable this
	// to include the complete current and proposed attribute set.
	bool includeUnchangedAttributes = false;
};



struct AttributeComparisonResult {
	bool accepted = false;
	std::vector<ComparedAttribute> attributes;
	std::vector<ComparedSet> sets;
	std::vector<ComparisonIssue> issues;

	// Return nullptr if the attribute is not part of the comparison.
	const ComparedAttribute *Find(std::string_view attribute) const;
	double Before(std::string_view attribute, double fallback = 0.) const;
	double After(std::string_view attribute, double fallback = 0.) const;
	double Delta(std::string_view attribute, double fallback = 0.) const;
};



// Stateless comparison service for the equipment system. All state is local to
// a call: no per-loadout cache is retained between comparisons. Attribute
// values use the same precise aggregation as Ship::Attributes().
class OutfitAttributeComparison {
public:
	// Compare against an aggregate attribute block, such as Ship::Attributes().
	static AttributeComparisonResult Compare(const Outfit &baseline,
		const std::vector<OutfitChange> &changes,
		const ComparisonOptions &options = {});

	// Convenience wrapper for the common one-for-one replacement case.
	static AttributeComparisonResult Replace(const Outfit &baseline,
		const Outfit *removed, const Outfit *added,
		const ComparisonOptions &options = {});

	// Compare a loadout built from a ship's base attributes plus installed
	// outfits. This form can evaluate set bonuses in both the current and
	// proposed loadout.
	static AttributeComparisonResult CompareLoadout(const Outfit *baseAttributes,
		const std::vector<EquippedOutfit> &equipped,
		const std::vector<OutfitChange> &changes,
		const std::vector<OutfitSetBonus> &setBonuses = {},
		const ComparisonOptions &options = {});

	// Same as above without a separate base attribute block.
	static AttributeComparisonResult Compare(const std::vector<EquippedOutfit> &equipped,
		const std::vector<OutfitChange> &changes,
		const std::vector<OutfitSetBonus> &setBonuses = {},
		const ComparisonOptions &options = {});
};

using EquipmentAttributeComparison = OutfitAttributeComparison;
using AttributeComparison = OutfitAttributeComparison;
using OutfitComparison = OutfitAttributeComparison;
