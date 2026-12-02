//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: cfg::Variant (a 64-bit number set to an item)
//
//==============================================================================
#include <gtest/gtest.h>

#include <config/engine/item.h>

#include <sstream>

namespace
{
	struct Sample : public cfg::Item
	{
		int64_t limit = 0;

	protected:
		void MakeList() override
		{
			Register("Limit", &limit);
		}
	};

	Json::Value ParseJson(const char *text)
	{
		Json::Value json;
		std::istringstream(text) >> json;
		return json;
	}
}  // namespace

TEST(ConfigVariant, NumberLargerThan32BitsIsKept)
{
	Sample sample;
	sample.SetItemName("Sample");
	sample.FromJson(ParseJson(R"({"limit": 5000000000})"));

	EXPECT_EQ(sample.limit, 5000000000LL);
}

TEST(ConfigVariant, NegativeNumberLargerThan32BitsIsKept)
{
	Sample sample;
	sample.SetItemName("Sample");
	sample.FromJson(ParseJson(R"({"limit": -5000000000})"));

	EXPECT_EQ(sample.limit, -5000000000LL);
}
