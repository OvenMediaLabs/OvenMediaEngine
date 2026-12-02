//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>

#include <string>
#include <vector>

#include "./config_error.h"

namespace cfg
{
	// Turns a byte offset of a YAML text into a line and a column, both starting from 1
	class YamlLineIndex
	{
	public:
		explicit YamlLineIndex(std::string text);

		// A column counts characters, not bytes
		void GetPosition(size_t byte_offset, size_t *line, size_t *column) const;

	private:
		std::string _text;
		std::vector<size_t> _line_starts;
	};

	// Reads a YAML text into a JSON tree
	//
	// - A mapping becomes an object and a sequence becomes an array
	// - Every scalar becomes a string as written, the declared type of the item decides what it means
	// - A plain scalar that is empty, `~` or `null` becomes null
	// - Each value keeps the byte range of its source (Json::Value::getOffsetStart()/getOffsetLimit()),
	//   and a member of a mapping starts at its key
	// - A key written twice, an anchor, an alias, a tag and a second document are errors
	MAY_THROWS(cfg::ConfigError)
	Json::Value ReadYaml(const ov::String &file_name, const std::string &text);
}  // namespace cfg
