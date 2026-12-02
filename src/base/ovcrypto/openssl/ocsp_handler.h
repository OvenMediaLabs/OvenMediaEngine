//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include "./ocsp_cache.h"
#include "./ocsp_context.h"

namespace ov
{
	class OcspHandler
	{
	public:
		bool Setup(SSL_CTX *ssl_ctx);

		// Stops background OCSP fetches. Must be called before OpenSSL is released.
		static void Terminate();

	protected:
		// Staples the cached response and schedules a fetch when one is due.
		// Without a response, waits briefly for a running fetch (`OcspContext::WaitForStapleData()`).
		int OnOcspCallbackInternal(SSL *ssl);
		static int OnOcspCallback(SSL *s, void *arg);

	private:
		static OcspCache _ocsp_cache;

		SSL_CTX *_ssl_ctx = nullptr;
		// Context of this TLS context's certificate; keeps it alive in the cache
		std::shared_ptr<OcspContext> _ocsp_context;
	};
}  // namespace ov