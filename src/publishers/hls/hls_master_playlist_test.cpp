//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include <base/event/command/conclude_live.h>
#include <base/event/media_event.h>
#include <base/info/host.h>
#include <base/info/media_track.h>
#include <base/info/track_stats.h>
#include <base/modules/data_format/webvtt/webvtt_frame.h>
#include <config/config.h>
#include <modules/bitstream/aac/audio_specific_config.h>
#include <modules/containers/mpegts/mpegts_packager.h>

#include "hls_application.h"
#include "hls_master_playlist.h"
#include "hls_media_playlist.h"
#include "hls_stream.h"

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

TEST(HlsMasterPlaylistBandwidth, HlsStreamStopFinalizesRecordedMasterWithAllDumpedSegments)
{
	char dump_dir_tpl[] = "/tmp/ome_hls_dump_bw_XXXXXX";
	ASSERT_NE(::mkdtemp(dump_dir_tpl), nullptr);
	const std::filesystem::path dump_dir(dump_dir_tpl);

	char xml_path[] = "/tmp/ome_hls_dump_cfg_XXXXXX";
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
			<< "<Publishers><HLS>"
			<< "<SegmentDuration>1</SegmentDuration>"
			<< "<SegmentCount>2</SegmentCount>"
			<< "<Dumps><Dump>"
			<< "<Id>hls_dump1</Id>"
			<< "<Enable>true</Enable>"
			<< "<TargetStreamName>stream</TargetStreamName>"
			<< "<Playlists><Playlist>playlist.m3u8</Playlist></Playlists>"
			<< "<OutputPath>" << dump_dir.string() << "</OutputPath>"
			<< "</Dump></Dumps>"
			<< "</HLS></Publishers>"
			<< "</Application></Applications>"
			<< "</VirtualHost>";
	}

	cfg::vhost::VirtualHost vhost_config;
	cfg::DataSource data_source(cfg::DataType::Xml, xml_path, cfg::ItemName("VirtualHost"));
	vhost_config.FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
	::remove(xml_path);
	ASSERT_FALSE(vhost_config.GetApplicationList().empty());

	class HlsDumpTestAppInfo : public info::Application
	{
	public:
		HlsDumpTestAppInfo(const info::Host &h, const cfg::vhost::app::Application &a)
			: info::Application(h, 1, info::VHostAppName("default", "app"), a, false)
		{
		}
	};

	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<HlsDumpTestAppInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<HlsApplication>(nullptr, *app_info);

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

	auto stream = HlsStream::Create(app, stream_info, 0);
	ASSERT_TRUE(stream->EnterStart());

	// Build a valid ADTS AAC frame helper (7-byte ADTS header + raw payload)
	auto make_adts = [](size_t payload_bytes) {
		size_t frame_len = 7 + payload_bytes;
		std::vector<uint8_t> buf(frame_len, 0x55);
		buf[0] = 0xFF;
		buf[1] = 0xF1;  // MPEG-4, Layer 0, no CRC
		buf[2] = 0x50;  // AAC-LC (profile 1), 48 kHz (freq idx 3), channel_cfg high bit 0
		buf[3] = static_cast<uint8_t>(0x80 | ((frame_len >> 11) & 0x03));  // stereo (2), frame_len[12:11]
		buf[4] = static_cast<uint8_t>((frame_len >> 3) & 0xFF);
		buf[5] = static_cast<uint8_t>(((frame_len & 0x07) << 5) | 0x1F);
		buf[6] = 0xFC;
		return std::make_shared<ov::Data>(buf.data(), buf.size());
	};

	int64_t frame_idx = 0;
	auto send_adts_frames = [&](int count, size_t payload_bytes) {
		auto data = make_adts(payload_bytes);
		for (int i = 0; i < count; ++i)
		{
			int64_t dts = frame_idx * 1024;
			stream->SendAudioFrame(std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, data, dts, dts, 1024,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_ADTS, cmn::PacketType::RAW));
			frame_idx++;
		}
	};

	// Segment 0 at ~2.5 Mbps (~6000 B ADTS frames), followed by 6 segments at ~40 kbps (~64 B)
	// so segment 0 scrolls completely out of the live window (SegmentCount=2 + retention=2).
	send_adts_frames(55, 6000);
	send_adts_frames(320, 64);

	auto [live_res, live_master_data] = stream->GetMasterPlaylistData("playlist", false);
	ASSERT_EQ(live_res, HlsStream::RequestResult::Success);
	std::string live_m3u8(live_master_data->GetDataAs<char>(), live_master_data->GetLength());

	// Stop the stream so StopDumps() -> StopDump() writes the final recorded master playlist
	stream->EnterStop(pub::Stream::StopCause::StreamDeleted);

	// Locate the finalized playlist.m3u8 inside dump_dir (ConfigureOutputPath may create subdirs)
	std::filesystem::path dumped_master_path;
	for (const auto &entry : std::filesystem::recursive_directory_iterator(dump_dir))
	{
		if (entry.is_regular_file() && entry.path().filename() == "playlist.m3u8")
		{
			dumped_master_path = entry.path();
			break;
		}
	}
	ASSERT_FALSE(dumped_master_path.empty());

	std::ifstream in(dumped_master_path);
	std::string dumped_m3u8((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

	auto parse_bw = [](const std::string &s) -> uint32_t {
		auto p = s.find("BANDWIDTH=");
		return (p == std::string::npos) ? 0U : static_cast<uint32_t>(std::stoul(s.substr(p + 10)));
	};

	uint32_t live_peak = parse_bw(live_m3u8);
	uint32_t dumped_peak = parse_bw(dumped_m3u8);
	EXPECT_LT(live_peak, 500000U) << live_m3u8;
	EXPECT_GT(dumped_peak, 2000000U) << dumped_m3u8;

	std::error_code ec;
	std::filesystem::remove_all(dump_dir, ec);
}

TEST(HlsMasterPlaylistBandwidth, QualifyingWindowPeakIgnoresShortDiscontinuityAndFlushedTailSpikes)
{
	// 1. HlsMediaPlaylist with TARGETDURATION=4 (qualifying window: 2.0s..6.0s):
	// seg 0 = 4.0s @ 1.0 Mbps (500,000 B), seg 1 = short 0.2s marker/discontinuity cut (80,000 B -> 3.2 Mbps individual rate),
	// seg 2 = 4.0s @ 1.0 Mbps (500,000 B). Qualifying contiguous windows [0..1] and [1..2] are 4.2s @ 580,000 B = 1,104,762 bps.
	HlsMediaPlaylist::HlsMediaPlaylistConfig media_cfg;
	media_cfg.target_duration = 4;
	media_cfg.segment_count = 3;
	auto media = std::make_shared<HlsMediaPlaylist>("v0", "medialist_0.m3u8", media_cfg);
	media->SetWallclockOffset(0);
	media->AddMediaTrackInfo(MakeConfiguredTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1000000, 1000000));

	media->OnSegmentCreated(MakeSizedSegment(0, 4000.0, 500000));
	media->OnSegmentCreated(MakeSizedSegment(1, 200.0, 80000));
	media->OnSegmentCreated(MakeSizedSegment(2, 4000.0, 500000));

	HlsMasterPlaylist master("playlist.m3u8", {});
	master.AddMediaPlaylist(media);

	auto live_out = master.ToString(false);
	EXPECT_NE(live_out.IndexOf("BANDWIDTH=1104762,AVERAGE-BANDWIDTH=1053659"), -1) << live_out.CStr();

	// 2. End-to-end HlsStream recorded dump with ConcludeLive() flushing a short high-rate tail segment (< 0.5 * TARGETDURATION)
	char dump_dir_tpl[] = "/tmp/ome_hls_dump_qual_XXXXXX";
	ASSERT_NE(::mkdtemp(dump_dir_tpl), nullptr);
	const std::filesystem::path dump_dir(dump_dir_tpl);

	char xml_path[] = "/tmp/ome_hls_dump_qual_cfg_XXXXXX";
	const int fd = ::mkstemp(xml_path);
	ASSERT_GE(fd, 0);
	::close(fd);
	{
		std::ofstream out(xml_path);
		out << "<VirtualHost><Name>default</Name><Host><Names><Name>*</Name></Names></Host>"
			<< "<Applications><Application><Name>app</Name><Type>live</Type>"
			<< "<Publishers><HLS><SegmentDuration>1</SegmentDuration><SegmentCount>2</SegmentCount>"
			<< "<Dumps><Dump><Id>hls_qual</Id><Enable>true</Enable><TargetStreamName>stream</TargetStreamName>"
			<< "<Playlists><Playlist>playlist.m3u8</Playlist></Playlists>"
			<< "<OutputPath>" << dump_dir.string() << "</OutputPath></Dump></Dumps>"
			<< "</HLS></Publishers></Application></Applications></VirtualHost>";
	}

	cfg::vhost::VirtualHost vhost_config;
	cfg::DataSource data_source(cfg::DataType::Xml, xml_path, cfg::ItemName("VirtualHost"));
	vhost_config.FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
	::remove(xml_path);
	ASSERT_FALSE(vhost_config.GetApplicationList().empty());

	class HlsQualAppInfo : public info::Application
	{
	public:
		HlsQualAppInfo(const info::Host &h, const cfg::vhost::app::Application &a)
			: info::Application(h, 1, info::VHostAppName("default", "app"), a, false)
		{
		}
	};

	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<HlsQualAppInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<HlsApplication>(nullptr, *app_info);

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

	auto stream = HlsStream::Create(app, stream_info, 0);
	ASSERT_TRUE(stream->EnterStart());

	auto make_adts = [](size_t payload_bytes) {
		size_t frame_len = 7 + payload_bytes;
		std::vector<uint8_t> buf(frame_len, 0x55);
		buf[0] = 0xFF;
		buf[1] = 0xF1;
		buf[2] = 0x50;
		buf[3] = static_cast<uint8_t>(0x80 | ((frame_len >> 11) & 0x03));
		buf[4] = static_cast<uint8_t>((frame_len >> 3) & 0xFF);
		buf[5] = static_cast<uint8_t>(((frame_len & 0x07) << 5) | 0x1F);
		buf[6] = 0xFC;
		return std::make_shared<ov::Data>(buf.data(), buf.size());
	};

	int64_t frame_idx = 0;
	auto send_adts = [&](int count, size_t payload_bytes) {
		auto data = make_adts(payload_bytes);
		for (int i = 0; i < count; ++i)
		{
			int64_t dts = frame_idx * 1024;
			stream->SendAudioFrame(std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, data, dts, dts, 1024,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_ADTS, cmn::PacketType::RAW));
			frame_idx++;
		}
	};

	// Two ~1.0s segments at ~100 kbps (200 B frames -> 47 * 2 frames = 94 frames, plus 1 trigger frame = 95 frames),
	// followed by 3 huge 6000 B frames (~64 ms < 0.5s, individual rate > 2.5 Mbps) flushed by ConcludeLive().
	send_adts(95, 200);
	send_adts(3, 6000);
	stream->OnEvent(MediaEvent::BuildEvent(std::make_shared<EventCommandConcludeLive>()));
	stream->EnterStop(pub::Stream::StopCause::StreamDeleted);

	std::filesystem::path dumped_master_path;
	for (const auto &entry : std::filesystem::recursive_directory_iterator(dump_dir))
	{
		if (entry.is_regular_file() && entry.path().filename() == "playlist.m3u8")
		{
			dumped_master_path = entry.path();
			break;
		}
	}
	ASSERT_FALSE(dumped_master_path.empty());

	std::ifstream in(dumped_master_path);
	std::string dumped_m3u8((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	auto pos = dumped_m3u8.find("BANDWIDTH=");
	ASSERT_NE(pos, std::string::npos) << dumped_m3u8;
	uint32_t finalized_peak = static_cast<uint32_t>(std::stoul(dumped_m3u8.substr(pos + 10)));
	// Short 64 ms tail (~2.5 Mbps alone) combines with preceding 1.0s segment (~1.08s in [0.5s, 1.5s]) -> < 400 kbps!
	EXPECT_LT(finalized_peak, 400000U) << dumped_m3u8;

	std::error_code ec;
	std::filesystem::remove_all(dump_dir, ec);
}

TEST(HlsMasterPlaylistBandwidth, SubtitleSegmentDumpsDoNotRewriteRecordedMasterPlaylist)
{
	char dump_dir_tpl[] = "/tmp/ome_hls_dump_vtt_XXXXXX";
	ASSERT_NE(::mkdtemp(dump_dir_tpl), nullptr);
	const std::filesystem::path dump_dir(dump_dir_tpl);

	char xml_path[] = "/tmp/ome_hls_dump_vtt_cfg_XXXXXX";
	const int fd = ::mkstemp(xml_path);
	ASSERT_GE(fd, 0);
	::close(fd);
	{
		std::ofstream out(xml_path);
		out << "<VirtualHost><Name>default</Name><Host><Names><Name>*</Name></Names></Host>"
			<< "<Applications><Application><Name>app</Name><Type>live</Type>"
			<< "<Publishers><HLS><SegmentDuration>1</SegmentDuration><SegmentCount>2</SegmentCount>"
			<< "<Dumps><Dump><Id>hls_vtt</Id><Enable>true</Enable><TargetStreamName>stream</TargetStreamName>"
			<< "<Playlists><Playlist>playlist.m3u8</Playlist></Playlists>"
			<< "<OutputPath>" << dump_dir.string() << "</OutputPath></Dump></Dumps>"
			<< "</HLS></Publishers></Application></Applications></VirtualHost>";
	}

	cfg::vhost::VirtualHost vhost_config;
	cfg::DataSource data_source(cfg::DataType::Xml, xml_path, cfg::ItemName("VirtualHost"));
	vhost_config.FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
	::remove(xml_path);
	ASSERT_FALSE(vhost_config.GetApplicationList().empty());

	class HlsVttAppInfo : public info::Application
	{
	public:
		HlsVttAppInfo(const info::Host &h, const cfg::vhost::app::Application &a)
			: info::Application(h, 1, info::VHostAppName("default", "app"), a, false)
		{
		}
	};

	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<HlsVttAppInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<HlsApplication>(nullptr, *app_info);

	auto audio_track = std::make_shared<MediaTrack>();
	audio_track->SetId(1);
	audio_track->SetMediaType(cmn::MediaType::Audio);
	audio_track->SetCodecId(cmn::MediaCodecId::Aac);
	audio_track->SetTimeBase(1, 48000);
	audio_track->SetSampleRate(48000);
	audio_track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
	audio_track->SetAudioSamplesPerFrame(1024);
	const uint8_t asc_bytes[] = {0x11, 0x90};
	auto asc = std::make_shared<AudioSpecificConfig>();
	ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(asc_bytes, sizeof(asc_bytes))));
	audio_track->SetDecoderConfigurationRecord(asc);

	auto vtt_track = std::make_shared<MediaTrack>();
	vtt_track->SetId(2);
	vtt_track->SetMediaType(cmn::MediaType::Subtitle);
	vtt_track->SetCodecId(cmn::MediaCodecId::WebVTT);
	vtt_track->SetPublicName("en");
	vtt_track->SetLanguage("en");
	vtt_track->SetTimeBase(1, 1000);

	info::Stream stream_info(*app_info, StreamSourceType::Ovt);
	stream_info.SetName("stream");
	stream_info.AddTrack(audio_track);
	stream_info.AddTrack(vtt_track);
	stream_info.LinkInputStream(std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt));

	auto stream = HlsStream::Create(app, stream_info, 0);
	ASSERT_TRUE(stream->EnterStart());

	size_t frame_len = 7 + 200;
	std::vector<uint8_t> adts_buf(frame_len, 0x55);
	adts_buf[0] = 0xFF;
	adts_buf[1] = 0xF1;
	adts_buf[2] = 0x50;
	adts_buf[3] = static_cast<uint8_t>(0x80 | ((frame_len >> 11) & 0x03));
	adts_buf[4] = static_cast<uint8_t>((frame_len >> 3) & 0xFF);
	adts_buf[5] = static_cast<uint8_t>(((frame_len & 0x07) << 5) | 0x1F);
	adts_buf[6] = 0xFC;
	auto adts_data = std::make_shared<ov::Data>(adts_buf.data(), adts_buf.size());

	int64_t frame_idx = 0;
	auto send_constant_adts = [&](int count) {
		for (int i = 0; i < count; ++i)
		{
			int64_t dts = frame_idx * 1024;
			stream->SendAudioFrame(std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, adts_data, dts, dts, 1024,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_ADTS, cmn::PacketType::RAW));
			frame_idx++;
		}
	};

	// Produce 3 identical 47-frame audio+VTT segments (0, 1, 2) so _ready_to_play is true and audio metrics are steady
	send_constant_adts(47 * 3 + 1);

	std::filesystem::path dumped_master_path;
	size_t vtt_count_before = 0;
	for (const auto &entry : std::filesystem::recursive_directory_iterator(dump_dir))
	{
		if (entry.is_regular_file())
		{
			if (entry.path().filename() == "playlist.m3u8")
			{
				dumped_master_path = entry.path();
			}
			else if (entry.path().extension() == ".vtt")
			{
				vtt_count_before++;
			}
		}
	}
	ASSERT_FALSE(dumped_master_path.empty());
	ASSERT_EQ(vtt_count_before, 3U);

	// Backdate playlist.m3u8 mtime, inject a large WebVTT cue for segment 3 so the .vtt segment size
	// jumps dramatically while audio segment 3 remains identical in size/duration.
	const auto sentinel_mtime = std::filesystem::last_write_time(dumped_master_path) - std::chrono::seconds(120);
	std::filesystem::last_write_time(dumped_master_path, sentinel_mtime);

	std::string long_caption(2048, 'X');
	auto vtt_frame = WebVTTFrame::Create("en", 3100, 3900, "", long_caption.c_str());
	stream->SendDataFrame(std::make_shared<MediaPacket>(
		cmn::MediaType::Data, 2, vtt_frame->Serialize(), 3100, 3100, 0,
		MediaPacketFlag::NoFlag, cmn::BitstreamFormat::WebVTT, cmn::PacketType::RAW));

	send_constant_adts(47);

	size_t vtt_count_after = 0;
	for (const auto &entry : std::filesystem::recursive_directory_iterator(dump_dir))
	{
		if (entry.is_regular_file() && entry.path().extension() == ".vtt")
		{
			vtt_count_after++;
		}
	}
	EXPECT_EQ(vtt_count_after, 4U);
	// Subtitle segment size change must NOT trigger a master playlist rewrite!
	EXPECT_EQ(std::filesystem::last_write_time(dumped_master_path), sentinel_mtime);

	stream->EnterStop(pub::Stream::StopCause::StreamDeleted);

	std::error_code ec;
	std::filesystem::remove_all(dump_dir, ec);
}
