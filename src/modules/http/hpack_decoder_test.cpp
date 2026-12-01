//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <vector>

#include "hpack/decoder.h"

namespace
{
	// The header block references the first `bytes.size()` bytes of a larger buffer.
	// The zero padding after the block is valid Huffman data (each 5 zero bits decode to '0'),
	// so a decoder that reads past the end of the block decodes it successfully instead of failing by accident.
	struct HeaderBlock
	{
		explicit HeaderBlock(const std::vector<uint8_t> &bytes)
			: _buffer(bytes)
		{
			_buffer.resize(bytes.size() + 128 * 1024, 0x00);
			data = std::make_shared<ov::Data>(_buffer.data(), bytes.size(), true);
		}

		std::shared_ptr<const ov::Data> data;

	private:
		std::vector<uint8_t> _buffer;
	};
}  // namespace

TEST(HpackDecoder, HuffmanLiteralWithinBlock)
{
	// RFC 7541 C.4.1: :method GET, :scheme http, :path /, :authority www.example.com (Huffman)
	const std::vector<uint8_t> block = {
		0x82, 0x86, 0x84, 0x41, 0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	ASSERT_TRUE(decoder.Decode(HeaderBlock(block).data, header_fields));
	ASSERT_EQ(header_fields.size(), 4u);
	EXPECT_STREQ(header_fields[3].GetName().CStr(), ":authority");
	EXPECT_STREQ(header_fields[3].GetValue().CStr(), "www.example.com");
}

TEST(HpackDecoder, HuffmanValueOneByteLongerThanBlockIsRejected)
{
	// Literal without indexing, indexed name (:authority = 1), Huffman value length 3, 2 bytes follow
	const std::vector<uint8_t> block = {0x01, 0x83, 0x82, 0x82};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields));
}

TEST(HpackDecoder, HuffmanValueLongerThanBlockIsRejected)
{
	// Literal without indexing, indexed name (:authority = 1), Huffman value length 20, 2 bytes follow
	const std::vector<uint8_t> block = {0x01, 0x94, 0x82, 0x82};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields));
}

TEST(HpackDecoder, HuffmanValueWithExtendedLengthIsRejected)
{
	// Length prefix 0x7F with a continuation (0xFF 0xFF 0x03) that makes the length 65662, but only 2 bytes follow
	const std::vector<uint8_t> block = {0x01, 0xFF, 0xFF, 0xFF, 0x03, 0x82, 0x82};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields));
}

TEST(HpackDecoder, EmptyLiteralValueIsAccepted)
{
	// Literal without indexing, indexed name (:authority = 1), empty value
	const std::vector<uint8_t> block = {0x01, 0x00};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	ASSERT_TRUE(decoder.Decode(HeaderBlock(block).data, header_fields));
	ASSERT_EQ(header_fields.size(), 1u);
	EXPECT_STREQ(header_fields[0].GetName().CStr(), ":authority");
	EXPECT_STREQ(header_fields[0].GetValue().CStr(), "");
}

TEST(HpackDecoder, TableSizeUpdateToZeroIsAccepted)
{
	// Dynamic table size update to 0, then :method GET
	const std::vector<uint8_t> block = {0x20, 0x82};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	ASSERT_TRUE(decoder.Decode(HeaderBlock(block).data, header_fields));
	EXPECT_EQ(header_fields.size(), 1u);
}

TEST(HpackDecoder, TableSizeUpdateAboveLimitIsRejected)
{
	// Dynamic table size update to 4097 (0b001 11111, then 4097 - 31 = 4066 as an integer continuation)
	const std::vector<uint8_t> block = {0x3F, 0xE2, 0x1F};

	std::vector<http::hpack::HeaderField> header_fields;

	http::hpack::Decoder limited(4096);
	EXPECT_FALSE(limited.Decode(HeaderBlock(block).data, header_fields));

	http::hpack::Decoder unlimited;
	EXPECT_TRUE(unlimited.Decode(HeaderBlock(block).data, header_fields));
}

TEST(HpackDecoder, HeaderListOverLimitIsReported)
{
	// Two :authority fields of 32 + 10 + 3 bytes each against a limit of 80
	const std::vector<uint8_t> block = {0x01, 0x03, 'a', 'b', 'c', 0x01, 0x03, 'a', 'b', 'c'};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;
	bool exceeded = false;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields, 80, &exceeded));
	EXPECT_TRUE(exceeded);

	header_fields.clear();
	EXPECT_TRUE(decoder.Decode(HeaderBlock(block).data, header_fields, 200, &exceeded));
	EXPECT_FALSE(exceeded);
}

TEST(HpackDecoder, BlockEndingBeforeStringLengthIsRejected)
{
	// Literal without indexing, indexed name (:authority = 1), and the block ends before the value
	const std::vector<uint8_t> block = {0x01};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields));
}

TEST(HpackDecoder, BlockEndingBeforeLiteralNameIsRejected)
{
	// Literal with incremental indexing, new name, and the block ends before the name
	const std::vector<uint8_t> block = {0x40};

	http::hpack::Decoder decoder;
	std::vector<http::hpack::HeaderField> header_fields;

	EXPECT_FALSE(decoder.Decode(HeaderBlock(block).data, header_fields));
}
