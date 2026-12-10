#include "es-test.hpp"

#include "../../../source/OutfitAttributeComparison.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {
	Outfit MakeOutfit(const std::string &name,
		std::initializer_list<std::pair<const char *, double>> attributes)
	{
		Outfit outfit;
		outfit.SetTrueName(name);
		for(const auto &[attribute, value] : attributes)
			outfit.Set(attribute, value);
		return outfit;
	}



	bool HasIssue(const AttributeComparisonResult &result, ComparisonIssueCode code,
		const std::string &attribute = {})
	{
		for(const ComparisonIssue &issue : result.issues)
			if(issue.code == code && (attribute.empty() || issue.attribute == attribute))
				return true;
		return false;
	}
}



SCENARIO("Outfit attributes are compared for a one-for-one replacement", "[outfit][comparison]")
{
	GIVEN("a ship with an old armor installed")
	{
		const Outfit baseline = MakeOutfit("baseline", {{"hull", 100.}, {"hull protection", .10}});
		const Outfit oldArmor = MakeOutfit("old armor", {{"hull protection", .15}});
		const Outfit newArmor = MakeOutfit("new armor", {{"hull protection", .25}});

		WHEN("the old armor is replaced by the new armor")
		{
			const std::vector<OutfitChange> changes = {{&oldArmor, -1}, {&newArmor, 1}};
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(baseline, changes);

			THEN("the proposed total matches the effective aggregate")
			{
				REQUIRE(result.accepted);
				CHECK(result.Before("hull protection") == Catch::Approx(.10));
				CHECK(result.After("hull protection") == Catch::Approx(.20));
				CHECK(result.Delta("hull protection") == Catch::Approx(.10));
			}
		}
	}
}



SCENARIO("Multiple outfit copies are stacked in one comparison", "[outfit][comparison]")
{
	GIVEN("an empty attribute block")
	{
		const Outfit empty;
		const Outfit armor = MakeOutfit("stacking armor", {{"hull", 20.}});

		WHEN("three copies are installed")
		{
			const std::vector<OutfitChange> changes = {{&armor, 3}};
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(empty, changes);

			THEN("the total uses the full count")
			{
				REQUIRE(result.accepted);
				CHECK(result.After("hull") == Catch::Approx(60.));
				CHECK(result.Delta("hull") == Catch::Approx(60.));
			}
		}
	}
}



SCENARIO("Set bonuses activate and deactivate with the proposed loadout", "[outfit][comparison][set]")
{
	GIVEN("a three-piece set")
	{
		const Outfit base = MakeOutfit("set base", {{"hull", 100.}});
		const Outfit pieceA = MakeOutfit("set A", {{"hull", 10.}});
		const Outfit pieceB = MakeOutfit("set B", {{"hull", 10.}});
		const Outfit pieceC = MakeOutfit("set C", {{"hull", 10.}});

		Outfit setEffect;
		setEffect.Set("hull", 50.);
		const OutfitSetBonus set{"test set", {&pieceA, &pieceB, &pieceC}, 3, setEffect};

		WHEN("the third piece is added")
		{
			const std::vector<EquippedOutfit> equipped = {{&pieceA, 1}, {&pieceB, 1}};
			const std::vector<OutfitChange> changes = {{&pieceC, 1}};
			const AttributeComparisonResult result =
				OutfitAttributeComparison::CompareLoadout(&base, equipped, changes, {set});

			THEN("the set effect is included in the proposed total")
			{
				REQUIRE(result.accepted);
				REQUIRE(result.sets.size() == 1);
				CHECK_FALSE(result.sets[0].activeBefore);
				CHECK(result.sets[0].activeAfter);
				CHECK(result.Before("hull") == Catch::Approx(120.));
				CHECK(result.After("hull") == Catch::Approx(180.));
			}
		}

		WHEN("the third piece is removed")
		{
			const std::vector<EquippedOutfit> equipped = {{&pieceA, 1}, {&pieceB, 1}, {&pieceC, 1}};
			const std::vector<OutfitChange> changes = {{&pieceC, -1}};
			const AttributeComparisonResult result =
				OutfitAttributeComparison::CompareLoadout(&base, equipped, changes, {set});

			THEN("the set effect is removed from the proposed total")
			{
				REQUIRE(result.accepted);
				REQUIRE(result.sets.size() == 1);
				CHECK(result.sets[0].activeBefore);
				CHECK_FALSE(result.sets[0].activeAfter);
				CHECK(result.Before("hull") == Catch::Approx(180.));
				CHECK(result.After("hull") == Catch::Approx(120.));
			}
		}
	}
}



SCENARIO("An empty slot can be compared before an item is installed", "[outfit][comparison]")
{
	GIVEN("a ship with no equipment")
	{
		const Outfit base = MakeOutfit("empty base", {{"hull", 100.}});
		const Outfit armor = MakeOutfit("empty slot armor", {{"hull", 30.}});

		WHEN("an item is installed into the empty slot")
		{
			const std::vector<EquippedOutfit> equipped;
			const std::vector<OutfitChange> changes = {{&armor, 1}};
			const AttributeComparisonResult result =
				OutfitAttributeComparison::CompareLoadout(&base, equipped, changes);

			THEN("the comparison starts from the base values")
			{
				REQUIRE(result.accepted);
				CHECK(result.Before("hull") == Catch::Approx(100.));
				CHECK(result.After("hull") == Catch::Approx(130.));
			}
		}
	}
}



SCENARIO("Negative attributes are accepted only within their valid range", "[outfit][comparison][validation]")
{
	GIVEN("a ship with limited outfit space")
	{
		const Outfit base = MakeOutfit("space base", {{"outfit space", 20.}});
		const Outfit armor = MakeOutfit("space armor", {{"outfit space", -10.}});

		WHEN("the negative attribute remains valid")
		{
			const std::vector<OutfitChange> changes = {{&armor, 1}};
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(base, changes);

			THEN("the negative delta is reported")
			{
				REQUIRE(result.accepted);
				CHECK(result.Before("outfit space") == Catch::Approx(20.));
				CHECK(result.After("outfit space") == Catch::Approx(10.));
				CHECK(result.Delta("outfit space") == Catch::Approx(-10.));
			}
		}

		WHEN("the negative attribute would go below zero")
		{
			const Outfit smallBase = MakeOutfit("small space base", {{"outfit space", 5.}});
			const std::vector<OutfitChange> changes = {{&armor, 1}};
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(smallBase, changes);

			THEN("the comparison is rejected observably")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::BelowMinimum, "outfit space"));
			}
		}
	}
}



SCENARIO("Invalid or malicious equipment inputs are rejected without crashing", "[outfit][comparison][validation]")
{
	GIVEN("equipment data that would overflow")
	{
		Outfit tampered = MakeOutfit("tampered", {{"hull", 1.}});
		Dictionary<int64_t> &attributes =
			const_cast<Dictionary<int64_t> &>(tampered.Precise());
		attributes["hull"] = std::numeric_limits<int64_t>::max();

		WHEN("two copies are compared")
		{
			const Outfit empty;
			const std::vector<OutfitChange> changes = {{&tampered, 2}};
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(empty, changes);

			THEN("overflow is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::Overflow, "hull"));
			}
		}
	}

	GIVEN("a change list with the same equipment twice")
	{
		const Outfit empty;
		const Outfit armor = MakeOutfit("duplicate armor", {{"hull", 10.}});
		const std::vector<OutfitChange> changes = {{&armor, 1}, {&armor, 2}};

		WHEN("the changes are compared")
		{
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(empty, changes);

			THEN("the duplicate is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::DuplicateEquipment));
			}
		}
	}

	GIVEN("a loadout with the same equipment twice")
	{
		const Outfit armor = MakeOutfit("duplicate equipped armor", {{"hull", 10.}});
		const std::vector<EquippedOutfit> equipped = {{&armor, 1}, {&armor, 2}};

		WHEN("the loadout is compared")
		{
			const AttributeComparisonResult result =
				OutfitAttributeComparison::CompareLoadout(nullptr, equipped, {});

			THEN("the duplicate is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::DuplicateEquipment));
			}
		}
	}

	GIVEN("a removal larger than the equipped count")
	{
		const Outfit armor = MakeOutfit("over-removal armor", {{"hull", 10.}});
		const std::vector<EquippedOutfit> equipped = {{&armor, 1}};
		const std::vector<OutfitChange> changes = {{&armor, -2}};

		WHEN("the loadout is compared")
		{
			const AttributeComparisonResult result =
				OutfitAttributeComparison::CompareLoadout(nullptr, equipped, changes);

			THEN("the invalid removal is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::RemovalExceedsEquipped));
			}
		}
	}

	GIVEN("an over-cap bonus")
	{
		const Outfit base = MakeOutfit("cap base", {{"hull", 250.}});
		const Outfit bonus = MakeOutfit("cap bonus", {{"hull", 100.}});
		ComparisonOptions options;
		options.limits.push_back(ComparisonOptions::Limit{"hull", std::nullopt, 300.});
		const std::vector<OutfitChange> changes = {{&bonus, 1}};

		WHEN("the bonus is compared")
		{
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(base, changes, options);

			THEN("the cap violation is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::AboveMaximum, "hull"));
			}
		}
	}

	GIVEN("a required attribute that is not present")
	{
		const Outfit base = MakeOutfit("missing base", {{"hull", 100.}});
		ComparisonOptions options;
		options.requiredAttributes.push_back("shield");
		const std::vector<OutfitChange> changes;

		WHEN("the comparison is requested")
		{
			const AttributeComparisonResult result = OutfitAttributeComparison::Compare(base, changes, options);

			THEN("the missing attribute is reported")
			{
				CHECK_FALSE(result.accepted);
				CHECK(HasIssue(result, ComparisonIssueCode::MissingAttribute, "shield"));
			}
		}
	}
}



SCENARIO("One hundred players compare loadouts concurrently", "[outfit][comparison][concurrency]")
{
	GIVEN("shared immutable equipment data")
	{
		const Outfit armor = MakeOutfit("concurrent armor", {{"hull", 10.}});
		const Outfit base = MakeOutfit("concurrent base", {{"hull", 100.}});
		constexpr int PLAYERS = 100;
		std::atomic<int> failures = 0;
		std::vector<std::thread> workers;
		workers.reserve(PLAYERS);

		for(int player = 0; player < PLAYERS; ++player)
		{
			workers.emplace_back([&, player]()
			{
				Outfit playerBase = base;
				playerBase.Set("hull", 100. + player);
				const std::vector<OutfitChange> changes = {{&armor, 1}};
				const AttributeComparisonResult result =
					OutfitAttributeComparison::Compare(playerBase, changes);
				if(!result.accepted || std::abs(result.After("hull") - (110. + player)) > 1.e-9)
					++failures;
			});
		}

		for(std::thread &worker : workers)
			worker.join();

		THEN("no comparison crosses player data")
		{
			CHECK(failures.load() == 0);
		}
	}
}
