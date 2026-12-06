//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <base/info/application.h>
#include <base/info/media_track.h>
#include <gtest/gtest.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension.h>
#include <modules/sdp/sdp_regex_pattern.h>

#include "rtc_application.h"
#include "rtc_common_types.h"

namespace
{
	class TestApplicationInfo : public info::Application
	{
	public:
		using info::Application::GetInvalidApplication;
	};

	// A browser's recvonly offer: audio first, numbered differently from the stream
	constexpr const char *kBrowserOffer =
		"v=0\r\n"
		"o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
		"s=-\r\n"
		"t=0 0\r\n"
		"a=group:BUNDLE 0 1\r\n"
		"a=extmap-allow-mixed\r\n"
		"a=msid-semantic: WMS\r\n"
		"m=audio 9 UDP/TLS/RTP/SAVPF 111 63\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=rtcp:9 IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:abcd\r\n"
		"a=ice-pwd:abcdefghijklmnopqrstuvwx\r\n"
		"a=ice-options:trickle\r\n"
		"a=fingerprint:sha-256 6B:8B:F0:65:5F:78:E2:51:3B:AC:6F:F3:3F:46:1B:35:DC:B8:5F:64:1A:24:C2:43:F0:A1:58:D0:A1:2C:19:08\r\n"
		"a=setup:actpass\r\n"
		"a=mid:0\r\n"
		"a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
		"a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtpmap:111 opus/48000/2\r\n"
		"a=rtcp-fb:111 transport-cc\r\n"
		"a=fmtp:111 minptime=10;useinbandfec=1\r\n"
		"a=rtpmap:63 red/48000/2\r\n"
		"a=fmtp:63 111/111\r\n"
		"m=video 9 UDP/TLS/RTP/SAVPF 45 46 96 97\r\n"
		"c=IN IP4 0.0.0.0\r\n"
		"a=rtcp:9 IN IP4 0.0.0.0\r\n"
		"a=ice-ufrag:abcd\r\n"
		"a=ice-pwd:abcdefghijklmnopqrstuvwx\r\n"
		"a=ice-options:trickle\r\n"
		"a=fingerprint:sha-256 6B:8B:F0:65:5F:78:E2:51:3B:AC:6F:F3:3F:46:1B:35:DC:B8:5F:64:1A:24:C2:43:F0:A1:58:D0:A1:2C:19:08\r\n"
		"a=setup:actpass\r\n"
		"a=mid:1\r\n"
		"a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
		"a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
		"a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
		"a=extmap:12 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n"
		"a=recvonly\r\n"
		"a=rtcp-mux\r\n"
		"a=rtcp-rsize\r\n"
		"a=rtpmap:45 AV1/90000\r\n"
		"a=rtcp-fb:45 goog-remb\r\n"
		"a=rtcp-fb:45 transport-cc\r\n"
		"a=rtcp-fb:45 nack\r\n"
		"a=rtpmap:46 rtx/90000\r\n"
		"a=fmtp:46 apt=45\r\n"
		"a=rtpmap:96 VP8/90000\r\n"
		"a=rtcp-fb:96 goog-remb\r\n"
		"a=rtcp-fb:96 transport-cc\r\n"
		"a=rtcp-fb:96 nack\r\n"
		"a=rtpmap:97 rtx/90000\r\n"
		"a=fmtp:97 apt=96\r\n";

	// The browser offer with VP8 (96, 97) taken out of the video m-line
	ov::String OfferWithoutVp8()
	{
		ov::String offer;
		for (const auto &line : ov::String(kBrowserOffer).Split("\r\n"))
		{
			if (line.IsEmpty() || (line.IndexOf(":96 ") >= 0) || (line.IndexOf(":97 ") >= 0))
			{
				continue;
			}

			offer.AppendFormat("%s\r\n", (line == "m=video 9 UDP/TLS/RTP/SAVPF 45 46 96 97") ? "m=video 9 UDP/TLS/RTP/SAVPF 45 46" : line.CStr());
		}

		return offer;
	}

	// The browser offer with no direction attribute on either m-line
	ov::String OfferWithoutDirections()
	{
		return ov::String(kBrowserOffer).Replace("a=recvonly\r\n", "");
	}

	std::shared_ptr<SessionDescription> ParseOffer(const ov::String &text)
	{
		auto sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);
		EXPECT_TRUE(sdp->FromString(text));
		return sdp;
	}

	std::shared_ptr<const MediaDescription> FindMedia(const std::shared_ptr<const SessionDescription> &sdp, MediaDescription::MediaType type)
	{
		for (const auto &media : sdp->GetMediaList())
		{
			if (media->GetMediaType() == type)
			{
				return media;
			}
		}

		return nullptr;
	}
}  // namespace

class RtcWhepAnswerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		// SDP parsing needs the patterns compiled, as `main()` does
		ASSERT_TRUE(SDPRegexPattern::GetInstance()->Compile());

		app	   = std::make_shared<RtcApplication>(nullptr, TestApplicationInfo::GetInvalidApplication(), nullptr, nullptr);
		stream = RtcStream::Create(app, info::Stream(*app, StreamSourceType::Ovt), 0);

		auto video = std::make_shared<MediaTrack>();
		video->SetId(1);
		video->SetMediaType(cmn::MediaType::Video);
		video->SetCodecId(cmn::MediaCodecId::Vp8);
		video->SetVariantName("video");
		video->SetTimeBase(1, 90000);
		ASSERT_TRUE(stream->AddTrack(video));

		auto audio = std::make_shared<MediaTrack>();
		audio->SetId(2);
		audio->SetMediaType(cmn::MediaType::Audio);
		audio->SetCodecId(cmn::MediaCodecId::Opus);
		audio->SetVariantName("audio");
		audio->SetTimeBase(1, 48000);
		audio->SetSampleRate(48000);
		audio->SetChannelLayout(cmn::AudioChannel::Layout::LayoutStereo);
		ASSERT_TRUE(stream->AddTrack(audio));

		ASSERT_TRUE(stream->EnterStart());
		ASSERT_NE(stream->GetSessionDescription(""), nullptr);
	}

	void TearDown() override
	{
		stream->EnterStop(pub::Stream::StopCause::ApplicationStopped);
	}

	std::shared_ptr<const RtcNegotiation> Answer(const ov::String &offer_text)
	{
		return stream->NegotiateWhepAnswer(stream->GetSessionDescription(""), ParseOffer(offer_text), "srvufrag", {});
	}

	std::shared_ptr<RtcApplication> app;
	std::shared_ptr<RtcStream> stream;
};

TEST_F(RtcWhepAnswerTest, AnswersInThePlayersNumbering)
{
	auto negotiation = Answer(kBrowserOffer);
	ASSERT_NE(negotiation, nullptr);
	auto answer = negotiation->answer_sdp;

	// The offer's m-line order and mids are kept
	ASSERT_EQ(answer->GetMediaList().size(), 2u);
	EXPECT_EQ(answer->GetMediaList()[0]->GetMediaType(), MediaDescription::MediaType::Audio);
	EXPECT_EQ(answer->GetMediaList()[0]->GetMid().value_or(""), "0");
	EXPECT_EQ(answer->GetMediaList()[1]->GetMid().value_or(""), "1");

	auto audio = FindMedia(answer, MediaDescription::MediaType::Audio);
	auto video = FindMedia(answer, MediaDescription::MediaType::Video);
	ASSERT_NE(audio, nullptr);
	ASSERT_NE(video, nullptr);

	// VP8 is the only codec the stream has, though the player prefers AV1
	EXPECT_EQ(video->GetFirstPayload()->GetId(), 96);
	EXPECT_EQ(audio->GetFirstPayload()->GetId(), 111);
	EXPECT_EQ(video->GetDirection(), MediaDescription::Direction::SendOnly);
	EXPECT_EQ(video->GetSetup(), MediaDescription::SetupType::Passive);

	const auto opus_pt = static_cast<uint8_t>(FixedRtcPayloadType::OPUS_PAYLOAD_TYPE);
	const auto vp8_pt  = static_cast<uint8_t>(FixedRtcPayloadType::VP8_PAYLOAD_TYPE);
	EXPECT_EQ(negotiation->audio_payload_type, opus_pt);
	EXPECT_EQ(negotiation->video_payload_type, vp8_pt);
	EXPECT_EQ(negotiation->payload_type_map.at(opus_pt), 111);
	EXPECT_EQ(negotiation->payload_type_map.at(vp8_pt), 96);

	// The stream's ids are renumbered to the player's, and framemarking, which the player did not offer, is dropped
	EXPECT_EQ(negotiation->video_extension_id_map.count(RTP_HEADER_EXTENSION_FRAMEMARKING_ID), 0u);
	EXPECT_EQ(negotiation->video_extension_id_map.at(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID), 3);
	EXPECT_EQ(negotiation->video_extension_id_map.at(RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID), 2);
	EXPECT_EQ(negotiation->audio_extension_id_map.at(RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID), 2);
	EXPECT_TRUE(negotiation->video_transport_cc_enabled);

	// RED/ULPFEC is never answered
	EXPECT_EQ(audio->GetPayload(63), nullptr);
	EXPECT_EQ(answer->GetIceUfrag(), "srvufrag");
}

TEST_F(RtcWhepAnswerTest, RejectsAMediaWithNoCommonCodec)
{
	// Video offers AV1 only, which the stream does not have
	auto negotiation = Answer(OfferWithoutVp8());
	ASSERT_NE(negotiation, nullptr);
	auto answer = negotiation->answer_sdp;
	ASSERT_EQ(answer->GetMediaList().size(), 2u);

	auto video = FindMedia(answer, MediaDescription::MediaType::Video);
	ASSERT_NE(video, nullptr);
	EXPECT_EQ(video->GetPort(), 0);
	EXPECT_EQ(negotiation->video_payload_type, 0);
	EXPECT_NE(negotiation->audio_payload_type, 0);

	// A rejected m-line is left out of BUNDLE
	EXPECT_NE(answer->ToString().IndexOf("a=group:BUNDLE 0\r\n"), -1);
}

// An m-line without a direction attribute is sendrecv (RFC 3264), so the player can receive
TEST_F(RtcWhepAnswerTest, AnswersAnOfferWithoutDirectionAttributes)
{
	auto negotiation = Answer(OfferWithoutDirections());
	ASSERT_NE(negotiation, nullptr);
	EXPECT_NE(negotiation->video_payload_type, 0);
	EXPECT_NE(negotiation->audio_payload_type, 0);
}

TEST_F(RtcWhepAnswerTest, FailsWhenNothingCanBeSent)
{
	// Video has no common codec and audio is not receivable
	auto offer = OfferWithoutVp8().Replace("a=recvonly", "a=sendonly");

	EXPECT_EQ(Answer(offer), nullptr);
}
