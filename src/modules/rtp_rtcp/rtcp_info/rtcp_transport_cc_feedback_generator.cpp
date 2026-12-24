//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2023 AirenSoft. All rights reserved.
//
//==============================================================================

#include "rtcp_transport_cc_feedback_generator.h"

#include <atomic>

#include "../rtp_header_extension/rtp_header_extension_transport_cc.h"

#define OV_LOG_TAG "transport-cc"

RtcpTransportCcFeedbackGenerator::RtcpTransportCcFeedbackGenerator(uint8_t extension_id, uint32_t sender_ssrc)
{
	_extension_id = extension_id;
	_sender_ssrc = sender_ssrc;

	_created_time = std::chrono::steady_clock::now();
	_last_report_time = _created_time;
}

bool RtcpTransportCcFeedbackGenerator::AddReceivedRtpPacket(const std::shared_ptr<RtpPacket> &packet)
{
	return AddReceivedRtpPacket(packet, std::chrono::steady_clock::now());
}

bool RtcpTransportCcFeedbackGenerator::AddReceivedRtpPacket(const std::shared_ptr<RtpPacket> &packet,
															std::chrono::steady_clock::time_point arrival_time)
{
	if (packet == nullptr)
	{
		return false;
	}

	// Extension read uses only the packet (local) and _extension_id (set once in
	// ctor), so it stays outside the lock; a packet without it never contends.
	auto wide_sequence_number_opt = packet->GetExtension<uint16_t>(_extension_id);
	if (wide_sequence_number_opt.has_value() == false)
	{
		// There is no transport-wide sequence number in the RTP header extension.
		// The limiter is a function-local static shared across instances/threads;
		// CAS-decrement only while positive so it never drops below zero.
		static std::atomic<int> log_remaining{10};
		int cur = log_remaining.load(std::memory_order_relaxed);
		while (cur > 0 && log_remaining.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed) == false)
		{
		}
		if (cur > 0)
		{
			logtw("AddReceivedRtpPacket: There is no transport-wide sequence number in the RTP header extension : %s", packet->Dump().CStr());
		}
		return false;
	}

	// Read transport-wide sequence number
	auto wide_sequence_number = wide_sequence_number_opt.value();

	logtt("AddReceivedRtpPacket: wide_seq(%u) %s", wide_sequence_number, packet->Dump().CStr());

	// _transport_cc and the running counters below are shared; lock from here.
	ov::LockGuard<ov::Mutex> lock(_lock);

	int64_t arrival_us = std::chrono::duration_cast<std::chrono::microseconds>(arrival_time - _created_time).count();
	if (arrival_us < 0)
	{
		arrival_us = 0;
	}
	int64_t arrival_ticks = arrival_us / 250;

	// first packet of feedback message
	if (_transport_cc == nullptr)
	{
		uint16_t base_sequence_number = 0;
		if (_is_first_packet == true)
		{
			_is_first_packet = false;
			_highest_wide_sequence_number = wide_sequence_number;
			base_sequence_number = wide_sequence_number;
		}
		else
		{
			int16_t advance = static_cast<int16_t>(wide_sequence_number - _highest_wide_sequence_number);
			if (advance <= 0)
			{
				// Late or duplicate packet from an already-flushed feedback window;
				// ignore without rewinding _highest_wide_sequence_number.
				logtd("Ignore late transport-cc seq(%u) <= highest(%u)", wide_sequence_number, _highest_wide_sequence_number);
				return false;
			}

			if (advance != 1)
			{
				logtd("wide sequence number is not continuous : %u -> %u", _highest_wide_sequence_number, wide_sequence_number);
			}

			base_sequence_number = (advance > 0x1000)
									   ? wide_sequence_number
									   : static_cast<uint16_t>(_highest_wide_sequence_number + 1);
		}

		_transport_cc = std::make_shared<TransportCc>();
		_transport_cc->SetFeedbackPacketCount(_fb_pkt_count);
		_fb_pkt_count++;
		_transport_cc->SetSenderSsrc(_sender_ssrc);
		_transport_cc->SetBaseSequenceNumber(base_sequence_number);

		// Reference time is multiples of 64ms (256 * 250us ticks).
		int64_t reference_ticks = (arrival_ticks / 256) * 256;
		_transport_cc->SetReferenceTicks(reference_ticks);
	}

	if (_transport_cc->RecordPacketArrival(wide_sequence_number, arrival_ticks) == false)
	{
		return false;
	}

	if (static_cast<int16_t>(wide_sequence_number - _highest_wide_sequence_number) > 0)
	{
		_highest_wide_sequence_number = wide_sequence_number;
	}
	_last_media_ssrc = packet->Ssrc();

	return true;
}

std::shared_ptr<RtcpPacket> RtcpTransportCcFeedbackGenerator::GenerateTransportCcMessageIfElapsed(uint32_t milliseconds)
{
	ov::LockGuard<ov::Mutex> lock(_lock);

	// Check elapsed and build under one lock so concurrent receives can't both
	// pass the interval check and emit feedback for the same window.
	auto now = std::chrono::steady_clock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _last_report_time).count();
	if (elapsed < milliseconds || _transport_cc == nullptr)
	{
		return nullptr;
	}

	_transport_cc->SetMediaSsrc(_last_media_ssrc);

	logtt("Generate Transport CC message : Sender SSRC(%u), Media SSRC(%u), Base Sequence Number(%u), Reference Time(%u), Packet Feedback Count(%u)",
		  _transport_cc->GetSenderSsrc(), _transport_cc->GetMediaSsrc(), _transport_cc->GetBaseSequenceNumber(), _transport_cc->GetReferenceTime(), _transport_cc->GetPacketStatusCount());

	auto rtcp_packet = std::make_shared<RtcpPacket>();
	rtcp_packet->Build(_transport_cc);

	_last_report_time = now;

	_transport_cc.reset();

	return rtcp_packet;
}