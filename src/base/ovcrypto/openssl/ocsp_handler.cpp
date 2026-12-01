//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#include "./ocsp_handler.h"

#include <base/ovlibrary/ovlibrary.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>

#include "./ocsp_context.h"
#include "./openssl_private.h"

namespace ov
{
	bool OcspHandler::Setup(SSL_CTX *ssl_ctx)
	{
		if (ssl_ctx == nullptr)
		{
			logtw("SSL context is nullptr");
			return false;
		}

		if (_ssl_ctx != nullptr)
		{
			logte("OCSP Handler is already set up");
			return false;
		}

		_ssl_ctx = ssl_ctx;

		// Set OCSP callback function
		::SSL_CTX_set_tlsext_status_cb(ssl_ctx, &OcspHandler::OnOcspCallback);
		::SSL_CTX_set_tlsext_status_arg(ssl_ctx, this);

		const auto cert = ::SSL_CTX_get0_certificate(ssl_ctx);
		if (cert != nullptr)
		{
			try
			{
				_ocsp_context = _ocsp_cache.ContextForCert(ssl_ctx, cert);
			}
			catch (const std::exception &error)
			{
				logte("Could not create the OCSP context of the certificate: %s. OCSP stapling is off for it", error.what());
				return true;
			}
			catch (...)
			{
				logte("Could not create the OCSP context of the certificate. OCSP stapling is off for it");
				return true;
			}

			if (_ocsp_context->IsStatusRequestEnabled())
			{
				// Fetch the response in the background now, so that the first handshakes can staple it
				_ocsp_cache.ScheduleFetchIfNeeded(_ocsp_context);
			}
		}

		return true;
	}

	void OcspHandler::Terminate()
	{
		_ocsp_cache.Stop();
	}

	int OcspHandler::OnOcspCallbackInternal(SSL *ssl)
	{
		// A local reference keeps the context alive during the wait, even if this TLS context is released meanwhile
		const auto ocsp_context = _ocsp_context;

		if ((ocsp_context == nullptr) || (ocsp_context->IsStatusRequestEnabled() == false))
		{
			return SSL_TLSEXT_ERR_OK;
		}

		_ocsp_cache.ScheduleFetchIfNeeded(ocsp_context);

		const auto staple = ocsp_context->WaitForStapleData(OcspContext::HANDSHAKE_WAIT_TIMEOUT);
		if (staple == nullptr)
		{
			return SSL_TLSEXT_ERR_OK;
		}

		// A failed allocation must not leave an error for SSL_get_error() inside the handshake
		::ERR_set_mark();

		// SSL_set_tlsext_status_ocsp_resp() takes ownership and frees it with OPENSSL_free()
		const auto response = static_cast<unsigned char *>(::OPENSSL_memdup(staple->GetData(), staple->GetLength()));
		if (response != nullptr)
		{
			::SSL_set_tlsext_status_ocsp_resp(ssl, response, static_cast<long>(staple->GetLength()));
		}

		::ERR_pop_to_mark();

		return SSL_TLSEXT_ERR_OK;
	}

	int OcspHandler::OnOcspCallback(SSL *s, void *arg)
	{
		return static_cast<OcspHandler *>(arg)->OnOcspCallbackInternal(s);
	}

	OcspCache OcspHandler::_ocsp_cache;
};	// namespace ov