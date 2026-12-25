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
		using pvd::Stream::ClearRtpClocks;
		using pvd::Stream::OnSourceChanged;
		using pvd::Stream::PeekRtpTimestampUs;
		using pvd::Stream::RegisterRtpClock;
		using pvd::Stream::SeedStartTimestampUsIfUnset;
		using pvd::Stream::SetRtcpSrWaitTimeoutMs;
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
	EXPECT_EQ(*w0, 3991334000ULL * 90000ULL + 512ULL);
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
	EXPECT_EQ(*v0, static_cast<uint64_t>(kNtpSec) * 90000ULL);

	// Convert difference to microseconds using relative offset to verify sub-ms precision.
	int64_t v0_rel_us = static_cast<int64_t>(*v0 - static_cast<uint64_t>(kNtpSec) * 90000ULL) * 1000000LL / 90000LL;
	int64_t a0_rel_us = static_cast<int64_t>(*a0 - static_cast<uint64_t>(kNtpSec) * 48000ULL) * 1000000LL / 48000LL;
	EXPECT_NEAR(a0_rel_us - v0_rel_us, 40000, 15);

	// Next audio SR advances RTP by +1920 (40ms) while NTP slews backwards (-5ms relative to a0, -45ms drift).
	constexpr uint32_t kLsw35Ms = static_cast<uint32_t>((35ULL << 32) / 1000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec, kLsw35Ms, 51920u));
	auto a1 = clock.CalcPTS(2, 50960u);
	auto a2 = clock.CalcPTS(2, 51920u);
	auto a3 = clock.CalcPTS(2, 52880u);
	auto a4 = clock.CalcPTS(2, 53840u);
	auto a5 = clock.CalcPTS(2, 54800u);
	ASSERT_TRUE(a1.has_value());
	ASSERT_TRUE(a2.has_value());
	ASSERT_TRUE(a3.has_value());
	ASSERT_TRUE(a4.has_value());
	ASSERT_TRUE(a5.has_value());
	// Forward RTP progression must remain strictly monotonic while slewing to the new SR offset.
	EXPECT_GT(*a1, *a0);
	EXPECT_GT(*a2, *a1);
	EXPECT_GT(*a3, *a2);
	EXPECT_GT(*a4, *a3);
	EXPECT_GT(*a5, *a4);
}

TEST(ProviderStreamClockTest, SeededStartOriginKeepsZeroBasedCrossTrackPtsExactWithoutDiscontinuity)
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

	// Pre-seed common origin from the minimum across buffered tracks before emitting packet 0.
	auto v_peek = stream.PeekRtpTimestampUs(1, 90000u);
	auto a_peek = stream.PeekRtpTimestampUs(2, 48000u);
	ASSERT_TRUE(v_peek.has_value());
	ASSERT_TRUE(a_peek.has_value());
	stream.SeedStartTimestampUsIfUnset(std::min(*v_peek, *a_peek));

	// Emit audio (+40ms) first, then video (+0ms), then audio (+60ms): zero discontinuity!
	int64_t audio_pts_0 = -1;
	int64_t video_pts_0 = -1;
	int64_t audio_pts_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48000, std::numeric_limits<uint32_t>::max(), audio_pts_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 90000, std::numeric_limits<uint32_t>::max(), video_pts_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48960, std::numeric_limits<uint32_t>::max(), audio_pts_1));

	EXPECT_NEAR(audio_pts_0, 1920, 2);
	EXPECT_EQ(video_pts_0, 0);
	EXPECT_NEAR(audio_pts_1 - audio_pts_0, 960, 1);  // exact +20ms step, no 60ms jump
}

TEST(ProviderStreamClockTest, OriginalTimestampModePreservesAbsoluteNtpAndSkipsStartupSeeding)
{
	RtpSyncTestStream stream_a;
	stream_a.SetTimestampMode(TimestampMode::Original);
	stream_a.AddTrack(MakeTrack(1, cmn::MediaType::Video, 90000));
	stream_a.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream_a.RegisterRtpClock(1, 1.0 / 90000.0);
	stream_a.RegisterRtpClock(2, 1.0 / 48000.0);

	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	stream_a.UpdateSenderReportTimestamp(1, kNtpSec, 0u, 90000u);
	stream_a.UpdateSenderReportTimestamp(2, kNtpSec, kLsw40Ms, 48000u);

	// Seeding must be ignored in TimestampMode::Original so emitting audio (+40ms)
	// before video (+0ms) does not shift output timestamps by +40ms.
	auto v_peek = stream_a.PeekRtpTimestampUs(1, 90000u);
	ASSERT_TRUE(v_peek.has_value());
	stream_a.SeedStartTimestampUsIfUnset(*v_peek);

	int64_t a0 = -1;
	int64_t v0 = -1;
	ASSERT_TRUE(stream_a.AdjustRtpTimestamp(2, 48000, std::numeric_limits<uint32_t>::max(), a0));
	ASSERT_TRUE(stream_a.AdjustRtpTimestamp(1, 90000, std::numeric_limits<uint32_t>::max(), v0));
	EXPECT_NEAR(v0, static_cast<int64_t>(kNtpSec) * 90000LL, 2);
	EXPECT_NEAR(a0, static_cast<int64_t>(kNtpSec) * 48000LL + 1920LL, 2);

	// An independently started Original-mode stream 10s later shares the exact same NTP epoch.
	RtpSyncTestStream stream_b;
	stream_b.SetTimestampMode(TimestampMode::Original);
	stream_b.AddTrack(MakeTrack(1, cmn::MediaType::Video, 90000));
	stream_b.RegisterRtpClock(1, 1.0 / 90000.0);
	stream_b.UpdateSenderReportTimestamp(1, kNtpSec + 10u, 0u, 5000u);

	int64_t v_b0 = -1;
	ASSERT_TRUE(stream_b.AdjustRtpTimestamp(1, 5000, std::numeric_limits<uint32_t>::max(), v_b0));
	EXPECT_NEAR(v_b0 - v0, 10LL * 90000LL, 2);
}


TEST(LipSyncClockTest, OneTickDeltaRemainsStrictlyIncreasingAndCtsBoundsDtsSlew)
{
	// 1. A 1-tick RTP increment after a 1-tick backward SR adjustment must still advance PTS strictly.
	LipSyncClock one_tick_clock;
	ASSERT_TRUE(one_tick_clock.RegisterRtpClock(1, 1.0 / 90000.0));
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kOneTick90kLsw = static_cast<uint32_t>(((1ULL << 32) + 45000ULL) / 90000ULL);
	ASSERT_TRUE(one_tick_clock.UpdateSenderReportTime(1, kNtpSec, kOneTick90kLsw, 1000u));
	auto p0 = one_tick_clock.CalcPTS(1, 1000u);
	ASSERT_TRUE(p0.has_value());

	// Second SR shifts offset backward by 1 tick (RTP advanced +10, NTP advanced +9 ticks).
	constexpr uint32_t kTenTick90kLsw = static_cast<uint32_t>(((10ULL << 32) + 45000ULL) / 90000ULL);
	ASSERT_TRUE(one_tick_clock.UpdateSenderReportTime(1, kNtpSec, kTenTick90kLsw, 1010u));

	auto p1 = one_tick_clock.CalcPTS(1, 1001u);  // delta == 1 (+1) -> slew == 0 so p1 > p0
	auto p2 = one_tick_clock.CalcPTS(1, 1002u);  // consecutive +1 (+2 total) -> slew == 0 so p2 > p1
	auto p3 = one_tick_clock.CalcPTS(1, 1004u);  // delta == 2 -> slew == 1 so p3 > p2 and converged
	ASSERT_TRUE(p1.has_value());
	ASSERT_TRUE(p2.has_value());
	ASSERT_TRUE(p3.has_value());
	EXPECT_GT(*p1, *p0);
	EXPECT_GT(*p2, *p1);
	EXPECT_GT(*p3, *p2);

	// 2. CTS B-frame video: PTS/CTS 60/60ms (DTS=0) then -45ms backward SR shift, then 150/120ms (raw DTS=30ms),
	//    90/30ms (raw DTS=60ms), 120/30ms (raw DTS=90ms). DTS must advance strictly (0 < 15ms < 30ms < 45ms).
	RtpSyncTestStream stream;
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream.RegisterRtpClock(1, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);

	constexpr uint32_t kLsw55Ms = static_cast<uint32_t>((55ULL << 32) / 1000ULL);
	stream.UpdateSenderReportTimestamp(1, kNtpSec, 0u, 100000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec, 0u, 50000u);

	int64_t pts0 = -1, dts0 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 105400, std::numeric_limits<uint32_t>::max(), pts0, dts0, 5400, true));
	EXPECT_EQ(dts0, 0);
	EXPECT_EQ(pts0, 5400);

	// Next video SR advances RTP by 100ms (+9000 ticks) while NTP only advances 55ms (-45ms backward shift).
	stream.UpdateSenderReportTimestamp(1, kNtpSec, kLsw55Ms, 109000u);

	int64_t pts1 = -1, dts1 = -1;
	int64_t pts2 = -1, dts2 = -1;
	int64_t pts3 = -1, dts3 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 113500, std::numeric_limits<uint32_t>::max(), pts1, dts1, 10800, true));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 108100, std::numeric_limits<uint32_t>::max(), pts2, dts2, 2700, true));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 110800, std::numeric_limits<uint32_t>::max(), pts3, dts3, 2700, true));

	EXPECT_GT(dts1, dts0);
	EXPECT_GT(dts2, dts1);
	EXPECT_GT(dts3, dts2);
	EXPECT_NEAR(dts1, 1350, 2);  // +15ms (not -15ms!)
	EXPECT_NEAR(dts2, 2700, 2);  // +30ms
	EXPECT_NEAR(dts3, 4050, 2);  // +45ms
}


TEST(LipSyncClockTest, PtsOrderedCtsFramesPreserveMonotonicDtsAfterReorder)
{
	// Frames arrive out of the RTP jitter buffer in PTS order (I, B, B, P):
	//   I0: PTS=60ms,  CTS=60ms  -> raw DTS =  0ms
	//   B1: PTS=90ms,  CTS=30ms  -> raw DTS = 60ms
	//   B2: PTS=120ms, CTS=30ms  -> raw DTS = 90ms
	//   P3: PTS=150ms, CTS=120ms -> raw DTS = 30ms
	// With a -45ms backward SR shift right after I0, evaluating SR slew by
	// decode timestamp (rather than arrival order) must yield reordered DTS
	// values 0, +15, +30, +45ms (strictly increasing).
	RtpSyncTestStream stream;
	stream.AddTrack(MakeTrack(1, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream.RegisterRtpClock(1, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);

	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw55Ms = static_cast<uint32_t>((55ULL << 32) / 1000ULL);
	stream.UpdateSenderReportTimestamp(1, kNtpSec, 0u, 100000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec, 0u, 50000u);

	int64_t pts_i0 = -1, dts_i0 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 105400, std::numeric_limits<uint32_t>::max(), pts_i0, dts_i0, 5400, true));
	EXPECT_EQ(dts_i0, 0);

	// -45ms backward SR shift (+100ms RTP vs +55ms NTP).
	stream.UpdateSenderReportTimestamp(1, kNtpSec, kLsw55Ms, 109000u);

	int64_t pts_b1 = -1, dts_b1 = -1;
	int64_t pts_b2 = -1, dts_b2 = -1;
	int64_t pts_p3 = -1, dts_p3 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 108100, std::numeric_limits<uint32_t>::max(), pts_b1, dts_b1, 2700, true));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 110800, std::numeric_limits<uint32_t>::max(), pts_b2, dts_b2, 2700, true));

	// Another forward SR carrying the same -45ms offset arrives mid-GOP after B2 and before P3:
	// P3 must still interpolate within the reorder window rather than dropping to -15ms.
	constexpr uint32_t kLsw155Ms = static_cast<uint32_t>((155ULL << 32) / 1000ULL);
	stream.UpdateSenderReportTimestamp(1, kNtpSec, kLsw155Ms, 118000u);

	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 113500, std::numeric_limits<uint32_t>::max(), pts_p3, dts_p3, 10800, true));

	EXPECT_NEAR(dts_p3, 1350, 2);  // +15ms (not -15ms!)
	EXPECT_NEAR(dts_b1, 2700, 2);  // +30ms
	EXPECT_NEAR(dts_b2, 4050, 2);  // +45ms
	EXPECT_LT(dts_i0, dts_p3);
	EXPECT_LT(dts_p3, dts_b1);
	EXPECT_LT(dts_b1, dts_b2);
}

TEST(ProviderStreamClockTest, SourceChangeAndReregisterResetRtpClockForLowerSessionOrigin)
{
	constexpr uint32_t kNtpSec = 3991334000u;

	// 1. Re-registering an existing track ID replaces clock state and clears readiness.
	LipSyncClock clock;
	ASSERT_TRUE(clock.RegisterRtpClock(2, 1.0 / 48000.0));
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec, 0u, 48000000u));
	EXPECT_TRUE(clock.IsEnabled());
	auto p_old = clock.CalcPTS(2, 48000000u);
	ASSERT_TRUE(p_old.has_value());

	ASSERT_TRUE(clock.RegisterRtpClock(2, 1.0 / 48000.0));
	EXPECT_FALSE(clock.IsEnabled());
	ASSERT_TRUE(clock.UpdateSenderReportTime(2, kNtpSec + 5u, 0u, 1000u));
	EXPECT_TRUE(clock.IsEnabled());
	auto p_new_0 = clock.CalcPTS(2, 1000u);
	auto p_new_1 = clock.CalcPTS(2, 1960u);
	ASSERT_TRUE(p_new_0.has_value());
	ASSERT_TRUE(p_new_1.has_value());
	EXPECT_EQ(*p_new_1 - *p_new_0, 960u);

	// 2. Full PullStream/RtspcStream reconnect sequence: ClearRtpClocks + RegisterRtpClock + OnSourceChanged.
	RtpSyncTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream.RegisterRtpClock(0, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);

	stream.UpdateSenderReportTimestamp(0, kNtpSec, 0u, 90000000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec, 0u, 48000000u);

	int64_t v_s1_0 = -1, v_s1_1 = -1;
	int64_t a_s1_0 = -1, a_s1_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 90000000, std::numeric_limits<uint32_t>::max(), v_s1_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48000000, std::numeric_limits<uint32_t>::max(), a_s1_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 90003000, std::numeric_limits<uint32_t>::max(), v_s1_1));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48000960, std::numeric_limits<uint32_t>::max(), a_s1_1));
	EXPECT_EQ(a_s1_1 - a_s1_0, 960);

	// Reconnect to a new RTSP session whose RTP timestamps start near zero (2000 / 1000).
	stream.ClearRtpClocks();
	stream.RegisterRtpClock(0, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);
	stream.OnSourceChanged();

	// Before the new session's SRs arrive, packets wait for SR readiness rather than using stale clocks.
	int64_t pre_sr_pts = -1;
	EXPECT_FALSE(stream.AdjustRtpTimestamp(2, 1000, std::numeric_limits<uint32_t>::max(), pre_sr_pts));

	stream.UpdateSenderReportTimestamp(0, kNtpSec + 10u, 0u, 2000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec + 10u, 0u, 1000u);

	int64_t a_s2_0 = -1, a_s2_1 = -1;
	int64_t v_s2_0 = -1, v_s2_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 1000, std::numeric_limits<uint32_t>::max(), a_s2_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 1960, std::numeric_limits<uint32_t>::max(), a_s2_1));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 2000, std::numeric_limits<uint32_t>::max(), v_s2_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 5000, std::numeric_limits<uint32_t>::max(), v_s2_1));

	// Timestamps continue seamlessly from Session 1 and advance immediately without freezing.
	EXPECT_GE(a_s2_0, a_s1_1);
	EXPECT_EQ(a_s2_1 - a_s2_0, 960);
	EXPECT_GE(v_s2_0, v_s1_1);
	EXPECT_EQ(v_s2_1 - v_s2_0, 3000);

	// 3. OnSourceChanged() alone (without ClearRtpClocks/RegisterRtpClock) also resets
	//    high RTP watermarks (e.g. 48,000,000 -> 300) and requires fresh SRs.
	stream.UpdateSenderReportTimestamp(0, kNtpSec + 20u, 0u, 90000000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec + 20u, 0u, 48000000u);
	int64_t a_high = -1, v_high = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 90000000, std::numeric_limits<uint32_t>::max(), v_high));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 48000000, std::numeric_limits<uint32_t>::max(), a_high));

	stream.OnSourceChanged();
	EXPECT_FALSE(stream.AdjustRtpTimestamp(2, 300, std::numeric_limits<uint32_t>::max(), pre_sr_pts));

	stream.UpdateSenderReportTimestamp(0, kNtpSec + 30u, 0u, 500u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec + 30u, 0u, 300u);
	int64_t a_s3_0 = -1, a_s3_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 300, std::numeric_limits<uint32_t>::max(), a_s3_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 1260, std::numeric_limits<uint32_t>::max(), a_s3_1));
	EXPECT_GE(a_s3_0, a_high);
	EXPECT_EQ(a_s3_1 - a_s3_0, 960);
}

TEST(LipSyncClockTest, OutOfOrderInsertionsPruneDtsHistoryEntriesAndWindow)
{
	LipSyncClock clock;
	ASSERT_TRUE(clock.RegisterRtpClock(1, 1.0 / 90000.0));

	constexpr uint32_t kNtpSec = 3991334000u;
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, kNtpSec, 0u, 100000u));

	// Advance to t = 20s (1,800,000 ticks at 90 kHz); the t = 0 entry (> 10s old) is pruned.
	ASSERT_TRUE(clock.CalcPTS(1, 100000u).has_value());
	ASSERT_TRUE(clock.CalcPTS(1, 1900000u).has_value());
	EXPECT_EQ(clock.GetDtsHistorySize(1), 1u);

	// Inject an out-of-order CTS packet whose extended_dts is 15s older than newest_dts (> 10s window),
	// followed by >100 out-of-order CTS packets inside the 10s window, then a backward SR slew.
	ASSERT_TRUE(clock.CalcPTS(1, 1900000u, /*cts_offset_ticks=*/1350000, /*allow_non_monotonic_pts=*/true).has_value());
	EXPECT_EQ(clock.GetDtsHistorySize(1), 1u);

	for (int i = 1; i <= 120; ++i)
	{
		auto p = clock.CalcPTS(1, 1900000u + static_cast<uint32_t>(i * 10),
							   /*cts_offset_ticks=*/static_cast<int64_t>(i * 20),
							   /*allow_non_monotonic_pts=*/true);
		ASSERT_TRUE(p.has_value());
	}
	EXPECT_EQ(clock.GetDtsHistorySize(1), 64u);

	// Shift SR offset by -20ms at +100ms RTP (+80ms NTP). Because the >10s entry at extended_dts=550,000
	// was pruned immediately upon insertion, a subsequent frame at extended_dts=1,903,000 slews cleanly
	// from the recent anchor rather than interpolating against a stale >10s-old entry.
	constexpr uint32_t kLsw20s080Ms = static_cast<uint32_t>((80ULL << 32) / 1000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, kNtpSec + 20u, kLsw20s080Ms, 1909000u));
	auto p_next = clock.CalcPTS(1, 1903000u, 0, true);
	ASSERT_TRUE(p_next.has_value());
	EXPECT_GT(*p_next, static_cast<uint64_t>(kNtpSec + 20u) * 90000ULL);
}

TEST(LipSyncClockTest, IntermediateReorderedDtsInsertionDoesNotCollapseTimestamps)
{
	LipSyncClock clock;
	ASSERT_TRUE(clock.RegisterRtpClock(1, 1.0 / 90000.0));

	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kOneTick90kLsw = static_cast<uint32_t>(((1ULL << 32) + 45000ULL) / 90000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, kNtpSec, kOneTick90kLsw, 1000u));

	// Frame 0: PTS=1002, CTS=2 -> raw DTS = 1000.
	auto p_1000 = clock.CalcPTS(1, 1002u, /*cts_offset_ticks=*/2, /*allow_non_monotonic_pts=*/true);
	ASSERT_TRUE(p_1000.has_value());
	uint64_t dts_1000 = *p_1000 - 2u;

	// Second SR shifts offset backward by 1 tick (+10 RTP ticks, +9 NTP ticks).
	constexpr uint32_t kTenTick90kLsw = static_cast<uint32_t>(((10ULL << 32) + 45000ULL) / 90000ULL);
	ASSERT_TRUE(clock.UpdateSenderReportTime(1, kNtpSec, kTenTick90kLsw, 1010u));

	// Frame 1 (B-frame arriving before P-frame): PTS=1003, CTS=1 -> raw DTS = 1002.
	auto p_1002 = clock.CalcPTS(1, 1003u, /*cts_offset_ticks=*/1, /*allow_non_monotonic_pts=*/true);
	ASSERT_TRUE(p_1002.has_value());
	uint64_t dts_1002 = *p_1002 - 1u;

	// Frame 2 (P-frame arriving after B-frame): PTS=1004, CTS=3 -> intermediate raw DTS = 1001.
	auto p_1001 = clock.CalcPTS(1, 1004u, /*cts_offset_ticks=*/3, /*allow_non_monotonic_pts=*/true);
	ASSERT_TRUE(p_1001.has_value());
	uint64_t dts_1001 = *p_1001 - 3u;

	// Intermediate raw DTS 1001 must remain strictly distinct from both 1000 and 1002.
	EXPECT_LT(dts_1000, dts_1001);
	EXPECT_LT(dts_1001, dts_1002);
}

TEST(ProviderStreamClockTest, SrToNoSrAndBackReconnectConvertsMicrosecondsToTrackTicks)
{
	RtpSyncTestStream stream;
	stream.AddTrack(MakeTrack(0, cmn::MediaType::Video, 90000));
	stream.AddTrack(MakeTrack(2, cmn::MediaType::Audio, 48000));
	stream.RegisterRtpClock(0, 1.0 / 90000.0);
	stream.RegisterRtpClock(2, 1.0 / 48000.0);

	constexpr uint32_t kNtpSec = 3991334000u;
	stream.UpdateSenderReportTimestamp(0, kNtpSec, 0u, 100000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec, 0u, 50000u);

	// Session 1 runs WITH_RTCP_SR up to t = 10.000s (900,000 video ticks, 480,000 audio ticks).
	int64_t v0 = -1, a0 = -1, v10 = -1, a10 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 100000, std::numeric_limits<uint32_t>::max(), v0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 50000, std::numeric_limits<uint32_t>::max(), a0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 100000 + 900000, std::numeric_limits<uint32_t>::max(), v10));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 50000 + 480000, std::numeric_limits<uint32_t>::max(), a10));
	EXPECT_EQ(v10, 900000);
	EXPECT_EQ(a10, 480000);

	// Session 2 reconnects to a server that sends NO RTCP SRs -> falls back to SINGLE_DELTA.
	stream.OnSourceChanged();
	stream.SetRtcpSrWaitTimeoutMs(-1);

	int64_t pending_pts = -1;
	// First packet starts the wait timer; immediate next packet triggers timeout -> SINGLE_DELTA.
	EXPECT_FALSE(stream.AdjustRtpTimestamp(2, 7000, std::numeric_limits<uint32_t>::max(), pending_pts));

	int64_t a_delta_0 = -1, a_delta_1 = -1;
	int64_t v_delta_0 = -1, v_delta_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 7000, std::numeric_limits<uint32_t>::max(), a_delta_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 7960, std::numeric_limits<uint32_t>::max(), a_delta_1));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 9000, std::numeric_limits<uint32_t>::max(), v_delta_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 12000, std::numeric_limits<uint32_t>::max(), v_delta_1));

	// 10s in microseconds (10,000,000 us) must convert to ~480,000 ticks at 48 kHz (not 10,000,000 ticks!)
	// and ~900,000 ticks at 90 kHz, keeping audio and video synchronized across the fallback.
	EXPECT_NEAR(a_delta_0, 480000, 2);
	EXPECT_EQ(a_delta_1 - a_delta_0, 960);
	EXPECT_NEAR(v_delta_0, 900000, 2);
	EXPECT_EQ(v_delta_1 - v_delta_0, 3000);

	// Session 3 reconnects back to an SR-enabled source -> resumes cleanly from ~10.033s.
	stream.OnSourceChanged();
	stream.SetRtcpSrWaitTimeoutMs(3000);
	stream.UpdateSenderReportTimestamp(0, kNtpSec + 30u, 0u, 2000u);
	stream.UpdateSenderReportTimestamp(2, kNtpSec + 30u, 0u, 1000u);

	int64_t a_sr_0 = -1, v_sr_0 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(0, 2000, std::numeric_limits<uint32_t>::max(), v_sr_0));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(2, 1000, std::numeric_limits<uint32_t>::max(), a_sr_0));
	EXPECT_NEAR(v_sr_0, 903000, 2);
	EXPECT_NEAR(a_sr_0, 481600, 2);
}

TEST(ProviderStreamClockTest, ConcurrentSrUpdateBetweenPeekAndFirstConvertPreservesNonNegativeOrigin)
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

	auto v_peek = stream.PeekRtpTimestampUs(1, 90000u);
	auto a_peek = stream.PeekRtpTimestampUs(2, 48000u);
	ASSERT_TRUE(v_peek.has_value());
	ASSERT_TRUE(a_peek.has_value());
	stream.SeedStartTimestampUsIfUnset(std::min(*v_peek, *a_peek));

	// Concurrent video SR arrives BEFORE the first buffered video frame is converted:
	// RTP advances +10ms (+900 ticks) while NTP advances only +5ms (-5ms backward SR shift).
	constexpr uint32_t kLsw5Ms = static_cast<uint32_t>((5ULL << 32) / 1000ULL);
	stream.UpdateSenderReportTimestamp(1, kNtpSec, kLsw5Ms, 90900u);

	int64_t v_pts_0 = -1, v_dts_0 = -1;
	int64_t v_pts_1 = -1, v_dts_1 = -1;
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 90000, std::numeric_limits<uint32_t>::max(), v_pts_0, v_dts_0, 0, false));
	ASSERT_TRUE(stream.AdjustRtpTimestamp(1, 93000, std::numeric_limits<uint32_t>::max(), v_pts_1, v_dts_1, 0, false));

	// Startup frame 0 must use the latched SR snapshot (0, not -450 / -5ms!), and frame 1 slews smoothly.
	EXPECT_EQ(v_pts_0, 0);
	EXPECT_EQ(v_dts_0, 0);
	EXPECT_GT(v_pts_1, v_pts_0);
}
