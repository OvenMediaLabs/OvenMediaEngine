//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================

#include "hls_application.h"

#include <algorithm>
#include <limits>

#include "hls_stream.h"
#include "hls_private.h"

std::shared_ptr<HlsApplication> HlsApplication::Create(const std::shared_ptr<pub::Publisher> &publisher, const info::Application &application_info)
{
	auto application = std::make_shared<HlsApplication>(publisher, application_info);
	application->Start();
	return application;
}

HlsApplication::HlsApplication(const std::shared_ptr<pub::Publisher> &publisher, const info::Application &application_info)
	: Application(publisher, application_info)
{
	auto ts_config = application_info.GetConfig().GetPublishers().GetHlsPublisher();
	bool is_parsed;
	const auto &cross_domains = ts_config.GetCrossDomains(&is_parsed);

	if (is_parsed)
	{
		_cors_manager.SetCrossDomains(application_info.GetVHostAppName(), cross_domains);
	}

	_origin_mode = true;
}

HlsApplication::~HlsApplication()
{
	Stop();
	logtt("HlsApplication(%d) has been terminated finally", GetId());
}

bool HlsApplication::Start()
{
	return Application::Start();
}

bool HlsApplication::Stop()
{
	return Application::Stop();
}

std::shared_ptr<pub::Stream> HlsApplication::CreateStream(const std::shared_ptr<info::Stream> &info, uint32_t worker_count)
{
	logtt("Created stream : %s/%u", info->GetName().CStr(), info->GetId());

	return HlsStream::Create(GetSharedPtrAs<pub::Application>(), *info, worker_count);
}

bool HlsApplication::DeleteStream(const std::shared_ptr<info::Stream> &info)
{
	logtt("HlsApplication::DeleteStream : %s/%u", info->GetName().CStr(), info->GetId());

	auto stream = std::static_pointer_cast<HlsStream>(GetStream(info->GetId()));
	if (stream == nullptr)
	{
		logte("HlsApplication::Delete stream failed. Cannot find stream (%s)", info->GetName().CStr());
		return false;
	}

	logtt("HlsApplication %s/%s stream has been deleted", GetVHostAppName().CStr(), stream->GetName().CStr());

	return true;
}

int64_t HlsApplication::ReserveInitialSegmentNumber(const ov::String &stream_name, int64_t candidate_number)
{
	std::string key(stream_name.CStr());
	std::lock_guard<std::mutex> lock(_stream_sequence_lock);

	auto it = _stream_sequence_floors.find(key);
	if (it != _stream_sequence_floors.end())
	{
		int64_t chosen = std::max(candidate_number, it->second.next_min_segment_number);
		it->second.next_min_segment_number = (chosen < std::numeric_limits<int64_t>::max()) ? (chosen + 1) : chosen;
		_stream_sequence_lru.splice(_stream_sequence_lru.end(), _stream_sequence_lru, it->second.lru_it);
		return chosen;
	}

	if (_stream_sequence_floors.size() >= kMaxTrackedStreamSequences)
	{
		_stream_sequence_floors.erase(_stream_sequence_lru.front());
		_stream_sequence_lru.pop_front();
	}

	_stream_sequence_lru.push_back(key);
	auto lru_it = std::prev(_stream_sequence_lru.end());
	int64_t next_floor = (candidate_number < std::numeric_limits<int64_t>::max()) ? (candidate_number + 1) : candidate_number;
	_stream_sequence_floors.emplace(std::move(key), StreamSequenceEntry{next_floor, lru_it});
	return candidate_number;
}

void HlsApplication::RecordPublishedSegmentNumber(const ov::String &stream_name, int64_t segment_number)
{
	if (segment_number < 0)
	{
		return;
	}

	std::string key(stream_name.CStr());
	int64_t next_floor = (segment_number < std::numeric_limits<int64_t>::max()) ? (segment_number + 1) : segment_number;
	std::lock_guard<std::mutex> lock(_stream_sequence_lock);

	auto it = _stream_sequence_floors.find(key);
	if (it != _stream_sequence_floors.end())
	{
		it->second.next_min_segment_number = std::max(it->second.next_min_segment_number, next_floor);
		_stream_sequence_lru.splice(_stream_sequence_lru.end(), _stream_sequence_lru, it->second.lru_it);
		return;
	}

	if (_stream_sequence_floors.size() >= kMaxTrackedStreamSequences)
	{
		_stream_sequence_floors.erase(_stream_sequence_lru.front());
		_stream_sequence_lru.pop_front();
	}

	_stream_sequence_lru.push_back(key);
	auto lru_it = std::prev(_stream_sequence_lru.end());
	_stream_sequence_floors.emplace(std::move(key), StreamSequenceEntry{next_floor, lru_it});
}
