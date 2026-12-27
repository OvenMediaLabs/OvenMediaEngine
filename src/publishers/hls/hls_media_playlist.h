//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2024 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/info/stream.h>

#include <base/ovlibrary/ovlibrary.h>
#include <base/info/media_track.h>
#include <modules/containers/mpegts/mpegts_packager.h>

#include <atomic>
#include <set>
#include <shared_mutex>

class HlsMediaPlaylist
{
public:
	struct HlsMediaPlaylistConfig
	{
		uint8_t version = 3;
		size_t segment_count = 10; // It shows the number of segments in the playlist if rewind is disabled
		size_t target_duration = 6;
		bool event_playlist_type = false;
	};

	HlsMediaPlaylist(const ov::String &variant_name, const ov::String &playlist_file_name, const HlsMediaPlaylistConfig &config);

	void AddMediaTrackInfo(const std::shared_ptr<const MediaTrack> &track);
	// Replace the current track of the same id at runtime, so master attributes
	// (resolution, framerate, subtitle name/language) follow a configuration change
	void UpdateMediaTrackInfo(const std::shared_ptr<const MediaTrack> &track);
	bool HasTrack(uint32_t track_id) const;

	// A rendition whose current codec is unsupported stops being advertised
	void SetExcluded(bool excluded) { _excluded = excluded; }
	bool IsExcluded() const { return _excluded; }

	int64_t GetWallclockOffset() const { return _wallclock_offset_ms; }
	void SetWallclockOffset(int64_t offset_ms) { _wallclock_offset_ms = offset_ms; }

	bool OnSegmentCreated(const std::shared_ptr<base::modules::Segment> &segment);
	bool OnSegmentDeleted(const std::shared_ptr<base::modules::Segment> &segment);

	ov::String GetVariantName() const { return _variant_name; }
	ov::String GetPlaylistFileName() const { return _playlist_file_name; }

	bool HasVideo() const;
	bool HasAudio() const;
	bool HasSubtitle() const;
	bool IsSubtitleOnly() const;
	size_t GetTargetDuration() const { return _config.target_duration; }
	std::shared_ptr<const MediaTrack> GetSubtitleTrack() const;

	uint32_t GetBitrates() const;
	uint32_t GetAverageBitrate() const;
	// Consistent {peak_bps, avg_bps} snapshot across the listed segment window
	// (falling back to track bitrates before packaged segments exist)
	std::pair<uint32_t, uint32_t> GetBandwidthMetrics(bool rewind = true) const;
	// Track configured/measured {peak_bps, avg_bps} fallback without segment metrics
	std::pair<uint32_t, uint32_t> GetTrackBandwidthMetrics() const;
	bool GetResolution(uint32_t &width, uint32_t &height) const;
	// <width>x<height>
	ov::String GetResolutionString() const;
	double GetFramerate() const;
	ov::String GetCodecsString() const;

	ov::String ToString(bool rewind) const;
	ov::String MakeSegmentString(const std::shared_ptr<base::modules::Segment> &segment) const;
	std::shared_ptr<base::modules::Segment> GetLatestSegment() const;

	void SetEndList();

	std::size_t GetSegmentCount() const;

private:
	struct SegmentBandwidthEntry
	{
		uint64_t bytes = 0;
		int64_t duration_us = 0;
		uint32_t start_qualifying_peak_bps = 0;
		uint32_t oversized_bps = 0;
	};

	// Recompute the cached CODECS union. Caller must hold _segments_mutex exclusively.
	void RebuildCodecsParameter();
	// Maintain precomputed rewind/live bandwidth caches on segment add/remove.
	// Caller must hold _segments_mutex exclusively.
	void RefreshSegmentStartWindowPeak(std::map<uint64_t, SegmentBandwidthEntry>::iterator start_it);
	void RefreshPredecessorsWithinWindow(std::map<uint64_t, SegmentBandwidthEntry>::iterator pivot_it);
	void RecordSegmentBandwidthOnCreate(const std::shared_ptr<base::modules::Segment> &segment);
	void RemoveSegmentBandwidthOnDelete(uint64_t segment_number);
	void RebuildBandwidthCache();

	HlsMediaPlaylistConfig _config;
	ov::String _variant_name;
	ov::String _playlist_file_name;

	// Media track ID : Media track
	// Protected by _tracks_mutex because a runtime track change (worker thread)
	// updates them while the master playlist reads them (HTTP thread)
	std::map<uint32_t, std::shared_ptr<const MediaTrack>> _media_tracks;
	std::shared_ptr<const MediaTrack> _first_video_track = nullptr;
	std::shared_ptr<const MediaTrack> _first_audio_track = nullptr;
	std::shared_ptr<const MediaTrack> _subtitle_track = nullptr;	// The subtitle track is used alone in MediaPlaylist
	mutable std::shared_mutex _tracks_mutex;

	std::atomic<bool> _excluded { false };
	mutable std::atomic<double> _max_video_framerate{0.0};

	// Segment number : Segment
	std::map<uint64_t, std::shared_ptr<base::modules::Segment>> _segments;
	mutable std::shared_mutex _segments_mutex;
	// Discontinuity accounting for EXT-X-DISCONTINUITY-SEQUENCE, guarded by _segments_mutex
	int64_t _total_discontinuity_count = 0;		// discontinuities ever added to this playlist
	int64_t _removed_discontinuity_count = 0;	// discontinuities that have scrolled out entirely
	// Cached CODECS union of the retained segments, rebuilt on add/remove, guarded by _segments_mutex
	ov::String _codecs_parameter;
	// Lightweight per-segment size/duration metadata captured at OnSegmentCreated before
	// DVR disk offload, guarded by _segments_mutex.
	std::map<uint64_t, SegmentBandwidthEntry> _segment_bandwidths;
	std::multiset<uint32_t> _rewind_qualifying_peaks;
	std::multiset<uint32_t> _rewind_oversized_peaks;
	uint64_t _all_segment_bytes = 0;
	int64_t _all_segment_duration_us = 0;
	// Packed (uint64_t(peak_bps) << 32) | avg_bps for O(1) lock-free master playlist reads.
	std::atomic<uint64_t> _cached_rewind_bandwidth{0};
	std::atomic<uint64_t> _cached_live_bandwidth{0};
	int64_t _wallclock_offset_ms = INT64_MIN;

	bool _end_list = false;
};