//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <arpa/inet.h>
#include <base/info/certificate.h>
#include <config/config.h>
#include <config/config_manager.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "hpack/decoder.h"
#include "protocol/http2/http2_frame.h"
#include "server/http2/http2_stream.h"
#include "server/http_default_interceptor.h"
#include "server/http_exchange.h"
#include "server/http_request.h"
#include "server/http_response.h"
#include "server/https_server.h"

namespace
{
	using http::prot::h2::Http2Frame;
	using Frame							 = std::pair<uint8_t, std::pair<uint8_t, std::string>>;	 // type, (flags, payload)

	constexpr uint8_t TYPE_DATA			 = 0x00;
	constexpr uint8_t TYPE_HEADERS		 = 0x01;
	constexpr uint8_t TYPE_RST_STREAM	 = 0x03;
	constexpr uint8_t TYPE_WINDOW_UPDATE = 0x08;
	constexpr uint8_t TYPE_SETTINGS		 = 0x04;
	constexpr uint8_t TYPE_PING			 = 0x06;
	constexpr uint8_t TYPE_GOAWAY		 = 0x07;
	constexpr uint8_t TYPE_CONTINUATION	 = 0x09;
	constexpr uint8_t FLAG_END_STREAM	 = 0x01;
	constexpr uint8_t FLAG_END_HEADERS	 = 0x04;
	constexpr uint8_t FLAG_PADDED		 = 0x08;
	constexpr uint8_t FLAG_PRIORITY		 = 0x20;
	constexpr size_t BODY_LIMIT			 = http::svr::DefaultInterceptor::DEFAULT_MAX_REQUEST_BODY_SIZE;
	constexpr size_t HEADER_LIST_LIMIT	 = http::svr::h2::Http2Request::MAX_HEADER_LIST_SIZE;
	constexpr size_t MAX_FRAME_PAYLOAD	 = http::prot::h2::Http2Frame::MAX_FRAME_PAYLOAD_SIZE;

	uint16_t FindFreePort()
	{
		const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in address{};
		address.sin_family				  = AF_INET;
		address.sin_addr.s_addr			  = htonl(INADDR_LOOPBACK);
		address.sin_port				  = 0;
		[[maybe_unused]] const auto bound = ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
		socklen_t length				  = sizeof(address);
		::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length);
		::close(fd);

		return ntohs(address.sin_port);
	}

	// Connects to `port` on the loopback address with 3 second send/receive timeouts, and returns -1 on failure
	int ConnectLoopback(uint16_t port)
	{
		const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
		{
			return -1;
		}

		sockaddr_in address{};
		address.sin_family		= AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port		= htons(port);

		timeval timeout{.tv_sec = 3, .tv_usec = 0};
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

		if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
		{
			::close(fd);
			return -1;
		}

		return fd;
	}

	// Every HTTP response reads the server config, so a minimal Server.xml has to be loaded first
	bool LoadServerConfig(const std::string &directory)
	{
		{
			std::ofstream out(std::filesystem::path(directory) / "Server.xml");
			out << "<Server version=\"8\">"
				<< "<Name>test</Name><Type>origin</Type><IP>*</IP><Bind></Bind>"
				<< "</Server>";
		}

		try
		{
			cfg::ConfigManager::GetInstance()->LoadConfigs(directory.c_str());
			return cfg::ConfigManager::GetInstance()->GetServer() != nullptr;
		}
		catch (const cfg::ConfigError &)
		{
			return false;
		}
	}

	// Writes a self-signed certificate for `localhost` and its private key
	// as `<file_prefix>cert.pem` and `<file_prefix>key.pem` in `directory`.
	// `key_type` is `EVP_PKEY_RSA` (2048 bits) or `EVP_PKEY_EC` (P-256).
	bool CreateSelfSignedCertificate(const std::string &directory, int key_type = EVP_PKEY_RSA, const std::string &file_prefix = "")
	{
		std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> key_context(EVP_PKEY_CTX_new_id(key_type, nullptr), EVP_PKEY_CTX_free);
		EVP_PKEY *generated_key = nullptr;
		if ((key_context == nullptr) ||
			(EVP_PKEY_keygen_init(key_context.get()) <= 0) ||
			((key_type == EVP_PKEY_RSA) && (EVP_PKEY_CTX_set_rsa_keygen_bits(key_context.get(), 2048) <= 0)) ||
			((key_type == EVP_PKEY_EC) && (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(key_context.get(), NID_X9_62_prime256v1) <= 0)) ||
			(EVP_PKEY_keygen(key_context.get(), &generated_key) <= 0))
		{
			return false;
		}
		std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(generated_key, EVP_PKEY_free);

		std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
		if (certificate == nullptr)
		{
			return false;
		}

		auto *name = X509_get_subject_name(certificate.get());
		if ((X509_set_version(certificate.get(), 2) != 1) ||
			(ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) != 1) ||
			(X509_gmtime_adj(X509_getm_notBefore(certificate.get()), 0) == nullptr) ||
			(X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 24 * 60 * 60) == nullptr) ||
			(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0) != 1) ||
			(X509_set_issuer_name(certificate.get(), name) != 1) ||
			(X509_set_pubkey(certificate.get(), key.get()) != 1) ||
			(X509_sign(certificate.get(), key.get(), EVP_sha256()) <= 0))
		{
			return false;
		}

		std::unique_ptr<FILE, decltype(&fclose)> key_file(fopen((directory + "/" + file_prefix + "key.pem").c_str(), "w"), fclose);
		std::unique_ptr<FILE, decltype(&fclose)> certificate_file(fopen((directory + "/" + file_prefix + "cert.pem").c_str(), "w"), fclose);

		return (key_file != nullptr) && (certificate_file != nullptr) &&
			   (PEM_write_PrivateKey(key_file.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1) &&
			   (PEM_write_X509(certificate_file.get(), certificate.get()) == 1);
	}

	// HPACK string literal without Huffman coding (RFC 7541 5.2)
	void AppendString(std::string &out, const std::string &value)
	{
		if (value.size() < 127)
		{
			out.push_back(static_cast<char>(value.size()));
		}
		else
		{
			out.push_back(127);
			auto rest = value.size() - 127;
			while (rest >= 128)
			{
				out.push_back(static_cast<char>((rest & 0x7F) | 0x80));
				rest >>= 7;
			}
			out.push_back(static_cast<char>(rest));
		}

		out += value;
	}

	// Literal field without indexing, new name
	std::string LiteralField(const std::string &name, const std::string &value)
	{
		std::string out(1, '\x00');
		AppendString(out, name);
		AppendString(out, value);
		return out;
	}

	// Literal field with incremental indexing, new name: the field becomes dynamic table index 62
	std::string IndexedLiteralField(const std::string &name, const std::string &value)
	{
		std::string out(1, '\x40');
		AppendString(out, name);
		AppendString(out, value);
		return out;
	}

	// :method, :scheme https, :path /, :authority
	std::string RequestFields(const std::string &method)
	{
		std::string out;
		if ((method == "GET") || (method == "POST"))
		{
			out.push_back(method == "POST" ? '\x83' : '\x82');
		}
		else
		{
			// Literal without indexing, indexed name (:method = 2)
			out.push_back('\x02');
			AppendString(out, method);
		}
		out.push_back('\x87');
		out.push_back('\x84');
		out.push_back('\x01');
		AppendString(out, "localhost");
		return out;
	}

	std::string MakeFrame(uint8_t type, uint8_t flags, uint32_t stream_id, const std::string &payload)
	{
		std::string out;
		out.push_back(static_cast<char>((payload.size() >> 16) & 0xFF));
		out.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
		out.push_back(static_cast<char>(payload.size() & 0xFF));
		out.push_back(static_cast<char>(type));
		out.push_back(static_cast<char>(flags));
		out.push_back(static_cast<char>((stream_id >> 24) & 0x7F));
		out.push_back(static_cast<char>((stream_id >> 16) & 0xFF));
		out.push_back(static_cast<char>((stream_id >> 8) & 0xFF));
		out.push_back(static_cast<char>(stream_id & 0xFF));
		return out + payload;
	}

	struct Reply
	{
		std::vector<Frame> frames;
		bool closed = false;

		bool Has(uint8_t type) const
		{
			for (const auto &frame : frames)
			{
				if (frame.first == type)
				{
					return true;
				}
			}
			return false;
		}

		size_t Count(uint8_t type) const
		{
			size_t count = 0;
			for (const auto &frame : frames)
			{
				count += (frame.first == type) ? 1 : 0;
			}
			return count;
		}

		// A `PING` that the client sent last is answered after every frame sent before it has been processed
		bool HasPingAck() const
		{
			for (const auto &frame : frames)
			{
				if ((frame.first == TYPE_PING) && ((frame.second.first & 0x1) != 0))
				{
					return true;
				}
			}
			return false;
		}

		// Error code of the first `RST_STREAM` frame, -1 if there is none
		int64_t RstStreamError() const
		{
			for (const auto &frame : frames)
			{
				if ((frame.first == TYPE_RST_STREAM) && (frame.second.second.size() >= 4))
				{
					const auto *payload = reinterpret_cast<const uint8_t *>(frame.second.second.data());
					return (static_cast<int64_t>(payload[0]) << 24) | (payload[1] << 16) | (payload[2] << 8) | payload[3];
				}
			}
			return -1;
		}

		// :status of the first `HEADERS` frame, 0 if there is none
		int Status() const
		{
			return status;
		}

		// Error code of the first `GOAWAY` frame, -1 if there is none
		int64_t GoAwayError() const
		{
			for (const auto &frame : frames)
			{
				if ((frame.first == TYPE_GOAWAY) && (frame.second.second.size() >= 8))
				{
					const auto *payload = reinterpret_cast<const uint8_t *>(frame.second.second.data());
					return (static_cast<int64_t>(payload[4]) << 24) | (payload[5] << 16) | (payload[6] << 8) | payload[7];
				}
			}
			return -1;
		}

		// Last stream id of the first `GOAWAY` frame, -1 if there is none
		int64_t GoAwayLastStreamId() const
		{
			for (const auto &frame : frames)
			{
				if ((frame.first == TYPE_GOAWAY) && (frame.second.second.size() >= 8))
				{
					const auto *payload = reinterpret_cast<const uint8_t *>(frame.second.second.data());
					return (static_cast<int64_t>(payload[0] & 0x7F) << 24) | (payload[1] << 16) | (payload[2] << 8) | payload[3];
				}
			}
			return -1;
		}

		int status = 0;
	};

	class Http2Client
	{
	public:
		~Http2Client()
		{
			if (_ssl != nullptr)
			{
				SSL_free(_ssl);
			}
			if (_context != nullptr)
			{
				SSL_CTX_free(_context);
			}
			if (_fd >= 0)
			{
				::close(_fd);
			}
		}

		bool Connect(uint16_t port)
		{
			_fd = ConnectLoopback(port);
			if (_fd < 0)
			{
				return false;
			}

			_context = SSL_CTX_new(TLS_client_method());
			SSL_CTX_set_alpn_protos(_context, reinterpret_cast<const unsigned char *>("\x02h2"), 3);
			_ssl = SSL_new(_context);
			SSL_set_tlsext_host_name(_ssl, "localhost");
			SSL_set_fd(_ssl, _fd);
			if (SSL_connect(_ssl) != 1)
			{
				return false;
			}

			const unsigned char *protocol = nullptr;
			unsigned int length			  = 0;
			SSL_get0_alpn_selected(_ssl, &protocol, &length);
			if ((length != 2) || (std::string(reinterpret_cast<const char *>(protocol), length) != "h2"))
			{
				return false;
			}

			return Send("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + MakeFrame(TYPE_SETTINGS, 0, 0, ""));
		}

		bool Send(const std::string &data)
		{
			for (size_t sent = 0; sent < data.size();)
			{
				const auto result = SSL_write(_ssl, data.data() + sent, static_cast<int>(data.size() - sent));
				if (result <= 0)
				{
					return false;
				}
				sent += result;
			}
			return true;
		}

		// Reads frames until the connection is closed, the read times out, or `stop` accepts a received frame
		Reply Receive(const std::function<bool(const Reply &)> &stop)
		{
			Reply reply;
			while (true)
			{
				std::string header(9, '\0');
				if (ReadExact(header) == false)
				{
					reply.closed = _eof;
					return reply;
				}

				const size_t length = (static_cast<uint8_t>(header[0]) << 16) | (static_cast<uint8_t>(header[1]) << 8) | static_cast<uint8_t>(header[2]);
				std::string payload(length, '\0');
				if (ReadExact(payload) == false)
				{
					reply.closed = _eof;
					return reply;
				}

				reply.frames.push_back({static_cast<uint8_t>(header[3]), {static_cast<uint8_t>(header[4]), payload}});
				if (static_cast<uint8_t>(header[3]) == TYPE_HEADERS)
				{
					// Every `HEADERS` frame is decoded so that the decoder keeps up with the server's dynamic table
					const auto status = DecodeStatus(payload);
					if (reply.status == 0)
					{
						reply.status = status;
					}
				}
				if (stop(reply))
				{
					return reply;
				}
			}
		}

	private:
		// The server's HPACK encoder keeps a dynamic table per connection, so one decoder serves all responses
		int DecodeStatus(const std::string &payload)
		{
			std::vector<http::hpack::HeaderField> fields;
			if (_decoder.Decode(std::make_shared<ov::Data>(payload.data(), payload.size()), fields) == false)
			{
				return -1;
			}

			for (const auto &field : fields)
			{
				if (field.GetName() == ":status")
				{
					return std::atoi(field.GetValue().CStr());
				}
			}

			return 0;
		}

		bool ReadExact(std::string &buffer)
		{
			for (size_t received = 0; received < buffer.size();)
			{
				const auto result = SSL_read(_ssl, buffer.data() + received, static_cast<int>(buffer.size() - received));
				if (result <= 0)
				{
					// A timeout leaves the connection open, anything else (FIN, RST, TLS alert) is a close
					const auto error = SSL_get_error(_ssl, result);
					_eof			 = (error != SSL_ERROR_WANT_READ) && (error != SSL_ERROR_WANT_WRITE) && (errno != EAGAIN);
					return false;
				}
				received += result;
			}
			return true;
		}

		int _fd			  = -1;
		SSL_CTX *_context = nullptr;
		SSL *_ssl		  = nullptr;
		bool _eof		  = false;
		http::hpack::Decoder _decoder;
	};

	// Whether the server closes a new TCP connection before the client sends anything
	bool IsClosedOnAccept(uint16_t port)
	{
		const auto fd = ConnectLoopback(port);
		if (fd < 0)
		{
			ADD_FAILURE() << "Could not connect to port " << port;
			return false;
		}

		char buffer		  = 0;
		const auto result = ::recv(fd, &buffer, 1, 0);
		const auto closed = (result == 0) || ((result < 0) && (errno == ECONNRESET));
		::close(fd);

		return closed;
	}

	// Counts the connections that `OnDisconnected()` finds in the connection list and releases
	class ReleaseCountingHttpsServer : public http::svr::HttpsServer
	{
	public:
		using http::svr::HttpsServer::HttpsServer;

		size_t GetReleasedCount() const
		{
			return _released_count.load();
		}

	protected:
		void OnDisconnected(const std::shared_ptr<ov::Socket> &remote, PhysicalPortDisconnectReason reason, const std::shared_ptr<const ov::Error> &error) override
		{
			if (FindClient(remote) != nullptr)
			{
				_released_count++;
			}

			http::svr::HttpsServer::OnDisconnected(remote, reason, error);
		}

	private:
		std::atomic<size_t> _released_count{0};
	};

	// Whether the server has released `count` connections in total within 3 seconds, and then has no connection left
	bool ReleasesConnections(const std::shared_ptr<ReleaseCountingHttpsServer> &server, size_t count)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while ((server->GetReleasedCount() < count) ||
			   (server->FindClient([](const std::shared_ptr<http::svr::HttpConnection> &) { return true; }) != nullptr))
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return server->GetReleasedCount() == count;
	}

	// Result of a TLS handshake: `cipher` is empty when the handshake failed
	struct HandshakeResult
	{
		std::string cipher;
		std::string version;
	};

	// Performs a TLS 1.2 handshake with `port` while offering only `cipher_list`, and closes the connection
	HandshakeResult TlsHandshake(uint16_t port, const char *cipher_list)
	{
		HandshakeResult result;

		const auto fd = ConnectLoopback(port);
		if (fd < 0)
		{
			return result;
		}

		std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
		if (context == nullptr)
		{
			::close(fd);
			return result;
		}

		SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION);
		SSL_CTX_set_max_proto_version(context.get(), TLS1_2_VERSION);
		if (SSL_CTX_set_cipher_list(context.get(), cipher_list) == 1)
		{
			std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(context.get()), SSL_free);
			if (ssl != nullptr)
			{
				SSL_set_tlsext_host_name(ssl.get(), "localhost");
				SSL_set_fd(ssl.get(), fd);
				if (SSL_connect(ssl.get()) == 1)
				{
					result.cipher  = SSL_get_cipher_name(ssl.get());
					result.version = SSL_get_version(ssl.get());
				}
			}
		}

		::close(fd);
		return result;
	}

	// Provides the self-signed certificate and the loaded server config that an `HttpsServer` test needs
	class HttpsTestBase : public ::testing::Test
	{
	protected:
		// File name prefix of the ECDSA certificate, which `CreateTestCertificate()` loads
		static constexpr const char *EC_FILE_PREFIX = "ec_";

		// Generating an RSA key takes a while, so the certificates are created once for each suite
		static void SetUpTestSuite()
		{
			char directory[] = "/tmp/ome_https_test_cert_XXXXXX";
			ASSERT_NE(::mkdtemp(directory), nullptr);
			_certificate_directory = directory;

			ASSERT_TRUE(CreateSelfSignedCertificate(_certificate_directory));
			ASSERT_TRUE(CreateSelfSignedCertificate(_certificate_directory, EVP_PKEY_EC, EC_FILE_PREFIX));
		}

		static void TearDownTestSuite()
		{
			std::filesystem::remove_all(_certificate_directory);
			_certificate_directory.clear();
		}

		static std::shared_ptr<const info::Certificate> CreateTestCertificate(const std::string &file_prefix = "")
		{
			Json::Value tls_json;
			tls_json["certPath"] = _certificate_directory + "/" + file_prefix + "cert.pem";
			tls_json["keyPath"]	 = _certificate_directory + "/" + file_prefix + "key.pem";
			cfg::cmn::Tls tls;
			tls.SetItemName(cfg::ItemName("TLS"));
			tls.FromJson(tls_json);

			return info::Certificate::CreateCertificate("test", {"*"}, tls);
		}

		void SetUp() override
		{
			char directory[] = "/tmp/ome_https_test_XXXXXX";
			ASSERT_NE(::mkdtemp(directory), nullptr);
			_directory = directory;

			ASSERT_TRUE(LoadServerConfig(_directory));
		}

		void TearDown() override
		{
			std::filesystem::remove_all(_directory);
		}

		// Starts `server` on a free port kept in `_port`, with `certificate` unless it is nullptr
		void StartServer(const std::shared_ptr<http::svr::HttpsServer> &server, const std::shared_ptr<const info::Certificate> &certificate)
		{
			_port = FindFreePort();
			if (certificate != nullptr)
			{
				ASSERT_EQ(server->InsertCertificate(certificate), nullptr);
			}
			ASSERT_TRUE(server->Start(ov::SocketAddress::CreateAndGetFirst("127.0.0.1", _port), 1, true));
		}

	protected:
		inline static std::string _certificate_directory;
		std::string _directory;
		uint16_t _port = 0;
	};

	class Http2LimitTest : public HttpsTestBase
	{
	protected:
		void SetUp() override
		{
			ASSERT_NO_FATAL_FAILURE(HttpsTestBase::SetUp());

			auto certificate = CreateTestCertificate();
			ASSERT_NE(certificate, nullptr);

			_server = std::make_shared<http::svr::HttpsServer>("Http2LimitTest", "Http2LimitTest");
			ASSERT_NO_FATAL_FAILURE(StartServer(_server, certificate));

			auto interceptor = std::make_shared<http::svr::DefaultInterceptor>();
			auto handler	 = [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
				const auto body = exchange->GetRequest()->GetRequestBody();
				_handler_body_size.store((body != nullptr) ? body->GetLength() : 0);
				_handler_calls++;
				exchange->GetResponse()->SetStatusCode(http::StatusCode::OK);
				return http::svr::NextHandler::DoNotCall;
			};
			interceptor->Register(http::Method::Post, R"(.+)", handler);
			interceptor->Register(http::Method::Get, R"(.+)", handler);
			// A deferred request is answered later by another thread, so its stream stays open
			interceptor->Register(http::Method::Put, R"(.+)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
				{
					std::lock_guard lock(_deferred_exchange_guard);
					_deferred_exchange = exchange;
				}
				_deferred_calls++;
				return http::svr::NextHandler::DoNotCallAndDoNotResponse;
			});
			ASSERT_TRUE(_server->AddInterceptor(interceptor));
		}

		void TearDown() override
		{
			{
				std::lock_guard lock(_deferred_exchange_guard);
				_deferred_exchange.reset();
			}

			if (_server != nullptr)
			{
				_server->Stop();
			}
			HttpsTestBase::TearDown();
		}

		static bool HasStatusAndRst(const Reply &reply)
		{
			return reply.Has(TYPE_HEADERS) && reply.Has(TYPE_RST_STREAM);
		}

		static bool HasStatus(const Reply &reply)
		{
			return reply.Has(TYPE_HEADERS);
		}

		static bool HasPingAck(const Reply &reply)
		{
			return reply.HasPingAck();
		}

		// Sends a `PING`, which the server answers only after it has handled every frame sent before
		static std::string Ping()
		{
			return MakeFrame(TYPE_PING, 0, 0, std::string(8, 'p'));
		}

		static bool Never(const Reply &)
		{
			return false;
		}

		std::shared_ptr<http::svr::HttpsServer> _server;
		std::atomic<size_t> _handler_body_size{0};
		std::atomic<size_t> _handler_calls{0};
		std::atomic<size_t> _deferred_calls{0};
		// The exchange of the last deferred request, which a publisher releases later
		std::mutex _deferred_exchange_guard;
		std::shared_ptr<http::svr::HttpExchange> _deferred_exchange;
	};

	class HttpsAcceptTest : public HttpsTestBase
	{
	protected:
		void SetUp() override
		{
			ASSERT_NO_FATAL_FAILURE(HttpsTestBase::SetUp());

			_server = std::make_shared<ReleaseCountingHttpsServer>("HttpsAcceptTest", "HttpsAcceptTest");
		}

		void TearDown() override
		{
			if (_server != nullptr)
			{
				_server->Stop();
			}
			// The accept gate is process-wide, so it is restored even when a test fails before enabling it again
			http::svr::HttpsServer::SetAcceptEnabled(true);
			HttpsTestBase::TearDown();
		}

	protected:
		std::shared_ptr<ReleaseCountingHttpsServer> _server;
	};

	// Serves HTTPS with HTTP/2 disabled, so the TLS version is capped at 1.2
	class TlsCipherTest : public HttpsTestBase
	{
	protected:
		// `InsertCertificate()` reads the HTTP/2 setting that `Start()` applies, so the server starts first
		void StartHttp1Server(const std::string &certificate_file_prefix = "")
		{
			auto certificate = CreateTestCertificate(certificate_file_prefix);
			ASSERT_NE(certificate, nullptr);

			_server = std::make_shared<http::svr::HttpsServer>("TlsCipherTest", "TlsCipherTest");
			_port	= FindFreePort();
			ASSERT_TRUE(_server->Start(ov::SocketAddress::CreateAndGetFirst("127.0.0.1", _port), 1, false));
			ASSERT_FALSE(_server->IsHttp2Enabled());
			ASSERT_EQ(_server->InsertCertificate(certificate), nullptr);
		}

		void TearDown() override
		{
			if (_server != nullptr)
			{
				_server->Stop();
			}
			HttpsTestBase::TearDown();
		}

	protected:
		std::shared_ptr<http::svr::HttpsServer> _server;
	};
}  // namespace

TEST_F(Http2LimitTest, AcceptsBodyWithinLimit)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields = RequestFields("POST") + LiteralField("content-length", "1024");
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, fields)));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_DATA, FLAG_END_STREAM, 1, std::string(1024, 'A'))));

	const auto reply = client.Receive(HasStatus);
	EXPECT_EQ(reply.Status(), 200);
	EXPECT_EQ(_handler_body_size.load(), 1024u);
}

// The declared `Content-Length` alone is enough to answer `413` and reset the stream, without waiting for the body.
TEST_F(Http2LimitTest, RejectsDeclaredContentLengthOverLimit)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields = RequestFields("POST") + LiteralField("content-length", std::to_string(BODY_LIMIT + 1));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, fields)));

	const auto reply = client.Receive(HasStatusAndRst);
	EXPECT_EQ(reply.Status(), 413);
	EXPECT_TRUE(reply.Has(TYPE_RST_STREAM));
	EXPECT_EQ(_handler_calls.load(), 0u);
}

// No `Content-Length`: the limit is enforced on the `DATA` frames received so far.
TEST_F(Http2LimitTest, RejectsDataOverLimitWithoutContentLength)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST"))));

	const std::string chunk(MAX_FRAME_PAYLOAD, 'A');
	for (size_t sent = 0; sent <= BODY_LIMIT; sent += chunk.size())
	{
		if (client.Send(MakeFrame(TYPE_DATA, 0, 1, chunk)) == false)
		{
			break;
		}
	}

	const auto reply = client.Receive(HasStatusAndRst);
	EXPECT_EQ(reply.Status(), 413);
	EXPECT_TRUE(reply.Has(TYPE_RST_STREAM));
	EXPECT_EQ(_handler_calls.load(), 0u);
}

// After the rejection the same connection keeps serving new streams.
TEST_F(Http2LimitTest, ConnectionSurvivesRejectedStream)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto too_large = RequestFields("POST") + LiteralField("content-length", std::to_string(BODY_LIMIT + 1));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, too_large)));
	EXPECT_EQ(client.Receive(HasStatusAndRst).Status(), 413);

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET"))));
	const auto reply = client.Receive(HasStatus);
	EXPECT_EQ(reply.Status(), 200);
	EXPECT_EQ(_handler_calls.load(), 1u);
}

// A header block built from `HEADERS` plus `CONTINUATION` frames can outgrow `SETTINGS_MAX_HEADER_LIST_SIZE`.
// The connection is then closed before the whole block is sent.
TEST_F(Http2LimitTest, ClosesConnectionOnHeaderBlockOverLimit)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, 0, 1, RequestFields("GET"))));

	// Each fragment is one literal field of almost a full frame
	const auto fragment = LiteralField("x-a", std::string(MAX_FRAME_PAYLOAD - 100, 'A'));
	size_t sent			= 0;
	bool send_failed	= false;
	for (; sent <= HEADER_LIST_LIMIT * 4; sent += fragment.size())
	{
		if (client.Send(MakeFrame(TYPE_CONTINUATION, 0, 1, fragment)) == false)
		{
			send_failed = true;
			break;
		}
	}

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed || send_failed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::EnhanceYourCalm));
	EXPECT_FALSE(reply.Has(TYPE_HEADERS));
	EXPECT_EQ(_handler_calls.load(), 0u);
}

// A small block that expands past the limit through the dynamic table is rejected on the decoded size.
TEST_F(Http2LimitTest, ClosesConnectionOnDecodedHeaderListOverLimit)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// A 4000 byte field in the dynamic table (default table size 4096) referenced by one byte each
	const std::string big_value(4000, 'B');
	auto first = RequestFields("GET") + IndexedLiteralField("x-big", big_value);
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, first)));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);

	const size_t references = HEADER_LIST_LIMIT / 4000 + 8;
	auto second				= RequestFields("GET") + std::string(references, '\xBE');  // index 62
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, second)));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::EnhanceYourCalm));
	EXPECT_EQ(_handler_calls.load(), 1u);
}

TEST_F(Http2LimitTest, ClosesConnectionOnFrameLargerThanMaxFrameSize)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// Only the header of a frame that declares one byte more than the default `SETTINGS_MAX_FRAME_SIZE` is needed
	const auto frame = MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, std::string(MAX_FRAME_PAYLOAD + 1, 'A'));
	client.Send(frame.substr(0, 9));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::FrameSizeError));
}

// Streams that are never finished stay open, so the 101st one is over the advertised `SETTINGS_MAX_CONCURRENT_STREAMS`.
// It is refused without closing the connection, and a slot becomes free again when the peer cancels a stream.
TEST_F(Http2LimitTest, RefusesStreamOverConcurrentLimit)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields  = RequestFields("POST") + LiteralField("content-length", "10");
	uint32_t stream_id = 1;
	for (uint32_t i = 0; i < http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS; i++, stream_id += 2)
	{
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, stream_id, fields)));
	}

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, stream_id, RequestFields("GET"))));
	ASSERT_TRUE(client.Send(Ping()));

	const auto refused = client.Receive(HasPingAck);
	EXPECT_FALSE(refused.closed);
	EXPECT_EQ(refused.RstStreamError(), static_cast<int64_t>(Http2Frame::ErrorCode::RefusedStream));
	EXPECT_FALSE(refused.Has(TYPE_HEADERS));
	EXPECT_EQ(_handler_calls.load(), 0u);

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_RST_STREAM, 0, 1, std::string("\x00\x00\x00\x08", 4))));
	stream_id += 2;
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, stream_id, RequestFields("GET"))));
	ASSERT_TRUE(client.Send(Ping()));

	const auto served = client.Receive(HasPingAck);
	EXPECT_FALSE(served.closed);
	EXPECT_EQ(served.Status(), 200);
}

// Refused streams leave the stream map, so refusing them again and again never closes the connection.
TEST_F(Http2LimitTest, KeepsConnectionWhenManyStreamsAreRefused)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields  = RequestFields("POST") + LiteralField("content-length", "10");
	uint32_t stream_id = 1;
	for (uint32_t i = 0; i < http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS * 3; i++, stream_id += 2)
	{
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, stream_id, fields)));
	}
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Count(TYPE_RST_STREAM), http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS * 2);
}

// While a header block is open, the next frame must be a `CONTINUATION` of the same stream (RFC 9113 6.2, 6.10).
TEST_F(Http2LimitTest, ClosesConnectionOnOtherFrameWhileHeaderBlockIsOpen)
{
	const std::vector<std::string> interleaved_frames = {
		MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET")),
		MakeFrame(TYPE_HEADERS, 0, 3, RequestFields("GET")),
		MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 3, LiteralField("x-other", "1")),
		MakeFrame(TYPE_DATA, FLAG_END_STREAM, 1, "a"),
		MakeFrame(TYPE_WINDOW_UPDATE, 0, 0, std::string("\x00\x00\x00\x01", 4)),
		Ping()};

	for (const auto &frame : interleaved_frames)
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, 0, 1, RequestFields("GET"))));
		ASSERT_TRUE(client.Send(frame));

		const auto reply = client.Receive(Never);
		EXPECT_TRUE(reply.closed);
		EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
		EXPECT_EQ(_handler_calls.load(), 0u);
	}
}

// Trailers that arrive after the stream was rejected are decoded for the HPACK state and then dropped.
TEST_F(Http2LimitTest, IgnoresTrailersAfterRejection)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto too_large = RequestFields("POST") + LiteralField("content-length", std::to_string(BODY_LIMIT + 1));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, too_large)));
	EXPECT_EQ(client.Receive(HasStatusAndRst).Status(), 413);

	// The trailer adds a dynamic table entry that the next request refers to as index 62
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, IndexedLiteralField("x-trailer", "1"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET") + std::string(1, '\xBE'))));
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Count(TYPE_HEADERS), 1u);
	EXPECT_EQ(reply.Status(), 200);
	EXPECT_EQ(_handler_calls.load(), 1u);
}

// Request trailers on a live stream end the request and keep the HPACK state of the connection.
TEST_F(Http2LimitTest, AcceptsRequestTrailers)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_DATA, 0, 1, "abcd")));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, IndexedLiteralField("x-trailer", "1"))));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);
	EXPECT_EQ(_handler_body_size.load(), 4u);

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET") + std::string(1, '\xBE'))));
	const auto reply = client.Receive(HasStatus);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Status(), 200);
	EXPECT_EQ(_handler_calls.load(), 2u);
}

// A stream id that is not greater than every id used before belongs to a closed stream and is not handled again.
TEST_F(Http2LimitTest, IgnoresStreamIdsThatDoNotIncrease)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 5, RequestFields("GET"))));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 7, RequestFields("GET"))));
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Count(TYPE_HEADERS), 1u);
	EXPECT_EQ(_handler_calls.load(), 2u);
}

// A literal field with an empty value is valid HPACK (RFC 7541 5.2).
TEST_F(Http2LimitTest, AcceptsEmptyHeaderValue)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields = RequestFields("GET") + LiteralField("x-empty", "");
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, fields)));

	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);
}

// A dynamic table size update to 0 clears the table and is valid (RFC 7541 6.3).
TEST_F(Http2LimitTest, AcceptsDynamicTableSizeUpdateToZero)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto fields = std::string(1, '\x20') + RequestFields("GET");
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, fields)));

	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);
}

// The advertised `SETTINGS_HEADER_TABLE_SIZE` is 65536: that size is accepted and one byte more is a compression error.
TEST_F(Http2LimitTest, ChecksDynamicTableSizeUpdateAgainstAdvertisedSize)
{
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		// 0b001 11111, then 65536 - 31 = 65505 as an HPACK integer continuation
		const auto fields = std::string("\x3F\xE1\xFF\x03", 4) + RequestFields("GET");
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, fields)));
		EXPECT_EQ(client.Receive(HasStatus).Status(), 200);
	}

	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		const auto fields = std::string("\x3F\xE2\xFF\x03", 4) + RequestFields("GET");
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, fields)));

		const auto reply = client.Receive(Never);
		EXPECT_TRUE(reply.closed);
		EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::CompressionError));
	}
}

// Frames of streams that are already closed do not take a slot of the concurrent stream limit.
TEST_F(Http2LimitTest, IgnoresFramesOfClosedStreams)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, RequestFields("GET"))));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);

	const std::string window_update("\x00\x00\x00\x01", 4);
	const std::string rst_stream("\x00\x00\x00\x08", 4);
	for (uint32_t i = 0; i < http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS * 2; i++)
	{
		// Each id gets only one frame, so no frame of a stream that was just opened can release it
		ASSERT_TRUE(client.Send(MakeFrame(((i % 2) == 0) ? TYPE_WINDOW_UPDATE : TYPE_RST_STREAM, 0, 3 + i * 2, ((i % 2) == 0) ? window_update : rst_stream)));
	}

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1001, RequestFields("GET"))));
	const auto reply = client.Receive(HasStatus);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Status(), 200);
}

// Rejected uploads and streams the peer resets leave the stream map, so they never reach the stream limit.
TEST_F(Http2LimitTest, ReleasesRejectedAndResetStreams)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	const auto too_large = RequestFields("POST") + LiteralField("content-length", std::to_string(BODY_LIMIT + 1));
	const auto small	 = RequestFields("POST") + LiteralField("content-length", "10");
	const std::string rst_stream("\x00\x00\x00\x08", 4);

	uint32_t stream_id = 1;
	for (uint32_t i = 0; i < http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS + 20; i++, stream_id += 2)
	{
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, stream_id, too_large)));
	}
	for (uint32_t i = 0; i < http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS + 20; i++, stream_id += 2)
	{
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, stream_id, small)));
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_RST_STREAM, 0, stream_id, rst_stream)));
	}

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, stream_id, RequestFields("GET"))));

	// The last `HEADERS` frame of the reply belongs to the GET
	const auto reply = client.Receive([](const Reply &reply) {
		size_t count = 0;
		for (const auto &frame : reply.frames)
		{
			count += (frame.first == TYPE_HEADERS) ? 1 : 0;
		}
		return count >= http::svr::h2::HttpStream::MAX_CONCURRENT_STREAMS + 20 + 1;
	});
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(_handler_calls.load(), 1u);
}

// A request whose answer is deferred keeps its stream open, and a stray trailer block or payload must not complete it again.
TEST_F(Http2LimitTest, DoesNotCompleteDeferredRequestTwice)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, RequestFields("PUT"))));
	ASSERT_TRUE(client.Send(Ping()));
	EXPECT_TRUE(client.Receive(HasPingAck).HasPingAck());
	EXPECT_EQ(_deferred_calls.load(), 1u);

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, IndexedLiteralField("x-trailer", "1"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_DATA, FLAG_END_STREAM, 1, "abcd")));
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(_deferred_calls.load(), 1u);
}

// The `GOAWAY` of a connection level error reports the highest stream the peer has opened.
TEST_F(Http2LimitTest, GoAwayReportsHighestOpenedStream)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 5, RequestFields("GET"))));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);

	const auto frame = MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 7, std::string(MAX_FRAME_PAYLOAD + 1, 'A'));
	client.Send(frame.substr(0, 9));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::FrameSizeError));
	EXPECT_EQ(reply.GoAwayLastStreamId(), 5);
}

// A `content-length` that is not a decimal number leaves the length of the body unknown.
TEST_F(Http2LimitTest, RejectsInvalidContentLength)
{
	for (const auto *value : {"abc", "-1", "18446744073709551616"})
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", value))));

		const auto reply = client.Receive(HasStatusAndRst);
		EXPECT_EQ(reply.Status(), 400) << value;
		EXPECT_TRUE(reply.Has(TYPE_RST_STREAM)) << value;
	}

	EXPECT_EQ(_handler_calls.load(), 0u);
}

// A `HEADERS` frame that cannot be parsed loses its header block, so the connection cannot go on.
TEST_F(Http2LimitTest, ClosesConnectionOnMalformedHeadersFrame)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// The payload is the pad length octet alone, and it claims 5 octets of padding
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM | FLAG_PADDED, 1, std::string("\x05", 1))));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
}

// When the failing stream is not the newest one, the `GOAWAY` still reports the streams opened after it.
TEST_F(Http2LimitTest, GoAwayKeepsNewerStreamsOfOlderFailingStream)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// Stream 1 stays open for a body, and stream 3 is handled completely meanwhile
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 3, RequestFields("GET"))));
	EXPECT_EQ(client.Receive(HasStatus).Status(), 200);

	// The trailer block of stream 1 outgrows the limit
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, 0, 1, "")));
	const std::string fragment(MAX_FRAME_PAYLOAD, 'A');
	for (size_t sent = 0; sent <= HEADER_LIST_LIMIT; sent += fragment.size())
	{
		if (client.Send(MakeFrame(TYPE_CONTINUATION, 0, 1, fragment)) == false)
		{
			break;
		}
	}

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::EnhanceYourCalm));
	EXPECT_EQ(reply.GoAwayLastStreamId(), 3);
}

// Frames that belong to a stream are a protocol error on the control stream (id 0), which must not run a request.
TEST_F(Http2LimitTest, ClosesConnectionOnStreamFrameOfControlStream)
{
	for (const auto type : {TYPE_HEADERS, TYPE_DATA, TYPE_RST_STREAM})
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		const auto payload = (type == TYPE_HEADERS) ? RequestFields("GET") : std::string("\x00\x00\x00\x08", 4);
		ASSERT_TRUE(client.Send(MakeFrame(type, FLAG_END_HEADERS | FLAG_END_STREAM, 0, payload)));

		const auto reply = client.Receive(Never);
		EXPECT_TRUE(reply.closed) << static_cast<int>(type);
		EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError)) << static_cast<int>(type);
	}

	EXPECT_EQ(_handler_calls.load(), 0u);
}

// The fragment of a `CONTINUATION` frame without an open header block is lost, and so is the `HPACK` state.
TEST_F(Http2LimitTest, ClosesConnectionOnContinuationWithoutHeaderBlock)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// Unknown stream
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 1, RequestFields("GET"))));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
}

TEST_F(Http2LimitTest, ClosesConnectionOnContinuationAfterEndHeaders)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	// The request of stream 1 stays open, so its header block has already ended
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 1, LiteralField("x-late", "1"))));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
}

// The pad length of a `DATA` frame must fit in the payload, or the frame has no data to hand to the request.
TEST_F(Http2LimitTest, ClosesConnectionOnDataFrameWithPaddingLargerThanPayload)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
	// The payload is the pad length octet alone, and it claims 2 octets of padding
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_DATA, FLAG_PADDED, 1, std::string("\x02", 1))));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
	EXPECT_EQ(_handler_calls.load(), 0u);
}

// The server may have acted on a stream that was already dispatched, so the `GOAWAY` does not report it as unprocessed.
TEST_F(Http2LimitTest, GoAwayKeepsDispatchedStreamOfFailingContinuation)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 1, LiteralField("x-late", "1"))));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
	EXPECT_EQ(reply.GoAwayLastStreamId(), 1);
}

// Two different `content-length` values leave the length of the body unknown, wherever the second one is.
TEST_F(Http2LimitTest, RejectsConflictingContentLength)
{
	for (const auto *second : {"abc", "5"})
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		const auto fields = RequestFields("POST") + LiteralField("content-length", "0") + LiteralField("content-length", second);
		ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, fields)));

		const auto reply = client.Receive(HasStatusAndRst);
		EXPECT_EQ(reply.Status(), 400) << second;
		EXPECT_TRUE(reply.Has(TYPE_RST_STREAM)) << second;
	}

	EXPECT_EQ(_handler_calls.load(), 0u);
}

// An empty `DATA` frame that only carries `END_STREAM` ends the request.
TEST_F(Http2LimitTest, AcceptsEmptyDataFrameThatEndsStream)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_DATA, FLAG_END_STREAM, 1, "")));

	const auto reply = client.Receive(HasStatus);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Status(), 200);
	EXPECT_EQ(_handler_calls.load(), 1u);
}

// A header block may end with an empty `CONTINUATION` frame.
TEST_F(Http2LimitTest, AcceptsEmptyContinuationFrameThatEndsHeaderBlock)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_STREAM, 1, RequestFields("GET"))));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 1, "")));

	const auto reply = client.Receive(HasStatus);
	EXPECT_FALSE(reply.closed);
	EXPECT_EQ(reply.Status(), 200);
}

// A `HEADERS` frame with an empty header block is legal at the frame level, so it does not close the connection.
TEST_F(Http2LimitTest, KeepsConnectionOnEmptyHeadersFrame)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, "")));
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_TRUE(reply.HasPingAck());
}

// An exchange that is released after its stream was reset must not remove a later stream that reuses the id.
TEST_F(Http2LimitTest, ReleaseOfResetStreamKeepsStreamWithSameId)
{
	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_END_STREAM, 1, RequestFields("PUT"))));
	ASSERT_TRUE(client.Send(Ping()));
	EXPECT_TRUE(client.Receive(HasPingAck).HasPingAck());
	ASSERT_EQ(_deferred_calls.load(), 1u);

	// The reset releases the stream, but the publisher still holds the exchange
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_RST_STREAM, 0, 1, std::string("\x00\x00\x00\x08", 4))));

	// Late `HEADERS` with the same id open an unfinished header block of a stream that is only decoded and dropped
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, 0, 1, RequestFields("GET"))));

	std::shared_ptr<http::svr::HttpExchange> exchange;
	{
		std::lock_guard lock(_deferred_exchange_guard);
		exchange = _deferred_exchange;
	}
	ASSERT_NE(exchange, nullptr);

	// Nothing but a `CONTINUATION` may follow an open header block, so the test cannot ping to learn when the server has handled the `HEADERS`.
	// `Release()` is repeated instead, which keeps it harmless to call again, so that some call runs after that.
	for (int i = 0; i < 20; i++)
	{
		exchange->Release();
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	ASSERT_TRUE(client.Send(MakeFrame(TYPE_CONTINUATION, FLAG_END_HEADERS, 1, "")));
	ASSERT_TRUE(client.Send(Ping()));

	const auto reply = client.Receive(HasPingAck);
	EXPECT_FALSE(reply.closed);
	EXPECT_TRUE(reply.HasPingAck());
}

// A padded `HEADERS` or `DATA` frame needs its pad length octet, and a `HEADERS` frame with the `PRIORITY` flag needs 5 more octets.
TEST_F(Http2LimitTest, ClosesConnectionOnFrameShorterThanItsFlagsRequire)
{
	for (const auto type : {TYPE_HEADERS, TYPE_DATA})
	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));

		if (type == TYPE_DATA)
		{
			ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS, 1, RequestFields("POST") + LiteralField("content-length", "4"))));
		}

		ASSERT_TRUE(client.Send(MakeFrame(type, FLAG_PADDED, 1, "")));

		const auto reply = client.Receive(Never);
		EXPECT_TRUE(reply.closed) << static_cast<int>(type);
		EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError)) << static_cast<int>(type);
	}

	Http2Client client;
	ASSERT_TRUE(client.Connect(_port));
	ASSERT_TRUE(client.Send(MakeFrame(TYPE_HEADERS, FLAG_END_HEADERS | FLAG_PRIORITY, 1, "")));

	const auto reply = client.Receive(Never);
	EXPECT_TRUE(reply.closed);
	EXPECT_EQ(reply.GoAwayError(), static_cast<int64_t>(Http2Frame::ErrorCode::ProtocolError));
	EXPECT_EQ(_handler_calls.load(), 0u);
}

TEST_F(HttpsAcceptTest, ClosesConnectionOnServerWithoutCertificate)
{
	ASSERT_NO_FATAL_FAILURE(StartServer(_server, nullptr));

	EXPECT_TRUE(IsClosedOnAccept(_port));
	EXPECT_TRUE(ReleasesConnections(_server, 1));
}

TEST_F(HttpsAcceptTest, ClosesConnectionAfterLastCertificateIsRemoved)
{
	const auto certificate = CreateTestCertificate();
	ASSERT_NE(certificate, nullptr);
	ASSERT_NO_FATAL_FAILURE(StartServer(_server, certificate));

	{
		Http2Client client;
		ASSERT_TRUE(client.Connect(_port));
	}

	ASSERT_EQ(_server->RemoveCertificate(certificate), nullptr);

	EXPECT_TRUE(IsClosedOnAccept(_port));
	// The count includes the connection the client above closed
	EXPECT_TRUE(ReleasesConnections(_server, 2));
}

TEST_F(HttpsAcceptTest, ClosesConnectionWhileAcceptIsDisabled)
{
	const auto certificate = CreateTestCertificate();
	ASSERT_NE(certificate, nullptr);
	ASSERT_NO_FATAL_FAILURE(StartServer(_server, certificate));

	http::svr::HttpsServer::SetAcceptEnabled(false);

	EXPECT_TRUE(IsClosedOnAccept(_port));
	EXPECT_TRUE(ReleasesConnections(_server, 1));

	http::svr::HttpsServer::SetAcceptEnabled(true);

	Http2Client client;
	EXPECT_TRUE(client.Connect(_port));
}

// A client that offers only ECDHE suites connects to an RSA certificate and gets forward secrecy.
TEST_F(TlsCipherTest, RsaCertificateAcceptsEcdheOnlyClient)
{
	ASSERT_NO_FATAL_FAILURE(StartHttp1Server());

	const auto result = TlsHandshake(_port, "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384");
	EXPECT_EQ(result.version, "TLSv1.2");
	EXPECT_EQ(result.cipher.rfind("ECDHE-RSA-", 0), 0u) << result.cipher;
}

// An ECDSA certificate can only be used with ECDSA suites, which the server has to offer.
TEST_F(TlsCipherTest, EcdsaCertificateAcceptsTls12Client)
{
	ASSERT_NO_FATAL_FAILURE(StartHttp1Server(EC_FILE_PREFIX));

	const auto result = TlsHandshake(_port, "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384");
	EXPECT_EQ(result.version, "TLSv1.2");
	EXPECT_EQ(result.cipher.rfind("ECDHE-ECDSA-", 0), 0u) << result.cipher;
}

// A legacy client that offers only the RSA key exchange suite still connects.
TEST_F(TlsCipherTest, RsaCertificateAcceptsLegacyRsaKeyExchangeClient)
{
	ASSERT_NO_FATAL_FAILURE(StartHttp1Server());

	const auto result = TlsHandshake(_port, "AES128-SHA");
	EXPECT_EQ(result.version, "TLSv1.2");
	EXPECT_EQ(result.cipher, "AES128-SHA");
}

// A cipher list that matches no suite makes the context creation fail with an error.
TEST_F(HttpsTestBase, ServerContextFailsWhenCipherListMatchesNoSuite)
{
	auto certificate = CreateTestCertificate();
	ASSERT_NE(certificate, nullptr);

	std::shared_ptr<const ov::Error> error;
	auto tls_context = ov::TlsContext::CreateServerContext(
		ov::TlsMethod::Tls, certificate->GetCertificate(), "NO-SUCH-CIPHER", false, false, nullptr, &error);

	EXPECT_EQ(tls_context, nullptr);
	EXPECT_NE(error, nullptr);
}
