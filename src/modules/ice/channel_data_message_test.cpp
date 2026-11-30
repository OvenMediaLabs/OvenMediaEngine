//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "stun/channel_data_message.h"

#include <base/ovlibrary/byte_io.h>
#include <base/ovlibrary/ovlibrary.h>
#include <gtest/gtest.h>

#include "ice_tcp_demultiplexer.h"

namespace
{
	// Smallest and largest Length whose padded size (4 + Length + padding) is 65536 or more
	constexpr uint32_t MIN_PADDED_OVERFLOW_LENGTH = 0xFFF9;
	constexpr uint32_t MAX_LENGTH				  = 0xFFFF;

	constexpr uint16_t CHANNEL_NUMBER			  = 0x4000;

	// 4 + Length rounded up to a multiple of 4
	size_t PaddedSize(uint32_t length)
	{
		return FIXED_TURN_CHANNEL_HEADER_SIZE + ((static_cast<size_t>(length) + 3) & ~static_cast<size_t>(3));
	}

	// [CHANNEL_NUMBER][Length = length_field][zero bytes up to total_size]
	std::shared_ptr<ov::Data> MakeChannelData(uint16_t length_field, size_t total_size)
	{
		auto packet = std::make_shared<ov::Data>();
		packet->SetLength(total_size);

		auto buffer = packet->GetWritableDataAs<uint8_t>();
		::memset(buffer, 0, total_size);
		ByteWriter<uint16_t>::WriteBigEndian(&buffer[0], CHANNEL_NUMBER);
		ByteWriter<uint16_t>::WriteBigEndian(&buffer[2], length_field);

		return packet;
	}

	// Runs both Load() overloads
	bool Load(ChannelDataMessage &message, const std::shared_ptr<ov::Data> &packet, bool by_reference)
	{
		return by_reference ? message.Load(*packet) : message.Load(packet);
	}
}  // namespace

// A packet shorter than 4 + Length + padding is rejected, including Lengths whose padded size is 65536..65540.
TEST(ChannelDataMessage, LoadRejectsPacketShorterThanLengthField)
{
	for (const bool by_reference : {false, true})
	{
		for (uint32_t length_field = MIN_PADDED_OVERFLOW_LENGTH; length_field <= MAX_LENGTH; length_field++)
		{
			SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length_field << " by_reference=" << by_reference);

			for (const auto total_size : {static_cast<size_t>(FIXED_TURN_CHANNEL_HEADER_SIZE), static_cast<size_t>(8), PaddedSize(length_field) - 1})
			{
				auto packet = MakeChannelData(static_cast<uint16_t>(length_field), total_size);

				ChannelDataMessage message;
				EXPECT_FALSE(Load(message, packet, by_reference)) << "total_size=" << total_size;
				EXPECT_EQ(message.GetLastErrorCode(), ChannelDataMessage::LastErrorCode::NOT_ENOUGH_DATA) << "total_size=" << total_size;
			}
		}
	}
}

// A packet of exactly the padded size loads, and GetData() covers exactly Length bytes.
TEST(ChannelDataMessage, LoadAcceptsPaddedPacketNearUint16Limit)
{
	for (const bool by_reference : {false, true})
	{
		for (uint32_t length_field = MIN_PADDED_OVERFLOW_LENGTH; length_field <= MAX_LENGTH; length_field++)
		{
			SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length_field << " by_reference=" << by_reference);

			auto packet = MakeChannelData(static_cast<uint16_t>(length_field), PaddedSize(length_field));

			ChannelDataMessage message;
			ASSERT_TRUE(Load(message, packet, by_reference));
			ASSERT_NE(message.GetData(), nullptr);
			EXPECT_EQ(message.GetChannelNumber(), CHANNEL_NUMBER);
			EXPECT_EQ(message.GetDataLength(), length_field);
			EXPECT_EQ(message.GetData()->GetLength(), length_field);
			EXPECT_EQ(message.GetPacketLength(), PaddedSize(length_field));
		}
	}
}

TEST(ChannelDataMessage, LoadAcceptsSmallLengths)
{
	for (const bool by_reference : {false, true})
	{
		for (const uint32_t length_field : {0u, 1u, 2u, 3u, 4u, 5u, 16u})
		{
			SCOPED_TRACE(::testing::Message() << "Length=" << length_field << " by_reference=" << by_reference);

			auto packet = MakeChannelData(static_cast<uint16_t>(length_field), PaddedSize(length_field));

			ChannelDataMessage message;
			ASSERT_TRUE(Load(message, packet, by_reference));
			ASSERT_NE(message.GetData(), nullptr);
			EXPECT_EQ(message.GetData()->GetLength(), length_field);
			EXPECT_EQ(message.GetPacketLength(), PaddedSize(length_field));
		}
	}
}

// SetPacket() builds a header and padding that match the payload size, up to the largest Length.
TEST(ChannelDataMessage, SetPacketNearUint16Limit)
{
	for (uint32_t length = 0xFFF8; length <= MAX_LENGTH; length++)
	{
		SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length);

		std::vector<uint8_t> payload(length);
		for (size_t i = 0; i < payload.size(); i++)
		{
			payload[i] = static_cast<uint8_t>(i * 31 + 7);
		}
		auto data = std::make_shared<const ov::Data>(payload.data(), payload.size());

		ChannelDataMessage message;
		ASSERT_TRUE(message.SetPacket(CHANNEL_NUMBER, data));

		auto packet = message.GetPacket();
		ASSERT_NE(packet, nullptr);
		ASSERT_EQ(packet->GetLength(), PaddedSize(length));
		EXPECT_EQ(message.GetPacketLength(), PaddedSize(length));

		auto buffer = packet->GetDataAs<uint8_t>();
		EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(&buffer[0]), CHANNEL_NUMBER);
		EXPECT_EQ(ByteReader<uint16_t>::ReadBigEndian(&buffer[2]), length);
		EXPECT_EQ(::memcmp(&buffer[FIXED_TURN_CHANNEL_HEADER_SIZE], payload.data(), payload.size()), 0);
	}
}

// A payload that does not fit the 16-bit Length field is rejected and no packet is built.
TEST(ChannelDataMessage, SetPacketRejectsPayloadOverUint16Limit)
{
	for (const size_t length : {static_cast<size_t>(MAX_LENGTH) + 1, static_cast<size_t>(MAX_LENGTH) + 4, static_cast<size_t>(100000)})
	{
		SCOPED_TRACE(::testing::Message() << "Length=" << length);

		std::vector<uint8_t> payload(length);
		auto data = std::make_shared<const ov::Data>(payload.data(), payload.size());

		ChannelDataMessage message;
		EXPECT_FALSE(message.SetPacket(CHANNEL_NUMBER, data));
		EXPECT_EQ(message.GetPacket(), nullptr);

		ChannelDataMessage constructed(CHANNEL_NUMBER, data);
		EXPECT_EQ(constructed.GetPacket(), nullptr);
	}
}

// TURN/TCP: a partial ChannelData frame is kept until the rest arrives.
TEST(IceTcpDemultiplexer, ChannelDataWithPartialFrameWaitsForMoreData)
{
	for (uint32_t length_field = MIN_PADDED_OVERFLOW_LENGTH; length_field <= MAX_LENGTH; length_field++)
	{
		SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length_field);

		IceTcpDemultiplexer demultiplexer;
		demultiplexer.SetMode(IceTcpDemultiplexer::Mode::TURN);

		auto packet = MakeChannelData(static_cast<uint16_t>(length_field), PaddedSize(length_field) - 1);

		EXPECT_TRUE(demultiplexer.AppendData(packet->GetData(), packet->GetLength()));
		EXPECT_FALSE(demultiplexer.IsAvailablePacket());
	}
}

// TURN/TCP: a complete frame is extracted whole, padding included.
TEST(IceTcpDemultiplexer, ChannelDataWithMaxLengthIsExtracted)
{
	IceTcpDemultiplexer demultiplexer;
	demultiplexer.SetMode(IceTcpDemultiplexer::Mode::TURN);

	auto packet = MakeChannelData(MAX_LENGTH, PaddedSize(MAX_LENGTH));

	ASSERT_TRUE(demultiplexer.AppendData(packet->GetData(), packet->GetLength()));
	ASSERT_TRUE(demultiplexer.IsAvailablePacket());

	auto extracted = demultiplexer.PopPacket();
	ASSERT_NE(extracted, nullptr);
	ASSERT_NE(extracted->GetData(), nullptr);
	EXPECT_EQ(extracted->GetData()->GetLength(), PaddedSize(MAX_LENGTH));
	EXPECT_FALSE(demultiplexer.IsAvailablePacket());
}
