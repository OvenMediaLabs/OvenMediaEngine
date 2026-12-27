//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

#include <base/info/dump.h>
#include <base/info/host.h>
#include <base/info/media_track.h>
#include <base/info/media_track_group.h>
#include <base/info/track_stats.h>
#include <config/config.h>
#include <modules/bitstream/aac/audio_specific_config.h>

#include "llhls_application.h"
#include "llhls_chunklist.h"
#include "llhls_master_playlist.h"
#include "llhls_stream.h"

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

TEST(LLHlsMasterPlaylistBandwidth, VodRecordingWindowIncludesScrolledOutOldSegmentsFilteredByFirstSegment)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 2000000, 30.0);
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 2, 6, 1.0, "init.m4s", true);
	chunklist.SaveOldSegmentInfo(true);

	// Segment 0: 3,000,000 B over 6.0s -> 4,000,000 bps
	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 6.0, 3000000, "p0.m4s", "p1.m4s", true, true));

	// Segments 1..3: 750,000 B over 6.0s -> 1,000,000 bps each
	for (uint32_t seq = 1; seq <= 3; ++seq)
	{
		chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(seq, ov::String::FormatString("seg_%u.m4s", seq)));
		chunklist.AppendPartialSegmentInfo(seq, LLHlsChunklist::SegmentInfo(0, seq * 6000, 6.0, 750000, "p.m4s", "p_next.m4s", true, true));
	}

	// Scroll segments 0 and 1 out of _segments into _old_segments
	ASSERT_TRUE(chunklist.RemoveSegmentInfo(0));
	ASSERT_TRUE(chunklist.RemoveSegmentInfo(1));

	// Live and DVR windows only inspect active _segments (2..3 -> 1,000,000 bps)
	auto windows = chunklist.GetWindowSegmentBitrates();
	EXPECT_EQ(windows.rewind.first, 1000000U);
	EXPECT_EQ(windows.live.first, 1000000U);

	// Recording started at segment 0 retains segment 0's 4,000,000 bps peak and 1,750,000 bps 4-segment average
	auto dump_from_0 = chunklist.GetVodSegmentBitrates(0);
	EXPECT_EQ(dump_from_0.first, 4000000U);
	EXPECT_EQ(dump_from_0.second, 1750000U);

	// Recording started at segment 1 excludes segment 0 and reports 1,000,000 bps across segments 1..3
	auto dump_from_1 = chunklist.GetVodSegmentBitrates(1);
	EXPECT_EQ(dump_from_1.first, 1000000U);
	EXPECT_EQ(dump_from_1.second, 1000000U);
}

TEST(LLHlsMasterPlaylistBandwidth, DumpRecordingUpdatesMasterBandwidthWithoutHttpClientsAndPreservesOldPeak)
{
	char xml_path[] = "/tmp/ome_llhls_dump_bw_cfg_XXXXXX";
	const int fd = ::mkstemp(xml_path);
	ASSERT_GE(fd, 0);
	::close(fd);

	{
		std::ofstream out(xml_path);
		out << "<VirtualHost>"
			<< "<Name>default</Name>"
			<< "<Host><Names><Name>*</Name></Names></Host>"
			<< "<Applications><Application>"
			<< "<Name>app</Name><Type>live</Type>"
			<< "<Publishers><LLHLS>"
			<< "<OriginMode>true</OriginMode>"
			<< "<SegmentDuration>1</SegmentDuration>"
			<< "<SegmentCount>2</SegmentCount>"
			<< "<ChunkDuration>0.2</ChunkDuration>"
			<< "</LLHLS></Publishers>"
			<< "</Application></Applications>"
			<< "</VirtualHost>";
	}

	cfg::vhost::VirtualHost vhost_config;
	cfg::DataSource data_source(cfg::DataType::Xml, xml_path, cfg::ItemName("VirtualHost"));
	vhost_config.FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
	::remove(xml_path);
	ASSERT_FALSE(vhost_config.GetApplicationList().empty());

	class DumpTestAppInfo : public info::Application
	{
	public:
		DumpTestAppInfo(const info::Host &h, const cfg::vhost::app::Application &a)
			: info::Application(h, 1, info::VHostAppName("default", "app"), a, false)
		{
		}
	};

	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<DumpTestAppInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<LLHlsApplication>(nullptr, *app_info);

	auto track = std::make_shared<MediaTrack>();
	track->SetId(1);
	track->SetMediaType(cmn::MediaType::Audio);
	track->SetCodecId(cmn::MediaCodecId::Aac);
	track->SetTimeBase(1, 48000);
	track->SetSampleRate(48000);
	track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
	track->SetAudioSamplesPerFrame(1024);
	const uint8_t asc_bytes[] = {0x11, 0x90};
	auto asc = std::make_shared<AudioSpecificConfig>();
	ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(asc_bytes, sizeof(asc_bytes))));
	track->SetDecoderConfigurationRecord(asc);

	info::Stream stream_info(*app_info, StreamSourceType::Ovt);
	stream_info.SetName("stream");
	stream_info.AddTrack(track);
	stream_info.LinkInputStream(std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt));

	auto stream = LLHlsStream::Create(app, stream_info, true, 0);
	ASSERT_TRUE(stream->EnterStart());

	char dump_dir_1_tpl[] = "/tmp/ome_llhls_dump1_XXXXXX";
	char dump_dir_2_tpl[] = "/tmp/ome_llhls_dump2_XXXXXX";
	ASSERT_NE(::mkdtemp(dump_dir_1_tpl), nullptr);
	ASSERT_NE(::mkdtemp(dump_dir_2_tpl), nullptr);
	const std::filesystem::path dump_dir_1(dump_dir_1_tpl);
	const std::filesystem::path dump_dir_2(dump_dir_2_tpl);

	// Start dump1 before any HTTP master playlist is ever requested (_master_playlists stays empty!)
	auto dump1 = std::make_shared<info::Dump>();
	dump1->SetId("dump1");
	dump1->SetStreamName("stream");
	dump1->SetOutputPath(dump_dir_1.string().c_str());
	dump1->AddPlaylist("llhls.m3u8");
	auto [ok1, err1] = stream->StartDump(dump1);
	ASSERT_TRUE(ok1) << err1.CStr();

	int64_t frame_idx = 0;
	auto send_frames = [&](int count, size_t payload_bytes) {
		std::vector<uint8_t> payload(payload_bytes, 0x5A);
		for (int i = 0; i < count; ++i)
		{
			int64_t dts = frame_idx * 1024;
			stream->SendAudioFrame(std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1,
				std::make_shared<ov::Data>(payload.data(), payload.size()),
				dts, dts, 1024, MediaPacketFlag::Key,
				cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW));
			frame_idx++;
		}
	};

	// ~1.3s of large frames (~500 KB/s = ~4 Mbps) so segment 0 completes with a high peak,
	// without calling stream->GetMasterPlaylist() once.
	send_frames(62, 10000);

	auto read_file_text = [](const std::filesystem::path &p) {
		std::ifstream in(p);
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	};
	auto parse_bandwidth = [](const std::string &m3u8) -> uint32_t {
		auto pos = m3u8.find("BANDWIDTH=");
		if (pos == std::string::npos)
		{
			return 0;
		}
		return static_cast<uint32_t>(std::stoul(m3u8.substr(pos + 10)));
	};

	std::string dump1_initial_m3u8 = read_file_text(dump_dir_1 / "llhls.m3u8");
	uint32_t dump1_peak_early = parse_bandwidth(dump1_initial_m3u8);
	// Must have refreshed above the 1,000,000 unmeasured fallback even with no HTTP clients!
	EXPECT_GT(dump1_peak_early, 3000000U) << dump1_initial_m3u8;

	// Feed 7 seconds of low-bitrate frames (~64 B/frame -> ~25 kbps) so segment 0 scrolls out
	// of _segments (SegmentCount=2 + kSegmentRetentionCount=3) into _old_segments.
	send_frames(340, 64);

	// Start dump2 after the early high-bitrate segment has already scrolled out
	auto dump2 = std::make_shared<info::Dump>();
	dump2->SetId("dump2");
	dump2->SetStreamName("stream");
	dump2->SetOutputPath(dump_dir_2.string().c_str());
	dump2->AddPlaylist("llhls.m3u8");
	auto [ok2, err2] = stream->StartDump(dump2);
	ASSERT_TRUE(ok2) << err2.CStr();

	auto parse_avg_bandwidth = [](const std::string &m3u8) -> uint32_t {
		auto pos = m3u8.find("AVERAGE-BANDWIDTH=");
		if (pos == std::string::npos)
		{
			return 0;
		}
		return static_cast<uint32_t>(std::stoul(m3u8.substr(pos + 18)));
	};

	// Segment 8 completes with the earlier 64 B frames (~38.1 kbps), then segment 9 completes
	// with 92 B frames (~44.9 kbps), shifting cumulative VOD average by +8.9% (<10%) to ~41.5 kbps,
	// and segment 10 with 60 B frames shifts cumulative VOD average down by ~4% (<10%).
	send_frames(52, 92);
	uint32_t dump2_avg_first = parse_avg_bandwidth(read_file_text(dump_dir_2 / "llhls.m3u8"));
	ASSERT_GT(dump2_avg_first, 0U);

	send_frames(52, 92);
	uint32_t dump2_avg_second = parse_avg_bandwidth(read_file_text(dump_dir_2 / "llhls.m3u8"));
	EXPECT_GT(dump2_avg_second, dump2_avg_first);
	EXPECT_LT(dump2_avg_second - dump2_avg_first, dump2_avg_first / 10);

	// Feed two 72 B/frame segments so the buffered 92 B tail flushes (~5% <10% downward average shift).
	// During ongoing live dumping, <=10% average jitter avoids rewriting master playlists on every segment
	// under exclusive _dumps_lock; StopDump() then forces the exact finalized VOD master rewrite.
	send_frames(110, 72);
	std::string dump1_later_m3u8 = read_file_text(dump_dir_1 / "llhls.m3u8");
	std::string dump2_m3u8 = read_file_text(dump_dir_2 / "llhls.m3u8");
	uint32_t dump1_peak_later = parse_bandwidth(dump1_later_m3u8);
	uint32_t dump2_peak = parse_bandwidth(dump2_m3u8);
	uint32_t dump2_avg_live = parse_avg_bandwidth(dump2_m3u8);

	// dump1 still lists segment 0 in _old_segments, so its BANDWIDTH retains the >=3 Mbps peak;
	// dump2 started after segment 0, reflects <500 kbps, and skips live disk rewrite on ~5% (<10%) jitter.
	EXPECT_GE(dump1_peak_later, dump1_peak_early) << dump1_later_m3u8;
	EXPECT_GT(dump2_peak, 0U) << dump2_m3u8;
	EXPECT_LT(dump2_peak, 500000U) << dump2_m3u8;
	EXPECT_EQ(dump2_avg_live, dump2_avg_second) << dump2_m3u8;

	// Stop dump2 individually (forcing exact finalized AVERAGE-BANDWIDTH), then feed another ~4 Mbps segment
	// (completed in chunklist and saved to dump1, never saved to dump2); dump2's finalized master must stay <500 kbps.
	auto stop_dump2 = std::make_shared<info::Dump>();
	stop_dump2->SetId("dump2");
	auto [stop2_ok, stop2_err] = stream->StopDump(stop_dump2);
	ASSERT_TRUE(stop2_ok) << stop2_err.CStr();

	send_frames(62, 10000);

	auto stop_all = std::make_shared<info::Dump>();
	stream->StopDump(stop_all);

	std::string dump2_final_m3u8 = read_file_text(dump_dir_2 / "llhls.m3u8");
	uint32_t dump2_avg_final = parse_avg_bandwidth(dump2_final_m3u8);
	EXPECT_LT(parse_bandwidth(dump2_final_m3u8), 500000U) << dump2_final_m3u8;
	EXPECT_LT(dump2_avg_final, dump2_avg_second) << dump2_final_m3u8;
	EXPECT_LT(dump2_avg_second - dump2_avg_final, dump2_avg_second / 10) << dump2_final_m3u8;

	stream->EnterStop(pub::Stream::StopCause::StreamDeleted);

	std::error_code ec;
	std::filesystem::remove_all(dump_dir_1, ec);
	std::filesystem::remove_all(dump_dir_2, ec);
}

TEST(LLHlsMasterPlaylistBandwidth, RemoveSegmentInfoUpdatesCachedChunklistsBeforeMasterBandwidthDrops)
{
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 1000000, 30.0);
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 2, 6, 1.0, "init.m4s", true);

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 6.0, 3000000, "p0.m4s", "p1.m4s", true, true));

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(1, "seg_1.m4s"));
	chunklist.AppendPartialSegmentInfo(1, LLHlsChunklist::SegmentInfo(0, 6000, 6.0, 750000, "p1.m4s", "p2.m4s", true, true));

	auto plain_before = chunklist.ToString("", false, false, true);
	auto gzip_before = chunklist.ToGzipData("", false, false, true);
	EXPECT_NE(plain_before.IndexOf("seg_0.m4s"), -1) << plain_before.CStr();
	ASSERT_NE(gzip_before, nullptr);

	// Removing segment 0 must immediately refresh both default plain and gzip chunklist caches
	// even before the next partial segment is appended.
	ASSERT_TRUE(chunklist.RemoveSegmentInfo(0));
	auto plain_after = chunklist.ToString("", false, false, true);
	auto gzip_after = chunklist.ToGzipData("", false, false, true);
	EXPECT_EQ(plain_after.IndexOf("seg_0.m4s"), -1) << plain_after.CStr();
	EXPECT_NE(plain_after.IndexOf("seg_1.m4s"), -1) << plain_after.CStr();
	ASSERT_NE(gzip_after, nullptr);
	EXPECT_NE(gzip_after.get(), gzip_before.get());
}

TEST(LLHlsMasterPlaylistBandwidth, ConcurrentLazyHttpRefreshAndSegmentUpdateNeverPublishesBelowPeak)
{
	for (int iter = 0; iter < 32; ++iter)
	{
		// Video framerate starts unmeasured (0.0) so cached_unmeasured > 0 allows a lazy HTTP refresh
		auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 0, 0.0);
		auto v_group = std::make_shared<MediaTrackGroup>("v0");
		v_group->AddTrack(video);

		LLHlsMasterPlaylist master;
		master.SetDefaultOptions(false, true);
		master.SetChunkPath("/app/stream/");
		master.SetTrackCodecs(1, "avc1.640028");
		ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
		ASSERT_TRUE(master.AddStreamInfo("v0", 0, "", ""));

		// Initial published baseline = 1,000,000 bps (with unmeasured framerate -> cached_unmeasured == 1)
		master.SetTrackSegmentBitrates(1, 1000000, 1000000);
		master.UpdateCacheForDefaultPlaylist();

		// Drop to 950,000 bps (5% <= 10% -> no cache refresh yet; published baseline remains 1,000,000)
		EXPECT_FALSE(master.UpdateTrackSegmentBitrates(1, 950000, 950000));

		// Framerate becomes measured, arming lazy HTTP refresh on ToString()
		video->GetStats()->SetFrameRateByMeasured(60.0);

		std::thread http_reader([&]() {
			auto s = master.ToString("", false, true, true);
			EXPECT_FALSE(s.IsEmpty());
		});
		std::thread media_updater([&]() {
			master.UpdateTrackSegmentBitrates(1, 990000, 990000);
		});

		http_reader.join();
		media_updater.join();

		// Once framerate is measured, either HTTP refreshed AFTER 990,000 (publishing 990,000),
		// HTTP refreshed BEFORE 990,000 (publishing 950,000 so 990,000 > 950,000 triggered a refresh to 990,000),
		// or HTTP rejected its stale 950,000 snapshot and rebuilt 990,000. It must NEVER settle at 950,000!
		auto final_out = master.ToString("", false, true, true);
		EXPECT_EQ(final_out.IndexOf("BANDWIDTH=950000"), -1) << "Iteration " << iter << ":\n" << final_out.CStr();
		EXPECT_NE(final_out.IndexOf("BANDWIDTH=990000,AVERAGE-BANDWIDTH=990000"), -1) << "Iteration " << iter << ":\n" << final_out.CStr();
	}
}

TEST(LLHlsMasterPlaylistBandwidth, QualifyingWindowIgnoresShortDiscontinuityAndFailedStartDumpRollsBackMetrics)
{
	// 1. LLHlsChunklist with TARGETDURATION=6 (qualifying window: 3.0s..9.0s):
	// seg 0 = 6.0s @ 1.0 Mbps (750,000 B), seg 1 = short 0.2s discontinuity cut (100,000 B -> 4.0 Mbps individual rate),
	// seg 2 = 6.0s @ 1.0 Mbps (750,000 B). Qualifying contiguous windows [0..1] and [1..2] are 6.2s @ 850,000 B = 1,096,774 bps.
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 1000000, 30.0);
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 4, 6, 1.0, "init.m4s", true);

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 6.0, 750000, "p0.m4s", "p1.m4s", true, true));

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(1, "seg_1.m4s"));
	chunklist.AppendPartialSegmentInfo(1, LLHlsChunklist::SegmentInfo(0, 6000, 0.2, 100000, "p1.m4s", "p2.m4s", true, true));

	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(2, "seg_2.m4s"));
	chunklist.AppendPartialSegmentInfo(2, LLHlsChunklist::SegmentInfo(0, 6200, 6.0, 750000, "p2.m4s", "p3.m4s", true, true));

	auto [qual_peak, qual_avg] = chunklist.GetSegmentBitrates();
	EXPECT_EQ(qual_peak, 1096774U);
	EXPECT_EQ(qual_avg, 1049180U);

	// 2. LLHlsStream::StartDump() rollback when startup fails after backfilling a high-bitrate segment:
	// retrying the same dump ID after that segment scrolls out must NOT inherit the abandoned 4 Mbps peak.
	char xml_path[] = "/tmp/ome_llhls_dump_rb_cfg_XXXXXX";
	const int fd = ::mkstemp(xml_path);
	ASSERT_GE(fd, 0);
	::close(fd);
	{
		std::ofstream out(xml_path);
		out << "<VirtualHost><Name>default</Name><Host><Names><Name>*</Name></Names></Host>"
			<< "<Applications><Application><Name>app</Name><Type>live</Type>"
			<< "<Publishers><LLHLS><OriginMode>true</OriginMode>"
			<< "<SegmentDuration>1</SegmentDuration><SegmentCount>2</SegmentCount><ChunkDuration>0.2</ChunkDuration>"
			<< "</LLHLS></Publishers></Application></Applications></VirtualHost>";
	}

	cfg::vhost::VirtualHost vhost_config;
	cfg::DataSource data_source(cfg::DataType::Xml, xml_path, cfg::ItemName("VirtualHost"));
	vhost_config.FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
	::remove(xml_path);
	ASSERT_FALSE(vhost_config.GetApplicationList().empty());

	class RollbackAppInfo : public info::Application
	{
	public:
		RollbackAppInfo(const info::Host &h, const cfg::vhost::app::Application &a)
			: info::Application(h, 1, info::VHostAppName("default", "app"), a, false)
		{
		}
	};

	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<RollbackAppInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<LLHlsApplication>(nullptr, *app_info);

	auto make_aac_track = [](uint32_t id, const char *variant_name) {
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetPublicName(variant_name);
		track->SetVariantName(variant_name);
		track->SetMediaType(cmn::MediaType::Audio);
		track->SetCodecId(cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, 48000);
		track->SetSampleRate(48000);
		track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
		track->SetAudioSamplesPerFrame(1024);
		const uint8_t asc_bytes[] = {0x11, 0x90};
		auto asc = std::make_shared<AudioSpecificConfig>();
		EXPECT_TRUE(asc->Parse(std::make_shared<ov::Data>(asc_bytes, sizeof(asc_bytes))));
		track->SetDecoderConfigurationRecord(asc);
		return track;
	};

	info::Stream stream_info(*app_info, StreamSourceType::Ovt);
	stream_info.SetName("stream");
	stream_info.AddTrack(make_aac_track(1, "a0"));
	stream_info.AddTrack(make_aac_track(2, "a1"));
	stream_info.LinkInputStream(std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt));

	auto stream = LLHlsStream::Create(app, stream_info, true, 0);
	ASSERT_TRUE(stream->EnterStart());

	int64_t frame_idx_1 = 0;
	int64_t frame_idx_2 = 0;
	auto send_track_frames = [&](int32_t track_id, int64_t &frame_idx, int count, size_t payload_bytes) {
		std::vector<uint8_t> payload(payload_bytes, 0x5A);
		for (int i = 0; i < count; ++i)
		{
			int64_t dts = frame_idx * 1024;
			stream->SendAudioFrame(std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, track_id,
				std::make_shared<ov::Data>(payload.data(), payload.size()),
				dts, dts, 1024, MediaPacketFlag::Key,
				cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW));
			frame_idx++;
		}
	};

	// Track 1 completes segments 0 and 1 at ~4 Mbps (in-progress seg 2), while Track 2 completes
	// segment 0 at ~25 kbps (in-progress seg 1 -> min_segment_number = 1, Track 1 last_completed = 1),
	// so StartDump() actually executes DumpSegment(track 1, seg 1) (~4 Mbps) during backfill!
	send_track_frames(1, frame_idx_1, 115, 10000);
	send_track_frames(2, frame_idx_2, 62, 64);
	auto [ready_res, ready_data] = stream->GetMasterPlaylist("llhls.m3u8", "", false, false, true, true);
	ASSERT_EQ(ready_res, LLHlsStream::RequestResult::Success);

	char bad_dir_tpl[] = "/tmp/ome_llhls_dump_bad_XXXXXX";
	char retry_dir_tpl[] = "/tmp/ome_llhls_dump_retry_XXXXXX";
	ASSERT_NE(::mkdtemp(bad_dir_tpl), nullptr);
	ASSERT_NE(::mkdtemp(retry_dir_tpl), nullptr);
	const std::filesystem::path bad_dir(bad_dir_tpl);
	const std::filesystem::path retry_dir(retry_dir_tpl);

	// First StartDump("same_id") backfills Track 1 segment 1 (~4 Mbps), then fails on nonexistent master playlist
	auto bad_dump = std::make_shared<info::Dump>();
	bad_dump->SetId("same_id");
	bad_dump->SetStreamName("stream");
	bad_dump->SetOutputPath(bad_dir.string().c_str());
	bad_dump->AddPlaylist("nonexistent_master.m3u8");
	auto [bad_ok, bad_err] = stream->StartDump(bad_dump);
	EXPECT_FALSE(bad_ok);

	// Scroll Track 1's ~4 Mbps segments completely out with ~25 kbps segments
	send_track_frames(1, frame_idx_1, 340, 64);
	send_track_frames(2, frame_idx_2, 340, 64);

	// Retry StartDump with the exact same ID ("same_id") and valid playlist "llhls.m3u8",
	// then complete one ~25 kbps segment so recorded metrics are written to llhls.m3u8.
	auto retry_dump = std::make_shared<info::Dump>();
	retry_dump->SetId("same_id");
	retry_dump->SetStreamName("stream");
	retry_dump->SetOutputPath(retry_dir.string().c_str());
	retry_dump->AddPlaylist("llhls.m3u8");
	auto [retry_ok, retry_err] = stream->StartDump(retry_dump);
	ASSERT_TRUE(retry_ok) << retry_err.CStr();

	send_track_frames(1, frame_idx_1, 55, 64);
	send_track_frames(2, frame_idx_2, 55, 64);

	std::ifstream in(retry_dir / "llhls.m3u8");
	std::string retry_m3u8((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	auto pos = retry_m3u8.find("BANDWIDTH=");
	ASSERT_NE(pos, std::string::npos) << retry_m3u8;
	uint32_t retry_peak = static_cast<uint32_t>(std::stoul(retry_m3u8.substr(pos + 10)));
	EXPECT_GT(retry_peak, 0U) << retry_m3u8;
	EXPECT_LT(retry_peak, 500000U) << retry_m3u8;

	stream->EnterStop(pub::Stream::StopCause::StreamDeleted);

	std::error_code ec;
	std::filesystem::remove_all(bad_dir, ec);
	std::filesystem::remove_all(retry_dir, ec);
}

TEST(LLHlsMasterPlaylistBandwidth, RefreshesStaleMeasuredFramerateAndFinalizedDvrWindowBitrates)
{
	// 1. Video track starts with an early non-zero measured framerate (15.0 fps) at AddStreamInfo() time
	// (so cached_unmeasured == 0 from the start), then settles to 60.0 fps; cached master must update!
	auto video = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 2000000, 0.0);
	video->GetStats()->SetFrameRateByMeasured(15.0);
	auto v_group = std::make_shared<MediaTrackGroup>("v0");
	v_group->AddTrack(video);

	LLHlsMasterPlaylist master;
	master.SetDefaultOptions(false, true);
	master.SetChunkPath("/app/stream/");
	master.SetTrackCodecs(1, "avc1.640028");
	ASSERT_TRUE(master.AddMediaCandidateGroup(v_group, [](const auto &) { return "chunklist_0_video.m3u8"; }));
	ASSERT_TRUE(master.AddStreamInfo("v0", 0, "", ""));
	master.UpdateCacheForDefaultPlaylist();

	auto early_out = master.ToString("", false, true, true);
	EXPECT_NE(early_out.IndexOf("FRAME-RATE=15.000"), -1) << early_out.CStr();

	video->GetStats()->SetFrameRateByMeasured(60.0);
	EXPECT_TRUE(master.UpdateTrackSegmentBitrates(1, 2000000, 2000000));
	auto settled_out = master.ToString("", false, true, true);
	EXPECT_NE(settled_out.IndexOf("FRAME-RATE=60.000"), -1) << settled_out.CStr();

	// Subsequent bypass FPS dip (60 -> 30 fps) while 60-fps segments remain must NOT downgrade FRAME-RATE below 60.000
	video->GetStats()->SetFrameRateByMeasured(30.0);
	EXPECT_FALSE(master.UpdateTrackSegmentBitrates(1, 2000000, 2000000));
	auto after_dip_cached = master.ToString("", false, true, true);
	auto after_dip_live = master.ToString("", false, false, true);
	EXPECT_NE(after_dip_cached.IndexOf("FRAME-RATE=60.000"), -1) << after_dip_cached.CStr();
	EXPECT_NE(after_dip_live.IndexOf("FRAME-RATE=60.000"), -1) << after_dip_live.CStr();

	// 2. Finalized chunklist (SetEndList) with an active dump (_old_segments populated):
	// During live streaming (_end_list == false), _old_segments are excluded from HTTP window metrics.
	// Once SetEndList() promotes HTTP chunklists to VOD, MakeChunklist lists _old_segments + _segments,
	// so both rewind and non-rewind GetWindowSegmentBitrates() must include _old_segments.
	LLHlsChunklist chunklist("chunklist_0_video.m3u8", video, 1, 6, 1.0, "init.m4s", true);
	chunklist.SaveOldSegmentInfo(true);
	chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(0, "seg_0.m4s"));
	chunklist.AppendPartialSegmentInfo(0, LLHlsChunklist::SegmentInfo(0, 0, 6.0, 3000000, "p0.m4s", "p1.m4s", true, true));
	for (uint32_t seq = 1; seq <= 3; ++seq)
	{
		chunklist.CreateSegmentInfo(LLHlsChunklist::SegmentInfo(seq, ov::String::FormatString("seg_%u.m4s", seq)));
		chunklist.AppendPartialSegmentInfo(seq, LLHlsChunklist::SegmentInfo(0, seq * 6000, 6.0, 750000, "p.m4s", "p_next.m4s", true, true));
	}

	// Scroll segment 0 (4 Mbps) into _old_segments while dump is active
	ASSERT_TRUE(chunklist.RemoveSegmentInfo(0));
	auto live_windows = chunklist.GetWindowSegmentBitrates();
	EXPECT_EQ(live_windows.rewind.first, 1000000U);
	EXPECT_EQ(live_windows.live.first, 1000000U);

	// ConcludeLive -> SetEndList(): MakeChunklist now lists _old_segments (seg_0) + _segments (1..3)
	chunklist.SetEndList();
	auto non_rewind_vod = chunklist.ToString("", false, false, false);
	EXPECT_NE(non_rewind_vod.IndexOf("seg_0.m4s"), -1) << non_rewind_vod.CStr();
	EXPECT_NE(non_rewind_vod.IndexOf("#EXT-X-ENDLIST"), -1) << non_rewind_vod.CStr();
	auto finalized_windows = chunklist.GetWindowSegmentBitrates();
	EXPECT_EQ(finalized_windows.rewind.first, 4000000U);
	EXPECT_EQ(finalized_windows.rewind.second, 1750000U);
	EXPECT_EQ(finalized_windows.live.first, 4000000U);
	EXPECT_EQ(finalized_windows.live.second, 1750000U);

	// 3. Concurrent FPS-only lazy HTTP refreshes must never overwrite a newer 60 fps snapshot with 15/30 fps
	for (int iter = 0; iter < 32; ++iter)
	{
		auto v_race = MakeBypassTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, "v0", 2000000, 0.0);
		v_race->GetStats()->SetFrameRateByMeasured(12.0);
		auto vg_race = std::make_shared<MediaTrackGroup>("v0");
		vg_race->AddTrack(v_race);

		LLHlsMasterPlaylist race_master;
		race_master.SetDefaultOptions(false, true);
		race_master.SetChunkPath("/app/stream/");
		race_master.SetTrackCodecs(1, "avc1.640028");
		ASSERT_TRUE(race_master.AddMediaCandidateGroup(vg_race, [](const auto &) { return "chunklist_0_video.m3u8"; }));
		ASSERT_TRUE(race_master.AddStreamInfo("v0", 0, "", ""));
		race_master.UpdateCacheForDefaultPlaylist();

		v_race->GetStats()->SetFrameRateByMeasured(24.0);
		std::thread reader_a([&]() {
			EXPECT_FALSE(race_master.ToString("", false, true, true).IsEmpty());
		});
		std::thread reader_b([&]() {
			v_race->GetStats()->SetFrameRateByMeasured(60.0);
			EXPECT_FALSE(race_master.ToString("", false, true, true).IsEmpty());
		});
		reader_a.join();
		reader_b.join();

		auto final_master = race_master.ToString("", false, true, true);
		EXPECT_NE(final_master.IndexOf("FRAME-RATE=60.000"), -1) << "Iter " << iter << ":\n" << final_master.CStr();
	}
}
