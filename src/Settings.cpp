/**
 * @file
 * @brief Source file for global Settings class
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <omp.h>
#include "Settings.h"

using namespace openshot;

// Global reference to Settings
Settings *Settings::m_pInstance = nullptr;

int Settings::EffectiveOMPThreads() const
{
	return std::clamp(OMP_THREADS, 2, MaxAllowedThreads());
}

int Settings::MaxAllowedThreads() const
{
	return std::max(2, std::max(2, omp_get_num_procs()) * 3);
}

int Settings::EffectiveMaxImageDimension() const
{
	// QImage cannot exceed 32767 pixels on a side. A zero or negative value
	// falls back to the smallest limit rather than disabling it.
	return std::clamp(MAX_IMAGE_DIMENSION, 256, 32767);
}

void Settings::BoundImageSize(int& width, int& height) const
{
	if (width <= 0 || height <= 0)
		return;

	// Limit each side on its own. Readers fit the source inside this box, so
	// a square image in a tall box still gets the full limit.
	const int limit = EffectiveMaxImageDimension();
	width = std::min(width, limit);
	height = std::min(height, limit);

	// Qt and FFmpeg refuse RGBA images of 2 GB or more. This only matters if
	// the limit has been raised past its default.
	const double max_pixels = 500.0 * 1000.0 * 1000.0;
	const double pixels = double(width) * double(height);
	if (pixels > max_pixels) {
		const double factor = std::sqrt(max_pixels / pixels);
		width = std::max(1, int(width * factor));
		height = std::max(1, int(height * factor));
	}
}

void Settings::BoundFrameSize(int& width, int& height) const
{
	if (width <= 0 || height <= 0)
		return;

	// Scale both sides together, so the frame keeps its aspect ratio
	const int limit = EffectiveMaxImageDimension();
	const int longest = std::max(width, height);
	if (longest > limit) {
		const double factor = double(limit) / double(longest);
		width = std::max(1, int(width * factor));
		height = std::max(1, int(height * factor));
	}
	BoundImageSize(width, height);
}

void Settings::ApplyOpenMPSettings()
{
	const int requested_threads = EffectiveOMPThreads();
	if (applied_omp_threads != requested_threads) {
		omp_set_num_threads(requested_threads);
		applied_omp_threads = requested_threads;
	}
}

// Create or Get an instance of the settings singleton
Settings *Settings::Instance()
{
	if (!m_pInstance) {
		// Create the actual instance of Settings only once
		m_pInstance = new Settings;
		const int machine_threads = std::max(2, omp_get_num_procs());
		m_pInstance->default_omp_threads = machine_threads;
		m_pInstance->default_ff_threads = machine_threads;
		m_pInstance->OMP_THREADS = machine_threads;
		m_pInstance->FF_THREADS = machine_threads;
		auto env_debug = std::getenv("LIBOPENSHOT_DEBUG");
		if (env_debug != nullptr)
			m_pInstance->DEBUG_TO_STDERR = true;
	}

	m_pInstance->ApplyOpenMPSettings();

	return m_pInstance;
}
