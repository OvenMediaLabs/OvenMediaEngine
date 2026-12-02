//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "yaml_reader.h"

#include <libyaml-0.2.7/include/yaml.h>

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <map>

namespace cfg
{
	namespace
	{
		// A UTF-8 byte that continues a character
		bool IsContinuationByte(char byte)
		{
			return (static_cast<unsigned char>(byte) & 0xC0) == 0x80;
		}

		const char UTF8_BOM[] = "\xEF\xBB\xBF";
	}  // namespace

	YamlLineIndex::YamlLineIndex(std::string text)
		: _text(std::move(text))
	{
		_line_starts.push_back(0);

		for (size_t index = 0; index < _text.size(); index++)
		{
			if (_text[index] == '\n')
			{
				_line_starts.push_back(index + 1);
			}
		}
	}

	void YamlLineIndex::GetPosition(size_t byte_offset, size_t *line, size_t *column) const
	{
		byte_offset		 = std::min(byte_offset, _text.size());

		auto next_line	 = std::upper_bound(_line_starts.begin(), _line_starts.end(), byte_offset);
		auto line_index	 = static_cast<size_t>(next_line - _line_starts.begin()) - 1;
		auto line_start	 = _line_starts[line_index];

		if ((line_index == 0) && (_text.compare(0, 3, UTF8_BOM) == 0))
		{
			// The byte order mark is not a character of the first line
			line_start = std::min<size_t>(3, byte_offset);
		}

		size_t character = 0;

		for (size_t index = line_start; index < byte_offset; index++)
		{
			if (IsContinuationByte(_text[index]) == false)
			{
				character++;
			}
		}

		*line	= line_index + 1;
		*column = character + 1;
	}

	namespace
	{
		// Walks the events of the parser and builds the tree
		class YamlTreeReader
		{
		public:
			YamlTreeReader(const ov::String &file_name, const std::string &text)
				: _file_name(file_name)
			{
				::yaml_parser_initialize(&_parser);
				::yaml_parser_set_input_string(&_parser, reinterpret_cast<const unsigned char *>(text.data()), text.size());

				// The parser counts characters and the tree keeps byte offsets,
				// so remember where each character starts
				size_t start = (text.compare(0, 3, UTF8_BOM) == 0) ? 3 : 0;

				_byte_offsets.reserve(text.size() + 1);

				for (size_t index = start; index < text.size(); index++)
				{
					if (IsContinuationByte(text[index]) == false)
					{
						_byte_offsets.push_back(index);
					}
				}

				_byte_offsets.push_back(text.size());
			}

			~YamlTreeReader()
			{
				if (_has_event)
				{
					::yaml_event_delete(&_event);
				}

				::yaml_parser_delete(&_parser);
			}

			MAY_THROWS(cfg::ConfigError)
			Json::Value Read()
			{
				Next();
				Expect(YAML_STREAM_START_EVENT);

				if (_event.data.stream_start.encoding != YAML_UTF8_ENCODING)
				{
					Fail(_event.start_mark, "the file must be written in UTF-8");
				}

				Next();

				if (_event.type == YAML_STREAM_END_EVENT)
				{
					// Nothing is written in the file
					return Json::nullValue;
				}

				Expect(YAML_DOCUMENT_START_EVENT);
				Next();

				auto root = ReadNode();

				Next();
				Expect(YAML_DOCUMENT_END_EVENT);
				Next();

				if (_event.type != YAML_STREAM_END_EVENT)
				{
					Fail(_event.start_mark, "a second document is not supported");
				}

				return root;
			}

		private:
			[[noreturn]] void Fail(const yaml_mark_t &mark, const char *format, ...) const
			{
				ov::String message;

				va_list list;
				va_start(list, format);
				message.VFormat(format, list);
				va_end(list);

				throw CreateConfigError("%s:%zu:%zu: %s", _file_name.CStr(), mark.line + 1, mark.column + 1, message.CStr());
			}

			[[noreturn]] void FailWithParserProblem() const
			{
				const char *problem = (_parser.problem != nullptr) ? _parser.problem : "could not read the text";
				const char *context = (_parser.context != nullptr) ? _parser.context : "";
				const char *hint	= "";

				if (::strstr(context, "alias") != nullptr)
				{
					hint = ". A value that starts with * must be written in quotes";
				}
				else if (_is_tab_at_problem && (::strstr(problem, "cannot start any token") != nullptr))
				{
					hint = ". A tab cannot be used for indentation";
				}

				if (context[0] != '\0')
				{
					Fail(_parser.problem_mark, "%s (%s from line %zu)%s", problem, context, _parser.context_mark.line + 1, hint);
				}

				Fail(_parser.problem_mark, "%s%s", problem, hint);
			}

			MAY_THROWS(cfg::ConfigError)
			void Next()
			{
				if (_has_event)
				{
					::yaml_event_delete(&_event);
					_has_event = false;
				}

				if (::yaml_parser_parse(&_parser, &_event) == 0)
				{
					// The parser stops on the character it could not read
					_is_tab_at_problem = (_parser.buffer.pointer != nullptr) &&
										 (_parser.buffer.pointer < _parser.buffer.last) &&
										 (*_parser.buffer.pointer == '\t');

					FailWithParserProblem();
				}

				_has_event = true;
			}

			MAY_THROWS(cfg::ConfigError)
			void Expect(yaml_event_type_t type) const
			{
				if (_event.type != type)
				{
					Fail(_event.start_mark, "unexpected content");
				}
			}

			size_t GetByteOffset(const yaml_mark_t &mark) const
			{
				return _byte_offsets[std::min(mark.index, _byte_offsets.size() - 1)];
			}

			void SetRange(Json::Value *value, size_t start, const yaml_mark_t &end_mark) const
			{
				value->setOffsetStart(static_cast<ptrdiff_t>(start));
				value->setOffsetLimit(static_cast<ptrdiff_t>(GetByteOffset(end_mark)));
			}

			MAY_THROWS(cfg::ConfigError)
			void RejectAnchorAndTag(const yaml_char_t *anchor, const yaml_char_t *tag, bool is_tag_implicit) const
			{
				if (anchor != nullptr)
				{
					Fail(_event.start_mark, "an anchor (&%s) is not supported", anchor);
				}

				if ((tag != nullptr) && (is_tag_implicit == false))
				{
					Fail(_event.start_mark, "a tag (%s) is not supported", tag);
				}
			}

			MAY_THROWS(cfg::ConfigError)
			Json::Value ReadNode()
			{
				switch (_event.type)
				{
					case YAML_SCALAR_EVENT:
						return ReadScalar();

					case YAML_SEQUENCE_START_EVENT:
						return ReadSequence();

					case YAML_MAPPING_START_EVENT:
						return ReadMapping();

					case YAML_ALIAS_EVENT:
						Fail(_event.start_mark, "an alias (*%s) is not supported. A value that starts with * must be written in quotes", _event.data.alias.anchor);

					default:
						Fail(_event.start_mark, "unexpected content");
				}
			}

			MAY_THROWS(cfg::ConfigError)
			Json::Value ReadScalar()
			{
				const auto &scalar = _event.data.scalar;

				RejectAnchorAndTag(scalar.anchor, scalar.tag, (scalar.plain_implicit != 0) || (scalar.quoted_implicit != 0));

				std::string text(reinterpret_cast<const char *>(scalar.value), scalar.length);
				bool is_plain = (scalar.style == YAML_PLAIN_SCALAR_STYLE);
				bool is_null  = is_plain && (text.empty() || (text == "~") || (text == "null") || (text == "Null") || (text == "NULL"));

				Json::Value value = is_null ? Json::Value(Json::nullValue) : Json::Value(text);
				SetRange(&value, GetByteOffset(_event.start_mark), _event.end_mark);

				return value;
			}

			MAY_THROWS(cfg::ConfigError)
			Json::Value ReadSequence()
			{
				const auto &sequence = _event.data.sequence_start;

				RejectAnchorAndTag(sequence.anchor, sequence.tag, sequence.implicit != 0);

				Json::Value array(Json::arrayValue);
				auto start = GetByteOffset(_event.start_mark);

				Next();

				while (_event.type != YAML_SEQUENCE_END_EVENT)
				{
					array.append(ReadNode());
					Next();
				}

				SetRange(&array, start, _event.end_mark);

				return array;
			}

			MAY_THROWS(cfg::ConfigError)
			Json::Value ReadMapping()
			{
				const auto &mapping = _event.data.mapping_start;

				RejectAnchorAndTag(mapping.anchor, mapping.tag, mapping.implicit != 0);

				Json::Value object(Json::objectValue);
				// The line where each key was first written
				std::map<std::string, size_t> key_lines;
				auto start = GetByteOffset(_event.start_mark);

				Next();

				while (_event.type != YAML_MAPPING_END_EVENT)
				{
					if (_event.type != YAML_SCALAR_EVENT)
					{
						Fail(_event.start_mark, "a key must be a single text");
					}

					std::string key(reinterpret_cast<const char *>(_event.data.scalar.value), _event.data.scalar.length);
					auto key_mark = _event.start_mark;

					auto previous = key_lines.find(key);
					if (previous != key_lines.end())
					{
						Fail(key_mark, "the key \"%s\" is written twice (first at line %zu)", key.c_str(), previous->second);
					}
					key_lines[key] = key_mark.line + 1;

					Next();

					auto value	   = ReadNode();
					// A member starts at its key
					value.setOffsetStart(static_cast<ptrdiff_t>(GetByteOffset(key_mark)));
					object[key] = std::move(value);

					Next();
				}

				SetRange(&object, start, _event.end_mark);

				return object;
			}

			ov::String _file_name;
			// Byte offset of each character, with the length of the text at the end
			std::vector<size_t> _byte_offsets;

			yaml_parser_t _parser;
			yaml_event_t _event;
			bool _has_event			= false;
			bool _is_tab_at_problem = false;
		};
	}  // namespace

	Json::Value ReadYaml(const ov::String &file_name, const std::string &text)
	{
		YamlTreeReader reader(file_name, text);

		return reader.Read();
	}
}  // namespace cfg
