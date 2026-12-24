//==============================================================================
//
//  OvenMediaEngine - Unit Tests
//
//  Covers: RtpMinimalJitterBuffer 16-bit sequence wraparound, reordering, loss
//          expiry across wrap, initial seq == 0, and RtpRtcp contiguous drain
//
//==============================================================================
#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

#include "base/info/media_track.h"
#include "rtp_minimal_jitter_buffer.h"
#include "rtp_packet.h"
#include "rtp_rtcp.h"

namespace
{
constexpr uint32_t kAudioTrackId = 2;
constexpr uint32_t kAudioSsrc = 0x55AA1234;
constexpr uint8_t kAudioPt = 111;

std::shared_ptr<RtpPacket> MakeAudioPacket(uint16_t seq, uint32_t ts = 0)
{
	auto p = std::make_shared<RtpPacket>();
	p->SetPayloadType(kAudioPt);
	p->SetSequenceNumber(seq);
	p->SetTimestamp(ts == 0 ? static_cast<uint32_t>(seq) * 960 : ts);
	p->SetSsrc(kAudioSsrc);
	p->SetMarker(true);
	const uint8_t opus_frame[] = {0x78, 0x01, 0x02, 0x03};
	p->SetPayload(opus_frame, sizeof(opus_frame));
	return p;
}

class AudioRecordingObserver : public RtpRtcpInterface
{
public:
	void OnRtpFrameReceived(const std::vector<std::shared_ptr<RtpPacket>> &packets) override
	{
		for (const auto &p : packets)
		{
			_delivered_seqs.push_back(p->SequenceNumber());
		}
	}
	void OnRtcpReceived(const std::shared_ptr<RtcpInfo> &) override {}

	std::vector<uint16_t> _delivered_seqs;
};
}  // namespace

TEST(RtpMinimalJitterBuffer, StartsAtSequenceZeroAndRejectsWrappedPredecessor)
{
	RtpMinimalJitterBuffer buf(20);

	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(0)));
	auto first = buf.PopAvailablePacket();
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(first->SequenceNumber(), 0);

	// 65535 arriving after 0 was already delivered is late and must be rejected.
	EXPECT_FALSE(buf.InsertPacket(MakeAudioPacket(65535)));

	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(1)));
	auto second = buf.PopAvailablePacket();
	ASSERT_NE(second, nullptr);
	EXPECT_EQ(second->SequenceNumber(), 1);
}

TEST(RtpMinimalJitterBuffer, DeliversInOrderAcrossSequenceWrap)
{
	RtpMinimalJitterBuffer buf(20);

	for (uint16_t seq : {static_cast<uint16_t>(65534), static_cast<uint16_t>(65535),
						 static_cast<uint16_t>(0), static_cast<uint16_t>(1)})
	{
		ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(seq)));
		auto popped = buf.PopAvailablePacket();
		ASSERT_NE(popped, nullptr);
		EXPECT_EQ(popped->SequenceNumber(), seq);
	}
}

TEST(RtpMinimalJitterBuffer, ReordersAcrossSequenceWrapAndWaitsAtZero)
{
	RtpMinimalJitterBuffer buf(40);

	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(65534)));
	auto p0 = buf.PopAvailablePacket();
	ASSERT_NE(p0, nullptr);
	EXPECT_EQ(p0->SequenceNumber(), 65534);

	// 0 arrives out-of-order before 65535; must be accepted and held for 65535.
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(0)));
	EXPECT_EQ(buf.PopAvailablePacket(), nullptr);

	// 65535 arrives in time; both 65535 and 0 must now pop in order.
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(65535)));
	auto p1 = buf.PopAvailablePacket();
	ASSERT_NE(p1, nullptr);
	EXPECT_EQ(p1->SequenceNumber(), 65535);

	auto p2 = buf.PopAvailablePacket();
	ASSERT_NE(p2, nullptr);
	EXPECT_EQ(p2->SequenceNumber(), 0);

	// Now _next_sequence_number is wrapped 1; if 1 is delayed and 2 arrives, it must wait
	// (previously _next_sequence_number == 0 sentinel skipped the wait when 0 was missing).
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(2)));
	EXPECT_EQ(buf.PopAvailablePacket(), nullptr);
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(1)));
	auto p3 = buf.PopAvailablePacket();
	ASSERT_NE(p3, nullptr);
	EXPECT_EQ(p3->SequenceNumber(), 1);
	auto p4 = buf.PopAvailablePacket();
	ASSERT_NE(p4, nullptr);
	EXPECT_EQ(p4->SequenceNumber(), 2);
}

TEST(RtpMinimalJitterBuffer, Lost65535AndLostZeroExpireInUnwrappedOrder)
{
	RtpMinimalJitterBuffer buf(20);

	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(65533)));
	auto first = buf.PopAvailablePacket();
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(first->SequenceNumber(), 65533);

	// 65534 is lost; 65535 and 0 arrive and sit in the map simultaneously.
	// Unwrapped ordering must keep 65535 ahead of 0 (raw uint16_t map put 0 first).
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(65535)));
	ASSERT_TRUE(buf.InsertPacket(MakeAudioPacket(0)));
	EXPECT_EQ(buf.PopAvailablePacket(), nullptr);

	std::this_thread::sleep_for(std::chrono::milliseconds(15));

	auto after_gap_1 = buf.PopAvailablePacket();
	ASSERT_NE(after_gap_1, nullptr);
	EXPECT_EQ(after_gap_1->SequenceNumber(), 65535);

	auto after_gap_2 = buf.PopAvailablePacket();
	ASSERT_NE(after_gap_2, nullptr);
	EXPECT_EQ(after_gap_2->SequenceNumber(), 0);
	EXPECT_FALSE(buf.HasAvailablePacket());

	// Late 65534 arriving after expiry must be rejected.
	EXPECT_FALSE(buf.InsertPacket(MakeAudioPacket(65534)));

	// Also verify missing 0 after 65535 waits half-buffer before expiring to 1.
	RtpMinimalJitterBuffer buf2(20);
	ASSERT_TRUE(buf2.InsertPacket(MakeAudioPacket(65535)));
	ASSERT_NE(buf2.PopAvailablePacket(), nullptr);

	ASSERT_TRUE(buf2.InsertPacket(MakeAudioPacket(1)));
	EXPECT_EQ(buf2.PopAvailablePacket(), nullptr);

	std::this_thread::sleep_for(std::chrono::milliseconds(15));
	auto after_zero_loss = buf2.PopAvailablePacket();
	ASSERT_NE(after_zero_loss, nullptr);
	EXPECT_EQ(after_zero_loss->SequenceNumber(), 1);
}

TEST(RtpMinimalJitterBuffer, RtpRtcpDrainsAllContiguousPacketsAfterReorder)
{
	auto observer = std::make_shared<AudioRecordingObserver>();
	auto rtp_rtcp = std::make_shared<RtpRtcp>(observer);

	auto track = std::make_shared<MediaTrack>();
	track->SetId(kAudioTrackId);
	track->SetMediaType(cmn::MediaType::Audio);
	track->SetCodecId(cmn::MediaCodecId::Opus);
	track->SetTimeBase(1, 48000);
	track->SetOriginBitstream(cmn::BitstreamFormat::OPUS_RTP_RFC_7587);

	RtpRtcp::RtpTrackIdentifier id(kAudioTrackId);
	id.ssrc = kAudioSsrc;
	ASSERT_TRUE(rtp_rtcp->AddRtpReceiver(track, id));
	ASSERT_TRUE(rtp_rtcp->Start());

	// Deliver 65534 in order.
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeAudioPacket(65534)->GetData());
	ASSERT_EQ(observer->_delivered_seqs.size(), 1u);

	// 0 and 1 arrive before 65535 -> held in jitter buffer.
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeAudioPacket(0)->GetData());
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeAudioPacket(1)->GetData());
	EXPECT_EQ(observer->_delivered_seqs.size(), 1u);

	// When 65535 arrives, RtpRtcp must drain 65535, 0, and 1 immediately instead
	// of leaving 0 and 1 queued permanently behind subsequent arrivals.
	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeAudioPacket(65535)->GetData());
	const std::vector<uint16_t> expected = {65534, 65535, 0, 1};
	EXPECT_EQ(observer->_delivered_seqs, expected);

	rtp_rtcp->OnDataReceivedFromNextNode(NodeType::Srtp, MakeAudioPacket(2)->GetData());
	EXPECT_EQ(observer->_delivered_seqs.back(), 2);

	rtp_rtcp->Stop();
}
