/*
 *  Copyright (C) 2025-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "M2TSParser.h"

#include "ByteHelpers.h"
#include "PlaylistStructure.h"
#include "filesystem/DiscDirectoryHelper.h"
#include "filesystem/File.h"
#include "utils/ItuT35.h"
#include "utils/NalUnits.h"
#include "utils/SeiMessages.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
}

namespace XFILE
{
namespace
{
// The most of a clip read: 60000 BDAV packets of 192 bytes. Most clips need far less before every
// stream can be analysed, but a stream that never can (eg. one with no packets near the start)
// would otherwise have the whole clip, of several GB, read.
constexpr int64_t MAX_BYTES_TO_READ{60000 * 192};

// What FFmpeg reads through: a few reads for most clips, rather than one per packet over a network
constexpr int READ_BUFFER_SIZE{1024 * 192};

// How far into a clip its program map is looked for, which a Blu-ray clip has in its first
// packets. FFmpeg's MPEG-TS demuxer allocates a buffer of this size up front, to keep what it reads
// for the program map and start the clip over after it.
constexpr int64_t PROGRAM_MAP_PROBE_SIZE{READ_BUFFER_SIZE};

// The size of a Blu-ray's graphics plane, given to its graphics streams (see ReadClip)
constexpr int GRAPHICS_PLANE_WIDTH{1920};
constexpr int GRAPHICS_PLANE_HEIGHT{1080};

// H264/H265
enum class VideoCodec : uint8_t
{
  H264,
  H265
};

constexpr unsigned int H264_NAL_SEI = 6;
constexpr unsigned int H264_NAL_SPS = 7;
constexpr unsigned int H264_PREFIX_NAL_UNIT = 14;
constexpr unsigned int H264_NAL_SUBSET_SPS = 15;
constexpr unsigned int H264_CODED_SLICE_EXTENSION = 20;
constexpr unsigned int H264_CODED_SLICE_EXTENSION_FOR_DEPTH_VIEW = 21;
constexpr unsigned int H265_NAL_SPS = 33;
constexpr unsigned int H265_NAL_SEI_PREFIX = 39;
constexpr unsigned int H265_NAL_SEI_SUFFIX = 40;
constexpr unsigned int DOLBY_VISION_RPU = 62;
constexpr unsigned int DOLBY_VISION_EL = 63;
constexpr unsigned int DOLBY_VISION_RPU_HEADER = 0x7C01;
constexpr unsigned int DOLBY_VISION_EL_HEADER = 0x7E01;

constexpr unsigned int SEI_PAYLOAD_REGISTERED_ITU_T_T35 = 4;
constexpr unsigned int SEI_PAYLOAD_UNREGISTERED = 5;
constexpr unsigned int SEI_PAYLOAD_MASTERING_DISPLAY_COLOUR_VOLUME = 137;
constexpr unsigned int SEI_PAYLOAD_CONTENT_LIGHT_LEVEL_INFO = 144;

inline constexpr std::array DOLBY_VISION_PROFILE_7_UUID = {
    std::byte{0x17}, std::byte{0xFC}, std::byte{0x11}, std::byte{0xB4},
    std::byte{0x2D}, std::byte{0xE2}, std::byte{0x4E}, std::byte{0x96},
    std::byte{0xA9}, std::byte{0xA4}, std::byte{0x23}, std::byte{0xE0},
    std::byte{0xD9}, std::byte{0x01}, std::byte{0x68}, std::byte{0xE9}};

bool IsVideoStream(ENCODING_TYPE streamType)
{
  using enum ENCODING_TYPE;
  return streamType == VIDEO_HEVC || streamType == VIDEO_H264 || streamType == VIDEO_H264_MVC ||
         streamType == VIDEO_MPEG2 || streamType == VIDEO_VC1;
}

bool IsAudioStream(ENCODING_TYPE streamType)
{
  using enum ENCODING_TYPE;
  return streamType == AUDIO_LPCM || streamType == AUDIO_AC3 || streamType == AUDIO_DTS ||
         streamType == AUDIO_TRUHD || streamType == AUDIO_AC3PLUS || streamType == AUDIO_DTSHD ||
         streamType == AUDIO_DTSHD_MASTER || streamType == AUDIO_AC3PLUS_SECONDARY ||
         streamType == AUDIO_DTSHD_SECONDARY;
}

bool IsSubtitleStream(ENCODING_TYPE streamType)
{
  using enum ENCODING_TYPE;
  return streamType == SUB_PG;
}

std::string GetStreamTypeName(ENCODING_TYPE streamType)
{
  switch (streamType)
  {
    using enum ENCODING_TYPE;
    case VIDEO_MPEG2:
      return "MPEG-2 Video";
    case VIDEO_H264:
      return "H.264/AVC Video";
    case VIDEO_H264_MVC:
      return "H.264/MVC Video";
    case VIDEO_VC1:
      return "VC-1 Video";
    case VIDEO_HEVC:
      return "H.265/HEVC Video";
    case AUDIO_LPCM:
      return "HDMV LPCM Audio";
    case AUDIO_AC3:
      return "AC-3 Audio";
    case AUDIO_DTS:
      return "DTS Audio";
    case AUDIO_TRUHD:
      return "TrueHD Audio";
    case AUDIO_AC3PLUS:
      return "EAC-3 Audio";
    case AUDIO_DTSHD:
      return "DTS-HD Audio";
    case AUDIO_DTSHD_MASTER:
      return "DTS-HD Master Audio";
    case AUDIO_AC3PLUS_SECONDARY:
      return "EAC-3 Audio (Secondary)";
    case AUDIO_DTSHD_SECONDARY:
      return "DTS-HD Audio (Secondary)";
    case SUB_PG:
      return "HDMV PGS Subtitles";
    case SUB_IG:
      return "HDMV Interactive Graphics";
    case SUB_TEXT:
      return "Text Subtitles";
    default:
    {
      const std::string unknown{
          fmt::format("Unknown (0x{:02x})", static_cast<unsigned int>(streamType))};
      return unknown;
    }
  }
}

// The stream type the program map gives a stream. FFmpeg keeps it as the codec tag, unless the
// stream has a registration descriptor, whose format identifier replaces it - on a Blu-ray, that
// is each video, AC-3, E-AC-3 and TrueHD stream ("HDMV" or "AC-3"). The type of those is told
// from the codec, which cannot tell the second view of 3D video (0x20) from H.264, nor secondary
// E-AC-3 (0xA1) from primary. Neither is needed of it: the playlist gives each stream's type.
ENCODING_TYPE GetStreamType(const AVCodecParameters& codecParameters)
{
  if (codecParameters.codec_tag > 0 && codecParameters.codec_tag <= 0xFF)
    return static_cast<ENCODING_TYPE>(codecParameters.codec_tag);

  switch (codecParameters.codec_id)
  {
    using enum ENCODING_TYPE;
    case AV_CODEC_ID_MPEG2VIDEO:
      return VIDEO_MPEG2;
    case AV_CODEC_ID_H264:
      return VIDEO_H264;
    case AV_CODEC_ID_VC1:
      return VIDEO_VC1;
    case AV_CODEC_ID_HEVC:
      return VIDEO_HEVC;
    case AV_CODEC_ID_PCM_BLURAY:
      return AUDIO_LPCM;
    case AV_CODEC_ID_AC3:
      return AUDIO_AC3;
    case AV_CODEC_ID_EAC3:
      return AUDIO_AC3PLUS;
    case AV_CODEC_ID_TRUEHD:
      return AUDIO_TRUHD;
    case AV_CODEC_ID_DTS:
      return AUDIO_DTS;
    case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
      return SUB_PG;
    case AV_CODEC_ID_HDMV_TEXT_SUBTITLE:
      return SUB_TEXT;
    default:
      return ENCODING_TYPE{};
  }
}

bool ParseITUT35UserData(const std::span<std::byte>& buffer,
                         bool prefixSei,
                         TSVideoStreamInfo* streamInfo)
{
  using namespace KODI::UTILS::BITSTREAM;

  if (buffer.size() < 3)
    return false;

  const T35Message message{
      ReadT35({reinterpret_cast<const uint8_t*>(buffer.data()), buffer.size()})};

  // HDR10+ detection, as FFmpeg's decoders take it for a file: SMPTE ST 2094-40 from a prefix SEI,
  // whose metadata libavutil reads
  if (prefixSei && Hdr10PlusParses(message))
    streamInfo->hdr10Plus = true;

  // Dolby Vision detection via ITU-T T.35
  // Country code 0xB5 (USA) + Dolby provider codes
  if (message.countryCode == 0xB5 && message.providerCode == 0x003B)
    streamInfo->dolbyVision = true;

  return true;
}

void CheckPayloadForDolbyVision(const std::span<std::byte>& payload, TSVideoStreamInfo* streamInfo)
{
  if (payload.size() >= DOLBY_VISION_PROFILE_7_UUID.size() &&
      std::ranges::equal(payload.first(DOLBY_VISION_PROFILE_7_UUID.size()),
                         DOLBY_VISION_PROFILE_7_UUID))
    streamInfo->dolbyVision = true;
}

bool ParseSEI(const std::span<std::byte>& buffer, bool prefixSei, TSVideoStreamInfo* streamInfo)
{
  using namespace KODI::UTILS::BITSTREAM;

  if (buffer.size() < 2)
    return false;

  // The unit's messages, after its NAL unit header, which the caller has left out
  for (const SeiMessage& message :
       ReadSeiMessages({reinterpret_cast<const uint8_t*>(buffer.data()), buffer.size()}, 0))
  {
    CLog::LogFC(LOGDEBUG, LOGBLURAY, "Parsing SEI - payload type {}", message.payloadType);

    const std::span<std::byte> payload{buffer.subspan(message.payloadOffset, message.payloadSize)};

    // Check for HDR SEI messages
    switch (message.payloadType)
    {
      case SEI_PAYLOAD_MASTERING_DISPLAY_COLOUR_VOLUME:
      case SEI_PAYLOAD_CONTENT_LIGHT_LEVEL_INFO:
      {
        streamInfo->hdr10 = true;
        break;
      }
      case SEI_PAYLOAD_UNREGISTERED:
      {
        // User data unregistered - check for Dolby Vision
        CheckPayloadForDolbyVision(payload, streamInfo);
        break;
      }
      case SEI_PAYLOAD_REGISTERED_ITU_T_T35:
      {
        ParseITUT35UserData(payload, prefixSei, streamInfo);
        break;
      }
      default:
        break;
    }
  }

  return true;
}

void CheckFor3D(std::span<const uint8_t> payload,
                VideoCodec videoCodec,
                unsigned int nal_unit_type,
                TSVideoStreamInfo* streamInfo)
{
  // 3D bluray (MVC/AVC 3D) is H264 only. The NAL unit types below overlap with HEVC types
  // (eg. IDR_N_LP is 20) so checking them for any other codec gives false positives.
  if (videoCodec != VideoCodec::H264 || payload.empty())
    return;

  switch (nal_unit_type)
  {
    case H264_PREFIX_NAL_UNIT:
    case H264_CODED_SLICE_EXTENSION:
    case H264_CODED_SLICE_EXTENSION_FOR_DEPTH_VIEW:
    {
      const unsigned int extension{payload[0]};
      if (const bool svc_or_avc_3d_extension_flag{GetBits(extension, 8, 1) == 1};
          nal_unit_type == H264_CODED_SLICE_EXTENSION_FOR_DEPTH_VIEW &&
          svc_or_avc_3d_extension_flag)
        streamInfo->is3d = true; // AVC 3D
      else if (nal_unit_type != H264_CODED_SLICE_EXTENSION_FOR_DEPTH_VIEW &&
               !svc_or_avc_3d_extension_flag)
        streamInfo->is3d = true; // MVC

      break;
    }
    default:
      break;
  }
}

void ProcessNALUnit(const std::span<std::byte>& unit,
                    VideoCodec videoCodec,
                    unsigned int nal_unit_type,
                    unsigned int header,
                    TSVideoStreamInfo* streamInfo)
{
  // NAL unit types are codec specific and the values overlap, so dispatch per codec
  switch (videoCodec)
  {
    using enum VideoCodec;
    case H264:
      if (nal_unit_type == H264_NAL_SEI)
        ParseSEI(unit, true, streamInfo);
      break;
    case H265:
      switch (nal_unit_type)
      {
        case H265_NAL_SEI_PREFIX:
        case H265_NAL_SEI_SUFFIX:
        {
          // HDR10+ is taken from a prefix SEI unit FFmpeg's decoder reads, one without the
          // forbidden bit, of a layer below 63 and a temporal id plus 1 above 0
          const bool decoderReads{(header & 0x8000) == 0 && GetBits(header, 9, 6) != 63 &&
                                  (header & 0x07) != 0};
          ParseSEI(unit, nal_unit_type == H265_NAL_SEI_PREFIX && decoderReads, streamInfo);
          break;
        }
        case DOLBY_VISION_RPU:
          if (header == DOLBY_VISION_RPU_HEADER)
            streamInfo->dolbyVision = true;
          break;
        case DOLBY_VISION_EL:
          if (header == DOLBY_VISION_EL_HEADER)
            streamInfo->dolbyVision = true;
          break;
        default:
          break;
      }
      break;
    default:
      break;
  }
}

// Scans an access unit for what FFmpeg does not report of a stream. Returns whether it held a
// sequence parameter set, as the access unit a stream starts at does.
bool ParseNAL(const std::span<std::byte>& buffer,
              VideoCodec videoCodec,
              TSVideoStreamInfo* streamInfo)
{
  using namespace KODI::UTILS::BITSTREAM;

  if (buffer.size() < 4 || !streamInfo)
    return false;
  if (videoCodec != VideoCodec::H264 && videoCodec != VideoCodec::H265)
    return false; // Not H264/5

  const NalCodec codec{videoCodec == VideoCodec::H264 ? NalCodec::H264 : NalCodec::HEVC};
  const size_t headerSize{NalHeaderSize(codec)};
  CNalUnitReader reader(codec, {reinterpret_cast<const uint8_t*>(buffer.data()), buffer.size()}, 0);
  NalUnit unit;
  std::vector<uint8_t> rbsp;
  bool sequenceParameterSet{false};
  while (reader.Next(unit))
  {
    // Without the zero byte of a four byte start code after it
    const std::span<const uint8_t> nal{WithoutTrailingZeros(unit.data)};
    if (nal.size() < headerSize)
      continue;

    CLog::LogFC(LOGDEBUG, LOGBLURAY, "Parsing NAL - type {}", unit.type);

    // The second view of 3D video has only a subset SPS
    if (codec == NalCodec::H264 ? unit.type == H264_NAL_SPS || unit.type == H264_NAL_SUBSET_SPS
                                : unit.type == H265_NAL_SPS)
      sequenceParameterSet = true;

    // A unit of a layer above the base layer is of an enhancement layer
    if (codec == NalCodec::HEVC && unit.layerId > 0)
      streamInfo->isEnhancementLayer = true;

    // Look for markers of a 3D stream
    CheckFor3D(nal.subspan(headerSize), videoCodec, unit.type, streamInfo);

    const unsigned int header{
        codec == NalCodec::H264 ? nal[0] : static_cast<unsigned int>(nal[0] << 8 | nal[1])};
    RemoveEmulationPrevention(nal, headerSize, rbsp);
    ProcessNALUnit(std::as_writable_bytes(std::span(rbsp)).subspan(headerSize), videoCodec,
                   unit.type, header, streamInfo);
  }

  return sequenceParameterSet;
}

/*!
 \brief A clip, read by FFmpeg's MPEG-TS demuxer through the VFS.

 FFmpeg is given no way to seek, so it reads a clip only from its start, never more than
 MAX_BYTES_TO_READ. That way avformat_find_stream_info() does not estimate the duration from the
 timestamps at the end of the clip either, which for a seekable MPEG-TS would also drop the
 packets it has read, which the scan of the video access units reads again (see ReadClip).
 */
class CClipReader
{
public:
  CClipReader() = default;
  ~CClipReader()
  {
    // AVFMT_FLAG_CUSTOM_IO leaves the IO context to be freed here, with whichever buffer it has
    if (m_context)
      avformat_close_input(&m_context);
    if (m_io)
    {
      av_freep(&m_io->buffer);
      avio_context_free(&m_io);
    }
  }
  CClipReader(const CClipReader&) = delete;
  CClipReader& operator=(const CClipReader&) = delete;

  bool Open(const std::string& clipFile)
  {
    if (!m_file.Open(clipFile))
      return false;

    const int bufferSize{std::max(READ_BUFFER_SIZE, m_file.GetChunkSize())};
    auto* buffer{static_cast<uint8_t*>(av_malloc(bufferSize))};
    if (!buffer)
      return false;
    m_io = avio_alloc_context(buffer, bufferSize, 0, this, Read, nullptr, nullptr);
    if (!m_io)
    {
      av_free(buffer);
      return false;
    }

    m_context = avformat_alloc_context();
    if (!m_context)
      return false;
    m_context->pb = m_io;
    m_context->flags |= AVFMT_FLAG_CUSTOM_IO;
    // Raised for avformat_find_stream_info() (see ReadClip)
    m_context->probesize = PROGRAM_MAP_PROBE_SIZE;
    // The frame rate is not wanted, which avformat_find_stream_info() would otherwise read 20 frames
    // of each video stream for
    m_context->fps_probe_size = 0;

    // avformat_open_input() frees the context if it fails
    return avformat_open_input(&m_context, clipFile.c_str(), av_find_input_format("mpegts"),
                               nullptr) == 0;
  }

  AVFormatContext* Context() const { return m_context; }
  int64_t BytesRead() const { return m_bytesRead; }

private:
  static int Read(void* opaque, uint8_t* buf, int size)
  {
    auto* reader{static_cast<CClipReader*>(opaque)};
    const int64_t left{MAX_BYTES_TO_READ - reader->m_bytesRead};
    if (left <= 0)
      return AVERROR_EOF;

    const ssize_t bytesRead{
        reader->m_file.Read(buf, static_cast<size_t>(std::min<int64_t>(size, left)))};
    if (bytesRead < 0)
      return AVERROR(EIO);
    if (bytesRead == 0)
      return AVERROR_EOF;
    reader->m_bytesRead += bytesRead;
    return static_cast<int>(bytesRead);
  }

  CFile m_file;
  int64_t m_bytesRead{0};
  AVIOContext* m_io{nullptr};
  AVFormatContext* m_context{nullptr};
};

enum class ClipDetails : bool
{
  STREAM_LIST, // the streams of the program map
  ANALYSED // and the details of each
};

bool ReadClip(const std::string& clipFile, ClipDetails details, StreamMap& streams)
{
  CClipReader reader;
  if (!reader.Open(clipFile))
  {
    CLog::LogF(LOGERROR, "Failed to open clip file {}", clipFile);
    return false;
  }

  CLog::LogFC(LOGDEBUG, LOGBLURAY, "Analysing file {} for stream details.", clipFile);

  // The streams of the program map, where the MPEG-TS demuxer stops when it opens a clip, and not
  // any it finds packets of later
  AVFormatContext* context{reader.Context()};
  const std::vector<AVStream*> listed(context->streams, context->streams + context->nb_streams);
  if (listed.empty())
  {
    CLog::LogF(LOGDEBUG, "No program map found in clip file {}", clipFile);
    return true;
  }

  if (details == ClipDetails::ANALYSED)
  {
    // Graphics streams are not decoded, so give them the size that avformat_find_stream_info()
    // would otherwise read the clip to probesize to find
    for (AVStream* stream : listed)
    {
      if (stream->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
      {
        stream->codecpar->width = GRAPHICS_PLANE_WIDTH;
        stream->codecpar->height = GRAPHICS_PLANE_HEIGHT;
      }
    }

    // Nothing is read beyond MAX_BYTES_TO_READ anyway
    context->probesize = MAX_BYTES_TO_READ;
    if (const int result{avformat_find_stream_info(context, nullptr)}; result < 0)
      CLog::LogF(LOGDEBUG, "Stream details of clip file {} not found - error {}", clipFile, result);
  }

  // Video streams whose first access unit with a sequence parameter set has yet to be scanned for
  // what FFmpeg does not report, by stream index
  std::map<int, std::pair<VideoCodec, TSVideoStreamInfo*>> toScan;
  for (const AVStream* stream : listed)
  {
    // TrueHD has a second stream of the same PID after it, of its AC-3 core, which is not wanted
    const auto pid{static_cast<unsigned int>(stream->id)};
    const auto& streamInfo{
        streams.try_emplace(pid, CM2TSParser::GetStreamInfo(*stream->codecpar, pid)).first->second};

    if (details != ClipDetails::ANALYSED)
      continue;
    auto* videoInfo{dynamic_cast<TSVideoStreamInfo*>(streamInfo.get())};
    if (!videoInfo)
      continue;
    if (stream->codecpar->codec_id == AV_CODEC_ID_HEVC)
      toScan.try_emplace(stream->index, VideoCodec::H265, videoInfo);
    else if (stream->codecpar->codec_id == AV_CODEC_ID_H264)
      toScan.try_emplace(stream->index, VideoCodec::H264, videoInfo);
  }

  // The access units avformat_find_stream_info() has read come first, so most clips are not read
  // further for this
  AVPacket* packet{av_packet_alloc()};
  while (packet && !toScan.empty() && av_read_frame(context, packet) == 0)
  {
    if (const auto it{toScan.find(packet->stream_index)}; it != toScan.end())
    {
      const auto& [codec, videoInfo]{it->second};
      if (ParseNAL({reinterpret_cast<std::byte*>(packet->data), static_cast<size_t>(packet->size)},
                   codec, videoInfo))
        toScan.erase(it);
    }
    av_packet_unref(packet);
  }
  av_packet_free(&packet);

  if (!toScan.empty())
    CLog::LogF(LOGDEBUG,
               "Not all video access units with a sequence parameter set found in {} after {} "
               "bytes",
               clipFile, reader.BytesRead());

  CLog::LogFC(LOGDEBUG, LOGBLURAY, "Read {} bytes of {} for stream details.", reader.BytesRead(),
              clipFile);
  return true;
}

std::string GetClipFile(const std::string& path,
                        unsigned int clip,
                        const std::string& clipExtension)
{
  return URIUtils::AddFileToFolder(
      path, "BDMV", "STREAM", fmt::format("{:05}.{}", clip, ::StringUtils::ToLower(clipExtension)));
}
} // namespace

std::shared_ptr<TSStreamInfo> CM2TSParser::GetStreamInfo(const AVCodecParameters& codecParameters,
                                                         unsigned int pid)
{
  const ENCODING_TYPE streamType{GetStreamType(codecParameters)};

  std::shared_ptr<TSStreamInfo> streamInfo;
  if (IsVideoStream(streamType))
  {
    auto video{std::make_shared<TSVideoStreamInfo>()};
    video->width = static_cast<unsigned int>(std::max(codecParameters.width, 0));
    video->height = static_cast<unsigned int>(std::max(codecParameters.height, 0));
    if (const AVPixFmtDescriptor* format{
            av_pix_fmt_desc_get(static_cast<AVPixelFormat>(codecParameters.format))})
      video->bitDepth = static_cast<unsigned int>(format->comp[0].depth);
    if (const AVRational sar{codecParameters.sample_aspect_ratio}; sar.num > 0 && sar.den > 0)
      video->sampleAspectRatio = static_cast<float>(av_q2d(sar));
    video->transferCharacteristics = static_cast<unsigned int>(codecParameters.color_trc);
    // The second view of 3D video, where its type is known (see GetStreamType)
    video->is3d = streamType == ENCODING_TYPE::VIDEO_H264_MVC;
    streamInfo = std::move(video);
  }
  else if (IsAudioStream(streamType))
  {
    auto audio{std::make_shared<TSAudioStreamInfo>()};
    audio->channels = static_cast<unsigned int>(std::max(codecParameters.ch_layout.nb_channels, 0));
    audio->sampleRate = static_cast<unsigned int>(std::max(codecParameters.sample_rate, 0));

    // The profile values of different codecs overlap
    switch (codecParameters.codec_id)
    {
      case AV_CODEC_ID_DTS:
        // DTS:X and DTS:X IMAX are carried by DTS-HD Master Audio
        switch (codecParameters.profile)
        {
          case AV_PROFILE_DTS_HD_MA_X_IMAX:
            audio->isXLLXIMAX = true;
            audio->isXLL = true;
            break;
          case AV_PROFILE_DTS_HD_MA_X:
            audio->isXLLX = true;
            audio->isXLL = true;
            break;
          case AV_PROFILE_DTS_HD_MA:
            audio->isXLL = true;
            break;
          default:
            break;
        }
        break;
      case AV_CODEC_ID_EAC3:
        audio->isAtmos = codecParameters.profile == AV_PROFILE_EAC3_DDP_ATMOS;
        break;
      case AV_CODEC_ID_TRUEHD:
        audio->isAtmos = codecParameters.profile == AV_PROFILE_TRUEHD_ATMOS;
        break;
      default:
        break;
    }
    streamInfo = std::move(audio);
  }
  else
    streamInfo = std::make_shared<TSStreamInfo>();

  streamInfo->pid = pid;
  streamInfo->streamType = streamType;
  return streamInfo;
}

bool CM2TSParser::GetStreamsFromFile(const std::string& path,
                                     unsigned int clip,
                                     const std::string& clipExtension,
                                     StreamMap& streams)
{
  if (!ReadClip(GetClipFile(path, clip, clipExtension), ClipDetails::ANALYSED, streams))
    return false;

  // Deal with Dolby Vision enhancement streams
  if (const auto videoStreamsVector{GetVideoStreams(streams)};
      videoStreamsVector.size() == 2 && videoStreamsVector[1].get().dolbyVision)
  {
    // If two video streams and second one is DV, set DV flag for first video stream
    videoStreamsVector[0].get().dolbyVision = true;

    // Remove the second video stream
    auto it2{std::ranges::find_if(streams, [ptr = &videoStreamsVector[1].get()](const auto& pair)
                                  { return pair.second.get() == ptr; })};
    streams.erase(it2);
  }

  for (const TSVideoStreamInfo& videoStream : GetVideoStreams(streams))
  {
    CLog::LogFC(LOGDEBUG, LOGBLURAY,
                "Clip {} - video stream PID 0x{} type 0x{} ({}) - {}x{}, sample aspect ratio "
                "{:.4f} (display aspect ratio {:.4f}), {} bit, transfer {}, HDR10 {}, HDR10+ {}, "
                "Dolby Vision {}, enhancement layer {}, 3D {}",
                clip, fmt::format("{:04x}", videoStream.pid),
                fmt::format("{:02x}", static_cast<int>(videoStream.streamType)),
                GetStreamTypeName(videoStream.streamType), videoStream.width, videoStream.height,
                videoStream.sampleAspectRatio, GetDisplayAspectRatio(videoStream),
                videoStream.bitDepth, videoStream.transferCharacteristics, videoStream.hdr10,
                videoStream.hdr10Plus, videoStream.dolbyVision, videoStream.isEnhancementLayer,
                videoStream.is3d);

    // FFmpeg found no frame size for the stream, for want of a decodable access unit
    if (videoStream.width == 0)
      CLog::LogF(LOGDEBUG,
                 "Clip {} - no details determined for video stream PID 0x{} type 0x{} ({})", clip,
                 fmt::format("{:04x}", videoStream.pid),
                 fmt::format("{:02x}", static_cast<int>(videoStream.streamType)),
                 GetStreamTypeName(videoStream.streamType));
  }

  // Report the details determined for each audio stream
  for (const TSAudioStreamInfo& audioStream : GetAudioStreams(streams))
  {
    CLog::LogFC(LOGDEBUG, LOGBLURAY,
                "Clip {} - audio stream PID 0x{} type 0x{} ({}) - {} channels, {}Hz, XLL {}, "
                "XLL X {}, XLL X IMAX {}, Atmos {}",
                clip, fmt::format("{:04x}", audioStream.pid),
                fmt::format("{:02x}", static_cast<int>(audioStream.streamType)),
                GetStreamTypeName(audioStream.streamType), audioStream.channels,
                audioStream.sampleRate, audioStream.isXLL, audioStream.isXLLX,
                audioStream.isXLLXIMAX, audioStream.isAtmos);

    // FFmpeg found no channel count for the stream, for want of a decodable frame
    if (audioStream.channels == 0)
      CLog::LogF(LOGDEBUG,
                 "Clip {} - no channel count determined for audio stream PID 0x{} type 0x{} ({})",
                 clip, fmt::format("{:04x}", audioStream.pid),
                 fmt::format("{:02x}", static_cast<int>(audioStream.streamType)),
                 GetStreamTypeName(audioStream.streamType));
  }

  return true;
}

bool CM2TSParser::GetStreams(const CURL& url,
                             BlurayPlaylistInformation& playlistInformation,
                             StreamMap& streams)
{
  streams.clear();

  // Find longest M2TS in playlist
  const ClipInformation* playItemClip{GetLongestPlayItemClip(playlistInformation)};
  if (!playItemClip)
    return false;

  if (!GetStreamsFromFile(url.GetHostName(), playItemClip->clip, playItemClip->codec, streams))
    return false;

  if (!playlistInformation.extensionSubPlayItems.empty() &&
      !playlistInformation.extensionSubPlayItems.begin()->clips.empty())
  {
    // May be a 3D bluray, whose stereo M2TS holds the second view. Its program map is enough to
    // tell that, so nothing more of it is read.
    const ClipInformation& stereoClip{
        playlistInformation.extensionSubPlayItems.begin()->clips.front()};
    StreamMap extraStreams;
    if (!ReadClip(GetClipFile(url.GetHostName(), stereoClip.clip, stereoClip.codec),
                  ClipDetails::STREAM_LIST, extraStreams))
    {
      return false;
    }

    // FFmpeg takes the second view for H.264 (see GetStreamType)
    if (const auto extraVideoStreamsVector{GetVideoStreams(extraStreams)};
        extraVideoStreamsVector.size() == 1 &&
        (extraVideoStreamsVector.front().get().streamType == ENCODING_TYPE::VIDEO_H264_MVC ||
         extraVideoStreamsVector.front().get().streamType == ENCODING_TYPE::VIDEO_H264))
    {
      const auto videoStreamsVector{GetVideoStreams(streams)};
      if (!videoStreamsVector.empty())
        videoStreamsVector.front().get().is3d = true;
    }
  }

  return true;
}

std::vector<std::reference_wrapper<TSVideoStreamInfo>> CM2TSParser::GetVideoStreams(
    const StreamMap& streams)
{

  std::vector<std::reference_wrapper<TSVideoStreamInfo>> vec;
  for (const auto& streamInfo : streams | std::views::values)
  {
    if (streamInfo && IsVideoStream(streamInfo->streamType))
      if (auto* videoInfo{dynamic_cast<TSVideoStreamInfo*>(streamInfo.get())})
        vec.emplace_back(*videoInfo);
  }
  std::ranges::sort(vec, {}, &TSVideoStreamInfo::pid);
  return vec;
}

std::vector<std::reference_wrapper<TSAudioStreamInfo>> CM2TSParser::GetAudioStreams(
    const StreamMap& streams)
{

  std::vector<std::reference_wrapper<TSAudioStreamInfo>> vec;
  for (const auto& streamInfo : streams | std::views::values)
  {
    if (streamInfo && IsAudioStream(streamInfo->streamType))
      if (auto* audioInfo{dynamic_cast<TSAudioStreamInfo*>(streamInfo.get())})
        vec.emplace_back(*audioInfo);
  }
  std::ranges::sort(vec, {}, &TSAudioStreamInfo::pid);
  return vec;
}

std::vector<std::reference_wrapper<TSStreamInfo>> CM2TSParser::GetSubtitleStreams(
    const StreamMap& streams)
{

  std::vector<std::reference_wrapper<TSStreamInfo>> vec;
  for (const auto& streamInfo : streams | std::views::values)
  {
    if (streamInfo && IsSubtitleStream(streamInfo->streamType))
      if (auto* subtitleInfo{streamInfo.get()})
        vec.emplace_back(*subtitleInfo);
  }
  std::ranges::sort(vec, {}, &TSStreamInfo::pid);
  return vec;
}
} // namespace XFILE
