//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================

#include "llhls_chunklist.h"
#include "llhls_cenc_key.h"
#include "llhls_private.h"
#include <base/ovlibrary/zip.h>

LLHlsChunklist::LLHlsChunklist(const ov::String &url, const std::shared_ptr<const MediaTrack> &track, 
							uint32_t segment_count, uint32_t target_duration, double part_target_duration, 
							const ov::String &map_uri, bool preload_hint_enabled)
{
	_url = url;
	_track = track;
	_target_duration = target_duration;
	_max_segment_count = segment_count;
	_max_part_duration = 0;
	_part_target_duration = part_target_duration;
	_map_uri = map_uri;
	_preload_hint_enabled = preload_hint_enabled;

	logtt("LLHLS Chunklist has been created. track(%s)", _track->GetVariantName().CStr());
}

LLHlsChunklist::~LLHlsChunklist()
{
	logtt("Chunklist has been deleted. %s", GetTrack()->GetVariantName().CStr());
}

// Set all renditions info for ABR
void LLHlsChunklist::SetRenditions(const std::map<int32_t, std::shared_ptr<LLHlsChunklist>> &renditions)
{
	// lock
	std::lock_guard<std::shared_mutex> lock(_renditions_guard);
	_renditions = renditions;
}

void LLHlsChunklist::EnableCenc(uint32_t content_version, const bmff::CencProperty &cenc_property)
{
	std::lock_guard<std::shared_mutex> lock(_segments_guard);
	_cenc_properties[content_version] = cenc_property;

	DropUnreferencedCencProperties();
}

// Called with _segments_guard held
void LLHlsChunklist::DropUnreferencedCencProperties()
{
	// A listed segment whose key is gone would inherit the previous EXT-X-KEY and fail to
	// decrypt, so a version's key may only be dropped once no segment can list it.
	// Dumped output keeps every segment ever produced, so every key stays referenced.
	if (_keep_old_segments == true || _segments.empty() == true)
	{
		return;
	}

	// Versions are non-decreasing along segment numbers, so anything below the oldest
	// retained segment's version can no longer appear in any view of the playlist
	auto min_referenced_version = _segments.begin()->second->GetTrackVersion();

	_cenc_properties.erase(_cenc_properties.begin(), _cenc_properties.lower_bound(min_referenced_version));
}

void LLHlsChunklist::Release()
{
	// lock
	std::lock_guard<std::shared_mutex> lock(_renditions_guard);
	_renditions.clear();
}

void LLHlsChunklist::SetEndList()
{
	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		_end_list = true;
		RebuildActiveBandwidthCacheLocked();
		++_chunklist_cache_version;
	}

	UpdateCacheForDefaultChunklist();
}

void LLHlsChunklist::SetWallclockOffset(int64_t offset_ms)
{
	_wallclock_offset_ms = offset_ms;
}

int64_t LLHlsChunklist::GetWallclockOffset() const
{
	return _wallclock_offset_ms;
}

void LLHlsChunklist::SaveOldSegmentInfo(bool enable)
{
	bool refresh_cache = false;
	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		_keep_old_segments = enable;
		if (_keep_old_segments == false && _old_segments.empty() == false)
		{
			_old_segments.clear();
			if (_end_list == true)
			{
				RebuildActiveBandwidthCacheLocked();
				++_chunklist_cache_version;
				refresh_cache = true;
			}
		}
	}

	if (refresh_cache)
	{
		UpdateCacheForDefaultChunklist();
	}
}

void LLHlsChunklist::RefreshActiveSegmentStartWindowLocked(std::map<int64_t, ActiveSegmentBandwidthEntry>::iterator start_it)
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

	const int64_t target_duration_us = static_cast<int64_t>(GetTargetDuration()) * 1000000LL;
	const int64_t min_window_us = (target_duration_us > 0) ? (target_duration_us / 2) : 0;
	const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + min_window_us) : std::numeric_limits<int64_t>::max();

	uint32_t new_qual = 0;
	uint32_t new_oversized = 0;
	uint64_t window_bytes = 0;
	int64_t window_duration_us = 0;
	for (auto end_it = start_it; end_it != _active_completed_segments.end(); ++end_it)
	{
		window_bytes += end_it->second.bytes;
		window_duration_us += end_it->second.duration_us;
		if (end_it == start_it && window_duration_us > max_window_us)
		{
			new_oversized = ClampQualifyingBps(window_bytes, window_duration_us);
			break;
		}
		if (window_duration_us > max_window_us)
		{
			break;
		}
		if (window_duration_us >= min_window_us)
		{
			new_qual = std::max(new_qual, ClampQualifyingBps(window_bytes, window_duration_us));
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

void LLHlsChunklist::RefreshActivePredecessorsLocked(std::map<int64_t, ActiveSegmentBandwidthEntry>::iterator pivot_it)
{
	const int64_t target_duration_us = static_cast<int64_t>(GetTargetDuration()) * 1000000LL;
	const int64_t max_window_us = (target_duration_us > 0) ? (target_duration_us + (target_duration_us / 2)) : std::numeric_limits<int64_t>::max();

	int64_t suffix_before_pivot_us = 0;
	auto cur = pivot_it;
	while (cur != _active_completed_segments.begin())
	{
		--cur;
		if (suffix_before_pivot_us >= max_window_us)
		{
			break;
		}
		RefreshActiveSegmentStartWindowLocked(cur);
		suffix_before_pivot_us += cur->second.duration_us;
	}
}

void LLHlsChunklist::RecordCompletedSegmentBandwidthLocked(const std::shared_ptr<SegmentInfo> &segment)
{
	if (segment == nullptr || segment->IsCompleted() == false)
	{
		return;
	}

	const int64_t seq = segment->GetSequence();
	auto existing = _active_completed_segments.find(seq);
	if (existing != _active_completed_segments.end())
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
		_active_completed_bytes -= existing->second.bytes;
		_active_completed_duration_us -= existing->second.duration_us;
		auto next_it = _active_completed_segments.erase(existing);

		const uint64_t seg_bytes = segment->GetSize();
		const int64_t seg_duration_us = std::llround(segment->GetDuration() * 1000000.0);
		if (seg_bytes == 0 || seg_duration_us <= 0)
		{
			RefreshActivePredecessorsLocked(next_it);
			RebuildActiveBandwidthCacheLocked();
			return;
		}
	}

	const uint64_t seg_bytes = segment->GetSize();
	const int64_t seg_duration_us = std::llround(segment->GetDuration() * 1000000.0);
	if (seg_bytes > 0 && seg_duration_us > 0)
	{
		auto [ins_it, _] = _active_completed_segments.emplace(seq, ActiveSegmentBandwidthEntry{seg_bytes, seg_duration_us, 0U, 0U});
		_active_completed_bytes += seg_bytes;
		_active_completed_duration_us += seg_duration_us;
		RefreshActiveSegmentStartWindowLocked(ins_it);
		RefreshActivePredecessorsLocked(ins_it);
	}

	RebuildActiveBandwidthCacheLocked();
}

void LLHlsChunklist::RemoveCompletedSegmentBandwidthLocked(int64_t segment_sequence)
{
	auto existing = _active_completed_segments.find(segment_sequence);
	if (existing != _active_completed_segments.end())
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
		_active_completed_bytes -= existing->second.bytes;
		_active_completed_duration_us -= existing->second.duration_us;
		auto next_it = _active_completed_segments.erase(existing);
		RefreshActivePredecessorsLocked(next_it);
	}

	RebuildActiveBandwidthCacheLocked();
}

void LLHlsChunklist::RebuildActiveBandwidthCacheLocked()
{
	if (_end_list == true)
	{
		const uint64_t finalized = PackBitrateMetrics(ComputeVodSegmentBitratesLocked(0));
		_cached_rewind_bitrates.store(finalized, std::memory_order_release);
		_cached_live_bitrates.store(finalized, std::memory_order_release);
		return;
	}

	uint64_t rewind_packed = 0;
	if (_active_completed_bytes > 0 && _active_completed_duration_us > 0 && _active_completed_segments.empty() == false)
	{
		const uint32_t rewind_avg = ClampQualifyingBps(_active_completed_bytes, _active_completed_duration_us);
		uint32_t rewind_window_peak = 0;
		if (_rewind_qualifying_peaks.empty() == false)
		{
			rewind_window_peak = *_rewind_qualifying_peaks.rbegin();
		}
		else if (_rewind_oversized_peaks.empty() == false)
		{
			rewind_window_peak = *_rewind_oversized_peaks.rbegin();
		}
		rewind_packed = PackBitrateMetrics({std::max(rewind_window_peak, rewind_avg), rewind_avg});
	}
	_cached_rewind_bitrates.store(rewind_packed, std::memory_order_release);

	uint64_t live_packed = 0;
	if (_segments.empty() == false && _active_completed_segments.empty() == false)
	{
		int64_t live_min_seq = _segments.begin()->first;
		const int64_t last_completed = _last_completed_segment_sequence.load(std::memory_order_relaxed);
		if (_max_segment_count > 0 && last_completed >= 0)
		{
			const int64_t target_seq = last_completed - static_cast<int64_t>(_max_segment_count);
			if (target_seq > live_min_seq)
			{
				live_min_seq = target_seq;
			}
		}

		std::vector<std::pair<uint64_t, int64_t>> live_entries;
		for (auto it = _active_completed_segments.lower_bound(live_min_seq); it != _active_completed_segments.end(); ++it)
		{
			live_entries.emplace_back(it->second.bytes, it->second.duration_us);
		}
		const int64_t target_duration_us = static_cast<int64_t>(GetTargetDuration()) * 1000000LL;
		live_packed = PackBitrateMetrics(ComputeQualifyingWindowBitrates(live_entries, target_duration_us));
	}
	_cached_live_bitrates.store(live_packed, std::memory_order_release);
}

const std::shared_ptr<const MediaTrack> &LLHlsChunklist::GetTrack() const
{
	return _track;
}

const ov::String& LLHlsChunklist::GetUrl() const
{
	return _url;
}

bool LLHlsChunklist::HasMapUri() const
{
	// _map_uri is fixed at construction
	return _map_uri.IsEmpty() == false;
}

void LLHlsChunklist::SetPartHoldBack(const float &part_hold_back)
{
	_part_hold_back = part_hold_back;
}

bool LLHlsChunklist::CreateSegmentInfo(const SegmentInfo &info)
{
	logtt("UpdateSegmentInfo[Track : %s/%s]: %s", _track->GetPublicName().CStr(), _track->GetVariantName().CStr(), info.ToString().CStr());

	// Lock
	std::unique_lock<std::shared_mutex> lock(_segments_guard);
	// Create segment
	auto segment = std::make_shared<SegmentInfo>(info);
	_segments.emplace(segment->GetSequence(), segment);
	if (segment->IsCompleted() == true)
	{
		RecordCompletedSegmentBandwidthLocked(segment);
	}

	return true;
}

bool LLHlsChunklist::CompleteSegmentInfo(uint32_t segment_sequence, const ov::String &next_partial_url, const ov::String &next_partial_map_uri, std::optional<uint32_t> next_partial_track_version, const std::vector<std::shared_ptr<Marker>> &markers)
{
	std::shared_ptr<SegmentInfo> segment = GetSegmentInfo(segment_sequence);
	if (segment == nullptr)
	{
		logte("Could not find segment info to complete. segment(%u)", segment_sequence);
		return false;
	}

	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		segment->SetCompleted();
		if (markers.empty() == false)
		{
			segment->SetMarkers(markers);
		}
		_last_completed_segment_sequence = segment_sequence;
		_first_segment = false;

		auto &partial_segments = segment->GetPartialSegments();
		if (partial_segments.empty() == false && next_partial_url.IsEmpty() == false)
		{
			partial_segments.back()->SetNextUrl(next_partial_url);
		}

		_upcoming_map_uri = next_partial_map_uri;
		_upcoming_content_version = next_partial_track_version;
		RecordCompletedSegmentBandwidthLocked(segment);
		++_chunklist_cache_version;
	}

	UpdateCacheForDefaultChunklist();

	return true;
}

ov::String LLHlsChunklist::GetListedCodecsUnion() const
{
	std::shared_lock<std::shared_mutex> lock(_segments_guard);
	if (_segments.empty() == true)
	{
		return "";
	}

	// Keyed off the oldest retained segment, which trails the listed window by a
	// few segments; a codec lingers in the union a little after leaving the window,
	// which is a harmless superset for the CODECS attribute
	return MakeCodecsUnionInternal(_segments.begin()->second->GetTrackVersion());
}

ov::String LLHlsChunklist::GetAllCodecsUnion() const
{
	std::shared_lock<std::shared_mutex> lock(_segments_guard);
	return MakeCodecsUnionInternal(0);
}

ov::String LLHlsChunklist::MakeCodecsUnionInternal(uint32_t min_track_version) const
{
	// Versions can share the same parameter (e.g. a samplerate-only change)
	ov::String codecs_union;
	std::vector<ov::String> distinct_codecs;
	for (auto it = _version_codecs.lower_bound(min_track_version); it != _version_codecs.end(); it++)
	{
		const auto &codecs = it->second;
		if (codecs.IsEmpty() == true)
		{
			continue;
		}

		bool exists = false;
		for (const auto &existing : distinct_codecs)
		{
			if (existing == codecs)
			{
				exists = true;
				break;
			}
		}

		if (exists == true)
		{
			continue;
		}

		distinct_codecs.push_back(codecs);
		if (codecs_union.IsEmpty() == false)
		{
			codecs_union.Append(",");
		}
		codecs_union.Append(codecs);
	}

	return codecs_union;
}

void LLHlsChunklist::SetUpcomingMapUri(const ov::String &map_uri, std::optional<uint32_t> track_version)
{
	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		_upcoming_map_uri = map_uri;
		_upcoming_content_version = track_version;
		++_chunklist_cache_version;
	}

	UpdateCacheForDefaultChunklist();
}

bool LLHlsChunklist::AppendPartialSegmentInfo(uint32_t segment_sequence, const SegmentInfo &info)
{
	std::shared_ptr<SegmentInfo> segment = GetSegmentInfo(segment_sequence);
	if (segment == nullptr)
	{
		logte("Could not find segment info. segment(%d)", segment_sequence);
		return false;
	}

	{
		std::lock_guard<std::shared_mutex> lock(_segments_guard);
		// part duration is calculated on first segment
		if (_first_segment == true)
		{
			_max_part_duration = std::max(_max_part_duration, info.GetDuration());
		}

		// A starting segment is stamped with the configuration it was packaged
		// against; a version different from the previous segment or an explicitly
		// flagged boundary cut is a discontinuity
		if (segment->GetPartialSegmentsCount() == 0)
		{
			segment->SetTrackVersion(info.GetTrackVersion());
			segment->SetMapUri(info.GetMapUri());

			// The chunklist learns each version's codecs from its segments
			if (info.GetCodecsParameter().IsEmpty() == false)
			{
				_version_codecs[info.GetTrackVersion()] = info.GetCodecsParameter();
			}

			// Only an explicitly flagged boundary (a track configuration change) is a
			// discontinuity. A DRM key rotation also starts a new version and map but is
			// seamless, so the chunklist must not infer a discontinuity from the version
			// change alone.
			if (info.IsDiscontinuity() == true)
			{
				segment->SetDiscontinuity();
				_total_discontinuity_count++;
			}

			// A new version (a track change or a key rotation) makes the hinted map
			// inline from this partial on
			if (info.IsDiscontinuity() == true ||
				(_last_started_track_version.has_value() == true &&
				 _last_started_track_version.value() != info.GetTrackVersion()))
			{
				_upcoming_map_uri.Clear();
				_upcoming_content_version.reset();
			}

			_last_started_track_version = info.GetTrackVersion();
		}

		if (info.IsCompleted() == true)
		{
			segment->SetCompleted();
			_last_completed_segment_sequence = segment_sequence;
			_first_segment = false;

			// The map of the partial hinted next. A key rotation opening the next
			// segment makes it differ from this segment's, and the hint reads it
			if (info.GetUpcomingMapUri().IsEmpty() == false)
			{
				_upcoming_map_uri = info.GetUpcomingMapUri();
				_upcoming_content_version = info.GetUpcomingTrackVersion();
			}
		}
	
		_last_segment_sequence = segment_sequence;
		_last_partial_segment_sequence = info.GetSequence();

		segment->InsertPartialSegmentInfo(std::make_shared<SegmentInfo>(info));
		if (segment->IsCompleted() == true)
		{
			RecordCompletedSegmentBandwidthLocked(segment);
		}
		++_chunklist_cache_version;
	}

	UpdateCacheForDefaultChunklist();

	return true;
}

bool LLHlsChunklist::RemoveSegmentInfo(uint32_t segment_sequence)
{
	{
		std::unique_lock<std::shared_mutex> lock(_segments_guard);

		logtt("RemoveSegmentInfo[Track : %s/%s]: %u", _track->GetPublicName().CStr(), _track->GetVariantName().CStr(), segment_sequence);

		if (_segments.empty())
		{
			return false;
		}

		auto old_segment = _segments.begin()->second;
		if (old_segment->GetSequence() != segment_sequence)
		{
			logtc("The sequence number of the segment to be deleted is not the first segment. segment(%u) first(%" PRId64 ")", segment_sequence, old_segment->GetSequence());
			return false;
		}

		if (old_segment->IsDiscontinuity() == true)
		{
			// Its EXT-X-DISCONTINUITY tag leaves the playlist with it
			_removed_discontinuity_count++;
		}

		SaveOldSegmentInfo(old_segment);

		_segments.erase(segment_sequence);
		RemoveCompletedSegmentBandwidthLocked(segment_sequence);
		const uint64_t invalidated_version = ++_chunklist_cache_version;

		// Atomically invalidate both plain and gzip caches before releasing _segments_guard
		// so no concurrent reader can ever pair lowered segment bitrates with a cached
		// chunklist that still lists the removed segment.
		std::lock_guard<std::shared_mutex> plain_lock(_cached_default_chunklist_guard);
		std::lock_guard<std::shared_mutex> gzip_lock(_cached_default_chunklist_gzip_guard);
		_cached_default_chunklist.Clear();
		_cached_default_chunklist_gzip.reset();
		_applied_chunklist_cache_version = invalidated_version;
	}

	UpdateCacheForDefaultChunklist();

	return true;
}

void LLHlsChunklist::UpdateCacheForDefaultChunklist()
{
	// no query string, no skip, no legacy, all segments
	uint64_t snapshot_version = 0;
	ov::String chunklist = MakeChunklist("", false, false, true, false, 0, &snapshot_version);
	auto gzip_data = chunklist.IsEmpty() ? nullptr : ov::Zip::CompressGzip(chunklist.ToData(false));

	std::lock_guard<std::shared_mutex> plain_lock(_cached_default_chunklist_guard);
	std::lock_guard<std::shared_mutex> gzip_lock(_cached_default_chunklist_gzip_guard);
	if (snapshot_version >= _applied_chunklist_cache_version)
	{
		_cached_default_chunklist = std::move(chunklist);
		_cached_default_chunklist_gzip = std::move(gzip_data);
		_applied_chunklist_cache_version = snapshot_version;
	}
}

bool LLHlsChunklist::SaveOldSegmentInfo(std::shared_ptr<SegmentInfo> &segment_info)
{
	if (_keep_old_segments == false)
	{
		return true;
	}

	// no longer need partial segment info - for memory saving
	segment_info->ClearPartialSegments();

	logtt("Save old segment info: %" PRId64 " / %s", segment_info->GetSequence(), segment_info->GetUrl().CStr());

	_old_segments.emplace(segment_info->GetSequence(), segment_info);

	//TODD[CRITICAL](Getroot): _old_segments must be saved to file because memory should be exhausted

	return true;
}

std::shared_ptr<LLHlsChunklist::SegmentInfo> LLHlsChunklist::GetLastSegmentInfo() const
{
	// lock
	std::shared_lock<std::shared_mutex> lock(_segments_guard);

	if (_segments.empty())
	{
		return nullptr;
	}

	return _segments.rbegin()->second;
}

std::shared_ptr<LLHlsChunklist::SegmentInfo> LLHlsChunklist::GetSegmentInfo(uint32_t segment_sequence) const
{
	// lock
	std::shared_lock<std::shared_mutex> lock(_segments_guard);

	auto it = _segments.find(segment_sequence);
	if (it == _segments.end())
	{
		return nullptr;
	}

	return it->second;
}

bool LLHlsChunklist::GetLastSequenceNumber(int64_t &msn, int64_t &psn) const
{
	std::shared_lock<std::shared_mutex> lock(_segments_guard);
	msn = _last_segment_sequence;
	psn = _last_partial_segment_sequence;
	return true;
}

ov::String LLHlsChunklist::MakeExtXKey(uint32_t content_version) const
{
	auto it = _cenc_properties.find(content_version);
	if (it == _cenc_properties.end())
	{
		return "";
	}

	// A version produced in the clear (a codec CENC cannot encrypt) has to end the scope of
	// the preceding key, otherwise its segments are still covered by it and players try to
	// decrypt them. METHOD=NONE carries no other attribute.
	if (it->second.scheme == bmff::CencProtectScheme::None)
	{
		return "#EXT-X-KEY:METHOD=NONE";
	}

	return pub::llhls::MakeCencKeyTag(it->second, pub::llhls::PlaylistType::Media);
}

ov::String LLHlsChunklist::MakeChunklist(const ov::String &query_string, bool skip, bool legacy, bool rewind, bool vod, uint32_t vod_start_segment_number, uint64_t *out_cache_version) const
{
	std::shared_lock<std::shared_mutex> segment_lock(_segments_guard);
	if (out_cache_version != nullptr)
	{
		*out_cache_version = _chunklist_cache_version;
	}
	uint8_t version = 6;
	if (_segments.size() == 0)
	{
		return "";
	}

	if (_end_list == true)
	{
		vod = true;
	}

	if (vod == true)
	{
		// VoD doesn't need Low-Latency HLS
		legacy = true;
	}

	// TODO(Getroot) : Implement _HLS_skip=YES (skip = true)

	ov::String playlist(20480);

	playlist.AppendFormat("#EXTM3U\n");

	// debug info
	// playlist.AppendFormat("#// query_string(%s) skip(%s) legacy(%s) rewind(%s) vod(%s) vod_start_segment_number(%u)\n", 
	//  					query_string.CStr(), skip ? "YES" : "NO", legacy ? "YES" : "NO", rewind ? "YES" : "NO", vod ? "YES" : "NO", vod_start_segment_number);


	if (legacy == true)
	{
		version = 6;
	}
	playlist.AppendFormat("#EXT-X-VERSION:%d\n", version);
	// Note that in protocol version 6, the semantics of the EXT-
	// X-TARGETDURATION tag changed slightly.  In protocol version 5 and
	// earlier it indicated the maximum segment duration; in protocol
	// version 6 and later it indicates the the maximum segment duration
	// rounded to the nearest integer number of seconds.
	auto target_duration = static_cast<uint32_t>(std::round(_target_duration));
	playlist.AppendFormat("#EXT-X-TARGETDURATION:%u\n", target_duration);

	// Low Latency Mode
	if (legacy == false)
	{
		// X-SERVER-CONTROL
		playlist.AppendFormat("#EXT-X-SERVER-CONTROL:CAN-BLOCK-RELOAD=YES,PART-HOLD-BACK=%f\n", _part_hold_back);
		playlist.AppendFormat("#EXT-X-PART-INF:PART-TARGET=%lf\n", _part_target_duration);
	}
	else
	{
		// X-PLAYLIST-TYPE
		// playlist.AppendFormat("#EXT-X-SERVER-CONTROL:HOLD-BACK=%u\n", target_duration * 3);
	}

	std::shared_ptr<LLHlsChunklist::SegmentInfo> first_segment = nullptr;
	auto last_segment = _segments.rbegin()->second;
	if (last_segment == nullptr)
	{
		// no segment info
		return "";
	}

	// skip empty segment info 
	if (last_segment->GetPartialSegmentsCount() == 0)
	{
		if (_segments.size() > 1)
		{
			last_segment = std::prev(_segments.end(), 2)->second;
		}
	}

	if (last_segment == nullptr || last_segment->GetPartialSegmentsCount() == 0)
	{
		return "";
	}

	if (rewind == true)
	{
		first_segment = _segments.begin()->second;
	}
	else if (vod == true)
	{
		// find vod_start_segment_number
		auto it = _segments.find(vod_start_segment_number);
		if (it != _segments.end())
		{
			first_segment = it->second;
		}
		else
		{
			// vod_start_segment_number should be in old_segments
			first_segment = _segments.begin()->second;
		}
	}
	else
	{
		// max segment count is _segment_count
		uint32_t segment_size = _segments.size();
		if (last_segment->IsCompleted() == false)
		{
			segment_size -= 1;
		}

		uint32_t shift_count = segment_size > _max_segment_count ? _max_segment_count : segment_size - 1;
		auto it = _segments.find(_last_completed_segment_sequence - shift_count);
		if (it == _segments.end())
		{
			logte("Could not find segment info. last_completed_segment_sequence(%" PRId64 ") segment_count(%d)", _last_completed_segment_sequence.load(), _max_segment_count);
			return "";
		}

		first_segment = it->second;
	}

	playlist.AppendFormat("#EXT-X-MEDIA-SEQUENCE:%" PRId64 "\n", vod == false ? first_segment->GetSequence() : static_cast<int64_t>(0));

	if (_total_discontinuity_count > 0)
	{
		int64_t discontinuity_sequence = _removed_discontinuity_count;

		if (vod == true)
		{
			// Removed segments listed again in the VOD playlist reclaim their tags
			for (const auto &[number, old_segment] : _old_segments)
			{
				if (number >= vod_start_segment_number && old_segment->IsDiscontinuity() == true)
				{
					discontinuity_sequence--;
				}
			}
		}

		// Retained segments ahead of the playlist window count as removed for this view
		for (auto it = _segments.begin(); it != _segments.end() && it->first < first_segment->GetSequence(); it++)
		{
			if (it->second->IsDiscontinuity() == true)
			{
				discontinuity_sequence++;
			}
		}

		playlist.AppendFormat("#EXT-X-DISCONTINUITY-SEQUENCE:%" PRId64 "\n", discontinuity_sequence);
	}

	// The map of the first listed segment leads the playlist, following segments
	// declare a new EXT-X-MAP when theirs differs
	ov::String current_map_uri = _map_uri;
	uint32_t current_content_version = 0;
	bool has_current_content_version = false;
	{
		std::shared_ptr<SegmentInfo> first_listed_segment = first_segment;
		if (vod == true)
		{
			for (const auto &[number, old_segment] : _old_segments)
			{
				if (number < vod_start_segment_number)
				{
					continue;
				}

				first_listed_segment = old_segment;
				break;
			}
		}

		if (first_listed_segment != nullptr)
		{
			if (first_listed_segment->GetMapUri().IsEmpty() == false)
			{
				current_map_uri = first_listed_segment->GetMapUri();
			}

			current_content_version = first_listed_segment->GetTrackVersion();
			has_current_content_version = true;
		}
	}

	if (current_map_uri.IsEmpty() == false)
	{
		playlist.AppendFormat("#EXT-X-MAP:URI=\"%s", current_map_uri.CStr());
		if (query_string.IsEmpty() == false)
		{
			playlist.AppendFormat("?%s", query_string.CStr());
		}
		playlist.AppendFormat("\"\n");
	}

	// The EXT-X-KEY in effect. Re-emitted only when the key changes (a rotation), so
	// a track change that keeps the same key does not repeat it.
	ov::String current_ext_x_key;
	auto emit_ext_x_key_if_changed = [&](uint32_t content_version) {
		auto ext_x_key = MakeExtXKey(content_version);
		if (ext_x_key.IsEmpty() == true || ext_x_key == current_ext_x_key)
		{
			return;
		}

		// METHOD=NONE ends the scope of the key in effect, so it is only meaningful once
		// a key has been advertised. Without this an unprotected stream, or a window that
		// no longer lists any protected segment, would carry a tag that ends nothing.
		if (current_ext_x_key.IsEmpty() == true && ext_x_key.HasPrefix("#EXT-X-KEY:METHOD=NONE") == true)
		{
			return;
		}

		playlist.AppendFormat("%s\n", ext_x_key.CStr());
		current_ext_x_key = ext_x_key;
	};

	// CENC key for the leading segment's content version
	if (has_current_content_version == true)
	{
		emit_ext_x_key_if_changed(current_content_version);
	}

	if (vod == true)
	{
		for (auto &[number, segment] : _old_segments)
		{
			if (number < vod_start_segment_number)
			{
				continue;
			}

			if (segment->IsDiscontinuity() == true)
			{
				playlist.AppendFormat("#EXT-X-DISCONTINUITY\n");
			}

			if (segment->GetMapUri().IsEmpty() == false && segment->GetMapUri() != current_map_uri)
			{
				current_map_uri = segment->GetMapUri();
				playlist.AppendFormat("#EXT-X-MAP:URI=\"%s", current_map_uri.CStr());
				if (query_string.IsEmpty() == false)
				{
					playlist.AppendFormat("?%s", query_string.CStr());
				}
				playlist.AppendFormat("\"\n");

				// A new map means a new content version; its key follows the map
				current_content_version = segment->GetTrackVersion();
				emit_ext_x_key_if_changed(current_content_version);
			}

			std::chrono::system_clock::time_point tp{std::chrono::milliseconds{segment->GetStartTime()}};
			playlist.AppendFormat("#EXT-X-PROGRAM-DATE-TIME:%s\n", ov::Converter::ToISO8601String(tp).CStr());
			playlist.AppendFormat("#EXTINF:%lf,\n", segment->GetDuration());
			playlist.AppendFormat("%s", segment->GetUrl().CStr());
			if (query_string.IsEmpty() == false)
			{
				playlist.AppendFormat("?%s", query_string.CStr());
			}
			playlist.Append("\n");
		}
	}

	// from first_segment to last_segment
	for (auto it = _segments.find(first_segment->GetSequence()) ; it != _segments.end(); it ++)
	{
		auto number = it->first;
		auto segment = it->second;

		if (vod == true && number < vod_start_segment_number)
		{
			continue;
		}

		if (segment->GetPartialSegmentsCount() == 0)
		{
			continue;
		}

		if (legacy == true && (segment->IsCompleted() == false))
		{
			continue;
		}

		if (segment->IsDiscontinuity() == true)
		{
			playlist.AppendFormat("#EXT-X-DISCONTINUITY\n");
		}

		if (segment->GetMapUri().IsEmpty() == false && segment->GetMapUri() != current_map_uri)
		{
			current_map_uri = segment->GetMapUri();
			playlist.AppendFormat("#EXT-X-MAP:URI=\"%s", current_map_uri.CStr());
			if (query_string.IsEmpty() == false)
			{
				playlist.AppendFormat("?%s", query_string.CStr());
			}
			playlist.AppendFormat("\"\n");

			// A new map means a new content version; its key follows the map
			current_content_version = segment->GetTrackVersion();
			emit_ext_x_key_if_changed(current_content_version);
		}

		std::chrono::system_clock::time_point tp{std::chrono::milliseconds{segment->GetStartTime()}};
		playlist.AppendFormat("#EXT-X-PROGRAM-DATE-TIME:%s\n", ov::Converter::ToISO8601String(tp).CStr());

		logtt("MakeChunklist[Track : %s/%s]: segment(%" PRId64 ") duration(%.2f) url(%s) start_time(%" PRId64 ") date_time(%s)",
			_track->GetPublicName().CStr(), _track->GetVariantName().CStr(),
			segment->GetSequence(), segment->GetDuration(), segment->GetUrl().CStr(), segment->GetStartTime(), 
			ov::Converter::ToISO8601String(tp).CStr());

		// Low Latency Mode
		if (legacy == false)
		{
			// Output partial segments info
			// Only output partial segments for the last 4 segments.
			if (segment->GetSequence() > last_segment->GetSequence() - 3)
			{
				for (auto &partial_segment : segment->GetPartialSegments())
				{
					playlist.AppendFormat("#EXT-X-PART:DURATION=%lf,URI=\"%s",
										partial_segment->GetDuration(), partial_segment->GetUrl().CStr());
					if (query_string.IsEmpty() == false)
					{
						playlist.AppendFormat("?%s", query_string.CStr());
					}
					playlist.AppendFormat("\"");
					if (partial_segment->IsIndependent() == true)
					{
						playlist.AppendFormat(",INDEPENDENT=YES");
					}

					playlist.Append("\n");
				}
			}
		}

		// Print completed segment info (EXTINF + segment URI)
		if (segment->IsCompleted())
		{
			playlist.AppendFormat("#EXTINF:%lf,\n", segment->GetDuration());
			playlist.AppendFormat("%s", segment->GetUrl().CStr());
			if (query_string.IsEmpty() == false)
			{
				playlist.AppendFormat("?%s", query_string.CStr());
			}
			playlist.Append("\n");
		}

		// Output PRELOAD-HINT after the last segment (including after EXTINF if completed)
		if (legacy == false && _preload_hint_enabled == true &&
			segment->GetSequence() == last_segment->GetSequence() &&
			segment->GetPartialSegmentsCount() > 0)
		{
			// The hinted partial opens a new map after a boundary cut; hint the new
			// initialization section too so clients can fetch it ahead
			if (_upcoming_map_uri.IsEmpty() == false && _upcoming_map_uri != current_map_uri)
			{
				// The key of the hinted partial goes out with its map, so a client can
				// fetch the license before the partial arrives
				if (_upcoming_content_version.has_value() == true)
				{
					emit_ext_x_key_if_changed(_upcoming_content_version.value());
				}

				playlist.AppendFormat("#EXT-X-PRELOAD-HINT:TYPE=MAP,URI=\"%s", _upcoming_map_uri.CStr());
				if (query_string.IsEmpty() == false)
				{
					playlist.AppendFormat("?%s", query_string.CStr());
				}
				playlist.AppendFormat("\"\n");
			}

			auto &last_partial = segment->GetPartialSegments().back();
			playlist.AppendFormat("#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"%s", last_partial->GetNextUrl().CStr());
			if (query_string.IsEmpty() == false)
			{
				playlist.AppendFormat("?%s", query_string.CStr());
			}
			playlist.AppendFormat("\"\n");
		}
	}
	segment_lock.unlock();

#if 1
	// only for live and low-latency mode
	if (vod == false && legacy == false)
	{
		// Output #EXT-X-RENDITION-REPORT
		// lock
		std::shared_lock<std::shared_mutex> rendition_lock(_renditions_guard);
		for (const auto &[track_id, rendition] : _renditions)
		{
			// Skip mine 
			if (track_id == static_cast<int32_t>(_track->GetId()))
			{
				continue;
			}

			playlist.AppendFormat("#EXT-X-RENDITION-REPORT:URI=\"%s", rendition->GetUrl().CStr());
			if (query_string.IsEmpty() == false)
			{
				playlist.AppendFormat("?%s", query_string.CStr());
			}
			playlist.AppendFormat("\"");

			// LAST-MSN, LAST-PART
			int64_t last_msn, last_part;
			rendition->GetLastSequenceNumber(last_msn, last_part);

			if (legacy == true && last_msn > 0)
			{
				// https://datatracker.ietf.org/doc/html/draft-pantos-hls-rfc8216bis#section-4.4.5.4
				// If the Rendition contains Partial Segments then this value is the Media Sequence Number of the last Partial Segment. 

				// In legacy, the completed msn is reported.
				last_msn -= 1;
			}

			playlist.AppendFormat(",LAST-MSN=%" PRIu64 "", last_msn);

			if (legacy == false)
			{
				playlist.AppendFormat(",LAST-PART=%" PRIu64 "", last_part);
			}
			
			playlist.AppendFormat("\n");
		}
	}
#endif

	if (vod == true)
	{
		playlist.AppendFormat("#EXT-X-ENDLIST\n");
	}

	return playlist;
}

ov::String LLHlsChunklist::ToString(const ov::String &query_string, bool skip, bool legacy, bool rewind, bool vod, uint32_t vod_start_segment_number) const
{
	if (query_string.IsEmpty() && skip == false && legacy == false && rewind == true && vod == false && vod_start_segment_number == 0)
	{
		// return cached chunklist for default chunklist
		std::shared_lock<std::shared_mutex> lock(_cached_default_chunklist_guard);
		if (_cached_default_chunklist.IsEmpty() == false)
		{
			return _cached_default_chunklist;
		}
	}

	return MakeChunklist(query_string, skip, legacy, rewind, vod, vod_start_segment_number);
}

std::shared_ptr<const ov::Data> LLHlsChunklist::ToGzipData(const ov::String &query_string, bool skip, bool legacy, bool rewind) const
{
	if (query_string.IsEmpty() && skip == false && legacy == false && rewind == true)
	{
		std::shared_lock<std::shared_mutex> lock(_cached_default_chunklist_gzip_guard);
		if (_cached_default_chunklist_gzip != nullptr)
		{
			return _cached_default_chunklist_gzip;
		}
	}

	return ov::Zip::CompressGzip(ToString(query_string, skip, legacy, rewind).ToData(false));
}
