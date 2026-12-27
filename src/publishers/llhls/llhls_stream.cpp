//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#include "llhls_stream.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include <base/ovlibrary/hex.h>
#include <base/publisher/application.h>
#include <base/publisher/stream.h>
#include <config/config_manager.h>

#include <pugixml-1.9/src/pugixml.hpp>

#include <modules/task_pool/task_pool.h>

#include "llhls_application.h"
#include "llhls_private.h"
#include "llhls_session.h"

#ifdef OME_LATENCY_PROBE
#include <base/ovlibrary/latency_probe.h>

// Latency probe (OME_LATENCY_PROBE only) jitter analysis: log every segment/chunk creation,
// so delayed/bursty creation can be inspected after a collapse. type=S (segment) has chunk=-1.
static void SegCreateLog(char type, const char *stream, int32_t track, int64_t seg, int32_t chunk)
{
	ov::LatencyProbeLog("SEG", "type=%c stream=%s track=%d seg=%lld chunk=%d",
						type, stream, track, static_cast<long long>(seg), chunk);
}
#endif	// OME_LATENCY_PROBE

std::shared_ptr<LLHlsStream> LLHlsStream::Create(const std::shared_ptr<pub::Application> application, const info::Stream &info, bool origin_mode, uint32_t worker_count)
{
	auto stream = std::make_shared<LLHlsStream>(application, info, origin_mode, worker_count);
	return stream;
}

LLHlsStream::LLHlsStream(const std::shared_ptr<pub::Application> application, const info::Stream &info, bool origin_mode, uint32_t worker_count)
	: Stream(application, info), _origin_mode(origin_mode), _worker_count(worker_count)
{
}

LLHlsStream::~LLHlsStream()
{
	logtt("LLHlsStream(%s/%s) has been terminated finally", GetApplicationName(), GetName().CStr());
}

ov::String LLHlsStream::GetStreamId() const
{
	return ov::String::FormatString("llhls/%s", GetUri().CStr());
}

bool LLHlsStream::CreateOriginSessionPool()
{
	if (_origin_mode == false)
	{
		return false;
	}

	size_t max_pool_size = _worker_count == 0 ? 1 : _worker_count;

	// Create sessions up to _worker_count
	for (size_t i = 0; i < max_pool_size; i++)
	{
		auto session = LLHlsSession::Create(static_cast<session_id_t>(i),
											_origin_mode,
											"",
											GetApplication(),
											pub::Stream::GetSharedPtr(),
											0);
		logtd("LLHlsStream(%s/%s) - Pre-created origin mode session in pool, session id: %zu", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), i);
		AddSession(session);
	}

	return true;
}

std::shared_ptr<LLHlsSession> LLHlsStream::GetSessionFromPool()
{
	// Max session pool size if _worker_count
	size_t max_pool_size = _worker_count == 0 ? 1 : _worker_count;
	
	// Get random index
	size_t index = ov::Random::GenerateUInt32() % max_pool_size;

	auto session = GetSession(static_cast<session_id_t>(index));
	if (session == nullptr)
	{
		return nullptr;
	}

	return std::static_pointer_cast<LLHlsSession>(session);
}

bool LLHlsStream::RegisterSession(const std::shared_ptr<LLHlsSession> &session)
{
	if (AddSession(session) == false)
	{
		return false;
	}

	std::lock_guard<std::shared_mutex> lock(_session_ids_by_value_lock);
	_session_ids_by_value[session->GetSessionValue()] = session->GetId();

	return true;
}

bool LLHlsStream::UnregisterSession(const std::shared_ptr<LLHlsSession> &session)
{
	{
		std::lock_guard<std::shared_mutex> lock(_session_ids_by_value_lock);
		_session_ids_by_value.erase(session->GetSessionValue());
	}

	return RemoveSession(session->GetId());
}

std::shared_ptr<LLHlsSession> LLHlsStream::GetSessionByValue(const ov::String &session_value)
{
	session_id_t session_id = 0;

	{
		std::shared_lock<std::shared_mutex> lock(_session_ids_by_value_lock);
		auto item = _session_ids_by_value.find(session_value);
		if (item == _session_ids_by_value.end())
		{
			return nullptr;
		}

		session_id = item->second;
	}

	return std::static_pointer_cast<LLHlsSession>(GetSession(session_id));
}


std::shared_ptr<const pub::Stream::DefaultPlaylistInfo> LLHlsStream::GetDefaultPlaylistInfo() const
{
	static auto info = []() -> std::shared_ptr<const pub::Stream::DefaultPlaylistInfo> {
		ov::String file_name = "llhls.m3u8";
		auto file_name_without_ext = file_name.Substring(0, file_name.IndexOfRev('.'));

		return std::make_shared<const pub::Stream::DefaultPlaylistInfo>(
			"llhls_default",
			file_name_without_ext,
			file_name);
	}();

	return info;
}

bool LLHlsStream::Start()
{
	if (GetState() != State::CREATED)
	{
		return false;
	}

	if (CreateStreamWorker(_worker_count) == false)
	{
		return false;
	}

	if (_origin_mode == true)
	{
		if (CreateOriginSessionPool() == false)
		{
			logte("LLHlsStream(%s/%s) - Failed to create origin session pool", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			return false;
		}
	}

	auto config = GetApplication()->GetConfig();

	auto llhls_config = config.GetPublishers().GetLLHlsPublisher();
	auto dump_config = llhls_config.GetDumps();
	auto dvr_config = llhls_config.GetDvr();

	if (llhls_config.IsOriginMode())
	{
		_stream_key = ov::String::FormatString("%zu", GetName().Hash());
	}
	else
	{
		_stream_key = ov::Random::GenerateString(8);
	}

	auto drm_config = llhls_config.GetDrm();
	if (drm_config.IsEnabled())
	{
		_drm_info_path = drm_config.GetDrmInfoPath();

		// Parsed into a local and committed only on success, so a file that fails midway
		// leaves no keys behind for a later rotation to pick up. A file that says nothing
		// about this stream leaves the provider unset and the stream unprotected.
		DrmInfo drm_info;
		if ((GetDrmInfo(_drm_info_path, drm_info) == true) && (drm_info.provider.IsEmpty() == false))
		{
			_drm_info = std::move(drm_info);

			// Which period the stream is on. A key list is walked from its first entry.
			_key_period_index = 0;

			bmff::CencProperty cenc_property;
			if (RequestKeyOfPeriod(_key_period_index, cenc_property) == true)
			{
				_cenc_property = cenc_property;

				// The key of the next period is asked for right away, so that the very
				// first rotation has a full period of room for a slow source. Later
				// periods are topped up from the media path as each rotation uses one up.
				PrefetchNextKeyIfNeeded(0);
			}
			else
			{
				logte("LLHlsStream(%s/%s) - Could not get the first DRM key, the stream is not protected", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());

				// Cleared so that a stream left without a key does not keep looking for a
				// rotation it has nothing to rotate to
				_drm_info = DrmInfo();
			}
		}
	}

	_packager_config.chunk_duration_ms = llhls_config.GetChunkDuration() * 1000.0;
	// cenc property will be set in AddPackager

	_storage_config.max_segments = llhls_config.GetSegmentCount();
	if (_storage_config.max_segments < 3)
	{
		logtw("LLHlsStream(%s/%s) - Segment count should be at least 3, Set to 3", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
		_storage_config.max_segments = 3;
	}
	_storage_config.segment_duration_ms = llhls_config.GetSegmentDuration() * 1000;
	_storage_config.dvr_enabled = dvr_config.IsEnabled();
	_storage_config.dvr_storage_path = dvr_config.GetTempStoragePath();
	_storage_config.dvr_duration_sec = dvr_config.GetMaxDuration();

	if (llhls_config.IsServerTimeBasedSegmentNumbering() == true)
	{
		// Decided once so every track starts from the same number, from the time PDT
		// is anchored to. A stream prepared before its first packet has no published
		// time yet, so the current time stands in
		auto start_time = GetInputStreamPublishedTime();
		if (start_time.time_since_epoch().count() == 0)
		{
			start_time = std::chrono::system_clock::now();
		}

		_initial_segment_number = std::chrono::duration_cast<std::chrono::milliseconds>(start_time.time_since_epoch()).count() / static_cast<double>(_storage_config.segment_duration_ms);
	}

	_configured_part_hold_back = llhls_config.GetPartHoldBack();
	_preload_hint_enabled = llhls_config.IsPreloadHintEnabled();

	// Find data track
	auto data_track = GetFirstTrackByType(cmn::MediaType::Data);

	// Find the first video track and audio track with supported codec; the
	// reference track the rest of the stream follows is one of them
	std::shared_ptr<const MediaTrack> first_video_track = nullptr, first_audio_track = nullptr;
	for (const auto &[id, track] : GetTracks())
	{
		if (IsSupportedMediaCodec(track->GetCodecId()) == true)
		{
			if (track->GetMediaType() == cmn::MediaType::Video && first_video_track == nullptr)
			{
				first_video_track = track;
			}
			else if (track->GetMediaType() == cmn::MediaType::Audio && first_audio_track == nullptr)
			{
				first_audio_track = track;
			}
		}

		if (first_video_track != nullptr && first_audio_track != nullptr)
		{
			break;
		}
	}
	_reference_track_id = first_video_track ? first_video_track->GetId() : first_audio_track ? first_audio_track->GetId() : -1;

	// Add packager for each track
	std::vector<uint32_t> packaged_video_track_ids, packaged_audio_track_ids;
	for (const auto &[id, track] : GetTracks())
	{
		if (IsSupportedMediaCodec(track->GetCodecId()) == true)
		{
			if (AddPackager(track, data_track) == false)
			{
				logte("LLHlsStream(%s/%s) - Failed to add packager for track(%u)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track->GetId());
				return false;
			}

			if (track->GetMediaType() == cmn::MediaType::Video)
			{
				packaged_video_track_ids.push_back(track->GetId());
			}
			else if (track->GetMediaType() == cmn::MediaType::Audio)
			{
				packaged_audio_track_ids.push_back(track->GetId());
			}
		}
		else
		{
			if (track == data_track)
			{
				continue;
			}

			logti("LLHlsStream(%s/%s) - Ignore unsupported codec(%s)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), cmn::GetCodecIdString(track->GetCodecId()));
			continue;
		}
	}

	int32_t reference_video_track_id = (first_video_track != nullptr) ? static_cast<int32_t>(first_video_track->GetId()) : -1;
	_keyframe_start_aligner = std::make_shared<LLHlsKeyframeStartAligner>(reference_video_track_id, packaged_video_track_ids, packaged_audio_track_ids,
																		   MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE,
																		   ov::String::FormatString("LLHlsStream(%s/%s)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr()));

	// Set renditions to each chunklist writer
	{
		std::lock_guard<std::shared_mutex> lock(_chunklist_map_lock);
		for (auto &it : _chunklist_map)
		{
			auto chunklist_writer = it.second;
			chunklist_writer->SetRenditions(_chunklist_map);
		}
	}

	if (first_video_track == nullptr && first_audio_track == nullptr)
	{
		logtw("LLHLS stream [%s/%s] could not be created because there is no supported codec.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
		return false;
	}

	if (llhls_config.ShouldCreateDefaultPlaylist() == true)
	{
		// If there is no default playlist, make default playlist
		// Default playlist is consist of first compatible video and audio track among all tracks
		auto default_playlist_info = GetDefaultPlaylistInfo();
		OV_ASSERT2(default_playlist_info != nullptr);

		auto default_playlist = Stream::GetPlaylist(default_playlist_info->file_name);
		if (default_playlist == nullptr)
		{
			auto playlist = std::make_shared<info::Playlist>(default_playlist_info->name, default_playlist_info->file_name, true);
			auto rendition = std::make_shared<info::Rendition>("default", first_video_track ? first_video_track->GetVariantName() : "", first_audio_track ? first_audio_track->GetVariantName() : "");

			playlist->AddRendition(rendition);

			AddPlaylist(playlist);

			auto master_playlist = CreateMasterPlaylist(playlist);

			std::lock_guard<std::mutex> guard(_master_playlists_lock);
			_master_playlists[default_playlist_info->internal_file_name] = master_playlist;
		}
	}
	else
	{
		logti("LLHLS stream [%s/%s] - Default playlist creation is disabled.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
		if (GetPlaylists().size() == 0)
		{
			logtw("LLHLS stream [%s/%s] - There is no playlist, LLHLS will not work for this stream", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			Stop();	 // Release all resources
			return false;
		}
	}

	// Select the dump setting for this stream.
	std::lock_guard<std::shared_mutex> lock(_dumps_lock);
	for (auto dump : dump_config.GetDumps())
	{
		if (dump.IsEnabled() == false)
		{
			continue;
		}

		// check if dump.TargetStreamName is same as this stream name
		auto match_result = dump.GetTargetStreamNameRegex().Matches(GetName().CStr());
		if (match_result.IsMatched())
		{
			auto output_path = dump.GetOutputPath();
			dump.ConfigureOutputPath(output_path, GetApplication()->GetVHostAppName().GetVHostName(), GetApplication()->GetVHostAppName().GetAppName(), GetName());

			auto dump_item = std::make_shared<mdl::Dump>();
			dump_item->SetId(dump.GetId());
			dump_item->SetOutputPath(output_path);
			dump_item->SetPlaylists(dump.GetPlaylists());
			dump_item->SetEnabled(true);

			_dumps.emplace(dump_item->GetId(), dump_item);
		}
	}

	logti("LLHlsStream has been created : %s/%u\nOriginMode(%s) Chunk Duration(%.2f) Segment Duration(%.2f) Segment Count(%u) DRM(%s)", GetName().CStr(), GetId(),
		  ov::Converter::ToString(llhls_config.IsOriginMode()).CStr(), llhls_config.GetChunkDuration(), llhls_config.GetSegmentDuration(), llhls_config.GetSegmentCount(), bmff::CencProtectSchemeToString(_cenc_property.scheme));

	return Stream::Start();
}

bool LLHlsStream::Stop()
{
	logtt("LLHlsStream(%s) has been stopped", GetName().CStr());

	// Finalize active dumps before clearing chunklists and master playlists so each
	// dump writes its final master playlist with recorded-segment metrics.
	{
		std::unique_lock<std::shared_mutex> dump_lock(_dumps_lock);
		for (auto &it : _dumps)
		{
			auto dump = it.second;
			if (dump != nullptr && dump->IsEnabled())
			{
				DumpMasterPlaylist(dump);
				dump->SetEnabled(false);
				dump->CompleteDump();
			}
		}
		{
			std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
			_dump_bitrate_states.clear();
		}
	}

	{
		std::scoped_lock lock{_packager_map_lock, _storage_map_lock, _chunklist_map_lock, _master_playlists_lock, _dumps_lock};

		// clear all packagers
		_packager_map.clear();

		// clear all storages
		_storage_map.clear();

		// clear all playlist
		for (auto &it : _chunklist_map)
		{
			auto chunklist_writer = it.second;
			chunklist_writer->Release();
		}

		_chunklist_map.clear();

		// complete any dump added concurrently between locks
		for (auto &it : _dumps)
		{
			auto dump = it.second;
			if (dump != nullptr && dump->IsEnabled())
			{
				dump->SetEnabled(false);
				dump->CompleteDump();
			}
		}
	}

	{
		std::lock_guard<std::shared_mutex> lock(_session_ids_by_value_lock);
		_session_ids_by_value.clear();
	}

	return Stream::Stop();
}

std::tuple<bool, ov::String> LLHlsStream::ConcludeLive()
{
	std::unique_lock<std::shared_mutex> lock(_concluded_lock);
	if (_concluded)
	{
		return {false, "Already concluded"};
	}

	_concluded = true;

	// Flush all packagers
	std::map<int32_t, std::shared_ptr<bmff::FMP4Packager>> packager_map;
	{
		std::shared_lock<std::shared_mutex> packager_lock(_packager_map_lock);
		packager_map = _packager_map;
	}
	for (auto &it : packager_map)
	{
		auto packager = it.second;
		if (packager != nullptr)
		{
			packager->Flush();
		}
	}

	// Append #EXT-X-ENDLIST all chunklists
	std::map<int32_t, std::shared_ptr<LLHlsChunklist>> chunklist_map;
	{
		std::shared_lock<std::shared_mutex> chunklist_lock(_chunklist_map_lock);
		chunklist_map = _chunklist_map;
	}
	for (auto &it : chunklist_map)
	{
		auto chunklist_writer = it.second;
		if (chunklist_writer != nullptr)
		{
			chunklist_writer->SetEndList();
		}
	}

	RefreshConcludedMasterPlaylists();
	DumpMasterPlaylistsOfAllItems();

	return {true, ""};
}

void LLHlsStream::RefreshConcludedMasterPlaylists()
{
	std::map<int32_t, std::shared_ptr<LLHlsChunklist>> chunklist_map;
	{
		std::shared_lock<std::shared_mutex> chunklist_lock(_chunklist_map_lock);
		chunklist_map = _chunklist_map;
	}

	// Refresh cached master playlists with exact finalized segment metrics
	// (bypassing live 10% hysteresis now that _end_list promoted chunklists to VOD).
	std::vector<std::shared_ptr<LLHlsMasterPlaylist>> master_playlists;
	{
		std::lock_guard<std::mutex> guard(_master_playlists_lock);
		for (const auto &[name, mp] : _master_playlists)
		{
			if (mp != nullptr)
			{
				master_playlists.push_back(mp);
			}
		}
	}
	for (const auto &mp : master_playlists)
	{
		bool updated = false;
		for (const auto &[track_id, chunklist_writer] : chunklist_map)
		{
			if (chunklist_writer == nullptr || !mp->HasTrack(track_id))
			{
				continue;
			}
			auto windows = chunklist_writer->GetWindowSegmentBitrates();
			LLHlsMasterPlaylist::TrackWindowBitrates metrics;
			metrics.live = {windows.live.first, windows.live.second};
			metrics.rewind = {windows.rewind.first, windows.rewind.second};
			mp->SetTrackSegmentBitrates(track_id, metrics);
			updated = true;
		}
		if (updated)
		{
			mp->UpdateCacheForDefaultPlaylist();
		}
	}
}

bool LLHlsStream::IsConcluded() const
{
	std::shared_lock<std::shared_mutex> lock(_concluded_lock);
	return _concluded;
}

bool LLHlsStream::GetDrmInfo(const ov::String &file_path, DrmInfo &drm_info)
{
	drm_info = DrmInfo();

	auto &cenc_key_list = drm_info.key_list;

	ov::String final_path = ov::GetFilePath(file_path, cfg::ConfigManager::GetInstance()->GetConfigPath());

	pugi::xml_document xml_doc;
	auto load_result = xml_doc.load_file(final_path.CStr());
	if (load_result == false)
	{
		logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) status(%d) description(%s)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), load_result.status, load_result.description());
		return false;
	}

	auto root_node = xml_doc.child("DRMInfo");
	if (root_node.empty())
	{
		logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because root node is not found", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr());
		return false;
	}

	for (pugi::xml_node drm_node = root_node.child("DRM"); drm_node; drm_node = drm_node.next_sibling("DRM"))
	{
		ov::String name = drm_node.child_value("Name");
		ov::String virtual_host_name = drm_node.child_value("VirtualHostName");
		ov::String app_name = drm_node.child_value("ApplicationName");
		ov::String stream_name = drm_node.child_value("StreamName");

		// stream_name can be regex
		ov::Regex _target_stream_name_regex = ov::Regex::CompiledRegex(ov::Regex::WildCardRegex(stream_name));
		auto match_result = _target_stream_name_regex.Matches(GetName().CStr());

		if (virtual_host_name == GetApplication()->GetVHostAppName().GetVHostName() &&
			app_name == GetApplication()->GetVHostAppName().GetAppName() &&
			match_result.IsMatched())
		{
			// Settled on one spelling here, so that everything below compares against a
			// single name. Left out, the file means the provider that keeps its keys in
			// the file itself.
			ov::String drm_provider = ov::String(drm_node.child_value("DRMProvider")).Trim().LowerCaseString();
			if (drm_provider.IsEmpty())
			{
				drm_provider = "manual";
			}

			drm_info.provider = drm_provider;

			// Both providers rotate, so the period is read before the provider is known.
			// Stating 0 asks for rotation on request only, while leaving the element out
			// asks for a single key that never changes.
			ov::String rotation_period_value = ov::String(drm_node.child_value("KeyRotationPeriod")).Trim();
			if (rotation_period_value.IsEmpty() == false)
			{
				// Digits only, so a value such as "1h" is reported instead of being read
				// as the number it happens to start with
				auto is_seconds = std::all_of(rotation_period_value.CStr(), rotation_period_value.CStr() + rotation_period_value.GetLength(),
											  [](char character) { return ::isdigit(static_cast<unsigned char>(character)) != 0; });

				if (is_seconds == false)
				{
					logtw("LLHlsStream(%s/%s) - DRM info file(%s) has KeyRotationPeriod(%s), which is not a number of seconds, so it is read as if it were not stated and the key is not rotated.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), rotation_period_value.CStr());
				}
				else
				{
					auto rotation_period_sec	= ov::Converter::ToInt64(rotation_period_value.CStr());
					drm_info.rotation_period_sec = (rotation_period_sec > 0) ? static_cast<uint64_t>(rotation_period_sec) : 0;
				}
			}

			if (drm_provider == "manual")
			{

				ov::String cenc_protect_scheme = drm_node.child_value("CencProtectScheme");
				if (cenc_protect_scheme.IsEmpty())
				{
					logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because CencProtectScheme is empty", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr());
					return false;
				}

				bmff::CencProtectScheme scheme_enum = bmff::CencProtectScheme::None;
				if (cenc_protect_scheme == "cbcs")
				{
					scheme_enum = bmff::CencProtectScheme::Cbcs;
				}
				else if (cenc_protect_scheme == "cenc")
				{
					scheme_enum = bmff::CencProtectScheme::Cenc;
				}
				else
				{
					logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because CencProtectScheme(%s) is not supported", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), cenc_protect_scheme.CStr());
					return false;
				}

				// A <Keys> block lists the ordered keys the stream rotates through. A
				// single flat key on the <DRM> node stays supported (one-entry list).
				std::vector<pugi::xml_node> content_key_nodes;
				auto keys_node = drm_node.child("Keys");
				if (keys_node)
				{
					for (pugi::xml_node content_key_node = keys_node.child("ContentKey"); content_key_node; content_key_node = content_key_node.next_sibling("ContentKey"))
					{
						content_key_nodes.push_back(content_key_node);
					}

					if (content_key_nodes.empty() == true)
					{
						logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because Keys has no ContentKey", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr());
						return false;
					}

					// Key material is read from each ContentKey. A single key layout leaves
					// it on the DRM node, where it is not read, so say so rather than
					// dropping it silently.
					for (const char *element_name : {"KeyId", "Key", "Iv", "Pssh", "FairPlayKeyUrl", "Keyformat"})
					{
						if (drm_node.child(element_name))
						{
							logtw("LLHlsStream(%s/%s) - DRM info file(%s) has %s on the DRM node while Keys is used, so it is ignored. Put it in each ContentKey.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), element_name);
						}
					}
				}
				else
				{
					content_key_nodes.push_back(drm_node);
				}

				for (const auto &key_node : content_key_nodes)
				{
					bmff::CencProperty cenc_property;
					cenc_property.scheme = scheme_enum;

					ov::String key_id = key_node.child_value("KeyId");
					ov::String key = key_node.child_value("Key");
					ov::String iv = key_node.child_value("Iv");
					ov::String fairplay_key_url = key_node.child_value("FairPlayKeyUrl");
					ov::String keyformat = key_node.child_value("Keyformat");

					// required
					if (key_id.IsEmpty() || key.IsEmpty() || iv.IsEmpty())
					{
						logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because required field is empty", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr());
						return false;
					}

					cenc_property.key_id = ov::Hex::Decode(key_id);
					if (cenc_property.key_id == nullptr || cenc_property.key_id->GetLength() != 16)
					{
						logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because KeyId(%s) is invalid (must be 16 bytes HEX format)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), key_id.CStr());
						return false;
					}

					cenc_property.key = ov::Hex::Decode(key);
					if (cenc_property.key == nullptr || cenc_property.key->GetLength() != 16)
					{
						logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because Key(%s) is invalid (must be 16 bytes HEX format)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), key.CStr());
						return false;
					}

					cenc_property.iv = ov::Hex::Decode(iv);
					if (cenc_property.iv == nullptr || cenc_property.iv->GetLength() != 16)
					{
						logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because Iv(%s) is invalid (must be 16 bytes HEX format)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), iv.CStr());
						return false;
					}

					for (pugi::xml_node pssh_node = key_node.child("Pssh"); pssh_node; pssh_node = pssh_node.next_sibling("Pssh"))
					{
						auto pssh_box_data = ov::Hex::Decode(pssh_node.child_value());
						if (pssh_box_data == nullptr)
						{
							logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because Pssh(%s) is invalid (must be HEX format)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), pssh_node.child_value());
							return false;
						}

						cenc_property.pssh_box_list.push_back(bmff::PsshBox(pssh_box_data));
					}

					cenc_property.fairplay_key_uri = fairplay_key_url;
					cenc_property.keyformat = keyformat;

					cenc_property.Complete();

					cenc_key_list.push_back(cenc_property);
				}
			}
			else
			{
				logte("LLHlsStream(%s/%s) - Failed to load DRM info file(%s) because DRMProvider(%s) is not supported", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_path.CStr(), drm_provider.CStr());
				return false;
			}

			// Just first DRM info matched is enough for one stream
			break;
		}
	}

	return true;
}

bool LLHlsStream::IsSupportedMediaCodec(cmn::MediaCodecId codec_id) const
{
	switch (codec_id)
	{
		case cmn::MediaCodecId::H264:
		case cmn::MediaCodecId::H265:
		case cmn::MediaCodecId::Av1:
		case cmn::MediaCodecId::Aac:
		case cmn::MediaCodecId::WebVTT:
			return true;
		default:
			return false;
	}

	return false;
}

const ov::String &LLHlsStream::GetStreamKey() const
{
	return _stream_key;
}

std::shared_ptr<LLHlsMasterPlaylist> LLHlsStream::CreateMasterPlaylist(
	const std::shared_ptr<const info::Playlist> &playlist,
	bool include_unlisted_codecs,
	const std::shared_ptr<mdl::Dump> &dump_item,
	std::map<int32_t, LLHlsMasterPlaylist::TrackBitrateMetrics> *out_dump_metrics) const
{
	auto master_playlist = std::make_shared<LLHlsMasterPlaylist>();

	ov::String chunk_path;
	ov::String app_name = GetApplicationInfo().GetVHostAppName().GetAppName();
	ov::String stream_name = GetName();
	switch (playlist->GetHlsChunklistPathDepth())
	{
		case 0:
			chunk_path = "";
			break;
		case 1:
			chunk_path = ov::String::FormatString("../%s/", stream_name.CStr());
			break;
		case 2:
			chunk_path = ov::String::FormatString("../../%s/%s/", app_name.CStr(), stream_name.CStr());
			break;
		case -1:
		default:
			chunk_path = ov::String::FormatString("/%s/%s/", app_name.CStr(), stream_name.CStr());
			break;
	}

	// default options
	auto llhls_conf = GetApplication()->GetConfig().GetPublishers().GetLLHlsPublisher();
	auto default_query_value_hls_legacy = llhls_conf.GetDefaultQueryString().GetBoolValue("_HLS_legacy", kDefaultHlsLegacy);
	auto default_query_value_hls_rewind = llhls_conf.GetDefaultQueryString().GetBoolValue("_HLS_rewind", kDefaultHlsRewind);

	master_playlist->SetDefaultOptions(default_query_value_hls_legacy, default_query_value_hls_rewind);
	master_playlist->SetChunkPath(chunk_path);
	{
		// The current key; a rotation updates it on the media thread
		std::shared_lock<std::shared_mutex> lock(_cenc_lock);
		master_playlist->SetCencProperty(_cenc_property);
	}

	// Add all media candidates to master playlist
	for (const auto &[track_id, track_group] : GetMediaTrackGroups())
	{
		auto track = track_group->GetFirstTrack();
		if (track == nullptr)
		{
			continue;
		}

		if (IsSupportedMediaCodec(track->GetCodecId()) == false)
		{
			continue;
		}

		master_playlist->AddMediaCandidateGroup(track_group, [=](const std::shared_ptr<const MediaTrack> &track) -> ov::String {
			return GetChunklistName(track->GetId());
		});
	}

	// Add stream
	for (const auto &rendition : playlist->GetRenditionList())
	{
		auto video_index_hint = rendition->GetVideoIndexHint();
		if (video_index_hint < 0)
		{
			video_index_hint = 0;
		}

		// A confirmed track id picks the video track and the master playlist entry it maps to;
		// otherwise the group's first track and the index hint do, as before
		bool video_id_unconfirmed = false;
		auto video_track		  = GetRenditionTrack(*rendition, cmn::MediaType::Video, &video_id_unconfirmed);
		if (video_track != nullptr)
		{
			video_index_hint = video_track->GetGroupIndex();
		}
		else
		{
			if (video_id_unconfirmed)
			{
				logtw("LLHlsStream(%s/%s) - The video track id of the rendition %s in %s did not match a track; falling back to the index hint", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), rendition->GetName().CStr(), playlist->GetFileName().CStr());
			}
			video_track = GetFirstTrackByVariant(rendition->GetVideoVariantName());
		}

		// LLHLS Audio does not use audio_index_hint because it has multilingual support
		auto audio_track = GetFirstTrackByVariant(rendition->GetAudioVariantName());

		if ((video_track != nullptr && IsSupportedMediaCodec(video_track->GetCodecId()) == false) ||
			(audio_track != nullptr && IsSupportedMediaCodec(audio_track->GetCodecId()) == false))
		{
			logtw("LLHlsStream(%s/%s) - Exclude the rendition(%s) from the %s.m3u8 due to unsupported codec", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(),
				  rendition->GetName().CStr(), playlist->GetFileName().CStr());
			continue;
		}

		// The CODECS attribute must cover every version whose segments remain
		if (video_track != nullptr)
		{
			master_playlist->SetTrackCodecs(video_track->GetId(), GetCodecsParameterUnion(video_track, include_unlisted_codecs));
		}
		if (audio_track != nullptr)
		{
			master_playlist->SetTrackCodecs(audio_track->GetId(), GetCodecsParameterUnion(audio_track, include_unlisted_codecs));
		}

		// If there is no media track, it is not added to the master playlist
		ov::String video_variant_name = video_track != nullptr ? video_track->GetVariantName() : "";
		ov::String audio_variant_name = audio_track != nullptr ? audio_track->GetVariantName() : "";
		ov::String vtt_variant_name;
		
		if (IsVttEnabled() && playlist->IsSubtitlesEnabled())
		{
			vtt_variant_name = kSubtitleTrackVariantName;
		}

		if (rendition->GetVideoVariantName().IsEmpty() == false && video_track == nullptr)
		{
			logtw("LLHlsStream(%s/%s) - %s video is excluded from the %s rendition in %s playlist because there is no video track.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), rendition->GetVideoVariantName().CStr(), rendition->GetName().CStr(), playlist->GetFileName().CStr());
		}

		if (rendition->GetAudioVariantName().IsEmpty() == false && audio_track == nullptr)
		{
			logtw("LLHlsStream(%s/%s) - %s audio is excluded from the %s rendition in %s playlist because there is no audio track.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), rendition->GetAudioVariantName().CStr(), rendition->GetName().CStr(), playlist->GetFileName().CStr());
		}

		master_playlist->AddStreamInfo(video_variant_name, video_index_hint, audio_variant_name, vtt_variant_name);
	}

	for (int32_t ref_track_id : master_playlist->GetReferencedTrackIds())
	{
		auto chunklist = GetChunklistWriter(ref_track_id);
		if (chunklist == nullptr)
		{
			continue;
		}

		if (dump_item != nullptr)
		{
			auto recorded = GetDumpRecordedTrackBitrates(dump_item->GetId(), ref_track_id);
			if (recorded.peak_bps > 0)
			{
				master_playlist->SetTrackSegmentBitrates(ref_track_id, recorded.peak_bps, recorded.avg_bps);
				if (out_dump_metrics != nullptr)
				{
					(*out_dump_metrics)[ref_track_id] = recorded;
				}
			}
		}
		else
		{
			auto windows = chunklist->GetWindowSegmentBitrates();
			if (windows.live.first > 0 || windows.rewind.first > 0)
			{
				LLHlsMasterPlaylist::TrackWindowBitrates metrics;
				metrics.live = {windows.live.first, windows.live.second};
				metrics.rewind = {windows.rewind.first, windows.rewind.second};
				master_playlist->SetTrackSegmentBitrates(ref_track_id, metrics);
			}
		}
	}

	master_playlist->UpdateCacheForDefaultPlaylist();

	return master_playlist;
}

void LLHlsStream::RefreshMasterPlaylistsTrackBitrates(int32_t track_id, const std::shared_ptr<LLHlsChunklist> &chunklist)
{
	if (chunklist == nullptr)
	{
		return;
	}

	std::vector<std::shared_ptr<LLHlsMasterPlaylist>> master_playlists;
	{
		std::lock_guard<std::mutex> guard(_master_playlists_lock);
		for (const auto &[name, mp] : _master_playlists)
		{
			if (mp != nullptr && mp->HasTrack(track_id))
			{
				master_playlists.push_back(mp);
			}
		}
	}

	if (master_playlists.empty())
	{
		return;
	}

	auto windows = chunklist->GetWindowSegmentBitrates();
	LLHlsMasterPlaylist::TrackWindowBitrates metrics;
	metrics.live = {windows.live.first, windows.live.second};
	metrics.rewind = {windows.rewind.first, windows.rewind.second};

	for (const auto &mp : master_playlists)
	{
		mp->UpdateTrackSegmentBitrates(track_id, metrics);
	}
}

namespace
{
	uint32_t ClampRecordedDumpBps(uint64_t bytes, int64_t duration_us)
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

	template <typename SegmentMap>
	void RecordOrderedTrackDumpSegment(
		SegmentMap &segments,
		int64_t segment_number,
		uint64_t seg_bytes,
		int64_t seg_duration_us,
		int64_t &state_target_duration_us,
		int64_t target_duration_us,
		uint64_t &total_bytes,
		int64_t &total_duration_us,
		uint32_t &qualifying_peak_bps,
		uint32_t &oversized_peak_bps)
	{
		const bool target_changed = (target_duration_us > 0 && state_target_duration_us != 0 && state_target_duration_us != target_duration_us);
		if (target_duration_us > 0)
		{
			state_target_duration_us = target_duration_us;
		}

		auto [inserted_it, inserted] = segments.emplace(segment_number, typename SegmentMap::mapped_type{seg_bytes, seg_duration_us});
		if (!inserted)
		{
			return;
		}

		total_bytes += seg_bytes;
		total_duration_us += seg_duration_us;

		const int64_t min_window_us = (state_target_duration_us > 0) ? (state_target_duration_us / 2) : 0;
		const int64_t max_window_us = (state_target_duration_us > 0) ? (state_target_duration_us + min_window_us) : std::numeric_limits<int64_t>::max();

		if (!target_changed && inserted_it == std::prev(segments.end()))
		{
			uint64_t window_bytes = 0;
			int64_t window_duration_us = 0;
			for (auto cur = inserted_it;; --cur)
			{
				window_bytes += cur->second.bytes;
				window_duration_us += cur->second.duration_us;

				if (cur == inserted_it && window_duration_us > max_window_us)
				{
					oversized_peak_bps = std::max(oversized_peak_bps, ClampRecordedDumpBps(window_bytes, window_duration_us));
					break;
				}
				if (window_duration_us > max_window_us)
				{
					break;
				}
				if (window_duration_us >= min_window_us)
				{
					qualifying_peak_bps = std::max(qualifying_peak_bps, ClampRecordedDumpBps(window_bytes, window_duration_us));
				}

				if (cur == segments.begin())
				{
					break;
				}
			}
			return;
		}

		qualifying_peak_bps = 0;
		oversized_peak_bps = 0;
		for (auto start_it = segments.begin(); start_it != segments.end(); ++start_it)
		{
			uint64_t window_bytes = 0;
			int64_t window_duration_us = 0;
			for (auto end_it = start_it; end_it != segments.end(); ++end_it)
			{
				window_bytes += end_it->second.bytes;
				window_duration_us += end_it->second.duration_us;

				if (end_it == start_it && window_duration_us > max_window_us)
				{
					oversized_peak_bps = std::max(oversized_peak_bps, ClampRecordedDumpBps(window_bytes, window_duration_us));
					break;
				}
				if (window_duration_us > max_window_us)
				{
					break;
				}
				if (window_duration_us >= min_window_us)
				{
					qualifying_peak_bps = std::max(qualifying_peak_bps, ClampRecordedDumpBps(window_bytes, window_duration_us));
				}
			}
		}
	}
}  // namespace

LLHlsMasterPlaylist::TrackBitrateMetrics LLHlsStream::GetDumpRecordedTrackBitrates(const ov::String &dump_id, int32_t track_id) const
{
	std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
	auto state_it = _dump_bitrate_states.find(dump_id);
	if (state_it == _dump_bitrate_states.end())
	{
		return {0U, 0U};
	}

	auto rec_it = state_it->second.recorded_tracks.find(track_id);
	if (rec_it == state_it->second.recorded_tracks.end() ||
		rec_it->second.total_bytes == 0 ||
		rec_it->second.total_duration_us <= 0)
	{
		return {0U, 0U};
	}

	const uint32_t avg_bps = ClampRecordedDumpBps(rec_it->second.total_bytes, rec_it->second.total_duration_us);
	if (avg_bps == 0)
	{
		return {0U, 0U};
	}

	const uint32_t window_peak_bps = (rec_it->second.qualifying_peak_bps > 0)
										 ? rec_it->second.qualifying_peak_bps
										 : rec_it->second.oversized_peak_bps;
	return {std::max(window_peak_bps, avg_bps), avg_bps};
}

bool LLHlsStream::ShouldRefreshDumpMasterPlaylist(
	const std::shared_ptr<mdl::Dump> &item,
	int32_t track_id) const
{
	if (item == nullptr || item->IsEnabled() == false)
	{
		return false;
	}

	auto track = GetTrack(track_id);
	if (track == nullptr || track->GetMediaType() == cmn::MediaType::Subtitle)
	{
		return false;
	}

	LLHlsMasterPlaylist::TrackBitrateMetrics published{0U, 0U};
	{
		std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
		auto state_it = _dump_bitrate_states.find(item->GetId());
		if (state_it != _dump_bitrate_states.end())
		{
			if (state_it->second.referenced_tracks.empty() == false &&
				state_it->second.referenced_tracks.find(track_id) == state_it->second.referenced_tracks.end())
			{
				return false;
			}

			auto pub_it = state_it->second.published_bitrates.find(track_id);
			if (pub_it != state_it->second.published_bitrates.end())
			{
				published = pub_it->second;
			}
		}
	}

	auto recorded = GetDumpRecordedTrackBitrates(item->GetId(), track_id);
	if (recorded.peak_bps == 0)
	{
		return false;
	}

	if (published.peak_bps == 0 || recorded.peak_bps > published.peak_bps)
	{
		return true;
	}

	const uint64_t peak_diff = published.peak_bps - recorded.peak_bps;
	if (peak_diff * 10 > static_cast<uint64_t>(published.peak_bps))
	{
		return true;
	}

	if (recorded.avg_bps > 0 && published.avg_bps == 0)
	{
		return true;
	}

	const uint64_t avg_diff = (recorded.avg_bps >= published.avg_bps)
								  ? (recorded.avg_bps - published.avg_bps)
								  : (published.avg_bps - recorded.avg_bps);
	return (published.avg_bps > 0) && (avg_diff * 10 > static_cast<uint64_t>(published.avg_bps));
}

void LLHlsStream::DumpMasterPlaylistsOfAllItems()
{
	// lock
	std::lock_guard<std::shared_mutex> lock(_dumps_lock);
	for (auto &it : _dumps)
	{
		auto dump = it.second;
		if (dump->IsEnabled() == false)
		{
			continue;
		}

		if (DumpMasterPlaylist(dump) == false)
		{
			// Event if the dump fails, it will not be deleted
			//dump->SetEnabled(false);
		}
	}
}

bool LLHlsStream::DumpMasterPlaylist(const std::shared_ptr<mdl::Dump> &item)
{
	if (item->IsEnabled() == false)
	{
		return false;
	}

	std::set<int32_t> referenced_tracks;
	std::map<int32_t, LLHlsMasterPlaylist::TrackBitrateMetrics> published_metrics;

	for (auto &playlist : item->GetPlaylists())
	{
		std::set<int32_t> playlist_tracks;
		std::map<int32_t, LLHlsMasterPlaylist::TrackBitrateMetrics> playlist_metrics;
		auto [result, data] = GetMasterPlaylistForDump(playlist, item, &playlist_tracks, &playlist_metrics);
		if (result != RequestResult::Success)
		{
			logtw("Could not get master playlist(%s) for dump", playlist.CStr());
			return false;
		}

		if (DumpData(item, playlist, data) == false)
		{
			logtw("Could not dump master playlist(%s)", playlist.CStr());
			return false;
		}

		referenced_tracks.insert(playlist_tracks.begin(), playlist_tracks.end());
		for (const auto &[tid, m] : playlist_metrics)
		{
			published_metrics[tid] = m;
		}
	}

	{
		std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
		auto &state = _dump_bitrate_states[item->GetId()];
		state.referenced_tracks = std::move(referenced_tracks);
		state.published_bitrates = std::move(published_metrics);
	}

	return true;
}

void LLHlsStream::DumpInitSegmentOfAllItems(const int32_t &track_id)
{
	std::lock_guard<std::shared_mutex> lock(_dumps_lock);
	for (auto &it : _dumps)
	{
		auto dump = it.second;
		if (dump->IsEnabled() == false)
		{
			continue;
		}

		if (DumpInitSegment(dump, track_id) == false)
		{
			dump->SetEnabled(false);
		}
	}
}

bool LLHlsStream::DumpInitSegment(const std::shared_ptr<mdl::Dump> &item, const int32_t &track_id)
{
	if (item->IsEnabled() == false)
	{
		logtw("Dump(%s) is disabled", item->GetId().CStr());
		return false;
	}

	auto chunklist = GetChunklistWriter(track_id);
	if (chunklist == nullptr)
	{
		logtw("Could not find chunklist for track_id = %d", track_id);
		return false;
	}

	// Nothing to dump when the chunklist references no initialization segment
	if (chunklist->HasMapUri() == false)
	{
		return true;
	}

	auto storage = GetFmp4Storage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not get init segment for dump");
		return false;
	}

	// Dump every retained section under the name the chunklist references; a dump
	// started right after a track change lists segments of the previous version too
	auto sections = storage->GetInitializationSections();
	if (sections.empty() == true)
	{
		logtw("Could not get init segment for dump");
		return false;
	}

	for (const auto &[track_version, data] : sections)
	{
		if (DumpData(item, GetMapUriForTrackVersion(track_id, track_version), data) == false)
		{
			return false;
		}
	}

	return true;
}

void LLHlsStream::DumpSegmentOfAllItems(const int32_t &track_id, const uint32_t &segment_number)
{
	std::lock_guard<std::shared_mutex> lock(_dumps_lock);
	for (auto &it : _dumps)
	{
		auto dump = it.second;
		if (dump->IsEnabled() == false)
		{
			continue;
		}

		if (DumpSegment(dump, track_id, segment_number) == false)
		{
			dump->SetEnabled(false);
			continue;
		}

		if (ShouldRefreshDumpMasterPlaylist(dump, track_id))
		{
			DumpMasterPlaylist(dump);
		}
	}
}

bool LLHlsStream::DumpSegment(const std::shared_ptr<mdl::Dump> &item, const int32_t &track_id, const int64_t &segment_number)
{
	if (item->IsEnabled() == false)
	{
		return false;
	}

	if (item->HasExtraData(track_id) == false)
	{
		item->SetExtraData(track_id, segment_number);
	}

	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not find storage for track(%s/%d)", GetName().CStr(), track_id);
		return false;
	}

	// Get segment
	auto segment = storage->GetSegment(segment_number);
	if (segment == nullptr)
	{
		logtw("Could not get segment(%" PRId64 ") for dump", segment_number);
		return false;
	}

	auto segment_data = segment->GetData();

	// Get updated chunklist
	auto chunklist = GetChunklistWriter(track_id);
	if (chunklist == nullptr)
	{
		logtw("Could not find chunklist for track_id = %d", track_id);
		return false;
	}

	auto chunklist_data = chunklist->ToString("", false, true, false, true, item->GetFirstSegmentNumber(track_id)).ToData(false);

	auto segment_file_name = GetSegmentName(track_id, segment_number);
	auto chunklist_file_name = GetChunklistName(track_id);

	if (DumpData(item, segment_file_name, segment_data) == false)
	{
		logtw("Could not dump segment(%s)", segment_file_name.CStr());
		return false;
	}

	if (DumpData(item, chunklist_file_name, chunklist_data) == false)
	{
		logtw("Could not dump chunklist(%s)", chunklist_file_name.CStr());
		return false;
	}

	chunklist->SaveOldSegmentInfo(true);

	auto track = GetTrack(track_id);
	if (track != nullptr && track->GetMediaType() != cmn::MediaType::Subtitle)
	{
		const uint64_t seg_bytes = (segment_data != nullptr) ? segment_data->GetLength() : segment->GetDataLength();
		const int64_t seg_duration_us = std::llround(segment->GetDurationMs() * 1000.0);
		const int64_t target_duration_us = static_cast<int64_t>(chunklist->GetTargetDuration()) * 1000000LL;
		if (seg_bytes > 0 && seg_duration_us > 0)
		{
			std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
			auto &rec = _dump_bitrate_states[item->GetId()].recorded_tracks[track_id];
			RecordOrderedTrackDumpSegment(
				rec.segments,
				segment_number,
				seg_bytes,
				seg_duration_us,
				rec.target_duration_us,
				target_duration_us,
				rec.total_bytes,
				rec.total_duration_us,
				rec.qualifying_peak_bps,
				rec.oversized_peak_bps);
		}
	}

	return true;
}

bool LLHlsStream::DumpData(const std::shared_ptr<mdl::Dump> &item, const ov::String &file_name, const std::shared_ptr<const ov::Data> &data)
{
	return item->DumpData(file_name, data);
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<const ov::Data>> LLHlsStream::GetMasterPlaylistForDump(
	const ov::String &file_name,
	const std::shared_ptr<mdl::Dump> &dump_item,
	std::set<int32_t> *out_referenced_tracks,
	std::map<int32_t, LLHlsMasterPlaylist::TrackBitrateMetrics> *out_dump_metrics) const
{
	auto file_name_without_ext = file_name.Substring(0, file_name.IndexOfRev('.'));

	auto playlist = GetPlaylist(file_name_without_ext);
	if (playlist == nullptr)
	{
		return {RequestResult::NotFound, nullptr};
	}

	auto master_playlist = CreateMasterPlaylist(playlist, true, dump_item, out_dump_metrics);
	if (master_playlist == nullptr)
	{
		return {RequestResult::NotFound, nullptr};
	}

	if (out_referenced_tracks != nullptr)
	{
		auto refs = master_playlist->GetReferencedTrackIds();
		out_referenced_tracks->insert(refs.begin(), refs.end());
	}

	return {RequestResult::Success, master_playlist->ToString("", false, true, false).ToData(false)};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<const ov::Data>> LLHlsStream::GetMasterPlaylist(const ov::String &file_name, const ov::String &chunk_query_string, bool gzip, bool legacy, bool rewind, bool include_path)
{
	if (GetState() != State::STARTED)
	{
		return {RequestResult::NotFound, nullptr};
	}

	if (IsReadyToPlay() == false)
	{
		return {RequestResult::Accepted, nullptr};
	}

	std::shared_ptr<LLHlsMasterPlaylist> master_playlist = nullptr;

	// _master_playlists_lock
	std::unique_lock<std::mutex> guard(_master_playlists_lock);
	auto it = _master_playlists.find(file_name);
	if (it == _master_playlists.end())
	{
		auto file_name_without_ext = file_name.Substring(0, file_name.IndexOfRev('.'));

		// Create master playlist
		auto playlist = GetPlaylist(file_name_without_ext);
		if (playlist == nullptr)
		{
			return {RequestResult::NotFound, nullptr};
		}

		master_playlist = CreateMasterPlaylist(playlist);

		// Cache
		_master_playlists[file_name] = master_playlist;
	}
	else
	{
		master_playlist = it->second;
	}
	guard.unlock();

	if (master_playlist == nullptr)
	{
		return {RequestResult::NotFound, nullptr};
	}

	if (gzip == true)
	{
		return {RequestResult::Success, master_playlist->ToGzipData(chunk_query_string, legacy, rewind)};
	}

	return {RequestResult::Success, master_playlist->ToString(chunk_query_string, legacy, rewind, include_path).ToData(false)};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<const ov::Data>> LLHlsStream::GetChunklist(const ov::String &query_string, const int32_t &track_id, int64_t msn, int64_t psn, bool skip, bool gzip, bool legacy, bool rewind) const
{
	auto chunklist = GetChunklistWriter(track_id);
	if (chunklist == nullptr)
	{
		logtw("Could not find chunklist for track_id = %d", track_id);
		return {RequestResult::NotFound, nullptr};
	}

	if (IsReadyToPlay() == false)
	{
		return {RequestResult::Accepted, nullptr};
	}

	if (msn >= 0)
	{
		int64_t last_msn, last_psn;
		if (chunklist->GetLastSequenceNumber(last_msn, last_psn) == false)
		{
			logtw("Could not get last sequence number for track_id = %d", track_id);
			return {RequestResult::NotFound, nullptr};
		}

		// When _HLS_part is omitted, treat it as part 0 so the request blocks until
		// the first partial segment of the requested MSN is available (Safari sends
		// _HLS_msn without _HLS_part to wait for a new segment's first part).
		const int64_t requested_psn = (psn >= 0) ? psn : 0;

		if (msn > last_msn || (msn >= last_msn && requested_psn > last_psn))
		{
			// Hold the request until a Playlist contains a Segment with the requested Sequence Number
			logtt("Accepted chunklist for track_id = %d, msn = %ld, psn = %ld (requested_psn = %ld, last_msn = %ld, last_psn = %ld)", track_id, msn, psn, requested_psn, last_msn, last_psn);
			return {RequestResult::Accepted, nullptr};
		}
		else
		{
			logtt("Get chunklist for track_id = %d, msn = %ld, psn = %ld (requested_psn = %ld, last_msn = %ld, last_psn = %ld)", track_id, msn, psn, requested_psn, last_msn, last_psn);
		}
	}

	if (gzip == true)
	{
		return {RequestResult::Success, chunklist->ToGzipData(query_string, skip, legacy, rewind)};
	}

	return {RequestResult::Success, chunklist->ToString(query_string, skip, legacy, rewind).ToData(false)};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<ov::Data>> LLHlsStream::GetInitializationSegment(const int32_t &track_id) const
{
	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not find storage for track_id = %d", track_id);
		return {RequestResult::NotFound, nullptr};
	}

	return {RequestResult::Success, storage->GetInitializationSection()};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<ov::Data>> LLHlsStream::GetInitializationSegment(const int32_t &track_id, uint32_t track_version) const
{
	auto storage = GetFmp4Storage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not find storage for track_id = %d", track_id);
		return {RequestResult::NotFound, nullptr};
	}

	auto section = storage->GetInitializationSection(track_version);
	if (section == nullptr)
	{
		logtw("Could not find initialization section for track_id = %d, track_version = %u", track_id, track_version);
		return {RequestResult::NotFound, nullptr};
	}

	return {RequestResult::Success, section};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<ov::Data>> LLHlsStream::GetSegment(const int32_t &track_id, const int64_t &segment_number) const
{
	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not find storage for track_id = %d", track_id);
		return {RequestResult::NotFound, nullptr};
	}

	auto segment = storage->GetSegment(segment_number);
	if (segment == nullptr)
	{
		logtw("Could not find segment for track_id = %d, segment = %ld (last_segment = %ld)", track_id, segment_number, storage->GetLastSegmentNumber());
		return {RequestResult::NotFound, nullptr};
	}

	auto data = segment->GetData();
	if (data == nullptr)
	{
		return {RequestResult::NotFound, nullptr};
	}

	return {RequestResult::Success, data};
}

std::tuple<LLHlsStream::RequestResult, std::shared_ptr<ov::Data>> LLHlsStream::GetPartial(const int32_t &track_id, const int64_t &segment_number, const int64_t &partial_number) const
{
	logtt("LLHlsStream(%s) - GetChunk(%d, %ld, %ld)", GetName().CStr(), track_id, segment_number, partial_number);

	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logtw("Could not find storage for track_id = %d", track_id);
		return {RequestResult::NotFound, nullptr};
	}

	auto [last_segment_number, last_partial_number] = storage->GetLastPartialSegmentNumber();

	if ((segment_number > last_segment_number) || (segment_number == last_segment_number && partial_number > last_partial_number))
	{
		logtt("Accepted chunk for track_id = %d, segment = %ld, chunk = %ld (last_segment = %ld, last_chunk = %ld)", track_id, segment_number, partial_number, last_segment_number, last_partial_number);
		// Hold the request until a Playlist contains a Segment with the requested Sequence Number
		return {RequestResult::Accepted, nullptr};
	}
	else
	{
		logtt("Get chunk for track_id = %d, segment = %ld, chunk = %ld (last_segment = %ld, last_chunk = %ld)", track_id, segment_number, partial_number, last_segment_number, last_partial_number);
	}

	auto partial = storage->GetPartialSegment(segment_number, partial_number);
	if (partial == nullptr)
	{
		logtw("Could not find partial segment for track_id = %d, segment = %ld, partial = %ld (last_segment = %ld, last_partial = %ld)", track_id, segment_number, partial_number, last_segment_number, last_partial_number);
		return {RequestResult::NotFound, nullptr};
	}

	return {RequestResult::Success, partial->GetData()};
}

void LLHlsStream::BufferMediaPacketUntilReadyToPlay(const std::shared_ptr<MediaPacket> &media_packet)
{
	if (_initial_media_packet_buffer.Size() >= MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE)
	{
		// Drop the oldest packet, for OOM protection
		_initial_media_packet_buffer.Dequeue(0);
	}

	_initial_media_packet_buffer.Enqueue(media_packet);
}

bool LLHlsStream::SendBufferedPackets()
{
	logtt("SendBufferedPackets - BufferSize (%zu)", _initial_media_packet_buffer.Size());
	size_t stale_packet_count = 0;
	while (_initial_media_packet_buffer.IsEmpty() == false)
	{
		auto buffered_media_packet = _initial_media_packet_buffer.Dequeue();
		if (buffered_media_packet.has_value() == false)
		{
			continue;
		}

		auto media_packet = buffered_media_packet.value();

		// The stream was initialized for the current version; packets of an
		// older version would corrupt the output
		if (IsStalePacket(media_packet))
		{
			stale_packet_count++;
			continue;
		}

		if (media_packet->GetMediaType() == cmn::MediaType::Data)
		{
			SendDataFrame(media_packet);
		}
		else
		{
			AppendMediaPacket(media_packet);
		}
	}

	if (stale_packet_count > 0)
	{
		logti("%s Dropped %zu buffered packets of an older track version", GetName().CStr(), stale_packet_count);
	}

	return true;
}

void LLHlsStream::SendVideoFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	// If the stream is concluded, it will not be processed.
	if (IsConcluded() == true)
	{
		return;
	}

	if (media_packet == nullptr || media_packet->GetData() == nullptr)
	{
		return;
	}

	if (GetState() == State::CREATED)
	{
		BufferMediaPacketUntilReadyToPlay(media_packet);
		return;
	}

	if (_initial_media_packet_buffer.IsEmpty() == false)
	{
		SendBufferedPackets();
	}

	AppendMediaPacket(media_packet);
}

void LLHlsStream::SendAudioFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	// If the stream is concluded, it will not be processed.
	if (IsConcluded() == true)
	{
		return;
	}

	if (media_packet == nullptr || media_packet->GetData() == nullptr)
	{
		return;
	}

	if (GetState() == State::CREATED)
	{
		BufferMediaPacketUntilReadyToPlay(media_packet);
		return;
	}

	if (_initial_media_packet_buffer.IsEmpty() == false)
	{
		SendBufferedPackets();
	}

	AppendMediaPacket(media_packet);
}

void LLHlsStream::SendDataFrame(const std::shared_ptr<MediaPacket> &media_packet)
{
	if (GetState() == State::CREATED)
	{
		BufferMediaPacketUntilReadyToPlay(media_packet);
		return;
	}

	auto data_track = GetTrack(media_packet->GetTrackId());
	if (data_track == nullptr)
	{
		logtw("Could not find track. id: %d", media_packet->GetTrackId());
		return;
	}

	if (_initial_media_packet_buffer.IsEmpty() == false)
	{
		SendBufferedPackets();
	}

	if (media_packet->GetBitstreamFormat() == cmn::BitstreamFormat::ID3v2)
	{
		auto target_media_type = (media_packet->GetPacketType() == cmn::PacketType::VIDEO_EVENT) ? cmn::MediaType::Video : cmn::MediaType::Audio;

		for (const auto &it : GetTracks())
		{
			auto track = it.second;
			if (media_packet->GetPacketType() != cmn::PacketType::EVENT && track->GetMediaType() != target_media_type)
			{
				continue;
			}

			// Get Packager
			auto packager = GetPackager(track->GetId());
			if (packager == nullptr)
			{
				logtt("Could not find packager. track id: %d", track->GetId());
				continue;
			}
			logtt("AppendSample : track(%u) length(%zu)", media_packet->GetTrackId(), media_packet->GetDataLength());

			packager->ReserveDataPacket(media_packet);
		}
	}
	else if (media_packet->GetBitstreamFormat() == cmn::BitstreamFormat::CUE || media_packet->GetBitstreamFormat() == cmn::BitstreamFormat::SCTE35)
	{
		// In duration mode, marker alignment across tracks requires the keyframe
		// interval to be strictly shorter than the segment duration and to divide
		// it evenly; an equal interval also breaks the alignment. Synced mode
		// follows the reference's realized cuts, so any interval aligns.
		if (_cue_alignment_warned == false && GetSegmentationMode() == LLHlsSegmentationMode::Duration)
		{
			auto video_track = GetFirstTrackByType(cmn::MediaType::Video);
			if (video_track != nullptr)
			{
				auto keyframe_interval_ms = video_track->GetKeyframeIntervalDurationMs();
				auto segment_duration_ms = static_cast<double>(_storage_config.segment_duration_ms);
				if (keyframe_interval_ms > 0)
				{
					auto remainder_ms = std::fmod(segment_duration_ms, keyframe_interval_ms);
					bool divides = (remainder_ms <= 1.0) || ((keyframe_interval_ms - remainder_ms) <= 1.0);
					bool shorter = keyframe_interval_ms < (segment_duration_ms - 1.0);
					if (divides == false || shorter == false)
					{
						logtw("LLHlsStream(%s/%s) - The keyframe interval (%.0f ms) must be shorter than the segment duration (%.0f ms) and divide it evenly. CUE/SCTE-35 markers cannot be kept aligned across renditions with this configuration. Adjust the encoder GOP or <SegmentDuration>.",
							  GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), keyframe_interval_ms, segment_duration_ms);
						_cue_alignment_warned = true;
					}
				}
			}
		}

		// milliseconds scale
		auto timestamp_ms = static_cast<double>(media_packet->GetDts()) / data_track->GetTimeBase().GetTimescale() * 1000.0;
		std::shared_ptr<ov::Data> data = media_packet->GetData() != nullptr ? media_packet->GetData()->Clone() : nullptr;
		if (InsertMarkerToPolicies(media_packet->GetTrackId(), media_packet->GetBitstreamFormat(), timestamp_ms, data) == false)
		{
			logte("Failed to insert marker to all packagers (track_id: %u, bitstream_format: %d, timestamp: %" PRId64 ")", media_packet->GetTrackId(), ov::ToUnderlyingType(media_packet->GetBitstreamFormat()), media_packet->GetDts());
			return;
		}

		// An OUT and its return(IN) arrive as separate events
	}
	else if (media_packet->GetBitstreamFormat() == cmn::BitstreamFormat::WebVTT)
	{
		// Convert DataFrame to WebVTT
		auto webvtt_frame = WebVTTFrame::Parse(media_packet->GetData());
		if (webvtt_frame == nullptr)
		{
			logte("Failed to parse WebVTT frame from data packet (track_id: %u, dts: %" PRId64 ")", media_packet->GetTrackId(), media_packet->GetDts());
			return;
		}

		// Get Packager
		auto packager = GetVttPackager(data_track->GetId());
		if (packager == nullptr)
		{
			logte("Could not find WebVTT packager for label: %s", webvtt_frame->GetLabel().CStr());
			return;
		}
		
		packager->AddFrame(webvtt_frame);
	}
}

std::shared_ptr<const MediaTrack> LLHlsStream::GetReferenceTrack() const
{
	if (_reference_track_id < 0)
	{
		return nullptr;
	}

	return GetTrack(_reference_track_id);
}

LLHlsSegmentationMode LLHlsStream::GetSegmentationMode() const
{
	return GetApplication()->GetConfig().GetPublishers().GetLLHlsPublisher().GetSegmentationMode();
}


bool LLHlsStream::InsertMarkerToPolicies(uint32_t data_track_id, cmn::BitstreamFormat bitstream_format, int64_t timestamp_ms, const std::shared_ptr<ov::Data> &data)
{
	auto data_track = GetTrack(data_track_id);
	if (data_track == nullptr)
	{
		logtw("Could not find track. id: %d", data_track_id);
		return false;
	}

	// One insert at a time: two markers decided concurrently would both validate
	// against the same state and then both apply, producing the OUT-then-OUT
	// chain the policy validation exists to make impossible
	std::lock_guard<std::mutex> insert_lock(_marker_insert_guard);

	// Every accepting track must take it, or none does. So the insert is decided
	// for all of them first: a track refusing after another one already took the
	// marker would leave that rendition carrying a tag the others do not.
	std::vector<std::pair<std::shared_ptr<bmff::SegmentBoundaryPolicy>, bmff::SegmentBoundaryPolicy::PreparedMarker>> prepared;

	for (const auto &it : GetTracks())
	{
		auto track = it.second;
		// Only video and audio tracks are supported
		if (track->GetMediaType() != cmn::MediaType::Video && track->GetMediaType() != cmn::MediaType::Audio)
		{
			continue;
		}

		auto boundary_policy = GetBoundaryPolicy(track->GetId());
		if (boundary_policy == nullptr || boundary_policy->AcceptsMarkers() == false)
		{
			continue;
		}

		auto marker = Marker::CreateMarker(bitstream_format, timestamp_ms, timestamp_ms, data);
		if (marker == nullptr)
		{
			logte("(%s/%s) Failed to create the marker", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			return false;
		}

		auto plan = boundary_policy->PrepareMarker(marker);
		if (plan.has_value() == false)
		{
			logte("Failed to insert marker (timestamp: %" PRId64 " ms, tag: %s, track: %u)", marker->GetTimestampMs(), marker->GetTag().CStr(), track->GetId());
			return false;
		}

		prepared.emplace_back(boundary_policy, plan.value());
	}

	for (auto &[boundary_policy, plan] : prepared)
	{
		boundary_policy->CommitMarker(plan);
	}

	return true;
}

void LLHlsStream::OnEvent(const std::shared_ptr<MediaEvent> &event)
{
	if (event == nullptr)
	{
		return;
	}

	switch (event->GetCommandType())
	{
		case EventCommand::Type::ConcludeLive: {
			auto [result, message] = ConcludeLive();
			if (result == true)
			{
				logti("LLHlsStream(%s/%s) - Live has concluded.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			}
			else
			{
				logte("LLHlsStream(%s/%s) - Failed to conclude live(%s)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), message.CStr());
			}
			break;
		}
		case EventCommand::Type::RotateDrmKey: {
			RotateDrmKey();
			break;
		}
		default:
			break;
	}
}

void LLHlsStream::ApplyRotatedKey(const bmff::CencProperty &cenc_property)
{
	// Every track picks the new key up where its next segment starts, so no boundary has
	// to be negotiated between them
	std::shared_lock<std::shared_mutex> packager_lock(_packager_map_lock);
	auto packager_map = _packager_map;
	packager_lock.unlock();

	for (const auto &[track_id, packager] : packager_map)
	{
		// A track whose codec CENC cannot encrypt stays clear
		auto track_property = cenc_property;
		if (bmff::IsCencSupportedCodec(GetTrack(track_id)->GetCodecId()) == false)
		{
			track_property.scheme = bmff::CencProtectScheme::None;
		}

		packager->RequestKeyRotation(track_property);
	}

	// Newly served master playlists advertise the current key
	{
		std::unique_lock<std::mutex> guard(_master_playlists_lock);
		_master_playlists.clear();
	}
}

bool LLHlsStream::RequestKeyOfPeriod(uint64_t key_period_index, bmff::CencProperty &cenc_property)
{
	DrmInfo drm_info;
	{
		std::shared_lock<std::shared_mutex> lock(_cenc_lock);
		drm_info = _drm_info;
	}

	const auto &drm_provider = drm_info.provider;

	if (drm_provider == "manual")
	{
		// The keys were read from the DRM info file when the stream started
		if (drm_info.key_list.empty() == true)
		{
			return false;
		}

		// The keys form a cycle, so a period past the end of the list starts over
		cenc_property = drm_info.key_list[key_period_index % drm_info.key_list.size()];

		return true;
	}


	logte("LLHlsStream(%s/%s) - Could not get the DRM key because DRMProvider(%s) is not supported", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), drm_info.provider.CStr());

	return false;
}

void LLHlsStream::PrefetchNextKeyIfNeeded(int64_t media_time_ms)
{
	uint64_t next_index = 0;
	{
		std::lock_guard<std::shared_mutex> lock(_cenc_lock);

		// A file that states no rotation keeps one key for the whole stream, so there is
		// nothing to hold ready. Stating 0 rotates only when asked to, and that request
		// still needs a key waiting for it.
		if (_drm_info.rotation_period_sec.has_value() == false)
		{
			return;
		}

		// A list of one key has no next key either, and the list is read once as the
		// stream starts, so it never gains one
		if ((_drm_info.key_list.empty() == false) && (_drm_info.key_list.size() == 1))
		{
			return;
		}

		if ((_prefetched_key.has_value() == true) || (_key_request_in_flight == true))
		{
			return;
		}

		if (media_time_ms < _next_key_request_media_time_ms)
		{
			return;
		}

		_key_request_in_flight = true;

		next_index = _key_period_index + 1;
	}

	// The request waits on a remote service, so it runs on a shared worker rather than on
	// the thread that carries media. The worker may outlive this stream.
	std::weak_ptr<LLHlsStream> weak_stream = pub::Stream::GetSharedPtrAs<LLHlsStream>();

	auto posted = ov::TaskPool::GetInstance()->Post([weak_stream, next_index, media_time_ms]() {
		auto stream = weak_stream.lock();
		if (stream == nullptr)
		{
			return;
		}

		bmff::CencProperty cenc_property;
		auto succeeded = stream->RequestKeyOfPeriod(next_index, cenc_property);

		stream->OnKeyPrefetched(next_index, succeeded, cenc_property, media_time_ms);
	});

	if (posted == false)
	{
		// Nothing will report the outcome, so the slot is released here
		OnKeyPrefetched(next_index, false, {}, media_time_ms);
	}
}

void LLHlsStream::OnKeyPrefetched(uint64_t key_period_index, bool succeeded, const bmff::CencProperty &cenc_property, int64_t requested_media_time_ms)
{
	{
		std::lock_guard<std::shared_mutex> lock(_cenc_lock);

		_key_request_in_flight = false;

		if (succeeded == false)
		{
			// Held off for a while, so that a source that is failing is not asked again at
			// every segment
			_next_key_request_media_time_ms = requested_media_time_ms + kKeyRequestRetryIntervalMs;
			return;
		}

		if (_key_period_index + 1 != key_period_index)
		{
			// The stream moved on to another period while the request was on its way
			return;
		}

		// Already completed where the key was requested
		_prefetched_key = cenc_property;
	}

	logtd("LLHlsStream(%s/%s) - Fetched the DRM key of period %" PRIu64 " ahead of the rotation", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), key_period_index);
}

void LLHlsStream::RotateDrmKey()
{
	// The key of the next period is fetched ahead of the rotation, because the request can
	// block. Only what is already there is applied.
	bmff::CencProperty next_property;
	uint64_t applied_index = 0;
	{
		std::unique_lock<std::shared_mutex> lock(_cenc_lock);

		if (_drm_info.rotation_period_sec.has_value() == false)
		{
			// Every period would hand out the same key, so there is nothing to rotate to
			if (_rotation_unavailable_warned == false)
			{
				_rotation_unavailable_warned = true;
				logtw("LLHlsStream(%s/%s) - DRM key rotation was requested but no key rotation period is configured; keeping the current key. Add KeyRotationPeriod to the DRM info file to rotate.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			}
			return;
		}

		if (_drm_info.key_list.size() == 1)
		{
			if (_rotation_unavailable_warned == false)
			{
				_rotation_unavailable_warned = true;
				logtw("LLHlsStream(%s/%s) - DRM key rotation was requested but only one key is configured; keeping it. Add more keys to the DRM info file to rotate.", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			}
			_prefetched_key.reset();
			return;
		}

		if (_prefetched_key.has_value() == false)
		{
			logtw("LLHlsStream(%s/%s) - DRM key rotation was requested but the key of the next period is not ready yet, so the current key is kept", GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			return;
		}

		_key_period_index++;
		_cenc_property = _prefetched_key.value();
		_prefetched_key.reset();

		next_property = _cenc_property;
		applied_index = _key_period_index;
	}

	ApplyRotatedKey(next_property);

	auto key_id_hex = (next_property.key_id != nullptr) ? next_property.key_id->ToHexString().UpperCaseString() : ov::String("-");
	logti("LLHlsStream(%s/%s) - DRM key rotation requested: KEYID 0x%s, period %" PRIu64, GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), key_id_hex.CStr(), applied_index);
}

void LLHlsStream::CheckAutoKeyRotation(int64_t media_time_ms)
{
	// Read and advanced under one lock, so that two callers cannot both find the same
	// boundary uncrossed and rotate on it
	{
		std::unique_lock<std::shared_mutex> lock(_cenc_lock);

		// Left out, or stated as 0 to rotate only when asked to
		if (_drm_info.rotation_period_sec.value_or(0) == 0)
		{
			return;
		}

		// Anchor the period to the first media time seen; don't rotate on the first call
		if (_last_key_rotation_media_time_ms < 0)
		{
			_last_key_rotation_media_time_ms = media_time_ms;
			return;
		}

		if (media_time_ms - _last_key_rotation_media_time_ms < static_cast<int64_t>(_drm_info.rotation_period_sec.value() * 1000))
		{
			return;
		}

		// Advanced before rotating so the same boundary is not retriggered
		_last_key_rotation_media_time_ms = media_time_ms;
	}

	RotateDrmKey();
}

void LLHlsStream::OnTrackChanged(int32_t track_id, const std::shared_ptr<const MediaTrack> &old_track, const std::shared_ptr<const MediaTrack> &new_track)
{
	// A subtitle track update (e.g. a detected language) only affects the master
	// playlist; regenerate it from the updated track
	if (new_track->GetMediaType() == cmn::MediaType::Subtitle)
	{
		std::unique_lock<std::mutex> guard(_master_playlists_lock);
		_master_playlists.clear();
		guard.unlock();

		logti("LLHlsStream(%s/%s) - Master playlist cache has been cleared for the subtitle track(%d) update", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track_id);
		return;
	}

	// A label-only change does not affect the packaged output
	if (old_track->HasSameContent(*new_track) == true)
	{
		Stream::OnTrackChanged(track_id, old_track, new_track);
		return;
	}

	if (IsSupportedMediaCodec(new_track->GetCodecId()) == false)
	{
		logte("LLHlsStream(%s/%s) - Track(%d) has changed to an unsupported codec(%s), the track is excluded from the output from this point", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track_id, cmn::GetCodecIdString(new_track->GetCodecId()));

		// Newly served master playlists stop advertising the excluded rendition
		{
			std::unique_lock<std::mutex> guard(_master_playlists_lock);
			_master_playlists.clear();
		}

		return;
	}

	auto packager = GetPackager(track_id);
	if (packager == nullptr)
	{
		// The track was not packaged at start (e.g. an unsupported codec then);
		// adding a track to the output at runtime is not supported
		Stream::OnTrackChanged(track_id, old_track, new_track);
		return;
	}

	// Nothing published yet means the new configuration simply replaces the initial
	// one; there is no boundary to propagate
	auto storage = GetFmp4Storage(track_id);
	bool has_published_content = (storage != nullptr && storage->GetLastSegment() != nullptr);
	auto boundary_timestamp_ms = packager->GetLastSampleEndTimestampMs();

	auto chunklist = GetChunklistWriter(track_id);

	// The packager closes the current content and repackages against the new track;
	// segments carry their track version, from which the chunklist derives the
	// discontinuity and the map switch
	if (packager->UpdateTrack(new_track) == false)
	{
		logte("LLHlsStream(%s/%s) - Failed to apply the changed track(%d), the output of this track may be broken", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track_id);
		return;
	}

	// The new initialization section is stored from here, safe to hint its map. The
	// key the new version was packaged with is registered first, so the update that
	// hints the map also advertises it. When the codec changes to one CENC cannot
	// encrypt (e.g. AV1), the current policy keeps the track producing clear output,
	// and the version is registered with a scheme of None, which the chunklist
	// advertises as METHOD=NONE.
	// TODO: when the DRM-failure policy is decided, this may change to blocking the
	// track update instead of producing clear output.
	if (has_published_content == true && chunklist != nullptr)
	{
		auto content_version = packager->GetCurrentContentVersion();
		RegisterCencPropertyForVersion(track_id, chunklist, packager, content_version);
		chunklist->SetUpcomingMapUri(GetMapUriForTrackVersion(track_id, content_version), content_version);
	}

	// Players keep renditions in sync by their discontinuity sequences, so every
	// other track must cut an aligned boundary even though its configuration did
	// not change
	if (has_published_content == true)
	{
		std::shared_lock<std::shared_mutex> lock(_packager_map_lock);
		auto packager_map = _packager_map;
		lock.unlock();

		for (const auto &[other_track_id, other_packager] : packager_map)
		{
			if (other_track_id == track_id)
			{
				continue;
			}

			other_packager->RequestCutForDiscontinuity(boundary_timestamp_ms);
		}
	}

	// CODECS/RESOLUTION attributes of the master playlist follow the change
	{
		std::unique_lock<std::mutex> guard(_master_playlists_lock);
		_master_playlists.clear();
	}

	DumpInitSegmentOfAllItems(track_id);

	// Dumped master playlists must advertise the new codec as well
	DumpMasterPlaylistsOfAllItems();

	logti("LLHlsStream(%s/%s) - Track(%d) configuration change has been applied (version %u -> %u)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track_id, old_track->GetVersion(), new_track->GetVersion());
}

bool LLHlsStream::AppendMediaPacket(const std::shared_ptr<MediaPacket> &media_packet)
{
	auto track = GetTrack(media_packet->GetTrackId());
	if (track == nullptr)
	{
		logtw("Could not find track. id: %d", media_packet->GetTrackId());
		return false;
	}

	if (IsSupportedMediaCodec(track->GetCodecId()) == false)
	{
		return true;
	}

	if (_keyframe_start_aligner == nullptr)
	{
		return AppendToPackager(media_packet);
	}

	int64_t dts_us = static_cast<int64_t>(static_cast<double>(media_packet->GetDts()) * 1000000.0 * track->GetTimeBase().GetExpr());
	if (_first_packet_timestamp_ms.has_value() == false)
	{
		_first_packet_timestamp_ms = static_cast<double>(dts_us) / 1000.0;
	}

	bool appended = true;
	size_t stale_packet_count = 0;
	for (const auto &packet : _keyframe_start_aligner->Push(media_packet, dts_us))
	{
		// Held audio may predate a track change applied while it waited
		if (IsStalePacket(packet))
		{
			stale_packet_count++;
			continue;
		}

		appended = AppendToPackager(packet) && appended;
	}

	if (stale_packet_count > 0)
	{
		logti("%s Dropped %zu held packets of an older track version", GetName().CStr(), stale_packet_count);
	}

	if (_keyframe_start_aligner->IsAligned())
	{
		// Every track has started; later packets go straight to the packagers
		_keyframe_start_aligner.reset();
	}

	return appended;
}

bool LLHlsStream::AppendToPackager(const std::shared_ptr<MediaPacket> &media_packet)
{
	auto packager = GetPackager(media_packet->GetTrackId());
	if (packager == nullptr)
	{
		logtw("Could not find packager. track id: %u", media_packet->GetTrackId());
		return false;
	}

	packager->AppendSample(media_packet);

	return true;
}

double LLHlsStream::ComputeOptimalPartDuration(const std::shared_ptr<const MediaTrack> &track) const
{
	auto part_target = _packager_config.chunk_duration_ms;
	double optimal_part_target = part_target;

	if (track->GetMediaType() == cmn::MediaType::Audio)
	{
		// Duration of a frame is 1024 samples / sample rate
		if (track->GetSampleRate() == 0)
		{
			logte("LLHlsStream::ComputeOptimalPartDuration() - Audio track(%d) has invalid samplerate(0). Using default part duration.", track->GetId());
			return part_target;
		}

		auto frame_duration = static_cast<double>(track->GetAudioSamplesPerFrame()) / static_cast<double>(track->GetSampleRate());
		auto frame_duration_ms = frame_duration * 1000.0;

		// Find the closest multiple of frame_duration_ms to part_target
		auto optimal_frame_count = std::round(part_target / frame_duration_ms);
		optimal_part_target = optimal_frame_count * frame_duration_ms;

		logti("LLHlsStream::ComputeOptimalPartDuration() - Audio track(%d) SampleRate(%d) frame_duration_ms(%f) optimal_frame_count(%f) part_target(%f) optimal_part_target(%f)", track->GetId(), track->GetSampleRate(), frame_duration_ms, optimal_frame_count, part_target, optimal_part_target);
	}
	else if (track->GetMediaType() == cmn::MediaType::Video)
	{
		// Duration of a frame is 1 / frame rate
		auto frame_duration = 1.0 / track->GetFrameRate();
		auto frame_duration_ms = frame_duration * 1000.0;

		// Find the closest multiple of frame_duration_ms to part_target
		auto optimal_frame_count = std::round(part_target / frame_duration_ms);
		optimal_part_target = optimal_frame_count * frame_duration_ms;

		logti("LLHlsStream::ComputeOptimalPartDuration() - Video track(%d) FrameRate(%f) frame_duration_ms(%f) optimal_frame_count(%f) part_target(%f) optimal_part_target(%f)", track->GetId(), track->GetFrameRate(), frame_duration_ms, optimal_frame_count, part_target, optimal_part_target);
	}

	return optimal_part_target;
}

// Create and Get fMP4 packager with track info, storage and packager_config
bool LLHlsStream::AddPackager(const std::shared_ptr<const MediaTrack> &media_track, const std::shared_ptr<const MediaTrack> &data_track)
{
	if (media_track->GetCodecId() == cmn::MediaCodecId::WebVTT)
	{
		if (AddVttPackager(media_track) == false)
		{
			logte("LLHlsStream(%s/%s) - Failed to add VTT packager for track(%u)", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), media_track->GetId());
			return false;
		}

		_vtt_enabled = true;
		return true;
	}

	auto packager_config = _packager_config;

	packager_config.chunk_duration_ms = std::round(ComputeOptimalPartDuration(media_track));

	logti("LLHlsStream::AddPackager() - Track(%d) ChunkDuration(%f)", media_track->GetId(), packager_config.chunk_duration_ms);

	bmff::CencProperty cenc_property;
	{
		// The current key; a rotation replaces it on the media thread
		std::shared_lock<std::shared_mutex> lock(_cenc_lock);
		cenc_property = _cenc_property;
	}

	auto tag = ov::String::FormatString("%s/%s", GetApplicationInfo().GetVHostAppName().CStr(), GetName().CStr());

	if (cenc_property.scheme != bmff::CencProtectScheme::None && bmff::IsCencSupportedCodec(media_track->GetCodecId()) == false)
	{
		cenc_property.scheme = bmff::CencProtectScheme::None;
		// DRM is configured for this stream, but this track cannot be encrypted at all
		logtc("LLHlsStream(%s/%s) - DRM is enabled but the codec(%s) of track(%u) cannot be encrypted with CENC. The track is served without protection", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), cmn::GetCodecIdString(media_track->GetCodecId()), media_track->GetId());
	}

	// The boundary policy decides where each segment of this track ends and
	// what it is named
	auto llhls_config = GetApplication()->GetConfig().GetPublishers().GetLLHlsPublisher();
	bool server_time_based_segment_numbering = llhls_config.IsServerTimeBasedSegmentNumbering();

	bmff::SegmentBoundaryPolicy::Config policy_config;
	policy_config.segment_duration_ms = _storage_config.segment_duration_ms;
	policy_config.chunk_duration_ms = packager_config.chunk_duration_ms;
	policy_config.cue_out_cut_mode = llhls_config.GetCueOutCutMode();
	// Video cuts only at keyframes; audio can cut at any frame
	policy_config.keyframe_interval_ms = (media_track->GetMediaType() == cmn::MediaType::Video) ? media_track->GetKeyframeIntervalDurationMs() : 0.0;
	policy_config.log_context = ov::String::FormatString("LLHLS stream (%s) / track (%u)", tag.CStr(), media_track->GetId());
	policy_config.initial_segment_number = _initial_segment_number;

	std::shared_ptr<bmff::SegmentBoundaryPolicy> boundary_policy;

	auto reference_track = (GetSegmentationMode() == LLHlsSegmentationMode::Synced) ? GetReferenceTrack() : nullptr;
	if (reference_track != nullptr)
	{
		// The reference aims each segment a segment duration past its own
		// start, on its own frame cadence; the realized cuts land on its
		// keyframes and every other track follows them. Created on the first
		// track, whichever it is.
		if (_reference_boundary_policy == nullptr)
		{
			if (server_time_based_segment_numbering == true)
			{
				// Synced segmentation cuts on the reference's keyframes, so its
				// boundaries cannot be held on wall-clock slots. Two servers
				// started at different times number from their own first cut and
				// never pair again.
				logtw("(%s/%s) ServerTimeBasedSegmentNumbering is ignored in synced segmentation mode; use duration segmentation for identical numbering across servers",
					  GetApplication()->GetVHostAppName().CStr(), GetName().CStr());
			}

			auto reference_config = policy_config;
			reference_config.chunk_duration_ms = std::round(ComputeOptimalPartDuration(reference_track));
			// The cadence must be the reference's own; policy_config carries the
			// one of whichever track this call is for
			reference_config.keyframe_interval_ms = (reference_track->GetMediaType() == cmn::MediaType::Video) ? reference_track->GetKeyframeIntervalDurationMs() : 0.0;
			reference_config.log_context = ov::String::FormatString("LLHLS stream (%s) / track (%u)", tag.CStr(), reference_track->GetId());
			_reference_boundary_policy = std::make_shared<bmff::ReferenceBoundaryPolicy>(reference_config, reference_track->GetFrameRate());
		}

		if (media_track->GetId() == reference_track->GetId())
		{
			boundary_policy = _reference_boundary_policy;
		}
		else
		{
			boundary_policy = std::make_shared<bmff::SyncedBoundaryPolicy>(_reference_boundary_policy, policy_config);
		}
	}
	else
	{
		// Server-time numbering paces every segment as one wall-clock slot
		boundary_policy = std::make_shared<bmff::DurationBoundaryPolicy>(policy_config, server_time_based_segment_numbering);
	}

	{
		std::lock_guard<std::shared_mutex> lock(_boundary_policy_map_lock);
		_boundary_policy_map.emplace(media_track->GetId(), boundary_policy);
	}

	// Create Storage
	auto storage = std::make_shared<bmff::FMP4Storage>(bmff::FMp4StorageObserver::GetSharedPtr(), media_track, _storage_config, tag, boundary_policy);

	// Create fMP4 Packager
	packager_config.cenc_property = cenc_property;
	auto packager = std::make_shared<bmff::FMP4Packager>(storage, boundary_policy, media_track, data_track, packager_config);

	// Create Initialization Segment
	if (packager->CreateInitializationSegment() == false)
	{
		logtc("LLHlsStream::AddPackager() - Failed to create initialization segment");
		return false;
	}

	// milliseconds to seconds
	auto segment_count = _storage_config.max_segments;

	// segment_duration used for mark X-TARGETDURATION, and must rounded to the nearest integer number of seconds.

	// Note that in protocol version 6, the semantics of the EXT-
	// X-TARGETDURATION tag changed slightly.  In protocol version 5 and
	// earlier it indicated the maximum segment duration; in protocol
	// version 6 and later it indicates the the maximum segment duration
	// rounded to the nearest integer number of seconds.

	auto segment_duration = std::round(static_cast<double>(_storage_config.segment_duration_ms) / 1000.0);
	auto chunk_duration = static_cast<double>(packager_config.chunk_duration_ms) / 1000.0;
	auto track_id = media_track->GetId();

	auto chunklist = std::make_shared<LLHlsChunklist>(GetChunklistName(track_id),
													  GetTrack(track_id),
													  segment_count,
													  segment_duration,
													  chunk_duration,
													  GetInitializationSegmentName(track_id),
													  _preload_hint_enabled);

	// The chunklist's EXT-X-KEY is registered per content version as each version's
	// first segment appears (OnMediaChunkUpdated), so it also covers key rotations.

	{
		std::lock_guard<std::shared_mutex> storage_lock(_storage_map_lock);
		_storage_map.emplace(media_track->GetId(), storage);
	}

	{
		std::lock_guard<std::shared_mutex> packager_lock(_packager_map_lock);
		_packager_map.emplace(media_track->GetId(), packager);
	}

	{
		std::unique_lock<std::shared_mutex> lock(_chunklist_map_lock);
		_chunklist_map.emplace(track_id, chunklist);
	}

	{
		std::lock_guard<std::shared_mutex> lock(_initial_track_versions_lock);
		_initial_track_versions[track_id] = media_track->GetVersion();
	}

	return true;
}

bool LLHlsStream::AddVttPackager(const std::shared_ptr<const MediaTrack> &track)
{
	if (track->GetMediaType() != cmn::MediaType::Subtitle || track->GetCodecId() != cmn::MediaCodecId::WebVTT)
	{
		logte("Track is not WebVTT. id: %d, media_type: %s, codec_id: %s", track->GetId(), cmn::GetMediaTypeString(track->GetMediaType()), cmn::GetCodecIdString(track->GetCodecId()));
		return false;
	}

	// packager
	auto packager = std::make_shared<webvtt::Packager>(track);
	{
		std::lock_guard<std::shared_mutex> lock(_vtt_packagers_lock);
		_vtt_packagers[track->GetId()] = packager;
	}

	// storage
	{
		// The VTT packager also functions as storage.
		std::lock_guard<std::shared_mutex> storage_lock(_storage_map_lock);
		_storage_map.emplace(track->GetId(), packager);
	}

	// Chunklist
	auto segment_duration = std::round(static_cast<double>(_storage_config.segment_duration_ms) / 1000.0);
	auto chunk_duration = static_cast<double>(_packager_config.chunk_duration_ms) / 1000.0;
	auto refer_track = GetTrack(_reference_track_id);
	if (refer_track != nullptr)
	{
		chunk_duration = std::round(ComputeOptimalPartDuration(refer_track)) / 1000.0;
	}

	auto chunklist = std::make_shared<LLHlsChunklist>(GetChunklistName(track->GetId()),
													  track,
													  _storage_config.max_segments,
													  segment_duration,
													  chunk_duration,
													  "", // No initialization segment for VTT
													  _preload_hint_enabled);

	{
		std::unique_lock<std::shared_mutex> lock(_chunklist_map_lock);
		_chunklist_map.emplace(track->GetId(), chunklist);
	}

	return true;
}

std::shared_ptr<webvtt::Packager> LLHlsStream::GetVttPackager(const int32_t &track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_vtt_packagers_lock);
	auto it = _vtt_packagers.find(track_id);
	if (it == _vtt_packagers.end())
	{
		logtw("Could not find WebVTT packager for track_id = %d", track_id);
		return nullptr;
	}

	return it->second;
}

bool LLHlsStream::MakeVttSegment(const std::shared_ptr<webvtt::Packager> &vtt_packager, const int32_t &vtt_track_id, const int32_t &reference_track_id, const int64_t &segment_number, const std::shared_ptr<base::modules::Segment> &segment)
{
	auto start_timestamp_ms = (static_cast<double>(segment->GetStartTimestamp()) / GetTrack(reference_track_id)->GetTimeBase().GetTimescale()) * 1000.0;
	if (vtt_packager->MakeSegment(segment_number, start_timestamp_ms, segment->GetDurationMs()) == false)
	{
		logte("Failed to make segment for VTT track_id = %d, segment_number = %" PRId64, vtt_track_id, segment_number);
		return false;
	}

	if (segment->HasMarker() == true)
	{
		auto vtt_segment = vtt_packager->GetSegment(segment_number);
		if (vtt_segment != nullptr)
		{
			vtt_segment->SetMarkers(segment->GetMarkers());
		}
	}

	return true;
}

std::map<int32_t, std::shared_ptr<webvtt::Packager>> LLHlsStream::GetVttPackagers() const
{
	std::shared_lock<std::shared_mutex> lock(_vtt_packagers_lock);
	return _vtt_packagers;
}

// Get storage with the track id
std::shared_ptr<base::modules::SegmentStorage> LLHlsStream::GetStorage(const int32_t &track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_storage_map_lock);
	auto it = _storage_map.find(track_id);
	if (it == _storage_map.end())
	{
		return nullptr;
	}

	return it->second;
}

std::shared_ptr<bmff::FMP4Storage> LLHlsStream::GetFmp4Storage(const int32_t &track_id) const
{
	return std::dynamic_pointer_cast<bmff::FMP4Storage>(GetStorage(track_id));
}

// Get fMP4 packager with the track id
std::shared_ptr<bmff::SegmentBoundaryPolicy> LLHlsStream::GetBoundaryPolicy(const int32_t &track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_boundary_policy_map_lock);
	auto it = _boundary_policy_map.find(track_id);
	if (it == _boundary_policy_map.end())
	{
		return nullptr;
	}

	return it->second;
}

void LLHlsStream::RegisterCencPropertyForVersion(const int32_t &track_id, const std::shared_ptr<LLHlsChunklist> &playlist, const std::shared_ptr<bmff::FMP4Packager> &packager, uint32_t content_version)
{
	// The packager recorded the key when the version's initialization section was
	// created, so this holds even when a rotation and a track change land close
	// together. A version produced in the clear is registered with a scheme of None,
	// from which the chunklist ends the scope of the preceding key
	auto registered_it = _last_registered_cenc_version.find(track_id);
	if (registered_it != _last_registered_cenc_version.end() && registered_it->second >= content_version)
	{
		return;
	}

	auto version_cenc_property = packager->GetCencPropertyForVersion(content_version);
	if (version_cenc_property.has_value() == false)
	{
		logte("LLHlsStream(%s/%s) - No CENC key recorded for track(%d) content version %u; its segments would be advertised with the previous key", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), track_id, content_version);
		return;
	}

	playlist->EnableCenc(content_version, version_cenc_property.value());
	_last_registered_cenc_version[track_id] = content_version;
}

std::shared_ptr<bmff::FMP4Packager> LLHlsStream::GetPackager(const int32_t &track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_packager_map_lock);
	auto it = _packager_map.find(track_id);
	if (it == _packager_map.end())
	{
		return nullptr;
	}

	return it->second;
}

std::shared_ptr<LLHlsChunklist> LLHlsStream::GetChunklistWriter(const int32_t &track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_chunklist_map_lock);
	auto it = _chunklist_map.find(track_id);
	if (it == _chunklist_map.end())
	{
		return nullptr;
	}

	return it->second;
}

ov::String LLHlsStream::GetChunklistName(const int32_t &track_id) const
{
	// chunklist_<track id>_<media type>_<stream key>_llhls.m3u8
	return ov::String::FormatString("chunklist_%d_%s_%s_llhls.m3u8",
									track_id,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr());
}

ov::String LLHlsStream::GetInitializationSegmentName(const int32_t &track_id) const
{
	// init_<track id>_<media type>_<random str>_llhls.m4s
	return ov::String::FormatString("init_%d_%s_%s_llhls.m4s",
									track_id,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr());
}

ov::String LLHlsStream::GetInitializationSegmentName(const int32_t &track_id, uint32_t track_version) const
{
	// init_<track id>_<media type>_<random str>_v<track version>_llhls.m4s
	return ov::String::FormatString("init_%d_%s_%s_v%u_llhls.m4s",
									track_id,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr(),
									track_version);
}

ov::String LLHlsStream::GetMapUriForTrackVersion(const int32_t &track_id, uint32_t track_version) const
{
	{
		std::shared_lock<std::shared_mutex> lock(_initial_track_versions_lock);
		auto it = _initial_track_versions.find(track_id);
		if (it == _initial_track_versions.end())
		{
			// No fMP4 packager for this track (e.g. WebVTT), no map
			return "";
		}

		if (it->second == track_version)
		{
			return GetInitializationSegmentName(track_id);
		}
	}

	return GetInitializationSegmentName(track_id, track_version);
}

ov::String LLHlsStream::GetCodecsParameterUnion(const std::shared_ptr<const MediaTrack> &track, bool include_unlisted) const
{
	auto chunklist = GetChunklistWriter(track->GetId());
	if (chunklist != nullptr)
	{
		auto codecs_union = include_unlisted ? chunklist->GetAllCodecsUnion() : chunklist->GetListedCodecsUnion();
		if (codecs_union.IsEmpty() == false)
		{
			return codecs_union;
		}
	}

	return track->GetCodecsParameter();
}

ov::String LLHlsStream::GetSegmentName(const int32_t &track_id, const int64_t &segment_number) const
{
	ov::String ext;
	if (GetTrack(track_id)->GetMediaType() == cmn::MediaType::Subtitle)
	{
		ext = "vtt";
	}
	else
	{
		ext = "m4s";
	}

	// seg_<track id>_<segment number>_<media type>_<random str>_llhls.m4s
	return ov::String::FormatString("seg_%d_%" PRId64 "_%s_%s_llhls.%s",
									track_id,
									segment_number,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr(),
									ext.CStr());
}

ov::String LLHlsStream::GetPartialSegmentName(const int32_t &track_id, const int64_t &segment_number, const int64_t &partial_number) const
{
	ov::String ext;
	if (GetTrack(track_id)->GetMediaType() == cmn::MediaType::Subtitle)
	{
		ext = "vtt";
	}
	else
	{
		ext = "m4s";
	}

	// part_<track id>_<segment number>_<partial number>_<media type>_<random str>_llhls.m4s
	return ov::String::FormatString("part_%d_%" PRId64 "_%" PRId64 "_%s_%s_llhls.%s",
									track_id,
									segment_number,
									partial_number,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr(),
									ext.CStr());
}

ov::String LLHlsStream::GetNextPartialSegmentName(const int32_t &track_id, const int64_t &segment_number, const int64_t &partial_number, bool last_chunk) const
{
	ov::String ext;
	if (GetTrack(track_id)->GetMediaType() == cmn::MediaType::Subtitle)
	{
		ext = "vtt";
	}
	else
	{
		ext = "m4s";
	}

	auto next_segment_number = 0;
	auto next_partial_number = 0;

	if (last_chunk == true)
	{
		next_segment_number = segment_number + 1;
		next_partial_number = 0;
	}
	else
	{
		next_segment_number = segment_number;
		next_partial_number = partial_number + 1;
	}

	// part_<track id>_<segment number>_<partial number>_<media type>_<random str>_llhls.m4s
	return ov::String::FormatString("part_%d_%d_%d_%s_%s_llhls.%s",
									track_id,
									next_segment_number,
									next_partial_number,
									ov::String(cmn::GetMediaTypeString(GetTrack(track_id)->GetMediaType())).LowerCaseString().CStr(),
									_stream_key.CStr(),
									ext.CStr());
}

void LLHlsStream::OnFMp4StorageInitialized(const int32_t &track_id)
{
	// Not to do anything
}

bool LLHlsStream::IsReadyToPlay() const
{
	return _playlist_ready;
}

bool LLHlsStream::CheckPlaylistReady()
{
	// lock
	std::lock_guard<std::shared_mutex> lock(_playlist_ready_lock);
	if (_playlist_ready == true)
	{
		return true;
	}

	std::shared_lock<std::shared_mutex> storage_lock(_storage_map_lock);

	for (const auto &[track_id, storage] : _storage_map)
	{
		// At least one segment must be created.
		if (storage->GetSegmentCount() <= 1)
		{
			return false;
		}

		_max_chunk_duration_ms = std::max(_max_chunk_duration_ms, storage->GetMaxPartialDurationMs());
		_min_chunk_duration_ms = std::min(_min_chunk_duration_ms, storage->GetMinPartialDurationMs());
	}

	storage_lock.unlock();

	// Copy to avoid taking _chunklist_map_lock again in DumpInitSegment()
	std::shared_lock<std::shared_mutex> chunklist_lock(_chunklist_map_lock);
	auto chunklist_map = _chunklist_map;
	chunklist_lock.unlock();

	double min_part_hold_back = (static_cast<double>(_max_chunk_duration_ms) / 1000.0f) * 3.0f;
	double final_part_hold_back = std::max(min_part_hold_back, _configured_part_hold_back);
	for (const auto &[track_id, chunklist] : chunklist_map)
	{
		chunklist->SetPartHoldBack(final_part_hold_back);

		DumpInitSegmentOfAllItems(chunklist->GetTrack()->GetId());
	}

	logti("LLHlsStream(%s/%s) - Ready to play : Part Hold Back = %f", GetApplication()->GetVHostAppName().CStr(), GetName().CStr(), final_part_hold_back);

	_playlist_ready = true;

	auto stream_metrics = StreamMetrics(*std::static_pointer_cast<info::Stream>(pub::Stream::GetSharedPtr()));
	MonitorInstance->SendStreamAlertMessage(mon::alrt::Message::Code::EGRESS_LLHLS_READY, stream_metrics);

	// Dump master playlist if configured
	DumpMasterPlaylistsOfAllItems();

	return true;
}

void LLHlsStream::OnMediaSegmentCreated(const int32_t &track_id, const uint32_t &segment_number)
{
#ifdef OME_LATENCY_PROBE
	SegCreateLog('S', GetName().CStr(), track_id, segment_number, -1);
#endif	// OME_LATENCY_PROBE

	// Check whether at least one segment of every track has been created.
	CheckPlaylistReady();

	auto playlist = GetChunklistWriter(track_id);
	if (playlist == nullptr)
	{
		logte("Playlist is not found : track_id = %d", track_id);
		return;
	}

	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logte("Storage is not found : stream = %s, track_id = %d", GetName().CStr(), track_id);
		return;
	}

	auto segment = storage->GetSegment(segment_number);
	if (segment == nullptr)
	{
		logte("Segment is not found : stream = %s, track_id = %d, segment_number = %u", GetName().CStr(), track_id, segment_number);
		return;
	}

	// Empty segment
	auto segment_info = LLHlsChunklist::SegmentInfo(segment->GetNumber(), GetSegmentName(track_id, segment->GetNumber()));

	playlist->CreateSegmentInfo(segment_info);

	if (IsVttEnabled() && track_id == _reference_track_id)
	{
		// If this is a VTT reference track, we need to create a chunklist for vtt chunklists as well
		for (const auto &it : _vtt_packagers)
		{
			auto vtt_track_id = it.first;
			auto segment_info = LLHlsChunklist::SegmentInfo(segment->GetNumber(), GetSegmentName(vtt_track_id, segment->GetNumber()));
			auto vtt_playlist = GetChunklistWriter(vtt_track_id);
			if (vtt_playlist == nullptr)
			{
				logte("VTT Playlist is not found : track_id = %d", vtt_track_id);
				continue;
			}

			vtt_playlist->CreateSegmentInfo(segment_info);				
		}
	}

	logtt("Media segment updated : track_id = %d, segment_number = %d", track_id, segment_number);
}

void LLHlsStream::OnMediaChunkUpdated(const int32_t &track_id, const uint32_t &segment_number, const uint32_t &chunk_number, bool last_chunk)
{
#ifdef OME_LATENCY_PROBE
	SegCreateLog('C', GetName().CStr(), track_id, segment_number, chunk_number);
#endif	// OME_LATENCY_PROBE

	auto playlist = GetChunklistWriter(track_id);
	if (playlist == nullptr)
	{
		logte("Playlist is not found : track_id = %d", track_id);
		return;
	}

	auto storage = GetStorage(track_id);
	if (storage == nullptr)
	{
		logte("Storage is not found : stream = %s, track_id = %d", GetName().CStr(), track_id);
		return;
	}

	auto partial_segment = storage->GetPartialSegment(segment_number, chunk_number);
	if (partial_segment == nullptr)
	{
		logte("Chunk is not found : stream = %s, track_id = %d, segment_number = %u, chunk_number = %u", GetName().CStr(), track_id, segment_number, chunk_number);
		return;
	}

	// Milliseconds to seconds
	auto chunk_duration = static_cast<double>(partial_segment->GetDurationMs()) / static_cast<double>(1000.0);

	// Human readable timestamp
	if (_first_chunk == true)
	{
		_first_chunk = false;

		auto first_chunk_timestamp_ms = (static_cast<double>(partial_segment->GetStartTimestamp()) / GetTrack(track_id)->GetTimeBase().GetTimescale()) * 1000.0;

		// The published time pairs with the first packet received; the first chunk
		// starts later when the start alignment dropped the packets before a keyframe
		auto anchor_timestamp_ms = _first_packet_timestamp_ms.value_or(first_chunk_timestamp_ms);

		_wallclock_offset_ms = std::chrono::duration_cast<std::chrono::milliseconds>(GetInputStreamPublishedTime().time_since_epoch()).count() - anchor_timestamp_ms;

		for (const auto &[track_id, chunklist] : _chunklist_map)
		{
			chunklist->SetWallclockOffset(_wallclock_offset_ms);
		}
	}

	auto start_timestamp = (static_cast<double>(partial_segment->GetStartTimestamp()) / GetTrack(track_id)->GetTimeBase().GetTimescale()) * 1000.0;
	start_timestamp += _wallclock_offset_ms;

	auto partial_info = LLHlsChunklist::SegmentInfo(partial_segment->GetNumber(), start_timestamp, chunk_duration, partial_segment->GetDataLength(),
												  GetPartialSegmentName(track_id, segment_number, partial_segment->GetNumber()),
												  GetNextPartialSegmentName(track_id, segment_number, partial_segment->GetNumber(), last_chunk),
												  partial_segment->IsIndependent(), last_chunk);

	// Set markers to chunk_info
	auto segment = storage->GetSegment(segment_number);
	if (segment != nullptr)
	{
		if (segment->HasMarker() == true)
		{
			logtd("Media chunk has markers : track_id = %d, segment_number = %d, chunk_number = %d", track_id, segment_number, chunk_number);
			for (const auto &marker : segment->GetMarkers())
			{
				logtd("Marker : timestamp = %" PRId64 ", tag = %s", marker->GetTimestamp(), marker->GetTag().CStr());
			}
			partial_info.SetMarkers(segment->GetMarkers());
		}

		// The configuration the segment was packaged against; the chunklist derives
		// discontinuities, map switches, and its codecs description from it
		partial_info.SetTrackVersion(segment->GetTrackVersion());
		partial_info.SetMapUri(GetMapUriForTrackVersion(track_id, segment->GetTrackVersion()));
		partial_info.SetCodecsParameter(segment->GetCodecsParameter());

		// A boundary cut propagated from another track flags the segment even though
		// this track's own configuration did not change
		if (segment->IsDiscontinuityPoint() == true)
		{
			partial_info.SetDiscontinuity();
		}

		// Advertise the EXT-X-KEY of the key this version was actually encrypted with
		auto packager = GetPackager(track_id);
		if (packager != nullptr)
		{
			RegisterCencPropertyForVersion(track_id, playlist, packager, segment->GetTrackVersion());
		}
	}

	// Drive auto key rotation off the media timeline, then top up the key of the next period
	// so that a rotation always has one ready. This runs before the completion is published:
	// the next segment is already pre-created and empty, so a pending rotation is applied to
	// it here and its initialization section exists by the time the next partial is hinted
	if (last_chunk == true)
	{
		auto media_time_ms = static_cast<int64_t>((static_cast<double>(partial_segment->GetStartTimestamp()) / GetTrack(track_id)->GetTimeBase().GetTimescale()) * 1000.0);
		CheckAutoKeyRotation(media_time_ms);
		PrefetchNextKeyIfNeeded(media_time_ms);

		auto packager = GetPackager(track_id);
		if (packager != nullptr && segment != nullptr)
		{
			// The version the hinted partial will be packaged against. A rotation applied
			// here opens a new one, whose key is registered now so the update that hints
			// its map also advertises its key and a client can fetch the license ahead.
			// A rotation that could not open a version leaves the hint on this segment's
			auto upcoming_version = segment->GetTrackVersion();
			if (packager->TryApplyPendingKeyRotationAtSegmentStart() == true)
			{
				upcoming_version = packager->GetCurrentContentVersion();
				RegisterCencPropertyForVersion(track_id, playlist, packager, upcoming_version);
			}

			partial_info.SetUpcomingMapUri(GetMapUriForTrackVersion(track_id, upcoming_version));
			partial_info.SetUpcomingTrackVersion(upcoming_version);
		}
	}

	// A segment's first chunk can bring a codec into the listing; the cached
	// master playlists do not advertise it yet
	auto codecs_union_before = (chunk_number == 0) ? playlist->GetListedCodecsUnion() : ov::String();

	playlist->AppendPartialSegmentInfo(segment_number, partial_info);
	const bool bitrate_refresh_pending = playlist->ConsumeBitrateRefreshPending();

	if (chunk_number == 0 && playlist->GetListedCodecsUnion() != codecs_union_before)
	{
		std::unique_lock<std::mutex> guard(_master_playlists_lock);
		_master_playlists.clear();
	}
	else if (last_chunk == true || bitrate_refresh_pending == true)
	{
		RefreshMasterPlaylistsTrackBitrates(track_id, playlist);
	}

	logtt("Media chunk updated : track_id = %u, segment_number = %u, chunk_number = %d, start_timestamp = %" PRId64 ", chunk_duration = %f", track_id, segment_number, chunk_number, partial_segment->GetStartTimestamp(), chunk_duration);

	// Make Subtitle
	if (IsVttEnabled() && track_id == _reference_track_id)
	{
		// If this is a VTT reference track, we need to create a chunklist for vtt chunklists as well
		std::shared_lock<std::shared_mutex> vtt_packagers_lock(_vtt_packagers_lock);
		auto vtt_packagers = _vtt_packagers; // Copy to avoid deadlock
		vtt_packagers_lock.unlock();
		for (const auto &it : vtt_packagers)
		{
			auto vtt_track_id = it.first;

			// Make Subtitle chunk
			auto vtt_packager = GetVttPackager(vtt_track_id);
			if (vtt_packager == nullptr)
			{
				logte("Could not find WebVTT packager for track_id = %d", vtt_track_id);
				continue;
			}
			
			auto vtt_chunk_start_timestamp = (static_cast<double>(partial_segment->GetStartTimestamp()) / GetTrack(track_id)->GetTimeBase().GetTimescale()) * 1000.0;
			if (vtt_packager->MakePartialSegment(segment_number, chunk_number, vtt_chunk_start_timestamp, partial_segment->GetDurationMs()) == false)
			{
				logte("Failed to make partial segment for VTT track_id = %d, segment_number = %d, chunk_number = %d", vtt_track_id, segment_number, chunk_number);
				continue;
			}

			if (last_chunk == true && MakeVttSegment(vtt_packager, vtt_track_id, track_id, segment_number, segment) == false)
			{
				continue;
			}
			
			// Update chunklist
			OnMediaChunkUpdated(vtt_track_id, segment_number, chunk_number, last_chunk);
		}
	}

	// Notify
	NotifyPlaylistUpdated(track_id, segment_number, chunk_number);

	if (last_chunk == true)
	{
		DumpSegmentOfAllItems(track_id, segment_number);
	}
}

void LLHlsStream::OnMediaSegmentDeleted(const int32_t &track_id, const uint32_t &segment_number)
{
	auto playlist = GetChunklistWriter(track_id);
	if (playlist == nullptr)
	{
		logte("Playlist is not found : track_id = %d", track_id);
		return;
	}

	if (IsVttEnabled() && track_id == _reference_track_id)
	{
		// Subtitle segments stay servable as long as the reference track's segments
		std::optional<uint32_t> vtt_segment_number_to_delete;
		_vtt_retained_segment_numbers.push_back(segment_number);
		if (_vtt_retained_segment_numbers.size() > bmff::FMP4Storage::kSegmentRetentionCount)
		{
			vtt_segment_number_to_delete = _vtt_retained_segment_numbers.front();
			_vtt_retained_segment_numbers.pop_front();
		}

		std::shared_lock<std::shared_mutex> vtt_packagers_lock(_vtt_packagers_lock);
		// If this is a VTT reference track, we need to delete a chunklist for vtt chunklists as well
		for (const auto &it : _vtt_packagers)
		{
			auto vtt_track_id = it.first;
			auto vtt_packager = it.second;
			auto vtt_playlist = GetChunklistWriter(vtt_track_id);
			if (vtt_playlist == nullptr)
			{
				logte("VTT Playlist is not found : track_id = %d", vtt_track_id);
				continue;
			}

			vtt_playlist->RemoveSegmentInfo(segment_number);
			if (vtt_segment_number_to_delete.has_value() == true)
			{
				vtt_packager->DeleteSegment(vtt_segment_number_to_delete.value());
			}
		}
	}

	auto codecs_union_before = playlist->GetListedCodecsUnion();

	playlist->RemoveSegmentInfo(segment_number);

	// The cached master playlists still advertise codecs that just left the listing
	if (playlist->GetListedCodecsUnion() != codecs_union_before)
	{
		std::unique_lock<std::mutex> guard(_master_playlists_lock);
		_master_playlists.clear();
	}
	else
	{
		// Defer lowering master BANDWIDTH until OnMediaChunkUpdated() or
		// OnMediaSegmentCompleted() updates the chunklist and its caches.
		playlist->MarkBitrateRefreshPending();
	}

	logtt("Media segment deleted : track_id = %d, segment_number = %d", track_id, segment_number);
}

void LLHlsStream::OnMediaSegmentCompleted(const int32_t &track_id, const uint32_t &segment_number)
{
	auto playlist = GetChunklistWriter(track_id);
	if (playlist == nullptr)
	{
		logte("Playlist is not found : track_id = %d", track_id);
		return;
	}

	// The map the upcoming partial will be packaged against; at a track change
	// boundary it differs from the completed segment's map and is hinted as TYPE=MAP
	ov::String next_partial_map_uri;
	std::optional<uint32_t> next_partial_track_version;
	auto fmp4_storage = GetFmp4Storage(track_id);
	if (fmp4_storage != nullptr)
	{
		auto last_segment = fmp4_storage->GetLastSegment();
		if (last_segment != nullptr)
		{
			next_partial_track_version = last_segment->GetTrackVersion();
			next_partial_map_uri = GetMapUriForTrackVersion(track_id, next_partial_track_version.value());
		}
	}

	// The markers settled on the completed segment; a segment that closed on
	// what was already stored never passed them through a chunk update
	std::vector<std::shared_ptr<Marker>> markers;
	std::shared_ptr<base::modules::Segment> completed_segment;
	auto storage = GetStorage(track_id);
	if (storage != nullptr)
	{
		completed_segment = storage->GetSegment(segment_number);
		if (completed_segment != nullptr && completed_segment->HasMarker() == true)
		{
			markers = completed_segment->GetMarkers();
		}
	}

	// A subtitle chunklist gets no map here; a configuration change of the VTT
	// reference track is not supported yet
	playlist->CompleteSegmentInfo(segment_number, GetNextPartialSegmentName(track_id, segment_number, 0, true), next_partial_map_uri, next_partial_track_version, markers);
	playlist->ConsumeBitrateRefreshPending();
	RefreshMasterPlaylistsTrackBitrates(track_id, playlist);

	// The subtitle segments mirror the reference's: a completion without a last
	// chunk closes them here, as the last chunk would have
	if (completed_segment != nullptr && IsVttEnabled() == true && track_id == _reference_track_id)
	{
		for (const auto &[vtt_track_id, vtt_packager] : GetVttPackagers())
		{
			if (MakeVttSegment(vtt_packager, vtt_track_id, track_id, segment_number, completed_segment) == true)
			{
				OnMediaSegmentCompleted(vtt_track_id, segment_number);
			}
		}
	}

	int64_t last_msn = -1, last_psn = -1;
	playlist->GetLastSequenceNumber(last_msn, last_psn);
	NotifyPlaylistUpdated(track_id, last_msn, last_psn);

	DumpSegmentOfAllItems(track_id, segment_number);

	logtt("Media segment completed : track_id = %d, segment_number = %d", track_id, segment_number);
}

void LLHlsStream::NotifyPlaylistUpdated(const int32_t &track_id, const int64_t &msn, const int64_t &part)
{
	// Make std::any for broadcast
	// I think make_shared is better than copy sizeof(PlaylistUpdatedEvent) to all sessions
	auto event = std::make_shared<PlaylistUpdatedEvent>(track_id, msn, part);
	auto notification = std::make_any<std::shared_ptr<PlaylistUpdatedEvent>>(event);
	BroadcastPacket(notification);
}

int64_t LLHlsStream::GetMinimumLastSegmentNumber() const
{
	// lock storage map
	std::shared_lock<std::shared_mutex> storage_lock(_storage_map_lock);
	int64_t min_segment_number = std::numeric_limits<int64_t>::max();
	for (const auto &it : _storage_map)
	{
		auto storage = it.second;
		if (storage == nullptr)
		{
			continue;
		}

		auto segment_number = storage->GetLastSegmentNumber();
		if (segment_number < min_segment_number)
		{
			min_segment_number = segment_number;
		}
	}

	return min_segment_number;
}

std::tuple<bool, ov::String> LLHlsStream::StartDump(const std::shared_ptr<info::Dump> &info)
{
	// Same order as CheckPlaylistReady(): _playlist_ready_lock, then _dumps_lock
	std::shared_lock<std::shared_mutex> lock_playlist_ready(_playlist_ready_lock);
	std::lock_guard<std::shared_mutex> lock(_dumps_lock);

	for (const auto &it : _dumps)
	{
		// Check duplicate ID
		if (it.second->GetId() == info->GetId())
		{
			return {false, "Duplicate ID"};
		}

		// Check duplicate infoFile
		if ((it.second->GetInfoFileUrl().IsEmpty() == false) && it.second->GetInfoFileUrl() == info->GetInfoFileUrl())
		{
			return {false, "Duplicate info file"};
		}
	}

	auto dump_info = std::make_shared<mdl::Dump>(info);
	dump_info->SetEnabled(true);

	auto clear_dump_bitrate_state = [&]() {
		std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
		_dump_bitrate_states.erase(dump_info->GetId());
	};
	clear_dump_bitrate_state();

	if (IsReadyToPlay() == false)
	{
		// If the playlist is not ready, add it to the queue and wait for the playlist to be ready.
		// It will work when the playlist is ready (CheckPlaylistReady()).
		_dumps.emplace(dump_info->GetId(), dump_info);
		return {true, ""};
	}
	lock_playlist_ready.unlock();

	// Dump Init Segment for all tracks
	std::shared_lock<std::shared_mutex> storage_lock(_storage_map_lock);
	auto storage_map = _storage_map;
	storage_lock.unlock();

	// Find minimum segment number
	int64_t min_segment_number = GetMinimumLastSegmentNumber();

	logti("Start dump requested: stream_name = %s, dump_id = %s, min_segment_number = %" PRId64, GetName().CStr(), dump_info->GetId().CStr(), min_segment_number);

	for (const auto &it : storage_map)
	{
		auto track_id = it.first;
		if (DumpInitSegment(dump_info, track_id) == false)
		{
			clear_dump_bitrate_state();
			StopToSaveOldSegmentsInfo();
			return {false, "Could not dump init segment"};
		}

		auto storage = it.second;
		if (storage == nullptr)
		{
			continue;
		}

		auto last_segment = storage->GetLastSegment();
		if (last_segment == nullptr)
		{
			continue;
		}

		// Dump from min_segment_number to the last completed segment; the one in progress is
		// dumped by DumpSegmentOfAllItems when it completes
		auto last_segment_number = last_segment->GetNumber() - (last_segment->IsCompleted() ? 0 : 1);
		for (int64_t segment_number = min_segment_number; segment_number <= last_segment_number; segment_number++)
		{
			if (DumpSegment(dump_info, track_id, segment_number) == false)
			{
				clear_dump_bitrate_state();
				StopToSaveOldSegmentsInfo();
				return {false, "Could not dump segment"};
			}

			logti("Dump base segment : stream_name = %s, dump_id = %s, track_id = %d, segment_number = %" PRId64 ", min_segment_number = %" PRId64 ", last_segment_number = %" PRId64 , GetName().CStr(), dump_info->GetId().CStr(), track_id, segment_number, min_segment_number, last_segment_number);
		}
	}

	// Dump Master Playlist
	if (DumpMasterPlaylist(dump_info) == false)
	{
		clear_dump_bitrate_state();
		StopToSaveOldSegmentsInfo();
		return {false, "Could not dump master playlist"};
	}

	_dumps.emplace(dump_info->GetId(), dump_info);

	return {true, ""};
}

std::tuple<bool, ov::String> LLHlsStream::StopDump(const std::shared_ptr<info::Dump> &dump_info)
{
	std::unique_lock<std::shared_mutex> lock(_dumps_lock);

	if (dump_info->GetId().IsEmpty() == false)
	{
		auto it = _dumps.find(dump_info->GetId());
		if (it == _dumps.end())
		{
			return {false, "Could not find dump info"};
		}
		auto dump_item = it->second;
		if (dump_item->IsEnabled())
		{
			DumpMasterPlaylist(dump_item);
		}
		dump_item->SetEnabled(false);
		dump_item->CompleteDump();
		{
			std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
			_dump_bitrate_states.erase(dump_info->GetId());
		}
	}
	// All stop
	else
	{
		for (const auto &it : _dumps)
		{
			auto dump_item = it.second;
			if (dump_item->IsEnabled())
			{
				DumpMasterPlaylist(dump_item);
			}
			dump_item->SetEnabled(false);
			dump_item->CompleteDump();
		}
		{
			std::lock_guard<std::mutex> br_lock(_dump_bitrates_lock);
			_dump_bitrate_states.clear();
		}
	}

	StopToSaveOldSegmentsInfo();

	lock.unlock();

	if (IsConcluded())
	{
		RefreshConcludedMasterPlaylists();
	}

	return {true, ""};
}

// It must be called in the lock of _dumps_lock
bool LLHlsStream::StopToSaveOldSegmentsInfo()
{
	// check if all dumps are disabled
	bool all_disabled = true;
	for (const auto &it : _dumps)
	{
		auto dump_item = it.second;
		if (dump_item->IsEnabled())
		{
			all_disabled = false;
			break;
		}
	}

	if (all_disabled == true)
	{
		// stop to keep old segments in _chunklist_map
		// shared lock
		std::shared_lock<std::shared_mutex> chunk_lock(_chunklist_map_lock);
		for (const auto &it : _chunklist_map)
		{
			auto chunklist = it.second;
			chunklist->SaveOldSegmentInfo(false);
		}
	}

	return true;
}

// Get dump info
std::shared_ptr<const mdl::Dump> LLHlsStream::GetDumpInfo(const ov::String &dump_id)
{
	std::shared_lock<std::shared_mutex> lock(_dumps_lock);
	auto it = _dumps.find(dump_id);
	if (it == _dumps.end())
	{
		return nullptr;
	}
	return it->second;
}

// Get dumps
std::vector<std::shared_ptr<const mdl::Dump>> LLHlsStream::GetDumpInfoList()
{
	std::vector<std::shared_ptr<const mdl::Dump>> dump_list;
	std::shared_lock<std::shared_mutex> lock(_dumps_lock);
	for (const auto &it : _dumps)
	{
		dump_list.push_back(it.second);
	}
	return dump_list;
}

bool LLHlsStream::IsVttEnabled() const
{
	return _vtt_enabled;
}