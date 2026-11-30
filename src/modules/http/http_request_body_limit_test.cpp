//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <arpa/inet.h>
#include <config/config.h>
#include <config/config_manager.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "server/http_default_interceptor.h"
#include "server/http_exchange.h"
#include "server/http_request.h"
#include "server/http_response.h"
#include "server/http_server.h"

namespace
{
	constexpr size_t BODY_LIMIT = http::svr::DefaultInterceptor::DEFAULT_MAX_REQUEST_BODY_SIZE;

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

	// Every HTTP response reads the server config, so a minimal Server.xml has to be loaded first
	bool LoadServerConfig()
	{
		char directory[] = "/tmp/ome_http_body_limit_test_XXXXXX";
		if (::mkdtemp(directory) == nullptr)
		{
			return false;
		}

		{
			std::ofstream out(std::filesystem::path(directory) / "Server.xml");
			out << "<Server version=\"8\">"
				<< "<Name>test</Name><Type>origin</Type><IP>*</IP><Bind></Bind>"
				<< "</Server>";
		}

		bool loaded = false;

		try
		{
			cfg::ConfigManager::GetInstance()->LoadConfigs(directory);
			loaded = (cfg::ConfigManager::GetInstance()->GetServer() != nullptr);
		}
		catch (const cfg::ConfigError &)
		{
			loaded = false;
		}

		std::filesystem::remove_all(directory);

		return loaded;
	}

	class HttpRequestBodyLimitTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			ASSERT_TRUE(LoadServerConfig());

			_port	= FindFreePort();

			_server = std::make_shared<http::svr::HttpServer>("BodyLimitTest", "BodyLimitTest");
			ASSERT_TRUE(_server->Start(ov::SocketAddress::CreateAndGetFirst("127.0.0.1", _port), 1, false));

			auto interceptor = std::make_shared<http::svr::DefaultInterceptor>();
			interceptor->Register(http::Method::Post, R"(.+)", [this](const std::shared_ptr<http::svr::HttpExchange> &exchange) -> http::svr::NextHandler {
				const auto body = exchange->GetRequest()->GetRequestBody();
				_handler_body_size.store((body != nullptr) ? body->GetLength() : 0);
				exchange->GetResponse()->SetStatusCode(http::StatusCode::OK);
				return http::svr::NextHandler::DoNotCall;
			});
			ASSERT_TRUE(_server->AddInterceptor(interceptor));
		}

		void TearDown() override
		{
			if (_server != nullptr)
			{
				_server->Stop();
			}
		}

		// Sends a POST whose `Content-Length` is `declared`, writes up to `send` body bytes, and returns the status code
		// (0 if the server sent no response or closed the connection).
		int Post(size_t declared, size_t send)
		{
			const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
			sockaddr_in address{};
			address.sin_family		= AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			address.sin_port		= htons(_port);

			timeval timeout{.tv_sec = 3, .tv_usec = 0};
			::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
			::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

			if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
			{
				::close(fd);
				return -1;
			}

			const auto header = "POST /test HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(declared) + "\r\n\r\n";
			::send(fd, header.data(), header.size(), MSG_NOSIGNAL);

			const std::string chunk(64 * 1024, 'A');
			for (size_t sent = 0; sent < send;)
			{
				const auto length  = std::min(chunk.size(), send - sent);
				const auto written = ::send(fd, chunk.data(), length, MSG_NOSIGNAL);
				if (written <= 0)
				{
					// The server may close the connection once the limit is exceeded
					break;
				}
				sent += written;
			}

			char response[64]	= {0};
			const auto received = ::recv(fd, response, sizeof(response) - 1, 0);
			::close(fd);

			int status = 0;
			if ((received > 12) && (std::string(response, 5) == "HTTP/"))
			{
				status = std::atoi(response + 9);
			}

			return status;
		}

		uint16_t _port = 0;
		std::shared_ptr<http::svr::HttpServer> _server;
		std::atomic<size_t> _handler_body_size{0};
	};
}  // namespace

TEST_F(HttpRequestBodyLimitTest, AcceptsBodyWithinLimit)
{
	EXPECT_EQ(Post(1024, 1024), 200);
	EXPECT_EQ(_handler_body_size.load(), 1024u);
}

TEST_F(HttpRequestBodyLimitTest, AcceptsBodyAtLimit)
{
	EXPECT_EQ(Post(BODY_LIMIT, BODY_LIMIT), 200);
	EXPECT_EQ(_handler_body_size.load(), BODY_LIMIT);
}

// The server answers `413` from the header alone, without waiting for the body, and the handler never runs.
TEST_F(HttpRequestBodyLimitTest, RejectsDeclaredContentLengthOverLimit)
{
	EXPECT_EQ(Post(BODY_LIMIT + 1, 0), 413);
	EXPECT_EQ(Post(16 * 1024 * 1024, 0), 413);
	EXPECT_EQ(_handler_body_size.load(), 0u);
}

// The client keeps sending the declared body while the server answers, and still reads the `413` instead of a reset.
TEST_F(HttpRequestBodyLimitTest, DeliversRejectionWhileBodyIsStillSent)
{
	EXPECT_EQ(Post(4 * BODY_LIMIT, 4 * BODY_LIMIT), 413);
	EXPECT_EQ(_handler_body_size.load(), 0u);
}
