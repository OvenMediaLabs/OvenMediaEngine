//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Hyunjun Jang
//  Copyright (c) 2018 AirenSoft. All rights reserved.
//
//==============================================================================
#include "ice_port.h"

#include <base/info/application.h>
#include <base/info/stream.h>
#include <base/ovcrypto/message_digest.h>
#include <base/ovlibrary/ovlibrary.h>
#include <config/config.h>
#include <modules/rtc_signalling/rtc_ice_candidate.h>

#include <algorithm>

#include "ice_private.h"
#include "main/main.h"
#include "modules/ice/stun/attributes/stun_attributes.h"
#include "modules/ice/stun/channel_data_message.h"
#include "modules/ice/stun/stun_message.h"

// This is the player's candidate and passed to OME.
// However, OME does not use the player's candidate. So we pass anything by this value.
static std::shared_ptr<StunAttribute> CreateXorRelayedAddressAttribute(const char *fake_relay_ip)
{
	auto xor_relayed_address_attribute = std::make_shared<StunXorRelayedAddressAttribute>();
	xor_relayed_address_attribute->SetParameters(ov::SocketAddress::CreateAndGetFirst(fake_relay_ip, FAKE_RELAY_PORT));

	return xor_relayed_address_attribute;
}

// Created once per address family, when the first Allocate request of that family is answered
static std::shared_ptr<StunAttribute> GetXorRelayedAddressAttribute(bool is_ipv6)
{
	if (is_ipv6)
	{
		static const std::shared_ptr<StunAttribute> xor_relayed_address_attribute = CreateXorRelayedAddressAttribute(FAKE_RELAY_IP6);

		return xor_relayed_address_attribute;
	}

	static const std::shared_ptr<StunAttribute> xor_relayed_address_attribute = CreateXorRelayedAddressAttribute(FAKE_RELAY_IP4);

	return xor_relayed_address_attribute;
}

IcePort::IcePort()
{
	CreateTurnAttributes();

	_timer.Push(
		[this](void *paramter) -> ov::DelayQueueAction {
			CheckTimedOut();
			return ov::DelayQueueAction::Repeat;
		},
		1000);
	_timer.Start();
}

IcePort::~IcePort()
{
	_timer.Stop();

	Close();
}

void IcePort::CreateTurnAttributes()
{
	// make HMAC key
	// https://tools.ietf.org/html/rfc8489#section-9.2.2
	//  key = MD5(username ":" OpaqueString(realm) ":" OpaqueString(password))
	_hmac_key = ov::MessageDigest::ComputeDigest(ov::CryptoAlgorithm::Md5,
												 ov::String::FormatString("%s:%s:%s", DEFAULT_RELAY_USERNAME, DEFAULT_RELAY_REALM, DEFAULT_RELAY_KEY).ToData(false));

	// Nonce
	auto nonce_attribute = std::make_shared<StunNonceAttribute>();
	nonce_attribute->SetText("1bcf94ca7494141e");
	_nonce_attribute = std::move(nonce_attribute);

	// Realm
	auto realm_attribute = std::make_shared<StunRealmAttribute>();
	realm_attribute->SetText(DEFAULT_RELAY_REALM);
	_realm_attribute = std::move(realm_attribute);

	// Software
	auto software_attribute = std::make_shared<StunSoftwareAttribute>();
	software_attribute->SetText(ov::String::FormatString("OvenMediaEngine v%s", OME_VERSION));
	_software_attribute = std::move(software_attribute);
}

bool IcePort::CreateIceCandidates(const char *server_name, const cfg::Server &server_config, const RtcIceCandidateList &ice_candidate_list, int ice_worker_count, int tcp_ice_worker_count)
{
	std::lock_guard<std::recursive_mutex> lock_guard(_physical_port_list_mutex);

	bool result = true;
	std::map<std::pair<ov::SocketType, ov::SocketAddress>, bool> bounded;

	auto &ip_list = server_config.GetIPList();
	std::vector<ov::String> ice_address_string_list;

	for (auto &ice_candidates : ice_candidate_list)
	{
		for (auto &ice_candidate : ice_candidates)
		{
			// Find same candidate is already created
			auto transport = ice_candidate.GetTransport().UpperCaseString();
			const auto address = ice_candidate.GetAddress();
			ov::SocketType socket_type = (transport == "TCP") ? ov::SocketType::Tcp : ov::SocketType::Udp;

			// Create address list for the candidates from IP addresses
			std::vector<ov::SocketAddress> ice_address_list;

			try
			{
				ice_address_list = ov::SocketAddress::Create(ip_list, address.Port());
			}
			catch (const ov::Error &e)
			{
				logte("Could not create socket address: %s", e.What());
				return false;
			}

			for (auto &ice_address : ice_address_list)
			{
				{
					auto key = std::make_pair(socket_type, ice_address);
					if (bounded.find(key) != bounded.end())
					{
						// Already opened
						logtt("ICE port is already bound to %s/%s", ice_address.ToString().CStr(), transport.CStr());
						continue;
					}

					bounded[key] = true;
				}

				// Use ice_worker_count for UDP and tcp_ice_worker_count for direct TCP ICE (RFC 6544).
				// Each defaults to PHYSICAL_PORT_USE_DEFAULT_COUNT (→ 1) when not configured.
				int worker_count = (socket_type == ov::SocketType::Tcp)
								   ? tcp_ice_worker_count
								   : ice_worker_count;
				auto physical_port = CreatePhysicalPort(ice_address, socket_type, worker_count);
				if (physical_port == nullptr)
				{
					logte("Could not create physical port for %s/%s", ice_address.ToString().CStr(), transport.CStr());
					result = false;
					break;
				}

				// Track TCP ports so OnConnected can select RFC 4571 framing.
				if (socket_type == ov::SocketType::Tcp)
				{
					_ice_tcp_candidate_ports.insert(ice_address.Port());
				}

				ice_address_string_list.push_back(
					ov::String::FormatString(
						"%s/%s (%p)",
						ice_address.ToString().CStr(),
						transport.CStr(),
						physical_port.get()));

				_physical_port_list.push_back(physical_port);
			}
		}
	}

	if (result)
	{
		logti("ICE port%s listening on %s (for %s)",
			  (ice_address_string_list.size() == 1) ? " is" : "s are",
			  ov::String::Join(ice_address_string_list, ", ").CStr(),
			  server_name);
	}
	else
	{
		Close();
	}

	return result;
}

bool IcePort::CreateTurnServer(const ov::SocketAddress &address, ov::SocketType socket_type, int tcp_relay_worker_count)
{
	// {[Browser][WebRTC][TURN Client]} <----(TCP)-----> {[TURN Server][OvenMediaEngine]}

	// OME introduces a built-in TURN server to support WebRTC/TCP.
	// there are networks although the network speed is high but UDP packet loss occurs very seriously. There, WebRTC/udp does not play normally.

	// In order to playback in such an environment with good quality,
	// we have built in TURN server in OME to transmit WebRTC stream to tcp.
	// The built-in turn server does not use UDP when transmitting or receiving data from the relayed port to the peer,
	// and only needs to copy the memory within the same process, thus the udp transmission section between OME and Player is omitted.
	// In other words, Player and OME can communicate with only TCP.

	// If the peer is the same process as TurnServer (OME), it does not transmit through UDP and calls the function directly.
	// Player --[TURN/TCP]--> [TurnServer(OME) --[Fucntion Call not udp send]--> Peer(OME)]
	// Player <--[TURN/TCP]-- [TurnServer(OME) <--[Fucntion Call not udp send]-- Peer(OME)]

	// ov::SocketAddress address(listening_port);
	auto physical_port = CreatePhysicalPort(address, socket_type, tcp_relay_worker_count);
	if (physical_port == nullptr)
	{
		logte("Could not create physical port for %s/%s", address.ToString().CStr(), StringFromSocketType(socket_type));
		return false;
	}

	_physical_port_list.push_back(physical_port);

	_has_turn_server = true;

	return true;
}

std::shared_ptr<PhysicalPort> IcePort::CreatePhysicalPort(const ov::SocketAddress &address, ov::SocketType type, int worker_count)
{
	auto physical_port = PhysicalPortManager::GetInstance()->CreatePort("ICE", type, address, worker_count);
	if (physical_port != nullptr)
	{
		if (physical_port->AddObserver(this))
		{
			return physical_port;
		}

		logte("Cannot add a observer %p to %p", this, physical_port.get());

		PhysicalPortManager::GetInstance()->DeletePort(physical_port);
	}
	else
	{
		logte("Cannot create physical port for %s (type: %s), workers: %d", address.ToString().CStr(), ov::StringFromSocketType(type), worker_count);
	}

	return nullptr;
}

bool IcePort::Close()
{
	std::lock_guard<std::recursive_mutex> lock_guard(_physical_port_list_mutex);

	bool result = true;

	for (auto &physical_port : _physical_port_list)
	{
		result = result && physical_port->RemoveObserver(this);
		result = result && PhysicalPortManager::GetInstance()->DeletePort(physical_port);

		if (result == false)
		{
			logtt("Cannot close ICE port");
			break;
		}
	}

	_timer.Stop();

	return result;
}

ov::String IcePort::GenerateUfrag()
{
	std::shared_lock<std::shared_mutex> lock(_ice_sessions_with_ufrag_lock);

	while (true)
	{
		ov::String ufrag = ov::Random::GenerateString(6);

		if (IsUfragInUse(ufrag) == false)
		{
			logtt("Generated ufrag: %s", ufrag.CStr());

			return ufrag;
		}
	}
}

ov::String IcePort::ReserveOfferUfrag(const ov::String &local_pwd)
{
	std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);

	while (true)
	{
		ov::String ufrag = ov::Random::GenerateString(6);

		if (IsUfragInUse(ufrag) == false)
		{
			_reserved_ufrags.emplace(ufrag, ReservedUfrag{local_pwd, {}});
			logtt("Reserved offer ufrag: %s", ufrag.CStr());

			return ufrag;
		}
	}
}

void IcePort::ReleaseOfferUfrag(const ov::String &local_ufrag)
{
	std::map<ov::SocketAddressPair, DeferredBindingRequest> deferred_binding_requests;

	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);

		auto item = _reserved_ufrags.find(local_ufrag);
		if (item == _reserved_ufrags.end())
		{
			return;
		}

		deferred_binding_requests = std::move(item->second.deferred_binding_requests);
		_reserved_ufrags.erase(item);
	}

	logtt("Released offer ufrag: %s", local_ufrag.CStr());

	// The paths kept for the offer never reach a session
	for (const auto &[address_pair, request] : deferred_binding_requests)
	{
		CloseUnusedTcpSocket(request.remote);
	}
}

void IcePort::CloseUnusedTcpSocket(const std::shared_ptr<ov::Socket> &remote)
{
	// The UDP socket is shared by every peer
	if ((remote == nullptr) || (remote->GetType() != ov::SocketType::Tcp))
	{
		return;
	}

	{
		std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);

		for (const auto &[local_ufrag, reserved_ufrag] : _reserved_ufrags)
		{
			for (const auto &[address_pair, request] : reserved_ufrag.deferred_binding_requests)
			{
				if (request.remote == remote)
				{
					return;
				}
			}
		}
	}

	{
		std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);

		for (const auto &[session_id, ice_session] : _ice_seesions_with_id)
		{
			for (const auto &socket : ice_session->GetCandidatePairSockets())
			{
				if (socket == remote)
				{
					return;
				}
			}
		}
	}

	logtd("Closing %s, which no offer or session uses", remote->ToString().CStr());
	remote->CloseIfNeeded();
}

bool IcePort::IsUfragInUse(const ov::String &ufrag) const
{
	return (_ice_sessions_with_ufrag.find(ufrag) != _ice_sessions_with_ufrag.end()) ||
		   (_reserved_ufrags.find(ufrag) != _reserved_ufrags.end());
}

IcePort::DeferResult IcePort::DeferBindingRequest(const ov::String &local_ufrag, const ov::SocketAddressPair &address_pair, const DeferredBindingRequest &request)
{
	bool report_limit = false;

	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);

		auto item = _reserved_ufrags.find(local_ufrag);
		if (item == _reserved_ufrags.end())
		{
			return DeferResult::NotReserved;
		}

		auto &reserved_ufrag			= item->second;
		auto &deferred_binding_requests = reserved_ufrag.deferred_binding_requests;

		if ((deferred_binding_requests.find(address_pair) != deferred_binding_requests.end()) ||
			(deferred_binding_requests.size() < kMaxDeferredBindingRequests))
		{
			deferred_binding_requests.insert_or_assign(address_pair, request);
			return DeferResult::Deferred;
		}

		report_limit				  = (reserved_ufrag.limit_reported == false);
		reserved_ufrag.limit_reported = true;
	}

	if (report_limit)
	{
		logtw("Offer ufrag %s holds %zu paths before the answer, the most a peer checks, so new paths such as %s are ignored",
			  local_ufrag.CStr(), kMaxDeferredBindingRequests, address_pair.ToString().CStr());
	}

	return DeferResult::Full;
}

bool IcePort::AddIceSession(session_id_t session_id, const std::shared_ptr<IceSession> &ice_session)
{
	std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);
	auto item = _ice_seesions_with_id.find(session_id);
	if (item == _ice_seesions_with_id.end())
	{
		_ice_seesions_with_id.emplace(session_id, ice_session);
		return true;
	}

	return false;
}

bool IcePort::AddIceSession(const ov::String &local_ufrag, const std::shared_ptr<IceSession> &ice_session, std::map<ov::SocketAddressPair, DeferredBindingRequest> *deferred_binding_requests)
{
	std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);
	auto item = _ice_sessions_with_ufrag.find(local_ufrag);
	if (item == _ice_sessions_with_ufrag.end())
	{
		_ice_sessions_with_ufrag.emplace(local_ufrag, ice_session);

		auto reserved_item = _reserved_ufrags.find(local_ufrag);
		if (reserved_item != _reserved_ufrags.end())
		{
			*deferred_binding_requests = std::move(reserved_item->second.deferred_binding_requests);
			_reserved_ufrags.erase(reserved_item);

			// The session takes its peer's paths over under the same lock, so their connections are always
			// seen in use by either the reservation or the session (CloseUnusedTcpSocket)
			auto peer_sdp = ice_session->GetPeerSdp();
			for (const auto &[address_pair, request] : *deferred_binding_requests)
			{
				if ((peer_sdp != nullptr) && (request.peer_ufrag == peer_sdp->GetIceUfrag()))
				{
					ice_session->OnReceivedStunBindingRequest(address_pair, request.remote);
				}
			}
		}

		return true;
	}

	return false;
}

bool IcePort::AddIceSession(const ov::SocketAddressPair &address_pair, const std::shared_ptr<IceSession> &ice_session)
{
	std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_address_pair_lock);
	auto item = _ice_sessions_with_address_pair.find(address_pair);
	if (item == _ice_sessions_with_address_pair.end())
	{
		_ice_sessions_with_address_pair.emplace(address_pair, ice_session);
		return true;
	}

	return false;
}

std::shared_ptr<IceSession> IcePort::FindIceSession(session_id_t session_id)
{
	std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);
	auto item = _ice_seesions_with_id.find(session_id);
	if (item != _ice_seesions_with_id.end())
	{
		return item->second;
	}

	return nullptr;
}

std::shared_ptr<IceSession> IcePort::FindIceSession(const ov::String &local_ufrag)
{
	std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);
	auto item = _ice_sessions_with_ufrag.find(local_ufrag);
	if (item != _ice_sessions_with_ufrag.end())
	{
		return item->second;
	}

	return nullptr;
}

std::shared_ptr<IceSession> IcePort::FindIceSessionOrReservedUfrag(const ov::String &local_ufrag, std::optional<ov::String> *reserved_pwd)
{
	std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);
	auto item = _ice_sessions_with_ufrag.find(local_ufrag);
	if (item != _ice_sessions_with_ufrag.end())
	{
		return item->second;
	}

	auto reserved_item = _reserved_ufrags.find(local_ufrag);
	if (reserved_item != _reserved_ufrags.end())
	{
		*reserved_pwd = reserved_item->second.local_pwd;
	}

	return nullptr;
}

std::shared_ptr<IceSession> IcePort::FindIceSession(const ov::SocketAddressPair &socket_address_pair)
{
	std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_address_pair_lock);
	auto item = _ice_sessions_with_address_pair.find(socket_address_pair);
	if (item != _ice_sessions_with_address_pair.end())
	{
		return item->second;
	}

	return nullptr;
}

session_id_t IcePort::IssueUniqueSessionId()
{
	return _session_id_counter++;
}

bool IcePort::AddSession(const std::shared_ptr<IcePortObserver> &observer, session_id_t session_id, IceSession::Role role,
						 const std::shared_ptr<const SessionDescription> &local_sdp, const std::shared_ptr<const SessionDescription> &peer_sdp,
						 int expired_ms, uint64_t life_time_epoch_ms, std::any user_data)
{
	const ov::String &local_ufrag = local_sdp->GetIceUfrag();
	const ov::String &peer_ufrag = peer_sdp->GetIceUfrag();

	auto old_session = FindIceSession(local_ufrag);
	if (old_session != nullptr)
	{
		OV_ASSERT(false, "Duplicated ufrag: %s:%s, session_id: %d (existing session_id: %d)", local_ufrag.CStr(), peer_ufrag.CStr(), session_id, old_session->GetSessionID());
	}

	logtt("Trying to add session: %d (ufrag: %s:%s)...", session_id, local_ufrag.CStr(), peer_ufrag.CStr());

	std::shared_ptr<IceSession> new_session = std::make_shared<IceSession>(session_id, role, local_sdp, peer_sdp, expired_ms, life_time_epoch_ms, user_data, observer);

	if (AddIceSession(session_id, new_session) == false)
	{
		OV_ASSERT(false, "Duplicated session_id: %d", session_id);
		logte("Duplicated session_id: %d", session_id);
		return false;
	}

	auto old_state = new_session->GetState();

	// The session also takes over the paths its peer checked before the answer
	std::map<ov::SocketAddressPair, DeferredBindingRequest> deferred_binding_requests;
	if (AddIceSession(local_ufrag, new_session, &deferred_binding_requests) == false)
	{
		OV_ASSERT(false, "Duplicated ufrag: %s:%s, session_id: %d", local_ufrag.CStr(), peer_ufrag.CStr(), session_id);
		logte("Duplicated ufrag: %s:%s, session_id: %d", local_ufrag.CStr(), peer_ufrag.CStr(), session_id);

		// Only the id entry is taken back: `RemoveSession()` would erase the ufrag, which belongs to the existing session
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);
		_ice_seesions_with_id.erase(session_id);
		return false;
	}

	logti("Added session: %d (ufrag: %s:%s)", session_id, local_ufrag.CStr(), peer_ufrag.CStr());

	if (old_state != new_session->GetState())
	{
		NotifyIceSessionStateChanged(new_session);
	}

	// Our binding requests need the peer's credentials from the answer, so they were deferred
	// The peer may wait for them without sending more, so send them now
	// OME sent the offer, so it is controlling here and has no USE-CANDIDATE from the peer to handle
	std::vector<std::shared_ptr<ov::Socket>> rejected_sockets;
	for (auto &[address_pair, request] : deferred_binding_requests)
	{
		if (request.peer_ufrag != peer_ufrag)
		{
			logtw("Rejecting STUN binding request from %s that arrived before the answer: peer ufrag mismatch (received: %s, expected: %s)",
				  address_pair.ToString().CStr(), request.peer_ufrag.CStr(), peer_ufrag.CStr());
			rejected_sockets.push_back(request.remote);
			continue;
		}

		logtd("Session %u: sending the binding request deferred until the answer to %s", session_id, address_pair.ToString().CStr());

		// Register this validated pair so app packets on it resolve the session
		AddIceSession(address_pair, new_session);

		SendStunBindingRequest(request.remote, address_pair, request.gate_info, new_session);
	}

	for (const auto &socket : rejected_sockets)
	{
		CloseUnusedTcpSocket(socket);
	}

	return true;
}

bool IcePort::DisconnectSession(session_id_t session_id)
{
	auto ice_session = FindIceSession(session_id);
	if (ice_session == nullptr)
	{
		logtt("Could not find session: %d", session_id);
		return false;
	}

	// It will be deleted in the next timer (for thread safety)
	ice_session->SetState(IceConnectionState::Disconnecting);

	return true;
}

bool IcePort::RemoveSession(session_id_t session_id)
{
	auto ice_session = FindIceSession(session_id);
	if (ice_session == nullptr)
	{
		logtt("Could not find session: %d", session_id);
		return false;
	}

	size_t ice_sessions_with_id_size = 0;
	size_t ice_sessions_with_ufrag_size = 0;
	size_t ice_sessions_with_address_pair_size = 0;

	// Remove from _ice_sessions_with_id
	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);
		_ice_seesions_with_id.erase(session_id);
		ice_sessions_with_id_size = _ice_seesions_with_id.size();
	}

	// Remove from _ice_sessions_with_ufrag
	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);
		_ice_sessions_with_ufrag.erase(ice_session->GetLocalUfrag());
		ice_sessions_with_ufrag_size = _ice_sessions_with_ufrag.size();
	}

	// Erase every pair registered for this session, not just the connected one
	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_address_pair_lock);
		for (auto it = _ice_sessions_with_address_pair.begin(); it != _ice_sessions_with_address_pair.end();)
		{
			if (it->second == ice_session)
			{
				it = _ice_sessions_with_address_pair.erase(it);
			}
			else
			{
				++it;
			}
		}
		ice_sessions_with_address_pair_size = _ice_sessions_with_address_pair.size();
	}

	{
		// Close every per-connection socket this session owns, not just the
		// active one. With multi-pair switching the active pair may be UDP
		// while the session still holds TURN-over-TCP / direct-TCP sockets
		// from earlier path switches; those would otherwise leak. Only TCP is
		// closed here: the UDP socket is the process-wide shared listener.
		for (const auto &remote : ice_session->GetCandidatePairSockets())
		{
			if (remote->GetType() == ov::SocketType::Tcp)
			{
				remote->CloseIfNeeded();
			}
		}
	}

	logti("Removed session(%u) from ICEPort | ice_seesions_with_id count(%zu) ice_sessions_with_ufrag(%zu) ice_sessions_with_address_pair(%zu) ", session_id, ice_sessions_with_id_size, ice_sessions_with_ufrag_size, ice_sessions_with_address_pair_size);

	return true;
}

bool IcePort::StoreIceSessionWithTransactionId(const std::shared_ptr<IceSession> &ice_session, const ov::String &transaction_id)
{
	std::lock_guard<std::shared_mutex> lock_guard(_binding_requests_with_transaction_id_lock);
	auto item = _binding_requests_with_transaction_id.find(transaction_id);
	if (item != _binding_requests_with_transaction_id.end())
	{
		logte("Duplicated transaction_id: %s", transaction_id.CStr());
		return false;
	}

	_binding_requests_with_transaction_id.emplace(transaction_id, BindingRequestInfo(transaction_id, ice_session));

	return true;
}

std::shared_ptr<IceSession> IcePort::FindIceSessionWithTransactionId(const ov::String &transaction_id)
{
	std::shared_lock<std::shared_mutex> lock_guard(_binding_requests_with_transaction_id_lock);
	auto item = _binding_requests_with_transaction_id.find(transaction_id);
	if (item == _binding_requests_with_transaction_id.end())
	{
		return nullptr;
	}

	return item->second._ice_session;
}

bool IcePort::RemoveTransaction(const ov::String &transaction_id)
{
	std::lock_guard<std::shared_mutex> lock_guard(_binding_requests_with_transaction_id_lock);
	auto item = _binding_requests_with_transaction_id.find(transaction_id);
	if (item == _binding_requests_with_transaction_id.end())
	{
		return false;
	}

	_binding_requests_with_transaction_id.erase(item);

	return true;
}

void IcePort::CheckTimedOut()
{
	// Remove expired transction items. A request still unanswered since the last check is sent
	// again, since a peer that already got a response from OME may wait for it without asking again
	std::vector<BindingRequestInfo> unanswered_requests;
	{
		std::lock_guard<std::shared_mutex> brt_lock(_binding_requests_with_transaction_id_lock);

		for (auto it = _binding_requests_with_transaction_id.begin(); it != _binding_requests_with_transaction_id.end();)
		{
			auto &request_info = it->second;

			if (request_info.IsExpired())
			{
				it = _binding_requests_with_transaction_id.erase(it);
			}
			else
			{
				if ((request_info._data != nullptr) && request_info._seen_unanswered)
				{
					unanswered_requests.push_back(request_info);
				}

				request_info._seen_unanswered = true;
				++it;
			}
		}
	}

	for (const auto &request_info : unanswered_requests)
	{
		// The session may have ended in the meantime
		if (FindIceSession(request_info._ice_session->GetSessionID()) == nullptr)
		{
			continue;
		}

		logtt("Sending binding request %s again to %s", request_info._transaction_id.CStr(), request_info._address_pair.ToString().CStr());
		SendStunData(request_info._remote, request_info._address_pair, request_info._gate_info, request_info._data);
	}

	// Collect terminated sessions for thread safety
	std::vector<std::shared_ptr<IceSession>> terminated_session_list;
	{
		std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);

		for (const auto &item : _ice_seesions_with_id)
		{
			auto session = item.second;
			if (session->IsExpired() || session->GetState() == IceConnectionState::Disconnecting)
			{
				terminated_session_list.push_back(session);
			}
		}
	}

	// Remove terminated sessions and notify
	for (auto &terminated_session : terminated_session_list)
	{
		RemoveSession(terminated_session->GetSessionID());

		auto active_candidate_pair = terminated_session->GetActiveCandidatePair();

		if (terminated_session->IsExpired())
		{
			terminated_session->SetState(IceConnectionState::Disconnected);

			logtw("Agent [%s, %u] has expired", active_candidate_pair != nullptr ? active_candidate_pair->ToString().CStr() : "Unknown", terminated_session->GetSessionID());
		}
		else
		{
			terminated_session->SetState(IceConnectionState::Closed);
			logti("Agent [%s, %u] has closed", active_candidate_pair != nullptr ? active_candidate_pair->ToString().CStr() : "Unknown", terminated_session->GetSessionID());
		}

		NotifyIceSessionStateChanged(terminated_session);
	}
}

bool IcePort::Send(session_id_t session_id, const std::shared_ptr<RtpPacket> &packet)
{
	return Send(session_id, packet->GetData());
}

bool IcePort::Send(session_id_t session_id, const std::shared_ptr<RtcpPacket> &packet)
{
	return Send(session_id, packet->GetData());
}

bool IcePort::Send(session_id_t session_id, const std::shared_ptr<const ov::Data> &data)
{
	std::shared_ptr<IceSession> ice_session = FindIceSession(session_id);
	if (ice_session == nullptr || ice_session->GetState() != IceConnectionState::Connected)
	{
		logtt("IcePort::Send - Could not find session: %u", session_id);
		return false;
	}

	// Resolve the active pair once and frame the packet for THAT pair. The
	// framing must follow the active pair, not the session: a session may hold
	// a TURN-relayed pair and a direct pair at the same time and switch between
	// them, so a session-global TURN flag would keep TURN-wrapping after a
	// switch to a direct pair (the peer then drops every packet).
	auto active_candidate_pair = ice_session->GetActiveCandidatePair();
	if (active_candidate_pair == nullptr)
	{
		logte("IcePort::Send - No active candidate pair: %u", session_id);
		return false;
	}

	// The underlying socket may already be closed (e.g. by GC) before OnDisconnected callback arrives.
	// Check socket state to avoid sending data to a closed socket.
	auto remote = active_candidate_pair->GetSocket();
	if (remote == nullptr)
	{
		logte("IcePort::Send - Active candidate pair has no socket: %u", session_id);
		return false;
	}

	auto socket_state = remote->GetState();
	// Do not use != Connected: UDP uses a shared Listening socket, which is never Connected.
	if (socket_state == ov::SocketState::Disconnected || socket_state == ov::SocketState::Closed || socket_state == ov::SocketState::Error)
	{
		return false;
	}

	std::shared_ptr<const ov::Data> send_data = nullptr;

	switch (active_candidate_pair->GetTransportType())
	{
		// Send through TURN server Data Channel proxy
		case IceCandidatePair::TransportType::TurnDataChannel:
			send_data = CreateChannelDataMessage(active_candidate_pair->GetTurnChannelNumber(), data);
			break;

		// Send through TURN server Send Indication proxy
		case IceCandidatePair::TransportType::TurnSendIndication:
			send_data = CreateDataIndication(active_candidate_pair->GetTurnPeerAddress(), data);
			break;

		// Send direct
		case IceCandidatePair::TransportType::Direct:
		default:
			// For direct TCP ICE candidate connections (RFC 6544), wrap in RFC 4571 framing.
			if (remote->GetType() == ov::SocketType::Tcp && IsIceTcpCandidatePort(remote->GetLocalAddress()->Port()))
			{
				send_data = CreateRfc4571Frame(data);
			}
			else
			{
				send_data = data;
			}
			break;
	}

	if (send_data == nullptr)
	{
		return false;
	}

	return remote->SendFromTo(active_candidate_pair->GetAddressPair(), send_data);
}

void IcePort::OnConnected(const std::shared_ptr<ov::Socket> &remote)
{
	auto demultiplexer = std::make_shared<IceTcpDemultiplexer>();

	// If this connection arrived on a direct TCP ICE candidate port, use RFC 4571
	// framing instead of TURN framing.
	auto local_port = remote->GetLocalAddress()->Port();
	if (IsIceTcpCandidatePort(local_port))
	{
		demultiplexer->SetMode(IceTcpDemultiplexer::Mode::RFC4571);
		logti("Direct TCP ICE client connected (RFC 4571): %s", remote->ToString().CStr());
	}
	else
	{
		// TURN/TCP relay client
		logti("Turn client has connected : %s", remote->ToString().CStr());
	}

	std::lock_guard<std::shared_mutex> lock_guard(_demultiplexers_lock);
	_demultiplexers[remote->GetId()] = demultiplexer;
}

void IcePort::OnDisconnected(const std::shared_ptr<ov::Socket> &remote, PhysicalPortDisconnectReason reason, const std::shared_ptr<const ov::Error> &error)
{
	bool is_ice_tcp_candidate = IsIceTcpCandidatePort(remote->GetLocalAddress()->Port());

	{
		std::lock_guard<std::shared_mutex> lock_guard(_demultiplexers_lock);

		auto it = _demultiplexers.find(remote->GetId());
		if (it != _demultiplexers.end())
		{
			_demultiplexers.erase(remote->GetId());
		}
	}

	// Drop the binding requests deferred on this connection
	{
		std::lock_guard<std::shared_mutex> lock_guard(_ice_sessions_with_ufrag_lock);

		for (auto &[local_ufrag, reserved_ufrag] : _reserved_ufrags)
		{
			auto &deferred_binding_requests = reserved_ufrag.deferred_binding_requests;

			for (auto it = deferred_binding_requests.begin(); it != deferred_binding_requests.end();)
			{
				if (it->second.remote == remote)
				{
					it = deferred_binding_requests.erase(it);
				}
				else
				{
					++it;
				}
			}
		}
	}

	if (is_ice_tcp_candidate)
	{
		logti("Direct TCP ICE client disconnected (RFC 4571): %s", remote->ToString().CStr());
	}
	else
	{
		logti("Turn client has disconnected : %s", remote->ToString().CStr());
	}

	// Find all IceSessions whose connected socket matches the disconnected socket,
	// and mark them as Disconnecting so that IcePort::Send() stops immediately.
	// DisconnectSession() must be called outside the lock to avoid deadlock.
	std::vector<session_id_t> sessions_to_disconnect;
	{
		std::shared_lock<std::shared_mutex> lock_guard(_ice_sessions_with_id_lock);
		for (const auto &[session_id, ice_session] : _ice_seesions_with_id)
		{
			auto active_socket = ice_session->GetActiveSocket();
			if (active_socket != nullptr && active_socket->GetId() == remote->GetId())
			{
				sessions_to_disconnect.push_back(session_id);
			}
		}
	}

	for (const auto session_id : sessions_to_disconnect)
	{
		logti("Disconnecting IceSession(%u) due to TCP socket disconnect", session_id);
		DisconnectSession(session_id);
	}
}

void IcePort::OnDataReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddress &address, const std::shared_ptr<const ov::Data> &data)
{
	std::shared_lock<std::shared_mutex> lock(_demultiplexers_lock);
	auto it = _demultiplexers.find(remote->GetId());
	if (it == _demultiplexers.end())
	{
		// If the client disconnects at this time, it cannot be found.
		logtt("TCP packet input but cannot find the demultiplexer of %s.", remote->ToString().CStr());
		return;
	}

	auto demultiplexer = it->second;
	lock.unlock();

	ov::SocketAddressPair address_pair(*remote->GetLocalAddress(), address);

	// TCP demultiplexer
	demultiplexer->AppendData(data);

	while (demultiplexer->IsAvailablePacket())
	{
		auto packet = demultiplexer->PopPacket();

		GateInfo gate_info;
		gate_info.packet_type = packet->GetPacketType();
		OnPacketReceived(remote, address_pair, gate_info, packet->GetData());
	}
}

void IcePort::OnDatagramReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, const std::shared_ptr<const ov::Data> &data)
{
	GateInfo gate_info;
	gate_info.packet_type = IcePacketIdentifier::FindPacketType(data);

	OnPacketReceived(remote, address_pair, gate_info, data);
}

void IcePort::OnPacketReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const std::shared_ptr<const ov::Data> &data)
{
	logtt("OnPacketReceived %s (%s)", gate_info.ToString().CStr(), address_pair.ToString().CStr());

	switch (gate_info.packet_type)
	{
		case IcePacketIdentifier::PacketType::TURN_CHANNEL_DATA:
			OnChannelDataPacketReceived(remote, address_pair, gate_info, data);
			break;
		case IcePacketIdentifier::PacketType::STUN:
			OnStunPacketReceived(remote, address_pair, gate_info, data);
			break;
		case IcePacketIdentifier::PacketType::RTP_RTCP:
		case IcePacketIdentifier::PacketType::DTLS:
			OnApplicationPacketReceived(remote, address_pair, gate_info, data);
			break;
		case IcePacketIdentifier::PacketType::ZRTP:
		case IcePacketIdentifier::PacketType::UNKNOWN:
			break;
	}
}

void IcePort::OnApplicationPacketReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair,
										  GateInfo &gate_info, const std::shared_ptr<const ov::Data> &data)
{
	// TODO(Getroot) : After adding the local address parameter to this function, I need to modify the line below
	auto ice_session = FindIceSession(address_pair);
	if (ice_session == nullptr)
	{
		logtw("Could not find agent(%s) information. Dropping... [%s]", address_pair.ToString().CStr(), gate_info.ToString().CStr());
		return;
	}

	// An application packet on a pair other than the active one means the
	// client switched its candidate pair, so we switch too.
	// SelectActiveCandidatePair() also makes this pair the one we send on.
	if (ice_session->IsActive(address_pair) == false)
	{
		auto old_state = ice_session->GetState();
		std::shared_ptr<IceCandidatePair> selected_pair;
		uint64_t selected_version = 0;
		if (ice_session->SelectActiveCandidatePair(address_pair, &selected_pair, &selected_version) == false)
		{
			// Not a STUN-validated pair, so not a trusted path
			logtw("Received application packet from invalid peer(%s). Dropping...", address_pair.ToString().CStr());
			return;
		}

		if (old_state != ice_session->GetState())
		{
			NotifyIceSessionStateChanged(ice_session);
		}

		// Report the pair this thread selected; the version lets the consumer
		// drop deliveries that raced out of selection order.
		auto observer = ice_session->GetObserver();
		if (observer != nullptr)
		{
#if DEBUG
			// Catch a blocking observer during development (it runs on the packet processing thread)
			constexpr int64_t OBSERVER_WARNING_THRESHOLD_MS = 100;
			ov::StopWatch stop_watch;

			stop_watch.Start();
#endif	// DEBUG
			observer->OnIceCandidatePairSelected(*this, ice_session->GetSessionID(), selected_pair, selected_version, ice_session->GetUserData());
#if DEBUG
			const auto elapsed_us = stop_watch.ElapsedUs();
			if (elapsed_us >= (OBSERVER_WARNING_THRESHOLD_MS * 1000))
			{
				logte(
					"[DEBUG ONLY] OnIceCandidatePairSelected() of the observer took too long: %.1fms "
					"(threshold: %" PRId64 "ms). It blocks the packet processing thread, so it must return immediately",
					elapsed_us / 1000.0,
					OBSERVER_WARNING_THRESHOLD_MS);
			}
#endif	// DEBUG
		}
	}

	if (ice_session->GetObserver() != nullptr)
	{
		// Some webrtc peer does not send STUN Binding Request repeatedly. So, I determine the peer is alive by receiving application data.
		ice_session->Refresh();
		ice_session->GetObserver()->OnDataReceived(*this, ice_session->GetSessionID(), data, ice_session->GetUserData());
	}
}

void IcePort::OnChannelDataPacketReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const std::shared_ptr<const ov::Data> &data)
{
	// TURN messages are served only once a TURN server was created
	if (_has_turn_server == false)
	{
		logtt("Dropping a ChannelData message since there is no TURN server (%s)", address_pair.ToString().CStr());
		return;
	}

	// A payload taken out of a TURN message is never another TURN message
	if (gate_info.input_method != GateInfo::GateType::DIRECT)
	{
		logtt("Dropping a ChannelData message nested in a TURN payload (%s)", address_pair.ToString().CStr());
		return;
	}

	ChannelDataMessage message;

	if (message.Load(data) == false)
	{
		return;
	}

	GateInfo application_gate_info;

	application_gate_info.input_method = IcePort::GateInfo::GateType::DATA_CHANNEL;
	application_gate_info.channel_number = message.GetChannelNumber();
	application_gate_info.packet_type = IcePacketIdentifier::FindPacketType(message.GetData());

	// Data arrived via a TURN ChannelData message: record on THIS pair that we
	// must reply through the same TURN data channel.
	auto ice_session = FindIceSession(address_pair);
	if (ice_session != nullptr)
	{
		ice_session->SetCandidatePairTurnDataChannel(address_pair, remote, application_gate_info.channel_number);
	}

	// Decapsulate and process the packet again.
	OnPacketReceived(remote, address_pair, application_gate_info, message.GetData());
}

void IcePort::OnStunPacketReceived(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const std::shared_ptr<const ov::Data> &data)
{
	ov::ByteStream stream(data.get());
	StunMessage message;

	logtt("Trying to parse a STUN message from data...\n%s", data->Dump().CStr());

	if (message.Parse(stream) == false)
	{
		logte("Could not parse STUN packet from %s", remote->ToString().CStr());
		return;
	}

	logtt("Received message:\n%s", message.ToString().CStr());

	// Every STUN method other than Binding is a TURN message
	if (message.GetMethod() != StunMethod::Binding)
	{
		// TURN messages are served only once a TURN server was created
		if (_has_turn_server == false)
		{
			logtt("Dropping a %s message since there is no TURN server (%s)", message.GetMethodString(), address_pair.ToString().CStr());
			return;
		}

		// A payload taken out of a TURN message is never another TURN message
		if (gate_info.input_method != GateInfo::GateType::DIRECT)
		{
			logtt("Dropping a %s message nested in a TURN payload (%s)", message.GetMethodString(), address_pair.ToString().CStr());
			return;
		}
	}

	if (message.GetClass() == StunClass::ErrorResponse)
	{
		// Print
		auto error_code = message.GetAttribute<StunErrorCodeAttribute>(StunAttributeType::ErrorCode);
		if (error_code == nullptr)
		{
			logtw("Received stun error response, but there is no ErrorCode attribute");
		}
		else
		{
			logtw("Received stun error response (Error code : %d Reason : %s)", error_code->GetErrorCodeNumber(), error_code->GetErrorReason().CStr());
		}
	}

	switch (message.GetMethod())
	{
		// STUN
		case StunMethod::Binding: {
			switch (message.GetClass())
			{
				case StunClass::Request:
				case StunClass::Indication:
					OnReceivedStunBindingRequest(remote, address_pair, gate_info, message);
					break;
				case StunClass::SuccessResponse:
					OnReceivedStunBindingResponse(remote, address_pair, gate_info, message);
					break;
				case StunClass::ErrorResponse:
					//TODO(Getroot): Delete the transaction immediately.
					break;
			}
			break;
		}
		// TURN Server
		// Because it is a turn server, no response class comes.
		case StunMethod::Allocate:
			if (message.GetClass() == StunClass::Request)
			{
				OnReceivedTurnAllocateRequest(remote, address_pair, gate_info, message);
			}
			break;
		case StunMethod::Refresh:
			if (message.GetClass() == StunClass::Request)
			{
				OnReceivedTurnRefreshRequest(remote, address_pair, gate_info, message);
			}
			break;
		case StunMethod::Send:
			if (message.GetClass() == StunClass::Indication)
			{
				OnReceivedTurnSendIndication(remote, address_pair, gate_info, message);
			}
			break;
		case StunMethod::CreatePermission:
			if (message.GetClass() == StunClass::Request)
			{
				OnReceivedTurnCreatePermissionRequest(remote, address_pair, gate_info, message);
			}
			break;
		case StunMethod::ChannelBind:
			if (message.GetClass() == StunClass::Request)
			{
				OnReceivedTurnChannelBindRequest(remote, address_pair, gate_info, message);
			}
			break;
		case StunMethod::Data:
			// Since this is a turn server, it does not receive a data method.
			logtt("Bad Packet - TURN Server cannot receive the Stun Data method(%s)", remote->ToString().CStr());
			break;
		default:
			OV_ASSERT(false, "Not implemented method: %d", ov::ToUnderlyingType(message.GetMethod()));
			logtw("Unknown method: %d", ov::ToUnderlyingType(message.GetMethod()));
			break;
	}
}

bool IcePort::MarkNominated(const std::shared_ptr<const ov::Socket> &remote, const std::shared_ptr<IceSession> &ice_session, const ov::SocketAddressPair &address_pair)
{
	if (ice_session->MarkNominated(address_pair) == false)
	{
		return false;
	}

	// Ensure application packets on this pair can resolve the session
	AddIceSession(address_pair, ice_session);

	const char *transport = "";
	auto candidate_pair = ice_session->FindCandidatePair(address_pair);
	if (candidate_pair != nullptr)
	{
		switch (candidate_pair->GetTransportType())
		{
			case IceCandidatePair::TransportType::TurnDataChannel:
				transport = " [TURN/ChannelData]";
				break;
			case IceCandidatePair::TransportType::TurnSendIndication:
				transport = " [TURN/SendIndication]";
				break;
			default:
				break;
		}
	}

	logti("Session %u nominated candidate: %s%s (socket " OV_SOCKET_TOKEN_FORMAT ")", ice_session->GetSessionID(),
		  address_pair.ToString().CStr(), transport,
		  OV_SOCKET_TOKEN_VALUE_NULLABLE(remote));

	return true;
}

bool IcePort::OnReceivedStunBindingRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	// Binding Request
	ov::String local_ufrag;
	ov::String peer_ufrag;

	if (message.GetUfrags(&local_ufrag, &peer_ufrag) == false)
	{
		logtw("Could not process user name attribute");
		return false;
	}

	logtt("[%s] Received STUN binding request: %s:%s", address_pair.ToString().CStr(), local_ufrag.CStr(), peer_ufrag.CStr());

	std::optional<ov::String> reserved_pwd;
	auto ice_session = FindIceSessionOrReservedUfrag(local_ufrag, &reserved_pwd);

	if ((ice_session == nullptr) && reserved_pwd.has_value())
	{
		if (OnReceivedStunBindingRequestBeforeAnswer(remote, address_pair, gate_info, message, local_ufrag, peer_ufrag, reserved_pwd.value()))
		{
			return true;
		}

		// The answer arrived in the meantime
		ice_session = FindIceSession(local_ufrag);
	}

	if (ice_session == nullptr || ice_session->GetPeerSdp() == nullptr || ice_session->GetLocalSdp() == nullptr)
	{
		// The session or its offer has ended, it is not an error
		logtt("User not found: %s", local_ufrag.CStr());
		return false;
	}

	ice_session->Refresh();

	if (ice_session->GetPeerSdp()->GetIceUfrag() != peer_ufrag)
	{
		logtw("Rejecting STUN binding request from %s: peer ufrag mismatch (received: %s, expected: %s)",
			  address_pair.ToString().CStr(), peer_ufrag.CStr(), ice_session->GetPeerSdp()->GetIceUfrag().CStr());
		return false;
	}

	if (message.CheckIntegrity(ice_session->GetLocalSdp()->GetIcePwd()) == false)
	{
		// RFC 8445 §7.3 / RFC 5389 §10.1.2: a request that fails integrity
		// verification MUST be silently discarded. Tearing down the legitimate
		// session here would let an off-path attacker who only knows the public
		// ufrag (e.g. via STUN sniffing) DoS the victim by sending a forged
		// request with a bad MESSAGE-INTEGRITY.
		logtw("Failed to check integrity for STUN binding request from %s (silently dropped)", address_pair.ToString().CStr());
		return false;
	}

	// Add the candidate to the session
	auto old_state = ice_session->GetState();
	ice_session->OnReceivedStunBindingRequest(address_pair, remote);

	// Register this validated pair so app packets on it resolve the session
	AddIceSession(address_pair, ice_session);

	// Peer (controlling) nominated this pair via USE-CANDIDATE
	if (ice_session->GetRole() == IceSession::Role::CONTROLLED)
	{
		auto use_candidate_attr = message.GetAttribute<StunAttribute>(StunAttributeType::UseCandidate);
		if (use_candidate_attr != nullptr)
		{
			MarkNominated(remote, ice_session, address_pair);
		}
	}

	if (old_state != ice_session->GetState())
	{
		NotifyIceSessionStateChanged(ice_session);
	}

	// If the class is Indication it doesn't need to send response
	if (message.GetClass() == StunClass::Request)
	{
		SendStunBindingResponse(remote, address_pair, gate_info, message, ice_session->GetLocalSdp()->GetIcePwd());
	}

	// Invariant: a Connected session always has an active pair.
	if (ice_session->GetState() == IceConnectionState::Connected && ice_session->GetActiveCandidatePair() == nullptr)
	{
		// This should not happen
		logte("IceSession(%u) is in connected state, but active candidate pair is null", ice_session->GetSessionID());
		return false;
	}

	// Answer with our own binding request (ICE triggered check), even
	// when already connected on another pair, so every pair the peer keeps
	// checking stays a viable fallback it can switch to. For CONTROLLING this
	// also re-advertises USE-CANDIDATE. The active pair is decided by where
	// the peer actually sends data (SelectActiveCandidatePair).
	// Rate-limited: a peer doing the same (pion ice v2.3.x) ping-pongs with us.
	if (ice_session->TryClaimTriggeredCheck(address_pair))
	{
		SendStunBindingRequest(remote, address_pair, gate_info, ice_session);
	}

	return true;
}

bool IcePort::OnReceivedStunBindingRequestBeforeAnswer(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message,
													   const ov::String &local_ufrag, const ov::String &peer_ufrag, const ov::String &local_pwd)
{
	// Indications are keepalives of a connected pair, nothing to do yet
	if (message.GetClass() != StunClass::Request)
	{
		return true;
	}

	if (message.CheckIntegrity(local_pwd) == false)
	{
		logtw("Failed to check integrity for STUN binding request from %s (silently dropped)", address_pair.ToString().CStr());
		return true;
	}

	// Our own request waits for the answer, which also verifies the peer ufrag (AddSession)
	auto result = DeferBindingRequest(local_ufrag, address_pair, DeferredBindingRequest{remote, gate_info, peer_ufrag});
	if (result == DeferResult::NotReserved)
	{
		return false;
	}

	if (result == DeferResult::Full)
	{
		// A peer that checks more paths than this is not answered
		CloseUnusedTcpSocket(remote);
		return true;
	}

	logtt("[%s] Answering STUN binding request before the answer: %s:%s", address_pair.ToString().CStr(), local_ufrag.CStr(), peer_ufrag.CStr());

	SendStunBindingResponse(remote, address_pair, gate_info, message, local_pwd);

	return true;
}

bool IcePort::SendStunBindingResponse(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &request, const ov::String &local_pwd)
{
	StunMessage response_message;
	response_message.SetHeader(StunClass::SuccessResponse, StunMethod::Binding, request.GetTransactionId());

	// Add XOR-MAPPED-ADDRESS attribute
	// If client is relay, then use relay IP/port
	auto xor_mapped_attribute = std::make_shared<StunXorMappedAddressAttribute>();

	if (gate_info.input_method == GateInfo::GateType::DIRECT)
	{
		xor_mapped_attribute->SetParameters(address_pair.GetRemoteAddress());
	}
	else
	{
		xor_mapped_attribute->SetParameters(ov::SocketAddress::CreateAndGetFirst(address_pair.GetRemoteAddress().IsIPv6() ? FAKE_RELAY_IP6 : FAKE_RELAY_IP4, FAKE_RELAY_PORT));
	}

	response_message.AddAttribute(std::move(xor_mapped_attribute));

	// TODO: apply SASLprep(password)
	return SendStunMessage(remote, address_pair, gate_info, response_message, local_pwd.ToData(false));
}

bool IcePort::SendStunBindingRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const std::shared_ptr<IceSession> &ice_session)
{
	logtt("IceSession : %s", ice_session->ToString().CStr());

	StunMessage message;

	message.SetClass(StunClass::Request);
	message.SetMethod(StunMethod::Binding);
	// TODO: make transaction_id unique
	uint8_t transaction_id[OV_STUN_TRANSACTION_ID_LENGTH];
	uint8_t charset[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

	// generate transaction id ramdomly
	for (int index = 0; index < OV_STUN_TRANSACTION_ID_LENGTH; index++)
	{
		transaction_id[index] = charset[rand() % (OV_COUNTOF(charset) - 1)];
	}

	message.SetTransactionId(&(transaction_id[0]));

	// USERNAME attribute
	auto user_name_attr = std::make_shared<StunUserNameAttribute>();
	user_name_attr->SetText(ov::String::FormatString("%s:%s", ice_session->GetPeerSdp()->GetIceUfrag().CStr(), ice_session->GetLocalSdp()->GetIceUfrag().CStr()));
	message.AddAttribute(user_name_attr);

	if (ice_session->GetRole() == IceSession::Role::CONTROLLING)
	{
		// ICE-CONTROLLING
		auto ice_controlling_attr = std::make_shared<StunIceControllingAttribute>();
		// There is no chance of a client and ICE role conflict occurring in OME.
		ice_controlling_attr->SetValue(0x0000000000000001);
		message.AddAttribute(ice_controlling_attr);

		// Nominate every connectable pair so the controlled peer can use
		// whichever is valid for it (host/tcp/relay). The pair we send on is
		// decided later by where the peer sends application data.
		if (ice_session->IsConnectable(address_pair))
		{
			MarkNominated(remote, ice_session, address_pair);

			auto use_candidate_attr = std::make_shared<StunUseCandidateAttribute>();
			message.AddAttribute(use_candidate_attr);

			logtt("Use candidate [%s] Gate [%s] State [%s]", address_pair.ToString().CStr(), gate_info.ToString().CStr(), IceConnectionStateToString(ice_session->GetState()));
		}
		else
		{
			logtt("Not yet use candidate [%s] Gate [%s] State [%s]", address_pair.ToString().CStr(), gate_info.ToString().CStr(), IceConnectionStateToString(ice_session->GetState()));
		}
	}
	else if (ice_session->GetRole() == IceSession::Role::CONTROLLED)
	{
		// ICE-CONTROLLED
		auto ice_controlled_attr = std::make_shared<StunIceControlledAttribute>();
		// There is no chance of a client and ICE role conflict occurring in OME.
		ice_controlled_attr->SetValue(0x0000000000000001);
		message.AddAttribute(ice_controlled_attr);
	}

	// PRIORITY (Common Attribute)
	auto priority_attr = std::make_shared<StunPriorityAttribute>();
	priority_attr->SetValue(0x627F1EFF);
	message.AddAttribute(priority_attr);

	logtt("Send Stun Binding Request : %s", address_pair.ToString().CStr());

	// TODO: apply SASLprep(password)
	auto data = message.Serialize(ice_session->GetPeerSdp()->GetIcePwd().ToData(false));
	if (data == nullptr)
	{
		return false;
	}

	// Store binding request transction, with what it takes to send it again (CheckTimedOut)
	ov::String transaction_id_key((char *)(&transaction_id[0]), OV_STUN_TRANSACTION_ID_LENGTH);
	BindingRequestInfo request_info(transaction_id_key, ice_session);
	request_info._remote	   = remote;
	request_info._address_pair = address_pair;
	request_info._gate_info	   = gate_info;
	request_info._data		   = data;

	{
		std::lock_guard<std::shared_mutex> brt_lock(_binding_requests_with_transaction_id_lock);
		_binding_requests_with_transaction_id.emplace(transaction_id_key, std::move(request_info));
	}

	logtt("Send Binding Request to(%s) id(%s)", address_pair.ToString().CStr(), transaction_id_key.CStr());
	logtt("Send message: [%s/%s]\n%s", gate_info.ToString().CStr(), address_pair.ToString().CStr(), message.ToString().CStr());

	SendStunData(remote, address_pair, gate_info, data);

	return true;
}

bool IcePort::OnReceivedStunBindingResponse(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	ov::String transaction_id_key((char *)(&message.GetTransactionId()[0]), OV_STUN_TRANSACTION_ID_LENGTH);

	auto ice_session = FindIceSessionWithTransactionId(transaction_id_key);
	if (ice_session == nullptr)
	{
		logtw("Could not find binding request info : address(%s) transaction id(%s)", address_pair.ToString().CStr(), transaction_id_key.CStr());
		return false;
	}

	ice_session->Refresh();

	// Erase ended transction item
	RemoveTransaction(transaction_id_key);

	logtt("Receive stun binding response from %s, table size(%zu)", address_pair.ToString().CStr(), _binding_requests_with_transaction_id.size());

	// The binding response is signed by the peer with the same password the
	// request was signed with (RFC 5389 §10.1.2). OME signs outgoing binding
	// requests with the peer's ICE password (see SendStunBindingRequest), so
	// verify the response with the peer's password.
	if (message.CheckIntegrity(ice_session->GetPeerSdp()->GetIcePwd()) == false)
	{
		logtw("Failed to check integrity for STUN binding response from %s", address_pair.ToString().CStr());
		return false;
	}

	logtt("Client %s sent STUN binding response", address_pair.ToString().CStr());

	auto old_state = ice_session->GetState();
	ice_session->OnReceivedStunBindingResponse(address_pair, remote);

	// On the first time this pair is validated, nominate it and immediately
	// send a binding request so the peer receives USE-CANDIDATE quickly.
	// MarkNominated() is idempotent, so this burst happens once per pair.
	if (ice_session->IsConnectable(address_pair) && MarkNominated(remote, ice_session, address_pair))
	{
		SendStunBindingRequest(remote, address_pair, gate_info, ice_session);
	}

	if (old_state != ice_session->GetState())
	{
		NotifyIceSessionStateChanged(ice_session);
	}

	return true;
}

bool IcePort::SendStunMessage(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, StunMessage &message, const std::shared_ptr<const ov::Data> &integrity_key)
{
	std::shared_ptr<const ov::Data> source_data;

	if (integrity_key == nullptr)
	{
		source_data = message.Serialize();
	}
	else
	{
		source_data = message.Serialize(integrity_key);
	}

	logtt("Send message: [%s/%s]\n%s", gate_info.ToString().CStr(), address_pair.ToString().CStr(), message.ToString().CStr());

	return SendStunData(remote, address_pair, gate_info, source_data);
}

bool IcePort::SendStunData(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, const GateInfo &gate_info, const std::shared_ptr<const ov::Data> &source_data)
{
	if (source_data == nullptr)
	{
		return false;
	}

	std::shared_ptr<const ov::Data> send_data;

	if (gate_info.input_method == IcePort::GateInfo::GateType::DIRECT)
	{
		// For direct TCP ICE candidate connections (RFC 6544), wrap in RFC 4571 framing.
		if (remote->GetType() == ov::SocketType::Tcp && IsIceTcpCandidatePort(remote->GetLocalAddress()->Port()))
		{
			send_data = CreateRfc4571Frame(source_data);
		}
		else
		{
			send_data = source_data;
		}
	}
	else if (gate_info.input_method == IcePort::GateInfo::GateType::SEND_INDICATION)
	{
		send_data = CreateDataIndication(gate_info.peer_address, source_data);
	}
	else if (gate_info.input_method == IcePort::GateInfo::GateType::DATA_CHANNEL)
	{
		send_data = CreateChannelDataMessage(gate_info.channel_number, source_data);
	}

	if (send_data == nullptr)
	{
		return false;
	}

	auto sent_bytes = remote->SendFromTo(address_pair, send_data);

	return sent_bytes > 0;
}

const std::shared_ptr<const ov::Data> IcePort::CreateDataIndication(const ov::SocketAddress &peer_address, const std::shared_ptr<const ov::Data> &data)
{
	StunMessage send_indication_message;
	send_indication_message.SetHeader(StunClass::Indication, StunMethod::Data, reinterpret_cast<uint8_t *>(ov::Random::GenerateString(20).GetBuffer()));

	auto data_attribute = std::make_shared<StunDataAttribute>();
	data_attribute->SetData(data);
	send_indication_message.AddAttribute(std::move(data_attribute));

	auto xor_peer_attribute = std::make_shared<StunXorPeerAddressAttribute>();
	xor_peer_attribute->SetParameters(peer_address);
	send_indication_message.AddAttribute(std::move(xor_peer_attribute));

	send_indication_message.AddAttribute(_software_attribute);

	auto send_data = send_indication_message.Serialize();

	logtt("Send Data Indication:\n%s", send_indication_message.ToString().CStr());

	return send_data;
}

const std::shared_ptr<const ov::Data> IcePort::CreateChannelDataMessage(uint16_t channel_number, const std::shared_ptr<const ov::Data> &data)
{
	ChannelDataMessage channel_data_message(channel_number, data);
	return channel_data_message.GetPacket();
}

bool IcePort::OnReceivedTurnAllocateRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	StunMessage response_message;

	auto requested_transport_attr = message.GetAttribute<StunRequestedTransportAttribute>(StunAttributeType::RequestedTransport);
	if (requested_transport_attr == nullptr)
	{
		response_message.SetHeader(StunClass::ErrorResponse, StunMethod::Allocate, message.GetTransactionId());
		response_message.SetErrorCodeAttribute(StunErrorCode::BadRequest, "REQUESTED-TRANSPORT attribute is not included");
		SendStunMessage(remote, address_pair, gate_info, response_message);
		return false;
	}

	// only protocol number 17(UDP) is allowed (https://www.iana.org/assignments/protocol-numbers/protocol-numbers.xhtml)
	if (requested_transport_attr->GetProtocolNumber() != 17)
	{
		response_message.SetHeader(StunClass::ErrorResponse, StunMethod::Allocate, message.GetTransactionId());
		response_message.SetErrorCodeAttribute(StunErrorCode::UnsupportedTransportProtocol);
		SendStunMessage(remote, address_pair, gate_info, response_message);
		return false;
	}

	auto integrity_attribute = message.GetAttribute<StunMessageIntegrityAttribute>(StunAttributeType::MessageIntegrity);
	if (integrity_attribute == nullptr)
	{
		// First request
		response_message.SetHeader(StunClass::ErrorResponse, StunMethod::Allocate, message.GetTransactionId());
		response_message.SetErrorCodeAttribute(StunErrorCode::Unauthonticated);

		response_message.AddAttribute(_nonce_attribute);
		response_message.AddAttribute(_realm_attribute);
		response_message.AddAttribute(_software_attribute);

		SendStunMessage(remote, address_pair, gate_info, response_message);

		// This is the original protocol specification.
		return true;
	}

	// TODO: Check authentication information, USERNAME, REALM, NONCE, MESSAGE-INTEGRITY

	response_message.SetHeader(StunClass::SuccessResponse, StunMethod::Allocate, message.GetTransactionId());

	// Add XOR-MAPPED-ADDRESS attribute
	auto xor_mapped_address_attribute = std::make_shared<StunXorMappedAddressAttribute>();
	xor_mapped_address_attribute->SetParameters(address_pair.GetRemoteAddress());
	response_message.AddAttribute(std::move(xor_mapped_address_attribute));

	// Add lifetime
	uint32_t lifetime = DEFAULT_LIFETIME;
	auto requested_lifetime_attribute = message.GetAttribute<StunLifetimeAttribute>(StunAttributeType::Lifetime);
	if (requested_lifetime_attribute != nullptr)
	{
		lifetime = std::min(static_cast<uint32_t>(DEFAULT_LIFETIME), requested_lifetime_attribute->GetValue());
	}

	auto lifetime_attribute = std::make_shared<StunLifetimeAttribute>();
	lifetime_attribute->SetValue(lifetime);
	response_message.AddAttribute(lifetime_attribute);

	response_message.AddAttribute(GetXorRelayedAddressAttribute(address_pair.GetRemoteAddress().IsIPv6()));
	response_message.AddAttribute(_software_attribute);

	SendStunMessage(remote, address_pair, gate_info, response_message, _hmac_key);

	return true;
}

bool IcePort::OnReceivedTurnSendIndication(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	auto xor_peer_attribute = message.GetAttribute<StunXorPeerAddressAttribute>(StunAttributeType::XorPeerAddress);
	if (xor_peer_attribute == nullptr)
	{
		return false;
	}

	auto data_attribute = message.GetAttribute<StunDataAttribute>(StunAttributeType::Data);
	if (data_attribute == nullptr)
	{
		return false;
	}

	auto data = data_attribute->GetData();

	gate_info.packet_type = IcePacketIdentifier::FindPacketType(data);
	gate_info.input_method = IcePort::GateInfo::GateType::SEND_INDICATION;
	gate_info.peer_address = xor_peer_attribute->GetAddress();

	std::shared_ptr<IceSession> ice_session = FindIceSession(address_pair);
	// Data arrived via a TURN Send Indication: record on THIS pair that we must
	// reply through a TURN Send Indication to the TURN peer address.
	if (ice_session != nullptr)
	{
		ice_session->SetCandidatePairTurnSendIndication(address_pair, remote, gate_info.peer_address);
	}

	OnPacketReceived(remote, address_pair, gate_info, data);

	return true;
}

bool IcePort::OnReceivedTurnCreatePermissionRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	//TODO(Getroot): Check validation
	StunMessage response_message;
	response_message.SetHeader(StunClass::SuccessResponse, StunMethod::CreatePermission, message.GetTransactionId());
	SendStunMessage(remote, address_pair, gate_info, response_message, _hmac_key);

	return true;
}

bool IcePort::OnReceivedTurnChannelBindRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	StunMessage response_message;

	auto channel_number_attribute = message.GetAttribute<StunChannelNumberAttribute>(StunAttributeType::ChannelNumber);
	if (channel_number_attribute == nullptr)
	{
		response_message.SetHeader(StunClass::ErrorResponse, StunMethod::ChannelBind, message.GetTransactionId());
		response_message.SetErrorCodeAttribute(StunErrorCode::BadRequest);
		SendStunMessage(remote, address_pair, gate_info, response_message);
		return false;
	}

	response_message.SetHeader(StunClass::SuccessResponse, StunMethod::ChannelBind, message.GetTransactionId());
	SendStunMessage(remote, address_pair, gate_info, response_message, _hmac_key);

	std::shared_ptr<IceSession> ice_session = FindIceSession(address_pair);
	// Channel bound: record on THIS pair that we must reply through this TURN
	// data channel.
	if (ice_session != nullptr)
	{
		ice_session->SetCandidatePairTurnDataChannel(address_pair, remote, channel_number_attribute->GetChannelNumber());
	}

	return true;
}

bool IcePort::OnReceivedTurnRefreshRequest(const std::shared_ptr<ov::Socket> &remote, const ov::SocketAddressPair &address_pair, GateInfo &gate_info, const StunMessage &message)
{
	StunMessage response_message;

	// Add lifetime
	uint32_t lifetime = DEFAULT_LIFETIME;

	auto requested_lifetime_attr = message.GetAttribute<StunLifetimeAttribute>(StunAttributeType::Lifetime);
	if (requested_lifetime_attr != nullptr)
	{
		lifetime = std::min(static_cast<uint32_t>(DEFAULT_LIFETIME), requested_lifetime_attr->GetValue());
	}

	auto lifetime_attribute = std::make_shared<StunLifetimeAttribute>();
	lifetime_attribute->SetValue(lifetime);
	response_message.AddAttribute(lifetime_attribute);

	response_message.SetHeader(StunClass::SuccessResponse, StunMethod::Refresh, message.GetTransactionId());
	SendStunMessage(remote, address_pair, gate_info, response_message, _hmac_key);

	logtt("Turn Refresh Request : %s", lifetime_attribute->ToString().CStr());

	return true;
}

void IcePort::NotifyIceSessionStateChanged(std::shared_ptr<IceSession> &session)
{
	if (session->GetObserver() != nullptr)
	{
		session->GetObserver()->OnStateChanged(*this, session->GetSessionID(), session->GetState(), session->IsExpired(), session->GetUserData());
	}
}

ov::String IcePort::ToString() const
{
	return ov::String::FormatString("<IcePort: %p, %zu ports>", this, _physical_port_list.size());
}
