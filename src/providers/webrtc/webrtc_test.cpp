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


#include <condition_variable>
#include <mutex>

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
			{
				std::lock_guard<std::mutex> lock(_mutex);
				_packets.push_back(packet);
			}
			_cv.notify_all();
			return true;
		}

		std::vector<std::shared_ptr<MediaPacket>> Snapshot() const
		{
			std::lock_guard<std::mutex> lock(_mutex);
			return _packets;
		}

		bool Empty() const
		{
			std::lock_guard<std::mutex> lock(_mutex);
			return _packets.empty();
		}

		std::vector<std::shared_ptr<MediaPacket>> WaitForCount(size_t expected_count,
															   std::chrono::milliseconds timeout) const
		{
			std::unique_lock<std::mutex> lock(_mutex);
			_cv.wait_for(lock, timeout, [&] { return _packets.size() >= expected_count; });
			return _packets;
		}

	private:
		mutable std::mutex _mutex;
		mutable std::condition_variable _cv;
		std::vector<std::shared_ptr<MediaPacket>> _packets;
	};
	class TestWebRTCApp : public pvd::Application
	{
	public:
		TestWebRTCApp()
			: pvd::Application(nullptr, TestWebRTCAppInfo::GetInvalidApplication())
		{
		}
	};

	class TestCtsExtension : public RtpHeaderExtension
	{
	public:
		TestCtsExtension(uint8_t id, int32_t cts_ms)
			: RtpHeaderExtension(id),
			  _cts_ms(cts_ms)
		{
			UpdateData();
		}

	protected:
		bool SetData(const std::shared_ptr<ov::Data> &) override
		{
			return true;
		}

		std::shared_ptr<ov::Data> GetData(HeaderType) override
		{
			uint32_t raw = static_cast<uint32_t>(_cts_ms) & 0xFFFFFFu;
			uint8_t buf[3] = {
				static_cast<uint8_t>((raw >> 16) & 0xFFu),
				static_cast<uint8_t>((raw >> 8) & 0xFFu),
				static_cast<uint8_t>(raw & 0xFFu)};
			return std::make_shared<ov::Data>(buf, sizeof(buf));
		}

	private:
		int32_t _cts_ms = 0;
	};

	std::shared_ptr<SessionDescription> BuildTestSdp(SessionDescription::SdpType type,
													 const ov::String &fingerprint,
													 MediaDescription::Direction dir,
													 bool with_ssrc,
													 bool with_cts_ext = false)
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
		if (with_cts_ext)
		{
			video->AddExtmap(5, "uri:ietf:rtc:rtp-hdrext:video:CompositionTime");
		}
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
	EXPECT_TRUE(router->Empty());

	// First SR (video at NTP t = 3991334000.000s -> rtp_ts = 100000): still waiting for audio SR.
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);
	EXPECT_TRUE(router->Empty());

	// Second SR (audio at NTP t = 3991334000.040s -> rtp_ts = 50000): both SRs present -> immediate flush!
	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(kLsw40Ms);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

	auto packets = router->Snapshot();
	ASSERT_EQ(packets.size(), 3u);
	// Arrival order preserved: audio[0], video[0] (IDR keyframe!), audio[1]
	EXPECT_EQ(packets[0]->GetMediaType(), cmn::MediaType::Audio);
	EXPECT_EQ(packets[1]->GetMediaType(), cmn::MediaType::Video);
	EXPECT_EQ(packets[2]->GetMediaType(), cmn::MediaType::Audio);

	// Earliest track (video at +0ms) anchors PTS = 0; audio[0] (+40ms) = 1920 samples; audio[1] (+60ms) = 2880 samples!
	EXPECT_EQ(packets[1]->GetPts(), 0);
	EXPECT_EQ(packets[1]->GetDts(), 0);
	EXPECT_GT(packets[1]->GetDataLength(), 16u);  // SPS/PPS + IDR preserved!
	EXPECT_NEAR(packets[0]->GetPts(), 1920, 2);
	EXPECT_NEAR(packets[2]->GetPts(), 2880, 2);

	stream->Stop();
}


TEST(WebRTCStreamRtcpSrStartup, WaitsForBothTracksWhenSrsArriveBeforeMedia)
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
	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_sr_first", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);

	// Both SRs arrive BEFORE any RTP media frame!
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);

	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(kLsw40Ms);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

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
	auto make_h264_idr = [](uint16_t seq, uint32_t ts) {
		const uint8_t stap_a[] = {
			0x78,
			0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,
			0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,
			0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0};
		auto p = std::make_shared<RtpPacket>();
		p->SetPayloadType(108);
		p->SetSequenceNumber(seq);
		p->SetTimestamp(ts);
		p->SetSsrc(111111);
		p->SetMarker(true);
		p->SetPayload(stap_a, sizeof(stap_a));
		return p;
	};

	// Audio (+40ms) arrives first; must wait briefly for video (+0ms) before picking origin.
	stream->OnRtpFrameReceived({make_opus(1, 50000)});
	EXPECT_TRUE(router->Empty());

	// Video (+0ms) arrives -> both tracks present -> common origin (0ms) fixed once, no discontinuity!
	stream->OnRtpFrameReceived({make_h264_idr(10, 100000)});
	stream->OnRtpFrameReceived({make_opus(2, 50960)});

	auto packets = router->Snapshot();
	ASSERT_EQ(packets.size(), 3u);
	EXPECT_NEAR(packets[0]->GetPts(), 1920, 2);
	EXPECT_EQ(packets[1]->GetPts(), 0);
	EXPECT_NEAR(packets[2]->GetPts() - packets[0]->GetPts(), 960, 1);

	stream->Stop();
}

TEST(WebRTCStreamRtcpSrStartup, IncludesCompositionTimeDtsInStartupOrigin)
{
	auto local_cert = std::make_shared<Certificate>();
	ASSERT_EQ(local_cert->Generate(), nullptr);
	auto peer_cert = std::make_shared<Certificate>();
	ASSERT_EQ(peer_cert->Generate(), nullptr);

	auto offer_sdp = BuildTestSdp(SessionDescription::SdpType::Offer,
								  peer_cert->GetFingerprint("sha-256"),
								  MediaDescription::Direction::SendOnly,
								  /*with_ssrc=*/true,
								  /*with_cts_ext=*/true);
	auto answer_sdp = BuildTestSdp(SessionDescription::SdpType::Answer,
								   local_cert->GetFingerprint("sha-256"),
								   MediaDescription::Direction::RecvOnly,
								   /*with_ssrc=*/false,
								   /*with_cts_ext=*/true);

	auto router = std::make_shared<RecordingMediaRouterApp>();
	auto app = std::make_shared<TestWebRTCApp>();
	app->SetMediaRouterApplication(router);

	RtcpSrWebrtcConfig config;
	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_cts", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);

	// Video frame 0 has PTS = +40ms and CTS = +40ms (so DTS = 0ms); audio packet 0 has PTS = +40ms.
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
	auto make_h264_idr_with_cts = [](uint16_t seq, uint32_t ts, int32_t cts_ms) {
		const uint8_t stap_a[] = {
			0x78,
			0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,
			0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,
			0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0};
		auto src = std::make_shared<RtpPacket>();
		src->SetPayloadType(108);
		src->SetSequenceNumber(seq);
		src->SetTimestamp(ts);
		src->SetSsrc(111111);
		src->SetMarker(true);
		RtpHeaderExtensions extensions;
		extensions.AddExtention(std::make_shared<TestCtsExtension>(5, cts_ms));
		src->SetExtensions(extensions);
		src->SetPayload(stap_a, sizeof(stap_a));
		return std::make_shared<RtpPacket>(src->GetData());
	};

	stream->OnRtpFrameReceived({make_opus(1, 50000)});
	stream->OnRtpFrameReceived({make_h264_idr_with_cts(10, 103600, /*cts_ms=*/40)});

	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	// Video SR: rtp_ts 100000 == NTP kNtpSec.000s (so video frame 0 at 103600 has PTS=+40ms, DTS=0ms)
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);

	// Audio SR: rtp_ts 50000 == NTP kNtpSec.040s (so audio packet 0 at 50000 has PTS=+40ms)
	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(kLsw40Ms);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

	auto packets = router->Snapshot();
	ASSERT_EQ(packets.size(), 2u);
	EXPECT_EQ(packets[0]->GetMediaType(), cmn::MediaType::Audio);
	EXPECT_NEAR(packets[0]->GetPts(), 1920, 2);  // +40ms
	EXPECT_EQ(packets[1]->GetMediaType(), cmn::MediaType::Video);
	EXPECT_NEAR(packets[1]->GetPts(), 3600, 2);  // +40ms (aligned with audio!)
	EXPECT_GE(packets[1]->GetDts(), 0);
	EXPECT_NEAR(packets[1]->GetDts(), 0, 2);     // DTS = 0ms (non-negative!)

	stream->Stop();
}


TEST(WebRTCStreamRtcpSrStartup, DeadlineTimerDrainsStaticKeyframeWithoutFurtherPackets)
{
	auto local_cert = std::make_shared<Certificate>();
	ASSERT_EQ(local_cert->Generate(), nullptr);
	auto peer_cert = std::make_shared<Certificate>();
	ASSERT_EQ(peer_cert->Generate(), nullptr);

	auto make_h264_idr = [](uint16_t seq, uint32_t ts) {
		const uint8_t stap_a[] = {
			0x78,
			0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,
			0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,
			0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0};
		auto p = std::make_shared<RtpPacket>();
		p->SetPayloadType(108);
		p->SetSequenceNumber(seq);
		p->SetTimestamp(ts);
		p->SetSsrc(111111);
		p->SetMarker(true);
		p->SetPayload(stap_a, sizeof(stap_a));
		return p;
	};

	// Case 1: Both SRs arrive and 1 static video IDR keyframe arrives, while negotiated audio is silent (0 packets).
	{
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
		auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_static_align", nullptr,
												answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
		ASSERT_NE(stream, nullptr);
		stream->SetApplication(app);
		stream->SetPreSrTimeouts(/*track_align_wait_ms=*/30, /*sr_wait_timeout_ms=*/3000, /*timer_poll_ms=*/10);

		constexpr uint32_t kNtpSec = 3991334000u;
		auto sr_video = std::make_shared<SenderReport>();
		sr_video->SetSenderSsrc(111111);
		sr_video->SetMsw(kNtpSec);
		sr_video->SetLsw(0u);
		sr_video->SetTimestamp(100000u);
		stream->OnRtcpReceived(sr_video);

		auto sr_audio = std::make_shared<SenderReport>();
		sr_audio->SetSenderSsrc(222222);
		sr_audio->SetMsw(kNtpSec);
		sr_audio->SetLsw(0u);
		sr_audio->SetTimestamp(50000u);
		stream->OnRtcpReceived(sr_audio);

		stream->OnRtpFrameReceived({make_h264_idr(1, 100000)});
		EXPECT_TRUE(router->Empty());

		// No more RTP or RTCP packets arrive; deadline timer must drain the buffered keyframe automatically.
		auto packets = router->WaitForCount(1u, std::chrono::milliseconds(500));
		ASSERT_EQ(packets.size(), 1u);
		EXPECT_EQ(packets[0]->GetMediaType(), cmn::MediaType::Video);
		EXPECT_EQ(packets[0]->GetPts(), 0);

		stream->Stop();
	}

	// Case 2: 1 static video IDR keyframe arrives and NO RTCP SRs ever arrive; timer drains on no-SR fallback.
	{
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
		auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_no_sr_timer", nullptr,
												answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
		ASSERT_NE(stream, nullptr);
		stream->SetApplication(app);
		stream->SetPreSrTimeouts(/*track_align_wait_ms=*/30, /*sr_wait_timeout_ms=*/40, /*timer_poll_ms=*/10);

		stream->OnRtpFrameReceived({make_h264_idr(1, 100000)});
		EXPECT_TRUE(router->Empty());

		auto packets = router->WaitForCount(1u, std::chrono::milliseconds(500));
		ASSERT_EQ(packets.size(), 1u);
		EXPECT_EQ(packets[0]->GetMediaType(), cmn::MediaType::Video);
		EXPECT_EQ(packets[0]->GetPts(), 0);

		stream->Stop();
	}
}


TEST(WebRTCStreamRtcpSrStartup, ReordersCtsBFramesBeforeSrSlewWithoutDroppingFrames)
{
	auto local_cert = std::make_shared<Certificate>();
	ASSERT_EQ(local_cert->Generate(), nullptr);
	auto peer_cert = std::make_shared<Certificate>();
	ASSERT_EQ(peer_cert->Generate(), nullptr);

	auto offer_sdp = BuildTestSdp(SessionDescription::SdpType::Offer,
								  peer_cert->GetFingerprint("sha-256"),
								  MediaDescription::Direction::SendOnly,
								  /*with_ssrc=*/true,
								  /*with_cts_ext=*/true);
	auto answer_sdp = BuildTestSdp(SessionDescription::SdpType::Answer,
								   local_cert->GetFingerprint("sha-256"),
								   MediaDescription::Direction::RecvOnly,
								   /*with_ssrc=*/false,
								   /*with_cts_ext=*/true);

	auto router = std::make_shared<RecordingMediaRouterApp>();
	auto app = std::make_shared<TestWebRTCApp>();
	app->SetMediaRouterApplication(router);

	RtcpSrWebrtcConfig config;
	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_cts_reorder", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);

	constexpr uint32_t kNtpSec = 3991334000u;
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);

	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(0u);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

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
	auto make_h264_with_cts = [](uint16_t seq, uint32_t ts, int32_t cts_ms, const uint8_t *payload, size_t len) {
		auto src = std::make_shared<RtpPacket>();
		src->SetPayloadType(108);
		src->SetSequenceNumber(seq);
		src->SetTimestamp(ts);
		src->SetSsrc(111111);
		src->SetMarker(true);
		RtpHeaderExtensions extensions;
		extensions.AddExtention(std::make_shared<TestCtsExtension>(5, cts_ms));
		src->SetExtensions(extensions);
		src->SetPayload(payload, len);
		return std::make_shared<RtpPacket>(src->GetData());
	};

	const uint8_t idr_stap_a[] = {
		0x78,
		0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,
		0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,
		0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0};
	// Single-NALU B-slice (first_mb=0 -> '1', slice_type=1=B -> '010' => 0xA0) and P-slice (slice_type=0=P -> '1' => 0xC0).
	const uint8_t b_nalu[] = {0x01, 0xA0, 0x00, 0x00};
	const uint8_t p_nalu[] = {0x41, 0xC0, 0x00, 0x00};

	// I0: PTS=60ms (105400), CTS=60ms -> raw DTS = 100000 (0ms).
	stream->OnRtpFrameReceived({make_opus(1, 50000)});
	stream->OnRtpFrameReceived({make_h264_with_cts(10, 105400, 60, idr_stap_a, sizeof(idr_stap_a))});
	ASSERT_EQ(router->Snapshot().size(), 2u);

	// Backward SR shift (-45ms: +100ms RTP vs +55ms NTP).
	constexpr uint32_t kLsw55Ms = static_cast<uint32_t>((55ULL << 32) / 1000ULL);
	auto sr_video_2 = std::make_shared<SenderReport>();
	sr_video_2->SetSenderSsrc(111111);
	sr_video_2->SetMsw(kNtpSec);
	sr_video_2->SetLsw(kLsw55Ms);
	sr_video_2->SetTimestamp(109000u);
	stream->OnRtcpReceived(sr_video_2);

	// B1 (raw DTS=60ms), B2 (raw DTS=90ms), then P3 (raw DTS=30ms) flushes all 3 in decode order.
	stream->OnRtpFrameReceived({make_h264_with_cts(11, 108100, 30, b_nalu, sizeof(b_nalu))});
	stream->OnRtpFrameReceived({make_h264_with_cts(12, 110800, 30, b_nalu, sizeof(b_nalu))});
	EXPECT_EQ(router->Snapshot().size(), 2u);  // B-frames held until non-B slice arrives

	stream->OnRtpFrameReceived({make_h264_with_cts(13, 113500, 120, p_nalu, sizeof(p_nalu))});

	auto packets = router->Snapshot();
	ASSERT_EQ(packets.size(), 5u);
	// Packets 1..4 are I0, P3, B1, B2 in strictly increasing decode order!
	EXPECT_EQ(packets[1]->GetDts(), 0);
	EXPECT_LT(packets[1]->GetDts(), packets[2]->GetDts());
	EXPECT_LT(packets[2]->GetDts(), packets[3]->GetDts());
	EXPECT_LT(packets[3]->GetDts(), packets[4]->GetDts());
	EXPECT_NEAR(packets[2]->GetDts(), 1350, 2);
	EXPECT_NEAR(packets[3]->GetDts(), 2700, 2);
	EXPECT_NEAR(packets[4]->GetDts(), 4050, 2);

	// Multi-insertion descending raw DTS sequence after another backward SR shift (-15ms more):
	// B3 (raw DTS = 109440), B4 (raw DTS = 108270), P5 (raw DTS = 108180) must reorder
	// into {108180, 108270, 109440} before SR slewing with strictly increasing DTS.
	constexpr uint32_t kLsw140Ms = static_cast<uint32_t>((140ULL << 32) / 1000ULL);
	auto sr_video_3 = std::make_shared<SenderReport>();
	sr_video_3->SetSenderSsrc(111111);
	sr_video_3->SetMsw(kNtpSec);
	sr_video_3->SetLsw(kLsw140Ms);
	sr_video_3->SetTimestamp(118000u);
	stream->OnRtcpReceived(sr_video_3);

	stream->OnRtpFrameReceived({make_h264_with_cts(14, 109440, 0, b_nalu, sizeof(b_nalu))});
	stream->OnRtpFrameReceived({make_h264_with_cts(15, 109530, 14, b_nalu, sizeof(b_nalu))});
	stream->OnRtpFrameReceived({make_h264_with_cts(16, 109620, 16, p_nalu, sizeof(p_nalu))});

	packets = router->Snapshot();
	ASSERT_EQ(packets.size(), 8u);
	EXPECT_LT(packets[4]->GetDts(), packets[5]->GetDts());
	EXPECT_LT(packets[5]->GetDts(), packets[6]->GetDts());
	EXPECT_LT(packets[6]->GetDts(), packets[7]->GetDts());

	stream->Stop();
}


TEST(WebRTCStreamRtcpSrStartup, DisabledRtcpBasedTimestampEmitsStartupFramesImmediatelyInDeltaMode)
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

	struct NoRtcpSrWebrtcConfig : public cfg::vhost::app::pvd::WebrtcProvider
	{
		NoRtcpSrWebrtcConfig()
		{
			_rtcp_based_timestamp = false;
			_fir_interval = 0;
		}
	};
	NoRtcpSrWebrtcConfig default_config;
	ASSERT_FALSE(default_config.GetRtcpBasedTimestamp());

	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_rtcp_disabled", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, default_config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);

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
	auto make_h264_idr = [](uint16_t seq, uint32_t ts) {
		const uint8_t stap_a[] = {
			0x78,
			0x00, 0x09, 0x67, 0x42, 0xE0, 0x1F, 0xDA, 0x05, 0x82, 0x59, 0x00,
			0x00, 0x04, 0x68, 0xCE, 0x3C, 0x80,
			0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0};
		auto p = std::make_shared<RtpPacket>();
		p->SetPayloadType(108);
		p->SetSequenceNumber(seq);
		p->SetTimestamp(ts);
		p->SetSsrc(111111);
		p->SetMarker(true);
		p->SetPayload(stap_a, sizeof(stap_a));
		return p;
	};

	// Startup frames before any RTCP SR must be emitted immediately (not buffered or dropped).
	stream->OnRtpFrameReceived({make_h264_idr(1, 100000)});
	stream->OnRtpFrameReceived({make_opus(1, 50000)});

	auto startup_packets = router->Snapshot();
	ASSERT_EQ(startup_packets.size(), 2u);
	EXPECT_EQ(startup_packets[0]->GetMediaType(), cmn::MediaType::Video);
	EXPECT_EQ(startup_packets[0]->GetPts(), 0);
	EXPECT_EQ(startup_packets[1]->GetMediaType(), cmn::MediaType::Audio);
	EXPECT_EQ(startup_packets[1]->GetPts(), 0);

	// Subsequent RTCP SRs with a +40ms audio offset must NOT switch the stream out of SINGLE_DELTA.
	constexpr uint32_t kNtpSec = 3991334000u;
	constexpr uint32_t kLsw40Ms = static_cast<uint32_t>((40ULL << 32) / 1000ULL);
	auto sr_video = std::make_shared<SenderReport>();
	sr_video->SetSenderSsrc(111111);
	sr_video->SetMsw(kNtpSec);
	sr_video->SetLsw(0u);
	sr_video->SetTimestamp(100000u);
	stream->OnRtcpReceived(sr_video);

	auto sr_audio = std::make_shared<SenderReport>();
	sr_audio->SetSenderSsrc(222222);
	sr_audio->SetMsw(kNtpSec);
	sr_audio->SetLsw(kLsw40Ms);
	sr_audio->SetTimestamp(50000u);
	stream->OnRtcpReceived(sr_audio);

	stream->OnRtpFrameReceived({make_opus(2, 50960)});
	auto all_packets = router->Snapshot();
	ASSERT_EQ(all_packets.size(), 3u);
	EXPECT_EQ(all_packets[2]->GetPts(), 960);

	stream->Stop();
}


TEST(WebRTCStreamRtcpSrStartup, BoundedTimerDrainYieldsBetweenChunksAndDeliversAllFramesInOrder)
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
	auto stream = pvd::WebRTCStream::Create(StreamSourceType::WebRTC, "whip_chunked_timer", nullptr,
											answer_sdp, offer_sdp, local_cert, nullptr, 1, nullptr, config);
	ASSERT_NE(stream, nullptr);
	stream->SetApplication(app);
	stream->SetPreSrTimeouts(/*track_align_wait_ms=*/20, /*sr_wait_timeout_ms=*/30, /*timer_poll_ms=*/5);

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

	// Queue 75 packets (> 2 * 32-frame timer chunks) with no SRs so the PreSR
	// timer drains across 3 bounded ticks without starving the shared queue.
	constexpr size_t kFrameCount = 75;
	for (size_t i = 0; i < kFrameCount; ++i)
	{
		stream->OnRtpFrameReceived({make_opus(static_cast<uint16_t>(1 + i), static_cast<uint32_t>(50000 + i * 960))});
	}
	EXPECT_TRUE(router->Empty());

	auto packets = router->WaitForCount(kFrameCount, std::chrono::milliseconds(1000));
	ASSERT_EQ(packets.size(), kFrameCount);
	for (size_t i = 0; i < kFrameCount; ++i)
	{
		EXPECT_EQ(packets[i]->GetPts(), static_cast<int64_t>(i * 960));
	}

	stream->Stop();
}
