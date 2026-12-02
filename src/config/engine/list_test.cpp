//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: cfg::List (a list of numbers)
//
//==============================================================================
#include <gtest/gtest.h>

#include <config/engine/item.h>

#include <sstream>

namespace
{
	// <Ports><Port>80</Port><Port>443</Port></Ports>  <=>  "ports": [80, 443]
	struct Ports : public cfg::Item
	{
		std::vector<int> port_list;

	protected:
		void MakeList() override
		{
			Register<cfg::OmitJsonName>("Port", &port_list);
		}
	};

	struct Sample : public cfg::Item
	{
		Ports ports;

	protected:
		void MakeList() override
		{
			Register("Ports", &ports);
		}
	};

	Json::Value ParseJson(const char *text)
	{
		Json::Value json;
		std::istringstream(text) >> json;
		return json;
	}
}  // namespace

TEST(ConfigList, IntegerListIsReadFromJson)
{
	Sample sample;
	sample.SetItemName("Sample");
	sample.FromJson(ParseJson(R"({"ports": [80, 443]})"));

	EXPECT_EQ(sample.ports.port_list, (std::vector<int>{80, 443}));
}

TEST(ConfigList, IntegerListIsWrittenToJson)
{
	Sample sample;
	sample.SetItemName("Sample");
	sample.FromJson(ParseJson(R"({"ports": [80, 443]})"));

	auto json = sample.ToJson();

	ASSERT_TRUE(json["ports"].isArray());
	ASSERT_EQ(json["ports"].size(), 2u);
	EXPECT_EQ(json["ports"][0].asInt(), 80);
	EXPECT_EQ(json["ports"][1].asInt(), 443);
}

TEST(ConfigList, NumberAddedByCodeIsWrittenToJson)
{
	Sample sample;
	sample.SetItemName("Sample");
	sample.FromJson(ParseJson(R"({"ports": [80]})"));

	sample.ports.port_list.push_back(8080);

	auto json = sample.ToJson();

	ASSERT_EQ(json["ports"].size(), 2u);
	EXPECT_EQ(json["ports"][0].asInt(), 80);
	EXPECT_TRUE(json["ports"][1].isInt());
	EXPECT_EQ(json["ports"][1].asInt(), 8080);
}
