//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#include "http2_stream.h"

#include "../http_connection.h"
#include "../http_server_private.h"

namespace http
{
	namespace svr
	{
		namespace h2
		{
			HttpStream::HttpStream(const std::shared_ptr<HttpConnection> &connection, uint32_t stream_id)
				: HttpExchange(connection), _stream_id(stream_id)
			{
				_request = std::make_shared<Http2Request>(GetConnection()->GetSocket(), GetConnection()->GetHpackDecoder());
				_request->SetConnectionType(ConnectionType::Http20);
				_request->SetTlsData(GetConnection()->GetTlsData());

				_response = std::make_shared<Http2Response>(stream_id, GetConnection()->GetSocket(), GetConnection()->GetHpackEncoder());
				_response->SetTlsData(GetConnection()->GetTlsData());
				_response->SetHeader("server", "OvenMediaEngine");
				_response->SetHeader("content-type", "text/html");

				// https://www.rfc-editor.org/rfc/rfc7540.html#section-5.1.1
				// A stream identifier of zero (0x0) is used for connection control messages
				if (_stream_id == 0)
				{
					SendInitialControlMessage();
				}
			}

			std::shared_ptr<HttpRequest> HttpStream::GetRequest() const
			{
				return _request;
			}
			std::shared_ptr<HttpResponse> HttpStream::GetResponse() const
			{
				return _response;
			}

			// Get Stream ID
			uint32_t HttpStream::GetStreamId() const
			{
				return _stream_id;
			}

			bool HttpStream::OnEndHeaders()
			{
				if (_disposition != Disposition::Handle)
				{
					if (DecodeAndDiscardHeaderBlock() == false)
					{
						return false;
					}

					if (_disposition == Disposition::Refuse)
					{
						SendRstStream(Http2Frame::ErrorCode::RefusedStream);
					}

					Release();
					return true;
				}

				if (_request->GetHeaderParingStatus() == StatusCode::OK)
				{
					// The request headers are already parsed, so this block holds the trailers
					if (DecodeAndDiscardHeaderBlock() == false)
					{
						return false;
					}

					// A request that has already ended is not completed a second time by a stray trailer block
					if ((GetStatus() == Status::Exchanging) && _headers_frame->IS_HTTP2_FRAME_FLAG_ON(Http2HeadersFrame::Flags::EndStream))
					{
						return OnEndStream();
					}

					return true;
				}

				// Header Completed
				const auto appended = _request->AppendHeaderData(_header_block);
				_header_block.reset();
				if (appended < 0)
				{
					CloseOnHeaderDecodeFailure(_request->IsHeaderListTooLarge());
					return false;
				}

				if (IsWebSocketUpgradeRequest() == true)
				{
					if (AcceptWebSocketUpgrade() == false)
					{
						SetStatus(Status::Error);
						return -1;
					}

					SetStatus(Status::Upgrade);
					return true;
				}

				// HTTP/2 Connection is awalys keep-alive
				SetKeepAlive(true);

				// Notify to interceptor
				OnRequestPrepared();

				const auto end_stream = _headers_frame->IS_HTTP2_FRAME_FLAG_ON(Http2HeadersFrame::Flags::EndStream);

				if (_request->HasConflictingContentLength())
				{
					logtw("Conflicting content-length");
					RejectBadRequest(end_stream);
					return true;
				}

				if (_request->IsHeaderExists("content-length"))
				{
					const auto content_length_header = _request->GetHeader("content-length");

					uint64_t content_length = 0;
					if (ParseContentLength(content_length_header, content_length) == false)
					{
						logtw("Invalid content-length: %s", content_length_header.CStr());
						RejectBadRequest(end_stream);
						return true;
					}

					if (IsRequestBodyTooLarge(static_cast<size_t>(content_length)))
					{
						RejectBody(end_stream);
						return true;
					}
				}

				if (end_stream)
				{
					return OnEndStream();
				}
				else
				{
					// Continue to receive more data
					SetStatus(Status::Exchanging);
				}

				return true;
			}

			bool HttpStream::DecodeAndDiscardHeaderBlock()
			{
				std::vector<hpack::HeaderField> header_fields;
				bool list_size_exceeded = false;

				const auto decoded = GetConnection()->GetHpackDecoder()->Decode(_header_block, header_fields, Http2Request::MAX_HEADER_LIST_SIZE, &list_size_exceeded);
				_header_block.reset();

				if (decoded == false)
				{
					CloseOnHeaderDecodeFailure(list_size_exceeded);
				}

				return decoded;
			}

			void HttpStream::CloseConnection(Http2Frame::ErrorCode error_code)
			{
				// A stream that was already dispatched may have been acted on, so it must not be reported as unprocessed
				const auto dispatched = (GetStatus() != Status::None) && (GetStatus() != Status::Init);

				SetStatus(Status::Error);
				GetConnection()->CloseWithGoAway(error_code, dispatched ? 0 : _stream_id);
			}

			void HttpStream::CloseOnHeaderDecodeFailure(bool list_size_exceeded)
			{
				CloseConnection(list_size_exceeded ? Http2Frame::ErrorCode::EnhanceYourCalm : Http2Frame::ErrorCode::CompressionError);
			}

			bool HttpStream::CloseOnMalformedFrame(const std::shared_ptr<Http2Frame> &frame)
			{
				logte("Failed to parse a frame : %s", frame->ToString().CStr());
				CloseConnection(Http2Frame::ErrorCode::ProtocolError);

				return false;
			}

			bool HttpStream::AppendHeaderBlock(const std::shared_ptr<const ov::Data> &fragment)
			{
				const auto fragment_size = (fragment == nullptr) ? 0 : fragment->GetLength();
				if (_header_block->GetLength() + fragment_size > Http2Request::MAX_HEADER_LIST_SIZE)
				{
					// The rest of the block cannot be skipped without breaking the HPACK state shared by the connection
					logtw("%s : The header block is too large (limit: %zu bytes)", GetConnection()->ToString().CStr(), Http2Request::MAX_HEADER_LIST_SIZE);
					CloseConnection(Http2Frame::ErrorCode::EnhanceYourCalm);
					return false;
				}

				if (fragment != nullptr)
				{
					_header_block->Append(fragment);
				}

				return true;
			}

			bool HttpStream::OnEndStream()
			{
				// End of Stream, that means no more data will be sent
				auto result = OnRequestCompleted();
				switch (result)
				{
					case InterceptorResult::Completed:
						SetStatus(Status::Completed);
						break;
					case InterceptorResult::Moved:
						SetStatus(Status::Moved);
						break;
					case InterceptorResult::NotFound:
						SetStatus(Status::Completed);
						break;
					case InterceptorResult::Error:
					default:
						SetStatus(Status::Error);
						return false;
				}

				return true;
			}

			bool HttpStream::SendInitialControlMessage()
			{
				logtt("Send Initial Control Message");

				// Settings Frame
				auto settings_frame = std::make_shared<Http2SettingsFrame>();
				// Max decoder table size, encoder(client) will use this value for encoder and notify by DecodeDynamicTableSizeUpdate in HPACK
				settings_frame->SetParameter(Http2SettingsFrame::Parameters::HeaderTableSize, MAX_HEADER_TABLE_SIZE); 
				settings_frame->SetParameter(Http2SettingsFrame::Parameters::MaxConcurrentStreams, MAX_CONCURRENT_STREAMS);
				settings_frame->SetParameter(Http2SettingsFrame::Parameters::InitialWindowSize, 6291456);
				settings_frame->SetParameter(Http2SettingsFrame::Parameters::MaxHeaderListSize, Http2Request::MAX_HEADER_LIST_SIZE);

				auto result = _response->Send(settings_frame);

				// WindowUpdate Frame
				auto window_update_frame = std::make_shared<Http2WindowUpdateFrame>(0);
				window_update_frame->SetWindowSizeIncrement(6291456);

				result = result ? _response->Send(window_update_frame) : false;
				
				return result;
			}

			#define PARSE_HTTP2_FRAME_AS(NAME, PARSED_FRAME, ORIGIN_FRAME, TARGET_FRAME_TYPE) \
				PARSED_FRAME = ORIGIN_FRAME->GetFrameAs<TARGET_FRAME_TYPE>();\
				if (PARSED_FRAME == nullptr)\
				{\
					logte("Failed to parse" NAME "frame : %s", frame->ToString().CStr());\
					return false;\
				}

			bool HttpStream::OnFrameReceived(const std::shared_ptr<Http2Frame> &frame)
			{
				std::shared_ptr<const Http2Frame> parsed_frame = frame;
				bool result = false;
				switch (frame->GetType())
				{
					case Http2Frame::Type::Data:
					{
						parsed_frame = frame->GetFrameAs<Http2DataFrame>();
						if (parsed_frame == nullptr)
						{
							return CloseOnMalformedFrame(frame);
						}
						result = OnDataFrameReceived(std::static_pointer_cast<const Http2DataFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::Headers:
					{
						parsed_frame = frame->GetFrameAs<Http2HeadersFrame>();
						if (parsed_frame == nullptr)
						{
							return CloseOnMalformedFrame(frame);
						}
						result = OnHeadersFrameReceived(std::static_pointer_cast<const Http2HeadersFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::Priority:
					{
						PARSE_HTTP2_FRAME_AS("Priority", parsed_frame, frame, Http2PriorityFrame)
						result = OnPriorityFrameReceived(std::static_pointer_cast<const Http2PriorityFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::RstStream:
					{
						PARSE_HTTP2_FRAME_AS("RstStream", parsed_frame, frame, Http2RstStreamFrame)
						result = OnRstStreamFrameReceived(std::static_pointer_cast<const Http2RstStreamFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::Settings:
					{
						PARSE_HTTP2_FRAME_AS("Settings", parsed_frame, frame, Http2SettingsFrame)
						result = OnSettingsFrameReceived(std::static_pointer_cast<const Http2SettingsFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::PushPromise:
					{
						// No need to parse server side
						break;
					}
					case Http2Frame::Type::Ping:
					{
						PARSE_HTTP2_FRAME_AS("Ping", parsed_frame, frame, Http2PingFrame)
						result = OnPingFrameReceived(std::static_pointer_cast<const Http2PingFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::GoAway:
					{
						PARSE_HTTP2_FRAME_AS("GoAway", parsed_frame, frame, Http2GoAwayFrame)
						result = OnGoAwayFrameReceived(std::static_pointer_cast<const Http2GoAwayFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::WindowUpdate:
					{
						PARSE_HTTP2_FRAME_AS("WindowUpdate", parsed_frame, frame, Http2WindowUpdateFrame)
						result = OnWindowUpdateFrameReceived(std::static_pointer_cast<const Http2WindowUpdateFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::Continuation:
					{
						parsed_frame = frame->GetFrameAs<Http2ContinuationFrame>();
						if (parsed_frame == nullptr)
						{
							return CloseOnMalformedFrame(frame);
						}
						result = OnContinuationFrameReceived(std::static_pointer_cast<const Http2ContinuationFrame>(parsed_frame));
						break;
					}
					case Http2Frame::Type::Unknown:
					default:
						logte("Unknown frame type received");
						return false;
				}

				logtt("Frame Processing %s : %s", result?"Completed":"Error", parsed_frame->ToString().CStr());

				return true;
			}

			bool HttpStream::OnHeadersFrameReceived(const std::shared_ptr<const Http2HeadersFrame> &frame)
			{
				if (_header_block == nullptr)
				{
					_header_block = std::make_shared<ov::Data>();
				}

				if (AppendHeaderBlock(frame->GetHeaderBlockFragment()) == false)
				{
					return false;
				}

				_headers_frame = frame;

				if (frame->IS_HTTP2_FRAME_FLAG_ON(Http2HeadersFrame::Flags::EndHeaders))
				{
					return OnEndHeaders();
				}

				return true;
			}

			// Data frame received
			bool HttpStream::OnDataFrameReceived(const std::shared_ptr<const Http2DataFrame> &frame)
			{
				const bool end_stream = frame->IS_HTTP2_FRAME_FLAG_ON(Http2DataFrame::Flags::EndStream);

				// The peer charges the whole payload, padding included, against both windows (RFC 9113 6.1)
				const auto consumed = frame->GetLength();
				if (consumed > 0)
				{
					SendWindowUpdate(0, consumed);

					if (end_stream == false)
					{
						SendWindowUpdate(_stream_id, consumed);
					}
				}

				if (GetStatus() != Status::Exchanging)
				{
					// The request has already ended, so a stray payload is discarded
					return true;
				}

				_received_data_size += frame->GetData()->GetLength();
				if (IsRequestBodyTooLarge(_received_data_size))
				{
					RejectBody(end_stream);
					return true;
				}

				OnDataReceived(frame->GetData());
				if (end_stream)
				{
					return OnEndStream();
				}

				return true;
			}

			void HttpStream::RejectBody(bool end_stream)
			{
				RejectRequestBodyTooLarge();
				ResetAndRelease(end_stream);
			}

			void HttpStream::RejectBadRequest(bool end_stream)
			{
				RejectRequest(StatusCode::BadRequest);
				ResetAndRelease(end_stream);
			}

			void HttpStream::ResetAndRelease(bool end_stream)
			{
				// Asks the peer to stop sending the body (RFC 9113 8.1), which is pointless once the peer has ended the stream
				if (end_stream == false)
				{
					SendRstStream(Http2Frame::ErrorCode::NoError);
				}

				// Late frames other than `HEADERS` of this stream are discarded by the connection as frames of an unknown stream
				Release();
			}

			void HttpStream::SendWindowUpdate(uint32_t stream_id, uint32_t increment)
			{
				auto window_update_frame = std::make_shared<Http2WindowUpdateFrame>(stream_id);
				window_update_frame->SetWindowSizeIncrement(increment);

				_response->Send(window_update_frame);
			}

			void HttpStream::SendGoAway(Http2Frame::ErrorCode error_code, uint32_t last_stream_id)
			{
				auto goaway_frame = std::make_shared<Http2GoAwayFrame>();
				goaway_frame->SetLastStreamId(last_stream_id);
				goaway_frame->SetErrorCode(static_cast<uint32_t>(error_code));

				_response->Send(goaway_frame);
			}

			void HttpStream::SendRstStream(Http2Frame::ErrorCode error_code)
			{
				auto rst_stream_frame = std::make_shared<Http2RstStreamFrame>(_stream_id);
				rst_stream_frame->SetErrorCode(static_cast<uint32_t>(error_code));
				_response->Send(rst_stream_frame);
			}

			void HttpStream::SetDisposition(Disposition disposition)
			{
				_disposition = disposition;
			}

			bool HttpStream::OnPriorityFrameReceived(const std::shared_ptr<const Http2PriorityFrame> &frame)
			{
				// Nothing to do yet, just ignore
				return true;
			}

			bool HttpStream::OnRstStreamFrameReceived(const std::shared_ptr<const Http2RstStreamFrame> &frame)
			{
				logtt("%s", frame->ToString().CStr());

				SetStatus(HttpExchange::Status::Error);

				// The peer closed the stream, so nothing else will be exchanged on it
				Release();

				return true;
			}

			bool HttpStream::OnSettingsFrameReceived(const std::shared_ptr<const Http2SettingsFrame> &frame)
			{
				if (frame->IsAck() == false)
				{
					// Apply SETTINGS_HEADER_TABLE_SIZE to HPACK encoder
					auto [exist, size] = frame->GetParameter(Http2SettingsFrame::Parameters::HeaderTableSize);
					if (exist)
					{
						auto hpack_encoder = GetConnection()->GetHpackEncoder();
						hpack_encoder->UpdateDynamicTableSize(std::min(size, MAX_HEADER_TABLE_SIZE));
					}
					
					// Settings Frame
					auto settings_frame = std::make_shared<Http2SettingsFrame>();
					settings_frame->SetAck();
					return _response->Send(settings_frame);
				}

				return true;
			}

			bool HttpStream::OnPushPromiseFrameReceived(const std::shared_ptr<const Http2PushPromiseFrame> &frame)
			{
				// Server should not receive PushPromise frame, just ignore
				return true;
			}

			bool HttpStream::OnPingFrameReceived(const std::shared_ptr<const Http2PingFrame> &frame)
			{
				if (frame->IsAck() == false)
				{
					// PING Frame
					auto ping_frame = std::make_shared<Http2PingFrame>(frame->GetStreamId());
					ping_frame->SetAck();
					ping_frame->SetOpaqueData(frame->GetOpaqueData());
					return _response->Send(ping_frame);
				}

				return true;
			}

			bool HttpStream::OnWindowUpdateFrameReceived(const std::shared_ptr<const Http2WindowUpdateFrame> &frame)
			{
				// Nothing to do yet, just ignore
				return true;
			}

			bool HttpStream::OnGoAwayFrameReceived(const std::shared_ptr<const Http2GoAwayFrame> &frame)
			{
				logtt("%s", frame->ToString().CStr());
				SetStatus(HttpExchange::Status::Error);
				return true;
			}

			bool HttpStream::OnContinuationFrameReceived(const std::shared_ptr<const Http2ContinuationFrame> &frame)
			{
				if (_header_block == nullptr)
				{
					// It must be created by headers frame, and the fragment of a frame without one cannot be decoded
					logtw("A CONTINUATION frame was received without an open header block");
					CloseConnection(Http2Frame::ErrorCode::ProtocolError);
					return false;
				}

				if (AppendHeaderBlock(frame->GetHeaderBlockFragment()) == false)
				{
					return false;
				}

				if (frame->IS_HTTP2_FRAME_FLAG_ON(Http2ContinuationFrame::Flags::EndHeaders))
				{
					return OnEndHeaders();
				}

				return true;
			}
		}  // namespace h2
	}	   // namespace svr
}  // namespace http
