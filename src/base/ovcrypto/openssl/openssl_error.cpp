//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2021 AirenSoft. All rights reserved.
//
//==============================================================================
#include "openssl_error.h"

#include <openssl/err.h>

namespace ov
{
	OpensslError::OpensslError()
		: Error(OPENSSL_ERROR_DOMAIN)
	{
		unsigned long error_code = ::ERR_get_error();

		if (error_code == 0)
		{
			SetCodeAndMessage(error_code, "No OpenSSL error is queued");
			return;
		}

		char buffer[1024];

		::ERR_error_string_n(error_code, buffer, OV_COUNTOF(buffer));

		// The oldest entry is the innermost cause; the rest must not leak into later errors on this thread
		::ERR_clear_error();

		SetCodeAndMessage(error_code, buffer);
	}

	OpensslError::OpensslError(ov::String message)
		: Error(OPENSSL_ERROR_DOMAIN, std::move(message))
	{
	}

	OpensslError::OpensslError(SSL *ssl, int result)
		: Error(OPENSSL_ERROR_DOMAIN)
	{
		// SSL_get_error() inspects the error queue, so it runs before the queue is read and cleared
		auto ssl_error			 = ::SSL_get_error(ssl, result);
		unsigned long error_code = ::ERR_get_error();

		if (error_code != 0)
		{
			char buffer[1024];

			::ERR_error_string_n(error_code, buffer, OV_COUNTOF(buffer));
			::ERR_clear_error();

			SetCodeAndMessage(ssl_error, buffer);
		}
		else
		{
			SetCodeAndMessage(ssl_error, String::FormatString("SSL_get_error() returned %d", ssl_error));
		}
	}
}  // namespace ov
