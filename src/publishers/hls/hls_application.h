//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

#include <base/common_types.h>
#include <base/info/session.h>
#include <base/publisher/application.h>
#include <modules/http/http.h>

#include "hls_stream.h"

class HlsApplication final : public pub::Application
{
public:
	static std::shared_ptr<HlsApplication> Create(const std::shared_ptr<pub::Publisher> &publisher, const info::Application &application_info);
	HlsApplication(const std::shared_ptr<pub::Publisher> &publisher, const info::Application &application_info);
	~HlsApplication() final;

	const http::CorsManager &GetCorsManager() const
	{
		return _cors_manager;
	}

	bool IsOriginMode() const
	{
		return _origin_mode;
	}

	// Monotonic per-stream sequence floor so a stream restarting before slot
	// repayment (or within the same wall-clock slot) never reuses an already
	// published segment number.
	int64_t ReserveInitialSegmentNumber(const ov::String &stream_name, int64_t candidate_number);
	void RecordPublishedSegmentNumber(const ov::String &stream_name, int64_t segment_number);

private:
	static constexpr size_t kMaxTrackedStreamSequences = 4096;

	struct StreamSequenceEntry
	{
		int64_t next_min_segment_number = 0;
		std::list<std::string>::iterator lru_it;
	};

	bool Start() override;
	bool Stop() override;

	// Application Implementation
	std::shared_ptr<pub::Stream> CreateStream(const std::shared_ptr<info::Stream> &info, uint32_t worker_count) override;
	bool DeleteStream(const std::shared_ptr<info::Stream> &info) override;

	http::CorsManager _cors_manager;
	bool _origin_mode = true;

	mutable std::mutex _stream_sequence_lock;
	std::list<std::string> _stream_sequence_lru;
	std::unordered_map<std::string, StreamSequenceEntry> _stream_sequence_floors;
};
