//==============================================================================
//
//  OvenMediaEngine
//
//  Copyright (c) 2026 OvenMediaLabs. All rights reserved.
//
//==============================================================================
#include <base/info/media_track.h>
#include <base/mediarouter/media_buffer.h>
#include <base/mediarouter/mediarouter_interface.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <any>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "file_application.h"
#include "file_export.h"
#include "file_publisher.h"
#include "file_session.h"
#include "file_stream.h"

namespace
{
	namespace fs = std::filesystem;

	constexpr uint32_t VIDEO_TRACK = 1;
	constexpr int PACKET_COUNT	   = 50;
	// Only ends a failing run
	constexpr auto DEADLINE		   = std::chrono::seconds(10);

	const uint8_t PAYLOAD[]		   = {0x00, 0x00, 0x00, 0x01, 0x65, 0x11, 0x22, 0x33};

	class TestApplicationInfo : public info::Application
	{
	public:
		using info::Application::GetInvalidApplication;
	};

	// `Publisher::Stop()` unregisters its applications from the router
	class TestRouter : public MediaRouterInterface
	{
	public:
		CommonErrorCode MirrorStream(std::shared_ptr<MediaRouterStreamTap> &stream_tap, const info::VHostAppName &vhost_app_name,
									 const ov::String &stream_name, MirrorPosition position) override
		{
			return CommonErrorCode::SUCCESS;
		}

		CommonErrorCode UnmirrorStream(const std::shared_ptr<MediaRouterStreamTap> &stream_tap) override
		{
			return CommonErrorCode::SUCCESS;
		}

		bool RegisterConnectorApp(const info::Application &application_info,
								  const std::shared_ptr<MediaRouterApplicationConnector> &application_connector) override
		{
			return true;
		}

		bool UnregisterConnectorApp(const info::Application &application_info,
									const std::shared_ptr<MediaRouterApplicationConnector> &application_connector) override
		{
			return true;
		}

		bool RegisterObserverApp(const info::Application &application_info,
								 const std::shared_ptr<MediaRouterApplicationObserver> &application_observer) override
		{
			return true;
		}

		bool UnregisterObserverApp(const info::Application &application_info,
								   const std::shared_ptr<MediaRouterApplicationObserver> &application_observer) override
		{
			return true;
		}
	};

	// `Publisher::OnCreateApplication()` needs a parsed configuration, so the application is stored directly
	class TestPublisher : public pub::FilePublisher
	{
	public:
		using pub::FilePublisher::FilePublisher;

		void AddApplication(const std::shared_ptr<pub::Application> &application)
		{
			std::lock_guard<std::shared_mutex> lock(_application_map_mutex);
			_applications[application->GetId()] = application;
		}
	};

	std::shared_ptr<MediaTrack> MakeVideoTrack()
	{
		auto track = std::make_shared<MediaTrack>();
		track->SetId(VIDEO_TRACK);
		track->SetMediaType(cmn::MediaType::Video);
		track->SetCodecId(cmn::MediaCodecId::H264);
		track->SetOriginBitstream(cmn::BitstreamFormat::H264_ANNEXB);
		track->SetTimeBase(1, 90000);
		track->SetResolution(320, 240);
		track->SetBitrateByConfig(500000);
		return track;
	}

	std::shared_ptr<MediaPacket> MakeVideoPacket(int64_t index, bool key)
	{
		return std::make_shared<MediaPacket>(
			cmn::MediaType::Video, VIDEO_TRACK,
			PAYLOAD, static_cast<int32_t>(sizeof(PAYLOAD)),
			index * 3000, index * 3000, 3000,
			key ? MediaPacketFlag::Key : MediaPacketFlag::NoFlag,
			cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
	}

	bool WaitUntil(const std::function<bool()> &condition, std::chrono::seconds timeout = DEADLINE)
	{
		const auto until = std::chrono::steady_clock::now() + timeout;

		while (condition() == false)
		{
			if (std::chrono::steady_clock::now() > until)
			{
				return false;
			}

			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}

		return true;
	}

	// The text of the first `name` element of an info file, empty when there is none
	std::string ReadElement(const fs::path &path, const std::string &name)
	{
		std::ifstream file(path);
		std::stringstream content;
		content << file.rdbuf();
		const auto text	 = content.str();

		const auto open	 = "<" + name + ">";
		const auto begin = text.find(open);
		if (begin == std::string::npos)
		{
			return "";
		}

		const auto end = text.find("</" + name + ">", begin);
		if (end == std::string::npos)
		{
			return "";
		}

		return text.substr(begin + open.size(), end - begin - open.size());
	}
}  // namespace

class FilePublisherTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		static std::atomic<uint64_t> counter{0};
		_directory	 = fs::temp_directory_path() / ("ome_file_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
		fs::create_directories(_directory);

		_publisher	 = std::make_shared<TestPublisher>(cfg::Server(), std::make_shared<TestRouter>());
		_application = pub::FileApplication::Create(_publisher, TestApplicationInfo::GetInvalidApplication());
		_publisher->AddApplication(_application);
	}

	void TearDown() override
	{
		// Nothing below may be left waiting for the export
		ReleaseExport();

		if (_session != nullptr)
		{
			_session->Stop();
		}

		// Returns once the stopped sessions have written their packets, so the directory is no longer in use
		Run([this]() {
			std::static_pointer_cast<pub::Application>(_application)->Stop();
			_publisher->Stop();
		});

		const auto until = std::chrono::steady_clock::now() + DEADLINE;
		for (auto &task : _tasks)
		{
			if (task.wait_until(until) != std::future_status::ready)
			{
				// The task uses the fixture, which cannot be destroyed under it
				std::cerr << "A task of " << ::testing::UnitTest::GetInstance()->current_test_info()->name() << " did not finish" << std::endl;
				std::abort();
			}
		}

		std::error_code error;
		fs::remove_all(_directory, error);
	}

	// Holds every writer at the point where it exports a finished file, as a slow disk would
	void StallExport()
	{
		_export_lock = std::unique_lock<std::shared_mutex>(pub::FileExport::GetInstance()->_mutex);
	}

	void ReleaseExport()
	{
		if (_export_lock.owns_lock())
		{
			_export_lock.unlock();
		}
	}

	// `TearDown()` waits for the task after it has released the export, so the task must not refer to the locals of a test
	std::future<void> &Run(std::function<void()> task)
	{
		return _tasks.emplace_back(std::async(std::launch::async, std::move(task)));
	}

	// Returns as soon as the task has finished. The deadline only ends a failing run.
	static bool Finished(std::future<void> &task)
	{
		return task.wait_for(DEADLINE) == std::future_status::ready;
	}

	fs::path File(int sequence, const char *extension) const
	{
		return _directory / ("file_" + std::to_string(sequence) + "." + extension);
	}

	// A recording writes to a temporary file until the file is complete
	std::vector<fs::path> TemporaryFiles() const
	{
		std::vector<fs::path> files;
		for (const auto &entry : fs::directory_iterator(_directory))
		{
			if (entry.path().filename().string().rfind("tmp_", 0) == 0)
			{
				files.push_back(entry.path());
			}
		}

		return files;
	}

	uint64_t RecordBytes(int sequence) const
	{
		return std::strtoull(ReadElement(File(sequence, "xml"), "recordBytes").c_str(), nullptr, 10);
	}

	std::shared_ptr<info::Stream> MakeStreamInfo()
	{
		auto stream_info = std::make_shared<info::Stream>(*_application, StreamSourceType::Ovt);
		stream_info->SetName("stream");
		stream_info->LinkInputStream(std::make_shared<info::Stream>(*_application, StreamSourceType::Ovt));
		stream_info->AddTrack(MakeVideoTrack());

		return stream_info;
	}

	// One file and one info file per sequence. The file is split at the first key frame after a millisecond.
	std::shared_ptr<info::Record> MakeRecord()
	{
		auto record = std::make_shared<info::Record>();
		record->SetId("record");
		record->SetStreamName("stream");
		record->SetEnable(true);
		record->SetFilePath((_directory / "file_${Sequence}.ts").c_str());
		record->SetFilePathSetByUser(true);
		record->SetInfoPath((_directory / "file_${Sequence}.xml").c_str());
		record->SetInfoPathSetByUser(true);
		record->SetInterval(1);

		return record;
	}

	// A session of a stream that is not started, so the test delivers the packets itself
	std::shared_ptr<pub::FileSession> CreateSession(std::shared_ptr<info::Record> record)
	{
		auto stream = pub::FileStream::Create(_application, *MakeStreamInfo());

		_session	= pub::FileSession::Create(_application, stream, 1);
		_session->SetRecord(record);

		return _session;
	}

	// The second key frame arrives after the interval and splits the file. The rest follows it.
	void Feed(const std::function<void(const std::shared_ptr<MediaPacket> &)> &send)
	{
		send(MakeVideoPacket(0, true));
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		send(MakeVideoPacket(1, false));
		send(MakeVideoPacket(2, true));

		for (int index = 3; index < PACKET_COUNT; index++)
		{
			send(MakeVideoPacket(index, false));
		}
	}

	// The split has renamed the first file and is held at its export
	bool WaitForStalledSplit()
	{
		return WaitUntil([&]() {
			return fs::exists(File(0, "ts"));
		});
	}

	// A record started by the API on a started stream, held at the export of its first file
	void StartStalledRecording(const std::shared_ptr<info::Stream> &stream_info, const std::shared_ptr<info::Record> &record)
	{
		ASSERT_TRUE(_application->OnStreamCreated(stream_info));
		ASSERT_TRUE(_application->OnStreamPrepared(stream_info));

		ASSERT_EQ(_application->RecordStart(record)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);
		ASSERT_EQ(record->GetState(), info::Record::RecordState::Recording);

		StallExport();

		Feed([&](const std::shared_ptr<MediaPacket> &packet) {
			_application->OnSendFrame(stream_info, packet);
		});
		ASSERT_TRUE(WaitForStalledSplit());
	}

protected:
	fs::path _directory;
	std::shared_ptr<TestPublisher> _publisher;
	std::shared_ptr<pub::FileApplication> _application;
	std::shared_ptr<pub::FileSession> _session;

	std::unique_lock<std::shared_mutex> _export_lock;
	std::deque<std::future<void>> _tasks;
};

// A stopped session writes the packets it was given, and neither the stop nor the delivery waits for the writer
TEST_F(FilePublisherTest, StopDoesNotWaitAndTheQueuedPacketsAreWritten)
{
	auto record	 = MakeRecord();
	auto session = CreateSession(record);
	ASSERT_TRUE(session->Start());

	StallExport();

	auto &fed = Run([this, session]() {
		Feed([&](const std::shared_ptr<MediaPacket> &packet) {
			session->SendOutgoingData(std::make_any<std::shared_ptr<MediaPacket>>(packet));
		});
	});
	ASSERT_TRUE(WaitForStalledSplit());
	EXPECT_TRUE(Finished(fed)) << "SendOutgoingData() waited for the writer";

	// `FileApplication::RecordStopInternal()` disables the record before the session is stopped
	record->SetEnable(false);
	auto &stopped = Run([session]() {
		session->Stop();
	});
	EXPECT_TRUE(Finished(stopped)) << "Stop() waited for the writer";

	ReleaseExport();
	// Returns when the session has written its packets
	auto &written = Run([this]() {
		_publisher->Stop();
	});
	ASSERT_TRUE(Finished(written));

	// Only the file that ends the recording is the last one
	EXPECT_EQ(ReadElement(File(0, "xml"), "lastSequence"), "false");
	EXPECT_EQ(ReadElement(File(1, "xml"), "lastSequence"), "true");
	EXPECT_FALSE(fs::exists(File(2, "xml")));

	EXPECT_EQ(RecordBytes(0) + RecordBytes(1), PACKET_COUNT * sizeof(PAYLOAD));
}

// Shutdown stops a recording that is still running and waits until its packets are written
TEST_F(FilePublisherTest, PublisherStopStopsARunningRecordingAndWaitsForIt)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	ASSERT_NO_FATAL_FAILURE(StartStalledRecording(stream_info, record));

	auto entering  = std::make_shared<std::promise<void>>();
	auto entered   = entering->get_future();
	auto &shutdown = Run([this, entering]() {
		entering->set_value();
		_publisher->Stop();
	});
	ASSERT_EQ(entered.wait_for(DEADLINE), std::future_status::ready);
	// The recording cannot finish while its export is held
	EXPECT_EQ(shutdown.wait_for(std::chrono::milliseconds(500)), std::future_status::timeout) << "FilePublisher::Stop() did not wait for the recording";

	ReleaseExport();
	ASSERT_TRUE(Finished(shutdown)) << "FilePublisher::Stop() did not stop the recording";

	EXPECT_TRUE(fs::exists(File(1, "ts")));
	EXPECT_TRUE(fs::exists(File(1, "xml")));
	// The record is still enabled, so it waits for its next stream
	EXPECT_EQ(record->GetState(), info::Record::RecordState::Ready);
}

// A stop is final. One that arrives before the session is started is not lost.
TEST_F(FilePublisherTest, StoppedSessionDoesNotStart)
{
	auto session = CreateSession(MakeRecord());

	session->Stop();

	EXPECT_FALSE(session->Start());
}

// A session that was stopped while it recorded does not report a start
TEST_F(FilePublisherTest, StoppedSessionThatRecordedDoesNotStart)
{
	auto session = CreateSession(MakeRecord());
	ASSERT_TRUE(session->Start());

	session->Stop();

	EXPECT_FALSE(session->Start());
}

// A record started by the API is used again when its stream returns, after its previous session has finished
TEST_F(FilePublisherTest, RecordWaitsForItsPreviousSession)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	ASSERT_NO_FATAL_FAILURE(StartStalledRecording(stream_info, record));

	auto &deleted = Run([this, stream_info]() {
		_application->OnStreamDeleted(stream_info);
	});
	ASSERT_TRUE(Finished(deleted)) << "OnStreamDeleted() waited for the writer";

	// The stream returns under the same name while the session of the first one is still writing
	auto next_info = MakeStreamInfo();
	ASSERT_TRUE(_application->OnStreamCreated(next_info));
	ASSERT_TRUE(_application->OnStreamPrepared(next_info));

	auto next_stream = std::static_pointer_cast<pub::FileStream>(_application->GetStream(next_info->GetId()));
	ASSERT_NE(next_stream, nullptr);

	_application->SessionUpdateByStream(next_stream, false);
	EXPECT_EQ(next_stream->GetSessionCount(), 0u);

	ReleaseExport();
	EXPECT_TRUE(WaitUntil([&]() {
		_application->SessionUpdateByStream(next_stream, false);
		return next_stream->GetSessionCount() == 1;
	}));

	// The first session has closed its two files, so the next one continues after them
	EXPECT_TRUE(fs::exists(File(1, "xml")));
	EXPECT_EQ(record->GetSequence(), 2u);
}

// A recording that failed is started again in its session, after a delay, and continues the same recording
TEST_F(FilePublisherTest, RecordingStartsAgainAfterAWriteError)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	ASSERT_EQ(_application->RecordStart(record)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);
	ASSERT_TRUE(_application->OnStreamCreated(stream_info));
	ASSERT_TRUE(_application->OnStreamPrepared(stream_info));

	const std::string transaction_id = record->GetTransactionId().CStr();
	auto stream						 = std::static_pointer_cast<pub::FileStream>(_application->GetStream(stream_info->GetId()));
	ASSERT_NE(stream, nullptr);

	auto broken_files = TemporaryFiles();
	ASSERT_EQ(broken_files.size(), 1u);
	const auto before_failure = std::chrono::steady_clock::now();

	// The writer cannot convert a packet without data, which fails the recording.
	// The worker releases the packet once it has gone all the way.
	auto broken = std::make_shared<MediaPacket>(
		cmn::MediaType::Video, VIDEO_TRACK,
		nullptr,
		3000, 3000, 3000,
		MediaPacketFlag::NoFlag,
		cmn::BitstreamFormat::H264_ANNEXB, cmn::PacketType::NALU);
	_application->OnSendFrame(stream_info, MakeVideoPacket(0, true));
	_application->OnSendFrame(stream_info, broken);
	ASSERT_TRUE(WaitUntil([&]() {
		return broken.use_count() == 1;
	}));

	// The session opens another file by itself. The attempt is due after five seconds, so this wait has a bound of its own.
	ASSERT_TRUE(WaitUntil(
		[&]() {
			_application->SessionUpdateByStream(stream, false);
			auto files = TemporaryFiles();
			return (files.size() == 1) && (files[0] != broken_files[0]);
		},
		std::chrono::seconds(30)));
	// It did not do so before the attempt was due, and the broken file is deleted
	EXPECT_GE(std::chrono::steady_clock::now() - before_failure, pub::FileRetry::MIN_INTERVAL);
	EXPECT_FALSE(fs::exists(broken_files[0]));

	auto last = MakeVideoPacket(11, false);
	_application->OnSendFrame(stream_info, MakeVideoPacket(10, true));
	_application->OnSendFrame(stream_info, last);
	ASSERT_TRUE(WaitUntil([&]() {
		return last.use_count() == 1;
	}));

	_application->OnStreamDeleted(stream_info);
	ASSERT_TRUE(Finished(Run([this]() {
		_publisher->Stop();
	})));

	// The broken file has no entry, so the same recording continues with its sequence
	EXPECT_EQ(ReadElement(File(0, "xml"), "transactionId"), transaction_id);
	EXPECT_EQ(RecordBytes(0), 2 * sizeof(PAYLOAD));
	EXPECT_FALSE(fs::exists(File(1, "xml")));
}

// A complete file that could not be moved is moved by the next attempt, with the finish time of its first one
TEST_F(FilePublisherTest, FileMovedByALaterAttemptKeepsItsFinishTime)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	record->SetInfoPath((_directory / "info" / "file_${Sequence}.xml").c_str());
	// The directory of the info file cannot be created while a file has its name
	std::ofstream(_directory / "info").put('x');

	ASSERT_EQ(_application->RecordStart(record)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);
	ASSERT_TRUE(_application->OnStreamCreated(stream_info));
	ASSERT_TRUE(_application->OnStreamPrepared(stream_info));

	auto stream = std::static_pointer_cast<pub::FileStream>(_application->GetStream(stream_info->GetId()));
	ASSERT_NE(stream, nullptr);

	// The split closes the first file and cannot move it
	_application->OnSendFrame(stream_info, MakeVideoPacket(0, true));
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	_application->OnSendFrame(stream_info, MakeVideoPacket(1, false));
	auto splitting = MakeVideoPacket(2, true);
	_application->OnSendFrame(stream_info, splitting);
	ASSERT_TRUE(WaitUntil([&]() {
		return splitting.use_count() == 1;
	}));
	const auto failed = std::chrono::system_clock::now();

	fs::remove(_directory / "info");
	const auto info_file = _directory / "info" / "file_0.xml";
	ASSERT_TRUE(WaitUntil(
		[&]() {
			_application->SessionUpdateByStream(stream, false);
			return fs::exists(info_file);
		},
		std::chrono::seconds(30)));

	EXPECT_TRUE(fs::exists(File(0, "ts")));
	EXPECT_LE(ov::Converter::FromISO8601(ReadElement(info_file, "finishTime").c_str()), failed);
}

// The first attempt follows the failure after five seconds, each further one after twice the delay, up to a minute
TEST(FileRetryTest, DelayDoublesUpToAMinute)
{
	pub::FileRetry retry;
	pub::FileRetry::TimePoint now{};

	EXPECT_TRUE(retry.IsDue(now));

	for (int delay : {5, 10, 20, 40, 60, 60})
	{
		retry.OnFailure(now);

		EXPECT_FALSE(retry.IsDue(now + std::chrono::seconds(delay) - std::chrono::milliseconds(1))) << delay;
		now += std::chrono::seconds(delay);
		EXPECT_TRUE(retry.IsDue(now)) << delay;
	}
}

// A recording that works again starts with the short delay at its next failure
TEST(FileRetryTest, ResetStartsOver)
{
	pub::FileRetry retry;
	pub::FileRetry::TimePoint now{};

	retry.OnFailure(now);
	retry.OnFailure(now);
	retry.Reset();
	EXPECT_TRUE(retry.IsDue(now));

	retry.OnFailure(now);
	EXPECT_FALSE(retry.IsDue(now + std::chrono::seconds(4)));
	EXPECT_TRUE(retry.IsDue(now + std::chrono::seconds(5)));
}
