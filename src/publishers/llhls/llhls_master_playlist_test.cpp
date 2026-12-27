//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <base/info/media_track.h>
#include <base/info/media_track_group.h>
#include <base/info/track_stats.h>

#include "llhls_chunklist.h"
#include "llhls_master_playlist.h"

namespace
{
	std::shared_ptr<MediaTrack> MakeBypassTrack(
		int32_t id,
		cmn::MediaType type,
		cmn::MediaCodecId codec,
		const ov::String &variant_name,
		int32_t config_bitrate = 0,
		double config_fps = 0.0)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetMediaType(type);
		track->SetCodecId(codec);
		track->SetPublicName(variant_name);
		track->SetVariantName(variant_name);
		track->SetBitrateByConfig(config_bitrate);
		if (type == cmn::MediaType::Video)
		{
			track->SetResolution(1920, 1080);
			if (config_fps > 0.0)
			{
				track->SetFrameRateByConfig(config_fps);
			}
		}
		else if (type == cmn::MediaType::Audio)
		{
			track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
			track->SetSampleRate(48000);
		}
		track->LinkStats(std::make_shared<TrackStats>());
		return track;
	}
}  // namespace

TEST(LLHlsMasterPlaylistBandwidth, RefreshesCachedFallbackOnceBypassTrackStatsAreMeasured)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 0, 0.0);
	auto audio = MakeBypassTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, "a0", 0, 0.0);

	auto v_group = std::make_shared<MediaTrackGroup>("v0");
	v_group->AddTrack(video);
	auto a_group = std::make_shared<MediaTrackGroup>("a0");
	a_group->AddTrack(audio);

	LLHlsMasterPlaylist master;
	master.SetDefaultOptions(false, true);
	master.SetChunkPath("/app/stream/");
	master.SetTrackCodecs(1, "avc1.640028");
	master.SetTrackCodecs(2, "mp4a.40.2");
	ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
	ASSERT_TRUE(master.AddMediaCandidateGroup(a_group, [](const auto &) { return "chunklist_1_audio.m3u8"; }));
	ASSERT_TRUE(master.AddStreamInfo("v0", 0, "a0", ""));
	master.UpdateCacheForDefaultPlaylist();

	// Before packets are measured, fallback BANDWIDTH=1000000 is served without AVERAGE-BANDWIDTH=0
	auto initial = master.ToString("", false, true, true);
	EXPECT_NE(initial.IndexOf("BANDWIDTH=1000000,RESOLUTION=1920x1080,FRAME-RATE=30.000"), -1) << initial.CStr();
	EXPECT_EQ(initial.IndexOf("AVERAGE-BANDWIDTH=0"), -1) << initial.CStr();

	// SRT/WebRTC bypass TrackStats measures live bitrate and 60 fps after 1s of media
	video->GetStats()->SetBitrateByMeasured(3500000);
	video->GetStats()->SetFrameRateByMeasured(60.0);
	audio->GetStats()->SetBitrateByMeasured(160000);

	auto refreshed = master.ToString("", false, true, true);
	EXPECT_NE(refreshed.IndexOf("BANDWIDTH=3660000,AVERAGE-BANDWIDTH=3660000,RESOLUTION=1920x1080,FRAME-RATE=60.000"), -1) << refreshed.CStr();
}

TEST(LLHlsMasterPlaylistBandwidth, TracksCompletedSegmentPeakAndMultilingualAudioMax)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 2000000, 30.0);
	auto audio_en = MakeBypassTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, "audio", 128000, 0.0);
	auto audio_es = MakeBypassTrack(3, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, "audio", 256000, 0.0);

	auto v_group = std::make_shared<MediaTrackGroup>("v0");
	v_group->AddTrack(video);
	auto a_group = std::make_shared<MediaTrackGroup>("audio");
	a_group->AddTrack(audio_en);
	a_group->AddTrack(audio_es);

	LLHlsMasterPlaylist master;
	master.SetDefaultOptions(false, true);
	master.SetChunkPath("/app/stream/");
	master.SetTrackCodecs(1, "avc1.640028");
	master.SetTrackCodecs(2, "mp4a.40.2");
	ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
	ASSERT_TRUE(master.AddMediaCandidateGroup(a_group, [](const auto &t) { return ov::String::FormatString("chunklist_%d_audio.m3u8", t->GetId()); }));
	ASSERT_TRUE(master.AddStreamInfo("v0", 0, "audio", ""));
	master.UpdateCacheForDefaultPlaylist();

	// Initial configured sum uses max audio rendition in group: 2,000,000 + 256,000 = 2,256,000
	auto initial = master.ToString("", false, true, true);
	EXPECT_NE(initial.IndexOf("BANDWIDTH=2256000,AVERAGE-BANDWIDTH=2256000"), -1) << initial.CStr();

	// Chunklist accumulates partial sizes into completed segment peak/average bitrates
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 10, 6, 1.0, "init.m4s", true);
	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	// Two 3.0s partials totaling 1,500,000 B over 6.0s -> 2,000,000 bps
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 3.0, 750000, "p0_0.m4s", "p0_1.m4s", true, false));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(1, 3000, 3.0, 750000, "p0_1.m4s", "p1_0.m4s", true, true));

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(1, "seg_1.m4s"));
	// Two 3.0s partials totaling 2,250,000 B over 6.0s -> 3,000,000 bps peak (avg across seg 0+1 = 2,500,000 bps)
	chunklist.AppendPartialSegmentInfo(1, LLHlsChunklist::SegmentInfo(0, 6000, 3.0, 1125000, "p1_0.m4s", "p1_1.m4s", true, false));
	chunklist.AppendPartialSegmentInfo(1, LLHlsChunklist::SegmentInfo(1, 9000, 3.0, 1125000, "p1_1.m4s", "p2_0.m4s", true, true));

	auto [v_peak, v_avg] = chunklist.GetSegmentBitrates();
	EXPECT_EQ(v_peak, 3000000U);
	EXPECT_EQ(v_avg, 2500000U);

	EXPECT_TRUE(master.UpdateTrackSegmentBitrates(1, v_peak, v_avg));
	auto updated = master.ToString("", false, true, true);
	// Peak = 3,000,000 + 256,000 = 3,256,000; Avg = 2,500,000 + 256,000 = 2,756,000
	EXPECT_NE(updated.IndexOf("BANDWIDTH=3256000,AVERAGE-BANDWIDTH=2756000"), -1) << updated.CStr();
}

TEST(LLHlsMasterPlaylistBandwidth, DvrRewindAndLiveWindowsReportMatchingWindowBitrates)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 2000000, 30.0);
	auto v_group = std::make_shared<MediaTrackGroup>("v0");
	v_group->AddTrack(video);

	// max_segment_count = 2 -> live (rewind=false) lists last_completed - 2 .. last_completed (newest 3),
	// while rewind=true lists all retained segments from _segments.begin().
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 2, 6, 1.0, "init.m4s", true);

	// Segment 0: 3,000,000 B over 6.0s -> 4,000,000 bps
	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 6.0, 3000000, "p0.m4s", "p1.m4s", true, true));

	// Segments 1..3: 750,000 B over 6.0s -> 1,000,000 bps each
	for (uint32_t seq = 1; seq <= 3; ++seq)
	{
		chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(seq, ov::String::FormatString("seg_%u.m4s", seq)));
		chunklist.AppendPartialSegmentInfo(seq, LLHlsChunklist::SegmentInfo(0, seq * 6000, 6.0, 750000, "p.m4s", "p_next.m4s", true, true));
	}

	auto windows = chunklist.GetWindowSegmentBitrates();
	// Rewind window (segs 0..3): peak = 4,000,000 bps, avg = (3,000,000 + 2,250,000) * 8 / 24s = 1,750,000 bps
	EXPECT_EQ(windows.rewind.first, 4000000U);
	EXPECT_EQ(windows.rewind.second, 1750000U);
	// Live window (segs 1..3): peak = 1,000,000 bps, avg = 1,000,000 bps
	EXPECT_EQ(windows.live.first, 1000000U);
	EXPECT_EQ(windows.live.second, 1000000U);

	LLHlsMasterPlaylist master;
	master.SetDefaultOptions(false, true);
	master.SetChunkPath("/app/stream/");
	master.SetTrackCodecs(1, "avc1.640028");
	ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
	ASSERT_TRUE(master.AddStreamInfo("v0", 0, "", ""));

	LLHlsMasterPlaylist::TrackWindowBitrates metrics;
	metrics.live = {windows.live.first, windows.live.second};
	metrics.rewind = {windows.rewind.first, windows.rewind.second};
	master.SetTrackSegmentBitrates(1, metrics);
	master.UpdateCacheForDefaultPlaylist();

	auto rewind_out = master.ToString("", false, true, true);
	EXPECT_NE(rewind_out.IndexOf("BANDWIDTH=4000000,AVERAGE-BANDWIDTH=1750000"), -1) << rewind_out.CStr();

	auto live_out = master.ToString("", false, false, true);
	EXPECT_NE(live_out.IndexOf("BANDWIDTH=1000000,AVERAGE-BANDWIDTH=1000000"), -1) << live_out.CStr();
}

TEST(LLHlsMasterPlaylistBandwidth, SkipsUnreferencedTracksAndRefreshesOnCumulativeGradualDrift)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 1000000, 30.0);
	auto v_group = std::make_shared<MediaTrackGroup>("v0");
	v_group->AddTrack(video);

	LLHlsMasterPlaylist master;
	master.SetDefaultOptions(false, true);
	master.SetChunkPath("/app/stream/");
	master.SetTrackCodecs(1, "avc1.640028");
	ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
	ASSERT_TRUE(master.AddStreamInfo("v0", 0, "", ""));
	master.SetTrackSegmentBitrates(1, 1000000, 1000000);
	master.UpdateCacheForDefaultPlaylist();

	EXPECT_TRUE(master.HasTrack(1));
	EXPECT_FALSE(master.HasTrack(999));

	// Updates for tracks not referenced by this master playlist are ignored without rebuilding cache
	EXPECT_FALSE(master.UpdateTrackSegmentBitrates(999, 8000000, 8000000));
	EXPECT_NE(master.ToString("", false, true, true).IndexOf("BANDWIDTH=1000000,AVERAGE-BANDWIDTH=1000000"), -1);

	// Gradual 5% reductions compare against the published cache (1,000,000), not the preceding step:
	// 950,000 (5% <= 10%) -> false; 900,000 (10% <= 10%) -> false; 850,000 (15% > 10%) -> true
	EXPECT_FALSE(master.UpdateTrackSegmentBitrates(1, 950000, 950000));
	EXPECT_FALSE(master.UpdateTrackSegmentBitrates(1, 900000, 900000));
	EXPECT_TRUE(master.UpdateTrackSegmentBitrates(1, 850000, 850000));
	EXPECT_NE(master.ToString("", false, true, true).IndexOf("BANDWIDTH=850000,AVERAGE-BANDWIDTH=850000"), -1);
}
