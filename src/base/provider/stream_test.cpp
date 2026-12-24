//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include "stream.h"

// The provider stream clock feeds cue markers and timed events. It is the
// newest dts over every media track, plus the wall time passed since it
// arrived.

namespace
{
	class ClockTestStream : public pvd::Stream
	{
	public:
		ClockTestStream()
			: pvd::Stream(StreamSourceType::Rtmp)
		{
		}

		void FeedPacket(uint32_t track_id, int64_t pts, int64_t dts, bool keyframe = false)
		{
			auto track = GetTrack(track_id);
			ASSERT_NE(track, nullptr);

			auto data = std::make_shared<ov::Data>();
			uint8_t byte = 0x00;
			data->Append(&byte, 1);

			auto packet = std::make_shared<MediaPacket>(track->GetMediaType(), track_id, data, pts, dts, 0,
														keyframe ? MediaPacketFlag::Key : MediaPacketFlag::NoFlag,
														cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
			UpdateLastTimestampStat(track, packet);
		}

		// The stored clock without the elapsed wall time, for exact assertions
		int64_t GetClockMs()
		{
			ov::LockGuard lock(_timestamp_mutex);
			return _last_media_timestamp_ms;
		}
	};

	std::shared_ptr<MediaTrack> MakeTrack(uint32_t id, cmn::MediaType type, int32_t timescale)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetMediaType(type);
		track->SetCodecId(type == cmn::MediaType::Video ? cmn::MediaCodecId::H264 : cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, timescale);
		return track;
	}
}  // namespace

TEST(ProviderStreamClockTest, LeadingTrackDrivesTheClock)
{
	ClockTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Audio, 48000));

	stream.FeedPacket(0, 0, 0, true);
	stream.FeedPacket(1, 48 * 1500, 48 * 1500);	 // audio at 1500 ms, ahead of video

	EXPECT_EQ(stream.GetClockMs(), 1500);
	EXPECT_GE(stream.GetCurrentTimestampMs(), 1500);
}

TEST(ProviderStreamClockTest, LaggingTrackDoesNotPullTheClockBack)
{
	ClockTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Audio, 48000));

	stream.FeedPacket(1, 48 * 2000, 48 * 2000);
	stream.FeedPacket(0, 90 * 500, 90 * 500, true);	 // video still at 500 ms

	EXPECT_EQ(stream.GetClockMs(), 2000);
}

TEST(ProviderStreamClockTest, UnsetDtsFallsBackToPts)
{
	ClockTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));

	stream.FeedPacket(0, 90 * 700, -1, true);

	EXPECT_EQ(stream.GetClockMs(), 700);
}

TEST(ProviderStreamClockTest, RestartedTrackReanchorsTheClock)
{
	ClockTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));

	stream.FeedPacket(0, 90 * 60000, 90 * 60000, true);
	ASSERT_EQ(stream.GetClockMs(), 60000);

	// The same track restarts from zero: holding the old maximum would stamp
	// every event far ahead of the media from here on
	stream.FeedPacket(0, 0, 0, true);
	EXPECT_EQ(stream.GetClockMs(), 0);
}

TEST(ProviderStreamClockTest, PermanentlyLaggingTrackDoesNotReanchor)
{
	ClockTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Audio, 48000));

	// Audio runs a minute behind video for the whole stream. Each track only
	// moves forward on its own, so neither packet is a restart.
	for (int64_t second = 0; second < 3; second++)
	{
		stream.FeedPacket(0, 90000 * (70 + second), 90000 * (70 + second), true);
		stream.FeedPacket(1, 48000 * (10 + second), 48000 * (10 + second));
		EXPECT_EQ(stream.GetClockMs(), (70 + second) * 1000);
	}
}


namespace
{
	class RtpSyncTestStream : public pvd::Stream
	{
	public:
		RtpSyncTestStream()
			: pvd::Stream(StreamSourceType::Rtmp)
		{
		}

		using pvd::Stream::AdjustRtpTimestamp;
		using pvd::Stream::PeekRtpTimestampUs;
		using pvd::Stream::RegisterRtpClock;
		using pvd::Stream::SeedStartTimestampUsIfUnset;
		using pvd::Stream::UpdateSenderReportTimestamp;
	};
}  // namespace

TEST(LipSyncClockTest, HandlesZeroRtpTimestampAnd32BitWrapBetweenSrAndRtp)
{
	LipSyncClock clock;
	ASSERT_TRUE(clock.RegisterRtpClock(1, 1.0 / 90000.0));

	// Start with rtp_timestamp == 0 (previously _last_rtp_timestamp == 0 sentinel reset on next packet).
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, 3991334000u, 0u, 0u));
	auto pts0 = clock.CalcPTS(1, 0u);
	auto pts1 = clock.CalcPTS(1, 3000u);
	ASSERT_TRUE(pts0.has_value());
	ASSERT_TRUE(pts1.has_value());
	EXPECT_EQ(*pts1 - *pts0, 3000u);

	// 32-bit wrap across 0 again: 0xFFFFF448 (-3000) -> 0 -> 3000.
	LipSyncClock wrap_clock;
	ASSERT_TRUE(wrap_clock.RegisterRtpClock(1, 1.0 / 90000.0));
	ASSERT_TRUE(wrap_clock.UpdateSenderReportTime(1, 3991334000u, 0u, 0xFFFFFF00u));

	// First RTP packet arrives across the 32-bit wrap (+512 ticks after SR).
	auto w0 = wrap_clock.CalcPTS(1, 0x00000100u);
	auto w1 = wrap_clock.CalcPTS(1, 0x00000100u + 3000u);
	ASSERT_TRUE(w0.has_value());
	ASSERT_TRUE(w1.has_value());
	EXPECT_EQ(*w0, 3600ULL * 90000ULL + 512ULL);
	EXPECT_EQ(*w1 - *w0, 3000u);
}

TEST(LipSyncClockTest, PreservesExactQ32PrecisionAndMonotonicityUnderBackwardSrJitter)
{
	LipSyncClock clock;
	ASSERT_TRUE(clock.RegisterRtpClock(1, 1.0 / 90000.0));
	ASSERT_TRUE(clock.RegisterRtpClock(2, 1.0 / 48000.0));

	// 2026+ NTP epoch (3,991,334,000s): audio SR is +40.000ms ahead of video SR.
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, kNtpSec, 0u, 100000u));
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec, kLsw40Ms, 50000u));
	EXPECT_TRUE(clock.IsEnabled());

	auto v0 = clock.CalcPTS(1, 100000u);
	auto a0 = clock.CalcPTS(2, 50000u);
	ASSERT_TRUE(v0.has_value());
	ASSERT_TRUE(a0.has_value());

	// Convert both to microseconds: audio must be +40,000 us relative to video.
	int64_t v0_us = static_cast<int64_t>(*v0) * 1000000LL / 90000LL;
	int64_t a0_us = static_cast<int64_t>(*a0) * 1000000LL / 48000LL;
	EXPECT_NEAR(a0_us - v0_us, 40000, 15);

	// Next audio SR advances RTP by +960 (20ms) while NTP only advances +5ms (-15ms backward jitter).
	constexpr uint32_t kLsw45Ms = static_cast<uint32_t>((45ULL << 32) / 1000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec, kLsw45Ms, 50960u));

	// Even if SR slewed back by 25ms (> 20ms packet step), PTS must never move backwards.
	constexpr uint32_t kLsw35Ms = static_cast<uint32_t>((35ULL << 32) / 1000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec, kLsw35Ms, 51920u));
	auto a1 = clock.CalcPTS(2, 50960u);
	ASSERT_TRUE(a1.has_value());
	EXPECT_GE(*a1, *a0);

	auto a2 = clock.CalcPTS(2, 51920u);
	auto a3 = clock.CalcPTS(2, 52880u);
	ASSERT_TRUE(a2.has_value());
	ASSERT_TRUE(a3.has_value());
	EXPECT_GE(*a2, *a1);
	EXPECT_GT(*a3, *a2);
}

TEST(ProviderStreamClockTest, AdjustRtpTimestampKeepsCrossTrackPtsNonNegative)
{
	RtpSyncTestStream stream;
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream.RegisterRtpClock(1, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);

	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	stream.UpdateSenderReportTimestamp(1, kNtpSec, 0u, 90000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec, kLsw40Ms, 48000u);

	// Audio packet (+40ms NTP) arrives before video frame (0ms NTP).
	// Without re-anchoring _start_timestamp_us, video frame 0 got negative PTS (-3600).
	int64_t audio_pts_0 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48000, std::numeric_limits<uint32_t>::max(), audio_pts_0));
	EXPECT_EQ(audio_pts_0, 0);

	int64_t video_pts_0 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 90000, std::numeric_limits<uint32_t>::max(), video_pts_0));
	EXPECT_GE(video_pts_0, 0);

	// Subsequent packets on both tracks are strictly positive and NTP-aligned (+60ms audio vs +33.33ms video).
	int64_t audio_pts_1 = -1;
	int64_t video_pts_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48960, std::numeric_limits<uint32_t>::max(), audio_pts_1));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 93000, std::numeric_limits<uint32_t>::max(), video_pts_1));
	EXPECT_NEAR(audio_pts_1, 2880, 2);  // 60ms at 48kHz
	EXPECT_NEAR(video_pts_1, 3000, 2);  // 33.33ms at 90kHz
}
