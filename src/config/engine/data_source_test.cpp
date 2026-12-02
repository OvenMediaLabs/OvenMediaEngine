//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: cfg::DataSource (files read through the include attribute)
//
//==============================================================================
#include <gtest/gtest.h>

#include <config/engine/item.h>

#include <filesystem>
#include <fstream>

namespace
{
	struct Child : public cfg::Item
	{
		ov::String name;

	protected:
		void MakeList() override
		{
			Register("Name", &name);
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
		Children children;

	protected:
		void MakeList() override
		{
			Register("Children", &children);
		}
	};

	// Each test gets a directory of its own, removed when the test ends
	class ConfigDataSource : public testing::Test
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

		std::filesystem::path _directory;
	};
}  // namespace

TEST_F(ConfigDataSource, IncludedFilesAreReadByName)
{
	WriteFile("Sample.xml", R"(<Sample><Children><Child include="children/*.xml" /></Children></Sample>)");

	// Written in reverse, so that the order of creation does not happen to be the order of the names
	const int file_count = 30;
	for (int index = file_count - 1; index >= 0; index--)
	{
		char name[16];
		::snprintf(name, sizeof(name), "%02d", index);

		WriteFile(std::string("children/") + name + ".xml", std::string("<Child><Name>") + name + "</Name></Child>");
	}

	cfg::DataSource data_source(cfg::DataType::Xml, _directory.c_str(), "Sample.xml", "Sample");

	Sample sample;
	sample.SetItemName("Sample");
	sample.FromDataSource(data_source);

	ASSERT_EQ(sample.children.child_list.size(), static_cast<size_t>(file_count));

	for (int index = 0; index < file_count; index++)
	{
		char name[16];
		::snprintf(name, sizeof(name), "%02d", index);

		EXPECT_STREQ(sample.children.child_list[index].name.CStr(), name);
	}
}
