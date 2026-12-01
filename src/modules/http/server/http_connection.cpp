#include <base/ovcrypto/openssl/tls_server_data.h>

#include "http_server.h"
#include "http_connection.h"

#include "./http_server_private.h"

namespace http
{
	namespace svr
	{
		HttpConnection::HttpConnection(const std::shared_ptr<HttpServer> &server, const std::shared_ptr<ov::ClientSocket> &client_socket)
		{
			static std::atomic<uint32_t> last_id = 0;

			_id = ++last_id;
			_server = server;
			_client_socket = client_socket;
			_connection_type = ConnectionType::Http11; // Default to HTTP/1.1
		}

		uint32_t HttpConnection::GetId() const
		{
			return _id;
		}

		void HttpConnection::SetUserData(std::any user_data)
		{
			_user_data = user_data;
		}
		
		std::any HttpConnection::GetUserData() const
		{
			return _user_data;
		}

		void HttpConnection::AddUserData(const ov::String &key, std::any user_data)
		{
			_user_data_map[key] = std::move(user_data);
		}

		void HttpConnection::RemoveUserData(const ov::String &key)
		{
			_user_data_map.erase(key);
		}

		const std::any *HttpConnection::GetUserData(const ov::String &key) const
		{
			auto item = _user_data_map.find(key);

			if (item == _user_data_map.end())
			{
				return nullptr;
			}

			return &item->second;
		}

		// Get user datas
		const std::map<ov::String, std::any>& HttpConnection::GetUserDataMap() const
		{
			return _user_data_map;
		}

		// To string
		ov::String HttpConnection::ToString() const
		{
			// Print connection type, client address, client port, use of tls
			return ov::String::FormatString("HttpConnection(%p) : %s %s TLS(%s)",
				this,
				StringFromConnectionType(_connection_type).CStr(),
				_client_socket->ToString().CStr(),
				_tls_data ? "Enabled" : "Disabled");
		}
		
		// Called every 5 seconds
		bool HttpConnection::OnRepeatTask()
		{
			if (_connection_type == ConnectionType::WebSocket)
			{
				auto websocket_session = std::atomic_load(&_websocket_session);
				if (websocket_session != nullptr)
				{
					websocket_session->Ping();
				}
			}

			CheckTimeout();

			// The timer is shared by every connection, so a connection busy with a request waits for the next round
			std::unique_lock<std::recursive_mutex> lock(_close_mutex, std::try_to_lock);
			if ((lock.owns_lock() == true) && (_closed == false))
			{
				for (auto &interceptor : _need_to_close_interceptors)
				{
					interceptor->OnRepeat(GetSharedPtr());
				}
			}

			return true;
		}

		void HttpConnection::CloseAfterDraining()
		{
			_drain_start = std::chrono::steady_clock::now();
		}

		bool HttpConnection::IsDraining() const
		{
			return _drain_start.load() != std::chrono::steady_clock::time_point{};
		}

		void HttpConnection::CheckTimeout()
		{
			if (IsDraining())
			{
				if (ov::Clock::GetElapsedMiliSecondsFromNow(_drain_start.load()) >= DRAIN_TIMEOUT_MS)
				{
					Close(PhysicalPortDisconnectReason::Disconnect);
				}

				return;
			}

			// Check timeout
			auto current = std::chrono::steady_clock::now();
			auto elapsed_time_from_last_sent = std::chrono::duration_cast<std::chrono::milliseconds>(current - _client_socket->GetLastSentTime()).count();
			auto elapsed_time_from_last_recv = std::chrono::duration_cast<std::chrono::milliseconds>(current - _client_socket->GetLastRecvTime()).count();

			switch (_connection_type)
			{
				case ConnectionType::Http10:
				case ConnectionType::Http11:
				case ConnectionType::Http20:
					if (std::min(elapsed_time_from_last_recv, elapsed_time_from_last_sent) > HTTP_CONNECTION_TIMEOUT_MS)
					{
						// Close connection
						logti("Client(%s - %s) has timed out", StringFromConnectionType(_connection_type).CStr(), _client_socket->ToString().CStr());
						Close(PhysicalPortDisconnectReason::Disconnect);
					}
					break;
				case ConnectionType::WebSocket:
					// In websocket, if Pong does not arrive for a certain period of time, timeout should be processed. (It takes a very long time to check disconnected by ping transmission because it can be mistaken for sending a ping to a dead client.)
					if (elapsed_time_from_last_recv > WEBSOCKET_CONNECTION_TIMEOUT_MS)
					{
						// Close connection
						logti("Client(%s - %s) has timed out", StringFromConnectionType(_connection_type).CStr(),_client_socket->ToString().CStr());
						Close(PhysicalPortDisconnectReason::Disconnect);
					}
				default:
					return;
			}
		}

		void HttpConnection::OnExchangeCompleted(const std::shared_ptr<HttpExchange> &exchange)
		{
			switch (_connection_type)
			{
				case ConnectionType::Http20:
				{
					auto http2_stream = std::static_pointer_cast<h2::HttpStream>(exchange);

					// Lock
					std::unique_lock<std::mutex> lock(_http_stream_map_guard);

					// The id may already belong to another stream, as an exchange can be released after its stream was reset
					const auto stream_it = _http_stream_map.find(http2_stream->GetStreamId());
					if ((stream_it != _http_stream_map.end()) && (stream_it->second == http2_stream))
					{
						_http_stream_map.erase(stream_it);
					}
					break;
				}
				case ConnectionType::Http10:
				case ConnectionType::Http11:
				case ConnectionType::WebSocket:
				default:
					// Nothing to do
					break;
			}
		}

		// Called from HttpsServer
		void HttpConnection::SetTlsData(const std::shared_ptr<ov::TlsServerData> &tls_data)
		{
			_tls_data = tls_data;
		}

		void HttpConnection::OnTlsAccepted()
		{
			logti("TLS connection accepted : Server Name(%s) Alpn Protocol(%s) Client (%s)", 
					_tls_data->GetServerName().CStr(), _tls_data->GetSelectedAlpnProtocolStr().CStr(), _client_socket->ToString().CStr());

			if (_tls_data->GetSelectedAlpnProtocol() == ov::TlsServerData::AlpnProtocol::Http20)
			{
				_connection_type = ConnectionType::Http20;
			}
			else 
			{
				_connection_type = ConnectionType::Http11;
			}
		}

		// Get Last Exchange
		std::shared_ptr<HttpExchange> HttpConnection::GetHttpExchange() const
		{
			return _http_transaction;
		}

		std::shared_ptr<ws::WebSocketSession> HttpConnection::GetWebSocketSession() const
		{
			return std::atomic_load(&_websocket_session);
		}
		
		// Get Interceptor
		std::shared_ptr<RequestInterceptor> HttpConnection::GetInterceptor() const
		{
			return _interceptor;
		}

		std::shared_ptr<ov::TlsServerData> HttpConnection::GetTlsData() const
		{
			return _tls_data;
		}

		std::shared_ptr<ov::ClientSocket> HttpConnection::GetSocket() const 
		{
			return _client_socket;
		}

		ConnectionType HttpConnection::GetConnectionType() const
		{
			return _connection_type;
		}

		std::shared_ptr<hpack::Encoder> HttpConnection::GetHpackEncoder() const
		{
			return _hpack_encoder;
		}

		std::shared_ptr<hpack::Decoder> HttpConnection::GetHpackDecoder() const
		{
			return _hpack_decoder;
		}

		// Find Interceptor
		std::shared_ptr<RequestInterceptor> HttpConnection::FindInterceptor(const std::shared_ptr<HttpExchange> &exchange)
		{
			std::shared_ptr<RequestInterceptor> interceptor = _interceptor;

			if (interceptor != nullptr)
			{
				return interceptor;
			}
			else 
			{
				// Cache interceptor
				interceptor = _server->FindInterceptor(exchange);
				if (interceptor != nullptr && interceptor->IsCacheable())
				{
					_interceptor = interceptor;
				}

				// If there is no interceptor in _need_to_close_interceptors, add it
				if (interceptor != nullptr)
				{
					auto found = std::find(_need_to_close_interceptors.begin(), _need_to_close_interceptors.end(), interceptor);
					if (found == _need_to_close_interceptors.end())
					{
						_need_to_close_interceptors.push_back(interceptor);
					}
				}
			}

			// Find interceptor from server
			return interceptor;
		}

		bool HttpConnection::UpgradeToWebSocket(const std::shared_ptr<HttpExchange> &exchange)
		{
			_connection_type = ConnectionType::WebSocket;
					
			auto websocket_session = std::make_shared<ws::WebSocketSession>(_http_transaction);
			std::atomic_store(&_websocket_session, websocket_session);
			websocket_session->Upgrade();

			return true;
		}

		void HttpConnection::Close(PhysicalPortDisconnectReason reason)
		{
			// mutex
			std::lock_guard<std::recursive_mutex> lock(_close_mutex);
			if (_closed == true)
			{
				return;
			}

			for (auto &interceptor : _need_to_close_interceptors)
			{
				interceptor->OnClosed(GetSharedPtr(), reason);
			}

			if (_http_transaction != nullptr)
			{
				_http_transaction.reset();
			}

			if (_websocket_frame != nullptr)
			{
				_websocket_frame.reset();
			}

			std::atomic_store(&_websocket_session, std::shared_ptr<ws::WebSocketSession>());
			
			std::unique_lock<std::mutex> map_guard(_http_stream_map_guard);
			_http_stream_map.clear();
			map_guard.unlock();

			if (reason != PhysicalPortDisconnectReason::Disconnected)
			{
				_client_socket->Close();
			}

			_user_data_map.clear();

			_closed = true;
		}

		void HttpConnection::OnDataReceived(const std::shared_ptr<const ov::Data> &data)
		{
			std::lock_guard<std::recursive_mutex> lock(_close_mutex);
			if (_closed == true)
			{
				return;
			}

			if (IsDraining())
			{
				return;
			}

			auto process_data = data->Clone();
			while (process_data->GetLength() > 0)
			{
				ssize_t processed_length = 0;

				switch (_connection_type)
				{
					case ConnectionType::Http10:
					case ConnectionType::Http11:
						processed_length = OnHttp1RequestReceived(process_data);
						break;
					case ConnectionType::Http20:
						processed_length = OnHttp2RequestReceived(process_data);
						break;
					case ConnectionType::WebSocket:
						processed_length = OnWebSocketDataReceived(process_data);
						break;
					
					default:
						OV_ASSERT(false, "Unknown connection type");
						return;
				}
				
				// Error or Completed
				if (processed_length <= 0)
				{
					return;
				}

				process_data = process_data->Subdata(processed_length);
			}
		}

		ssize_t HttpConnection::OnHttp1RequestReceived(const std::shared_ptr<const ov::Data> &data)
		{
			// HTTP 1.1 only has one stream
			// Although HTTP/1.1 pipelining allows a client to send multiple requests at once, the server must respond in order.
			// So the server receives and processes requests one by one.

			if (_http_transaction == nullptr)
			{
				_http_transaction = std::make_shared<h1::HttpTransaction>(GetSharedPtr());
			}

			auto processed_data_length = _http_transaction->OnRequestPacketReceived(data);
			if (IsDraining())
			{
				_http_transaction.reset();
				return data->GetLength();
			}

			if (processed_data_length <= 0)
			{
				// Error
				Close(PhysicalPortDisconnectReason::Error);
				return -1;
			}

			switch(_http_transaction->GetStatus())
			{
				case HttpExchange::Status::Completed:
					if (_http_transaction->IsKeepAlive() == false)
					{
						Close(PhysicalPortDisconnectReason::Disconnect);
						return 0;
					}
					_http_transaction.reset();
					break;

				case HttpExchange::Status::Upgrade:
					if (_http_transaction->IsWebSocketUpgradeRequest())
					{
						UpgradeToWebSocket(_http_transaction);
					}
					else
					{
						// TODO(h2) : Implement this
						OV_ASSERT2(false);
					}
					_http_transaction.reset();
					break;

				case HttpExchange::Status::Moved:
					_http_transaction.reset();
					break;
					
				case HttpExchange::Status::Error:
					Close(PhysicalPortDisconnectReason::Error);
					return -1;

				case HttpExchange::Status::Init:
				case HttpExchange::Status::Exchanging:
				default:
					break;
			}

			return processed_data_length;
		}

		ssize_t HttpConnection::OnWebSocketDataReceived(const std::shared_ptr<const ov::Data> &data)
		{
			auto websocket_session = std::atomic_load(&_websocket_session);
			if (websocket_session == nullptr)
			{
				return -1;
			}

			if (_websocket_frame == nullptr)
			{
				_websocket_frame = std::make_shared<prot::ws::Frame>();
			}
		
			ssize_t read_bytes = 0;
			if (_websocket_frame->Process(data, &read_bytes))
			{
				if (websocket_session->OnFrameReceived(_websocket_frame) == false)
				{
					Close(PhysicalPortDisconnectReason::Error);
					return -1;
				}

				if (websocket_session->GetStatus() == HttpExchange::Status::Exchanging)
				{
					// Normal
				}
				else if (websocket_session->GetStatus() == HttpExchange::Status::Completed)
				{
					Close(PhysicalPortDisconnectReason::Disconnect);
					return -1;
				}
				else if (websocket_session->GetStatus() == HttpExchange::Status::Error)
				{
					Close(PhysicalPortDisconnectReason::Error);
					return -1;
				}
				else 
				{
					OV_ASSERT2(false);
					Close(PhysicalPortDisconnectReason::Error);
					return -1;
				}

				_websocket_frame.reset();
			}
			else if (read_bytes < 0)
			{
				// Could not parse the frame
				Close(PhysicalPortDisconnectReason::Error);
				return -1;
			}

			return read_bytes;
		}

		ssize_t HttpConnection::OnHttp2RequestReceived(const std::shared_ptr<const ov::Data> &data)
		{
			logtt("Http2RequestReceived : %zu", data->GetLength());

			ssize_t consumed_bytes = 0;

			if (_http2_preface.IsConfirmed() == false)
			{
				consumed_bytes = _http2_preface.AppendData(data);
				if (consumed_bytes == -1)
				{
					logte("HTTP/2 preface is not confirmed from %s", _client_socket->ToString().CStr());
					return -1;
				}

				if (_http2_preface.IsConfirmed() == true)
				{
					InitializeHttp2Connection();
				}

				return consumed_bytes;
			}

			if (_http2_frame == nullptr)
			{
				logtt("Create HTTP/2 frame");
				_http2_frame = std::make_shared<Http2Frame>();
			}

			consumed_bytes = _http2_frame->AppendData(data);
			if (consumed_bytes < 0)
			{
				// The only parse failure of a frame header is a payload larger than the initial `SETTINGS_MAX_FRAME_SIZE`
				CloseWithGoAway(Http2Frame::ErrorCode::FrameSizeError);
				return -1;
			}

			if (_http2_frame->GetParsingState() == Http2Frame::ParsingState::Completed)
			{
				logtt("HTTP/2 Frame Received : %s", _http2_frame->ToString().CStr());

				// A header block is followed only by `CONTINUATION` frames of the same stream until `END_HEADERS` (RFC 9113 6.2, 6.10),
				// so the connection holds at most one unfinished header block
				const auto frame_type = _http2_frame->GetType();
				if (_open_header_block_stream_id != 0)
				{
					if ((frame_type != Http2Frame::Type::Continuation) || (_http2_frame->GetStreamId() != _open_header_block_stream_id))
					{
						logtw("%s : A frame other than a CONTINUATION of stream %u was received while its header block is open", ToString().CStr(), _open_header_block_stream_id);
						CloseWithGoAway(Http2Frame::ErrorCode::ProtocolError);
						return -1;
					}
				}
				else if (frame_type == Http2Frame::Type::Continuation)
				{
					// The header block of the frame is lost, so the HPACK state of the connection cannot be trusted
					logtw("%s : A CONTINUATION frame was received without an open header block", ToString().CStr());
					CloseWithGoAway(Http2Frame::ErrorCode::ProtocolError);
					return -1;
				}

				if ((frame_type == Http2Frame::Type::Headers) || (frame_type == Http2Frame::Type::Continuation))
				{
					// `HEADERS` and `CONTINUATION` use the same bit for `END_HEADERS`
					const auto end_headers		 = (_http2_frame->GetFlags() & static_cast<uint8_t>(Http2HeadersFrame::Flags::EndHeaders)) != 0;
					_open_header_block_stream_id = end_headers ? 0 : _http2_frame->GetStreamId();
				}

				if (_http2_frame->GetStreamId() == 0)
				{
					switch (_http2_frame->GetType())
					{
						case Http2Frame::Type::Data:
							[[fallthrough]];
						case Http2Frame::Type::Headers:
							[[fallthrough]];
						case Http2Frame::Type::Priority:
							[[fallthrough]];
						case Http2Frame::Type::RstStream:
							[[fallthrough]];
						case Http2Frame::Type::PushPromise:
							[[fallthrough]];
						case Http2Frame::Type::Continuation:
							// These frames belong to a stream, and the control stream (id 0) must not be handled as a request (RFC 9113 6)
							logtw("%s : A frame of a stream was received on the control stream", ToString().CStr());
							CloseWithGoAway(Http2Frame::ErrorCode::ProtocolError);
							return -1;

						default:
							break;
					}
				}

				// lock
				std::unique_lock<std::mutex> lock(_http_stream_map_guard);
				std::shared_ptr<h2::HttpStream> stream;
				auto stream_it = _http_stream_map.find(_http2_frame->GetStreamId());
				if (stream_it != _http_stream_map.end())
				{
					stream = stream_it->second;
				}
				else if (_http2_frame->GetType() != Http2Frame::Type::Headers)
				{
					lock.unlock();

					if (_http2_frame->GetType() == Http2Frame::Type::Continuation)
					{
						// The header block of the frame is lost, so the HPACK state of the connection cannot be trusted
						logtw("%s : A CONTINUATION frame was received for a stream without an open header block", ToString().CStr());
						CloseWithGoAway(Http2Frame::ErrorCode::ProtocolError);
						return -1;
					}

					// Only `HEADERS` opens a stream. Any other frame of a stream that is closed or was never opened is discarded,
					// but the `DATA` payload still counts against the connection flow control window.
					const auto control_stream = GetControlStream();
					if ((_http2_frame->GetType() == Http2Frame::Type::Data) && (control_stream != nullptr) && (_http2_frame->GetLength() > 0))
					{
						control_stream->SendWindowUpdate(0, _http2_frame->GetLength());
					}

					_http2_frame.reset();

					return consumed_bytes;
				}
				else
				{
					stream = std::make_shared<h2::HttpStream>(GetSharedPtr(), _http2_frame->GetStreamId());

					if (_http2_frame->GetStreamId() <= _last_client_stream_id)
					{
						// A new stream id must be greater than every id the peer has used (RFC 9113 5.1.1),
						// so this one belongs to a stream that is already closed, such as trailers sent after a rejection
						stream->SetDisposition(h2::HttpStream::Disposition::Ignore);
					}
					else
					{
						_last_client_stream_id = _http2_frame->GetStreamId();

						// The map also holds the control stream (id 0), so `>` limits the other streams to the count
						if (_http_stream_map.size() > h2::HttpStream::MAX_CONCURRENT_STREAMS)
						{
							logtw("%s : Too many concurrent streams, refusing stream %u (limit: %u)", ToString().CStr(), _last_client_stream_id, h2::HttpStream::MAX_CONCURRENT_STREAMS);
							stream->SetDisposition(h2::HttpStream::Disposition::Refuse);
						}
					}

					_http_stream_map.emplace(_http2_frame->GetStreamId(), stream);
					logtt("%s : Streams [%zu]", ToString().CStr(), _http_stream_map.size());
				}
				lock.unlock();

				stream->OnFrameReceived(_http2_frame);

				_http2_frame.reset();

				if (_closed == true)
				{
					return -1;
				}
			}

			return consumed_bytes;
		}

		std::shared_ptr<h2::HttpStream> HttpConnection::GetControlStream()
		{
			std::lock_guard<std::mutex> lock(_http_stream_map_guard);

			const auto control_it = _http_stream_map.find(0);

			return (control_it != _http_stream_map.end()) ? control_it->second : nullptr;
		}

		void HttpConnection::CloseWithGoAway(Http2Frame::ErrorCode error_code, uint32_t rejected_stream_id)
		{
			// The last processed stream id is the newest stream the peer has opened, or the one before it when that newest stream is the rejected one.
			const auto rejected_is_newest = (rejected_stream_id != 0) && (rejected_stream_id == _last_client_stream_id);
			const auto last_stream_id	  = rejected_is_newest ? (rejected_stream_id - 1) : _last_client_stream_id;

			const auto control_stream = GetControlStream();
			if (control_stream != nullptr)
			{
				control_stream->SendGoAway(error_code, last_stream_id);
			}

			Close(PhysicalPortDisconnectReason::Error);
		}

		void HttpConnection::InitializeHttp2Connection()
		{
			logtt("Initialize HTTP/2 connection");

			_hpack_encoder = std::make_shared<hpack::Encoder>();
			_hpack_decoder = std::make_shared<hpack::Decoder>(MAX_HEADER_TABLE_SIZE);

			// Control Stream (stream id : 0) is always open
			std::unique_lock<std::mutex> lock(_http_stream_map_guard);
			_http_stream_map.emplace(0, std::make_shared<h2::HttpStream>(GetSharedPtr(), 0));
		}
	}  // namespace svr
}  // namespace http