/**
 * @file
 * @brief Unit tests for openshot::CacheMemory
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <memory>
#include <thread>
#include <array>
#include <QDir>

#include "openshot_catch.h"

#include "CacheMemory.h"
#include "MemoryBudget.h"
#include "CgroupMemory.h"
#include <sstream>
#include "GpuMetrics.h"
#include "Frame.h"
#include "Json.h"

using namespace openshot;

#ifdef OPENSHOT_ENABLE_GPU_FRAME
namespace {
class CacheTestSurface : public FrameImage {
public:
	mutable int reads = 0;
	int GetWidth() const override { return 16; }
	int GetHeight() const override { return 16; }
	int64_t GetBytes() const override { return 1024; }
	QImage Materialize() const override {
		++reads;
		QImage image(16, 16, QImage::Format_RGBA8888_Premultiplied);
		image.fill(Qt::red);
		return image;
	}
};
}
TEST_CASE("Hardware cache honors byte budget below the CPU frame floor", "[cache][gpu]") {
	CacheMemory cache;
	auto surface = std::make_shared<CacheTestSurface>();
	for (int i = 1; i <= 5; ++i) {
		auto frame = std::make_shared<Frame>();
		frame->number = i;
		frame->AddDeferredImage(surface);
		cache.SetMaxBytes(frame->GetBytes() * 2);
		cache.Add(frame);
	}
	CHECK(cache.Count() == 2);
	CHECK(cache.GetBytes() <= cache.GetMaxBytes());
	CHECK(surface->reads == 0);
	CHECK_FALSE(cache.GetFrame(1));
	REQUIRE(cache.GetFrame(5));
	CHECK(cache.GetFrame(5)->GetImage()->pixelColor(0, 0) == QColor(Qt::red));
}
#endif

TEST_CASE( "default constructor", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c;

	// Loop 50 times
	for (int i = 0; i < 50; i++)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>();
		f->number = i;
		c.Add(f);
	}

	CHECK(c.Count() == 50); // Cache should have all frames, with no limit
	CHECK(c.GetMaxBytes() == 0); // Max frames should default to 0
}

TEST_CASE( "MaxBytes constructor", "[libopenshot][cachememory]" )
{
	// Create cache object (with a max of 5 previous items)
	CacheMemory c(250 * 1024);

	// Loop 20 times
	for (int i = 30; i > 0; i--)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>(i, 320, 240, "#000000");
		f->AddColor(320, 240, "#000000");
		c.Add(f);
	}

	// Cache should have all 20
	CHECK(c.Count() == 20);

	// Add 10 frames again
	for (int i = 10; i > 0; i--)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>(i, 320, 240, "#000000");
		f->AddColor(320, 240, "#000000");
		c.Add(f);
	}

	// Count should be 20, since we're more frames than can be cached.
	CHECK(c.Count() == 20);

	// Check which items the cache kept
	CHECK(c.GetFrame(1) != nullptr);
	CHECK(c.GetFrame(10) != nullptr);
	CHECK(c.GetFrame(11) != nullptr);
	CHECK(c.GetFrame(19) != nullptr);
	CHECK(c.GetFrame(20) != nullptr);
	CHECK(c.GetFrame(21) == nullptr);
	CHECK(c.GetFrame(30) == nullptr);
}

TEST_CASE( "Clear", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c(250 * 1024);

	// Loop 10 times
	for (int i = 0; i < 10; i++)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>();
		f->number = i;
		c.Add(f);
	}

	// Cache should only have 10 items
	CHECK(c.Count() == 10);

	// Clear Cache
	c.Clear();

	// Cache should now have 0 items
	CHECK(c.Count() == 0);
}

TEST_CASE( "add duplicate Frames", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c(250 * 1024);

	// Loop 10 times
	for (int i = 0; i < 10; i++)
	{
		// Add blank frame to the cache (each frame is #1)
		auto f = std::make_shared<Frame>();
		c.Add(f);
	}

	// Cache should only have 1 items (since all frames were frame #1)
	CHECK(c.Count() == 1);
}

TEST_CASE( "check if Frame exists", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c(250 * 1024);

	// Loop 5 times
	for (int i = 1; i < 6; i++)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>();
		f->number = i;
		c.Add(f);
	}

	// Check if certain frames exists (only 1-5 exist)
	CHECK(c.GetFrame(0) == nullptr);
	CHECK(c.GetFrame(1) != nullptr);
	CHECK(c.GetFrame(2) != nullptr);
	CHECK(c.GetFrame(3) != nullptr);
	CHECK(c.GetFrame(4) != nullptr);
	CHECK(c.GetFrame(5) != nullptr);
	CHECK(c.GetFrame(6) == nullptr);
}

TEST_CASE( "GetFrame", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c(250 * 1024);

	// Create 3 frames
	Frame *red = new Frame(1, 300, 300, "red");
	Frame *blue = new Frame(2, 400, 400, "blue");
	Frame *green = new Frame(3, 500, 500, "green");

	// Add frames to cache
	c.Add(std::shared_ptr<Frame>(red));
	c.Add(std::shared_ptr<Frame>(blue));
	c.Add(std::shared_ptr<Frame>(green));

	// Get frames
	CHECK(c.GetFrame(0) == nullptr);
	CHECK(c.GetFrame(4) == nullptr);

	// Check if certain frames exists (only 1-5 exist)
	CHECK(c.GetFrame(1)->number == 1);
	CHECK(c.GetFrame(2)->number == 2);
	CHECK(c.GetFrame(3)->number == 3);
}

TEST_CASE( "GetSmallest", "[libopenshot][cachememory]" )
{
	// Create cache object (with a max of 10 items)
	CacheMemory c(250 * 1024);

	// Create 3 frames
	auto red = std::make_shared<Frame>(1, 300, 300, "red");
	auto blue = std::make_shared<Frame>(2, 400, 400, "blue");
	auto green = std::make_shared<Frame>(3, 500, 500, "green");

	// Add frames to cache
	c.Add(red);
	c.Add(blue);

	// Check if frame 1 is the front
	CHECK(c.GetSmallestFrame()->number == 1);

	c.Add(green);

	// Check if frame 1 is STILL the front
	CHECK(c.GetSmallestFrame()->number == 1);

	c.Remove(1);

	// Check if frame 2 is now the front
	CHECK(c.GetSmallestFrame()->number == 2);
}

TEST_CASE( "Remove", "[libopenshot][cachememory]" )
{
	// Create cache object (with a max of 10 items)
	CacheMemory c(250 * 1024);

	// Create 3 frames
	auto red = std::make_shared<Frame>(1, 300, 300, "red");
	auto blue = std::make_shared<Frame>(2, 400, 400, "blue");
	auto green = std::make_shared<Frame>(3, 500, 500, "green");

	// Add frames to cache
	c.Add(red);
	c.Add(blue);
	c.Add(green);

	// Check if count is 3
	CHECK(c.Count() == 3);

	// Check if frame 2 exists
	CHECK(c.GetFrame(2) != nullptr);

	// Remove frame 2
	c.Remove(2);

	// Check if frame 2 exists
	CHECK(c.GetFrame(2) == nullptr);

	// Check if count is 2
	CHECK(c.Count() == 2);

	// Remove frame 1
	c.Remove(1);

	// Check if frame 1 exists
	CHECK(c.GetFrame(1) == nullptr);

	// Check if count is 1
	CHECK(c.Count() == 1);
}

TEST_CASE( "SetMaxBytes", "[libopenshot][cachememory]" )
{
	// Create cache object
	CacheMemory c;

	// Loop 20 times
	for (int i = 0; i < 20; i++)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>();
		f->number = i;
		c.Add(f);
	}

	CHECK(c.GetMaxBytes() == 0); // Cache defaults max frames to -1, unlimited frames

	// Set max frames
	c.SetMaxBytes(8 * 1024);
	CHECK(c.GetMaxBytes() == 8 * 1024);

	// Set max frames
	c.SetMaxBytes(4 * 1024);
	CHECK(c.GetMaxBytes() == 4 * 1024);
}

TEST_CASE( "multiple remove", "[libopenshot][cachememory]" )
{
	// Create cache object (using platform /temp/ directory)
	CacheMemory c;

	// Add frames to disk cache
	for (int i = 1; i <= 20; i++)
	{
		// Add blank frame to the cache
		auto f = std::make_shared<Frame>();
		f->number = i;
		// Add some picture data
		f->AddColor(1280, 720, "Blue");
		f->ResizeAudio(2, 500, 44100, LAYOUT_STEREO);
		f->AddAudioSilence(500);
		c.Add(f);
	}

	CHECK(c.Count() == 20);

	// Remove a single frame
	c.Remove(17);
	CHECK(c.Count() == 19);

	// Remove a range of frames
	c.Remove(16, 18);
	CHECK(c.Count() == 17);

	// Remove all remaining frames
	c.Remove(1, 20);
	CHECK(c.Count() == 0);
}



TEST_CASE( "JSON", "[libopenshot][cachememory]" )
{
	// Create memory cache object
	CacheMemory c;

	// Add some frames (out of order)
	auto f3 = std::make_shared<Frame>(3, 1280, 720, "Blue", 500, 2);
	c.Add(f3);
	CHECK((int)c.JsonValue()["ranges"].size() == 1);
	CHECK(c.JsonValue()["version"].asString() == "1");

	// Add some frames (out of order)
	auto f1 = std::make_shared<Frame>(1, 1280, 720, "Blue", 500, 2);
	c.Add(f1);
	CHECK((int)c.JsonValue()["ranges"].size() == 2);
	CHECK(c.JsonValue()["version"].asString() == "2");

	// Add some frames (out of order)
	auto f2 = std::make_shared<Frame>(2, 1280, 720, "Blue", 500, 2);
	c.Add(f2);
	CHECK((int)c.JsonValue()["ranges"].size() == 1);
	CHECK(c.JsonValue()["version"].asString() == "3");

	// Add some frames (out of order)
	auto f5 = std::make_shared<Frame>(5, 1280, 720, "Blue", 500, 2);
	c.Add(f5);
	CHECK((int)c.JsonValue()["ranges"].size() == 2);
	CHECK(c.JsonValue()["version"].asString() == "4");

	// Add some frames (out of order)
	auto f4 = std::make_shared<Frame>(4, 1280, 720, "Blue", 500, 2);
	c.Add(f4);
	CHECK((int)c.JsonValue()["ranges"].size() == 1);
	CHECK(c.JsonValue()["version"].asString() == "5");

}

namespace {
struct RestoreLimits {
	~RestoreLimits() { SetMemoryLimits(); }
};
std::shared_ptr<Frame> PixelFrame(int number) {
	auto frame = std::make_shared<Frame>();
	frame->number = number;
	frame->AddColor(32, 32, "red");
	return frame;
}
}

TEST_CASE("Shared RAM limit overrides the local floor and follows changing demand", "[memory]") {
	RestoreLimits restore;
	CacheMemory first, second;
	const auto bytes = PixelFrame(0)->GetBytes();
	REQUIRE(bytes > 0);
	SetMemoryLimits(4 * bytes);
	for (int i = 1; i <= 5; ++i) first.Add(PixelFrame(i));
	CHECK(first.Count() == 4);
	CHECK_FALSE(first.Contains(1));
	second.Add(PixelFrame(1));
	first.Add(PixelFrame(6));
	second.Add(PixelFrame(2));
	second.Add(PixelFrame(3));
	CHECK(first.Count() == 2);
	CHECK(second.Count() == 2);
	CHECK(stringToJson(MemorySnapshot())["ram_cached"].asInt64() == 4 * bytes);
	second.Clear();
	first.Add(PixelFrame(7));
	CHECK(first.Count() == 3);
	SetMemoryLimits(bytes);
	REQUIRE(first.GetFrame(7));
	CHECK(first.Count() == 1);
	first.Remove(7);
	CHECK(stringToJson(MemorySnapshot())["ram_cached"].asInt64() == 0);
}

TEST_CASE("Export reduces retention only inside the rendering scope", "[memory]") {
	CacheMemory cache;
	{
		gpu_metrics::Scope export_work(true);
		for (int i = 1; i <= 8; ++i) cache.Add(PixelFrame(i));
		CHECK(cache.Count() == 4);
	}
	cache.Add(PixelFrame(9));
	CHECK(cache.Count() == 5);
}

TEST_CASE("Memory budgets preserve headroom and respect explicit ceilings", "[memory]") {
	const uint64_t mib = 1024 * 1024;
	CHECK(memory::Budget({1024*mib, 100*mib}, 300*mib, 0) == 0);
	CHECK(memory::Budget({1024*mib, 512*mib}, 0, 0) == 192*mib);
	CHECK(memory::Budget({1024*mib, 512*mib}, 0, 16*mib) == 16*mib);
	CHECK(memory::Budget({1024*mib, 512*mib}, 0, 900*mib) == 192*mib);
}

#ifdef OPENSHOT_ENABLE_GPU_FRAME
TEST_CASE("Shared GPU ceiling counts surfaces without materializing images", "[memory]") {
	RestoreLimits restore;
	SetMemoryLimits(0, 2048);
	CacheMemory cache;
	auto surface = std::make_shared<CacheTestSurface>();
	for (int i = 1; i <= 4; ++i) {
		auto frame = std::make_shared<Frame>();
		frame->number = i;
		frame->AddDeferredImage(i == 4 ? surface : std::make_shared<CacheTestSurface>());
		cache.Add(frame);
	}
	CHECK(cache.Count() == 2);
	CHECK(stringToJson(MemorySnapshot())["gpu_cached"].asInt64() == 2048);
	CHECK(surface->reads == 0);
}
#endif

TEST_CASE("Concurrent caches share a single RAM allowance", "[memory]") {
	RestoreLimits restore;
	const auto limit = PixelFrame(0)->GetBytes() * 16;
	SetMemoryLimits(limit);
	std::array<CacheMemory, 4> caches;
	std::vector<std::thread> workers;
	for (auto& cache : caches) {
		workers.emplace_back([&cache] {
			for (int i = 0; i < 100; ++i)
				cache.Add(PixelFrame(i));
		});
	}
	for (auto& worker : workers) worker.join();
	int64_t total = 0;
	for (auto& cache : caches) total += cache.GetBytes();
	CHECK(total > 0);
	CHECK(total <= limit);
	CHECK(stringToJson(MemorySnapshot())["ram_cached"].asInt64() == total);
}

#ifdef OPENSHOT_ENABLE_GPU_FRAME
TEST_CASE("Forwarded surfaces are charged once and released with the last cache", "[memory][gpu]") {
	RestoreLimits restore;
	SetMemoryLimits(0, 1024);
	CacheMemory reader, mapper;
	auto image = std::make_shared<CacheTestSurface>();
	std::weak_ptr<CacheTestSurface> lifetime = image;
	for (int n = 1; n <= 3; ++n) {
		auto frame = std::make_shared<Frame>();
		frame->number = n;
		frame->AddDeferredImage(image);
		reader.Add(frame);
		mapper.Add(frame);
	}
	REQUIRE(reader.Count() == 3);
	REQUIRE(mapper.Count() == 3);
	CHECK(stringToJson(MemorySnapshot())["gpu_cached"].asUInt64() == 1024);
	CHECK(image->reads == 0);
	image.reset();
	reader.Clear();
	CHECK_FALSE(lifetime.expired());
	CHECK(stringToJson(MemorySnapshot())["gpu_cached"].asUInt64() == 1024);
	mapper.Clear();
	CHECK(lifetime.expired());
	CHECK(stringToJson(MemorySnapshot())["gpu_cached"].asUInt64() == 0);
}
#endif

TEST_CASE("Concurrent cache limits, ranges and destruction reconcile retained bytes", "[memory][thread]") {
	RestoreLimits restore;
	CacheMemory cache;
	const auto bytes = PixelFrame(0)->GetBytes();
	std::thread producer([&] {
		for (int n = 0; n < 600; ++n) {
			cache.Add(PixelFrame(n));
			if (n % 40 == 0) cache.Clear();
		}
	});
	std::thread observer([&] {
		for (int n = 0; n < 200; ++n) {
			cache.SetMaxBytes(bytes * (n % 31 + 1));
			cache.Json();
			cache.GetFrames();
			MemorySnapshot();
		}
	});
	for (int n = 0; n < 200; ++n) {
		SetMemoryLimits(bytes * (n % 15 + 1));
		CacheMemory temporary;
		temporary.Add(PixelFrame(n));
	}
	producer.join();
	observer.join();
	SetMemoryLimits(bytes * 4);
	CHECK(cache.GetBytes() <= bytes * 4);
	CHECK(stringToJson(MemorySnapshot())["ram_cached"].asInt64() == cache.GetBytes());
	cache.Clear();
	CHECK(stringToJson(MemorySnapshot())["caches"].asInt64() == 0);
}

TEST_CASE("Large CPU caches still honor a reduced budget and explicit removals", "[memory]") {
	RestoreLimits restore;
	CacheMemory cache;
	const auto bytes = PixelFrame(0)->GetBytes();
	SetMemoryLimits(1000 * bytes);
	for (int n = 1; n <= 1000; ++n) cache.Add(PixelFrame(n));
	REQUIRE(cache.Count() == 1000);
	cache.Remove(1, 250);
	CHECK(stringToJson(MemorySnapshot())["ram_cached"].asInt64() == 750 * bytes);
	SetMemoryLimits(12 * bytes);
	auto smallest = cache.GetSmallestFrame();
	REQUIRE(smallest);
	CHECK(smallest->number == 989);
	CHECK(cache.GetBytes() == 12 * bytes);
}

TEST_CASE("Container budgets reclaim only inactive file cache", "[memory]") {
    std::istringstream unified("anon 200\nfile 800\nactive_file 300\ninactive_file 500\n");
    CHECK(memory::CgroupWorkingSet(1000, unified, true) == 500);
    std::istringstream legacy("inactive_file 100\ntotal_inactive_file 400\n");
    CHECK(memory::CgroupWorkingSet(1000, legacy, false) == 600);
    std::istringstream missing("file 500\ninactive_anon 100\n");
    CHECK(memory::CgroupWorkingSet(1000, missing, true) == 1000);
    std::istringstream raced("inactive_file 1100\n");
    CHECK(memory::CgroupWorkingSet(1000, raced, true) == 0);
}
