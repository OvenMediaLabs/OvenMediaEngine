//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "protocol/http1/http_request_parser.h"

namespace
{
	using http::StatusCode;
	using http::prot::h1::HttpParser;
	using http::prot::h1::HttpRequestHeaderParser;

	std::shared_ptr<const ov::Data> MakeData(const std::string &text)
	{
		return std::make_shared<ov::Data>(text.data(), text.size());
	}

	// Feeds `chunk` repeatedly until the parser rejects it or `max_bytes` have been sent.
	// Returns the number of bytes sent when the parser rejected, or 0 if it never did.
	size_t FeedUntilRejected(HttpRequestHeaderParser &parser, const std::string &chunk, size_t max_bytes)
	{
		const auto data = MakeData(chunk);
		size_t sent		= 0;

		while (sent < max_bytes)
		{
			sent += chunk.size();

			if (parser.AppendData(data) < 0)
			{
				return sent;
			}
		}

		return 0;
	}

	// Builds a request whose header part (start line + fields, excluding the final CRLFCRLF) is exactly `size` bytes
	std::string MakeRequestWithHeaderSize(size_t size)
	{
		const std::string start = "GET / HTTP/1.1\r\nX-A: ";
		std::string request		= start + std::string(size - start.size(), 'a');
		request += "\r\n\r\n";
		return request;
	}

	std::string MakeRequestWithHeaderCount(size_t count)
	{
		std::string request = "GET / HTTP/1.1\r\n";
		for (size_t i = 0; i < count; i++)
		{
			request += "H" + std::to_string(i) + ": v\r\n";
		}
		request += "\r\n";
		return request;
	}

	// Feeds `request` split at the given offsets and returns the sum of the used lengths,
	// or a negative value as soon as the parser rejects a piece
	ssize_t FeedSplit(HttpRequestHeaderParser &parser, const std::string &request, const std::vector<size_t> &offsets)
	{
		ssize_t total = 0;
		size_t begin  = 0;

		for (auto end : offsets)
		{
			auto used = parser.AppendData(MakeData(request.substr(begin, end - begin)));
			if (used < 0)
			{
				return used;
			}

			total += used;
			begin = end;
		}

		auto used = parser.AppendData(MakeData(request.substr(begin)));
		return (used < 0) ? used : (total + used);
	}
}  // namespace

TEST(HttpParserTest, ParsesSimpleRequest)
{
	HttpRequestHeaderParser parser;

	auto used = parser.AppendData(MakeData("GET /a HTTP/1.1\r\nHost: example.com\r\n\r\n"));

	EXPECT_GT(used, 0);
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
	EXPECT_EQ(parser.GetHeader("Host", "").CStr(), std::string("example.com"));
}

// The terminator split at every possible position must be found, and exactly the header bytes must be consumed
TEST(HttpParserTest, ParsesTerminatorSplitAtEveryPosition)
{
	const std::string request = "GET / HTTP/1.1\r\nHost: a\r\n\r\n";
	const size_t terminator	  = request.size() - 4;

	for (size_t first = 1; first < request.size(); first++)
	{
		HttpRequestHeaderParser parser;

		EXPECT_EQ(FeedSplit(parser, request, {first}), static_cast<ssize_t>(request.size())) << "split at " << first;
		EXPECT_EQ(parser.GetStatus(), StatusCode::OK) << "split at " << first;
	}

	// Three pieces, with the terminator spread over all of them
	HttpRequestHeaderParser parser;
	EXPECT_EQ(FeedSplit(parser, request, {terminator + 1, terminator + 3}), static_cast<ssize_t>(request.size()));
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, DoesNotConsumePipelinedRequest)
{
	HttpRequestHeaderParser parser;

	const std::string first = "GET /a HTTP/1.1\r\nHost: a\r\n\r\n";

	auto used				= parser.AppendData(MakeData(first + "GET /b HTTP/1.1\r\n"));

	EXPECT_EQ(used, static_cast<ssize_t>(first.size()));
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, AllowsHtabAndObsText)
{
	HttpRequestHeaderParser parser;

	EXPECT_GT(parser.AppendData(MakeData("GET / HTTP/1.1\r\nX-Tab:\tvalue\r\nX-Utf8: \xEA\xB0\x80\xEB\x82\x98\r\n\r\n")), 0);
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
}

// Binary payload after the terminator in the same chunk is not part of the header
TEST(HttpParserTest, AllowsBinaryPayloadAfterTerminator)
{
	HttpRequestHeaderParser parser;

	std::string request = std::string("POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\n") + std::string("\0\1\2\3", 4);

	auto used			= parser.AppendData(MakeData(request));

	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
	EXPECT_EQ(used, static_cast<ssize_t>(request.size() - 4));
}

TEST(HttpParserTest, AcceptsHeaderOfMaxSize)
{
	HttpRequestHeaderParser parser;

	EXPECT_GT(parser.AppendData(MakeData(MakeRequestWithHeaderSize(HttpParser::MAX_HEADER_SIZE))), 0);
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
}

// A header of the maximum size must be accepted wherever the packet boundary falls inside the terminator
TEST(HttpParserTest, AcceptsHeaderOfMaxSizeSplitInsideTerminator)
{
	const auto request = MakeRequestWithHeaderSize(HttpParser::MAX_HEADER_SIZE);

	for (size_t tail = 1; tail <= 3; tail++)
	{
		HttpRequestHeaderParser parser;

		EXPECT_EQ(FeedSplit(parser, request, {request.size() - tail}), static_cast<ssize_t>(request.size())) << "tail " << tail;
		EXPECT_EQ(parser.GetStatus(), StatusCode::OK) << "tail " << tail;
	}
}

TEST(HttpParserTest, RejectsHeaderOverMaxSize)
{
	HttpRequestHeaderParser parser;

	EXPECT_LT(parser.AppendData(MakeData(MakeRequestWithHeaderSize(HttpParser::MAX_HEADER_SIZE + 1))), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, RejectsHeaderOverMaxSizeSplitInsideTerminator)
{
	const auto request = MakeRequestWithHeaderSize(HttpParser::MAX_HEADER_SIZE + 1);

	for (size_t tail = 1; tail <= 3; tail++)
	{
		HttpRequestHeaderParser parser;

		EXPECT_LT(FeedSplit(parser, request, {request.size() - tail}), 0) << "tail " << tail;
		EXPECT_NE(parser.GetStatus(), StatusCode::OK) << "tail " << tail;
	}
}

// A header without the terminator must be rejected once it grows past the limit
TEST(HttpParserTest, RejectsEndlessHeaderWithoutTerminator)
{
	HttpRequestHeaderParser parser;

	ASSERT_GE(parser.AppendData(MakeData("GET / HTTP/1.1\r\nX-A: ")), 0);

	auto rejected_at = FeedUntilRejected(parser, std::string(1024, 'a'), 1024 * 1024);

	EXPECT_NE(rejected_at, 0U) << "1 MB of header data without CRLFCRLF was accepted";
	EXPECT_LE(rejected_at, HttpParser::MAX_HEADER_SIZE + 1024);
	EXPECT_NE(parser.GetStatus(), StatusCode::PartialContent);
}

TEST(HttpParserTest, RejectsSingleOversizedHeader)
{
	HttpRequestHeaderParser parser;

	std::string request = "GET / HTTP/1.1\r\nX-A: " + std::string(2 * 1024 * 1024, 'a') + "\r\n\r\n";

	EXPECT_LT(parser.AppendData(MakeData(request)), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, AcceptsMaxHeaderCount)
{
	HttpRequestHeaderParser parser;

	EXPECT_GT(parser.AppendData(MakeData(MakeRequestWithHeaderCount(HttpParser::MAX_HEADER_COUNT))), 0);
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, RejectsHeaderCountOverMax)
{
	HttpRequestHeaderParser parser;

	EXPECT_LT(parser.AppendData(MakeData(MakeRequestWithHeaderCount(HttpParser::MAX_HEADER_COUNT + 1))), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::OK);
}

// `NUL` in the middle of a chunk, with the terminator in the same chunk
TEST(HttpParserTest, RejectsNulInChunkWithTerminator)
{
	HttpRequestHeaderParser parser;

	std::string request = std::string("GET / HTTP/1.1\r\nHost: a\r\nX: ") + std::string(1, '\0') + "zz\r\n\r\n";

	EXPECT_LT(parser.AppendData(MakeData(request)), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::PartialContent);
}

// `NUL` in the middle of a chunk that does not complete the header
TEST(HttpParserTest, RejectsNulInChunkWithoutTerminator)
{
	HttpRequestHeaderParser parser;

	std::string chunk = std::string("GET / HTTP/1.1\r\nHost: a\r\nX: ") + std::string(1, '\0') + "zz";

	EXPECT_LT(parser.AppendData(MakeData(chunk)), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::PartialContent);
}

TEST(HttpParserTest, RejectsBareLfInHeaderLine)
{
	HttpRequestHeaderParser parser;

	EXPECT_LT(parser.AppendData(MakeData("GET / HTTP/1.1\r\nOrigin: x\nSet-Cookie: y\r\n\r\n")), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, RejectsBareCrInHeaderLine)
{
	HttpRequestHeaderParser parser;

	EXPECT_LT(parser.AppendData(MakeData("GET / HTTP/1.1\r\nOrigin: x\rSet-Cookie: y\r\n\r\n")), 0);
	EXPECT_NE(parser.GetStatus(), StatusCode::OK);
}

TEST(HttpParserTest, ParsesContentLength)
{
	HttpRequestHeaderParser parser;

	ASSERT_GT(parser.AppendData(MakeData("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 0012\r\n\r\n")), 0);
	EXPECT_EQ(parser.GetStatus(), StatusCode::OK);
	EXPECT_TRUE(parser.HasContentLength());
	EXPECT_EQ(parser.GetContentLength(), 12u);
}

// A value that is not a decimal number, or does not fit in 64 bits, leaves the length of the body unknown.
TEST(HttpParserTest, RejectsInvalidContentLength)
{
	for (const auto *value : {"abc", "-1", "+5", "", "5, 5", "1.5", "18446744073709551616", "99999999999999999999"})
	{
		HttpRequestHeaderParser parser;

		EXPECT_LT(parser.AppendData(MakeData(std::string("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: ") + value + "\r\n\r\n")), 0) << value;
	}
}

// Two different lengths leave the length of the body unknown, while the same length repeated is harmless.
TEST(HttpParserTest, RejectsConflictingContentLength)
{
	HttpRequestHeaderParser conflicting;
	EXPECT_LT(conflicting.AppendData(MakeData("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\ncontent-length: 6\r\n\r\n")), 0);

	HttpRequestHeaderParser repeated;
	EXPECT_GT(repeated.AppendData(MakeData("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\ncontent-length: 5\r\n\r\n")), 0);
	EXPECT_EQ(repeated.GetContentLength(), 5u);
}
