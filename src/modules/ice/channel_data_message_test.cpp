//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "stun/channel_data_message.h"

#include <base/ovlibrary/ovlibrary.h>
#include <gtest/gtest.h>

#include "ice_packet_identifier.h"
#include "ice_tcp_demultiplexer.h"

namespace
{
	// Builds [channel number (0x4000)][Length = length_field][total_size - 4 bytes of zero payload]
	std::shared_ptr<ov::Data> MakeChannelData(uint16_t length_field, size_t total_size)
	{
		auto packet = std::make_shared<ov::Data>();
		packet->SetLength(total_size);

		auto buffer = packet->GetWritableDataAs<uint8_t>();
		::memset(buffer, 0, total_size);
		buffer[0] = 0x40;
		buffer[1] = 0x00;
		buffer[2] = static_cast<uint8_t>(length_field >> 8);
		buffer[3] = static_cast<uint8_t>(length_field & 0xFF);

		return packet;
	}
}  // namespace

// A packet whose Length field says more bytes than the datagram carries must be rejected.
// Length 0xFFF9..0xFFFF makes (4 + Length + padding) exceed 16 bits.
TEST(ChannelDataMessage, LoadRejectsLengthFieldLargerThanPacket)
{
	for (uint32_t length_field = 0xFFF9; length_field <= 0xFFFF; length_field++)
	{
		SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length_field);

		auto packet = MakeChannelData(static_cast<uint16_t>(length_field), 8);

		ChannelDataMessage message;
		EXPECT_FALSE(message.Load(std::const_pointer_cast<const ov::Data>(packet)));
		EXPECT_EQ(message.GetLastErrorCode(), ChannelDataMessage::LastErrorCode::NOT_ENOUGH_DATA);

		ChannelDataMessage message_by_ref;
		EXPECT_FALSE(message_by_ref.Load(*packet));
	}
}

// Whenever Load() succeeds, GetData() must be usable (IcePort passes it straight to FindPacketType()).
TEST(ChannelDataMessage, LoadSuccessImpliesNonNullData)
{
	for (uint32_t length_field : {0xFFF8u, 0xFFF9u, 0xFFFCu, 0xFFFDu, 0xFFFFu})
	{
		SCOPED_TRACE(::testing::Message() << "Length=0x" << std::hex << length_field);

		auto packet = MakeChannelData(static_cast<uint16_t>(length_field), 8);

		ChannelDataMessage message;
		if (message.Load(std::const_pointer_cast<const ov::Data>(packet)))
		{
			ASSERT_NE(message.GetData(), nullptr);
		}
	}
}

// The largest valid message (Length 0xFFFF, padded to 65540 bytes) loads normally.
TEST(ChannelDataMessage, LoadMaxLengthMessage)
{
	auto packet = MakeChannelData(0xFFFF, 4 + 0xFFFF + 1);

	ChannelDataMessage message;
	ASSERT_TRUE(message.Load(std::const_pointer_cast<const ov::Data>(packet)));
	ASSERT_NE(message.GetData(), nullptr);
	EXPECT_EQ(message.GetData()->GetLength(), 0xFFFFu);
	EXPECT_EQ(message.GetPacketLength(), 65540u);
}

TEST(ChannelDataMessage, LoadNormalMessage)
{
	auto packet = MakeChannelData(0x0010, 4 + 0x10);

	ChannelDataMessage message;
	ASSERT_TRUE(message.Load(std::const_pointer_cast<const ov::Data>(packet)));
	ASSERT_NE(message.GetData(), nullptr);
	EXPECT_EQ(message.GetData()->GetLength(), 0x10u);
	EXPECT_EQ(message.GetPacketLength(), 20u);
}

// TURN/TCP: a Length field that does not fit in 16 bits after padding must wait for more data
// instead of emitting a 4 byte packet.
TEST(IceTcpDemultiplexer, ChannelDataWithOversizedLengthWaitsForMoreData)
{
	IceTcpDemultiplexer demultiplexer;
	demultiplexer.SetMode(IceTcpDemultiplexer::Mode::TURN);

	auto packet = MakeChannelData(0xFFFF, 8);

	EXPECT_TRUE(demultiplexer.AppendData(packet->GetData(), packet->GetLength()));
	EXPECT_FALSE(demultiplexer.IsAvailablePacket());
}
