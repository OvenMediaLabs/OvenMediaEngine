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

void HlsApplication::EvictLowestSequenceFloorLocked()
{
	if (_stream_sequence_by_floor.empty() == true)
	{
		return;
	}

	// Evict the lowest sequence floor first (already overtaken by the wall clock
	// first) and fold its floor into _evicted_sequence_floor so even an evicted
	// stream restarting before wall-clock catch-up cannot reuse a published number.
	auto lowest_it = _stream_sequence_by_floor.begin();
	_evicted_sequence_floor = std::max(_evicted_sequence_floor, lowest_it->first);
	_stream_sequence_floors.erase(lowest_it->second);
	_stream_sequence_by_floor.erase(lowest_it);
}

int64_t HlsApplication::ReserveInitialSegmentNumber(const ov::String &stream_name, int64_t candidate_number)
{
	std::string key(stream_name.CStr());
	std::lock_guard<std::mutex> lock(_stream_sequence_lock);

	auto it = _stream_sequence_floors.find(key);
	if (it != _stream_sequence_floors.end())
	{
		int64_t chosen = std::max({candidate_number, _evicted_sequence_floor, it->second.next_min_segment_number});
		int64_t next_floor = (chosen < std::numeric_limits<int64_t>::max()) ? (chosen + 1) : chosen;
		_stream_sequence_by_floor.erase(it->second.order_it);
		it->second.order_it = _stream_sequence_by_floor.emplace(next_floor, key);
		it->second.next_min_segment_number = next_floor;
		return chosen;
	}

	int64_t chosen = std::max(candidate_number, _evicted_sequence_floor);
	if (_stream_sequence_floors.size() >= kMaxTrackedStreamSequences)
	{
		EvictLowestSequenceFloorLocked();
		chosen = std::max(chosen, _evicted_sequence_floor);
	}

	int64_t next_floor = (chosen < std::numeric_limits<int64_t>::max()) ? (chosen + 1) : chosen;
	auto order_it = _stream_sequence_by_floor.emplace(next_floor, key);
	_stream_sequence_floors.emplace(std::move(key), StreamSequenceEntry{next_floor, order_it});
	return chosen;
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
		if (next_floor > it->second.next_min_segment_number)
		{
			_stream_sequence_by_floor.erase(it->second.order_it);
			it->second.order_it = _stream_sequence_by_floor.emplace(next_floor, key);
			it->second.next_min_segment_number = next_floor;
		}
		return;
	}

	int64_t effective_floor = std::max(next_floor, _evicted_sequence_floor);
	if (_stream_sequence_floors.size() >= kMaxTrackedStreamSequences)
	{
		EvictLowestSequenceFloorLocked();
		effective_floor = std::max(effective_floor, _evicted_sequence_floor);
	}

	auto order_it = _stream_sequence_by_floor.emplace(effective_floor, key);
	_stream_sequence_floors.emplace(std::move(key), StreamSequenceEntry{effective_floor, order_it});
}
