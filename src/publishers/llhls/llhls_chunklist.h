//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include <base/ovlibrary/ovlibrary.h>
#include <base/info/media_track.h>
#include <base/mediarouter/media_buffer.h>
#include <base/modules/marker/marker.h>

#include "modules/containers/bmff/cenc.h"

class LLHlsChunklist
{
public:
	class SegmentInfo
	{
	public:
		SegmentInfo(uint32_t sequence)
			: _sequence(sequence)
		{
		}

		// For Segment
		SegmentInfo(uint32_t sequence, ov::String url)
			: _sequence(sequence)
			, _start_time(0)
			, _duration(0)
			, _size(0)
			, _url(url)
			, _next_url("")
			, _is_independent(true)
			, _completed(false)
		{
		}

		// For Partial Segment
		SegmentInfo(uint32_t sequence, int64_t start_time, double duration, uint64_t size, ov::String url, ov::String next_url, bool is_independent, bool completed)
			: _sequence(sequence)
			, _start_time(start_time)
			, _duration(duration)
			, _size(size)
			, _url(url)
			, _next_url(next_url)
			, _is_independent(is_independent)
			, _completed(completed)
		{
		}

		void UpdateInfo(int64_t start_time, double duration, uint64_t size, ov::String url, bool is_independent)
		{
			this->_start_time = start_time;
			this->_duration = duration;
			this->_size = size;
			this->_url = url;
			this->_is_independent = is_independent;
		}

		int64_t GetStartTime() const
		{
			if (_partial_segments.empty() == false)
			{
				return _partial_segments[0]->GetStartTime();
			}

			return _start_time;
		}

		int64_t GetSequence() const
		{
			return _sequence;
		}

		double GetDuration() const
		{
			return _duration;
		}

		uint64_t GetSize() const
		{
			return _size;
		}

		ov::String GetUrl() const
		{
			return _url;
		}

		ov::String GetNextUrl() const
		{
			return _next_url;
		}

		void SetNextUrl(const ov::String &next_url)
		{
			_next_url = next_url;
		}

		bool IsIndependent() const
		{
			return _is_independent;
		}

		// Insert partial segment info
		bool InsertPartialSegmentInfo(const std::shared_ptr<SegmentInfo> &partial_segment)
		{
			if (partial_segment == nullptr)
			{
				return false;
			}

			if (_partial_segments.empty() == true)
			{
				// first partial segment
				_start_time = partial_segment->GetStartTime();
			}

			_duration += partial_segment->GetDuration();
			_size += partial_segment->GetSize();

			if (partial_segment->HasMarker())
			{
				SetMarkers(partial_segment->GetMarkers());
			}

			_partial_segments.push_back(partial_segment);

			return true;
		}

		// Get partial segments
		const std::deque<std::shared_ptr<SegmentInfo>> &GetPartialSegments() const
		{
			return _partial_segments;
		}

		// Get Partial segments count
		uint32_t GetPartialSegmentsCount() const
		{
			return _partial_segments.size();
		}

		// Clear partial segments
		void ClearPartialSegments()
		{
			_partial_segments.clear();
			_partial_segments.shrink_to_fit();
		}

		void SetCompleted()
		{
			_completed = true;
		}

		bool IsCompleted() const
		{
			return _completed;
		}

		// This segment starts a new track configuration, EXT-X-DISCONTINUITY precedes it
		void SetDiscontinuity()
		{
			_discontinuity = true;
		}

		bool IsDiscontinuity() const
		{
			return _discontinuity;
		}

		// Initialization segment (EXT-X-MAP) this segment was packaged against
		void SetMapUri(const ov::String &map_uri)
		{
			_map_uri = map_uri;
		}

		const ov::String &GetMapUri() const
		{
			return _map_uri;
		}

		// Initialization segment the partial hinted after this chunk will be packaged
		// against. Carried on the chunk completing a segment so that the part hint and
		// the map hint are published in the same update
		void SetUpcomingMapUri(const ov::String &map_uri)
		{
			_upcoming_map_uri = map_uri;
		}

		const ov::String &GetUpcomingMapUri() const
		{
			return _upcoming_map_uri;
		}

		// Content version of that hinted partial, so its key can be advertised with the hint
		void SetUpcomingTrackVersion(uint32_t track_version)
		{
			_upcoming_track_version = track_version;
		}

		const std::optional<uint32_t> &GetUpcomingTrackVersion() const
		{
			return _upcoming_track_version;
		}

		// Version of the track configuration this segment was packaged against
		void SetTrackVersion(uint32_t track_version)
		{
			_track_version = track_version;
		}

		uint32_t GetTrackVersion() const
		{
			return _track_version;
		}

		// Codecs parameter of the track version this segment was packaged against
		void SetCodecsParameter(const ov::String &codecs)
		{
			_codecs_parameter = codecs;
		}

		const ov::String &GetCodecsParameter() const
		{
			return _codecs_parameter;
		}

		ov::String GetStartDate() const
		{
			ov::String start_date;

			// Convert start time to date
			{
				time_t start_time = _start_time / 1000;
				struct tm *tm = localtime(&start_time);
				char date[64];
				strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", tm);
				start_date = date;
			}

			return start_date;
		}

		bool HasMarker() const
		{
			return _markers.empty() == false;
		}

		void SetMarkers(const std::vector<std::shared_ptr<Marker>> &markers)
		{
			_markers = markers;
		}

		const std::vector<std::shared_ptr<Marker>> &GetMarkers() const
		{
			return _markers;
		}

		ov::String ToString() const
		{
			return ov::String::FormatString("seq(%" PRId64") start_date(%s) duration(%f) size(%" PRIu64 ") url(%s) next_url(%s) is_independent(%s) completed(%s)", _sequence, GetStartDate().CStr(), _duration, _size, _url.CStr(), _next_url.CStr(), _is_independent ? "true" : "false", _completed ? "true" : "false");
		}

	private:
		int64_t _sequence = -1;
		int64_t _start_time = 0; // milliseconds since epoch (1970-01-01 00:00:00)
		double _duration = 0; // seconds
		uint64_t _size = 0;
		ov::String _url;
		ov::String _next_url;
		bool _is_independent = false;
		bool _completed = false;
		bool _discontinuity = false;
		ov::String _map_uri;
		ov::String _upcoming_map_uri;
		std::optional<uint32_t> _upcoming_track_version;
		uint32_t _track_version = 0;
		ov::String _codecs_parameter;

		std::deque<std::shared_ptr<SegmentInfo>> _partial_segments;

		std::vector<std::shared_ptr<Marker>> _markers;
	}; // class SegmentInfo

	LLHlsChunklist(const ov::String &url, const std::shared_ptr<const MediaTrack> &track, 
					uint32_t segment_count, uint32_t target_duration, double part_target_duration, 
					const ov::String &map_uri, bool preload_hint_enabled);

	~LLHlsChunklist();

	// Register the CENC key material for a content version. A stream without key
	// rotation registers a single version; each rotation registers the next one, so
	// the chunklist can emit the EXT-X-KEY that matches each segment's version.
	void EnableCenc(uint32_t content_version, const bmff::CencProperty &cenc_property);

	// A LLHlsChunklist has circular dependency issues because it holds its own pointer and pointers to all other chunklists. 
	// Therefore, you must call the Release function.
	void Release();

	const ov::String& GetUrl() const;

	// Whether the chunklist references an initialization segment (EXT-X-MAP)
	bool HasMapUri() const;

	// Set all renditions info for ABR
	void SetRenditions(const std::map<int32_t, std::shared_ptr<LLHlsChunklist>> &renditions);

	void SaveOldSegmentInfo(bool enable);

	// Get Track
	const std::shared_ptr<const MediaTrack> &GetTrack() const;

	void SetPartHoldBack(const float &part_hold_back);

	bool CreateSegmentInfo(const SegmentInfo &info);
	bool AppendPartialSegmentInfo(uint32_t segment_sequence, const SegmentInfo &info);
	bool RemoveSegmentInfo(uint32_t segment_sequence);

	// Mark a segment completed without a new partial (track change boundary cut).
	// The last partial advertised a next part that will never exist, so its next url
	// is redirected to the first part of the following segment. The map that part
	// will be packaged against is hinted as TYPE=MAP until the part is listed.
	// markers: the ones the completion attached to the segment. A segment that
	// closed with nothing left to append never passed them through a partial.
	bool CompleteSegmentInfo(uint32_t segment_sequence, const ov::String &next_partial_url, const ov::String &next_partial_map_uri, std::optional<uint32_t> next_partial_track_version = std::nullopt, const std::vector<std::shared_ptr<Marker>> &markers = {});

	// Map the first partial of the next discontinuity domain will be packaged
	// against, emitted as a TYPE=MAP preload hint while it differs from the last
	// listed map. Set it only once the initialization section is servable.
	void SetUpcomingMapUri(const ov::String &map_uri, std::optional<uint32_t> track_version = std::nullopt);

	// The chunklist describes which codecs its own segments contain, learned from
	// the segments it was fed; the master playlist CODECS attribute is built from
	// that description.
	// Every distinct codecs parameter among the retained segments, oldest first.
	// Retention runs a few segments behind the listed window, so this is a safe
	// superset of the strictly-listed codecs (over-inclusive, never missing one).
	ov::String GetListedCodecsUnion() const;

	// Every distinct codecs parameter ever seen; dumped output keeps segments of
	// every version, so it needs them all
	ov::String GetAllCodecsUnion() const;

	ov::String ToString(const ov::String &query_string, bool skip, bool legacy, bool rewind, bool vod = false, uint32_t vod_start_segment_number = 0) const;
	std::shared_ptr<const ov::Data> ToGzipData(const ov::String &query_string, bool skip, bool legacy, bool rewind) const;

	std::shared_ptr<SegmentInfo> GetSegmentInfo(uint32_t segment_sequence) const;
	bool GetLastSequenceNumber(int64_t &msn, int64_t &psn) const;
	uint32_t GetTargetDuration() const
	{
		return static_cast<uint32_t>(std::round(_target_duration));
	}

	struct WindowBitrates
	{
		std::pair<uint32_t, uint32_t> live{0U, 0U};
		std::pair<uint32_t, uint32_t> rewind{0U, 0U};
	};

	// Peak and average bitrates (bps) across completed segments in both the non-rewind
	// live window and the full retained rewind/DVR window, using RFC 8216 contiguous
	// segment sets lasting 0.5-1.5x TARGETDURATION.
	WindowBitrates GetWindowSegmentBitrates() const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);
		if (_segments.empty())
		{
			return {};
		}

		int64_t live_min_seq = _segments.begin()->first;
		int64_t last_completed = _last_completed_segment_sequence.load();
		if (_max_segment_count > 0 && last_completed >= 0)
		{
			int64_t target_seq = last_completed - static_cast<int64_t>(_max_segment_count);
			if (target_seq > live_min_seq)
			{
				live_min_seq = target_seq;
			}
		}

		std::vector<std::pair<uint64_t, int64_t>> rewind_entries;
		std::vector<std::pair<uint64_t, int64_t>> live_entries;
		rewind_entries.reserve((_end_list ? _old_segments.size() : 0) + _segments.size());
		if (!_end_list)
		{
			live_entries.reserve(_segments.size());
		}

		// When _end_list is set (ConcludeLive), MakeChunklist promotes HTTP chunklists to VOD
		// and lists _old_segments (retained while a dump is active) ahead of _segments.
		// Live streams (_end_list == false) never list _old_segments in HTTP chunklists.
		if (_end_list)
		{
			for (const auto &[seq, segment] : _old_segments)
			{
				if (segment == nullptr || segment->IsCompleted() == false || segment->GetSize() == 0 || segment->GetDuration() <= 0.0)
				{
					continue;
				}

				const int64_t duration_us = std::llround(segment->GetDuration() * 1000000.0);
				if (duration_us > 0)
				{
					rewind_entries.emplace_back(segment->GetSize(), duration_us);
				}
			}
		}

		for (const auto &[seq, segment] : _segments)
		{
			if (segment == nullptr || segment->IsCompleted() == false || segment->GetSize() == 0 || segment->GetDuration() <= 0.0)
			{
				continue;
			}

			const int64_t duration_us = std::llround(segment->GetDuration() * 1000000.0);
			if (duration_us <= 0)
			{
				continue;
			}

			rewind_entries.emplace_back(segment->GetSize(), duration_us);
			if (!_end_list && seq >= live_min_seq)
			{
				live_entries.emplace_back(segment->GetSize(), duration_us);
			}
		}

		const int64_t target_duration_us = static_cast<int64_t>(GetTargetDuration()) * 1000000LL;
		WindowBitrates out;
		out.rewind = ComputeQualifyingWindowBitrates(rewind_entries, target_duration_us);
		out.live = _end_list ? out.rewind : ComputeQualifyingWindowBitrates(live_entries, target_duration_us);
		return out;
	}

	std::pair<uint32_t, uint32_t> GetSegmentBitrates(bool rewind = true) const
	{
		auto windows = GetWindowSegmentBitrates();
		return rewind ? windows.rewind : windows.live;
	}

	// Peak and average bitrates (bps) across all recorded segments in a VOD/dump
	// chunklist (_old_segments + _segments) starting at vod_start_segment_number.
	std::pair<uint32_t, uint32_t> GetVodSegmentBitrates(uint32_t vod_start_segment_number) const
	{
		std::shared_lock<std::shared_mutex> lock(_segments_guard);

		std::vector<std::pair<uint64_t, int64_t>> entries;
		entries.reserve(_old_segments.size() + _segments.size());

		auto accumulate = [&](const std::map<int64_t, std::shared_ptr<SegmentInfo>> &seg_map) {
			for (auto it = seg_map.lower_bound(static_cast<int64_t>(vod_start_segment_number)); it != seg_map.end(); ++it)
			{
				const auto &segment = it->second;
				if (segment == nullptr || segment->IsCompleted() == false || segment->GetSize() == 0 || segment->GetDuration() <= 0.0)
				{
					continue;
				}

				const int64_t duration_us = std::llround(segment->GetDuration() * 1000000.0);
				if (duration_us > 0)
				{
					entries.emplace_back(segment->GetSize(), duration_us);
				}
			}
		};

		accumulate(_old_segments);
		accumulate(_segments);

		const int64_t target_duration_us = static_cast<int64_t>(GetTargetDuration()) * 1000000LL;
		return ComputeQualifyingWindowBitrates(entries, target_duration_us);
	}

	void SetEndList();

	void MarkBitrateRefreshPending()
	{
		_bitrate_refresh_pending.store(true, std::memory_order_release);
	}

	bool ConsumeBitrateRefreshPending()
	{
		return _bitrate_refresh_pending.exchange(false, std::memory_order_acq_rel);
	}

	void SetWallclockOffset(int64_t offset_ms);
	int64_t GetWallclockOffset() const;

private:
	static uint32_t ClampQualifyingBps(uint64_t bytes, int64_t duration_us)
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

	static std::pair<uint32_t, uint32_t> ComputeQualifyingWindowBitrates(
		const std::vector<std::pair<uint64_t, int64_t>> &entries,
		int64_t target_duration_us)
	{
		if (entries.empty())
		{
			return {0U, 0U};
		}

		const int64_t min_window_us = (target_duration_us > 0) ? (target_duration_us / 2) : 0;
		const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + min_window_us) : std::numeric_limits<int64_t>::max();

		uint64_t total_bytes = 0;
		int64_t total_duration_us = 0;
		uint32_t qualifying_peak_bps = 0;
		uint32_t oversized_peak_bps = 0;

		for (size_t i = 0; i < entries.size(); ++i)
		{
			total_bytes += entries[i].first;
			total_duration_us += entries[i].second;

			uint64_t window_bytes = 0;
			int64_t window_duration_us = 0;
			for (size_t j = i; j < entries.size(); ++j)
			{
				window_bytes += entries[j].first;
				window_duration_us += entries[j].second;

				if (j == i && window_duration_us > max_window_us)
				{
					oversized_peak_bps = std::max(oversized_peak_bps, ClampQualifyingBps(window_bytes, window_duration_us));
					break;
				}
				if (window_duration_us > max_window_us)
				{
					break;
				}
				if (window_duration_us >= min_window_us)
				{
					qualifying_peak_bps = std::max(qualifying_peak_bps, ClampQualifyingBps(window_bytes, window_duration_us));
				}
			}
		}

		if (total_bytes == 0 || total_duration_us <= 0)
		{
			return {0U, 0U};
		}

		const uint32_t avg_bps = ClampQualifyingBps(total_bytes, total_duration_us);
		const uint32_t window_peak_bps = (qualifying_peak_bps > 0) ? qualifying_peak_bps : oversized_peak_bps;
		return {std::max(window_peak_bps, avg_bps), avg_bps};
	}

	std::shared_ptr<SegmentInfo> GetLastSegmentInfo() const;

	bool SaveOldSegmentInfo(std::shared_ptr<SegmentInfo> &segment_info);

	ov::String MakeChunklist(const ov::String &query_string, bool skip, bool legacy, bool rewind, bool vod = false, uint32_t vod_start_segment_number = 0, uint64_t *out_cache_version = nullptr) const;

	// EXT-X-KEY tag for the given content version, empty when that version carries
	// no key (unencrypted, or unknown version)
	ov::String MakeExtXKey(uint32_t content_version) const;

	ov::String MakeMarkers(const std::vector<std::shared_ptr<Marker>> &markers) const;

	std::shared_ptr<const MediaTrack> _track;

	ov::String _url;

	double _target_duration = 0;
	uint32_t _max_segment_count = 0;
	double _part_target_duration = 0;
	double _max_part_duration = 0;
	double _part_hold_back = 0;
	ov::String _map_uri;
	bool _preload_hint_enabled = true;

	// Track version of the most recently started segment; a segment starting with a
	// different version gets the discontinuity flag. Guarded by _segments_guard.
	std::optional<uint32_t> _last_started_track_version;

	// Map of the hinted-but-not-yet-listed partial. Emitted as a TYPE=MAP preload
	// hint while it differs from the last listed map. Guarded by _segments_guard.
	ov::String _upcoming_map_uri;
	// Content version of that partial. Its EXT-X-KEY is emitted with the map hint when
	// it is known and differs from the key in effect, so a license can be fetched ahead
	std::optional<uint32_t> _upcoming_content_version;

	// Called with _segments_guard held; versions are non-decreasing along segments
	ov::String MakeCodecsUnionInternal(uint32_t min_track_version) const;

	// Track version : codecs parameter, learned from the first partial of each
	// version's segments. Guarded by _segments_guard.
	std::map<uint32_t, ov::String> _version_codecs;

	// Discontinuity-flagged segments that left the live window (EXT-X-DISCONTINUITY-SEQUENCE base)
	std::atomic<int64_t> _removed_discontinuity_count = 0;
	// Total flagged segments ever, to decide whether the tag set must be emitted
	std::atomic<int64_t> _total_discontinuity_count = 0;

	std::atomic<int64_t> _last_segment_sequence = -1;
	std::atomic<int64_t> _last_completed_segment_sequence = -1;
	std::atomic<int64_t> _last_partial_segment_sequence = -1;

	// Segment number, SegmentInfo
	std::map<int64_t, std::shared_ptr<SegmentInfo>> _segments;

	// old_segments is for only HLS dump
	std::map<int64_t, std::shared_ptr<SegmentInfo>> _old_segments;
	mutable std::shared_mutex _segments_guard;

	bool _keep_old_segments = false;

	bool _first_segment = true;

	std::map<int32_t, std::shared_ptr<LLHlsChunklist>> _renditions;
	mutable std::shared_mutex _renditions_guard;

	ov::String _cached_default_chunklist;
	uint64_t _chunklist_cache_version = 0;
	uint64_t _applied_chunklist_cache_version = 0;
	mutable std::shared_mutex _cached_default_chunklist_guard;

	std::shared_ptr<ov::Data> _cached_default_chunklist_gzip;
	mutable std::shared_mutex _cached_default_chunklist_gzip_guard;

	std::atomic<bool> _bitrate_refresh_pending{false};

	// CENC key material per content version, so each segment's EXT-X-KEY matches the
	// key its version was packaged with. A single entry when there is no key rotation.
	// Guarded by _segments_guard.
	std::map<uint32_t, bmff::CencProperty> _cenc_properties;

	// Drop the keys of versions no segment can list any more
	void DropUnreferencedCencProperties();

	bool _end_list = false;

	int64_t _wallclock_offset_ms = 0;

	std::shared_ptr<Marker> _root_marker;

	void UpdateCacheForDefaultChunklist();
};