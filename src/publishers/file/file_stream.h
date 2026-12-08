#pragma once

#include <base/common_types.h>
#include <base/ovlibrary/interval_gate.h>
#include <base/publisher/stream.h>
#include <modules/ovt_packetizer/ovt_packetizer.h>

#include "file_session.h"
#include "monitoring/monitoring.h"

#define MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE 10000

namespace pub
{
	class FileStream final : public pub::Stream
	{
	public:
		static std::shared_ptr<FileStream> Create(const std::shared_ptr<pub::Application> application,
												  const info::Stream &info);

		explicit FileStream(const std::shared_ptr<pub::Application> application,
							const info::Stream &info);
		~FileStream() final;

		void SendFrame(const std::shared_ptr<MediaPacket> &media_packet);
		void SendVideoFrame(const std::shared_ptr<MediaPacket> &media_packet) override;
		void SendAudioFrame(const std::shared_ptr<MediaPacket> &media_packet) override;
		void SendDataFrame(const std::shared_ptr<MediaPacket> &media_packet) override {}  // Not supported

		std::shared_ptr<FileSession> CreateSession();
		bool DeleteSession(uint32_t session_id);

	private:
		bool Start() override;
		bool Stop() override;

		void BufferMediaPacketUntilReadyToPlay(const std::shared_ptr<MediaPacket> &media_packet);
		bool SendBufferedPackets();

		ov::Queue<std::shared_ptr<MediaPacket>> _initial_media_packet_buffer;

		// Rate-limits the periodic session-retry in SendFrame() to one thread per interval.
		ov::IntervalGate _stream_interval_gate{5000};
		std::shared_ptr<mon::StreamMetrics> _stream_metrics;
	};
}  // namespace pub