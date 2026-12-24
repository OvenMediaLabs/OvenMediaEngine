//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: RtcpTransportCcFeedbackGenerator (atomic check-and-generate)
//
//==============================================================================
#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "rtcp_info/rtcp_transport_cc_feedback_generator.h"
#include "rtp_header_extension/rtp_header_extension_transport_cc.h"
#include "rtp_header_extension/rtp_header_extensions.h"
#include "rtp_packet.h"

namespace
{
constexpr uint8_t kExtId = 5;
constexpr uint32_t kSenderSsrc = 0x11111111;
constexpr uint32_t kMediaSsrc = 0xDEADBEEF;

// Build a received RTP packet carrying a transport-wide sequence number.
// SetExtensions writes only the wire buffer (GetExtension reads the parsed
// map), so serialize and re-parse to populate it the way the receive path does.
std::shared_ptr<RtpPacket> MakeTwccPacket(uint16_t tw_seq, uint16_t rtp_seq)
{
	auto src = std::make_shared<RtpPacket>();
	src->SetPayloadType(96);
	src->SetSequenceNumber(rtp_seq);
	src->SetSsrc(kMediaSsrc);
	src->SetTimestamp(static_cast<uint32_t>(rtp_seq) * 90);

	auto ext = std::make_shared<RtpHeaderExtensionTransportCc>(kExtId);
	ext->SetSequenceNumber(tw_seq);

	RtpHeaderExtensions extensions;
	extensions.AddExtention(ext);
	src->SetExtensions(extensions);

	uint8_t payload[16] = {0};
	src->SetPayload(payload, sizeof(payload));

	return std::make_shared<RtpPacket>(src->GetData());
}

bool ParseTwccPacket(const std::shared_ptr<RtcpPacket> &rtcp, TransportCc &out)
{
	auto data = rtcp->GetData();
	if (data == nullptr)
	{
		return false;
	}
	size_t block_size = 0;
	RtcpPacket wire;
	if (wire.Parse(data->GetDataAs<uint8_t>(), data->GetLength(), block_size) == false)
	{
		return false;
	}
	return out.Parse(wire);
}
}  // namespace

// Sanity: the helper produces a packet whose transport-wide seq round-trips.
// If this fails, the generator tests below are testing the wrong thing.
TEST(RtcpTransportCcFeedbackGenerator, HelperRoundTripsExtension)
{
	auto packet = MakeTwccPacket(1234, 1000);
	auto value = packet->GetExtension<uint16_t>(kExtId);
	ASSERT_TRUE(value.has_value());
	EXPECT_EQ(*value, 1234);
}

// No packets accumulated -> nothing to send regardless of elapsed time.
TEST(RtcpTransportCcFeedbackGenerator, EmptyReturnsNull)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// The fix: check-and-consume happen under one lock. After a message is
// generated the batch is consumed, so an immediate second call returns null
// even though the 0ms interval check would otherwise pass again.
TEST(RtcpTransportCcFeedbackGenerator, GeneratesThenResets)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1, 1000)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(2, 1001)));

	ASSERT_NE(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// When the interval has not elapsed the batch must be kept, not consumed.
TEST(RtcpTransportCcFeedbackGenerator, NotElapsedKeepsBatch)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(1, 1000)));

	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(100000), nullptr);
	EXPECT_NE(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);
}

// Many threads add and generate against one generator: must not crash or
// deadlock, and must still produce feedback. Run under ThreadSanitizer to
// catch data races on the generator's internal state.
TEST(RtcpTransportCcFeedbackGenerator, ConcurrentAddAndGenerate)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);

	std::vector<std::shared_ptr<RtpPacket>> pool;
	for (int i = 0; i < 256; i++)
	{
		pool.push_back(MakeTwccPacket(static_cast<uint16_t>(i), static_cast<uint16_t>(1000 + i)));
	}

	constexpr int kThreads = 8;
	constexpr int kIters = 500;
	std::atomic<int> generated{0};

	std::vector<std::thread> threads;
	for (int t = 0; t < kThreads; t++)
	{
		threads.emplace_back([&, t]() {
			for (int i = 0; i < kIters; i++)
			{
				gen.AddReceivedRtpPacket(pool[(t * kIters + i) % pool.size()]);
				if (gen.GenerateTransportCcMessageIfElapsed(0) != nullptr)
				{
					generated.fetch_add(1);
				}
			}
		});
	}
	for (auto &thread : threads)
	{
		thread.join();
	}

	EXPECT_GT(generated.load(), 0);
}

// Out-of-order UDP packets within the active window must mark every received
// sequence number as received with telescoping 250us deltas (including signed
// negative deltas), and must not rewind the next feedback window's base seq.
TEST(RtcpTransportCcFeedbackGenerator, OutOfOrderPacketsPreserveStatusDeltasAndNextWindowBase)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	const auto t0 = gen.GetCreatedTime();

	// 100 arrives at 65.50ms (262 ticks; ref_time = 1 -> 256 ticks, first delta = +6)
	// 102 arrives at 67.00ms (268 ticks)
	// 101 arrives late at 68.25ms (273 ticks -> delta(100->101)=+11, delta(101->102)=-5)
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(100, 1000), t0 + std::chrono::microseconds(65500)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(102, 1002), t0 + std::chrono::microseconds(67000)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(101, 1001), t0 + std::chrono::microseconds(68250)));

	auto rtcp_1 = gen.GenerateTransportCcMessageIfElapsed(0);
	ASSERT_NE(rtcp_1, nullptr);

	TransportCc parsed_1;
	ASSERT_TRUE(ParseTwccPacket(rtcp_1, parsed_1));

	EXPECT_EQ(parsed_1.GetBaseSequenceNumber(), 100);
	EXPECT_EQ(parsed_1.GetPacketStatusCount(), 3);
	EXPECT_EQ(parsed_1.GetReferenceTime(), 1);

	auto f0 = parsed_1.GetPacketFeedbackInfo(0);
	auto f1 = parsed_1.GetPacketFeedbackInfo(1);
	auto f2 = parsed_1.GetPacketFeedbackInfo(2);
	ASSERT_NE(f0, nullptr);
	ASSERT_NE(f1, nullptr);
	ASSERT_NE(f2, nullptr);

	EXPECT_EQ(f0->_wide_sequence_number, 100);
	EXPECT_TRUE(f0->_received);
	EXPECT_EQ(f0->_received_delta, 6);
	EXPECT_EQ(f0->_arrival_time_ms, 65);

	EXPECT_EQ(f1->_wide_sequence_number, 101);
	EXPECT_TRUE(f1->_received);
	EXPECT_EQ(f1->_received_delta, 11);
	EXPECT_EQ(f1->_arrival_time_ms, 68);

	EXPECT_EQ(f2->_wide_sequence_number, 102);
	EXPECT_TRUE(f2->_received);
	EXPECT_EQ(f2->_delta_size, 2);
	EXPECT_EQ(f2->_received_delta, -5);
	EXPECT_EQ(f2->_arrival_time_ms, 67);

	// A late duplicate from the already-flushed window must not open a backward
	// feedback message or rewind _highest_wide_sequence_number.
	EXPECT_FALSE(gen.AddReceivedRtpPacket(MakeTwccPacket(101, 1001), t0 + std::chrono::microseconds(70000)));
	EXPECT_EQ(gen.GenerateTransportCcMessageIfElapsed(0), nullptr);

	// Next window starts cleanly at 103 (not 102) and supports cross-boundary
	// reorder when 104 arrives before 103.
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(104, 1004), t0 + std::chrono::microseconds(72000)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(103, 1003), t0 + std::chrono::microseconds(73000)));

	auto rtcp_2 = gen.GenerateTransportCcMessageIfElapsed(0);
	ASSERT_NE(rtcp_2, nullptr);

	TransportCc parsed_2;
	ASSERT_TRUE(ParseTwccPacket(rtcp_2, parsed_2));

	EXPECT_EQ(parsed_2.GetBaseSequenceNumber(), 103);
	EXPECT_EQ(parsed_2.GetPacketStatusCount(), 2);
	ASSERT_TRUE(parsed_2.GetPacketFeedbackInfo(0)->_received);
	ASSERT_TRUE(parsed_2.GetPacketFeedbackInfo(1)->_received);
	EXPECT_EQ(parsed_2.GetPacketFeedbackInfo(0)->_received_delta, 36);  // 73.0ms (292 ticks) - 64.0ms (256 ticks)
	EXPECT_EQ(parsed_2.GetPacketFeedbackInfo(1)->_received_delta, -4);  // 72.0ms (288 ticks) - 73.0ms (292 ticks)
}

TEST(RtcpTransportCcFeedbackGenerator, HandlesOutOfOrderAcross16BitSequenceWrap)
{
	RtcpTransportCcFeedbackGenerator gen(kExtId, kSenderSsrc);
	const auto t0 = gen.GetCreatedTime();

	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(65534, 10), t0 + std::chrono::milliseconds(10)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(0, 12), t0 + std::chrono::milliseconds(12)));
	ASSERT_TRUE(gen.AddReceivedRtpPacket(MakeTwccPacket(65535, 11), t0 + std::chrono::milliseconds(13)));

	auto rtcp = gen.GenerateTransportCcMessageIfElapsed(0);
	ASSERT_NE(rtcp, nullptr);

	TransportCc parsed;
	ASSERT_TRUE(ParseTwccPacket(rtcp, parsed));

	EXPECT_EQ(parsed.GetBaseSequenceNumber(), 65534);
	ASSERT_EQ(parsed.GetPacketStatusCount(), 3);
	EXPECT_TRUE(parsed.GetPacketFeedbackInfo(0)->_received);
	EXPECT_TRUE(parsed.GetPacketFeedbackInfo(1)->_received);
	EXPECT_TRUE(parsed.GetPacketFeedbackInfo(2)->_received);
	EXPECT_EQ(parsed.GetPacketFeedbackInfo(2)->_received_delta, -4);
}
