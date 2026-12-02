//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: cfg::ReadYaml, cfg::YamlLineIndex
//
//==============================================================================
#include <gtest/gtest.h>

#include <config/engine/yaml_reader.h>

namespace
{
	Json::Value Read(const std::string &text)
	{
		return cfg::ReadYaml("test.yaml", text);
	}

	// The message of the error that reading the text gives, empty when it is read
	std::string ReadError(const std::string &text)
	{
		try
		{
			Read(text);
		}
		catch (const cfg::ConfigError &error)
		{
			return error.What();
		}

		return "";
	}

	testing::AssertionResult Contains(const std::string &message, const std::string &part)
	{
		if (message.find(part) != std::string::npos)
		{
			return testing::AssertionSuccess();
		}

		return testing::AssertionFailure() << "\"" << message << "\" does not contain \"" << part << "\"";
	}
}  // namespace

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

TEST(ConfigYamlReader, EveryScalarStaysAsWritten)
{
	auto json = Read(
		"a: yes\n"
		"b: no\n"
		"c: 010\n"
		"d: 0x10\n"
		"e: 1e3\n"
		"f: \"80\"\n"
		"g: 80\n"
		"h: 3.0\n"
		"i: 2001-01-01\n"
		"j: true\n"
		"k: 'single'\n");

	const char *expected[][2] = {
		{"a", "yes"}, {"b", "no"}, {"c", "010"}, {"d", "0x10"}, {"e", "1e3"}, {"f", "80"}, {"g", "80"}, {"h", "3.0"}, {"i", "2001-01-01"}, {"j", "true"}, {"k", "single"}};

	for (const auto &pair : expected)
	{
		ASSERT_TRUE(json[pair[0]].isString()) << pair[0];
		EXPECT_EQ(json[pair[0]].asString(), pair[1]) << pair[0];
	}
}

TEST(ConfigYamlReader, EmptyAndNullPlainScalarsAreNull)
{
	auto json = Read(
		"a:\n"
		"b: ~\n"
		"c: null\n"
		"d: \"\"\n"
		"e: \"null\"\n"
		"f: '~'\n");

	EXPECT_TRUE(json["a"].isNull());
	EXPECT_TRUE(json["b"].isNull());
	EXPECT_TRUE(json["c"].isNull());

	// A quoted text is a text
	ASSERT_TRUE(json["d"].isString());
	EXPECT_EQ(json["d"].asString(), "");
	EXPECT_EQ(json["e"].asString(), "null");
	EXPECT_EQ(json["f"].asString(), "~");
}

TEST(ConfigYamlReader, CollectionsBecomeObjectsAndArrays)
{
	auto json = Read(
		"name: sample\n"
		"ports: [80, 443]\n"
		"tls: { cert: a.crt, key: a.key }\n"
		"hosts:\n"
		"  - name: first\n"
		"    domains:\n"
		"      - a.example.com\n"
		"      - \"*.example.com\"\n"
		"  - name: second\n"
		"empty_list: []\n"
		"empty_map: {}\n");

	ASSERT_TRUE(json.isObject());
	EXPECT_EQ(json["name"].asString(), "sample");

	ASSERT_TRUE(json["ports"].isArray());
	ASSERT_EQ(json["ports"].size(), 2u);
	EXPECT_EQ(json["ports"][1].asString(), "443");

	ASSERT_TRUE(json["tls"].isObject());
	EXPECT_EQ(json["tls"]["key"].asString(), "a.key");

	ASSERT_EQ(json["hosts"].size(), 2u);
	EXPECT_EQ(json["hosts"][0]["domains"][1].asString(), "*.example.com");
	EXPECT_EQ(json["hosts"][1]["name"].asString(), "second");

	EXPECT_TRUE(json["empty_list"].isArray());
	EXPECT_EQ(json["empty_list"].size(), 0u);
	EXPECT_TRUE(json["empty_map"].isObject());
}

TEST(ConfigYamlReader, JsonTextIsRead)
{
	auto json = Read(R"({"hosts":[{"name":"a","ports":[80],"enabled":false}]})");

	EXPECT_EQ(json["hosts"][0]["name"].asString(), "a");
	EXPECT_EQ(json["hosts"][0]["ports"][0].asString(), "80");
	EXPECT_EQ(json["hosts"][0]["enabled"].asString(), "false");
}

TEST(ConfigYamlReader, TextWithNothingWrittenIsNull)
{
	EXPECT_TRUE(Read("").isNull());
	EXPECT_TRUE(Read("# only a comment\n").isNull());
}

TEST(ConfigYamlReader, MacroTextIsAPlainValueOutsideOfAFlowCollection)
{
	auto json = Read("home: ${env:HOME}\nrule: \"${a:*}\"\n");

	EXPECT_EQ(json["home"].asString(), "${env:HOME}");
	EXPECT_EQ(json["rule"].asString(), "${a:*}");
}

// ---------------------------------------------------------------------------
// Positions
// ---------------------------------------------------------------------------

TEST(ConfigYamlReader, MemberStartsAtItsKeyAndEndsAfterItsValue)
{
	const std::string text =
		"a: 1\n"
		"bb: [x, \"y z\"]\n";
	auto json = Read(text);

	EXPECT_EQ(json["a"].getOffsetStart(), 0);
	EXPECT_EQ(json["a"].getOffsetLimit(), 4);

	EXPECT_EQ(json["bb"].getOffsetStart(), static_cast<ptrdiff_t>(text.find("bb")));
	EXPECT_EQ(json["bb"].getOffsetLimit(), static_cast<ptrdiff_t>(text.find("]") + 1));

	// A value of a list starts at the value, and the quotes belong to it
	EXPECT_EQ(json["bb"][0].getOffsetStart(), static_cast<ptrdiff_t>(text.find("x")));
	EXPECT_EQ(json["bb"][1].getOffsetStart(), static_cast<ptrdiff_t>(text.find("\"y z\"")));
	EXPECT_EQ(json["bb"][1].getOffsetLimit(), static_cast<ptrdiff_t>(text.find("]")));
}

TEST(ConfigYamlReader, OffsetsAreBytesWhenTheTextHasMultibyteCharacters)
{
	const std::string text =
		"# \xED\x95\x9C\xEA\xB8\x80 comment\n"
		"name: \xED\x95\x9C\xEA\xB8\x80\n"
		"port: 80\n";
	auto json = Read(text);

	EXPECT_EQ(json["name"].getOffsetStart(), static_cast<ptrdiff_t>(text.find("name")));
	EXPECT_EQ(json["port"].getOffsetStart(), static_cast<ptrdiff_t>(text.find("port")));
	EXPECT_EQ(json["port"].getOffsetLimit(), static_cast<ptrdiff_t>(text.find("80") + 2));
}

TEST(ConfigYamlReader, ByteOrderMarkIsSkipped)
{
	const std::string text = "\xEF\xBB\xBFname: a\nport: 80\n";
	auto json			   = Read(text);

	EXPECT_EQ(json["name"].asString(), "a");
	EXPECT_EQ(json["name"].getOffsetStart(), 3);
	EXPECT_EQ(json["port"].getOffsetStart(), static_cast<ptrdiff_t>(text.find("port")));

	cfg::YamlLineIndex index(text);
	size_t line	  = 0;
	size_t column = 0;
	index.GetPosition(3, &line, &column);
	EXPECT_EQ(line, 1u);
	EXPECT_EQ(column, 1u);
}

TEST(ConfigYamlReader, WindowsLineEndsAreRead)
{
	const std::string text = "name: a\r\nports:\r\n  - 80\r\n  - 443\r\n";
	auto json			   = Read(text);

	EXPECT_EQ(json["name"].asString(), "a");
	EXPECT_EQ(json["ports"][1].asString(), "443");
	EXPECT_EQ(json["ports"][1].getOffsetStart(), static_cast<ptrdiff_t>(text.find("443")));
}

TEST(ConfigYamlLineIndex, ColumnCountsCharacters)
{
	// The second line holds two characters of three bytes each before the colon
	const std::string text = "a: 1\n\xED\x95\x9C\xEA\xB8\x80: 2\nc: 3";
	cfg::YamlLineIndex index(text);

	size_t line	  = 0;
	size_t column = 0;

	index.GetPosition(0, &line, &column);
	EXPECT_EQ(line, 1u);
	EXPECT_EQ(column, 1u);

	index.GetPosition(text.find(": 2"), &line, &column);
	EXPECT_EQ(line, 2u);
	EXPECT_EQ(column, 3u);

	index.GetPosition(text.find("c: 3"), &line, &column);
	EXPECT_EQ(line, 3u);
	EXPECT_EQ(column, 1u);

	// An offset past the end is the end
	index.GetPosition(text.size() + 100, &line, &column);
	EXPECT_EQ(line, 3u);
	EXPECT_EQ(column, 5u);
}

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

TEST(ConfigYamlReader, KeyWrittenTwiceIsAnError)
{
	auto message = ReadError(
		"name: a\n"
		"port: 80\n"
		"name: b\n");

	EXPECT_TRUE(Contains(message, "test.yaml:3:1"));
	EXPECT_TRUE(Contains(message, "\"name\" is written twice"));
	EXPECT_TRUE(Contains(message, "line 1"));
}

TEST(ConfigYamlReader, SameKeyInDifferentMappingsIsNotAnError)
{
	EXPECT_EQ(ReadError("a: { name: x }\nb: { name: y }\nc:\n  - name: z\n  - name: z\n"), "");
}

TEST(ConfigYamlReader, AnchorIsAnError)
{
	auto message = ReadError("base: &base\n  port: 80\n");

	EXPECT_TRUE(Contains(message, "test.yaml:1:7"));
	EXPECT_TRUE(Contains(message, "anchor"));
}

TEST(ConfigYamlReader, AliasIsAnError)
{
	// The anchor is rejected first when both are written, so the alias is tried alone
	auto message = ReadError("copy: *base\n");

	EXPECT_TRUE(Contains(message, "test.yaml:1:"));
	EXPECT_FALSE(message.empty());
}

TEST(ConfigYamlReader, TagIsAnError)
{
	auto message = ReadError("hosts: !include hosts.yaml\n");

	EXPECT_TRUE(Contains(message, "test.yaml:1:8"));
	EXPECT_TRUE(Contains(message, "tag"));
}

TEST(ConfigYamlReader, SecondDocumentIsAnError)
{
	auto message = ReadError("name: a\n---\nname: b\n");

	EXPECT_TRUE(Contains(message, "test.yaml:2:1"));
	EXPECT_TRUE(Contains(message, "second document"));
}

TEST(ConfigYamlReader, ValueThatStartsWithAnAsteriskSaysToQuoteIt)
{
	for (const char *text : {"rule: *\n", "rule: *.jpg\n"})
	{
		auto message = ReadError(text);

		EXPECT_TRUE(Contains(message, "test.yaml:1:")) << text;
		EXPECT_TRUE(Contains(message, "must be written in quotes")) << text;
	}

	EXPECT_EQ(ReadError("rule: \"*\"\n"), "");
	EXPECT_EQ(ReadError("rule: /live/*\n"), "");
}

TEST(ConfigYamlReader, TabForIndentationSaysSo)
{
	auto message = ReadError("hosts:\n\t- name: a\n");

	EXPECT_TRUE(Contains(message, "test.yaml:2:1"));
	EXPECT_TRUE(Contains(message, "tab"));
}

TEST(ConfigYamlReader, SyntaxErrorHasLineAndColumn)
{
	// A quote that is never closed
	auto message = ReadError("hosts:\n  - name: \"a\n    port: 80\n");
	EXPECT_TRUE(Contains(message, "test.yaml:"));
	EXPECT_TRUE(Contains(message, "from line 2"));

	// A list value with one space too many
	message = ReadError("hosts:\n  - name: a\n   port: 80\n");
	EXPECT_TRUE(Contains(message, "test.yaml:3:4"));

	// A macro inside a flow list must be quoted
	message = ReadError("addresses: [ ${PublicIP} ]\n");
	EXPECT_TRUE(Contains(message, "test.yaml:1:15"));
}

TEST(ConfigYamlReader, KeyThatIsNotATextIsAnError)
{
	auto message = ReadError("? [a, b]\n: value\n");

	EXPECT_TRUE(Contains(message, "test.yaml:1:"));
	EXPECT_TRUE(Contains(message, "key"));
}

TEST(ConfigYamlReader, TextThatIsNotUtf8IsAnError)
{
	// "a: 1" in UTF-16 with a byte order mark
	const std::string text("\xFF\xFE" "a\0:\0 \0" "1\0", 10);

	EXPECT_TRUE(Contains(ReadError(text), "UTF-8"));
}
