//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include "./ocsp_cache.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <thread>

namespace
{
	constexpr std::chrono::milliseconds SHORT_WAIT{300};
	// Upper bound for something expected to happen at once, generous enough for a loaded machine
	constexpr std::chrono::milliseconds PROMPT{150};
	// Allowed shortfall when checking that something waited for SHORT_WAIT
	constexpr std::chrono::milliseconds WAIT_SLACK{50};
	// Upper bound for a thread to start or end after it was asked to
	constexpr std::chrono::seconds THREAD_CHANGE_TIMEOUT{3};

	using X509Ptr	 = std::unique_ptr<X509, decltype(&::X509_free)>;
	using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&::EVP_PKEY_free)>;
	using SslCtxPtr	 = std::unique_ptr<SSL_CTX, decltype(&::SSL_CTX_free)>;
	using Clock		 = std::chrono::steady_clock;

	struct Issuer
	{
		X509Ptr cert{nullptr, ::X509_free};
		EvpPkeyPtr key{nullptr, ::EVP_PKEY_free};
	};

	// A responder that accepts TCP connections (in the kernel backlog) and never answers.
	// `ResetConnections()` resets the queued connections, so a fetch in progress fails at once,
	// while the port stays open to detect later fetches.
	class SilentResponder
	{
	public:
		SilentResponder()
		{
			_socket = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);

			sockaddr_in address{};
			address.sin_family		= AF_INET;
			address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);

			socklen_t length		= sizeof(address);

			if ((::bind(_socket, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0) &&
				(::listen(_socket, 8) == 0) &&
				(::getsockname(_socket, reinterpret_cast<sockaddr *>(&address), &length) == 0))
			{
				_url = "http://127.0.0.1:" + std::to_string(::ntohs(address.sin_port)) + "/";
			}
		}

		~SilentResponder()
		{
			if (_socket >= 0)
			{
				::close(_socket);
			}
		}

		const std::string &GetUrl() const
		{
			return _url;
		}

		// Waits until a fetch has connected (the connection sits in the listen backlog)
		bool WaitForConnection(std::chrono::milliseconds timeout) const
		{
			pollfd fd{_socket, POLLIN, 0};

			return ::poll(&fd, 1, static_cast<int>(timeout.count())) == 1;
		}

		// Accepts the queued connections and resets them
		void ResetConnections()
		{
			while (true)
			{
				const int connection = ::accept(_socket, nullptr, nullptr);
				if (connection < 0)
				{
					return;
				}

				const linger reset{1, 0};
				::setsockopt(connection, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
				::close(connection);
			}
		}

	private:
		int _socket = -1;
		std::string _url;
	};

	bool AddExtension(X509 *cert, X509 *issuer, int nid, const char *value)
	{
		X509V3_CTX ctx;
		::X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);

		std::unique_ptr<X509_EXTENSION, decltype(&::X509_EXTENSION_free)> ext(
			::X509V3_EXT_conf_nid(nullptr, &ctx, nid, value), ::X509_EXTENSION_free);

		return (ext != nullptr) && (::X509_add_ext(cert, ext.get(), -1) == 1);
	}

	// Signed by `issuer`, or self-signed with a new key when `issuer` is nullptr.
	// With `ocsp_url`, the certificate is Must-Staple (TLS Feature `status_request`) with that responder.
	X509Ptr CreateCertificate(long serial, const Issuer *issuer, const char *ocsp_url, EvpPkeyPtr *key_out = nullptr)
	{
		X509Ptr cert(::X509_new(), ::X509_free);
		EvpPkeyPtr key(::EVP_EC_gen("P-256"), ::EVP_PKEY_free);

		if ((cert == nullptr) || (key == nullptr))
		{
			return {nullptr, ::X509_free};
		}

		::X509_set_version(cert.get(), X509_VERSION_3);
		::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), serial);
		::X509_gmtime_adj(::X509_getm_notBefore(cert.get()), 0);
		::X509_gmtime_adj(::X509_getm_notAfter(cert.get()), 60 * 60);

		const auto name = ::X509_get_subject_name(cert.get());
		::X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
									 reinterpret_cast<const unsigned char *>((issuer == nullptr) ? "OCSP Test CA" : "example.com"), -1, -1, 0);
		::X509_set_issuer_name(cert.get(), (issuer == nullptr) ? name : ::X509_get_subject_name(issuer->cert.get()));
		::X509_set_pubkey(cert.get(), key.get());

		const auto signer_cert = (issuer == nullptr) ? cert.get() : issuer->cert.get();

		if ((issuer == nullptr) && (AddExtension(cert.get(), signer_cert, NID_basic_constraints, "critical,CA:TRUE") == false))
		{
			return {nullptr, ::X509_free};
		}

		if ((ocsp_url != nullptr) &&
			((AddExtension(cert.get(), signer_cert, NID_tlsfeature, "status_request") == false) ||
			 (AddExtension(cert.get(), signer_cert, NID_info_access, (std::string("OCSP;URI:") + ocsp_url).c_str()) == false)))
		{
			return {nullptr, ::X509_free};
		}

		if (::X509_sign(cert.get(), (issuer == nullptr) ? key.get() : issuer->key.get(), ::EVP_sha256()) == 0)
		{
			return {nullptr, ::X509_free};
		}

		if (key_out != nullptr)
		{
			*key_out = std::move(key);
		}

		return cert;
	}

	// Threads of this process named `name`
	int CountThreads(const std::string &name)
	{
		int count = 0;

		for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task"))
		{
			std::ifstream comm(entry.path() / "comm");
			std::string thread_name;

			if (std::getline(comm, thread_name) && (thread_name == name))
			{
				count++;
			}
		}

		return count;
	}

	// Thread names are set by the threads themselves, so poll until the count matches
	bool WaitForThreadCount(const std::string &name, int expected)
	{
		const auto deadline = Clock::now() + THREAD_CHANGE_TIMEOUT;

		while (CountThreads(name) != expected)
		{
			if (Clock::now() >= deadline)
			{
				return false;
			}

			std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}

		return true;
	}

	std::chrono::milliseconds Elapsed(Clock::time_point since)
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since);
	}
}  // namespace

TEST(OcspCache, SharesContextOfSameCertificateWhileHeld)
{
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	const auto cert = CreateCertificate(1, nullptr, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_NE(cert, nullptr);

	ov::OcspCache cache;

	const auto first  = cache.ContextForCert(ssl_ctx.get(), cert.get());
	const auto second = cache.ContextForCert(ssl_ctx.get(), cert.get());

	EXPECT_EQ(first, second);
	EXPECT_FALSE(first->IsStatusRequestEnabled());
}

TEST(OcspCache, ReleasesContextWhenNoLongerHeld)
{
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	const auto cert = CreateCertificate(1, nullptr, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_NE(cert, nullptr);

	ov::OcspCache cache;

	auto context = cache.ContextForCert(ssl_ctx.get(), cert.get());
	const std::weak_ptr<ov::OcspContext> context_ref(context);

	// The last TLS context holding it goes away
	context.reset();
	EXPECT_TRUE(context_ref.expired());

	// Looking up the certificate again returns a usable context
	const auto context_again = cache.ContextForCert(ssl_ctx.get(), cert.get());
	ASSERT_NE(context_again, nullptr);
	EXPECT_FALSE(context_again->IsStatusRequestEnabled());
}

TEST(OcspCache, HandshakesWaitForRunningFetchOnly)
{
	SilentResponder responder;
	ASSERT_FALSE(responder.GetUrl().empty());

	Issuer issuer;
	issuer.cert		= CreateCertificate(1, nullptr, nullptr, &issuer.key);
	const auto cert = CreateCertificate(2, &issuer, responder.GetUrl().c_str());
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	ASSERT_NE(issuer.cert, nullptr);
	ASSERT_NE(cert, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_EQ(::X509_STORE_add_cert(::SSL_CTX_get_cert_store(ssl_ctx.get()), issuer.cert.get()), 1);

	ov::OcspCache cache;
	const auto context = cache.ContextForCert(ssl_ctx.get(), cert.get());
	ASSERT_TRUE(context->IsStatusRequestEnabled());

	cache.ScheduleFetchIfNeeded(context);
	ASSERT_TRUE(responder.WaitForConnection(std::chrono::seconds{5}));

	// The fetch is waiting for the silent responder, so the handshake waits the whole time
	auto start = Clock::now();
	EXPECT_EQ(context->WaitForStapleData(SHORT_WAIT), nullptr);
	EXPECT_GE(Elapsed(start), SHORT_WAIT - WAIT_SLACK);

	// The fetch fails as soon as its connection is reset, which ends the wait
	responder.ResetConnections();
	start = Clock::now();
	EXPECT_EQ(context->WaitForStapleData(std::chrono::seconds{5}), nullptr);
	EXPECT_LT(Elapsed(start), std::chrono::seconds{3});

	// No fetch runs during the retry backoff: the responder sees no connection, and the handshake does not wait
	cache.ScheduleFetchIfNeeded(context);
	start = Clock::now();
	EXPECT_EQ(context->WaitForStapleData(SHORT_WAIT), nullptr);
	EXPECT_LT(Elapsed(start), PROMPT);
	EXPECT_FALSE(responder.WaitForConnection(SHORT_WAIT));

	cache.Stop();
}

TEST(OcspCache, StopWaitsForRunningFetchAndStartsNoMore)
{
	SilentResponder responder;
	ASSERT_FALSE(responder.GetUrl().empty());

	Issuer issuer;
	issuer.cert			  = CreateCertificate(1, nullptr, nullptr, &issuer.key);
	const auto cert		  = CreateCertificate(2, &issuer, responder.GetUrl().c_str());
	const auto later_cert = CreateCertificate(3, &issuer, responder.GetUrl().c_str());
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	ASSERT_NE(issuer.cert, nullptr);
	ASSERT_NE(cert, nullptr);
	ASSERT_NE(later_cert, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_EQ(::X509_STORE_add_cert(::SSL_CTX_get_cert_store(ssl_ctx.get()), issuer.cert.get()), 1);

	ov::OcspCache cache;
	const auto context = cache.ContextForCert(ssl_ctx.get(), cert.get());

	cache.ScheduleFetchIfNeeded(context);
	ASSERT_TRUE(responder.WaitForConnection(std::chrono::seconds{5}));

	std::thread resetter([&responder]() {
		std::this_thread::sleep_for(SHORT_WAIT);
		responder.ResetConnections();
	});

	// Returns only after the running fetch has ended
	const auto start = Clock::now();
	cache.Stop();
	EXPECT_GE(Elapsed(start), SHORT_WAIT - WAIT_SLACK);
	resetter.join();

	// A certificate needing a fetch gets none after the stop: no connection, and the handshake does not wait
	const auto later_context = cache.ContextForCert(ssl_ctx.get(), later_cert.get());
	ASSERT_TRUE(later_context->IsStatusRequestEnabled());

	cache.ScheduleFetchIfNeeded(later_context);

	const auto later_start = Clock::now();
	EXPECT_EQ(later_context->WaitForStapleData(SHORT_WAIT), nullptr);
	EXPECT_LT(Elapsed(later_start), PROMPT);
	EXPECT_FALSE(responder.WaitForConnection(SHORT_WAIT));
}

TEST(OcspCache, FetchManagerRunsOnlyWhileMustStapleContextsLive)
{
	SilentResponder responder;
	ASSERT_FALSE(responder.GetUrl().empty());

	Issuer issuer;
	issuer.cert		= CreateCertificate(1, nullptr, nullptr, &issuer.key);
	const auto cert = CreateCertificate(2, &issuer, responder.GetUrl().c_str());
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	ASSERT_NE(issuer.cert, nullptr);
	ASSERT_NE(cert, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_EQ(::X509_STORE_add_cert(::SSL_CTX_get_cert_store(ssl_ctx.get()), issuer.cert.get()), 1);
	ASSERT_TRUE(WaitForThreadCount("OCSPManager", 0));

	ov::OcspCache cache;
	auto context = cache.ContextForCert(ssl_ctx.get(), cert.get());

	// The first fetch starts the manager
	cache.ScheduleFetchIfNeeded(context);
	ASSERT_TRUE(WaitForThreadCount("OCSPManager", 1));

	// It stays while the context is alive, even after the fetch has ended
	ASSERT_TRUE(responder.WaitForConnection(std::chrono::seconds{5}));
	responder.ResetConnections();
	EXPECT_EQ(context->WaitForStapleData(std::chrono::seconds{5}), nullptr);
	std::this_thread::sleep_for(SHORT_WAIT);
	EXPECT_EQ(CountThreads("OCSPManager"), 1);

	// Releasing the last Must-Staple context ends it
	context.reset();
	EXPECT_TRUE(WaitForThreadCount("OCSPManager", 0));

	// A later Must-Staple certificate starts it again
	SilentResponder later_responder;
	ASSERT_FALSE(later_responder.GetUrl().empty());

	const auto later_cert = CreateCertificate(3, &issuer, later_responder.GetUrl().c_str());
	ASSERT_NE(later_cert, nullptr);

	const auto later_context = cache.ContextForCert(ssl_ctx.get(), later_cert.get());
	cache.ScheduleFetchIfNeeded(later_context);
	EXPECT_TRUE(WaitForThreadCount("OCSPManager", 1));

	ASSERT_TRUE(later_responder.WaitForConnection(std::chrono::seconds{5}));
	later_responder.ResetConnections();
	cache.Stop();
	EXPECT_TRUE(WaitForThreadCount("OCSPManager", 0));
}

TEST(OcspCache, MustStapleWithoutRequestStartsNoFetchManager)
{
	SilentResponder responder;
	ASSERT_FALSE(responder.GetUrl().empty());

	Issuer issuer;
	issuer.cert		= CreateCertificate(1, nullptr, nullptr, &issuer.key);
	const auto cert = CreateCertificate(2, &issuer, responder.GetUrl().c_str());
	// No issuer in the store, so the request cannot be built
	const SslCtxPtr ssl_ctx(::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free);
	ASSERT_NE(cert, nullptr);
	ASSERT_NE(ssl_ctx, nullptr);
	ASSERT_TRUE(WaitForThreadCount("OCSPManager", 0));

	ov::OcspCache cache;
	const auto context = cache.ContextForCert(ssl_ctx.get(), cert.get());
	ASSERT_TRUE(context->IsStatusRequestEnabled());

	cache.ScheduleFetchIfNeeded(context);
	std::this_thread::sleep_for(SHORT_WAIT);

	EXPECT_EQ(CountThreads("OCSPManager"), 0);
	EXPECT_FALSE(responder.WaitForConnection(std::chrono::milliseconds{0}));
}
