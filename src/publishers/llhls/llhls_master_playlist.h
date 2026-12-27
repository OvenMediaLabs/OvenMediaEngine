//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <atomic>
#include <map>
#include <set>
#include <shared_mutex>
#include <vector>

#include <base/ovlibrary/ovlibrary.h>
#include <base/info/media_track_group.h>
#include <base/mediarouter/media_buffer.h>
#include <base/info/stream.h>
#include <modules/containers/bmff/cenc.h>

class LLHlsMasterPlaylist
{
public:
	struct MediaInfo
	{
		ov::String GetTypeStr() const
		{
			switch (_type)
			{
				case cmn::MediaType::Video:
					return "VIDEO";
				case cmn::MediaType::Audio:
					return "AUDIO";
				case cmn::MediaType::Subtitle:
					return "SUBTITLES";
				default:
					return "UNKNOWN";
			}
		}

		ov::String _group_id; // Required
		cmn::MediaType _type = cmn::MediaType::Unknown; // Required
		ov::String _name; // Required
		ov::String _language; // Optional
		ov::String _characteristics; // Optional
		bool _auto_select = true; // Optional
		bool _default = false; // Optional
		bool _forced = false; // Optional
		ov::String _instream_id; // Required for closed captions
		ov::String _assoc_language; // Optional
		ov::String _uri; // Optional
		std::shared_ptr<const MediaTrack> _track; // optional, used for audio/video track
	};

	struct TrackBitrateMetrics
	{
		uint32_t peak_bps = 0;
		uint32_t avg_bps = 0;
	};

	struct TrackWindowBitrates
	{
		TrackBitrateMetrics live;
		TrackBitrateMetrics rewind;

		const TrackBitrateMetrics &ForRewind(bool use_rewind) const
		{
			return use_rewind ? rewind : live;
		}
	};

	void SetDefaultOptions(bool legacy, bool rewind);

	void SetChunkPath(const ov::String &chunk_path);
	void SetCencProperty(const bmff::CencProperty &cenc_property);

	bool AddMediaCandidateGroup(const std::shared_ptr<const MediaTrackGroup> &track_group, std::function<ov::String(const std::shared_ptr<const MediaTrack> &track)> chunk_uri_generator);
	bool AddMediaCandidate(const LLHlsMasterPlaylist::MediaInfo &media_info);
	bool AddStreamInfo(const ov::String &video_group_id, int video_index_hint, const ov::String &audio_group_id, const ov::String &subtitle_group_id);

	// Codecs the CODECS attribute advertises for a track. A runtime configuration
	// change can leave segments of several codecs in the window, so this can list
	// more than the track's current parameter. Set before AddStreamInfo.
	void SetTrackCodecs(int32_t track_id, const ov::String &codecs);

	// True when at least one variant (EXT-X-STREAM-INF) in this master playlist
	// derives its BANDWIDTH from track_id.
	bool HasTrack(int32_t track_id) const;
	std::vector<int32_t> GetReferencedTrackIds() const;

	// Seed or update measured CMAF segment peak/average bitrates for a track.
	// UpdateTrackSegmentBitrates skips unreferenced tracks and regenerates the
	// cached default playlist only when peak BANDWIDTH rises above the published
	// cache, transitions from unmeasured, or drifts >10% from the published cache.
	void SetTrackSegmentBitrates(int32_t track_id, uint32_t peak_bps, uint32_t avg_bps);
	void SetTrackSegmentBitrates(int32_t track_id, const TrackWindowBitrates &bitrates);
	bool UpdateTrackSegmentBitrates(int32_t track_id, uint32_t peak_bps, uint32_t avg_bps);
	bool UpdateTrackSegmentBitrates(int32_t track_id, const TrackWindowBitrates &bitrates);

	void UpdateCacheForDefaultPlaylist();

	ov::String ToString(const ov::String &chunk_query_string, bool legacy, bool rewind, bool include_path = true) const;
	std::shared_ptr<const ov::Data> ToGzipData(const ov::String &chunk_query_string, bool legacy, bool rewind) const;

private:
	struct MediaGroup
	{
		ov::String _group_id;
		bool _used = false;

		std::shared_ptr<MediaInfo> GetFirstMediaInfo() const
		{
			if (_media_infos.empty())
			{
				return nullptr;
			}

			return _media_infos.front();
		}

		std::vector<std::shared_ptr<MediaInfo>> _media_infos;
	};

	struct StreamInfo
	{
		uint32_t _program_id = 1;
		ov::String _video_group_id; // optional
		ov::String _audio_group_id; // optional
		ov::String _subtitle_group_id; // optional
		ov::String _closed_captions_group_id; // optional, not supported yet in OME

		uint32_t _bandwidth = 0;
		uint32_t _width = 0;
		uint32_t _height = 0;
		double _framerate = 0.0;
		mutable std::atomic<double> _max_framerate{0.0};
		ov::String _codecs;

		std::shared_ptr<const MediaInfo> _media_info; // Required
		std::vector<std::shared_ptr<const MediaTrack>> _audio_tracks;
	};

	struct ResolvedStreamMetrics
	{
		uint32_t peak_bps = 0;
		uint32_t avg_bps = 0;
		double framerate = 0.0;
		uint32_t unmeasured_fields = 0;
	};

	// Get Media Group
	std::shared_ptr<MediaGroup> GetMediaGroup(const ov::String &group_id) const;

	// Codecs set via SetTrackCodecs, falling back to the track's current parameter
	ov::String GetTrackCodecs(const std::shared_ptr<const MediaTrack> &track) const;

	std::map<int32_t, TrackWindowBitrates> GetTrackSegmentBitratesSnapshot(uint64_t *out_version = nullptr) const;
	static ResolvedStreamMetrics ResolveStreamMetrics(const StreamInfo &stream_info, const std::map<int32_t, TrackWindowBitrates> &seg_bitrates, bool rewind);
	uint32_t CountCurrentUnmeasuredFields() const;
	bool HasStaleVideoFramerate() const;
	void RefreshDefaultPlaylistCache() const;

	// Track ID : codecs / segment bitrates / referenced track IDs.
	// Lock ordering: _cache_guard (when also needed) is acquired before _track_meta_guard.
	std::map<int32_t, ov::String> _track_codecs;
	std::set<int32_t> _referenced_track_ids;
	std::map<int32_t, TrackWindowBitrates> _track_segment_bitrates;
	uint64_t _metrics_version = 0;
	mutable std::map<int32_t, TrackWindowBitrates> _published_track_bitrates;
	mutable std::map<int32_t, double> _published_video_framerates;
	mutable uint64_t _published_metrics_version = 0;
	mutable uint64_t _published_cache_generation = 0;
	mutable std::shared_mutex _track_meta_guard;

	// Group ID : MediaInfo
	std::map<ov::String, std::shared_ptr<MediaGroup>> _media_groups;
	mutable std::shared_mutex _media_groups_guard;
	std::vector<std::shared_ptr<StreamInfo>> _stream_infos;
	mutable std::shared_mutex _stream_infos_guard;

	ov::String _chunk_path;

	mutable ov::String _cached_default_playlist;
	mutable std::shared_ptr<ov::Data> _cached_default_playlist_gzip = nullptr;
	mutable uint32_t _cached_unmeasured_count = 0;
	mutable std::shared_mutex _cache_guard;

	bmff::CencProperty _cenc_property;

	bool _default_legacy = false;
	bool _default_rewind = true;

	ov::String MakePlaylist(
		const ov::String &chunk_query_string,
		bool legacy,
		bool rewind,
		bool include_path = true,
		const std::map<int32_t, TrackWindowBitrates> *seg_bitrates_override = nullptr,
		uint32_t *out_unmeasured_count = nullptr,
		std::map<int32_t, double> *out_video_framerates = nullptr) const;
	ov::String MakeSessionKey() const;
};
