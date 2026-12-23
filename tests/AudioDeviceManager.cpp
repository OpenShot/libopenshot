/**
 * @file
 * @brief Unit tests for openshot::AudioDeviceManagerSingleton
 * @author Jonathan Thomas <jonathan@openshot.org>
 *
 * @ref License
 */

// Copyright (c) 2008-2022 OpenShot Studios, LLC
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "openshot_catch.h"
#include "Settings.h"
#include "Qt/AudioPlaybackThread.h"


using namespace openshot;

namespace {
void CheckOpenedDevice(const AudioDeviceManagerSingleton& manager)
{
    auto* device = manager.audioDeviceManager.getCurrentAudioDevice();
    CHECK(manager.initialise_error.empty());
    CHECK(device != nullptr);
    if (device) {
        CHECK(device->isOpen());
        CHECK(manager.defaultSampleRate > 0.0);
        CHECK(manager.defaultSampleRate == device->getCurrentSampleRate());
    }
}
}

TEST_CASE( "Initialize Audio Device Manager Singleton", "[libopenshot][AudioDeviceManagerSingleton]" )
{
    auto* settings = Settings::Instance();
    const auto original_type = settings->PLAYBACK_AUDIO_DEVICE_TYPE;
    const auto original_name = settings->PLAYBACK_AUDIO_DEVICE_NAME;
    settings->PLAYBACK_AUDIO_DEVICE_TYPE = "";
    settings->PLAYBACK_AUDIO_DEVICE_NAME = "";

    // A request outside the common rates can fall back to the device's rate.
    AudioDeviceManagerSingleton *mng = AudioDeviceManagerSingleton::Instance(12300, 2);
    const bool has_audio_device = mng->initialise_error.empty();

    if (has_audio_device) {
        CheckOpenedDevice(*mng);
    }
    mng->CloseAudioDevice();

    // Build servers may not have an audio output at all.
    if (has_audio_device) {
        // The requested rate need not be supported by the selected hardware.
        mng = AudioDeviceManagerSingleton::Instance(44100, 2);
        CheckOpenedDevice(*mng);
        mng->CloseAudioDevice();

        // Valid device type (for Linux)
        settings->PLAYBACK_AUDIO_DEVICE_TYPE = "ALSA";
        settings->PLAYBACK_AUDIO_DEVICE_NAME = "Playback/recording through the PulseAudio sound server";
        mng = AudioDeviceManagerSingleton::Instance(44100, 2);
        if (mng->currentAudioDevice.get_name() == settings->PLAYBACK_AUDIO_DEVICE_NAME &&
            mng->currentAudioDevice.get_type() == settings->PLAYBACK_AUDIO_DEVICE_TYPE) {
            // Only check this device if it exists (i.e. we are on Linux with ALSA and PulseAudio)
            CheckOpenedDevice(*mng);
        }
        mng->CloseAudioDevice();

        // Invalid device type (for Linux)
        settings->PLAYBACK_AUDIO_DEVICE_TYPE = "Fake Type";
        settings->PLAYBACK_AUDIO_DEVICE_NAME = "Fake Device";
        mng = AudioDeviceManagerSingleton::Instance(44100, 2);
        CheckOpenedDevice(*mng);
        mng->CloseAudioDevice();
    }

    settings->PLAYBACK_AUDIO_DEVICE_TYPE = original_type;
    settings->PLAYBACK_AUDIO_DEVICE_NAME = original_name;
}
