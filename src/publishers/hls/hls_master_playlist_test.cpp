//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <base/info/media_track.h>
#include <base/info/track_stats.h>
#include <modules/containers/mpegts/mpegts_packager.h>

#include "hls_master_playlist.h"
#include "hls_media_playlist.h"

namespace
{
	std::shared_ptr<MediaTrack> MakeConfiguredTrack(
		uint32_t id,
		cmn::MediaType type,
		cmn::MediaCodecId codec,
		int32_t config_bitrate,
		int32_t last_second_bitrate)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetMediaType(type);
		track->SetCodecId(codec);
		track->SetTimeBase(1, 90000);
		if (type == cmn::MediaType::Video)
		{
			track->SetResolution(1920, 1080);
			track->SetFrameRateByConfig(30.0);
		}
		track->SetBitrateByConfig(config_bitrate);

		auto stats = std::make_shared<TrackStats>();
		stats->SetBitrateLastSecond(last_second_bitrate);
		track->LinkStats(stats);
		return track;
	}

	std::shared_ptr<mpegts::Segment> MakeSizedSegment(
		int64_t number,
		double duration_ms,
		size_t byte_size,
		const ov::String &codecs = "avc1.640028,mp4a.40.2")
	{
		auto segment = std::make_shared<mpegts::Segment>(number, number * 4000, duration_ms);
		segment->SetCodecsParameter(codecs);
		segment->SetUrl(ov::String::FormatString("seg_%" PRId64 ".ts", number));
		if (byte_size > 0)
		{
			auto payload = std::make_shared<ov::Data>(byte_size);
			payload->SetLength(byte_size);
			segment->AddPacketData(payload);
		}
		return segment;
	}
}  // namespace

TEST(HlsMasterPlaylistBandwidth, NeverEmitsBandwidthBelowAverageWhenInstantaneousDips)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);

	// Instantaneous 1s counter (1.8 Mbps + 120 kbps = 1.92 Mbps) is lower than
	// configured average (2.0 Mbps + 256 kbps = 2.256 Mbps)
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 2000000, 1800000));
	media->AddMediaTrackInfo(MakeConfiguredTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, 256000, 120000));

	// Empty-data placeholder segment for CODECS discovery before TS bytes are measured
	media->OnSegmentCreated(MakeSizedSegment(0, 4000.0, 0));

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	auto out = master.ToString(true);
	EXPECT_NE(out.IndexOf("BANDWIDTH=2256000,AVERAGE-BANDWIDTH=2256000"), -1) << out.CStr();
}

TEST(HlsMasterPlaylistBandwidth, DerivesPeakAndAverageFromPackagedSegments)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	media_cfg.segment_count = 3;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 2000000, 1500000));

	// Three 4.0s segments:
	// seg 1: 1,000,000 B -> 2,000,000 bps
	// seg 2: 1,500,000 B -> 3,000,000 bps (peak)
	// seg 3: 1,100,000 B -> 2,200,000 bps
	// Total: 3,600,000 B over 12.0s -> 2,400,000 bps average
	media->OnSegmentCreated(MakeSizedSegment(1, 4000.0, 1000000));
	media->OnSegmentCreated(MakeSizedSegment(2, 4000.0, 1500000));
	media->OnSegmentCreated(MakeSizedSegment(3, 4000.0, 1100000));

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	auto out = master.ToString(false);
	EXPECT_NE(out.IndexOf("BANDWIDTH=3000000,AVERAGE-BANDWIDTH=2400000,RESOLUTION=1920x1080,FRAME-RATE=30.000"), -1) << out.CStr();
}

TEST(HlsMasterPlaylistBandwidth, UsesPositiveFallbackWithoutZeroAverageBeforeMeasurement)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, 0, 0));

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	auto out = master.ToString(true);
	EXPECT_NE(out.IndexOf("#EXT-X-STREAM-INF:BANDWIDTH=1000000,CODECS="), -1) << out.CStr();
	EXPECT_EQ(out.IndexOf("AVERAGE-BANDWIDTH=0"), -1) << out.CStr();
}

TEST(HlsMasterPlaylistBandwidth, OffloadedDvrSegmentPreservesByteLengthWithoutLoadingMissingFile)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	media_cfg.segment_count = 1;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 2000000, 1500000));

	// Segment 1: 2,000,000 B over 4.0s = 4,000,000 bps, recorded at creation then offloaded to DVR disk
	auto dvr_seg = MakeSizedSegment(1, 4000.0, 2000000);
	media->OnSegmentCreated(dvr_seg);
	dvr_seg->ResetData();
	dvr_seg->SetFilePath("/nonexistent/dvr_test/seg_1.ts");
	EXPECT_FALSE(dvr_seg->IsDataInMemory());
	EXPECT_TRUE(dvr_seg->IsDataInFile());
	EXPECT_EQ(dvr_seg->GetDataLength(), 2000000U);

	// Segments 2 and 3: 1,000,000 B over 4.0s = 2,000,000 bps each
	auto seg_2 = MakeSizedSegment(2, 4000.0, 1000000);
	auto seg_3 = MakeSizedSegment(3, 4000.0, 1000000);
	media->OnSegmentCreated(seg_2);
	media->OnSegmentCreated(seg_3);

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	// Rewind master (segs 1..3): O(1) cached peak = 4,000,000 bps, avg = 4,000,000 B * 8 / 12s = 2,666,667 bps
	auto rewind_out = master.ToString(true);
	EXPECT_NE(rewind_out.IndexOf("BANDWIDTH=4000000,AVERAGE-BANDWIDTH=2666667"), -1) << rewind_out.CStr();

	// Non-rewind live master (segment_count=1 -> segs 2..3): peak = 2,000,000 bps, avg = 2,000,000 bps
	auto live_out = master.ToString(false);
	EXPECT_NE(live_out.IndexOf("BANDWIDTH=2000000,AVERAGE-BANDWIDTH=2000000"), -1) << live_out.CStr();

	// Once offloaded DVR seg 1 expires, rewind master drops cleanly to 2,000,000 bps
	ASSERT_TRUE(media->OnSegmentDeleted(dvr_seg));
	auto after_delete = master.ToString(true);
	EXPECT_NE(after_delete.IndexOf("BANDWIDTH=2000000,AVERAGE-BANDWIDTH=2000000"), -1) << after_delete.CStr();
}

TEST(HlsMasterPlaylistBandwidth, RecordedMasterUsesPerDumpMetricsAfterPeakSegmentLeavesLiveWindow)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	media_cfg.segment_count = 2;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1000000, 1000000));

	// Segment 0 was 4,000,000 bps (2,000,000 B / 4s), then scrolled out while segments 1..3 run at 1,000,000 bps (500,000 B / 4s)
	auto seg_0 = MakeSizedSegment(0, 4000.0, 2000000);
	media->OnSegmentCreated(seg_0);
	media->OnSegmentCreated(MakeSizedSegment(1, 4000.0, 500000));
	media->OnSegmentCreated(MakeSizedSegment(2, 4000.0, 500000));
	media->OnSegmentCreated(MakeSizedSegment(3, 4000.0, 500000));
	ASSERT_TRUE(media->OnSegmentDeleted(seg_0));

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	// Live master reports 1,000,000 bps
	auto live_out = master.ToString(false);
	EXPECT_NE(live_out.IndexOf("BANDWIDTH=1000000,AVERAGE-BANDWIDTH=1000000"), -1) << live_out.CStr();

	// Recorded VOD dump master carrying cumulative dump metrics across segs 0..3 (peak 4,000,000, avg 1,750,000)
	std::map<ov::String, std::pair<uint32_t, uint32_t>> dump_overrides;
	dump_overrides["v0"] = {4000000U, 1750000U};
	auto dump_out = master.ToString(false, &dump_overrides);
	EXPECT_NE(dump_out.IndexOf("BANDWIDTH=4000000,AVERAGE-BANDWIDTH=1750000"), -1) << dump_out.CStr();
}
