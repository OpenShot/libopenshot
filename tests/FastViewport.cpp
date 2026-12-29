/**
 * @file
 * @brief Unit tests for the fast viewport (building only the visible part of a still image)
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2026 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "openshot_catch.h"

#include "Clip.h"
#include "Frame.h"
#include "QtImageReader.h"
#include "Settings.h"
#include "Timeline.h"
#include "effects/Blur.h"
#include "effects/Brightness.h"
#include "effects/Mask.h"

#include <QColor>
#include <QImage>
#include <QTemporaryDir>

#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>

using namespace openshot;

namespace {

// These tests compare pixels, so keep every render on the CPU
struct CpuBackend {
	const QByteArray previous = qgetenv("OPENSHOT_RENDER_BACKEND");
	const bool was_set = qEnvironmentVariableIsSet("OPENSHOT_RENDER_BACKEND");
	CpuBackend() { qputenv("OPENSHOT_RENDER_BACKEND", "cpu"); }
	~CpuBackend() {
		if (was_set) qputenv("OPENSHOT_RENDER_BACKEND", previous);
		else qunsetenv("OPENSHOT_RENDER_BACKEND");
	}
};

// Turn the fast viewport on or off for one scope
// These tests use small images, so the size at which it starts is lowered too
struct ViewportSetting {
	const bool previous = Settings::Instance()->FAST_VIEWPORT;
	const int previous_min_pixels = Settings::Instance()->FAST_VIEWPORT_MIN_PIXELS;
	explicit ViewportSetting(bool enabled) {
		Settings::Instance()->FAST_VIEWPORT = enabled;
		Settings::Instance()->FAST_VIEWPORT_MIN_PIXELS = 0;
	}
	~ViewportSetting() {
		Settings::Instance()->FAST_VIEWPORT = previous;
		Settings::Instance()->FAST_VIEWPORT_MIN_PIXELS = previous_min_pixels;
	}
};

// A smooth picture: easy to compare between two ways of scaling it
std::string SmoothImage(const QTemporaryDir& dir, int size) {
	QImage image(size, size, QImage::Format_RGBA8888_Premultiplied);
	for (int y = 0; y < size; ++y)
		for (int x = 0; x < size; ++x)
			image.setPixelColor(x, y, QColor(255 * x / size, 255 * y / size, 255 * (x + y) / (2 * size)));
	const QString path = dir.filePath(QString("smooth-%1.png").arg(size));
	REQUIRE(image.save(path));
	return path.toStdString();
}

// A black and white checkerboard with hard edges
std::string CheckerImage(const QTemporaryDir& dir, int size, int square) {
	QImage image(size, size, QImage::Format_RGBA8888_Premultiplied);
	for (int y = 0; y < size; ++y)
		for (int x = 0; x < size; ++x)
			image.setPixelColor(x, y, ((x / square + y / square) % 2) ? QColor(Qt::white) : QColor(Qt::black));
	const QString path = dir.filePath("checker.png");
	REQUIRE(image.save(path));
	return path.toStdString();
}

// A left to right wipe: black on the left, white on the right
std::string WipeImage(const QTemporaryDir& dir) {
	QImage image(256, 16, QImage::Format_RGBA8888_Premultiplied);
	for (int y = 0; y < image.height(); ++y)
		for (int x = 0; x < image.width(); ++x)
			image.setPixelColor(x, y, QColor(x, x, x));
	const QString path = dir.filePath("wipe.png");
	REQUIRE(image.save(path));
	return path.toStdString();
}

// Render one frame of a small timeline holding one enlarged, moved clip
QImage Render(const std::string& image_path, bool fast_viewport, double scale,
			  double rotation = 0.0, const std::string& mask_path = "", bool brighten = false,
			  int width = 320, int height = 180) {
	ViewportSetting setting(fast_viewport);
	Timeline timeline(width, height, Fraction(30, 1), 44100, 2, LAYOUT_STEREO);
	Clip clip(image_path);
	clip.Position(0.0);
	clip.Layer(1);
	clip.End(2.0);
	clip.scale_x = Keyframe(scale);
	clip.scale_y = Keyframe(scale);
	clip.location_x = Keyframe(0.21);
	clip.location_y = Keyframe(-0.13);
	clip.rotation = Keyframe(rotation);
	Brightness brightness(Keyframe(0.2), Keyframe(3.0));
	if (brighten)
		clip.AddEffect(&brightness);
	timeline.AddClip(&clip);

	std::unique_ptr<Mask> mask;
	if (!mask_path.empty()) {
		mask = std::make_unique<Mask>(new QtImageReader(mask_path), Keyframe(0.0), Keyframe(3.0));
		mask->Position(0.0);
		mask->Layer(1);
		mask->End(2.0);
		timeline.AddEffect(mask.get());
	}

	timeline.Open();
	QImage result = timeline.GetFrame(5)->GetImage()->copy();
	timeline.Close();
	return result;
}

// Average difference per colour value between two images of the same size
double AverageDifference(const QImage& a, const QImage& b) {
	REQUIRE(a.size() == b.size());
	double total = 0.0;
	for (int y = 0; y < a.height(); ++y) {
		const uchar* row_a = a.constScanLine(y);
		const uchar* row_b = b.constScanLine(y);
		for (int x = 0; x < a.width() * 4; ++x)
			total += std::abs(int(row_a[x]) - int(row_b[x]));
	}
	return total / (double(a.width()) * a.height() * 4.0);
}

// Share of pixels that are close to pure black or pure white
double CrispShare(const QImage& image) {
	int crisp = 0;
	for (int y = 0; y < image.height(); ++y)
		for (int x = 0; x < image.width(); ++x) {
			const int red = image.pixelColor(x, y).red();
			if (red < 24 || red > 231)
				crisp++;
		}
	return crisp / double(image.width() * image.height());
}

} // namespace

TEST_CASE("The image reader returns only the wanted part", "[libopenshot][fastviewport]")
{
	QTemporaryDir dir;
	REQUIRE(dir.isValid());
	QtImageReader reader(SmoothImage(dir, 1000));
	reader.Open();

	// Full detail: the wanted area plus a small margin, copied without scaling
	const QRectF wanted(100.4, 200.6, 50.0, 30.0);
	auto frame = reader.GetViewportFrame(1, wanted, 4.0);
	REQUIRE(frame->HasViewport());
	CHECK(frame->ViewportSourceSize() == QSize(1000, 1000));
	CHECK(frame->ViewportRect().contains(wanted));
	CHECK(frame->GetWidth() <= 60);
	CHECK(frame->GetHeight() <= 40);
	CHECK(frame->GetImage()->pixelColor(10, 10) ==
		  reader.GetFrame(1)->GetImage()->pixelColor(int(frame->ViewportRect().x()) + 10,
													 int(frame->ViewportRect().y()) + 10));

	// A zoomed out request is shrunk, so the frame stays close to what is shown
	auto small = reader.GetViewportFrame(1, QRectF(0, 0, 1000, 1000), 0.1);
	CHECK(small->ViewportRect() == QRectF(0, 0, 1000, 1000));
	CHECK(small->GetWidth() <= 110);
	CHECK(small->GetHeight() <= 110);

	// An area off the image still returns something valid
	auto outside = reader.GetViewportFrame(1, QRectF(5000, 5000, 10, 10), 1.0);
	CHECK(outside->GetWidth() >= 1);
	CHECK(outside->GetHeight() >= 1);
	reader.Close();
}

TEST_CASE("An enlarged image looks the same with the fast viewport", "[libopenshot][fastviewport]")
{
	CpuBackend cpu_backend;
	QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const std::string path = SmoothImage(dir, 256);

	for (double rotation : {0.0, 17.0}) {
		const QImage whole = Render(path, false, 6.0, rotation);
		const QImage fast = Render(path, true, 6.0, rotation);
		CHECK(AverageDifference(whole, fast) < 2.0);
	}

	// Zoomed out and at normal size nothing changes at all
	CHECK(Render(path, false, 1.0) == Render(path, true, 1.0));
}

TEST_CASE("An enlarged SVG looks the same with the fast viewport", "[libopenshot][fastviewport]")
{
	CpuBackend cpu_backend;
	const std::string path = std::string(TEST_MEDIA_PATH) + "1F0CF.svg";
	const QImage whole = Render(path, false, 6.0);
	const QImage fast = Render(path, true, 6.0);
	CHECK(AverageDifference(whole, fast) < 2.0);
}

TEST_CASE("Transitions and colour effects follow the fast viewport", "[libopenshot][fastviewport]")
{
	CpuBackend cpu_backend;
	QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const std::string path = SmoothImage(dir, 256);
	const std::string wipe = WipeImage(dir);

	// A wipe still crosses the whole clip image, not the visible part of it
	const QImage whole = Render(path, false, 6.0, 0.0, wipe, true);
	const QImage fast = Render(path, true, 6.0, 0.0, wipe, true);
	CHECK(AverageDifference(whole, fast) < 2.0);

	// The transition really changed the picture
	CHECK(AverageDifference(fast, Render(path, true, 6.0, 0.0, "", true)) > 5.0);
}

TEST_CASE("The fast viewport matches on the default render backend", "[libopenshot][fastviewport]")
{
	// No backend is forced here, so this covers the GPU path where one is available
	QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const std::string path = SmoothImage(dir, 256);
	const std::string wipe = WipeImage(dir);

	CHECK(AverageDifference(Render(path, false, 6.0, 17.0), Render(path, true, 6.0, 17.0)) < 2.0);
	CHECK(AverageDifference(Render(path, false, 6.0, 0.0, wipe, true),
							Render(path, true, 6.0, 0.0, wipe, true)) < 2.0);
}

TEST_CASE("The fast viewport keeps detail the image size limit would lose", "[libopenshot][fastviewport]")
{
	CpuBackend cpu_backend;
	QTemporaryDir dir;
	REQUIRE(dir.isValid());
	const std::string path = CheckerImage(dir, 1024, 4);

	// With a low limit the whole enlarged image cannot hold the checkerboard,
	// but the visible part is taken from the original pixels.
	Settings* settings = Settings::Instance();
	const int original = settings->MAX_IMAGE_DIMENSION;
	settings->MAX_IMAGE_DIMENSION = 256;
	const QImage whole = Render(path, false, 20.0, 0.0, "", false, 240, 136);
	const QImage fast = Render(path, true, 20.0, 0.0, "", false, 240, 136);
	settings->MAX_IMAGE_DIMENSION = original;

	CHECK(CrispShare(fast) > 0.6);
	CHECK(CrispShare(whole) < 0.4);
}

TEST_CASE("Only effects that understand a viewport allow it", "[libopenshot][fastviewport]")
{
	QTemporaryDir dir;
	REQUIRE(dir.isValid());

	Brightness brightness;
	CHECK(brightness.CanProcessViewport());

	// The shared effect mask stretches over the frame it is given, so it opts out
	brightness.MaskReader(new QtImageReader(WipeImage(dir)));
	CHECK_FALSE(brightness.CanProcessViewport());

	// Blur works in pixels and reaches sideways, so it keeps the whole image
	Blur blur;
	CHECK_FALSE(blur.CanProcessViewport());

	// A transition with its own mask image places it using the viewport
	Mask mask(new QtImageReader(WipeImage(dir)), Keyframe(0.0), Keyframe(3.0));
	CHECK(mask.CanProcessViewport());
}
