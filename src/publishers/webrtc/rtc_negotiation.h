//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Keukhan
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#pragma once

#include <cstdint>
#include <map>
#include <memory>

class PayloadAttr;
class SessionDescription;

// What a WHEP answer agreed with the player. The stream packetizes once for every session
// with the fixed numbering of `FixedRtcPayloadType`, so a WHEP session renumbers each packet into the player's numbering.
struct RtcNegotiation
{
	// The player's preferred codec paired with the codec the stream sends it as
	struct CodecMatch
	{
		std::shared_ptr<const PayloadAttr> offer_payload;
		std::shared_ptr<const PayloadAttr> stream_payload;
	};

	// This server's answer, in the player's numbering
	std::shared_ptr<SessionDescription> answer_sdp;

	// The stream's payload type of the codec chosen for each media, or 0 when the media is not sent
	uint8_t video_payload_type		= 0;
	uint8_t audio_payload_type		= 0;

	bool rtx_enabled				= false;
	bool video_transport_cc_enabled = false;
	bool audio_transport_cc_enabled = false;
	bool remb_enabled				= false;

	// The stream's payload type -> the player's
	std::map<uint8_t, uint8_t> payload_type_map;
	// The stream's extension id -> the player's; an extension left out is not negotiated and is not sent
	std::map<uint8_t, uint8_t> video_extension_id_map;
	std::map<uint8_t, uint8_t> audio_extension_id_map;
};
