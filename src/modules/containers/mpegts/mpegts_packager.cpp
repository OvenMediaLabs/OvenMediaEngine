//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2024 AirenSoft. All rights reserved.
//
//==============================================================================
#include "mpegts_packager.h"

#include <algorithm>
#include "mpegts_private.h"

#include <cmath>

#include <base/modules/data_format/cue_event/cue_event.h>

namespace mpegts
{
    Packager::Packager(const ov::String &packager_id, const Config &config)
    {
        _packager_id = packager_id;
        _config = config;
		_last_segment_id = config.initial_segment_number;
		_next_target_duration_ms = config.target_duration_ms;

		// EXT-X-TARGETDURATION is the target duration rounded to whole seconds
		// (at least 1 s per RFC 8216 4.3.3.1), and every segment must round to
		// it as well; leave 50 ms of frame room.
		const double target_duration_s = std::max(1.0, std::round(static_cast<double>(config.target_duration_ms) / 1000.0));
		_segment_limit_ms = (target_duration_s * 1000.0 + 500.0) - 50.0;

		// Until the main track is known, the cadence is the configured duration
		SetCutCadenceMs(config.target_duration_ms, 0.0);
    }

    Packager::~Packager()
    {
		if (_config.dvr_storage_path.IsEmpty() == false)
		{
			auto dvr_path = GetDvrStoragePath();
			// Remove directory
			if (ov::DeleteDirectories(dvr_path))
			{
				logti("Deleted temp directory for HLS DVR : %s", dvr_path.CStr());
			}
		}
    }

    const Packager::Config &Packager::GetConfig() const
    {
        return _config;
    }

	bool Packager::AddSink(const std::shared_ptr<PackagerSink> &sink)
	{
		if (sink == nullptr)
		{
			logte("sink is nullptr");
			return false;
		}

		_sinks.push_back(sink);
		return true;
	}

    int64_t Packager::GetNextSegmentId()
    {
        return _last_segment_id ++;
    }

    std::shared_ptr<ov::Data> Packager::MergeTsPacketData(const std::vector<std::shared_ptr<mpegts::Packet>> &ts_packets)
    {
        auto data = std::make_shared<ov::Data>(SEGMENT_BUFFER_SIZE);

        for (const auto &ts_packet : ts_packets)
        {
            data->Append(ts_packet->GetData());
        }

        return data;
    }
    
    std::shared_ptr<const MediaTrack> Packager::GetMediaTrack(uint32_t track_id) const
    {
        auto it = _media_tracks.find(track_id);
        if (it == _media_tracks.end())
        {
            return nullptr;
        }

        return it->second;
    }

    std::shared_ptr<SampleBuffer> Packager::GetSampleBuffer(uint32_t track_id) const
    {
        auto it = _sample_buffers.find(track_id);
        if (it == _sample_buffers.end())
        {
            return nullptr;
        }

        return it->second;
    }

    void Packager::OnPsi(const std::vector<std::shared_ptr<const MediaTrack>> &tracks, const std::vector<std::shared_ptr<mpegts::Packet>> &psi_packets)
    {
		logtt("OnPsi %zu tracks", tracks.size());

        for (const auto &track : tracks)
        {   
            if (track->GetMediaType() != cmn::MediaType::Video && track->GetMediaType() != cmn::MediaType::Audio && track->GetMediaType() != cmn::MediaType::Data)
            {
                logte("[%s] Unsupported media type (%s) in Mpeg-2 TS Packager", _packager_id.CStr(), cmn::GetMediaTypeString(track->GetMediaType()));
                continue;
            }

            _media_tracks.emplace(track->GetId(), track);

            if (_main_track_id == UINT32_MAX && track->GetMediaType() != cmn::MediaType::Data)
            {
                _main_track_id = track->GetId();
            }

            if (track->GetMediaType() == cmn::MediaType::Video)
            {
                _main_track_id = track->GetId();
            }

            // Create SampleBuffer
            _sample_buffers.emplace(track->GetId(), std::make_shared<SampleBuffer>(track));
        }

		// Video cuts only at keyframes, so the real cadence follows its interval
		auto main_track_it = _media_tracks.find(_main_track_id);
		if (main_track_it != _media_tracks.end() && main_track_it->second->GetMediaType() == cmn::MediaType::Video)
		{
			SetCutCadenceMs(_config.target_duration_ms, main_track_it->second->GetKeyframeIntervalDurationMs());
		}

        _psi_packets = psi_packets;
        _psi_packet_data = MergeTsPacketData(psi_packets);

        _codecs_parameter = MakeCodecsParameter();
    }

	void Packager::Flush()
	{
		auto sample_buffer = GetSampleBuffer(_main_track_id);
		if (sample_buffer == nullptr)
		{
			return;
		}

		sample_buffer->MarkSegmentBoundary();

		CreateSegmentIfReady(true);
	}

	ov::String Packager::MakeCodecsParameter() const
	{
		ov::String video_codecs;
		ov::String audio_codecs;

		for (const auto &track_it : _media_tracks)
		{
			const auto &track = track_it.second;
			if (track->GetMediaType() == cmn::MediaType::Video && video_codecs.IsEmpty() == true)
			{
				video_codecs = track->GetCodecsParameter();
			}
			else if (track->GetMediaType() == cmn::MediaType::Audio && audio_codecs.IsEmpty() == true)
			{
				audio_codecs = track->GetCodecsParameter();
			}
		}

		ov::String result = video_codecs;
		if (audio_codecs.IsEmpty() == false)
		{
			if (result.IsEmpty() == false)
			{
				result += ",";
			}
			result += audio_codecs;
		}

		return result;
	}

	bool Packager::UpdateTrack(const std::shared_ptr<const MediaTrack> &media_track)
	{
		if (media_track == nullptr)
		{
			return false;
		}

		auto it = _media_tracks.find(media_track->GetId());
		if (it == _media_tracks.end())
		{
			logtw("[%s] Track(%u) is not part of this packager, cannot update", _packager_id.CStr(), media_track->GetId());
			return false;
		}

		if (media_track->GetId() == _main_track_id)
		{
			// Main track (video, or the sole track): close the current content into its
			// own segment right away so that the pre-change tail keeps the old codecs
			// and PSI (the swap happens after the flush). The new content starts at the
			// new track's first key frame, which the packetizer key-frame gate ensures.
			auto main_sample_buffer = GetSampleBuffer(_main_track_id);
			bool has_buffered_content = (main_sample_buffer != nullptr && main_sample_buffer->GetCurrentDurationMs() > 0.0);
			if (has_buffered_content == true)
			{
				Flush();
			}

			it->second = media_track;
			auto sample_buffer = GetSampleBuffer(media_track->GetId());
			if (sample_buffer != nullptr)
			{
				sample_buffer->SetTrack(media_track);
			}
			_codecs_parameter = MakeCodecsParameter();

			// A change before any content is produced only establishes the initial
			// configuration, so it is not a discontinuity. Otherwise start a new
			// generation; an own cut supersedes a pending propagated one.
			_last_keyframe_dts.reset();
			_longest_keyframe_interval_ms = 0.0;
			_previous_longest_keyframe_interval_ms = 0.0;
			if (has_buffered_content == true || _last_segment_id > _config.initial_segment_number)
			{
				_track_config_generation++;
				_pending_cut_timestamp_ms = -1.0;
				_last_boundary_timestamp_ms = GetLastSampleEndTimestampMs();
			}
		}
		else
		{
			// Secondary track (audio) on a muxed packager: cutting now would split the
			// video mid-GOP. Swap the reference and request a key-frame-aligned cut. The
			// audio codec is AAC either way, so the PMT is unchanged. The cut is
			// deduplicated against a concurrent main-track change (item switch), and a
			// following main-track update supersedes it, so a video+audio switch yields
			// a single discontinuity regardless of the order the changes arrive.
			it->second = media_track;
			auto sample_buffer = GetSampleBuffer(media_track->GetId());
			if (sample_buffer != nullptr)
			{
				sample_buffer->SetTrack(media_track);
			}
			_codecs_parameter = MakeCodecsParameter();

			// Request an aligned cut once content has started (a segment exists or the
			// main track has buffered samples), matching the main-track path. This
			// covers a change during the first segment's buffering window, which would
			// otherwise land inside that segment without a discontinuity boundary.
			auto main_sample_buffer = GetSampleBuffer(_main_track_id);
			bool has_content = (_last_segment_id > _config.initial_segment_number) ||
							   (main_sample_buffer != nullptr && main_sample_buffer->GetCurrentDurationMs() > 0.0);
			if (has_content == true)
			{
				RequestCutForDiscontinuity(GetLastSampleEndTimestampMs());
			}
		}

		return true;
	}

	void Packager::RequestCutForDiscontinuity(double boundary_timestamp_ms)
	{
		// Ignore a boundary within one segment of the last handled one. This absorbs
		// reciprocal propagation when multiple tracks change together.
		if (_last_boundary_timestamp_ms >= 0.0 &&
			std::abs(boundary_timestamp_ms - _last_boundary_timestamp_ms) <= static_cast<double>(_config.target_duration_ms))
		{
			return;
		}

		if (_pending_cut_timestamp_ms < 0.0 || boundary_timestamp_ms < _pending_cut_timestamp_ms)
		{
			_pending_cut_timestamp_ms = boundary_timestamp_ms;
		}
	}

	double Packager::GetLastSampleEndTimestampMs() const
	{
		return _last_sample_end_timestamp_ms;
	}

	bool Packager::HasTrack(uint32_t track_id) const
	{
		return _media_tracks.find(track_id) != _media_tracks.end();
	}

	std::shared_ptr<base::modules::Segment> Packager::GetSegment(int64_t segment_id) const
	{
		{
			std::shared_lock<std::shared_mutex> lock(_segments_guard);
			auto it = _segments.find(segment_id);
			if (it != _segments.end())
			{
				return it->second;
			}
		}

		{
			std::shared_lock<std::shared_mutex> lock(_file_stored_segments_guard);
			auto it = _file_stored_segments.find(segment_id);
			if (it != _file_stored_segments.end())
			{
				return it->second;
			}
		}

		{
			std::shared_lock<std::shared_mutex> lock(_retained_segments_guard);
			auto it = _retained_segments.find(segment_id);
			if (it != _retained_segments.end())
			{
				return it->second;
			}
		}

		return nullptr;
	}

	std::shared_ptr<base::modules::Segment> Packager::GetLastSegment() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		if (_segments.empty())
		{
			return nullptr;
		}

		return _segments.rbegin()->second;
	}

	uint64_t Packager::GetSegmentCount() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		return static_cast<uint64_t>(_segments.size());
	}

	int64_t Packager::GetLastSegmentNumber() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		if (_segments.empty())
		{
			return -1;
		}

		return _segments.rbegin()->first;
	}

	std::shared_ptr<const ov::Data> Packager::GetSegmentData(int64_t segment_id) const
	{
		auto segment = GetSegment(segment_id);
		if (segment == nullptr)
		{
			return nullptr;
		}

		return segment->GetData();
	}

    void Packager::OnFrame(const std::shared_ptr<const MediaPacket> &media_packet, const std::shared_ptr<const ov::Data> &ts_data)
    {
       //logtt("OnFrame track_id %u", media_packet->GetTrackId());

        auto track_id = media_packet->GetTrackId();
        auto track = GetMediaTrack(track_id);

        auto sample_buffer = GetSampleBuffer(track_id);
        if (track == nullptr || sample_buffer == nullptr)
        {
            logte("[%s] SampleBuffer is not found for track_id %u", _packager_id.CStr(), track_id);
            return;
        }

		auto sample = mpegts::Sample(media_packet, ts_data, track->GetTimeBase().GetTimescale());

		if (track_id == _main_track_id)
		{
			bool is_video_keyframe = (media_packet->GetMediaType() == cmn::MediaType::Video && media_packet->IsKeyFrame());
			if (is_video_keyframe == true)
			{
				if (_last_keyframe_dts.has_value() == true && sample._dts > *_last_keyframe_dts)
				{
					double interval_ms = static_cast<double>(sample._dts - *_last_keyframe_dts) / TIMEBASE_DBL * 1000.0;
					_longest_keyframe_interval_ms = std::max(_longest_keyframe_interval_ms, interval_ms);
				}
				_last_keyframe_dts = sample._dts;
			}

			bool is_independent = is_video_keyframe ||
								  (media_packet->GetMediaType() == cmn::MediaType::Audio);
			bool boundary_marked = false;

			// A sibling track changed and requested an aligned cut. Apply it at the
			// first independent sample at or after the requested boundary so the new
			// domain starts on a key frame.
			if (_pending_cut_timestamp_ms >= 0.0 && is_independent == true)
			{
				double sample_dts_ms = static_cast<double>(sample._dts) / TIMEBASE_DBL * 1000.0;
				if (sample_dts_ms >= _pending_cut_timestamp_ms)
				{
					// Close the old domain only if it has samples; otherwise the cut
					// merely starts the new generation with the upcoming sample, so no
					// empty 0-duration segment is produced.
					bool has_prior_domain = (_last_segment_id > _config.initial_segment_number);
					if (sample_buffer->GetCurrentDurationMs() > 0.0)
					{
						sample_buffer->MarkSegmentBoundary();
						boundary_marked = true;
						has_prior_domain = true;
					}

					// Only start a new generation when there is a prior domain to be
					// discontinuous from; a cut before any content simply establishes
					// the initial configuration.
					if (has_prior_domain == true)
					{
						_track_config_generation++;
					}
					_longest_keyframe_interval_ms = 0.0;
					_previous_longest_keyframe_interval_ms = 0.0;
					_last_boundary_timestamp_ms = sample_dts_ms;
					_pending_cut_timestamp_ms = -1.0;
					// The cut supersedes a pending forced boundary at this point
					_force_make_boundary = false;
				}
			}

			// sample._dts is "the last dts + sample duration" of the sample_buffer
			if (_force_make_boundary == false && HasMarker(sample._dts) == true)
			{
				logti("[%s] Stream(%s) Track(%u) has a marker at %" PRId64 ", force to create a new boundary", _packager_id.CStr(), _config.stream_id_meta.CStr(), track_id, sample._dts);

				_force_make_boundary = true;
			}

			// End at the current keyframe when waiting another keyframe interval
			// would push the segment past EXT-X-TARGETDURATION's rounding limit.
			// Skipped under wall-clock slot pacing, where every segment number must
			// consume one full target_duration_ms slot on average so numbering never
			// outruns the wall clock across stream restarts.
			double effective_target_duration_ms = _next_target_duration_ms;
			double recent_keyframe_interval_ms = std::max(_longest_keyframe_interval_ms, _previous_longest_keyframe_interval_ms);
			if (_config.wall_clock_slot_pacing == false &&
				media_packet->GetMediaType() == cmn::MediaType::Video &&
				recent_keyframe_interval_ms > 0.0)
			{
				effective_target_duration_ms = std::min(effective_target_duration_ms, _segment_limit_ms - recent_keyframe_interval_ms);
			}

			if (boundary_marked == false &&
				sample_buffer->GetCurrentDurationMs() > 0.0 &&
				((sample_buffer->GetCurrentDurationMs() >= effective_target_duration_ms) || _force_make_boundary == true))
			{
				if (is_video_keyframe == true || media_packet->GetMediaType() == cmn::MediaType::Audio)
				{
					sample_buffer->MarkSegmentBoundary();
					_previous_longest_keyframe_interval_ms = _longest_keyframe_interval_ms;
					_longest_keyframe_interval_ms = 0.0;
					_force_make_boundary = false;
				}
			}
		}

		// Stamp the current configuration generation so the segment inherits the
		// generation of its first sample (used for discontinuity detection)
		sample.generation = _track_config_generation;

        sample_buffer->AddSample(sample);

		if (track_id == _main_track_id)
		{
			_last_sample_end_timestamp_ms = static_cast<double>(sample._dts + sample._duration) / TIMEBASE_DBL * 1000.0;
			SetMediaPositionMs(_last_sample_end_timestamp_ms);
		}

		CreateSegmentIfReady();
    }

    void Packager::CreateSegmentIfReady(bool force_create)
    {
        // Check if the main track has a segment boundary
        auto main_sample_buffer = GetSampleBuffer(_main_track_id);
        if (main_sample_buffer == nullptr)
        {
            logtc("[%s] Stream(%s) SampleBuffer is not found for main track_id %u", _packager_id.CStr(), _config.stream_id_meta.CStr(), _main_track_id);
            return;
        }

		// If the segment duration is too long (twice the target duration), a new segment is forcibly created.
		if (force_create == false && main_sample_buffer->GetTotalAvailableDurationMs() >= _config.target_duration_ms * 3)
		{
			logtw("[%s] Stream(%s) Main Track(%u) has too long duration (%.3f ms, twice the target duration %u ms), force to create a new segment", _packager_id.CStr(), _config.stream_id_meta.CStr(), _main_track_id, main_sample_buffer->GetTotalAvailableDurationMs(), _config.target_duration_ms);
			
			if (main_sample_buffer->HasSegmentBoundary() == false)
			{
				Flush();
			}
			else
			{
				force_create = true;
			}
		}

        if (main_sample_buffer->HasSegmentBoundary() == false)
        {
			return;
        }

		auto main_segment_duration = main_sample_buffer->GetDurationUntilSegmentBoundary();
		auto total_main_segment_duration = main_sample_buffer->GetTotalConsumedDuration() + main_segment_duration;
        auto main_segment_duration_ms = main_sample_buffer->GetDurationUntilSegmentBoundaryMs();

		int64_t main_segment_base_timestamp = main_sample_buffer->GetSample()._dts;
		int64_t main_segment_end_timestamp = main_segment_base_timestamp + main_segment_duration;

		std::vector<std::shared_ptr<Marker>> markers;
		if (HasMarker(main_segment_end_timestamp) == true)
		{
			logtt("[%s] Stream(%s) Main Track(%u) main_segment_base_timestamp(%" PRId64 ") main_segment_duration(%" PRId64 ") main_segment_duration_ms(%f) main_segment_end_timestamp(%" PRId64 ")", _packager_id.CStr(), _config.stream_id_meta.CStr(), _main_track_id, main_segment_base_timestamp, main_segment_duration, main_segment_duration_ms, main_segment_end_timestamp);

			markers = PopMarkers(main_segment_end_timestamp);
			force_create = true;
		}

		if (force_create == false)
		{
			// Check if all tracks have enough samples
			for (const auto &[track_id, sample_buffer] : _sample_buffers)
			{
				if (track_id == _main_track_id)
				{
					continue;
				}

				if (GetMediaTrack(track_id)->GetMediaType() == cmn::MediaType::Data)
				{
					continue;
				}
				
				auto total_sample_segment_duration = sample_buffer->GetTotalConsumedDuration() + sample_buffer->GetCurrentDuration();

				// if video segment is 6000, audio segment is at least 6000*0.97(=5820), it is normal case, wait for more samples
				if (static_cast<double>(total_sample_segment_duration) < static_cast<double>(total_main_segment_duration) * 0.97)
				{
					// Too much difference between the main track and the track, it means that the track may have a problem.
					// For example, there may be cases where audio stops coming in at all at some point.
					if (total_sample_segment_duration * 2.0 < total_main_segment_duration)
					{
						logtw("[%s] Stream(%s) Track(%u) sample duration (%" PRId64 ") is less than half of the main (%" PRId64 "), forcing segment generation.", _packager_id.CStr(), _config.stream_id_meta.CStr(), track_id, total_sample_segment_duration, total_main_segment_duration);
					}
					else
					{
						return;
					}
				}
			}
		}

        // Create a segment
        auto first_sample = main_sample_buffer->GetSample();
        if (first_sample.media_packet == nullptr)
        {
            logte("[%s] First sample is not found for main track_id %u", _packager_id.CStr(), _main_track_id);
            return;
        }

        auto segment = std::make_shared<Segment>(GetNextSegmentId(), first_sample._dts, main_segment_duration_ms);

		// Stamp configuration metadata: a segment is a discontinuity point when its
		// generation differs from the previously created one (own change or an
		// aligned sibling cut). The codecs reflect the tracks active at creation.
		uint32_t segment_generation = first_sample.generation;
		segment->SetTrackVersion(segment_generation);
		segment->SetCodecsParameter(_codecs_parameter);
		if (segment_generation != _last_created_generation)
		{
			segment->SetDiscontinuityPoint(true);
		}
		_last_created_generation = segment_generation;

		if (markers.empty() == false)
		{
			segment->SetMarkers(markers);
		}

        // Add PSI packets
        segment->AddPacketData(_psi_packet_data);

        // Add Samples
        auto main_samples = main_sample_buffer->PopSamplesUntilSegmentBoundary();

        // Align samples with the main samples
        for (const auto &main_sample : main_samples)
        {
            segment->AddPacketData(main_sample.ts_packet_data);
            auto main_timestamp = main_sample._dts;

            for (const auto &[track_id, sample_buffer] : _sample_buffers)
            {
                if (track_id == _main_track_id)
                {
                    continue;
                }

                if (sample_buffer->IsEmpty())
                {
                    continue;
                }

                // Align samples with the main track
                while (true)
                {
                    auto sample = sample_buffer->GetSample();
                    if (sample.media_packet == nullptr)
                    {
                        sample_buffer->PopSample();
                        break;
                    }

                    if (sample._dts <= main_timestamp)
                    {
                        segment->AddPacketData(sample.ts_packet_data);
                        sample_buffer->PopSample();
                    }
                    else
                    {
                        break;
                    }
                }
            }
        }

        // Add remaining samples
        std::map<uint32_t, bool> completed_tracks;
        completed_tracks[_main_track_id] = true;

        while (completed_tracks.size() < _sample_buffers.size())
        {
            for (const auto &[track_id, sample_buffer] : _sample_buffers)
            {
                if (completed_tracks.find(track_id) != completed_tracks.end())
                {
                    continue;
                }

				if (GetMediaTrack(track_id)->GetMediaType() == cmn::MediaType::Data)
				{
					completed_tracks[track_id] = true;
					continue;
				}
                
                if (sample_buffer->IsEmpty())
                {
                    completed_tracks[track_id] = true;
                    continue;
                }

                if (sample_buffer->GetTotalConsumedDuration() >= total_main_segment_duration)
                {
					// Wraparound, if total_main_segment_duration_us is wrapped around, continue to pop samples until the total_consumed_duration_us is wrapped around
					if (sample_buffer->GetTotalConsumedDuration() - total_main_segment_duration < UINT64_MAX / 2)
					{
                    	completed_tracks[track_id] = true;
                    	continue;
					}
                }

                auto sample = sample_buffer->PopSample();
                if (sample.media_packet == nullptr)
                {
                    // Error
                    completed_tracks[track_id] = true;
                    break;
                }

                segment->AddPacketData(sample.ts_packet_data);
            }
        }

		// A segment that came out long makes the next one shorter. Under default
		// pacing, a short marker cut is not paid back so the following segment
		// never stretches past EXT-X-TARGETDURATION; under wall-clock slot pacing
		// every segment number consumes one slot, so the following segment finishes
		// the slot instead of drifting ahead of the wall clock.
		_next_target_duration_ms -= segment->GetDurationMs();
		_next_target_duration_ms += _config.target_duration_ms;
		if (_config.wall_clock_slot_pacing == false)
		{
			_next_target_duration_ms = std::min(_next_target_duration_ms, static_cast<double>(_config.target_duration_ms));
		}
		else if (_slot_pacing_overrun_warned == false && segment->GetDurationMs() > _segment_limit_ms)
		{
			_slot_pacing_overrun_warned = true;
			logtw("[%s] Stream(%s) Segment(%" PRId64 ") duration (%.3f ms) exceeded EXT-X-TARGETDURATION rounding limit (%.3f ms) under ServerTimeBasedSegmentNumbering wall-clock slot pacing; ensure the encoder keyframe interval divides SegmentDuration (%u ms)",
				  _packager_id.CStr(), _config.stream_id_meta.CStr(), segment->GetNumber(), segment->GetDurationMs(), _segment_limit_ms, _config.target_duration_ms);
		}

        AddSegment(segment);
    }

    void Packager::AddSegment(const std::shared_ptr<Segment> &segment)
    {
#if 0
        logti("AddSegment segment_id %u", segment->GetId());
        auto file_name = ov::String::FormatString("segment_%u.ts", segment->GetId());
        ov::DumpToFile(file_name.CStr(), segment->GetData());
#endif 

		AddSegmentToBuffer(segment);
		BroadcastSegmentCreated(segment);

		if (GetBufferedSegmentCount() > _config.max_segment_count)
		{
			auto segment = GetOldestSegmentFromBuffer();
			if (_config.dvr_window_ms > 0)
			{
				SaveSegmentToFile(segment);
			}
			else if (_config.segment_retention_count > 0)
			{
				SaveSegmentToRetentionBuffer(segment);
			}
			else
			{
				BroadcastSegmentDeleted(segment);
			}

			RemoveSegmentFromBuffer(segment);
		}
    }

	void Packager::AddSegmentToBuffer(const std::shared_ptr<Segment> &segment)
	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		_segments.emplace(segment->GetId(), segment);
		_total_segments_duration_ms += segment->GetDurationMs();
	}
	
	size_t Packager::GetBufferedSegmentCount() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		return _segments.size();
	}

	std::shared_ptr<Segment> Packager::GetOldestSegmentFromBuffer() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		if (_segments.empty())
		{
			return nullptr;
		}

		auto it = _segments.begin();
		return it->second;
	}

	void Packager::RemoveSegmentFromBuffer(const std::shared_ptr<Segment> &segment)
	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		auto it = _segments.find(segment->GetId());
		if (it != _segments.end())
		{
			_segments.erase(it);
			_total_segments_duration_ms -= segment->GetDurationMs();
		}
	}

	void Packager::SaveSegmentToFile(const std::shared_ptr<Segment> &segment)
	{
		auto file_path = GetSegmentFilePath(segment->GetId());
		auto dir = GetDvrStoragePath();
		
		// Create directory
		if (ov::IsDirExist(dir) == false)
		{
			logti("Try to create directory for HLS DVR: %s", dir.CStr());
			if (ov::CreateDirectories(dir) == false)
			{
				logte("Could not create directory for DVR: %s", dir.CStr());
				return;
			}
		}

		// Save to file
		if (ov::DumpToFile(file_path.CStr(), segment->GetData()) == nullptr)
		{
			logte("Failed to save segment to file: %s", file_path.CStr());
			return;
		}

		logtt("Saved segment to file: %s", file_path.CStr());

		// Add segment info
		{
			std::lock_guard<std::shared_mutex> lock(_file_stored_segments_guard);
			// Remove data from segment, it has been saved in a file
			segment->ResetData();
			segment->SetFilePath(file_path);
			_total_file_stored_segments_duration_ms += segment->GetDurationMs();
			_file_stored_segments.emplace(segment->GetId(), segment);
		}

		// Delete old segments from stored list and file
		while (GetTotalFileStoredSegmentsDurationMs() > _config.dvr_window_ms)
		{
			auto oldest_segment = GetOldestSegmentFromFile();
			
			if (_config.segment_retention_count > 0)
			{
				SaveSegmentToRetentionBuffer(oldest_segment);
			}
			else
			{
				BroadcastSegmentDeleted(oldest_segment);
				DeleteSegmentFile(oldest_segment);
			}

			DeleteSegmentFromFileStoredList(oldest_segment);
		}
	}

	double Packager::GetTotalFileStoredSegmentsDurationMs() const
	{
		std::shared_lock<std::shared_mutex> lock(_file_stored_segments_guard);
		return _total_file_stored_segments_duration_ms;
	}

	std::shared_ptr<Segment> Packager::GetOldestSegmentFromFile() const
	{
		std::shared_lock<std::shared_mutex> lock(_file_stored_segments_guard);
		if (_file_stored_segments.empty())
		{
			return nullptr;
		}

		auto it = _file_stored_segments.begin();
		return it->second;
	}

	void Packager::DeleteSegmentFromFileStoredList(const std::shared_ptr<Segment> &segment)
	{
		std::lock_guard<std::shared_mutex> lock(_file_stored_segments_guard);
		auto it = _file_stored_segments.find(segment->GetId());
		if (it != _file_stored_segments.end())
		{
			_total_file_stored_segments_duration_ms -= segment->GetDurationMs();
			_file_stored_segments.erase(it);
		}
	}

	void Packager::DeleteSegmentFile(const std::shared_ptr<Segment> &segment)
	{
		auto file_path = segment->GetFilePath();
		if (ov::DeleteFile(file_path) == false)
		{
			logte("Failed to delete segment file: %s", file_path.CStr());
			return;
		}

		logtt("Deleted segment file: %s", file_path.CStr());
	}

	void Packager::SaveSegmentToRetentionBuffer(const std::shared_ptr<Segment> &segment)
	{
		{
			std::lock_guard<std::shared_mutex> lock(_retained_segments_guard);
			_retained_segments.emplace(segment->GetId(), segment);

			logtt("Saved segment to retention buffer: %" PRId64, segment->GetId());

			// When a segment queues the retention buffer, it is notified that the segment has been deleted. 
			// And the retention buffer stores this as much as count. 
			// This makes it possible to respond even to late requests.
			BroadcastSegmentDeleted(segment);
		}

		// Delete old segments from retention buffer
		if (GetReteinedSegmentCount() > _config.segment_retention_count)
		{
			auto oldest_segment = GetOldestSegmentFromRetentionBuffer();
			RemoveSegmentFromRetentionBuffer(oldest_segment);

			if (oldest_segment->GetFilePath().IsEmpty() == false)
			{
				DeleteSegmentFile(oldest_segment);
			}
		}
	}

	size_t Packager::GetReteinedSegmentCount() const
	{
		std::shared_lock<std::shared_mutex> lock(_retained_segments_guard);
		return _retained_segments.size();
	}

	std::shared_ptr<Segment> Packager::GetOldestSegmentFromRetentionBuffer() const
	{
		std::shared_lock<std::shared_mutex> lock(_retained_segments_guard);
		if (_retained_segments.empty())
		{
			return nullptr;
		}

		auto it = _retained_segments.begin();
		return it->second;
	}

	void Packager::RemoveSegmentFromRetentionBuffer(const std::shared_ptr<Segment> &segment)
	{
		std::lock_guard<std::shared_mutex> lock(_retained_segments_guard);
		auto it = _retained_segments.find(segment->GetId());
		if (it != _retained_segments.end())
		{
			_retained_segments.erase(it);
		}
	}

	void Packager::BroadcastSegmentCreated(const std::shared_ptr<Segment> &segment)
	{
		for (const auto &sink : _sinks)
		{
			sink->OnSegmentCreated(_packager_id, segment);
		}
	}

	void Packager::BroadcastSegmentDeleted(const std::shared_ptr<Segment> &segment)
	{
		for (const auto &sink : _sinks)
		{
			sink->OnSegmentDeleted(_packager_id, segment);
		}
	}

	ov::String Packager::GetDvrStoragePath() const
	{
		return ov::String::FormatString("%s/%s/%s", _config.dvr_storage_path.CStr(), _config.stream_id_meta.CStr(), _packager_id.CStr());
	}

	ov::String Packager::GetSegmentFilePath(int64_t segment_id) const
	{
		return ov::String::FormatString("%s/segment_%" PRId64 "_hls.ts", GetDvrStoragePath().CStr(), segment_id);
	}
}