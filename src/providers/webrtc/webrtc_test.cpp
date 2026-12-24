#include <gtest/gtest.h>

#include "webrtc_application.h"

using pvd::WebRTCApplication;

TEST(WebRTCStartBitrateHint, AppendsToExistingFmtp)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("packetization-mode=1;profile-level-id=42e01f", 1000);
	EXPECT_STREQ(fmtp.CStr(), "packetization-mode=1;profile-level-id=42e01f;x-google-start-bitrate=1000");
}

TEST(WebRTCStartBitrateHint, EmptyFmtpCarriesOnlyTheHint)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("", 1000);
	EXPECT_STREQ(fmtp.CStr(), "x-google-start-bitrate=1000");
}

TEST(WebRTCStartBitrateHint, ReplacesOfferedValue)
{
	auto fmtp = WebRTCApplication::ApplyStartBitrateHint("x-google-start-bitrate=300; packetization-mode=1", 1000);
	EXPECT_STREQ(fmtp.CStr(), "packetization-mode=1;x-google-start-bitrate=1000");
}


#include "base/info/application.h"
#include "base/mediarouter/mediarouter_application_interface.h"
#include "modules/rtp_rtcp/rtcp_info/sender_report.h"
#include "webrtc_stream.h"

namespace
{
	class TestWebRTCAppInfo : public info::Application
	{
	public:
		using info::Application::GetInvalidApplication;
	};

	struct RtcpSrWebrtcConfig : public cfg::vhost::app::pvd::WebrtcProvider
	{
		RtcpSrWebrtcConfig()
		{
			_rtcp_based_timestamp = true;
			_fir_interval = 0;
		}
	};

	class RecordingMediaRouterApp : public MediaRouteApplicationInterface
	{
	public:
		bool IsExistingInboundStream(ov::String) override { return false; }
		bool OnStreamCreated(const std::shared_ptr<MediaRouterApplicationConnector> &,
							 const std::shared_ptr<info::Stream> &) override
		{
			return true;
		}
		bool OnStreamDeleted(const std::shared_ptr<MediaRouterApplicationConnector> &,
							 const std::shared_ptr<info::Stream> &) override
		{
			return true;
		}
		bool OnStreamReadyCheckRequested(const std::shared_ptr<MediaRouterApplicationConnector> &,
										 const std::shared_ptr<info::Stream> &) override
		{
			return true;
		}
		bool OnPacketReceived(const std::shared_ptr<MediaRouterApplicationConnector> &,
							  const std::shared_ptr<info::Stream> &,
							  const std::shared_ptr<MediaPacket> &packet) override
		{
			packets.push_back(packet);
			return true;
		}

		std::vector<std::shared_ptr<MediaPacket>> packets;
	};
	class TestWebRTCApp : public pvd::Application
	{
	public:
		TestWebRTCApp()
			: pvd::Application(nullptr, TestWebRTCAppInfo::GetInvalidApplication())
		{
		}
	};

	std::shared_ptr<SessionDescription> BuildTestSdp(SessionDescription::SdpType type,
													 const ov::String &fingerprint,
													 MediaDescription::Direction dir,
													 bool with_ssrc)
	{
		auto sdp = std::make_shared<SessionDescription>(type);
		sdp->SetOrigin("Test", 1000, 2, "IN", 4, "127.0.0.1");
		sdp->SetTiming(0, 0);
		sdp->SetIceUfrag("testufrag");
		sdp->SetIcePwd("testpasswordtestpassword123456");
		sdp->SetFingerprint("sha-256", fingerprint);

		auto video = std::make_shared<MediaDescription>();
		video->SetMediaType(MediaDescription::MediaType::Video);
		video->SetConnection(4, "0.0.0.0");
		video->SetMid("video");
		video->SetSetup(type == SessionDescription::SdpType::Offer
							? MediaDescription::SetupType::ActPass
							: MediaDescription::SetupType::Passive);
		video->UseDtls(true);
		video->UseRtcpMux(true);
		video->SetDirection(dir);
		auto h264 = std::make_shared<PayloadAttr>();
		h264->SetRtpmap(108, "H264", 90000);
		h264->SetFmtp("packetization-mode=1;profile-level-id=42e01f");
		video->AddPayload(h264);
		if (with_ssrc)
		{
			video->SetSsrc(111111);
			video->SetCname("test-cname");
		}
		video->Update();
		sdp->AddMedia(video);

		auto audio = std::make_shared<MediaDescription>();
		audio->SetMediaType(MediaDescription::MediaType::Audio);
		audio->SetConnection(4, "0.0.0.0");
		audio->SetMid("audio");
		audio->SetSetup(type == SessionDescription::SdpType::Offer
							? MediaDescription::SetupType::ActPass
							: MediaDescription::SetupType::Passive);
		audio->UseDtls(true);
		audio->UseRtcpMux(true);
		audio->SetDirection(dir);
		auto opus = std::make_shared<PayloadAttr>();
		opus->SetRtpmap(111, "OPUS", 48000, "2");
		audio->AddPayload(opus);
		if (with_ssrc)
		{
			audio->SetSsrc(222222);
			audio->SetCname("test-cname");
		}
		audio->Update();
		sdp->AddMedia(audio);

		sdp->Update();
		return sdp;
	}
}  // namespace

TEST(WebRTCStreamRtcpSrStartup, BuffersPreSrKeyframeAndAudioThenFlushesInNtpSync)
{
	auto local_cert = std::make_shared<Certificate>();
	ASSERT_EQ(local_cert->Generate(), nullptr);
	auto peer_cert = std::make_shared<Certificate>();
	ASSERT_EQ(peer_cert->Generate(), nullptr);

	auto offer_sdp = BuildTestSdp(SessionDescription::SdpType::Offer,
								  peer_cert->GetFingerprint("sha-256"),
								  MediaDescription::Direction::SendOnly,
								  /*with_ssrc=*/true);
	auto answer_sdp = BuildTestSdp(SessionDescription::SdpType::Answer,
								   local_cert->GetFingerprint("sha-256"),
								   MediaDescription::Direction::RecvOnly,
								   /*with_ssrc=*/false);

	auto router = std::make_shared<RecordingMediaRouterApp>();
	auto app = std::make_shared<TestWebRTCApp>();
	app->SetMediaRouterApplication(router);

	RtcpSrWebrtcConfig config;
	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_test", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);

	// 1. Audio packet 0 arrives first (captured at NTP +40ms), BEFORE any RTCP SR!
	auto make_opus = [](uint16_t seq, uint32_t ts) {
		auto p = std::make_shared<RtpPacket>();
		p->SetPayloadType(111);
		p->SetSequenceNumber(seq);
		p->SetTimestamp(ts);
		p->SetSsrc(222222);
		p->SetMarker(true);
		const uint8_t opus[] = {0x78, 0x11, 0x22, 0x33};
		p->SetPayload(opus, sizeof(opus));
		return p;
	};

	// 2. Video STAP-A (SPS+PPS) + IDR keyframe arrives second (captured at NTP +0ms), BEFORE any RTCP SR!
	auto make_h264_idr = [](uint16_t seq, uint32_t ts) {
		// RFC 6184 STAP-A (type 24 = 0x78) carrying minimal SPS (type 7) + PPS (type 8) + IDR (type 5)
		const uint8_t stap_a[] = {
			0x78,
			0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,  // SPS
			0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,                                // PPS
			0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0                           // IDR slice
		};
		auto p = std::make_shared<RtpPacket>();
		p->SetPayloadType(108);
		p->SetSequenceNumber(seq);
		p->SetTimestamp(ts);
		p->SetSsrc(111111);
		p->SetMarker(true);
		p->SetPayload(stap_a, sizeof(stap_a));
		return p;
	};

	stream->OnRtpFrameReceived({make_opus(1, 50000)});
	stream->OnRtpFrameReceived({make_h264_idr(10, 100000)});
	stream->OnRtpFrameReceived({make_opus(2, 50960)});

	// Still waiting for both RTCP SRs -> buffered, nothing dropped or emitted yet.
	EXPECT_TRUE(router->packets.empty());

	// First SR (video at NTP t = 3991334000.000s -> rtp_ts = 100000): still waiting for audio SR.
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);
	EXPECT_TRUE(router->packets.empty());

	// Second SR (audio at NTP t = 3991334000.040s -> rtp_ts = 50000): both SRs present -> immediate flush!
	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(kLsw40Ms);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

	ASSERT_EQ(router->packets.size(), 3u);
	// Arrival order preserved: audio[0], video[0] (IDR keyframe!), audio[1]
	EXPECT_EQ(router->packets[0]->GetMediaType(), cmn::MediaType::Audio);
	EXPECT_EQ(router->packets[1]->GetMediaType(), cmn::MediaType::Video);
	EXPECT_EQ(router->packets[2]->GetMediaType(), cmn::MediaType::Audio);

	// Earliest track (video at +0ms) anchors PTS = 0; audio[0] (+40ms) = 1920 samples; audio[1] (+60ms) = 2880 samples!
	EXPECT_EQ(router->packets[1]->GetPts(), 0);
	EXPECT_EQ(router->packets[1]->GetDts(), 0);
	EXPECT_GT(router->packets[1]->GetDataLength(), 16u);  // SPS/PPS + IDR preserved!
	EXPECT_NEAR(router->packets[0]->GetPts(), 1920, 2);
	EXPECT_NEAR(router->packets[2]->GetPts(), 2880, 2);

	stream->Stop();
}
