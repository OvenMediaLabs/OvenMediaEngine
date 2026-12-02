//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <map>
#include <thread>
#include <vector>

#include "./ocsp_context.h"

namespace ov
{
	class OcspCache
	{
	protected:
		struct Comparator
		{
			bool operator()(const X509 *lhs, const X509 *rhs) const
			{
				return ::X509_cmp(lhs, rhs) < 0;
			}
		};

	private:
		// Fetch state, shared with the deleters of Must-Staple contexts because they may run after the cache is gone.
		// A `shared_ptr<OcspContext>` must never be released while `mutex` is held, since its deleter takes `mutex`.
		struct FetchState
		{
			Mutex mutex;
			ConditionVariable wake;
			bool stopped OV_GUARDED_BY(mutex)			 = false;
			// The manager has returned and waits to be joined
			bool manager_exited OV_GUARDED_BY(mutex)	 = false;
			// The manager ends when this reaches 0 and no fetch is running
			size_t live_must_staple OV_GUARDED_BY(mutex) = 0;
			// Fetches begun by `ScheduleFetchIfNeeded()` that the manager has not started yet
			std::vector<std::shared_ptr<OcspContext>> pending OV_GUARDED_BY(mutex);
			// Fetch threads that have marked themselves done since the manager last looked
			size_t finished_count OV_GUARDED_BY(mutex) = 0;
		};

	public:
		OcspCache();

		// Returns the context of the certificate, shared with other TLS contexts of the same certificate.
		// Builds its OCSP request from `ssl_ctx` unless that has already succeeded, and never waits for the network.
		// The cache keeps only a weak reference, so the context goes away with the last TLS context holding it.
		std::shared_ptr<OcspContext> ContextForCert(SSL_CTX *ssl_ctx, X509 *cert);

		// Hands a fetch to the fetch manager if the certificate needs one (`OcspContext::TryBeginFetch()`),
		// starting the manager if it is not running. Logs exceptions instead of passing them to the caller.
		void ScheduleFetchIfNeeded(const std::shared_ptr<OcspContext> &ocsp_context);

		// Stops the fetch manager, which waits for running fetches
		// (each takes up to twice the HTTP timeout, plus DNS lookup)
		void Stop();

		~OcspCache();

	private:
		// A Must-Staple context counts toward `FetchState::live_must_staple` until its deleter runs
		std::shared_ptr<OcspContext> CreateContext(X509 *cert);
		// Returns whether the fetch manager is running, starting it (after joining one that has exited) if it is not
		bool StartFetchManagerLocked() OV_REQUIRES(_fetch_state->mutex);
		// Starts a thread per fetch and joins finished ones. Returns when stopped,
		// or when no Must-Staple context is alive and no fetch is pending or running.
		void RunFetchManager();

	private:
		Mutex _cache_mutex;
		// Keys are X509_dup() copies, freed by the next `ContextForCert()` after their context has gone away
		std::map<X509 *, std::weak_ptr<OcspContext>, Comparator> _cache_map OV_GUARDED_BY(_cache_mutex);

		const std::shared_ptr<FetchState> _fetch_state;
		std::thread _fetch_manager OV_GUARDED_BY(_fetch_state->mutex);
	};
}  // namespace ov
