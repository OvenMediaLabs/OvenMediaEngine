//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2024 AirenSoft. All rights reserved.
//
//==============================================================================

#include "hls_master_playlist.h"

#include <algorithm>

namespace
{
	constexpr uint32_t kDefaultFallbackBandwidth = 1000000U;
}  // namespace

HlsMasterPlaylist::HlsMasterPlaylist(const ov::String &playlist_file_name, const Config &config)
	: _playlist_file_name(playlist_file_name)
	, _config(config)
{
}

bool HlsMasterPlaylist::SetDefaultOption(bool rewind)
{
	_default_option_rewind = rewind;
	return true;
}

void HlsMasterPlaylist::AddMediaPlaylist(const std::shared_ptr<HlsMediaPlaylist> &media_playlist)
{
	std::lock_guard<std::shared_mutex> lock(_media_playlists_mutex);
	_media_playlists.emplace_back(media_playlist);
}

void HlsMasterPlaylist::AddVttPlaylist(const std::shared_ptr<HlsMediaPlaylist> &vtt_playlist)
{
	std::lock_guard<std::shared_mutex> lock(_vtt_playlists_mutex);
	_vtt_playlists.emplace_back(vtt_playlist);
}

ov::String HlsMasterPlaylist::ToString(bool rewind, const std::map<ov::String, std::pair<uint32_t, uint32_t>> *variant_bandwidth_overrides) const
{
	std::vector<std::shared_ptr<HlsMediaPlaylist>> media_playlists;
	{
		// Copy media playlists under lock
		std::shared_lock<std::shared_mutex> lock(_media_playlists_mutex);
		media_playlists = _media_playlists;
	}
	
	std::vector<std::shared_ptr<HlsMediaPlaylist>> vtt_playlists;
	{
		// Copy VTT playlists under lock
		std::shared_lock<std::shared_mutex> lock(_vtt_playlists_mutex);
		vtt_playlists = _vtt_playlists;
	}
	bool has_vtt = vtt_playlists.empty() == false;
	ov::String result = "#EXTM3U\n";
	result += ov::String::FormatString("#EXT-X-VERSION:%d\n\n", _config.version);

	if (has_vtt)
	{
		for (const auto &vtt_playlist : vtt_playlists)
		{
			auto subtitle_track = vtt_playlist->GetSubtitleTrack();
			if (subtitle_track == nullptr)
			{
				continue;
			}

			result.AppendFormat("#EXT-X-MEDIA:TYPE=%s", "SUBTITLES");
			result.AppendFormat(",GROUP-ID=\"%s\"", kSubtitleTrackVariantName); // subtitle group id is fixed
			result.AppendFormat(",NAME=\"%s\"", subtitle_track->GetPublicName().CStr());
			result.AppendFormat(",DEFAULT=%s", subtitle_track->IsDefault() ? "YES" : "NO");
			result.AppendFormat(",AUTOSELECT=%s", subtitle_track->IsAutoSelect() ? "YES" : "NO");
			result.AppendFormat(",FORCED=%s", subtitle_track->IsForced() ? "YES" : "NO");
			result.AppendFormat(",LANGUAGE=\"%s\"", subtitle_track->GetLanguage().CStr());
			if (subtitle_track->GetCharacteristics().IsEmpty() == false)
			{
				result.AppendFormat(",CHARACTERISTICS=\"%s\"", subtitle_track->GetCharacteristics().CStr());
			}
			result.AppendFormat(",URI=\"%s\"\n", vtt_playlist->GetPlaylistFileName().CStr());
		}
	}

	for (const auto &media_playlist : media_playlists)
	{
		// A rendition whose current codec became unsupported is not advertised
		if (media_playlist->IsExcluded())
		{
			continue;
		}

		std::pair<uint32_t, uint32_t> bandwidth_metrics{0U, 0U};
		if (variant_bandwidth_overrides != nullptr)
		{
			// Recorded VOD dump masters supply cumulative per-dump segment metrics so
			// variants reflect every recorded segment rather than the current live window.
			auto override_it = variant_bandwidth_overrides->find(media_playlist->GetVariantName());
			if (override_it != variant_bandwidth_overrides->end() &&
				(override_it->second.first > 0 || override_it->second.second > 0))
			{
				bandwidth_metrics = override_it->second;
			}
			else
			{
				bandwidth_metrics = media_playlist->GetTrackBandwidthMetrics();
			}
		}
		else
		{
			bandwidth_metrics = media_playlist->GetBandwidthMetrics(rewind);
		}

		auto [peak_bandwidth, avg_bandwidth] = bandwidth_metrics;
		peak_bandwidth = std::max(peak_bandwidth, avg_bandwidth);
		if (peak_bandwidth == 0)
		{
			peak_bandwidth = kDefaultFallbackBandwidth;
		}

		result += ov::String::FormatString("#EXT-X-STREAM-INF:BANDWIDTH=%u", peak_bandwidth);
		if (avg_bandwidth > 0)
		{
			result += ov::String::FormatString(",AVERAGE-BANDWIDTH=%u", avg_bandwidth);
		}

		if (media_playlist->HasVideo())
		{
			uint32_t width = 0;
			uint32_t height = 0;
			if (media_playlist->GetResolution(width, height) && width > 0 && height > 0)
			{
				result += ov::String::FormatString(",RESOLUTION=%ux%u", width, height);
			}

			double framerate = media_playlist->GetFramerate();
			if (framerate > 0.0)
			{
				result += ov::String::FormatString(",FRAME-RATE=%.3f", framerate);
			}
		}

		result += ov::String::FormatString(",CODECS=\"%s\"", media_playlist->GetCodecsString().CStr());
		if (has_vtt)
		{
			result += ov::String::FormatString(",SUBTITLES=\"%s\"", kSubtitleTrackVariantName);
		}
		result += "\n";

		result += ov::String::FormatString("%s", media_playlist->GetPlaylistFileName().CStr());

		if (rewind != _default_option_rewind)
		{
			result += ov::String::FormatString("?_HLS_rewind=%s", rewind ? "YES" : "NO");
		}

		result += "\n";
	}

	return result;
}