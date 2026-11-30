//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2021 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <base/ovlibrary/ovlibrary.h>
#include <base/ovsocket/client_socket.h>

#include "http1/http_transaction.h"
#include "http2/http2_stream.h"
#include "web_socket/web_socket_session.h"

#include "../protocol/http2/http2_preface.h"
#include "../hpack/encoder.h"
#include "../hpack/decoder.h"

//TODO(Getroot) : Move to Server.xml
#define HTTP_CONNECTION_TIMEOUT_MS		60 * 1000
#define WEBSOCKET_CONNECTION_TIMEOUT_MS	WEBSOCKET_PING_INTERVAL_MS * 3

namespace http
{
	namespace svr
	{
		class HttpServer;
		class HttpsServer;

		class HttpConnection : public ov::EnableSharedFromThis<HttpConnection>
		{
		private:
			// How long `CloseAfterDraining()` keeps discarding the data of the peer before the connection is closed
			static constexpr int64_t DRAIN_TIMEOUT_MS = 3000;

		public:
			HttpConnection(const std::shared_ptr<HttpServer> &server, const std::shared_ptr<ov::ClientSocket> &client_socket);
			
			void OnDataReceived(const std::shared_ptr<const ov::Data> &data);
			void Close(PhysicalPortDisconnectReason reason);
			// Discards the data the peer keeps sending and closes at the first timeout check after `DRAIN_TIMEOUT_MS`,
			// so a response such as `413` reaches a peer that is still sending its body.
			void CloseAfterDraining();
			// Sends `GOAWAY`, then closes the connection.
			// `rejected_stream_id` is left out of the processed streams only when it is the newest one the peer has opened.
			// A caller passes `0` for a stream that was already dispatched, as the server may have acted on it.
			void CloseWithGoAway(prot::h2::Http2Frame::ErrorCode error_code, uint32_t rejected_stream_id = 0);

			void OnExchangeCompleted(const std::shared_ptr<HttpExchange> &exchange);

			bool OnRepeatTask();

			void SetTlsData(const std::shared_ptr<ov::TlsServerData> &tls_data);
			void OnTlsAccepted();

			std::shared_ptr<ov::TlsServerData> GetTlsData() const;
			std::shared_ptr<ov::ClientSocket> GetSocket() const;
			ConnectionType GetConnectionType() const;
			std::shared_ptr<HttpExchange> GetHttpExchange() const;
			// Get Websocket Session
			std::shared_ptr<ws::WebSocketSession> GetWebSocketSession() const;

			// Unique for the process lifetime, unlike the socket fd that the kernel reuses right after close
			uint32_t GetId() const;

			// Get interceptor, return cached interceptor
			std::shared_ptr<RequestInterceptor> GetInterceptor() const;
			// Find interceptor
			std::shared_ptr<RequestInterceptor> FindInterceptor(const std::shared_ptr<HttpExchange> &exchange);

			// Get HPACK Codec
			std::shared_ptr<hpack::Encoder> GetHpackEncoder() const;
			std::shared_ptr<hpack::Decoder> GetHpackDecoder() const;

			// To string
			virtual ov::String ToString() const;

			// User data
			void SetUserData(std::any user_data);
			std::any GetUserData() const;

			void AddUserData(const ov::String &key, std::any user_data);
			void RemoveUserData(const ov::String &key);
			const std::any *GetUserData(const ov::String &key) const;
			// Get user datas
			const std::map<ov::String, std::any>& GetUserDataMap() const;

		private:
			// For HTTP 1.0 and HTTP 1.1
			ssize_t OnHttp1RequestReceived(const std::shared_ptr<const ov::Data> &data);
			ssize_t OnHttp2RequestReceived(const std::shared_ptr<const ov::Data> &data);
			ssize_t OnWebSocketDataReceived(const std::shared_ptr<const ov::Data> &data);

			bool AddStream(const std::shared_ptr<HttpExchange> &exchange);
			std::shared_ptr<HttpExchange> FindHttpStream(uint32_t stream_id);
			bool DeleteHttpStream(uint32_t stream_id);

			bool UpgradeToWebSocket(const std::shared_ptr<HttpExchange> &exchange);

			// Returns the stream with id 0, which carries the connection level frames
			std::shared_ptr<h2::HttpStream> GetControlStream();
			void InitializeHttp2Connection();

			// Whether the connection is draining, which lasts from `CloseAfterDraining()` until the connection is closed.
			// The data received in this state is discarded.
			bool IsDraining() const;
			void CheckTimeout();

			uint32_t _id							  = 0;

			// When `CloseAfterDraining()` started the draining state, which is the epoch if the connection is not draining
			std::atomic<std::chrono::steady_clock::time_point> _drain_start{};

			// User Data
			std::any _user_data;
			std::map<ov::String, std::any> _user_data_map;
			
			// Default : HTTP 1.1
			ConnectionType _connection_type = ConnectionType::Http11;
			std::shared_ptr<HttpServer> _server = nullptr;
			std::shared_ptr<ov::ClientSocket> _client_socket = nullptr;
			std::shared_ptr<ov::TlsServerData> _tls_data;

			///////////////////////
			// For HTTP/1.1
			///////////////////////
			std::shared_ptr<h1::HttpTransaction> _http_transaction = nullptr;

			///////////////////////
			// For HTTP/2.0
			///////////////////////

			// HTTP/2 Preface
			Http2Preface _http2_preface;
			// HTTP/2 Frame
			std::shared_ptr<Http2Frame> _http2_frame = nullptr;
			// The greatest stream id the peer has opened
			uint32_t _last_client_stream_id = 0;
			// The stream whose header block has not ended yet, 0 if there is none
			uint32_t _open_header_block_stream_id = 0;
			// Stream Identifier, HttpExchange
			std::map<uint32_t, std::shared_ptr<h2::HttpStream>> _http_stream_map;
			// mutex
			std::mutex _http_stream_map_guard;
			// HTTP/2 HPACK Codec
			std::shared_ptr<hpack::Encoder> _hpack_encoder = nullptr;
			std::shared_ptr<hpack::Decoder> _hpack_decoder = nullptr;

			///////////////////////
			// For Websocket
			///////////////////////
			// Accessed only with std::atomic_load/std::atomic_store, since GetWebSocketSession() is called from other threads
			std::shared_ptr<ws::WebSocketSession> _websocket_session = nullptr;
			// Websocket Frame
			std::shared_ptr<prot::ws::Frame> _websocket_frame = nullptr;

			std::shared_ptr<RequestInterceptor> _interceptor = nullptr;
			std::vector<std::shared_ptr<RequestInterceptor>> _need_to_close_interceptors;

			std::recursive_mutex _close_mutex;
			bool _closed = false;
		};
	} // namespace svr
} // namespace http