//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#include "./ocsp_context.h"

#include <algorithm>

#include "./openssl_private.h"

namespace ov
{
	namespace
	{
		String DescribeOpensslError(unsigned long error_code, const char *data, int flags)
		{
			char buffer[256];
			::ERR_error_string_n(error_code, buffer, OV_COUNTOF(buffer));

			String description = buffer;

			if (((flags & ERR_TXT_STRING) != 0) && (data != nullptr) && (data[0] != '\0'))
			{
				description.AppendFormat(" (%s)", data);
			}

			return description;
		}

		// Only peeks, so the error queue stays as it is
		String PeekOpensslErrors()
		{
			const char *data = nullptr;
			int flags		 = 0;

			const auto oldest = ::ERR_peek_error_data(&data, &flags);

			if (oldest == 0)
			{
				return {};
			}

			auto description = DescribeOpensslError(oldest, data, flags);

			const auto newest = ::ERR_peek_last_error_data(&data, &flags);

			if (newest != oldest)
			{
				description.AppendFormat("; %s", DescribeOpensslError(newest, data, flags).CStr());
			}

			return description;
		}

		// `message` followed by the OpenSSL errors queued on this thread, if there are any.
		// For a thread whose queue holds only errors of the current task (a fetch thread).
		String WithOpensslErrors(const char *message)
		{
			const auto errors = PeekOpensslErrors();

			return errors.IsEmpty() ? String(message) : String::FormatString("%s (%s)", message, errors.CStr());
		}

		// `message` followed by the newest OpenSSL error, if there is one.
		// For a thread that creates TLS contexts, where older errors in the queue may belong to other work.
		String WithLatestOpensslError(const char *message)
		{
			const char *data  = nullptr;
			int flags		  = 0;
			const auto newest = ::ERR_peek_last_error_data(&data, &flags);

			if (newest == 0)
			{
				return message;
			}

			return String::FormatString("%s (%s)", message, DescribeOpensslError(newest, data, flags).CStr());
		}
	}  // namespace

	OcspContext::OcspContext(X509 *cert)
	{
		_status_request_enabled = IsStatusRequestEnabled(cert);

		if (_status_request_enabled)
		{
			logtt("OCSP stapling is enabled: %p", cert);

			if (ParseOcspUrl(cert) == false)
			{
				logtw("OCSP stapling is enabled, but there is no responder URL in the certificate. OCSP stapling is disabled: %p", cert);
				_status_request_enabled = false;
			}
		}
		else
		{
			logtt("OCSP stapling is disabled: %p", cert);
		}
	}

	bool OcspContext::IsStatusRequestEnabled(const X509 *cert)
	{
		auto extensions = ::X509_get0_extensions(cert);

		const int count = ::sk_X509_EXTENSION_num(extensions);

		if (count <= 0)
		{
			return false;
		}

		for (int index = 0; index < count; index++)
		{
			auto extension_value = sk_X509_EXTENSION_value(extensions, index);
			auto obj			 = ::X509_EXTENSION_get_object(extension_value);

			if ((OBJ_obj2nid(obj) == NID_tlsfeature) && FindStatusRequestExtension(extension_value))
			{
				return true;
			}
		}

		return false;
	}

	void OcspContext::PrepareRequest(SSL_CTX *ssl_ctx, X509 *cert)
	{
		if (_status_request_enabled == false)
		{
			return;
		}

		LockGuard lock(_state_mutex);

		if (_request_ready)
		{
			return;
		}

		const auto result = BuildRequest(ssl_ctx, cert);
		if (result.has_value())
		{
			_request_ready = true;

			if (_request_failure_logged)
			{
				logti("Created the OCSP request for %s with a later TLS context. OCSP stapling is on", _url.c_str());
			}

			return;
		}

		// Called for each TLS context of the certificate until it succeeds, so report the first failure only
		if (_request_failure_logged == false)
		{
			logte("Could not create an OCSP request for %s: %s. OCSP stapling is off until a TLS context of this certificate can create it",
				  _url.c_str(), result.error().CStr());
			_request_failure_logged = true;
		}
	}

	bool OcspContext::TryBeginFetch()
	{
		LockGuard lock(_state_mutex);

		if ((_request_ready == false) || _fetching)
		{
			return false;
		}

		const auto now = Clock::now();

		if ((now < _next_fetch_at) || ((GetStapleDataLocked() != nullptr) && (now < _refresh_at)))
		{
			return false;
		}

		_fetching		  = true;
		_fetch_started_at = now;

		return true;
	}

	void OcspContext::Fetch()
	{
		logtt("Trying to query OCSP request to responder: %s", _url.c_str());

		Result<ValidResponse> result;

		// Turned into a failure, so that the state below is always updated
		try
		{
			result = QueryResponder().and_then([this](const RaiiPtr<OCSP_RESPONSE> &response) {
				return ValidateResponse(response);
			});
		}
		catch (const std::exception &error)
		{
			result = tl::make_unexpected(String::FormatString("Unexpected error (%s)", error.what()));
		}

		std::chrono::seconds retry_interval{0};
		bool has_valid_staple		  = false;
		bool short_lifetime_started	  = false;
		bool short_lifetime_continues = false;
		bool short_lifetime_ended	  = false;

		{
			LockGuard lock(_state_mutex);

			const auto now = Clock::now();
			_fetching	   = false;

			if (result.has_value())
			{
				_staple					  = result->der;
				_expire_at				  = now + result->lifetime;
				_refresh_at				  = now + GetRefreshInterval(result->lifetime);
				_next_fetch_at			  = now + MIN_FETCH_INTERVAL;
				_failure_count			  = 0;

				const auto short_lifetime = (result->lifetime < MIN_FETCH_INTERVAL);

				short_lifetime_started	  = short_lifetime && (_short_lifetime_warned == false);
				short_lifetime_continues  = short_lifetime && _short_lifetime_warned;
				short_lifetime_ended	  = (short_lifetime == false) && _short_lifetime_warned;
				_short_lifetime_warned	  = short_lifetime;
			}
			else
			{
				// Keep serving the previous response while it is valid
				has_valid_staple			  = (GetStapleDataLocked() != nullptr);

				const auto remaining_lifetime = has_valid_staple
													? std::chrono::duration_cast<std::chrono::seconds>(_expire_at - now)
													: std::chrono::seconds{0};

				retry_interval				  = GetRetryInterval(_failure_count, remaining_lifetime);
				_next_fetch_at				  = now + retry_interval;
				_failure_count++;
			}
		}

		_fetch_finished.NotifyAll();

		// The result is stored, so a failed log (out of memory) must not reach the fetch thread,
		// whose handler would then abort a fetch that has started since
		try
		{
			if (result.has_value())
			{
				logtd("OCSP response is updated (certificate status: %s, valid for %lld seconds): %s",
					  result->cert_status, static_cast<long long>(result->lifetime.count()), _url.c_str());

				// Usually a stale response cached in front of the responder, or a clock running ahead.
				// Warns when it starts and tells when it ends, and logs the responses in between at debug level only.
				if (short_lifetime_started)
				{
					logtw(
						"OCSP response from %s is valid for only %lld seconds, but the next fetch is %lld seconds away. "
						"Handshakes go without stapling between its expiry and the next fetch",
						_url.c_str(), static_cast<long long>(result->lifetime.count()), static_cast<long long>(MIN_FETCH_INTERVAL.count()));
				}
				else if (short_lifetime_continues)
				{
					logtd("OCSP response from %s is still valid for only %lld seconds", _url.c_str(), static_cast<long long>(result->lifetime.count()));
				}
				else if (short_lifetime_ended)
				{
					logti("OCSP response from %s is valid long enough again (%lld seconds)", _url.c_str(), static_cast<long long>(result->lifetime.count()));
				}
			}
			else if (has_valid_staple)
			{
				logtw("Could not refresh the OCSP response from %s: %s. Keeps stapling the previous response and retries in %lld seconds",
					  _url.c_str(), result.error().CStr(), static_cast<long long>(retry_interval.count()));
			}
			else
			{
				logte("Could not get an OCSP response from %s: %s. Handshakes go without stapling, retrying in %lld seconds",
					  _url.c_str(), result.error().CStr(), static_cast<long long>(retry_interval.count()));
			}
		}
		catch (...)
		{
		}
	}

	void OcspContext::AbortFetch()
	{
		{
			LockGuard lock(_state_mutex);

			if (_fetching == false)
			{
				return;
			}

			_fetching	   = false;
			_next_fetch_at = Clock::now() + MIN_RETRY_INTERVAL;
		}

		_fetch_finished.NotifyAll();
	}

	std::shared_ptr<const Data> OcspContext::WaitForStapleData(std::chrono::milliseconds timeout) const
	{
		LockGuard lock(_state_mutex);

		auto staple = GetStapleDataLocked();

		if ((staple == nullptr) && _fetching && (_failure_count == 0))
		{
			const auto deadline = std::min(Clock::now() + timeout, _fetch_started_at + MAX_FETCH_WAIT_WINDOW);

			_fetch_finished.WaitUntil(lock, deadline, [this]() OV_REQUIRES(_state_mutex) {
				return (_fetching == false);
			});

			staple = GetStapleDataLocked();
		}

		return staple;
	}

	bool OcspContext::FindStatusRequestExtension(X509_EXTENSION *ext)
	{
		static const String status_request = "status_request";

		auto method						   = ::X509V3_EXT_get(ext);
		if ((method == nullptr) || (method->i2v == nullptr))
		{
			return false;
		}

		auto extoct = ::X509_EXTENSION_get_data(ext);
		auto p		= ::ASN1_STRING_get0_data(extoct);
		auto extlen = ::ASN1_STRING_length(extoct);

		RaiiPtr<ASN1_VALUE> value(
			(method->it)
				? ASN1_item_d2i(NULL, &p, extlen, ASN1_ITEM_ptr(method->it))
				: static_cast<ASN1_VALUE *>(method->d2i(NULL, &p, extlen)),
			[method](ASN1_VALUE *instance) {
				if (method->it)
				{
					::ASN1_item_free(instance, ASN1_ITEM_ptr(method->it));
				}
				else
				{
					method->ext_free(instance);
				}
			});
		if (value == nullptr)
		{
			return false;
		}

		RaiiPtr<STACK_OF(CONF_VALUE)> conf_values(
			method->i2v(method, value, nullptr),
			[](STACK_OF(CONF_VALUE) * instance) {
				sk_CONF_VALUE_pop_free(instance, ::X509V3_conf_free);
			});

		if (conf_values == nullptr)
		{
			return false;
		}

		const int count = ::sk_CONF_VALUE_num(conf_values);

		for (int index = 0; index < count; index++)
		{
			const auto conf_value = sk_CONF_VALUE_value(conf_values, index);

			if ((conf_value != nullptr) && (status_request == conf_value->value))
			{
				return true;
			}
		}

		return false;
	}

	bool OcspContext::ParseOcspUrl(X509 *cert)
	{
		const auto aia = RaiiPtr<STACK_OF(OPENSSL_STRING)>(::X509_get1_ocsp(cert), ::X509_email_free);

		if (aia != nullptr)
		{
			const auto aia_url = sk_OPENSSL_STRING_value(aia, 0);

			logtt("Trying to parse AIA URL: %s", aia_url);

			int use_tls;
			if (::OSSL_HTTP_parse_url(
					aia_url,
					&use_tls,
					nullptr,
					_host.GetPointer(), _port.GetPointer(), nullptr,
					_path.GetPointer(), nullptr,
					nullptr) != 0)
			{
				_url	 = aia_url;
				_use_tls = use_tls == 1;

				_ssl_request_ctx.Set(use_tls ? ::SSL_CTX_new(::TLS_client_method()) : nullptr);

				logtt("Parsed: host=%s, port=%s, path=%s, use_tls=%d", _host.Get(), _port.Get(), _path.Get(), _use_tls);

				return true;
			}

			logte("Could not parse AIA URL: %s", aia_url);
		}
		else
		{
			logte("There is no AIA and responder URL in the certificate");
		}

		return false;
	}

	OcspContext::Result<void> OcspContext::BuildRequest(SSL_CTX *ssl_ctx, X509 *cert)
	{
		const auto store_ctx = RaiiPtr<X509_STORE_CTX>(
			::X509_STORE_CTX_new(),
			::X509_STORE_CTX_free);
		if (store_ctx == nullptr)
		{
			return tl::make_unexpected(WithLatestOpensslError("Could not create store context"));
		}

		if (::X509_STORE_CTX_init(
				store_ctx,
				::SSL_CTX_get_cert_store(ssl_ctx),
				nullptr, nullptr) == 0)
		{
			return tl::make_unexpected(WithLatestOpensslError("Could not initialize store context"));
		}

		const auto issuer_name = ::X509_get_issuer_name(cert);
		const auto obj		   = RaiiPtr<X509_OBJECT>(
			::X509_STORE_CTX_get_obj_by_subject(store_ctx, X509_LU_X509, issuer_name),
			::X509_OBJECT_free);

		if (obj == nullptr)
		{
			return tl::make_unexpected(String("Could not find the issuer certificate (is it in ChainCertPath?)"));
		}

		auto id = RaiiPtr<OCSP_CERTID>(
			::OCSP_cert_to_id(nullptr, cert, ::X509_OBJECT_get0_X509(obj)),
			::OCSP_CERTID_free);
		if (id == nullptr)
		{
			return tl::make_unexpected(WithLatestOpensslError("Could not create OCSP certificate ID"));
		}

		auto request = RaiiPtr<OCSP_REQUEST>(::OCSP_REQUEST_new(), ::OCSP_REQUEST_free);
		if (request == nullptr)
		{
			return tl::make_unexpected(WithLatestOpensslError("Could not create OCSP request"));
		}

		// The request takes ownership of its ID, and `id` is kept to find our entry in the response
		auto request_id = RaiiPtr<OCSP_CERTID>(::OCSP_CERTID_dup(id), ::OCSP_CERTID_free);
		if ((request_id == nullptr) || (::OCSP_request_add0_id(request, request_id) == nullptr))
		{
			return tl::make_unexpected(WithLatestOpensslError("Could not add certificate ID to OCSP request"));
		}
		request_id.Detach();

		_cert_id = id.Detach();
		_request = request.Detach();

		return {};
	}

	OcspContext::Result<RaiiPtr<OCSP_RESPONSE>> OcspContext::QueryResponder()
	{
		const auto req_mem = RaiiPtr<BIO>(
			::ASN1_item_i2d_mem_bio(ASN1_ITEM_rptr(OCSP_REQUEST), _request.GetAs<ASN1_VALUE>()),
			::BIO_free);
		if (req_mem == nullptr)
		{
			return tl::make_unexpected(WithOpensslErrors("Could not create BIO for OCSP request"));
		}

		const auto response_bio = RaiiPtr<BIO>(
			::OSSL_HTTP_transfer(
				nullptr,
				_host, _port, _path, _use_tls ? 1 : 0,
				nullptr, 0, nullptr, nullptr,
				OnHttpTlsResponse, this,
				0, nullptr,
				"application/ocsp-request", req_mem,
				"application/ocsp-response", 1,
				OSSL_HTTP_DEFAULT_MAX_RESP_LEN, HTTP_TIMEOUT_SECONDS,
				0),
			::BIO_free);
		if (response_bio == nullptr)
		{
			return tl::make_unexpected(WithOpensslErrors("Could not query OCSP responder"));
		}

		auto response = RaiiPtr<OCSP_RESPONSE>(
			static_cast<OCSP_RESPONSE *>(::ASN1_item_d2i_bio(ASN1_ITEM_rptr(OCSP_RESPONSE), response_bio, nullptr)),
			::OCSP_RESPONSE_free);
		if (response == nullptr)
		{
			return tl::make_unexpected(WithOpensslErrors("Could not parse OCSP response"));
		}

		return response;
	}

	OcspContext::Result<OcspContext::ValidResponse> OcspContext::ValidateResponse(OCSP_RESPONSE *response) const
	{
		const auto response_status = ::OCSP_response_status(response);
		if (response_status != OCSP_RESPONSE_STATUS_SUCCESSFUL)
		{
			return tl::make_unexpected(String::FormatString("OCSP responder returned an error: %s (%d)",
															::OCSP_response_status_str(response_status), response_status));
		}

		const auto basic = RaiiPtr<OCSP_BASICRESP>(::OCSP_response_get1_basic(response), ::OCSP_BASICRESP_free);
		if (basic == nullptr)
		{
			return tl::make_unexpected(WithOpensslErrors("Could not parse basic OCSP response"));
		}

		int cert_status					  = V_OCSP_CERTSTATUS_UNKNOWN;
		ASN1_GENERALIZEDTIME *this_update = nullptr;
		ASN1_GENERALIZEDTIME *next_update = nullptr;

		if (::OCSP_resp_find_status(basic, _cert_id, &cert_status, nullptr, nullptr, &this_update, &next_update) == 0)
		{
			return tl::make_unexpected(String("OCSP response does not contain the status of the certificate"));
		}

		if (::OCSP_check_validity(this_update, next_update, MAX_CLOCK_SKEW_SECONDS, -1) == 0)
		{
			return tl::make_unexpected(String("OCSP response is not within its validity period"));
		}

		ValidResponse valid_response;
		valid_response.lifetime	   = DEFAULT_RESPONSE_LIFETIME;
		valid_response.cert_status = ::OCSP_cert_status_str(cert_status);

		if (next_update != nullptr)
		{
			int days	= 0;
			int seconds = 0;

			if (::ASN1_TIME_diff(&days, &seconds, nullptr, next_update) == 0)
			{
				return tl::make_unexpected(String("Could not read nextUpdate of OCSP response"));
			}

			valid_response.lifetime = std::min(std::chrono::seconds(static_cast<int64_t>(days) * 24 * 60 * 60 + seconds), MAX_RESPONSE_LIFETIME);

			if (valid_response.lifetime.count() <= 0)
			{
				return tl::make_unexpected(String("OCSP response is already past its nextUpdate"));
			}
		}

		unsigned char *der	  = nullptr;
		const auto der_length = ::i2d_OCSP_RESPONSE(response, &der);
		if (der_length <= 0)
		{
			return tl::make_unexpected(WithOpensslErrors("Could not serialize OCSP response"));
		}

		valid_response.der = std::make_shared<Data>(der, der_length);
		::OPENSSL_free(der);

		return valid_response;
	}

	std::shared_ptr<const Data> OcspContext::GetStapleDataLocked() const
	{
		if ((_staple == nullptr) || (Clock::now() >= _expire_at))
		{
			return nullptr;
		}

		return _staple;
	}

	std::chrono::seconds OcspContext::GetRefreshInterval(std::chrono::seconds lifetime)
	{
		return std::max(
			std::min(std::clamp(lifetime - REFRESH_MARGIN, MIN_REFRESH_INTERVAL, MAX_REFRESH_INTERVAL), lifetime / 2),
			MIN_FETCH_INTERVAL);
	}

	std::chrono::seconds OcspContext::GetRetryInterval(int failure_count, std::chrono::seconds remaining_lifetime)
	{
		// Caps the doubling so that the shift cannot overflow; MAX_RETRY_INTERVAL bounds the result
		constexpr int MAX_RETRY_SHIFT = 6;

		const auto shift			  = std::clamp(failure_count, 0, MAX_RETRY_SHIFT);
		auto interval				  = std::min(MIN_RETRY_INTERVAL * (1 << shift), MAX_RETRY_INTERVAL);

		if (remaining_lifetime.count() > 0)
		{
			interval = std::min(interval, std::max(remaining_lifetime / 2, MIN_FETCH_INTERVAL));
		}

		return interval;
	}

	// Called by OSSL_HTTP_transfer()
	BIO *OcspContext::OnHttpTlsResponse(BIO *bio, int connect, int detail)
	{
		if (_use_tls == false)
		{
			// Nothing to do - Do not use HTTPS for OCSP request
			logtt("OCSP responder is not HTTPS");
			return bio;
		}

		if (connect)
		{
			auto sbio = RaiiPtr<BIO>(::BIO_new(::BIO_f_ssl()), ::BIO_free);
			if (sbio == nullptr)
			{
				logte("Could not allocate BIO");
				return nullptr;
			}

			auto ssl = ::SSL_new(_ssl_request_ctx);
			if (ssl == nullptr)
			{
				logte("Could not allocate SSL");
				return nullptr;
			}

			const auto store		= ::SSL_CTX_get_cert_store(_ssl_request_ctx);
			const auto verify_param = ::X509_STORE_get0_param(store);
			if (verify_param != nullptr)
			{
				// idx == 0 indicates first hostname
				::SSL_set_tlsext_host_name(ssl, ::X509_VERIFY_PARAM_get0_host(verify_param, 0));
			}

			::SSL_set_connect_state(ssl);
			::BIO_set_ssl(sbio, ssl, BIO_CLOSE);

			bio = ::BIO_push(sbio.Detach(), bio);
		}
		else
		{
			auto err = ::ERR_peek_error();

			if (::ERR_GET_LIB(err) != ERR_LIB_SSL)
			{
				err = ::ERR_peek_last_error();
			}

			if (::ERR_GET_LIB(err) == ERR_LIB_SSL)
			{
				switch (::ERR_GET_REASON(err))
				{
					case SSL_R_WRONG_VERSION_NUMBER:
						logte("The server does not support (a suitable version of) TLS");
						break;
					case SSL_R_UNKNOWN_PROTOCOL:
						logte("The server does not support HTTPS");
						break;
					case SSL_R_CERTIFICATE_VERIFY_FAILED:
						logte("Cannot authenticate server via its TLS certificate, likely due to mismatch with our trusted TLS certs or missing revocation status");
						break;
					case SSL_AD_REASON_OFFSET + TLS1_AD_UNKNOWN_CA:
						logte("Server did not accept our TLS certificate, likely due to mismatch with server's trust anchor or missing revocation status");
						break;
					case SSL_AD_REASON_OFFSET + SSL3_AD_HANDSHAKE_FAILURE:
						logte("TLS handshake failure. Possibly the server requires our TLS certificate but did not receive it");
						break;
					default:
						break;
				}
			}

			// Suppress errors temporarily
			::ERR_set_mark();
			::BIO_ssl_shutdown(bio);
			auto connect_bio = ::BIO_pop(bio);
			::BIO_free(bio);
			::ERR_pop_to_mark();

			bio = connect_bio;
		}

		return bio;
	}
}  // namespace ov