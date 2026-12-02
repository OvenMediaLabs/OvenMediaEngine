//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <atomic>

#include "base/info/host.h"
#include "http_server.h"
#include "orchestrator/orchestrator.h"

namespace http
{
	namespace svr
	{
		class HttpsServer : public HttpServer
		{
		public:
			HttpsServer(const char *server_name, const char *server_short_name)
				: HttpServer(server_name, server_short_name)
			{
			}

			// While disabled, every `HttpsServer` closes new TLS connections right after accepting them.
			static void SetAcceptEnabled(bool enabled);

			std::shared_ptr<const ov::Error> InsertCertificate(const std::shared_ptr<const info::Certificate> &certificate);
			std::shared_ptr<const ov::Error> RemoveCertificate(const std::shared_ptr<const info::Certificate> &certificate);

			// Deprecated
			std::shared_ptr<const ov::Error> AppendCertificateList(const std::vector<std::shared_ptr<const info::Certificate>> &certificate_list);

		protected:
			struct HttpsCertificate
			{
				HttpsCertificate() = default;
				HttpsCertificate(std::shared_ptr<const info::Certificate> certificate, std::shared_ptr<ov::TlsContext> tls_context)
					: certificate(std::move(certificate)),
					  tls_context(std::move(tls_context))
				{
				}

				std::shared_ptr<const info::Certificate> certificate;
				std::shared_ptr<ov::TlsContext> tls_context;
			};

		protected:
			//--------------------------------------------------------------------
			// Implementation of PhysicalPortObserver
			//--------------------------------------------------------------------
			void OnConnected(const std::shared_ptr<ov::Socket> &remote) override;
			void OnDataReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddress &address, const std::shared_ptr<const ov::Data> &data) override;

		protected:
			bool HandleSniCallback(ov::TlsContext *tls_context, SSL *ssl, const ov::String &server_name);

		protected:
			ov::Mutex _https_certificate_map_mutex;

			// Certificate Name : HttpsCertificate
			std::map<ov::String, std::shared_ptr<HttpsCertificate>> _https_certificate_map OV_GUARDED_BY(_https_certificate_map_mutex);

		private:
			inline static std::atomic<bool> _accept_enabled{true};

			// Whether a connection closed for lack of a certificate has been logged since the last `InsertCertificate()`
			bool _no_certificate_logged OV_GUARDED_BY(_https_certificate_map_mutex) = false;

			// Whether a connection closed while accepting is disabled has been logged
			std::atomic<bool> _accept_disabled_logged{false};
		};
	}  // namespace svr
}  // namespace http
