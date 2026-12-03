#pragma once

#include <base/info/media_track.h>
#include <base/publisher/session.h>
#include <modules/ffmpeg/writer.h>
#include <modules/managed_queue/managed_queue.h>

#include <algorithm>
#include <chrono>

#include "base/info/record.h"

namespace pub
{
	// When a recording that has failed is started again.
	// The caller passes the time, so the delays can be checked without waiting for them.
	class FileRetry
	{
	public:
		using TimePoint = std::chrono::steady_clock::time_point;

		// FileStream::SendFrame() checks the sessions every 5 seconds, so an attempt cannot come earlier than that.
		static constexpr std::chrono::seconds MIN_INTERVAL{5};
		// Every failed attempt logs errors and opens a file, so a failure that stays is tried once a minute.
		static constexpr std::chrono::seconds MAX_INTERVAL{60};

		// Called for the failure of the recording and for every attempt that fails after it
		void OnFailure(TimePoint now)
		{
			_interval	  = _failed ? std::min(_interval * 2, MAX_INTERVAL) : MIN_INTERVAL;
			_failed		  = true;
			_next_attempt = now + _interval;
		}

		bool IsDue(TimePoint now) const
		{
			return (_failed == false) || (now >= _next_attempt);
		}

		void Reset()
		{
			_failed = false;
		}

	private:
		bool _failed = false;
		TimePoint _next_attempt;
		std::chrono::seconds _interval{0};
	};

	class FileSession : public pub::Session
	{
	public:
		static std::shared_ptr<FileSession> Create(const std::shared_ptr<pub::Application> &application,
												   const std::shared_ptr<pub::Stream> &stream,
												   uint32_t ovt_session_id);

		FileSession(const info::Session &session_info,
					const std::shared_ptr<pub::Application> &application,
					const std::shared_ptr<pub::Stream> &stream);
		~FileSession() override;

		bool Start() override;
		bool Stop() override;

		bool Split();
		bool StartRecord();
		// `last` is false for a file that a split closes. Only a file closed with true can get lastSequence true.
		bool StopRecord(bool last);

		void SendOutgoingData(const std::any &packet) override;

		void SetRecord(std::shared_ptr<info::Record> &record);
		std::shared_ptr<info::Record> GetRecord();
		
		bool AddTrack(const ov::String output_format, const std::shared_ptr<const MediaTrack> &track);

		// Returns when no session is writing its queued packets any more
		static void WaitForSenderThreads();
		
	private:
		bool StopInternal();

		bool StartSenderThread();
		void SenderThread();
		void WritePacket(const std::shared_ptr<MediaPacket> &session_packet);

		ov::String GetRootPath();
		ov::String GetOutputTempFilePath(std::shared_ptr<info::Record> &record);
		ov::String GetOutputFilePath();
		ov::String GetOutputFileInfoPath();

		void SelectDefaultTrack(const std::shared_ptr<const MediaTrack> &track);
		bool IsSupportCodec(const ov::String output_format, const cmn::MediaCodecId codec_id);
		std::shared_ptr<ffmpeg::Writer> CreateWriter();
		std::shared_ptr<ffmpeg::Writer> GetWriter();
		void DestroyWriter();

	private:
		std::mutex _record_control_mutex;

		std::shared_ptr<ffmpeg::Writer> _writer;
		std::shared_mutex _writer_mutex;

		std::shared_ptr<info::Record> _record;
		std::shared_mutex _record_mutex;

		std::map<cmn::MediaType, MediaTrackId> _default_track_by_type;
		MediaTrackId _default_track;

		std::atomic<bool> _found_first_keyframe = false;

		std::atomic<bool> _is_splitting = false;

		ov::ManagedQueue<std::shared_ptr<MediaPacket>> _sender_packet_queue;
		// Never reset: a stop that arrives while Start() is running must not be lost.
		std::atomic<bool> _sender_stop_flag{false};
		static std::atomic<uint32_t> _sender_thread_count;
		// The thread of a session that has failed keeps running, so a restart does not create another.
		bool _sender_thread_started = false;

		// Set by the first StopRecord() of a file, until the file is moved or discarded
		bool _is_file_closed = false;

		FileRetry _retry;
		// Set when the session is started, until its first packet is written and ends a back-off
		std::atomic<bool> _is_recovering{false};
	};
}  // namespace pub