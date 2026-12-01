//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2021 AirenSoft. All rights reserved.
//
//==============================================================================
#include "http_parser.h"

#include <limits>

#include "../http_protocol_private.h"

namespace http
{
	namespace prot
	{
		namespace h1
		{
			ssize_t HttpParser::AppendData(const std::shared_ptr<const ov::Data> &data)
			{
				if (_is_header_found)
				{
					// Once the header is found, it should not be called here (since the parse status is already OK)
					OV_ASSERT2(false);
					return 0L;
				}

				const char new_lines[] = "\r\n\r\n";
				// Exclude null character
				const int new_lines_length = OV_COUNTOF(new_lines) - 1;

				ssize_t used_length = data->GetLength();

				// Since the header has not been parsed yet, try to parse the header every time data comes in
				ssize_t previous_length = _header_string.GetLength();

				// ov::String is binary-safe
				_header_string.Append(data->GetDataAs<char>(), data->GetLength());

				// Only the newly appended part (plus the bytes that may hold the front of a split terminator) needs to be searched
				const ssize_t search_start	   = std::max<ssize_t>(0, previous_length - (new_lines_length - 1));
				const auto *header_begin	   = _header_string.CStr();
				const auto *found			   = static_cast<const char *>(::memmem(header_begin + search_start, _header_string.GetLength() - search_start, new_lines, new_lines_length));
				const ssize_t newline_position = (found != nullptr) ? (found - header_begin) : -1;

				// The header ends at the terminator, or at the end of the buffer if it has not arrived yet
				const ssize_t header_end   = (newline_position >= 0) ? newline_position : static_cast<ssize_t>(_header_string.GetLength());
				// The trailing bytes may be the front of a split terminator, so they do not count toward the size
				const ssize_t counted_size = (newline_position >= 0) ? newline_position : std::max<ssize_t>(0, header_end - (new_lines_length - 1));

				if (counted_size > static_cast<ssize_t>(MAX_HEADER_SIZE))
				{
					logtw("HTTP header is too large (limit: %zu bytes)", MAX_HEADER_SIZE);
					_parse_status = StatusCode::BadRequest;
					return -1L;
				}

				// Reject control characters in the header part (the payload after the terminator may be binary).
				// `CR` and `LF` are allowed here and checked for bare occurrences in `ParseMessage()`
				for (ssize_t index = previous_length; index < header_end; index++)
				{
					const auto character = static_cast<unsigned char>(header_begin[index]);

					if (((character < 0x20) && (character != '\t') && (character != '\r') && (character != '\n')) || (character == 0x7F))
					{
						logtw("Invalid character found in the HTTP header");
						_parse_status = StatusCode::BadRequest;
						return -1L;
					}
				}

				if (newline_position >= 0)
				{
					// If the parser find "\r\n\r\n", start parsing
					_header_string.SetLength(newline_position);

					// Used length =
					//             [Length of string after finding "\r\n\r\n"] -
					//             [Length of string before finding] +
					//             [Length of string "\r\n\r\n"]
					used_length = _header_string.GetLength() - previous_length + new_lines_length;

					_is_header_found = true;
					_parse_status = ParseMessage();

					if (_parse_status != StatusCode::OK)
					{
						// An error occurred during parsing
						used_length = -1L;
						_parse_status = StatusCode::BadRequest;
					}
				}

				return used_length;
			}

			StatusCode HttpParser::ParseMessage()
			{
				// RFC7230 - 3. Message Format
				// HTTP-message   = start-line
				//                  *( header-field CRLF )
				//                  CRLF
				//                  [ message-body ]

				// RFC7230 - 3.1. Start Line
				// start-line     = request-line / status-line

				// Tokenize by "\r\n"
				std::vector<ov::String> tokens = _header_string.Split("\r\n");

				// tokens[0] is the first line, the others are header fields
				if (tokens.size() > (MAX_HEADER_COUNT + 1))
				{
					logtw("Too many HTTP header fields: %zu (limit: %zu)", tokens.size() - 1, MAX_HEADER_COUNT);
					return StatusCode::BadRequest;
				}

				// A line must not contain a bare `CR` or `LF`
				for (const ov::String &token : tokens)
				{
					if ((token.IndexOf('\r') >= 0) || (token.IndexOf('\n') >= 0))
					{
						logtw("Bare CR or LF found in the HTTP header");
						return StatusCode::BadRequest;
					}
				}

				StatusCode status_code;

				status_code = ParseFirstLine(tokens[0]);
				tokens.erase(tokens.begin());

				if (status_code == StatusCode::OK)
				{
					for (const ov::String &token : tokens)
					{
						status_code = ParseHeader(token);

						if (status_code != StatusCode::OK)
						{
							break;
						}
					}
				}

				logtt("Headers: %ld:", _headers.size());

				std::for_each(_headers.begin(), _headers.end(), [](const auto &pair) -> void {
					logtt("\t>> %s: %s", pair.first.CStr(), pair.second.CStr());
				});

				const auto content_length_header = GetHeader("CONTENT-LENGTH");
				_has_content_length				 = content_length_header.has_value();
				_content_length					 = 0;

				if ((status_code == StatusCode::OK) && _has_content_length)
				{
					// An invalid length, or one that overflows `size_t`, leaves the message framing unknown (RFC 9112 6.3)
					uint64_t content_length = 0;
					if ((ParseContentLength(*content_length_header, content_length) == false) ||
						// Always false where `size_t` is 64 bits.
						// On a 32-bit `size_t`, the cast below would truncate the value,
						// which breaks the message framing and the body limit check.
						(content_length > std::numeric_limits<size_t>::max()))
					{
						logtw("Invalid Content-Length: %s", content_length_header->CStr());
						return StatusCode::BadRequest;
					}

					_content_length = static_cast<size_t>(content_length);
				}

				return status_code;
			}

			StatusCode HttpParser::ParseHeader(const ov::String &line)
			{
				// RFC7230 - 3.2.  Header Fields
				// header-field   = field-name ":" OWS field-value OWS
				//
				// field-name     = token
				// field-value    = *( field-content / obs-fold )
				// field-content  = field-vchar [ 1*( SP / HTAB ) field-vchar ]
				// field-vchar    = VCHAR / obs-text
				//
				// obs-fold       = CRLF 1*( SP / HTAB )
				//                ; obsolete line folding
				//                ; see Section 3.2.4

				// Do not handle OBS-FOLD for the following reasons:
				//
				// RFC7230 - 3.2.4.  Field Parsing
				// Historically, HTTP header field values could be extended over
				// multiple lines by preceding each extra line with at least one space
				// or horizontal tab (obs-fold).  This specification deprecates such
				// line folding except within the message/http media type
				// (Section 8.3.1).  A sender MUST NOT generate a message that includes
				// line folding (i.e., that has any field-value that contains a match to
				// the obs-fold rule) unless the message is intended for packaging
				// within the message/http media type.

				ssize_t colon_index = line.IndexOf(':');

				if (colon_index == -1)
				{
					logtw("Invalid header (could not find colon): %s", line.CStr());
					return StatusCode::BadRequest;
				}

				// Eliminate OWS(optional white space) to simplify processing
				ov::String field_name  = line.Left(static_cast<size_t>(colon_index)).Trim();
				ov::String field_value = line.Substring(colon_index + 1).Trim();

				// Two different lengths leave the message framing unknown (RFC 9112 6.3), and repeating the same length is harmless
				const auto existing	   = _headers.find(field_name);
				if (
					// The field has already appeared in this message
					(existing != _headers.end()) &&
					// and this occurrence carries a different value
					(existing->second != field_value) &&
					// and the field is the length of the body, whose conflict is the only one that breaks the message framing
					(field_name.UpperCaseString() == "CONTENT-LENGTH"))
				{
					logtw("Conflicting Content-Length: %s, %s", existing->second.CStr(), field_value.CStr());
					return StatusCode::BadRequest;
				}

				_headers[field_name] = field_value;

				return StatusCode::OK;
			}
		}  // namespace h1
	}	   // namespace prot
}  // namespace http
