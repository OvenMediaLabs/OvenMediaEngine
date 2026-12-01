//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include "../http_exchange.h"
#include "../../protocol/http2/frames/http2_frames.h"
#include "http2_request.h"
#include "http2_response.h"

#define MAX_HEADER_TABLE_SIZE 65536u
namespace http
{
	using namespace prot::h2;
	namespace svr
	{
		namespace h2
		{
			// For HTTP/2.0
			class HttpStream : public HttpExchange
			{
			public:
				// The number of open streams per connection, advertised in `SETTINGS` and enforced on the server side
				static constexpr uint32_t MAX_CONCURRENT_STREAMS = 100;

				// What is done with the request once its header block is complete
				enum class Disposition : uint8_t
				{
					// Dispatch the request to the interceptor
					Handle,
					// Answer `RST_STREAM` with `REFUSED_STREAM` because the concurrent stream limit is exceeded
					Refuse,
					// Drop the request silently, as it belongs to a stream that was already closed
					Ignore,
				};

				friend class svr::HttpConnection;

				HttpStream(const std::shared_ptr<HttpConnection> &connection, uint32_t stream_id);
				virtual ~HttpStream() = default;

				// Implement HttpExchange
				std::shared_ptr<HttpRequest> GetRequest() const override;
				std::shared_ptr<HttpResponse> GetResponse() const override;

				// Get Stream ID
				uint32_t GetStreamId() const;
				bool OnFrameReceived(const std::shared_ptr<Http2Frame> &frame);

			private:
				// Send Settings frame and Window_Update frame
				bool SendInitialControlMessage();
				void SendWindowUpdate(uint32_t stream_id, uint32_t increment);
				// Sends `GOAWAY` on the connection control stream
				void SendGoAway(Http2Frame::ErrorCode error_code, uint32_t last_stream_id);
				void SendRstStream(Http2Frame::ErrorCode error_code);
				void SetDisposition(Disposition disposition);

				bool OnEndHeaders();
				bool OnEndStream();
				// Decodes the header block only to keep the HPACK state of the connection, and drops the fields
				bool DecodeAndDiscardHeaderBlock();
				// Fails the stream and closes the connection with `GOAWAY`
				void CloseConnection(Http2Frame::ErrorCode error_code);
				// The HPACK state of the connection cannot be trusted after a failed decode, so the connection is closed
				void CloseOnHeaderDecodeFailure(bool list_size_exceeded);
				// A `DATA`, `HEADERS` or `CONTINUATION` frame that cannot be parsed is a connection error,
				// and a lost `HEADERS`/`CONTINUATION` fragment also breaks the HPACK state
				bool CloseOnMalformedFrame(const std::shared_ptr<Http2Frame> &frame);
				// Appends a `HEADERS`/`CONTINUATION` fragment, closing the connection if the header block exceeds the limit
				bool AppendHeaderBlock(const std::shared_ptr<const ov::Data> &fragment);
				// Answers `413` and resets the stream
				void RejectBody(bool end_stream);
				// Answers `400` and resets the stream
				void RejectBadRequest(bool end_stream);
				// Sends `RST_STREAM` unless the peer has already ended the stream, and releases the stream
				void ResetAndRelease(bool end_stream);
				
				// Data frame received
				bool OnDataFrameReceived(const std::shared_ptr<const Http2DataFrame> &frame);
				// Headers frame received
				bool OnHeadersFrameReceived(const std::shared_ptr<const Http2HeadersFrame> &frame);
				// Priority frame received
				bool OnPriorityFrameReceived(const std::shared_ptr<const Http2PriorityFrame> &frame);
				// RST_STREAM frame received
				bool OnRstStreamFrameReceived(const std::shared_ptr<const Http2RstStreamFrame> &frame);
				// Settings frame received
				bool OnSettingsFrameReceived(const std::shared_ptr<const Http2SettingsFrame> &frame);
				// Push Promise frame received
				bool OnPushPromiseFrameReceived(const std::shared_ptr<const Http2PushPromiseFrame> &frame);
				// Ping frame received
				bool OnPingFrameReceived(const std::shared_ptr<const Http2PingFrame> &frame);
				// GoAway frame received
				bool OnGoAwayFrameReceived(const std::shared_ptr<const Http2GoAwayFrame> &frame);
				// WindowUpdate frame received
				bool OnWindowUpdateFrameReceived(const std::shared_ptr<const Http2WindowUpdateFrame> &frame);
				// Continuation frame received
				bool OnContinuationFrameReceived(const std::shared_ptr<const Http2ContinuationFrame> &frame);
				uint32_t _stream_id = 0;
				size_t _received_data_size = 0;
				Disposition _disposition = Disposition::Handle;

				std::shared_ptr<const Http2HeadersFrame> _headers_frame;
				std::shared_ptr<ov::Data> _header_block = nullptr;
				std::shared_ptr<Http2Request> _request = nullptr;
				std::shared_ptr<Http2Response> _response = nullptr;
			};
		}  // namespace h2
	} // namespace svr
}  // namespace http