//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include <modules/bitstream/aac/aac_adts.h>
#include <modules/bitstream/aac/aac_converter.h>
#include <modules/bitstream/aac/audio_specific_config.h>

#include "duration_boundary_policy.h"
#include "fmp4_test_fixtures.h"

namespace
{
	uint32_t ReadBE32(const uint8_t *p)
	{
		return (static_cast<uint32_t>(p[0]) << 24) |
			   (static_cast<uint32_t>(p[1]) << 16) |
			   (static_cast<uint32_t>(p[2]) << 8) |
			   static_cast<uint32_t>(p[3]);
	}

	uint64_t ReadBE64(const uint8_t *p)
	{
		return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
	}

	struct TrunSummary
	{
		uint64_t tfdt = 0;
		std::vector<uint32_t> durations;
		std::vector<uint32_t> sizes;
	};

	// Parses every moof/traf/{tfdt,trun} in a concatenated fMP4 segment buffer
	std::vector<TrunSummary> ParseAudioMoofs(const ov::Data &data)
	{
		std::vector<TrunSummary> result;
		const auto *bytes = data.GetDataAs<uint8_t>();
		const size_t total = data.GetLength();

		size_t pos = 0;
		while (pos + 8 <= total)
		{
			uint32_t box_size = ReadBE32(bytes + pos);
			if (box_size < 8 || pos + box_size > total)
			{
				break;
			}

			if (std::memcmp(bytes + pos + 4, "moof", 4) == 0)
			{
				TrunSummary summary;
				size_t mpos = pos + 8;
				size_t mend = pos + box_size;
				while (mpos + 8 <= mend)
				{
					uint32_t child_size = ReadBE32(bytes + mpos);
					if (child_size < 8 || mpos + child_size > mend)
					{
						break;
					}
					if (std::memcmp(bytes + mpos + 4, "traf", 4) == 0)
					{
						size_t tpos = mpos + 8;
						size_t tend = mpos + child_size;
						while (tpos + 8 <= tend)
						{
							uint32_t tbox_size = ReadBE32(bytes + tpos);
							if (tbox_size < 12 || tpos + tbox_size > tend)
							{
								break;
							}
							if (std::memcmp(bytes + tpos + 4, "tfdt", 4) == 0)
							{
								uint8_t version = bytes[tpos + 8];
								summary.tfdt = (version == 1) ? ReadBE64(bytes + tpos + 12) : ReadBE32(bytes + tpos + 12);
							}
							else if (std::memcmp(bytes + tpos + 4, "trun", 4) == 0)
							{
								uint32_t flags = ReadBE32(bytes + tpos + 8) & 0x00FFFFFFu;
								uint32_t count = ReadBE32(bytes + tpos + 12);
								size_t cursor = tpos + 16;
								if (flags & 0x000001u)
								{
									cursor += 4;
								}
								if (flags & 0x000004u)
								{
									cursor += 4;
								}
								for (uint32_t i = 0; i < count && cursor + 8 <= tpos + tbox_size; i++)
								{
									uint32_t dur = (flags & 0x000100u) ? ReadBE32(bytes + cursor) : 0;
									if (flags & 0x000100u)
									{
										cursor += 4;
									}
									uint32_t sz = (flags & 0x000200u) ? ReadBE32(bytes + cursor) : 0;
									if (flags & 0x000200u)
									{
										cursor += 4;
									}
									if (flags & 0x000400u)
									{
										cursor += 4;
									}
									if (flags & 0x000800u)
									{
										cursor += 4;
									}
									summary.durations.push_back(dur);
									summary.sizes.push_back(sz);
								}
							}
							tpos += tbox_size;
						}
					}
					mpos += child_size;
				}
				result.push_back(std::move(summary));
			}

			pos += box_size;
		}

		return result;
	}

	std::shared_ptr<MediaTrack> MakeAacTrack(uint32_t track_id, int32_t timescale, int32_t sample_rate, uint8_t channels, AudioObjectType aot = AudioObjectType::AacLc)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(track_id);
		track->SetMediaType(cmn::MediaType::Audio);
		track->SetCodecId(cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, timescale);
		track->SetSampleRate(sample_rate);
		track->SetChannelLayout(channels == 1 ? cmn::AudioChannel::Layout::LayoutMono : cmn::AudioChannel::Layout::LayoutStereo);
		track->SetAudioSamplesPerFrame(1024);

		auto asc = std::make_shared<AudioSpecificConfig>();
		asc->SetObjectType(aot);
		asc->SetSamplingFrequencyIndex(sample_rate == 44100 ? AacSamplingFrequencies::_44100 : AacSamplingFrequencies::_48000);
		asc->SetChannel(channels);
		auto serialized = asc->Serialize();
		auto parsed_asc = std::make_shared<AudioSpecificConfig>();
		EXPECT_TRUE(parsed_asc->Parse(serialized));
		track->SetDecoderConfigurationRecord(parsed_asc);

		return track;
	}

	fmp4_test::TrackPipeline MakeAacPipeline(const std::shared_ptr<MediaTrack> &track, uint64_t segment_duration_ms = 2000, double chunk_duration_ms = 500.0)
	{
		auto observer = std::make_shared<fmp4_test::NullStorageObserver>();
		bmff::SegmentBoundaryPolicy::Config policy_config;
		policy_config.segment_duration_ms = segment_duration_ms;
		policy_config.chunk_duration_ms = chunk_duration_ms;
		policy_config.log_context = "aac_gap_fill_test";
		auto policy = std::make_shared<bmff::DurationBoundaryPolicy>(policy_config, false);
		auto pipeline = fmp4_test::MakePipeline(track, observer, policy, segment_duration_ms, chunk_duration_ms, "aac_gap_fill_test");
		EXPECT_TRUE(pipeline.packager->CreateInitializationSegment());
		return pipeline;
	}

	struct MemoryCursor
	{
		const uint8_t *data = nullptr;
		size_t size = 0;
		size_t pos = 0;
	};

	int ReadMemoryPacket(void *opaque, uint8_t *buf, int buf_size)
	{
		auto *cursor = static_cast<MemoryCursor *>(opaque);
		if (cursor->pos >= cursor->size)
		{
			return AVERROR_EOF;
		}
		size_t to_copy = std::min(static_cast<size_t>(buf_size), cursor->size - cursor->pos);
		std::memcpy(buf, cursor->data + cursor->pos, to_copy);
		cursor->pos += to_copy;
		return static_cast<int>(to_copy);
	}

	int64_t SeekMemoryPacket(void *opaque, int64_t offset, int whence)
	{
		auto *cursor = static_cast<MemoryCursor *>(opaque);
		if (whence == AVSEEK_SIZE)
		{
			return static_cast<int64_t>(cursor->size);
		}
		int64_t target = 0;
		if (whence == SEEK_SET)
		{
			target = offset;
		}
		else if (whence == SEEK_CUR)
		{
			target = static_cast<int64_t>(cursor->pos) + offset;
		}
		else if (whence == SEEK_END)
		{
			target = static_cast<int64_t>(cursor->size) + offset;
		}
		else
		{
			return -1;
		}
		if (target < 0 || static_cast<size_t>(target) > cursor->size)
		{
			return -1;
		}
		cursor->pos = static_cast<size_t>(target);
		return target;
	}
}  // namespace

TEST(FMP4AacGapFillTest, NormalStreamAndRtmpJitterPassThroughUntouched)
{
	// 1 kHz RTMP timebase with 44.1 kHz AAC alternates 23 ms and 24 ms (+4% jitter < 1.5x threshold)
	auto track = MakeAacTrack(1, 1000, 44100, 2);
	auto pipeline = MakeAacPipeline(track, 1000, 500.0);
	auto payload = AacConverter::MakeSilentRawFrame(2);
	ASSERT_NE(payload, nullptr);

	int64_t dts = 0;
	for (int i = 0; i < 60; i++)
	{
		int64_t dur = (i % 3 == 0) ? 24 : 23;
		auto pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, dur,
			MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
		dts += dur;
	}

	auto seg0 = pipeline.storage->GetSegment(0);
	ASSERT_NE(seg0, nullptr);
	ASSERT_TRUE(seg0->IsCompleted());

	auto moofs = ParseAudioMoofs(*seg0->GetData());
	ASSERT_FALSE(moofs.empty());
	for (const auto &moof : moofs)
	{
		for (uint32_t dur : moof.durations)
		{
			EXPECT_TRUE(dur == 23u || dur == 24u);
		}
	}
}

TEST(FMP4AacGapFillTest, SinglePacketSub50msDropInjectsSilentFrameWithExactTicks)
{
	// 90 kHz MPEG-TS/SRT timebase, 44.1 kHz mono AAC-LC (~2089.8 ticks/frame = 23.22 ms)
	auto track = MakeAacTrack(1, 90000, 44100, 1);
	auto pipeline = MakeAacPipeline(track, 1000, 500.0);
	auto mono_frame = AacConverter::MakeSilentRawFrame(1);
	ASSERT_NE(mono_frame, nullptr);

	// Build a distinct 7-byte payload for real frames so we can distinguish real vs injected 6-byte silent frames
	const uint8_t real_like[] = {0x00, 0xC8, 0x00, 0x80, 0x23, 0x80, 0x00};

	int64_t dts = 0;
	int injected_silent_count = 0;
	for (int i = 0; i < 60; i++)
	{
		// At i == 10, simulate a 1-packet SRT TLPKTDROP: duration stretches to 4181 ticks (~46.46 ms < 50 ms)
		int64_t dur = (i == 10) ? 4181 : 2090;
		auto pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, std::make_shared<ov::Data>(real_like, sizeof(real_like)),
			dts, dts, dur, MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
		dts += dur;
	}

	auto seg0 = pipeline.storage->GetSegment(0);
	ASSERT_NE(seg0, nullptr);
	ASSERT_TRUE(seg0->IsCompleted());

	auto moofs = ParseAudioMoofs(*seg0->GetData());
	ASSERT_FALSE(moofs.empty());

	uint64_t running_dts = moofs.front().tfdt;
	for (const auto &moof : moofs)
	{
		EXPECT_EQ(moof.tfdt, running_dts);
		for (size_t idx = 0; idx < moof.durations.size(); idx++)
		{
			// Split of 4181 across 2 frames telescopes to 2090 + 2091 = 4181
			EXPECT_LE(moof.durations[idx], 2091u);
			EXPECT_GE(moof.durations[idx], 2090u);
			if (moof.sizes[idx] == mono_frame->GetLength())
			{
				injected_silent_count++;
			}
			running_dts += moof.durations[idx];
		}
	}
	EXPECT_EQ(injected_silent_count, 1);
}

TEST(FMP4AacGapFillTest, MultiPacketBurstDropKeepsPartsWithinTargetAndDecodesCleanly)
{
	// 90 kHz SRT timebase, 48 kHz stereo AAC-LC (1920 ticks = 21.333 ms per frame)
	auto track = MakeAacTrack(1, 90000, 48000, 2);
	auto pipeline = MakeAacPipeline(track, 2000, 500.0);
	auto stereo_silent = AacConverter::MakeSilentRawFrame(2);
	ASSERT_NE(stereo_silent, nullptr);

	int64_t dts = 0;
	int64_t expected_pcm_frames = 0;
	for (int i = 0; i < 120; i++)
	{
		// At i == 15, simulate a 28-frame (~597 ms > 500 ms ChunkDuration) SRT drop burst (1 real + 28 silent = 29 frames)
		int64_t frames_spanned = (i == 15) ? 29 : 1;
		int64_t dur = frames_spanned * 1920;
		auto pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, stereo_silent->Clone(),
			dts, dts, dur, MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
		dts += dur;
		expected_pcm_frames += frames_spanned;
	}
	ASSERT_TRUE(pipeline.packager->Flush());

	// Because the 597 ms gap was expanded into 29 normal 21.33 ms AAC samples,
	// every partial segment stays within the 500 ms PART-TARGET
	auto seg0 = std::static_pointer_cast<bmff::FMP4Segment>(pipeline.storage->GetSegment(0));
	ASSERT_NE(seg0, nullptr);
	ASSERT_TRUE(seg0->IsCompleted());
	for (uint64_t idx = 0; idx < seg0->GetPartialCount(); idx++)
	{
		EXPECT_LE(seg0->GetPartialSegment(idx)->GetDurationMs(), 501.0);
	}

	// Concatenate init + all completed segments and decode with libavformat + libavcodec
	auto init_data = pipeline.storage->GetInitializationSection();
	ASSERT_NE(init_data, nullptr);

	ov::Data stream_bytes(init_data->GetLength() + 65536);
	stream_bytes.Append(init_data);
	for (int64_t s = 0; s <= pipeline.storage->GetLastSegmentNumber(); s++)
	{
		auto seg = pipeline.storage->GetSegment(s);
		if (seg != nullptr && seg->IsCompleted() && seg->GetData() != nullptr)
		{
			stream_bytes.Append(seg->GetData());
		}
	}

	MemoryCursor cursor{stream_bytes.GetDataAs<uint8_t>(), stream_bytes.GetLength(), 0};
	auto *avio_buf = static_cast<uint8_t *>(av_malloc(32768));
	ASSERT_NE(avio_buf, nullptr);
	AVIOContext *avio_ctx = avio_alloc_context(avio_buf, 32768, 0, &cursor, &ReadMemoryPacket, nullptr, &SeekMemoryPacket);
	ASSERT_NE(avio_ctx, nullptr);

	AVFormatContext *fmt_ctx = avformat_alloc_context();
	ASSERT_NE(fmt_ctx, nullptr);
	fmt_ctx->pb = avio_ctx;

	ASSERT_EQ(avformat_open_input(&fmt_ctx, nullptr, nullptr, nullptr), 0);
	ASSERT_EQ(avformat_find_stream_info(fmt_ctx, nullptr), 0);
	ASSERT_EQ(fmt_ctx->nb_streams, 1u);

	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
	ASSERT_NE(codec, nullptr);
	AVCodecContext *dec_ctx = avcodec_alloc_context3(codec);
	ASSERT_NE(dec_ctx, nullptr);
	ASSERT_EQ(avcodec_parameters_to_context(dec_ctx, fmt_ctx->streams[0]->codecpar), 0);
	ASSERT_EQ(avcodec_open2(dec_ctx, codec, nullptr), 0);

	AVPacket *av_pkt = av_packet_alloc();
	AVFrame *av_frame = av_frame_alloc();
	int64_t decoded_frames = 0;
	int64_t decoded_samples = 0;

	while (av_read_frame(fmt_ctx, av_pkt) >= 0)
	{
		EXPECT_EQ(avcodec_send_packet(dec_ctx, av_pkt), 0);
		while (avcodec_receive_frame(dec_ctx, av_frame) == 0)
		{
			decoded_frames++;
			decoded_samples += av_frame->nb_samples;
		}
		av_packet_unref(av_pkt);
	}
	avcodec_send_packet(dec_ctx, nullptr);
	while (avcodec_receive_frame(dec_ctx, av_frame) == 0)
	{
		decoded_frames++;
		decoded_samples += av_frame->nb_samples;
	}

	EXPECT_EQ(decoded_frames, expected_pcm_frames);
	EXPECT_EQ(decoded_samples, expected_pcm_frames * 1024);

	av_frame_free(&av_frame);
	av_packet_free(&av_pkt);
	avcodec_free_context(&dec_ctx);
	avformat_close_input(&fmt_ctx);
	av_freep(&avio_ctx->buffer);
	avio_context_free(&avio_ctx);
}

TEST(FMP4AacGapFillTest, NonAacLcAndOversizedStallsPassThroughUntouched)
{
	auto payload = AacConverter::MakeSilentRawFrame(2);
	ASSERT_NE(payload, nullptr);

	// 1. Non-AAC-LC (e.g. ObjectType::AacLtp) must not have AAC-LC silent frames injected
	{
		auto ltp_track = MakeAacTrack(1, 90000, 48000, 2, AudioObjectType::AacLtp);
		auto pipeline = MakeAacPipeline(ltp_track, 1000, 500.0);

		int64_t dts = 0;
		for (int i = 0; i < 55; i++)
		{
			int64_t dur = (i == 5) ? (1920 * 4) : 1920;
			auto pkt = std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, dur,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
			ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
			dts += dur;
		}

		auto seg0 = pipeline.storage->GetSegment(0);
		ASSERT_NE(seg0, nullptr);
		ASSERT_TRUE(seg0->IsCompleted());

		bool saw_unstretched_gap = false;
		for (const auto &moof : ParseAudioMoofs(*seg0->GetData()))
		{
			for (uint32_t dur : moof.durations)
			{
				if (dur == 1920u * 4u)
				{
					saw_unstretched_gap = true;
				}
			}
		}
		EXPECT_TRUE(saw_unstretched_gap);
	}

	// 2. AAC-LC stall > 10.0 s (> 900,000 ticks at 90 kHz) passes through untouched to bound work
	{
		auto lc_track = MakeAacTrack(1, 90000, 48000, 2, AudioObjectType::AacLc);
		auto pipeline = MakeAacPipeline(lc_track, 2000, 500.0);

		int64_t dts = 0;
		const int64_t over_cap_ticks = 990000;  // 11.0 s > 10.0 s cap
		for (int i = 0; i < 10; i++)
		{
			int64_t dur = (i == 2) ? over_cap_ticks : 1920;
			auto pkt = std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, dur,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
			ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
			dts += dur;
		}
		ASSERT_TRUE(pipeline.packager->Flush());

		uint32_t total_samples = 0;
		bool saw_over_cap_sample = false;
		for (int64_t s = 0; s <= pipeline.storage->GetLastSegmentNumber(); s++)
		{
			auto seg = pipeline.storage->GetSegment(s);
			if (seg != nullptr && seg->GetData() != nullptr)
			{
				for (const auto &moof : ParseAudioMoofs(*seg->GetData()))
				{
					for (uint32_t dur : moof.durations)
					{
						total_samples++;
						if (dur == static_cast<uint32_t>(over_cap_ticks))
						{
							saw_over_cap_sample = true;
						}
					}
				}
			}
		}
		EXPECT_EQ(total_samples, 10u);
		EXPECT_TRUE(saw_over_cap_sample);
	}

	// 3. AAC-LC stall right at 10.0 s (900,000 ticks at 90 kHz) is still gap-filled
	{
		auto lc_track = MakeAacTrack(1, 90000, 48000, 2, AudioObjectType::AacLc);
		auto pipeline = MakeAacPipeline(lc_track, 2000, 500.0);

		int64_t dts = 0;
		const int64_t at_cap_ticks = 900000;  // 10.0 s == 10.0 s cap -> round(900000 / 1920) = 469 samples
		auto gap_pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, at_cap_ticks,
			MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(gap_pkt));
		dts += at_cap_ticks;

		auto tail_pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, 1920,
			MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(tail_pkt));
		ASSERT_TRUE(pipeline.packager->Flush());

		uint32_t total_samples = 0;
		uint64_t total_ticks = 0;
		for (int64_t s = 0; s <= pipeline.storage->GetLastSegmentNumber(); s++)
		{
			auto seg = pipeline.storage->GetSegment(s);
			if (seg != nullptr && seg->GetData() != nullptr)
			{
				for (const auto &moof : ParseAudioMoofs(*seg->GetData()))
				{
					for (uint32_t dur : moof.durations)
					{
						total_samples++;
						total_ticks += dur;
						EXPECT_LE(dur, 1920u);
					}
				}
			}
		}
		EXPECT_EQ(total_samples, 470u);
		EXPECT_EQ(total_ticks, static_cast<uint64_t>(at_cap_ticks + 1920));
	}
}

TEST(FMP4AacGapFillTest, ExplicitHeAacAndPceChannelConfigZeroPassThroughUntouched)
{
	auto payload = AacConverter::MakeSilentRawFrame(2);
	ASSERT_NE(payload, nullptr);

	auto expect_untouched = [&](const std::shared_ptr<AudioSpecificConfig> &asc)
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(1);
		track->SetMediaType(cmn::MediaType::Audio);
		track->SetCodecId(cmn::MediaCodecId::Aac);
		track->SetTimeBase(1, 90000);
		track->SetSampleRate(48000);
		// MediaRouterNormalize assigns LayoutStereo when channel_configuration == 0
		track->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
		track->SetAudioSamplesPerFrame(1024);
		track->SetDecoderConfigurationRecord(asc);

		auto pipeline = MakeAacPipeline(track, 1000, 500.0);
		int64_t dts = 0;
		for (int i = 0; i < 55; i++)
		{
			int64_t dur = (i == 5) ? (1920 * 4) : 1920;
			auto pkt = std::make_shared<MediaPacket>(
				cmn::MediaType::Audio, 1, payload->Clone(), dts, dts, dur,
				MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_RAW, cmn::PacketType::RAW);
			ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
			dts += dur;
		}

		auto seg0 = pipeline.storage->GetSegment(0);
		ASSERT_NE(seg0, nullptr);
		ASSERT_TRUE(seg0->IsCompleted());

		bool saw_unstretched_gap = false;
		for (const auto &moof : ParseAudioMoofs(*seg0->GetData()))
		{
			for (uint32_t dur : moof.durations)
			{
				if (dur == 1920u * 4u)
				{
					saw_unstretched_gap = true;
				}
			}
		}
		EXPECT_TRUE(saw_unstretched_gap);
	};

	// 1. Hierarchical explicit HE-AACv1: AOT=5 (Sbr), freqIdx=7 (24 kHz), ch=2, extFreqIdx=4 (48 kHz), core AOT=2 (AacLc), GASpecificConfig=000
	{
		ov::BitWriter bits(4);
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::Sbr));
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_24000));
		bits.WriteBits(4, 2);
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_48000));
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::AacLc));
		bits.WriteBits(3, 0);
		auto asc = std::make_shared<AudioSpecificConfig>();
		ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(bits.GetData(), bits.GetDataSize())));
		EXPECT_EQ(asc->ObjectType(), AudioObjectType::AacLc);
		EXPECT_TRUE(asc->HasSbr());
		EXPECT_FALSE(asc->HasPs());
		EXPECT_TRUE(asc->HasHeAacExtension());
		expect_untouched(asc);
	}

	// 2. Hierarchical explicit HE-AACv2: AOT=29 (Ps), freqIdx=7 (24 kHz), ch=1, extFreqIdx=4 (48 kHz), core AOT=2 (AacLc), GASpecificConfig=000
	{
		ov::BitWriter bits(4);
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::Ps));
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_24000));
		bits.WriteBits(4, 1);
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_48000));
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::AacLc));
		bits.WriteBits(3, 0);
		auto asc = std::make_shared<AudioSpecificConfig>();
		ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(bits.GetData(), bits.GetDataSize())));
		EXPECT_EQ(asc->ObjectType(), AudioObjectType::AacLc);
		EXPECT_TRUE(asc->HasSbr());
		EXPECT_TRUE(asc->HasPs());
		EXPECT_TRUE(asc->HasHeAacExtension());
		expect_untouched(asc);
	}

	// 3. Backward-compatible explicit HE-AACv2: AOT=2 (AacLc), freqIdx=7 (24 kHz), ch=1, GASpecificConfig=000,
	//    syncExtensionType=0x2b7, extAOT=5 (Sbr), sbrPresent=1, extFreqIdx=4 (48 kHz), psSync=0x548, psPresent=1
	{
		ov::BitWriter bits(6);
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::AacLc));
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_24000));
		bits.WriteBits(4, 1);
		bits.WriteBits(3, 0);
		bits.WriteBits(11, 0x2b7);
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::Sbr));
		bits.WriteBits(1, 1);
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_48000));
		bits.WriteBits(11, 0x548);
		bits.WriteBits(1, 1);
		auto asc = std::make_shared<AudioSpecificConfig>();
		ASSERT_TRUE(asc->Parse(std::make_shared<ov::Data>(bits.GetData(), bits.GetDataSize())));
		EXPECT_EQ(asc->ObjectType(), AudioObjectType::AacLc);
		EXPECT_TRUE(asc->HasSbr());
		EXPECT_TRUE(asc->HasPs());
		EXPECT_TRUE(asc->HasHeAacExtension());
		expect_untouched(asc);
	}

	// 4. Channel configuration 0 (PCE-defined channel layout) despite LayoutStereo on MediaTrack
	{
		auto raw_asc = std::make_shared<AudioSpecificConfig>();
		raw_asc->SetObjectType(AudioObjectType::AacLc);
		raw_asc->SetSamplingFrequencyIndex(AacSamplingFrequencies::_48000);
		raw_asc->SetChannel(0);
		auto asc = std::make_shared<AudioSpecificConfig>();
		ASSERT_TRUE(asc->Parse(raw_asc->Serialize()));
		EXPECT_EQ(asc->Channel(), 0u);
		EXPECT_FALSE(asc->HasHeAacExtension());
		expect_untouched(asc);
	}
}

TEST(FMP4AacGapFillTest, FrameLengthEqualityAndMultiBlockAdtsPacketsAreHandledSafely)
{
	// 1. AudioSpecificConfig::Equals() must distinguish 1024-sample and 960-sample AAC-LC configs
	auto make_asc_with_frame_len_flag = [](bool flag_960)
	{
		ov::BitWriter bits(2);
		bits.WriteBits(5, ov::ToUnderlyingType(AudioObjectType::AacLc));
		bits.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_48000));
		bits.WriteBits(4, 2);
		bits.WriteBits(1, flag_960 ? 1 : 0);
		bits.WriteBits(2, 0);
		auto asc = std::make_shared<AudioSpecificConfig>();
		EXPECT_TRUE(asc->Parse(std::make_shared<ov::Data>(bits.GetData(), bits.GetDataSize())));
		return asc;
	};

	auto asc_1024 = make_asc_with_frame_len_flag(false);
	auto asc_960 = make_asc_with_frame_len_flag(true);
	EXPECT_EQ(asc_1024->FrameLength(), 1024u);
	EXPECT_EQ(asc_960->FrameLength(), 960u);
	EXPECT_FALSE(asc_1024->Equals(asc_960));
	EXPECT_TRUE(asc_1024->Equals(make_asc_with_frame_len_flag(false)));

	// 2. Multi-block ADTS packets (number_of_raw_data_blocks_in_frame > 0) must not be treated as drops
	auto track = MakeAacTrack(1, 90000, 48000, 2, AudioObjectType::AacLc);
	auto pipeline = MakeAacPipeline(track, 1000, 500.0);
	auto raw_block = AacConverter::MakeSilentRawFrame(2);
	ASSERT_NE(raw_block, nullptr);

	auto single_adts = AacConverter::ConvertRawToAdts(raw_block->GetDataAs<uint8_t>(), raw_block->GetLength(), *asc_1024);
	ASSERT_NE(single_adts, nullptr);

	// Construct a valid 2-block ADTS frame (7-byte header + 2 * 9-byte raw_data_blocks = 25 bytes, rdb_minus_1 = 1)
	const uint16_t two_block_len = static_cast<uint16_t>(7 + 2 * raw_block->GetLength());
	ov::BitWriter hdr(7);
	hdr.WriteBits(12, 0xFFF);
	hdr.WriteBits(1, 0);  // MPEG-4
	hdr.WriteBits(2, 0);  // layer
	hdr.WriteBits(1, 1);  // protection_absent = 1
	hdr.WriteBits(2, ov::ToUnderlyingType(AudioObjectType::AacLc) - 1);
	hdr.WriteBits(4, ov::ToUnderlyingType(AacSamplingFrequencies::_48000));
	hdr.WriteBits(1, 0);
	hdr.WriteBits(3, 2);  // stereo
	hdr.WriteBits(1, 0);
	hdr.WriteBits(1, 0);
	hdr.WriteBits(1, 0);
	hdr.WriteBits(1, 0);
	hdr.WriteBits(13, two_block_len);
	hdr.WriteBits(11, 0x7FF);
	hdr.WriteBits(2, 1);  // number_of_raw_data_blocks_in_frame = 1 (2 blocks)

	auto two_block_adts = std::make_shared<ov::Data>(hdr.GetData(), hdr.GetDataSize());
	two_block_adts->Append(raw_block);
	two_block_adts->Append(raw_block);

	// Also construct a buffer containing two concatenated single-block ADTS frames
	auto concat_two_adts = single_adts->Clone();
	concat_two_adts->Append(single_adts);

	int64_t dts = 0;
	for (int i = 0; i < 55; i++)
	{
		const bool is_two_block = (i == 5);
		const bool is_concat_adts = (i == 10);
		const int64_t dur = (is_two_block || is_concat_adts) ? 3840 : 1920;
		auto pkt_data = is_two_block ? two_block_adts->Clone() : (is_concat_adts ? concat_two_adts->Clone() : single_adts->Clone());
		auto pkt = std::make_shared<MediaPacket>(
			cmn::MediaType::Audio, 1, pkt_data,
			dts, dts, dur, MediaPacketFlag::Key, cmn::BitstreamFormat::AAC_ADTS, cmn::PacketType::RAW);
		ASSERT_TRUE(pipeline.packager->AppendSample(pkt));
		dts += dur;
	}

	auto seg0 = pipeline.storage->GetSegment(0);
	ASSERT_NE(seg0, nullptr);
	ASSERT_TRUE(seg0->IsCompleted());

	int two_frame_duration_count = 0;
	for (const auto &moof : ParseAudioMoofs(*seg0->GetData()))
	{
		for (uint32_t dur : moof.durations)
		{
			if (dur == 3840u)
			{
				two_frame_duration_count++;
			}
		}
	}
	EXPECT_EQ(two_frame_duration_count, 2);
}
