//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/common_types.h>
#include <base/info/stream.h>
#include <base/ovcrypto/certificate.h>
#include <base/publisher/stream.h>
#include <modules/ice/ice_port.h>
#include <modules/pacer/adaptive_delay_controller.h>
#include <modules/pacer/frame_pacer.h>
#include <modules/rtp_rtcp/rtp_history.h>
#include <modules/rtp_rtcp/rtp_rtcp_defines.h>
#include <modules/sdp/session_description.h>

#include "rtc_negotiation.h"
#include "rtc_playlist.h"
#include "rtc_session.h"

// max initial media packet buffer size, for OOM protection
#define MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE 10000

class RtcStream final : public pub::Stream, public RtpPacketizerInterface
{
	// Unit-test access (see rtc_session_test.cpp and rtc_stream_test.cpp)
	friend class RtcSessionNackTest;
	friend class RtcStreamStopTest;

public:
	static std::shared_ptr<RtcStream> Create(const std::shared_ptr<pub::Application> application,
											 const info::Stream &info,
											 uint32_t worker_count);

	explicit RtcStream(const std::shared_ptr<pub::Application> application,
					   const info::Stream &info,
					   uint32_t worker_count);
	~RtcStream() final;

	//--------------------------------------------------------------------
	// Implementation of info::Stream
	//--------------------------------------------------------------------
	std::shared_ptr<const pub::Stream::DefaultPlaylistInfo> GetDefaultPlaylistInfo() const override;
	//--------------------------------------------------------------------

	std::shared_ptr<const SessionDescription> GetSessionDescription(const ov::String &file_name);
	// Answers a WHEP player's offer to `stream_sdp` (a playlist's offer), in the player's payload types and extension ids.
	// Returns nullptr when no media can be sent.
	std::shared_ptr<const RtcNegotiation> NegotiateWhepAnswer(const std::shared_ptr<const SessionDescription> &stream_sdp,
															  const std::shared_ptr<const SessionDescription> &offer_sdp,
															  const ov::String &ice_ufrag,
															  const std::vector<IceCandidate> &ice_candidates);
	std::shared_ptr<const RtcPlaylist> GetRtcPlaylist(const ov::String &file_name, cmn::MediaCodecId video_codec_id, cmn::MediaCodecId audio_codec_id);

	void SendVideoFrame(const std::shared_ptr<MediaPacket> &media_packet) override;
	void SendAudioFrame(const std::shared_ptr<MediaPacket> &media_packet) override;
	void SendDataFrame(const std::shared_ptr<MediaPacket> &media_packet) override {}  // Not supported

	std::shared_ptr<RtxRtpPacket> GetRtxRtpPacket(uint32_t track_id, uint8_t origin_payload_type, uint16_t origin_sequence_number);

	// RtpRtcpPacketizerInterface Implementation
	bool OnRtpPacketized(std::shared_ptr<RtpPacket> packet) override;

private:
	bool Start() override;
	bool Stop() override;
	// TODO(Getroot): a running session cannot adopt a codec change today; renegotiating the SDP on a codec change would allow it
	void OnTrackChanged(int32_t track_id, const std::shared_ptr<const MediaTrack> &old_track, const std::shared_ptr<const MediaTrack> &new_track) override;

	bool IsSupportedCodec(cmn::MediaCodecId codec_id);

	std::shared_ptr<SessionDescription> CreateSessionDescription(const ov::String &file_name = "");

	std::shared_ptr<const RtcMasterPlaylist> GetRtcMasterPlaylist(const ov::String &file_name);
	std::shared_ptr<RtcMasterPlaylist> CreateRtcMasterPlaylist(const ov::String &file_name);

	std::shared_ptr<MediaDescription> MakeVideoDescription() const;
	std::shared_ptr<MediaDescription> MakeAudioDescription() const;
	// One m-line of a WHEP answer, sending `match` to the player; records what it agreed in `negotiation`
	std::shared_ptr<MediaDescription> AnswerMediaDescription(const std::shared_ptr<const MediaDescription> &offer_media_desc,
															 const std::shared_ptr<const MediaDescription> &stream_media_desc,
															 const RtcNegotiation::CodecMatch &match,
															 const std::vector<IceCandidate> &ice_candidates,
															 RtcNegotiation &negotiation) const;

	std::shared_ptr<PayloadAttr> MakePayloadAttr(const std::shared_ptr<const MediaTrack> &track) const;
	std::shared_ptr<PayloadAttr> MakeRtxPayloadAttr(const std::shared_ptr<const MediaTrack> &track) const;

	void MakeRtpVideoHeader(uint32_t track_id, const CodecSpecificInfo *info, RTPVideoHeader *rtp_video_header);
	uint16_t AllocateVP8PictureID(uint32_t track_id);

	bool StorePacketForRTX(std::shared_ptr<RtpPacket> &packet);

	bool PushToPacer(const std::shared_ptr<MediaPacket> &media_packet,
					 std::chrono::steady_clock::time_point arrival_time);
	void BufferMediaPacketUntilReadyToPlay(const std::shared_ptr<MediaPacket> &media_packet);
	// Sends the packets buffered before the start, or drops them when no session exists
	void FlushInitialMediaPackets();
	bool SendBufferedPackets();
	void PacketizeVideoFrame(const std::shared_ptr<MediaPacket> &media_packet);
	void PacketizeAudioFrame(const std::shared_ptr<MediaPacket> &media_packet);

	void AddPacketizer(const std::shared_ptr<const MediaTrack> &track);
	std::shared_ptr<RtpPacketizer> GetPacketizer(uint32_t track_id);

	ov::String GetRtpHistoryKey(uint32_t track_id, uint8_t payload_type);
	void AddRtpHistory(const std::shared_ptr<const MediaTrack> &track);
	std::shared_ptr<RtpHistory> GetHistory(uint32_t track_id, uint8_t origin_payload_type);

	uint32_t GetSsrc(cmn::MediaType media_type);

	// SDP related info
	ov::String _msid;
	ov::String _cname;

	// VP8 Picture ID (per track)
	std::map<uint32_t, uint16_t> _vp8_picture_id_map;

	std::shared_ptr<Certificate> _certificate;

	// Track ID, Packetizer
	std::shared_mutex _packetizers_lock;
	std::map<uint32_t, std::shared_ptr<RtpPacketizer>> _packetizers;

	// RtpHistoryKey string, RtpHistory
	std::map<ov::String, std::shared_ptr<RtpHistory>> _rtp_history_map;

	uint32_t _video_ssrc		= 0;
	uint32_t _video_rtx_ssrc	= 0;
	uint32_t _audio_ssrc		= 0;

	bool _rtx_enabled			= true;
	bool _ulpfec_enabled		= true;
	bool _playout_delay_enabled = false;
	int _playout_delay_min		= 0;
	int _playout_delay_max		= 0;

	bool _pacer_enabled = false;

	bool _transport_cc_enabled = false;
	bool _remb_enabled		   = false;

	uint32_t _worker_count = 0;

	// Per-stream scheduler shared by all FramePacers (one worker thread).
	std::shared_ptr<ov::DelayQueue> _pacer_scheduler;
	std::map<uint32_t, std::shared_ptr<FramePacer>> _pacers;
	std::shared_mutex _pacers_lock;

	// Stream-shared adaptive delay controller used by the frame pacers.
	std::shared_ptr<AdaptiveDelayController> _adaptive_delay_controller;
	ov::Queue<std::shared_ptr<MediaPacket>> _initial_media_packet_buffer;

	ov::String _default_playlist_name;

	// Playlist File Name : SessionDescription
	std::map<ov::String, std::shared_ptr<const SessionDescription>> _offer_sdp_map;
	std::shared_mutex _offer_sdp_lock;

	// Playlist File Name : RtcPlaylist
	std::map<ov::String, std::shared_ptr<const RtcMasterPlaylist>> _rtc_master_playlist_map;
	std::shared_mutex _rtc_master_playlist_map_lock;
};
