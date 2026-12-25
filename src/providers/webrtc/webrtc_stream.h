//==============================================================================
//
//  WebRTC Provider
//
//  Created by Getroot
//  Copyright (c) 2021 AirenSoft. All rights reserved.
//
//==============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <set>

#include <base/ovlibrary/delay_queue.h>
#include <base/provider/push_provider/stream.h>

#include "modules/ice/ice_port.h"
#include "modules/sdp/session_description.h"

#include "modules/rtp_rtcp/rtp_rtcp.h"
#include "modules/rtp_rtcp/keyframe_request_gate.h"
#include "modules/rtp_rtcp/rtp_packetizer_interface.h"
#include "modules/dtls_srtp/dtls_transport.h"
#include "modules/rtp_rtcp/rtp_depacketizing_manager.h"

#include "modules/bitstream/h264/h264_bitstream_parser.h"

#include "modules/access_control/request_info.h"

namespace pvd
{
	class WebRTCStream final : public pvd::PushStream, public RtpRtcpInterface, public ov::Node
	{
	public:
		static std::shared_ptr<WebRTCStream> Create(StreamSourceType source_type, ov::String stream_name,
													const std::shared_ptr<PushProvider> &provider,
													const std::shared_ptr<const SessionDescription> &local_sdp,
													const std::shared_ptr<const SessionDescription> &remote_sdp,
													const std::shared_ptr<Certificate> &certificate, 
													const std::shared_ptr<IcePort> &ice_port,
													session_id_t ice_session_id, 
													const std::shared_ptr<const ac::RequestInfo> &request_info,
													const cfg::vhost::app::pvd::WebrtcProvider &config);
		
		explicit WebRTCStream(StreamSourceType source_type, ov::String stream_name, 
								const std::shared_ptr<PushProvider> &provider,
								const std::shared_ptr<const SessionDescription> &local_sdp,
								const std::shared_ptr<const SessionDescription> &remote_sdp,
								const std::shared_ptr<Certificate> &certificate, 
								const std::shared_ptr<IcePort> &ice_port,
								session_id_t ice_session_id, 
								const std::shared_ptr<const ac::RequestInfo> &request_info,
								const cfg::vhost::app::pvd::WebrtcProvider &config);
		~WebRTCStream() final;

		bool Start() override;
		bool Stop() override;

		std::shared_ptr<const SessionDescription> GetLocalSDP();
		std::shared_ptr<const SessionDescription> GetPeerSDP();

		// Get the session key of the stream
		ov::String GetSessionKey() const;

		session_id_t GetIceSessionId() const
		{
			return _ice_session_id;
		}

		std::shared_ptr<const ac::RequestInfo> GetRequestInfo() const
		{
			return _request_info;
		}

		// ------------------------------------------
		// Implementation of PushStream
		// ------------------------------------------
		PushStreamType GetPushStreamType() override
		{
			return PushStream::PushStreamType::DATA;
		}
		bool OnDataReceived(const std::shared_ptr<const ov::Data> &data) override;

		// RtpRtcpInterface Implement
		void OnRtpFrameReceived(const std::vector<std::shared_ptr<RtpPacket>> &rtp_packets) override;
		void OnRtpFrameDiscarded(uint32_t track_id, bool keyframe_arriving) override;
		void OnRtcpReceived(const std::shared_ptr<RtcpInfo> &rtcp_info) override;

		// ov::Node Interface
		bool OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data) override;
		bool OnDataReceivedFromNextNode(NodeType from_node, const std::shared_ptr<const ov::Data> &data) override;

		void SetOvenCapabilities(const ov::String &capabilities);

		// Configures pre-SR track-alignment and SR-fallback deadlines (used by unit tests).
		void SetPreSrTimeouts(int64_t track_align_wait_ms, int64_t sr_wait_timeout_ms, int timer_poll_ms = 50);

	private:
		bool CreateChannel(const std::shared_ptr<const MediaDescription> &local_media_desc, 
							const std::shared_ptr<const MediaDescription> &remote_media_desc,
							const std::shared_ptr<const RidAttr> &rid_attr, /* Optional / can be nullptr */
							const std::shared_ptr<const PayloadAttr> &payload_attr);

		std::shared_ptr<MediaTrack> CreateTrack(const std::shared_ptr<const PayloadAttr> &payload_attr);
		bool AddDepacketizer(uint32_t track_id);
		std::shared_ptr<RtpDepacketizingManager> GetDepacketizer(uint32_t track_id);

		void OnFrame(const std::shared_ptr<const MediaTrack> &track, const std::shared_ptr<MediaPacket> &media_packet);
		void EmitDepacketizedFrame(const std::shared_ptr<const MediaTrack> &track,
								   uint8_t payload_type,
								   uint32_t rtp_timestamp,
								   const std::shared_ptr<ov::Data> &bitstream,
								   cmn::BitstreamFormat bitstream_format,
								   cmn::PacketType packet_type,
								   bool cts_enabled,
								   int64_t cts_offset_tb);
		bool CanDrainPreSrFramesLocked(bool start_wait_timer);
		void EnqueueDeferredSrLocked(uint32_t track_id, uint32_t msw, uint32_t lsw, uint32_t timestamp);
		bool DrainPreSrFrames(bool bounded_for_timer = false);
		void EnsurePreSrTimerScheduled();
		void SchedulePreSrTimerCallback(int delay_ms);
		ov::DelayQueueAction OnPreSrTimerTick(bool fast_continuation);
		static ov::DelayQueue &GetPreSrDeadlineQueue();
		static bool IsKeyframe(cmn::MediaCodecId codec_id, const std::shared_ptr<const ov::Data> &data);

		ov::StopWatch _fir_timer;
		int _fir_interval = 3000; // ms
		// Decides whether a frame the jitter buffer gave up on gets a PLI
		KeyframeRequestGate _keyframe_request_gate;
		// Jitter buffer hold for NACK recovery (MaxHoldMs). Read from the
		// provider config at construction, since the stream is not attached to
		// its application yet when the channels are created.
		uint32_t _nack_hold_ms = RtpNackGenerator::HOLD_MS_DEFAULT;
		bool _rtcp_based_timestamp = false;

		ov::String _session_key;

		std::shared_ptr<const SessionDescription> _local_sdp;
		std::shared_ptr<const SessionDescription> _remote_sdp;
		std::shared_ptr<const SessionDescription> _offer_sdp;
		std::shared_ptr<const SessionDescription> _answer_sdp;

		std::shared_ptr<IcePort> _ice_port;
		std::shared_ptr<Certificate> _certificate;

		std::shared_ptr<RtpRtcp>            _rtp_rtcp;
		std::shared_ptr<SrtpTransport>      _srtp_transport;
		std::shared_ptr<DtlsTransport>      _dtls_transport;

		[[maybe_unused]] bool						_rtx_enabled = false;
		std::shared_mutex					_start_stop_lock;

		// CompositionTime extmap
		struct PendingCtsFrame
		{
			uint8_t payload_type = 0;
			uint32_t rtp_timestamp = 0;
			int64_t cts_offset_tb = 0;
			std::shared_ptr<ov::Data> bitstream;
			cmn::BitstreamFormat bitstream_format = cmn::BitstreamFormat::Unknown;
			cmn::PacketType packet_type = cmn::PacketType::Unknown;
		};
		struct CtsUnwrapState
		{
			bool initialized = false;
			uint32_t last_rtp_timestamp = 0;
			int64_t extended_rtp_timestamp = 0;
		};
		static constexpr size_t kMaxCtsReorderFrames = 64;
		bool _cts_extmap_enabled = false;
		uint8_t _cts_extmap_id = 0;
		std::map<uint32_t, CtsUnwrapState> _cts_unwrap_state;
		std::map<uint32_t, std::multimap<int64_t, PendingCtsFrame>> _dts_ordered_frame_buffer;
		H264BitstreamParser _h264_bitstream_parser;

		// Track ID, Depacketizer
		std::map<uint32_t, std::shared_ptr<RtpDepacketizingManager>> _depacketizers;

		std::map<uint32_t, std::shared_ptr<ov::Data>> _h26x_extradata_nalu;
		std::map<uint32_t, bool> _sent_sequence_header;

		// Guards the DTS reorder buffer and H264 bitstream parser (cts path)
		mutable std::mutex _cts_reorder_lock;

		// Guards _h26x_extradata_nalu and _sent_sequence_header
		mutable std::mutex _sequence_header_lock;

		// Bounded pre-SR startup queue when RtcpBasedTimestamp is enabled so the
		// publisher's initial IDR keyframe and startup audio are not discarded
		// while waiting for the first RTCP Sender Reports.
		struct PendingPreSrFrame
		{
			uint32_t track_id = 0;
			uint8_t payload_type = 0;
			uint32_t rtp_timestamp = 0;
			std::shared_ptr<ov::Data> bitstream;
			cmn::BitstreamFormat bitstream_format = cmn::BitstreamFormat::Unknown;
			cmn::PacketType packet_type = cmn::PacketType::Unknown;
			bool cts_enabled = false;
			std::optional<int32_t> cts;
		};
		static constexpr size_t kMaxPendingPreSrFrames = 256;
		static constexpr size_t kMaxPreSrTimerDrainFramesPerTick = 32;
		static constexpr size_t kMaxDeferredSrsPerTrack = 8;
		static constexpr int64_t kDefaultPreSrTrackAlignWaitMs = 500;
		static constexpr int kDefaultPreSrTimerPollMs = 50;
		static constexpr int kFastPreSrTimerDrainMs = 1;
		int64_t _pre_sr_track_align_wait_ms = kDefaultPreSrTrackAlignWaitMs;
		std::atomic<int> _pre_sr_timer_poll_ms{kDefaultPreSrTimerPollMs};
		std::atomic<bool> _pre_sr_decided{false};
		std::atomic<bool> _pre_sr_stopped{false};
		std::atomic<bool> _pre_sr_timer_scheduled{false};
		std::mutex _pre_sr_buffer_lock;
		bool _pre_sr_flushing = false;
		bool _pre_sr_latched_snapshots = false;
		bool _pre_sr_seeded_start = false;
		std::chrono::steady_clock::time_point _first_pre_sr_frame_time{};
		struct DeferredSrReport
		{
			uint32_t track_id = 0;
			uint32_t msw = 0;
			uint32_t lsw = 0;
			uint32_t timestamp = 0;
		};
		std::deque<PendingPreSrFrame> _pending_pre_sr_frames;
		std::map<uint32_t, std::deque<DeferredSrReport>> _deferred_pre_sr_reports;
		std::set<uint32_t> _pending_pre_sr_track_ids;
		std::set<uint32_t> _pre_sr_overflow_video_tracks;
		std::set<uint32_t> _pre_sr_checked_video_tracks;
		std::set<uint32_t> _pre_sr_video_tracks_needing_pli;

		// RID to track ID mapping
		// Key: "mid:rid" when the SDP a=mid identifier is available (disambiguates across m= sections with reused RIDs),
		// or just "rid" when no SDP MID is available. Each key is unique, so a single track ID per entry suffices.
		std::map<ov::String, uint32_t> _simulcast_track_map;

		ov::String _oven_capabilities;

		session_id_t _ice_session_id = 0;

		std::shared_ptr<const ac::RequestInfo> _request_info;
	};
}