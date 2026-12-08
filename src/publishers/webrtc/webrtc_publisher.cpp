//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#include "webrtc_publisher.h"

#include <modules/task_pool/task_pool.h>
#include <orchestrator/orchestrator.h>

#include <utility>

#include "config/config_manager.h"
#include "rtc_private.h"
#include "rtc_session.h"
#include "rtc_stream.h"
#include "webrtc_publisher_signalling_interceptor.h"

std::shared_ptr<WebRtcPublisher> WebRtcPublisher::Create(const cfg::Server &server_config, const std::shared_ptr<MediaRouterInterface> &router)
{
	auto webrtc = std::make_shared<WebRtcPublisher>(server_config, router);

	if (!webrtc->Start())
	{
		return nullptr;
	}
	return webrtc;
}

WebRtcPublisher::WebRtcPublisher(const cfg::Server &server_config, const std::shared_ptr<MediaRouterInterface> &router)
	: Publisher(server_config, router)
{
}

WebRtcPublisher::~WebRtcPublisher()
{
	logtt("WebRtcPublisher has been terminated finally");
}

bool WebRtcPublisher::StartSignallingServer(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config)
{
	auto &signalling_config = webrtc_bind_config.GetSignalling();

	bool is_configured;
	auto worker_count = signalling_config.GetWorkerCount(&is_configured);
	worker_count	  = is_configured ? worker_count : HTTP_SERVER_USE_DEFAULT_COUNT;

	bool is_port_configured;
	auto &port_config = signalling_config.GetPort(&is_port_configured);
	bool is_tls_port_configured;
	auto &tls_port_config = signalling_config.GetTlsPort(&is_tls_port_configured);

	if ((is_port_configured == false) && (is_tls_port_configured == false))
	{
		logtw("%s is disabled - No port is configured", GetPublisherName());
		return true;
	}

	auto signalling_server = std::make_shared<RtcSignallingServer>(server_config, webrtc_bind_config);
	signalling_server->AddObserver(RtcSignallingObserver::GetSharedPtr());

	auto interceptor = std::make_shared<WebRtcPublisherSignallingInterceptor>();

	if (signalling_server->Start(
			GetPublisherName(), "RtcSig",
			server_config.GetIPList(),
			is_port_configured, port_config.GetPort(),
			is_tls_port_configured, tls_port_config.GetPort(),
			worker_count, interceptor))
	{
		_signalling_server = std::move(signalling_server);

		return true;
	}

	return false;
}

bool WebRtcPublisher::StartWhepServer(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config)
{
	auto &signalling_config = webrtc_bind_config.GetSignalling();

	bool is_configured;
	auto worker_count = signalling_config.GetWorkerCount(&is_configured);
	worker_count	  = is_configured ? worker_count : HTTP_SERVER_USE_DEFAULT_COUNT;

	bool is_port_configured;
	auto &port_config = signalling_config.GetPort(&is_port_configured);
	bool is_tls_port_configured;
	auto &tls_port_config = signalling_config.GetTlsPort(&is_tls_port_configured);

	if ((is_port_configured == false) && (is_tls_port_configured == false))
	{
		return true;
	}

	// WHEP shares the signalling port; requests are told apart by `?direction=whep`
	auto whep_server = std::make_shared<WhipServer>(webrtc_bind_config, "whep");

	if (whep_server->Start(
			WhipObserver::GetSharedPtr(),
			GetPublisherName(), "WhepSig",
			server_config.GetIPList(),
			is_port_configured, port_config.GetPort(),
			is_tls_port_configured, tls_port_config.GetPort(),
			worker_count))
	{
		_whep_server = std::move(whep_server);
		return true;
	}

	return false;
}

bool WebRtcPublisher::StartICEPorts(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config)
{
	auto ice_port = IcePortManager::GetInstance()->CreateTurnServers(
		GetPublisherName(),
		IcePortObserver::GetSharedPtr(),
		server_config, webrtc_bind_config);

	if (ice_port == nullptr)
	{
		return false;
	}

	_ice_port = ice_port;

	return true;
}

bool WebRtcPublisher::Start()
{
	auto server_config		= GetServerConfig();
	auto webrtc_bind_config = server_config.GetBind().GetPublishers().GetWebrtc();

	if (webrtc_bind_config.IsParsed() == false)
	{
		logtw("%s is disabled by configuration", GetPublisherName());
		return true;
	}

	_default_transport = webrtc_bind_config.GetIceCandidates().GetDefaultTransport().UpperCaseString();
	_tcp_relay_force = webrtc_bind_config.GetIceCandidates().IsTcpRelayForce();

	if (StartSignallingServer(server_config, webrtc_bind_config) &&
		StartWhepServer(server_config, webrtc_bind_config) &&
		StartICEPorts(server_config, webrtc_bind_config))
	{
		return Publisher::Start();
	}

	logte("An error occurred while initialize %s. Stopping RtcSignallingServer...", GetPublisherName());

	if (_signalling_server != nullptr)
	{
		_signalling_server->Stop();
	}

	if (_whep_server != nullptr)
	{
		_whep_server->Stop();
	}

	IcePortManager::GetInstance()->Release(IcePortObserver::GetSharedPtr());

	return false;
}

bool WebRtcPublisher::Stop()
{
	IcePortManager::GetInstance()->Release(IcePortObserver::GetSharedPtr());

	if (_signalling_server != nullptr)
	{
		_signalling_server->RemoveObserver(RtcSignallingObserver::GetSharedPtr());
		_signalling_server->Stop();
	}

	if (_whep_server != nullptr)
	{
		_whep_server->Stop();
	}

	// No request arrives any more, and the streams stop without `DeleteStream()`, so what was admitted is closed here
	std::unordered_map<ov::String, WhepSession> whep_sessions;
	std::unordered_map<ov::String, WhepCounterOffer> whep_counter_offers;
	{
		std::lock_guard<std::mutex> lock(_whep_sessions_lock);
		whep_sessions.swap(_whep_sessions);
		whep_counter_offers.swap(_whep_counter_offers);
	}

	for (const auto &[session_key, counter_offer] : whep_counter_offers)
	{
		DiscardWhepCounterOffer(counter_offer);
	}

	for (const auto &[session_key, whep_session] : whep_sessions)
	{
		SendCloseAdmissionWebhooks(whep_session.request_info);
	}

	return Publisher::Stop();
}

bool WebRtcPublisher::DisconnectSessionInternal(const std::shared_ptr<RtcSession> &session)
{
	auto stream = std::dynamic_pointer_cast<RtcStream>(session->GetStream());

	stream->RemoveSession(session->GetId());

	MonitorInstance->OnSessionDisconnected(*stream, PublisherType::Webrtc);

	session->Stop();

	return true;
}

void WebRtcPublisher::OnSessionConnected(const std::shared_ptr<RtcStream> &stream, const std::shared_ptr<RtcSession> &session)
{
	MonitorInstance->OnSessionConnected(*stream, PublisherType::Webrtc);
}

bool WebRtcPublisher::OnCreateHost(const info::Host &host_info)
{
	if (host_info.GetCertificate() == nullptr)
	{
		return true;
	}

	bool result = true;

	if (_signalling_server != nullptr)
	{
		result = _signalling_server->InsertCertificate(host_info.GetCertificate());
	}

	if (_whep_server != nullptr)
	{
		result = _whep_server->InsertCertificate(host_info.GetCertificate()) && result;
	}

	return result;
}

bool WebRtcPublisher::OnDeleteHost(const info::Host &host_info)
{
	if (host_info.GetCertificate() == nullptr)
	{
		return true;
	}

	bool result = true;

	if (_signalling_server != nullptr)
	{
		result = _signalling_server->RemoveCertificate(host_info.GetCertificate());
	}

	if (_whep_server != nullptr)
	{
		result = _whep_server->RemoveCertificate(host_info.GetCertificate()) && result;
	}

	return result;
}

bool WebRtcPublisher::OnUpdateCertificate(const info::Host &host_info)
{
	return OnCreateHost(host_info);
}

std::shared_ptr<pub::Application> WebRtcPublisher::OnCreatePublisherApplication(const info::Application &application_info)
{
	if (IsModuleAvailable() == false)
	{
		return nullptr;
	}

	if (_whep_server != nullptr)
	{
		bool is_parsed;
		auto cross_domains = application_info.GetConfig().GetPublishers().GetWebrtcPublisher().GetCrossDomains(&is_parsed);
		if (is_parsed == false)
		{
			// Players are usually on another origin, so WHEP is open to all unless configured
			cross_domains.AllowAll();
		}
		_whep_server->SetCors(application_info.GetVHostAppName(), cross_domains);
	}

	// The application only holds a weak reference, since the publisher outlives it
	std::weak_ptr<WebRtcPublisher> weak_publisher = Publisher::GetSharedPtrAs<WebRtcPublisher>();
	auto whep_session_closer					  = [weak_publisher](const std::shared_ptr<RtcSession> &session) {
		auto publisher = weak_publisher.lock();
		if (publisher != nullptr)
		{
			publisher->DisconnectWhepSession(session, true);
		}
	};

	return RtcApplication::Create(pub::Publisher::GetSharedPtrAs<pub::Publisher>(), application_info, _ice_port, _signalling_server, whep_session_closer);
}

bool WebRtcPublisher::OnDeletePublisherApplication(const std::shared_ptr<pub::Application> &application)
{
	return true;
}

/*
 * Signalling Implementation
 */

WebRtcPublisher::PlaybackRequest WebRtcPublisher::AuthorizePlayback(const std::shared_ptr<const http::svr::HttpRequest> &request,
																	const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name)
{
	PlaybackRequest playback;

	auto final_url = ov::Url::Parse(request->GetUri());
	if (final_url == nullptr)
	{
		logte("Could not parse the url: %s", request->GetUri().CStr());
		playback.status_code = http::StatusCode::BadRequest;
		playback.reason		 = "Invalid URI";
		return playback;
	}

	// PORT can be omitted if port is default port, but SignedPolicy requires this information.
	if (final_url->Port() == 0)
	{
		final_url->SetPort(request->GetRemote()->GetLocalAddress()->Port());
	}

	playback.requested_url					   = final_url;
	playback.vhost_app_name					   = vhost_app_name;
	playback.host_name						   = host_name;
	playback.stream_name					   = stream_name;
	playback.file_name						   = final_url->File();

	auto request_info						   = std::make_shared<ac::RequestInfo>(final_url, nullptr, request->GetRemote(), request);
	auto [signed_policy_result, signed_policy] = Publisher::VerifyBySignedPolicy(request_info);
	if (signed_policy_result == AccessController::VerificationResult::Pass)
	{
		playback.session_life_time = signed_policy->GetStreamExpireEpochMSec();
	}
	else if (signed_policy_result == AccessController::VerificationResult::Error)
	{
		playback.status_code = http::StatusCode::Unauthorized;
		playback.reason		 = "SignedPolicy error";
		return playback;
	}
	else if (signed_policy_result == AccessController::VerificationResult::Fail)
	{
		logtw("%s", signed_policy->GetErrMessage().CStr());
		playback.status_code = http::StatusCode::Unauthorized;
		playback.reason		 = signed_policy->GetErrMessage();
		return playback;
	}

	// Admission Webhooks
	auto [webhooks_result, admission_webhooks] = VerifyByAdmissionWebhooks(request_info);
	if (webhooks_result == AccessController::VerificationResult::Pass)
	{
		// Lifetime
		if (admission_webhooks->GetLifetime() != 0)
		{
			// Choice smaller value
			auto stream_expired_msec_from_webhooks = ov::Clock::NowMSec() + admission_webhooks->GetLifetime();
			if (playback.session_life_time == 0 || stream_expired_msec_from_webhooks < playback.session_life_time)
			{
				playback.session_life_time = stream_expired_msec_from_webhooks;
			}
		}

		// Redirect URL
		if (admission_webhooks->GetNewURL() != nullptr)
		{
			final_url = admission_webhooks->GetNewURL();
			if (final_url->Port() == 0)
			{
				final_url->SetPort(request->GetRemote()->GetLocalAddress()->Port());
			}

			playback.vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(final_url->Host(), final_url->App());
			playback.host_name		= final_url->Host();
			playback.stream_name	= final_url->Stream();
			playback.file_name		= final_url->File();
		}
	}
	else if (webhooks_result == AccessController::VerificationResult::Error)
	{
		logtw("AdmissionWebhooks error : %s", final_url->ToUrlString().CStr());
		playback.status_code = http::StatusCode::Unauthorized;
		playback.reason		 = "AdmissionWebhooks error";
		return playback;
	}
	else if (webhooks_result == AccessController::VerificationResult::Fail)
	{
		logtw("AdmissionWebhooks error : %s", admission_webhooks->GetErrReason().CStr());
		playback.status_code = http::StatusCode::Unauthorized;
		playback.reason		 = "AdmissionWebhooks error";
		return playback;
	}

	playback.final_url	  = final_url;
	playback.request_info = std::make_shared<ac::RequestInfo>(playback.requested_url, final_url, request->GetRemote(), request);
	playback.status_code  = http::StatusCode::OK;

	return playback;
}

std::shared_ptr<RtcStream> WebRtcPublisher::GetPlayableStream(const PlaybackRequest &playback)
{
	auto stream = std::static_pointer_cast<RtcStream>(GetStream(playback.vhost_app_name, playback.stream_name));
	if (stream == nullptr)
	{
		stream = std::dynamic_pointer_cast<RtcStream>(PullStream(playback.final_url, playback.vhost_app_name, playback.host_name, playback.stream_name));
		if (stream != nullptr)
		{
			logti("URL %s is requested", stream->GetMediaSource().CStr());
		}
	}

	if (stream == nullptr)
	{
		logte("Cannot find stream (%s/%s)", playback.vhost_app_name.CStr(), playback.stream_name.CStr());
		return nullptr;
	}

	// TODO(Getroot): Improve this so that the player's first request is played immediately. This policy was temporarily changed due to a performance issue at the edge.
	if (stream->WaitUntilStart(0) == false)
	{
		logtw("(%s/%s) stream has created but not started.", playback.vhost_app_name.CStr(), playback.stream_name.CStr());
		return nullptr;
	}

	return stream;
}

std::vector<RtcIceCandidate> WebRtcPublisher::GetIceCandidates(const std::shared_ptr<const ov::Url> &url, bool *tcp_relay)
{
	bool relay_offered = false;
	std::vector<RtcIceCandidate> ice_candidates;

	auto transport = url->GetQueryValue("transport").UpperCaseString();
	// ?transport policy (falls back to <DefaultTransport> config when not specified):
	//   udp      → UDP candidates only
	//   tcp      → TCP direct-ICE candidates only (RFC 6544)
	//   relay    → unreachable dummy candidate + tcp_relay=true; direct pairs fail, player must use TURN relay
	//   udptcp   → all direct candidates (UDP + TCP)
	//   all      → all direct candidates (UDP + TCP) + tcp_relay=true (relay fallback)
	// <DefaultTransport> default: udptcp
	if (transport.IsEmpty())
	{
		transport = _default_transport;
	}

	// TcpRelayForce=true globally forces relay-only behavior (same as ?transport=relay)
	if (_tcp_relay_force)
	{
		transport = "RELAY";
	}

	const auto &udp_groups = _udp_candidate_groups;
	const auto &tcp_groups = _tcp_candidate_groups;
	auto index = _current_ice_candidate_index++;

	if (transport == "UDP")
	{
		if (!udp_groups.empty())
			for (const auto &c : udp_groups[index % udp_groups.size()])
				ice_candidates.push_back(c);
	}
	else if (transport == "TCP")
	{
		if (!tcp_groups.empty())
			for (const auto &c : tcp_groups[index % tcp_groups.size()])
				ice_candidates.push_back(c);
	}
	else if (transport == "RELAY")
	{
		relay_offered = true;
		ice_candidates.push_back(RtcIceCandidate("UDP", RELAY_MODE_DUMMY_IP4_CANDIDATE, RELAY_MODE_DUMMY_PORT, 0, ""));
	}
	else
	{
		// ALL: UDP + TCP + relay fallback; UDPTCP or unknown: UDP + TCP, no relay
		if (transport == "ALL") relay_offered = true;
		if (!udp_groups.empty())
			for (const auto &c : udp_groups[index % udp_groups.size()])
				ice_candidates.push_back(c);
		if (!tcp_groups.empty())
			for (const auto &c : tcp_groups[index % tcp_groups.size()])
				ice_candidates.push_back(c);
	}

	if (tcp_relay != nullptr)
	{
		*tcp_relay = relay_offered;
	}

	return ice_candidates;
}

// Called when receives request offer sdp from client
std::shared_ptr<const SessionDescription> WebRtcPublisher::OnRequestOffer(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
																		  const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
																		  std::vector<RtcIceCandidate> *ice_candidates, bool &tcp_relay)
{
	auto playback = AuthorizePlayback(ws_session->GetRequest(), vhost_app_name, host_name, stream_name);
	if (playback.status_code != http::StatusCode::OK)
	{
		return nullptr;
	}

	auto stream = GetPlayableStream(playback);
	if (stream == nullptr)
	{
		return nullptr;
	}

	auto file_sdp = stream->GetSessionDescription(playback.file_name);
	if (file_sdp == nullptr)
	{
		logte("Cannot find file (%s/%s/%s)", playback.vhost_app_name.CStr(), playback.stream_name.CStr(), playback.file_name.CStr());
		return nullptr;
	}

	*ice_candidates			 = GetIceCandidates(playback.final_url, &tcp_relay);

	// Copy SDP
	auto session_description = std::make_shared<SessionDescription>(*file_sdp);

	session_description->SetOrigin("OvenMediaEngine", ov::Unique::GenerateUint32(), 2, "IN", 4, "127.0.0.1");
	session_description->SetIceUfrag(_ice_port->ReserveOfferUfrag(session_description->GetIcePwd()));
	session_description->Update();

	// Passed AccessControl
	ws_session->AddUserData("authorized", true);
	ws_session->AddUserData("final_url", playback.final_url->ToUrlString(true));
	ws_session->AddUserData("requested_url", playback.requested_url->ToUrlString(true));
	ws_session->AddUserData("stream_expired", playback.session_life_time);

	return session_description;
}

// Called when receives an answer sdp from client
bool WebRtcPublisher::OnAddRemoteDescription(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
											 const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
											 const std::shared_ptr<const SessionDescription> &offer_sdp,
											 const std::shared_ptr<const SessionDescription> &answer_sdp)
{
	auto [autorized_exist, authorized] = ws_session->GetUserData("authorized");
	ov::String requested_uri, final_uri;
	uint64_t session_life_time = 0;
	if (autorized_exist == true && std::holds_alternative<bool>(authorized) == true && std::get<bool>(authorized) == true)
	{
		auto [requested_url_exist, requested_url] = ws_session->GetUserData("requested_url");
		if (requested_url_exist == true && std::holds_alternative<ov::String>(requested_url) == true)
		{
			requested_uri = std::get<ov::String>(requested_url);
		}
		else
		{
			return false;
		}

		auto [final_url_exist, final_url] = ws_session->GetUserData("final_url");
		if (final_url_exist == true && std::holds_alternative<ov::String>(final_url) == true)
		{
			final_uri = std::get<ov::String>(final_url);
		}
		else
		{
			return false;
		}

		auto [stream_expired_exist, stream_expired] = ws_session->GetUserData("stream_expired");
		if (stream_expired_exist == true && std::holds_alternative<uint64_t>(stream_expired) == true)
		{
			session_life_time = std::get<uint64_t>(stream_expired);
		}
		else
		{
			return false;
		}
	}
	else
	{
		// This client was unauthoized when request offer situation
		return false;
	}

	auto requested_url = ov::Url::Parse(requested_uri);
	if (requested_url == nullptr)
	{
		logte("Could not parse the url: %s", requested_uri.CStr());
		return false;
	}

	auto final_url = ov::Url::Parse(final_uri);
	if (final_url == nullptr)
	{
		logte("Could not parse the url: %s", final_uri.CStr());
		return false;
	}

	auto final_vhost_app_name  = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(final_url->Host(), final_url->App());
	auto final_stream_name	   = final_url->Stream();
	auto final_file_name	   = final_url->File();

	auto request			   = ws_session->GetRequest();
	auto remote_address		   = request->GetRemote()->GetRemoteAddress();

	ov::String remote_sdp_text = answer_sdp->ToString();
	logtt("OnAddRemoteDescription: %s", remote_sdp_text.CStr());

	auto application = GetApplicationByName(final_vhost_app_name);
	auto stream		 = std::static_pointer_cast<RtcStream>(GetStream(final_vhost_app_name, final_stream_name));
	if (!stream)
	{
		logte("Cannot find stream (%s/%s)", final_vhost_app_name.CStr(), final_stream_name.CStr());
		return false;
	}

	auto ice_session_id = _ice_port->IssueUniqueSessionId();
	auto session		= RtcSession::Create(Publisher::GetSharedPtrAs<WebRtcPublisher>(), application, stream, final_file_name, offer_sdp, answer_sdp, _ice_port, ice_session_id, ws_session);
	if (session != nullptr)
	{
		session->SetRequestedUrl(requested_url);
		session->SetFinalUrl(final_url);
		if (stream->AddSession(session) == false)
		{
			session->Stop();
			return false;
		}

		OnSessionConnected(stream, session);

		auto ice_timeout = application->GetConfig().GetPublishers().GetWebrtcPublisher().GetTimeout();
		_ice_port->AddSession(IcePortObserver::GetSharedPtr(), ice_session_id, IceSession::Role::CONTROLLING, offer_sdp, answer_sdp, ice_timeout, session_life_time, session);
	}
	else
	{
		logte("Cannot create session for (%s/%s/%s)", final_vhost_app_name.CStr(), final_stream_name.CStr(), final_file_name.CStr());
		return false;
	}

	return true;
}

bool WebRtcPublisher::OnChangeRendition(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
										bool change_rendition, const ov::String &rendition_name, bool change_auto, bool &auto_abr,
										const std::shared_ptr<const SessionDescription> &offer_sdp,
										const std::shared_ptr<const SessionDescription> &peer_sdp)
{
	auto [autorized_exist, authorized] = ws_session->GetUserData("authorized");
	ov::String uri;
	if (autorized_exist == true && std::holds_alternative<bool>(authorized) == true && std::get<bool>(authorized) == true)
	{
		auto [final_url_exist, final_url] = ws_session->GetUserData("final_url");
		if (final_url_exist == true && std::holds_alternative<ov::String>(final_url) == true)
		{
			uri = std::get<ov::String>(final_url);
		}
		else
		{
			return false;
		}
	}
	else
	{
		// This client was unauthoized when request offer situation
		return false;
	}

	auto parsed_url = ov::Url::Parse(uri);
	if (parsed_url == nullptr)
	{
		logte("Could not parse the url: %s", uri.CStr());
		return false;
	}

	auto final_vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(parsed_url->Host(), parsed_url->App());
	auto final_stream_name	  = parsed_url->Stream();

	logtt("ChangeRendition command received : %s/%s/%u", final_vhost_app_name.CStr(), final_stream_name.CStr(), offer_sdp->GetSessionId());

	// Find Stream
	auto stream = std::static_pointer_cast<RtcStream>(GetStream(final_vhost_app_name, final_stream_name));
	if (!stream)
	{
		logte("To change rendition in session(%u) failed. Cannot find stream (%s/%s)", offer_sdp->GetSessionId(), final_vhost_app_name.CStr(), final_stream_name.CStr());
		return false;
	}

	auto session = std::static_pointer_cast<RtcSession>(stream->GetSession(offer_sdp->GetSessionId()));
	if (session == nullptr)
	{
		logte("To change rendition in session(%d) failed. Cannot find session by offer sdp session id", offer_sdp->GetSessionId());
		return false;
	}

	if (change_auto == true)
	{
		session->SetAutoAbr(auto_abr);
	}

	if (change_rendition == true)
	{
		session->RequestChangeRendition(rendition_name);
	}

	return true;
}

bool WebRtcPublisher::OnStopCommand(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
									const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
									const std::shared_ptr<const SessionDescription> &offer_sdp,
									const std::shared_ptr<const SessionDescription> &peer_sdp)
{
	logti("Stop command received : %s/%s/%u", vhost_app_name.CStr(), stream_name.CStr(), offer_sdp->GetSessionId());

	info::VHostAppName final_vhost_app_name = vhost_app_name;
	ov::String final_stream_name			= stream_name;

	auto [final_url_exist, url]				= ws_session->GetUserData("final_url");
	if (final_url_exist == true && std::holds_alternative<ov::String>(url) == true)
	{
		ov::String uri					   = std::get<ov::String>(url);

		std::shared_ptr<ov::Url> final_url = ov::Url::Parse(uri);
		if (final_url == nullptr)
		{
			logte("Could not parse the url: %s", uri.CStr());
			return false;
		}

		final_vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(final_url->Host(), final_url->App());
		final_stream_name	 = final_url->Stream();
	}

	// Find Stream
	auto stream = std::static_pointer_cast<RtcStream>(GetStream(final_vhost_app_name, final_stream_name));
	if (!stream)
	{
		logte("To stop session failed. Cannot find stream (%s/%s)", vhost_app_name.CStr(), stream_name.CStr());
		return false;
	}

	auto session = std::static_pointer_cast<RtcSession>(stream->GetSession(offer_sdp->GetSessionId()));
	if (session == nullptr)
	{
		logte("To stop session failed. Cannot find session by offer sdp session id (%u)", offer_sdp->GetSessionId());
		return false;
	}

	// Send Close to Admission Webhooks
	auto request	   = ws_session->GetRequest();
	auto requested_url = session->GetRequestedUrl();
	auto final_url	   = session->GetFinalUrl();
	auto request_info  = std::make_shared<ac::RequestInfo>(requested_url, final_url, request->GetRemote(), request);
	SendCloseAdmissionWebhooks(request_info);

	DisconnectSessionInternal(session);

	_ice_port->RemoveSession(session->GetIceSessionId());

	return true;
}

bool WebRtcPublisher::OnIceCandidate(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
									 const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
									 const std::shared_ptr<RtcIceCandidate> &candidate,
									 const ov::String &username_fragment)
{
	return true;
}

void WebRtcPublisher::OnNegotiationFinished(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
											const std::shared_ptr<const SessionDescription> &offer_sdp,
											NegotiationResult result)
{
	// On Completed the session already took the ufrag over, so this is a no-op
	_ice_port->ReleaseOfferUfrag(offer_sdp->GetIceUfrag());
}

/*
 * WHEP Implementation
 */

WhipObserver::Answer WebRtcPublisher::OnSdpOffer(const std::shared_ptr<const http::svr::HttpRequest> &request,
												 const std::shared_ptr<const SessionDescription> &offer_sdp)
{
	auto url = request->GetParsedUri();
	if ((url == nullptr) || url->Host().IsEmpty() || url->App().IsEmpty() || url->Stream().IsEmpty())
	{
		return {http::StatusCode::BadRequest, "Invalid URI"};
	}

	auto vhost_app_name = ocst::Orchestrator::GetInstance()->ResolveApplicationNameFromDomain(url->Host(), url->App());

	auto playback		= AuthorizePlayback(request, vhost_app_name, url->Host(), url->Stream());
	if (playback.status_code != http::StatusCode::OK)
	{
		return {playback.status_code, playback.reason};
	}

	// An admitted offer that ends without a session is closed here, on the HTTP worker, as WebSocket signalling closes on its own thread
	auto close_admission = [&]() {
		SendCloseAdmissionWebhooks(playback.request_info);
	};

	auto application = GetApplicationByName(playback.vhost_app_name);
	auto stream		 = GetPlayableStream(playback);
	if ((application == nullptr) || (stream == nullptr))
	{
		close_admission();
		return {http::StatusCode::NotFound, "Could not find the stream"};
	}

	auto file_sdp = stream->GetSessionDescription(playback.file_name);
	if (file_sdp == nullptr)
	{
		logte("Cannot find file (%s/%s/%s)", playback.vhost_app_name.CStr(), playback.stream_name.CStr(), playback.file_name.CStr());
		close_admission();
		return {http::StatusCode::NotFound, "Could not find the playlist"};
	}

	if (application->GetConfig().GetPublishers().GetWebrtcPublisher().IsOriginMode())
	{
		return CreateWhepCounterOffer(playback, stream, file_sdp);
	}

	// `WhipServer` adds the TURN `Link` headers by the same `?transport=` policy
	auto rtc_ice_candidates = GetIceCandidates(playback.final_url);
	std::vector<IceCandidate> ice_candidates(rtc_ice_candidates.begin(), rtc_ice_candidates.end());

	auto negotiation = stream->NegotiateWhepAnswer(file_sdp, offer_sdp, _ice_port->GenerateUfrag(), ice_candidates);
	if (negotiation == nullptr)
	{
		close_admission();
		return {http::StatusCode::BadRequest, "No media in the offer can be sent"};
	}

	// Knowing the key is what authorizes a DELETE
	auto session_key	= ov::Random::GenerateSecureString(32);
	ReserveWhepSession(session_key, playback.request_info);

	auto ice_session_id = _ice_port->IssueUniqueSessionId();
	// The local SDP is this server's answer and the peer SDP is the player's offer
	auto session		= RtcSession::Create(Publisher::GetSharedPtrAs<WebRtcPublisher>(), application, stream, playback.file_name, negotiation->answer_sdp, offer_sdp, _ice_port, ice_session_id, nullptr, negotiation);
	if (session == nullptr)
	{
		logte("Cannot create session for (%s/%s/%s)", playback.vhost_app_name.CStr(), playback.stream_name.CStr(), playback.file_name.CStr());
		if (TakeWhepSession(session_key).has_value())
		{
			close_admission();
		}
		return {http::StatusCode::InternalServerError, "Could not create the session"};
	}

	// The player offered, so it is the controlling agent
	auto [status_code, reason] = StartWhepSession(session_key, session, playback, IceSession::Role::CONTROLLED);
	if (status_code != http::StatusCode::OK)
	{
		return {status_code, reason};
	}

	WhipObserver::Answer answer(session_key, ov::Random::GenerateSecureString(8), negotiation->answer_sdp, playback.vhost_app_name.GetVHostName(), playback.vhost_app_name.GetAppName(), http::StatusCode::Created);

	return answer;
}

WhipObserver::Answer WebRtcPublisher::OnTrickleCandidate(const std::shared_ptr<const http::svr::HttpRequest> &request,
														 const ov::String &session_id,
														 const ov::String &if_match,
														 const std::shared_ptr<const SessionDescription> &patch)
{
	{
		std::lock_guard<std::mutex> lock(_whep_sessions_lock);
		if ((_whep_sessions.find(session_id) == _whep_sessions.end()) && (_whep_counter_offers.find(session_id) == _whep_counter_offers.end()))
		{
			return {http::StatusCode::NotFound, "Could not find the session"};
		}
	}

	// The candidates are not needed: the player's connectivity checks arrive from them,
	// and this server learns each as a peer-reflexive candidate
	return {http::StatusCode::NoContent, ""};
}

WhipObserver::Answer WebRtcPublisher::OnSessionDelete(const std::shared_ptr<const http::svr::HttpRequest> &request,
													  const ov::String &session_key)
{
	// The counter-offer first: a PATCH moves the key to the sessions in one step, so the key is found in one of the two whichever runs first
	if (auto counter_offer = TakeWhepCounterOffer(session_key); counter_offer.has_value())
	{
		DiscardWhepCounterOffer(*counter_offer);

		return {http::StatusCode::OK, counter_offer->playback.final_url->Host(), counter_offer->playback.final_url->App()};
	}

	auto whep_session = TakeWhepSession(session_key);
	if (whep_session.has_value() == false)
	{
		logtw("Could not find the WHEP session: %s", session_key.CStr());
		return {http::StatusCode::NotFound, "Could not find the session"};
	}

	auto final_url = whep_session->request_info->GetBackendUrl();

	// Closed before the response, as WebSocket signalling does, so the player's next offer cannot overtake it at the control server
	SendCloseAdmissionWebhooks(whep_session->request_info);

	// A session still being started (a DELETE racing the answer to a counter-offer) is undone by `StartWhepSession`
	if (whep_session->started)
	{
		DisconnectWhepSessionInternal(whep_session->session, true);
	}

	return {http::StatusCode::OK, final_url->Host(), final_url->App()};
}

WhipObserver::Answer WebRtcPublisher::OnSdpAnswer(const std::shared_ptr<const http::svr::HttpRequest> &request,
												  const ov::String &session_id,
												  const std::shared_ptr<const SessionDescription> &answer_sdp)
{
	// The player holds the key, so it stays known while the answer is applied and a DELETE meanwhile is seen
	auto counter_offer = TakeWhepCounterOffer(session_id, /*reserve_session=*/true);
	if (counter_offer.has_value() == false)
	{
		if (HasWhepSession(session_id))
		{
			// The session exists but has no offer to answer, so the request cannot be applied to it (draft-ietf-wish-whep section 4.1.1)
			return {http::StatusCode::UnprocessableContent, "The session is already established"};
		}

		logtw("Could not find the WHEP counter-offer: %s", session_id.CStr());
		return {http::StatusCode::NotFound, "Could not find the counter-offer"};
	}

	auto answer = AcceptWhepAnswer(session_id, *counter_offer, answer_sdp);

	// An ICE session, if added, has already taken over the paths the player checked before answering
	_ice_port->ReleaseOfferUfrag(counter_offer->offer_sdp->GetIceUfrag());

	return answer;
}

WhipObserver::Answer WebRtcPublisher::CreateWhepCounterOffer(const PlaybackRequest &playback, const std::shared_ptr<RtcStream> &stream,
															 const std::shared_ptr<const SessionDescription> &file_sdp)
{
	// `WhipServer` adds the TURN `Link` headers by the same `?transport=` policy
	auto ice_candidates = GetIceCandidates(playback.final_url);

	// The same offer as WebSocket signalling gives, in the stream's own numbering
	auto offer_sdp		= std::make_shared<SessionDescription>(*file_sdp);
	offer_sdp->SetOrigin("OvenMediaEngine", ov::Unique::GenerateUint32(), 2, "IN", 4, "127.0.0.1");
	// Its own password, not the one the copied playlist SDP gives every session (RFC 8445 section 5.4)
	offer_sdp->SetIcePwd(ov::Random::GenerateSecureString(32));
	offer_sdp->SetIceUfrag(_ice_port->ReserveOfferUfrag(offer_sdp->GetIcePwd()));

	// WebSocket signalling sends the candidates beside the SDP; over WHEP they go in each m-line
	const auto media_list = offer_sdp->GetMediaList();
	offer_sdp->Release();
	for (const auto &media_desc : media_list)
	{
		auto media_with_candidates = std::make_shared<MediaDescription>(*media_desc);
		for (const auto &ice_candidate : ice_candidates)
		{
			media_with_candidates->AddIceCandidate(std::make_shared<IceCandidate>(ice_candidate));
		}
		media_with_candidates->Update();
		offer_sdp->AddMedia(media_with_candidates);
	}
	offer_sdp->Update();

	auto session_key = ov::Random::GenerateSecureString(32);
	{
		std::lock_guard<std::mutex> lock(_whep_sessions_lock);
		_whep_counter_offers[session_key] = {playback, stream, offer_sdp};
	}

	// A counter-offer without `valid-until` is valid for 30 seconds (draft-ietf-wish-whep section 4.3.2)
	std::weak_ptr<WebRtcPublisher> weak_publisher = Publisher::GetSharedPtrAs<WebRtcPublisher>();
	auto posted									  = ov::TaskPool::GetInstance()->PostDelayed(30 * 1000, [weak_publisher, session_key]() {
		auto publisher = weak_publisher.lock();
		if (publisher == nullptr)
		{
			return;
		}

		auto counter_offer = publisher->TakeWhepCounterOffer(session_key);
		if (counter_offer.has_value())
		{
			logti("WHEP counter-offer was not answered in time: %s/%s", counter_offer->playback.vhost_app_name.CStr(), counter_offer->playback.stream_name.CStr());
			publisher->DiscardWhepCounterOffer(*counter_offer);
		}
	}, ov::TaskPool::Priority::Low, ov::TaskPool::kNoLimit);

	// Refused only while the pool stops or has no worker; an offer that would never expire is withdrawn
	if (posted == false)
	{
		if (auto counter_offer = TakeWhepCounterOffer(session_key); counter_offer.has_value())
		{
			DiscardWhepCounterOffer(*counter_offer);
		}
		return {http::StatusCode::ServiceUnavailable, "Could not keep the counter-offer"};
	}

	WhipObserver::Answer answer(session_key, ov::Random::GenerateSecureString(8), offer_sdp, playback.vhost_app_name.GetVHostName(), playback.vhost_app_name.GetAppName(), http::StatusCode::NotAcceptable);

	return answer;
}

WhipObserver::Answer WebRtcPublisher::AcceptWhepAnswer(const ov::String &session_key, const WhepCounterOffer &counter_offer,
													   const std::shared_ptr<const SessionDescription> &answer_sdp)
{
	const auto &playback  = counter_offer.playback;
	const auto &offer_sdp = counter_offer.offer_sdp;

	// The entry was reserved by the caller, who also releases the ufrag; whoever takes the entry sends the closing
	auto close_admission  = [&]() {
		 if (TakeWhepSession(session_key).has_value())
		 {
			 SendCloseAdmissionWebhooks(playback.request_info);
		 }
	};

	if (answer_sdp->GetMediaList().size() != offer_sdp->GetMediaList().size())
	{
		close_admission();
		return {http::StatusCode::BadRequest, "The answer must have an m-line for each m-line of the offer"};
	}

	auto application = GetApplicationByName(playback.vhost_app_name);
	auto stream		 = counter_offer.stream.lock();
	if ((application == nullptr) || (stream == nullptr) || (GetStream(playback.vhost_app_name, playback.stream_name) != stream))
	{
		close_admission();
		return {http::StatusCode::NotFound, "The stream has ended"};
	}

	auto ice_session_id = _ice_port->IssueUniqueSessionId();
	// The local SDP is this server's counter-offer and the peer SDP is the player's answer
	auto session		= RtcSession::Create(Publisher::GetSharedPtrAs<WebRtcPublisher>(), application, stream, playback.file_name, offer_sdp, answer_sdp, _ice_port, ice_session_id, nullptr);
	if (session == nullptr)
	{
		logtw("Could not accept the WHEP answer for %s/%s/%s", playback.vhost_app_name.CStr(), playback.stream_name.CStr(), playback.file_name.CStr());
		close_admission();
		return {http::StatusCode::BadRequest, "The answer does not accept the offer"};
	}

	// This server offered, so it is the controlling agent
	auto [status_code, reason] = StartWhepSession(session_key, session, playback, IceSession::Role::CONTROLLING);
	if (status_code != http::StatusCode::OK)
	{
		return {status_code, reason};
	}

	WhipObserver::Answer answer(http::StatusCode::NoContent, "");

	return answer;
}

std::optional<WebRtcPublisher::WhepCounterOffer> WebRtcPublisher::TakeWhepCounterOffer(const ov::String &session_key, bool reserve_session)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);

	auto it = _whep_counter_offers.find(session_key);
	if (it == _whep_counter_offers.end())
	{
		return std::nullopt;
	}

	auto counter_offer = std::move(it->second);
	_whep_counter_offers.erase(it);

	if (reserve_session)
	{
		_whep_sessions[session_key] = {nullptr, counter_offer.playback.request_info};
	}

	return counter_offer;
}

void WebRtcPublisher::DiscardWhepCounterOffer(const WhepCounterOffer &counter_offer)
{
	_ice_port->ReleaseOfferUfrag(counter_offer.offer_sdp->GetIceUfrag());
	// On an HTTP worker or the expiry task, neither of which has to hand the closing off
	SendCloseAdmissionWebhooks(counter_offer.playback.request_info);
}

std::pair<http::StatusCode, ov::String> WebRtcPublisher::StartWhepSession(const ov::String &session_key, const std::shared_ptr<RtcSession> &session,
																		  const PlaybackRequest &playback, IceSession::Role role)
{
	auto stream = std::static_pointer_cast<RtcStream>(session->GetStream());

	session->SetWhepSessionKey(session_key);
	session->SetRequestedUrl(playback.requested_url);
	session->SetFinalUrl(playback.final_url);

	// Reserved before the session was created; a DELETE meanwhile took the entry and sent the closing
	if (RegisterWhepSession(session_key, session) == false)
	{
		session->Stop();
		return {http::StatusCode::NotFound, "The session has ended"};
	}

	// Whoever takes the entry sends the closing
	if (stream->AddSession(session) == false)
	{
		if (TakeWhepSession(session_key).has_value())
		{
			SendCloseAdmissionWebhooks(playback.request_info);
		}
		session->Stop();
		return {http::StatusCode::InternalServerError, "Could not add the session"};
	}

	OnSessionConnected(stream, session);

	auto ice_timeout = session->GetApplication()->GetConfig().GetPublishers().GetWebrtcPublisher().GetTimeout();
	if (_ice_port->AddSession(IcePortObserver::GetSharedPtr(), session->GetIceSessionId(), role, session->GetOfferSDP(), session->GetPeerSDP(), ice_timeout, playback.session_life_time, session) == false)
	{
		if (TakeWhepSession(session_key).has_value())
		{
			SendCloseAdmissionWebhooks(playback.request_info);
		}
		DisconnectWhepSessionInternal(session, false);
		return {http::StatusCode::InternalServerError, "Could not add the ICE session"};
	}

	// An entry taken meanwhile (a DELETE racing the answer to a counter-offer, the stream deleted) had its closing sent
	// by the taker, who left the session to this thread
	if (MarkWhepSessionStarted(session_key, session) == false)
	{
		DisconnectWhepSessionInternal(session, true);
		return {http::StatusCode::NotFound, "The session has ended"};
	}

	return {http::StatusCode::OK, ""};
}

void WebRtcPublisher::ReserveWhepSession(const ov::String &session_key, const std::shared_ptr<const ac::RequestInfo> &request_info)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);
	_whep_sessions[session_key] = {nullptr, request_info};
}

bool WebRtcPublisher::RegisterWhepSession(const ov::String &session_key, const std::shared_ptr<RtcSession> &session)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);

	auto it = _whep_sessions.find(session_key);
	if (it == _whep_sessions.end())
	{
		return false;
	}

	it->second.session = session;

	return true;
}

bool WebRtcPublisher::HasWhepSession(const ov::String &session_key)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);
	return _whep_sessions.find(session_key) != _whep_sessions.end();
}

std::optional<WebRtcPublisher::WhepSession> WebRtcPublisher::TakeWhepSession(const ov::String &session_key)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);

	auto it = _whep_sessions.find(session_key);
	if (it == _whep_sessions.end())
	{
		return std::nullopt;
	}

	auto whep_session = std::move(it->second);
	_whep_sessions.erase(it);

	return whep_session;
}

bool WebRtcPublisher::MarkWhepSessionStarted(const ov::String &session_key, const std::shared_ptr<RtcSession> &session)
{
	std::lock_guard<std::mutex> lock(_whep_sessions_lock);

	auto it = _whep_sessions.find(session_key);
	if ((it == _whep_sessions.end()) || (it->second.session != session))
	{
		return false;
	}

	it->second.started = true;

	return true;
}

void WebRtcPublisher::DisconnectWhepSessionInternal(const std::shared_ptr<RtcSession> &session, bool remove_ice_session)
{
	DisconnectSessionInternal(session);

	if (remove_ice_session)
	{
		_ice_port->RemoveSession(session->GetIceSessionId());
	}
	else
	{
		// Removed by the IcePort's next timer, which notifies `Closed` once more
		_ice_port->DisconnectSession(session->GetIceSessionId());
	}
}

bool WebRtcPublisher::DisconnectWhepSession(const std::shared_ptr<RtcSession> &session, bool remove_ice_session)
{
	auto whep_session = TakeWhepSession(session->GetWhepSessionKey());
	if (whep_session.has_value() == false)
	{
		return false;
	}

	PostCloseAdmissionWebhooks(whep_session->request_info);

	// A session still being started is undone by `StartWhepSession`
	if (whep_session->started)
	{
		DisconnectWhepSessionInternal(session, remove_ice_session);
	}

	return true;
}

void WebRtcPublisher::PostCloseAdmissionWebhooks(const std::shared_ptr<const ac::RequestInfo> &request_info)
{
	// The worker may outlive this publisher
	std::weak_ptr<WebRtcPublisher> weak_publisher = Publisher::GetSharedPtrAs<WebRtcPublisher>();

	auto posted = ov::TaskPool::GetInstance()->Post([weak_publisher, request_info]() {
		auto publisher = weak_publisher.lock();
		if (publisher != nullptr)
		{
			publisher->SendCloseAdmissionWebhooks(request_info);
		}
	}, ov::TaskPool::Priority::Low, ov::TaskPool::kNoLimit);

	// Refused only while the pool stops or has no worker, and the closing must still be sent
	if (posted == false)
	{
		SendCloseAdmissionWebhooks(request_info);
	}
}

/*
 * IcePort Implementation
 */

void WebRtcPublisher::OnStateChanged(IcePort &port, uint32_t session_id, IceConnectionState state, [[maybe_unused]] bool is_expired, std::any user_data)
{
	logtt("IcePort OnStateChanged : %d", ov::ToUnderlyingType(state));

	std::shared_ptr<RtcSession> session;
	try
	{
		session = std::any_cast<std::shared_ptr<RtcSession>>(user_data);
	}
	catch (const std::bad_any_cast &e)
	{
		// Internal Error
		logtc("WebRtcPublisher::OnDataReceived - Could not convert user_data, internal error");
		return;
	}

	auto application = session->GetApplication();
	auto stream		 = std::static_pointer_cast<RtcStream>(session->GetStream());

	switch (state)
	{
		case IceConnectionState::New:
		case IceConnectionState::Checking:
		case IceConnectionState::Connected:
		case IceConnectionState::Completed:
			// Nothing to do
			break;
		case IceConnectionState::Failed:
		case IceConnectionState::Disconnected:
		case IceConnectionState::Closed: {
			logti("IcePort is disconnected. : (%s/%s/%u) reason(%d)", stream->GetApplicationName(), stream->GetName().CStr(), session->GetId(), static_cast<int>(state));

			if (session->IsWhep())
			{
				DisconnectWhepSession(session, false);
				break;
			}

			_signalling_server->Disconnect(session->GetApplication()->GetVHostAppName(), session->GetStream()->GetName(), session->GetPeerSDP());

			//DisconnectSessionInternal(session);
			break;
		}
		default:
			break;
	}
}

void WebRtcPublisher::OnDataReceived(IcePort &port, uint32_t session_id, std::shared_ptr<const ov::Data> data, std::any user_data)
{
	std::shared_ptr<RtcSession> session;
	try
	{
		session = std::any_cast<std::shared_ptr<RtcSession>>(user_data);
	}
	catch (const std::bad_any_cast &e)
	{
		// Internal Error
		logtc("WebRtcPublisher::OnDataReceived - Could not convert user_data, internal error");
		return;
	}

	logtt("WebRtcPublisher::OnDataReceived : %d", session_id);

	auto stream = session->GetStream();
	stream->SendMessage(session, std::make_any<std::shared_ptr<const ov::Data>>(data));
}
