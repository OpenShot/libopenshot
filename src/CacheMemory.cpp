/**
 * @file
 * @brief Source file for Cache class
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "PreviewCache.h"
#include "CacheMemory.h"
#include <algorithm>
#include "Exceptions.h"
#include "Frame.h"
#include "MemoryTrim.h"
#include "MemoryBudget.h"
#include "GpuMetrics.h"

using namespace std;
using namespace openshot;

// Default constructor, no max bytes
CacheMemory::CacheMemory() : CacheBase(0) {
	// Set cache type name
	cache_type = "CacheMemory";
	range_version = 0;
	needs_range_processing = false;
}

// Constructor that sets the max bytes to cache
CacheMemory::CacheMemory(int64_t max_bytes) : CacheBase(max_bytes) {
	// Set cache type name
	cache_type = "CacheMemory";
	range_version = 0;
	needs_range_processing = false;
}

// Default destructor
CacheMemory::~CacheMemory()
{
	Clear();

	// remove mutex
	delete cacheMutex;
}

// Add a Frame to the cache
void CacheMemory::Add(std::shared_ptr<Frame> frame)
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);
	int64_t frame_number = frame->number;

	// Freshen frame if it already exists
	if (frames.count(frame_number))
	{
		Touch(frame_number);
		if (!working && memory::Due(this)) CleanUp();
	}
	else
	{
		// Add frame to queue and map
		frames[frame_number] = frame;
		frame_numbers.push_front(frame_number);
		ordered_frame_numbers.push_back(frame_number);
		needs_range_processing = true;

		// Large CPU/audio caches should not rescan every frame on every
		// insert. Periodically reconcile mutable frames and changed demand.
		if (!working && frame_numbers.size() > 32 && frame_numbers.size() % 64
			&& !gpu_metrics::Exporting()) {
			int64_t ram, gpu;
			frame->GetMemoryBytes(ram, gpu);
			if (!gpu && memory::AppendCpu(this, ram, max_bytes > 0 ? max_bytes : 0))
				return;
		}
		CleanUp();
	}
}

// Check if frame is already contained in cache
bool CacheMemory::Contains(int64_t frame_number) {
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	return frames.count(frame_number) > 0;
}

// Get a frame from the cache (or NULL shared_ptr if no frame is found)
std::shared_ptr<Frame> CacheMemory::GetFrame(int64_t frame_number)
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	// Recheck hot caches even during playback served entirely from hits.
	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	if (frames.count(frame_number))
		// return the Frame object
		return frames[frame_number];

	else
		// no Frame found
		return std::shared_ptr<Frame>();
}

// @brief Get an array of all Frames
std::vector<std::shared_ptr<openshot::Frame>> CacheMemory::GetFrames()
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	std::vector<std::shared_ptr<openshot::Frame>> all_frames;
	std::vector<int64_t>::iterator itr_ordered;
	for(itr_ordered = ordered_frame_numbers.begin(); itr_ordered != ordered_frame_numbers.end(); ++itr_ordered)
	{
		int64_t frame_number = *itr_ordered;
		all_frames.push_back(frames.at(frame_number));
	}

	return all_frames;
}

// Get the smallest frame number (or NULL shared_ptr if no frame is found)
std::shared_ptr<Frame> CacheMemory::GetSmallestFrame()
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	std::deque<int64_t>::iterator itr;
	int64_t smallest_frame = -1;
	for(itr = frame_numbers.begin(); itr != frame_numbers.end(); ++itr)
	{
		if (*itr < smallest_frame || smallest_frame == -1)
			smallest_frame = *itr;
	}

	// Return frame (if any)
	if (smallest_frame != -1) {
		return frames[smallest_frame];
	} else {
		return NULL;
	}
}

// Gets the maximum bytes value
int64_t CacheMemory::GetBytes()
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	int64_t total_bytes = 0;

	// Loop through frames, and calculate total bytes
	std::deque<int64_t>::reverse_iterator itr;
	for(itr = frame_numbers.rbegin(); itr != frame_numbers.rend(); ++itr)
	{
		total_bytes += frames[*itr]->GetBytes();
	}

	return total_bytes;
}

bool CacheMemory::DroppedNewest()
{
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);
	return dropped_newest;
}

// Remove a specific frame
void CacheMemory::Remove(int64_t frame_number)
{
	Remove(frame_number, frame_number);
}

// Remove range of frames
void CacheMemory::Remove(int64_t start_frame_number, int64_t end_frame_number)
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);
	// Loop through frame numbers
	std::deque<int64_t>::iterator itr;
	for(itr = frame_numbers.begin(); itr != frame_numbers.end();)
	{
		if (*itr >= start_frame_number && *itr <= end_frame_number)
		{
			// erase frame number
			itr = frame_numbers.erase(itr);
		}else
			itr++;
	}

	// Loop through ordered frame numbers
	std::vector<int64_t>::iterator itr_ordered;
	for(itr_ordered = ordered_frame_numbers.begin(); itr_ordered != ordered_frame_numbers.end();)
	{
		if (*itr_ordered >= start_frame_number && *itr_ordered <= end_frame_number)
		{
			// erase frame number
			frames.erase(*itr_ordered);
			itr_ordered = ordered_frame_numbers.erase(itr_ordered);
		}else
			itr_ordered++;
	}

	if (!working) CleanUp();
	dropped_newest = false;
	// Needs range processing (since cache has changed)
	needs_range_processing = true;
}

// Move frame to front of queue (so it lasts longer)
void CacheMemory::Touch(int64_t frame_number)
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	// Does frame exists in cache?
	if (frames.count(frame_number))
	{
		// Loop through frame numbers
		std::deque<int64_t>::iterator itr;
		for(itr = frame_numbers.begin(); itr != frame_numbers.end(); ++itr)
		{
			if (*itr == frame_number)
			{
				// erase frame number
				frame_numbers.erase(itr);

				// add frame number to 'front' of queue
				frame_numbers.push_front(frame_number);
				break;
			}
		}
	}
}

// Clear the cache of all frames
void CacheMemory::Clear()
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	memory::Forget(this);
	dropped_newest = false;
	frames.clear();
	frame_numbers.clear();
	frame_numbers.shrink_to_fit();
	ordered_frame_numbers.clear();
	ordered_frame_numbers.shrink_to_fit();
	needs_range_processing = true;
	// Trim freed arenas back to OS after large clears (debounced)
	TrimMemoryToOS();
}

// Count the frames in the queue
int64_t CacheMemory::Count()
{
	// Create a scoped lock, to protect the cache from multiple threads
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	if (!working && !frames.empty() && memory::Due(this)) CleanUp();
	// Return the number of frames in the cache
	return frames.size();
}

// Clean up cached frames that exceed the number in our max_bytes variable
void CacheMemory::CleanUp()
{
	// Working frames still need audio/video pairing. Only their original
	// local safety limit applies, never the disposable retention budget.
	if (working) {
		while (max_bytes > 0 && frame_numbers.size() > 20 && GetBytes() > max_bytes)
			Remove(frame_numbers.back());
		return;
	}
	if (frames.empty()) {
		memory::Forget(this);
		return;
	}
	// Keep the playhead and its contiguous playback suffix first. A probe
	// beyond the shared allowance must not evict the frame being awaited.
	const auto* window = memory::PreviewWindow::current;
	if (window && window->cache == this) {
		const auto rank = [window](int64_t n) {
			const auto delta = (n - window->playhead) * window->direction;
			return std::make_pair(delta < 0, delta < 0 ? -delta : delta);
		};
		std::sort(frame_numbers.begin(), frame_numbers.end(),
			[&](int64_t a, int64_t b) { return rank(a) < rank(b); });
	}
	// Frames can acquire CPU pixels and audio after insertion. Measure them
	// outside the manager lock, without reading back hardware surfaces.
	std::vector<memory::FrameCost> costs;
	costs.reserve(frame_numbers.size());
	for (auto number : frame_numbers) {
		int64_t ram, gpu;
		auto surface = frames.at(number)->MeasureStorage(ram, gpu);
		costs.push_back({uint64_t(ram), uint64_t(gpu), std::move(surface)});
	}
	const auto keep = memory::Reserve(this, weight, costs, max_bytes > 0 ? max_bytes : 0,
	                                  gpu_metrics::Exporting());
	dropped_newest = keep == 0;
	if (keep == frame_numbers.size()) return;
	while (frame_numbers.size() > keep) {
		frames.erase(frame_numbers.back());
		frame_numbers.pop_back();
	}
	auto& order = ordered_frame_numbers;
	order.erase(std::remove_if(order.begin(), order.end(),
		[this](int64_t n) { return !frames.count(n); }), order.end());
	needs_range_processing = true;
}

// Generate JSON string of this object
std::string CacheMemory::Json() {

	// Return formatted string
	return JsonValue().toStyledString();
}

// Generate Json::Value for this object
Json::Value CacheMemory::JsonValue() {
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	// Process range data (if anything has changed)
	CalculateRanges();

	// Create root json object
	Json::Value root = CacheBase::JsonValue(); // get parent properties
	root["type"] = cache_type;

	root["version"] = std::to_string(range_version);

	// Parse and append range data (if any)
	try {
		const Json::Value ranges = openshot::stringToJson(json_ranges);
		root["ranges"] = ranges;
	} catch (...) { }

	// return JsonValue
	return root;
}

// Load JSON string into this object
void CacheMemory::SetJson(const std::string value) {

	try
	{
		// Parse string to Json::Value
		const Json::Value root = openshot::stringToJson(value);
		// Set all values that match
		SetJsonValue(root);
	}
	catch (const std::exception& e)
	{
		// Error parsing JSON (or missing keys)
		throw InvalidJSON("JSON is invalid (missing keys or invalid data types)");
	}
}

// Load Json::Value into this object
void CacheMemory::SetJsonValue(const Json::Value root) {
	const std::lock_guard<std::recursive_mutex> lock(*cacheMutex);

	// Close timeline before we do anything (this also removes all open and closing clips)
	Clear();

	// Set parent data
	CacheBase::SetJsonValue(root);

	if (!root["type"].isNull())
		cache_type = root["type"].asString();
}
