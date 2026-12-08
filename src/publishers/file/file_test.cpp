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

#include "file_application.h"
#include "file_publisher.h"
#include "file_session.h"
#include "file_stream.h"

namespace
{
	namespace fs = std::filesystem;

	constexpr uint32_t VIDEO_TRACK = 1;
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

	bool WaitUntil(const std::function<bool()> &condition)
	{
		const auto until = std::chrono::steady_clock::now() + DEADLINE;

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
		if (_session != nullptr)
		{
			_session->Stop();
		}

		// The directory is no longer in use once the application and the publisher are stopped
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

	// `TearDown()` waits for the task, so the task must not refer to the locals of a test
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

protected:
	fs::path _directory;
	std::shared_ptr<TestPublisher> _publisher;
	std::shared_ptr<pub::FileApplication> _application;
	std::shared_ptr<pub::FileSession> _session;

	std::deque<std::future<void>> _tasks;
};

// A recording starts with the packets that arrived before its stream was started
TEST_F(FilePublisherTest, PacketsBeforeTheStreamStartsAreRecorded)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	ASSERT_EQ(_application->RecordStart(record)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);
	ASSERT_TRUE(_application->OnStreamCreated(stream_info));

	_application->OnSendFrame(stream_info, MakeVideoPacket(0, true));
	_application->OnSendFrame(stream_info, MakeVideoPacket(1, false));

	// The worker releases a packet once it has handled it, and the FILE publisher does not keep a data packet.
	// So the packets above have been handled by now, before the stream is started.
	auto handled = std::make_shared<MediaPacket>(
		cmn::MediaType::Data, VIDEO_TRACK + 1,
		PAYLOAD, static_cast<int32_t>(sizeof(PAYLOAD)),
		0, 0, 0,
		MediaPacketFlag::NoFlag,
		cmn::BitstreamFormat::Unknown, cmn::PacketType::Unknown);
	_application->OnSendFrame(stream_info, handled);
	ASSERT_TRUE(WaitUntil([&]() {
		return handled.use_count() == 1;
	}));

	ASSERT_TRUE(_application->OnStreamPrepared(stream_info));
	ASSERT_EQ(record->GetState(), info::Record::RecordState::Recording);

	// No key frame follows, so nothing is recorded unless the recording begins with the first one
	auto last = MakeVideoPacket(3, false);
	_application->OnSendFrame(stream_info, MakeVideoPacket(2, false));
	_application->OnSendFrame(stream_info, last);

	// The earlier packets are delivered together with the first one after the start, so the stream is not deleted
	// before the last packet has gone all the way: it is released once it is written or dropped.
	ASSERT_TRUE(WaitUntil([&]() {
		return last.use_count() == 1;
	}));

	_application->OnStreamDeleted(stream_info);
	// The file and its info file are complete once the publisher has stopped
	ASSERT_TRUE(Finished(Run([this]() {
		_publisher->Stop();
	})));

	EXPECT_EQ(RecordBytes(0), 4 * sizeof(PAYLOAD));
}

// A record that already records keeps its state while its stream is still being started
TEST_F(FilePublisherTest, RecordOfAStartingStreamKeepsItsState)
{
	auto stream_info = MakeStreamInfo();
	auto record		 = MakeRecord();
	ASSERT_EQ(_application->RecordStart(record)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);
	ASSERT_TRUE(_application->OnStreamCreated(stream_info));

	// As `FileStream::Start()` does before the stream is STARTED
	auto stream = std::static_pointer_cast<pub::FileStream>(_application->GetStream(stream_info->GetId()));
	ASSERT_NE(stream, nullptr);
	_application->SessionUpdateByStream(stream, false);
	_session = std::static_pointer_cast<pub::FileSession>(stream->GetSession(record->GetSessionId()));
	ASSERT_NE(_session, nullptr);
	ASSERT_EQ(record->GetState(), info::Record::RecordState::Recording);

	// Any record request updates every record of the application
	auto other = MakeRecord();
	other->SetId("other");
	other->SetStreamName("other");
	ASSERT_EQ(_application->RecordStart(other)->GetCode(), pub::FilePublisher::FilePublisherStatusCode::Success);

	EXPECT_EQ(record->GetState(), info::Record::RecordState::Recording);

	// The stream is never started, so nothing else removes its session
	stream->RemoveSession(_session->GetId());
}
