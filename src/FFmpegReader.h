/**
 * @file
 * @brief Header file for FFmpegReader class
 * @author Jonathan Thomas <jonathan@openshot.org>, Fabrice Bellard
 *
 * This file is originally based on the Libavformat API example, and then modified
 * by the libopenshot project.
 *
 * @ref License
 */

// Copyright (c) 2008-2019 OpenShot Studios, LLC, Fabrice Bellard
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef OPENSHOT_FFMPEG_READER_H
#define OPENSHOT_FFMPEG_READER_H

#include "ReaderBase.h"
#include "Enums.h"

// Include FFmpeg headers and macros
#include "FFmpegUtilities.h"

#include <cmath>
#include <ctime>
#include <iostream>
#include <stdio.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "AudioLocation.h"
#include "CacheMemory.h"
#include "Clip.h"
#include "OpenMPUtilities.h"
#include "Settings.h"
#include <cstdlib>


namespace openshot {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	class VulkanFrameProcessor;
#endif
	/**
	 * @brief This struct holds the packet counts and end-of-file detection for an openshot::FFmpegReader.
	 *
	 * Keeping track of each packet that is read & decoded helps ensure we process
	 * each packet before EOF is determined. For example, some packets are read async
	 * and decoded later, and tracking the counts makes it easy to continue checking
	 * for a decoded packet until it's ready.
	 */
	struct PacketStatus {
		// Track counts of video and audio packets read & decoded
		int64_t video_read = 0;
		int64_t video_decoded = 0;
		int64_t audio_read = 0;
		int64_t audio_decoded = 0;

		// Track end-of-file detection on video/audio and overall
		bool video_eof = true;
		bool audio_eof = true;
		bool packets_eof = true;
		bool end_of_file = true;

		int64_t packets_read() {
			// Return total packets read
			return video_read + audio_read;
		}

		int64_t packets_decoded() {
			// Return total packets decoded
			return video_decoded + audio_decoded;
		}

		void reset(bool eof) {
			// Reset counts and EOF detection for packets
			video_read = 0; video_decoded = 0; audio_read = 0; audio_decoded = 0;
			video_eof = eof; audio_eof = eof; packets_eof = eof; end_of_file = eof;
		}
	};

#ifndef SWIG
	/// How a reader recovers after its hardware decoder fails.
	enum class HardwareDecodeRecovery {
		RetryHardware,	///< Reopen on the GPU with a fresh decoder
		UseSoftware		///< Reopen this reader with CPU decoding
	};

	/// True for errors that mean the hardware decoder itself broke (a failed
	/// driver call), not that it needs more input or was given a damaged packet.
	/// Sending it more packets after one of these is not safe.
	inline bool IsHardwareDecodeHardFailure(int error) {
		return error == AVERROR_EXTERNAL;
	}

	/// True when a decoder reports it has no way to decode the stream at all.
	/// FFmpeg's hardware-only AV1 decoder returns this for every packet when
	/// the GPU refuses to set up AV1 decoding, so no frame would ever arrive.
	inline bool IsHardwareDecodeUnavailable(int error) {
		return error == AVERROR(ENOSYS);
	}

	/// Whether an H.264 stream's parameter sets (avcC or Annex B extradata)
	/// replace the flat scaling matrix with their own.
	bool H264HasCustomScalingMatrix(const uint8_t* extradata, int size);

	/// Whether to avoid Intel's Vulkan video decoder where it is known to
	/// produce wrong pictures. OPENSHOT_INTEL_VULKAN_WORKAROUNDS=0 or 1
	/// overrides the build default (the ENABLE_INTEL_VULKAN_WORKAROUNDS option).
	bool IntelVulkanWorkaroundsEnabled();

	/// On Linux with libavcodec 60 the second H.264 packet can fault inside
	/// Vulkan decode on NVIDIA before avcodec_send_packet returns (#6299).
	inline bool UseSoftwareForNvidiaH264(const std::string& vendor, unsigned codec_major) {
		return codec_major == 60 && vendor == "NVIDIA";
	}

	/// Intel's Vulkan decoder ignores custom H.264 scaling matrices (seen on
	/// Windows driver 32.0.101.9033), so those streams decode on the CPU there.
	inline bool UseSoftwareForIntelH264(const std::string& gpu_vendor,
			bool custom_scaling_matrix, bool workarounds_enabled) {
		return workarounds_enabled && custom_scaling_matrix && gpu_vendor == "Intel";
	}

	/// Intel's Vulkan AV1 decoder has not produced a correct picture on any
	/// GPU tried: it refuses to start (Arc, Windows driver 32.0.101.9033) or
	/// returns green frames and then loses the device (UHD Graphics). AV1
	/// decodes on the CPU there.
	inline bool UseSoftwareForIntelAv1(const std::string& gpu_vendor, bool workarounds_enabled) {
		return workarounds_enabled && gpu_vendor == "Intel";
	}

	/// True for any decoder error other than "send more input" or end of file.
	/// A reader that already used its GPU retry treats each of these as final:
	/// a lost device fails every later call with errors such as ENOMEM, which
	/// are not hard failures on their own.
	inline bool IsDecodeError(int error) {
		return error < 0 && error != AVERROR(EAGAIN) && error != AVERROR_EOF;
	}

	/// A hard failure gets one retry on the GPU per reader, because a fresh decoder
	/// can clear it. Anything else, a second hard failure, or a lost GPU
	/// device moves that one reader to the CPU.
	inline HardwareDecodeRecovery ChooseHardwareDecodeRecovery(
			bool hard_failure, bool already_retried, bool device_lost) {
		return (hard_failure && !already_retried && !device_lost)
			? HardwareDecodeRecovery::RetryHardware
			: HardwareDecodeRecovery::UseSoftware;
	}
#endif

	/**
	 * @brief This class uses the FFmpeg libraries, to open video files and audio files, and return
	 * openshot::Frame objects for any frame in the file.
	 *
	 * All seeking and caching is handled internally, and the primary public interface is the GetFrame()
	 * method.  To use this reader, simply create an instance of this class, and call the GetFrame method
	 * to start retrieving frames.  Use the <b>info</b> struct to obtain information on the file, such as the length
	 * (# of frames), height, width, bit rate, frames per second (fps), etc...
	 *
	 * @code
	 * // Create a reader for a video
	 * openshot::FFmpegReader r("MyAwesomeVideo.webm");
	 * r.Open(); // Open the reader
	 *
	 * // Get frame number 1 from the video
	 * std::shared_ptr<openshot::Frame> f = r.GetFrame(1);
	 *
	 * // Now that we have an openshot::Frame object, lets have some fun!
	 * f->Display(); // Display the frame on the screen
	 * f->DisplayWaveform(); // Display the audio waveform as an image
	 * f->Play(); // Play the audio through your speaker
	 *
	 * // Close the reader
	 * r.Close();
	 * @endcode
	 */
	namespace color { class SdrConverter; }

	class FFmpegReader : public ReaderBase {
	private:
		std::string path;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
		std::shared_ptr<VulkanFrameProcessor> vulkan_processor;
		int hw_de_on = 0; // Per-reader state for concurrent Vulkan/CPU readers.
#endif

		AVFormatContext *pFormatCtx;
		int videoStream, audioStream;
		AVCodecContext *pCodecCtx, *aCodecCtx;
#if USE_HW_ACCEL
		AVBufferRef *hw_device_ctx = NULL; //PM
#endif
		AVStream *pStream, *aStream;
		AVPacket *packet;
		AVFrame *pFrame;
		bool is_open;
		bool is_duration_known;
		bool check_interlace;
		bool check_fps;
		DurationStrategy duration_strategy;

		CacheMemory working_cache;
		AudioLocation previous_packet_location;

		// DEBUG VARIABLES (FOR AUDIO ISSUES)
		int prev_samples;
		int64_t prev_pts;
		int64_t pts_total;
		int64_t pts_counter;
		std::shared_ptr<openshot::Frame> last_video_frame;
		std::shared_ptr<openshot::Frame> last_final_video_frame;

		bool is_seeking;
		int64_t seeking_pts;
		int64_t seeking_frame;
		bool is_video_seek;
		int seek_count;
		int64_t seek_audio_frame_found;
		int64_t seek_video_frame_found;
		int64_t last_seek_max_frame;
		int seek_stagnant_count;

		int64_t last_frame;
		int64_t largest_frame_processed;
		int64_t current_video_frame;
		// First decoded picture from the beginning: 0 unknown, -1 after a mid-file seek.
		int64_t first_video_frame = 0;

		int64_t audio_pts;
		int64_t video_pts;
		bool hold_packet;
		double pts_offset_seconds;
		double audio_pts_seconds;
		double video_pts_seconds;
		int64_t NO_PTS_OFFSET;
		PacketStatus packet_status;

		// Duration bookkeeping
		double video_stream_duration_seconds = 0.0;
		double audio_stream_duration_seconds = 0.0;
		double format_duration_seconds = 0.0;
		double inferred_duration_seconds = 0.0;
		int source_width = 0;
		int source_height = 0;
		double source_rotation = 0.0;

		/// A video stream with no duration, found by scanning its packets once when
		/// the file is opened. Mostly streams with no container (.hevc, .h264, .m2v),
		/// which also have no timestamps and no seek index.
		struct RawVideoStream {
			bool scanned = false;        ///< The packet scan has run (it runs once per reader)
			bool found = false;          ///< More than one video packet and no duration: a video, not a still image
			bool no_timestamps = false;  ///< Packet timestamps are missing or unreliable, so frames are numbered by packet order
			int64_t packet_count = 0;    ///< Number of video packets (one per frame), from the first keyframe on
			int64_t skipped_packets = 0; ///< Packets before the first keyframe, which cannot be decoded
			openshot::Fraction fps{0, 1}; ///< Frame rate from the packet durations (0/1 when unknown)
			double timestamp_seconds = 0.0; ///< Time covered by the packet timestamps (when they exist)
			std::vector<std::pair<int64_t, int64_t>> keyframes; ///< Packet index and byte offset of each keyframe

			// Position while decoding. Packets and frames are numbered from 0 at the
			// first keyframe, and reset when the file is reopened or seeked.
			int64_t next_packet = 0;     ///< Index of the next video packet to be read
			int64_t next_frame = 0;      ///< Index of the next decoded frame, in display order
			int64_t drop_before = 0;     ///< Frames from packets before this one have no known number and are dropped
			bool skip_frame = false;     ///< The frame just decoded is one of those

			// Frames decoded after a keyframe but shown before it (streams with B-frames)
			int64_t shown_keyframe = -1; ///< Packet index of the last keyframe that left the decoder
			int64_t leading_keyframe = -1; ///< Keyframe whose earlier-shown frames are being counted
			int64_t leading_count = 0;   ///< How many of them have left the decoder so far
		};
		RawVideoStream raw_video;

		// Cached conversion contexts and frames for performance
		SwsContext *img_convert_ctx = nullptr;        ///< Cached video scaler context
		double hdr_peak_nits = 0.0;                   ///< HDR10 content peak from metadata (0 = unknown)
		std::shared_ptr<const color::SdrConverter> sdr_converter; ///< HDR/wide gamut to SDR (CPU path)
		std::vector<uint16_t> hdr_buffer;             ///< 16-bit RGBA scratch for SDR conversion
		SWRCONTEXT *avr_ctx = nullptr;                ///< Cached audio resample context
		AVFrame *pFrameRGB_cached = nullptr;          ///< Temporary frame used for video conversion

		int hw_de_supported = 0;	// Is set by FFmpegReader
		bool force_sw_decode = false;
		bool hw_decode_failed = false;
		bool hw_decode_hard_failure = false;	///< The pending failure came from the decoder itself (e.g. a driver error)
		bool hw_decode_retried = false;		///< This reader already used its one GPU retry
		bool decode_workaround_logged = false;	///< The CPU decode reason was already logged for this reader
		int hw_decode_error_count = 0;
		bool hw_decode_succeeded = false;
#if USE_HW_ACCEL
		AVPixelFormat hw_de_av_pix_fmt = AV_PIX_FMT_NONE;
		AVHWDeviceType hw_de_av_device_type = AV_HWDEVICE_TYPE_NONE;
		int IsHardwareDecodeSupported(int codecid);
#endif

		/// Check for the correct frames per second value by scanning the 1st few seconds of video packets.
		void CheckFPS();

		/// Check the current seek position and determine if we need to seek again
		bool CheckSeek();

		/// Check the working queue, and move finished frames to the finished queue
		std::shared_ptr<openshot::Frame> CheckWorkingFrames(int64_t requested_frame);

		/// Convert Frame Number into Audio PTS
		int64_t ConvertFrameToAudioPTS(int64_t frame_number);

		/// Convert Frame Number into Video PTS
		int64_t ConvertFrameToVideoPTS(int64_t frame_number);

		/// Convert Video PTS into Frame Number
		int64_t ConvertVideoPTStoFrame(int64_t pts);

		/// Create a new Frame (or return an existing one) and add it to the working queue.
		std::shared_ptr<openshot::Frame> CreateFrame(int64_t requested_frame);

		/// Calculate Starting video frame and sample # for an audio PTS
		AudioLocation GetAudioPTSLocation(int64_t pts);

		/// Get an AVFrame (if any)
		bool GetAVFrame();

		/// Count the packets of a video stream that has no duration, and note its keyframes
		void ScanRawVideoStream();

		/// Length in seconds of a scanned stream with no duration (0 when it is not one)
		double RawVideoDurationSeconds() const;

		/// True when the codec shows frames in a different order than it stores them (B-frames)
		bool RawVideoReordersFrames() const;

		/// Seek a raw video stream to the keyframe at or before a frame, using the scanned byte offsets
		bool SeekRawVideoStream(int64_t target_frame);

		/// Set video_pts for a frame decoded from a raw video stream without timestamps.
		/// Returns false when the frame number is not known yet and the frame must be dropped.
		bool NumberRawVideoFrame(int64_t decoded_pts);

		/// Timestamp given to frame or packet number `index` (0-based) of a raw video stream
		int64_t RawVideoIndexToPTS(int64_t index) const;

		/// Record a decode error from a hardware decoder, and whether it broke the decoder
		void NoteHardwareDecodeFailure(int err, const char* stage);

		/// Reopen the current reader after hardware decode fails: once more on the
		/// GPU after a hard decoder error, otherwise with software decode. Only this
		/// reader is affected; other files keep decoding on the GPU.
		bool ReopenWithoutHardwareDecode(int64_t requested_frame);

		/// Get the next packet (if any)
		int GetNextPacket();

		/// Get the PTS for the current packet
		int64_t GetPacketPTS();

		/// Check if there's an album art
		bool HasAlbumArt();

		/// Decide which duration to use based on the configured strategy
		double PickDurationSeconds() const;

		/// Apply the chosen duration to info.duration and info.video_length
		void ApplyDurationStrategy();

		/// Remove partial frames due to seek
		bool IsPartialFrame(int64_t requested_frame);

		/// Process a video packet
		void ProcessVideoPacket(int64_t requested_frame);

		/// Process an audio packet
		void ProcessAudioPacket(int64_t requested_frame);

		/// Read the stream until we find the requested Frame
		std::shared_ptr<openshot::Frame> ReadStream(int64_t requested_frame);

		/// Remove AVFrame from cache (and deallocate its memory)
		void RemoveAVFrame(AVFrame *&);

		/// Remove AVPacket from cache (and deallocate its memory)
		void RemoveAVPacket(AVPacket *);

		/// Seek to a specific Frame.  This is not always frame accurate, it's more of an estimation on many codecs.
		void Seek(int64_t requested_frame);

		/// Update PTS Offset (presentation time stamp). This shifts timestamps for all streams, so the first timestamp
		/// is always zero. If one stream starts first, it will always be zero, and the other streams shifted
		/// to maintain the correct relative time distance.
		void UpdatePTSOffset();

		/// Update File Info for audio streams
		void UpdateAudioInfo();

		/// Update File Info for video streams
		void UpdateVideoInfo();

		/// Update display-oriented geometry from source dimensions and orientation metadata
		void UpdateOrientedVideoInfo();

		/// Apply source orientation metadata to a decoded frame image
		void ApplyFrameOrientation(std::shared_ptr<openshot::Frame> frame);

	public:
		/// Final cache object used to hold final frames
		CacheMemory final_cache;

		/// Enable or disable seeking.  Seeking can more quickly locate the requested frame, but some
		/// codecs have trouble seeking, and can introduce artifacts or blank images into the video.
		bool enable_seek;

		/// @brief Constructor for FFmpegReader.
		///
		/// Sets (and possibly opens) the media file path,
		/// or throws an exception.
		/// @param path  The filesystem location to load
		/// @param inspect_reader  if true (the default), automatically open the media file and loads frame 1.
		FFmpegReader(const std::string& path, bool inspect_reader=true);
		/// @brief Constructor for FFmpegReader with duration strategy.
		///
		/// @param path  The filesystem location to load
		/// @param duration_strategy  Which duration source to prioritize
		/// @param inspect_reader  if true (the default), automatically open the media file and loads frame 1.
		FFmpegReader(const std::string& path, DurationStrategy duration_strategy, bool inspect_reader=true);

		/// Destructor
		virtual ~FFmpegReader();

		/// Close File
		void Close() override;

		/// Get the cache object used by this reader
		CacheMemory *GetCache() override { return &final_cache; };

		/// Get a shared pointer to a openshot::Frame object for a specific frame number of this reader.
		///
		/// @returns The requested frame of video
		/// @param requested_frame	The frame number that is requested.
		std::shared_ptr<openshot::Frame> GetFrame(int64_t requested_frame) override;

		/// Determine if reader is open or closed
		bool IsOpen() override { return is_open; };

		/// Return true if hardware decode was requested and successfully produced at least one frame
		bool HardwareDecodeSuccessful() const override;

		/// Return the type name of the class
		std::string Name() override { return "FFmpegReader"; };

		// Get and Set JSON methods
		std::string Json() const override; ///< Generate JSON string of this object
		void SetJson(const std::string value) override; ///< Load JSON string into this object
		Json::Value JsonValue() const override; ///< Generate Json::Value for this object
		void SetJsonValue(const Json::Value root) override; ///< Load Json::Value into this object

		/// Open File - which is called by the constructor automatically
		void Open() override;

		/// Return true if frame can be read with GetFrame()
		bool GetIsDurationKnown();
	};

}

#endif
