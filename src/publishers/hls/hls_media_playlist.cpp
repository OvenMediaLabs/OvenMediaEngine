//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2024 AirenSoft. All rights reserved.
//
//==============================================================================

#include "hls_media_playlist.h"
#include "hls_private.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <base/modules/data_format/cue_event/cue_event.h>

HlsMediaPlaylist::HlsMediaPlaylist(const ov::String &id, const ov::String &playlist_file_name, const HlsMediaPlaylistConfig &config)
	: _config(config)
	, _variant_name(id)
	, _playlist_file_name(playlist_file_name)
{
}

void HlsMediaPlaylist::AddMediaTrackInfo(const std::shared_ptr<const MediaTrack> &track)
{
	std::lock_guard<std::shared_mutex> lock(_tracks_mutex);

	_media_tracks.emplace(track->GetId(), track);

	if (_first_video_track == nullptr && track->GetMediaType() == cmn::MediaType::Video)
	{
		_first_video_track = track;
	}

	if (_first_audio_track == nullptr && track->GetMediaType() == cmn::MediaType::Audio)
	{
		_first_audio_track = track;
	}

	if (_subtitle_track == nullptr && track->GetMediaType() == cmn::MediaType::Subtitle)
	{
		_subtitle_track = track;
	}
}

void HlsMediaPlaylist::UpdateMediaTrackInfo(const std::shared_ptr<const MediaTrack> &track)
{
	std::lock_guard<std::shared_mutex> lock(_tracks_mutex);

	auto it = _media_tracks.find(track->GetId());
	if (it == _media_tracks.end())
	{
		return;
	}
	it->second = track;

	// Refresh the representative track of each type so the master follows the change
	if (_first_video_track != nullptr && _first_video_track->GetId() == track->GetId())
	{
		_first_video_track = track;
	}
	if (_first_audio_track != nullptr && _first_audio_track->GetId() == track->GetId())
	{
		_first_audio_track = track;
	}
	if (_subtitle_track != nullptr && _subtitle_track->GetId() == track->GetId())
	{
		_subtitle_track = track;
	}
}

bool HlsMediaPlaylist::HasTrack(uint32_t track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _media_tracks.find(track_id) != _media_tracks.end();
}

std::shared_ptr<const MediaTrack> HlsMediaPlaylist::GetSubtitleTrack() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _subtitle_track;
}

void HlsMediaPlaylist::SetEndList()
{
	_end_list = true;
}

bool HlsMediaPlaylist::OnSegmentCreated(const std::shared_ptr<base::modules::Segment> &segment)
{
	OV_ASSERT(_wallclock_offset_ms != INT64_MIN, "Wallclock offset is not set");

	std::lock_guard<std::shared_mutex> lock(_segments_mutex);

	logtt("HlsMediaPlaylist::OnSegmentCreated - number(%" PRIu64 ") url(%s) duration_us(%.3f)\n", segment->GetNumber(), segment->GetUrl().CStr(), segment->GetDurationMs());

	if (segment->HasMarker() == true)
	{
		logtd("Marker is found in the segment %" PRIu64 " (%zu)", segment->GetNumber(), segment->GetMarkers().size());
	}

	if (segment->IsDiscontinuityPoint() == true)
	{
		_total_discontinuity_count++;
	}

	_segments.emplace(segment->GetNumber(), segment);

	// Keep the CODECS cache reflecting the retained segments: build it on the first
	// segment and whenever a discontinuity changes the codec set. GetCodecsString then
	// derives from the segments and never advertises a codec (e.g. from a just-updated
	// track) that the retained segments do not yet contain. A normal segment repeats
	// the codecs already covered, so it needs no rebuild.
	if (segment->IsDiscontinuityPoint() == true || _codecs_parameter.IsEmpty() == true)
	{
		RebuildCodecsParameter();
	}

	RecordSegmentBandwidthOnCreate(segment);

	return true;
}

bool HlsMediaPlaylist::OnSegmentDeleted(const std::shared_ptr<base::modules::Segment> &segment)
{
	std::lock_guard<std::shared_mutex> lock(_segments_mutex);

	logtt("HlsMediaPlaylist::OnSegmentDeleted - number(%" PRId64 ") url(%s) duration_ms(%.3f)\n", segment->GetNumber(), segment->GetUrl().CStr(), segment->GetDurationMs());

	auto it = _segments.find(segment->GetNumber());
	if (it == _segments.end())
	{
		logte("HlsMediaPlaylist::OnSegmentDeleted - Failed to find the segment number %" PRId64 "\n", segment->GetNumber());
		return false;
	}

	// A discontinuity that scrolls out entirely raises the base of the sequence
	if (it->second->IsDiscontinuityPoint() == true)
	{
		_removed_discontinuity_count++;
	}

	uint64_t removed_number = it->first;
	uint32_t removed_version = it->second->GetTrackVersion();
	_segments.erase(it);
	RemoveSegmentBandwidthOnDelete(removed_number);

	// The codecs union can shrink only after the playlist spans more than one version.
	// Segments leave oldest-first and versions are monotonic, so the union changes only
	// when the removed (oldest) version keeps no segment behind.
	if (_total_discontinuity_count > 0)
	{
		bool oldest_version_gone = true;
		if (_segments.empty() == false)
		{
			auto oldest_segment = _segments.begin()->second;
			oldest_version_gone = (oldest_segment->GetTrackVersion() != removed_version);
		}

		if (oldest_version_gone == true)
		{
			RebuildCodecsParameter();
		}
	}

	return true;
}

ov::String HlsMediaPlaylist::ToString(bool rewind) const
{
	std::shared_lock<std::shared_mutex> lock(_segments_mutex);

	ov::String result = "#EXTM3U\n";

	result += ov::String::FormatString("#EXT-X-VERSION:%d\n", 3);
	if (rewind == true && _config.event_playlist_type == true)
	{
		result += ov::String::FormatString("#EXT-X-PLAYLIST-TYPE:EVENT\n");
	}
	result += ov::String::FormatString("#EXT-X-TARGETDURATION:%zu\n", _config.target_duration);

	if (_segments.empty() == true)
	{
		return result;
	}

	std::shared_ptr<base::modules::Segment> first_segment = _segments.begin()->second;
	if (rewind == false)
	{
		size_t segment_size = _segments.size();
		size_t shift_count = segment_size > _config.segment_count ? _config.segment_count : segment_size - 1;
		uint64_t last_segment_number = _segments.rbegin()->second->GetNumber();

		auto it = _segments.find(last_segment_number - shift_count);
		if (it == _segments.end())
		{
			logte("Failed to find the first segment number %" PRIu64 "\n", last_segment_number - shift_count);
			return result;
		}

		first_segment = it->second;
	}

	result += ov::String::FormatString("#EXT-X-MEDIA-SEQUENCE:%" PRIu64 "\n", first_segment->GetNumber());

	// EXT-X-DISCONTINUITY-SEQUENCE counts the discontinuities that precede the first
	// listed segment: those that scrolled out entirely plus those still retained but
	// ahead of the playlist window. The per-segment EXT-X-DISCONTINUITY tags (emitted
	// by MakeSegmentString) cover the rest.
	if (_total_discontinuity_count > 0)
	{
		int64_t discontinuity_sequence = _removed_discontinuity_count;
		for (auto it = _segments.begin(); it != _segments.end() && it->first < first_segment->GetNumber(); ++it)
		{
			if (it->second->IsDiscontinuityPoint() == true)
			{
				discontinuity_sequence++;
			}
		}
		result += ov::String::FormatString("#EXT-X-DISCONTINUITY-SEQUENCE:%" PRId64 "\n", discontinuity_sequence);
	}

	for (auto it = _segments.find(first_segment->GetNumber()); it != _segments.end(); it++)
	{
		const auto &segment = it->second;
		result += MakeSegmentString(segment);
	}

	if (_end_list == true)
	{
		result += "#EXT-X-ENDLIST\n";
	}

	return result;
}

bool HlsMediaPlaylist::HasVideo() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _first_video_track != nullptr;
}

bool HlsMediaPlaylist::HasAudio() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _first_audio_track != nullptr;
}

bool HlsMediaPlaylist::HasSubtitle() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _subtitle_track != nullptr;
}

bool HlsMediaPlaylist::IsSubtitleOnly() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	return _subtitle_track != nullptr && _first_video_track == nullptr && _first_audio_track == nullptr;
}

namespace
{
	uint32_t ClampBandwidthBps(uint64_t bytes, int64_t duration_us)
	{
		if (bytes == 0 || duration_us <= 0)
		{
			return 0U;
		}
		const double bps = (static_cast<double>(bytes) * 8000000.0) / static_cast<double>(duration_us);
		if (!std::isfinite(bps) || bps <= 0.0)
		{
			return 0U;
		}
		if (bps >= static_cast<double>(std::numeric_limits<uint32_t>::max()))
		{
			return std::numeric_limits<uint32_t>::max();
		}
		return static_cast<uint32_t>(std::llround(bps));
	}

	uint64_t PackBandwidthMetrics(uint32_t peak_bps, uint32_t avg_bps)
	{
		return (static_cast<uint64_t>(peak_bps) << 32) | static_cast<uint64_t>(avg_bps);
	}

	std::pair<uint32_t, uint32_t> UnpackBandwidthMetrics(uint64_t packed)
	{
		return {static_cast<uint32_t>(packed >> 32), static_cast<uint32_t>(packed & 0xFFFFFFFFULL)};
	}

	template <typename Iter>
	uint64_t ComputeQualifyingWindowPackedMetrics(Iter begin, Iter end, int64_t target_duration_us)
	{
		if (begin == end)
		{
			return 0;
		}

		const int64_t min_window_us = (target_duration_us > 0) ? (target_duration_us / 2) : 0;
		const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + min_window_us) : std::numeric_limits<int64_t>::max();

		uint64_t total_bytes = 0;
		int64_t total_duration_us = 0;
		uint32_t qualifying_peak_bps = 0;
		uint32_t oversized_peak_bps = 0;

		for (auto start_it = begin; start_it != end; ++start_it)
		{
			total_bytes += start_it->second.bytes;
			total_duration_us += start_it->second.duration_us;

			uint64_t window_bytes = 0;
			int64_t window_duration_us = 0;
			for (auto end_it = start_it; end_it != end; ++end_it)
			{
				window_bytes += end_it->second.bytes;
				window_duration_us += end_it->second.duration_us;

				if (end_it == start_it && window_duration_us > max_window_us)
				{
					oversized_peak_bps = std::max(oversized_peak_bps, ClampBandwidthBps(window_bytes, window_duration_us));
					break;
				}
				if (window_duration_us > max_window_us)
				{
					break;
				}
				if (window_duration_us >= min_window_us)
				{
					qualifying_peak_bps = std::max(qualifying_peak_bps, ClampBandwidthBps(window_bytes, window_duration_us));
				}
			}
		}

		if (total_bytes == 0 || total_duration_us <= 0)
		{
			return 0;
		}

		const uint32_t avg_bps = ClampBandwidthBps(total_bytes, total_duration_us);
		const uint32_t window_peak_bps = (qualifying_peak_bps > 0) ? qualifying_peak_bps : oversized_peak_bps;
		return PackBandwidthMetrics(std::max(window_peak_bps, avg_bps), avg_bps);
	}
}  // namespace

void HlsMediaPlaylist::RefreshSegmentStartWindowPeak(std::map<uint64_t, SegmentBandwidthEntry>::iterator start_it)
{
	if (start_it->second.start_qualifying_peak_bps > 0)
	{
		auto old_it = _rewind_qualifying_peaks.find(start_it->second.start_qualifying_peak_bps);
		if (old_it != _rewind_qualifying_peaks.end())
		{
			_rewind_qualifying_peaks.erase(old_it);
		}
	}
	if (start_it->second.oversized_bps > 0)
	{
		auto old_ov = _rewind_oversized_peaks.find(start_it->second.oversized_bps);
		if (old_ov != _rewind_oversized_peaks.end())
		{
			_rewind_oversized_peaks.erase(old_ov);
		}
	}

	const int64_t target_duration_us = static_cast<int64_t>(_config.target_duration) * 1000000LL;
	const int64_t min_window_us = (target_duration_us > 0) ? (target_duration_us / 2) : 0;
	const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + min_window_us) : std::numeric_limits<int64_t>::max();

	uint32_t new_qual = 0;
	uint32_t new_oversized = 0;
	uint64_t window_bytes = 0;
	int64_t window_duration_us = 0;
	for (auto end_it = start_it; end_it != _segment_bandwidths.end(); ++end_it)
	{
		window_bytes += end_it->second.bytes;
		window_duration_us += end_it->second.duration_us;
		if (end_it == start_it && window_duration_us > max_window_us)
		{
			new_oversized = ClampBandwidthBps(window_bytes, window_duration_us);
			break;
		}
		if (window_duration_us > max_window_us)
		{
			break;
		}
		if (window_duration_us >= min_window_us)
		{
			new_qual = std::max(new_qual, ClampBandwidthBps(window_bytes, window_duration_us));
		}
	}

	start_it->second.start_qualifying_peak_bps = new_qual;
	start_it->second.oversized_bps = new_oversized;
	if (new_qual > 0)
	{
		_rewind_qualifying_peaks.insert(new_qual);
	}
	if (new_oversized > 0)
	{
		_rewind_oversized_peaks.insert(new_oversized);
	}
}

void HlsMediaPlaylist::RefreshPredecessorsWithinWindow(std::map<uint64_t, SegmentBandwidthEntry>::iterator pivot_it)
{
	const int64_t target_duration_us = static_cast<int64_t>(_config.target_duration) * 1000000LL;
	const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + (target_duration_us / 2)) : std::numeric_limits<int64_t>::max();

	int64_t suffix_before_pivot_us = 0;
	auto cur = pivot_it;
	while (cur != _segment_bandwidths.begin())
	{
		--cur;
		if (suffix_before_pivot_us >= max_window_us)
		{
			break;
		}
		RefreshSegmentStartWindowPeak(cur);
		suffix_before_pivot_us += cur->second.duration_us;
	}
}

void HlsMediaPlaylist::RecordSegmentBandwidthOnCreate(const std::shared_ptr<base::modules::Segment> &segment)
{
	if (segment == nullptr || IsSubtitleOnly())
	{
		return;
	}

	const uint64_t seg_number = static_cast<uint64_t>(segment->GetNumber());
	auto existing = _segment_bandwidths.find(seg_number);
	if (existing != _segment_bandwidths.end())
	{
		if (existing->second.start_qualifying_peak_bps > 0)
		{
			auto old_it = _rewind_qualifying_peaks.find(existing->second.start_qualifying_peak_bps);
			if (old_it != _rewind_qualifying_peaks.end())
			{
				_rewind_qualifying_peaks.erase(old_it);
			}
		}
		if (existing->second.oversized_bps > 0)
		{
			auto old_ov = _rewind_oversized_peaks.find(existing->second.oversized_bps);
			if (old_ov != _rewind_oversized_peaks.end())
			{
				_rewind_oversized_peaks.erase(old_ov);
			}
		}
		_all_segment_bytes -= existing->second.bytes;
		_all_segment_duration_us -= existing->second.duration_us;
		auto next_it = _segment_bandwidths.erase(existing);

		const uint64_t seg_bytes = segment->GetDataLength();
		const int64_t seg_duration_us = std::llround(segment->GetDurationMs() * 1000.0);
		if (seg_bytes == 0 || seg_duration_us <= 0)
		{
			RefreshPredecessorsWithinWindow(next_it);
			RebuildBandwidthCache();
			return;
		}
	}

	const uint64_t seg_bytes = segment->GetDataLength();
	const int64_t seg_duration_us = std::llround(segment->GetDurationMs() * 1000.0);
	if (seg_bytes > 0 && seg_duration_us > 0)
	{
		auto [ins_it, _] = _segment_bandwidths.emplace(seg_number, SegmentBandwidthEntry{seg_bytes, seg_duration_us, 0U, 0U});
		_all_segment_bytes += seg_bytes;
		_all_segment_duration_us += seg_duration_us;
		RefreshSegmentStartWindowPeak(ins_it);
		RefreshPredecessorsWithinWindow(ins_it);
	}

	RebuildBandwidthCache();
}

void HlsMediaPlaylist::RemoveSegmentBandwidthOnDelete(uint64_t segment_number)
{
	if (IsSubtitleOnly())
	{
		return;
	}

	auto existing = _segment_bandwidths.find(segment_number);
	if (existing != _segment_bandwidths.end())
	{
		if (existing->second.start_qualifying_peak_bps > 0)
		{
			auto old_it = _rewind_qualifying_peaks.find(existing->second.start_qualifying_peak_bps);
			if (old_it != _rewind_qualifying_peaks.end())
			{
				_rewind_qualifying_peaks.erase(old_it);
			}
		}
		if (existing->second.oversized_bps > 0)
		{
			auto old_ov = _rewind_oversized_peaks.find(existing->second.oversized_bps);
			if (old_ov != _rewind_oversized_peaks.end())
			{
				_rewind_oversized_peaks.erase(old_ov);
			}
		}
		_all_segment_bytes -= existing->second.bytes;
		_all_segment_duration_us -= existing->second.duration_us;
		auto next_it = _segment_bandwidths.erase(existing);
		RefreshPredecessorsWithinWindow(next_it);
	}

	RebuildBandwidthCache();
}

void HlsMediaPlaylist::RebuildBandwidthCache()
{
	const int64_t target_duration_us = static_cast<int64_t>(_config.target_duration) * 1000000LL;

	uint64_t rewind_packed = 0;
	if (_all_segment_bytes > 0 && _all_segment_duration_us > 0 && _segment_bandwidths.empty() == false)
	{
		const uint32_t rewind_avg = ClampBandwidthBps(_all_segment_bytes, _all_segment_duration_us);
		uint32_t rewind_window_peak = 0;
		if (_rewind_qualifying_peaks.empty() == false)
		{
			rewind_window_peak = *_rewind_qualifying_peaks.rbegin();
		}
		else if (_rewind_oversized_peaks.empty() == false)
		{
			rewind_window_peak = *_rewind_oversized_peaks.rbegin();
		}
		rewind_packed = PackBandwidthMetrics(std::max(rewind_window_peak, rewind_avg), rewind_avg);
	}
	_cached_rewind_bandwidth.store(rewind_packed, std::memory_order_release);

	uint64_t live_packed = 0;
	if (_segments.empty() == false && _segment_bandwidths.empty() == false)
	{
		uint64_t min_live_number = _segments.begin()->first;
		if (_config.segment_count > 0)
		{
			size_t segment_size = _segments.size();
			size_t shift_count = (segment_size > _config.segment_count) ? _config.segment_count : (segment_size - 1);
			uint64_t last_segment_number = _segments.rbegin()->first;
			if (last_segment_number >= shift_count)
			{
				uint64_t candidate = last_segment_number - shift_count;
				if (candidate > min_live_number)
				{
					min_live_number = candidate;
				}
			}
		}

		live_packed = ComputeQualifyingWindowPackedMetrics(
			_segment_bandwidths.lower_bound(min_live_number),
			_segment_bandwidths.end(),
			target_duration_us);
	}
	_cached_live_bandwidth.store(live_packed, std::memory_order_release);
}

std::pair<uint32_t, uint32_t> HlsMediaPlaylist::GetBandwidthMetrics(bool rewind) const
{
	uint64_t packed = (rewind ? _cached_rewind_bandwidth : _cached_live_bandwidth).load(std::memory_order_acquire);
	auto cached = UnpackBandwidthMetrics(packed);
	if (cached.first > 0)
	{
		return cached;
	}

	return GetTrackBandwidthMetrics();
}

std::pair<uint32_t, uint32_t> HlsMediaPlaylist::GetTrackBandwidthMetrics() const
{
	uint64_t avg_sum = 0;
	uint64_t peak_sum = 0;
	{
		std::shared_lock<std::shared_mutex> track_lock(_tracks_mutex);
		for (const auto &track_it : _media_tracks)
		{
			const auto &track = track_it.second;
			if (track == nullptr || track->GetMediaType() == cmn::MediaType::Subtitle)
			{
				continue;
			}

			uint32_t track_br = static_cast<uint32_t>(std::max<int32_t>(0, track->GetBitrate()));
			uint32_t track_last = static_cast<uint32_t>(std::max<int32_t>(0, track->GetBitrateLastSecond()));
			avg_sum += (track_br > 0) ? track_br : track_last;
			peak_sum += std::max(track_br, track_last);
		}
	}

	uint32_t avg_bps = static_cast<uint32_t>(std::min<uint64_t>(avg_sum, std::numeric_limits<uint32_t>::max()));
	uint32_t peak_bps = std::max(static_cast<uint32_t>(std::min<uint64_t>(peak_sum, std::numeric_limits<uint32_t>::max())), avg_bps);
	return {peak_bps, avg_bps};
}

uint32_t HlsMediaPlaylist::GetBitrates() const
{
	return GetBandwidthMetrics().first;
}

uint32_t HlsMediaPlaylist::GetAverageBitrate() const
{
	return GetBandwidthMetrics().second;
}

bool HlsMediaPlaylist::GetResolution(uint32_t &width, uint32_t &height) const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	if (_first_video_track == nullptr)
	{
		return false;
	}

	auto resolution = _first_video_track->GetResolution();
	width			= resolution.width;
	height			= resolution.height;

	return true;
}

ov::String HlsMediaPlaylist::GetResolutionString() const
{
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	if (_first_video_track == nullptr)
	{
		return "";
	}

	auto resolution = _first_video_track->GetResolution();
	return ov::String::FormatString("%dx%d", resolution.width, resolution.height);
}

double HlsMediaPlaylist::GetFramerate() const
{
	double live_fps = 0.0;
	{
		std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
		if (_first_video_track == nullptr)
		{
			return 0.0;
		}
		live_fps = std::max(_first_video_track->GetFrameRate(), _first_video_track->GetMaxFrameRate());
	}

	double prev_max = _max_video_framerate.load(std::memory_order_relaxed);
	double high_water = std::max(prev_max, live_fps);
	while (high_water > prev_max &&
		   !_max_video_framerate.compare_exchange_weak(
			   prev_max, high_water, std::memory_order_relaxed, std::memory_order_relaxed))
	{
		high_water = std::max(prev_max, high_water);
	}
	return high_water;
}

void HlsMediaPlaylist::RebuildCodecsParameter()
{
	// Union of the codecs of every retained segment, so CODECS covers a playlist
	// window that spans a runtime codec change (RFC 8216 6.2.4). Distinct tokens are
	// kept oldest-first. Rebuilt only on add/remove; readers use the cached value.
	std::vector<ov::String> tokens;
	for (const auto &segment_it : _segments)
	{
		auto codecs = segment_it.second->GetCodecsParameter();
		if (codecs.IsEmpty() == true)
		{
			continue;
		}

		for (const auto &token : codecs.Split(","))
		{
			if (token.IsEmpty() == false && std::find(tokens.begin(), tokens.end(), token) == tokens.end())
			{
				tokens.push_back(token);
			}
		}
	}

	ov::String result;
	for (size_t i = 0; i < tokens.size(); i++)
	{
		if (i > 0)
		{
			result += ",";
		}
		result += tokens[i];
	}

	_codecs_parameter = result;
}

ov::String HlsMediaPlaylist::GetCodecsString() const
{
	{
		std::shared_lock<std::shared_mutex> lock(_segments_mutex);
		if (_codecs_parameter.IsEmpty() == false)
		{
			return _codecs_parameter;
		}
	}

	// Fallback before any segment carries codecs (e.g. the very first playlist)
	std::shared_lock<std::shared_mutex> lock(_tracks_mutex);
	ov::String result;
	if (_first_video_track != nullptr)
	{
		result += _first_video_track->GetCodecsParameter();
	}

	if (_first_audio_track != nullptr)
	{
		if (result.IsEmpty() == false)
		{
			result += ",";
		}

		result += _first_audio_track->GetCodecsParameter();
	}

	return result;
}

ov::String HlsMediaPlaylist::MakeSegmentString(const std::shared_ptr<base::modules::Segment> &segment) const
{
	ov::String result;
	if (segment->IsDiscontinuityPoint() == true)
	{
		result += "#EXT-X-DISCONTINUITY\n";
	}
	auto start_time = static_cast<int64_t>(((segment->GetStartTimestamp() * segment->GetTimebaseSeconds()) * 1000.0) + _wallclock_offset_ms);
	std::chrono::system_clock::time_point tp{std::chrono::milliseconds{start_time}};
	result += ov::String::FormatString("#EXT-X-PROGRAM-DATE-TIME:%s\n", ov::Converter::ToISO8601String(tp).CStr());
	result += ov::String::FormatString("#EXTINF:%.3f,\n", segment->GetDurationMs() / 1000.0);
	result += ov::String::FormatString("%s\n", segment->GetUrl().CStr());
	return result;
}

std::shared_ptr<base::modules::Segment> HlsMediaPlaylist::GetLatestSegment() const
{
	std::shared_lock<std::shared_mutex> lock(_segments_mutex);

	if (_segments.empty() == true)
	{
		return nullptr;
	}

	return _segments.rbegin()->second;
}

std::size_t HlsMediaPlaylist::GetSegmentCount() const
{
	std::shared_lock<std::shared_mutex> lock(_segments_mutex);
	return _segments.size();
}
