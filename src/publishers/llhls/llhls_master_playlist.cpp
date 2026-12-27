//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#include "llhls_master_playlist.h"

#include <algorithm>
#include <cstdlib>
#include <limits>

#include <base/ovlibrary/zip.h>

#include "llhls_cenc_key.h"
#include "llhls_private.h"

namespace
{
	constexpr uint32_t kDefaultFallbackBandwidth = 1000000U;

	uint32_t ClampAddUint32(uint32_t a, uint32_t b)
	{
		uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
		return static_cast<uint32_t>(std::min<uint64_t>(sum, std::numeric_limits<uint32_t>::max()));
	}

	LLHlsMasterPlaylist::TrackBitrateMetrics NormalizeBitrateMetrics(LLHlsMasterPlaylist::TrackBitrateMetrics metrics)
	{
		if (metrics.peak_bps == 0 && metrics.avg_bps == 0)
		{
			return {0U, 0U};
		}
		uint32_t avg = (metrics.avg_bps > 0) ? metrics.avg_bps : metrics.peak_bps;
		return {std::max(metrics.peak_bps, avg), avg};
	}

	LLHlsMasterPlaylist::TrackWindowBitrates NormalizeWindowBitrates(const LLHlsMasterPlaylist::TrackWindowBitrates &bitrates)
	{
		return {NormalizeBitrateMetrics(bitrates.live), NormalizeBitrateMetrics(bitrates.rewind)};
	}
}  // namespace

void LLHlsMasterPlaylist::SetDefaultOptions(bool legacy, bool rewind)
{
	_default_legacy = legacy;
	_default_rewind = rewind;
}

void LLHlsMasterPlaylist::SetChunkPath(const ov::String &chunk_path)
{
	_chunk_path = chunk_path;
}

void LLHlsMasterPlaylist::SetCencProperty(const bmff::CencProperty &cenc_property)
{
	_cenc_property = cenc_property;
}

bool LLHlsMasterPlaylist::AddMediaCandidateGroup(const std::shared_ptr<const MediaTrackGroup> &track_group, std::function<ov::String(const std::shared_ptr<const MediaTrack> &track)> chunk_uri_generator)
{
	auto new_group = std::make_shared<MediaGroup>();
	new_group->_group_id = track_group->GetName();

	// Add media info
	bool first = true;
	for (auto &track : track_group->GetTracks())
	{
		bool auto_select = false;
		bool set_default = false;

		if (track->GetMediaType() == cmn::MediaType::Subtitle)
		{
			auto_select = track->IsAutoSelect();
			set_default = track->IsDefault();
		}
		else
		{
			auto_select = true; // All media types except subtitle are auto selected by default
			set_default = first;
		}

		auto new_media_info = std::make_shared<MediaInfo>();
		new_media_info->_group_id = track_group->GetName();
		new_media_info->_type = track->GetMediaType();
		new_media_info->_name = track->GetPublicName();
		new_media_info->_language = track->GetLanguage();
		new_media_info->_characteristics = track->GetCharacteristics();
		new_media_info->_default = set_default;
		new_media_info->_auto_select = auto_select;
		new_media_info->_forced = track->IsForced();
		new_media_info->_instream_id = "";
		new_media_info->_assoc_language = "";
		new_media_info->_uri = chunk_uri_generator(track);
		new_media_info->_track = track;

		new_group->_media_infos.push_back(new_media_info);
		first = false;
	}

	std::lock_guard<std::shared_mutex> lock(_media_groups_guard);
	_media_groups.emplace(new_group->_group_id, new_group);

	return true;
}

bool LLHlsMasterPlaylist::AddMediaCandidate(const LLHlsMasterPlaylist::MediaInfo &media_info)
{
	bool first = false;
	auto media_group = GetMediaGroup(media_info._group_id);
	if (media_group == nullptr)
	{
		media_group = std::make_shared<MediaGroup>();
		media_group->_group_id = media_info._group_id;
		first = true;

		std::lock_guard<std::shared_mutex> lock(_media_groups_guard);
		_media_groups.emplace(media_group->_group_id, media_group);
	}

	bool auto_select = false;
	bool set_default = false;

	if (media_info._type == cmn::MediaType::Subtitle)
	{
		auto_select = media_info._auto_select;
		set_default = media_info._default;
	}
	else
	{
		auto_select = true; // All media types except subtitle are auto selected by default
		set_default = first;
	}

	auto new_media_info = std::make_shared<MediaInfo>();
	new_media_info->_group_id = media_info._group_id;
	new_media_info->_type = media_info._type;
	new_media_info->_name = media_info._name;
	new_media_info->_language = media_info._language;
	new_media_info->_characteristics = media_info._characteristics;
	new_media_info->_auto_select = auto_select;
	new_media_info->_default = set_default;
	new_media_info->_forced = media_info._forced;
	new_media_info->_instream_id = media_info._instream_id;
	new_media_info->_assoc_language = media_info._assoc_language;
	new_media_info->_uri = media_info._uri;
	new_media_info->_track = media_info._track;

	std::lock_guard<std::shared_mutex> lock(_media_groups_guard);
	media_group->_media_infos.push_back(new_media_info);

	return true;
}

void LLHlsMasterPlaylist::SetTrackCodecs(int32_t track_id, const ov::String &codecs)
{
	std::lock_guard<std::shared_mutex> lock(_track_meta_guard);
	_track_codecs[track_id] = codecs;
	++_metrics_version;
}

ov::String LLHlsMasterPlaylist::GetTrackCodecs(const std::shared_ptr<const MediaTrack> &track) const
{
	{
		std::shared_lock<std::shared_mutex> lock(_track_meta_guard);
		auto it = _track_codecs.find(track->GetId());
		if (it != _track_codecs.end() && it->second.IsEmpty() == false)
		{
			return it->second;
		}
	}

	return track->GetCodecsParameter();
}

bool LLHlsMasterPlaylist::HasTrack(int32_t track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_track_meta_guard);
	return _referenced_track_ids.find(track_id) != _referenced_track_ids.end();
}

std::vector<int32_t> LLHlsMasterPlaylist::GetReferencedTrackIds() const
{
	std::shared_lock<std::shared_mutex> lock(_track_meta_guard);
	return std::vector<int32_t>(_referenced_track_ids.begin(), _referenced_track_ids.end());
}

void LLHlsMasterPlaylist::SetTrackSegmentBitrates(int32_t track_id, uint32_t peak_bps, uint32_t avg_bps)
{
	TrackBitrateMetrics m{peak_bps, avg_bps};
	SetTrackSegmentBitrates(track_id, TrackWindowBitrates{m, m});
}

void LLHlsMasterPlaylist::SetTrackSegmentBitrates(int32_t track_id, const TrackWindowBitrates &bitrates)
{
	auto normalized = NormalizeWindowBitrates(bitrates);
	std::lock_guard<std::shared_mutex> lock(_track_meta_guard);
	if (normalized.live.peak_bps == 0 && normalized.rewind.peak_bps == 0)
	{
		_track_segment_bitrates.erase(track_id);
	}
	else
	{
		_track_segment_bitrates[track_id] = normalized;
	}
	++_metrics_version;
}

bool LLHlsMasterPlaylist::UpdateTrackSegmentBitrates(int32_t track_id, uint32_t peak_bps, uint32_t avg_bps)
{
	TrackBitrateMetrics m{peak_bps, avg_bps};
	return UpdateTrackSegmentBitrates(track_id, TrackWindowBitrates{m, m});
}

bool LLHlsMasterPlaylist::UpdateTrackSegmentBitrates(int32_t track_id, const TrackWindowBitrates &bitrates)
{
	bool should_refresh = false;
	bool check_framerate = false;
	{
		std::lock_guard<std::shared_mutex> lock(_track_meta_guard);
		if (_referenced_track_ids.find(track_id) == _referenced_track_ids.end())
		{
			return false;
		}

		auto normalized = NormalizeWindowBitrates(bitrates);
		if (normalized.live.peak_bps == 0 && normalized.rewind.peak_bps == 0)
		{
			_track_segment_bitrates.erase(track_id);
		}
		else
		{
			_track_segment_bitrates[track_id] = normalized;
		}
		++_metrics_version;

		if (_published_cache_generation > 0)
		{
			check_framerate = true;
			const auto &curr = normalized.ForRewind(_default_rewind);
			TrackBitrateMetrics published{0U, 0U};
			auto pub_it = _published_track_bitrates.find(track_id);
			if (pub_it != _published_track_bitrates.end())
			{
				published = pub_it->second.ForRewind(_default_rewind);
			}

			if (curr.peak_bps == 0)
			{
				should_refresh = (published.peak_bps > 0);
			}
			else if (published.peak_bps == 0 || curr.peak_bps > published.peak_bps)
			{
				should_refresh = true;
			}
			else
			{
				uint64_t peak_diff = (curr.peak_bps >= published.peak_bps) ? (curr.peak_bps - published.peak_bps) : (published.peak_bps - curr.peak_bps);
				uint64_t avg_diff = (curr.avg_bps >= published.avg_bps) ? (curr.avg_bps - published.avg_bps) : (published.avg_bps - curr.avg_bps);
				if ((published.peak_bps > 0 && peak_diff * 10 > static_cast<uint64_t>(published.peak_bps)) ||
					(published.avg_bps > 0 && avg_diff * 10 > static_cast<uint64_t>(published.avg_bps)))
				{
					should_refresh = true;
				}
			}
		}
	}

	if (!should_refresh && check_framerate && HasStaleVideoFramerate())
	{
		should_refresh = true;
	}

	if (should_refresh)
	{
		RefreshDefaultPlaylistCache();
	}

	return should_refresh;
}

std::map<int32_t, LLHlsMasterPlaylist::TrackWindowBitrates> LLHlsMasterPlaylist::GetTrackSegmentBitratesSnapshot(uint64_t *out_version) const
{
	std::shared_lock<std::shared_mutex> lock(_track_meta_guard);
	if (out_version != nullptr)
	{
		*out_version = _metrics_version;
	}
	return _track_segment_bitrates;
}

LLHlsMasterPlaylist::ResolvedStreamMetrics LLHlsMasterPlaylist::ResolveStreamMetrics(
	const StreamInfo &stream_info,
	const std::map<int32_t, TrackWindowBitrates> &seg_bitrates,
	bool rewind)
{
	auto resolve_track = [&seg_bitrates, rewind](const std::shared_ptr<const MediaTrack> &track) -> std::tuple<uint32_t, uint32_t, bool> {
		if (track == nullptr)
		{
			return {0U, 0U, true};
		}

		auto seg_it = seg_bitrates.find(track->GetId());
		if (seg_it != seg_bitrates.end())
		{
			const auto &win = seg_it->second.ForRewind(rewind);
			if (win.peak_bps > 0)
			{
				uint32_t avg = (win.avg_bps > 0) ? win.avg_bps : win.peak_bps;
				return {std::max(win.peak_bps, avg), avg, true};
			}
		}

		uint32_t br = static_cast<uint32_t>(std::max<int32_t>(0, track->GetBitrate()));
		uint32_t last = static_cast<uint32_t>(std::max<int32_t>(0, track->GetBitrateLastSecond()));
		uint32_t avg = (br > 0) ? br : last;
		uint32_t peak = std::max(br, last);
		return {peak, avg, peak > 0};
	};

	ResolvedStreamMetrics out;
	if (stream_info._media_info != nullptr && stream_info._media_info->_type == cmn::MediaType::Video)
	{
		const auto &video_track = stream_info._media_info->_track;
		auto [v_peak, v_avg, v_measured] = resolve_track(video_track);
		if (!v_measured)
		{
			out.unmeasured_fields++;
		}

		uint32_t max_a_peak = 0;
		uint32_t max_a_avg = 0;
		for (const auto &audio_track : stream_info._audio_tracks)
		{
			auto [a_peak, a_avg, a_measured] = resolve_track(audio_track);
			max_a_peak = std::max(max_a_peak, a_peak);
			max_a_avg = std::max(max_a_avg, a_avg);
			if (!a_measured)
			{
				out.unmeasured_fields++;
			}
		}

		out.avg_bps = ClampAddUint32(v_avg, max_a_avg);
		out.peak_bps = std::max(ClampAddUint32(v_peak, max_a_peak), out.avg_bps);

		const double live_framerate = (video_track != nullptr)
										  ? std::max(video_track->GetFrameRate(), video_track->GetMaxFrameRate())
										  : 0.0;
		double prev_max = stream_info._max_framerate.load(std::memory_order_relaxed);
		double high_water = std::max(prev_max, std::max(stream_info._framerate, live_framerate));
		while (high_water > prev_max &&
			   !stream_info._max_framerate.compare_exchange_weak(
				   prev_max, high_water, std::memory_order_relaxed, std::memory_order_relaxed))
		{
			high_water = std::max(prev_max, high_water);
		}
		out.framerate = high_water;
		if (out.framerate <= 0.0)
		{
			out.unmeasured_fields++;
		}
	}
	else
	{
		if (stream_info._audio_tracks.empty() == false)
		{
			for (const auto &audio_track : stream_info._audio_tracks)
			{
				auto [a_peak, a_avg, a_measured] = resolve_track(audio_track);
				out.peak_bps = std::max(out.peak_bps, a_peak);
				out.avg_bps = std::max(out.avg_bps, a_avg);
				if (!a_measured)
				{
					out.unmeasured_fields++;
				}
			}
			out.peak_bps = std::max(out.peak_bps, out.avg_bps);
		}
		else if (stream_info._media_info != nullptr)
		{
			auto [a_peak, a_avg, a_measured] = resolve_track(stream_info._media_info->_track);
			out.avg_bps = a_avg;
			out.peak_bps = std::max(a_peak, a_avg);
			if (!a_measured)
			{
				out.unmeasured_fields++;
			}
		}
	}

	if (out.peak_bps == 0 && stream_info._bandwidth > 0)
	{
		out.peak_bps = stream_info._bandwidth;
		out.avg_bps = stream_info._bandwidth;
	}

	return out;
}

uint32_t LLHlsMasterPlaylist::CountCurrentUnmeasuredFields() const
{
	auto seg_bitrates = GetTrackSegmentBitratesSnapshot();
	uint32_t unmeasured = 0;
	std::shared_lock<std::shared_mutex> lock(_stream_infos_guard);
	for (const auto &stream_info : _stream_infos)
	{
		if (stream_info != nullptr)
		{
			unmeasured += ResolveStreamMetrics(*stream_info, seg_bitrates, _default_rewind).unmeasured_fields;
		}
	}
	return unmeasured;
}

bool LLHlsMasterPlaylist::HasStaleVideoFramerate() const
{
	std::shared_lock<std::shared_mutex> lock(_stream_infos_guard);
	std::shared_lock<std::shared_mutex> meta_lock(_track_meta_guard);
	for (const auto &stream_info : _stream_infos)
	{
		if (stream_info == nullptr || stream_info->_media_info == nullptr ||
			stream_info->_media_info->_type != cmn::MediaType::Video ||
			stream_info->_media_info->_track == nullptr)
		{
			continue;
		}

		const auto &video_track = stream_info->_media_info->_track;
		const double live_fps = std::max(video_track->GetFrameRate(), video_track->GetMaxFrameRate());
		const double curr_fps = std::max(
			stream_info->_max_framerate.load(std::memory_order_relaxed),
			std::max(stream_info->_framerate, live_fps));

		double pub_fps = 0.0;
		auto it = _published_video_framerates.find(video_track->GetId());
		if (it != _published_video_framerates.end())
		{
			pub_fps = it->second;
		}

		if (curr_fps > 0.0 && (pub_fps <= 0.0 || curr_fps > pub_fps + 0.05))
		{
			return true;
		}
	}
	return false;
}

bool LLHlsMasterPlaylist::AddStreamInfo(const ov::String &video_group_id, int video_index_hint, const ov::String &audio_group_id, const ov::String &subtitle_group_id)
{
	auto new_stream_info = std::make_shared<StreamInfo>();

	// Video/Audio or Video Only
	if (video_group_id.IsEmpty() == false)
	{
		auto video_group = GetMediaGroup(video_group_id);
		if (video_group == nullptr || video_group->_media_infos.size() <= static_cast<std::size_t>(video_index_hint))
		{
			logte("Could not find valid video group: %s", video_group_id.CStr());
			return false;
		}

		// first media info is used for stream info
		new_stream_info->_media_info = video_group->_media_infos[video_index_hint];
		auto video_track = new_stream_info->_media_info->_track;
		if (video_track == nullptr)
		{
			logte("Video track is not valid in first media info of video group: %s", video_group_id.CStr());
			return false;
		}

		new_stream_info->_bandwidth = ClampAddUint32(new_stream_info->_bandwidth, static_cast<uint32_t>(std::max<int32_t>(0, video_track->GetBitrate())));
		auto resolution = video_track->GetResolution();
		new_stream_info->_width = resolution.width;
		new_stream_info->_height = resolution.height;
		new_stream_info->_framerate = std::max(video_track->GetFrameRate(), video_track->GetMaxFrameRate());
		new_stream_info->_max_framerate.store(new_stream_info->_framerate, std::memory_order_relaxed);
		new_stream_info->_codecs = GetTrackCodecs(video_track);

		if (audio_group_id.IsEmpty() == false)
		{
			auto audio_group = GetMediaGroup(audio_group_id);
			if (audio_group == nullptr || audio_group->_media_infos.size() < 1)
			{
				logte("Could not find valid audio group: %s", audio_group_id.CStr());
				return false;
			}

			audio_group->_used = true;
			new_stream_info->_audio_group_id = audio_group_id;

			auto audio_track = audio_group->_media_infos[0]->_track;
			if (audio_track == nullptr)
			{
				logte("Audio track is not valid in first media info of audio group: %s", audio_group_id.CStr());
				return false;
			}

			uint32_t max_audio_br = 0;
			for (const auto &audio_info : audio_group->_media_infos)
			{
				if (audio_info != nullptr && audio_info->_track != nullptr)
				{
					new_stream_info->_audio_tracks.push_back(audio_info->_track);
					max_audio_br = std::max(max_audio_br, static_cast<uint32_t>(std::max<int32_t>(0, audio_info->_track->GetBitrate())));
				}
			}

			new_stream_info->_bandwidth = ClampAddUint32(new_stream_info->_bandwidth, max_audio_br);
			new_stream_info->_codecs += ov::String::FormatString(",%s", GetTrackCodecs(audio_track).CStr());
		}

		if (subtitle_group_id.IsEmpty() == false)
		{
			auto subtitle_group = GetMediaGroup(subtitle_group_id);
			if (subtitle_group == nullptr || subtitle_group->_media_infos.size() < 1)
			{
				logte("Could not find valid subtitle group: %s", subtitle_group_id.CStr());
				return false;
			}

			subtitle_group->_used = true;
			new_stream_info->_subtitle_group_id = subtitle_group_id;
		}
	}
	// Audio Only
	else if (audio_group_id.IsEmpty() == false)
	{
		auto audio_group = GetMediaGroup(audio_group_id);
		if (audio_group == nullptr || audio_group->_media_infos.size() < 1)
		{
			logte("Could not find valid audio group: %s", audio_group_id.CStr());
			return false;
		}

		// first media info is used for stream info
		new_stream_info->_media_info = audio_group->_media_infos[0];
		auto audio_track = new_stream_info->_media_info->_track;
		if (audio_track == nullptr)
		{
			logte("Audio track is not valid in first media info of audio group: %s", audio_group_id.CStr());
			return false;
		}

		uint32_t max_audio_br = 0;
		for (const auto &audio_info : audio_group->_media_infos)
		{
			if (audio_info != nullptr && audio_info->_track != nullptr)
			{
				new_stream_info->_audio_tracks.push_back(audio_info->_track);
				max_audio_br = std::max(max_audio_br, static_cast<uint32_t>(std::max<int32_t>(0, audio_info->_track->GetBitrate())));
			}
		}

		new_stream_info->_bandwidth = ClampAddUint32(new_stream_info->_bandwidth, max_audio_br);
		new_stream_info->_codecs = GetTrackCodecs(audio_track);

		if (audio_group->_media_infos.size() > 1)
		{
			audio_group->_used = true;
			new_stream_info->_audio_group_id = audio_group_id;
		}

		if (subtitle_group_id.IsEmpty() == false)
		{
			auto subtitle_group = GetMediaGroup(subtitle_group_id);
			if (subtitle_group == nullptr || subtitle_group->_media_infos.size() < 1)
			{
				logte("Could not find valid subtitle group: %s", subtitle_group_id.CStr());
				return false;
			}

			subtitle_group->_used = true;
			new_stream_info->_subtitle_group_id = subtitle_group_id;
		}
	}
	else
	{
		logte("video group id and audio group id are empty");
		return false;
	}

	{
		std::lock_guard<std::shared_mutex> meta_lock(_track_meta_guard);
		if (new_stream_info->_media_info != nullptr && new_stream_info->_media_info->_track != nullptr)
		{
			_referenced_track_ids.insert(static_cast<int32_t>(new_stream_info->_media_info->_track->GetId()));
		}
		for (const auto &audio_track : new_stream_info->_audio_tracks)
		{
			if (audio_track != nullptr)
			{
				_referenced_track_ids.insert(static_cast<int32_t>(audio_track->GetId()));
			}
		}
	}

	std::lock_guard<std::shared_mutex> lock(_stream_infos_guard);
	_stream_infos.emplace_back(new_stream_info);

	return true;
}

std::shared_ptr<LLHlsMasterPlaylist::MediaGroup> LLHlsMasterPlaylist::GetMediaGroup(const ov::String &group_id) const
{
	std::shared_lock<std::shared_mutex> lock(_media_groups_guard);

	auto it = _media_groups.find(group_id);
	if (it == _media_groups.end())
	{
		return nullptr;
	}

	return it->second;
}

void LLHlsMasterPlaylist::RefreshDefaultPlaylistCache() const
{
	while (true)
	{
		uint64_t snapshot_version = 0;
		auto seg_bitrates = GetTrackSegmentBitratesSnapshot(&snapshot_version);
		uint32_t unmeasured_count = 0;
		std::map<int32_t, double> video_framerates;
		ov::String playlist = MakePlaylist("", _default_legacy, _default_rewind, true, &seg_bitrates, &unmeasured_count, &video_framerates);
		auto gzip_data = ov::Zip::CompressGzip(playlist.ToData(false));

		std::lock_guard<std::shared_mutex> cache_lock(_cache_guard);
		std::lock_guard<std::shared_mutex> meta_lock(_track_meta_guard);

		if (snapshot_version != _metrics_version)
		{
			// Metrics mutated while building/compressing this snapshot; rebuild with the latest version.
			continue;
		}

		bool stale_framerate_snapshot = false;
		for (const auto &[track_id, pub_fps] : _published_video_framerates)
		{
			auto snap_it = video_framerates.find(track_id);
			const double snap_fps = (snap_it != video_framerates.end()) ? snap_it->second : 0.0;
			if (snap_fps < pub_fps)
			{
				stale_framerate_snapshot = true;
				break;
			}
		}
		if (stale_framerate_snapshot)
		{
			// A concurrent refresh already published a higher frame-rate high-water mark;
			// retry so this snapshot incorporates the updated atomic _max_framerate.
			continue;
		}

		if (_published_cache_generation > 0 &&
			snapshot_version == _published_metrics_version &&
			unmeasured_count > _cached_unmeasured_count &&
			video_framerates == _published_video_framerates)
		{
			break;
		}

		_cached_default_playlist = std::move(playlist);
		_cached_default_playlist_gzip = std::move(gzip_data);
		_cached_unmeasured_count = unmeasured_count;
		_published_track_bitrates = std::move(seg_bitrates);
		_published_video_framerates = std::move(video_framerates);
		_published_metrics_version = snapshot_version;
		_published_cache_generation++;
		break;
	}
}

void LLHlsMasterPlaylist::UpdateCacheForDefaultPlaylist()
{
	RefreshDefaultPlaylistCache();
}

ov::String LLHlsMasterPlaylist::MakeSessionKey() const
{
	return pub::llhls::MakeCencKeyTag(_cenc_property, pub::llhls::PlaylistType::Master);
}

ov::String LLHlsMasterPlaylist::MakePlaylist(
	const ov::String &chunk_query_string,
	bool legacy,
	bool rewind,
	bool include_path,
	const std::map<int32_t, TrackWindowBitrates> *seg_bitrates_override,
	uint32_t *out_unmeasured_count,
	std::map<int32_t, double> *out_video_framerates) const
{
	ov::String playlist(10240);

	uint8_t version = 6;
	if (legacy == true)
	{
		version = 6;
	}

	playlist.AppendFormat("#EXTM3U\n");
	playlist.AppendFormat("#EXT-X-VERSION:%d\n", version);
	playlist.AppendFormat("#EXT-X-INDEPENDENT-SEGMENTS\n");

	// Write EXT-X-MEDIA from _media_infos
	std::shared_lock<std::shared_mutex> media_infos_lock(_media_groups_guard);
	for (const auto &[group_id, media_group] : _media_groups)
	{
		if (media_group->_used == false)
		{
			continue;
		}

		for (const auto &media_info : media_group->_media_infos)
		{
			playlist.AppendFormat("#EXT-X-MEDIA:TYPE=%s", media_info->GetTypeStr().CStr());
			playlist.AppendFormat(",GROUP-ID=\"%s\"", media_info->_group_id.CStr());
			playlist.AppendFormat(",NAME=\"%s\"", media_info->_name.CStr());
			playlist.AppendFormat(",DEFAULT=%s", media_info->_default ? "YES" : "NO");
			playlist.AppendFormat(",AUTOSELECT=%s", media_info->_auto_select ? "YES" : "NO");

			// subtitle only
			if (media_info->_type == cmn::MediaType::Subtitle)
			{
				playlist.AppendFormat(",FORCED=%s", media_info->_forced ? "YES" : "NO");
			}

			if (media_info->_type == cmn::MediaType::Audio)
			{
				playlist.AppendFormat(",CHANNELS=\"%d\"", media_info->_track->GetChannel().GetCounts() == 0 ? 2 : media_info->_track->GetChannel().GetCounts());
			}

			if (!media_info->_language.IsEmpty())
			{
				playlist.AppendFormat(",LANGUAGE=\"%s\"", media_info->_language.CStr());
			}

			if (!media_info->_characteristics.IsEmpty())
			{
				playlist.AppendFormat(",CHARACTERISTICS=\"%s\"", media_info->_characteristics.CStr());
			}

			if (!media_info->_instream_id.IsEmpty())
			{
				playlist.AppendFormat(",INSTREAM-ID=\"%s\"", media_info->_instream_id.CStr());
			}

			if (!media_info->_assoc_language.IsEmpty())
			{
				playlist.AppendFormat(",ASSOCIATED-LANGUAGE=\"%s\"", media_info->_assoc_language.CStr());
			}

			if (!media_info->_uri.IsEmpty())
			{
				playlist.AppendFormat(",URI=\"%s%s", include_path ? _chunk_path.CStr() : "", media_info->_uri.CStr());

				ov::String final_query_string;
				if (chunk_query_string.IsEmpty() == false)
				{
					final_query_string.AppendFormat("?%s", chunk_query_string.CStr());
				}

				if (legacy != _default_legacy)
				{
					if (final_query_string.IsEmpty() == false)
					{
						final_query_string.AppendFormat("&_HLS_legacy=%s", legacy ? "YES" : "NO");
					}
					else
					{
						final_query_string.AppendFormat("?_HLS_legacy=%s", legacy ? "YES" : "NO");
					}
				}

				if (rewind != _default_rewind)
				{
					if (final_query_string.IsEmpty() == false)
					{
						final_query_string.AppendFormat("&_HLS_rewind=%s", rewind ? "YES" : "NO");
					}
					else
					{
						final_query_string.AppendFormat("?_HLS_rewind=%s", rewind ? "YES" : "NO");
					}
				}

				if (final_query_string.IsEmpty() == false)
				{
					playlist.AppendFormat("%s", final_query_string.CStr());
				}
			}

			playlist.AppendFormat("\"\n");
		}
	}
	media_infos_lock.unlock();

	playlist.AppendFormat("\n");

	// Write EXT-X-SESSION-KEY
	if (legacy == false)
	{
		playlist.Append(MakeSessionKey());
	}

	playlist.AppendFormat("\n");

	std::map<int32_t, TrackWindowBitrates> local_seg_bitrates;
	const auto &seg_bitrates = (seg_bitrates_override != nullptr)
								   ? *seg_bitrates_override
								   : (local_seg_bitrates = GetTrackSegmentBitratesSnapshot());
	uint32_t total_unmeasured = 0;

	// Write EXT-X-STREAM-INF from _stream_infos
	std::shared_lock<std::shared_mutex> stream_infos_lock(_stream_infos_guard);
	for (const auto &stream_info : _stream_infos)
	{
		auto metrics = ResolveStreamMetrics(*stream_info, seg_bitrates, rewind);
		total_unmeasured += metrics.unmeasured_fields;

		playlist.AppendFormat("#EXT-X-STREAM-INF:");
		playlist.AppendFormat("BANDWIDTH=%u", metrics.peak_bps == 0 ? kDefaultFallbackBandwidth : metrics.peak_bps);
		if (metrics.avg_bps > 0)
		{
			playlist.AppendFormat(",AVERAGE-BANDWIDTH=%u", metrics.avg_bps);
		}

		// If variant_info is video, output RESOLUTION, FRAME-RATE
		if (stream_info->_media_info->_type == cmn::MediaType::Video)
		{
			if (out_video_framerates != nullptr && stream_info->_media_info->_track != nullptr)
			{
				(*out_video_framerates)[stream_info->_media_info->_track->GetId()] = metrics.framerate;
			}
			playlist.AppendFormat(",RESOLUTION=%dx%d", stream_info->_width, stream_info->_height);
			// https://datatracker.ietf.org/doc/html/draft-pantos-hls-rfc8216bis#section-4.4.6.2
			// The value is a decimal-floating-point describing the maximum frame
			// rate for all the video in the Variant Stream, rounded to three
			// decimal places.
			playlist.AppendFormat(",FRAME-RATE=%.3f", metrics.framerate <= 0.0 ? 30.0 : metrics.framerate);
		}

		// CODECS
		playlist.AppendFormat(",CODECS=\"%s\"", stream_info->_codecs.CStr());

		if (stream_info->_video_group_id.IsEmpty() == false)
		{
			playlist.AppendFormat(",VIDEO=\"%s\"", stream_info->_video_group_id.CStr());
		}

		if (stream_info->_audio_group_id.IsEmpty() == false)
		{
			playlist.AppendFormat(",AUDIO=\"%s\"", stream_info->_audio_group_id.CStr());
		}

		if (stream_info->_subtitle_group_id.IsEmpty() == false)
		{
			playlist.AppendFormat(",SUBTITLES=\"%s\"", stream_info->_subtitle_group_id.CStr());
		}

		// URI
		playlist.AppendFormat("\n");
		playlist.AppendFormat("%s%s", include_path ? _chunk_path.CStr() : "", stream_info->_media_info->_uri.CStr());

		ov::String final_query_string;
		if (chunk_query_string.IsEmpty() == false)
		{
			final_query_string.AppendFormat("?%s", chunk_query_string.CStr());
		}

		if (legacy != _default_legacy)
		{
			if (final_query_string.IsEmpty() == false)
			{
				final_query_string.AppendFormat("&_HLS_legacy=%s", legacy ? "YES" : "NO");
			}
			else
			{
				final_query_string.AppendFormat("?_HLS_legacy=%s", legacy ? "YES" : "NO");
			}
		}

		if (rewind != _default_rewind)
		{
			if (final_query_string.IsEmpty() == false)
			{
				final_query_string.AppendFormat("&_HLS_rewind=%s", rewind ? "YES" : "NO");
			}
			else
			{
				final_query_string.AppendFormat("?_HLS_rewind=%s", rewind ? "YES" : "NO");
			}
		}

		if (final_query_string.IsEmpty() == false)
		{
			playlist.AppendFormat("%s", final_query_string.CStr());
		}

		playlist.AppendFormat("\n");
	}
	stream_infos_lock.unlock();

	if (out_unmeasured_count != nullptr)
	{
		*out_unmeasured_count = total_unmeasured;
	}

	return playlist;
}

ov::String LLHlsMasterPlaylist::ToString(const ov::String &chunk_query_string, bool legacy, bool rewind, bool include_path) const
{
	if (chunk_query_string.IsEmpty() && legacy == _default_legacy && rewind == _default_rewind && include_path == true)
	{
		uint32_t cached_unmeasured = 0;
		bool has_cache = false;
		ov::String cached_copy;
		{
			std::shared_lock<std::shared_mutex> lock(_cache_guard);
			has_cache = !_cached_default_playlist.IsEmpty();
			if (has_cache)
			{
				cached_unmeasured = _cached_unmeasured_count;
				cached_copy = _cached_default_playlist;
			}
		}

		if (has_cache)
		{
			if ((cached_unmeasured > 0 && CountCurrentUnmeasuredFields() < cached_unmeasured) || HasStaleVideoFramerate())
			{
				RefreshDefaultPlaylistCache();
				std::shared_lock<std::shared_mutex> lock(_cache_guard);
				return _cached_default_playlist;
			}
			return cached_copy;
		}
	}

	return MakePlaylist(chunk_query_string, legacy, rewind, include_path);
}

std::shared_ptr<const ov::Data> LLHlsMasterPlaylist::ToGzipData(const ov::String &chunk_query_string, bool legacy, bool rewind) const
{
	if (chunk_query_string.IsEmpty() && legacy == _default_legacy && rewind == _default_rewind)
	{
		uint32_t cached_unmeasured = 0;
		std::shared_ptr<const ov::Data> cached_gzip = nullptr;
		{
			std::shared_lock<std::shared_mutex> lock(_cache_guard);
			if (_cached_default_playlist_gzip != nullptr)
			{
				cached_unmeasured = _cached_unmeasured_count;
				cached_gzip = _cached_default_playlist_gzip;
			}
		}

		if (cached_gzip != nullptr)
		{
			if ((cached_unmeasured > 0 && CountCurrentUnmeasuredFields() < cached_unmeasured) || HasStaleVideoFramerate())
			{
				RefreshDefaultPlaylistCache();
				std::shared_lock<std::shared_mutex> lock(_cache_guard);
				return _cached_default_playlist_gzip;
			}
			return cached_gzip;
		}
	}

	return ov::Zip::CompressGzip(ToString(chunk_query_string, legacy, rewind).ToData(false));
}
