//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/ssl.h>
#include <openssl/store.h>

#include <chrono>
#include <memory>
#include <tl/expected.hpp>

namespace ov
{
	// Holds the OCSP request for one certificate and the latest stapleable response.
	// The request is built once from the issuer in a TLS context's store,
	// so that a fetch thread started by `OcspCache` can query the responder without the caller's `SSL_CTX` or `X509`.
	class OcspContext
	{
	public:
		// How long a handshake waits for a running fetch when there is no response to staple yet
		static constexpr std::chrono::milliseconds HANDSHAKE_WAIT_TIMEOUT{1000};

	private:
		static constexpr int HTTP_TIMEOUT_SECONDS	 = 10;
		// Allowed clock skew when checking thisUpdate/nextUpdate of a response
		static constexpr long MAX_CLOCK_SKEW_SECONDS = 5 * 60;

		static constexpr std::chrono::seconds REFRESH_MARGIN{5 * 60};
		static constexpr std::chrono::seconds MIN_REFRESH_INTERVAL{5 * 60};
		static constexpr std::chrono::seconds MAX_REFRESH_INTERVAL{60 * 60};
		// Lifetime of a response without nextUpdate
		static constexpr std::chrono::seconds DEFAULT_RESPONSE_LIFETIME{4 * 60 * 60};
		// Longest lifetime taken from nextUpdate, which keeps the expiry time within the clock's range
		static constexpr std::chrono::seconds MAX_RESPONSE_LIFETIME{30 * 24 * 60 * 60};

		// Shortest delay from a successful fetch to the next one, even if the response expires sooner.
		// Also the floor of the retry delay while a previous response is still valid.
		static constexpr std::chrono::seconds MIN_FETCH_INTERVAL{60};
		static constexpr std::chrono::seconds MIN_RETRY_INTERVAL{60};
		static constexpr std::chrono::seconds MAX_RETRY_INTERVAL{60 * 60};

		// Handshakes stop waiting for a fetch that started longer ago than this,
		// so that a fetch stuck where the HTTP timeout does not apply (such as a DNS lookup) delays no handshake.
		static constexpr std::chrono::seconds MAX_FETCH_WAIT_WINDOW{HTTP_TIMEOUT_SECONDS};

	private:
		using Clock = std::chrono::steady_clock;

		// The value, or the reason the step failed (logged by the caller)
		template <typename T>
		using Result = tl::expected<T, String>;

		struct ValidResponse
		{
			std::shared_ptr<const Data> der;
			// From now until nextUpdate (or DEFAULT_RESPONSE_LIFETIME without one)
			std::chrono::seconds lifetime{0};
			const char *cert_status = nullptr;
		};

	public:
		explicit OcspContext(X509 *cert);

		bool IsStatusRequestEnabled() const
		{
			return _status_request_enabled;
		}

		static bool IsStatusRequestEnabled(const X509 *cert);

		// Builds the OCSP request with the issuer found in `ssl_ctx`, unless it is already built
		void PrepareRequest(SSL_CTX *ssl_ctx, X509 *cert);

		// Returns true (and marks a fetch as running, so handshakes may wait for it) if the request is ready,
		// no fetch is running, the next fetch time has come (retry backoff, or MIN_FETCH_INTERVAL after a success),
		// and there is no valid response or it is due for refresh.
		// The caller must then run `Fetch()` on another thread, or call `AbortFetch()`.
		bool TryBeginFetch();
		// Queries the responder and stores the result. Blocks up to twice the HTTP timeout (connect, then request),
		// plus DNS lookup, so it must not run on a TLS I/O thread.
		void Fetch();
		// Ends a fetch begun by `TryBeginFetch()` that will not run or did not store a result,
		// and allows the next one after MIN_RETRY_INTERVAL. Does nothing if no fetch is running.
		void AbortFetch();

		// DER-encoded response to staple, or nullptr if there is none or it has expired.
		// Without a response, first waits up to `timeout` for a fetch of this certificate that is running,
		// but not past `MAX_FETCH_WAIT_WINDOW` from its start. Blocks the calling thread meanwhile.
		// Does not wait after a failed fetch until one succeeds, so that a responder outage stalls no handshake.
		std::shared_ptr<const Data> WaitForStapleData(std::chrono::milliseconds timeout) const;

	private:
		// A wrapper of OPENSSL_free() (OPENSSL_free() is a macro and cannot be used as a function pointer)
		static void OpensslFree(char *instance)
		{
			::OPENSSL_free(instance);
		}

		static bool FindStatusRequestExtension(X509_EXTENSION *ext);

		// Parses the responder URL of the certificate, or returns false if there is none
		bool ParseOcspUrl(X509 *cert);
		Result<void> BuildRequest(SSL_CTX *ssl_ctx, X509 *cert);

		Result<RaiiPtr<OCSP_RESPONSE>> QueryResponder();
		// Accepts only a successful response for our certificate within its validity period
		Result<ValidResponse> ValidateResponse(OCSP_RESPONSE *response) const;

		std::shared_ptr<const Data> GetStapleDataLocked() const OV_REQUIRES(_state_mutex);

		// Delay from a successful fetch to the next one:
		// REFRESH_MARGIN before expiry clamped to [MIN_REFRESH_INTERVAL, MAX_REFRESH_INTERVAL],
		// or halfway through the lifetime if that comes sooner, and never below MIN_FETCH_INTERVAL.
		static std::chrono::seconds GetRefreshInterval(std::chrono::seconds lifetime);
		// Delay from a failed fetch to the next one: doubles from MIN_RETRY_INTERVAL up to MAX_RETRY_INTERVAL.
		// While the previous response is valid (`remaining_lifetime` > 0),
		// it is also capped at half the remaining lifetime, but never below MIN_FETCH_INTERVAL.
		static std::chrono::seconds GetRetryInterval(int failure_count, std::chrono::seconds remaining_lifetime);

		// Called by OSSL_HTTP_transfer()
		BIO *OnHttpTlsResponse(BIO *bio, int connect, int detail);

		// Called by OSSL_HTTP_transfer()
		static BIO *OnHttpTlsResponse(BIO *bio, void *arg, int connect, int detail)
		{
			return static_cast<OcspContext *>(arg)->OnHttpTlsResponse(bio, connect, detail);
		}

	private:
		// Set in the constructor and immutable afterwards (down to `_ssl_request_ctx`)
		bool _status_request_enabled = false;

		std::string _url;

		RaiiPtr<char> _host				  = {nullptr, OpensslFree};
		RaiiPtr<char> _port				  = {nullptr, OpensslFree};
		RaiiPtr<char> _path				  = {nullptr, OpensslFree};

		bool _use_tls					  = false;

		// Used to request to OCSP responder if the responder URL is HTTPS
		RaiiPtr<SSL_CTX> _ssl_request_ctx = {nullptr, ::SSL_CTX_free};

		// Fetch state, shared between the TLS threads and the fetch thread
		mutable Mutex _state_mutex;
		// Notified when a fetch finishes
		mutable ConditionVariable _fetch_finished;
		bool _request_ready OV_GUARDED_BY(_state_mutex)			 = false;
		bool _request_failure_logged OV_GUARDED_BY(_state_mutex) = false;
		// Written under `_state_mutex` before `_request_ready` is set, then only read by fetches
		RaiiPtr<OCSP_CERTID> _cert_id							 = {nullptr, ::OCSP_CERTID_free};
		RaiiPtr<OCSP_REQUEST> _request							 = {nullptr, ::OCSP_REQUEST_free};
		std::shared_ptr<const Data> _staple OV_GUARDED_BY(_state_mutex);
		Clock::time_point _expire_at OV_GUARDED_BY(_state_mutex);
		Clock::time_point _refresh_at OV_GUARDED_BY(_state_mutex);
		// No fetch starts before this (retry backoff, or MIN_FETCH_INTERVAL after a success)
		Clock::time_point _next_fetch_at OV_GUARDED_BY(_state_mutex);
		int _failure_count OV_GUARDED_BY(_state_mutex)			= 0;
		// A response shorter-lived than MIN_FETCH_INTERVAL has been warned about, until a normal one arrives
		bool _short_lifetime_warned OV_GUARDED_BY(_state_mutex) = false;
		// Between `TryBeginFetch()` and the end of `Fetch()` or `AbortFetch()`.
		// Handshakes without a response wait for it, unless a fetch has failed since the last success.
		bool _fetching OV_GUARDED_BY(_state_mutex)				= false;
		Clock::time_point _fetch_started_at OV_GUARDED_BY(_state_mutex);
	};
}  // namespace ov
