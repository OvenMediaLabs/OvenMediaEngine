#include "rtp_minimal_jitter_buffer.h"

#include <chrono>

#define OV_LOG_TAG "RtpMinimalJitterBuffer"

namespace
{
uint64_t SteadyNowMSec()
{
	return static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace

int64_t RtpMinimalJitterBuffer::UnwrapSequenceNumber(uint16_t seq)
{
	if (_initialized == false)
	{
		_initialized = true;
		_last_unwrapped_sequence_number = seq;
		return _last_unwrapped_sequence_number;
	}

	auto delta = static_cast<int16_t>(seq - static_cast<uint16_t>(_last_unwrapped_sequence_number));
	int64_t unwrapped = _last_unwrapped_sequence_number + delta;
	return unwrapped;
}

bool RtpMinimalJitterBuffer::InsertPacket(const std::shared_ptr<RtpPacket> &packet)
{
	if (packet == nullptr)
	{
		return false;
	}

	ov::LockGuard<ov::Mutex> lock(_lock);

	int64_t unwrapped_seq = UnwrapSequenceNumber(packet->SequenceNumber());
	// Already delivered or determined to be lost.
	if (_has_next_sequence_number && unwrapped_seq < _next_unwrapped_sequence_number)
	{
		return false;
	}

	if (unwrapped_seq > _last_unwrapped_sequence_number)
	{
		_last_unwrapped_sequence_number = unwrapped_seq;
	}

	auto [_, inserted] = _rtp_packets.emplace(unwrapped_seq, std::make_shared<RtpPacketBox>(SteadyNowMSec(), packet));
	return inserted;
}

bool RtpMinimalJitterBuffer::HasAvailablePacket()
{
	ov::LockGuard<ov::Mutex> lock(_lock);
	return (_rtp_packets.empty() == false);
}

std::shared_ptr<RtpPacket> RtpMinimalJitterBuffer::PopAvailablePacket()
{
	ov::LockGuard<ov::Mutex> lock(_lock);
	std::shared_ptr<RtpPacketBox> packet_box = nullptr;
	int64_t popped_unwrapped_seq = 0;

	// First packet
	if (_has_next_sequence_number == false)
	{
		auto it = _rtp_packets.begin();
		if (it == _rtp_packets.end())
		{
			return nullptr;
		}
		popped_unwrapped_seq = it->first;
		packet_box = it->second;
		_rtp_packets.erase(it);
	}
	else
	{
		auto it = _rtp_packets.find(_next_unwrapped_sequence_number);
		// There is no next packet
		if (it == _rtp_packets.end())
		{
			// Check the earliest buffered packet in unwrapped order
			auto front_it = _rtp_packets.begin();
			if (front_it == _rtp_packets.end())
			{
				return nullptr;
			}

			packet_box = front_it->second;
			uint64_t now_ms = SteadyNowMSec();

			// Wait 1/2 max buffering time before declaring the missing sequence number lost
			if (now_ms >= packet_box->_packaging_time_ms &&
				(now_ms - packet_box->_packaging_time_ms > _max_buffering_time_ms / 2))
			{
				popped_unwrapped_seq = front_it->first;
				_rtp_packets.erase(front_it);
			}
			else
			{
				return nullptr;
			}
		}
		else
		{
			popped_unwrapped_seq = it->first;
			packet_box = it->second;
			_rtp_packets.erase(it);
		}
	}

	_has_next_sequence_number = true;
	_next_unwrapped_sequence_number = popped_unwrapped_seq + 1;
	return packet_box->_packet;
}
