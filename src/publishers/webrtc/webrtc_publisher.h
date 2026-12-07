//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <modules/whip/whip_server.h>
#include <orchestrator/orchestrator.h>

#include <mutex>
#include <optional>
#include <unordered_map>

#include "base/common_types.h"
#include "base/mediarouter/mediarouter_application_interface.h"
#include "base/ovlibrary/delay_queue.h"
#include "base/ovlibrary/message_thread.h"
#include "base/publisher/publisher.h"
#include "rtc_application.h"

class WebRtcPublisher : public pub::Publisher,
						public IcePortObserver,
						public RtcSignallingObserver,
						public WhipObserver
{
public:
	static std::shared_ptr<WebRtcPublisher> Create(const cfg::Server &server_config, const std::shared_ptr<MediaRouterInterface> &router);

	WebRtcPublisher(const cfg::Server &server_config, const std::shared_ptr<MediaRouterInterface> &router);
	~WebRtcPublisher() override;

	bool Start() override;
	bool Stop() override;

	// IcePortObserver Implementation
	void OnStateChanged(IcePort &port, uint32_t session_id, IceConnectionState state, bool is_expired, std::any user_data) override;
	void OnDataReceived(IcePort &port, uint32_t session_id, std::shared_ptr<const ov::Data> data, std::any user_data) override;

	// SignallingObserver Implementation
	std::shared_ptr<const SessionDescription> OnRequestOffer(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
															 const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
															 std::vector<RtcIceCandidate> *ice_candidates, bool &tcp_relay) override;
	bool OnAddRemoteDescription(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
								const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
								const std::shared_ptr<const SessionDescription> &offer_sdp,
								const std::shared_ptr<const SessionDescription> &answer_sdp) override;

	bool OnChangeRendition(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
						   bool change_rendition, const ov::String &rendition_name, bool change_auto, bool &auto_abr,
						   const std::shared_ptr<const SessionDescription> &offer_sdp,
						   const std::shared_ptr<const SessionDescription> &answer_sdp) override;

	bool OnIceCandidate(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
						const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
						const std::shared_ptr<RtcIceCandidate> &candidate,
						const ov::String &username_fragment) override;

	bool OnStopCommand(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
					   const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name,
					   const std::shared_ptr<const SessionDescription> &offer_sdp,
					   const std::shared_ptr<const SessionDescription> &answer_sdp) override;

	void OnNegotiationFinished(const std::shared_ptr<http::svr::ws::WebSocketSession> &ws_session,
							   const std::shared_ptr<const SessionDescription> &offer_sdp,
							   NegotiationResult result) override;

	// WhipObserver Implementation (WHEP)
	WhipObserver::Answer OnSdpOffer(const std::shared_ptr<const http::svr::HttpRequest> &request,
									const std::shared_ptr<const SessionDescription> &offer_sdp) override;
	WhipObserver::Answer OnTrickleCandidate(const std::shared_ptr<const http::svr::HttpRequest> &request,
											const ov::String &session_id,
											const ov::String &if_match,
											const std::shared_ptr<const SessionDescription> &patch) override;
	WhipObserver::Answer OnSessionDelete(const std::shared_ptr<const http::svr::HttpRequest> &request,
										 const ov::String &session_key) override;
	WhipObserver::Answer OnSdpAnswer(const std::shared_ptr<const http::svr::HttpRequest> &request,
									 const ov::String &session_id,
									 const std::shared_ptr<const SessionDescription> &answer_sdp) override;

protected:
	bool StartSignallingServer(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config);
	bool StartWhepServer(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config);
	bool StartICEPorts(const cfg::Server &server_config, const cfg::bind::cmm::Webrtc &webrtc_bind_config);

private:
	enum class MessageCode : uint32_t
	{
		DISCONNECT_SESSION = 1,
	};

	enum class RequestStreamResult : int8_t
	{
		init = 0,
		local_success,
		local_failed,
		origin_success,
		origin_failed,
		transfer_completed,
	};

	bool DisconnectSessionInternal(const std::shared_ptr<RtcSession> &session);
	// Monitoring for a session that has just been added to its stream
	void OnSessionConnected(const std::shared_ptr<RtcStream> &stream, const std::shared_ptr<RtcSession> &session);
	// For a thread that must not wait on the control server (the ICE timer, a stream being deleted).
	// An HTTP handler sends the closing in place, as WebSocket signalling does, so the player's next offer cannot overtake it
	void PostCloseAdmissionWebhooks(const std::shared_ptr<const ac::RequestInfo> &request_info);

	// The outcome of access control for a playback request (WebSocket or WHEP)
	struct PlaybackRequest
	{
		// `OK` when the request may play
		http::StatusCode status_code = http::StatusCode::InternalServerError;
		ov::String reason;

		std::shared_ptr<ov::Url> requested_url;
		std::shared_ptr<ov::Url> final_url;
		info::VHostAppName vhost_app_name = info::VHostAppName::InvalidVHostAppName();
		ov::String host_name;
		ov::String stream_name;
		ov::String file_name;
		// For the closing of AdmissionWebhooks; names the URL a webhook redirected to
		std::shared_ptr<const ac::RequestInfo> request_info;
		uint64_t session_life_time = 0;
	};

	// SignedPolicy and AdmissionWebhooks; the names are where the request points before a webhook redirects it
	PlaybackRequest AuthorizePlayback(const std::shared_ptr<const http::svr::HttpRequest> &request,
									  const info::VHostAppName &vhost_app_name, const ov::String &host_name, const ov::String &stream_name);
	// The local stream, or the one pulled from the origin, once it has started
	std::shared_ptr<RtcStream> GetPlayableStream(const PlaybackRequest &playback);
	// The candidates to give a player by the `?transport=` policy; `tcp_relay`, if given, tells whether TURN relay is offered
	std::vector<RtcIceCandidate> GetIceCandidates(const std::shared_ptr<const ov::Url> &url, bool *tcp_relay = nullptr);

	struct WhepSession
	{
		// Null while the answer is being applied: the player holds the key before the session exists
		std::shared_ptr<RtcSession> session;
		// For the closing of AdmissionWebhooks
		std::shared_ptr<const ac::RequestInfo> request_info;
		// Set once the session is in its stream and the IcePort. Whoever takes the entry sends the closing;
		// a session taken before this is set is undone by `StartWhepSession` itself
		bool started = false;
	};

	// Puts the key in `_whep_sessions` before the session exists, so a DELETE racing the answer finds it
	void ReserveWhepSession(const ov::String &session_key, const std::shared_ptr<const ac::RequestInfo> &request_info);
	// Registers the session under its reserved key; false when the entry was taken meanwhile
	bool RegisterWhepSession(const ov::String &session_key, const std::shared_ptr<RtcSession> &session);
	bool HasWhepSession(const ov::String &session_key);
	// Takes a session out of `_whep_sessions`; nullopt when it has already ended
	std::optional<WhepSession> TakeWhepSession(const ov::String &session_key);
	// Marks the session started; false when its entry was taken meanwhile
	bool MarkWhepSessionStarted(const ov::String &session_key, const std::shared_ptr<RtcSession> &session);
	// Removes a WHEP session from its stream and the IcePort.
	// `remove_ice_session` removes the ICE session at once; otherwise it is only marked, as within an IcePort callback
	void DisconnectWhepSessionInternal(const std::shared_ptr<RtcSession> &session, bool remove_ice_session);
	// Ends a WHEP session from a thread that must not wait on the control server, with the closing posted.
	// Returns false when the session has already ended
	bool DisconnectWhepSession(const std::shared_ptr<RtcSession> &session, bool remove_ice_session);

	// A counter-offer sent with "406 Not Acceptable", waiting for the player's answer
	struct WhepCounterOffer
	{
		PlaybackRequest playback;
		// The stream the offer was made from; one recreated under the same name has other SSRCs
		std::weak_ptr<RtcStream> stream;
		std::shared_ptr<const SessionDescription> offer_sdp;
	};

	WhipObserver::Answer CreateWhepCounterOffer(const PlaybackRequest &playback, const std::shared_ptr<RtcStream> &stream,
												const std::shared_ptr<const SessionDescription> &file_sdp);
	WhipObserver::Answer AcceptWhepAnswer(const ov::String &session_key, const WhepCounterOffer &counter_offer,
										  const std::shared_ptr<const SessionDescription> &answer_sdp);
	// Takes the counter-offer out of the pending ones; nullopt when there is none (answered, expired or never made).
	// With `reserve_session` the key moves to `_whep_sessions` in the same step, so a DELETE in between still finds it
	std::optional<WhepCounterOffer> TakeWhepCounterOffer(const ov::String &session_key, bool reserve_session = false);
	// Ends a counter-offer that will not be answered; the closing is sent in place (an HTTP worker or the expiry task)
	void DiscardWhepCounterOffer(const WhepCounterOffer &counter_offer);
	// Adds a created WHEP session to its stream and to the IcePort under the reserved `session_key`, with the session's own SDPs.
	// On failure the session is ended, and the status and reason to answer with are returned.
	std::pair<http::StatusCode, ov::String> StartWhepSession(const ov::String &session_key, const std::shared_ptr<RtcSession> &session,
															 const PlaybackRequest &playback, IceSession::Role role);

	//--------------------------------------------------------------------
	// Implementation of Publisher
	//--------------------------------------------------------------------
	PublisherType GetPublisherType() const override
	{
		return PublisherType::Webrtc;
	}
	const char *GetPublisherName() const override
	{
		return "WebRTC Publisher";
	}

	bool OnCreateHost(const info::Host &host_info) override;
	bool OnDeleteHost(const info::Host &host_info) override;
	bool OnUpdateCertificate(const info::Host &host_info) override;
	std::shared_ptr<pub::Application> OnCreatePublisherApplication(const info::Application &application_info) override;
	bool OnDeletePublisherApplication(const std::shared_ptr<pub::Application> &application) override;

	// This is a index used to send ICE Candidate in round-robin
	// WebRTC Publisher calculates the actual index by doing a modular operation, so it doesn't matter if overflow occurs
	std::atomic<uint32_t> _current_ice_candidate_index{0};
	ov::String _default_transport{"UDPTCP"};
	bool _tcp_relay_force{false};

	std::shared_ptr<IcePort> _ice_port;
	std::shared_ptr<RtcSignallingServer> _signalling_server;
	std::shared_ptr<WhipServer> _whep_server;

	// WHEP session key (in the session URL) -> session
	std::mutex _whep_sessions_lock;
	std::unordered_map<ov::String, WhepSession> _whep_sessions;
	// WHEP session key -> counter-offer not answered yet; guarded by `_whep_sessions_lock`
	std::unordered_map<ov::String, WhepCounterOffer> _whep_counter_offers;

	// for special purpose log - Deprecated
	// ov::DelayQueue _timer;
};
