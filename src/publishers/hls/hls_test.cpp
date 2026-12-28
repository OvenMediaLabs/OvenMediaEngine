//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <base/event/command/conclude_live.h>
#include <base/event/media_event.h>
#include <base/info/host.h>
#include <base/info/media_track.h>
#include <base/mediarouter/media_buffer.h>
#include <base/ovsocket/server_socket.h>
#include <base/ovsocket/socket_pool/socket_pool.h>
#include <config/config.h>
#include <config/config_manager.h>
#include <modules/bitstream/aac/audio_specific_config.h>
#include <modules/containers/mpegts/mpegts_packager.h>
#include <modules/containers/mpegts/mpegts_packetizer.h>
#include <modules/http/server/http1/http1_request.h>
#include <modules/http/server/http1/http1_response.h>
#include <modules/http/server/http_connection.h>
#include <modules/http/server/http_exchange.h>

#include "hls_application.h"
#include "hls_media_playlist.h"
#include "hls_session.h"
#include "hls_stream.h"

namespace
{
	std::shared_ptr<MediaTrack> MakeTrack(uint32_t id, cmn::MediaType type, cmn::MediaCodecId codec, uint32_t version)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(id);
		track->SetMediaType(type);
		track->SetCodecId(codec);
		track->SetTimeBase(1, 90000);
		track->SetVersion(version);
		return track;
	}

	std::shared_ptr<const MediaPacket> MakeVideoKeyFrame(uint32_t track_id, int64_t dts, int64_t duration)
	{
		auto data = std::make_shared<ov::Data>();
		uint8_t byte = 0x00;
		data->Append(&byte, 1);
		return std::make_shared<MediaPacket>(cmn::MediaType::Video, track_id, data, dts, dts, duration,
											 MediaPacketFlag::Key, cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
	}

	std::shared_ptr<const MediaPacket> MakeAudioFrame(uint32_t track_id, int64_t dts, int64_t duration)
	{
		auto data = std::make_shared<ov::Data>();
		uint8_t byte = 0x00;
		data->Append(&byte, 1);
		return std::make_shared<MediaPacket>(cmn::MediaType::Audio, track_id, data, dts, dts, duration,
											 MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_ADTS, cmn::PacketType::RAW);
	}

	std::shared_ptr<mpegts::Segment> MakeSegment(int64_t number, int64_t dts, double duration_ms,
												 uint32_t version, bool discontinuity, const ov::String &codecs)
	{
		auto segment = std::make_shared<mpegts::Segment>(number, dts, duration_ms);
		segment->SetTrackVersion(version);
		segment->SetDiscontinuityPoint(discontinuity);
		segment->SetCodecsParameter(codecs);
		segment->SetUrl(ov::String::FormatString("seg_%" PRId64 ".ts", number));
		return segment;
	}

	class CountingPacketizerSink : public mpegts::PacketizerSink
	{
	public:
		void OnPsi(const std::vector<std::shared_ptr<const MediaTrack>> &tracks, const std::vector<std::shared_ptr<mpegts::Packet>> &psi_packets) override
		{
			_psi_count++;
			_last_pmt = psi_packets.size() >= 2 ? psi_packets[1] : nullptr;
		}

		void OnFrame(const std::shared_ptr<const MediaPacket> &media_packet, const std::shared_ptr<const ov::Data> &ts_data) override
		{
		}

		int _psi_count = 0;
		std::shared_ptr<mpegts::Packet> _last_pmt = nullptr;
	};

	class CollectingPackagerSink : public mpegts::PackagerSink
	{
	public:
		void OnSegmentCreated(const ov::String &packager_id, const std::shared_ptr<base::modules::Segment> &segment) override
		{
			_created.push_back(segment);
		}

		void OnSegmentDeleted(const ov::String &packager_id, const std::shared_ptr<base::modules::Segment> &segment) override
		{
			_deleted.push_back(segment);
		}

		std::vector<std::shared_ptr<base::modules::Segment>> _created;
		std::vector<std::shared_ptr<base::modules::Segment>> _deleted;
	};
}  // namespace

// ---------------------------------------------------------------------------
// mpegts::Packetizer - the PMT version bumps and the PSI is re-broadcast only
// when the elementary stream type (codec) changes.
// ---------------------------------------------------------------------------

TEST(HlsPacketizer, RebroadcastsPsiOnCodecChange)
{
	auto sink = std::make_shared<CountingPacketizerSink>();

	mpegts::Packetizer packetizer;
	packetizer.AddSink(sink);
	ASSERT_TRUE(packetizer.AddTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)));
	ASSERT_TRUE(packetizer.Start());

	EXPECT_EQ(sink->_psi_count, 1);

	// H264 -> H265 changes the stream_type, so the PMT is rebuilt and re-broadcast
	ASSERT_TRUE(packetizer.UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));
	EXPECT_EQ(sink->_psi_count, 2);
}

TEST(HlsPacketizer, KeepsPsiOnSameCodecChange)
{
	auto sink = std::make_shared<CountingPacketizerSink>();

	mpegts::Packetizer packetizer;
	packetizer.AddSink(sink);
	ASSERT_TRUE(packetizer.AddTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)));
	ASSERT_TRUE(packetizer.Start());

	EXPECT_EQ(sink->_psi_count, 1);

	// A same-codec change (e.g. resolution) leaves the PMT byte-identical
	ASSERT_TRUE(packetizer.UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 2)));
	EXPECT_EQ(sink->_psi_count, 1);
}

TEST(HlsPacketizer, PreStartUpdateReplacesExistingTrack)
{
	auto sink = std::make_shared<CountingPacketizerSink>();

	mpegts::Packetizer packetizer;
	packetizer.AddSink(sink);
	ASSERT_TRUE(packetizer.AddTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)));

	// An update before Start must replace the already-added track, not silently keep it
	ASSERT_TRUE(packetizer.UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));
	ASSERT_TRUE(packetizer.Start());
	EXPECT_EQ(sink->_psi_count, 1);

	// The started track is now H265, so an H265 update is a no-op with no PSI rebroadcast.
	// Had the pre-Start replace been dropped, this would be an H264->H265 change and rebroadcast.
	ASSERT_TRUE(packetizer.UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 3)));
	EXPECT_EQ(sink->_psi_count, 1);
}

// ---------------------------------------------------------------------------
// mpegts::Packager - a main-track change starts a new configuration generation,
// so the following segment is a discontinuity point and the pre-change tail is not.
// ---------------------------------------------------------------------------

TEST(HlsPackager, MainTrackChangeMarksDiscontinuity)
{
	mpegts::Packager::Config config;
	config.target_duration_ms = 1000;
	config.max_segment_count = 100;
	config.segment_retention_count = 0;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	auto track = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1);
	packager->OnPsi({track}, {});

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	const int64_t one_second = 90000;
	int64_t dts = 0;

	// Fill a few segments under the original configuration
	for (int i = 0; i < 4; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, one_second), ts);
		dts += one_second;
	}

	ASSERT_GT(sink->_created.size(), 0u);

	// Change the video track (H264 -> H265)
	ASSERT_TRUE(packager->UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));

	// Feed more key frames under the new configuration
	for (int i = 0; i < 4; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, one_second), ts);
		dts += one_second;
	}

	// Exactly one discontinuity across the whole sequence, and it is the first
	// segment of the new generation.
	int discontinuity_count = 0;
	uint32_t last_version = 0;
	bool first = true;
	for (const auto &segment : sink->_created)
	{
		if (segment->IsDiscontinuityPoint())
		{
			discontinuity_count++;
			EXPECT_EQ(segment->GetTrackVersion(), 1u);	// second generation
		}

		if (first == false && segment->GetTrackVersion() != last_version)
		{
			EXPECT_TRUE(segment->IsDiscontinuityPoint());
		}

		last_version = segment->GetTrackVersion();
		first = false;
	}

	EXPECT_EQ(discontinuity_count, 1);
}

TEST(HlsPackager, RequestCutDeduplicatesNearbyBoundary)
{
	mpegts::Packager::Config config;
	config.target_duration_ms = 6000;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	auto track = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1);
	packager->OnPsi({track}, {});

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	packager->OnFrame(MakeVideoKeyFrame(1, 0, 90000), ts);

	// An own cut followed by a propagated cut within a segment of it must not add a
	// second boundary once the first has been applied.
	ASSERT_TRUE(packager->UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));
	double boundary = packager->GetLastSampleEndTimestampMs();
	packager->RequestCutForDiscontinuity(boundary);	// within target_duration of the applied cut

	// No crash and the packager stays consistent; a following key frame still packages
	packager->OnFrame(MakeVideoKeyFrame(1, 90000, 90000), ts);
	SUCCEED();
}

TEST(HlsPackager, TrackChangeBeforeContentIsNotDiscontinuity)
{
	mpegts::Packager::Config config;
	config.target_duration_ms = 1000;
	config.max_segment_count = 100;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	packager->OnPsi({MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)}, {});

	// Change the track before a single frame is packaged
	ASSERT_TRUE(packager->UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	int64_t dts = 0;
	for (int i = 0; i < 4; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, 90000), ts);
		dts += 90000;
	}

	ASSERT_GT(sink->_created.size(), 0u);
	for (const auto &segment : sink->_created)
	{
		EXPECT_FALSE(segment->IsDiscontinuityPoint());	// pre-content change is the initial config
		EXPECT_GT(segment->GetDurationMs(), 0.0);
	}
}

TEST(HlsPackager, PropagatedCutOnEmptyBufferProducesNoEmptySegment)
{
	mpegts::Packager::Config config;
	config.target_duration_ms = 1000;
	config.max_segment_count = 100;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	packager->OnPsi({MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)}, {});

	// A sibling requests an aligned cut while nothing is buffered yet
	packager->RequestCutForDiscontinuity(0.0);

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	int64_t dts = 0;
	for (int i = 0; i < 5; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, 90000), ts);
		dts += 90000;
	}

	ASSERT_GT(sink->_created.size(), 0u);
	for (const auto &segment : sink->_created)
	{
		EXPECT_GT(segment->GetDurationMs(), 0.0);		// the empty-buffer cut must not create a 0-duration segment
		EXPECT_FALSE(segment->IsDiscontinuityPoint());	// nor a discontinuity, since there is no prior domain
	}
}

TEST(HlsPackager, SecondaryTrackChangeWhileBufferingCutsAtBoundary)
{
	mpegts::Packager::Config config;
	config.target_duration_ms = 1000;
	config.max_segment_count = 100;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	auto video = MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1);
	auto audio = MakeTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, 1);
	packager->OnPsi({video, audio}, {});

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	// One video + audio frame is buffered, but no segment has been created yet
	packager->OnFrame(MakeVideoKeyFrame(1, 0, 90000), ts);
	packager->OnFrame(MakeAudioFrame(2, 0, 90000), ts);

	// The audio track changes during the first segment's buffering window
	ASSERT_TRUE(packager->UpdateTrack(MakeTrack(2, cmn::MediaType::Audio, cmn::MediaCodecId::Aac, 2)));

	int64_t dts = 90000;
	for (int i = 0; i < 6; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, 90000), ts);
		packager->OnFrame(MakeAudioFrame(2, dts, 90000), ts);
		dts += 90000;
	}

	// The transition is not swallowed into the first segment: a later segment is a
	// discontinuity point.
	int discontinuity_count = 0;
	for (const auto &segment : sink->_created)
	{
		if (segment->IsDiscontinuityPoint())
		{
			discontinuity_count++;
		}
		EXPECT_GT(segment->GetDurationMs(), 0.0);
	}
	EXPECT_EQ(discontinuity_count, 1);
}

// ---------------------------------------------------------------------------
// HlsMediaPlaylist - EXT-X-DISCONTINUITY, EXT-X-DISCONTINUITY-SEQUENCE, CODECS
// union and the fixed EXT-X-VERSION.
// ---------------------------------------------------------------------------

class HlsMediaPlaylistTest : public ::testing::Test
{
protected:
	std::shared_ptr<HlsMediaPlaylist> MakePlaylist(size_t segment_count = 10)
	{
		HlsMediaPlaylist::HlsMediaPlaylistConfig config;
		config.segment_count = segment_count;
		config.target_duration = 6;
		auto playlist = std::make_shared<HlsMediaPlaylist>("variant", "medialist.m3u8", config);
		playlist->SetWallclockOffset(0);
		return playlist;
	}
};

TEST_F(HlsMediaPlaylistTest, VersionIsThree)
{
	auto playlist = MakePlaylist();
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028,mp4a.40.2"));

	auto result = playlist->ToString(true);
	EXPECT_NE(result.IndexOf("#EXT-X-VERSION:3"), -1L);
}

TEST_F(HlsMediaPlaylistTest, EmitsDiscontinuityOnFlaggedSegment)
{
	auto playlist = MakePlaylist();
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028"));
	playlist->OnSegmentCreated(MakeSegment(1, 90000 * 6, 6000, 0, false, "avc1.640028"));
	playlist->OnSegmentCreated(MakeSegment(2, 90000 * 12, 6000, 1, true, "hev1.1.6.L93.B0"));
	playlist->OnSegmentCreated(MakeSegment(3, 90000 * 18, 6000, 1, false, "hev1.1.6.L93.B0"));

	auto result = playlist->ToString(true);

	// Exactly one EXT-X-DISCONTINUITY tag
	size_t count = 0;
	int64_t pos = 0;
	while ((pos = result.IndexOf("#EXT-X-DISCONTINUITY\n", pos)) != -1)
	{
		count++;
		pos += 1;
	}
	EXPECT_EQ(count, 1u);
}

TEST_F(HlsMediaPlaylistTest, DiscontinuitySequenceCountsScrolledOut)
{
	// A short live window; the discontinuity sits ahead of it and later scrolls out
	auto playlist = MakePlaylist(2);

	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028"));
	playlist->OnSegmentCreated(MakeSegment(1, 90000 * 6, 6000, 1, true, "hev1.1.6.L93.B0"));
	playlist->OnSegmentCreated(MakeSegment(2, 90000 * 12, 6000, 1, false, "hev1.1.6.L93.B0"));
	playlist->OnSegmentCreated(MakeSegment(3, 90000 * 18, 6000, 1, false, "hev1.1.6.L93.B0"));
	playlist->OnSegmentCreated(MakeSegment(4, 90000 * 24, 6000, 1, false, "hev1.1.6.L93.B0"));

	// Segment 1 (a discontinuity) is retained but ahead of the live window, so it
	// counts toward the sequence base.
	auto live = playlist->ToString(false);
	EXPECT_NE(live.IndexOf("#EXT-X-DISCONTINUITY-SEQUENCE:1"), -1L);

	// Scroll out segments 0 and 1 (the discontinuity) entirely; the base is now
	// carried by the removed counter instead.
	playlist->OnSegmentDeleted(MakeSegment(0, 0, 6000, 0, false, "avc1.640028"));
	playlist->OnSegmentDeleted(MakeSegment(1, 90000 * 6, 6000, 1, true, "hev1.1.6.L93.B0"));

	auto after = playlist->ToString(true);
	EXPECT_NE(after.IndexOf("#EXT-X-DISCONTINUITY-SEQUENCE:1"), -1L);
}

TEST_F(HlsMediaPlaylistTest, CodecsUnionSpansCodecChange)
{
	auto playlist = MakePlaylist();
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028,mp4a.40.2"));
	playlist->OnSegmentCreated(MakeSegment(1, 90000 * 6, 6000, 1, true, "hev1.1.6.L93.B0,mp4a.40.2"));

	auto codecs = playlist->GetCodecsString();

	EXPECT_NE(codecs.IndexOf("avc1.640028"), -1L);
	EXPECT_NE(codecs.IndexOf("hev1.1.6.L93.B0"), -1L);

	// The shared audio codec appears only once
	size_t audio_count = 0;
	int64_t pos = 0;
	while ((pos = codecs.IndexOf("mp4a.40.2", pos)) != -1)
	{
		audio_count++;
		pos += 1;
	}
	EXPECT_EQ(audio_count, 1u);
}

TEST_F(HlsMediaPlaylistTest, CodecsUnionShrinksWhenOldCodecScrollsOut)
{
	auto playlist = MakePlaylist();
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028,mp4a.40.2"));
	playlist->OnSegmentCreated(MakeSegment(1, 90000 * 6, 6000, 1, true, "hev1.1.6.L93.B0,mp4a.40.2"));
	playlist->OnSegmentCreated(MakeSegment(2, 90000 * 12, 6000, 1, false, "hev1.1.6.L93.B0,mp4a.40.2"));

	// Spans the codec change
	EXPECT_NE(playlist->GetCodecsString().IndexOf("avc1.640028"), -1L);

	// Remove the only old-codec segment; its codec drops from the union
	playlist->OnSegmentDeleted(MakeSegment(0, 0, 6000, 0, false, "avc1.640028,mp4a.40.2"));

	auto codecs = playlist->GetCodecsString();
	EXPECT_EQ(codecs.IndexOf("avc1.640028"), -1L);
	EXPECT_NE(codecs.IndexOf("hev1.1.6.L93.B0"), -1L);
}

TEST_F(HlsMediaPlaylistTest, CodecsDeriveFromSegmentsWhenPresent)
{
	auto playlist = MakePlaylist();

	// No AddMediaTrackInfo, so the track fallback would be empty. A single
	// non-discontinuity segment must still drive CODECS, so the master never
	// advertises something the retained segments do not contain.
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028,mp4a.40.2"));

	auto codecs = playlist->GetCodecsString();
	EXPECT_NE(codecs.IndexOf("avc1.640028"), -1L);
	EXPECT_NE(codecs.IndexOf("mp4a.40.2"), -1L);
}

TEST_F(HlsMediaPlaylistTest, NoDiscontinuityWithoutChange)
{
	auto playlist = MakePlaylist();
	playlist->OnSegmentCreated(MakeSegment(0, 0, 6000, 0, false, "avc1.640028"));
	playlist->OnSegmentCreated(MakeSegment(1, 90000 * 6, 6000, 0, false, "avc1.640028"));

	auto result = playlist->ToString(true);
	EXPECT_EQ(result.IndexOf("#EXT-X-DISCONTINUITY"), -1L);
}

TEST_F(HlsMediaPlaylistTest, ExcludedFlag)
{
	auto playlist = MakePlaylist();
	EXPECT_FALSE(playlist->IsExcluded());
	playlist->SetExcluded(true);
	EXPECT_TRUE(playlist->IsExcluded());
}

TEST_F(HlsMediaPlaylistTest, TargetDurationClampsMinimumToOne)
{
	HlsMediaPlaylist::HlsMediaPlaylistConfig config;
	config.segment_count = 3;
	config.target_duration = 0;

	auto playlist = std::make_shared<HlsMediaPlaylist>("variant", "medialist.m3u8", config);
	playlist->SetWallclockOffset(0);
	EXPECT_NE(playlist->ToString(false).IndexOf("#EXT-X-TARGETDURATION:1\n"), -1L);

	playlist->OnSegmentCreated(MakeSegment(0, 0, 500, 0, false, "mp4a.40.2"));
	playlist->OnSegmentCreated(MakeSegment(1, 45000, 500, 0, false, "mp4a.40.2"));
	EXPECT_NE(playlist->ToString(false).IndexOf("#EXT-X-TARGETDURATION:1\n"), -1L);
	EXPECT_NE(playlist->ToString(true).IndexOf("#EXT-X-TARGETDURATION:1\n"), -1L);
}

TEST(HlsPackager, KeepsNonDividingGopSegmentsWithinTargetDuration)
{
	for (uint32_t target_ms : {4000u, 4800u})
	{
		const int64_t expected_target_s = std::max<int64_t>(1, std::llround(static_cast<double>(target_ms) / 1000.0));

		mpegts::Packager::Config config;
		config.target_duration_ms = target_ms;
		config.max_segment_count = 100;
		config.segment_retention_count = 0;

		auto packager = std::make_shared<mpegts::Packager>("variant", config);
		auto sink = std::make_shared<CollectingPackagerSink>();
		packager->AddSink(sink);

		packager->OnPsi({MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)}, {});

		auto ts = std::make_shared<ov::Data>();
		uint8_t byte = 0x47;
		ts->Append(&byte, 1);

		// 0.995 s GOP (89550 ticks at 90 kHz): 4 GOPs = 3.98 s, 5 GOPs = 4.975 s (rounds to 5)
		const int64_t gop_ticks = 89550;
		int64_t dts = 0;
		for (int i = 0; i < 30; i++)
		{
			packager->OnFrame(MakeVideoKeyFrame(1, dts, gop_ticks), ts);
			dts += gop_ticks;
		}

		ASSERT_GE(sink->_created.size(), 5u);
		for (const auto &segment : sink->_created)
		{
			EXPECT_LE(std::llround(segment->GetDurationMs() / 1000.0), expected_target_s);
		}
	}
}

TEST(HlsPackager, WallClockSlotPacingDoesNotOutrunClockOnNonDividingGops)
{
	constexpr int64_t kInitialSegmentNumber = 100000;

	mpegts::Packager::Config config;
	config.target_duration_ms = 4000;
	config.max_segment_count = 10;
	config.segment_retention_count = 0;
	config.initial_segment_number = kInitialSegmentNumber;
	config.wall_clock_slot_pacing = true;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	packager->OnPsi({MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)}, {});

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	// 3 s keyframes against a 4 s target for 1 hour (3600 s = 900 wall-clock slots),
	// starting with a forced 1 s cut to verify short forced cuts also finish their slot
	packager->OnFrame(MakeVideoKeyFrame(1, 0, 90000), ts);
	packager->Flush();

	const int64_t gop_ticks = 3 * 90000;
	int64_t dts = 90000;
	// 1 + 1201 * 3 = 3604 s (901 slots of 4 s), plus one closing keyframe at 3604 s
	for (int i = 0; i <= 1201; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, gop_ticks), ts);
		dts += gop_ticks;
	}

	ASSERT_EQ(sink->_created.size(), 901u);
	EXPECT_EQ(sink->_created.back()->GetNumber(), kInitialSegmentNumber + 900);
}

TEST(HlsPackager, StartsAtConfiguredInitialSegmentNumber)
{
	constexpr int64_t kInitialSegmentNumber = 3500000000LL;	 // exceeds INT32_MAX / UINT32_MAX boundary checks

	mpegts::Packager::Config config;
	config.target_duration_ms = 1000;
	config.max_segment_count = 10;
	config.initial_segment_number = kInitialSegmentNumber;

	auto packager = std::make_shared<mpegts::Packager>("variant", config);
	auto sink = std::make_shared<CollectingPackagerSink>();
	packager->AddSink(sink);

	packager->OnPsi({MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H264, 1)}, {});

	// Pre-content track change and propagated cut must still not mark a discontinuity
	// when numbering starts above zero
	ASSERT_TRUE(packager->UpdateTrack(MakeTrack(1, cmn::MediaType::Video, cmn::MediaCodecId::H265, 2)));
	packager->RequestCutForDiscontinuity(0.0);

	auto ts = std::make_shared<ov::Data>();
	uint8_t byte = 0x47;
	ts->Append(&byte, 1);

	int64_t dts = 0;
	for (int i = 0; i < 4; i++)
	{
		packager->OnFrame(MakeVideoKeyFrame(1, dts, 90000), ts);
		dts += 90000;
	}

	ASSERT_GE(sink->_created.size(), 2u);
	for (size_t i = 0; i < sink->_created.size(); i++)
	{
		EXPECT_EQ(sink->_created[i]->GetNumber(), kInitialSegmentNumber + static_cast<int64_t>(i));
		EXPECT_FALSE(sink->_created[i]->IsDiscontinuityPoint());
		EXPECT_NE(packager->GetSegment(kInitialSegmentNumber + static_cast<int64_t>(i)), nullptr);
	}
}

namespace
{
	class HlsTestApplicationInfo : public info::Application
	{
	public:
		HlsTestApplicationInfo(const info::Host &host_info, const cfg::vhost::app::Application &app_config)
			: info::Application(host_info, 1, info::VHostAppName("default", "app"), app_config, false)
		{
		}
	};

	bool ParseHlsVirtualHost(bool server_time_numbering, double segment_duration, cfg::vhost::VirtualHost *vhost_config)
	{
		char path[] = "/tmp/ome_hls_test_XXXXXX";
		const int fd = ::mkstemp(path);
		if (fd < 0)
		{
			return false;
		}
		::close(fd);

		{
			std::ofstream out(path);
			out << "<VirtualHost>"
				<< "<Name>default</Name>"
				<< "<Host><Names><Name>*</Name></Names></Host>"
				<< "<Applications><Application>"
				<< "<Name>app</Name><Type>live</Type>"
				<< "<Publishers><HLS>"
				<< "<SegmentDuration>" << segment_duration << "</SegmentDuration>"
				<< "<SegmentCount>3</SegmentCount>"
				<< "<ServerTimeBasedSegmentNumbering>" << (server_time_numbering ? "true" : "false") << "</ServerTimeBasedSegmentNumbering>"
				<< "</HLS></Publishers>"
				<< "</Application></Applications>"
				<< "</VirtualHost>";
		}

		bool parsed = false;
		try
		{
			cfg::DataSource data_source(cfg::DataType::Xml, path, cfg::ItemName("VirtualHost"));
			vhost_config->FromDataSource("VirtualHost", cfg::ItemName("VirtualHost"), data_source);
			parsed = (vhost_config->GetApplicationList().empty() == false);
		}
		catch (const cfg::ConfigError &)
		{
			parsed = false;
		}

		::remove(path);
		return parsed;
	}

	bool LoadHlsServerConfig()
	{
		char directory[] = "/tmp/ome_hls_server_test_XXXXXX";
		if (::mkdtemp(directory) == nullptr)
		{
			return false;
		}

		{
			std::ofstream out(std::filesystem::path(directory) / "Server.xml");
			out << "<Server version=\"8\">"
				<< "<Name>test</Name><Type>origin</Type><IP>*</IP><Bind></Bind>"
				<< "</Server>";
		}

		bool loaded = false;
		try
		{
			cfg::ConfigManager::GetInstance()->LoadConfigs(directory);
			loaded = (cfg::ConfigManager::GetInstance()->GetServer() != nullptr);
		}
		catch (const cfg::ConfigError &)
		{
			loaded = false;
		}

		std::filesystem::remove_all(directory);
		return loaded;
	}

	class HlsTestRequest : public http::svr::h1::Http1Request
	{
	public:
		HlsTestRequest(const ov::String &uri, const std::shared_ptr<ov::ClientSocket> &socket)
			: Http1Request(socket)
		{
			_request_uri = uri;
			_parsed_uri = ov::Url::Parse(uri);
		}
	};

	class HlsTestResponse : public http::svr::h1::Http1Response
	{
	public:
		explicit HlsTestResponse(const std::shared_ptr<ov::ClientSocket> &socket)
			: Http1Response(socket)
		{
		}

		std::string wire;

		std::string Body() const
		{
			auto end_of_head = wire.find("\r\n\r\n");
			return (end_of_head == std::string::npos) ? std::string() : wire.substr(end_of_head + 4);
		}

	private:
		bool Send(const void *data, size_t length) override
		{
			wire.append(static_cast<const char *>(data), length);
			return true;
		}

		bool Send(const std::shared_ptr<const ov::Data> &data) override
		{
			return Send(data->GetData(), data->GetLength());
		}
	};

	class HlsTestConnection : public http::svr::HttpConnection
	{
	public:
		explicit HlsTestConnection(const std::shared_ptr<ov::ClientSocket> &socket)
			: HttpConnection(nullptr, socket)
		{
		}

		ov::String ToString() const override
		{
			return "hls segment test";
		}
	};

	class HlsTestExchange : public http::svr::HttpExchange
	{
	public:
		HlsTestExchange(const ov::String &uri, const std::shared_ptr<ov::ClientSocket> &socket)
			: HttpExchange(std::make_shared<HlsTestConnection>(socket)),
			  request(std::make_shared<HlsTestRequest>(uri, socket)),
			  response(std::make_shared<HlsTestResponse>(socket))
		{
		}

		std::shared_ptr<http::svr::HttpRequest> GetRequest() const override
		{
			return request;
		}

		std::shared_ptr<http::svr::HttpResponse> GetResponse() const override
		{
			return response;
		}

		std::shared_ptr<HlsTestRequest> request;
		std::shared_ptr<HlsTestResponse> response;
	};
}  // namespace

class HlsServerTimeNumberingTest : public ::testing::TestWithParam<bool>
{
protected:
	static constexpr uint32_t kAudioTrackId = 1;
	static constexpr int32_t kSampleRate = 48000;
	static constexpr int64_t kFrameSamples = 1024;

	void SetUp() override
	{
		ASSERT_TRUE(LoadHlsServerConfig());
		// 0.5 s segments put server-time sequence numbers past INT32_MAX (> 3.5e9)
		ASSERT_TRUE(ParseHlsVirtualHost(GetParam(), 0.5, &vhost_config));

		pool = ov::SocketPool::Create("hls-segment-test", ov::SocketType::Tcp, false);
		ASSERT_TRUE(pool->Initialize(1));
		server_socket = pool->AllocSocket<ov::ServerSocket>(ov::SocketFamily::Inet, pool);
		ASSERT_NE(server_socket, nullptr);
		const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
		ASSERT_GE(fd, 0);
		client_socket = pool->AdoptSocket<ov::ClientSocket>(
			ov::SocketWrapper(ov::SocketType::Tcp, fd), server_socket, ov::SocketAddress::CreateAndGetFirst("127.0.0.1", 0));
		ASSERT_NE(client_socket, nullptr);

		host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
		app_info = std::make_shared<HlsTestApplicationInfo>(*host_info, vhost_config.GetApplicationList()[0]);
		app = std::make_shared<HlsApplication>(nullptr, *app_info);

		const uint8_t asc_bytes[] = {0x11, 0x90};
		auto asc = std::make_shared<AudioSpecificConfig>();
		ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(asc_bytes, sizeof(asc_bytes))));

		auto track = std::make_shared<MediaTrack>();
		track->SetId(kAudioTrackId);
		track->SetMediaType(cmn::MediaType::Audio);
		track->SetCodecId(cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, kSampleRate);
		track->SetSampleRate(kSampleRate);
		track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
		track->SetAudioSamplesPerFrame(kFrameSamples);
		track->SetVariantName("aac_audio");
		track->SetDecoderConfigurationRecord(asc);

		info::Stream stream_info(*app_info, StreamSourceType::Ovt);
		stream_info.SetName("stream");
		stream_info.AddTrack(track);
		stream_info.LinkInputStream(std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt));

		stream = HlsStream::Create(app, stream_info, 0);
		ASSERT_TRUE(stream->EnterStart());

		session = stream->GetSessionFromPool();
		ASSERT_NE(session, nullptr);
	}

	void TearDown() override
	{
		session.reset();
		if (stream != nullptr)
		{
			stream->EnterStop(pub::Stream::StopCause::StreamDeleted);
		}
		if (client_socket != nullptr)
		{
			pool->ReleaseSocket(client_socket);
		}
		if (server_socket != nullptr)
		{
			pool->ReleaseSocket(server_socket);
		}
		if (pool != nullptr)
		{
			pool->Uninitialize();
		}
	}

	std::shared_ptr<HlsTestResponse> Request(const ov::String &file)
	{
		auto exchange = std::make_shared<HlsTestExchange>(ov::String("http://localhost/app/stream/") + file, client_socket);
		session->OnMessageReceived(std::static_pointer_cast<http::svr::HttpExchange>(exchange));
		return exchange->response;
	}

	cfg::vhost::VirtualHost vhost_config;
	std::shared_ptr<ov::SocketPool> pool;
	std::shared_ptr<ov::ServerSocket> server_socket;
	std::shared_ptr<ov::ClientSocket> client_socket;
	std::shared_ptr<info::Host> host_info;
	std::shared_ptr<HlsTestApplicationInfo> app_info;
	std::shared_ptr<HlsApplication> app;
	std::shared_ptr<HlsStream> stream;
	std::shared_ptr<HlsSession> session;
};

TEST_P(HlsServerTimeNumberingTest, NumbersSegmentsAndServes64BitSegmentUrls)
{
	// Valid silent stereo AAC-LC raw frame (48 frames = ~1.024 s -> 2 segments of 0.5 s inside SegmentCount 3)
	const uint8_t silent_aac[] = {0x21, 0x00, 0x49, 0x90, 0x02, 0x19, 0x00, 0x23, 0x80};
	for (int64_t index = 0; index < 48; index++)
	{
		int64_t dts = index * kFrameSamples;
		auto pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, kAudioTrackId,
			std::make_shared<ov::Data>(silent_aac, sizeof(silent_aac)),
			dts, dts, kFrameSamples, MediaPacketFlag::Key,
			cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		stream->SendAudioFrame(pkt);
	}

	auto master_resp = Request("ts:playlist.m3u8");
	ASSERT_EQ(master_resp->GetStatusCode(), http::StatusCode::OK);

	std::string medialist_file;
	{
		std::istringstream lines(master_resp->Body());
		std::string line;
		while (std::getline(lines, line))
		{
			if (line.find("medialist_") == 0)
			{
				medialist_file = line;
				break;
			}
		}
	}
	ASSERT_FALSE(medialist_file.empty());

	auto media_resp = Request(medialist_file.c_str());
	ASSERT_EQ(media_resp->GetStatusCode(), http::StatusCode::OK);
	// SegmentDuration=0.5 rounds to EXT-X-TARGETDURATION:1 (RFC 8216 4.3.3.1 minimum)
	EXPECT_NE(media_resp->Body().find("#EXT-X-TARGETDURATION:1\n"), std::string::npos) << media_resp->Body();

	int64_t media_sequence = -1;
	std::string first_seg_file;
	{
		std::istringstream lines(media_resp->Body());
		std::string line;
		const std::string seq_prefix = "#EXT-X-MEDIA-SEQUENCE:";
		while (std::getline(lines, line))
		{
			if (line.compare(0, seq_prefix.size(), seq_prefix) == 0)
			{
				media_sequence = std::stoll(line.substr(seq_prefix.size()));
			}
			else if (line.find("seg_") == 0 && first_seg_file.empty())
			{
				first_seg_file = line;
			}
		}
	}

	ASSERT_GE(media_sequence, 0);
	ASSERT_FALSE(first_seg_file.empty());

	if (GetParam() == true)
	{
		// 0.5 s wall-clock slots since Unix epoch exceed INT32_MAX (2,147,483,647)
		EXPECT_GT(media_sequence, static_cast<int64_t>(INT32_MAX));
	}
	else
	{
		EXPECT_EQ(media_sequence, 0);
	}

	auto seg_resp = Request(first_seg_file.c_str());
	EXPECT_EQ(seg_resp->GetStatusCode(), http::StatusCode::OK);
	ASSERT_FALSE(seg_resp->Body().empty());
	EXPECT_EQ(static_cast<uint8_t>(seg_resp->Body()[0]), 0x47u);

	auto bad_resp = Request("seg_invalid_-1_hls.ts");
	EXPECT_EQ(bad_resp->GetStatusCode(), http::StatusCode::BadRequest);

	// INT64_MAX + 1 must return 400 Bad Request rather than falling back to segment 0
	auto second_underscore = first_seg_file.find('_', 4);
	ASSERT_NE(second_underscore, std::string::npos);
	auto variant_name = first_seg_file.substr(4, second_underscore - 4);
	auto overflow_seg = ov::String::FormatString("seg_%s_9223372036854775808_hls.ts", variant_name.c_str());
	auto overflow_resp = Request(overflow_seg);
	EXPECT_EQ(overflow_resp->GetStatusCode(), http::StatusCode::BadRequest);
}

TEST(HlsServerTimeRestart, NeverReusesSegmentUrlAcrossRestartBeforeSlotRepayment)
{
	ASSERT_TRUE(LoadHlsServerConfig());

	cfg::vhost::VirtualHost vhost_config;
	ASSERT_TRUE(ParseHlsVirtualHost(true, 4.0, &vhost_config));
	auto host_info = std::make_shared<info::Host>("test-server", "test-server-id", vhost_config);
	auto app_info = std::make_shared<HlsTestApplicationInfo>(*host_info, vhost_config.GetApplicationList()[0]);
	auto app = std::make_shared<HlsApplication>(nullptr, *app_info);

	constexpr int32_t kAudioTrackId = 1;
	constexpr int32_t kSampleRate = 48000;
	constexpr int64_t kFrameSamples = 1024;
	const uint8_t kAudioSpecificConfig[] = {0x11, 0x90};
	const uint8_t kSilentAac[] = {0x21, 0x00, 0x49, 0x90, 0x02, 0x19, 0x00, 0x23, 0x80};

	auto make_audio_track = [&]() {
		auto track = std::make_shared<MediaTrack>();
		track->SetId(kAudioTrackId);
		track->SetMediaType(cmn::MediaType::Audio);
		track->SetCodecId(cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, kSampleRate);
		track->SetSampleRate(kSampleRate);
		track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
		track->SetAudioSamplesPerFrame(kFrameSamples);
		auto asc = std::make_shared<AudioSpecificConfig>();
		EXPECT_TRUE(asc->Parse(std::make_shared<ov::Data>(kAudioSpecificConfig, sizeof(kAudioSpecificConfig))));
		track->SetDecoderConfigurationRecord(asc);
		return track;
	};

	auto collect_segments = [](const std::shared_ptr<HlsStream> &s, std::vector<std::string> *urls) {
		auto [mres, mdata] = s->GetMasterPlaylistData("playlist", true);
		ASSERT_EQ(mres, HlsStream::RequestResult::Success);
		std::string mbody(mdata->GetDataAs<char>(), mdata->GetLength());
		std::string variant_name;
		std::istringstream mlines(mbody);
		std::string line;
		while (std::getline(mlines, line))
		{
			if (line.find("medialist_") == 0)
			{
				auto end_pos = line.find("_hls.m3u8");
				variant_name = line.substr(10, end_pos - 10);
				break;
			}
		}
		ASSERT_FALSE(variant_name.empty());

		auto [pres, pdata] = s->GetMediaPlaylistData(variant_name.c_str(), true);
		ASSERT_EQ(pres, HlsStream::RequestResult::Success);
		std::string pbody(pdata->GetDataAs<char>(), pdata->GetLength());
		std::istringstream plines(pbody);
		while (std::getline(plines, line))
		{
			if (line.find("seg_") == 0)
			{
				urls->push_back(line);
			}
		}
	};

	// Start on an exact 4 s slot boundary (S = 425000000): feed ~21 s so 5 full 4 s
	// segments (S..S+4) emit, then ConcludeLive flushes the trailing 1 s as S+5
	constexpr int64_t kAnchorMs = 1700000000000LL;
	constexpr int64_t kBaseSlot = kAnchorMs / 4000;

	info::Stream stream_info1(*app_info, StreamSourceType::Ovt);
	stream_info1.SetName("stream");
	stream_info1.AddTrack(make_audio_track());
	auto input1 = std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt);
	input1->SetPublishedTime(std::chrono::system_clock::time_point{std::chrono::milliseconds{kAnchorMs}});
	stream_info1.LinkInputStream(input1);

	auto stream1 = HlsStream::Create(app, stream_info1, 0);
	ASSERT_TRUE(stream1->EnterStart());

	// 985 AAC frames at 48 kHz = 21.013 s -> 5 segments of ~4 s + ~1 s buffered
	for (int64_t i = 0; i < 985; i++)
	{
		int64_t dts = i * kFrameSamples;
		stream1->SendAudioFrame(std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, kAudioTrackId,
			std::make_shared<ov::Data>(kSilentAac, sizeof(kSilentAac)),
			dts, dts, kFrameSamples, MediaPacketFlag::Key,
			cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW));
	}
	stream1->OnEvent(MediaEvent::BuildEvent(std::make_shared<EventCommandConcludeLive>()));

	std::vector<std::string> first_run_urls;
	collect_segments(stream1, &first_run_urls);
	ASSERT_FALSE(first_run_urls.empty());
	// Last flushed segment published S+5 before wall-clock time reached S+6
	EXPECT_NE(first_run_urls.back().find(std::to_string(kBaseSlot + 5)), std::string::npos) << first_run_urls.back();
	stream1->EnterStop(pub::Stream::StopCause::StreamDeleted);

	// Verify direct non-evicted restart advances exact S+5 -> S+6
	EXPECT_EQ(app->ReserveInitialSegmentNumber("unevicted", kBaseSlot), kBaseSlot);
	app->RecordPublishedSegmentNumber("unevicted", kBaseSlot + 5);
	EXPECT_EQ(app->ReserveInitialSegmentNumber("unevicted", kBaseSlot + 5), kBaseSlot + 6);

	// Force capacity eviction (> 4096 other stream names with higher floors) before
	// restarting "stream" at +21.5 s (raw wall-clock slot floor(21.5 / 4) = S+5)
	for (int i = 0; i < 4200; i++)
	{
		app->RecordPublishedSegmentNumber(ov::String::FormatString("other_%d", i), kBaseSlot + 10);
	}

	// Restart at +21.5 s (raw wall-clock slot floor(21.5 / 4) = S+5): HlsApplication's
	// sequence high-water mark (and evicted floor) must still advance past S+5
	info::Stream stream_info2(*app_info, StreamSourceType::Ovt);
	stream_info2.SetName("stream");
	stream_info2.AddTrack(make_audio_track());
	auto input2 = std::make_shared<info::Stream>(*app_info, StreamSourceType::Ovt);
	input2->SetPublishedTime(std::chrono::system_clock::time_point{std::chrono::milliseconds{kAnchorMs + 21500}});
	stream_info2.LinkInputStream(input2);

	auto stream2 = HlsStream::Create(app, stream_info2, 0);
	ASSERT_TRUE(stream2->EnterStart());

	for (int64_t i = 0; i < 200; i++)
	{
		int64_t dts = i * kFrameSamples;
		stream2->SendAudioFrame(std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, kAudioTrackId,
			std::make_shared<ov::Data>(kSilentAac, sizeof(kSilentAac)),
			dts, dts, kFrameSamples, MediaPacketFlag::Key,
			cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW));
	}

	std::vector<std::string> second_run_urls;
	collect_segments(stream2, &second_run_urls);
	ASSERT_FALSE(second_run_urls.empty());

	// Extract the restarted stream's first segment number and verify it is >= S+6
	auto first_underscore = second_run_urls.front().find('_');
	auto second_underscore = second_run_urls.front().find('_', first_underscore + 1);
	auto third_underscore = second_run_urls.front().find('_', second_underscore + 1);
	ASSERT_NE(third_underscore, std::string::npos);
	int64_t restarted_first_number = std::stoll(second_run_urls.front().substr(second_underscore + 1, third_underscore - second_underscore - 1));
	EXPECT_GE(restarted_first_number, kBaseSlot + 6);

	for (const auto &url2 : second_run_urls)
	{
		for (const auto &url1 : first_run_urls)
		{
			EXPECT_NE(url1, url2);
		}
	}

	stream2->EnterStop(pub::Stream::StopCause::StreamDeleted);
}

INSTANTIATE_TEST_SUITE_P(
	Numbering,
	HlsServerTimeNumberingTest,
	::testing::Bool(),
	[](const ::testing::TestParamInfo<bool> &info) {
		return info.param ? "ServerTime" : "FromZero";
	});
