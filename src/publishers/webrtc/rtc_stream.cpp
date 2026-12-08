//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#include "rtc_stream.h"

#include <base/info/media_extradata.h>
#include <modules/bitstream/h264/h264_decoder_configuration_record.h>
#include <modules/bitstream/nalu/nal_stream_converter.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_abs_send_time.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_framemarking.h>
#include <modules/rtp_rtcp/rtp_header_extension/rtp_header_extension_playout_delay.h>

#include "rtc_application.h"
#include "rtc_common_types.h"
#include "rtc_private.h"
#include "rtc_session.h"

using namespace cmn;

// Internal jitter-buffer bounds. The user-facing config is just
// <JitterBuffer>true</JitterBuffer>; the operating point inside these bounds
// is derived from observed jitter (see AdaptiveDelayController).
static constexpr int kPacerMinMs = 20;
static constexpr int kPacerMaxMs = 500;

/***************************
 SDP Sample
****************************
v=0
o=OvenMediaEngine 100 2 IN IP4 127.0.0.1
s=-
t=0 0
a=group:BUNDLE ifUNok 8TKNaB
a=group:LS ifUNok 8TKNaB
a=msid-semantic:WMS a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ
a=fingerprint:sha-256 68:BD:A0:DE:31:67:01:AD:14:7F:92:7A:81:3F:01:5E:47:A0:82:72:84:E0:71:38:EF:87:2D:04:7C:0E:5D:61
a=ice-options:trickle
a=ice-ufrag:W3x6EQ
a=ice-pwd:4q1k7P8gwrDoBmbxiNQSH0aUOyCJlT5u
m=video 9 UDP/TLS/RTP/SAVPF 98 99 120 121 122
c=IN IP4 0.0.0.0
a=sendonly
a=mid:ifUNok
a=setup:actpass
a=rtcp-mux
a=msid:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ aSo7tDegF8TYyC6U2NR9qM5vm1dQrGjZBuVL
a=extmap:1 urn:ietf:params:rtp-hdrext:framemarking
a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
a=rtpmap:98 H264/90000
a=fmtp:98 packetization-mode=1;profile-level-id=42e01f;level-asymmetry-allowed=1
a=rtcp-fb:98 transport-cc
a=rtcp-fb:98 nack
a=rtpmap:99 rtx/90000
a=fmtp:99 apt=98
a=rtpmap:120 red/90000
a=rtpmap:121 rtx/90000
a=fmtp:121 apt=120
a=rtpmap:122 ulpfec/90000
a=ssrc-group:FID 649759348 536933936
a=ssrc:649759348 cname:YQ5Ss9POwjA6ypoJ
a=ssrc:649759348 msid:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ aSo7tDegF8TYyC6U2NR9qM5vm1dQrGjZBuVL
a=ssrc:649759348 mslabel:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ
a=ssrc:649759348 label:aSo7tDegF8TYyC6U2NR9qM5vm1dQrGjZBuVL
a=ssrc:536933936 cname:YQ5Ss9POwjA6ypoJ
a=ssrc:536933936 msid:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ aSo7tDegF8TYyC6U2NR9qM5vm1dQrGjZBuVL
a=ssrc:536933936 mslabel:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ
a=ssrc:536933936 label:aSo7tDegF8TYyC6U2NR9qM5vm1dQrGjZBuVL
m=audio 9 UDP/TLS/RTP/SAVPF 110
c=IN IP4 0.0.0.0
a=sendonly
a=mid:8TKNaB
a=setup:actpass
a=rtcp-mux
a=msid:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ U59mpow1QKCqzIT80tekN4yDxsjM62vJbAVB
a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01
a=rtpmap:110 OPUS/48000/2
a=fmtp:110 sprop-stereo=1;stereo=1;minptime=10;useinbandfec=1
a=rtcp-fb:110 transport-cc
a=ssrc:1273183178 cname:YQ5Ss9POwjA6ypoJ
a=ssrc:1273183178 msid:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ U59mpow1QKCqzIT80tekN4yDxsjM62vJbAVB
a=ssrc:1273183178 mslabel:a6Dt3TF7zAXnsj0SECUobPQNRvhH2r5YqieJ
a=ssrc:1273183178 label:U59mpow1QKCqzIT80tekN4yDxsjM62vJbAVB
****************************/

std::shared_ptr<RtcStream> RtcStream::Create(const std::shared_ptr<pub::Application> application,
											 const info::Stream &info,
											 uint32_t worker_count)
{
	auto stream = std::make_shared<RtcStream>(application, info, worker_count);
	return stream;
}

RtcStream::RtcStream(const std::shared_ptr<pub::Application> application,
					 const info::Stream &info,
					 uint32_t worker_count)
	: Stream(application, info),
	  _worker_count(worker_count)
{
	_certificate	= application->GetSharedPtrAs<RtcApplication>()->GetCertificate();
}

RtcStream::~RtcStream()
{
	logtt("RtcStream(%d) has been terminated finally", GetId());
	Stop();
}

std::shared_ptr<const pub::Stream::DefaultPlaylistInfo> RtcStream::GetDefaultPlaylistInfo() const
{
	static auto info = std::make_shared<pub::Stream::DefaultPlaylistInfo>(
		"webrtc_default",
		"webrtc_default",
		"webrtc_default");

	return info;
}

bool RtcStream::Start()
{
	if (GetState() != State::CREATED)
	{
		return false;
	}

	if (!CreateStreamWorker(_worker_count))
	{
		return false;
	}

	auto webrtc_config	   = GetApplicationInfo().GetConfig().GetPublishers().GetWebrtcPublisher();

	_rtx_enabled	= webrtc_config.IsRtxEnabled();
	_ulpfec_enabled = webrtc_config.IsUlpfecEnalbed();

	auto playoutDelay  = webrtc_config.GetPlayoutDelay(&_playout_delay_enabled);
	_playout_delay_min = playoutDelay.GetMin();
	_playout_delay_max = playoutDelay.GetMax();

	_pacer_enabled = webrtc_config.IsJitterBufferEnabled();

	if (_pacer_enabled)
	{
		_pacer_scheduler = std::make_shared<ov::DelayQueue>("FramePacer");
		_pacer_scheduler->Start();

		_adaptive_delay_controller = std::make_shared<AdaptiveDelayController>(
			ov::String::FormatString("%s/%s", GetApplication()->GetVHostAppName().CStr(), GetName().CStr()),
			kPacerMinMs, kPacerMaxMs);
	}

	if (webrtc_config.GetBandwidthEstimationType() == RtcBWEType::TransportCc)
	{
		_transport_cc_enabled = true;
	}
	else if (webrtc_config.GetBandwidthEstimationType() == RtcBWEType::REMB)
	{
		_remb_enabled = true;
	}
	else if (webrtc_config.GetBandwidthEstimationType() == RtcBWEType::All)
	{
		// Auto means to enable both and use TransportCC if the remote supports it, otherwise use REMB.
		_transport_cc_enabled = true;
		_remb_enabled = true;
	}

	// MSID
	_msid										   = ov::Random::GenerateString(36);
	_cname										   = ov::Random::GenerateString(16);

	// SSRC
	_video_ssrc									   = ov::Random::GenerateUInt32();
	_video_rtx_ssrc								   = ov::Random::GenerateUInt32();
	_audio_ssrc									   = ov::Random::GenerateUInt32();

	std::shared_ptr<const MediaTrack> _first_video_track = nullptr;
	std::shared_ptr<const MediaTrack> _first_audio_track = nullptr;

	// Create Packetizer
	for (auto &[track_id, track] : GetTracks())
	{
		if (track->GetMediaType() != cmn::MediaType::Video && track->GetMediaType() != cmn::MediaType::Audio)
		{
			continue;
		}

		if (IsSupportedCodec(track->GetCodecId()) == false)
		{
			logti("RtcStream(%s/%s) - Ignore unsupported codec(%s)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), cmn::GetCodecIdString(track->GetCodecId()));
			continue;
		}

		// For default Playlist : the first tracks for each supported codec
		if (_first_video_track == nullptr && track->GetMediaType() == cmn::MediaType::Video)
		{
			_first_video_track = track;
		}
		else if (_first_audio_track == nullptr && track->GetMediaType() == cmn::MediaType::Audio)
		{
			_first_audio_track = track;
		}

		AddPacketizer(track);

		if (_rtx_enabled == true)
		{
			AddRtpHistory(track);
		}

		if (_pacer_enabled && _pacer_scheduler && _adaptive_delay_controller)
		{
			auto pacer = std::make_shared<FramePacer>(
				ov::String::FormatString("%s/%s", GetApplication()->GetVHostAppName().CStr(), GetName().CStr()),
				track->GetTimeBase().GetNum(),
				track->GetTimeBase().GetDen(),
				kPacerMinMs);

			std::weak_ptr<pub::Stream> stream_weak = pub::Stream::GetSharedPtrAs<pub::Stream>();
			bool is_video						   = (track->GetMediaType() == cmn::MediaType::Video);

			pacer->Init(_pacer_scheduler,
						[stream_weak, is_video](const std::shared_ptr<MediaPacket> &pkt) {
							auto stream = stream_weak.lock();
							if (!stream)
								return;
							auto rtc_stream = std::dynamic_pointer_cast<RtcStream>(stream);
							if (!rtc_stream)
								return;
							if (is_video)
								rtc_stream->PacketizeVideoFrame(pkt);
							else
								rtc_stream->PacketizeAudioFrame(pkt);
						});

			pacer->SetAdaptiveController(_adaptive_delay_controller);

			std::lock_guard<std::shared_mutex> lock(_pacers_lock);
			_pacers[track->GetId()] = pacer;
		}
	}

	if (webrtc_config.ShouldCreateDefaultPlaylist() == true)
	{
		// Create Default Playlist for no file name (ws://domain/app/stream)
		auto default_playlist_info = GetDefaultPlaylistInfo();
		OV_ASSERT2(default_playlist_info != nullptr);

		_default_playlist_name = default_playlist_info->file_name;

		auto default_playlist  = GetPlaylist(_default_playlist_name);
		if (default_playlist == nullptr)
		{
			auto playlist  = std::make_shared<info::Playlist>(default_playlist_info->name, _default_playlist_name, true);
			auto rendition = std::make_shared<info::Rendition>("default", _first_video_track ? _first_video_track->GetVariantName() : "", _first_audio_track ? _first_audio_track->GetVariantName() : "");

			playlist->AddRendition(rendition);
			playlist->SetWebRtcAutoAbr(false);

			AddPlaylist(playlist);
		}

		auto rtc_master_playlist = CreateRtcMasterPlaylist(_default_playlist_name);

		// lock
		std::lock_guard<std::shared_mutex> lock(_rtc_master_playlist_map_lock);
		_rtc_master_playlist_map[_default_playlist_name] = rtc_master_playlist;
	}
	else
	{
		logti("RtcStream(%s/%s) - Default playlist creation is disabled", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
		if (GetPlaylists().size() == 0)
		{
			logtw("RtcStream(%s/%s) - There is no playlist, WebRTC will not work for this stream.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			Stop();	 // Release resources
			return false;
		}
	}

	logti("WebRTC Stream has been created : %s/%u\nRtx(%s) Ulpfec(%s) PlayoutDelay(%s min:%d max:%d) JitterBuffer(%s)",
		  GetName().CStr(), GetId(),
		  ov::Converter::ToString(_rtx_enabled).CStr(),
		  ov::Converter::ToString(_ulpfec_enabled).CStr(),
		  ov::Converter::ToString(_playout_delay_enabled).CStr(),
		  _playout_delay_min, _playout_delay_max,
		  ov::Converter::ToString(_pacer_enabled).CStr());

	return Stream::Start();
}

bool RtcStream::Stop()
{
	// The pacers and the packetizers are released in every state,
	// since the packetizers a failed `Start()` created hold this stream
	if (_pacer_scheduler)
	{
		_pacer_scheduler->Stop();
	}
	{
		std::lock_guard<std::shared_mutex> lock(_pacers_lock);
		_pacers.clear();
	}
	_pacer_scheduler.reset();

	std::lock_guard<std::shared_mutex> lock(_packetizers_lock);
	_packetizers.clear();

	if (GetState() != State::STARTED)
	{
		return false;
	}

	return Stream::Stop();
}

void RtcStream::OnTrackChanged(int32_t track_id, const std::shared_ptr<const MediaTrack> &old_track, const std::shared_ptr<const MediaTrack> &new_track)
{
	// A same-codec change (resolution, bitrate, parameter sets) is delivered
	// in-band via RTP, so a running session keeps decoding. A codec change would
	// require a new SDP offer, which cannot be applied to an active session.
	LogInbandRecoverableTrackChange(track_id, old_track, new_track);
}

bool RtcStream::IsSupportedCodec(cmn::MediaCodecId codec_id)
{
	switch (codec_id)
	{
		case cmn::MediaCodecId::H264:
		case cmn::MediaCodecId::H265:
		case cmn::MediaCodecId::Vp8:
		case cmn::MediaCodecId::Av1:
		case cmn::MediaCodecId::Opus:
			return true;
		default:
			return false;
	}

	return false;
}

std::shared_ptr<const RtcPlaylist> RtcStream::GetRtcPlaylist(const ov::String &file_name, cmn::MediaCodecId video_codec_id, cmn::MediaCodecId audio_codec_id)
{
	auto master_rtc_playlist = GetRtcMasterPlaylist(file_name);
	if (master_rtc_playlist == nullptr)
	{
		return nullptr;
	}

	return master_rtc_playlist->GetPlaylist(video_codec_id, audio_codec_id, /*none_matches_any=*/true);
}

std::shared_ptr<const RtcMasterPlaylist> RtcStream::GetRtcMasterPlaylist(const ov::String &file_name)
{
	// An empty file name means the default playlist, which does not exist when CreateDefaultPlaylist is off
	const auto &playlist_name = file_name.IsEmpty() ? _default_playlist_name : file_name;
	if (playlist_name.IsEmpty())
	{
		return nullptr;
	}

	std::shared_ptr<const RtcMasterPlaylist> rtc_master_playlist;

	//lock
	std::shared_lock<std::shared_mutex> lock(_rtc_master_playlist_map_lock);
	auto it = _rtc_master_playlist_map.find(playlist_name);
	if (it != _rtc_master_playlist_map.end())
	{
		rtc_master_playlist = it->second;
	}
	lock.unlock();

	if (rtc_master_playlist == nullptr)
	{
		rtc_master_playlist = CreateRtcMasterPlaylist(playlist_name);
		if (rtc_master_playlist == nullptr)
		{
			return nullptr;
		}

		// lock
		std::lock_guard<std::shared_mutex> lock(_rtc_master_playlist_map_lock);
		_rtc_master_playlist_map[playlist_name] = rtc_master_playlist;
	}

	return rtc_master_playlist;
}

std::shared_ptr<RtcMasterPlaylist> RtcStream::CreateRtcMasterPlaylist(const ov::String &file_name)
{
	// Get info::Playlist
	auto playlist = GetPlaylist(file_name);
	if (playlist == nullptr)
	{
		return nullptr;
	}

	auto rtc_master_playlist = std::make_shared<RtcMasterPlaylist>(file_name, playlist->GetName());
	rtc_master_playlist->SetWebRtcAutoAbr(playlist->IsWebRtcAutoAbr());
	rtc_master_playlist->SetWebRtcAudioOnlyFallback(playlist->IsWebRtcAudioOnlyFallback());

	for (const auto &rendition : playlist->GetRenditionList())
	{
		auto video_index_hint = rendition->GetVideoIndexHint();
		if (video_index_hint < 0)
		{
			video_index_hint = 0;
		}

		// -1 still means "group 0" here,
		// so an audio side without a track id (the -1 case) stays an index reference
		auto audio_index_hint = rendition->GetAudioIndexHint();
		if (audio_index_hint < 0)
		{
			audio_index_hint = 0;
		}

		// A confirmed track id picks the track; otherwise the index hint does, as before
		bool video_id_unconfirmed = false;
		bool audio_id_unconfirmed = false;
		auto video_track		  = GetRenditionTrack(*rendition, cmn::MediaType::Video, &video_id_unconfirmed);
		auto audio_track		  = GetRenditionTrack(*rendition, cmn::MediaType::Audio, &audio_id_unconfirmed);
		if (video_id_unconfirmed || audio_id_unconfirmed)
		{
			logtw("RtcStream(%s/%s) - The track id of the rendition(%s) in the %s playlist did not match a track; falling back to the index hint", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), rendition->GetName().CStr(), playlist->GetFileName().CStr());
		}
		if (video_track == nullptr)
		{
			video_track = GetTrackByVariant(rendition->GetVideoVariantName(), video_index_hint);
		}
		if (audio_track == nullptr)
		{
			audio_track = GetTrackByVariant(rendition->GetAudioVariantName(), audio_index_hint);
		}

		if (video_track == nullptr && audio_track == nullptr)
		{
			logtw("RtcStream(%s/%s) - Exclude the rendition(%s) from the %s playlist due to no video (index:%d) and audio track (index:%d)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), rendition->GetName().CStr(), playlist->GetFileName().CStr(), video_index_hint, audio_index_hint);
			continue;
		}

		rtc_master_playlist->AddRendition(std::make_shared<RtcRendition>(rendition->GetName(), video_track, audio_track));
	}

	return rtc_master_playlist;
}

std::shared_ptr<const SessionDescription> RtcStream::GetSessionDescription(const ov::String &file_name)
{
	if (GetState() != State::STARTED)
	{
		return nullptr;
	}

	std::shared_ptr<const SessionDescription> offer_sdp;
	//lock
	std::shared_lock<std::shared_mutex> lock(_offer_sdp_lock);
	auto it = _offer_sdp_map.find(file_name);
	if (it != _offer_sdp_map.end())
	{
		offer_sdp = it->second;
	}
	lock.unlock();

	if (offer_sdp == nullptr)
	{
		offer_sdp = CreateSessionDescription(file_name);
		if (offer_sdp == nullptr)
		{
			return nullptr;
		}

		// lock
		std::lock_guard<std::shared_mutex> lock(_offer_sdp_lock);
		_offer_sdp_map[file_name] = offer_sdp;
	}

	return offer_sdp;
}

std::shared_ptr<SessionDescription> RtcStream::CreateSessionDescription(const ov::String &file_name)
{
	auto rtc_master_playlist = GetRtcMasterPlaylist(file_name);
	if (rtc_master_playlist == nullptr)
	{
		return nullptr;
	}

	auto offer_sdp = std::make_shared<SessionDescription>(SessionDescription::SdpType::Offer);

	offer_sdp->SetOrigin("OvenMediaEngine", ov::Random::GenerateUInt32(), 2, "IN", 4, "127.0.0.1");
	offer_sdp->SetExtmapAllowMixed(true);
	offer_sdp->SetTiming(0, 0);
	offer_sdp->SetIceOption("trickle");
	offer_sdp->SetIceUfrag(ov::Random::GenerateString(8));
	offer_sdp->SetIcePwd(ov::Random::GenerateString(32));

	offer_sdp->SetMsidSemantic("WMS", _msid);
	offer_sdp->SetFingerprint("sha-256", _certificate->GetFingerprint("sha-256"));

	std::shared_ptr<MediaDescription> video_media_desc = nullptr;
	std::shared_ptr<MediaDescription> audio_media_desc = nullptr;

	// Add payloads for each codec in the playlist
	for (const auto &[codec_id, track] : rtc_master_playlist->GetPayloadTrackMap())
	{
		auto payload_type = PayloadTypeFromCodecId(track->GetCodecId());
		// Unsupported codec
		if (payload_type == 0)
		{
			continue;
		}

		if (track->GetMediaType() == MediaType::Video && video_media_desc == nullptr)
		{
			video_media_desc = MakeVideoDescription();
			offer_sdp->AddMedia(video_media_desc);
		}
		else if (track->GetMediaType() == MediaType::Audio && audio_media_desc == nullptr)
		{
			audio_media_desc = MakeAudioDescription();
			offer_sdp->AddMedia(audio_media_desc);
		}

		auto &media_desc = track->GetMediaType() == MediaType::Video ? video_media_desc : audio_media_desc;

		// The first track is added for each supported codec.
		if (media_desc->GetPayload(payload_type) != nullptr)
		{
			continue;
		}

		auto payload = MakePayloadAttr(track);
		media_desc->AddPayload(payload);

		// Add RTX
		if (track->GetMediaType() == cmn::MediaType::Video && _rtx_enabled == true)
		{
			payload->EnableRtcpFb(PayloadAttr::RtcpFbType::Nack, true);
			auto rtx_payload = MakeRtxPayloadAttr(track);
			media_desc->AddPayload(rtx_payload);
		}

		media_desc->Update();
	}

	// ULPFEC payload
	if (video_media_desc && _ulpfec_enabled == true)
	{
		// RED & ULPFEC
		auto red_payload = std::make_shared<PayloadAttr>();
		red_payload->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), "red", 90000);
		video_media_desc->AddPayload(red_payload);

		// For RTX
		if (_rtx_enabled == true)
		{
			// RTX for RED
			auto rtx_payload = std::make_shared<PayloadAttr>();
			rtx_payload->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::RED_RTX_PAYLOAD_TYPE), "rtx", 90000);
			rtx_payload->SetFmtp(ov::String::FormatString("apt=%d", static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE)));
			video_media_desc->AddPayload(rtx_payload);
		}

		// ULPFEC
		auto ulpfec_payload = std::make_shared<PayloadAttr>();
		ulpfec_payload->SetRtpmap(static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE), "ulpfec", 90000);
		video_media_desc->AddPayload(ulpfec_payload);

		video_media_desc->Update();
	}

	offer_sdp->Update();

	return offer_sdp;
}

namespace
{
	// The payload type an RTX payload repairs (`a=fmtp:<pt> apt=<apt>`), or 0
	uint8_t GetRtxAssociatedPayloadType(const std::shared_ptr<const PayloadAttr> &payload)
	{
		auto fmtp	 = payload->GetFmtp();
		auto apt_pos = fmtp.IndexOf("apt=");
		if (apt_pos < 0)
		{
			return 0;
		}

		return static_cast<uint8_t>(ov::Converter::ToUInt32(fmtp.Substring(apt_pos + 4).CStr()));
	}

	std::shared_ptr<const PayloadAttr> FindRtxPayload(const std::shared_ptr<const MediaDescription> &media_desc, uint8_t associated_payload_type)
	{
		for (const auto &payload : media_desc->GetPayloadList())
		{
			if ((payload->GetCodec() == PayloadAttr::SupportCodec::RTX) && (GetRtxAssociatedPayloadType(payload) == associated_payload_type))
			{
				return payload;
			}
		}

		return nullptr;
	}

	bool IsMediaCodec(PayloadAttr::SupportCodec codec)
	{
		return (codec != PayloadAttr::SupportCodec::Unknown) &&
			   (codec != PayloadAttr::SupportCodec::RED) &&
			   (codec != PayloadAttr::SupportCodec::RTX);
	}

	// The stream's payload of `codec`, or nullptr
	std::shared_ptr<const PayloadAttr> FindPayload(const std::shared_ptr<const MediaDescription> &media_desc, PayloadAttr::SupportCodec codec)
	{
		for (const auto &payload : media_desc->GetPayloadList())
		{
			if (payload->GetCodec() == codec)
			{
				return payload;
			}
		}

		return nullptr;
	}

	// Only non-interleaved H.264 is packetized by the stream
	bool IsUsableH264(const std::shared_ptr<const PayloadAttr> &payload)
	{
		return (payload->GetCodec() == PayloadAttr::SupportCodec::H264) && (payload->GetFmtp().LowerCaseString().IndexOf("packetization-mode=1") >= 0);
	}

	// The profile the stream advertises (see `MakePayloadAttr`)
	bool HasStreamH264Profile(const std::shared_ptr<const PayloadAttr> &payload)
	{
		return payload->GetFmtp().LowerCaseString().IndexOf("profile-level-id=42e01f") >= 0;
	}

	// Pairs the player's preferred codec with the codec the stream sends it as: the first codec the player lists that the stream has.
	// For H.264 the profile the stream advertises is preferred among the player's usable H.264 payloads, wherever they are listed.
	RtcNegotiation::CodecMatch ChooseCodec(const std::shared_ptr<const MediaDescription> &offer_media_desc,
										   const std::shared_ptr<const MediaDescription> &stream_media_desc)
	{
		RtcNegotiation::CodecMatch match;

		for (const auto &offer_payload : offer_media_desc->GetPayloadList())
		{
			if ((IsMediaCodec(offer_payload->GetCodec()) == false) ||
				((offer_payload->GetCodec() == PayloadAttr::SupportCodec::H264) && (IsUsableH264(offer_payload) == false)))
			{
				continue;
			}

			auto stream_payload = FindPayload(stream_media_desc, offer_payload->GetCodec());
			if (stream_payload != nullptr)
			{
				match = {offer_payload, stream_payload};
				break;
			}
		}

		if ((match.offer_payload == nullptr) || (match.offer_payload->GetCodec() != PayloadAttr::SupportCodec::H264))
		{
			return match;
		}

		for (const auto &offer_payload : offer_media_desc->GetPayloadList())
		{
			if (IsUsableH264(offer_payload) && HasStreamH264Profile(offer_payload))
			{
				match.offer_payload = offer_payload;
				break;
			}
		}

		return match;
	}

	// The m-line of `media_type` in `sdp`, or nullptr
	std::shared_ptr<const MediaDescription> FindMediaDescription(const std::shared_ptr<const SessionDescription> &sdp, MediaDescription::MediaType media_type)
	{
		for (const auto &media_desc : sdp->GetMediaList())
		{
			if (media_desc->GetMediaType() == media_type)
			{
				return media_desc;
			}
		}

		return nullptr;
	}

	std::shared_ptr<MediaDescription> MakeRejectedMediaDescription(const std::shared_ptr<const MediaDescription> &offer_media_desc)
	{
		auto media_desc = std::make_shared<MediaDescription>();
		media_desc->SetMediaType(offer_media_desc->GetMediaTypeStr());
		media_desc->SetPort(0);
		media_desc->SetConnection(4, "0.0.0.0");
		media_desc->SetMid(offer_media_desc->GetMid().value_or(""));
		media_desc->SetDirection(MediaDescription::Direction::Inactive);
		media_desc->SetSetup(MediaDescription::SetupType::Passive);

		// An m-line lists at least one format, so the offer's first is echoed
		auto first_payload = offer_media_desc->GetFirstPayload();
		if (first_payload != nullptr)
		{
			auto payload = std::make_shared<PayloadAttr>();
			payload->SetRtpmap(first_payload->GetId(), first_payload->GetCodecStr(), first_payload->GetCodecRate(), first_payload->GetCodecParams());
			media_desc->AddPayload(payload);
		}

		media_desc->Update();

		return media_desc;
	}
}  // namespace

std::shared_ptr<const RtcNegotiation> RtcStream::NegotiateWhepAnswer(const std::shared_ptr<const SessionDescription> &stream_sdp,
																	 const std::shared_ptr<const SessionDescription> &offer_sdp,
																	 const ov::String &ice_ufrag,
																	 const std::vector<IceCandidate> &ice_candidates)
{
	auto negotiation = std::make_shared<RtcNegotiation>();

	auto answer_sdp	 = std::make_shared<SessionDescription>(SessionDescription::SdpType::Answer);
	answer_sdp->SetOrigin("OvenMediaEngine", ov::Unique::GenerateUint32(), 2, "IN", 4, "127.0.0.1");
	answer_sdp->SetTiming(0, 0);
	answer_sdp->SetExtmapAllowMixed(offer_sdp->GetExtmapAllowMixed());
	answer_sdp->SetMsidSemantic("WMS", _msid);
	answer_sdp->SetFingerprint("sha-256", _certificate->GetFingerprint("sha-256"));
	answer_sdp->SetIceUfrag(ice_ufrag);
	answer_sdp->SetIcePwd(ov::Random::GenerateSecureString(32));

	for (const auto &offer_media_desc : offer_sdp->GetMediaList())
	{
		const auto media_type		= offer_media_desc->GetMediaType();
		const bool is_video			= (media_type == MediaDescription::MediaType::Video);
		const bool is_audio			= (media_type == MediaDescription::MediaType::Audio);

		// WHEP: one track per kind, and the player must be able to receive; an m-line without a direction is sendrecv (RFC 3264)
		const auto offer_direction	= offer_media_desc->GetDirection();
		const bool receivable		= (offer_direction != MediaDescription::Direction::SendOnly) && (offer_direction != MediaDescription::Direction::Inactive);
		const bool already_accepted = (is_video && (negotiation->video_payload_type != 0)) || (is_audio && (negotiation->audio_payload_type != 0));

		auto stream_media_desc		= FindMediaDescription(stream_sdp, media_type);

		RtcNegotiation::CodecMatch match;
		if ((is_video || is_audio) && receivable && (already_accepted == false) && (offer_media_desc->GetPort() != 0) && (stream_media_desc != nullptr))
		{
			match = ChooseCodec(offer_media_desc, stream_media_desc);
		}

		if (match.offer_payload == nullptr)
		{
			answer_sdp->AddMedia(MakeRejectedMediaDescription(offer_media_desc));
			continue;
		}

		answer_sdp->AddMedia(AnswerMediaDescription(offer_media_desc, stream_media_desc, match, ice_candidates, *negotiation));
	}

	if ((negotiation->video_payload_type == 0) && (negotiation->audio_payload_type == 0))
	{
		logtw("RtcStream(%s/%s) - No media in the WHEP offer can be sent: codec or direction does not match the stream", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
		return nullptr;
	}

	answer_sdp->Update();
	negotiation->answer_sdp = answer_sdp;

	return negotiation;
}

std::shared_ptr<MediaDescription> RtcStream::AnswerMediaDescription(const std::shared_ptr<const MediaDescription> &offer_media_desc,
																	const std::shared_ptr<const MediaDescription> &stream_media_desc,
																	const RtcNegotiation::CodecMatch &match,
																	const std::vector<IceCandidate> &ice_candidates,
																	RtcNegotiation &negotiation) const
{
	const auto &[offer_payload, stream_payload] = match;
	const auto media_type						= offer_media_desc->GetMediaType();
	const bool is_video							= (media_type == MediaDescription::MediaType::Video);

	auto answer_media_desc						= std::make_shared<MediaDescription>();
	answer_media_desc->SetMediaType(media_type);
	answer_media_desc->SetConnection(4, "0.0.0.0");
	answer_media_desc->SetMid(offer_media_desc->GetMid().value_or(""));
	answer_media_desc->SetMsid(_msid, ov::Random::GenerateString(36));
	answer_media_desc->SetSetup(MediaDescription::SetupType::Passive);
	answer_media_desc->UseDtls(true);
	answer_media_desc->UseRtcpMux(true);
	answer_media_desc->UseRtcpRsize(offer_media_desc->IsUseRtcpRsize());
	answer_media_desc->SetDirection(MediaDescription::Direction::SendOnly);
	answer_media_desc->SetCname(_cname);
	answer_media_desc->SetSsrc(stream_media_desc->GetSsrc().value_or(0));

	// Codec, in the player's payload type
	auto answer_payload = std::make_shared<PayloadAttr>();
	answer_payload->SetRtpmap(offer_payload->GetId(), offer_payload->GetCodecStr(), offer_payload->GetCodecRate(), offer_payload->GetCodecParams());
	// The player's H.264/H.265 profile is kept, and the stream's sender-side parameters (Opus stereo) are given otherwise
	const bool keep_offer_fmtp = (offer_payload->GetCodec() == PayloadAttr::SupportCodec::H264) ||
								 (offer_payload->GetCodec() == PayloadAttr::SupportCodec::H265) ||
								 stream_payload->GetFmtp().IsEmpty();
	answer_payload->SetFmtp(keep_offer_fmtp ? offer_payload->GetFmtp() : stream_payload->GetFmtp());

	negotiation.payload_type_map[stream_payload->GetId()] = offer_payload->GetId();

	// RTX, only when both sides have it for this codec
	std::shared_ptr<PayloadAttr> answer_rtx_payload;
	if (is_video)
	{
		auto stream_rtx_payload = FindRtxPayload(stream_media_desc, stream_payload->GetId());
		auto offer_rtx_payload	= FindRtxPayload(offer_media_desc, offer_payload->GetId());

		if ((stream_rtx_payload != nullptr) && (offer_rtx_payload != nullptr) &&
			offer_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::Nack))
		{
			answer_rtx_payload = std::make_shared<PayloadAttr>();
			answer_rtx_payload->SetRtpmap(offer_rtx_payload->GetId(), "rtx", 90000);
			answer_rtx_payload->SetFmtp(ov::String::FormatString("apt=%d", offer_payload->GetId()));

			answer_payload->EnableRtcpFb(PayloadAttr::RtcpFbType::Nack, true);
			answer_media_desc->SetRtxSsrc(_video_rtx_ssrc);

			negotiation.payload_type_map[stream_rtx_payload->GetId()] = offer_rtx_payload->GetId();
			negotiation.rtx_enabled									  = true;
		}
	}

	for (auto rtcp_fb : {PayloadAttr::RtcpFbType::TransportCc, PayloadAttr::RtcpFbType::GoogRemb})
	{
		if (stream_payload->IsRtcpFbEnabled(rtcp_fb) && offer_payload->IsRtcpFbEnabled(rtcp_fb))
		{
			answer_payload->EnableRtcpFb(rtcp_fb, true);
		}
	}

	answer_media_desc->AddPayload(answer_payload);
	if (answer_rtx_payload != nullptr)
	{
		answer_media_desc->AddPayload(answer_rtx_payload);
	}

	// Header extensions, in the player's ids
	auto &extension_id_map	= is_video ? negotiation.video_extension_id_map : negotiation.audio_extension_id_map;
	const auto offer_extmap = offer_media_desc->GetExtmap();
	for (const auto &[stream_id, uri] : stream_media_desc->GetExtmap())
	{
		for (const auto &[offer_id, offer_uri] : offer_extmap)
		{
			if (offer_uri == uri)
			{
				answer_media_desc->AddExtmap(offer_id, uri);
				extension_id_map[stream_id] = offer_id;
				break;
			}
		}
	}

	const bool transport_cc_enabled = extension_id_map.find(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID) != extension_id_map.end();
	const bool remb_enabled			= answer_payload->IsRtcpFbEnabled(PayloadAttr::RtcpFbType::GoogRemb);

	for (const auto &ice_candidate : ice_candidates)
	{
		answer_media_desc->AddIceCandidate(std::make_shared<IceCandidate>(ice_candidate));
	}

	answer_media_desc->Update();

	if (is_video)
	{
		negotiation.video_payload_type		   = stream_payload->GetId();
		negotiation.video_transport_cc_enabled = transport_cc_enabled;
	}
	else
	{
		negotiation.audio_payload_type		   = stream_payload->GetId();
		negotiation.audio_transport_cc_enabled = transport_cc_enabled;
	}

	negotiation.remb_enabled = negotiation.remb_enabled || remb_enabled;

	return answer_media_desc;
}

std::shared_ptr<MediaDescription> RtcStream::MakeVideoDescription() const
{
	auto video_media_desc = std::make_shared<MediaDescription>();
	video_media_desc->SetConnection(4, "0.0.0.0");
	video_media_desc->SetMid(ov::Random::GenerateString(6));
	video_media_desc->SetMsid(_msid, ov::Random::GenerateString(36));
	// RFC 5763 / RFC 8842: the offerer must use actpass. OME's DTLS is
	// currently server-only, which is safe because browsers answer with
	// active. DTLS active mode is planned.
	video_media_desc->SetSetup(MediaDescription::SetupType::ActPass);
	video_media_desc->UseDtls(true);
	video_media_desc->UseRtcpMux(true);
	video_media_desc->UseRtcpRsize(true);
	video_media_desc->SetDirection(MediaDescription::Direction::SendOnly);
	video_media_desc->SetMediaType(MediaDescription::MediaType::Video);
	// Cname
	video_media_desc->SetCname(_cname);
	// Media SSRC
	video_media_desc->SetSsrc(_video_ssrc);
	// RTX SSRC
	if (_rtx_enabled == true)
	{
		video_media_desc->SetRtxSsrc(_video_rtx_ssrc);
	}
	video_media_desc->AddExtmap(RTP_HEADER_EXTENSION_FRAMEMARKING_ID, RTP_HEADER_EXTENSION_FRAMEMARKING_ATTRIBUTE);

	// Experimental Code
	if (_playout_delay_enabled == true)
	{
		video_media_desc->AddExtmap(RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ID, RTP_HEADER_EXTENSION_PLAYOUT_DELAY_ATTRIBUTE);
	}

	if (_transport_cc_enabled == true)
	{
		video_media_desc->AddExtmap(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE);
	}

	if (_remb_enabled == true)
	{
		video_media_desc->AddExtmap(RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ATTRIBUTE);
	}

	return video_media_desc;
}

std::shared_ptr<MediaDescription> RtcStream::MakeAudioDescription() const
{
	auto audio_media_desc = std::make_shared<MediaDescription>();

	audio_media_desc->SetConnection(4, "0.0.0.0");
	// TODO(dimiden): Need to prevent duplication
	audio_media_desc->SetMid(ov::Random::GenerateString(6));
	audio_media_desc->SetMsid(_msid, ov::Random::GenerateString(36));
	// See MakeVideoDescription(): offerer must use actpass (RFC 5763 / 8842).
	audio_media_desc->SetSetup(MediaDescription::SetupType::ActPass);
	audio_media_desc->UseDtls(true);
	audio_media_desc->UseRtcpMux(true);
	audio_media_desc->UseRtcpRsize(true);
	audio_media_desc->SetDirection(MediaDescription::Direction::SendOnly);
	audio_media_desc->SetMediaType(MediaDescription::MediaType::Audio);
	// Cname
	audio_media_desc->SetCname(_cname);
	// Media SSRC
	audio_media_desc->SetSsrc(_audio_ssrc);

	if (_transport_cc_enabled == true)
	{
		audio_media_desc->AddExtmap(RTP_HEADER_EXTENSION_TRANSPORT_CC_ID, RTP_HEADER_EXTENSION_TRANSPORT_CC_ATTRIBUTE);
	}

	if (_remb_enabled == true)
	{
		audio_media_desc->AddExtmap(RTP_HEADER_EXTENSION_ABS_SEND_TIME_ID, RTP_HEADER_EXTENSION_ABS_SEND_TIME_ATTRIBUTE);
	}

	return audio_media_desc;
}

std::shared_ptr<PayloadAttr> RtcStream::MakePayloadAttr(const std::shared_ptr<const MediaTrack> &track) const
{
	auto payload = std::make_shared<PayloadAttr>();

	switch (track->GetCodecId())
	{
		case MediaCodecId::Vp8:
			payload->SetRtpmap(PayloadTypeFromCodecId(track->GetCodecId()), "VP8", 90000);
			break;
		case MediaCodecId::Av1:
			payload->SetRtpmap(PayloadTypeFromCodecId(track->GetCodecId()), "AV1", 90000);
			break;
		case MediaCodecId::H265:
			payload->SetRtpmap(PayloadTypeFromCodecId(track->GetCodecId()), "H265", 90000);
			break;
		case MediaCodecId::H264:
			payload->SetRtpmap(PayloadTypeFromCodecId(track->GetCodecId()), "H264", 90000);

			{
				auto config = std::static_pointer_cast<AVCDecoderConfigurationRecord>(track->GetDecoderConfigurationRecord());

				// profile-level-id
				ov::String profile_string;

				profile_string.Format("%02x%02x%02x",
									  config->ProfileIndication(),
									  config->Compatibility(),
									  config->LevelIndication());

				//(Getroot's Note) The software decoder of Firefox or Chrome cannot play when 64001f (High, 3.1) stream is input.
				// However, when I put the fake information of 42e01f in FMTP, I confirmed that both Firefox and Chrome play well (high profile, but stream without B-Frame).
				// I thought it would be better to put 42e01f in fmtp than put the correct value, so I decided to put fake information.
				profile_string = "42e01f";

				payload->SetFmtp(ov::String::FormatString(
					// NonInterleaved => packetization-mode=1
					"packetization-mode=1;profile-level-id=%s;level-asymmetry-allowed=1",
					profile_string.CStr()));
			}

			break;
		case MediaCodecId::Opus:
			payload->SetRtpmap(PayloadTypeFromCodecId(track->GetCodecId()), "OPUS", static_cast<uint32_t>(track->GetSample().GetRateNum()), "2");

			// Enable inband-fec
			// a=fmtp:111 maxplaybackrate=16000; useinbandfec=1; maxaveragebitrate=20000
			if (track->GetChannel().GetLayout() == cmn::AudioChannel::Layout::LayoutStereo)
			{
				payload->SetFmtp("sprop-stereo=1;stereo=1;minptime=10;useinbandfec=1");
			}
			else
			{
				payload->SetFmtp("sprop-stereo=0;stereo=0;minptime=10;useinbandfec=1");
			}
			break;
		default:
			logti("Unsupported codec(%s/%s) is being input from media track",
				  cmn::GetMediaTypeString(track->GetMediaType()),
				  cmn::GetCodecIdString(track->GetCodecId()));
			return nullptr;
	}

	if (_transport_cc_enabled == true)
	{
		payload->EnableRtcpFb(PayloadAttr::RtcpFbType::TransportCc, true);
	}

	if (track->GetMediaType() == cmn::MediaType::Video && _remb_enabled == true)
	{
		payload->EnableRtcpFb(PayloadAttr::RtcpFbType::GoogRemb, true);
	}

	return payload;
}

std::shared_ptr<PayloadAttr> RtcStream::MakeRtxPayloadAttr(const std::shared_ptr<const MediaTrack> &track) const
{
	uint8_t source_payload_type = PayloadTypeFromCodecId(track->GetCodecId());
	uint8_t rtx_payload_type	= RtxPayloadTypeFromCodecId(track->GetCodecId());

	if (source_payload_type == 0 || rtx_payload_type == 0)
	{
		return nullptr;
	}

	auto rtx_payload = std::make_shared<PayloadAttr>();
	rtx_payload->SetRtpmap(rtx_payload_type, "rtx", 90000);
	rtx_payload->SetFmtp(ov::String::FormatString("apt=%d", source_payload_type));

	return rtx_payload;
}

bool RtcStream::OnRtpPacketized(std::shared_ptr<RtpPacket> packet)
{
	auto stream_packet = std::make_any<std::shared_ptr<RtpPacket>>(packet);
	BroadcastPacket(stream_packet);

	if (_rtx_enabled == true)
	{
		// Store for retransmission
		auto history = GetHistory(packet->GetTrackId(), packet->PayloadType());
		if (history != nullptr)
		{
			history->StoreRtpPacket(packet);
		}
	}

	return true;
}

void RtcStream::SendVideoFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	// Capture arrival time at the very top so that any subsequent processing
	// delay (notably SendBufferedPackets() at the Started→Prepared transition)
	// does not leak into the Pacer's anchor.
	auto arrival_time = std::chrono::steady_clock::now();

	if (GetState() == State::CREATED)
	{
		BufferMediaPacketUntilReadyToPlay(media_packet);
		return;
	}

	FlushInitialMediaPackets();

	if (_pacer_enabled && PushToPacer(media_packet, arrival_time))
	{
		// scheduled
	}
	else
	{
		PacketizeVideoFrame(media_packet);
	}
}

void RtcStream::SendAudioFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	auto arrival_time = std::chrono::steady_clock::now();

	if (GetState() == State::CREATED)
	{
		BufferMediaPacketUntilReadyToPlay(media_packet);
		return;
	}

	FlushInitialMediaPackets();

	if (_pacer_enabled && PushToPacer(media_packet, arrival_time))
	{
		// scheduled
	}
	else
	{
		PacketizeAudioFrame(media_packet);
	}
}

bool RtcStream::PushToPacer(const std::shared_ptr<MediaPacket> &media_packet,
							std::chrono::steady_clock::time_point arrival_time)
{
	std::shared_lock<std::shared_mutex> lock(_pacers_lock);
	auto it = _pacers.find(media_packet->GetTrackId());
	if (it == _pacers.end())
	{
		return false;
	}
	it->second->Push(media_packet, arrival_time);
	return true;
}

void RtcStream::BufferMediaPacketUntilReadyToPlay(const std::shared_ptr<MediaPacket> &media_packet)
{
	if (_initial_media_packet_buffer.Size() >= MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE)
	{
		// Drop the oldest packet, for OOM protection
		_initial_media_packet_buffer.Dequeue(0);
	}

	_initial_media_packet_buffer.Enqueue(media_packet);
}

void RtcStream::FlushInitialMediaPackets()
{
	if (_initial_media_packet_buffer.IsEmpty())
	{
		return;
	}

	if (GetSessionCount() > 0)
	{
		SendBufferedPackets();
	}
	else
	{
		// Out of date for a session that joins later
		_initial_media_packet_buffer.Clear();
	}
}

bool RtcStream::SendBufferedPackets()
{
	while (_initial_media_packet_buffer.IsEmpty() == false)
	{
		auto buffered_media_packet = _initial_media_packet_buffer.Dequeue();
		if (buffered_media_packet.has_value() == false)
		{
			continue;
		}

		auto media_packet = buffered_media_packet.value();
		// Bypass the Pacer for buffered packets. The buffer accumulates
		// frames during the Started→Prepared window so the first frame can be
		// delivered properly once playback begins; routing them through the
		// Pacer would let the scheduler dispatch them on its own PTS-based
		// timeline, decoupled from the Prepared transition.
		if (media_packet->GetMediaType() == cmn::MediaType::Video)
		{
			PacketizeVideoFrame(media_packet);
		}
		else if (media_packet->GetMediaType() == cmn::MediaType::Audio)
		{
			PacketizeAudioFrame(media_packet);
		}
	}

	return true;
}

void RtcStream::PacketizeVideoFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	// Checked after the pacer, so the pacer keeps its timing while no session exists
	if (GetSessionCount() == 0)
	{
		return;
	}

	auto media_track = GetTrack(media_packet->GetTrackId());
	if (media_track == nullptr)
	{
		logtw("RtcStream(%s/%s) - MediaTrack(%u) is not found", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), media_packet->GetTrackId());
		return;
	}

	// Create RTP Video Header
	CodecSpecificInfo codec_info;
	RTPVideoHeader rtp_video_header;

	codec_info.codec_type = media_track->GetCodecId();

	if (codec_info.codec_type == MediaCodecId::Vp8)
	{
		// Structure for future expansion.
		// In the future, when OME uses codec-specific features, certain information is obtained from media_packet.
		codec_info.codec_specific.vp8 = CodecSpecificInfoVp8();
	}
	else if (codec_info.codec_type == MediaCodecId::H264 ||
			 codec_info.codec_type == MediaCodecId::H265)
	{
		codec_info.codec_specific.h26X = CodecSpecificInfoH26X();
	}

	memset(&rtp_video_header, 0, sizeof(RTPVideoHeader));

	MakeRtpVideoHeader(media_track->GetId(), &codec_info, &rtp_video_header);

	// RTP Packetizing
	auto packetizer = GetPacketizer(media_track->GetId());
	if (packetizer == nullptr)
	{
		return;
	}

	auto frame_type	   = (media_packet->GetFlag() == MediaPacketFlag::Key) ? FrameType::VideoFrameKey : FrameType::VideoFrameDelta;
	// video timescale is always 90000hz in WebRTC
	// Go through int64_t before narrowing: a double -> uint32_t conversion past
	// 2^32 (13.26 h of stream time at 90 kHz) is undefined, and on aarch64 it
	// saturates at 0xFFFFFFFF, freezing every frame's RTP timestamp. int64_t ->
	// uint32_t wraps modulo 2^32, which is what RTP timestamps are meant to do.
	auto timestamp	   = static_cast<int64_t>((double)media_packet->GetPts() * media_track->GetTimeBase().GetExpr() * 90000);
	auto ntp_timestamp = ov::Converter::SecondsToNtpTs((double)media_packet->GetPts() * media_track->GetTimeBase().GetExpr());
	auto data		   = media_packet->GetData();
	auto fragmentation = media_packet->GetFragHeader();

	packetizer->Packetize(frame_type,
						  static_cast<uint32_t>(timestamp),
						  ntp_timestamp,
						  data->GetDataAs<uint8_t>(),
						  data->GetLength(),
						  fragmentation,
						  &rtp_video_header);
}

void RtcStream::PacketizeAudioFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	// Checked after the pacer, so the pacer keeps its timing while no session exists
	if (GetSessionCount() == 0)
	{
		return;
	}

	auto media_track = GetTrack(media_packet->GetTrackId());
	if (media_track == nullptr)
	{
		logtw("RtcStream(%s/%s) - MediaTrack(%u) is not found", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), media_packet->GetTrackId());
		return;
	}

	// RTP Packetizing
	auto packetizer = GetPacketizer(media_track->GetId());
	if (packetizer == nullptr)
	{
		return;
	}

	auto frame_type	   = (media_packet->GetFlag() == MediaPacketFlag::Key) ? FrameType::AudioFrameKey : FrameType::AudioFrameDelta;
	auto timestamp	   = media_packet->GetPts();
	auto ntp_timestamp = ov::Converter::SecondsToNtpTs((double)media_packet->GetPts() * media_track->GetTimeBase().GetExpr());
	auto data		   = media_packet->GetData();
	auto fragmentation = media_packet->GetFragHeader();

	packetizer->Packetize(frame_type,
						  timestamp,
						  ntp_timestamp,
						  data->GetDataAs<uint8_t>(),
						  data->GetLength(),
						  fragmentation,
						  nullptr);
}

uint16_t RtcStream::AllocateVP8PictureID(uint32_t track_id)
{
	auto &vp8_picture_id = _vp8_picture_id_map[track_id];

	// PictureID is 7 bit or 15 bit. We use only 15 bit.
	if (vp8_picture_id == 0)
	{
		// 1{000 0000 0000 0000} is initial number. (first bit means to use 15 bit size)
		vp8_picture_id = 0x8000;
	}

	vp8_picture_id++;
	return vp8_picture_id;
}

void RtcStream::MakeRtpVideoHeader(uint32_t track_id, const CodecSpecificInfo *info, RTPVideoHeader *rtp_video_header)
{
	switch (info->codec_type)
	{
		case cmn::MediaCodecId::Vp8:
			rtp_video_header->codec = cmn::MediaCodecId::Vp8;
			rtp_video_header->codec_header.vp8.InitRTPVideoHeaderVP8();
			// With Ulpfec, picture id is needed.
			rtp_video_header->codec_header.vp8.picture_id	 = AllocateVP8PictureID(track_id);
			rtp_video_header->codec_header.vp8.non_reference = info->codec_specific.vp8.non_reference;
			rtp_video_header->codec_header.vp8.temporal_idx	 = info->codec_specific.vp8.temporal_idx;
			rtp_video_header->codec_header.vp8.layer_sync	 = info->codec_specific.vp8.layer_sync;
			rtp_video_header->codec_header.vp8.tl0_pic_idx	 = info->codec_specific.vp8.tl0_pic_idx;
			rtp_video_header->codec_header.vp8.key_idx		 = info->codec_specific.vp8.key_idx;
			rtp_video_header->simulcast_idx					 = info->codec_specific.vp8.simulcast_idx;
			return;
		case cmn::MediaCodecId::H264:
			rtp_video_header->codec								   = cmn::MediaCodecId::H264;
			rtp_video_header->codec_header.h26X.packetization_mode = info->codec_specific.h26X.packetization_mode;
			rtp_video_header->simulcast_idx						   = info->codec_specific.h26X.simulcast_idx;
			return;

		case cmn::MediaCodecId::H265:
			rtp_video_header->codec								   = cmn::MediaCodecId::H265;
			rtp_video_header->codec_header.h26X.packetization_mode = info->codec_specific.h26X.packetization_mode;
			rtp_video_header->simulcast_idx						   = info->codec_specific.h26X.simulcast_idx;
			return;

		case cmn::MediaCodecId::Av1:
			// AV1 carries no per-codec RTP header here; the aggregation header is built from the OBU
			// stream by RtpPacketizerAV1.
			rtp_video_header->codec = cmn::MediaCodecId::Av1;
			return;
		default:
			break;
	}
}

uint32_t RtcStream::GetSsrc(cmn::MediaType media_type)
{
	uint32_t ssrc = 0;

	if (media_type == cmn::MediaType::Video)
	{
		ssrc = _video_ssrc;
	}
	else if (media_type == cmn::MediaType::Audio)
	{
		ssrc = _audio_ssrc;
	}

	return ssrc;
}

void RtcStream::AddPacketizer(const std::shared_ptr<const MediaTrack> &track)
{
	uint32_t ssrc		 = GetSsrc(track->GetMediaType());
	uint8_t payload_type = PayloadTypeFromCodecId(track->GetCodecId());

	if (ssrc == 0 || payload_type == 0)
	{
		return;
	}

	logtt("Add Packetizer : codec(%u) id(%u) pt(%d) ssrc(%u)", static_cast<uint32_t>(track->GetCodecId()), track->GetId(), payload_type, ssrc);

	auto packetizer = std::make_shared<RtpPacketizer>(RtpPacketizerInterface::GetSharedPtr());
	packetizer->SetCodec(track->GetCodecId());
	packetizer->SetPayloadType(payload_type);
	packetizer->SetTrackId(track->GetId());
	packetizer->SetSSRC(ssrc);

	if (_transport_cc_enabled == true)
	{
		// Transport-wide-cc-extensions is default
		packetizer->EnableTransportCc(0);
	}

	if (_remb_enabled == true)
	{
		packetizer->EnableAbsSendTime();
	}

	if (_ulpfec_enabled == true)
	{
		packetizer->SetUlpfec(static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE), static_cast<uint8_t>(FixedRtcPayloadType::ULPFEC_PAYLOAD_TYPE));
	}

	// Experimental : PlayoutDelay extension
	if (_playout_delay_enabled == true)
	{
		packetizer->SetPlayoutDelay(_playout_delay_min, _playout_delay_max);
	}

	std::lock_guard<std::shared_mutex> lock(_packetizers_lock);
	_packetizers[track->GetId()] = packetizer;
}

std::shared_ptr<RtpPacketizer> RtcStream::GetPacketizer(uint32_t id)
{
	std::shared_lock<std::shared_mutex> lock(_packetizers_lock);
	auto it = _packetizers.find(id);
	if (it == _packetizers.end())
	{
		return nullptr;
	}

	return it->second;
}

ov::String RtcStream::GetRtpHistoryKey(uint32_t track_id, uint8_t payload_type)
{
	return ov::String::FormatString("%u:%u", track_id, payload_type);
}

void RtcStream::AddRtpHistory(const std::shared_ptr<const MediaTrack> &track)
{
	auto origin_payload_type = PayloadTypeFromCodecId(track->GetCodecId());
	auto rtx_payload_type	 = RtxPayloadTypeFromCodecId(track->GetCodecId());

	if (origin_payload_type == 0 || rtx_payload_type == 0)
	{
		return;
	}

	auto history															= std::make_shared<RtpHistory>(origin_payload_type, rtx_payload_type, _video_rtx_ssrc, MAX_RTP_RECORDS);
	_rtp_history_map[GetRtpHistoryKey(track->GetId(), origin_payload_type)] = history;

	if (_ulpfec_enabled == true)
	{
		auto red_pt												   = static_cast<uint8_t>(FixedRtcPayloadType::RED_PAYLOAD_TYPE);
		auto red_rtx_pt											   = static_cast<uint8_t>(FixedRtcPayloadType::RED_RTX_PAYLOAD_TYPE);
		auto red_history										   = std::make_shared<RtpHistory>(red_pt, red_rtx_pt, _video_rtx_ssrc, MAX_RTP_RECORDS);

		_rtp_history_map[GetRtpHistoryKey(track->GetId(), red_pt)] = red_history;
	}
}

std::shared_ptr<RtpHistory> RtcStream::GetHistory(uint32_t track_id, uint8_t origin_payload_type)
{
	auto key = GetRtpHistoryKey(track_id, origin_payload_type);

	if (_rtp_history_map.find(key) == _rtp_history_map.end())
	{
		return nullptr;
	}

	return _rtp_history_map[key];
}

std::shared_ptr<RtxRtpPacket> RtcStream::GetRtxRtpPacket(uint32_t track_id, uint8_t origin_payload_type, uint16_t origin_sequence_number)
{
	if (GetState() != State::STARTED)
	{
		return nullptr;
	}

	auto history = GetHistory(track_id, origin_payload_type);
	if (history == nullptr)
	{
		return nullptr;
	}

	return history->GetRtxRtpPacket(origin_sequence_number);
}
