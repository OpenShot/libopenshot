/**
 * @file
 * @brief Source file for FFmpegReader class
 * @author Jonathan Thomas <jonathan@openshot.org>, Fabrice Bellard
 *
 * This file is originally based on the Libavformat API example, and then modified
 * by the libopenshot project.
 *
 * @ref License
 */

// Copyright (c) 2008-2024 OpenShot Studios, LLC, Fabrice Bellard
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "GpuMetrics.h"
#include <thread>	// for std::this_thread::sleep_for
#include <chrono>	// for std::chrono::milliseconds
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <vector>
#include <memory>
#include <sstream>
#include <unistd.h>

#include <QTransform>

#include "FFmpegUtilities.h"
#include "FFmpegColorRange.h"
#include "ColorManagement.h"

extern "C" {
#include <libavutil/mastering_display_metadata.h>
}
#include "PreviewSize.h"
#include "effects/CropHelpers.h"

#include "FFmpegReader.h"
#include "QtUtilities.h"
#ifdef OPENSHOT_ENABLE_GPU_FRAME
#include "GpuDevices.h"
#include "VulkanFrameImage.h"
#include "VulkanMemory.h"
#ifndef __APPLE__
#include "VulkanDecodeTrace.h"
#endif
#endif
#include "Exceptions.h"
#include "MemoryTrim.h"
#include "Timeline.h"
#include "Logger.h"

#define ENABLE_VAAPI 0

#if USE_HW_ACCEL
#define MAX_SUPPORTED_WIDTH 1950
#define MAX_SUPPORTED_HEIGHT 1100

#if ENABLE_VAAPI
#include "libavutil/hwcontext_vaapi.h"

typedef struct VAAPIDecodeContext {
	 VAProfile va_profile;
	 VAEntrypoint va_entrypoint;
	 VAConfigID va_config;
	 VAContextID va_context;

#if FF_API_STRUCT_VAAPI_CONTEXT
	// FF_DISABLE_DEPRECATION_WARNINGS
	int have_old_context;
	struct vaapi_context *old_context;
	AVBufferRef *device_ref;
	// FF_ENABLE_DEPRECATION_WARNINGS
#endif

	 AVHWDeviceContext *device;
	 AVVAAPIDeviceContext *hwctx;

	 AVHWFramesContext *frames;
	 AVVAAPIFramesContext *hwfc;

	 enum AVPixelFormat surface_format;
	 int surface_count;
 } VAAPIDecodeContext;
#endif // ENABLE_VAAPI
#endif // USE_HW_ACCEL


using namespace openshot;
namespace {
struct DecoderFrameDeleter {
    void operator()(AVFrame* frame) const { AV_FREE_FRAME(&frame); }
};
using DecoderFrame = std::unique_ptr<AVFrame, DecoderFrameDeleter>;
}


int hw_de_on = 0;
#if USE_HW_ACCEL
	AVPixelFormat hw_de_av_pix_fmt_global = AV_PIX_FMT_NONE;
	AVHWDeviceType hw_de_av_device_type_global = AV_HWDEVICE_TYPE_NONE;
#endif


FFmpegReader::FFmpegReader(const std::string &path, bool inspect_reader)
		: FFmpegReader(path, DurationStrategy::VideoPreferred, inspect_reader) {}

FFmpegReader::FFmpegReader(const std::string &path, DurationStrategy duration_strategy, bool inspect_reader)
		: path(path), pFormatCtx(NULL), videoStream(-1), audioStream(-1), pCodecCtx(NULL), aCodecCtx(NULL),
		  pStream(NULL), aStream(NULL), packet(NULL), pFrame(NULL), is_open(false), is_duration_known(false),
		  check_interlace(false), check_fps(false), duration_strategy(duration_strategy), previous_packet_location{-1, 0},
		  is_seeking(false), seeking_pts(0), seeking_frame(0), is_video_seek(true), seek_count(0),
		  seek_audio_frame_found(0), seek_video_frame_found(0), last_seek_max_frame(-1), seek_stagnant_count(0),
		  last_frame(0), largest_frame_processed(0), current_video_frame(0), audio_pts(0), video_pts(0),
		  hold_packet(false), pts_offset_seconds(0.0), audio_pts_seconds(0.0), video_pts_seconds(0.0),
		  NO_PTS_OFFSET(-99999), source_width(0), source_height(0), source_rotation(0.0), enable_seek(true) {

	// Initialize FFMpeg, and register all formats and codecs
	AV_REGISTER_ALL
	AVCODEC_REGISTER_ALL

	// Init timestamp offsets
	pts_offset_seconds = NO_PTS_OFFSET;
	video_pts_seconds = NO_PTS_OFFSET;
	audio_pts_seconds = NO_PTS_OFFSET;

	// Init cache
	const int init_working_cache_frames = std::max(Settings::Instance()->CACHE_MIN_FRAMES, OPEN_MP_NUM_PROCESSORS * 4);
	const int init_final_cache_frames = std::max(Settings::Instance()->CACHE_MIN_FRAMES, OPEN_MP_NUM_PROCESSORS * 4);
	working_cache.working = true; // Unpaired audio/video is in flight, not disposable.
	working_cache.SetMaxBytesFromInfo(init_working_cache_frames, info.width, info.height, info.sample_rate, info.channels);
	final_cache.SetMaxBytesFromInfo(init_final_cache_frames, info.width, info.height, info.sample_rate, info.channels);

	// Open and Close the reader, to populate its attributes (such as height, width, etc...)
	if (inspect_reader) {
		Open();
		Close();
	}
}

FFmpegReader::~FFmpegReader() {
	if (is_open)
		// Auto close reader if not already done
		Close();
}

// This struct holds the associated video frame and starting sample # for an audio packet.
bool AudioLocation::is_near(AudioLocation location, int samples_per_frame, int64_t amount) {
	// Is frame even close to this one?
	if (abs(location.frame - frame) >= 2)
		// This is too far away to be considered
		return false;

	// Note that samples_per_frame can vary slightly frame to frame when the
	// audio sampling rate is not an integer multiple of the video fps.
	int64_t diff = samples_per_frame * (location.frame - frame) + location.sample_start - sample_start;
	if (abs(diff) <= amount)
		// close
		return true;

	// not close
	return false;
}

#if USE_HW_ACCEL

// Get hardware pix format
static enum AVPixelFormat get_hw_dec_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && defined(__APPLE__)
    if (ctx->hw_device_ctx && reinterpret_cast<AVHWDeviceContext*>(ctx->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX) {
        for (auto format = pix_fmts; *format != AV_PIX_FMT_NONE; ++format)
            if (*format == AV_PIX_FMT_VIDEOTOOLBOX) return *format;
        return avcodec_default_get_format(ctx, pix_fmts);
    }
#endif
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	if (ctx->hw_device_ctx && reinterpret_cast<AVHWDeviceContext*>(ctx->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_VULKAN) {
		for (auto format = pix_fmts; *format != AV_PIX_FMT_NONE; ++format)
			if (*format == AV_PIX_FMT_VULKAN) return *format;
		return avcodec_default_get_format(ctx, pix_fmts);
	}
#endif
	const enum AVPixelFormat *p;

	// Prefer only the format matching the selected hardware decoder
	int selected = openshot::Settings::Instance()->HARDWARE_DECODER;

	for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
		switch (*p) {
#if defined(__linux__)
			// Linux pix formats
			case AV_PIX_FMT_VAAPI:
				if (selected == 1) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_VAAPI;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_VAAPI;
					return *p;
				}
				break;
			case AV_PIX_FMT_VDPAU:
				if (selected == 6) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_VDPAU;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_VDPAU;
					return *p;
				}
				break;
#endif
#if defined(_WIN32)
			// Windows pix formats
			case AV_PIX_FMT_DXVA2_VLD:
				if (selected == 3) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_DXVA2_VLD;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_DXVA2;
					return *p;
				}
				break;
			case AV_PIX_FMT_D3D11:
				if (selected == 4) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_D3D11;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_D3D11VA;
					return *p;
				}
				break;
#endif
#if defined(__APPLE__)
			// Apple pix formats
			case AV_PIX_FMT_VIDEOTOOLBOX:
				if (selected == 5) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_VIDEOTOOLBOX;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
					return *p;
				}
				break;
#endif
				// Cross-platform pix formats
			case AV_PIX_FMT_CUDA:
				if (selected == 2) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_CUDA;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_CUDA;
					return *p;
				}
				break;
			case AV_PIX_FMT_QSV:
				if (selected == 7) {
					hw_de_av_pix_fmt_global = AV_PIX_FMT_QSV;
					hw_de_av_device_type_global = AV_HWDEVICE_TYPE_QSV;
					return *p;
				}
				break;
			default:
				// This is only here to silence unused-enum warnings
				break;
		}
	}
	Logger::Instance()->AppendDebugMethod("FFmpegReader::get_hw_dec_format (Unable to decode this file using hardware decode)");
	return AV_PIX_FMT_NONE;
}

int FFmpegReader::IsHardwareDecodeSupported(int codecid)
{
	int ret;
	switch (codecid) {
		case AV_CODEC_ID_H264:
		case AV_CODEC_ID_MPEG2VIDEO:
		case AV_CODEC_ID_VC1:
		case AV_CODEC_ID_WMV1:
		case AV_CODEC_ID_WMV2:
		case AV_CODEC_ID_WMV3:
			ret = 1;
			break;
		default :
			ret = 0;
			break;
	}
	return ret;
}
#endif // USE_HW_ACCEL

namespace {

// Reads the bit fields of one H.264 parameter set.
class H264BitReader {
public:
	// Drops the NAL header byte and the emulation prevention bytes (00 00 03).
	H264BitReader(const uint8_t* nal, size_t size) {
		for (size_t i = 1; i < size; ++i) {
			if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0)
				continue;
			data.push_back(nal[i]);
		}
	}
	uint32_t Bits(int count) {
		uint32_t value = 0;
		while (count-- > 0) {
			if (position >= data.size() * 8) {
				valid = false;
				return 0;
			}
			value = (value << 1) | ((data[position / 8] >> (7 - position % 8)) & 1);
			++position;
		}
		return value;
	}
	uint32_t UnsignedGolomb() {
		int zeros = 0;
		while (valid && Bits(1) == 0) {
			if (++zeros > 31) {
				valid = false;
				return 0;
			}
		}
		return valid ? ((1u << zeros) - 1 + Bits(zeros)) : 0;
	}
	void SkipGolomb() { UnsignedGolomb(); }
	// True while fields remain before the final stop bit.
	bool MoreData() const {
		size_t last = data.size() * 8;
		while (last > 0 && !((data[(last - 1) / 8] >> (7 - (last - 1) % 8)) & 1))
			--last;
		return last > 0 && position < last - 1;
	}
	bool valid = true;
private:
	std::vector<uint8_t> data;
	size_t position = 0;
};

bool H264SpsHasScalingMatrix(const uint8_t* nal, size_t size) {
	H264BitReader bits(nal, size);
	const uint32_t profile = bits.Bits(8);
	bits.Bits(16);			// constraint flags, level
	bits.SkipGolomb();		// seq_parameter_set_id
	// Only the High family of profiles can carry scaling matrices.
	static const uint32_t high_profiles[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
	if (std::find(std::begin(high_profiles), std::end(high_profiles), profile) == std::end(high_profiles))
		return false;
	if (bits.UnsignedGolomb() == 3)	// chroma_format_idc
		bits.Bits(1);				// separate_colour_plane_flag
	bits.SkipGolomb();		// bit_depth_luma_minus8
	bits.SkipGolomb();		// bit_depth_chroma_minus8
	bits.Bits(1);			// qpprime_y_zero_transform_bypass_flag
	const bool present = bits.Bits(1);	// seq_scaling_matrix_present_flag
	return bits.valid && present;
}

bool H264PpsHasScalingMatrix(const uint8_t* nal, size_t size) {
	H264BitReader bits(nal, size);
	bits.SkipGolomb();		// pic_parameter_set_id
	bits.SkipGolomb();		// seq_parameter_set_id
	bits.Bits(2);			// entropy_coding_mode_flag, pic order present flag
	if (bits.UnsignedGolomb() != 0)	// slice groups: not allowed alongside scaling matrices
		return false;
	bits.SkipGolomb();		// num_ref_idx_l0_default_active_minus1
	bits.SkipGolomb();		// num_ref_idx_l1_default_active_minus1
	bits.Bits(3);			// weighted_pred_flag, weighted_bipred_idc
	bits.SkipGolomb();		// pic_init_qp_minus26
	bits.SkipGolomb();		// pic_init_qs_minus26
	bits.SkipGolomb();		// chroma_qp_index_offset
	bits.Bits(3);			// deblocking control, constrained intra, redundant pic count
	if (!bits.valid || !bits.MoreData())
		return false;
	bits.Bits(1);			// transform_8x8_mode_flag
	const bool present = bits.Bits(1);	// pic_scaling_matrix_present_flag
	return bits.valid && present;
}

bool H264NalHasScalingMatrix(const uint8_t* nal, size_t size) {
	if (size < 2)
		return false;
	const int type = nal[0] & 0x1f;
	return (type == 7 && H264SpsHasScalingMatrix(nal, size)) ||
	       (type == 8 && H264PpsHasScalingMatrix(nal, size));
}

} // namespace

bool openshot::H264HasCustomScalingMatrix(const uint8_t* extradata, int size) {
	if (!extradata || size < 4)
		return false;
	const size_t length = size;
	if (extradata[0] == 1 && length >= 7) {
		// avcC (MP4, MOV, MKV): counted lists of SPS, then PPS, each with a 16-bit size.
		size_t position = 5;
		for (int list = 0; list < 2; ++list) {
			if (position >= length)
				return false;
			int count = extradata[position++] & (list == 0 ? 0x1f : 0xff);
			while (count-- > 0) {
				if (position + 2 > length)
					return false;
				const size_t nal_size = (extradata[position] << 8) | extradata[position + 1];
				position += 2;
				if (position + nal_size > length)
					return false;
				if (H264NalHasScalingMatrix(extradata + position, nal_size))
					return true;
				position += nal_size;
			}
		}
		return false;
	}
	// Annex B (MPEG-TS, raw streams): parameter sets separated by 00 00 01.
	size_t start = length;
	for (size_t i = 0; i + 3 <= length; ++i) {
		const bool at_start_code = extradata[i] == 0 && extradata[i + 1] == 0 && extradata[i + 2] == 1;
		if (!at_start_code && i + 3 < length)
			continue;
		const size_t end = at_start_code ? i : length;
		if (start < end && H264NalHasScalingMatrix(extradata + start, end - start))
			return true;
		if (at_start_code)
			start = i + 3;
	}
	return false;
}

bool openshot::IntelVulkanWorkaroundsEnabled() {
	const char* setting = std::getenv("OPENSHOT_INTEL_VULKAN_WORKAROUNDS");
	if (setting && *setting)
		return std::strcmp(setting, "0") != 0;
#ifdef OPENSHOT_INTEL_VULKAN_WORKAROUNDS_DEFAULT
	return OPENSHOT_INTEL_VULKAN_WORKAROUNDS_DEFAULT;
#else
	return true;
#endif
}

void FFmpegReader::Open() {
	// Check lifecycle state only after any in-flight Open/Close has finished.
	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);
	// Open reader if not already open
	if (!is_open) {

		// Initialize format context
		pFormatCtx = NULL;
		{
			hw_de_on = (!force_sw_decode && openshot::Settings::Instance()->HARDWARE_DECODER != 0 ? 1 : 0);
#ifdef OPENSHOT_ENABLE_GPU_FRAME
			// GPU builds decode through Vulkan unless the CPU backend is selected
			// at runtime. Decode failures reopen this reader in software.
			hw_de_on = !force_sw_decode && VulkanRenderingEnabled();
			vulkan_processor.reset();
#endif
			hw_decode_failed = false;
			hw_decode_hard_failure = false;
			hw_decode_error_count = 0;
			hw_decode_succeeded = false;
			Logger::Instance()->AppendDebugMethod("Decode hardware acceleration settings", "hw_de_on", hw_de_on, "HARDWARE_DECODER", openshot::Settings::Instance()->HARDWARE_DECODER);
		}

		// Open video file
		if (avformat_open_input(&pFormatCtx, path.c_str(), NULL, NULL) != 0)
			throw InvalidFile("FFmpegReader could not open media file.", path);

		// Retrieve stream information
		if (avformat_find_stream_info(pFormatCtx, NULL) < 0)
			throw NoStreamsFound("No streams found in file.", path);

		videoStream = -1;
		audioStream = -1;

		// Init end-of-file detection variables
		packet_status.reset(true);

		// Loop through each stream, and identify the video and audio stream index
		for (unsigned int i = 0; i < pFormatCtx->nb_streams; i++) {
			// Is this a video stream?
			if (AV_GET_CODEC_TYPE(pFormatCtx->streams[i]) == AVMEDIA_TYPE_VIDEO && videoStream < 0) {
				videoStream = i;
				packet_status.video_eof = false;
				packet_status.packets_eof = false;
				packet_status.end_of_file = false;
			}
			// Is this an audio stream?
			if (AV_GET_CODEC_TYPE(pFormatCtx->streams[i]) == AVMEDIA_TYPE_AUDIO && audioStream < 0) {
				audioStream = i;
				packet_status.audio_eof = false;
				packet_status.packets_eof = false;
				packet_status.end_of_file = false;
			}
		}
		if (videoStream == -1 && audioStream == -1)
			throw NoStreamsFound("No video or audio streams found in this file.", path);

		// A video stream with no duration is either a still image or a raw video
		// stream with no container. Count its packets (once) to tell which.
		if (videoStream != -1)
			ScanRawVideoStream();
		raw_video.next_packet = -raw_video.skipped_packets;
		raw_video.next_frame = 0;
		raw_video.drop_before = 0;
		raw_video.skip_frame = false;
		raw_video.shown_keyframe = -1;
		raw_video.leading_keyframe = -1;

		// Is there a video stream?
		if (videoStream != -1) {
			// Set the stream index
			info.video_stream_index = videoStream;

			// Set the codec and codec context pointers
			pStream = pFormatCtx->streams[videoStream];

			// Find the codec ID from stream
			const AVCodecID codecId = AV_FIND_DECODER_CODEC_ID(pStream);

			// Get codec and codec context from stream
			const AVCodec *pCodec = avcodec_find_decoder(codecId);
#ifdef OPENSHOT_ENABLE_GPU_FRAME
			bool intel_av1_on_cpu = false;
#ifndef __APPLE__
			intel_av1_on_cpu = codecId == AV_CODEC_ID_AV1 && hw_de_on &&
				UseSoftwareForIntelAv1(ActiveGpuDevice().vendor, IntelVulkanWorkaroundsEnabled());
			if (intel_av1_on_cpu && !decode_workaround_logged) {
				decode_workaround_logged = true;
				Logger::Instance()->Log(
					"Intel Vulkan workaround: AV1 decodes on the CPU "
					"(OPENSHOT_INTEL_VULKAN_WORKAROUNDS=0 disables this): " + path,
					Logger::LevelInfo);
			}
#endif
			// Full FFmpeg builds prefer libdav1d for AV1, but that decoder cannot
			// produce Vulkan frames. Keep it as the default for software decoding.
			if (codecId == AV_CODEC_ID_AV1 && hw_de_on && !intel_av1_on_cpu && VulkanAv1DecodeSupported()) {
				const AVCodec* native_av1 = avcodec_find_decoder_by_name("av1");
				if (native_av1)
					pCodec = native_av1;
			}
#endif
			if (!pCodec)
				throw InvalidCodec("A valid video codec could not be found for this file.", path);
			AVDictionary *opts = NULL;
			int retry_decode_open = 2;
			// If hw accel is selected but hardware cannot handle repeat with software decoding
			do {
				pCodecCtx = AV_GET_CODEC_CONTEXT(pStream, pCodec);
#if USE_HW_ACCEL
				if (hw_de_on && (retry_decode_open==2)) {
					// Up to here no decision is made if hardware or software decode
					hw_de_supported = IsHardwareDecodeSupported(pCodecCtx->codec_id);
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					hw_de_supported = 0;
					for (int index = 0; const AVCodecHWConfig* config = avcodec_get_hw_config(pCodec, index); ++index) {
						if (config->device_type ==
#ifdef __APPLE__
                            AV_HWDEVICE_TYPE_VIDEOTOOLBOX &&
#else
                            AV_HWDEVICE_TYPE_VULKAN &&
#endif
							(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
							hw_de_supported = 1;
							break;
						}
					}
#ifndef __APPLE__
					if (intel_av1_on_cpu)
						hw_de_supported = 0;
#ifdef __linux__
					if (hw_de_supported && codecId == AV_CODEC_ID_H264 &&
							UseSoftwareForNvidiaH264(ActiveGpuDevice().vendor, avcodec_version() >> 16)) {
						hw_de_supported = 0;
						if (!decode_workaround_logged) {
							decode_workaround_logged = true;
							Logger::Instance()->Log(
								"NVIDIA Vulkan workaround: decoding H.264 on CPU with Linux libavcodec 60 "
								"to avoid a native crash (#6299)", Logger::LevelInfo);
						}
					}
#endif
					if (hw_de_supported && codecId == AV_CODEC_ID_H264 &&
						H264HasCustomScalingMatrix(pStream->codecpar->extradata, pStream->codecpar->extradata_size) &&
						UseSoftwareForIntelH264(ActiveGpuDevice().vendor, true, IntelVulkanWorkaroundsEnabled())) {
						hw_de_supported = 0;
						if (!decode_workaround_logged) {
							decode_workaround_logged = true;
							Logger::Instance()->Log(
								"Intel Vulkan workaround: H.264 with custom scaling matrices decodes on the CPU "
								"(OPENSHOT_INTEL_VULKAN_WORKAROUNDS=0 disables this): " + path,
								Logger::LevelInfo);
						}
					}
#endif
#endif
				}
#endif
				retry_decode_open = 0;

				// Set number of threads equal to number of processors (not to exceed 16)
				pCodecCtx->thread_count = std::min(FF_VIDEO_NUM_PROCESSORS, 16);

				// Init options
				av_dict_set(&opts, "strict", "experimental", 0);
#if USE_HW_ACCEL
				if (hw_de_on && hw_de_supported) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					// Vulkan decode surfaces must not be held by frame-thread workers
					// while the consumer waits on their timeline semaphores.
					pCodecCtx->thread_type = FF_THREAD_SLICE;
#endif
					// Open Hardware Acceleration
					int i_decoder_hw = 0;
					char adapter[256];
					char *adapter_ptr = NULL;
					int adapter_num;
					adapter_num = openshot::Settings::Instance()->HW_DE_DEVICE_SET;
					Logger::Instance()->AppendDebugMethod("Hardware decoding device number", "adapter_num", adapter_num);

					// Set hardware pix format (callback)
					pCodecCtx->get_format = get_hw_dec_format;

					if (adapter_num < 3 && adapter_num >=0) {
#if defined(__linux__)
						snprintf(adapter,sizeof(adapter),"/dev/dri/renderD%d", adapter_num+128);
						adapter_ptr = adapter;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
								case 1:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VAAPI;
									break;
								case 2:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_CUDA;
									break;
								case 6:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VDPAU;
									break;
								case 7:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
									break;
								default:
									hw_de_av_device_type = AV_HWDEVICE_TYPE_VAAPI;
									break;
							}

#elif defined(_WIN32)
						adapter_ptr = NULL;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
							case 2:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_CUDA;
								break;
							case 3:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_DXVA2;
								break;
							case 4:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_D3D11VA;
								break;
							case 7:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
								break;
							default:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_DXVA2;
								break;
						}
#elif defined(__APPLE__)
						adapter_ptr = NULL;
						i_decoder_hw = openshot::Settings::Instance()->HARDWARE_DECODER;
						switch (i_decoder_hw) {
							case 5:
								hw_de_av_device_type =  AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
								break;
							case 7:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_QSV;
								break;
							default:
								hw_de_av_device_type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
								break;
						}
#endif

					} else {
						adapter_ptr = NULL; // Just to be sure
					}

					// Check if it is there and writable
#if defined(__linux__)
					if( adapter_ptr != NULL && access( adapter_ptr, W_OK ) == 0 ) {
#elif defined(_WIN32)
					if( adapter_ptr != NULL ) {
#elif defined(__APPLE__)
					if( adapter_ptr != NULL ) {
#endif
						Logger::Instance()->AppendDebugMethod("Decode Device present using device");
					}
					else {
						adapter_ptr = NULL;  // use default
						Logger::Instance()->AppendDebugMethod("Decode Device not present using default");
					}

#ifdef OPENSHOT_ENABLE_GPU_FRAME
#ifdef __APPLE__
                    hw_de_av_device_type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#else
					hw_de_av_device_type = AV_HWDEVICE_TYPE_VULKAN;
#endif
					adapter_ptr = nullptr;
#endif
					hw_device_ctx = NULL;
					// Here the first hardware initialisations are made
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
					if (CreateSharedVulkanDevice(&hw_device_ctx) >= 0) {
#else
					if (av_hwdevice_ctx_create(&hw_device_ctx, hw_de_av_device_type, adapter_ptr, NULL, 0) >= 0) {
#endif
						const char* hw_name = av_hwdevice_get_type_name(hw_de_av_device_type);
						std::string hw_msg = "HW decode active: ";
						hw_msg += (hw_name ? hw_name : "unknown");
						Logger::Instance()->Log(hw_msg);
						if (!(pCodecCtx->hw_device_ctx = av_buffer_ref(hw_device_ctx))) {
							throw InvalidCodec("Hardware device reference create failed.", path);
						}

						/*
						av_buffer_unref(&ist->hw_frames_ctx);
						ist->hw_frames_ctx = av_hwframe_ctx_alloc(hw_device_ctx);
						if (!ist->hw_frames_ctx) {
							av_log(avctx, AV_LOG_ERROR, "Error creating a CUDA frames context\n");
							return AVERROR(ENOMEM);
						}

						frames_ctx = (AVHWFramesContext*)ist->hw_frames_ctx->data;

						frames_ctx->format = AV_PIX_FMT_CUDA;
						frames_ctx->sw_format = avctx->sw_pix_fmt;
						frames_ctx->width = avctx->width;
						frames_ctx->height = avctx->height;

						av_log(avctx, AV_LOG_DEBUG, "Initializing CUDA frames context: sw_format = %s, width = %d, height = %d\n",
								av_get_pix_fmt_name(frames_ctx->sw_format), frames_ctx->width, frames_ctx->height);


						ret = av_hwframe_ctx_init(pCodecCtx->hw_device_ctx);
						ret = av_hwframe_ctx_init(ist->hw_frames_ctx);
						if (ret < 0) {
						  av_log(avctx, AV_LOG_ERROR, "Error initializing a CUDA frame pool\n");
						  return ret;
						}
						*/
					}
					else {
						Logger::Instance()->Log("HW decode active: no (falling back to software)");
#ifdef OPENSHOT_ENABLE_GPU_FRAME
						hw_de_supported = 0;
						pCodecCtx->get_format = avcodec_default_get_format;
#else
						throw InvalidCodec("Hardware device create failed.", path);
#endif
					}
				}
#endif // USE_HW_ACCEL

				// Disable per-frame threading for album arts
				// Using FF_THREAD_FRAME adds one frame decoding delay per thread,
				// but there's only one frame in this case.
				if (HasAlbumArt())
				{
					pCodecCtx->thread_type &= ~FF_THREAD_FRAME;
				}

				// Open video codec
				int avcodec_return = avcodec_open2(pCodecCtx, pCodec, &opts);
				if (avcodec_return < 0) {
					std::stringstream avcodec_error_msg;
					avcodec_error_msg << "A video codec was found, but could not be opened. Error: " << av_err2string(avcodec_return);
					throw InvalidCodec(avcodec_error_msg.str(), path);
				}

#if USE_HW_ACCEL
				if (hw_de_on && hw_de_supported) {
					AVHWFramesConstraints *constraints = NULL;
					void *hwconfig = NULL;
					hwconfig = av_hwdevice_hwconfig_alloc(hw_device_ctx);

// TODO: needs va_config!
#if ENABLE_VAAPI
					((AVVAAPIHWConfig *)hwconfig)->config_id = ((VAAPIDecodeContext *)(pCodecCtx->priv_data))->va_config;
					constraints = av_hwdevice_get_hwframe_constraints(hw_device_ctx,hwconfig);
#endif // ENABLE_VAAPI
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					constraints = av_hwdevice_get_hwframe_constraints(hw_device_ctx, nullptr);
#endif
					if (constraints) {
						if (pCodecCtx->coded_width < constraints->min_width  	||
								pCodecCtx->coded_height < constraints->min_height ||
								pCodecCtx->coded_width > constraints->max_width  	||
								pCodecCtx->coded_height > constraints->max_height) {
							Logger::Instance()->AppendDebugMethod("DIMENSIONS ARE TOO LARGE for hardware acceleration\n");
							hw_de_supported = 0;
							retry_decode_open = 1;
							AV_FREE_CONTEXT(pCodecCtx);
							if (hw_device_ctx) {
								av_buffer_unref(&hw_device_ctx);
								hw_device_ctx = NULL;
							}
						}
						else {
							// All is just peachy
							Logger::Instance()->AppendDebugMethod("\nDecode hardware acceleration is used\n", "Min width :", constraints->min_width, "Min Height :", constraints->min_height, "MaxWidth :", constraints->max_width, "MaxHeight :", constraints->max_height, "Frame width :", pCodecCtx->coded_width, "Frame height :", pCodecCtx->coded_height);
							retry_decode_open = 0;
						}
						av_hwframe_constraints_free(&constraints);
						if (hwconfig) {
							av_freep(&hwconfig);
						}
					}
					else {
						int max_h, max_w;
						//max_h = ((getenv( "LIMIT_HEIGHT_MAX" )==NULL) ? MAX_SUPPORTED_HEIGHT : atoi(getenv( "LIMIT_HEIGHT_MAX" )));
						max_h = openshot::Settings::Instance()->DE_LIMIT_HEIGHT_MAX;
						//max_w = ((getenv( "LIMIT_WIDTH_MAX" )==NULL) ? MAX_SUPPORTED_WIDTH : atoi(getenv( "LIMIT_WIDTH_MAX" )));
						max_w = openshot::Settings::Instance()->DE_LIMIT_WIDTH_MAX;
						Logger::Instance()->AppendDebugMethod("Constraints could not be found using default limit\n");
						//cerr << "Constraints could not be found using default limit\n";
						if (pCodecCtx->coded_width < 0  	||
								pCodecCtx->coded_height < 0 	||
								pCodecCtx->coded_width > max_w ||
								pCodecCtx->coded_height > max_h ) {
							Logger::Instance()->AppendDebugMethod("DIMENSIONS ARE TOO LARGE for hardware acceleration\n", "Max Width :", max_w, "Max Height :", max_h, "Frame width :", pCodecCtx->coded_width, "Frame height :", pCodecCtx->coded_height);
							hw_de_supported = 0;
							retry_decode_open = 1;
							AV_FREE_CONTEXT(pCodecCtx);
							if (hw_device_ctx) {
								av_buffer_unref(&hw_device_ctx);
								hw_device_ctx = NULL;
							}
						}
						else {
							Logger::Instance()->AppendDebugMethod("\nDecode hardware acceleration is used\n", "Max Width :", max_w, "Max Height :", max_h, "Frame width :", pCodecCtx->coded_width, "Frame height :", pCodecCtx->coded_height);
							retry_decode_open = 0;
						}
					}
				} // if hw_de_on && hw_de_supported
				else {
					Logger::Instance()->AppendDebugMethod("\nDecode in software is used\n");
				}
#else
				retry_decode_open = 0;
#endif // USE_HW_ACCEL
			} while (retry_decode_open); // retry_decode_open
			// Free options
			av_dict_free(&opts);

			// Update the File Info struct with video details (if a video stream is found)
			UpdateVideoInfo();
		}

		// Is there an audio stream?
		if (audioStream != -1) {
			// Set the stream index
			info.audio_stream_index = audioStream;

			// Get a pointer to the codec context for the audio stream
			aStream = pFormatCtx->streams[audioStream];

			// Find the codec ID from stream
			AVCodecID codecId = AV_FIND_DECODER_CODEC_ID(aStream);

			// Get codec and codec context from stream
			const AVCodec *aCodec = avcodec_find_decoder(codecId);
			aCodecCtx = AV_GET_CODEC_CONTEXT(aStream, aCodec);

			// Audio encoding does not typically use more than 2 threads (most codecs use 1 thread)
			aCodecCtx->thread_count = std::min(FF_AUDIO_NUM_PROCESSORS, 2);

			bool audio_opened = false;
			if (aCodec != NULL) {
				// Init options
				AVDictionary *opts = NULL;
				av_dict_set(&opts, "strict", "experimental", 0);

				// Open audio codec
				audio_opened = (avcodec_open2(aCodecCtx, aCodec, &opts) >= 0);

				// Free options
				av_dict_free(&opts);
			}

			if (audio_opened) {
				// Update the File Info struct with audio details (if an audio stream is found)
				UpdateAudioInfo();

				// Disable malformed audio stream metadata (prevents divide-by-zero / invalid resampling math)
				const bool invalid_audio_info =
					(info.channels <= 0) ||
					(info.sample_rate <= 0) ||
					(info.audio_timebase.num <= 0) ||
					(info.audio_timebase.den <= 0) ||
					(aCodecCtx->sample_fmt == AV_SAMPLE_FMT_NONE);
				if (invalid_audio_info) {
					Logger::Instance()->AppendDebugMethod(
						"FFmpegReader::Open (Disable invalid audio stream)",
						"channels", info.channels,
						"sample_rate", info.sample_rate,
						"audio_timebase.num", info.audio_timebase.num,
						"audio_timebase.den", info.audio_timebase.den,
						"sample_fmt", static_cast<int>(aCodecCtx ? aCodecCtx->sample_fmt : AV_SAMPLE_FMT_NONE));
					info.has_audio = false;
					info.audio_stream_index = -1;
					audioStream = -1;
					packet_status.audio_eof = true;
					if (aCodecCtx) {
						if (avcodec_is_open(aCodecCtx)) {
							avcodec_flush_buffers(aCodecCtx);
						}
						AV_FREE_CONTEXT(aCodecCtx);
						aCodecCtx = nullptr;
					}
					aStream = nullptr;
				}
			} else {
				// Keep decoding video, but disable bad/unsupported audio stream.
				Logger::Instance()->AppendDebugMethod(
					"FFmpegReader::Open (Audio codec unavailable; disabling audio)",
					"audioStream", audioStream);
				info.has_audio = false;
				info.audio_stream_index = -1;
				audioStream = -1;
				packet_status.audio_eof = true;
				if (aCodecCtx) {
					AV_FREE_CONTEXT(aCodecCtx);
					aCodecCtx = nullptr;
				}
				aStream = nullptr;
			}
		}

		// Guard invalid frame-rate / timebase values from malformed streams.
		if (info.fps.num <= 0 || info.fps.den <= 0) {
			Logger::Instance()->AppendDebugMethod(
				"FFmpegReader::Open (Invalid FPS detected; applying fallback)",
				"fps.num", info.fps.num,
				"fps.den", info.fps.den);
			info.fps.num = 30;
			info.fps.den = 1;
		}
		if (info.video_timebase.num <= 0 || info.video_timebase.den <= 0) {
			Logger::Instance()->AppendDebugMethod(
				"FFmpegReader::Open (Invalid video_timebase detected; applying fallback)",
				"video_timebase.num", info.video_timebase.num,
				"video_timebase.den", info.video_timebase.den);
			info.video_timebase = info.fps.Reciprocal();
		}

		// Add format metadata (if any)
		AVDictionaryEntry *tag = NULL;
		while ((tag = av_dict_get(pFormatCtx->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
			QString str_key = tag->key;
			QString str_value = tag->value;
			info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
		}

		// Process video stream side data (rotation, spherical metadata, etc)
		hdr_peak_nits = 0.0;
		sdr_converter.reset();
		for (unsigned int i = 0; i < pFormatCtx->nb_streams; i++) {
			AVStream* st = pFormatCtx->streams[i];
			if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
				size_t side_data_size = 0;
				if (static_cast<int>(i) == videoStream) {
					// HDR10 static metadata sets the tone mapping peak (MaxCLL, then mastering peak).
					const uint8_t *light = ffmpeg_stream_get_side_data(
						st, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, &side_data_size);
					if (light && side_data_size >= sizeof(AVContentLightMetadata))
						hdr_peak_nits = reinterpret_cast<const AVContentLightMetadata *>(light)->MaxCLL;
					const uint8_t *mastering = ffmpeg_stream_get_side_data(
						st, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, &side_data_size);
					if (hdr_peak_nits <= 0.0 && mastering && side_data_size >= sizeof(AVMasteringDisplayMetadata)) {
						const auto *display = reinterpret_cast<const AVMasteringDisplayMetadata *>(mastering);
						if (display->has_luminance && display->max_luminance.den > 0)
							hdr_peak_nits = av_q2d(display->max_luminance);
					}
				}
				const uint8_t *displaymatrix = ffmpeg_stream_get_side_data(
					st, AV_PKT_DATA_DISPLAYMATRIX, &side_data_size);
				if (displaymatrix &&
					side_data_size >= 9 * sizeof(int32_t) &&
					!info.metadata.count("rotate")) {
					double rotation = -av_display_rotation_get(
						reinterpret_cast<const int32_t *>(displaymatrix));
					if (std::isnan(rotation))
						rotation = 0;
					info.metadata["rotate"] = std::to_string(rotation);
				}

				const uint8_t *spherical = ffmpeg_stream_get_side_data(
					st, AV_PKT_DATA_SPHERICAL, &side_data_size);
				if (spherical && side_data_size >= sizeof(AVSphericalMapping)) {
					info.metadata["spherical"] = "1";

					const AVSphericalMapping *map =
						reinterpret_cast<const AVSphericalMapping *>(spherical);
					const char *proj_name = av_spherical_projection_name(map->projection);
					info.metadata["spherical_projection"] = proj_name ? proj_name : "unknown";

					auto to_deg = [](int32_t v) {
						return static_cast<double>(v) / 65536.0;
					};
					info.metadata["spherical_yaw"] = std::to_string(to_deg(map->yaw));
					info.metadata["spherical_pitch"] = std::to_string(to_deg(map->pitch));
					info.metadata["spherical_roll"] = std::to_string(to_deg(map->roll));
				}
				break;
			}
		}
		UpdateOrientedVideoInfo();

		// Init previous audio location to zero
		previous_packet_location.frame = -1;
		previous_packet_location.sample_start = 0;

		// Adjust cache size based on size of frame and audio
		const int working_cache_frames = std::max(Settings::Instance()->CACHE_MIN_FRAMES, int(OPEN_MP_NUM_PROCESSORS * info.fps.ToDouble() * 2));
		const int final_cache_frames = std::max(Settings::Instance()->CACHE_MIN_FRAMES, OPEN_MP_NUM_PROCESSORS * 2);
		working_cache.SetMaxBytesFromInfo(working_cache_frames, info.width, info.height, info.sample_rate, info.channels);
		final_cache.SetMaxBytesFromInfo(final_cache_frames, info.width, info.height, info.sample_rate, info.channels);
		if (!info.has_video && info.has_audio && info.sample_rate > 0 && info.channels > 0 && info.fps.ToDouble() > 0.0) {
			// Audio-only frames carry no image, so a width x height budget is never
			// reached. The cache would then keep every frame of the file, and since
			// CacheMemory rescans its frames on each insert, long reads turn quadratic.
			const int64_t samples_per_frame = static_cast<int64_t>(std::ceil(info.sample_rate / info.fps.ToDouble()));
			const int64_t audio_frame_bytes = samples_per_frame * info.channels * static_cast<int64_t>(sizeof(float));
			final_cache.SetMaxBytes(final_cache_frames * audio_frame_bytes);
		}

		// Scan PTS for any offsets (i.e. non-zero starting streams). At least 1 stream must start at zero timestamp.
		// This method allows us to shift timestamps to ensure at least 1 stream is starting at zero.
		UpdatePTSOffset();

		// Override an invalid framerate
		if (info.fps.ToFloat() > 240.0f || (info.fps.num <= 0 || info.fps.den <= 0) || info.video_length <= 0) {
			// Calculate FPS, duration, video bit rate, and video length manually
			// by scanning through all the video stream packets
			CheckFPS();
		}

		// Mark as "open"
		is_open = true;

		// Seek back to beginning of file (if not already seeking)
		if (!is_seeking) {
			Seek(1);
		}
	}
}

void FFmpegReader::Close() {
	// A queued close must not clean up contexts released by an earlier caller.
	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);
	// Close all objects, if reader is 'open'
	if (is_open) {

		// Mark as "closed"
		is_open = false;
		RemoveAVFrame(pFrame);
#ifdef OPENSHOT_ENABLE_GPU_FRAME
		vulkan_processor.reset();
#endif

		// Keep track of most recent packet
		AVPacket *recent_packet = packet;

		// Discard pending decoder output on close. Draining would allocate and
		// cache frames that are immediately discarded, and can throw before
		// resources are released (especially when closing under memory pressure).
		packet = NULL;

		// Remove packet
		if (recent_packet) {
			RemoveAVPacket(recent_packet);
		}

		// Close the video codec
		if (info.has_video) {
			if(avcodec_is_open(pCodecCtx)) {
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                TraceVulkanDecoderCall("close flush begin", this, pCodecCtx, nullptr);
#endif
				avcodec_flush_buffers(pCodecCtx);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                TraceVulkanDecoderCall("close flush complete", this, pCodecCtx, nullptr);
#endif
			}
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
            TraceVulkanDecoderCall("close codec begin", this, pCodecCtx, nullptr);
#endif
			AV_FREE_CONTEXT(pCodecCtx);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
            TraceVulkanDecoderCall("close codec complete", this, nullptr, nullptr);
#endif
#if USE_HW_ACCEL
			if (hw_de_on) {
				if (hw_device_ctx) {
					av_buffer_unref(&hw_device_ctx);
					hw_device_ctx = NULL;
				}
			}
#endif // USE_HW_ACCEL
			if (img_convert_ctx) {
				sws_freeContext(img_convert_ctx);
				img_convert_ctx = nullptr;
			}
			if (pFrameRGB_cached) {
				AV_FREE_FRAME(&pFrameRGB_cached);
			}
		}

		// Close the audio codec
		if (info.has_audio) {
			if(avcodec_is_open(aCodecCtx)) {
				avcodec_flush_buffers(aCodecCtx);
			}
			AV_FREE_CONTEXT(aCodecCtx);
			if (avr_ctx) {
				SWR_CLOSE(avr_ctx);
				SWR_FREE(&avr_ctx);
				avr_ctx = nullptr;
			}
		}

		// Clear final cache
		final_cache.Clear();
		working_cache.Clear();

		// Close the video file
		avformat_close_input(&pFormatCtx);
		av_freep(&pFormatCtx);

		// Do not trim here; trimming is handled on explicit cache clears

		// Reset some variables
		last_frame = 0;
		hold_packet = false;
		largest_frame_processed = 0;
		seek_audio_frame_found = 0;
		seek_video_frame_found = 0;
		current_video_frame = 0;
		first_video_frame = 0;
		last_video_frame.reset();
		last_final_video_frame.reset();
	}
}

bool FFmpegReader::HasAlbumArt() {
	// Check if the video stream we use is an attached picture
	// This won't return true if the file has a cover image as a secondary stream
	// like an MKV file with an attached image file
	return pFormatCtx && videoStream >= 0 && pFormatCtx->streams[videoStream]
		&& (pFormatCtx->streams[videoStream]->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

double FFmpegReader::PickDurationSeconds() const {
	auto has_value = [](double value) { return value > 0.0; };

	switch (duration_strategy) {
		case DurationStrategy::VideoPreferred:
			if (has_value(video_stream_duration_seconds))
				return video_stream_duration_seconds;
			if (has_value(audio_stream_duration_seconds))
				return audio_stream_duration_seconds;
			if (has_value(format_duration_seconds))
				return format_duration_seconds;
			break;
		case DurationStrategy::AudioPreferred:
			if (has_value(audio_stream_duration_seconds))
				return audio_stream_duration_seconds;
			if (has_value(video_stream_duration_seconds))
				return video_stream_duration_seconds;
			if (has_value(format_duration_seconds))
				return format_duration_seconds;
			break;
		case DurationStrategy::LongestStream:
		default:
			{
				double longest = 0.0;
				if (has_value(video_stream_duration_seconds))
					longest = std::max(longest, video_stream_duration_seconds);
				if (has_value(audio_stream_duration_seconds))
					longest = std::max(longest, audio_stream_duration_seconds);
				if (has_value(format_duration_seconds))
					longest = std::max(longest, format_duration_seconds);
				if (has_value(longest))
					return longest;
			}
			break;
	}

	if (has_value(format_duration_seconds))
		return format_duration_seconds;
	if (has_value(inferred_duration_seconds))
		return inferred_duration_seconds;

	return 0.0;
}

void FFmpegReader::ApplyDurationStrategy() {
	const double fps_value = info.fps.ToDouble();
	const double chosen_seconds = PickDurationSeconds();

	if (chosen_seconds <= 0.0 || fps_value <= 0.0) {
		info.duration = 0.0f;
		info.video_length = 0;
		is_duration_known = false;
		return;
	}

	const int64_t frames = static_cast<int64_t>(std::llround(chosen_seconds * fps_value));
	if (frames <= 0) {
		info.duration = 0.0f;
		info.video_length = 0;
		is_duration_known = false;
		return;
	}

	info.video_length = frames;
	info.duration = static_cast<float>(static_cast<double>(frames) / fps_value);
	is_duration_known = true;
}

void FFmpegReader::UpdateAudioInfo() {
	int codec_channels =
#if HAVE_CH_LAYOUT
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout.nb_channels;
#else
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels;
#endif

	// Set default audio channel layout (if needed)
#if HAVE_CH_LAYOUT
	AVChannelLayout audio_ch_layout = ffmpeg_get_valid_channel_layout(
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout, codec_channels);
	if (audio_ch_layout.nb_channels > 0) {
		av_channel_layout_uninit(&(AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout));
		av_channel_layout_copy(&(AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout), &audio_ch_layout);
		codec_channels = audio_ch_layout.nb_channels;
	}
#else
	if (codec_channels > 0 && AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout == 0)
		AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout = av_get_default_channel_layout(AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels);
#endif

	if (info.sample_rate > 0) {
		// Skip init - if info struct already populated
		return;
	}

	auto record_duration = [](double &target, double seconds) {
		if (seconds > 0.0)
			target = std::max(target, seconds);
	};

	// Set values of FileInfo struct
	info.has_audio = true;
	info.file_size = pFormatCtx->pb ? avio_size(pFormatCtx->pb) : -1;
	info.acodec = aCodecCtx->codec->name;
#if HAVE_CH_LAYOUT
	info.channels = audio_ch_layout.nb_channels;
	info.channel_layout = static_cast<ChannelLayout>(ffmpeg_channel_layout_mask(audio_ch_layout));
#else
	info.channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels;
	info.channel_layout = (ChannelLayout) AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout;
#endif

	// If channel layout is not set, guess based on the number of channels
	if (info.channel_layout == 0) {
		if (info.channels == 1) {
			info.channel_layout = openshot::LAYOUT_MONO;
		} else if (info.channels == 2) {
			info.channel_layout = openshot::LAYOUT_STEREO;
		}
	}

	info.sample_rate = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->sample_rate;
	info.audio_bit_rate = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->bit_rate;
	if (info.audio_bit_rate <= 0) {
		// Get bitrate from format
		info.audio_bit_rate = pFormatCtx->bit_rate;
	}

	// Set audio timebase
	info.audio_timebase.num = aStream->time_base.num;
	info.audio_timebase.den = aStream->time_base.den;

	// Get timebase of audio stream (if valid) and greater than the current duration
	if (aStream->duration > 0) {
		record_duration(audio_stream_duration_seconds, aStream->duration * info.audio_timebase.ToDouble());
	}
	if (pFormatCtx->duration > 0) {
		// Use the format's duration when stream duration is missing or shorter
		record_duration(format_duration_seconds, static_cast<double>(pFormatCtx->duration) / AV_TIME_BASE);
	}

	// Calculate duration from filesize and bitrate (if any)
	if (info.duration <= 0.0f && info.video_bit_rate > 0 && info.file_size > 0) {
		// Estimate from bitrate, total bytes, and framerate
		record_duration(inferred_duration_seconds, static_cast<double>(info.file_size) / info.video_bit_rate);
	}

	// Set video timebase (if no video stream was found)
	if (!info.has_video) {
		// Set a few important default video settings (so audio can be divided into frames)
		info.fps.num = 30;
		info.fps.den = 1;
		info.video_timebase.num = 1;
		info.video_timebase.den = 30;
		if (info.width <= 0 || info.height <= 0) {
			info.width = 720;
			info.height = 480;
		}

		// Use timeline to set correct width & height (if any)
		Clip *parent = static_cast<Clip *>(ParentClip());
		if (parent) {
			if (parent->ParentTimeline()) {
				// Set max width/height based on parent clip's timeline (if attached to a timeline)
				info.width = parent->ParentTimeline()->preview_width;
				info.height = parent->ParentTimeline()->preview_height;
			}
		}
	}

	ApplyDurationStrategy();

	// Add audio metadata (if any found)
	AVDictionaryEntry *tag = NULL;
	while ((tag = av_dict_get(aStream->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
		QString str_key = tag->key;
		QString str_value = tag->value;
		info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
	}
#if HAVE_CH_LAYOUT
	av_channel_layout_uninit(&audio_ch_layout);
#endif
}

void FFmpegReader::UpdateVideoInfo() {
	if (info.vcodec.length() > 0) {
		// JSON-loaded readers may already have display-oriented info populated,
		// but decoding still needs the raw stream dimensions for orientation.
		if (info.has_video && pStream && pCodecCtx) {
			source_height = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->height;
			source_width = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->width;
			UpdateOrientedVideoInfo();
		}
		// Readers saved before streams with no duration were read as video
		// describe them as a one hour still image. Replace that with the real length.
		if (info.has_single_image && RawVideoDurationSeconds() > 0.0) {
			info.has_single_image = false;
			if (raw_video.no_timestamps && raw_video.fps.num > 0 && raw_video.fps.den > 0)
				info.fps = raw_video.fps;
			video_stream_duration_seconds = RawVideoDurationSeconds();
			ApplyDurationStrategy();
		}
		return;
	}

	auto record_duration = [](double &target, double seconds) {
		if (seconds > 0.0)
			target = std::max(target, seconds);
	};

	// Set values of FileInfo struct
	info.has_video = true;
	info.file_size = pFormatCtx->pb ? avio_size(pFormatCtx->pb) : -1;
	source_height = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->height;
	source_width = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->width;
	info.height = source_height;
	info.width = source_width;
	info.vcodec = pCodecCtx->codec->name;
	info.video_bit_rate = (pFormatCtx->bit_rate / 8);

	// Frame rate from the container and codec
	AVRational framerate = av_guess_frame_rate(pFormatCtx, pStream, NULL);
	if (!check_fps) {
		info.fps.num = framerate.num;
		info.fps.den = framerate.den;

		// A raw video stream has no timestamps to measure a frame rate from, so the
		// guess above can be slightly off (1000000000/50000001 for a 20 fps stream).
		// Its packet durations give the rate the stream itself declares.
		if (raw_video.no_timestamps && raw_video.fps.num > 0 && raw_video.fps.den > 0)
			info.fps = raw_video.fps;
	}

	Logger::Instance()->AppendDebugMethod("FFmpegReader::UpdateVideoInfo", "info.fps.num", info.fps.num, "info.fps.den", info.fps.den);

	// TODO: remove excessive debug info in the next releases
	// The debug info below is just for comparison and troubleshooting on users side during the transition period
	Logger::Instance()->AppendDebugMethod("FFmpegReader::UpdateVideoInfo (pStream->avg_frame_rate)", "num", pStream->avg_frame_rate.num, "den", pStream->avg_frame_rate.den);

	if (pStream->sample_aspect_ratio.num != 0) {
		info.pixel_ratio.num = pStream->sample_aspect_ratio.num;
		info.pixel_ratio.den = pStream->sample_aspect_ratio.den;
	} else if (AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.num != 0) {
		info.pixel_ratio.num = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.num;
		info.pixel_ratio.den = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->sample_aspect_ratio.den;
	} else {
		info.pixel_ratio.num = 1;
		info.pixel_ratio.den = 1;
	}
	info.pixel_format = AV_GET_CODEC_PIXEL_FORMAT(pStream, pCodecCtx);

	// Calculate the DAR (display aspect ratio)
	Fraction size(info.width * info.pixel_ratio.num, info.height * info.pixel_ratio.den);

	// Reduce size fraction
	size.Reduce();

	// Set the ratio based on the reduced fraction
	info.display_ratio.num = size.num;
	info.display_ratio.den = size.den;

	// Get scan type and order from codec context/params
	if (!check_interlace) {
		check_interlace = true;
		AVFieldOrder field_order = AV_GET_CODEC_ATTRIBUTES(pStream, pCodecCtx)->field_order;
		switch(field_order) {
			case AV_FIELD_PROGRESSIVE:
				info.interlaced_frame = false;
				break;
			case AV_FIELD_TT:
			case AV_FIELD_TB:
				info.interlaced_frame = true;
				info.top_field_first = true;
				break;
			case AV_FIELD_BT:
			case AV_FIELD_BB:
				info.interlaced_frame = true;
				info.top_field_first = false;
				break;
			case AV_FIELD_UNKNOWN:
				// Check again later?
				check_interlace = false;
				break;
		}
		// check_interlace will prevent these checks being repeated,
		// unless it was cleared because we got an AV_FIELD_UNKNOWN response.
	}

	// Set the video timebase
	info.video_timebase.num = pStream->time_base.num;
	info.video_timebase.den = pStream->time_base.den;

	// Set the duration in seconds, and video length (# of frames)
	record_duration(video_stream_duration_seconds, pStream->duration * info.video_timebase.ToDouble());

	// Check for valid duration (if found)
	if (pFormatCtx->duration >= 0) {
		// Use the format's duration as another candidate
		record_duration(format_duration_seconds, static_cast<double>(pFormatCtx->duration) / AV_TIME_BASE);
	}

	// Calculate duration from filesize and bitrate (if any)
	if (info.video_bit_rate > 0 && info.file_size > 0) {
		// Estimate from bitrate, total bytes, and framerate
		record_duration(inferred_duration_seconds, static_cast<double>(info.file_size) / info.video_bit_rate);
	}

	if (RawVideoDurationSeconds() > 0.0) {
		// The stream declares no duration, but its packets were scanned when the file was opened
		record_duration(video_stream_duration_seconds, RawVideoDurationSeconds());
	}
	// Certain "image" formats do not have a valid duration
	else if (video_stream_duration_seconds <= 0.0 && format_duration_seconds <= 0.0 &&
			pStream->duration == AV_NOPTS_VALUE && pFormatCtx->duration == AV_NOPTS_VALUE) {
		// Force an "image" duration
		record_duration(video_stream_duration_seconds, 60 * 60 * 1);  // 1 hour duration
		info.has_single_image = true;
	}
	// Static GIFs can have no usable duration; fall back to a small default
	if (video_stream_duration_seconds <= 0.0 && format_duration_seconds <= 0.0 &&
			pFormatCtx && pFormatCtx->iformat && strcmp(pFormatCtx->iformat->name, "gif") == 0) {
		record_duration(video_stream_duration_seconds, 60 * 60 * 1);  // 1 hour duration
		info.has_single_image = true;
	}

	ApplyDurationStrategy();

	// A raw video stream does not declare a bit rate, so use its average
	if (raw_video.found && info.video_bit_rate <= 0 && info.file_size > 0 && info.duration > 0.0f)
		info.video_bit_rate = info.file_size / info.duration;

	// Normalize FFmpeg-decoded still images (e.g. JPG/JPEG) to match image-reader behavior.
	// This keeps timing/flags consistent regardless of which reader path was used.
	if (!info.has_single_image) {
		const AVCodecID codec_id = AV_FIND_DECODER_CODEC_ID(pStream);
		const bool likely_still_codec =
			codec_id == AV_CODEC_ID_MJPEG ||
			codec_id == AV_CODEC_ID_PNG ||
			codec_id == AV_CODEC_ID_BMP ||
			codec_id == AV_CODEC_ID_TIFF ||
			codec_id == AV_CODEC_ID_WEBP ||
			codec_id == AV_CODEC_ID_JPEG2000;
		const bool likely_image_demuxer =
			pFormatCtx && pFormatCtx->iformat && pFormatCtx->iformat->name &&
			strstr(pFormatCtx->iformat->name, "image2");
		const bool has_attached_pic = HasAlbumArt();
		const bool single_frame_stream =
			(pStream && pStream->nb_frames > 0 && pStream->nb_frames <= 1);
		const bool single_frame_clip = info.video_length <= 1;

		const bool is_still_image_video =
			has_attached_pic ||
			((single_frame_stream || single_frame_clip) &&
			 (likely_still_codec || likely_image_demuxer));

		if (is_still_image_video) {
			info.has_single_image = true;

			// Only force long duration for standalone images. For audio + attached-art
			// files, keep stream-derived duration so the cover image spans the audio.
			if (audioStream < 0) {
				record_duration(video_stream_duration_seconds, 60 * 60 * 1);  // 1 hour duration
			}

			ApplyDurationStrategy();
		}
	}

	// Add video metadata (if any)
	AVDictionaryEntry *tag = NULL;
	while ((tag = av_dict_get(pStream->metadata, "", tag, AV_DICT_IGNORE_SUFFIX))) {
		QString str_key = tag->key;
		QString str_value = tag->value;
		info.metadata[str_key.toStdString()] = str_value.trimmed().toStdString();
	}

	UpdateOrientedVideoInfo();
}

void FFmpegReader::UpdateOrientedVideoInfo() {
	if (!ApplyOrientationMetadata() || !info.has_video)
		return;

	if (source_width <= 0 || source_height <= 0) {
		source_width = info.width;
		source_height = info.height;
	}
	if (source_width <= 0 || source_height <= 0)
		return;

	source_rotation = 0.0;
	const auto rotate_meta = info.metadata.find("rotate");
	if (rotate_meta != info.metadata.end())
		source_rotation = strtod(rotate_meta->second.c_str(), nullptr);

	const double radians = source_rotation * M_PI / 180.0;
	const int oriented_width = static_cast<int>(std::round(
		std::fabs(source_width * std::cos(radians)) +
		std::fabs(source_height * std::sin(radians))));
	const int oriented_height = static_cast<int>(std::round(
		std::fabs(source_width * std::sin(radians)) +
		std::fabs(source_height * std::cos(radians))));

	if (oriented_width > 0 && oriented_height > 0) {
		info.width = oriented_width;
		info.height = oriented_height;

		Fraction size(info.width * info.pixel_ratio.num, info.height * info.pixel_ratio.den);
		size.Reduce();
		info.display_ratio.num = size.num;
		info.display_ratio.den = size.den;
	}
}

void FFmpegReader::ApplyFrameOrientation(std::shared_ptr<openshot::Frame> frame) {
	if (!ApplyOrientationMetadata() || std::fabs(source_rotation) < 0.0001 || !frame || !frame->has_image_data)
		return;

	auto image = frame->GetImage();
	if (!image || image->isNull())
		return;

	QImage oriented = image->transformed(QTransform().rotate(source_rotation), Qt::SmoothTransformation);
	frame->AddImage(std::make_shared<QImage>(oriented));
}

bool FFmpegReader::GetIsDurationKnown() {
	return this->is_duration_known;
}

std::shared_ptr<Frame> FFmpegReader::GetFrame(int64_t requested_frame) {
	last_seek_max_frame = -1;
	seek_stagnant_count = 0;
	// Check for open reader (or throw exception)
	if (!is_open)
		throw ReaderClosed("The FFmpegReader is closed.  Call Open() before calling this method.", path);

	// Adjust for a requested frame that is too small or too large
	if (requested_frame < 1)
		requested_frame = 1;
	if (requested_frame > info.video_length && is_duration_known)
		requested_frame = info.video_length;
	if (info.has_video && info.video_length == 0)
		// Invalid duration of video file
		throw InvalidFile("Could not detect the duration of the video or audio stream.", path);

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "requested_frame", requested_frame, "last_frame", last_frame);

	// Check the cache for this frame
	std::shared_ptr<Frame> frame = final_cache.GetFrame(requested_frame);
	if (frame) {
		// Debug output
		Logger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "returned cached frame", requested_frame);
		// Return the cached frame
		return frame;
	} else {

		// Prevent async calls to the remainder of this code
		const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
        TraceVulkanDecoderCall("get frame", this, pCodecCtx, nullptr, 0, requested_frame);
#endif

#if USE_HW_ACCEL && defined(OPENSHOT_ENABLE_GPU_FRAME)
		// A refused render allocation is not a lost decoder. Preserve its
		// position and reference pictures across transient heap pressure.
		if (hw_de_on && !force_sw_decode && VulkanDeviceLost()) {
			hw_decode_failed = true;
			ReopenWithoutHardwareDecode(requested_frame);
		}
#endif

		// Check the cache a 2nd time (due to the potential previous lock)
		frame = final_cache.GetFrame(requested_frame);
		if (frame) {
			// Debug output
			Logger::Instance()->AppendDebugMethod("FFmpegReader::GetFrame", "returned cached frame on 2nd look", requested_frame);
		} else {
			// Audio resampling can read one frame ahead. The picture for the
			// next request is then already held for gap filling. Reuse only
			// that exact frame after budget eviction, never after a Clear or
			// Remove, seek, or decoder reset. No extra surface is pinned.
			if (requested_frame == last_frame && last_final_video_frame
				&& last_final_video_frame->number == requested_frame
				&& final_cache.DroppedNewest())
				return last_final_video_frame;

			// Reset seek count
			seek_count = 0;

			// Are we within X frames of the requested frame?
			int64_t diff = requested_frame - last_frame;
			if (diff >= 1 && diff <= 20) {
				// Continue walking the stream
				frame = ReadStream(requested_frame);
			} else {
				// Greater than 30 frames away, or backwards, we need to seek to the nearest key frame
				if (enable_seek) {
					// Only seek if enabled
					Seek(requested_frame);

				} else if (!enable_seek && diff < 0) {
					// Start over, since we can't seek, and the requested frame is smaller than our position
					// Since we are seeking to frame 1, this actually just closes/re-opens the reader
					Seek(1);
				}

				// Then continue walking the stream
				frame = ReadStream(requested_frame);
			}
		}
		return frame;
	}
}

// Read the stream until we find the requested Frame
std::shared_ptr<Frame> FFmpegReader::ReadStream(int64_t requested_frame) {
	// Allocate video frame
	bool check_seek = false;
	int packet_error = -1;
	int64_t no_progress_count = 0;
	int64_t prev_packets_read = packet_status.packets_read();
	int64_t prev_packets_decoded = packet_status.packets_decoded();
	int64_t prev_video_decoded = packet_status.video_decoded;
	double prev_video_pts_seconds = video_pts_seconds;

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream", "requested_frame", requested_frame);

	std::shared_ptr<Frame> ready;
	// Loop through the stream until the correct frame is found
	while (true) {
		// Check if working frames are 'finished'
		if (!is_seeking) {
			// Check for final frames
			ready = CheckWorkingFrames(requested_frame);
		}

		// Check if requested 'final' frame is available (and break out of loop if found)
		bool is_cache_found = ready || (final_cache.GetFrame(requested_frame) != NULL);
		if (is_cache_found) {
			break;
		}

		if (!hold_packet || !packet) {
			// Get the next packet
			packet_error = GetNextPacket();
			if (packet_error < 0 && !packet) {
				// No more packets to be found
				packet_status.packets_eof = true;
			}
		}

		// Debug output
		Logger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (GetNextPacket)", "requested_frame", requested_frame,"packets_read", packet_status.packets_read(), "packets_decoded", packet_status.packets_decoded(), "is_seeking", is_seeking);

		// Check the status of a seek (if any)
		if (is_seeking) {
			check_seek = CheckSeek();
		} else {
			check_seek = false;
		}

		if (check_seek) {
			// Packet may become NULL on Close inside Seek if CheckSeek returns false
			// Jump to the next iteration of this loop
			continue;
		}

		// Video packet
		if ((info.has_video && packet && packet->stream_index == videoStream) ||
			(info.has_video && packet_status.video_decoded < packet_status.video_read) ||
			(info.has_video && !packet && !packet_status.video_eof)) {
			// Process Video Packet
			ProcessVideoPacket(requested_frame);
			if (ReopenWithoutHardwareDecode(requested_frame)) {
				continue;
			}
		}
		// Audio packet
		if ((info.has_audio && packet && packet->stream_index == audioStream) ||
			(info.has_audio && !packet && packet_status.audio_decoded < packet_status.audio_read) ||
			(info.has_audio && !packet && !packet_status.audio_eof)) {
			// Process Audio Packet
			ProcessAudioPacket(requested_frame);
		}

		// Remove unused packets (sometimes we purposely ignore video or audio packets,
		// if the has_video or has_audio properties are manually overridden)
		if ((!info.has_video && packet && packet->stream_index == videoStream) ||
			(!info.has_audio && packet && packet->stream_index == audioStream)) {
			// Keep track of deleted packet counts
			if (packet->stream_index == videoStream) {
				packet_status.video_decoded++;
			} else if (packet->stream_index == audioStream) {
				packet_status.audio_decoded++;
			}

			// Remove unused packets (sometimes we purposely ignore video or audio packets,
			// if the has_video or has_audio properties are manually overridden)
			RemoveAVPacket(packet);
			packet = NULL;
		}

		// Determine end-of-stream (waiting until final decoder threads finish)
		// Force end-of-stream in some situations
		packet_status.end_of_file = packet_status.packets_eof && packet_status.video_eof && packet_status.audio_eof;
		if ((packet_status.packets_eof && packet_status.packets_read() == packet_status.packets_decoded()) || packet_status.end_of_file) {
			// Force EOF (end of file) variables to true, if decoder does not support EOF detection.
			// If we have no more packets, and all known packets have been decoded
			Logger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (force EOF)", "packets_read", packet_status.packets_read(), "packets_decoded", packet_status.packets_decoded(), "packets_eof", packet_status.packets_eof, "video_eof", packet_status.video_eof, "audio_eof", packet_status.audio_eof, "end_of_file", packet_status.end_of_file);
			if (!packet_status.video_eof) {
				packet_status.video_eof = true;
			}
			if (!packet_status.audio_eof) {
				packet_status.audio_eof = true;
			}
			packet_status.end_of_file = true;
			break;
		}

		// Detect decoder stalls with no progress at EOF and force completion so
		// missing frames can be finalized from prior image data.
		const bool has_progress =
			(packet_status.packets_read() != prev_packets_read) ||
			(packet_status.packets_decoded() != prev_packets_decoded) ||
			(packet_status.video_decoded != prev_video_decoded) ||
			(video_pts_seconds != prev_video_pts_seconds);

		if (has_progress) {
			no_progress_count = 0;
		} else {
			no_progress_count++;
			if (no_progress_count >= 2000
				&& packet_status.packets_eof
				&& !packet
				&& !hold_packet) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (force EOF after stall)",
					"requested_frame", requested_frame,
					"no_progress_count", no_progress_count,
					"packets_read", packet_status.packets_read(),
					"packets_decoded", packet_status.packets_decoded(),
					"video_decoded", packet_status.video_decoded,
					"audio_decoded", packet_status.audio_decoded);
				packet_status.video_eof = true;
				packet_status.audio_eof = true;
				packet_status.end_of_file = true;
				break;
			}
		}
		prev_packets_read = packet_status.packets_read();
		prev_packets_decoded = packet_status.packets_decoded();
		prev_video_decoded = packet_status.video_decoded;
		prev_video_pts_seconds = video_pts_seconds;
	} // end while

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ReadStream (Completed)",
										  "packets_read", packet_status.packets_read(),
										  "packets_decoded", packet_status.packets_decoded(),
										  "end_of_file", packet_status.end_of_file,
										  "largest_frame_processed", largest_frame_processed,
										  "Working Cache Count", working_cache.Count());

	// Have we reached end-of-stream (or the final frame)?
	if (!packet_status.end_of_file && requested_frame >= info.video_length) {
		// Force end-of-stream
		packet_status.end_of_file = true;
	}
	if (packet_status.end_of_file) {
		// Mark any other working frames as 'finished'
		if (auto ready = CheckWorkingFrames(requested_frame)) return ready;
	}

	if (ready) return ready;
	// Return requested frame (if found)
	std::shared_ptr<Frame> frame = final_cache.GetFrame(requested_frame);
	if (frame)
		// Return prepared frame
		return frame;
	else {

		// Check if largest frame is still cached
		frame = final_cache.GetFrame(largest_frame_processed);
		int samples_in_frame = Frame::GetSamplesPerFrame(requested_frame, info.fps,
														 info.sample_rate, info.channels);
		if (frame) {
			// Copy and return the largest processed frame (assuming it was the last in the video file)
			std::shared_ptr<Frame> f = CreateFrame(largest_frame_processed);
			if (frame->has_image_data) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
				if (auto surface = frame->GetDeferredImage()) f->AddDeferredImage(surface);
				else
#endif
				f->AddImage(std::make_shared<QImage>(*frame->GetImage()));
			}

			// Use solid color (if no image data found)
			if (!frame->has_image_data) {
				// Use solid black frame if no image data available
				f->AddColor(info.width, info.height, "#000");
			}
			// Silence audio data (if any), since we are repeating the last frame
			f->AddAudioSilence(samples_in_frame);

			return f;
		} else {
			// The largest processed frame is no longer in cache. Prefer the most recent
			// finalized image first, then decoded image, to avoid black flashes.
			std::shared_ptr<Frame> f = CreateFrame(largest_frame_processed);
			if (last_final_video_frame && last_final_video_frame->has_image_data
				&& last_final_video_frame->number <= requested_frame) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
				if (auto surface = last_final_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
				else
#endif
				f->AddImage(std::make_shared<QImage>(*last_final_video_frame->GetImage()));
			} else if (last_video_frame && last_video_frame->has_image_data
				&& last_video_frame->number <= requested_frame) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
				if (auto surface = last_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
				else
#endif
				f->AddImage(std::make_shared<QImage>(*last_video_frame->GetImage()));
			} else {
				f->AddColor(info.width, info.height, "#000");
			}
			f->AddAudioSilence(samples_in_frame);
			return f;
		}
	}

}

// Get the next packet (if any)
int FFmpegReader::GetNextPacket() {
	int found_packet = 0;
	AVPacket *next_packet;
	next_packet = new AVPacket();
	found_packet = av_read_frame(pFormatCtx, next_packet);

	if (packet) {
		// Remove previous packet before getting next one
		RemoveAVPacket(packet);
		packet = NULL;
	}
	if (found_packet >= 0) {
		// Update current packet pointer
		packet = next_packet;

		// Keep track of packet stats
		if (packet->stream_index == videoStream) {
			packet_status.video_read++;
			if (raw_video.no_timestamps) {
				// The stream has no timestamps, so mark each packet with its position.
				// The decoder hands this back on the frame decoded from the packet.
				packet->pts = RawVideoIndexToPTS(raw_video.next_packet);
				packet->dts = packet->pts;
			}
			raw_video.next_packet++;
		} else if (packet->stream_index == audioStream) {
			packet_status.audio_read++;
		}
	} else {
		// No more packets found
		delete next_packet;
		packet = NULL;
	}
	// Return if packet was found (or error number)
	return found_packet;
}

void FFmpegReader::NoteHardwareDecodeFailure(int err, const char* stage) {
#if USE_HW_ACCEL
	if (!hw_de_on || !hw_de_supported || force_sw_decode) {
		return;
	}
	if (IsHardwareDecodeUnavailable(err)) {
		// This decoder will refuse every packet, so a GPU retry cannot help.
		Logger::Instance()->Log(
			std::string("GPU decoder cannot decode this file (") + stage + " [" + av_err2string(err) + "]); " + path,
			Logger::LevelWarning);
		hw_decode_failed = true;
		return;
	}
	if (IsHardwareDecodeHardFailure(err)) {
		// The decoder is broken from here on; reopen before sending it anything else.
		Logger::Instance()->Log(
			std::string("GPU decode failed during ") + stage + " [" + av_err2string(err) + "]; " + path,
			Logger::LevelWarning);
		hw_decode_failed = true;
		hw_decode_hard_failure = true;
		return;
	}
	if (hw_decode_retried && IsDecodeError(err)) {
		// The replacement decoder failed too, whatever the error: stop using the GPU.
		Logger::Instance()->Log(
			std::string("GPU decode failed again after a retry during ") + stage + " [" + av_err2string(err) + "]; " + path,
			Logger::LevelWarning);
		hw_decode_failed = true;
		return;
	}
	if (err == AVERROR_INVALIDDATA && packet_status.video_decoded == 0) {
		hw_decode_error_count++;
		Logger::Instance()->AppendDebugMethod(
			std::string("FFmpegReader::GetAVFrame (hardware decode failure candidate during ") + stage + ")",
			"error_count", hw_decode_error_count,
			"error", err);
		if (hw_decode_error_count >= 3) {
			hw_decode_failed = true;
		}
	}
#else
	(void) err;
	(void) stage;
#endif
}

// Get an AVFrame (if any)
bool FFmpegReader::GetAVFrame() {
	int frameFinished = 0;
	// A conversion exception can leave the previous decoded frame pending.
	RemoveAVFrame(pFrame);
	DecoderFrame next_frame_owner(AV_ALLOCATE_FRAME());
	if (!next_frame_owner) throw OutOfMemory("Could not allocate decoder frame", path);
	AVFrame* next_frame = next_frame_owner.get();

#if IS_FFMPEG_3_2
	int send_packet_err = 0;
	int64_t send_packet_pts = 0;
	if ((packet && packet->stream_index == videoStream) || !packet) {
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
        TraceVulkanDecoderCall("send packet begin", this, pCodecCtx, packet);
#endif
		send_packet_err = avcodec_send_packet(pCodecCtx, packet);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
        TraceVulkanDecoderCall("send packet complete", this, pCodecCtx, packet, send_packet_err);
#endif

		if (packet && send_packet_err >= 0) {
			send_packet_pts = GetPacketPTS();
			hold_packet = false;
			Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet succeeded)", "send_packet_err", send_packet_err, "send_packet_pts", send_packet_pts);
		}
	}

	#if USE_HW_ACCEL
		// Get the format from the variables set in get_hw_dec_format
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && defined(__APPLE__)
        hw_de_av_pix_fmt = AV_PIX_FMT_VIDEOTOOLBOX;
        hw_de_av_device_type = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#elif defined(OPENSHOT_ENABLE_GPU_FRAME)
		hw_de_av_pix_fmt = AV_PIX_FMT_VULKAN;
		hw_de_av_device_type = AV_HWDEVICE_TYPE_VULKAN;
#else
		hw_de_av_pix_fmt = hw_de_av_pix_fmt_global;
		hw_de_av_device_type = hw_de_av_device_type_global;
#endif
	#endif // USE_HW_ACCEL
		if (send_packet_err < 0 && send_packet_err != AVERROR_EOF) {
			Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: Not sent [" + av_err2string(send_packet_err) + "])", "send_packet_err", send_packet_err, "send_packet_pts", send_packet_pts);
			NoteHardwareDecodeFailure(send_packet_err, "send_packet");
			if (send_packet_err == AVERROR(EAGAIN)) {
				hold_packet = true;
				Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(EAGAIN): user must read output with avcodec_receive_frame()", "send_packet_pts", send_packet_pts);
			}
			if (send_packet_err == AVERROR(EINVAL)) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(EINVAL): codec not opened, it is an encoder, or requires flush", "send_packet_pts", send_packet_pts);
			}
			if (send_packet_err == AVERROR(ENOMEM)) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (send packet: AVERROR(ENOMEM): failed to add packet to internal queue, or legitimate decoding errors", "send_packet_pts", send_packet_pts);
			}
		}

		// Always try and receive a packet, if not EOF.
		// Even if the above avcodec_send_packet failed to send,
		// we might still need to receive a packet. The exception is a
		// hardware decoder that just broke: leave it alone until it is reopened.
		int receive_frame_err = hw_decode_hard_failure ? AVERROR_EXTERNAL : 0;
		AVFrame *decoded_frame = next_frame;
		AVFrame *next_frame2;
		DecoderFrame hardware_frame;
#if USE_HW_ACCEL
		if (hw_de_on && hw_de_supported) {
			hardware_frame.reset(AV_ALLOCATE_FRAME());
			if (!hardware_frame) throw OutOfMemory("Could not allocate hardware decoder frame", path);
			next_frame2 = hardware_frame.get();
		}
		else
#endif // USE_HW_ACCEL
		{
			next_frame2 = next_frame;
		}
		pFrame = AV_ALLOCATE_FRAME();
		if (!pFrame) throw OutOfMemory("Could not allocate retained decoder frame", path);
		while (receive_frame_err >= 0) {
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
            TraceVulkanDecoderCall("receive frame begin", this, pCodecCtx, nullptr);
#endif
			receive_frame_err = avcodec_receive_frame(pCodecCtx, next_frame2);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
            TraceVulkanDecoderCall("receive frame complete", this, pCodecCtx, nullptr, receive_frame_err);
#endif

			if (receive_frame_err != 0) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAVFrame (receive frame: frame not ready yet from decoder [\" + av_err2string(receive_frame_err) + \"])", "receive_frame_err", receive_frame_err, "send_packet_pts", send_packet_pts);
				NoteHardwareDecodeFailure(receive_frame_err, "receive_frame");

				if (receive_frame_err == AVERROR_EOF) {
					Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR_EOF: EOF detected from decoder, flushing buffers)", "send_packet_pts", send_packet_pts);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                    TraceVulkanDecoderCall("EOF flush begin", this, pCodecCtx, nullptr);
#endif
					avcodec_flush_buffers(pCodecCtx);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                    TraceVulkanDecoderCall("EOF flush complete", this, pCodecCtx, nullptr);
#endif
					packet_status.video_eof = true;
				}
				if (receive_frame_err == AVERROR(EINVAL)) {
					Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR(EINVAL): invalid frame received, flushing buffers)", "send_packet_pts", send_packet_pts);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                    TraceVulkanDecoderCall("invalid frame flush begin", this, pCodecCtx, nullptr);
#endif
					avcodec_flush_buffers(pCodecCtx);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                    TraceVulkanDecoderCall("invalid frame flush complete", this, pCodecCtx, nullptr);
#endif
				}
				if (receive_frame_err == AVERROR(EAGAIN)) {
					Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR(EAGAIN): output is not available in this state - user must try to send new input)", "send_packet_pts", send_packet_pts);
				}
				if (receive_frame_err == AVERROR_INPUT_CHANGED) {
					Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (receive frame: AVERROR_INPUT_CHANGED: current decoded frame has changed parameters with respect to first decoded frame)", "send_packet_pts", send_packet_pts);
				}

				// Break out of decoding loop
				// Nothing ready for decoding yet
				break;
			}

#if USE_HW_ACCEL
			if (hw_de_on && hw_de_supported) {
				int err;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
				if ((next_frame2->format == AV_PIX_FMT_VULKAN
#ifdef __APPLE__
                     || next_frame2->format == AV_PIX_FMT_VIDEOTOOLBOX
#endif
                    )) {
					decoded_frame = next_frame2;
				} else
#endif
				if (next_frame2->format == hw_de_av_pix_fmt) {
					if ((err = av_hwframe_transfer_data(next_frame, next_frame2, 0)) < 0) {
						Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (Failed to transfer data to output frame)",
							"hw_de_on", hw_de_on,
							"error", err);
						NoteHardwareDecodeFailure(AVERROR_INVALIDDATA, "hwframe_transfer");
						break;
					}
					if ((err = av_frame_copy_props(next_frame, next_frame2)) < 0) {
						Logger::Instance()->AppendDebugMethod(
							"FFmpegReader::GetAVFrame (Failed to copy props to output frame)",
							"hw_de_on", hw_de_on,
							"error", err);
						NoteHardwareDecodeFailure(AVERROR_INVALIDDATA, "hwframe_copy_props");
						break;
					}
					if (next_frame->format == AV_PIX_FMT_NONE) {
						next_frame->format = pCodecCtx->sw_pix_fmt;
					}
					if (next_frame->width <= 0) {
						next_frame->width = next_frame2->width;
					}
					if (next_frame->height <= 0) {
						next_frame->height = next_frame2->height;
					}
					decoded_frame = next_frame;
				} else {
					// Some hardware decoders can still return software-readable frames.
					decoded_frame = next_frame2;
				}
			}
			else
#endif // USE_HW_ACCEL
			{	// No hardware acceleration used -> no copy from GPU memory needed
				decoded_frame = next_frame2;
			}

			if (!decoded_frame->data[0]
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && defined(__APPLE__)
                && !(decoded_frame->format == AV_PIX_FMT_VIDEOTOOLBOX && decoded_frame->data[3])
#endif
            ) {
				Logger::Instance()->AppendDebugMethod(
					"FFmpegReader::GetAVFrame (Decoded frame missing image data)",
					"format", decoded_frame->format,
					"width", decoded_frame->width,
					"height", decoded_frame->height);
				NoteHardwareDecodeFailure(AVERROR_INVALIDDATA, "decoded_frame_empty");
				break;
			}

			// TODO also handle possible further frames
			// Use only the first frame like avcodec_decode_video2
			frameFinished = 1;
			hw_decode_error_count = 0;
#if USE_HW_ACCEL
			if (hw_de_on && hw_de_supported && !force_sw_decode) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
				const bool previously_decoded_on_gpu = hw_decode_succeeded;
				hw_decode_succeeded = hw_decode_succeeded || (next_frame2->format == AV_PIX_FMT_VULKAN
#ifdef __APPLE__
                     || next_frame2->format == AV_PIX_FMT_VIDEOTOOLBOX
#endif
                    );
				if (!previously_decoded_on_gpu && hw_decode_succeeded)
					Logger::Instance()->Log("GPU decode confirmed: " + info.vcodec + "; " +
						(next_frame2->format == AV_PIX_FMT_VULKAN ? "Vulkan" : "VideoToolbox") + "; " + path,
						Logger::LevelInfo);
#else
				hw_decode_succeeded = true;
#endif
			}
#endif
            const auto* metrics_format = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(next_frame2->format));
            if (!info.has_single_image)
                gpu_metrics::Record(metrics_format && (metrics_format->flags & AV_PIX_FMT_FLAG_HWACCEL)
                    ? gpu_metrics::DecodeGpu : gpu_metrics::DecodeCpu);
			packet_status.video_decoded++;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
			// Cover art and still images are decoded on the CPU by design.
			if (packet_status.video_decoded == 1 && !hw_decode_succeeded && !info.has_single_image)
				Logger::Instance()->Log("GPU decode not observed: CPU video frame received; codec=" +
					info.vcodec + "; " + path, Logger::LevelInfo);
#endif

			// HDR10 metadata may only arrive with frames. Keep the first value so
			// tone mapping does not change from frame to frame.
			if (hdr_peak_nits <= 0.0)
				hdr_peak_nits = color::FramePeakNits(decoded_frame);

			// Allocate image (align 32 for simd)
			AVPixelFormat decoded_pix_fmt = (AVPixelFormat)(decoded_frame->format);
			if (decoded_pix_fmt == AV_PIX_FMT_NONE)
				decoded_pix_fmt = (AVPixelFormat)(pStream->codecpar->format);
			const int decoded_width = decoded_frame->width > 0 ? decoded_frame->width : info.width;
			const int decoded_height = decoded_frame->height > 0 ? decoded_frame->height : info.height;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
			if (decoded_pix_fmt == AV_PIX_FMT_VULKAN
#ifdef __APPLE__
                || decoded_pix_fmt == AV_PIX_FMT_VIDEOTOOLBOX
#endif
            ) {
				if (av_frame_ref(pFrame, decoded_frame) < 0)
					throw OutOfMemory("Failed to retain Vulkan frame", path);
			} else {
#endif
			if (AV_ALLOCATE_IMAGE(pFrame, decoded_pix_fmt, decoded_width, decoded_height) <= 0) {
				throw OutOfMemory("Failed to allocate image buffer", path);
			}
			av_image_copy(pFrame->data, pFrame->linesize, (const uint8_t**)decoded_frame->data, decoded_frame->linesize,
										decoded_pix_fmt, decoded_width, decoded_height);
			pFrame->format = decoded_pix_fmt;
			pFrame->width = decoded_width;
			pFrame->height = decoded_height;
			pFrame->color_range = decoded_frame->color_range;
			pFrame->colorspace = decoded_frame->colorspace;
			pFrame->color_primaries = decoded_frame->color_primaries;
			pFrame->color_trc = decoded_frame->color_trc;
			pFrame->chroma_location = decoded_frame->chroma_location;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
			}
#endif

			// Get display PTS from video frame, often different than packet->pts.
			// Sending packets to the decoder (i.e. packet->pts) is async,
			// and retrieving packets from the decoder (frame->pts) is async. In most decoders
			// sending and retrieving are separated by multiple calls to this method.
			if (raw_video.no_timestamps) {
				// No timestamps in the stream: frames are numbered in the order they are shown
				raw_video.skip_frame = !NumberRawVideoFrame(decoded_frame->pts);
			} else if (decoded_frame->pts != AV_NOPTS_VALUE) {
				// This is the current decoded frame (and should be the pts used) for
				// processing this data
				video_pts = decoded_frame->pts;
			} else if (decoded_frame->pkt_dts != AV_NOPTS_VALUE) {
				// Some videos only set this timestamp (fallback)
				video_pts = decoded_frame->pkt_dts;
			}

			Logger::Instance()->AppendDebugMethod(
					"FFmpegReader::GetAVFrame (Successful frame received)", "video_pts", video_pts, "send_packet_pts", send_packet_pts);

			// break out of loop after each successful image returned
			break;
		}
#else
		avcodec_decode_video2(pCodecCtx, next_frame, &frameFinished, packet);

		// always allocate pFrame (because we do that in the ffmpeg >= 3.2 as well); it will always be freed later
		pFrame = AV_ALLOCATE_FRAME();

		// is frame finished
		if (frameFinished) {
			// AVFrames are clobbered on the each call to avcodec_decode_video, so we
			// must make a copy of the image data before this method is called again.
			avpicture_alloc((AVPicture *) pFrame, pCodecCtx->pix_fmt, info.width, info.height);
			av_picture_copy((AVPicture *) pFrame, (AVPicture *) next_frame, pCodecCtx->pix_fmt, info.width,
							info.height);
		}
#endif // IS_FFMPEG_3_2

	// Temporary decoder frames release their references on every exit path.
	// Did we get a video frame?
	return frameFinished;
}

bool FFmpegReader::ReopenWithoutHardwareDecode(int64_t requested_frame) {
#if USE_HW_ACCEL
	if (!hw_decode_failed || force_sw_decode) {
		return false;
	}

	Logger::Instance()->AppendDebugMethod(
		"FFmpegReader::ReopenWithoutHardwareDecode (falling back to software decode)",
		"requested_frame", requested_frame,
		"video_packets_read", packet_status.video_read,
		"video_packets_decoded", packet_status.video_decoded,
		"hw_decode_error_count", hw_decode_error_count);

	bool gpu_unavailable = false;
#ifdef OPENSHOT_ENABLE_GPU_FRAME
	gpu_unavailable = VulkanDeviceLost() || vulkan_memory::UnderPressure();
#endif
	const bool retry_hardware = ChooseHardwareDecodeRecovery(
		hw_decode_hard_failure, hw_decode_retried, gpu_unavailable) == HardwareDecodeRecovery::RetryHardware;
	if (retry_hardware)
		hw_decode_retried = true;
	else
		force_sw_decode = true;
	Logger::Instance()->Log(
		std::string(retry_hardware ? "GPU decode retry with a new decoder: " : "GPU decode fallback to CPU for this file: ") + path,
		Logger::LevelWarning);
	hw_decode_failed = false;
	hw_decode_hard_failure = false;
	hw_decode_error_count = 0;

	Close();
	Open();
	Seek(requested_frame);
	return true;
#else
	(void) requested_frame;
	return false;
#endif
}

bool FFmpegReader::HardwareDecodeSuccessful() const {
#if USE_HW_ACCEL
	return hw_decode_succeeded;
#else
	return false;
#endif
}

// Check the current seek position and determine if we need to seek again
bool FFmpegReader::CheckSeek() {
	// Are we seeking for a specific frame?
	if (is_seeking) {
		const int64_t kSeekRetryMax = 5;
		const int kSeekStagnantMax = 2;

		// Determine if both an audio and video packet have been decoded since the seek happened.
		// If not, allow the ReadStream method to keep looping
		if ((is_video_seek && !seek_video_frame_found) || (!is_video_seek && !seek_audio_frame_found))
			return false;

		// Check for both streams
		if ((info.has_video && !seek_video_frame_found) || (info.has_audio && !seek_audio_frame_found))
			return false;

		// Determine max seeked frame
		int64_t max_seeked_frame = std::max(seek_audio_frame_found, seek_video_frame_found);
		// Track stagnant seek results (no progress between retries)
		if (max_seeked_frame == last_seek_max_frame) {
			seek_stagnant_count++;
		} else {
			last_seek_max_frame = max_seeked_frame;
			seek_stagnant_count = 0;
		}

		// determine if we are "before" the requested frame
		if (max_seeked_frame >= seeking_frame) {
			// SEEKED TOO FAR
			Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckSeek (Too far, seek again)",
											"is_video_seek", is_video_seek,
											"max_seeked_frame", max_seeked_frame,
											"seeking_frame", seeking_frame,
											"seeking_pts", seeking_pts,
											"seek_video_frame_found", seek_video_frame_found,
											"seek_audio_frame_found", seek_audio_frame_found);

			// Seek again... to the nearest Keyframe
			if (seek_count < kSeekRetryMax) {
				Seek(seeking_frame - (10 * seek_count * seek_count));
			} else if (seek_stagnant_count >= kSeekStagnantMax) {
				// Stagnant seek: force a much earlier target and keep seeking.
				Seek(seeking_frame - (10 * kSeekRetryMax * kSeekRetryMax));
			} else {
				// Retry budget exhausted: keep seeking from a conservative offset.
				Seek(seeking_frame - (10 * seek_count * seek_count));
			}
		} else {
			// SEEK WORKED
			Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckSeek (Successful)",
											"is_video_seek", is_video_seek,
											"packet->pts", GetPacketPTS(),
											"seeking_pts", seeking_pts,
											"seeking_frame", seeking_frame,
											"seek_video_frame_found", seek_video_frame_found,
											"seek_audio_frame_found", seek_audio_frame_found);

			// Seek worked, and we are "before" the requested frame
			is_seeking = false;
			seeking_frame = 0;
			seeking_pts = -1;
		}
	}

	// return the pts to seek to (if any)
	return is_seeking;
}

// Process a video packet
void FFmpegReader::ProcessVideoPacket(int64_t requested_frame) {
	// Get the AVFrame from the current packet
	// This sets the video_pts to the correct timestamp
	int frame_finished = GetAVFrame();

	// Check if the AVFrame is finished and set it
	if (!frame_finished) {
		// No AVFrame decoded yet, bail out
		if (pFrame) {
			RemoveAVFrame(pFrame);
		}
		return;
	}

	if (raw_video.skip_frame) {
		// Decoded from a packet before the first keyframe, or before the keyframe a seek was aiming for
		raw_video.skip_frame = false;
		RemoveAVFrame(pFrame);
		return;
	}

	// Calculate current frame #
	int64_t current_frame = ConvertVideoPTStoFrame(video_pts);

	// Track 1st video packet after a successful seek
	if (!seek_video_frame_found && is_seeking)
		seek_video_frame_found = current_frame;

	// Create or get the existing frame object. Requested frame needs to be created
	// in working_cache at least once. Seek can clear the working_cache, so we must
	// add the requested frame back to the working_cache here. If it already exists,
	// it will be moved to the top of the working_cache.
	working_cache.Add(CreateFrame(requested_frame));

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessVideoPacket (Before)", "requested_frame", requested_frame, "current_frame", current_frame);

	// Init some things local (for OpenMP)
	AVPixelFormat decoded_pix_fmt = (pFrame && pFrame->format != AV_PIX_FMT_NONE)
		? static_cast<AVPixelFormat>(pFrame->format)
		: AV_GET_CODEC_PIXEL_FORMAT(pStream, pCodecCtx);
	bool src_full_range = (pFrame && pFrame->color_range == AVCOL_RANGE_JPEG);
	AVPixelFormat src_pix_fmt = NormalizeDeprecatedPixFmt(decoded_pix_fmt, src_full_range);
	int src_width = (pFrame && pFrame->width > 0) ? pFrame->width : info.width;
	int src_height = (pFrame && pFrame->height > 0) ? pFrame->height : info.height;
	int height = src_height;
	int width = src_width;
	// Create or reuse a RGB Frame (since most videos are not in RGB, we must convert it)
	AVFrame *pFrameRGB = pFrameRGB_cached;
	if (!pFrameRGB) {
		pFrameRGB = AV_ALLOCATE_FRAME();
		if (pFrameRGB == nullptr)
			throw OutOfMemory("Failed to allocate frame buffer", path);
		pFrameRGB_cached = pFrameRGB;
	}
	AV_RESET_FRAME(pFrameRGB);
	uint8_t *buffer = nullptr;

	// Determine the max size of this source image (based on the timeline's size, the scaling mode,
	// and the scaling keyframes). This is a performance improvement, to keep the images as small as possible,
	// without losing quality. NOTE: We cannot go smaller than the timeline itself, or the add_layer timeline
	// method will scale it back to timeline size before scaling it smaller again. This needs to be fixed in
	// the future.
	int max_width = info.width;
	int max_height = info.height;

	Clip *parent = static_cast<Clip *>(ParentClip());
	if (parent) {
		// A scale past the image size limit cannot add detail, and an absurd one
		// would overflow the integer sizes calculated below
		const float max_useful_scale = Settings::Instance()->EffectiveMaxImageDimension();
		if (parent->ParentTimeline()) {
			// Set max width/height based on parent clip's timeline (if attached to a timeline)
			max_width = parent->ParentTimeline()->preview_width;
			max_height = parent->ParentTimeline()->preview_height;
		}
		if (parent->scale == SCALE_FIT || parent->scale == SCALE_STRETCH) {
			// Best fit or Stretch scaling (based on max timeline size * scaling keyframes)
			float max_scale_x = std::min<float>(parent->scale_x.GetMaxPoint().co.Y, max_useful_scale);
			float max_scale_y = std::min<float>(parent->scale_y.GetMaxPoint().co.Y, max_useful_scale);
			max_width = std::max(float(max_width), max_width * max_scale_x);
			max_height = std::max(float(max_height), max_height * max_scale_y);

		} else if (parent->scale == SCALE_CROP) {
			// Cropping scale mode (based on max timeline size * cropped size * scaling keyframes)
			float max_scale_x = std::min<float>(parent->scale_x.GetMaxPoint().co.Y, max_useful_scale);
			float max_scale_y = std::min<float>(parent->scale_y.GetMaxPoint().co.Y, max_useful_scale);
			QSize width_size(max_width * max_scale_x,
							 round(max_width / (float(info.width) / float(info.height))));
			QSize height_size(round(max_height / (float(info.height) / float(info.width))),
							  max_height * max_scale_y);
			// respect aspect ratio
			if (width_size.width() >= max_width && width_size.height() >= max_height) {
				max_width = std::max(max_width, width_size.width());
				max_height = std::max(max_height, width_size.height());
			} else {
				max_width = std::max(max_width, height_size.width());
				max_height = std::max(max_height, height_size.height());
			}

		} else {
			// Scale video to equivalent unscaled size
			// Since the preview window can change sizes, we want to always
			// scale against the ratio of original video size to timeline size
			float preview_ratio = 1.0;
			if (parent->ParentTimeline()) {
				Timeline *t = (Timeline *) parent->ParentTimeline();
				preview_ratio = t->preview_width / float(t->info.width);
			}
			float max_scale_x = std::min<float>(parent->scale_x.GetMaxPoint().co.Y, max_useful_scale);
			float max_scale_y = std::min<float>(parent->scale_y.GetMaxPoint().co.Y, max_useful_scale);
			max_width = info.width * max_scale_x * preview_ratio;
			max_height = info.height * max_scale_y * preview_ratio;
		}

		// If a crop effect is resizing the image, request enough pixels to preserve detail
		ApplyCropResizeScale(parent, info.width, info.height, max_width, max_height);
	}

	if (HasMaxDecodeSize()) {
		QSize bounded_size(max_width, max_height);
		const QSize max_decode_size(MaxDecodeWidth(), MaxDecodeHeight());
		if (bounded_size.width() > max_decode_size.width() ||
			bounded_size.height() > max_decode_size.height()) {
			bounded_size.scale(max_decode_size, Qt::KeepAspectRatio);
			max_width = bounded_size.width();
			max_height = bounded_size.height();
		}
	}

	// Keep one decoded frame within the configured image size limit
	Settings::Instance()->BoundImageSize(max_width, max_height);

	// Max-size calculations above are in display-oriented coordinates. Scaling
	// happens before orientation is applied, so swap the decode bounds for
	// quarter-turn sources to preserve detail after rotation.
	const int quarter_turn = ((static_cast<int>(std::round(source_rotation / 90.0)) * 90) % 360 + 360) % 360;
	if (ApplyOrientationMetadata() && (quarter_turn == 90 || quarter_turn == 270)) {
		std::swap(max_width, max_height);
	}

	// Determine if image needs to be scaled (for performance reasons)
	int original_height = src_height;
	if (max_width > 0 && max_height > 0 && (max_width < width || max_height < height)) {
		// Override width and height (but maintain aspect ratio)
		float ratio = float(width) / float(height);
		int possible_width = round(max_height * ratio);
		int possible_height = round(max_width / ratio);

		if (possible_width <= max_width) {
			// use calculated width, and max_height
			width = possible_width;
			height = max_height;
		} else {
			// use max_width, and calculated height
			width = max_width;
			height = possible_height;
		}
		// Clip aspect ratios, animated scale/crop, and decode-size limits can
		// undo timeline alignment. Align the final reduced RGB dimensions here.
		if (src_width >= 4 && src_height >= 4) {
			const QSize aligned = AlignPreviewSize(QSize(width, height));
			width = aligned.width();
			height = aligned.height();
		}
	}

#ifdef OPENSHOT_ENABLE_GPU_FRAME
	if (pFrame && (pFrame->format == AV_PIX_FMT_VULKAN
#ifdef __APPLE__
        || pFrame->format == AV_PIX_FMT_VIDEOTOOLBOX
#endif
    )) {
		try {
			if (!vulkan_processor) vulkan_processor = std::make_shared<VulkanFrameProcessor>();
			auto f = CreateFrame(current_frame);
			f->AddDeferredImage(vulkan_processor->Process(pFrame, width, height,
				color::DescribeFrame(pFrame, src_width, src_height, hdr_peak_nits),
				openshot::Settings::Instance()->HIGH_QUALITY_SCALING));
            gpu_metrics::Record(gpu_metrics::RenderGpu);
			if (ApplyOrientationMetadata() && std::fabs(source_rotation) >= 0.0001)
				Logger::Instance()->AppendDebugMethod("Vulkan reader: source orientation requires scaled CPU readback");
			ApplyFrameOrientation(f);
			if (first_video_frame == 0 && !is_seeking) first_video_frame = current_frame;
			working_cache.Add(f);
			last_video_frame = f;
			RemoveAVFrame(pFrame);
			pFrame = nullptr;
			video_pts_seconds = (double(video_pts) * info.video_timebase.ToDouble()) + pts_offset_seconds;
			return;
		} catch (const vulkan_memory::InsufficientSpace&) {
			// Convert the already-decoded picture in software. Never reopen or
			// seek on a reservation refusal. The next picture can use Vulkan.
			// Keep the pool available as in-flight submissions return buffers.
			// Retiring it here would strand them until the last frame is gone.
			AVFrame* host = av_frame_alloc();
			if (!host || av_hwframe_transfer_data(host, pFrame, 0) < 0
				|| av_frame_copy_props(host, pFrame) < 0) {
				av_frame_free(&host);
				RemoveAVFrame(pFrame);
				hw_decode_failed = hw_decode_hard_failure = true;
				return;
			}
			gpu_metrics::Record(gpu_metrics::Readback);
			RemoveAVFrame(pFrame);
			pFrame = host;
			src_pix_fmt = NormalizeDeprecatedPixFmt(static_cast<AVPixelFormat>(host->format), src_full_range);
		} catch (const std::exception& error) {
			Logger::Instance()->Log(std::string("Vulkan processing failed; retrying software decode: ") + error.what(), Logger::LevelWarning);
			hw_decode_failed = true;
			RemoveAVFrame(pFrame);
			pFrame = nullptr;
			return;
		}
	}
#endif

	// Determine required buffer size and allocate buffer
	const int bytes_per_pixel = 4;
	const int image_size = av_image_get_buffer_size(PIX_FMT_RGBA, width, height, 1);
	if (image_size < 0) throw OutOfMemory("Invalid decoded image size", path);
	const size_t raw_buffer_size = size_t(image_size) + 128;

	// Aligned memory allocation (for speed)
	constexpr size_t ALIGNMENT = 32;  // AVX2
	const size_t buffer_size = ((raw_buffer_size + ALIGNMENT - 1) / ALIGNMENT) * ALIGNMENT;
	std::unique_ptr<unsigned char, decltype(&openshot::aligned_free)> pixels_owner(
		static_cast<unsigned char*>(aligned_malloc(buffer_size, ALIGNMENT)), &openshot::aligned_free);
	if (!pixels_owner) throw OutOfMemory("Could not allocate decoded pixels", path);
	buffer = pixels_owner.get();

	// HDR (PQ/HLG) and BT.2020 sources keep 16 bits through scaling, then
	// convert to SDR BT.709. Other sources convert straight to RGBA8.
	const color::SourceColor source_color = color::DescribeFrame(pFrame, src_width, src_height, hdr_peak_nits);
	const bool convert_color = source_color.NeedsConversion();
	const AVPixelFormat rgb_pix_fmt = convert_color ? AV_PIX_FMT_RGBA64 : PIX_FMT_RGBA;
	if (convert_color) {
		const int hdr_size = av_image_get_buffer_size(AV_PIX_FMT_RGBA64, width, height, 32);
		if (hdr_size < 0) throw OutOfMemory("Invalid HDR conversion size", path);
		// swscale's vectorized conversion needs aligned rows and tail padding.
		hdr_buffer.resize((size_t(hdr_size) + MY_INPUT_BUFFER_PADDING_SIZE + sizeof(uint16_t) - 1) / sizeof(uint16_t));
		av_image_fill_arrays(pFrameRGB->data, pFrameRGB->linesize,
			reinterpret_cast<uint8_t*>(hdr_buffer.data()), AV_PIX_FMT_RGBA64, width, height, 32);
		const auto* previous = sdr_converter ? &sdr_converter->Source() : nullptr;
		if (!previous || previous->transfer != source_color.transfer || previous->bt2020 != source_color.bt2020 ||
			previous->RelativePeak() != source_color.RelativePeak())
			sdr_converter = std::make_shared<const color::SdrConverter>(source_color);
	} else {
		// Copy picture data from one AVFrame (or AVPicture) to another one.
		AV_COPY_PICTURE_DATA(pFrameRGB, buffer, PIX_FMT_RGBA, width, height);
	}

	int scale_mode = SWS_FAST_BILINEAR;
	if (openshot::Settings::Instance()->HIGH_QUALITY_SCALING) {
		scale_mode = SWS_BICUBIC;
	}
	img_convert_ctx = sws_getCachedContext(img_convert_ctx, src_width, src_height, src_pix_fmt, width, height, rgb_pix_fmt, scale_mode, NULL, NULL, NULL);
	if (!img_convert_ctx)
		throw OutOfMemory("Failed to initialize sws context", path);
	// Decode with the source's tagged YUV matrix (BT.601 when untagged).
	const int *coefficients = sws_getCoefficients(color::SwsColorspace(source_color.matrix));
	const int dst_full_range = 1; // RGB outputs are full-range
	sws_setColorspaceDetails(img_convert_ctx, coefficients, src_full_range ? 1 : 0,
							 coefficients, dst_full_range, 0, 1 << 16, 1 << 16);

	if (!pFrame || !pFrame->data[0] || pFrame->linesize[0] <= 0) {
#if USE_HW_ACCEL
		if (hw_de_on && hw_de_supported && !force_sw_decode) {
			hw_decode_failed = true;
			Logger::Instance()->AppendDebugMethod(
				"FFmpegReader::ProcessVideoPacket (Invalid source frame; forcing software fallback)",
				"requested_frame", requested_frame,
				"current_frame", current_frame,
				"src_pix_fmt", src_pix_fmt,
				"src_width", src_width,
				"src_height", src_height);
		}
#endif
		if (pFrame) {
			RemoveAVFrame(pFrame);
			pFrame = NULL;
		}
		return;
	}

	// Resize / Convert to RGB
	gpu_metrics::Record(gpu_metrics::RenderCpu);
	const int scaled_lines = sws_scale(img_convert_ctx, pFrame->data, pFrame->linesize, 0,
			  original_height, pFrameRGB->data, pFrameRGB->linesize);
	if (scaled_lines <= 0) {
#if USE_HW_ACCEL
		if (hw_de_on && hw_de_supported && !force_sw_decode) {
			hw_decode_failed = true;
			Logger::Instance()->AppendDebugMethod(
				"FFmpegReader::ProcessVideoPacket (sws_scale failed; forcing software fallback)",
				"requested_frame", requested_frame,
				"current_frame", current_frame,
				"scaled_lines", scaled_lines,
				"src_pix_fmt", src_pix_fmt,
				"src_width", src_width,
				"src_height", src_height);
		}
#endif
		pixels_owner.reset();
		AV_RESET_FRAME(pFrameRGB);
		RemoveAVFrame(pFrame);
		pFrame = NULL;
		return;
	}

	if (convert_color)
		sdr_converter->Convert(hdr_buffer.data(), pFrameRGB->linesize[0], buffer, width * bytes_per_pixel, width, height);

	// Create or get the existing frame object
	std::shared_ptr<Frame> f = CreateFrame(current_frame);

	const auto image_format = ffmpeg_has_alpha(src_pix_fmt)
		? QImage::Format_RGBA8888 : QImage::Format_RGBA8888_Premultiplied;
	auto pixels = std::make_shared<QImage>(buffer, width, height, width * bytes_per_pixel,
		image_format, &openshot::cleanUpBuffer, buffer);
	if (pixels->isNull()) throw OutOfMemory("Could not create decoded image", path);
	pixels_owner.release(); // QImage now owns the aligned storage, including on exceptions.
	f->AddImage(pixels);
	ApplyFrameOrientation(f);
	if (first_video_frame == 0 && !is_seeking) {
		first_video_frame = current_frame;
	}

	// Update working cache
	working_cache.Add(f);

	// Keep track of last last_video_frame
	last_video_frame = f;

	// Free the RGB image
	AV_RESET_FRAME(pFrameRGB);

    // Remove frame and packet
    RemoveAVFrame(pFrame);

	// Get video PTS in seconds
	video_pts_seconds = (double(video_pts) * info.video_timebase.ToDouble()) + pts_offset_seconds;

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessVideoPacket (After)", "requested_frame", requested_frame, "current_frame", current_frame, "f->number", f->number, "video_pts_seconds", video_pts_seconds);
}

// Process an audio packet
void FFmpegReader::ProcessAudioPacket(int64_t requested_frame) {
	AudioLocation location;
	// Calculate location of current audio packet
	if (packet && packet->pts != AV_NOPTS_VALUE) {
		// Determine related video frame and starting sample # from audio PTS
		location = GetAudioPTSLocation(packet->pts);

		// Track 1st audio packet after a successful seek
		if (!seek_audio_frame_found && is_seeking)
			seek_audio_frame_found = location.frame;
	}

	// Create or get the existing frame object. Requested frame needs to be created
	// in working_cache at least once. Seek can clear the working_cache, so we must
	// add the requested frame back to the working_cache here. If it already exists,
	// it will be moved to the top of the working_cache.
	working_cache.Add(CreateFrame(requested_frame));

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (Before)",
										  "requested_frame", requested_frame,
										  "target_frame", location.frame,
										  "starting_sample", location.sample_start);

	// Init an AVFrame to hold the decoded audio samples
	int frame_finished = 0;
	AVFrame *audio_frame = AV_ALLOCATE_FRAME();
	AV_RESET_FRAME(audio_frame);

	int packet_samples = 0;
	int data_size = 0;

#if IS_FFMPEG_3_2
		int send_packet_err =  avcodec_send_packet(aCodecCtx, packet);
		if (send_packet_err < 0 && send_packet_err != AVERROR_EOF) {
			Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (Packet not sent)");
		}
		else {
			int receive_frame_err = avcodec_receive_frame(aCodecCtx, audio_frame);
			if (receive_frame_err >= 0) {
				frame_finished = 1;
			}
			if (receive_frame_err == AVERROR_EOF) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (EOF detected from decoder)");
				packet_status.audio_eof = true;
			}
			if (receive_frame_err == AVERROR(EINVAL) || receive_frame_err == AVERROR_EOF) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (invalid frame received or EOF from decoder)");
				avcodec_flush_buffers(aCodecCtx);
			}
			if (receive_frame_err != 0) {
				Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (frame not ready yet from decoder)");
			}
		}
#else
		int used = avcodec_decode_audio4(aCodecCtx, audio_frame, &frame_finished, packet);
#endif

	if (frame_finished) {
		packet_status.audio_decoded++;

		// This can be different than the current packet, so we need to look
		// at the current AVFrame from the audio decoder. This timestamp should
		// be used for the remainder of this function
		audio_pts = audio_frame->pts;

		// Determine related video frame and starting sample # from audio PTS
		location = GetAudioPTSLocation(audio_pts);

		// determine how many samples were decoded
		int plane_size = -1;
#if HAVE_CH_LAYOUT
		int nb_channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout.nb_channels;
#else
		int nb_channels = AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channels;
#endif
		data_size = av_samples_get_buffer_size(&plane_size, nb_channels,
											   audio_frame->nb_samples, (AVSampleFormat) (AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx)), 1);

		// Calculate total number of samples
		packet_samples = audio_frame->nb_samples * nb_channels;
	} else {
		if (audio_frame) {
			// Free audio frame
			AV_FREE_FRAME(&audio_frame);
		}
	}

	// Estimate the # of samples and the end of this packet's location (to prevent GAPS for the next timestamp)
	int pts_remaining_samples = packet_samples / info.channels; // Adjust for zero based array

	// Bail if no samples found
	if (pts_remaining_samples == 0) {
		Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (No samples, bailing)",
										   "packet_samples", packet_samples,
										   "info.channels", info.channels,
										   "pts_remaining_samples", pts_remaining_samples);
		return;
	}

	while (pts_remaining_samples) {
		// Get Samples per frame (for this frame number)
		int samples_per_frame = Frame::GetSamplesPerFrame(previous_packet_location.frame, info.fps, info.sample_rate, info.channels);

		// Calculate # of samples to add to this frame
		int samples = samples_per_frame - previous_packet_location.sample_start;
		if (samples > pts_remaining_samples)
			samples = pts_remaining_samples;

		// Decrement remaining samples
		pts_remaining_samples -= samples;

		if (pts_remaining_samples > 0) {
			// next frame
			previous_packet_location.frame++;
			previous_packet_location.sample_start = 0;
		} else {
			// Increment sample start
			previous_packet_location.sample_start += samples;
		}
	}

	Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (ReSample)",
										  "packet_samples", packet_samples,
										  "info.channels", info.channels,
										  "info.sample_rate", info.sample_rate,
										  "aCodecCtx->sample_fmt", AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx));

	// Create output frame
	AVFrame *audio_converted = AV_ALLOCATE_FRAME();
	AV_RESET_FRAME(audio_converted);
	audio_converted->nb_samples = audio_frame->nb_samples;
	av_samples_alloc(audio_converted->data, audio_converted->linesize, info.channels, audio_frame->nb_samples, AV_SAMPLE_FMT_FLTP, 0);

	SWRCONTEXT *avr = avr_ctx;
	// setup resample context if needed
	if (!avr) {
		avr = SWR_ALLOC();
#if HAVE_CH_LAYOUT
		AVChannelLayout input_layout = ffmpeg_get_valid_channel_layout(
			AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->ch_layout, info.channels);
		AVChannelLayout output_layout = ffmpeg_get_valid_channel_layout(
			input_layout, info.channels);
		int in_layout_err = av_opt_set_chlayout(avr, "in_chlayout", &input_layout, 0);
		int out_layout_err = av_opt_set_chlayout(avr, "out_chlayout", &output_layout, 0);
#else
		av_opt_set_int(avr, "in_channel_layout", AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout, 0);
		av_opt_set_int(avr, "out_channel_layout", AV_GET_CODEC_ATTRIBUTES(aStream, aCodecCtx)->channel_layout, 0);
		av_opt_set_int(avr, "in_channels", info.channels, 0);
		av_opt_set_int(avr, "out_channels", info.channels, 0);
#endif
		av_opt_set_int(avr, "in_sample_fmt", AV_GET_SAMPLE_FORMAT(aStream, aCodecCtx), 0);
		av_opt_set_int(avr, "out_sample_fmt", AV_SAMPLE_FMT_FLTP, 0);
		av_opt_set_int(avr, "in_sample_rate", info.sample_rate, 0);
		av_opt_set_int(avr, "out_sample_rate", info.sample_rate, 0);
		int swr_init_err = SWR_INIT(avr);
#if HAVE_CH_LAYOUT
		av_channel_layout_uninit(&input_layout);
		av_channel_layout_uninit(&output_layout);
		if (in_layout_err < 0 || out_layout_err < 0 || swr_init_err < 0) {
			SWR_FREE(&avr);
			throw InvalidChannels("Could not initialize FFmpeg audio channel layout or resampler.", path);
		}
#else
		if (swr_init_err < 0) {
			SWR_FREE(&avr);
			throw InvalidChannels("Could not initialize FFmpeg audio resampler.", path);
		}
#endif
		avr_ctx = avr;
	}

	// Convert audio samples
	int nb_samples = SWR_CONVERT(avr,	// audio resample context
							 audio_converted->data,		  // output data pointers
							 audio_converted->linesize[0],   // output plane size, in bytes. (0 if unknown)
							 audio_converted->nb_samples,	// maximum number of samples that the output buffer can hold
							 audio_frame->data,			  // input data pointers
							 audio_frame->linesize[0],	   // input plane size, in bytes (0 if unknown)
							 audio_frame->nb_samples);	   // number of input samples to convert


	int64_t starting_frame_number = -1;
	for (int channel_filter = 0; channel_filter < info.channels; channel_filter++) {
		// Array of floats (to hold samples for each channel)
		starting_frame_number = location.frame;
		int channel_buffer_size = nb_samples;
		auto *channel_buffer = (float *) (audio_converted->data[channel_filter]);

		// Loop through samples, and add them to the correct frames
		int start = location.sample_start;
		int remaining_samples = channel_buffer_size;
		while (remaining_samples > 0) {
			// Get Samples per frame (for this frame number)
			int samples_per_frame = Frame::GetSamplesPerFrame(starting_frame_number, info.fps, info.sample_rate, info.channels);

			// Calculate # of samples to add to this frame
			int samples = std::fmin(samples_per_frame - start, remaining_samples);

			// Create or get the existing frame object
			std::shared_ptr<Frame> f = CreateFrame(starting_frame_number);

			// Add samples for current channel to the frame.
			f->AddAudio(true, channel_filter, start, channel_buffer, samples, 1.0f);

			// Debug output
			Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (f->AddAudio)",
											"frame", starting_frame_number,
											"start", start,
											"samples", samples,
											"channel", channel_filter,
											"samples_per_frame", samples_per_frame);

			// Add or update cache
			working_cache.Add(f);

			// Decrement remaining samples
			remaining_samples -= samples;

			// Increment buffer (to next set of samples)
			if (remaining_samples > 0)
				channel_buffer += samples;

			// Increment frame number
			starting_frame_number++;

			// Reset starting sample #
			start = 0;
		}
	}

	// Free AVFrames
	av_free(audio_converted->data[0]);
	AV_FREE_FRAME(&audio_converted);
	AV_FREE_FRAME(&audio_frame);

	// Get audio PTS in seconds
	audio_pts_seconds = (double(audio_pts) * info.audio_timebase.ToDouble()) + pts_offset_seconds;

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::ProcessAudioPacket (After)",
										  "requested_frame", requested_frame,
										  "starting_frame", location.frame,
										  "end_frame", starting_frame_number - 1,
										  "audio_pts_seconds", audio_pts_seconds);

}


// Seek to a specific frame.  This is not always frame accurate, it's more of an estimation on many codecs.
void FFmpegReader::Seek(int64_t requested_frame) {
	// Adjust for a requested frame that is too small or too large
	if (requested_frame < 1)
		requested_frame = 1;
	if (requested_frame > info.video_length)
		requested_frame = info.video_length;
	if (requested_frame > largest_frame_processed && packet_status.end_of_file) {
		// Not possible to search past largest_frame once EOF is reached (no more packets)
		return;
	}

	// Debug output
	Logger::Instance()->AppendDebugMethod("FFmpegReader::Seek",
										  "requested_frame", requested_frame,
										  "seek_count", seek_count,
										  "last_frame", last_frame);

	// Clear working cache (since we are seeking to another location in the file)
	working_cache.Clear();

	// Reset the last frame variable
	video_pts = 0.0;
	video_pts_seconds = NO_PTS_OFFSET;
	audio_pts = 0.0;
	audio_pts_seconds = NO_PTS_OFFSET;
	hold_packet = false;
	last_frame = 0;
	current_video_frame = 0;
	// A seek landing is not the beginning. Close/Open below resets this for a restart.
	first_video_frame = -1;
	largest_frame_processed = 0;
	last_final_video_frame.reset();
	bool has_audio_override = info.has_audio;
	bool has_video_override = info.has_video;

	// Init end-of-file detection variables
	packet_status.reset(false);

	// Increment seek count
	seek_count++;

	// If seeking near frame 1, we need to close and re-open the file (this is more reliable than seeking)
	int buffer_amount = 12;
	if (requested_frame - buffer_amount < 20) {
		// prevent Open() from seeking again
		is_seeking = true;

		// Close and re-open file (basically seeking to frame 1)
		Close();
		Open();

		// Update overrides (since closing and re-opening might update these)
		info.has_audio = has_audio_override;
		info.has_video = has_video_override;

		// Not actually seeking, so clear these flags
		is_seeking = false;
		if (seek_count == 1) {
			// Don't redefine this on multiple seek attempts for a specific frame
			seeking_frame = 1;
			seeking_pts = ConvertFrameToVideoPTS(1);
		}
		seek_audio_frame_found = 0; // used to detect which frames to throw away after a seek
		seek_video_frame_found = 0; // used to detect which frames to throw away after a seek

	} else {
		// Seek to nearest key-frame (aka, i-frame)
		bool seek_worked = false;
		int64_t seek_target = 0;

		// Seek video stream (if any), except album arts
		if (!seek_worked && info.has_video && !HasAlbumArt()) {
			seek_target = ConvertFrameToVideoPTS(requested_frame - buffer_amount);
			// A stream without timestamps has nothing for FFmpeg to seek by,
			// so jump to a keyframe found by the packet scan instead
			const bool video_seek_worked = raw_video.no_timestamps
				? SeekRawVideoStream(requested_frame - buffer_amount)
				: av_seek_frame(pFormatCtx, info.video_stream_index, seek_target, AVSEEK_FLAG_BACKWARD) >= 0;
			if (!video_seek_worked) {
				Logger::Instance()->Log(std::string(pFormatCtx->AV_FILENAME) + ": error while seeking video stream");
			} else {
				// VIDEO SEEK
				is_video_seek = true;
				seek_worked = true;
			}
		}

		// Seek audio stream (if not already seeked... and if an audio stream is found)
		if (!seek_worked && info.has_audio) {
			seek_target = ConvertFrameToAudioPTS(requested_frame - buffer_amount);
			if (av_seek_frame(pFormatCtx, info.audio_stream_index, seek_target, AVSEEK_FLAG_BACKWARD) < 0) {
				Logger::Instance()->Log(std::string(pFormatCtx->AV_FILENAME) + ": error while seeking audio stream");
			} else {
				// AUDIO SEEK
				is_video_seek = false;
				seek_worked = true;
			}
		}

		// Was the seek successful?
		if (seek_worked) {
			// Flush audio buffer
			if (info.has_audio)
				avcodec_flush_buffers(aCodecCtx);

			// Flush video buffer
			if (info.has_video) {
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                TraceVulkanDecoderCall("seek flush begin", this, pCodecCtx, nullptr, 0, requested_frame);
#endif
				avcodec_flush_buffers(pCodecCtx);
#if defined(OPENSHOT_ENABLE_GPU_FRAME) && !defined(__APPLE__)
                TraceVulkanDecoderCall("seek flush complete", this, pCodecCtx, nullptr, 0, requested_frame);
#endif
            }

			// Reset previous audio location to zero
			previous_packet_location.frame = -1;
			previous_packet_location.sample_start = 0;

			// init seek flags
			is_seeking = true;
			if (seek_count == 1) {
				// Don't redefine this on multiple seek attempts for a specific frame
				seeking_pts = seek_target;
				seeking_frame = requested_frame;
			}
			seek_audio_frame_found = 0; // used to detect which frames to throw away after a seek
			seek_video_frame_found = 0; // used to detect which frames to throw away after a seek

		} else {
			// seek failed
			seeking_pts = 0;
			seeking_frame = 0;

			// prevent Open() from seeking again
			is_seeking = true;

			// Close and re-open file (basically seeking to frame 1)
			Close();
			Open();

			// Not actually seeking, so clear these flags
			is_seeking = false;

			// disable seeking for this reader (since it failed)
			enable_seek = false;

			// Update overrides (since closing and re-opening might update these)
			info.has_audio = has_audio_override;
			info.has_video = has_video_override;
		}
	}
}

// Count the packets of a video stream that has no duration, and note its keyframes
void FFmpegReader::ScanRawVideoStream() {
	if (raw_video.scanned)
		return;
	raw_video.scanned = true;

	// Only a stream with no duration at all needs this. Image files are left
	// alone: they can hold a second picture (a preview or gain map) that is
	// not a second frame.
	const AVStream *stream = pFormatCtx->streams[videoStream];
	const char *format_name = (pFormatCtx->iformat && pFormatCtx->iformat->name) ? pFormatCtx->iformat->name : "";
	if (stream->duration != AV_NOPTS_VALUE || pFormatCtx->duration != AV_NOPTS_VALUE ||
			(stream->disposition & AV_DISPOSITION_ATTACHED_PIC) ||
			strstr(format_name, "image2") || strstr(format_name, "_pipe") ||
			!pFormatCtx->pb || !(pFormatCtx->pb->seekable & AVIO_SEEKABLE_NORMAL))
		return;

	// Read through a second context, so the reader's own position is not disturbed.
	// Packets are only parsed here, never decoded.
	AVFormatContext *scan_ctx = NULL;
	if (avformat_open_input(&scan_ctx, path.c_str(), NULL, NULL) != 0)
		return;
	AVPacket *scan_packet = av_packet_alloc();
	if (!scan_packet) {
		avformat_close_input(&scan_ctx);
		return;
	}

	int64_t total_packets = 0;
	int64_t total_duration = 0;
	bool has_timestamps = false;
	int64_t first_timestamp = AV_NOPTS_VALUE;
	int64_t end_timestamp = AV_NOPTS_VALUE;
	std::vector<std::pair<int64_t, int64_t>> keyframes;
	while (av_read_frame(scan_ctx, scan_packet) >= 0) {
		if (scan_packet->stream_index == videoStream) {
			const int64_t timestamp = (scan_packet->pts != AV_NOPTS_VALUE) ? scan_packet->pts : scan_packet->dts;
			if (timestamp != AV_NOPTS_VALUE) {
				has_timestamps = true;
				const int64_t end = timestamp + std::max(scan_packet->duration, int64_t(0));
				if (first_timestamp == AV_NOPTS_VALUE || timestamp < first_timestamp)
					first_timestamp = timestamp;
				if (end_timestamp == AV_NOPTS_VALUE || end > end_timestamp)
					end_timestamp = end;
			}
			if ((scan_packet->flags & AV_PKT_FLAG_KEY) && scan_packet->pos >= 0) {
				// Packets before the first keyframe cannot be decoded (a stream cut
				// mid-way), so frames are counted from the first keyframe
				if (keyframes.empty()) {
					raw_video.skipped_packets = total_packets;
					total_duration = 0;
				}
				keyframes.emplace_back(total_packets - raw_video.skipped_packets, scan_packet->pos);
			}
			if (scan_packet->duration > 0)
				total_duration += scan_packet->duration;
			total_packets++;
		}
		av_packet_unref(scan_packet);
	}
	av_packet_free(&scan_packet);
	raw_video.packet_count = total_packets - raw_video.skipped_packets;

	const AVRational time_base = (videoStream < static_cast<int>(scan_ctx->nb_streams))
		? scan_ctx->streams[videoStream]->time_base : AVRational{0, 1};
	const bool valid_time_base = time_base.num > 0 && time_base.den > 0;

	// Formats with no container have no timestamps to go by. FFmpeg makes up
	// some for a few of them (raw MPEG-2 and MPEG-4), in the order the packets
	// are stored, which is not the order the frames are shown.
	const bool format_has_no_timestamps = scan_ctx->iformat && (scan_ctx->iformat->flags & AVFMT_NOTIMESTAMPS);

	// A single packet is a still image, which keeps its usual handling
	if (raw_video.packet_count > 1 && (format_has_no_timestamps || !has_timestamps)) {
		raw_video.found = true;
		raw_video.no_timestamps = true;
		raw_video.keyframes = std::move(keyframes);

		// Frame rate from the average packet duration (60000 at 1/1200000 is 20 fps)
		if (total_duration > 0 && valid_time_base) {
			int num = 0;
			int den = 0;
			av_reduce(&num, &den, raw_video.packet_count * time_base.den,
					  total_duration * time_base.num, 1 << 24);
			if (num > 0 && den > 0 && num <= 240 * static_cast<int64_t>(den))
				raw_video.fps = Fraction(num, den);
		}
	} else if (raw_video.packet_count > 1 && valid_time_base && end_timestamp > first_timestamp) {
		// A container that did not record a duration (WebM written to a pipe, for
		// example). Its timestamps are real, so only the length is taken from the scan.
		raw_video.found = true;
		raw_video.timestamp_seconds = (end_timestamp - first_timestamp) * av_q2d(time_base);
	}
	if (!raw_video.no_timestamps) {
		// Only streams numbered by packet order skip the packets before the first keyframe
		raw_video.packet_count = total_packets;
		raw_video.skipped_packets = 0;
	}
	avformat_close_input(&scan_ctx);

	Logger::Instance()->AppendDebugMethod("FFmpegReader::ScanRawVideoStream",
										  "found", raw_video.found,
										  "no_timestamps", raw_video.no_timestamps,
										  "packet_count", raw_video.packet_count,
										  "skipped_packets", raw_video.skipped_packets,
										  "keyframes", raw_video.keyframes.size(),
										  "timestamp_seconds", raw_video.timestamp_seconds);
}

// Length in seconds of a scanned stream with no duration (0 when it is not one)
double FFmpegReader::RawVideoDurationSeconds() const {
	if (!raw_video.found)
		return 0.0;
	if (!raw_video.no_timestamps)
		return raw_video.timestamp_seconds;
	// One frame per packet
	if (info.fps.num > 0 && info.fps.den > 0)
		return raw_video.packet_count / info.fps.ToDouble();
	return 0.0;
}

// True when the codec shows frames in a different order than it stores them
bool FFmpegReader::RawVideoReordersFrames() const {
	return (pStream && pStream->codecpar->video_delay > 0) ||
		   (pCodecCtx && pCodecCtx->has_b_frames > 0);
}

// Timestamp given to frame or packet number `index` (0-based) of a raw video stream
int64_t FFmpegReader::RawVideoIndexToPTS(int64_t index) const {
	if (info.fps.num <= 0 || info.fps.den <= 0 || info.video_timebase.num <= 0 || info.video_timebase.den <= 0)
		return index;
	return av_rescale_q(index, AVRational{info.fps.den, info.fps.num},
						AVRational{info.video_timebase.num, info.video_timebase.den});
}

// Seek a raw video stream to the keyframe at or before a frame
bool FFmpegReader::SeekRawVideoStream(int64_t target_frame) {
	// Last keyframe at or before the target (frame numbers start at 1, packets at 0).
	// Frame N is never shown before the last keyframe packet at or before N, so
	// decoding from that keyframe reaches it.
	const int64_t target_index = std::max(target_frame, int64_t(1)) - 1;
	auto keyframe = std::upper_bound(
		raw_video.keyframes.begin(), raw_video.keyframes.end(), target_index,
		[](int64_t index, const std::pair<int64_t, int64_t> &entry) { return index < entry.first; });
	if (keyframe == raw_video.keyframes.begin())
		return false;
	--keyframe;

	// When the codec reorders frames (B-frames), some frames are decoded after a
	// keyframe but shown before it, and a decoder that starts on that keyframe may
	// drop them. Then the keyframe's own frame number is not known. Starting one
	// keyframe earlier decodes them all, and they can be counted.
	auto start = keyframe;
	if (RawVideoReordersFrames() && keyframe != raw_video.keyframes.begin())
		--start;

	if (av_seek_frame(pFormatCtx, videoStream, start->second, AVSEEK_FLAG_BYTE) < 0)
		return false;

	raw_video.next_packet = start->first;
	raw_video.next_frame = keyframe->first;
	raw_video.drop_before = keyframe->first;
	raw_video.skip_frame = false;
	raw_video.shown_keyframe = -1;
	raw_video.leading_keyframe = -1;
	return true;
}

// Set video_pts for a frame decoded from a raw video stream without timestamps
bool FFmpegReader::NumberRawVideoFrame(int64_t decoded_pts) {
	// Frames leave the decoder in the order they are shown, so counting them
	// is the fallback when nothing better is known
	int64_t frame_index = raw_video.next_frame;

	if (decoded_pts != AV_NOPTS_VALUE) {
		// The packet this frame was decoded from (see GetNextPacket)
		int64_t packet_index = decoded_pts;
		if (info.fps.num > 0 && info.fps.den > 0 && info.video_timebase.num > 0 && info.video_timebase.den > 0)
			packet_index = av_rescale_q(decoded_pts,
				AVRational{info.video_timebase.num, info.video_timebase.den},
				AVRational{info.fps.den, info.fps.num});

		// Before the first keyframe, or before the keyframe a seek was aiming for
		if (packet_index < raw_video.drop_before)
			return false;

		// Last keyframe at or before this packet
		auto keyframe = std::upper_bound(
			raw_video.keyframes.begin(), raw_video.keyframes.end(), packet_index,
			[](int64_t index, const std::pair<int64_t, int64_t> &entry) { return index < entry.first; });
		const int64_t keyframe_index = (keyframe == raw_video.keyframes.begin()) ? -1 : (keyframe - 1)->first;

		if (!RawVideoReordersFrames()) {
			// Packets are stored in the order they are shown. Using the packet's own
			// position keeps the numbers right when a packet fails to decode.
			frame_index = packet_index;
		} else if (keyframe_index >= 0 && packet_index == keyframe_index) {
			// A keyframe. Every packet before it is shown before it, and so are
			// the frames counted below, which gives its exact number. This also
			// puts the count right again after a packet that failed to decode.
			frame_index = keyframe_index;
			if (raw_video.leading_keyframe == keyframe_index)
				frame_index += raw_video.leading_count;
			raw_video.shown_keyframe = keyframe_index;
		} else if (keyframe_index > raw_video.shown_keyframe) {
			// Decoded after a keyframe that has not been shown yet, so this frame
			// is shown before it. These start at the keyframe's packet index.
			if (raw_video.leading_keyframe != keyframe_index) {
				raw_video.leading_keyframe = keyframe_index;
				raw_video.leading_count = 0;
			}
			frame_index = keyframe_index + raw_video.leading_count;
			raw_video.leading_count++;
		}
	}

	raw_video.next_frame = frame_index + 1;
	video_pts = RawVideoIndexToPTS(frame_index);
	return true;
}

// Get the PTS for the current video packet
int64_t FFmpegReader::GetPacketPTS() {
	if (packet) {
		int64_t current_pts = packet->pts;
		if (current_pts == AV_NOPTS_VALUE && packet->dts != AV_NOPTS_VALUE)
			current_pts = packet->dts;

		// Return adjusted PTS
		return current_pts;
	} else {
		// No packet, return NO PTS
		return AV_NOPTS_VALUE;
	}
}

// Update PTS Offset (if any)
void FFmpegReader::UpdatePTSOffset() {
	if (pts_offset_seconds != NO_PTS_OFFSET) {
		// Skip this method if we have already set PTS offset
		return;
	}
	pts_offset_seconds = 0.0;
	if (raw_video.no_timestamps) {
		// Frames are numbered by packet order, starting from zero at the first keyframe
		return;
	}
	double video_pts_offset_seconds = 0.0;
	double audio_pts_offset_seconds = 0.0;

	bool has_video_pts = false;
	if (!info.has_video) {
		// Mark as checked
		has_video_pts = true;
	}
	bool has_audio_pts = false;
	if (!info.has_audio) {
		// Mark as checked
		has_audio_pts = true;
	}

	// Loop through the stream (until a packet from all streams is found)
	while (!has_video_pts || !has_audio_pts) {
		// Get the next packet (if any)
		if (GetNextPacket() < 0)
			// Break loop when no more packets found
			break;

		// Get PTS of this packet
		int64_t pts = GetPacketPTS();

		// Video packet
		if (!has_video_pts && packet->stream_index == videoStream) {
			// Get the video packet start time (in seconds)
			video_pts_offset_seconds = 0.0 - (pts * info.video_timebase.ToDouble());

			// Is timestamp close to zero (within X seconds)
			// Ignore wildly invalid timestamps (i.e. -234923423423)
			if (std::abs(video_pts_offset_seconds) <= 10.0) {
				has_video_pts = true;
			}
		}
		else if (!has_audio_pts && packet->stream_index == audioStream) {
			// Get the audio packet start time (in seconds)
			audio_pts_offset_seconds = 0.0 - (pts * info.audio_timebase.ToDouble());

			// Is timestamp close to zero (within X seconds)
			// Ignore wildly invalid timestamps (i.e. -234923423423)
			if (std::abs(audio_pts_offset_seconds) <= 10.0) {
				has_audio_pts = true;
			}
		}
	}

	// Choose timestamp origin:
	// - If video exists, anchor timeline frame mapping to video start.
	//   This avoids AAC priming / audio preroll shifting video frame 1 to frame 2.
	// - If no video exists (audio-only readers), use audio start.
	if (info.has_video && has_video_pts) {
		pts_offset_seconds = video_pts_offset_seconds;
	} else if (!info.has_video && has_audio_pts) {
		pts_offset_seconds = audio_pts_offset_seconds;
	} else if (has_video_pts && has_audio_pts) {
		// Fallback when stream flags are unusual but both timestamps exist.
		pts_offset_seconds = video_pts_offset_seconds;
	}
}

// Convert PTS into Frame Number
int64_t FFmpegReader::ConvertVideoPTStoFrame(int64_t pts) {
	// Apply PTS offset
	int64_t previous_video_frame = current_video_frame;
	const double fps_value = (info.fps.num > 0 && info.fps.den > 0) ? info.fps.ToDouble() : 30.0;
	const double video_timebase_value =
		(info.video_timebase.num > 0 && info.video_timebase.den > 0)
			? info.video_timebase.ToDouble()
			: (1.0 / 30.0);

	// Get the video packet start time (in seconds)
	double video_seconds = (double(pts) * video_timebase_value) + pts_offset_seconds;

	// Divide by the video timebase, to get the video frame number (frame # is decimal at this point)
	int64_t frame = round(video_seconds * fps_value) + 1;

	// Keep track of the expected video frame #
	if (current_video_frame == 0)
		current_video_frame = frame;
	else {

		// Sometimes frames are duplicated due to identical (or similar) timestamps
		if (frame == previous_video_frame) {
			// return -1 frame number
			frame = -1;
		} else {
			// Increment expected frame
			current_video_frame++;
		}
	}

	// Return frame #
	return frame;
}

// Convert Frame Number into Video PTS
int64_t FFmpegReader::ConvertFrameToVideoPTS(int64_t frame_number) {
	const double fps_value = (info.fps.num > 0 && info.fps.den > 0) ? info.fps.ToDouble() : 30.0;
	const double video_timebase_value =
		(info.video_timebase.num > 0 && info.video_timebase.den > 0)
			? info.video_timebase.ToDouble()
			: (1.0 / 30.0);

	// Get timestamp of this frame (in seconds)
	double seconds = (double(frame_number - 1) / fps_value) + pts_offset_seconds;

	// Calculate the # of video packets in this timestamp
	int64_t video_pts = round(seconds / video_timebase_value);

	// Apply PTS offset (opposite)
	return video_pts;
}

// Convert Frame Number into Video PTS
int64_t FFmpegReader::ConvertFrameToAudioPTS(int64_t frame_number) {
	const double fps_value = (info.fps.num > 0 && info.fps.den > 0) ? info.fps.ToDouble() : 30.0;
	const double audio_timebase_value =
		(info.audio_timebase.num > 0 && info.audio_timebase.den > 0)
			? info.audio_timebase.ToDouble()
			: (1.0 / 48000.0);

	// Get timestamp of this frame (in seconds)
	double seconds = (double(frame_number - 1) / fps_value) + pts_offset_seconds;

	// Calculate the # of audio packets in this timestamp
	int64_t audio_pts = round(seconds / audio_timebase_value);

	// Apply PTS offset (opposite)
	return audio_pts;
}

// Calculate Starting video frame and sample # for an audio PTS
AudioLocation FFmpegReader::GetAudioPTSLocation(int64_t pts) {
	const double audio_timebase_value =
		(info.audio_timebase.num > 0 && info.audio_timebase.den > 0)
			? info.audio_timebase.ToDouble()
			: (1.0 / 48000.0);
	const double fps_value = (info.fps.num > 0 && info.fps.den > 0) ? info.fps.ToDouble() : 30.0;

	// Get the audio packet start time (in seconds)
	double audio_seconds = (double(pts) * audio_timebase_value) + pts_offset_seconds;

	// Divide by the video timebase, to get the video frame number (frame # is decimal at this point)
	double frame = (audio_seconds * fps_value) + 1;

	// Frame # as a whole number (no more decimals)
	int64_t whole_frame = int64_t(frame);

	// Remove the whole number, and only get the decimal of the frame
	double sample_start_percentage = frame - double(whole_frame);

	// Get Samples per frame
	int samples_per_frame = Frame::GetSamplesPerFrame(whole_frame, info.fps, info.sample_rate, info.channels);

	// Calculate the sample # to start on
	int sample_start = round(double(samples_per_frame) * sample_start_percentage);

	// Protect against broken (i.e. negative) timestamps
	if (whole_frame < 1)
		whole_frame = 1;
	if (sample_start < 0)
		sample_start = 0;

	// Prepare final audio packet location
	AudioLocation location = {whole_frame, sample_start};

	// Compare to previous audio packet (and fix small gaps due to varying PTS timestamps)
	if (previous_packet_location.frame != -1) {
		if (location.is_near(previous_packet_location, samples_per_frame, samples_per_frame)) {
			int64_t orig_frame = location.frame;
			int orig_start = location.sample_start;

			// Update sample start, to prevent gaps in audio
			location.sample_start = previous_packet_location.sample_start;
			location.frame = previous_packet_location.frame;

			// Debug output
			Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAudioPTSLocation (Audio Gap Detected)", "Source Frame", orig_frame, "Source Audio Sample", orig_start, "Target Frame", location.frame, "Target Audio Sample", location.sample_start, "pts", pts);

		} else {
			// Debug output
			Logger::Instance()->AppendDebugMethod("FFmpegReader::GetAudioPTSLocation (Audio Gap Ignored - too big)", "Previous location frame", previous_packet_location.frame, "Target Frame", location.frame, "Target Audio Sample", location.sample_start, "pts", pts);
		}
	}

	// Set previous location
	previous_packet_location = location;

	// Return the associated video frame and starting sample #
	return location;
}

// Create a new Frame (or return an existing one) and add it to the working queue.
std::shared_ptr<Frame> FFmpegReader::CreateFrame(int64_t requested_frame) {
	// Check working cache
	std::shared_ptr<Frame> output = working_cache.GetFrame(requested_frame);

	if (!output) {
		// (re-)Check working cache
		output = working_cache.GetFrame(requested_frame);
		if(output) return output;

		// Create a new frame on the working cache
		output = std::make_shared<Frame>(requested_frame, info.width, info.height, "#000000", Frame::GetSamplesPerFrame(requested_frame, info.fps, info.sample_rate, info.channels), info.channels);
		output->SetPixelRatio(info.pixel_ratio.num, info.pixel_ratio.den); // update pixel ratio
		output->ChannelsLayout(info.channel_layout); // update audio channel layout from the parent reader
		output->SampleRate(info.sample_rate); // update the frame's sample rate of the parent reader

		working_cache.Add(output);

		// Set the largest processed frame (if this is larger)
		if (requested_frame > largest_frame_processed)
			largest_frame_processed = requested_frame;
	}
	// Return frame
	return output;
}

// Determine if frame is partial due to seek
bool FFmpegReader::IsPartialFrame(int64_t requested_frame) {

	// Sometimes a seek gets partial frames, and we need to remove them
	bool seek_trash = false;
	int64_t max_seeked_frame = seek_audio_frame_found; // determine max seeked frame
	if (seek_video_frame_found > max_seeked_frame) {
		max_seeked_frame = seek_video_frame_found;
	}
	if ((info.has_audio && seek_audio_frame_found && max_seeked_frame >= requested_frame) ||
		(info.has_video && seek_video_frame_found && max_seeked_frame >= requested_frame)) {
		seek_trash = true;
	}

	return seek_trash;
}

// Check the working queue, and move finished frames to the finished queue
std::shared_ptr<Frame> FFmpegReader::CheckWorkingFrames(int64_t requested_frame) {
	std::shared_ptr<Frame> result;

	// Prevent async calls to the following code
	const std::lock_guard<std::recursive_mutex> lock(getFrameMutex);

	// Get a list of current working queue frames in the cache (in-progress frames)
	std::vector<std::shared_ptr<openshot::Frame>> working_frames = working_cache.GetFrames();
	std::vector<std::shared_ptr<openshot::Frame>>::iterator working_itr;

	// The requested frame can be queued before earlier packets arrive.
	// Finish in presentation order so an older frame cannot replace the
	// requested one as the decoder's last complete picture.
	const auto earlier = [](const std::shared_ptr<Frame>& a, const std::shared_ptr<Frame>& b) {
		return a->number < b->number;
	};
	if (!std::is_sorted(working_frames.begin(), working_frames.end(), earlier))
		std::sort(working_frames.begin(), working_frames.end(), earlier);

	// Loop through all working queue frames (sorted by frame #)
	for(working_itr = working_frames.begin(); working_itr != working_frames.end(); ++working_itr)
	{
		// Get working frame
		std::shared_ptr<Frame> f = *working_itr;

		// Was a frame found? Is frame requested yet?
		if (!f || f->number > requested_frame) {
			// If not, skip to next one
			continue;
		}

		// Calculate PTS in seconds (of working frame), and the most recent processed pts value
		double frame_pts_seconds = (double(f->number - 1) / info.fps.ToDouble()) + pts_offset_seconds;
		double recent_pts_seconds = std::max(video_pts_seconds, audio_pts_seconds);

		// Determine if video and audio are ready (based on timestamps)
		bool is_video_ready = false;
		bool is_audio_ready = false;
		double recent_pts_diff = recent_pts_seconds - frame_pts_seconds;
		if ((frame_pts_seconds <= video_pts_seconds)
			|| (recent_pts_diff > 1.5)
			|| packet_status.video_eof || packet_status.end_of_file) {
			// Video stream is past this frame (so it must be done)
			// OR video stream is too far behind, missing, or end-of-file
			is_video_ready = true;
			Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (video ready)",
										"frame_number", f->number,
										"frame_pts_seconds", frame_pts_seconds,
										"video_pts_seconds", video_pts_seconds,
										"recent_pts_diff", recent_pts_diff);
			if (info.has_video && !f->has_image_data &&
				(packet_status.video_eof || packet_status.end_of_file)) {
				// Frame has no image data. Prefer timeline-previous frames to preserve
				// visual order, especially when decode/prefetch is out-of-order.
				std::shared_ptr<Frame> previous_frame_instance = final_cache.GetFrame(f->number - 1);
				if (previous_frame_instance && previous_frame_instance->has_image_data) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = previous_frame_instance->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*previous_frame_instance->GetImage()));
				}

				// Fall back to last finalized timeline image (survives cache churn).
				if (!f->has_image_data
					&& last_final_video_frame
					&& last_final_video_frame->has_image_data
					&& last_final_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_final_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_final_video_frame->GetImage()));
				}

				// Fall back to the last decoded image only when it is not from the future.
				if (!f->has_image_data
					&& last_video_frame
					&& last_video_frame->has_image_data
					&& last_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_video_frame->GetImage()));
				}

				// Last-resort fallback if no prior image is available.
				if (!f->has_image_data) {
					Logger::Instance()->AppendDebugMethod(
						"FFmpegReader::CheckWorkingFrames (no previous image found; using black frame)",
						"frame_number", f->number);
					f->AddColor("#000000");
				}
			}
		}

		// Every frame waiting for its audio keeps a decoded image, so keep this margin
		// small: 0.25 sec covers partial and delayed audio packets.
		double audio_pts_diff = audio_pts_seconds - frame_pts_seconds;
		if ((frame_pts_seconds < audio_pts_seconds && audio_pts_diff > 0.25)
		   || (recent_pts_diff > 1.5)
		   || packet_status.audio_eof || packet_status.end_of_file) {
			// Audio stream is past this frame (so it must be done)
			// OR audio stream is too far behind, missing, or end-of-file
			// Adding a bit of margin here, to allow for partial audio packets
			is_audio_ready = true;
			Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (audio ready)",
											"frame_number", f->number, 
											"frame_pts_seconds", frame_pts_seconds, 
											"audio_pts_seconds", audio_pts_seconds, 
											"audio_pts_diff", audio_pts_diff, 
											"recent_pts_diff", recent_pts_diff);
		}
		bool is_seek_trash = IsPartialFrame(f->number);

		// Adjust for available streams
		if (!info.has_video) is_video_ready = true;
		if (!info.has_audio) is_audio_ready = true;

		// Debug output
		Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames",
										   "frame_number", f->number, 
										   "is_video_ready", is_video_ready, 
										   "is_audio_ready", is_audio_ready, 
										   "video_eof", packet_status.video_eof,
										   "audio_eof", packet_status.audio_eof,
										   "end_of_file", packet_status.end_of_file);

		// Check if working frame is final
		if (info.has_video && !f->has_image_data
			&& !packet_status.end_of_file && !is_seek_trash) {
			if (info.has_single_image) {
				// For still-image video (including attached cover art), reuse the most
				// recent image so playback does not stall waiting for video EOF.
				// QImage copies share pixels until written, and keep the cache key
				// that lets the GPU reuse one upload instead of one per frame.
				std::shared_ptr<Frame> previous_frame_instance = final_cache.GetFrame(f->number - 1);
				if (previous_frame_instance && previous_frame_instance->has_image_data) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = previous_frame_instance->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*previous_frame_instance->GetImage()));
				}
				if (!f->has_image_data
					&& last_final_video_frame
					&& last_final_video_frame->has_image_data
					&& last_final_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_final_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_final_video_frame->GetImage()));
				}
				if (!f->has_image_data
					&& last_video_frame
					&& last_video_frame->has_image_data
					&& last_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_video_frame->GetImage()));
				}
			}

			// If both streams have advanced past this frame but the decoder never
			// produced image data for it, reuse the most recent non-future image.
			// This avoids stalling indefinitely on sparse/missing decoded frames.
			if (!f->has_image_data && is_video_ready && is_audio_ready) {
				std::shared_ptr<Frame> previous_frame_instance = final_cache.GetFrame(f->number - 1);
				if (previous_frame_instance && previous_frame_instance->has_image_data) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = previous_frame_instance->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*previous_frame_instance->GetImage()));
				}
				if (!f->has_image_data
					&& last_final_video_frame
					&& last_final_video_frame->has_image_data
					&& last_final_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_final_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_final_video_frame->GetImage()));
				}
				if (!f->has_image_data
					&& last_video_frame
					&& last_video_frame->has_image_data
					&& last_video_frame->number <= f->number) {
#ifdef OPENSHOT_ENABLE_GPU_FRAME
					if (auto surface = last_video_frame->GetDeferredImage()) f->AddDeferredImage(surface);
					else
#endif
					f->AddImage(std::make_shared<QImage>(*last_video_frame->GetImage()));
				}
			}

			// A decoded picture from the start establishes the initial gap. Fill only
			// that gap, after the normal audio readiness check, rather than reading
			// to EOF waiting for an image that cannot arrive. Do not use seek landings.
			if (!f->has_image_data && is_video_ready && is_audio_ready
				&& !is_seeking && first_video_frame > f->number) {
				f->AddColor("#000000");
			}

			// Do not finalize non-EOF video frames without decoded image data.
			// This prevents repeated previous-frame fallbacks being cached as real frames.
			if (!f->has_image_data) {
				continue;
			}
		}
		if ((!packet_status.end_of_file && is_video_ready && is_audio_ready) || packet_status.end_of_file || is_seek_trash) {
			// Debug output
			Logger::Instance()->AppendDebugMethod("FFmpegReader::CheckWorkingFrames (mark frame as final)",
											"requested_frame", requested_frame, 
											"f->number", f->number, 
											"is_seek_trash", is_seek_trash, 
											"Working Cache Count", working_cache.Count(), 
											"Final Cache Count", final_cache.Count(), 
											"end_of_file", packet_status.end_of_file);

			if (!is_seek_trash) {
				// Move frame to final cache
				// A tight cache can evict the requested frame within this batch.
				if (f->number == requested_frame) result = f;
				final_cache.Add(f);
				// Audio-only readers also need one completed frame for resampling.
				// Keep the previous real picture across gaps in video streams.
				if (f->has_image_data || !info.has_video) {
					last_final_video_frame = f;
				}

				// Remove frame from working cache
				working_cache.Remove(f->number);

				// Update last frame processed
				last_frame = f->number;
			} else {
				// Seek trash, so delete the frame from the working cache, and never add it to the final cache.
				working_cache.Remove(f->number);
			}

		}
	}

	// Clear vector of frames
	working_frames.clear();
	working_frames.shrink_to_fit();
	return result;
}

// Check for the correct frames per second (FPS) value by scanning the 1st few seconds of video packets.
void FFmpegReader::CheckFPS() {
	if (check_fps) {
		// Do not check FPS more than 1 time
		return;
	} else {
		check_fps = true;
	}

	int frames_per_second[3] = {0,0,0};
	int max_fps_index = sizeof(frames_per_second) / sizeof(frames_per_second[0]);
	int fps_index = 0;

	int all_frames_detected = 0;
	int starting_frames_detected = 0;

	// Loop through the stream
	while (true) {
		// Get the next packet (if any)
		if (GetNextPacket() < 0)
			// Break loop when no more packets found
			break;

		// Video packet
		if (packet->stream_index == videoStream) {
			// Get the video packet start time (in seconds)
			double video_seconds = (double(GetPacketPTS()) * info.video_timebase.ToDouble()) + pts_offset_seconds;
			fps_index = int(video_seconds); // truncate float timestamp to int (second 1, second 2, second 3)

			// Is this video packet from the first few seconds?
			if (fps_index >= 0 && fps_index < max_fps_index) {
				// Yes, keep track of how many frames per second (over the first few seconds)
				starting_frames_detected++;
				frames_per_second[fps_index]++;
			}

			// Track all video packets detected
			all_frames_detected++;
		}
	}

	// Calculate FPS (based on the first few seconds of video packets)
	float avg_fps = 30.0;
	if (starting_frames_detected > 0 && fps_index > 0) {
		avg_fps = float(starting_frames_detected) / std::min(fps_index, max_fps_index);
	}

	// Verify average FPS is a reasonable value
	if (avg_fps < 8.0) {
		// Invalid FPS assumed, so switching to a sane default FPS instead
		avg_fps = 30.0;
	}

	// Update FPS (truncate average FPS to Integer)
	info.fps = Fraction(int(avg_fps), 1);

	// Update Duration and Length
	if (all_frames_detected > 0) {
		// Use all video frames detected to calculate # of frames
		info.video_length = all_frames_detected;
		info.duration = all_frames_detected / avg_fps;
	} else {
		// Use previous duration to calculate # of frames
		info.video_length = info.duration * avg_fps;
	}

	// Update video bit rate
	info.video_bit_rate = info.file_size / info.duration;
}

// Remove AVFrame from cache (and deallocate its memory)
void FFmpegReader::RemoveAVFrame(AVFrame *&remove_frame) {
	// Remove pFrame (if exists)
	if (remove_frame) {
		// Referenced hardware frames release their image through AVBufferRef.
#ifdef OPENSHOT_ENABLE_GPU_FRAME
		if (remove_frame->hw_frames_ctx) {
			av_frame_free(&remove_frame);
			return;
		}
#endif
		// Free memory
		if (!remove_frame->buf[0]) av_freep(&remove_frame->data[0]);
		AV_FREE_FRAME(&remove_frame);
	}
}

// Remove AVPacket from cache (and deallocate its memory)
void FFmpegReader::RemoveAVPacket(AVPacket *remove_packet) {
	// deallocate memory for packet
	AV_FREE_PACKET(remove_packet);

	// Delete the object
	delete remove_packet;
}

// Generate JSON string of this object
std::string FFmpegReader::Json() const {

	// Return formatted string
	return JsonValue().toStyledString();
}

// Generate Json::Value for this object
Json::Value FFmpegReader::JsonValue() const {

	// Create root json object
	Json::Value root = ReaderBase::JsonValue(); // get parent properties
	root["type"] = "FFmpegReader";
	root["path"] = path;
	switch (duration_strategy) {
		case DurationStrategy::VideoPreferred:
			root["duration_strategy"] = "VideoPreferred";
			break;
		case DurationStrategy::AudioPreferred:
			root["duration_strategy"] = "AudioPreferred";
			break;
		case DurationStrategy::LongestStream:
		default:
			root["duration_strategy"] = "LongestStream";
			break;
	}

	// return JsonValue
	return root;
}

// Load JSON string into this object
void FFmpegReader::SetJson(const std::string value) {

	// Parse JSON string into JSON objects
	try {
		const Json::Value root = openshot::stringToJson(value);
		// Set all values that match
		SetJsonValue(root);
	}
	catch (const std::exception& e) {
		// Error parsing JSON (or missing keys)
		throw InvalidJSON("JSON is invalid (missing keys or invalid data types)");
	}
}

// Load Json::Value into this object
void FFmpegReader::SetJsonValue(const Json::Value root) {

	// Set parent data
	ReaderBase::SetJsonValue(root);

	// Set data from Json (if key is found)
	if (!root["path"].isNull())
		path = root["path"].asString();
	if (!root["duration_strategy"].isNull()) {
		const std::string strategy = root["duration_strategy"].asString();
		if (strategy == "VideoPreferred") {
			duration_strategy = DurationStrategy::VideoPreferred;
		} else if (strategy == "AudioPreferred") {
			duration_strategy = DurationStrategy::AudioPreferred;
		} else {
			duration_strategy = DurationStrategy::LongestStream;
		}
	}
}
