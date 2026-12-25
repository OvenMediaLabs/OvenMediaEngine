//==============================================================================
//
//  Provider Base Class
//
//  Created by Kwon Keuk Han
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================

#include "stream.h"

#include "application.h"
#include "base/info/application.h"
#include "provider_private.h"
#include "base/provider/pull_provider/stream_props.h"
#include "base/provider/pull_provider/stream.h"
#include <base/event/command/commands.h>

namespace pvd
{
	Stream::Stream(StreamSourceType source_type)
		: info::Stream(source_type),
		  _application(nullptr)
	{
	}

	Stream::Stream(const std::shared_ptr<pvd::Application> &application, StreamSourceType source_type)
		: info::Stream(*(std::static_pointer_cast<info::Application>(application)), source_type),
		  _application(application)
	{
	}

	Stream::Stream(const std::shared_ptr<pvd::Application> &application, info::stream_id_t stream_id, StreamSourceType source_type)
		: info::Stream((*std::static_pointer_cast<info::Application>(application)), stream_id, source_type),
		  _application(application)
	{
	}

	Stream::Stream(const std::shared_ptr<pvd::Application> &application, const info::Stream &stream_info)
		: info::Stream(stream_info),
		  _application(application)
	{
	}

	Stream::~Stream()
	{
	}

	bool Stream::Start()
	{
		logti("%s/%s(%u) has been started stream", GetApplicationName(), GetName().CStr(), GetId());

		UpdateReconnectTimeToBasetime();

		return true;
	}

	bool Stream::Stop()
	{
		if (GetState() == Stream::State::STOPPED)
		{
			return true;
		}

		logti("%s/%s(%u) has been stopped playing stream", GetApplicationName(), GetName().CStr(), GetId());
		ResetSourceStreamTimestamp();

		// Preserve `TERMINATED`:
		// demoting to `STOPPED` would let the reconnect loop revive a stream
		// that was explicitly terminated (e.g. via API `DELETE`).
		// Other callers reach here in non-terminal states (`PLAYING`/`ERROR`) and still transition to `STOPPED`.
		// Compare-exchange loop closes the TOCTOU window where `Terminate()` lands between a plain
		// load and the assignment: if another thread flips `_state` to `TERMINATED` mid-loop,
		// `compare_exchange_weak` fails, the loop re-reads, sees `TERMINATED`, and exits without
		// demoting.
		auto current = _state.load();

		while ((current != State::TERMINATED) &&
			   (_state.compare_exchange_weak(current, State::STOPPED) == false))
		{
		}

		return true;
	}

	bool Stream::Terminate()
	{
		_state = State::TERMINATED;
		return true;
	}

	// Consider the reconnection time and add it to the base timestamp
	void Stream::UpdateReconnectTimeToBasetime()
	{
		ov::ScopedLock lock(_source_stream_timestamp_mutex);

		auto last_pkt_received_time_us = _last_pkt_received_time_us.load();
		if (last_pkt_received_time_us >= 0)
		{
			int64_t current_time_us = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			int64_t reconnection_time_us = current_time_us - last_pkt_received_time_us;

			logti("Time taken to reconnect is %" PRId64 " milliseconds. add to the basetime", reconnection_time_us / 1000);

			_base_timestamp_us += reconnection_time_us;
		}
	}

	const char *Stream::GetApplicationTypeName()
	{
		if (GetApplication() == nullptr)
		{
			return "Unknown";
		}

		return GetApplication()->GetApplicationTypeName();
	}

	int64_t Stream::GetCurrentTimestampMs()
	{
		ov::LockGuard lock(_timestamp_mutex);

		// Not yet started
		if (_last_media_timestamp_ms == -1)
		{
			_max_generated_timestamp_ms = -1;
			return -1;
		}

		int64_t current_estimated_ts = _last_media_timestamp_ms + _elapsed_from_last_media_timestamp.Elapsed();
		if (current_estimated_ts <= _max_generated_timestamp_ms)
		{
			current_estimated_ts = _max_generated_timestamp_ms + 1;
			logti("%s/%s(%u) Adjust current estimated timestamp to avoid going backward - last_media_timestamp_ms: %" PRId64 ", elapsed_from_last_media_timestamp: %" PRId64 ", adjusted_timestamp: %" PRId64 " ms",
			GetApplicationName(), GetName().CStr(), GetId(),
			_last_media_timestamp_ms, _elapsed_from_last_media_timestamp.Elapsed(), current_estimated_ts);
		}

		_max_generated_timestamp_ms = current_estimated_ts;

		return _max_generated_timestamp_ms;
	}

	bool Stream::ClaimEventTimestampMs(int64_t timestamp_ms)
	{
		ov::LockGuard lock(_timestamp_mutex);

		if (timestamp_ms <= _last_event_timestamp_ms)
		{
			return false;
		}

		_last_event_timestamp_ms = timestamp_ms;

		return true;
	}

	void Stream::UpdateLastTimestampStat(const std::shared_ptr<const MediaTrack> &track, const std::shared_ptr<const MediaPacket> &packet)
	{
		if (track == nullptr ||
			(track->GetMediaType() != cmn::MediaType::Video && track->GetMediaType() != cmn::MediaType::Audio))
		{
			return;
		}

		// dts, because packets arrive in decode order so it is monotonic even
		// with B-frames; a source that leaves dts unset falls back to pts
		int64_t source_timestamp = (packet->GetDts() >= 0) ? packet->GetDts() : packet->GetPts();
		double timescale = track->GetTimeBase().GetTimescale();
		if (source_timestamp < 0 || timescale <= 0)
		{
			return;
		}

		int64_t media_timestamp_ms = static_cast<int64_t>(source_timestamp / timescale * 1000.0);

		// A restart is a track going backward against its own previous position.
		// Comparing against the newest position over all tracks instead would
		// make a permanently lagging track look like a restart on every packet.
		bool track_restarted = false;
		{
			std::lock_guard<std::mutex> track_lock(_track_timestamp_guard);
			auto it = _last_track_timestamp_ms.find(track->GetId());
			if (it != _last_track_timestamp_ms.end())
			{
				track_restarted = ((it->second - media_timestamp_ms) >= kClockReanchorThresholdMs);
				it->second = media_timestamp_ms;
			}
			else
			{
				_last_track_timestamp_ms.emplace(track->GetId(), media_timestamp_ms);
			}
		}

		// Most packets do not advance the clock (only the leading track does);
		// they must not pay for the mutex
		if (track_restarted == false && media_timestamp_ms <= _last_media_timestamp_ms_hint.load(std::memory_order_relaxed))
		{
			return;
		}

		int64_t previous_ms = -1;
		{
			ov::LockGuard lock(_timestamp_mutex);

			// The clock is the newest position over every media track, so a
			// lagging track cannot pull it backward. A track that restarted
			// lower re-anchors it instead.
			if (media_timestamp_ms > _last_media_timestamp_ms || track_restarted == true)
			{
				previous_ms = _last_media_timestamp_ms;
				_last_media_timestamp_ms = media_timestamp_ms;
				_last_media_timestamp_ms_hint.store(media_timestamp_ms, std::memory_order_relaxed);
				_elapsed_from_last_media_timestamp.Restart();
			}

			// A re-anchor discards the timeline, and the positions handed out on
			// it go with it: keeping them would stamp every event far ahead of
			// the media for the life of the stream.
			if (track_restarted == true)
			{
				_max_generated_timestamp_ms = -1LL;
				_last_event_timestamp_ms = -1LL;
			}
		}

		if (track_restarted == true && previous_ms >= 0)
		{
			logti("%s/%s(%u) Track %u restarted %" PRId64 " ms back; the stream clock is re-anchored to %" PRId64 " ms",
				  GetApplicationName(), GetName().CStr(), GetId(), track->GetId(), previous_ms - media_timestamp_ms, media_timestamp_ms);
		}
	}

	bool Stream::SendDataFrame(int64_t timestamp_in_ms, int64_t duration, const cmn::BitstreamFormat &format, const cmn::PacketType &packet_type, const std::shared_ptr<ov::Data> &frame, bool urgent, bool internal, const MediaPacketFlag packet_flag)
	{
		if (frame == nullptr)
		{
			return false;
		}

		auto data_track = GetFirstTrackByType(cmn::MediaType::Data);
		if (data_track == nullptr)
		{
			logte("Data track is not found. %s/%s(%u)", GetApplicationName(), GetName().CStr(), GetId());
			return false;
		}

		if (timestamp_in_ms == -1)
		{
			timestamp_in_ms = GetCurrentTimestampMs();
			if (timestamp_in_ms == -1)
			{
				logte("Could not send data frame. %s/%s(%u) - Media is not started yet", GetApplicationName(), GetName().CStr(), GetId());
				return false;
			}

#if DEBUG
			{
				ov::LockGuard lock(_timestamp_mutex);
				logtt("SendDataFrame - %s/%s(%u) - last_media_timestamp_ms: %" PRId64 ", elapsed_from_last_media_timestamp: %" PRId64 ", timestamp: %" PRId64 " ms",
					  GetApplicationName(), GetName().CStr(), GetId(),
					  _last_media_timestamp_ms, _elapsed_from_last_media_timestamp.Elapsed(), timestamp_in_ms);
			}
#endif	// DEBUG
		}

		// The requested position goes out as-is; whoever consumes the event
		// settles a position the media has already passed
		auto timestamp_in_tb = static_cast<int64_t>(timestamp_in_ms * data_track->GetTimeBase().GetTimescale() / 1000.0);

		auto event_message = std::make_shared<MediaPacket>(cmn::MediaType::Data,
															data_track->GetId(),
															frame, 
															timestamp_in_tb,
															timestamp_in_tb,
															duration,
															packet_flag,
															format,
															packet_type);
		event_message->SetHighPriority(urgent);

		// Mark as internal created packet
		// stream_actions.controller, mediarouter_event_generator, etc use this flag to identify internally created packets.
		event_message->SetInternalCreated(internal);

		if (SendFrame(event_message) == false)
		{
			return false;
		}

		return true;
	}

	bool Stream::SendDataFrame(int64_t timestamp, const cmn::BitstreamFormat &format, const cmn::PacketType &packet_type, const std::shared_ptr<ov::Data> &frame, bool urgent, bool internal, const MediaPacketFlag packet_flag)
	{
		return SendDataFrame(timestamp, -1, format, packet_type, frame, urgent, internal, packet_flag);
	}

	bool Stream::SendSubtitleFrame(const ov::String &label, int64_t timestamp_in_ms, int64_t duration_ms, const cmn::BitstreamFormat &format, const std::shared_ptr<ov::Data> &frame, bool urgent)
	{
		if (frame == nullptr)
		{
			return false;
		}

		auto subtitle_track = GetTrackByLabel(label);
		if (subtitle_track == nullptr)
		{
			logte("Subtitle label(%s) is not found. %s/%s(%u)", label.CStr(), GetApplicationName(), GetName().CStr(), GetId());
			return false;
		}

		if (timestamp_in_ms == -1)
		{
			timestamp_in_ms = GetCurrentTimestampMs();
			if (timestamp_in_ms == -1)
			{
				logte("Could not send subtitle frame. %s/%s(%u) - Media is not started yet", GetApplicationName(), GetName().CStr(), GetId());
				return false;
			}
		}

		auto timestamp_in_tb = static_cast<int64_t>(timestamp_in_ms * subtitle_track->GetTimeBase().GetTimescale() / 1000.0);
		auto duration_in_tb = static_cast<int64_t>(duration_ms * subtitle_track->GetTimeBase().GetTimescale() / 1000.0);

		auto subtitle_message = std::make_shared<MediaPacket>(cmn::MediaType::Subtitle,
															subtitle_track->GetId(),
															frame, 
															timestamp_in_tb,
															timestamp_in_tb,
															duration_in_tb,
															MediaPacketFlag::Key,
															cmn::BitstreamFormat::WebVTT,
															cmn::PacketType::RAW);
		subtitle_message->SetHighPriority(urgent);
		
		return SendFrame(subtitle_message);
	}

	bool Stream::SendEvent(const std::shared_ptr<MediaEvent> &event)
	{
		if (event == nullptr)
		{
			return false;
		}

		ProcessEvent(event);

		// Forward
		auto data_track = GetFirstTrackByType(cmn::MediaType::Data);
		if (data_track == nullptr)
		{
			logte("Data track is not found. %s/%s(%u)", GetApplicationName(), GetName().CStr(), GetId());
			return false;
		}

		event->SetTrackId(data_track->GetId());
		event->SetPacketType(cmn::PacketType::EVENT);
		event->SetBitstreamFormat(cmn::BitstreamFormat::OVEN_EVENT);
		event->SetHighPriority(true);

		return SendFrame(event);
	}

	bool Stream::ProcessEvent(const std::shared_ptr<MediaEvent> &event)
	{
		if (event == nullptr)
		{
			return false;
		}

		switch (event->GetCommandType())
		{
			case EventCommand::Type::UpdateSubtitleLanguage:
			{
				auto command = event->GetCommand<EventCommandUpdateLanguage>();
				if (command != nullptr)
				{
					auto track = GetTrackByLabel(command->GetTrackLabel());
					if (track != nullptr)
					{
						// A label change is a new version of the track description
						auto old_language = track->GetLanguage();
						auto new_track = std::make_shared<MediaTrack>(*track);
						new_track->SetLanguage(command->GetLanguage());
						ChangeTrack(new_track);
						logtt("[%s/%s(%u)] Subtitle track language has been updated %s -> %s", GetApplicationName(), GetName().CStr(), GetId(), old_language.CStr(), new_track->GetLanguage().CStr());
					}
				}

				break;
			}
			default:
				// Do nothing
				break;
		}

		return true;
	}

	std::shared_ptr<const ov::Url> Stream::GetRequestedUrl() const
	{
		return _requested_url;
	}

	void Stream::SetRequestedUrl(const std::shared_ptr<ov::Url> &requested_url)
	{
		_requested_url = requested_url;
	}

	std::shared_ptr<const ov::Url> Stream::GetFinalUrl() const
	{
		return _final_url;
	}

	void Stream::SetFinalUrl(const std::shared_ptr<ov::Url> &final_url)
	{
		_final_url = final_url;
	}

	bool Stream::SendFrame(const std::shared_ptr<MediaPacket> &packet)
	{
		if (_application == nullptr)
		{
			return false;
		}

		if (packet->GetPacketType() == cmn::PacketType::Unknown)
		{
			logte("The packet type must be specified. %s/%s(%u)", GetApplicationName(), GetName().CStr(), GetId());
			return false;
		}

		if (packet->GetPacketType() != cmn::PacketType::OVT &&
			packet->GetBitstreamFormat() == cmn::BitstreamFormat::Unknown)
		{
			logte("The bitstream format must be specified. %s/%s(%u)", GetApplicationName(), GetName().CStr(), GetId());
			return false;
		}

		// Attach the config hint of this track, if the provider registered one.
		// The router adopts each hint object once, so re-attaching the same
		// object to every packet costs nothing downstream.
		{
			ov::SharedLockGuard lock(_packet_config_hint_mutex);
			auto hint_it = _packet_config_hints.find(packet->GetTrackId());
			if (hint_it != _packet_config_hints.end())
			{
				packet->SetTrack(hint_it->second);
			}
		}

		// Statistics
		MonitorInstance->IncreaseBytesIn(*GetSharedPtrAs<info::Stream>(), packet->GetDataLength());

		_last_pkt_received_time_us = std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();

		UpdateLastTimestampStat(GetTrack(packet->GetTrackId()), packet);

		return _application->SendFrame(GetSharedPtr(), packet);
	}

	bool Stream::SetState(State state)
	{
		// STOPPED state is only set by calling Stream::Stop()
		if (state == State::STOPPED)
		{
			return false;
		}

		_state = state;
		return true;
	}

	void Stream::ResetSourceStreamTimestamp()
	{
		ov::ScopedLock lock(_source_stream_timestamp_mutex);

		// Set the last timestamp of the highest value of the audio and video tracks
		// In this algorithm, the timestamp of A or V jumps for synchronization.
		// But after testing with a variety of players, this is better.
		auto last_end_timestamp = [this](bool audio_video_only) {
			int64_t last_timestamp = std::numeric_limits<int64_t>::min();
			for (const auto &[track_id, timestamp] : _last_timestamp_us_map)
			{
				auto track = GetTrack(track_id);
				if (!track)
				{
					continue;
				}

				if (audio_video_only && (track->GetMediaType() != cmn::MediaType::Video) && (track->GetMediaType() != cmn::MediaType::Audio))
				{
					continue;
				}

				const auto last_duration_it = _last_duration_us_map.find(track_id);
				int64_t last_duration		= (last_duration_it != _last_duration_us_map.end()) ? last_duration_it->second : 0;
				last_timestamp				= std::max<int64_t>(timestamp + last_duration, last_timestamp);
			}

			return last_timestamp;
		};

		// Data and subtitles can be stamped ahead, such as an event with a start offset,
		// so they decide only for a stream without audio and video
		int64_t last_timestamp = last_end_timestamp(true);
		if (last_timestamp == std::numeric_limits<int64_t>::min())
		{
			last_timestamp = last_end_timestamp(false);
		}

		if (last_timestamp != std::numeric_limits<int64_t>::min())
		{
			_base_timestamp_us = last_timestamp;
		}

		// Initialized start timestamp
		_start_timestamp_us = -1LL;

		_source_timestamp_map.clear();
		_delta_timestamp_tb_map.clear();
		_last_origin_ts_map[0].clear();
		_last_origin_ts_map[1].clear();
		_wraparound_count_map[0].clear();
		_wraparound_count_map[1].clear();

		_rtp_lip_sync_clock.Reset();
		if (_rtp_timestamp_method_fixed == false)
		{
			_rtp_timestamp_method = RtpTimestampCalculationMethod::UNDER_DECISION;
			_first_rtp_received_time.Stop();
		}
	}

	void Stream::RegisterRtpClock(uint32_t track_id, double clock_rate)
	{
		ov::ScopedLock lock(_source_stream_timestamp_mutex);
		_rtp_lip_sync_clock.RegisterRtpClock(track_id, clock_rate);
		if (_rtp_timestamp_method_fixed == false)
		{
			_rtp_timestamp_method = RtpTimestampCalculationMethod::UNDER_DECISION;
			_first_rtp_received_time.Stop();
		}
	}

	void Stream::LatchRtpStartupSnapshots()
	{
		_rtp_lip_sync_clock.LatchStartupSnapshots();
	}

	void Stream::ClearRtpClocks()
	{
		ov::ScopedLock lock(_source_stream_timestamp_mutex);
		_rtp_lip_sync_clock.Clear();
		if (_rtp_timestamp_method_fixed == false)
		{
			_rtp_timestamp_method = RtpTimestampCalculationMethod::UNDER_DECISION;
			_first_rtp_received_time.Stop();
		}
	}

	void Stream::UpdateSenderReportTimestamp(uint32_t track_id, uint32_t msw, uint32_t lsw, uint32_t timestamp)
	{
		_rtp_lip_sync_clock.UpdateSenderReportTime(track_id, msw, lsw, timestamp);
	}

	bool Stream::DecideRtpTimestampMethodIfReady(bool start_wait_timer)
	{
		ov::ScopedLock lock(_source_stream_timestamp_mutex);

		if (_rtp_timestamp_method != RtpTimestampCalculationMethod::UNDER_DECISION)
		{
			return true;
		}

		if (GetDirectionType() == DirectionType::PULL)
		{
			// If this stream is type of PullStream, check the property of IgnoreRtcpSRTimestamp.
			auto stream = std::static_pointer_cast<pvd::PullStream>(GetSharedPtr());
			if (stream != nullptr)
			{
				auto props = stream->GetProperties();
				if (props != nullptr && props->IsRtcpSRTimestampIgnored())
				{
					_rtp_timestamp_method = RtpTimestampCalculationMethod::SINGLE_DELTA;
					return true;
				}
			}
		}

		if (GetTimestampMode() != TimestampMode::Original &&
			(GetMediaTrackCount(cmn::MediaType::Video) + GetMediaTrackCount(cmn::MediaType::Audio)) == 1)
		{
			logti("Since this stream has a single track, it computes PTS alone without RTCP SR.");
			_rtp_timestamp_method = RtpTimestampCalculationMethod::SINGLE_DELTA;
			return true;
		}

		if (_rtp_lip_sync_clock.IsEnabled() == true)
		{
			logti("Since this stream has received an RTCP SR, it counts the PTS with the SR.");
			_rtp_timestamp_method = RtpTimestampCalculationMethod::WITH_RTCP_SR;
			return true;
		}

		if (_first_rtp_received_time.IsStart() && _first_rtp_received_time.Elapsed() > _rtcp_sr_wait_timeout_ms)
		{
			logtw("Since the RTCP SR was not received within 3 seconds, the PTS is calculated for each track without RTCP SR. (Lip-Sync may be out of sync)");
			_rtp_timestamp_method = RtpTimestampCalculationMethod::SINGLE_DELTA;
			return true;
		}

		if (start_wait_timer && _first_rtp_received_time.IsStart() == false)
		{
			logtw("Wait for RTCP SR for 3 seconds before starting the stream.");
			_first_rtp_received_time.Start();
		}

		return false;
	}

	std::optional<int64_t> Stream::PeekRtpTimestampUs(uint32_t track_id, uint32_t rtp_timestamp)
	{
		const auto track = GetTrack(track_id);
		if (track == nullptr)
		{
			return std::nullopt;
		}

		auto pts_opt = _rtp_lip_sync_clock.PeekPTS(track_id, rtp_timestamp);
		if (pts_opt.has_value() == false)
		{
			return std::nullopt;
		}

		constexpr int64_t AV_TIME_BASE = 1000000;
		const auto &timebase = track->GetTimeBase();
		const int64_t us_scale = AV_TIME_BASE * timebase.GetNum();
		const int64_t track_scale = timebase.GetDen();
		if (track_scale <= 0)
		{
			return std::nullopt;
		}

		return Rescale(static_cast<int64_t>(*pts_opt), us_scale, track_scale);
	}

	void Stream::SeedStartTimestampUsIfUnset(int64_t start_timestamp_us)
	{
		if (start_timestamp_us < 0 || GetTimestampMode() == TimestampMode::Original)
		{
			return;
		}

		ov::ScopedLock lock(_source_stream_timestamp_mutex);
		if (_start_timestamp_us == -1LL)
		{
			_start_timestamp_us = start_timestamp_us;
		}
	}

	bool Stream::AdjustRtpTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp, int64_t &adjusted_timestamp)
	{
		int64_t adjusted_dts = 0;
		return AdjustRtpTimestamp(track_id, timestamp, max_timestamp, adjusted_timestamp, adjusted_dts, /*cts_offset_tb=*/0, /*allow_non_monotonic_pts=*/false);
	}

	bool Stream::AdjustRtpTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp,
									int64_t &adjusted_pts, int64_t &adjusted_dts,
									int64_t cts_offset_tb, bool allow_non_monotonic_pts)
	{
		if (DecideRtpTimestampMethodIfReady(/*start_wait_timer=*/true) == false)
		{
			return false;
		}

		RtpTimestampCalculationMethod method = GetRtpTimestampMethod();
		if (method == RtpTimestampCalculationMethod::WITH_RTCP_SR)
		{
			auto pts_base = _rtp_lip_sync_clock.CalcPTS(track_id, static_cast<uint32_t>(timestamp), cts_offset_tb, allow_non_monotonic_pts);
			if (pts_base.has_value() == false)
			{
				return false;
			}

			int64_t pts = static_cast<int64_t>(pts_base.value());
			int64_t dts = std::max<int64_t>(0, pts - cts_offset_tb);
			// LipSyncClock already unwraps 32-bit RTP timestamps into monotonic
			// 64-bit ticks, so disable 32-bit wraparound guessing here.
			AdjustTimestampByBase(track_id, pts, dts, std::numeric_limits<int64_t>::max());
			adjusted_pts = pts;
			adjusted_dts = dts;
		}
		else if (method == RtpTimestampCalculationMethod::SINGLE_DELTA)
		{
			int64_t initial_pts = std::max<int64_t>(0, cts_offset_tb);
			adjusted_pts = AdjustTimestampByDelta(track_id, timestamp, max_timestamp, initial_pts, allow_non_monotonic_pts);
			adjusted_dts = std::max<int64_t>(0, adjusted_pts - cts_offset_tb);
		}
		else
		{
			return false;
		}

		return true;
	}

	// Zero-based or SystemClock-based timestamp mode
	// This keeps the pts value of the input track (only the start value<base_timestamp> is different), meaning that this value can be used for A/V sync.
	// returns adjusted PTS and parameter PTS and DTS are also adjusted.
	int64_t Stream::AdjustTimestampByBase(uint32_t track_id, int64_t &pts, int64_t &dts, int64_t max_timestamp, int64_t duration)
	{
		const auto track = GetTrack(track_id);

		if (track == nullptr)
		{
			return -1LL;
		}

		constexpr const int64_t AV_TIME_BASE = 1000000;
		const auto wraparound_ts_threshold	 = max_timestamp / 2;
		const auto &timebase				 = track->GetTimeBase();
		const int64_t num_tb				 = timebase.GetNum();  // e.g., 1
		const int64_t den_tb				 = timebase.GetDen();  // e.g., 48000

		// NOTE: `track_scale` is originally supposed to be calculated as `den_tb/num_tb`,
		// but in `Rescale()`, to improve the accuracy of integer operations,
		// instead of dividing in `track_scale`, `num_tb` is multiplied in `us_scale`.
		const auto us_scale					 = AV_TIME_BASE * num_tb;
		const auto &track_scale				 = den_tb;	// An alias of `den_tb` for clarity

		ov::ScopedLock lock(_source_stream_timestamp_mutex);

		// 1. Get the start timestamp and base timebase of this stream.
		if (_start_timestamp_us == -1LL)
		{
			_start_timestamp_us = Rescale(dts, us_scale, track_scale);

			// for debugging
			logtt("[%s/%s(%d)] Get start timestamp of stream. track:%u, ts:%" PRId64 " (%" PRId64 "/%" PRId64 ") (%" PRId64 " us)",
				  (_application != nullptr) ? _application->GetVHostAppName().CStr() : "Unknown",
				  GetName().CStr(), GetId(),
				  track_id,
				  dts, num_tb, den_tb,
				  _start_timestamp_us);
		}

		int64_t start_timestamp_tb = Rescale(_start_timestamp_us, track_scale, us_scale);

		// 2. Make the base timestamp
		if (_base_timestamp_us == -1)
		{
			switch (GetTimestampMode())
			{
				case TimestampMode::Original:
					_base_timestamp_us = Rescale(dts, us_scale, track_scale);  // Original timestamp starts from original PTS
					break;
				case TimestampMode::Auto:
				case TimestampMode::ZeroBased:
				default:
					_base_timestamp_us = 0;	 // Default to 0
					break;
			}
		}

		const int64_t base_ts_tb = Rescale(_base_timestamp_us, track_scale, us_scale);

		// 3. Calculate PTS/DTS (base_timestamp + (pts - start_timestamp))
		int64_t final_pts_tb	 = base_ts_tb + (pts - start_timestamp_tb);
		int64_t final_dts_tb	 = base_ts_tb + (dts - start_timestamp_tb);

		// 4. Check wrap around and adjust PTS/DTS

		// For PTS
		auto &origin_pts_map	 = _last_origin_ts_map[0];
		{
			// Initialize wraparound count for PTS
			auto &pts_wrap			 = _wraparound_count_map[0][track_id];

			// PTS is not sequential. Therefore, the PTS may wrap around and return again.
			const auto origin_pts_it = origin_pts_map.find(track_id);
			if (origin_pts_it != origin_pts_map.end())
			{
				// Check if wrap arounded or reverse wrap arounded
				const auto last_origin_pts = origin_pts_it->second;
				if ((last_origin_pts - pts) > wraparound_ts_threshold)
				{
					pts_wrap++;
					logti("[PTS] Wrap around detected. track:%d", track_id);
				}
				else if ((pts - last_origin_pts) > wraparound_ts_threshold)
				{
					if (pts_wrap > 0)
					{
						pts_wrap--;
						logti("[PTS] Reverse wrap around detected. It could be caused by b-frames. track:%d", track_id);
					}
				}
			}

			final_pts_tb += pts_wrap * max_timestamp;
		}

		// For DTS
		auto &origin_dts_map = _last_origin_ts_map[1];
		{
			// Initialize wraparound count for DTS
			auto &dts_wrap			 = _wraparound_count_map[1][track_id];

			const auto origin_dts_it = origin_dts_map.find(track_id);
			if (origin_dts_it != origin_dts_map.end())
			{
				const auto last_origin_dts = origin_dts_it->second;
				if ((last_origin_dts - dts) > wraparound_ts_threshold)
				{
					dts_wrap++;
					logti("[DTS] Wrap around detected. track:%d", track_id);
				}
			}

			final_dts_tb += dts_wrap * max_timestamp;
		}

		if (GetTimestampMode() != TimestampMode::Original)
		{
			final_pts_tb = std::max<int64_t>(0, final_pts_tb);
			final_dts_tb = std::max<int64_t>(0, final_dts_tb);
		}

#if 0
		// for debugging
		int64_t pts_s = rescale(final_pts_tb, 1 * tb_num, tb_den);
		int64_t dts_s = rescale(final_dts_tb, 1 * tb_num, tb_den);
		logti("[%s/%s(%d)] track:%3d, pts (in : %8lld -> out : %8lld (%8llds)), dts (in : %8lld -> out : %8lld (%8llds)), tb:%d/%d / starttime:%" PRId64 " (%" PRId64 " us), basetime:%" PRId64 " (%" PRId64 " us)",
				_application->GetVHostAppName().CStr(), GetName().CStr(), GetId(), track_id,
				pts, final_pts_tb, pts_s,
				dts, final_dts_tb, dts_s,
				track->GetTimeBase().GetNum(), track->GetTimeBase().GetDen(),
				start_timestamp_tb, _start_timestamp_us, base_ts_tb, _base_timestamp_us);
#endif

		// 5. Update last timestamp ( Managed in microseconds )
		origin_pts_map[track_id]		 = pts;
		origin_dts_map[track_id]		 = dts;

		_last_timestamp_us_map[track_id] = Rescale(final_dts_tb, us_scale, track_scale);
		_last_duration_us_map[track_id]	 = Rescale(duration, us_scale, track_scale);

		pts								 = final_pts_tb;
		dts								 = final_dts_tb;

		return pts;
	}

	int64_t Stream::GetBaseTimestamp(uint32_t track_id)
	{
		auto track = GetTrack(track_id);
		if (track == nullptr)
		{
			return -1LL;
		}

		int64_t base_timestamp = 0;
		{
			ov::ScopedLock lock(_source_stream_timestamp_mutex);
			if (_base_timestamp_us != -1)
			{
				base_timestamp = _base_timestamp_us;
			}
		}

		auto base_timestamp_tb = (base_timestamp * track->GetTimeBase().GetTimescale() / 1000000);

		return base_timestamp_tb;
	}

	// This is a method of generating a PTS with an increment value (delta) when it cannot be used as a PTS because the start value of the timestamp is random like the RTP timestamp.
	int64_t Stream::AdjustTimestampByDelta(uint32_t track_id, int64_t timestamp, int64_t max_timestamp,
										   int64_t initial_timestamp, bool allow_non_monotonic_pts)
	{
		const auto track = GetTrack(track_id);
		ov::ScopedLock lock(_source_stream_timestamp_mutex);

		constexpr int64_t AV_TIME_BASE = 1000000;
		int64_t us_scale = AV_TIME_BASE;
		int64_t track_scale = AV_TIME_BASE;
		if (track != nullptr && track->GetTimeBase().GetDen() > 0 && track->GetTimeBase().GetNum() > 0)
		{
			us_scale = AV_TIME_BASE * track->GetTimeBase().GetNum();
			track_scale = track->GetTimeBase().GetDen();
		}

		int64_t curr_timestamp_tb = 0;
		auto delta_it = _delta_timestamp_tb_map.find(track_id);
		if (delta_it != _delta_timestamp_tb_map.end())
		{
			curr_timestamp_tb = delta_it->second;
		}
		else
		{
			int64_t resume_us = -1;
			if (_base_timestamp_us != -1)
			{
				resume_us = std::max(resume_us, _base_timestamp_us);
			}
			auto last_us_it = _last_timestamp_us_map.find(track_id);
			if (last_us_it != _last_timestamp_us_map.end())
			{
				resume_us = std::max(resume_us, last_us_it->second);
			}

			if (resume_us >= 0)
			{
				curr_timestamp_tb = Rescale(resume_us, track_scale, us_scale) + initial_timestamp;
			}
			else
			{
				curr_timestamp_tb = initial_timestamp;
			}
		}

		auto delta = GetDeltaTimestamp(track_id, timestamp, max_timestamp, allow_non_monotonic_pts);
		curr_timestamp_tb += delta;

		_delta_timestamp_tb_map[track_id] = curr_timestamp_tb;

		int64_t dts_tb = std::max<int64_t>(0, curr_timestamp_tb - initial_timestamp);
		int64_t dts_us = Rescale(dts_tb, us_scale, track_scale);
		auto &stored_last_us = _last_timestamp_us_map[track_id];
		stored_last_us = std::max(stored_last_us, dts_us);

		return curr_timestamp_tb;
	}

	int64_t Stream::GetDeltaTimestamp(uint32_t track_id, int64_t timestamp, int64_t max_timestamp, bool allow_non_monotonic_pts)
	{
		// First timestamp
		if (_source_timestamp_map.find(track_id) == _source_timestamp_map.end())
		{
			logtt("New track timestamp(%u) : curr(%" PRId64 ")", track_id, timestamp);
			_source_timestamp_map[track_id] = timestamp;

			// Start with zero
			return 0;
		}

		if (allow_non_monotonic_pts && max_timestamp == std::numeric_limits<uint32_t>::max())
		{
			int32_t signed_delta = static_cast<int32_t>(
				static_cast<uint32_t>(timestamp) - static_cast<uint32_t>(_source_timestamp_map[track_id]));
			_source_timestamp_map[track_id] = timestamp;
			return static_cast<int64_t>(signed_delta);
		}

		int64_t delta = 0;

		// Wrap around or change source
		if (timestamp < _source_timestamp_map[track_id])
		{
			// If the last timestamp exceeds 99.99%, it is judged to be wrapped around.
			if (_source_timestamp_map[track_id] > ((double)max_timestamp * 99.99) / 100)
			{
				logtt("Wrapped around(%u) : last(%" PRId64 ") curr(%" PRId64 ")", track_id, _source_timestamp_map[track_id], timestamp);
				delta = (max_timestamp - _source_timestamp_map[track_id]) + timestamp;
			}
			// Otherwise, the source might be changed. (restarted)
			else
			{
				logtt("Source changed(%u) : last(%" PRId64 ") curr(%" PRId64 ")", track_id, _source_timestamp_map[track_id], timestamp);
				delta = 0;
			}
		}
		else
		{
			delta = timestamp - _source_timestamp_map[track_id];
		}

		_source_timestamp_map[track_id] = timestamp;
		return delta;
	}

	// The source behind this stream has changed (e.g. the next scheduled item,
	// a pull failover): re-base the source timestamps so playback continues
	// seamlessly. A content change travels with the packets as a new track
	// version. The track layout must not change; only the configuration of
	// existing tracks may.
	void Stream::OnSourceChanged()
	{
		ResetSourceStreamTimestamp();

		logti("%s/%s(%u) source has changed", GetApplicationName(), GetName().CStr(), GetId());
		logti("%s", GetInfoString().CStr());
	}

	void Stream::UpdatePacketConfigHint(const std::shared_ptr<MediaTrack> &track)
	{
		if (track->GetMediaType() != cmn::MediaType::Video &&
			track->GetMediaType() != cmn::MediaType::Audio &&
			track->GetMediaType() != cmn::MediaType::Subtitle)
		{
			return;
		}

		ov::ScopedLock lock(_packet_config_hint_mutex);
		_packet_config_hints[track->GetId()] = track;
	}

	bool Stream::ChangeTrack(const std::shared_ptr<MediaTrack> &new_track)
	{
		auto ex_track = GetTrack(new_track->GetId());
		if (ex_track == nullptr)
		{
			logte("%s/%s(%u) Track(%d) does not exist. ChangeTrack only replaces an existing track",
				  GetApplicationName(), GetName().CStr(), GetId(), new_track->GetId());
			return false;
		}

		if (ex_track->GetCodecId() != cmn::MediaCodecId::None &&
			new_track->GetCodecId() != ex_track->GetCodecId())
		{
			logti("%s/%s(%u) Track(%d) codec has changed (%s -> %s)",
				  GetApplicationName(), GetName().CStr(), GetId(), new_track->GetId(),
				  cmn::GetCodecIdString(ex_track->GetCodecId()), cmn::GetCodecIdString(new_track->GetCodecId()));
		}

		// Runtime statistics are keyed by the track id on the stream, so they
		// survive the replacement without any hand-over
		new_track->SetVersion(ex_track->GetVersion() + 1);
		UpdateTrack(new_track);
		UpdatePacketConfigHint(new_track);

		return true;
	}
}  // namespace pvd
