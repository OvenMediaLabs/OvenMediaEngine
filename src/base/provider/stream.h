//==============================================================================
//
//  Provider Base Class 
//
//  Created by Kwon Keuk Han
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <map>
#include <mutex>

#include <base/common_types.h>
#include <base/info/stream.h>
#include <base/ovlibrary/lip_sync_clock.h>
#include "monitoring/monitoring.h"

#include <base/mediarouter/media_buffer.h>
#include <base/event/media_event.h>
#include <base/mediarouter/mediarouter_interface.h>
#include <base/ovlibrary/tsa/mutex.h>

namespace pvd
{
	class Application;

	class Stream : public info::Stream, public ov::EnableSharedFromThis<Stream>
	{
	public:
		enum class State
		{
			IDLE,
			CONNECTED,
			DESCRIBED,
			PLAYING,
			STOPPED,	// will be retried, Set super class
			ERROR,		// will be retried
			TERMINATED	// will be deleted, Set super class
		};

		enum class DirectionType : uint8_t
		{
			UNSPECIFIED,
			PULL,
			PUSH
		};

		State GetState() const {return _state;}

		void SetApplication(const std::shared_ptr<pvd::Application> &application)
		{
			_application = application;
		}

		const char* GetApplicationTypeName();

		const std::shared_ptr<pvd::Application> &GetApplication()
		{
			return _application;
		}

		std::shared_ptr<const pvd::Application> GetApplication() const
		{
			return _application;
		}

		virtual bool Start();
		virtual bool Stop();
		virtual bool Terminate();

		// Given that the data track’s timebase is 1/1000, timestamps are treated in milliseconds
		bool SendDataFrame(int64_t timestamp_in_ms, const cmn::BitstreamFormat &format, const cmn::PacketType &packet_type, const std::shared_ptr<ov::Data> &frame, bool urgent, bool internal = false, const MediaPacketFlag packet_flag = MediaPacketFlag::NoFlag);
		bool SendDataFrame(int64_t timestamp, int64_t duration, const cmn::BitstreamFormat &format, const cmn::PacketType &packet_type, const std::shared_ptr<ov::Data> &frame, bool urgent, bool internal, const MediaPacketFlag packet_flag);

		bool SendSubtitleFrame(const ov::String &label, int64_t timestamp_in_ms, int64_t duration_ms, const cmn::BitstreamFormat &format, const std::shared_ptr<ov::Data> &frame, bool urgent);

		// Provider can override this function to handle the event if needed.
		virtual bool SendEvent(const std::shared_ptr<MediaEvent> &event);

		std::shared_ptr<const ov::Url> GetRequestedUrl() const;
		void SetRequestedUrl(const std::shared_ptr<ov::Url> &requested_url);

		std::shared_ptr<const ov::Url> GetFinalUrl() const;
		void SetFinalUrl(const std::shared_ptr<ov::Url> &final_url);

		int64_t GetCurrentTimestampMs();

		// Claims the position an event is placed at. Events are consumed in the
		// order they are sent, so a position at or before the one already claimed
		// is refused instead of being placed out of order
		bool ClaimEventTimestampMs(int64_t timestamp_ms);


	protected:
		// Record the newest media position from a passing packet;
		// GetCurrentTimestampMs answers from it (called from SendFrame,
		// separated for testing)
		void UpdateLastTimestampStat(const std::shared_ptr<const MediaTrack> &track, const std::shared_ptr<const MediaPacket> &packet);

		// A track going this far back against its own previous position is a
		// restarted source, not jitter
		static constexpr int64_t kClockReanchorThresholdMs = 10000;

		// The newest position of each track on its own, so a restart is told
		// apart from a track that simply runs behind the others
		std::mutex _track_timestamp_guard;
		std::map<uint32_t, int64_t> _last_track_timestamp_ms;

		// The newest dts (ms) over every media track, plus the wall time passed
		// since it arrived (see GetCurrentTimestampMs)
		mutable ov::Mutex _timestamp_mutex;
		int64_t _last_media_timestamp_ms OV_GUARDED_BY(_timestamp_mutex) = -1LL;
		// Lock-free mirror of _last_media_timestamp_ms so packets that do not
		// advance the clock skip the mutex on the ingest hot path
		std::atomic<int64_t> _last_media_timestamp_ms_hint{-1LL};
		ov::StopWatch _elapsed_from_last_media_timestamp OV_GUARDED_BY(_timestamp_mutex);
		int64_t _max_generated_timestamp_ms OV_GUARDED_BY(_timestamp_mutex) = -1LL;
		// The furthest position an event has been placed at, so a later event
		// never lands before it (see ClaimEventTimestampMs)
		int64_t _last_event_timestamp_ms OV_GUARDED_BY(_timestamp_mutex) = -1LL;

		Stream(const std::shared_ptr<pvd::Application> &application, StreamSourceType source_type);
		Stream(const std::shared_ptr<pvd::Application> &application, info::stream_id_t stream_id, StreamSourceType source_type);
		Stream(const std::shared_ptr<pvd::Application> &application, const info::Stream &stream_info);
		Stream(StreamSourceType source_type);

		virtual ~Stream();

		virtual DirectionType GetDirectionType()
		{
			return DirectionType::UNSPECIFIED;
		}

		void OnSourceChanged();

		// Register/refresh the config hint of a track: the provider-authored track
		// version itself. SendFrame() attaches it to every packet of the track
		// and the media router adopts it as author input. Optional: a provider
		// whose bitstream is self-describing does not need hints at all.
		void UpdatePacketConfigHint(const std::shared_ptr<MediaTrack> &track);

		// Change an existing track to a new version; consumers receive
		// OnTrackChanged. A codec change is allowed for transcoded outputs (the
		// decoder is recreated downstream). Statistics carry over and the config
		// hint is refreshed. Call OnSourceChanged() once per transition separately.
		bool ChangeTrack(const std::shared_ptr<MediaTrack> &new_track);

		bool SetState(State state);
		virtual bool SendFrame(const std::shared_ptr<MediaPacket> &packet);

		int64_t AdjustTimestampByBase(uint32_t track_id, int64_t &pts, int64_t &dts, int64_t max_timestamp, int64_t duration = 0);

		// For RTP
		void RegisterRtpClock(uint32_t track_id, double clock_rate);
		void LatchRtpStartupSnapshots();
		void ClearRtpClocks();
		void UpdateSenderReportTimestamp(uint32_t track_id, uint32_t msw, uint32_t lsw, uint32_t timestamp);
		bool DecideRtpTimestampMethodIfReady(bool start_wait_timer = true);
		std::optional<int64_t> PeekRtpTimestampUs(uint32_t track_id, uint32_t rtp_timestamp);
		void SeedStartTimestampUsIfUnset(int64_t start_timestamp_us);
		bool AdjustRtpTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp, int64_t &adjusted_timestamp);
		bool AdjustRtpTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp,
								int64_t &adjusted_pts, int64_t &adjusted_dts,
								int64_t cts_offset_tb, bool allow_non_monotonic_pts = false);
		int64_t AdjustTimestampByDelta(uint32_t track_id, int64_t timestamp, int64_t max_timestamp,
									   int64_t initial_timestamp = 0, bool allow_non_monotonic_pts = false);

		int64_t GetBaseTimestamp(uint32_t track_id);
		
	protected:
		// Special timestamp calculation for RTP
		enum class RtpTimestampCalculationMethod : uint8_t
		{
			UNDER_DECISION,
			SINGLE_DELTA,
			WITH_RTCP_SR
		};

		void SetRtpTimestampMethod(RtpTimestampCalculationMethod method)
		{
			ov::ScopedLock lock(_source_stream_timestamp_mutex);
			_rtp_timestamp_method = method;
			_rtp_timestamp_method_fixed = (method != RtpTimestampCalculationMethod::UNDER_DECISION);
		}
		RtpTimestampCalculationMethod GetRtpTimestampMethod() const
		{
			ov::ScopedLock lock(_source_stream_timestamp_mutex);
			return _rtp_timestamp_method;
		}
		void SetRtcpSrWaitTimeoutMs(int64_t timeout_ms)
		{
			ov::ScopedLock lock(_source_stream_timestamp_mutex);
			_rtcp_sr_wait_timeout_ms = timeout_ms;
		}

		inline int64_t Rescale(int64_t value, int64_t to_timescale, int64_t from_timescale)
		{
			int64_t half = (value >= 0) ? (from_timescale / 2) : -(from_timescale / 2);
			return ((value / from_timescale) * to_timescale) + (((value % from_timescale) * to_timescale + half) / from_timescale);
		}

	private:
		void ResetSourceStreamTimestamp();
		int64_t GetDeltaTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp,
								  bool allow_non_monotonic_pts = false) OV_REQUIRES(_source_stream_timestamp_mutex);
		void UpdateReconnectTimeToBasetime();

		// Config hints registered by UpdatePacketConfigHint(), attached per packet in SendFrame()
		mutable ov::SharedMutex _packet_config_hint_mutex;
		std::map<uint32_t, std::shared_ptr<const MediaTrack>> _packet_config_hints OV_GUARDED_BY(_packet_config_hint_mutex);

		// Processing events
		bool ProcessEvent(const std::shared_ptr<MediaEvent> &event);

		// TrackID : Timestamp(us)
		// For the by delta update method
		std::map<uint32_t, int64_t>			_source_timestamp_map OV_GUARDED_BY(_source_stream_timestamp_mutex);
		std::map<uint32_t, int64_t>			_delta_timestamp_tb_map OV_GUARDED_BY(_source_stream_timestamp_mutex);

		// For the by base timestamp method
		std::map<uint32_t, int64_t>			_last_timestamp_us_map OV_GUARDED_BY(_source_stream_timestamp_mutex);
		std::map<uint32_t, int64_t>			_last_duration_us_map OV_GUARDED_BY(_source_stream_timestamp_mutex);

		int64_t 							_base_timestamp_us OV_GUARDED_BY(_source_stream_timestamp_mutex) = -1;

		// For Wraparound
		std::map<uint32_t, int64_t>			_last_origin_ts_map[2] OV_GUARDED_BY(_source_stream_timestamp_mutex);
		std::map<uint32_t, int64_t>			_wraparound_count_map[2] OV_GUARDED_BY(_source_stream_timestamp_mutex); // 0 : pts 1: dts

		int64_t								_start_timestamp_us OV_GUARDED_BY(_source_stream_timestamp_mutex) = -1LL; // Make first timestamp to zero

		// `-1` means no media packet has been received yet.
		std::atomic<int64_t> _last_pkt_received_time_us{-1};

		std::atomic<State> _state{State::IDLE};

		std::shared_ptr<ov::Url> _requested_url = nullptr;
		std::shared_ptr<ov::Url> _final_url = nullptr;

		RtpTimestampCalculationMethod _rtp_timestamp_method OV_GUARDED_BY(_source_stream_timestamp_mutex) = RtpTimestampCalculationMethod::UNDER_DECISION;
		bool _rtp_timestamp_method_fixed OV_GUARDED_BY(_source_stream_timestamp_mutex) = false;
		int64_t _rtcp_sr_wait_timeout_ms OV_GUARDED_BY(_source_stream_timestamp_mutex) = 3000;

		LipSyncClock 						_rtp_lip_sync_clock;
		ov::StopWatch						_first_rtp_received_time OV_GUARDED_BY(_source_stream_timestamp_mutex);

		mutable ov::Mutex _source_stream_timestamp_mutex;

		std::shared_ptr<pvd::Application> _application = nullptr;
	};
}
