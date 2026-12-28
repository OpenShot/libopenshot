/**
 * @file
 * @brief Unit tests for Mask effect behavior and reader compatibility
 */

// Copyright (c) 2008-2026 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

#include <QColor>
#include <QDir>
#include <QImage>

#include "Clip.h"
#include "Frame.h"
#include "effects/Mask.h"
#include "QtImageReader.h"
#include "openshot_catch.h"

using namespace openshot;

static std::string temp_png_path(const std::string& base) {
	std::stringstream path;
	path << QDir::tempPath().toStdString() << "/libopenshot_" << base << "_"
		 << getpid() << "_" << rand() << ".png";
	return path.str();
}

static std::string create_mask_png(const std::vector<int>& gray_values) {
	const std::string path = temp_png_path("mask_effect");
	QImage mask(static_cast<int>(gray_values.size()), 1, QImage::Format_RGBA8888_Premultiplied);
	for (size_t i = 0; i < gray_values.size(); ++i) {
		const int gray = gray_values[i];
		mask.setPixelColor(static_cast<int>(i), 0, QColor(gray, gray, gray, 255));
	}
	REQUIRE(mask.save(QString::fromStdString(path)));
	return path;
}

TEST_CASE("Mask applies alpha from reader source", "[effect][mask_effect]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(255, 0, 0, 255));
	image->setPixelColor(1, 0, QColor(255, 0, 0, 255));

	const std::string mask_path = create_mask_png({255, 0});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.brightness = Keyframe(0.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.GetFrame(frame, 1);

	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 0);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 255);
}

TEST_CASE("Mask invert flips reader mask alpha mapping", "[effect][mask_effect][invert]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(255, 0, 0, 255));
	image->setPixelColor(1, 0, QColor(255, 0, 0, 255));

	const std::string mask_path = create_mask_png({255, 0});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.mask_invert = true;
	mask.brightness = Keyframe(0.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.GetFrame(frame, 1);

	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 255);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 0);
}

TEST_CASE("Mask replace_image emits grayscale values", "[effect][mask_effect][replace]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	frame->GetImage()->fill(QColor(10, 20, 30, 255));

	const std::string mask_path = create_mask_png({255, 0});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.replace_image = true;
	mask.brightness = Keyframe(0.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.GetFrame(frame, 1);
	auto px0 = out->GetImage()->pixelColor(0, 0);
	auto px1 = out->GetImage()->pixelColor(1, 0);

	CHECK(px0.red() == px0.green());
	CHECK(px0.green() == px0.blue());
	CHECK(px1.red() == px1.green());
	CHECK(px1.green() == px1.blue());
	CHECK(px0.alpha() == px0.red());
	CHECK(px1.alpha() == px1.red());
}

TEST_CASE("Mask maximum contrast keeps a narrow transition band", "[effect][mask_effect][contrast]") {
	auto frame = std::make_shared<Frame>(1, 3, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(255, 0, 0, 255));
	image->setPixelColor(1, 0, QColor(255, 0, 0, 255));
	image->setPixelColor(2, 0, QColor(255, 0, 0, 255));

	const std::string mask_path = create_mask_png({128, 129, 134});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.brightness = Keyframe(0.0);
	mask.contrast = Keyframe(20.0);

	auto out = mask.GetFrame(frame, 1);

	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 127);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 87);
	CHECK(out->GetImage()->pixelColor(2, 0).alpha() == 0);
}

TEST_CASE("Mask accepts legacy reader json field", "[effect][mask_effect][json]") {
	const std::string mask_path = create_mask_png({128});
	QtImageReader reader(mask_path);

	Json::Value root;
	root["reader"] = reader.JsonValue();
	root["brightness"] = Keyframe(0.0).JsonValue();
	root["contrast"] = Keyframe(0.0).JsonValue();

	Mask mask;
	mask.SetJsonValue(root);

	REQUIRE(mask.Reader() != nullptr);
	CHECK(mask.JsonValue().isMember("mask_reader"));
	CHECK(mask.JsonValue()["mask_reader"]["type"].asString() == "QtImageReader");
}

TEST_CASE("Mask legacy start and end json load into base trim", "[effect][mask_effect][json][timing]") {
	Json::Value root;
	root["start"] = 0.5;
	root["end"] = 1.25;
	root["brightness"] = Keyframe(0.0).JsonValue();
	root["contrast"] = Keyframe(0.0).JsonValue();

	Mask mask;
	mask.SetJsonValue(root);

	CHECK(mask.Start() == Approx(0.5).margin(0.00001));
	CHECK(mask.End() == Approx(1.25).margin(0.00001));
	CHECK(mask.JsonValue()["start"].asDouble() == Approx(0.5).margin(0.00001));
	CHECK(mask.JsonValue()["end"].asDouble() == Approx(1.25).margin(0.00001));
}

TEST_CASE("Mask fade_audio_hint json and properties round-trip", "[effect][mask_effect][json][audio]") {
	Mask mask;
	mask.fade_audio_hint = true;

	const Json::Value json = mask.JsonValue();
	CHECK(json["fade_audio_hint"].asBool());

	Mask loaded;
	loaded.SetJsonValue(json);
	CHECK(loaded.fade_audio_hint);

	const Json::Value properties = openshot::stringToJson(loaded.PropertiesJSON(1));
	CHECK(properties["fade_audio_hint"]["value"].asBool());
}

TEST_CASE("Mask fade_audio_hint defaults to false when omitted", "[effect][mask_effect][json][audio][default]") {
	Mask mask;
	mask.SetJsonValue(Json::Value(Json::objectValue));

	CHECK_FALSE(mask.fade_audio_hint);
}

TEST_CASE("Mask ProcessFrame brightness 1.0 fully clears output", "[effect][mask_effect][process][brightness]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(255, 10, 10, 255));
	image->setPixelColor(1, 0, QColor(255, 10, 10, 255));

	const std::string mask_path = create_mask_png({255, 255});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.brightness = Keyframe(1.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.ProcessFrame(frame, 1);
	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 0);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 0);
}

TEST_CASE("Mask ProcessFrame honors invert mask property", "[effect][mask_effect][process][invert]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(80, 40, 20, 255));
	image->setPixelColor(1, 0, QColor(80, 40, 20, 255));

	const std::string mask_path = create_mask_png({255, 0});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.mask_invert = true;
	mask.brightness = Keyframe(0.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.ProcessFrame(frame, 1);
	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 255);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 0);
}

TEST_CASE("Mask ProcessFrame brightness -1.0 keeps output opaque", "[effect][mask_effect][process][brightness]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(20, 200, 20, 255));
	image->setPixelColor(1, 0, QColor(20, 200, 20, 255));

	const std::string mask_path = create_mask_png({0, 0});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.brightness = Keyframe(-1.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.ProcessFrame(frame, 1);
	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 255);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 255);
}

TEST_CASE("Mask ProcessFrame brightness 1.0 ignores gray mask and still clears", "[effect][mask_effect][process][brightness]") {
	auto frame = std::make_shared<Frame>(1, 2, 1, "#000000");
	auto image = frame->GetImage();
	image->setPixelColor(0, 0, QColor(180, 80, 30, 255));
	image->setPixelColor(1, 0, QColor(180, 80, 30, 255));

	const std::string mask_path = create_mask_png({128, 128});
	Mask mask;
	mask.Reader(new QtImageReader(mask_path));
	mask.brightness = Keyframe(1.0);
	mask.contrast = Keyframe(0.0);

	auto out = mask.ProcessFrame(frame, 1);
	CHECK(out->GetImage()->pixelColor(0, 0).alpha() == 0);
	CHECK(out->GetImage()->pixelColor(1, 0).alpha() == 0);
}

TEST_CASE("Mask skips oversized generated masks without writing past the frame", "[effect][mask_effect]") {
	struct OversizedSource : Mask {
		std::shared_ptr<QImage> TrackedObjectMask(std::shared_ptr<QImage>, int64_t) const override {
			auto image = std::make_shared<QImage>(128, 129, QImage::Format_RGBA8888_Premultiplied);
			image->fill(Qt::white);
			return image;
		}
	};

	Clip clip;
	OversizedSource source;
	source.Id("oversized");
	Mask mask;
	mask.MaskSourceId(source.Id());
	clip.AddEffect(&source);
	clip.AddEffect(&mask);

	// The overrun lives in the CPU pixel loop, so keep this frame off the GPU path.
	struct CpuBackend {
		const QByteArray previous = qgetenv("OPENSHOT_RENDER_BACKEND");
		const bool was_set = qEnvironmentVariableIsSet("OPENSHOT_RENDER_BACKEND");
		CpuBackend() { qputenv("OPENSHOT_RENDER_BACKEND", "cpu"); }
		~CpuBackend() {
			if (was_set) qputenv("OPENSHOT_RENDER_BACKEND", previous);
			else qunsetenv("OPENSHOT_RENDER_BACKEND");
		}
	} cpu_backend;

	// Back the 128-row frame with an extra guard row to detect overruns safely.
	std::vector<unsigned char> storage(128 * 129 * 4, 255);
	auto frame = std::make_shared<Frame>();
	frame->AddImage(std::make_shared<QImage>(storage.data(), 128, 128, QImage::Format_RGBA8888_Premultiplied));
	mask.GetFrame(frame, 1);
	CHECK(storage.back() == 255);
	CHECK(storage.front() == 255);
}

TEST_CASE("Concurrent still mask requests keep each requested size", "[effect][mask_effect]") {
	struct ReaderMask : Mask {
		using EffectBase::ResolveReaderMaskImage;
	};
	const auto path = create_mask_png({0, 255});
	ReaderMask mask;
	mask.MaskReader(new QtImageReader(path));
	int failures = 0;
	#pragma omp parallel for num_threads(4) reduction(+:failures)
	for (int i = 0; i < 4096; ++i) {
		const QSize size(64 + i % 3, 72 + i % 5);
		auto image = mask.ResolveReaderMaskImage(size.width(), size.height(), 1);
		if (!image || image->size() != size)
			++failures;
	}
	CHECK(failures == 0);
	std::remove(path.c_str());
}

TEST_CASE("Clearing a still mask during requests never crashes", "[effect][mask_effect]") {
	struct ReaderMask : Mask {
		using EffectBase::ResolveReaderMaskImage;
	};
	const auto path = create_mask_png({0, 255});
	ReaderMask mask;
	mask.MaskReader(new QtImageReader(path));
	int failures = 0;
	#pragma omp parallel for num_threads(4) reduction(+:failures)
	for (int i = 0; i < 4096; ++i) {
		// Some requests swap or clear the mask source while others read it
		if (i % 16 == 0) {
			mask.MaskReader(nullptr);
			continue;
		}
		if (i % 16 == 8) {
			mask.MaskReader(new QtImageReader(path));
			continue;
		}
		const QSize size(64 + i % 3, 72 + i % 5);
		auto image = mask.ResolveReaderMaskImage(size.width(), size.height(), 1);
		// No mask is fine while it is cleared; a wrong-sized one never is
		if (image && image->size() != size)
			++failures;
	}
	CHECK(failures == 0);
	mask.MaskReader(nullptr);
	std::remove(path.c_str());
}
