//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================

#include "../http_private.h"

#define OV_LOG_TAG OV_LOG_TAG_PREFIX ".Client"

namespace http::clnt
{
	// A response body grows as data arrives, so a `Content-Length` the peer claims must not size the allocation
	constexpr size_t MAX_PREALLOCATED_BODY_SIZE = 1 * 1024 * 1024;
}  // namespace http::clnt
