#include "file_stream.h"

#include <regex>

#include "base/publisher/application.h"
#include "base/publisher/stream.h"
#include "file_application.h"
#include "file_private.h"

namespace pub
{
	std::shared_ptr<FileStream> FileStream::Create(const std::shared_ptr<pub::Application> application,
												   const info::Stream &info)
	{
		auto stream = std::make_shared<FileStream>(application, info);
		return stream;
	}

	FileStream::FileStream(const std::shared_ptr<pub::Application> application,
						   const info::Stream &info)
		: Stream(application, info)
	{
	}

	FileStream::~FileStream()
	{
		logtt("FileStream(%s/%s) has been terminated finally",
			  GetApplicationName(), GetName().CStr());
	}

	bool FileStream::Start()
	{
		if (GetState() != Stream::State::CREATED)
		{
			return false;
		}

		logtt("FileStream(%u) has been started", GetId());

		if (!CreateStreamWorker(2))
		{
			return false;
		}

		_stream_interval_gate.Reset();

		// The sessions must be started before the state changes: the buffered packets are sent to them as soon as it is STARTED.
		std::static_pointer_cast<FileApplication>(GetApplication())->SessionUpdateByStream(std::static_pointer_cast<FileStream>(GetSharedPtr()), false);

		return Stream::Start();
	}

	bool FileStream::Stop()
	{
		if (GetState() != Stream::State::STARTED)
		{
			return false;
		}

		auto result = Stream::Stop();
		if (result == true)
		{
			std::static_pointer_cast<FileApplication>(GetApplication())->SessionUpdateByStream(std::static_pointer_cast<FileStream>(GetSharedPtr()), true);
		}

		return result;
	}

	void FileStream::BufferMediaPacketUntilReadyToPlay(const std::shared_ptr<MediaPacket> &media_packet)
	{
		if (_initial_media_packet_buffer.Size() >= MAX_INITIAL_MEDIA_PACKET_BUFFER_SIZE)
		{
			// Drop the oldest packet, for OOM protection
			_initial_media_packet_buffer.Dequeue(0);
		}

		_initial_media_packet_buffer.Enqueue(media_packet);
	}

	bool FileStream::SendBufferedPackets()
	{
		logtt("SendBufferedPackets - BufferSize (%zu)", _initial_media_packet_buffer.Size());
		size_t stale_packet_count = 0;
		while (_initial_media_packet_buffer.IsEmpty() == false)
		{
			auto buffered_media_packet = _initial_media_packet_buffer.Dequeue();
			if (buffered_media_packet.has_value() == false)
			{
				continue;
			}

			auto media_packet = buffered_media_packet.value();

			// The stream was initialized for the current version; packets of an
			// older version would corrupt the output
			if (IsStalePacket(media_packet))
			{
				stale_packet_count++;
				continue;
			}

			auto stream_packet = std::make_any<std::shared_ptr<MediaPacket>>(media_packet);

			BroadcastPacket(stream_packet);
		}

		if (stale_packet_count > 0)
		{
			logti("%s Dropped %zu buffered packets of an older track version", GetName().CStr(), stale_packet_count);
		}

		return true;
	}

	void FileStream::SendFrame(const std::shared_ptr<MediaPacket> &media_packet)
	{
		if (GetState() == Stream::State::CREATED)
		{
			BufferMediaPacketUntilReadyToPlay(media_packet);
			return;
		}

		if (GetState() != Stream::State::STARTED)
		{
			return;
		}

		if (_initial_media_packet_buffer.IsEmpty() == false)
		{
			SendBufferedPackets();
		}

		// Periodically update sessions that still need (re)starting
		if (_stream_interval_gate.TryConsume())
		{
			std::static_pointer_cast<FileApplication>(GetApplication())->SessionUpdateByStream(std::static_pointer_cast<FileStream>(GetSharedPtr()), false);
		}

		auto stream_packet = std::make_any<std::shared_ptr<MediaPacket>>(media_packet);

		BroadcastPacket(stream_packet);
	}

	void FileStream::SendVideoFrame(const std::shared_ptr<MediaPacket> &media_packet)
	{
		SendFrame(media_packet);
	}

	void FileStream::SendAudioFrame(const std::shared_ptr<MediaPacket> &media_packet)
	{
		SendFrame(media_packet);
	}

	std::shared_ptr<FileSession> FileStream::CreateSession()
	{
		auto session = FileSession::Create(GetApplication(), GetSharedPtrAs<pub::Stream>(), this->IssueUniqueSessionId());
		if (session == nullptr)
		{
			logte("Internal Error : Cannot create session");
			return nullptr;
		}

		if (AddSession(session) == false)
		{
			logtw("Could not create session because the stream is stopping : %s", GetName().CStr());
			return nullptr;
		}

		return session;
	}

	bool FileStream::DeleteSession(uint32_t session_id)
	{
		return RemoveSession(session_id);
	}
}  // namespace pub