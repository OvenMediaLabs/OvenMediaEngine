//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <thread>

#include "client/http_client.h"
#include "client/http_client_v2.h"
#include "client/interceptors/http_client_memory_interceptor.h"

namespace
{
	// Answers one request with a response that declares `content_length` but carries only a short body
	class OneShotServer
	{
	public:
		explicit OneShotServer(const std::string &content_length)
		{
			_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);

			sockaddr_in address{};
			address.sin_family				  = AF_INET;
			address.sin_addr.s_addr			  = htonl(INADDR_LOOPBACK);
			address.sin_port				  = 0;
			[[maybe_unused]] const auto bound = ::bind(_listen_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
			::listen(_listen_fd, 1);

			socklen_t length = sizeof(address);
			::getsockname(_listen_fd, reinterpret_cast<sockaddr *>(&address), &length);
			_port	= ntohs(address.sin_port);

			_thread = std::thread([this, content_length]() {
				const auto fd = ::accept(_listen_fd, nullptr, nullptr);
				if (fd < 0)
				{
					return;
				}

				timeval timeout{.tv_sec = 3, .tv_usec = 0};
				::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

				char request[1024];
				::recv(fd, request, sizeof(request), 0);

				const auto response = "HTTP/1.1 200 OK\r\nContent-Length: " + content_length + "\r\n\r\nhello";
				::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
				::close(fd);
			});
		}

		~OneShotServer()
		{
			::shutdown(_listen_fd, SHUT_RDWR);
			_thread.join();
			::close(_listen_fd);
		}

		uint16_t GetPort() const
		{
			return _port;
		}

	private:
		int _listen_fd = -1;
		uint16_t _port = 0;
		std::thread _thread;
	};
}  // namespace

// The response `Content-Length` is the peer's claim and must not size an up-front allocation.
TEST(HttpClientResponseTest, SurvivesHugeResponseContentLength)
{
	for (const std::string content_length : {"9223372036854775808", "18446744073709551615"})
	{
		OneShotServer server(content_length);

		auto client = std::make_shared<http::clnt::HttpClient>();
		client->SetBlockingMode(ov::BlockingMode::Blocking);
		client->SetConnectionTimeout(3000);
		client->SetRecvTimeout(3000);

		std::atomic<bool> called{false};
		client->Request(
			ov::String::FormatString("http://127.0.0.1:%u/", server.GetPort()),
			[&called](http::StatusCode, const std::shared_ptr<ov::Data> &, const std::shared_ptr<const ov::Error> &) {
				called = true;
			});

		EXPECT_TRUE(called.load()) << content_length;
	}
}

TEST(HttpClientResponseTest, V2SurvivesHugeResponseContentLength)
{
	for (const std::string content_length : {"9223372036854775808", "18446744073709551615"})
	{
		OneShotServer server(content_length);

		auto client = http::clnt::HttpClientV2::Create();
		client->SetBlockingMode(ov::BlockingMode::NonBlocking);
		client->SetConnectionTimeout(3000);
		client->SetRecvTimeout(3000);

		std::promise<void> finished;
		auto interceptor = std::make_shared<http::clnt::HttpClientMemoryInterceptor>();
		interceptor->SetDownloadCallback(
			[&finished](const std::shared_ptr<const http::clnt::ResponseInfo> &, const std::shared_ptr<ov::Data> &, const std::shared_ptr<const ov::Error> &) {
				finished.set_value();
			});
		client->AddInterceptor(interceptor);

		client->Request(ov::String::FormatString("http://127.0.0.1:%u/", server.GetPort()));

		EXPECT_EQ(finished.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready) << content_length;
	}
}
