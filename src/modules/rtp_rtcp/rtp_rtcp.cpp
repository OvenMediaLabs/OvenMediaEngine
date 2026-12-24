#include <base/ovlibrary/byte_io.h>

#include "rtp_rtcp.h"
#include "publishers/webrtc/rtc_application.h"
#include "publishers/webrtc/rtc_stream.h"
#include "rtcp_receiver.h"
#include "rtcp_info/fir.h"
#include "rtcp_info/pli.h"
#include "rtcp_info/nack.h"
#include "rtx_rtp_packet.h"

#include "modules/rtsp/rtsp_data.h"

#define OV_LOG_TAG "RtpRtcp"

RtpRtcp::RtpRtcp(const std::shared_ptr<RtpRtcpInterface> &observer)
	        : ov::Node(NodeType::Rtp)
{
	_observer = observer;
	_rtcp_send_stop_watch.Start();
}

RtpRtcp::~RtpRtcp()
{
    _rtcp_sr_generators.clear();
}

bool RtpRtcp::AddRtpSender(uint8_t payload_type, uint32_t ssrc, uint32_t codec_rate, ov::String cname)
{
	std::shared_lock<std::shared_mutex> state_lock(_state_lock);
	if(GetNodeState() != ov::Node::NodeState::Ready)
	{
		logtt("It can only be called in the ready state.");
		return false;
	}

	auto sr_generator = std::make_shared<RtcpSRGenerator>(ssrc, codec_rate);
	auto sdes_chunk = std::make_shared<SdesChunk>(ssrc, SdesChunk::Type::CNAME, cname);

	{
		std::lock_guard<std::shared_mutex> lock(_rtcp_send_state_lock);
		_rtcp_sr_generators[ssrc] = sr_generator;

		if(_sdes == nullptr)
		{
			_sdes = std::make_shared<Sdes>();
		}
		_sdes->AddChunk(sdes_chunk);
	}

	logtt("AddRtpSender : %d / %u / %u / %s", payload_type, ssrc, codec_rate, cname.CStr());

	return true;
}

bool RtpRtcp::AddRtpReceiver(const std::shared_ptr<MediaTrack> &track, const RtpTrackIdentifier &rtp_track_id)
{
	std::shared_lock<std::shared_mutex> state_lock(_state_lock);
	if(GetNodeState() != ov::Node::NodeState::Ready)
	{
		logtt("It can only be called in the ready state.");
		return false;
	}

	auto track_id = track->GetId();

	{
		std::lock_guard<std::shared_mutex> lock(_track_info_lock);
		switch(track->GetOriginBitstream())
		{
			case cmn::BitstreamFormat::H264_RTP_RFC_6184:
			case cmn::BitstreamFormat::H265_RTP_RFC_7798:
			case cmn::BitstreamFormat::VP8_RTP_RFC_7741:
			case cmn::BitstreamFormat::AV1_RTP_AOM:
			{
				auto buf = std::make_shared<RtpFrameJitterBuffer>();
				// Report frames the buffer gives up on even when NACK/RTX is not
				// negotiated so the owner can request a recovery keyframe (PLI).
				buf->SetOnFrameDiscarded([this, track_id](bool keyframe_arriving) {
					if (_observer != nullptr)
					{
						_observer->OnRtpFrameDiscarded(track_id, keyframe_arriving);
					}
				});
				_rtp_frame_jitter_buffers[track_id] = buf;
				break;
			}
			// 1 RTP packet = 1 frame. AAC fragmentation unsupported.
			// Not needed on WebRTC path; on RTSP path only stereo 500 kbps+ or
			// multichannel hits it, so uncommon in practice. TODO if a real case shows up.
			case cmn::BitstreamFormat::OPUS_RTP_RFC_7587:
			case cmn::BitstreamFormat::AAC_MPEG4_GENERIC:
				_rtp_minimal_jitter_buffers[track_id] = std::make_shared<RtpMinimalJitterBuffer>();
				break;
			default:
				logte("RTP Receiver cannot support %d input stream format", static_cast<int8_t>(track->GetOriginBitstream()));
				return false;
		}

		_tracks[track_id] = track;
		_rtp_track_identifiers.push_back(rtp_track_id);
	}

	if (track->GetMediaType() == cmn::MediaType::Video)
	{
		_video_receiver_enabled = true;
	}
	else if (track->GetMediaType() == cmn::MediaType::Audio)
	{
		_audio_receiver_enabled = true;
	}

	if (rtp_track_id.ssrc.has_value())
	{
		logti("AddRtpReceiver : %d / %u / %s / %s", track_id, rtp_track_id.ssrc.value(), rtp_track_id.mid.value_or(ov::String("")).CStr(), rtp_track_id.rid.value_or(ov::String("")).CStr());
		ConnectSsrcToTrack(rtp_track_id.ssrc.value(), track_id);
	}

	return true;
}

bool RtpRtcp::Stop()
{
	// Cross reference
	std::lock_guard<std::shared_mutex> lock(_state_lock);
	_observer.reset();

	return Node::Stop();
}

bool RtpRtcp::SendRtpPacket(const std::shared_ptr<RtpPacket> &rtp_packet)
{
	std::shared_lock<std::shared_mutex> state_lock(_state_lock);
	// nothing to do before node start
	if(GetNodeState() != ov::Node::NodeState::Started)
	{
		logtt("Node has not started, so the received data has been canceled.");
		return false;
	}

	// Build the compound RTCP under the send lock, then send outside the lock
	std::shared_ptr<ov::Data> compound_rtcp_data = nullptr;
	{
		std::lock_guard<std::shared_mutex> lock(_rtcp_send_state_lock);

		// RTCP(SR + SR + SDES + SDES)
		auto it = _rtcp_sr_generators.find(rtp_packet->Ssrc());
		if(it != _rtcp_sr_generators.end())
		{
			auto rtcp_sr_generator = it->second;
			rtcp_sr_generator->AddRTPPacketInfo(rtp_packet);
		}

		if(_rtcp_sent_count == 0 || _rtcp_send_stop_watch.Elapsed() > SDES_CYCLE_MS)
		{
			_rtcp_send_stop_watch.Update();
			_rtcp_sent_count ++;

			compound_rtcp_data = std::make_shared<ov::Data>(1024);
			for(const auto &item : _rtcp_sr_generators)
			{
				auto rtcp_sr_generator = item.second;
				auto rtcp_sr_packet = rtcp_sr_generator->PopRtcpSRPacket();
				if(rtcp_sr_packet == nullptr)
				{
					continue;
				}
				compound_rtcp_data->Append(rtcp_sr_packet->GetData());
			}

			if(_rtcp_sdes == nullptr)
			{
				_rtcp_sdes = std::make_shared<RtcpPacket>();
				_rtcp_sdes->Build(_sdes);
			}

			compound_rtcp_data->Append(_rtcp_sdes->GetData());
		}
	}

	if(compound_rtcp_data != nullptr)
	{
		if(SendDataToNextNode(NodeType::Rtcp, compound_rtcp_data) == false)
		{
			logt("RTCP","Send RTCP failed : pt(%d) ssrc(%u)", rtp_packet->PayloadType(), rtp_packet->Ssrc());
		}
		else
		{
			logt("RTCP", "Send RTCP succeed : pt(%d) ssrc(%u) length(%zu)", rtp_packet->PayloadType(), rtp_packet->Ssrc(), compound_rtcp_data->GetLength());
		}
	}

	// Send RTP
	SetLastSentRtpPacket(rtp_packet);
	return SendDataToNextNode(NodeType::Rtp, rtp_packet->GetData());
}

bool RtpRtcp::SendPLI(uint32_t track_id)
{
	auto stat = FindReceiveStatistics(track_id);
	if(stat == nullptr)
	{
		// Never received such SSRC packet
		return false;
	}

	auto pli = std::make_shared<PLI>();

	pli->SetSrcSsrc(stat->GetReceiverSSRC());
	pli->SetMediaSsrc(stat->GetMediaSSRC());

	auto rtcp_packet = std::make_shared<RtcpPacket>();
	rtcp_packet->Build(pli);

	SetLastSentRtcpPacket(rtcp_packet);

	return SendDataToNextNode(NodeType::Rtcp, rtcp_packet->GetData());
}

bool RtpRtcp::SendFIR(uint32_t track_id)
{
	auto stat = FindReceiveStatistics(track_id);
	if(stat == nullptr)
	{
		// Never received such SSRC packet
		return false;
	}

	auto fir = std::make_shared<FIR>();

	fir->SetSrcSsrc(stat->GetReceiverSSRC());
	fir->SetMediaSsrc(stat->GetMediaSSRC());
	fir->AddFirMessage(stat->GetMediaSSRC(), static_cast<uint8_t>(stat->GetNumberOfFirRequests()%256));
	auto rtcp_packet = std::make_shared<RtcpPacket>();
	rtcp_packet->Build(fir);

	stat->OnFirRequested();

	SetLastSentRtcpPacket(rtcp_packet);

	return SendDataToNextNode(NodeType::Rtcp, rtcp_packet->GetData());
}

// RTX (RFC 4588) detection + unwrap. Two paths share the same body:
//  (a) SSRC pre-registered via RegisterRtxStream (offer SDP declared
//      a=ssrc-group:FID): direct lookup.
//  (b) PT is in the negotiated RTX PT map: resolve the track via mid/rid
//      extension, learn the media SSRC from RtpReceiveStatistics, and
//      cache the RTX SSRC for subsequent packets. Required for simulcast
//      WHIP where browsers omit ssrc-group:FID.
RtpRtcp::RtxResult RtpRtcp::TryUnwrapRtx(std::shared_ptr<RtpPacket> &packet)
{
	uint32_t rtx_ssrc = packet->Ssrc();
	uint8_t original_pt = 0;
	uint32_t media_ssrc = 0;
	bool learned = false;
	bool known = false;

	{
		std::lock_guard<std::mutex> lock(_rtx_streams_lock);
		auto rtx_it = _rtx_streams.find(rtx_ssrc);
		if (rtx_it != _rtx_streams.end())
		{
			if (packet->PayloadType() != rtx_it->second.rtx_payload_type)
			{
				logtt("Drop packet on RTX SSRC %u with non-RTX PT %u", rtx_ssrc, packet->PayloadType());
				return RtxResult::Drop;
			}
			original_pt = rtx_it->second.original_payload_type;
			media_ssrc = rtx_it->second.media_ssrc;
			known = true;
		}
	}

	if (known == false)
	{
		auto pt_it = _rtx_pt_to_original.find(packet->PayloadType());
		if (pt_it == _rtx_pt_to_original.end())
		{
			return RtxResult::NotRtx;
		}

		auto track_id_opt = FindTrackId(packet);
		if (track_id_opt.has_value() == false)
		{
			logtt("RTX packet PT %u on unknown track, dropping", packet->PayloadType());
			return RtxResult::Drop;
		}
		auto stat = FindReceiveStatistics(track_id_opt.value());
		if (stat == nullptr)
		{
			logtt("RTX packet PT %u before primary media seen, dropping", packet->PayloadType());
			return RtxResult::Drop;
		}
		original_pt = pt_it->second;
		media_ssrc = stat->GetMediaSSRC();
		learned = true;
	}

	auto unpacked = RtxRtpPacket::Unpack(*packet, original_pt, media_ssrc);
	if (unpacked == nullptr)
	{
		// Padding-only RTX probe; still report to transport-cc so the
		// sender sees an ack for the wire sequence number.
		logtt("Drop padding-only RTX ssrc(%u) pt(%u)", rtx_ssrc, packet->PayloadType());
		if (_transport_cc_feedback_enabled)
		{
			std::shared_ptr<RtcpTransportCcFeedbackGenerator> generator;
			{
				std::shared_lock<std::shared_mutex> lock(_transport_cc_generator_lock);
				generator = _transport_cc_generator;
			}
			if (generator != nullptr)
			{
				generator->AddReceivedRtpPacket(packet);
			}
		}
		return RtxResult::Drop;
	}

	if (learned)
	{
		{
			std::lock_guard<std::mutex> lock(_rtx_streams_lock);
			_rtx_streams[rtx_ssrc] = RtxStreamInfo{media_ssrc, packet->PayloadType(), original_pt};
		}
		logti("Learned RTX stream rtx_ssrc(%u) -> media_ssrc(%u) pt(%u->%u)",
			  rtx_ssrc, media_ssrc, packet->PayloadType(), original_pt);
	}

	packet = unpacked;
	return RtxResult::Unwrapped;
}

bool RtpRtcp::SendNACK(uint32_t track_id, const std::vector<uint16_t> &lost_ids)
{
	if (lost_ids.empty())
	{
		return false;
	}

	auto stat = FindReceiveStatistics(track_id);
	if (stat == nullptr)
	{
		return false;
	}

	auto nack = std::make_shared<NACK>();
	nack->SetSrcSsrc(stat->GetReceiverSSRC());
	nack->SetMediaSsrc(stat->GetMediaSSRC());
	for (auto id : lost_ids)
	{
		nack->AddLostId(id);
	}

	auto rtcp_packet = std::make_shared<RtcpPacket>();
	if (rtcp_packet->Build(nack) == false)
	{
		return false;
	}

	SetLastSentRtcpPacket(rtcp_packet);
	logtd("SendNACK track(%u) media_ssrc(%u) count(%zu)", track_id, stat->GetMediaSSRC(), lost_ids.size());
	return SendDataToNextNode(NodeType::Rtcp, rtcp_packet->GetData());
}

void RtpRtcp::FlushNackIfDue(uint32_t track_id, const std::shared_ptr<RtpNackGenerator> &generator)
{
	auto now = std::chrono::steady_clock::now();

	// Coalescing-window check + watermark update under a dedicated lock, since
	// the receive path only holds a shared_lock on _state_lock. Stamp the
	// watermark before sending so concurrent receives don't double-flush.
	{
		std::lock_guard<std::mutex> lock(_last_nack_flush_at_lock);
		auto it = _last_nack_flush_at.find(track_id);
		if (it != _last_nack_flush_at.end() && (now - it->second) < std::chrono::milliseconds(NACK_COALESCE_MS))
		{
			return;
		}
		_last_nack_flush_at[track_id] = now;
	}

	auto lost_ids = generator->BuildPendingNack();
	if (lost_ids.empty() == false)
	{
		SendNACK(track_id, lost_ids);
	}
}

bool RtpRtcp::EnableNack(uint32_t track_id, uint32_t media_ssrc, uint32_t max_hold_ms)
{
	std::lock_guard<std::shared_mutex> lock(_state_lock);
	auto generator = std::make_shared<RtpNackGenerator>(track_id, media_ssrc, max_hold_ms);
	_nack_generators[track_id] = generator;
	{
		std::lock_guard<std::mutex> flush_lock(_last_nack_flush_at_lock);
		_last_nack_flush_at[track_id] = std::chrono::steady_clock::now();
	}

	// Wire the hold window into the matching frame jitter buffer so an
	// incomplete frame is held for MaxHoldMs while NACK retries run. We also
	// wire the reverse direction so the jitter buffer can end NACK pending
	// entries as soon as it advances past their seq.
	auto buf_it = _rtp_frame_jitter_buffers.find(track_id);
	if (buf_it != _rtp_frame_jitter_buffers.end())
	{
		std::weak_ptr<RtpNackGenerator> weak_gen = generator;
		buf_it->second->SetHoldMsProvider([weak_gen]() -> uint32_t {
			auto gen = weak_gen.lock();
			return gen ? gen->GetHoldMs() : 0;
		});
		buf_it->second->SetOnProcessedSeqAdvance([weak_gen](uint16_t max_seq) {
			auto gen = weak_gen.lock();
			if (gen) gen->DropPendingUpTo(max_seq);
		});
		buf_it->second->SetLowestPendingSeqProvider([weak_gen]() -> std::optional<uint16_t> {
			auto gen = weak_gen.lock();
			if (!gen) return std::nullopt;
			return gen->GetLowestPendingSeq();
		});
		buf_it->second->SetFirstObservedSeqProvider([weak_gen]() -> std::optional<uint16_t> {
			auto gen = weak_gen.lock();
			if (!gen) return std::nullopt;
			return gen->GetFirstObservedSeq();
		});
		// Report frames the buffer gives up on so the owner can decide whether
		// to ask the sender for a keyframe. The buffer is owned by this object,
		// and _observer is only reset under the exclusive state lock, which the
		// receive path holds shared while the callback runs.
		buf_it->second->SetOnFrameDiscarded([this, track_id](bool keyframe_arriving) {
			if (_observer != nullptr)
			{
				_observer->OnRtpFrameDiscarded(track_id, keyframe_arriving);
			}
		});
	}

	logti("EnableNack track(%u) ssrc(%u) hold(%ums)", track_id, media_ssrc, max_hold_ms);
	return true;
}

bool RtpRtcp::RegisterRtxStream(uint32_t rtx_ssrc, uint32_t media_ssrc,
								 uint8_t rtx_payload_type, uint8_t original_payload_type)
{
	// Guarded by its own lock (not _state_lock) so it stays consistent with
	// the receive-path learned write in TryUnwrapRtx.
	std::lock_guard<std::mutex> lock(_rtx_streams_lock);
	_rtx_streams[rtx_ssrc] = RtxStreamInfo{media_ssrc, rtx_payload_type, original_payload_type};
	logti("RegisterRtxStream rtx_ssrc(%u) media_ssrc(%u) rtx_pt(%u) orig_pt(%u)",
		  rtx_ssrc, media_ssrc, rtx_payload_type, original_payload_type);
	return true;
}

bool RtpRtcp::RegisterRtxPayloadType(uint8_t rtx_payload_type, uint8_t original_payload_type)
{
	std::lock_guard<std::shared_mutex> lock(_state_lock);
	_rtx_pt_to_original[rtx_payload_type] = original_payload_type;
	logti("RegisterRtxPayloadType rtx_pt(%u) orig_pt(%u)", rtx_payload_type, original_payload_type);
	return true;
}

bool RtpRtcp::SetDependencyDescriptorExtId(uint8_t dd_extension_id)
{
	std::lock_guard<std::shared_mutex> lock(_state_lock);
	_dd_extension_id = dd_extension_id;
	logti("SetDependencyDescriptorExtId dd_ext(%u)", dd_extension_id);
	return true;
}

bool RtpRtcp::IsTransportCcFeedbackEnabled() const
{
	return _transport_cc_feedback_enabled;
}

bool RtpRtcp::EnableTransportCcFeedback(uint8_t extension_id)
{
	_transport_cc_feedback_extension_id = extension_id;
	_transport_cc_feedback_enabled = true;

	return true;
}

void RtpRtcp::DisableTransportCcFeedback()
{
	_transport_cc_feedback_enabled = false;
}

std::optional<uint32_t> RtpRtcp::GetTrackId(uint32_t ssrc) const
{
	std::shared_lock<std::shared_mutex> lock(_ssrc_to_track_id_lock);
	auto it = _ssrc_to_track_id.find(ssrc);
	if(it == _ssrc_to_track_id.end())
	{
		return std::nullopt;
	}

	return it->second;
}

// Find track id by mid or mid + rid
std::optional<uint32_t> RtpRtcp::FindTrackId(const std::shared_ptr<const RtpPacket> &rtp_packet) const
{
	auto track_id = GetTrackId(rtp_packet->Ssrc());
	if(track_id.has_value())
	{
		return track_id;
	}

	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	for (const auto &rtp_track_id : _rtp_track_identifiers)
	{
		// with ssrc
		if (rtp_track_id.ssrc.has_value() && rtp_track_id.ssrc.value() == rtp_packet->Ssrc())
		{
			return rtp_track_id.GetTrackId();
		}

		// Get mid from rtp header extension
		auto mid = rtp_packet->GetExtension(rtp_track_id.mid_extension_id);
		auto rid = rtp_packet->GetExtension(rtp_track_id.rid_extension_id);
		auto rrid = rtp_track_id.rrid_extension_id != 0
						? rtp_packet->GetExtension(rtp_track_id.rrid_extension_id)
						: std::nullopt;

		// with mid or mid + rid
		if (rtp_track_id.mid.has_value() && mid.has_value() &&
			mid.value().ToString() == rtp_track_id.mid.value())
		{
			// mid + rid (primary packets)
			if (rtp_track_id.rid.has_value() && rid.has_value() &&
				rid.value().ToString() == rtp_track_id.rid.value())
			{
				return rtp_track_id.GetTrackId();
			}
			// mid + rrid (RTX packets in libwebrtc simulcast; rrid carries
			// the same string the primary stream's rid did).
			if (rtp_track_id.rid.has_value() && rrid.has_value() &&
				rrid.value().ToString() == rtp_track_id.rid.value())
			{
				return rtp_track_id.GetTrackId();
			}
			// mid only
			else if (rtp_track_id.rid.has_value() == false)
			{
				return rtp_track_id.GetTrackId();
			}
		}
	}

	return std::nullopt;
}

// Find track id by cname or cname + rid
std::optional<uint32_t> RtpRtcp::FindTrackId(const std::shared_ptr<const Sdes> &sdes) const
{
	auto track_id = GetTrackId(sdes->GetRtpSsrc());
	if(track_id.has_value())
	{
		return track_id;
	}

	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	for (const auto &rtp_track_id : _rtp_track_identifiers)
	{
		// with ssrc
		if (rtp_track_id.ssrc.has_value() && rtp_track_id.ssrc.value() == sdes->GetRtpSsrc())
		{
			return rtp_track_id.GetTrackId();
		}

		// with cname or cname + rid
		if (rtp_track_id.cname.has_value())
		{
			auto sdes_chunk = sdes->GetChunk(SdesChunk::Type::CNAME);
			if (sdes_chunk != nullptr && sdes_chunk->GetText() == rtp_track_id.cname.value())
			{
				// cname + rid
				if (rtp_track_id.rid.has_value())
				{
					auto rid_chunk = sdes->GetChunk(SdesChunk::Type::RtpStreamId);
					if (rid_chunk != nullptr && rid_chunk->GetText() == rtp_track_id.rid.value())
					{
						return rtp_track_id.GetTrackId();
					}
				}
				// cname only
				else
				{
					return rtp_track_id.GetTrackId();
				}
			}
		}
	}

	return std::nullopt;
}

std::optional<uint32_t> RtpRtcp::FindTrackId(uint8_t rtsp_inter_channel) const
{
	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	for (const auto &rtp_track_id : _rtp_track_identifiers)
	{
		// with interleaved channel
		if (rtp_track_id.interleaved_channel.has_value() && rtp_track_id.interleaved_channel.value() == rtsp_inter_channel)
		{
			return rtp_track_id.GetTrackId();
		}
	}

	return std::nullopt;
}

void RtpRtcp::ConnectSsrcToTrack(uint32_t ssrc, uint32_t track_id)
{
	{
		std::lock_guard<std::shared_mutex> lock(_ssrc_to_track_id_lock);
		if (_ssrc_to_track_id.find(ssrc) != _ssrc_to_track_id.end())
		{
			logtw("SSRC(%u) is already connected to track ID(%u), it will be replaced.", ssrc, _ssrc_to_track_id[ssrc]);
		}
		_ssrc_to_track_id[ssrc] = track_id;
	}

	logti("Connect SSRC(%u) to track ID(%u)", ssrc, track_id);
}

std::shared_ptr<MediaTrack> RtpRtcp::GetTrack(uint32_t track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	auto it = _tracks.find(track_id);
	if (it == _tracks.end())
	{
		return nullptr;
	}
	return it->second;
}

std::shared_ptr<RtpFrameJitterBuffer> RtpRtcp::GetJitterBuffer(uint32_t track_id)
{
	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	auto it = _rtp_frame_jitter_buffers.find(track_id);
	if (it == _rtp_frame_jitter_buffers.end())
	{
		return nullptr;
	}
	return it->second;
}

std::shared_ptr<RtpMinimalJitterBuffer> RtpRtcp::GetMinimalJitterBuffer(uint32_t track_id)
{
	std::shared_lock<std::shared_mutex> lock(_track_info_lock);
	auto it = _rtp_minimal_jitter_buffers.find(track_id);
	if (it == _rtp_minimal_jitter_buffers.end())
	{
		return nullptr;
	}
	return it->second;
}

std::shared_ptr<RtpReceiveStatistics> RtpRtcp::GetOrCreateReceiveStatistics(uint32_t track_id, uint32_t ssrc, uint32_t clock_rate)
{
	std::lock_guard<std::shared_mutex> lock(_receive_statistics_lock);
	auto it = _receive_statistics.find(track_id);
	// Some encoders or servers do not provide SSRC in SDP, so it is extracted from
	// the received packet. If the ssrc changes, the previous statistics are replaced.
	if (it == _receive_statistics.end() || it->second->GetMediaSSRC() != ssrc)
	{
		auto stat = std::make_shared<RtpReceiveStatistics>(ssrc, clock_rate);
		_receive_statistics[track_id] = stat;
		return stat;
	}
	return it->second;
}

std::shared_ptr<RtpReceiveStatistics> RtpRtcp::FindReceiveStatistics(uint32_t track_id) const
{
	std::shared_lock<std::shared_mutex> lock(_receive_statistics_lock);
	auto it = _receive_statistics.find(track_id);
	if (it == _receive_statistics.end())
	{
		return nullptr;
	}
	return it->second;
}

std::shared_ptr<RtcpPacket> RtpRtcp::GenerateTransportCcFeedbackIfNeeded(const std::shared_ptr<RtpPacket> &packet, uint32_t receiver_ssrc, bool is_video, bool marker)
{
	std::shared_ptr<RtcpTransportCcFeedbackGenerator> generator;
	{
		// Common path after init: shared lock for a concurrent read.
		std::shared_lock<std::shared_mutex> lock(_transport_cc_generator_lock);
		generator = _transport_cc_generator;
	}
	if (generator == nullptr)
	{
		// First packet: take the exclusive lock and create, re-checking in case
		// another thread won the race. Receiver SSRC is unknown, so reuse the
		// first track's RR ssrc (wide sequence means media ssrc may not be unique).
		std::lock_guard<std::shared_mutex> lock(_transport_cc_generator_lock);
		if (_transport_cc_generator == nullptr)
		{
			_transport_cc_generator = std::make_shared<RtcpTransportCcFeedbackGenerator>(_transport_cc_feedback_extension_id.load(), receiver_ssrc);
		}
		generator = _transport_cc_generator;
	}

	generator->AddReceivedRtpPacket(packet);

	if (_video_receiver_enabled ? (is_video && marker) : true)
	{
		return generator->GenerateTransportCcMessageIfElapsed(TRANSPORT_CC_CYCLE_MS);
	}
	return nullptr;
}

void RtpRtcp::SetLastSentRtpPacket(const std::shared_ptr<RtpPacket> &packet)
{
	std::lock_guard<std::shared_mutex> lock(_last_sent_packet_lock);
	_last_sent_rtp_packet = packet;
}

void RtpRtcp::SetLastSentRtcpPacket(const std::shared_ptr<RtcpPacket> &packet)
{
	std::lock_guard<std::shared_mutex> lock(_last_sent_packet_lock);
	_last_sent_rtcp_packet = packet;
}

// In general, since RTP_RTCP is the first node, there is no previous node. So it will not be called
bool RtpRtcp::OnDataReceivedFromPrevNode(NodeType from_node, const std::shared_ptr<ov::Data> &data)
{
	std::shared_lock<std::shared_mutex> lock(_state_lock);
	// nothing to do before node start
	if(GetNodeState() != ov::Node::NodeState::Started)
	{
		logtt("Node has not started, so the received data has been canceled.");
		return false;
	}

	if(SendDataToNextNode(from_node, data) == false)
	{
		loge("RtpRtcp","Send data failed from(%d) data_len(%zu)", static_cast<uint16_t>(from_node), data->GetLength());
		return false;
	}

	return true;
}

// Implement Node Interface
// decoded data from srtp
// no upper node( receive data process end)
bool RtpRtcp::OnDataReceivedFromNextNode(NodeType from_node, const std::shared_ptr<const ov::Data> &data)
{
	// In the case of UDP, one complete packet is received here.
	// In the case of TCP, demuxing is already performed in the lower layer 
	// such as IcePort or RTSP Interleaved channel to complete and input one packet.
	// Therefore, it is not necessary to demux the packet here.

	std::shared_lock<std::shared_mutex> lock(_state_lock);
	// nothing to do before node start
	if(GetNodeState() != ov::Node::NodeState::Started)
	{
		logtt("Node has not started, so the received data has been canceled.");
		return false;
	}

	// std::min(FIXED_HEADER_SIZE, RTCP_HEADER_SIZE)
	if(data->GetLength() < RTCP_HEADER_SIZE)
	{
		logtt("It is not an RTP or RTCP packet.");
		return false;
	}

	/* Check if this is a RTP/RTCP packet
		https://www.rfc-editor.org/rfc/rfc7983.html
					+----------------+
					|        [0..3] -+--> forward to STUN
					|                |
					|      [16..19] -+--> forward to ZRTP
					|                |
		packet -->  |      [20..63] -+--> forward to DTLS
					|                |
					|      [64..79] -+--> forward to TURN Channel
					|                |
					|    [128..191] -+--> forward to RTP/RTCP
					+----------------+
	*/
	auto first_byte = data->GetDataAs<uint8_t>()[0];
	if(first_byte >= 128 && first_byte <= 191)
	{
		// Distinguish between RTP and RTCP 
		// https://tools.ietf.org/html/rfc5761#section-4
		auto payload_type = data->GetDataAs<uint8_t>()[1];
		// RTCP
		if(payload_type >= 192 && payload_type <= 223)
		{
			return OnRtcpReceived(from_node, data);
		}
		// RTP
		else
		{
			return OnRtpReceived(from_node, data);
		}
	}
	else
	{
		logtt("It is not an RTP or RTCP packet.");
		return false;
	}

    return true;
}

// Push RTP packet to the list if it is not a padding-only packet
static void PushPacketIfNeed(uint32_t track_id, std::vector<std::shared_ptr<RtpPacket>> &rtp_packets, const std::shared_ptr<RtpPacket> &rtp_packet)
{
	if (rtp_packet == nullptr)
	{
		return;
	}

	// Drop Padding-only RTP packet
	if (rtp_packet->HasPadding() && rtp_packet->PayloadSize() == 0)
	{
		logtp("Drop padding-only RTP packet - track(%u) | %s", track_id, rtp_packet->Dump().CStr());
		return;
	}

	rtp_packets.push_back(rtp_packet);
}

void RtpRtcp::DeliverFrames(uint32_t track_id, const std::shared_ptr<RtpFrameJitterBuffer> &jitter_buffer)
{
	while (true)
	{
		auto frame = jitter_buffer->PopAvailableFrame();
		if (frame == nullptr || _observer == nullptr)
		{
			return;
		}

		std::vector<std::shared_ptr<RtpPacket>> rtp_packets;
		auto first_packet = frame->GetFirstRtpPacket();
		if (first_packet == nullptr)
		{
			// can not happen
			logtw("Could not get first rtp packet from jitter buffer - track(%u)", track_id);
			return;
		}
		PushPacketIfNeed(track_id, rtp_packets, first_packet);
		while (true)
		{
			auto next_packet = frame->GetNextRtpPacket();
			if (next_packet == nullptr)
			{
				break;
			}
			PushPacketIfNeed(track_id, rtp_packets, next_packet);
		}
		if (rtp_packets.empty())
		{
			continue;
		}
		_observer->OnRtpFrameReceived(rtp_packets);
	}
}

void RtpRtcp::TickOtherTracks(uint32_t arriving_track_id)
{
	auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	auto last_ms = _last_tick_ms.load(std::memory_order_relaxed);
	if (now_ms - last_ms < NACK_COALESCE_MS || _last_tick_ms.compare_exchange_strong(last_ms, now_ms) == false)
	{
		return;
	}

	for (const auto &[track_id, generator] : _nack_generators)
	{
		if (track_id == arriving_track_id)
		{
			continue;
		}
		auto buf_it = _rtp_frame_jitter_buffers.find(track_id);
		if (buf_it == _rtp_frame_jitter_buffers.end())
		{
			continue;
		}
		bool has_frames = buf_it->second->HasFrames();
		if (generator->HasPending())
		{
			if (has_frames == false)
			{
				generator->DropPendingOlderThan(generator->GetHoldMs());
			}
			FlushNackIfDue(track_id, generator);
		}
		if (has_frames)
		{
			DeliverFrames(track_id, buf_it->second);
		}
	}
}

bool RtpRtcp::OnRtpReceived(NodeType from_node, const std::shared_ptr<const ov::Data> &data)
{
	auto packet = std::make_shared<RtpPacket>(data);

	auto rtx_result = TryUnwrapRtx(packet);
	if (rtx_result == RtxResult::Drop)
	{
		return false;
	}
	bool arrived_through_rtx = (rtx_result == RtxResult::Unwrapped);

	std::optional<uint32_t> track_id_opt = GetTrackId(packet->Ssrc());
	if (track_id_opt.has_value() == false)
	{
		if(from_node == NodeType::Rtsp)
		{
			auto rtsp_data = std::static_pointer_cast<const RtspData>(data);
			if(rtsp_data == nullptr)
			{
				logte("Could not convert to RtspData");
				return false;
			}

			// RTSP Node uses channelID as trackID
			track_id_opt = FindTrackId(rtsp_data->GetChannelId());
			if (track_id_opt.has_value() == false)
			{
				logte("Could not find track ID for RTSP channel ID %u", rtsp_data->GetChannelId());
				return false;
			}
		}
		else
		{
			track_id_opt = FindTrackId(packet);
			if (track_id_opt.has_value() == false)
			{
				logte("Could not find track ID for SSRC %u", packet->Ssrc());
				return false;
			}
		}

		ConnectSsrcToTrack(packet->Ssrc(), track_id_opt.value());
	}

	if (from_node == NodeType::Rtsp)
	{
		// RTSP Node uses channelID as trackID
		packet->SetRtspChannel(track_id_opt.value());
	}

	auto track_id = track_id_opt.value();
	auto track = GetTrack(track_id);
	if(track == nullptr)
	{
		logte("Could not find track info for track ID %u", track_id);
		return false;
	}

	// For RTCP Receiver Report
	auto stat = GetOrCreateReceiveStatistics(track_id, packet->Ssrc(), track->GetTimeBase().GetDen());

	// The receiver report counts what arrived on the media stream itself, so the loss stays visible after repair
	if (arrived_through_rtx == false)
	{
		stat->AddReceivedRtpPacket(packet);
	}

	// From here on the packet's NACK update, insertion and delivery, and the
	// service of other tracks, run as one unit per session
	ov::LockGuard<ov::Mutex> receive_lock(_receive_lock);

	// Receive-side NACK: feed seq to per-track generator, then flush pending
	// NACKs on a short coalescing window (every NACK_COALESCE_MS). Send is
	// done on the socket thread so it shares a single writer with the
	// other RTCP outputs (RR, transport-cc) on the Node chain.
	std::shared_ptr<RtpNackGenerator> nack_generator;
	{
		auto nack_it = _nack_generators.find(track_id);
		if (nack_it != _nack_generators.end())
		{
			nack_generator = nack_it->second;
			nack_generator->OnPacketReceived(packet->SequenceNumber());
			FlushNackIfDue(track_id, nack_generator);
		}
	}
	TickOtherTracks(track_id);

	// Send ReceiverReport. RTX alone has no sequence numbers of the media stream to report on
	if (stat->HasReceivedRtpPacket() == true &&
		stat->HasElapsedSinceLastReportBlock(RECEIVER_REPORT_CYCLE_MS) &&
		stat->IsSenderReportReceived() == true)
	{
		auto report = std::make_shared<ReceiverReport>();
		report->SetRtpSsrc(packet->Ssrc());
		report->SetSenderSsrc(stat->GetReceiverSSRC());
		report->AddReportBlock(stat->GenerateReportBlock());

		auto rtcp_packet = std::make_shared<RtcpPacket>();
		if(rtcp_packet->Build(report) == true)
		{
			SetLastSentRtcpPacket(rtcp_packet);
			SendDataToNextNode(NodeType::Rtcp, rtcp_packet->GetData());
		}
	}

	// For Transport-wide CC feedback
	if (_transport_cc_feedback_enabled == true)
	{
		auto feedback = GenerateTransportCcFeedbackIfNeeded(packet, stat->GetReceiverSSRC(),
														   track->GetMediaType() == cmn::MediaType::Video, packet->Marker() == true);
		if (feedback != nullptr)
		{
			SetLastSentRtcpPacket(feedback);
			SendDataToNextNode(NodeType::Rtcp, feedback->GetData());
		}
	}

	// Frame: H264/H265/VP8 reassemble into a frame. Minimal: Opus/AAC pass per-packet.
	enum class JitterBufferKind { None, Frame, Minimal };
	JitterBufferKind jitter_buffer_kind = JitterBufferKind::None;
	switch(track->GetOriginBitstream())
	{
		case cmn::BitstreamFormat::H264_RTP_RFC_6184:
		case cmn::BitstreamFormat::H265_RTP_RFC_7798:
		case cmn::BitstreamFormat::VP8_RTP_RFC_7741:
		case cmn::BitstreamFormat::AV1_RTP_AOM:
			jitter_buffer_kind = JitterBufferKind::Frame;
			break;
		case cmn::BitstreamFormat::OPUS_RTP_RFC_7587:
		case cmn::BitstreamFormat::AAC_MPEG4_GENERIC:
			jitter_buffer_kind = JitterBufferKind::Minimal;
			break;
		default:
			break;
	}

	if(jitter_buffer_kind == JitterBufferKind::Frame)
	{
		auto jitter_buffer = GetJitterBuffer(track_id);
		if(jitter_buffer == nullptr)
		{
			// can not happen
			logte("Could not find jitter buffer for payload type %d", packet->PayloadType());
			return false;
		}

		// With nothing buffered no frame can still use a pending NACK entry
		// older than the hold, so a long pause cannot pin them (padding-only
		// traffic never reaches the buffer, which otherwise ends them).
		if (nack_generator != nullptr && jitter_buffer->IsEmpty())
		{
			nack_generator->DropPendingOlderThan(nack_generator->GetHoldMs());
		}

		// Padding-only RTP (BWE probing / keepalive) carries no codec data;
		// receive-stats / NACK gen / transport-cc above already accounted for
		// it. It skips stamping and insertion but still runs the pop below, so
		// a waiting frame expires on time while only padding arrives.
		if (packet->PayloadSize() > 0)
		{
			// Frame boundary flags must be stamped before jitter buffer insertion.
			// Unparseable payloads (bad nal_type, truncated) are dropped here so
			// downstream never sees a broken frame.
			if (RtpFrameBoundaryDetector::Apply(*packet, track->GetCodecId(), _dd_extension_id) == false)
			{
				auto pl = packet->Payload();
				auto sz = packet->PayloadSize();
				logtw("Drop unparseable packet track(%u) ssrc(%u) seq(%u) pt(%u) codec(%d) size(%zu) head[%02x %02x %02x %02x]",
					  track_id, packet->Ssrc(), packet->SequenceNumber(), packet->PayloadType(),
					  static_cast<int>(track->GetCodecId()), sz,
					  sz > 0 ? pl[0] : 0, sz > 1 ? pl[1] : 0,
					  sz > 2 ? pl[2] : 0, sz > 3 ? pl[3] : 0);
				return false;
			}

			jitter_buffer->InsertPacket(packet);
		}

		DeliverFrames(track_id, jitter_buffer);
	}
	else if (jitter_buffer_kind == JitterBufferKind::Minimal)
	{
		auto jitter_buffer = GetMinimalJitterBuffer(track_id);
		if (jitter_buffer == nullptr)
		{
			// can not happen
			logte("Could not find jitter buffer for ssrc %u", packet->Ssrc());
			return false;
		}

		jitter_buffer->InsertPacket(packet);

		auto pop_packet = jitter_buffer->PopAvailablePacket();
		if (pop_packet != nullptr)
		{
			std::vector<std::shared_ptr<RtpPacket>> rtp_packets;

			PushPacketIfNeed(track_id, rtp_packets, pop_packet);

			if (rtp_packets.empty())
			{
				return true;
			}

			_observer->OnRtpFrameReceived(rtp_packets);
		}
	}
	else
	{
		logte("Could not find jitter buffer for payload type %d", packet->PayloadType());
	}

	return true;
}

bool RtpRtcp::OnRtcpReceived(NodeType from_node, const std::shared_ptr<const ov::Data> &data)
{
	// Parse RTCP Packet
	RtcpReceiver receiver;
	if(receiver.ParseCompoundPacket(data) == false)
	{
		return false;
	}

	uint32_t rtsp_channel = 0;
	if(from_node == NodeType::Rtsp)
	{
		auto rtsp_data = std::static_pointer_cast<const RtspData>(data);
		if(rtsp_data == nullptr)
		{
			logte("Could not convert to RtspData");
			return false;
		}

		// RTSP Node uses channelID as trackID
		rtsp_channel = rtsp_data->GetChannelId();
	}

	while(receiver.HasAvailableRtcpInfo())
	{
		auto info = receiver.PopRtcpInfo();
		info->SetRtspChannel(rtsp_channel);

		if(info->GetPacketType() == RtcpPacketType::SR)
		{
			auto sr = std::dynamic_pointer_cast<SenderReport>(info);
			auto track_id = GetTrackId(sr->GetSenderSsrc());
			if (track_id.has_value())
			{
				auto stat = FindReceiveStatistics(track_id.value());
				if(stat != nullptr)
				{
					stat->AddReceivedRtcpSenderReport(sr);
				}
			}
		}
		
		if(_observer != nullptr)
		{
			_observer->OnRtcpReceived(info);
		}
	}
	
	return true;
}

std::shared_ptr<RtpPacket> RtpRtcp::GetLastSentRtpPacket()
{
	std::shared_lock<std::shared_mutex> lock(_last_sent_packet_lock);
	return _last_sent_rtp_packet;
}

std::shared_ptr<RtcpPacket> RtpRtcp::GetLastSentRtcpPacket()
{
	std::shared_lock<std::shared_mutex> lock(_last_sent_packet_lock);
	return _last_sent_rtcp_packet;
}