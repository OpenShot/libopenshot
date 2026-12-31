/**
 * @file
 * @brief Unit tests for openshot::FFmpegWriter
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <sstream>
#include <memory>
#include <fstream>
#include <QTemporaryDir>
#include <QDir>
#include <QPainter>

#include "openshot_catch.h"

#include "FFmpegWriter.h"
#include "Exceptions.h"
#include "CacheMemory.h"
#include "DummyReader.h"
#include "FFmpegReader.h"
#include "Fraction.h"
#include "Frame.h"
#include "Timeline.h"

extern "C" {
#include <libavutil/cpu.h>
	#include <libavformat/avformat.h>
}

using namespace std;
using namespace openshot;

namespace {
AVStream* first_video_stream(AVFormatContext* format_context)
{
	for (unsigned int index = 0; index < format_context->nb_streams; ++index) {
		AVStream* stream = format_context->streams[index];
		if (stream && stream->codecpar && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
			return stream;
	}
	return nullptr;
}
}

TEST_CASE("Invalid frame arguments preserve an open writer", "[ffmpegwriter][invalid-frames]")
{
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto output = directory.filePath("valid.avi").toStdString();
    FFmpegWriter writer(output);
    writer.SetVideoOptions(true, "rawvideo", Fraction(24, 1), 64, 64,
                           Fraction(1, 1), false, false, 100000);
    writer.Open();
    CHECK_THROWS(writer.WriteFrame(std::shared_ptr<Frame>()));
    CHECK_THROWS(writer.WriteFrameAt(std::shared_ptr<Frame>(), 1));
    CHECK_THROWS(writer.WriteMeasuredFrame(nullptr, 1));
    CHECK(writer.IsOpen());
    writer.WriteFrame(std::make_shared<Frame>(1, 64, 64, "red"));
    writer.Close();
}

TEST_CASE("Software export converts odd source sizes within its buffers", "[ffmpegwriter][odd-sizes]")
{
    // Row strides that are not a multiple of the scaler's vector width, with
    // and without scaling, for planar and packed encoder formats.
    const auto source = GENERATE(QSize(318, 18), QSize(317, 19), QSize(63, 5));
    const char* codec = GENERATE("mpeg4", "rawvideo");
    // The plain C scaler (used where no accelerated one exists, as on some
    // ARM builds) blends the pixel after the last row into the edge.
    const bool accelerated = GENERATE(true, false);
    struct CpuFlags {
        explicit CpuFlags(bool accelerated) { if (!accelerated) av_force_cpu_flags(0); }
        ~CpuFlags() { av_force_cpu_flags(-1); }
    } cpu_flags(accelerated);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto output = directory.filePath("odd.avi").toStdString();
    FFmpegWriter writer(output);
    writer.SetVideoOptions(true, codec, Fraction(24, 1), 318, 18,
                           Fraction(1, 1), false, false, 100000);
    writer.Open();
    for (int n = 1; n <= 12; ++n)
        writer.WriteFrame(std::make_shared<Frame>(n, source.width(), source.height(), "#336699"));
    writer.Close();
    FFmpegReader reader(output);
    reader.Open();
    CHECK(reader.info.width == 318);
    CHECK(reader.info.height == 18);
    const auto image = reader.GetFrame(6)->GetImage();
    REQUIRE(image);
    const auto last = image->pixelColor(image->width() - 1, image->height() - 1);
    CAPTURE(accelerated, codec, source.width(), source.height(), image->width(), image->height(), reader.info.pixel_format,
            image->pixelColor(0, 0).name().toStdString(), last.name().toStdString());
    CHECK(last.red() == Approx(0x33).margin(12));
    CHECK(last.blue() == Approx(0x99).margin(12));
    reader.Close();
}

TEST_CASE("PCM export sizes buffers for sample width and large channel blocks", "[ffmpegwriter][pcm-buffers]")
{
    const auto codec = GENERATE("pcm_s16le", "pcm_u8", "pcm_f64le");
    const int channels = GENERATE(1, 8);
    if (!avcodec_find_encoder_by_name(codec)) return;
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto output = directory.filePath("pcm.wav").toStdString();
    const auto layout = channels == 1 ? LAYOUT_MONO : LAYOUT_7POINT1;
    FFmpegWriter writer(output);
    writer.SetAudioOptions(true, codec, 48000, channels, layout, 768000);
    writer.Open();
    for (int n = 1; n <= 2; ++n) {
        auto frame = std::make_shared<Frame>(n, 1, 1, "black", 48000, channels);
        frame->SampleRate(48000);
        frame->ChannelsLayout(layout);
        const std::vector<float> data(48000, n == 1 ? 0.25f : -0.25f);
        for (int channel = 0; channel < channels; ++channel)
            frame->AddAudio(true, channel, 0, data.data(), data.size(), 1.0);
        writer.WriteFrame(frame);
    }
    writer.Close();
    FFmpegReader reader(output);
    reader.Open();
    CHECK(reader.info.channels == channels);
    CHECK(reader.info.duration == Approx(2.0).margin(0.01));
    for (int n : {1, 36}) {
        const auto frame = reader.GetFrame(n);
        REQUIRE(frame->GetAudioSamplesCount() > 100);
        CHECK(frame->GetAudioSamples(0)[100] == Approx(n == 1 ? 0.25 : -0.25).margin(0.01));
    }
    reader.Close();
}

TEST_CASE("Finalizing one stream also drains the other stream", "[ffmpegwriter][drain]")
{
    const bool raw_video = GENERATE(false, true);
    const char* video_codec = raw_video ? "rawvideo" : "mpeg4";
    const char* audio_codec = raw_video ? "aac" : "pcm_s16le";
    if (!avcodec_find_encoder_by_name(audio_codec)) return;
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto output = directory.filePath("drain.avi").toStdString();
    FFmpegWriter writer(output);
    writer.SetVideoOptions(true, video_codec, Fraction(24, 1), 64, 64,
                           Fraction(1, 1), false, false, 100000);
    writer.SetAudioOptions(true, audio_codec, 48000, 2, LAYOUT_STEREO, 128000);
    writer.PrepareStreams();
    if (!raw_video) {
        writer.SetOption(VIDEO_STREAM, "allow_b_frames", "true");
        writer.SetOption(VIDEO_STREAM, "max_b_frames", "2");
    }
    writer.Open();
    for (int n = 1; n <= 12; ++n) {
        auto frame = std::make_shared<Frame>(n, 64, 64, "red", 2000, 2);
        frame->SampleRate(48000);
        frame->ChannelsLayout(LAYOUT_STEREO);
        frame->AddAudioSilence(2000);
        writer.WriteFrame(frame);
    }
    writer.Close();
    AVFormatContext* input = nullptr;
    REQUIRE(avformat_open_input(&input, output.c_str(), nullptr, nullptr) == 0);
    REQUIRE(avformat_find_stream_info(input, nullptr) >= 0);
    int video_packets = 0, audio_packets = 0;
    AVPacket packet = {};
    while (av_read_frame(input, &packet) >= 0) {
        const auto type = input->streams[packet.stream_index]->codecpar->codec_type;
        video_packets += type == AVMEDIA_TYPE_VIDEO;
        audio_packets += type == AVMEDIA_TYPE_AUDIO;
        av_packet_unref(&packet);
    }
    avformat_close_input(&input);
    CHECK(video_packets == 12);
    if (raw_video) CHECK(audio_packets * 1024 >= 24000);
}

TEST_CASE("Writer failure rolls back open state and destruction finalizes output", "[ffmpegwriter][lifecycle]")
{
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto missing = directory.filePath("missing/output.avi").toStdString();
    FFmpegWriter failed(missing);
    failed.SetVideoOptions(true, "rawvideo", Fraction(24, 1), 64, 64,
                           Fraction(1, 1), false, false, 100000);
    REQUIRE_THROWS(failed.Open());
    CHECK_FALSE(failed.IsOpen());
    REQUIRE_NOTHROW(failed.Close());
    REQUIRE_NOTHROW(failed.Close());
    REQUIRE(QDir().mkpath(directory.filePath("missing")));
    REQUIRE_NOTHROW(failed.Open());
    CHECK(failed.IsOpen());
    CHECK(failed.info.vcodec == "rawvideo");
    failed.WriteFrame(std::make_shared<Frame>(1, 64, 64, "blue"));
    failed.Close();

    const auto output = directory.filePath("abandoned.avi").toStdString();
    const auto aborted_export = [&] {
        FFmpegWriter writer(output);
        writer.SetVideoOptions(true, "rawvideo", Fraction(24, 1), 64, 64,
                               Fraction(1, 1), false, false, 100000);
        writer.Open();
        writer.WriteFrame(std::make_shared<Frame>(1, 64, 64, "red"));
        throw std::runtime_error("export interrupted");
    };
    REQUIRE_THROWS_WITH(aborted_export(), "export interrupted");
    FFmpegReader reader(output);
    REQUIRE_NOTHROW(reader.Open());
    CHECK(reader.GetFrame(1)->GetImage()->pixelColor(32, 32).red() > 240);
    reader.Close();
}

TEST_CASE("Partial audio initialization is released before retry", "[ffmpegwriter][lifecycle]")
{
    if (!avcodec_find_encoder_by_name("aac")) return;
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    FFmpegWriter writer(directory.filePath("audio.mp4").toStdString());
    writer.SetAudioOptions(true, "aac", 12345, 2, LAYOUT_STEREO, 128000);
    REQUIRE_THROWS(writer.Open());
    CHECK_FALSE(writer.IsOpen());
    writer.SetAudioOptions(true, "aac", 48000, 2, LAYOUT_STEREO, 128000);
    REQUIRE_NOTHROW(writer.Open());
    REQUIRE_NOTHROW(writer.Close());
}

TEST_CASE("Overlapping writers keep their muxing presets independent", "[ffmpegwriter][lifecycle]")
{
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto first_path = directory.filePath("first.mp4").toStdString();
    const auto second_path = directory.filePath("second.mp4").toStdString();
    FFmpegWriter first(first_path), second(second_path);
    for (auto* writer : {&first, &second}) {
        writer->SetVideoOptions(true, "mpeg4", Fraction(24, 1), 64, 64,
                                Fraction(1, 1), false, false, 100000);
        writer->PrepareStreams();
    }
    first.SetOption(VIDEO_STREAM, "muxing_preset", "mp4_faststart");
    second.SetOption(VIDEO_STREAM, "muxing_preset", "mp4_fragmented");
    first.Open();
    second.Open();
    auto frame = std::make_shared<Frame>(1, 64, 64, "red");
    for (int n = 0; n < 216; ++n) {
        first.WriteFrame(frame);
        second.WriteFrame(frame);
    }
    first.Close();
    second.Close();
    std::ifstream first_file(first_path, std::ios::binary), second_file(second_path, std::ios::binary);
    const std::string first_bytes((std::istreambuf_iterator<char>(first_file)), {});
    const std::string second_bytes((std::istreambuf_iterator<char>(second_file)), {});
    CHECK(first_bytes.find("moof") == std::string::npos);
    CHECK(second_bytes.find("moof") != std::string::npos);
}

TEST_CASE("Writer close releases conversion storage and can be repeated", "[ffmpegwriter][cleanup]")
{
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const auto codec = GENERATE("rawvideo", "mpeg4");
    for (int pass = 0; pass < 3; ++pass) {
        const auto path = directory.filePath(QString("cleanup-%1.avi").arg(pass)).toStdString();
        FFmpegWriter writer(path);
        writer.SetVideoOptions(true, codec, Fraction(24, 1), 318, 180,
                               Fraction(1, 1), false, false, 1000000);
        writer.Open();
        writer.WriteFrame(std::make_shared<Frame>(1, 318, 180, "red"));
        writer.Close();
        REQUIRE_FALSE(writer.IsOpen());
        REQUIRE_NOTHROW(writer.Close());
        FFmpegReader reader(path);
        reader.Open();
        CHECK(reader.GetFrame(1)->GetImage()->pixelColor(317, 179).red() > 240);
        reader.Close();
    }
    FFmpegWriter unopened(directory.filePath("unopened.avi").toStdString());
    REQUIRE_NOTHROW(unopened.Close());
    REQUIRE_NOTHROW(unopened.Close());
}

TEST_CASE("Writer accepts changing input dimensions and row strides",
          "[libopenshot][ffmpegwriter][dimensions]")
{
	QTemporaryDir directory;
	REQUIRE(directory.isValid());
	const std::string path = directory.filePath("dimensions.avi").toStdString();
	FFmpegWriter writer(path);
	writer.SetVideoOptions(true, "rawvideo", Fraction(30, 1), 320, 180,
	                       Fraction(1, 1), false, false, 1000000);
	writer.Open();
	// Shrink, grow, and change only the stride. A padded external QImage
	// catches assumptions that every RGBA row is width * 4 bytes long.
	std::vector<std::vector<unsigned char>> buffers;
	buffers.reserve(4);
	const std::vector<std::pair<int, int>> sizes = {{640, 360}, {160, 90}, {800, 450}, {800, 450}};
	for (size_t index = 0; index < sizes.size(); ++index) {
		const int width = sizes[index].first, height = sizes[index].second;
		const int stride = width * 4 + (index == 3 ? 64 : 0);
		buffers.emplace_back(stride * height);
		auto image = std::make_shared<QImage>(buffers.back().data(), width, height, stride, QImage::Format_RGBA8888);
		image->fill(index % 2 ? Qt::blue : Qt::red);
		if (index == 3) {
			QPainter painter(image.get());
			painter.fillRect(0, 0, width, height / 2, Qt::red);
		}
		auto frame = std::make_shared<Frame>(index + 1, width, height, "black");
		frame->AddImage(image);
		writer.WriteFrame(frame);
	}
	writer.Close();
	FFmpegReader reader(path);
	reader.Open();
	for (int number = 1; number <= 4; ++number) {
		auto frame = reader.GetFrame(number);
		REQUIRE(frame->GetWidth() == 320);
		REQUIRE(frame->GetHeight() == 180);
		const auto* pixel = frame->GetPixels(91) + 4 * 160;
		CHECK(pixel[0] == Approx(number % 2 ? 255 : 0).margin(10));
		CHECK(pixel[1] < 10);
		CHECK(pixel[2] == Approx(number % 2 ? 0 : 255).margin(10));
	}
	reader.Close();
}

TEST_CASE("Hardware encoder uploads preserve surface format",
          "[libopenshot][ffmpegwriter][hardware]")
{
#if USE_HW_ACCEL && (defined(__APPLE__) || defined(__linux__) || defined(_WIN32))
#ifdef __APPLE__
	const char* codec = "h264_videotoolbox";
	const AVHWDeviceType device_type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#else
	const char* codec = "h264_nvenc";
	const AVHWDeviceType device_type = AV_HWDEVICE_TYPE_CUDA;
#endif
	if (!FFmpegWriter::IsValidCodec(codec)) {
		WARN("Skipping hardware encoder test: encoder not compiled: " << codec);
		return;
	}
	AVBufferRef* device = nullptr;
	const int device_result = av_hwdevice_ctx_create(&device, device_type, nullptr, nullptr, 0);
	av_buffer_unref(&device);
	if (device_result < 0) {
		WARN("Skipping hardware encoder test: device unavailable: " << codec);
		return;
	}
	// A device context alone does not guarantee an available encoding session
	// (for example, VideoToolbox can report that its encoder is unavailable).
	const AVCodec* encoder = avcodec_find_encoder_by_name(codec);
	AVCodecContext* probe = avcodec_alloc_context3(encoder);
	REQUIRE(probe != nullptr);
	probe->width = 320;
	probe->height = 240;
	probe->time_base = AVRational{1, 24};
	probe->pix_fmt = AV_PIX_FMT_NV12;
	probe->bit_rate = 1000000;
	const int encoder_result = avcodec_open2(probe, encoder, nullptr);
	avcodec_free_context(&probe);
	if (encoder_result < 0) {
		WARN("Skipping hardware encoder test: encoding session unavailable: " << codec
		     << " (FFmpeg error " << encoder_result << ")");
		return;
	}
	QTemporaryDir directory;
	REQUIRE(directory.isValid());
	const std::string path = directory.filePath("hardware.mp4").toStdString();
	FFmpegWriter writer(path);
	writer.SetVideoOptions(true, codec, Fraction(24, 1), 320, 240,
	                       Fraction(1, 1), false, false, 1000000);
	writer.Open();
	for (int number = 1; number <= 12; ++number)
		writer.WriteFrame(std::make_shared<Frame>(number, 320, 240, "red"));
	writer.Close();

	FFmpegReader reader(path);
	reader.Open();
	auto decoded = reader.GetFrame(6);
	REQUIRE(decoded->GetWidth() == 320);
	REQUIRE(decoded->GetHeight() == 240);
	const unsigned char* pixel = decoded->GetPixels(120) + 4 * 160;
	CHECK(pixel[0] > 200);
	CHECK(pixel[1] < 40);
	CHECK(pixel[2] < 40);
	reader.Close();
#else
	WARN("Skipping hardware encoder test: hardware encoding not enabled on this platform");
#endif
}

TEST_CASE("Raw video export preserves all color planes and frame ownership",
          "[libopenshot][ffmpegwriter][rawvideo]")
{
	const int width = GENERATE(64, 1080);
	QTemporaryDir directory;
	REQUIRE(directory.isValid());
	// NUT uses a different stream time base from the codec's frame rate.
	const auto filename = GENERATE("raw.avi", "raw.nut");
	const std::string path = directory.filePath(filename).toStdString();
	// Multiple frames and repeated exports exercise packet/frame cleanup.
	for (int pass = 0; pass < 2; ++pass) {
		FFmpegWriter writer(path);
		writer.SetVideoOptions(true, "rawvideo", Fraction(30, 1), width, 64,
		                       Fraction(1, 1), false, false, 1000000);
		writer.Open();
		for (int number = 1; number <= 3; ++number) {
			auto frame = std::make_shared<Frame>(number, width, 64, number == 2 ? "blue" : "red");
			writer.WriteFrame(frame);
		}
		writer.Close();

		AVFormatContext* input = nullptr;
		REQUIRE(avformat_open_input(&input, path.c_str(), nullptr, nullptr) == 0);
		std::unique_ptr<AVFormatContext, void(*)(AVFormatContext*)> input_guard(
			input, [](AVFormatContext* context) { avformat_close_input(&context); });
		REQUIRE(avformat_find_stream_info(input, nullptr) >= 0);
		AVStream* stream = first_video_stream(input);
		REQUIRE(stream != nullptr);
		AVPacket packet = {};
		int packets = 0;
		while (av_read_frame(input, &packet) >= 0) {
			if (packet.stream_index == stream->index) {
				CHECK(packet.size == width * 64 * 3 / 2); // Complete YUV420P image
				CHECK(packet.pts * av_q2d(stream->time_base) == Approx(packets / 30.0).margin(0.00001));
				++packets;
			}
			av_packet_unref(&packet);
		}
		CHECK(packets == 3);
		input_guard.reset();

		// NUT's reported duration omits the final frame interval in this FFmpeg
		// version; verify its packets above and use AVI for reader round trips.
		if (std::string(filename) == "raw.nut") continue;
		FFmpegReader reader(path);
		reader.Open();
		CHECK(reader.info.video_length == 3);
		for (int number = 1; number <= 3; ++number) {
			auto frame = reader.GetFrame(number);
			REQUIRE(frame->GetWidth() == width);
			REQUIRE(frame->GetHeight() == 64);
			const QColor color = frame->GetImage()->pixelColor(width - 1, 63);
			CHECK(color.green() < 10);
			CHECK(color.red() == Approx(number == 2 ? 0 : 255).margin(10));
			CHECK(color.blue() == Approx(number == 2 ? 255 : 0).margin(10));
		}
		reader.Close();
	}
}

TEST_CASE("GIF export copies padded RGB8 rows without a synthetic palette",
          "[libopenshot][ffmpegwriter][padded-gif]")
{
	QTemporaryDir directory;
	REQUIRE(directory.isValid());
	const std::string path = directory.filePath("padded.gif").toStdString();
	FFmpegWriter writer(path);
	writer.SetVideoOptions(true, "gif", Fraction(25, 1), 1080, 32,
		Fraction(1, 1), false, false, 1000000);
	writer.Open();
	for (int number = 1; number <= 3; ++number)
		writer.WriteFrame(std::make_shared<Frame>(number, 1080, 32, "red"));
	writer.Close();
	FFmpegReader reader(path);
	reader.Open();
	auto frame = reader.GetFrame(1);
	REQUIRE(frame->GetWidth() == 1080);
	REQUIRE(frame->GetHeight() == 32);
	const QColor color = frame->GetImage()->pixelColor(1079, 31);
	CHECK(color.red() > 230);
	CHECK(color.green() < 20);
	CHECK(color.blue() < 20);
	reader.Close();
}

TEST_CASE( "Webm", "[libopenshot][ffmpegwriter]" )
{
	// Reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	/* WRITER ---------------- */
	FFmpegWriter w("Webm-output1.webm");

	// Set options
	w.SetAudioOptions(true, "libvorbis", 44100, 2, LAYOUT_STEREO, 188000);
	w.SetVideoOptions(true, "libvpx", Fraction(24,1), 1280, 720, Fraction(1,1), false, false, 30000000);

	// Open writer
	w.Open();

	// Write some frames
	w.WriteFrame(&r, 24, 50);

	// Close writer & reader
	w.Close();
	r.Close();

	FFmpegReader r1("Webm-output1.webm");
	r1.Open();

	// Verify various settings on new MP4
	CHECK(r1.GetFrame(1)->GetAudioChannelsCount() == 2);
	CHECK(r1.info.fps.num == 24);
	CHECK(r1.info.fps.den == 1);

	// Get a specific frame
	std::shared_ptr<Frame> f = r1.GetFrame(8);

	// Get the image data for row 500
	const unsigned char* pixels = f->GetPixels(500);
	int pixel_index = 112 * 4; // pixel 112 (4 bytes per pixel)

	// Check image properties on scanline 10, pixel 112
	CHECK((int)pixels[pixel_index] == Approx(23).margin(7));
	CHECK((int)pixels[pixel_index + 1] == Approx(23).margin(7));
	CHECK((int)pixels[pixel_index + 2] == Approx(23).margin(7));
	CHECK((int)pixels[pixel_index + 3] == Approx(255).margin(7));
}

TEST_CASE( "Options_Overloads", "[libopenshot][ffmpegwriter]" )
{
	// Reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	/* WRITER ---------------- */
	FFmpegWriter w("Options_Overloads-output1.mp4");

	// Set options
	w.SetAudioOptions("aac", 48000, 192000);
	w.SetVideoOptions("libx264", 1280, 720, Fraction(30,1), 5000000);

	// Open writer
	w.Open();

	// Write some frames
	w.WriteFrame(&r, 24, 50);

	// Close writer & reader
	w.Close();
	r.Close();

	FFmpegReader r1("Options_Overloads-output1.mp4");
	r1.Open();

	// Verify implied settings
	CHECK(r1.info.has_audio == true);
	CHECK(r1.info.has_video == true);

	CHECK(r1.GetFrame(1)->GetAudioChannelsCount() == 2);
	CHECK(r1.info.channel_layout == LAYOUT_STEREO);

	CHECK(r1.info.pixel_ratio.num == 1);
	CHECK(r1.info.pixel_ratio.den == 1);
	CHECK_FALSE(r1.info.interlaced_frame);
	CHECK(r1.info.top_field_first == true);
}


TEST_CASE( "DisplayInfo", "[libopenshot][ffmpegwriter]" )
{
	// Reader
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader r(path.str());
	r.Open();

	/* WRITER ---------------- */
	FFmpegWriter w("DisplayInfo-output1.webm");

	// Set options
	w.SetAudioOptions(true, "libvorbis", 44100, 2, LAYOUT_STEREO, 188000);
	w.SetVideoOptions(
		true, "libvpx",
		Fraction(24,1),
		1280, 720,
		Fraction(1,1),
		false, false,
		30000000);

	// Open writer
	w.Open();

	std::string expected(
		R"(----------------------------
----- File Information -----
----------------------------
--> Has Video: true
--> Has Audio: true
--> Has Single Image: false
--> Duration: 0.00 Seconds
--> File Size: 0.00 MB
----------------------------
----- Video Attributes -----
----------------------------
--> Width: 1280
--> Height: 720
--> Pixel Format: -1
--> Frames Per Second: 24.00 (24/1)
--> Video Bit Rate: 30000 kb/s
--> Pixel Ratio: 1.00 (1/1)
--> Display Aspect Ratio: 1.78 (16/9)
--> Video Codec: libvpx
--> Video Length: 0 Frames
--> Video Stream Index: -1
--> Video Timebase: 0.04 (1/24)
--> Interlaced: false
--> Interlaced: Top Field First: false
----------------------------
----- Audio Attributes -----
----------------------------
--> Audio Codec: libvorbis
--> Audio Bit Rate: 188 kb/s
--> Sample Rate: 44100 Hz
--> # of Channels: 2
--> Channel Layout: 3
--> Audio Stream Index: -1
--> Audio Timebase: 1.00 (1/1)
----------------------------)");

	// Store the DisplayInfo() text in 'output'
	std::stringstream output;
	w.DisplayInfo(&output);

	w.Close();

	// Compare a [0, expected.size()) substring of output to expected
	CHECK(output.str().substr(0, expected.size()) == expected);
}

TEST_CASE( "Gif", "[libopenshot][ffmpegwriter]" )
{
    // Reader
    std::stringstream path;
    path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";

    // Create Gif Clip
    Clip clip_video(path.str());
    clip_video.Layer(0);
    clip_video.Position(0.0);
    clip_video.Open();

    // Create Timeline w/ 1 Gif Clip (with 0 sample rate, and 0 channels)
    openshot::Timeline t(1280, 720, Fraction(30,1), 0, 0, LAYOUT_MONO);
    t.AddClip(&clip_video);
    t.Open();

    /* WRITER ---------------- */
    FFmpegWriter w("Gif-output1.gif");

    // Set options (no audio options are set)
    w.SetVideoOptions(true, "gif", Fraction(24,1), 1280, 720, Fraction(1,1), false, false, 15000000);

    // Create streams
    w.PrepareStreams();

    // Open writer
    w.Open();

    // Write some frames
    w.WriteFrame(&t, 1, 60);

    // Close writer & reader
    w.Close();
    t.Close();

    FFmpegReader r1("Gif-output1.gif");
    r1.Open();

    // Verify various settings on new Gif
    CHECK(r1.GetFrame(1)->GetAudioChannelsCount() == 0);
    CHECK(r1.GetFrame(1)->GetAudioSamplesCount() == 0);
    CHECK(r1.info.fps.num == 24);
    CHECK(r1.info.fps.den == 1);

    // Close reader
    r1.Close();
}

TEST_CASE( "MP4_30fps_duration_exact_with_b_frames", "[libopenshot][ffmpegwriter][fps]" )
{
	const std::string out_name = "MP4_30fps_duration_exact_with_b_frames.mp4";
	DummyReader reader(Fraction(30, 1), 1280, 720, 48000, 2, 1.0f);
	reader.Open();

	FFmpegWriter writer(out_name);
	writer.SetVideoOptions(true, "mpeg4", Fraction(30, 1), 1280, 720, Fraction(1, 1), false, false, 15000000);
	writer.Open();
	writer.WriteFrame(&reader, 1, 30);
	writer.Close();
	reader.Close();

	AVFormatContext* format_context = nullptr;
	REQUIRE(avformat_open_input(&format_context, out_name.c_str(), nullptr, nullptr) == 0);
	REQUIRE(avformat_find_stream_info(format_context, nullptr) >= 0);
	AVStream* stream = first_video_stream(format_context);
	REQUIRE(stream != nullptr);

	CHECK(stream->r_frame_rate.num == 30);
	CHECK(stream->r_frame_rate.den == 1);
	CHECK(stream->avg_frame_rate.num == 30);
	CHECK(stream->avg_frame_rate.den == 1);
	CHECK(stream->duration == av_rescale_q(30, av_make_q(1, 30), stream->time_base));

	avformat_close_input(&format_context);
}

TEST_CASE( "WriteFrameAt_preserves_sparse_video_timestamps", "[libopenshot][ffmpegwriter][fps]" )
{
	const std::string out_name = "WriteFrameAt_sparse_timestamps.mp4";
	DummyReader reader(Fraction(30, 1), 1280, 720, 0, 0, 1.0f);
	reader.Open();

	FFmpegWriter writer(out_name);
	writer.SetVideoOptions(true, "libx264", Fraction(30, 1), 1280, 720, Fraction(1, 1), false, false, 15000000);
	writer.Open();
	writer.WriteFrameAt(reader.GetFrame(1), 1);
	writer.WriteFrameAt(reader.GetFrame(2), 2);
	writer.WriteFrameAt(reader.GetFrame(3), 10);
	writer.Close();
	reader.Close();

	AVFormatContext* format_context = nullptr;
	REQUIRE(avformat_open_input(&format_context, out_name.c_str(), nullptr, nullptr) == 0);
	REQUIRE(avformat_find_stream_info(format_context, nullptr) >= 0);
	AVStream* stream = first_video_stream(format_context);
	REQUIRE(stream != nullptr);

	CHECK(stream->duration == av_rescale_q(10, av_make_q(1, 30), stream->time_base));

	avformat_close_input(&format_context);
}

TEST_CASE( "SizeOrdering_x264_CRF", "[libopenshot][ffmpegwriter][filesize]" )
{
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader reader(path.str());
	reader.Open();

	auto file_size = [](const std::string& file_path) -> std::streamoff {
		std::ifstream in(file_path, std::ios::binary | std::ios::ate);
		if (!in)
			return -1;
		return in.tellg();
	};

	auto encode = [&](const std::string& out_name, int crf) -> std::streamoff {
		FFmpegWriter w(out_name);
		// Isolate video CRF: audio bitrate must not influence size ordering.
		w.SetAudioOptions(false, "", 48000, 2, LAYOUT_STEREO, 128000);
		w.SetVideoOptions(true, "libx264", Fraction(24,1), 320, 180, Fraction(1,1), false, false, crf);
		w.PrepareStreams();
		w.SetOption(VIDEO_STREAM, "crf", std::to_string(crf));
		w.Open();
		// Keep moving content without encoding a multi-second HD sequence.
		w.WriteFrame(&reader, 1, 32);
		w.Close();
		const auto size = file_size(out_name);
		REQUIRE(size > 0);
		return size;
	};

	const auto low_size = encode("SizeOrdering_x264_CRF_low.mp4", 30);
	const auto med_size = encode("SizeOrdering_x264_CRF_med.mp4", 23);
	const auto high_size = encode("SizeOrdering_x264_CRF_high.mp4", 20);

	CHECK(low_size < med_size);
	CHECK(med_size < high_size);

	reader.Close();
}

TEST_CASE( "SizeOrdering_vp9_CRF", "[libopenshot][ffmpegwriter][filesize]" )
{
	std::stringstream path;
	path << TEST_MEDIA_PATH << "sintel_trailer-720p.mp4";
	FFmpegReader reader(path.str());
	reader.Open();

	auto file_size = [](const std::string& file_path) -> std::streamoff {
		std::ifstream in(file_path, std::ios::binary | std::ios::ate);
		if (!in)
			return -1;
		return in.tellg();
	};

	auto encode = [&](const std::string& out_name, int crf) -> std::streamoff {
		FFmpegWriter w(out_name);
		w.SetAudioOptions(false, "", 48000, 2, LAYOUT_STEREO, 128000);
		w.SetVideoOptions(true, "libvpx-vp9", Fraction(24,1), 320, 180, Fraction(1,1), false, false, crf);
		w.PrepareStreams();
		w.SetOption(VIDEO_STREAM, "crf", std::to_string(crf));
		w.Open();
		// Enough motion for distinct VP9 sizes; eight frames can tie.
		w.WriteFrame(&reader, 1, 32);
		w.Close();
		const auto size = file_size(out_name);
		REQUIRE(size > 0);
		return size;
	};

	const auto low_size = encode("SizeOrdering_vp9_CRF_low.webm", 46);
	const auto med_size = encode("SizeOrdering_vp9_CRF_med.webm", 34);
	const auto high_size = encode("SizeOrdering_vp9_CRF_high.webm", 26);

	CHECK(low_size < med_size);
	CHECK(med_size < high_size);

	reader.Close();
}

TEST_CASE("AAC export preserves delayed packet timestamps through flush",
          "[libopenshot][ffmpegwriter][audio-timestamps]")
{
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    const std::string path = directory.filePath("aac.mp4").toStdString();
    const Fraction fps(30000, 1001);
    const int source_rate = GENERATE(48000, 44100);
    FFmpegWriter writer(path);
    writer.SetVideoOptions(true, "libx264", fps, 16, 16, Fraction(1, 1), false, false, 100000);
    writer.SetAudioOptions(true, "aac", 48000, 2, LAYOUT_STEREO, 160000);
    writer.Open();
    int total_samples = 0;
    for (int number = 1; number <= 230; ++number) {
        const int samples = Frame::GetSamplesPerFrame(number, fps, source_rate, 2);
        auto frame = std::make_shared<Frame>(number, 16, 16, "red", samples, 2);
        frame->SampleRate(source_rate);
        frame->ChannelsLayout(LAYOUT_STEREO);
        frame->AddAudioSilence(samples);
        writer.WriteFrame(frame);
        total_samples += samples;
    }
    writer.Close();
    AVFormatContext* input = nullptr;
    REQUIRE(avformat_open_input(&input, path.c_str(), nullptr, nullptr) == 0);
    std::unique_ptr<AVFormatContext, void(*)(AVFormatContext*)> guard(
        input, [](AVFormatContext* context) { avformat_close_input(&context); });
    REQUIRE(avformat_find_stream_info(input, nullptr) >= 0);
    const int index = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    REQUIRE(index >= 0);
    AVStream* stream = input->streams[index];
    AVPacket packet = {};
    int count = 0;
    int64_t previous = AV_NOPTS_VALUE;
    while (av_read_frame(input, &packet) >= 0) {
        if (packet.stream_index == index) {
            REQUIRE(packet.dts != AV_NOPTS_VALUE);
            CHECK(packet.pts == packet.dts);
            const int64_t sample_dts = av_rescale_q(packet.dts, stream->time_base, AVRational{1, 48000});
            if (count) CHECK(sample_dts - previous == 1024);
            else CHECK(sample_dts == -1024); // AAC encoder priming
            previous = sample_dts;
            ++count;
        }
        av_packet_unref(&packet);
    }
    const int64_t expected_samples = av_rescale(total_samples, 48000, source_rate);
    CHECK(count == (expected_samples + 1023) / 1024 + 1);
    // MP4 edit-list durations round to milliseconds (48 samples). Rate
    // conversion can also retain a short filter tail in the resampler.
    CHECK(av_rescale_q(stream->duration, stream->time_base, AVRational{1, 48000})
          == Approx(expected_samples).margin(source_rate == 48000 ? 48 : 96));
}

TEST_CASE( "Mono audio export keeps full level and loud samples",
           "[libopenshot][ffmpegwriter][audio]" )
{
	QTemporaryDir temp_dir;
	REQUIRE(temp_dir.isValid());
	const std::string path = temp_dir.filePath("mono-to-stereo.wav").toStdString();

	CacheMemory cache;
	const Fraction fps(30, 1);
	for (int number = 1; number <= 10; ++number) {
		const int samples = Frame::GetSamplesPerFrame(number, fps, 48000, 1);
		auto frame = std::make_shared<Frame>(number, 1, 1, "#000000", samples, 1);
		frame->SampleRate(48000);
		frame->ChannelsLayout(LAYOUT_MONO);
		std::vector<float> buffer(samples, 1.5f);
		frame->AddAudio(true, 0, 0, buffer.data(), samples, 1.0f);
		cache.Add(frame);
	}
	DummyReader reader(fps, 1, 1, 48000, 1, 10.0 / fps.ToDouble(), &cache);
	reader.info.has_audio = true;
	reader.info.channel_layout = LAYOUT_MONO;
	reader.Open();

	FFmpegWriter writer(path);
	writer.SetAudioOptions(true, "pcm_f32le", 48000, 2, LAYOUT_STEREO, 3072000);
	writer.Open();
	writer.WriteFrame(&reader, 1, 10);
	writer.Close();
	reader.Close();

	// Mono is copied to both sides at full level, and float output is not clipped
	FFmpegReader result(path);
	result.Open();
	REQUIRE(result.info.channels == 2);
	auto frame = result.GetFrame(5);
	const int middle = frame->GetAudioSamplesCount() / 2;
	CHECK(frame->GetAudioSample(0, middle, 1.0) == Approx(1.5f).margin(0.001f));
	CHECK(frame->GetAudioSample(1, middle, 1.0) == Approx(1.5f).margin(0.001f));
	result.Close();
}
