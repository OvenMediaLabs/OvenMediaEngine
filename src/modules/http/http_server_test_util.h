//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "server/http_server.h"

namespace http_test
{
	// TODO: Known issue of `HttpServer` when a server stops.
	// All servers share one static timer queue, and the task of a server is not removed when it stops,
	// so the task of a destroyed server runs on freed memory as soon as the next server restarts the queue.
	// `Stop()` also resets the physical port, which the disconnect callbacks of the clients still read for their log.
	// In the service a server stops only when the process ends or fails to start, so the server does not handle this yet.
	// Until then, tests stop their servers with `StopServer()`, which waits for the pending disconnect callbacks
	// and keeps the stopped server alive until the process exits.
	template <typename T>
	void StopServer(std::shared_ptr<T> &server)
	{
		static std::mutex stopped_servers_mutex;
		static std::vector<std::shared_ptr<http::svr::HttpServer>> stopped_servers;

		if (server == nullptr)
		{
			return;
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		server->Stop();

		std::lock_guard<std::mutex> lock(stopped_servers_mutex);
		stopped_servers.push_back(std::move(server));
	}
}  // namespace http_test
