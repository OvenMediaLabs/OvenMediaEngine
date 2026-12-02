//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: cfg::DataSource and cfg::Item reading YAML files
//
//==============================================================================
#include <gtest/gtest.h>

#include <config/engine/item.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace
{
	// <Names><Name>a</Name></Names>  <=>  names: [a]
	struct Names : public cfg::Item
	{
		std::vector<ov::String> name_list;

	protected:
		void MakeList() override
		{
			Register<cfg::OmitJsonName>("Name", &name_list);
		}
	};

	struct Ports : public cfg::Item
	{
		std::vector<int> port_list;

	protected:
		void MakeList() override
		{
			Register<cfg::OmitJsonName>("Port", &port_list);
		}
	};

	struct Tls : public cfg::Item
	{
		ov::String cert_path;

	protected:
		void MakeList() override
		{
			Register<cfg::ResolvePath>("CertPath", &cert_path);
		}
	};

	struct Child : public cfg::Item
	{
		ov::String name;
		int weight = 1;

	protected:
		void MakeList() override
		{
			Register("Name", &name);
			Register<cfg::Optional>("Weight", &weight);
		}
	};

	struct Children : public cfg::Item
	{
		std::vector<Child> child_list;

	protected:
		void MakeList() override
		{
			Register<cfg::OmitJsonName>("Child", &child_list);
		}
	};

	struct Sample : public cfg::Item
	{
		cfg::Attribute version;
		ov::String name;
		int port	  = 0;
		int64_t limit = 0;
		bool enabled  = false;
		double ratio  = 0.0;
		Tls tls;
		Names names;
		Ports ports;
		Children children;

	protected:
		void MakeList() override
		{
			Register<cfg::Optional>("version", &version);
			Register("Name", &name);
			Register("Port", &port);
			Register<cfg::Optional>("Limit", &limit);
			Register<cfg::Optional>("Enabled", &enabled);
			Register<cfg::Optional>("Ratio", &ratio);
			Register<cfg::Optional>({"TLS", "tls"}, &tls);
			Register<cfg::Optional>("Names", &names);
			Register<cfg::Optional>("Ports", &ports);
			Register<cfg::Optional>("Children", &children);
		}
	};

	// Each test gets a directory of its own, removed when the test ends
	class ConfigYamlDataSource : public testing::Test
	{
	protected:
		void SetUp() override
		{
			const auto *test_info = testing::UnitTest::GetInstance()->current_test_info();

			_directory			  = std::filesystem::path(testing::TempDir()) / (std::string("ome_") + test_info->test_suite_name() + "_" + test_info->name());
			std::filesystem::remove_all(_directory);
			std::filesystem::create_directories(_directory);
		}

		void TearDown() override
		{
			std::filesystem::remove_all(_directory);
		}

		void WriteFile(const std::string &name, const std::string &content)
		{
			auto path = _directory / name;
			std::filesystem::create_directories(path.parent_path());

			std::ofstream file(path, std::ofstream::binary);
			file << content;
		}

		MAY_THROWS(cfg::ConfigError)
		void Load(Sample *sample, const char *file_name = "Sample.yaml")
		{
			cfg::DataSource data_source(cfg::DataType::Yaml, _directory.c_str(), file_name, {"Sample", "sample"});

			sample->SetItemName({"Sample", "sample"});
			sample->FromDataSource(data_source);
		}

		// The message of the error that loading gives, empty when it loads
		std::string LoadError(const char *file_name = "Sample.yaml")
		{
			try
			{
				Sample sample;
				Load(&sample, file_name);
			}
			catch (const cfg::ConfigError &error)
			{
				return error.What();
			}

			return "";
		}

		std::filesystem::path _directory;
	};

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
// Reading
// ---------------------------------------------------------------------------

TEST_F(ConfigYamlDataSource, ReadsEveryKindOfValue)
{
	WriteFile("Sample.yaml",
			  "# a comment\n"
			  "version: 3\n"
			  "name: sample\n"
			  "port: 8080\n"
			  "limit: 86400000\n"
			  "enabled: true\n"
			  "ratio: 0.5\n"
			  "tls: { certPath: ./a.crt }\n"
			  "names: [first, \"second one\"]\n"
			  "ports:\n"
			  "  - 80\n"
			  "  - 443\n"
			  "children:\n"
			  "  - name: a\n"
			  "    weight: 7\n"
			  "  - name: b\n");

	Sample sample;
	Load(&sample);

	EXPECT_STREQ(sample.version.GetValue().CStr(), "3");
	EXPECT_STREQ(sample.name.CStr(), "sample");
	EXPECT_EQ(sample.port, 8080);
	EXPECT_EQ(sample.limit, 86400000);
	EXPECT_TRUE(sample.enabled);
	EXPECT_DOUBLE_EQ(sample.ratio, 0.5);
	EXPECT_TRUE(sample.tls.cert_path.HasSuffix("a.crt"));

	ASSERT_EQ(sample.names.name_list.size(), 2u);
	EXPECT_STREQ(sample.names.name_list[1].CStr(), "second one");
	EXPECT_EQ(sample.ports.port_list, (std::vector<int>{80, 443}));

	ASSERT_EQ(sample.children.child_list.size(), 2u);
	EXPECT_STREQ(sample.children.child_list[0].name.CStr(), "a");
	EXPECT_EQ(sample.children.child_list[0].weight, 7);
	// A value that is not written keeps its default
	EXPECT_EQ(sample.children.child_list[1].weight, 1);
}

TEST_F(ConfigYamlDataSource, ValueWithNothingWrittenIsNotConfigured)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "tls:\n"
			  "names: ~\n"
			  "enabled: null\n");

	Sample sample;
	Load(&sample);

	EXPECT_FALSE(sample.tls.IsParsed());
	EXPECT_TRUE(sample.names.name_list.empty());
	EXPECT_FALSE(sample.enabled);
}

TEST_F(ConfigYamlDataSource, JsonFileIsReadAsYaml)
{
	WriteFile("Sample.yaml", R"({"name": "sample", "port": 80, "enabled": true, "ports": [1, 2], "children": [{"name": "a"}]})");

	Sample sample;
	Load(&sample);

	EXPECT_STREQ(sample.name.CStr(), "sample");
	EXPECT_EQ(sample.port, 80);
	EXPECT_TRUE(sample.enabled);
	EXPECT_EQ(sample.ports.port_list, (std::vector<int>{1, 2}));
	ASSERT_EQ(sample.children.child_list.size(), 1u);
}

TEST_F(ConfigYamlDataSource, EnvironmentMacroIsReplacedAndTheWrittenTextIsKept)
{
	WriteFile("Sample.yaml",
			  "name: ${env:OME_TEST_YAML_NAME:fallback}\n"
			  "port: 80\n");

	ASSERT_EQ(::setenv("OME_TEST_YAML_NAME", "from_environment", 1), 0);

	Sample sample;
	Load(&sample);
	EXPECT_STREQ(sample.name.CStr(), "from_environment");

	// The text as it was written is what is given back
	auto written = sample.ToJson();
	EXPECT_EQ(written["name"].asString(), "${env:OME_TEST_YAML_NAME:fallback}");
	// A value that was not written is not given back
	EXPECT_FALSE(written.isMember("enabled"));

	ASSERT_EQ(::unsetenv("OME_TEST_YAML_NAME"), 0);

	Sample sample_without_variable;
	Load(&sample_without_variable);
	EXPECT_STREQ(sample_without_variable.name.CStr(), "fallback");
}

// ---------------------------------------------------------------------------
// Files read through include
// ---------------------------------------------------------------------------

TEST_F(ConfigYamlDataSource, ListReadsOneValueFromEachIncludedFile)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "children:\n"
			  "  - name: first\n"
			  "  - include: children/*.yaml\n"
			  "  - name: last\n");
	WriteFile("children/a.yaml", "# the first file\nname: a\n");
	WriteFile("children/b.yaml", "name: b\nweight: 5\n");
	WriteFile("children/c.yaml", "name: c\n");
	// A file that the pattern does not match is not read
	WriteFile("children/ignored.txt", "name: ignored\n");

	Sample sample;
	Load(&sample);

	const auto &children = sample.children.child_list;
	ASSERT_EQ(children.size(), 5u);

	// The included files take the place of the value that names them
	EXPECT_STREQ(children.front().name.CStr(), "first");
	EXPECT_STREQ(children.back().name.CStr(), "last");

	std::vector<std::string> included_names;
	int weight_of_b = 0;
	for (size_t index = 1; index <= 3; index++)
	{
		included_names.emplace_back(children[index].name.CStr());

		if (children[index].name == "b")
		{
			weight_of_b = children[index].weight;
		}
	}
	std::sort(included_names.begin(), included_names.end());

	EXPECT_EQ(included_names, (std::vector<std::string>{"a", "b", "c"}));
	EXPECT_EQ(weight_of_b, 5);
}

TEST_F(ConfigYamlDataSource, ItemIsReadFromAnIncludedFile)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "tls: { include: tls.yaml }\n");
	WriteFile("tls.yaml", "certPath: ./included.crt\n");

	Sample sample;
	Load(&sample);

	EXPECT_TRUE(sample.tls.cert_path.HasSuffix("included.crt"));
}

TEST_F(ConfigYamlDataSource, ErrorInAnIncludedFilePointsIntoThatFile)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "children:\n"
			  "  - include: children/*.yaml\n");
	WriteFile("children/a.yaml", "name: a\n");
	WriteFile("children/b.yaml", "name: b\n\nwieght: 5\n");

	auto message = LoadError();

	EXPECT_TRUE(Contains(message, "b.yaml:3:1"));
	EXPECT_TRUE(Contains(message, "unknown item \"wieght\""));
}

TEST_F(ConfigYamlDataSource, ItemTellsWhereItWasRead)
{
	WriteFile("Sample.yaml",
			  "# a comment\n"
			  "name: sample\n"
			  "port: 80\n"
			  "tls: { certPath: ./a.crt }\n"
			  "names: [first]\n"
			  "children:\n"
			  "  - name: a\n"
			  "  - include: children/*.yaml\n");
	WriteFile("children/b.yaml", "# a child of its own file\n\nname: b\n");

	Sample sample;
	// An item that was not read has no location
	EXPECT_TRUE(sample.GetLocation().IsEmpty());

	Load(&sample);

	EXPECT_TRUE(sample.GetLocation().HasSuffix("Sample.yaml:2:1"));
	// A member is where its key is
	EXPECT_TRUE(sample.tls.GetLocation().HasSuffix("Sample.yaml:4:1"));
	EXPECT_TRUE(sample.names.GetLocation().HasSuffix("Sample.yaml:5:1"));
	// A value of a list is where the value starts
	ASSERT_EQ(sample.children.child_list.size(), 2u);
	EXPECT_TRUE(sample.children.child_list[0].GetLocation().HasSuffix("Sample.yaml:7:5"));
	// A value from an included file is in that file
	EXPECT_TRUE(sample.children.child_list[1].GetLocation().HasSuffix("b.yaml:3:1"));

	// A copy keeps the location
	Child copy = sample.children.child_list[1];
	EXPECT_TRUE(copy.GetLocation().HasSuffix("b.yaml:3:1"));
}

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

TEST_F(ConfigYamlDataSource, UnknownItemSaysWhereItIs)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "children:\n"
			  "  - name: a\n"
			  "    wieght: 5\n");

	auto message = LoadError();

	EXPECT_TRUE(Contains(message, "Sample.yaml:5:5"));
	EXPECT_TRUE(Contains(message, "unknown item \"wieght\""));
}

TEST_F(ConfigYamlDataSource, MissingRequiredItemSaysWhereItsParentIs)
{
	WriteFile("Sample.yaml",
			  "name: sample\n"
			  "port: 80\n"
			  "children:\n"
			  "  - name: a\n"
			  "  - weight: 5\n");

	auto message = LoadError();

	EXPECT_TRUE(Contains(message, "Sample.yaml:5:5"));
	EXPECT_TRUE(Contains(message, "\"name\" is required"));
}

TEST_F(ConfigYamlDataSource, TextWhereANumberBelongsIsAnError)
{
	for (const char *value : {"abc", "80x", "8.5", "0x50", "99999999999", "yes"})
	{
		WriteFile("Sample.yaml", std::string("name: sample\nport: ") + value + "\n");

		auto message = LoadError();

		EXPECT_TRUE(Contains(message, "Sample.yaml:2:1")) << value;
		EXPECT_TRUE(Contains(message, "\"port\" must be a whole number")) << value;
	}

	WriteFile("Sample.yaml", "name: sample\nport: 80\nratio: half\n");
	EXPECT_TRUE(Contains(LoadError(), "\"ratio\" must be a number"));

	WriteFile("Sample.yaml", "name: sample\nport: 80\nports: [80, http]\n");
	EXPECT_TRUE(Contains(LoadError(), "Sample.yaml:3:13"));

	// A number may be written in quotes and may be negative
	WriteFile("Sample.yaml", "name: sample\nport: \"-80\"\nratio: 1e3\n");
	Sample sample;
	Load(&sample);
	EXPECT_EQ(sample.port, -80);
	EXPECT_DOUBLE_EQ(sample.ratio, 1000.0);
}

TEST_F(ConfigYamlDataSource, OnlyTrueAndFalseAreBooleans)
{
	for (const char *value : {"yes", "no", "on", "off", "1", "0", "True", "FALSE"})
	{
		WriteFile("Sample.yaml", std::string("name: sample\nport: 80\nenabled: ") + value + "\n");

		auto message = LoadError();

		EXPECT_TRUE(Contains(message, "Sample.yaml:3:1")) << value;
		EXPECT_TRUE(Contains(message, "\"enabled\" must be true or false")) << value;
	}

	WriteFile("Sample.yaml", "name: sample\nport: 80\nenabled: false\n");
	Sample sample;
	sample.enabled = true;
	Load(&sample);
	EXPECT_FALSE(sample.enabled);
}

TEST_F(ConfigYamlDataSource, ValueOfTheWrongShapeIsAnError)
{
	// A single value where a mapping belongs
	WriteFile("Sample.yaml", "name: sample\nport: 80\ntls: a.crt\n");
	auto message = LoadError();
	EXPECT_TRUE(Contains(message, "Sample.yaml:3:1"));
	EXPECT_TRUE(Contains(message, "\"tls\" must be a mapping or a list"));

	// A single value where a list belongs
	WriteFile("Sample.yaml", "name: sample\nport: 80\nnames: first\n");
	message = LoadError();
	EXPECT_TRUE(Contains(message, "Sample.yaml:3:1"));
	EXPECT_TRUE(Contains(message, "\"names\" must be a mapping or a list"));

	// A mapping where a single value belongs
	WriteFile("Sample.yaml", "name: { first: a }\nport: 80\n");
	message = LoadError();
	EXPECT_TRUE(Contains(message, "Sample.yaml:1:1"));
	EXPECT_TRUE(Contains(message, "\"name\" must be a single value, but a mapping is written"));

	// A list where a single value belongs
	WriteFile("Sample.yaml", "name: sample\nport: [80, 443]\n");
	message = LoadError();
	EXPECT_TRUE(Contains(message, "\"port\" must be a single value, but a list is written"));

	// A mapping inside a list of single values
	WriteFile("Sample.yaml", "name: sample\nport: 80\nnames: [first, { second: b }]\n");
	message = LoadError();
	EXPECT_TRUE(Contains(message, "Sample.yaml:3:16"));
	EXPECT_TRUE(Contains(message, "must be a single value, but a mapping is written"));
}

TEST_F(ConfigYamlDataSource, SyntaxErrorOfTheFileIsReported)
{
	WriteFile("Sample.yaml", "name: sample\nport: 80\nnames: [first\n");

	EXPECT_TRUE(Contains(LoadError(), "Sample.yaml:"));
}

TEST_F(ConfigYamlDataSource, MissingFileIsAnError)
{
	EXPECT_TRUE(Contains(LoadError("Nothing.yaml"), "Could not read the file"));
}
