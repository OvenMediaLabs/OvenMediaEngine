//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 AirenSoft. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <cstring>

#include "duration_boundary_policy.h"
#include "fmp4_test_fixtures.h"

namespace
{
	constexpr uint32_t kSyncSampleFlags = 0x02000000U;
	constexpr uint32_t kNonSyncSampleFlags = 0x01010000U;

	class TestBmffPackager : public bmff::Packager
	{
	public:
		explicit TestBmffPackager(const std::shared_ptr<const MediaTrack> &media_track)
			: bmff::Packager(media_track, nullptr, bmff::CencProperty{})
		{
		}

		using bmff::Packager::GetSampleFlags;
		using bmff::Packager::WriteTfhdBox;
		using bmff::Packager::WriteTrexBox;
	};

	uint32_t ReadBE32(const uint8_t *ptr)
	{
		return (static_cast<uint32_t>(ptr[0]) << 24) |
			   (static_cast<uint32_t>(ptr[1]) << 16) |
			   (static_cast<uint32_t>(ptr[2]) << 8) |
			   static_cast<uint32_t>(ptr[3]);
	}

	struct BoxView
	{
		const uint8_t *payload = nullptr;
		size_t payload_size = 0;
	};

	bool FindChildBox(const uint8_t *buf, size_t len, const char (&fourcc)[5], BoxView &out)
	{
		size_t offset = 0;
		while (offset + 8 <= len)
		{
			const uint32_t box_size = ReadBE32(buf + offset);
			if (box_size < 8 || offset + box_size > len)
			{
				return false;
			}

			if (std::memcmp(buf + offset + 4, fourcc, 4) == 0)
			{
				out.payload = buf + offset + 8;
				out.payload_size = box_size - 8;
				return true;
			}

			offset += box_size;
		}
		return false;
	}

	struct ParsedTfhd
	{
		uint32_t tf_flags = 0;
		uint32_t track_id = 0;
		uint32_t sample_description_index = 0;
		uint32_t default_sample_duration = 0;
		uint32_t default_sample_size = 0;
		uint32_t default_sample_flags = 0;
	};

	bool ParseTfhdPayload(const BoxView &tfhd, ParsedTfhd &out)
	{
		if (tfhd.payload == nullptr || tfhd.payload_size < 24)
		{
			return false;
		}

		const uint32_t ver_flags = ReadBE32(tfhd.payload);
		out.tf_flags = ver_flags & 0x00FFFFFFU;
		out.track_id = ReadBE32(tfhd.payload + 4);
		out.sample_description_index = ReadBE32(tfhd.payload + 8);
		out.default_sample_duration = ReadBE32(tfhd.payload + 12);
		out.default_sample_size = ReadBE32(tfhd.payload + 16);
		out.default_sample_flags = ReadBE32(tfhd.payload + 20);
		return true;
	}

	struct ParsedTrex
	{
		uint32_t track_id = 0;
		uint32_t default_sample_description_index = 0;
		uint32_t default_sample_duration = 0;
		uint32_t default_sample_size = 0;
		uint32_t default_sample_flags = 0;
	};

	bool ParseTrexPayload(const BoxView &trex, ParsedTrex &out)
	{
		if (trex.payload == nullptr || trex.payload_size < 24)
		{
			return false;
		}

		out.track_id = ReadBE32(trex.payload + 4);
		out.default_sample_description_index = ReadBE32(trex.payload + 8);
		out.default_sample_duration = ReadBE32(trex.payload + 12);
		out.default_sample_size = ReadBE32(trex.payload + 16);
		out.default_sample_flags = ReadBE32(trex.payload + 20);
		return true;
	}

	std::shared_ptr<bmff::DurationBoundaryPolicy> MakePolicy(uint64_t segment_duration_ms = 2000, double chunk_duration_ms = 200.0)
	{
		bmff::SegmentBoundaryPolicy::Config config;
		config.segment_duration_ms = segment_duration_ms;
		config.chunk_duration_ms = chunk_duration_ms;
		config.initial_segment_number = 0;
		config.log_context = "bmff_tfhd_test";
		return std::make_shared<bmff::DurationBoundaryPolicy>(config, false);
	}
}  // namespace

TEST(BmffTfhdDefaults, Audio48kHzUses1024TickDurationAndSyncFlags)
{
	auto audio = fmp4_test::MakeAudioTrack(1, 48000);
	audio->SetSampleRate(48000);
	audio->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);

	TestBmffPackager packager(audio);

	ov::ByteStream trex_stream(64);
	ASSERT_TRUE(packager.WriteTrexBox(trex_stream));
	BoxView trex_box;
	ASSERT_TRUE(FindChildBox(trex_stream.GetData()->GetDataAs<uint8_t>(), trex_stream.GetLength(), "trex", trex_box));
	ParsedTrex trex;
	ASSERT_TRUE(ParseTrexPayload(trex_box, trex));
	EXPECT_EQ(trex.default_sample_flags, kSyncSampleFlags);

	auto samples = std::make_shared<bmff::Samples>();
	samples->AppendSample(bmff::Sample(fmp4_test::MakeAudioFrame(1, 0, 1024)));

	ov::ByteStream tfhd_stream(64);
	ASSERT_TRUE(packager.WriteTfhdBox(tfhd_stream, samples));
	BoxView tfhd_box;
	ASSERT_TRUE(FindChildBox(tfhd_stream.GetData()->GetDataAs<uint8_t>(), tfhd_stream.GetLength(), "tfhd", tfhd_box));
	ParsedTfhd tfhd;
	ASSERT_TRUE(ParseTfhdPayload(tfhd_box, tfhd));
	EXPECT_EQ(tfhd.default_sample_duration, 1024U);
	EXPECT_EQ(tfhd.default_sample_flags, kSyncSampleFlags);
}

TEST(BmffTfhdDefaults, Audio1000HzFragmentPipelineEmitsActualDurationAndSyncFlags)
{
	auto observer = std::make_shared<fmp4_test::NullStorageObserver>();
	auto audio = fmp4_test::MakeAudioTrack(1, 1000);
	audio->SetSampleRate(48000);
	audio->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);

	auto policy = MakePolicy(2000, 200.0);
	auto pipeline = fmp4_test::MakePipeline(audio, observer, policy, 2000, 200.0, "audio_1khz");

	// Feed 15 RTMP/1000Hz AAC frames (~320 ms) with 21/21/22 ms quantized durations
	int64_t dts = 0;
	for (int i = 0; i < 15; i++)
	{
		const int64_t dur = (i % 3 == 2) ? 22 : 21;
		ASSERT_TRUE(pipeline.packager->AppendSample(fmp4_test::MakeAudioFrame(1, dts, dur)));
		dts += dur;
	}

	auto partial = pipeline.storage->GetPartialSegment(0, 0);
	ASSERT_NE(partial, nullptr);
	auto chunk = partial->GetData();
	ASSERT_NE(chunk, nullptr);

	BoxView moof_box;
	ASSERT_TRUE(FindChildBox(chunk->GetDataAs<uint8_t>(), chunk->GetLength(), "moof", moof_box));
	BoxView traf_box;
	ASSERT_TRUE(FindChildBox(moof_box.payload, moof_box.payload_size, "traf", traf_box));
	BoxView tfhd_box;
	ASSERT_TRUE(FindChildBox(traf_box.payload, traf_box.payload_size, "tfhd", tfhd_box));

	ParsedTfhd tfhd;
	ASSERT_TRUE(ParseTfhdPayload(tfhd_box, tfhd));
	EXPECT_EQ(tfhd.default_sample_duration, 21U);
	EXPECT_EQ(tfhd.default_sample_flags, kSyncSampleFlags);
}

TEST(BmffTfhdDefaults, Video90kHzAnd1000HzFragmentsEmitMatchingTrackSampleDuration)
{
	auto observer = std::make_shared<fmp4_test::NullStorageObserver>();

	// 90 kHz, 60 fps -> 1500 ticks per frame
	auto video_90k = fmp4_test::MakeVideoTrack(1, 60.0, 60, 90000);
	auto policy_90k = MakePolicy(2000, 200.0);
	auto pipeline_90k = fmp4_test::MakePipeline(video_90k, observer, policy_90k, 2000, 200.0, "video_90k");

	for (int i = 0; i < 20; i++)
	{
		ASSERT_TRUE(pipeline_90k.packager->AppendSample(fmp4_test::MakeVideoFrame(1, i * 1500, 1500, i == 0)));
	}

	auto partial_90k = pipeline_90k.storage->GetPartialSegment(0, 0);
	ASSERT_NE(partial_90k, nullptr);
	auto chunk_90k = partial_90k->GetData();
	ASSERT_NE(chunk_90k, nullptr);

	BoxView moof_90k, traf_90k, tfhd_90k;
	ASSERT_TRUE(FindChildBox(chunk_90k->GetDataAs<uint8_t>(), chunk_90k->GetLength(), "moof", moof_90k));
	ASSERT_TRUE(FindChildBox(moof_90k.payload, moof_90k.payload_size, "traf", traf_90k));
	ASSERT_TRUE(FindChildBox(traf_90k.payload, traf_90k.payload_size, "tfhd", tfhd_90k));

	ParsedTfhd parsed_90k;
	ASSERT_TRUE(ParseTfhdPayload(tfhd_90k, parsed_90k));
	EXPECT_EQ(parsed_90k.default_sample_duration, 1500U);
	EXPECT_EQ(parsed_90k.default_sample_flags, 0U);

	// 1000 Hz, 30 fps -> 33 ticks per frame
	auto video_1k = fmp4_test::MakeVideoTrack(2, 30.0, 30, 1000);
	TestBmffPackager packager_1k(video_1k);
	auto samples_1k = std::make_shared<bmff::Samples>();
	samples_1k->AppendSample(bmff::Sample(fmp4_test::MakeVideoFrame(2, 0, 33, true)));

	ov::ByteStream tfhd_stream(64);
	ASSERT_TRUE(packager_1k.WriteTfhdBox(tfhd_stream, samples_1k));
	BoxView tfhd_1k;
	ASSERT_TRUE(FindChildBox(tfhd_stream.GetData()->GetDataAs<uint8_t>(), tfhd_stream.GetLength(), "tfhd", tfhd_1k));
	ParsedTfhd parsed_1k;
	ASSERT_TRUE(ParseTfhdPayload(tfhd_1k, parsed_1k));
	EXPECT_EQ(parsed_1k.default_sample_duration, 33U);
	EXPECT_EQ(parsed_1k.default_sample_flags, 0U);
}

TEST(BmffTfhdDefaults, EmptySamplesFallBackToTrackNominalDuration)
{
	auto empty_samples = std::make_shared<bmff::Samples>();

	// 48 kHz AAC -> 1024
	auto audio_48k = fmp4_test::MakeAudioTrack(1, 48000);
	audio_48k->SetSampleRate(48000);
	TestBmffPackager audio_packager_48k(audio_48k);
	ov::ByteStream s1(64);
	ASSERT_TRUE(audio_packager_48k.WriteTfhdBox(s1, empty_samples));
	BoxView b1;
	ASSERT_TRUE(FindChildBox(s1.GetData()->GetDataAs<uint8_t>(), s1.GetLength(), "tfhd", b1));
	ParsedTfhd p1;
	ASSERT_TRUE(ParseTfhdPayload(b1, p1));
	EXPECT_EQ(p1.default_sample_duration, 1024U);
	EXPECT_EQ(p1.default_sample_flags, kSyncSampleFlags);

	// 1000 Hz 48 kHz AAC -> round(1024 * 1000 / 48000) = 21
	auto audio_1k = fmp4_test::MakeAudioTrack(2, 1000);
	audio_1k->SetSampleRate(48000);
	TestBmffPackager audio_packager_1k(audio_1k);
	ov::ByteStream s2(64);
	ASSERT_TRUE(audio_packager_1k.WriteTfhdBox(s2, empty_samples));
	BoxView b2;
	ASSERT_TRUE(FindChildBox(s2.GetData()->GetDataAs<uint8_t>(), s2.GetLength(), "tfhd", b2));
	ParsedTfhd p2;
	ASSERT_TRUE(ParseTfhdPayload(b2, p2));
	EXPECT_EQ(p2.default_sample_duration, 21U);
	EXPECT_EQ(p2.default_sample_flags, kSyncSampleFlags);

	// 90 kHz 30 fps video -> 3000
	auto video_90k = fmp4_test::MakeVideoTrack(3, 30.0, 30, 90000);
	TestBmffPackager video_packager_90k(video_90k);
	ov::ByteStream s3(64);
	ASSERT_TRUE(video_packager_90k.WriteTfhdBox(s3, empty_samples));
	BoxView b3;
	ASSERT_TRUE(FindChildBox(s3.GetData()->GetDataAs<uint8_t>(), s3.GetLength(), "tfhd", b3));
	ParsedTfhd p3;
	ASSERT_TRUE(ParseTfhdPayload(b3, p3));
	EXPECT_EQ(p3.default_sample_duration, 3000U);
	EXPECT_EQ(p3.default_sample_flags, 0U);
}

TEST(BmffTfhdDefaults, GetSampleFlagsMarksAudioAndVideoKeyframesAsSync)
{
	auto video = fmp4_test::MakeVideoTrack(1, 30.0, 30, 90000);
	TestBmffPackager packager(video);

	uint32_t flags = 0;

	// Audio packets are always independent sync access units regardless of MediaPacketFlag
	auto data = std::make_shared<ov::Data>();
	uint8_t byte = 0x00;
	data->Append(&byte, 1);
	auto audio_no_flag = std::make_shared<MediaPacket>(
		cmn::MediaType::Audio, 2, data, 0, 0, 1024,
		MediaPacketFlag::NoFlag, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
	EXPECT_TRUE(packager.GetSampleFlags(audio_no_flag, flags));
	EXPECT_EQ(flags, kSyncSampleFlags);

	// Video keyframe -> sync
	EXPECT_TRUE(packager.GetSampleFlags(fmp4_test::MakeVideoFrame(1, 0, 3000, true), flags));
	EXPECT_EQ(flags, kSyncSampleFlags);

	// Video delta frame -> non-sync
	EXPECT_TRUE(packager.GetSampleFlags(fmp4_test::MakeVideoFrame(1, 3000, 3000, false), flags));
	EXPECT_EQ(flags, kNonSyncSampleFlags);

	// Null sample -> false
	EXPECT_FALSE(packager.GetSampleFlags(nullptr, flags));
	EXPECT_EQ(flags, 0U);
}
