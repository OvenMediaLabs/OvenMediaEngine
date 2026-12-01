//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================
#include "./ocsp_cache.h"

#include <base/ovlibrary/ovlibrary.h>

#include <list>
#include <memory>

#include "./openssl_private.h"

namespace ov
{
	namespace
	{
		// A fetch thread and whether it has finished; only the fetch manager changes the list holding these,
		// and the fetch thread sets `done` of its own node under `FetchState::mutex`
		struct FetchThread
		{
			std::thread thread;
			bool done = false;
		};
	}  // namespace

	OcspCache::OcspCache()
		: _fetch_state(std::make_shared<FetchState>())
	{
	}

	std::shared_ptr<OcspContext> OcspCache::ContextForCert(SSL_CTX *ssl_ctx, X509 *cert)
	{
		LockGuard lock(_cache_mutex);

		// Keeps errors of the request creation out of the caller's OpenSSL error checks
		::ERR_set_mark();

		try
		{
			// Drop entries of certificates that no TLS context uses anymore
			for (auto item = _cache_map.begin(); item != _cache_map.end();)
			{
				if (item->second.expired())
				{
					::X509_free(item->first);
					item = _cache_map.erase(item);
				}
				else
				{
					++item;
				}
			}

			std::shared_ptr<OcspContext> ocsp_context;

			const auto item = _cache_map.find(cert);
			if (item != _cache_map.end())
			{
				ocsp_context = item->second.lock();

				// The last holder may have released it after the sweep above
				if (ocsp_context == nullptr)
				{
					ocsp_context = CreateContext(cert);
					item->second = ocsp_context;
				}
			}
			else
			{
				ocsp_context   = CreateContext(cert);

				// Without a copy for the key, the context is still usable but not shared
				const auto key = ::X509_dup(cert);
				if (key != nullptr)
				{
					try
					{
						_cache_map[key] = ocsp_context;
					}
					catch (...)
					{
						::X509_free(key);
						throw;
					}
				}
			}

			ocsp_context->PrepareRequest(ssl_ctx, cert);

			::ERR_pop_to_mark();

			return ocsp_context;
		}
		catch (...)
		{
			::ERR_pop_to_mark();
			throw;
		}
	}

	void OcspCache::ScheduleFetchIfNeeded(const std::shared_ptr<OcspContext> &ocsp_context)
	{
		bool begun = false;

		try
		{
			{
				LockGuard lock(_fetch_state->mutex);

				if (_fetch_state->stopped || (ocsp_context->TryBeginFetch() == false))
				{
					return;
				}

				begun = true;

				// Usually started from `OcspHandler::Setup()`; a handshake starts it only after a failed start
				if (StartFetchManagerLocked() == false)
				{
					ocsp_context->AbortFetch();
					return;
				}

				_fetch_state->pending.push_back(ocsp_context);
			}

			_fetch_state->wake.NotifyAll();
		}
		catch (const std::exception &error)
		{
			logte("Could not schedule an OCSP fetch: %s", error.what());

			if (begun)
			{
				ocsp_context->AbortFetch();
			}
		}
	}

	void OcspCache::Stop()
	{
		std::thread fetch_manager;

		{
			LockGuard lock(_fetch_state->mutex);

			_fetch_state->stopped		 = true;
			_fetch_state->manager_exited = false;
			fetch_manager				 = std::move(_fetch_manager);
		}

		_fetch_state->wake.NotifyAll();

		if (fetch_manager.joinable())
		{
			fetch_manager.join();
		}
	}

	OcspCache::~OcspCache()
	{
		Stop();

		LockGuard lock(_cache_mutex);

		for (const auto &item : _cache_map)
		{
			::X509_free(item.first);
		}
	}

	std::shared_ptr<OcspContext> OcspCache::CreateContext(X509 *cert)
	{
		auto instance = std::make_unique<OcspContext>(cert);

		// The constructor turns stapling off for a certificate without a responder URL, so ask the instance
		if (instance->IsStatusRequestEnabled() == false)
		{
			return std::shared_ptr<OcspContext>(std::move(instance));
		}

		{
			LockGuard lock(_fetch_state->mutex);
			_fetch_state->live_must_staple++;
		}

		// If the control block cannot be allocated, the deleter runs, so the count stays balanced
		return std::shared_ptr<OcspContext>(instance.release(), [state = _fetch_state](OcspContext *ocsp_context) {
			delete ocsp_context;

			bool last = false;

			{
				LockGuard lock(state->mutex);
				state->live_must_staple--;
				last = (state->live_must_staple == 0);
			}

			if (last)
			{
				state->wake.NotifyAll();
			}
		});
	}

	bool OcspCache::StartFetchManagerLocked()
	{
		if (_fetch_manager.joinable())
		{
			if (_fetch_state->manager_exited == false)
			{
				return true;
			}

			// It returned right after setting the flag and takes no lock afterwards, so this does not block
			_fetch_manager.join();
			_fetch_state->manager_exited = false;
		}

		try
		{
			_fetch_manager = std::thread(&OcspCache::RunFetchManager, this);
			return true;
		}
		catch (const std::exception &error)
		{
			logte("Could not start the OCSP fetch manager: %s", error.what());
			return false;
		}
	}

	void OcspCache::RunFetchManager()
	{
		logger::ThreadHelper thread_helper;
		::pthread_setname_np(::pthread_self(), "OCSPManager");

		auto &state = *_fetch_state;
		std::list<FetchThread> fetch_threads;

		while (true)
		{
			std::vector<std::shared_ptr<OcspContext>> pending;
			std::list<FetchThread> finished;
			bool stopped = false;

			{
				LockGuard lock(state.mutex);

				state.wake.Wait(lock, [&state, &fetch_threads]() OV_REQUIRES(state.mutex) {
					return state.stopped || (state.pending.empty() == false) || (state.finished_count > 0) ||
						   ((state.live_must_staple == 0) && fetch_threads.empty());
				});

				pending.swap(state.pending);
				stopped				 = state.stopped;
				state.finished_count = 0;

				for (auto node = fetch_threads.begin(); node != fetch_threads.end();)
				{
					const auto next = std::next(node);

					if (node->done)
					{
						finished.splice(finished.end(), fetch_threads, node);
					}

					node = next;
				}
			}

			// Joined without the lock, which a fetch thread takes as it finishes
			for (auto &node : finished)
			{
				node.thread.join();
			}

			if (stopped)
			{
				for (const auto &ocsp_context : pending)
				{
					ocsp_context->AbortFetch();
				}

				for (auto &node : fetch_threads)
				{
					node.thread.join();
				}

				return;
			}

			for (const auto &ocsp_context : pending)
			{
				try
				{
					auto &node = fetch_threads.emplace_back();

					try
					{
						// The thread holds a copy of the context, so the fetch outlives TLS contexts released meanwhile
						node.thread = std::thread([&state, &node, ocsp_context]() {
							try
							{
								logger::ThreadHelper fetch_thread_helper;
								::pthread_setname_np(::pthread_self(), "OCSPFetch");

								ocsp_context->Fetch();
							}
							catch (...)
							{
								// Does nothing if the fetch has already stored its result
								ocsp_context->AbortFetch();
							}

							{
								LockGuard lock(state.mutex);
								node.done = true;
								state.finished_count++;
							}

							state.wake.NotifyAll();
						});
					}
					catch (...)
					{
						fetch_threads.pop_back();
						throw;
					}
				}
				catch (const std::exception &error)
				{
					logte("Could not start an OCSP fetch thread: %s", error.what());

					ocsp_context->AbortFetch();
				}
			}

			// Released without the lock, since releasing the last reference runs a deleter that takes it
			pending.clear();

			if (fetch_threads.empty())
			{
				LockGuard lock(state.mutex);

				if ((state.stopped == false) && state.pending.empty() && (state.live_must_staple == 0))
				{
					// No lock or context is taken after this, so `StartFetchManagerLocked()` can join right away
					state.manager_exited = true;
					return;
				}
			}
		}
	}
}  // namespace ov
