/**
 * @file
 * @brief Unit tests for openshot::FFmpegReader
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <sstream>
#include <memory>
#include <set>
#include <algorithm>
#include <array>
#include <functional>
#include <vector>
#include <cstdio>
#include <cstdlib>
// Windows CRT equivalents for these tests (all calls overwrite).
#ifdef _WIN32
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
#endif
#include <ctime>
#include <chrono>
#include <future>
#include <thread>

#include "openshot_catch.h"

#define private public
#include "FFmpegReader.h"
#undef private
#include "Exceptions.h"
#include "MemoryBudget.h"
#include "FrameMapper.h"
#include "Frame.h"
#include "Timeline.h"
#include "Json.h"

using namespace openshot;

namespace {

#if defined(__linux__) && USE_HW_ACCEL
bool VaapiDeviceAvailableForTest()
{
	// These tests select HW_DE_DEVICE_SET=0. A render node can exist on an
	// NVIDIA machine (or be inaccessible) without providing a usable VAAPI
	// device. Probe with the same FFmpeg library and adapter as the reader.
	AVBufferRef* device = nullptr;
	const int result = av_hwdevice_ctx_create(
		&device, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", nullptr, 0);
	av_buffer_unref(&device);
	if (result < 0) {
		char error[AV_ERROR_MAX_STRING_SIZE] = {};
		av_strerror(result, error, sizeof(error));
		WARN("Skipping VAAPI test: cannot initialize /dev/dri/renderD128: " << error);
		return false;
	}
	return true;
}
#endif

double SampleAverageLuma(const std::shared_ptr<Frame>& frame, int sample_grid = 4) {
	const int width = frame->GetWidth();
	const int height = frame->GetHeight();
	if (width <= 0 || height <= 0) {
		return 0.0;
	}

	int64_t luma_sum = 0;
	int64_t sample_count = 0;
	for (int y = 0; y < sample_grid; ++y) {
		const int row = std::min(height - 1, (y * height) / sample_grid);
		const unsigned char* pixels = frame->GetPixels(row);
		for (int x = 0; x < sample_grid; ++x) {
			const int col = std::min(width - 1, (x * width) / sample_grid);
			const int pixel_index = col * 4;
			luma_sum += (pixels[pixel_index] + pixels[pixel_index + 1] + pixels[pixel_index + 2]) / 3;
			++sample_count;
		}
	}

	return sample_count > 0
		? static_cast<double>(luma_sum) / static_cast<double>(sample_count)
		: 0.0;
}

struct HardwareDecoderSettingsGuard {
	int decoder = 0;
	int device = 0;

	HardwareDecoderSettingsGuard()
		: decoder(Settings::Instance()->HARDWARE_DECODER),
		  device(Settings::Instance()->HW_DE_DEVICE_SET) {}

	~HardwareDecoderSettingsGuard() {
		Settings::Instance()->HARDWARE_DECODER = decoder;
		Settings::Instance()->HW_DE_DEVICE_SET = device;
	}
};

#ifdef OPENSHOT_ENABLE_GPU_FRAME
struct RenderBackendGuard {
	std::string previous;
	bool had_previous = false;

	explicit RenderBackendGuard(const char* backend) {
		if (const char* value = std::getenv("OPENSHOT_RENDER_BACKEND")) {
			previous = value;
			had_previous = true;
		}
		setenv("OPENSHOT_RENDER_BACKEND", backend, 1);
	}

	~RenderBackendGuard() {
		if (had_previous)
			setenv("OPENSHOT_RENDER_BACKEND", previous.c_str(), 1);
		else
			unsetenv("OPENSHOT_RENDER_BACKEND");
	}
};
#endif

struct TemporaryFileGuard {
	std::string path;

	explicit TemporaryFileGuard(std::string temp_path)
		: path(std::move(temp_path)) {}

	~TemporaryFileGuard() {
		if (!path.empty()) {
			std::remove(path.c_str());
		}
	}
};

}

TEST_CASE("Small software previews survive seeking and repeated reader cleanup", "[ffmpegreader][reader-cleanup]")
{
    HardwareDecoderSettingsGuard settings;
    Settings::Instance()->HARDWARE_DECODER = 0;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
    RenderBackendGuard backend("cpu");
#endif
    const auto filename = GENERATE("color-chart-pq.mp4", "color-chart-hlg.mp4", "sintel_trailer-720p.mp4");
    FFmpegReader reader(std::string(TEST_MEDIA_PATH) + filename);
    reader.SetMaxDecodeSize(193, 109);
    for (int cycle = 0; cycle < 3; ++cycle) {
        reader.Open();
        std::shared_ptr<Frame> retained;
        for (int n : {1, 4, 2, 7, 1}) {
            retained = reader.GetFrame(n);
            REQUIRE(retained->GetImage());
            CHECK_FALSE(retained->GetImage()->isNull());
            CHECK(retained->GetImage()->width() <= 196);
            CHECK(retained->GetImage()->height() <= 112);
        }
        const auto color = retained->GetImage()->pixelColor(0, 0);
        reader.Close();
        reader.Close();
        CHECK(retained->GetImage()->pixelColor(0, 0) == color);
    }
}

TEST_CASE("Queued reader lifecycle calls recheck state after locking",
          "[libopenshot][ffmpegreader][lifecycle]")
{
	class LockedReader : public FFmpegReader {
	public:
		using FFmpegReader::FFmpegReader;
		using ReaderBase::getFrameMutex;
	};
	LockedReader reader(std::string(TEST_MEDIA_PATH) + "sintel_trailer-720p.mp4");
	const bool initially_open = GENERATE(false, true);
	const bool closing = GENERATE(false, true);
	CAPTURE(initially_open, closing);
	if (initially_open) reader.Open();

	// Hold the lifecycle lock while starting the worker. Exercise
	// Open/Open, Close/Close, and both mixed call orders.
	std::unique_lock<std::recursive_mutex> lock(reader.getFrameMutex);
	std::promise<void> started, finished;
	auto done = finished.get_future();
	std::exception_ptr error;
	std::thread pending([&] {
		started.set_value();
		try {
			if (closing) reader.Close(); else reader.Open();
		} catch (...) { error = std::current_exception(); }
		finished.set_value();
	});
	started.get_future().wait();
	// Give the worker time to reach the held mutex. This exercises contention,
	// but cannot guarantee scheduling on every platform.
	const bool waited = done.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
	std::exception_ptr foreground_error;
	try {
		if (initially_open) reader.Close(); else reader.Open();
	} catch (...) { foreground_error = std::current_exception(); }
	AVFormatContext* context = reader.pFormatCtx;
	lock.unlock();
	pending.join();

	REQUIRE(waited);
	REQUIRE(foreground_error == nullptr);
	REQUIRE(error == nullptr);
	CHECK(reader.IsOpen() == !closing);
	// A queued Open must reuse the existing context, not leak it and reopen.
	if (closing == initially_open) CHECK(reader.pFormatCtx == context);
	CHECK_NOTHROW(reader.Close());
	CHECK_NOTHROW(reader.Close());
	reader.Open();
	CHECK(reader.GetFrame(1)->GetWidth() > 0);
	CHECK(reader.GetFrame(30)->GetWidth() > 0);
	CHECK(reader.GetFrame(1)->GetWidth() > 0);
	reader.Close();
}

TEST_CASE( "Invalid_Path", "[libopenshot][ffmpegreader]" )
{
	// Check invalid path and error details
	const std::string invalid_path = "/tmp/__openshot_missing_test_file__.mp4";
	try {
		FFmpegReader r(invalid_path);
		FAIL("Expected InvalidFile for missing media path");
	} catch (const InvalidFile& e) {
		const std::string message = e.what();
		CHECK(message.find("FFmpegReader could not open media file.") != std::string::npos);
		CHECK(message.find(invalid_path) != std::string::npos);
	}
}

TEST_CASE( "GetFrame_Before_Opening", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "piano.wav";
	FFmpegReader r(path.str());

	// Check invalid path
	CHECK_THROWS_AS(r.GetFrame(1), ReaderClosed);
}

TEST_CASE( "Check_Audio_File", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "piano.wav";
	FFmpegReader r(path.str());
	r.Open();

	// Get frame 1
	std::shared_ptr<Frame> f = r.GetFrame(1);

	// Get the number of channels and samples
	float *samples = f->GetAudioSamples(0);

	// Check audio properties
	CHECK(f->GetAudioChannelsCount() == 2);
	CHECK(f->GetAudioSamplesCount() == 266);

	// Check actual sample values (to be sure the waveform is correct)
	CHECK(samples[0] == Approx(0.0f).margin(0.00001));
	CHECK(samples[50] == Approx(0.0f).margin(0.00001));
	CHECK(samples[100] == Approx(0.0f).margin(0.00001));
	CHECK(samples[200] == Approx(0.0f).margin(0.00001));
	CHECK(samples[230] == Approx(0.16406f).margin(0.00001));
	CHECK(samples[265] == Approx(-0.06250f).margin(0.00001));

	// Close reader
	r.Close();
}

TEST_CASE( "Audio_Only_SetJson_Preserves_Stored_Dimensions", "[libopenshot][ffmpegreader][json]" )
{
	std::stringstream path;
	path << TEST_MEDIA_PATH << "piano.wav";

	FFmpegReader r(path.str());
	std::stringstream json;
	json << "{\"type\":\"FFmpegReader\","
		<< "\"path\":\"" << path.str() << "\","
		<< "\"has_audio\":true,"
		<< "\"has_video\":false,"
		<< "\"width\":1280,"
		<< "\"height\":720,"
		<< "\"fps\":{\"num\":30,\"den\":1},"
		<< "\"sample_rate\":44100,"
		<< "\"channels\":2,"
		<< "\"channel_layout\":3,"
		<< "\"duration\":1.0}";

	r.SetJson(json.str());
	r.Open();

	CHECK(r.info.has_audio);
	CHECK_FALSE(r.info.has_video);
	CHECK(r.info.width == 1280);
	CHECK(r.info.height == 720);
	CHECK(r.GetFrame(1)->GetWidth() == 1280);
	CHECK(r.GetFrame(1)->GetHeight() == 720);
}

TEST_CASE( "Check_Video_File", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "test.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Get frame 1
	std::shared_ptr<Frame> f = r.GetFrame(1);

	// Get the image data
	const unsigned char* pixels = f->GetPixels(10);
	int pixel_index = 112 * 4; // pixel 112 (4 bytes per pixel)

	// Check image properties on scanline 10, pixel 112
	CHECK((int)pixels[pixel_index] == Approx(21).margin(5));
	CHECK((int)pixels[pixel_index + 1] == Approx(191).margin(5));
	CHECK((int)pixels[pixel_index + 2] == Approx(0).margin(5));
	CHECK((int)pixels[pixel_index + 3] == Approx(255).margin(5));

	// Check pixel function
	CHECK(f->CheckPixel(10, 112, 21, 191, 0, 255, 5) == true);
	CHECK_FALSE(f->CheckPixel(10, 112, 0, 0, 0, 0, 5));

	// Get frame 1
	f = r.GetFrame(2);

	// Get the next frame
	pixels = f->GetPixels(10);
	pixel_index = 112 * 4; // pixel 112 (4 bytes per pixel)

	// Check image properties on scanline 10, pixel 112
	CHECK((int)pixels[pixel_index] == Approx(0).margin(5));
	CHECK((int)pixels[pixel_index + 1] == Approx(96).margin(5));
	CHECK((int)pixels[pixel_index + 2] == Approx(188).margin(5));
	CHECK((int)pixels[pixel_index + 3] == Approx(255).margin(5));

	// Check pixel function
	CHECK(f->CheckPixel(10, 112, 0, 96, 188, 255, 5) == true);
	CHECK_FALSE(f->CheckPixel(10, 112, 0, 0, 0, 0, 5));

	// Close reader
	r.Close();
}

TEST_CASE( "Max_Decode_Size_FFmpegReader", "[libopenshot][ffmpegreader]" )
{
	std::stringstream path;
	path << TEST_MEDIA_PATH << "test.mp4";

	FFmpegReader r(path.str());
	r.SetMaxDecodeSize(64, 64);
	r.Open();

	std::shared_ptr<Frame> f = r.GetFrame(1);
	REQUIRE(f != nullptr);
	CHECK(f->GetWidth() <= 64);
	CHECK(f->GetHeight() <= 64);
	CHECK(f->GetWidth() < r.info.width);
	CHECK(f->GetHeight() < r.info.height);

	r.Close();
}

TEST_CASE("Reduced decoded frames have aligned rows", "[libopenshot][ffmpegreader][preview-size]")
{
	for (const QSize bounds : {QSize(638, 359), QSize(640, 352), QSize(1280, 359),
		QSize(638, 720), QSize(1, 1)}) {
		CAPTURE(bounds.width(), bounds.height());
		FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "sintel_trailer-720p.mp4");
		reader.SetMaxDecodeSize(bounds.width(), bounds.height());
		reader.Open();
		auto frame = reader.GetFrame(1);
		REQUIRE(frame != nullptr);
		CHECK(frame->GetWidth() % 4 == 0);
		CHECK(frame->GetHeight() % 4 == 0);
		CHECK(frame->GetWidth() >= 4);
		CHECK(frame->GetHeight() >= 4);
		CHECK(frame->GetWidth() <= std::max(4, bounds.width()));
		CHECK(frame->GetHeight() <= std::max(4, bounds.height()));
		CHECK(frame->GetImage()->bytesPerLine() % 16 == 0);
		CHECK(reinterpret_cast<uintptr_t>(frame->GetPixels()) % 16 == 0);
		reader.Close();
	}
}

TEST_CASE("Clip fitting cannot undo preview alignment", "[libopenshot][ffmpegreader][preview-size]")
{
	FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "sintel_trailer-720p.mp4");
	reader.Open();
	Clip clip(&reader);
	// A 16:9 source in a portrait preview is fitted again by the reader.
	Timeline timeline(1080, 1920, Fraction(30, 1), 44100, 2, LAYOUT_STEREO);
	timeline.SetMaxSize(333, 591);
	timeline.AddClip(&clip);
	clip.scale_x = Keyframe(1.13);
	clip.scale_y = Keyframe(1.07);
	clip.Open();
	auto frame = reader.GetFrame(1);
	CHECK(frame->GetWidth() < reader.info.width);
	CHECK(frame->GetWidth() % 4 == 0);
	CHECK(frame->GetHeight() % 4 == 0);
	CHECK(frame->GetImage()->bytesPerLine() % 16 == 0);
	clip.Close();
	timeline.Close();
}

TEST_CASE("Quarter-turn previews retain aligned rows", "[libopenshot][ffmpegreader][preview-size]")
{
	FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "sintel_trailer-720p.mp4");
	reader.SetMaxDecodeSize(359, 638);
	reader.ApplyOrientationMetadata(true);
	reader.Open();
	// Model the display orientation discovered from container metadata.
	reader.source_rotation = 90;
	std::swap(reader.info.width, reader.info.height);
	auto frame = reader.GetFrame(1);
	CHECK(frame->GetWidth() <= 359);
	CHECK(frame->GetHeight() <= 638);
	CHECK(frame->GetHeight() > frame->GetWidth());
	CHECK(frame->GetWidth() % 4 == 0);
	CHECK(frame->GetHeight() % 4 == 0);
	CHECK(frame->GetImage()->bytesPerLine() % 16 == 0);
	reader.Close();
}

TEST_CASE( "Seek", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Get frame
	std::shared_ptr<Frame> f = r.GetFrame(1);
	CHECK(f->number == 1);

	// Get frame
	f = r.GetFrame(300);
	CHECK(f->number == 300);

	// Get frame
	f = r.GetFrame(301);
	CHECK(f->number == 301);

	// Get frame
	f = r.GetFrame(315);
	CHECK(f->number == 315);

	// Get frame
	f = r.GetFrame(275);
	CHECK(f->number == 275);

	// Get frame
	f = r.GetFrame(270);
	CHECK(f->number == 270);

	// Get frame
	f = r.GetFrame(500);
	CHECK(f->number == 500);

	// Get frame
	f = r.GetFrame(100);
	CHECK(f->number == 100);

	// Get frame
	f = r.GetFrame(600);
	CHECK(f->number == 600);

	// Get frame
	f = r.GetFrame(1);
	CHECK(f->number == 1);

	// Get frame
	f = r.GetFrame(700);
	CHECK(f->number == 700);

	// Close reader
	r.Close();

}

TEST_CASE( "Frame_Rate", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Verify detected frame rate
	openshot::Fraction rate = r.info.fps;
	CHECK(rate.num == 24);
	CHECK(rate.den == 1);

	r.Close();
}

TEST_CASE( "Duration_And_Length", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Duration and frame count should match (length derived from default Video_Preferred duration strategy)
	CHECK(r.info.video_length == 1253);
	CHECK(r.info.duration == Approx(52.208333f).margin(0.0005f));

	r.Close();
}

TEST_CASE( "Duration_Strategy_Video_Preferred", "[libopenshot][ffmpegreader]" )
{
	// Create a reader preferring video duration (then falling back to audio/format)
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	// Video stream duration should win, but still fall back to others if missing
	CHECK(r.info.video_length == 1253);
	CHECK(r.info.duration == Approx(52.208333).margin(0.0005f));

	r.Close();

	// Audio-only file should fallback to its audio duration
	std::stringstream audio_path;
	audio_path << TEST_MEDIA_PATH << "piano.wav";
	FFmpegReader audio_reader(audio_path.str(), DurationStrategy::VideoPreferred);
	audio_reader.Open();

	CHECK(audio_reader.info.video_length == 132);
	CHECK(audio_reader.info.duration == Approx(4.4f).margin(0.001f));

	audio_reader.Close();
}

TEST_CASE( "Duration_Strategy_Longest_Stream", "[libopenshot][ffmpegreader]" )
{
	// Create a reader preferring the longest duration among streams/format
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str(), DurationStrategy::LongestStream);
	r.Open();

	CHECK(r.info.video_length == 1253);
	CHECK(r.info.duration == Approx(52.208333).margin(0.0005f));

	r.Close();

	// Audio-only file should resolve to the audio duration
	std::stringstream audio_path;
	audio_path << TEST_MEDIA_PATH << "piano.wav";
	FFmpegReader audio_reader(audio_path.str(), DurationStrategy::LongestStream);
	audio_reader.Open();

	CHECK(audio_reader.info.video_length == 132);
	CHECK(audio_reader.info.duration == Approx(4.4f).margin(0.001f));

	audio_reader.Close();
}


TEST_CASE( "Duration_Strategy_Audio_Preferred", "[libopenshot][ffmpegreader]" )
{
	// Create a reader preferring audio duration (then falling back to audio/format)
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str(), DurationStrategy::AudioPreferred);
	r.Open();

	// Audio stream duration should win, but still fall back to others if missing
	CHECK(r.info.video_length == 1247);
	CHECK(r.info.duration == Approx(51.958333).margin(0.0005f));

	r.Close();

	// Audio-only file should still resolve to the audio duration
	std::stringstream audio_path;
	audio_path << TEST_MEDIA_PATH << "piano.wav";
	FFmpegReader audio_reader(audio_path.str(), DurationStrategy::AudioPreferred);
	audio_reader.Open();

	CHECK(audio_reader.info.video_length == 132);
	CHECK(audio_reader.info.duration == Approx(4.4f).margin(0.001f));

	audio_reader.Close();
}

TEST_CASE( "GIF_TimeBase", "[libopenshot][ffmpegreader]" )
{
        // Create a reader
        std::stringstream path;
        path << TEST_MEDIA_PATH << "animation.gif";
        FFmpegReader r(path.str());
        r.Open();

        // Verify basic info
        CHECK(r.info.fps.num == 5);
        CHECK(r.info.fps.den == 1);
        CHECK(r.info.video_length == 20);
        CHECK(r.info.duration == Approx(4.0f).margin(0.01));

        auto frame_color = [](std::shared_ptr<Frame> f) {
                const unsigned char* row = f->GetPixels(25);
                return row[25 * 4];
        };
        auto expected_color = [](int frame) {
                return (frame - 1) * 10;
        };

        for (int i = 1; i <= r.info.video_length; ++i) {
                CHECK(frame_color(r.GetFrame(i)) == expected_color(i));
        }

        r.Close();
}

TEST_CASE("Close discards buffered decoder output", "[libopenshot][ffmpegreader]")
{
	FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "sintel_trailer-720p.mp4");
	reader.Open();
	reader.GetFrame(1);
	const auto decoded = reader.packet_status.packets_decoded();
	REQUIRE(reader.packet_status.packets_read() > decoded);
	CHECK_NOTHROW(reader.Close());
	CHECK(reader.packet_status.packets_decoded() == decoded);
	CHECK(reader.pFormatCtx == nullptr);
	CHECK(reader.pCodecCtx == nullptr);
	CHECK(reader.aCodecCtx == nullptr);
	CHECK_NOTHROW(reader.Close());
	reader.Open();
	CHECK(reader.GetFrame(1)->number == 1);
	reader.Close();
}

TEST_CASE( "Multiple_Open_and_Close", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Get frame that requires a seek
	std::shared_ptr<Frame> f = r.GetFrame(1200);
	CHECK(f->number == 1200);

	// Close and Re-open the reader
	r.Close();
	r.Open();

	// Get frame
	f = r.GetFrame(1);
	CHECK(f->number == 1);
	f = r.GetFrame(250);
	CHECK(f->number == 250);

	// Close and Re-open the reader
	r.Close();
	r.Open();

	// Get frame
	f = r.GetFrame(750);
	CHECK(f->number == 750);
	f = r.GetFrame(1000);
	CHECK(f->number == 1000);

	// Close reader
	r.Close();
}

// The raw-stream*.hevc examples are 60 gray frames, 160x120, with no container:
// no duration, no timestamps and no seek index. Frame N has luma 16 + 3 * (N - 1),
// so each frame is a little brighter than the one before it.
static int raw_stream_gray(std::shared_ptr<Frame> f) {
	return f->GetPixels(60)[80 * 4];
}

static Approx raw_stream_expected_gray(int frame) {
	return Approx((frame - 1) * 3 * 255.0 / 219.0).margin(1.5);
}

TEST_CASE( "Raw_HEVC_Stream_Reports_Length_And_Frame_Rate", "[libopenshot][ffmpegreader]" )
{
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream.hevc");
	r.Open();

	// A stream with no duration is not a one hour still image
	CHECK(r.info.has_video);
	CHECK_FALSE(r.info.has_audio);
	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.fps.num == 20);
	CHECK(r.info.fps.den == 1);
	CHECK(r.info.duration == Approx(3.0f).margin(0.001));
	CHECK(r.GetIsDurationKnown());

	r.Close();
}

TEST_CASE( "Raw_HEVC_Stream_Returns_Each_Frame", "[libopenshot][ffmpegreader]" )
{
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream.hevc");
	r.Open();

	// Every frame number is its own picture, in order
	for (int i = 1; i <= r.info.video_length; ++i) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}
	CHECK(raw_stream_gray(r.GetFrame(1)) != raw_stream_gray(r.GetFrame(2)));

	r.Close();
}

TEST_CASE( "Raw_HEVC_Stream_Seeks_Forwards_And_Backwards", "[libopenshot][ffmpegreader]" )
{
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream.hevc");
	r.Open();

	// Jumps in both directions, landing on, just before and just after keyframes
	// (every 10th frame), and on the first and last frames
	for (int i : {1, 55, 2, 60, 41, 40, 39, 33, 1, 51, 50, 12, 60, 59}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Raw_HEVC_Stream_With_B_Frames_Seeks_To_Exact_Frames", "[libopenshot][ffmpegreader]" )
{
	// Same pictures at 30 fps, encoded with B-frames and open GOPs: packets are
	// not in display order, and some frames are decoded after a keyframe but shown before it
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream-bframes.hevc");
	r.Open();

	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.fps.num == 30);
	CHECK(r.info.fps.den == 1);
	CHECK(r.info.duration == Approx(2.0f).margin(0.001));

	for (int i : {1, 2, 3, 56, 60, 40, 41, 42, 39, 33, 4, 50, 51, 52, 49, 60, 1}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}

	// Reading straight through after the seeks still gives every frame
	for (int i = 1; i <= r.info.video_length; ++i) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Raw_H264_Stream_With_B_Frames_Returns_Exact_Frames", "[libopenshot][ffmpegreader]" )
{
	// The same 60 gray frames as raw-stream.hevc, as H.264 at 25 fps with B-frames and open GOPs
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream.h264");
	r.Open();

	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.fps.num == 25);
	CHECK(r.info.fps.den == 1);
	CHECK(r.info.duration == Approx(2.4f).margin(0.001));

	for (int i : {1, 2, 56, 60, 40, 41, 42, 39, 33, 4, 50, 51, 52, 49, 60, 1}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}
	for (int i = 1; i <= r.info.video_length; ++i) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Raw_H264_Stream_Starting_Mid_GOP_Counts_From_First_Keyframe", "[libopenshot][ffmpegreader]" )
{
	// A 60 frame stream with a keyframe every 10 frames, cut so that it starts 4
	// frames in. The 6 packets before the first keyframe cannot be decoded, so the
	// video is the 50 frames from that keyframe on (pictures 11 to 60 of the original).
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream-cut.h264");
	r.Open();

	CHECK(r.info.video_length == 50);
	CHECK(r.info.duration == Approx(2.0f).margin(0.001));

	// A frame reached by reading in order and by seeking is the same picture
	for (int i = 1; i <= r.info.video_length; ++i) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i + 10));
	}
	for (int i : {1, 45, 2, 50, 31, 30, 12, 49, 36}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i + 10));
	}

	r.Close();
}

TEST_CASE( "Raw_H264_Stream_With_Damaged_Packet_Keeps_Frame_Numbers", "[libopenshot][ffmpegreader]" )
{
	// The packet of frame 25 is damaged and decodes to nothing. The frames up to
	// the next keyframe (31) depend on it; every other frame keeps its own number.
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream-damaged.h264");
	r.Open();

	CHECK(r.info.video_length == 60);

	// Reading in order, past the damage
	for (int i = 1; i <= r.info.video_length; ++i) {
		auto f = r.GetFrame(i);
		if (i < 25 || i > 30)
			CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}
	CHECK(raw_stream_gray(r.GetFrame(59)) != raw_stream_gray(r.GetFrame(60)));

	// Seeking gives the same frames
	for (int i : {45, 58, 59, 60, 35, 31, 24, 1}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Raw_MPEG2_Stream_With_B_Frames_Returns_Exact_Frames", "[libopenshot][ffmpegreader]" )
{
	// Raw MPEG-2 packets carry timestamps made up by FFmpeg in the order they are
	// stored, which is not the order the frames are shown (B-frames)
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "raw-stream.m2v");
	r.Open();

	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.fps.num == 25);
	CHECK(r.info.fps.den == 1);

	for (int i = 1; i <= r.info.video_length; ++i) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}
	for (int i : {1, 56, 2, 60, 40, 41, 39, 33, 60, 59, 1}) {
		auto f = r.GetFrame(i);
		CHECK(f->number == i);
		CHECK(raw_stream_gray(f) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Container_Without_Duration_Keeps_Its_Frame_Rate", "[libopenshot][ffmpegreader]" )
{
	// A WebM file written to a pipe has timestamps but no duration. Its frame
	// rate comes from those timestamps, and its length from the time they cover.
	FFmpegReader r(std::string(TEST_MEDIA_PATH) + "no-duration.webm");
	r.Open();

	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.fps.num == 30);
	CHECK(r.info.fps.den == 1);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.duration == Approx(2.0f).margin(0.001));

	for (int i = 1; i <= r.info.video_length; ++i) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}
	for (int i : {55, 2, 60, 33, 1}) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Raw_Stream_SetJson_Replaces_Saved_Still_Image_Info", "[libopenshot][ffmpegreader][json]" )
{
	// Readers saved before raw streams were read as video describe them as a one hour still image
	const std::string path = std::string(TEST_MEDIA_PATH) + "raw-stream.hevc";
	Json::Value saved;
	{
		FFmpegReader fresh(path);
		saved = fresh.JsonValue();
	}
	saved["has_single_image"] = true;
	saved["video_length"] = "72000";
	saved["duration"] = 3600.0;
	saved["fps"]["num"] = 1000000000;
	saved["fps"]["den"] = 50000001;

	FFmpegReader r(path, false);
	r.SetJsonValue(saved);
	CHECK(r.info.has_single_image);
	r.Open();

	CHECK_FALSE(r.info.has_single_image);
	CHECK(r.info.video_length == 60);
	CHECK(r.info.fps.num == 20);
	CHECK(r.info.fps.den == 1);
	CHECK(r.info.duration == Approx(3.0f).margin(0.001));
	for (int i : {1, 2, 45, 60, 12}) {
		CHECK(raw_stream_gray(r.GetFrame(i)) == raw_stream_expected_gray(i));
	}

	r.Close();
}

TEST_CASE( "Static_Image_PNG_Reports_Single_Image", "[libopenshot][ffmpegreader]" )
{
	std::stringstream path;
	path << TEST_MEDIA_PATH << "front.png";
	FFmpegReader r(path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	CHECK(r.info.has_video);
	CHECK_FALSE(r.info.has_audio);
	CHECK(r.info.has_single_image);
	CHECK(r.info.video_length > 1);
	CHECK(r.info.duration > 1000.0f);

	auto f1 = r.GetFrame(1);
	auto f2 = r.GetFrame(std::min(2, static_cast<int>(r.info.video_length)));
	CHECK(f1->CheckPixel(50, 50,
		f2->GetPixels(50)[50 * 4 + 0],
		f2->GetPixels(50)[50 * 4 + 1],
		f2->GetPixels(50)[50 * 4 + 2],
		f2->GetPixels(50)[50 * 4 + 3],
		0));

	r.Close();
}

TEST_CASE( "Static_Image_JPG_Reports_Single_Image", "[libopenshot][ffmpegreader]" )
{
	// Generate a JPG fixture at runtime from a known PNG frame.
	std::stringstream png_path;
	png_path << TEST_MEDIA_PATH << "front.png";
	FFmpegReader png_reader(png_path.str());
	png_reader.Open();

	auto png_frame = png_reader.GetFrame(1);
	std::srand(static_cast<unsigned int>(std::time(nullptr)));
	std::stringstream jpg_path;
	jpg_path << "libopenshot-static-image-test-" << std::rand() << ".jpg";
	REQUIRE(png_frame->GetImage()->save(jpg_path.str().c_str(), "JPG"));
	png_reader.Close();

	FFmpegReader jpg_reader(jpg_path.str(), DurationStrategy::VideoPreferred);
	jpg_reader.Open();

	CHECK(jpg_reader.info.has_video);
	CHECK_FALSE(jpg_reader.info.has_audio);
	CHECK(jpg_reader.info.has_single_image);
	CHECK(jpg_reader.info.video_length > 1);
	CHECK(jpg_reader.info.duration > 1000.0f);

	auto f1 = jpg_reader.GetFrame(1);
	auto f2 = jpg_reader.GetFrame(std::min(2, static_cast<int>(jpg_reader.info.video_length)));
	CHECK(f1->CheckPixel(50, 50,
		f2->GetPixels(50)[50 * 4 + 0],
		f2->GetPixels(50)[50 * 4 + 1],
		f2->GetPixels(50)[50 * 4 + 2],
		f2->GetPixels(50)[50 * 4 + 3],
		2));

	jpg_reader.Close();
	std::remove(jpg_path.str().c_str());
}

TEST_CASE( "Attached_Picture_Audio_Does_Not_Stall_Early_Frames", "[libopenshot][ffmpegreader]" )
{
	// Build a temporary fixture with audio + attached cover art at runtime.
	// This avoids adding another binary media file to the repository.
	if (std::system("ffmpeg -hide_banner -version >/dev/null 2>&1") != 0) {
		WARN("Skipping attached-picture test: ffmpeg executable not available");
		return;
	}

	std::srand(static_cast<unsigned int>(std::time(nullptr)));
	std::stringstream fixture_path;
	fixture_path << "libopenshot-attached-art-test-" << std::rand() << ".m4a";

	std::stringstream command;
	command << "ffmpeg -y -hide_banner -loglevel error "
	        << "-i \"" << TEST_MEDIA_PATH << "front.png\" "
	        << "-f lavfi -i \"anullsrc=r=44100:cl=stereo\" "
	        << "-t 2 "
	        << "-map 1:a:0 -map 0:v:0 "
	        << "-c:a aac -b:a 128k "
	        << "-c:v mjpeg -disposition:v:0 attached_pic "
	        << "\"" << fixture_path.str() << "\"";
	const int command_result = std::system(command.str().c_str());
	REQUIRE(command_result == 0);

	FFmpegReader r(fixture_path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	CHECK(r.info.has_video);
	CHECK(r.info.has_audio);
	CHECK(r.info.has_single_image);

	auto f1 = r.GetFrame(1);
	CHECK(f1->has_image_data);
	CHECK(f1->GetAudioSamplesCount() > 0);

	const auto frame2_start = std::chrono::steady_clock::now();
	auto f2 = r.GetFrame(2);
	const auto frame2_end = std::chrono::steady_clock::now();
	const auto frame2_ms = std::chrono::duration_cast<std::chrono::milliseconds>(frame2_end - frame2_start).count();
	CHECK(frame2_ms < 1500);
	CHECK(f2->has_image_data);
	CHECK(f2->GetAudioSamplesCount() > 0);

	r.Close();
	std::remove(fixture_path.str().c_str());
}

TEST_CASE( "Missing_Image_Frame_Finalizes_Using_Previous_Image", "[libopenshot][ffmpegreader]" )
{
	FFmpegReader r("synthetic-missing-image", DurationStrategy::VideoPreferred, false);

	r.info.has_video = true;
	r.info.has_audio = true;
	r.info.has_single_image = false;
	r.info.width = 320;
	r.info.height = 240;
	r.info.fps = Fraction(30, 1);
	r.info.sample_rate = 48000;
	r.info.channels = 2;
	r.info.channel_layout = LAYOUT_STEREO;
	r.info.video_length = 120;
	r.info.video_timebase = Fraction(1, 30);
	r.info.audio_timebase = Fraction(1, 48000);

	r.pts_offset_seconds = 0.0;
	r.last_frame = 58;
	r.video_pts_seconds = 2.233333;
	r.audio_pts_seconds = 3.100000;
	r.packet_status.video_eof = false;
	r.packet_status.audio_eof = false;
	r.packet_status.packets_eof = false;
	r.packet_status.end_of_file = false;

	const int samples_per_frame = Frame::GetSamplesPerFrame(
		58, r.info.fps, r.info.sample_rate, r.info.channels);
	auto previous = std::make_shared<Frame>(
		58, r.info.width, r.info.height, "#112233", samples_per_frame, r.info.channels);
	previous->AddColor(r.info.width, r.info.height, "#112233");
	r.final_cache.Add(previous);
	r.last_final_video_frame = previous;

	auto missing = r.CreateFrame(59);
	r.working_cache.Add(missing);
	REQUIRE(missing != nullptr);
	REQUIRE_FALSE(missing->has_image_data);

	r.CheckWorkingFrames(59);

	auto finalized = r.final_cache.GetFrame(59);
	REQUIRE(finalized != nullptr);
	CHECK(finalized->has_image_data);
	CHECK(finalized->CheckPixel(0, 0, 17, 34, 51, 255, 0));
	CHECK(r.final_cache.GetFrame(58) != nullptr);
}

TEST_CASE("Initial missing pictures wait for audio but not EOF", "[libopenshot][ffmpegreader][initial-gap]")
{
	FFmpegReader r("synthetic-initial-gap", DurationStrategy::VideoPreferred, false);
	r.info.has_video = true;
	r.info.has_audio = true;
	r.info.has_single_image = false;
	r.info.width = 160;
	r.info.height = 90;
	r.info.fps = Fraction(30, 1);
	r.info.sample_rate = 48000;
	r.info.channels = 1;
	r.info.channel_layout = LAYOUT_MONO;
	r.pts_offset_seconds = 0.0;
	r.packet_status.reset(false);
	r.video_pts_seconds = 0.5;
	r.audio_pts_seconds = 1.1;
	r.first_video_frame = 16;
	auto frame = r.CreateFrame(1);
	const float sample = 0.25f;
	frame->AddAudio(true, 0, 0, &sample, 1, 1.0f);

	SECTION("Initial gap becomes black without changing its audio") {
		r.CheckWorkingFrames(1);
		auto result = r.final_cache.GetFrame(1);
		REQUIRE(result != nullptr);
		CHECK(result->CheckPixel(0, 0, 0, 0, 0, 255, 0));
		CHECK(result->GetAudioSamples(0)[0] == sample);
		CHECK_FALSE(r.packet_status.end_of_file);
	}
	SECTION("Earlier audio packets alone do not make the frame ready") {
		r.audio_pts_seconds = -0.02;
		r.CheckWorkingFrames(1);
		CHECK(r.final_cache.GetFrame(1) == nullptr);
		CHECK_FALSE(frame->has_image_data);
	}
	SECTION("Video-only initial gaps need no audio wait") {
		r.info.has_audio = false;
		r.audio_pts_seconds = -0.02;
		r.CheckWorkingFrames(1);
		REQUIRE(r.final_cache.GetFrame(1) != nullptr);
		CHECK(r.final_cache.GetFrame(1)->CheckPixel(0, 0, 0, 0, 0, 255, 0));
	}
	SECTION("Wait for actual decoded output, not a later packet timestamp") {
		r.first_video_frame = 0;
		r.CheckWorkingFrames(1);
		CHECK(r.final_cache.GetFrame(1) == nullptr);
	}
	SECTION("A missing picture after the first decoded picture is not an initial gap") {
		r.first_video_frame = 1;
		r.CheckWorkingFrames(1);
		CHECK(r.final_cache.GetFrame(1) == nullptr);
	}
	SECTION("A completed mid-file seek cannot establish an initial gap") {
		r.first_video_frame = -1;
		r.CheckWorkingFrames(1);
		CHECK(r.final_cache.GetFrame(1) == nullptr);
	}
	SECTION("A seek in progress cannot establish an initial gap") {
		r.is_seeking = true;
		r.CheckWorkingFrames(1);
		CHECK(r.final_cache.GetFrame(1) == nullptr);
	}
}

TEST_CASE("Initial video gap preserves decoded pictures and survives seeking", "[libopenshot][ffmpegreader][initial-gap]")
{
	if (std::system("ffmpeg -hide_banner -version >/dev/null 2>&1") != 0) {
		WARN("Skipping initial-gap fixture: ffmpeg executable not available");
		return;
	}
	const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
	TemporaryFileGuard source("initial-gap-source-" + suffix + ".mp4");
	TemporaryFileGuard gap("initial-gap-" + suffix + ".mkv");
	const std::string encode = "ffmpeg -y -hide_banner -loglevel error "
		"-f lavfi -i testsrc2=size=160x90:rate=30 "
		"-f lavfi -i sine=frequency=440:sample_rate=48000 -t 5 "
		"-c:v libx264 -g 30 -keyint_min 30 -sc_threshold 0 -bf 2 -c:a aac " + source.path;
	REQUIRE(std::system(encode.c_str()) == 0);
	// Preserve non-key packets at the start: decoding cannot produce a picture
	// until the next keyframe. Audio starts earlier, and B-frames require reordering.
	const std::string trim = "ffmpeg -y -hide_banner -loglevel error -i " + source.path
		+ " -ss 0.5 -c copy -copyinkf -avoid_negative_ts disabled " + gap.path;
	REQUIRE(std::system(trim.c_str()) == 0);
	HardwareDecoderSettingsGuard guard;
	Settings::Instance()->HARDWARE_DECODER = 0;
	FFmpegReader normal(source.path);
	normal.Open();
	auto normal_first = normal.GetFrame(1);
	CHECK(normal.first_video_frame == 1);
	CHECK(SampleAverageLuma(normal_first) > 10.0);

	FFmpegReader r(gap.path);
	r.Open();
	CHECK(r.aStream->start_time * av_q2d(r.aStream->time_base)
		< r.pStream->start_time * av_q2d(r.pStream->time_base));
	auto first = r.GetFrame(1);
	REQUIRE(first != nullptr);
	CHECK(first->CheckPixel(0, 0, 0, 0, 0, 255, 0));
	CHECK_FALSE(r.packet_status.packets_eof);
	CHECK(r.packet_status.video_decoded < 60);
	const int64_t first_picture = r.first_video_frame;
	REQUIRE(first_picture > 1);
	REQUIRE(first_picture < 30);
	REQUIRE(first->GetAudioSamplesCount() > 0);
	float peak_audio = 0.0f;
	for (int i = 0; i < first->GetAudioSamplesCount(); ++i)
		peak_audio = std::max(peak_audio, std::abs(first->GetAudioSamples(0)[i]));
	CHECK(peak_audio > 0.01f);
	for (int64_t n = 2; n < first_picture; ++n)
		CHECK(r.GetFrame(n)->CheckPixel(0, 0, 0, 0, 0, 255, 0));
	auto picture = r.GetFrame(first_picture);
	CHECK(SampleAverageLuma(picture) > 10.0);
	// Stream copy preserves the original picture at 1 second (frame 31).
	CHECK(*picture->GetImage() == *normal.GetFrame(31)->GetImage());
	r.GetFrame(100);
	CHECK(r.first_video_frame == -1); // A mid-file seek must not define a startup gap.
	r.GetCache()->Clear();
	CHECK(r.GetFrame(1)->CheckPixel(0, 0, 0, 0, 0, 255, 0));
	CHECK_FALSE(r.packet_status.packets_eof);
	CHECK(*r.GetFrame(first_picture)->GetImage() == *picture->GetImage());
	r.Close();
	CHECK(r.first_video_frame == 0);
	r.Open();
	CHECK(r.GetFrame(1)->CheckPixel(0, 0, 0, 0, 0, 255, 0));
	r.Close();
	normal.Close();
}

TEST_CASE( "Hardware decode failures recover one file at a time", "[libopenshot][ffmpegreader][hardware]" )
{
	// Only a broken decoder (a failed driver call) counts as a hard failure.
	CHECK(IsHardwareDecodeHardFailure(AVERROR_EXTERNAL));
	CHECK_FALSE(IsHardwareDecodeHardFailure(0));
	CHECK_FALSE(IsHardwareDecodeHardFailure(AVERROR(EAGAIN)));
	CHECK_FALSE(IsHardwareDecodeHardFailure(AVERROR_EOF));
	CHECK_FALSE(IsHardwareDecodeHardFailure(AVERROR_INVALIDDATA));
	CHECK_FALSE(IsHardwareDecodeHardFailure(AVERROR(EINVAL)));
	CHECK_FALSE(IsHardwareDecodeHardFailure(AVERROR(ENOMEM)));

	// The first hard failure retries on the GPU; a repeat moves the file to the CPU.
	CHECK(ChooseHardwareDecodeRecovery(true, false, false) == HardwareDecodeRecovery::RetryHardware);
	CHECK(ChooseHardwareDecodeRecovery(true, true, false) == HardwareDecodeRecovery::UseSoftware);
	// A lost GPU device and unsupported streams never retry on the GPU.
	CHECK(ChooseHardwareDecodeRecovery(true, false, true) == HardwareDecodeRecovery::UseSoftware);
	CHECK(ChooseHardwareDecodeRecovery(false, false, false) == HardwareDecodeRecovery::UseSoftware);
}

// Builds without GPU frames keep one hardware-decode switch for all readers,
// which a Windows DLL does not export to the tests.
#if USE_HW_ACCEL && (defined(OPENSHOT_ENABLE_GPU_FRAME) || !defined(_WIN32))
#ifndef OPENSHOT_ENABLE_GPU_FRAME
extern int hw_de_on;
#endif

// Stand in for a reader that is decoding on the GPU; no GPU is needed to
// exercise the recovery itself.
static void PretendHardwareDecode(FFmpegReader& reader, bool active)
{
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	reader.hw_de_on = active;
#else
	hw_de_on = active;
#endif
	reader.hw_de_supported = active;
}

TEST_CASE( "A reader with a failing hardware decoder retries once, then decodes on the CPU", "[libopenshot][ffmpegreader][hardware]" )
{
	HardwareDecoderSettingsGuard guard;
	Settings::Instance()->HARDWARE_DECODER = 0;

	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();
	const auto expected = r.GetFrame(10)->GetImage()->copy();

	// Errors that do not break the decoder leave the reader alone.
	PretendHardwareDecode(r, true);
	r.NoteHardwareDecodeFailure(AVERROR(EAGAIN), "test");
	r.NoteHardwareDecodeFailure(AVERROR_EOF, "test");
	CHECK_FALSE(r.hw_decode_failed);
	CHECK_FALSE(r.ReopenWithoutHardwareDecode(10));

	// The first broken decoder is replaced by a new one, still allowed on the GPU.
	r.NoteHardwareDecodeFailure(AVERROR_EXTERNAL, "test");
	CHECK(r.hw_decode_failed);
	CHECK(r.hw_decode_hard_failure);
	CHECK(r.ReopenWithoutHardwareDecode(10));
	CHECK(r.hw_decode_retried);
	CHECK_FALSE(r.force_sw_decode);
	CHECK_FALSE(r.hw_decode_failed);
	CHECK_FALSE(r.hw_decode_hard_failure);
	CHECK(*r.GetFrame(10)->GetImage() == expected);

	// A second broken decoder moves this file to the CPU for good.
	PretendHardwareDecode(r, true);
	r.NoteHardwareDecodeFailure(AVERROR_EXTERNAL, "test");
	CHECK(r.ReopenWithoutHardwareDecode(10));
	CHECK(r.force_sw_decode);
	CHECK_FALSE(r.hw_decode_failed);
	CHECK(*r.GetFrame(10)->GetImage() == expected);

	// Once on the CPU, later errors are not treated as hardware failures.
	PretendHardwareDecode(r, true);
	r.NoteHardwareDecodeFailure(AVERROR_EXTERNAL, "test");
	CHECK_FALSE(r.hw_decode_failed);
	CHECK_FALSE(r.ReopenWithoutHardwareDecode(10));
	PretendHardwareDecode(r, false);
	r.Close();

	// Before a retry, an error such as out of memory is not a decoder failure.
	// After one it is: a lost GPU device fails every call on the replacement
	// decoder that way, and the file must still reach the CPU.
	FFmpegReader lost(path.str());
	lost.Open();
	PretendHardwareDecode(lost, true);
	lost.NoteHardwareDecodeFailure(AVERROR(ENOMEM), "test");
	CHECK_FALSE(lost.hw_decode_failed);
	lost.NoteHardwareDecodeFailure(AVERROR_EXTERNAL, "test");
	CHECK(lost.ReopenWithoutHardwareDecode(10));
	CHECK(lost.hw_decode_retried);
	CHECK_FALSE(lost.force_sw_decode);
	PretendHardwareDecode(lost, true);
	lost.NoteHardwareDecodeFailure(AVERROR(EAGAIN), "test");
	lost.NoteHardwareDecodeFailure(AVERROR_EOF, "test");
	CHECK_FALSE(lost.hw_decode_failed);
	lost.NoteHardwareDecodeFailure(AVERROR(ENOMEM), "test");
	CHECK(lost.hw_decode_failed);
	CHECK_FALSE(lost.hw_decode_hard_failure);
	CHECK(lost.ReopenWithoutHardwareDecode(10));
	CHECK(lost.force_sw_decode);
	CHECK(*lost.GetFrame(10)->GetImage() == expected);
	PretendHardwareDecode(lost, false);
	lost.Close();

	// A stream the GPU cannot start decoding (repeated invalid data before any
	// frame) goes straight to the CPU without a GPU retry.
	FFmpegReader unsupported(path.str());
	unsupported.Open();
	PretendHardwareDecode(unsupported, true);
	unsupported.packet_status.video_decoded = 0;
	for (int attempt = 0; attempt < 2; ++attempt)
		unsupported.NoteHardwareDecodeFailure(AVERROR_INVALIDDATA, "test");
	CHECK_FALSE(unsupported.hw_decode_failed);
	unsupported.NoteHardwareDecodeFailure(AVERROR_INVALIDDATA, "test");
	CHECK(unsupported.hw_decode_failed);
	CHECK_FALSE(unsupported.hw_decode_hard_failure);
	CHECK(unsupported.ReopenWithoutHardwareDecode(1));
	CHECK(unsupported.force_sw_decode);
	CHECK_FALSE(unsupported.hw_decode_retried);
	CHECK(unsupported.GetFrame(1) != nullptr);
	PretendHardwareDecode(unsupported, false);
	unsupported.Close();

	// A decoder that reports it cannot decode at all (FFmpeg's hardware-only
	// AV1 decoder when the GPU setup fails) goes to the CPU on the first error.
	FFmpegReader unavailable(path.str());
	unavailable.Open();
	PretendHardwareDecode(unavailable, true);
	unavailable.NoteHardwareDecodeFailure(AVERROR(ENOSYS), "test");
	CHECK(unavailable.hw_decode_failed);
	CHECK_FALSE(unavailable.hw_decode_hard_failure);
	CHECK(unavailable.ReopenWithoutHardwareDecode(10));
	CHECK(unavailable.force_sw_decode);
	CHECK_FALSE(unavailable.hw_decode_retried);
	CHECK(*unavailable.GetFrame(10)->GetImage() == expected);
	PretendHardwareDecode(unavailable, false);
	unavailable.Close();
}

#endif // USE_HW_ACCEL

TEST_CASE("Linux NVIDIA H.264 protection targets libavcodec 60", "[libopenshot][ffmpegreader][hardware]")
{
	CHECK(UseSoftwareForNvidiaH264("NVIDIA", 60));
	CHECK_FALSE(UseSoftwareForNvidiaH264("NVIDIA", 61));
	CHECK_FALSE(UseSoftwareForNvidiaH264("AMD", 60));
	CHECK_FALSE(UseSoftwareForNvidiaH264("Intel", 60));
	CHECK_FALSE(UseSoftwareForNvidiaH264("", 60));
}

TEST_CASE( "Streams Intel's Vulkan decoder gets wrong decode on the CPU on Intel GPUs", "[libopenshot][ffmpegreader][hardware]" )
{
	// Only an unsupported function counts as a decoder that cannot decode.
	CHECK(IsHardwareDecodeUnavailable(AVERROR(ENOSYS)));
	CHECK_FALSE(IsHardwareDecodeUnavailable(AVERROR_EXTERNAL));
	CHECK_FALSE(IsHardwareDecodeUnavailable(AVERROR_INVALIDDATA));
	CHECK_FALSE(IsHardwareDecodeUnavailable(AVERROR(EAGAIN)));

	// High profile parameter sets, ending at the flag being tested.
	const std::vector<uint8_t> sps_flat = {0x67, 100, 0, 31, 0xAC, 0x80};
	const std::vector<uint8_t> sps_matrix = {0x67, 100, 0, 31, 0xAD, 0x80};
	const std::vector<uint8_t> sps_main = {0x67, 77, 0, 31, 0xAD, 0x80};
	const std::vector<uint8_t> pps_short = {0x68, 0xEE, 0x3C, 0x80};
	const std::vector<uint8_t> pps_flat = {0x68, 0xEE, 0x3C, 0xA0};
	const std::vector<uint8_t> pps_matrix = {0x68, 0xEE, 0x3C, 0xE0};

	// MP4-style extradata: one SPS and one PPS, each with a 16-bit size.
	const auto avcc = [](const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) {
		std::vector<uint8_t> data = {1, 100, 0, 31, 0xFF, 0xE1, 0, uint8_t(sps.size())};
		data.insert(data.end(), sps.begin(), sps.end());
		data.insert(data.end(), {1, 0, uint8_t(pps.size())});
		data.insert(data.end(), pps.begin(), pps.end());
		return data;
	};
	// Transport-stream-style extradata: start codes before each parameter set.
	const auto annex_b = [](const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) {
		std::vector<uint8_t> data = {0, 0, 0, 1};
		data.insert(data.end(), sps.begin(), sps.end());
		data.insert(data.end(), {0, 0, 1});
		data.insert(data.end(), pps.begin(), pps.end());
		return data;
	};
	const auto custom = [](const std::vector<uint8_t>& data) {
		return H264HasCustomScalingMatrix(data.data(), int(data.size()));
	};
	for (const auto& wrap : {std::function<std::vector<uint8_t>(const std::vector<uint8_t>&, const std::vector<uint8_t>&)>(avcc),
	                         std::function<std::vector<uint8_t>(const std::vector<uint8_t>&, const std::vector<uint8_t>&)>(annex_b)}) {
		CHECK_FALSE(custom(wrap(sps_flat, pps_short)));
		CHECK_FALSE(custom(wrap(sps_flat, pps_flat)));
		CHECK(custom(wrap(sps_matrix, pps_flat)));
		CHECK(custom(wrap(sps_flat, pps_matrix)));
		// Main profile has no scaling matrix field in its SPS.
		CHECK_FALSE(custom(wrap(sps_main, pps_short)));
	}

	// Missing or cut-off data is never reported as a custom matrix.
	CHECK_FALSE(H264HasCustomScalingMatrix(nullptr, 0));
	auto truncated = avcc(sps_matrix, pps_flat);
	for (size_t size = 0; size < 12; ++size)
		CHECK_FALSE(H264HasCustomScalingMatrix(truncated.data(), int(size)));

	// A real file with the usual flat matrix.
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();
	CHECK_FALSE(H264HasCustomScalingMatrix(
		r.pStream->codecpar->extradata, r.pStream->codecpar->extradata_size));
	r.Close();

	// The rule applies to Intel only, and only while the workarounds are on.
	CHECK(UseSoftwareForIntelH264("Intel", true, true));
	CHECK_FALSE(UseSoftwareForIntelH264("Intel", false, true));
	CHECK_FALSE(UseSoftwareForIntelH264("Intel", true, false));
	CHECK_FALSE(UseSoftwareForIntelH264("AMD", true, true));
	CHECK_FALSE(UseSoftwareForIntelH264("NVIDIA", true, true));
	CHECK_FALSE(UseSoftwareForIntelH264("", true, true));

	// AV1 never uses Intel's Vulkan decoder while the workarounds are on.
	CHECK(UseSoftwareForIntelAv1("Intel", true));
	CHECK_FALSE(UseSoftwareForIntelAv1("Intel", false));
	CHECK_FALSE(UseSoftwareForIntelAv1("AMD", true));
	CHECK_FALSE(UseSoftwareForIntelAv1("NVIDIA", true));
	CHECK_FALSE(UseSoftwareForIntelAv1("", true));

	// Only real errors end a retried decoder, not requests for more input.
	CHECK(IsDecodeError(AVERROR(ENOMEM)));
	CHECK(IsDecodeError(AVERROR_EXTERNAL));
	CHECK(IsDecodeError(AVERROR_INVALIDDATA));
	CHECK_FALSE(IsDecodeError(AVERROR(EAGAIN)));
	CHECK_FALSE(IsDecodeError(AVERROR_EOF));
	CHECK_FALSE(IsDecodeError(0));

	// The environment variable overrides the build default in both directions.
	const char* previous = std::getenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS");
	const std::string saved = previous ? previous : "";
	setenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS", "0", 1);
	CHECK_FALSE(IntelVulkanWorkaroundsEnabled());
	setenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS", "1", 1);
	CHECK(IntelVulkanWorkaroundsEnabled());
	if (saved.empty())
		unsetenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS");
	else
		setenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS", saved.c_str(), 1);
}

TEST_CASE( "HardwareDecodeSuccessful_IsFalse_WhenHardwareDecodeIsDisabled", "[libopenshot][ffmpegreader][hardware]" )
{
	HardwareDecoderSettingsGuard guard;
	Settings::Instance()->HARDWARE_DECODER = 0;
	Settings::Instance()->HW_DE_DEVICE_SET = 0;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	// GPU builds select Vulkan decoding by render backend, not by decoder setting.
	RenderBackendGuard backend("cpu");
#endif

	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	REQUIRE(r.info.has_video);
	auto frame = r.GetFrame(1);
	REQUIRE(frame->has_image_data);
	CHECK_FALSE(r.HardwareDecodeSuccessful());
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	CHECK_FALSE(frame->GetDeferredImage());
#endif

	r.Close();
}

TEST_CASE( "VAAPI_H264_420_Reports_HardwareDecodeSuccess", "[libopenshot][ffmpegreader][hardware]" )
{
#if !defined(__linux__) || !USE_HW_ACCEL
	WARN("Skipping VAAPI test: requires Linux build with hardware decode support");
	return;
#else
	if (std::system("ffmpeg -hide_banner -version >/dev/null 2>&1") != 0) {
		WARN("Skipping VAAPI test: ffmpeg executable not available");
		return;
	}
	if (!VaapiDeviceAvailableForTest()) {
		return;
	}

	std::srand(static_cast<unsigned int>(std::time(nullptr)));
	std::stringstream fixture_path;
	fixture_path << "libopenshot-vaapi-420-test-" << std::rand() << ".mp4";
	TemporaryFileGuard fixture_cleanup(fixture_path.str());

	std::stringstream command;
	command << "ffmpeg -y -hide_banner -loglevel error "
	        << "-f lavfi -i \"testsrc2=size=128x72:rate=30\" "
	        << "-t 1 "
	        << "-c:v libx264 "
	        << "-pix_fmt yuv420p "
	        << "-profile:v high "
	        << "\"" << fixture_path.str() << "\"";
	const int command_result = std::system(command.str().c_str());
	REQUIRE(command_result == 0);

	HardwareDecoderSettingsGuard hw_guard;
	Settings::Instance()->HARDWARE_DECODER = 1;
	Settings::Instance()->HW_DE_DEVICE_SET = 0;

	FFmpegReader r(fixture_path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	REQUIRE(r.info.has_video);
	auto frame = r.GetFrame(1);
	REQUIRE(frame->has_image_data);
	CHECK(r.HardwareDecodeSuccessful());

	r.Close();
#endif
}

TEST_CASE( "VAAPI_H264_422_Does_Not_Return_Black_Frames", "[libopenshot][ffmpegreader][hardware]" )
{
#if !defined(__linux__) || !USE_HW_ACCEL
	WARN("Skipping VAAPI test: requires Linux build with hardware decode support");
	return;
#else
	if (std::system("ffmpeg -hide_banner -version >/dev/null 2>&1") != 0) {
		WARN("Skipping VAAPI test: ffmpeg executable not available");
		return;
	}
	if (!VaapiDeviceAvailableForTest()) {
		return;
	}

	std::srand(static_cast<unsigned int>(std::time(nullptr)));
	std::stringstream fixture_path;
	fixture_path << "libopenshot-vaapi-422-test-" << std::rand() << ".mp4";
	TemporaryFileGuard fixture_cleanup(fixture_path.str());

	std::stringstream command;
	command << "ffmpeg -y -hide_banner -loglevel error "
	        << "-f lavfi -i \"testsrc2=size=128x72:rate=30\" "
	        << "-t 1 "
	        << "-c:v libx264 "
	        << "-pix_fmt yuvj422p "
	        << "-profile:v high422 "
	        << "-color_range pc "
	        << "\"" << fixture_path.str() << "\"";
	const int command_result = std::system(command.str().c_str());
	REQUIRE(command_result == 0);

	HardwareDecoderSettingsGuard guard;
	Settings::Instance()->HARDWARE_DECODER = 1;
	Settings::Instance()->HW_DE_DEVICE_SET = 0;

	FFmpegReader r(fixture_path.str(), DurationStrategy::VideoPreferred);
	r.Open();

	REQUIRE(r.info.has_video);
	REQUIRE(r.info.video_length >= 3);

	const std::array<int64_t, 3> frames_to_check = {1, r.info.video_length / 2, r.info.video_length};
	for (const int64_t frame_number : frames_to_check) {
		auto frame = r.GetFrame(frame_number);
		REQUIRE(frame->has_image_data);
		INFO("frame=" << frame_number << ", avg_luma=" << SampleAverageLuma(frame));
		CHECK(SampleAverageLuma(frame) > 8.0);
	}

	r.Close();
#endif
}

TEST_CASE( "verify parent Timeline", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	// Check size of frame image
	CHECK(r.GetFrame(1)->GetImage()->width() == 1280);
	CHECK(r.GetFrame(1)->GetImage()->height() == 720);
	r.GetFrame(1)->GetImage()->save("reader-1.png", "PNG");

	// Create a Clip associated with this reader
	Clip c1(&r);
	c1.Open();

	// Check size of frame image (should still be the same)
	CHECK(r.GetFrame(1)->GetImage()->width() == 1280);
	CHECK(r.GetFrame(1)->GetImage()->height() == 720);

	// Create Timeline
	Timeline t1(640, 480, Fraction(30,1), 44100, 2, LAYOUT_STEREO);
	t1.AddClip(&c1);

	// Check size of frame image (it should now match the parent timeline)
	CHECK(r.GetFrame(1)->GetImage()->width() == 640);
	CHECK(r.GetFrame(1)->GetImage()->height() == 360);

	c1.Close();
	t1.Close();
}

TEST_CASE( "DisplayInfo", "[libopenshot][ffmpegreader]" )
{
	// Create a reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	std::string expected(R"(----------------------------
----- File Information -----
----------------------------
--> Has Video: true
--> Has Audio: true
--> Has Single Image: false
--> Duration: 52.21 Seconds
--> File Size: 7.26 MB
----------------------------
----- Video Attributes -----
----------------------------
--> Width: 1280
--> Height: 720)");

	// Store the DisplayInfo() text in 'output'
	std::stringstream output;
	r.DisplayInfo(&output);

	// Compare a [0, expected.size()) substring of output to expected
	CHECK(output.str().substr(0, expected.size()) == expected);
}

TEST_CASE( "Decoding AV1 Video", "[libopenshot][ffmpegreader]" )
{
	try {
		// Create a reader
		std::stringstream path;
		path << TEST_MEDIA_PATH << "test_video_sync.mp4";
		FFmpegReader r(path.str());
		r.Open();

		std::shared_ptr<Frame> f = r.GetFrame(1);

		// Get the image data
		const unsigned char *pixels = f->GetPixels(10);
		int pixel_index = 112 * 4;

		// Check image properties on scanline 10, pixel 112
		CHECK((int) pixels[pixel_index] == Approx(0).margin(5));
		CHECK((int) pixels[pixel_index + 1] == Approx(0).margin(5));
		CHECK((int) pixels[pixel_index + 2] == Approx(0).margin(5));
		CHECK((int) pixels[pixel_index + 3] == Approx(255).margin(5));

		f = r.GetFrame(90);

		// Get the image data
		pixels = f->GetPixels(820);
		pixel_index = 930 * 4;

		// Check image properties on scanline 820, pixel 930
		CHECK((int) pixels[pixel_index] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 1] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 2] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 3] == Approx(255).margin(5));

		f = r.GetFrame(160);

		// Get the image data
		pixels = f->GetPixels(420);
		pixel_index = 930 * 4;

		// Check image properties on scanline 820, pixel 930
		CHECK((int) pixels[pixel_index] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 1] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 2] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 3] == Approx(255).margin(5));

		f = r.GetFrame(240);

		// Get the image data
		pixels = f->GetPixels(624);
		pixel_index = 930 * 4;

		// Check image properties on scanline 820, pixel 930
		CHECK((int) pixels[pixel_index] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 1] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 2] == Approx(255).margin(5));
		CHECK((int) pixels[pixel_index + 3] == Approx(255).margin(5));

		// Close reader
		r.Close();

	} catch (const InvalidCodec & e) {
		// Ignore older FFmpeg versions which don't support AV1
	} catch (const InvalidFile & e) {
		// Ignore older FFmpeg versions which don't support AV1
	}
}

TEST_CASE("Decoding returns the requested frame when no finished frame fits", "[memory]") {
	struct Restore { ~Restore() { SetMemoryLimits(); } } restore;
	SetMemoryLimits(1, 1);
	FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "test.mp4");
	reader.Open();
	for (int number : {1, 2, 3, 20, 5}) {
		auto frame = reader.GetFrame(number);
		REQUIRE(frame);
		CHECK(frame->number == number);
		CHECK(frame->has_image_data);
		CHECK(reader.final_cache.Count() == 0);
	}
	reader.Close();
}

TEST_CASE("A rejected reader frame survives audio lookahead until explicit invalidation", "[memory]") {
	struct Restore { ~Restore() { SetMemoryLimits(); } } restore;
	SetMemoryLimits(1, 1);
	const auto file = GENERATE("test.mp4", "piano.wav");
	FFmpegReader reader(std::string(TEST_MEDIA_PATH) + file);
	reader.Open();
	auto first = reader.GetFrame(3);
	REQUIRE(first);
	REQUIRE(reader.GetCache()->Count() == 0);
	CAPTURE(file, reader.last_frame, first->number);
	CHECK(reader.last_final_video_frame == first);
	CHECK(reader.GetFrame(3) == first);
	SECTION("Clear") { reader.GetCache()->Clear(); }
	SECTION("Remove") { reader.GetCache()->Remove(3); }
	auto refreshed = reader.GetFrame(3);
	REQUIRE(refreshed);
	CHECK(refreshed != first);
	reader.Close();
}

TEST_CASE("Resampling preserves audio and video without disposable frame storage", "[memory]") {
	struct Restore { ~Restore() { SetMemoryLimits(); } } restore;
	// Repeated requests for the next frame's first samples must not turn
	// forward playback into repeated seeks to the start of the GOP.
	std::vector<QImage> images;
	std::vector<std::vector<float>> samples;
	for (const auto limit : {0, 1}) {
		SetMemoryLimits(limit, limit);
		FFmpegReader reader(std::string(TEST_MEDIA_PATH) + "test.mp4");
		FrameMapper mapper(&reader, reader.info.fps, PULLDOWN_NONE, 48000, 2, LAYOUT_STEREO);
		mapper.Open();
		for (int n = 1; n <= 24; ++n) {
			auto frame = mapper.GetFrame(n);
			REQUIRE(frame);
			REQUIRE(frame->number == n);
			REQUIRE(frame->GetAudioSamplesCount() > 0);
			REQUIRE(frame->GetAudioChannelsCount() == 2);
			if (!limit) images.push_back(frame->GetImage()->copy());
			else CHECK(*frame->GetImage() == images.at(n - 1));
			for (int channel = 0; channel < 2; ++channel) {
				auto* data = frame->GetAudioSamples(channel);
				auto count = frame->GetAudioSamplesCount();
				if (!limit) samples.emplace_back(data, data + count);
				else {
					const auto& expected = samples.at(2 * (n - 1) + channel);
					REQUIRE(expected.size() == size_t(count));
					CHECK(std::equal(expected.begin(), expected.end(), data));
				}
			}
		}
		if (limit) {
			CHECK(reader.GetCache()->Count() == 0);
			CHECK(mapper.GetCache()->Count() == 0);
		}
		mapper.Close();
	}
}

TEST_CASE("Pending pictures wait for delayed audio even when no finished frames fit", "[memory]") {
	struct Restore { ~Restore() { SetMemoryLimits(); } } restore;
	SetMemoryLimits(1, 1);
	FFmpegReader reader("pending-audio", DurationStrategy::VideoPreferred, false);
	reader.info.has_video = reader.info.has_audio = true;
	reader.info.width = reader.info.height = 16;
	reader.info.fps = Fraction(30, 1);
	reader.info.sample_rate = 48000;
	reader.info.channels = 1;
	reader.info.channel_layout = LAYOUT_MONO;
	reader.packet_status.reset(false);
	reader.pts_offset_seconds = reader.audio_pts_seconds = 0.0;
	reader.video_pts_seconds = 0.8;
	for (int n = 1; n <= 24; ++n)
		reader.CreateFrame(n)->AddColor(16, 16, "#112233");
	CHECK_FALSE(reader.CheckWorkingFrames(24));
	REQUIRE(reader.working_cache.Count() == 24);
	reader.audio_pts_seconds = 1.2;
	for (int n = 1; n <= 24; ++n) {
		const float value = n / 32.0f;
		auto pending = reader.working_cache.GetFrame(n);
		REQUIRE(pending);
		pending->AddAudio(true, 0, 0, &value, 1, 1.0f);
		auto ready = reader.CheckWorkingFrames(n);
		REQUIRE(ready == pending);
		CHECK(ready->CheckPixel(0, 0, 17, 34, 51, 255, 0));
		CHECK(ready->GetAudioSamples(0)[0] == value);
	}
	CHECK(reader.working_cache.Count() == 0);
	CHECK(reader.final_cache.Count() == 0);
}
