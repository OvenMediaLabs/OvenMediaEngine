#pragma once

#include <cstdint>
#include <map>
#include <memory>

#include "base/ovlibrary/ovlibrary.h"
#include "rtp_packet.h"

#define DEFAULT_AUDIO_MAX_BUFFERING_TIME_MS	200

// It only corrects unordered packet for rfc3551
class RtpMinimalJitterBuffer
{
public:
	explicit RtpMinimalJitterBuffer(uint32_t max_buffering_time_ms = DEFAULT_AUDIO_MAX_BUFFERING_TIME_MS)
		: _max_buffering_time_ms(max_buffering_time_ms)
	{
	}

	bool InsertPacket(const std::shared_ptr<RtpPacket> &packet);
	bool HasAvailablePacket();
	std::shared_ptr<RtpPacket> PopAvailablePacket();

private:
	int64_t UnwrapSequenceNumber(uint16_t seq) OV_REQUIRES(_lock);

	bool _initialized OV_GUARDED_BY(_lock) = false;
	bool _has_next_sequence_number OV_GUARDED_BY(_lock) = false;
	int64_t _last_unwrapped_sequence_number OV_GUARDED_BY(_lock) = 0;
	int64_t _next_unwrapped_sequence_number OV_GUARDED_BY(_lock) = 0;
	uint32_t _max_buffering_time_ms = DEFAULT_AUDIO_MAX_BUFFERING_TIME_MS;

	struct RtpPacketBox
	{
		RtpPacketBox(uint64_t packaging_time_ms, std::shared_ptr<RtpPacket> packet)
			: _packaging_time_ms(packaging_time_ms),
			  _packet(std::move(packet))
		{
		}

		uint64_t _packaging_time_ms = 0;
		std::shared_ptr<RtpPacket> _packet = nullptr;
	};

	// Unwrapped sequence number : RtpPacketBox so 65535 -> 0 wrap stays ordered.
	std::map<int64_t, std::shared_ptr<RtpPacketBox>> _rtp_packets OV_GUARDED_BY(_lock);

	mutable ov::Mutex _lock;
};
