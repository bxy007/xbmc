/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AMLCodec.h"
#include "cores/VideoPlayer/BDStageTrace.h"

#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "ServiceBroker.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "utils/LogThrottle.h"
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include "platform/linux/SysfsPath.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <fstream>
#include <limits>
#include <tuple>
#include <unistd.h>
#include <queue>
#include <vector>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <linux/videodev2.h>
#include <sys/poll.h>
#include <chrono>
#include <thread>
#include "aom_integer.h"
#include "obu_util.h"

extern "C"
{
#include <libavutil/pixdesc.h>
}

namespace
{
std::mutex pollSyncMutex;
std::atomic<bool> pollDeviceClosing{false};
std::atomic<const CAMLCodec*> pollOwner{nullptr};

using Handoff = AML::VideoHandoff;
constexpr auto BLACKOUT = "/sys/class/video/blackout_policy";
constexpr auto DISABLE_VIDEO = "/sys/class/video/disable_video";
constexpr auto FREE_KEEP_BUFFER = "/sys/class/video/free_keep_buffer";
constexpr auto FIRST_FRAME = "/sys/module/amvideo/parameters/first_frame_toggled";
constexpr auto PVR_KEEP_STATE = "/sys/class/video/pvr_keep_state";
constexpr auto VIDEO_LAYER1_STATE = "/sys/class/video/video_layer1_state";

// Serializes the two presentation paths with provider reset/close and keeper cancellation.
// Never wait for the DV core or a renderer while holding this lock.
std::mutex videoPlaneMutex;
Handoff pvrHandoff;
std::atomic_uint64_t activePvrSwitch{0};
AML::VideoVisibility videoVisibility;
CAMLCodec* primaryProvider{nullptr};
uint64_t displayBlockedPvrSwitch{0};

struct PvrVideoOutput
{
  AmlHdmiTxWireState wire;
  AML::VideoGeometry geometry;
};

PvrVideoOutput heldOutput;

int ReadVideoControl(const char* path)
{
  int value = -1;
  return std::ifstream(path) >> value ? value : -1;
}

bool WriteVideoControl(const char* path, int value)
{
  std::ofstream file(path);
  file << value;
  file.close();
  if (file)
    return true;
  CLog::Log(LOGERROR, "Amlogic video: could not write {} to {}", value, path);
  return false;
}

bool WriteVideoVisibility(int disabled)
{
  return WriteVideoControl(DISABLE_VIDEO, disabled);
}

bool ShowMainVideo(bool show, bool force = false)
{
  return videoVisibility.Set(show, force, WriteVideoVisibility,
                             [] { return ReadVideoControl(VIDEO_LAYER1_STATE) == 1; });
}

bool PvrKeepStateMissing()
{
  return access(PVR_KEEP_STATE, F_OK) < 0 && errno == ENOENT;
}

std::optional<AML::PvrKeepState> ReadPvrKeepState()
{
  std::ifstream file(PVR_KEEP_STATE);
  std::string line;
  return std::getline(file, line) ? AML::ParsePvrKeepState(line) : std::nullopt;
}

bool KernelKeptPvrFrame()
{
  const auto state = ReadPvrKeepState();
  return state ? state->IsKept() : PvrKeepStateMissing();
}

bool PvrFrameToggled()
{
  const auto state = ReadPvrKeepState();
  return state ? state->HasToggled() : PvrKeepStateMissing() && ReadVideoControl(FIRST_FRAME) == 1;
}

void CloseResetHandle(int& handle, const struct stat& device)
{
  // libamcodec can leave closed descriptor numbers in codec_para_t, or leave a
  // newly opened port behind after a later init error. Close only a surviving port.
  const int fd = std::exchange(handle, -1);
  struct stat current;
  if (fd >= 0 && S_ISCHR(device.st_mode) && fstat(fd, &current) == 0 &&
      current.st_dev == device.st_dev && current.st_ino == device.st_ino)
    close(fd);
}

bool PrimaryVideoPath()
{
  std::string vd1, vd2;
  int primary, secondary;
  return (std::ifstream("/sys/class/video/path_select") >> vd1 >> primary >> vd2 >> secondary) &&
         vd1 == "vd1:" && vd2 == "vd2:" && (primary == -1 || primary == 0) &&
         secondary != 0;
}

bool ReadVideoGeometry(AML::VideoGeometry& geometry)
{
  std::array<int, 4> crop{};
  auto& axis = geometry.axis;
  geometry.screenMode = ReadVideoControl("/sys/class/video/screen_mode");
  return (geometry.screenMode == 1 || geometry.screenMode == 4) &&
         (std::ifstream("/sys/class/video/axis") >> axis[0] >> axis[1] >> axis[2] >> axis[3]) &&
         (std::ifstream("/sys/class/video/crop") >> crop[0] >> crop[1] >> crop[2] >> crop[3]) &&
         std::all_of(crop.begin(), crop.end(), [](int value) { return value == 0; });
}

bool NativeSdrWire(const AmlHdmiTxWireState& wire)
{
  return wire.valid && !wire.dvEnabled && wire.curVic > 0 && !wire.modeName.empty() &&
         !wire.colourSpace.empty() && !wire.colourDepth.empty() && wire.eotf == "SDR" &&
         wire.dvTransport <= 0 && wire.appliedDvTransport <= 0 && wire.hdrSdrPendingMs <= 0;
}

auto WireTiming(const AmlHdmiTxWireState& wire)
{
  return std::tie(wire.curVic, wire.modeName, wire.fracRatePolicy, wire.colourSpace,
                  wire.colourDepth, wire.physicalColourSpace, wire.physicalColourDepth,
                  wire.colourimetry, wire.edidGen, wire.capsGen);
}

bool MatchesHeldOutput()
{
  const auto wire = aml_read_hdmi_tx_wire_state(false);
  AML::VideoGeometry geometry;
  return NativeSdrWire(wire) && WireTiming(wire) == WireTiming(heldOutput.wire) &&
         PrimaryVideoPath() && ReadVideoGeometry(geometry) && heldOutput.geometry.Matches(geometry);
}

void ReleasePlayback(AML::PlaybackResources playback, bool deferOutputClose = false)
{
  if (playback.outputGeneration)
  {
    if (deferOutputClose)
      aml_dv_defer_close(playback.outputGeneration);
    else
      aml_dv_close(playback.outputGeneration);
  }
  if (playback.perfGovernorsActive)
    aml_restore_governors_after_playback();
}

// amstream frame-port ABI. The older libamcodec headers omit these commands.
constexpr unsigned int HDR_SESSION_COOKIE = 0x870;
constexpr unsigned int HDR_SESSION_EPOCH = 0x871;
constexpr unsigned int SET_HDR10PLUS_DATA = 0x302;
constexpr unsigned int SET_DYNAMIC_HDR_DATA = 0x303;
constexpr uint32_t DYNAMIC_HDR_MAGIC = 0x44484452;
constexpr uint32_t DYNAMIC_HDR_VERSION = 1;
constexpr size_t DYNAMIC_HDR_MAX_PAYLOAD = 512;

struct AmlDynamicHdrHeader
{
  uint32_t magic{DYNAMIC_HDR_MAGIC};
  uint32_t version{DYNAMIC_HDR_VERSION};
  uint32_t epoch{0};
  uint32_t expectedSize{0};
  uint8_t transfer{0};
  uint8_t mask{0};
  uint16_t hdr10plusSize{0};
  uint16_t vividSize{0};
  uint8_t presentationIndex{0};
  uint8_t reserved{0};
};

static_assert(sizeof(AmlDynamicHdrHeader) == 24);

struct AmlFrameHdrData
{
  const uint8_t* data;
  size_t size;
  uint32_t epoch;
  bool unambiguous{false};
  bool armed{false};
};

uint32_t ReadDecoderHdrProperty(int fd, unsigned int command)
{
  am_ioctl_parm parm{};
  parm.cmd = command;
  int result;
  do
    result = ioctl(fd, AMSTREAM_IOC_GET, &parm);
  while (result < 0 && errno == EINTR);
  return result == 0 ? parm.data_32 : 0;
}

int SetDecoderHdrData(int fd, unsigned int command, const void* data, size_t size)
{
  am_ioctl_parm_ptr parm{};
  parm.cmd = command;
  parm.pointer = const_cast<void*>(data);
  parm.len = static_cast<unsigned int>(size);
  int result;
  do
    result = ioctl(fd, AMSTREAM_IOC_SET_PTR, &parm);
  while (result < 0 && errno == EINTR);
  return result;
}

bool SubmitDynamicHdrData(int fd, const AmlFrameHdrData& data, int size)
{
  AmlDynamicHdrHeader header;
  header.epoch = data.epoch;
  if (!data.unambiguous || !data.data || !data.size ||
      data.size > DYNAMIC_HDR_MAX_PAYLOAD || size <= 0)
    return SetDecoderHdrData(fd, SET_DYNAMIC_HDR_DATA, &header, sizeof(header)) == 0;

  header.expectedSize = static_cast<uint32_t>(size);
  header.transfer = AVCOL_TRC_SMPTE2084;
  header.mask = 1U << 1; // VFRAME_DYN_HDR_HDR10P
  header.hdr10plusSize = static_cast<uint16_t>(data.size);
  std::array<uint8_t, sizeof(header) + DYNAMIC_HDR_MAX_PAYLOAD> bytes;
  memcpy(bytes.data(), &header, sizeof(header));
  memcpy(bytes.data() + sizeof(header), data.data, data.size);
  return SetDecoderHdrData(fd, SET_DYNAMIC_HDR_DATA, bytes.data(), sizeof(header) + data.size) == 0;
}

void CancelDynamicHdrData(int fd, uint32_t epoch)
{
  AmlDynamicHdrHeader header;
  header.epoch = epoch;
  SetDecoderHdrData(fd, SET_DYNAMIC_HDR_DATA, &header, sizeof(header));
}
}

CEvent g_aml_sync_event;

class PosixFile
{
public:
  PosixFile() :
    m_fd(-1)
  {
  }

  PosixFile(int fd) :
    m_fd(fd)
  {
  }

  ~PosixFile()
  {
    if (m_fd >= 0)
     close(m_fd);
  }

  bool Open(const std::string &pathName, int flags)
  {
    m_fd = open(pathName.c_str(), flags);
    return m_fd >= 0;
  }

  int GetDescriptor() const { return m_fd; }

  int IOControl(unsigned long request, void *param) const {
    return ioctl(m_fd, request, param);
  }

private:
  int m_fd;
};

namespace
{
struct CaptureSignal
{
  StreamHdrType hdr{StreamHdrType::HDR_TYPE_NONE};
  AVColorTransferCharacteristic transfer{AVCOL_TRC_UNSPECIFIED};
  bool nativeSdr{false};
  bool bt2020{false};
};

CaptureSignal ReadCaptureSignal(const PosixFile& video)
{
  v4l2_streamparm parameters{};
  parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (video.IOControl(VIDIOC_G_PARM, &parameters) < 0)
    return {};

  // Prefix of the Amlogic VIDIOC_G_PARM payload from video_dev/amlvideo.h.
  struct
  {
    uint32_t signalType;
    uint32_t masteringPresent;
    uint32_t mastering[10];
    uint32_t lightLevelPresent;
    uint32_t lightLevels[2];
    uint32_t hdr10PlusSize;
  } info;
  static_assert(sizeof(info) <= sizeof(parameters.parm.raw_data));
  std::memcpy(&info, parameters.parm.raw_data, sizeof(info));

  CaptureSignal signal;
  signal.transfer = static_cast<AVColorTransferCharacteristic>((info.signalType >> 8) & 0xff);
  if (info.signalType & (1u << 31))
    signal.hdr = StreamHdrType::HDR_TYPE_HDR_VIVID;
  else if (info.hdr10PlusSize)
    signal.hdr = StreamHdrType::HDR_TYPE_HDR10PLUS;
  else if (signal.transfer == AVCOL_TRC_ARIB_STD_B67)
    signal.hdr = StreamHdrType::HDR_TYPE_HLG;
  else if (signal.transfer == AVCOL_TRC_SMPTE2084 || info.masteringPresent || info.lightLevelPresent)
    signal.hdr = StreamHdrType::HDR_TYPE_HDR10;
  signal.nativeSdr = signal.hdr == StreamHdrType::HDR_TYPE_NONE;
  signal.bt2020 = ((info.signalType >> 16) & 0xff) == AVCOL_PRI_BT2020;
  return signal;
}
} // namespace

//-----------------------------------------------------------------------------------
//-----------------------------------------------------------------------------------
// AppContext - Application state
#define MODE_3D_DISABLE         0x00000000
#define MODE_3D_ENABLE          0x00000001
#define MODE_3D_FA              0x00000020
#define MODE_3D_LR              0x00000101
#define MODE_3D_LR_SWITCH       0x00000501
#define MODE_3D_BT              0x00000201
#define MODE_3D_BT_SWITCH       0x00000601
#define MODE_3D_TO_2D_L         0x00000200
#define MODE_3D_TO_2D_R         0x00000400
#define MODE_3D_TO_2D_T         0x00000202
#define MODE_3D_TO_2D_B         0x00000a02
#define MODE_3D_OUT_TB          0x00010000
#define MODE_3D_OUT_LR          0x00020000

#define PTS_FREQ        90000
#define UNIT_FREQ       96000
#define AV_SYNC_THRESH  PTS_FREQ*30

#define TRICKMODE_NONE  0x00
#define TRICKMODE_I     0x01
#define TRICKMODE_FFFB  0x02

static const uint64_t UINT64_0 = 0x8000000000000000ULL;

#define EXTERNAL_PTS    (1)
#define SYNC_OUTSIDE    (2)
#define KEYFRAME_PTS_ONLY 0x100
#define VC1_PARAM_INTERLACED  0x80000000U
#define VC1_PARAM_PROGRESSIVE 0x40000000U

// missing tags
#ifndef CODEC_TAG_VC_1
#define CODEC_TAG_VC_1  (0x312D4356)
#endif

#ifndef HAS_LIBAMCODEC_VP9
#define VFORMAT_VP9           VFORMAT_UNSUPPORT
#define VIDEO_DEC_FORMAT_VP9  VIDEO_DEC_FORMAT_MAX
#endif

#define CODEC_TAG_RV30  (0x30335652)
#define CODEC_TAG_RV40  (0x30345652)
#define CODEC_TAG_MJPEG (0x47504a4d)
#define CODEC_TAG_mjpeg (0x47504a4c)
#define CODEC_TAG_jpeg  (0x6765706a)
#define CODEC_TAG_mjpa  (0x61706a6d)

#define RW_WAIT_TIME    (5 * 1000) // 5ms

#define P_PRE           (0x02000000)
#define F_PRE           (0x03000000)
#define PLAYER_SUCCESS          (0)
#define PLAYER_FAILED           (-(P_PRE|0x01))
#define PLAYER_NOMEM            (-(P_PRE|0x02))
#define PLAYER_EMPTY_P          (-(P_PRE|0x03))

#define PLAYER_WR_FAILED        (-(P_PRE|0x21))
#define PLAYER_WR_EMPTYP        (-(P_PRE|0x22))
#define PLAYER_WR_FINISH        (P_PRE|0x1)

#define PLAYER_PTS_ERROR        (-(P_PRE|0x31))
#define PLAYER_UNSUPPORT        (-(P_PRE|0x35))
#define PLAYER_CHECK_CODEC_ERROR  (-(P_PRE|0x39))

#define HDR_BUF_SIZE 1024

typedef struct vframe_states
{
  int vf_pool_size;
  int buf_free_num;
  int buf_recycle_num;
  int buf_avail_num;
} vframe_states_t;

/*************************************************************************/
/*************************************************************************/
void dumpfile_open(am_private_t *para)
{
  if (para->dumpdemux)
  {
    static int amcodec_dumpid = 0;
    char dump_path[128] = {0};
    sprintf(dump_path, "/temp/dump_amcodec-%d.dat", amcodec_dumpid++);

    para->dumpfile = open(dump_path, O_CREAT | O_RDWR, 0666);
  }
}
void dumpfile_close(am_private_t *para)
{
  if (para->dumpdemux && para->dumpfile != -1)
    close(para->dumpfile), para->dumpfile = -1;
}
void dumpfile_write(am_private_t *para, void* buf, int bufsiz)
{
  if (!buf)
  {
    CLog::Log(LOGERROR, "dumpfile_write: wtf ? buf is null, bufsiz({:d})", bufsiz);
    return;
  }

  if (para->dumpdemux && para->dumpfile != -1)
    write(para->dumpfile, buf, bufsiz);
}

static vformat_t codecid_to_vformat(enum AVCodecID id)
{
  vformat_t format;
  switch (id)
  {
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      format = VFORMAT_MPEG12;
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
    case AV_CODEC_ID_FLV1:
      format = VFORMAT_MPEG4;
      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      format = VFORMAT_REAL;
      break;
    case AV_CODEC_ID_H264:
      format = VFORMAT_H264;
      break;
    case AV_CODEC_ID_MJPEG:
      format = VFORMAT_MJPEG;
      break;
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      format = VFORMAT_VC1;
      break;
    case AV_CODEC_ID_VP9:
      format = VFORMAT_VP9;
      break;
    case AV_CODEC_ID_AV1:
      format = VFORMAT_AV1;
      break;
    case AV_CODEC_ID_CAVS:
      format = VFORMAT_AVS;
      break;
    case AV_CODEC_ID_AVS2:
      format = VFORMAT_AVS2;
      break;
    case AV_CODEC_ID_HEVC:
      format = VFORMAT_HEVC;
      break;

    default:
      format = VFORMAT_UNSUPPORT;
      break;
  }

  CLog::Log(LOGDEBUG, "codecid_to_vformat, id({:d}) -> vformat({:d})", (int)id, format);
  return format;
}

static vdec_type_t codec_tag_to_vdec_type(unsigned int codec_tag)
{
  vdec_type_t dec_type;
  switch (codec_tag)
  {
    case CODEC_TAG_MJPEG:
    case CODEC_TAG_mjpeg:
    case CODEC_TAG_jpeg:
    case CODEC_TAG_mjpa:
      // mjpeg
      dec_type = VIDEO_DEC_FORMAT_MJPEG;
      break;
    case CODEC_TAG_XVID:
    case CODEC_TAG_xvid:
    case CODEC_TAG_XVIX:
      // xvid
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_COL1:
    case CODEC_TAG_DIV3:
    case CODEC_TAG_MP43:
      // divx3.11
      dec_type = VIDEO_DEC_FORMAT_MPEG4_3;
      break;
    case CODEC_TAG_DIV4:
    case CODEC_TAG_DIVX:
      // divx4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_4;
      break;
    case CODEC_TAG_DIV5:
    case CODEC_TAG_DX50:
    case CODEC_TAG_M4S2:
    case CODEC_TAG_FMP4:
      // divx5
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_DIV6:
      // divx6
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_MP4V:
    case CODEC_TAG_RMP4:
    case CODEC_TAG_MPG4:
    case CODEC_TAG_mp4v:
    case AV_CODEC_ID_MPEG4:
      // mp4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case AV_CODEC_ID_H263:
    case CODEC_TAG_H263:
    case CODEC_TAG_h263:
    case CODEC_TAG_s263:
    case CODEC_TAG_F263:
      // h263
      dec_type = VIDEO_DEC_FORMAT_H263;
      break;
    case CODEC_TAG_AVC1:
    case CODEC_TAG_avc1:
    case CODEC_TAG_H264:
    case CODEC_TAG_h264:
    case CODEC_TAG_AMVC:
    case CODEC_TAG_MVC1:
    case AV_CODEC_ID_H264:
      // h264
      dec_type = VIDEO_DEC_FORMAT_H264;
      break;
    case AV_CODEC_ID_RV30:
    case CODEC_TAG_RV30:
      // realmedia 3
      dec_type = VIDEO_DEC_FORMAT_REAL_8;
      break;
    case AV_CODEC_ID_RV40:
    case CODEC_TAG_RV40:
      // realmedia 4
      dec_type = VIDEO_DEC_FORMAT_REAL_9;
      break;
    case CODEC_TAG_WMV3:
      // wmv3
      dec_type = VIDEO_DEC_FORMAT_WMV3;
      break;
    case AV_CODEC_ID_VC1:
    case CODEC_TAG_VC_1:
    case CODEC_TAG_WVC1:
    case CODEC_TAG_WMVA:
      // vc1
      dec_type = VIDEO_DEC_FORMAT_WVC1;
      break;
    case AV_CODEC_ID_VP6F:
      // vp6
      dec_type = VIDEO_DEC_FORMAT_SW;
      break;
    case AV_CODEC_ID_VP9:
      dec_type = VIDEO_DEC_FORMAT_VP9;
      break;
    case AV_CODEC_ID_CAVS:
      // avs
      dec_type = VIDEO_DEC_FORMAT_AVS;
      break;
    case AV_CODEC_ID_AVS2:
      // avs2
      dec_type = VIDEO_DEC_FORMAT_AVS2;
      break;
    case AV_CODEC_ID_HEVC:
      // h265
      dec_type = VIDEO_DEC_FORMAT_HEVC;
      break;
    default:
      dec_type = VIDEO_DEC_FORMAT_UNKNOW;
      break;
  }

  CLog::Log(LOGDEBUG, "codec_tag_to_vdec_type, codec_tag({:d}) -> vdec_type({:d})", codec_tag, dec_type);
  return dec_type;
}

static std::atomic<int> g_writeHeaderFailRun{0};
static std::atomic<uint64_t> g_writeHeaderFailTotal{0};
static std::atomic<uint64_t> g_writeHeaderSuccessTotal{0};
static std::atomic<int> g_resetSinceOpen{0};

static bool g_planeGapDiag{false};
static bool g_planeGapArmed{false};
static std::chrono::steady_clock::time_point g_planeGapCloseTime{};
static std::chrono::steady_clock::time_point g_planeGapHideTime{};
static std::chrono::steady_clock::time_point g_planeGapShowTime{};
static std::chrono::steady_clock::time_point g_planeGapOpenTime{};
static int g_planeGapCloseBlackout{-1};

static bool PlaneGapDiagEnabled()
{
  return CServiceBroker::GetLogging().IsLogLevelLogged(LOGDEBUG) &&
         CServiceBroker::GetLogging().CanLogComponent(LOGVIDEO);
}

static int PlaneGapMs(const std::chrono::steady_clock::time_point& from,
                      const std::chrono::steady_clock::time_point& to)
{
  if (from.time_since_epoch().count() == 0 || to.time_since_epoch().count() == 0 || to < from)
    return -1;
  return static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}

static void am_packet_init(am_packet_t& pkt)
{
  memset(&pkt.avpkt, 0, sizeof(AVPacket));
  pkt.avpts      = 0;
  pkt.avdts      = 0;
  pkt.avduration = 0;
  pkt.isvalid    = 0;
  pkt.newflag    = 0;
  pkt.lastpts    = UINT64_0;
  pkt.data       = nullptr;
  pkt.buf        = nullptr;
  pkt.data_size  = 0;
  pkt.buf_size   = 0;
  pkt.hdr        = nullptr;
  pkt.codec      = nullptr;
}

void am_packet_release(am_packet_t& pkt)
{
  if (pkt.buf != nullptr)
    free(pkt.buf), pkt.buf= nullptr;
  pkt.buf_size = 0;
  if (pkt.hdr != nullptr)
  {
    if (pkt.hdr->data != nullptr)
      free(pkt.hdr->data), pkt.hdr->data = nullptr;
    pkt.hdr->size = 0;
    pkt.hdr->capacity = 0;
    free(pkt.hdr), pkt.hdr = nullptr;
  }
  av_buffer_unref(&pkt.avpkt.buf);
  pkt.codec = nullptr;
}

template<typename T>
static int EnsureBufferCapacity(T*& buffer, int& capacity, size_t size)
{
  if (size == 0)
    return PLAYER_SUCCESS;

  if (capacity >= static_cast<int>(size))
    return PLAYER_SUCCESS;

  size_t new_capacity = (capacity == 0) ? 64 : static_cast<size_t>(capacity) * 2;
  while (new_capacity < size) new_capacity *= 2;

  const size_t CACHE_LINE_SIZE = 64;
  new_capacity = (new_capacity + CACHE_LINE_SIZE - 1) & ~(CACHE_LINE_SIZE - 1);

  void* grownBuffer = realloc(buffer, new_capacity);
  if (!grownBuffer)
    return PLAYER_NOMEM;

  buffer = static_cast<T*>(grownBuffer);
  capacity = static_cast<int>(new_capacity);
  return PLAYER_SUCCESS;
}

static int EnsureHeaderStorage(hdr_buf_t& hdr, size_t size)
{
  return EnsureBufferCapacity(hdr.data, hdr.capacity, size);
}

static int EnsurePacketHeader(am_packet_t& pkt, size_t size)
{
  if (pkt.hdr == nullptr)
  {
    pkt.hdr = static_cast<hdr_buf_t*>(calloc(1, sizeof(hdr_buf_t)));
    if (!pkt.hdr)
      return PLAYER_NOMEM;
  }

  return EnsureHeaderStorage(*pkt.hdr, size);
}

static int EnsurePacketScratch(am_packet_t& pkt, size_t size)
{
  return EnsureBufferCapacity(pkt.buf, pkt.buf_size, size);
}

static int CopyDataToPacketScratch(am_packet_t& pkt,
                                   const unsigned char* source,
                                   size_t sourceSize,
                                   size_t totalSize,
                                   size_t destinationOffset = 0)
{
  const bool sourceIsScratch = (source == pkt.buf);

  const int ret = EnsurePacketScratch(pkt, totalSize);
  if (ret != PLAYER_SUCCESS)
    return ret;

  if (sourceSize > 0)
  {
    if (sourceIsScratch)
      memmove(pkt.buf + destinationOffset, pkt.buf, sourceSize);
    else
      memmove(pkt.buf + destinationOffset, source, sourceSize);
  }

  pkt.data = pkt.buf;
  pkt.data_size = static_cast<int>(totalSize);
  return PLAYER_SUCCESS;
}

int check_in_pts(am_private_t *para, am_packet_t& pkt)
{
  if ((para->stream_type == AM_STREAM_ES) &&
      (UINT64_0 != pkt.avpts) &&
      (para->m_dll->codec_checkin_pts_us64(pkt.codec, pkt.avpts) != 0))
  {
    CLog::Log(LOGERROR, "ERROR check in pts error!");
    return PLAYER_PTS_ERROR;
  }
  return PLAYER_SUCCESS;
}

static int write_header(am_private_t *para, am_packet_t& pkt)
{
    int write_bytes = 0, len = 0;

    if (pkt.hdr && pkt.hdr->size > 0) {
        if ((nullptr == pkt.codec) || (nullptr == pkt.hdr->data)) {
            CLog::Log(LOGDEBUG, "[write_header]codec null!");
            return PLAYER_EMPTY_P;
        }
        //some wvc1 es data not need to add header
        if (para->video_format == VFORMAT_VC1 && para->video_codec_type == VIDEO_DEC_FORMAT_WVC1) {
            if ((pkt.data) && (pkt.data_size >= 4)
              && (pkt.data[0] == 0) && (pkt.data[1] == 0)
              && (pkt.data[2] == 1) && (pkt.data[3] == 0xd || pkt.data[3] == 0xf)) {
                return PLAYER_SUCCESS;
            }
        }
        while (1) {
            write_bytes = para->m_dll->codec_write(pkt.codec, pkt.hdr->data + len, pkt.hdr->size - len);
            if (write_bytes < 0 || write_bytes > (pkt.hdr->size - len)) {
                if (-errno != AVERROR(EAGAIN)) {
                    logM(LOGDEBUG, "ERROR:write header failed! write_bytes({:d}), errno({:d}:{})",
                         write_bytes, errno, strerror(errno));
                    return PLAYER_WR_FAILED;
                } else {
                    continue;
                }
            } else {
                dumpfile_write(para, pkt.hdr->data, write_bytes);
                len += write_bytes;
                if (len == pkt.hdr->size) {
                    break;
                }
            }
        }
    }
    return PLAYER_SUCCESS;
}

static int write_av_packet(am_private_t* para, am_packet_t& pkt, AmlFrameHdrData* hdrData = nullptr)
{
    int write_bytes = 0, len = 0, ret;
    unsigned char *buf;
    int size;

    // do we need to check in pts or write the header ?
    if (pkt.newflag) {
        if (pkt.isvalid) {
            ret = check_in_pts(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                CLog::Log(LOGERROR, "check in pts failed");
                return PLAYER_WR_FAILED;
            }
        }
        if (write_header(para, pkt) == PLAYER_WR_FAILED) {
            const int run = g_writeHeaderFailRun.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t total = g_writeHeaderFailTotal.fetch_add(1, std::memory_order_relaxed) + 1;
            if (run == 1 || run == 10 || run == 100 || (run % 1000) == 0)
                logM(LOGDEBUG,
                     "AMLCodec: write_header FAIL run={} total={} isvalid={} avpts={} data_size={}",
                     run, total, pkt.isvalid, static_cast<long long>(pkt.avpts), pkt.data_size);
            CLog::Log(LOGERROR, "[{}]write header failed!", __FUNCTION__);
            return PLAYER_WR_FAILED;
        }
        const int prevRun = g_writeHeaderFailRun.exchange(0, std::memory_order_relaxed);
        const uint64_t totalOk = g_writeHeaderSuccessTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        if (prevRun > 0)
            logM(LOGDEBUG,
                 "AMLCodec: write_header RECOVERED after {} failed packets (totalOk={})",
                 prevRun, totalOk);
        if (pkt.hdr)
          pkt.hdr->size = 0;
        pkt.newflag = 0;

        if (hdrData && pkt.isvalid && pkt.data_size > 0)
        {
            if (hdrData->epoch)
            {
                if (!SubmitDynamicHdrData(pkt.codec->handle, *hdrData, pkt.data_size))
                    return PLAYER_WR_FAILED;
                hdrData->armed = hdrData->unambiguous && hdrData->data && hdrData->size &&
                                 hdrData->size <= DYNAMIC_HDR_MAX_PAYLOAD;
            }
            else if (hdrData->data && hdrData->size &&
                     SetDecoderHdrData(pkt.codec->handle, SET_HDR10PLUS_DATA,
                                       hdrData->data, hdrData->size) < 0)
            {
                LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                    "CAMLCodec: HDR10+ side data ioctl failed, size {}", hdrData->size);
            }
        }
    }

    buf = pkt.data;
    size = pkt.data_size;
    if (size == 0 && pkt.isvalid) {
        pkt.isvalid = 0;
        pkt.data_size = 0;
    }

    while (size > 0 && pkt.isvalid) {
        write_bytes = para->m_dll->codec_write(pkt.codec, buf, size);
        if (write_bytes <= 0 || write_bytes > size) {
            if (write_bytes < 0 && errno == EAGAIN) {
                // adjust for any data we already wrote into codec.
                // we sleep a bit then exit as we will get called again
                // with the same pkt because pkt.isvalid has not been cleared.
                pkt.data += len;
                pkt.data_size -= len;
                usleep(RW_WAIT_TIME);
                LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                    "Codec buffer full, try after {:d} ms, len({:d})", RW_WAIT_TIME / 1000, len);
                return PLAYER_SUCCESS;
            }
            CLog::Log(LOGERROR, "write codec data failed, write_bytes({:d}), errno({:d}), size({:d})", write_bytes, errno, size);
            return PLAYER_WR_FAILED;
        } else {
            dumpfile_write(para, buf, write_bytes);
            // keep track of what we write into codec from this pkt
            // in case we get hit with EAGAIN.
            len += write_bytes;
            if (len == pkt.data_size) {
                if (hdrData)
                    hdrData->armed = false;
                pkt.isvalid = 0;
                pkt.data_size = 0;
                break;
            } else if (len < pkt.data_size) {
                buf += write_bytes;
                size -= write_bytes;
            } else {
                // writing more that we should is a failure.
                return PLAYER_WR_FAILED;
            }
        }
    }

    return PLAYER_SUCCESS;
}

/*************************************************************************/
static int m4s2_dx50_mp4v_add_header(am_private_t *para, unsigned char *buf, int size, am_packet_t& pkt)
{
  hdr_buf_t *hdr = &para->hdr_buf;

  if (EnsureHeaderStorage(*hdr, size) != PLAYER_SUCCESS) {
      logM(LOGDEBUG, "NOMEM!");
      return PLAYER_FAILED;
  }

  hdr->size = size;
  memcpy(hdr->data, buf, size);
  return PLAYER_SUCCESS;
}

static int m4s2_dx50_mp4v_write_header(am_private_t *para, am_packet_t& pkt)
{
    CLog::Log(LOGDEBUG, "m4s2_dx50_mp4v_write_header");
    return m4s2_dx50_mp4v_add_header(para, para->extradata.GetData(), para->extradata.GetSize(), pkt);
}

static int mjpeg_data_prefeeding(am_packet_t& pkt)
{
    const unsigned char mjpeg_addon_data[] = {
        0xff, 0xd8, 0xff, 0xc4, 0x01, 0xa2, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02,
        0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x01, 0x00, 0x03, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x10,
        0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00,
        0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31,
        0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1,
        0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
        0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
        0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
        0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
        0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95,
        0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
        0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
        0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
        0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
        0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0x11, 0x00, 0x02, 0x01,
        0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77,
        0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
        0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1,
        0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24,
        0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a,
        0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
        0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82,
        0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
        0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
        0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
        0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9,
        0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4,
        0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa
    };

    if (EnsurePacketHeader(pkt, sizeof(mjpeg_addon_data)) != PLAYER_SUCCESS) {
        logM(LOGDEBUG, "Not enough memory!");
        return PLAYER_FAILED;
    }

    memcpy(pkt.hdr->data, &mjpeg_addon_data, sizeof(mjpeg_addon_data));
    pkt.hdr->size = sizeof(mjpeg_addon_data);

    return PLAYER_SUCCESS;
}

static int mjpeg_write_header(am_private_t *para, am_packet_t& pkt)
{
    mjpeg_data_prefeeding(pkt);
    pkt.codec = &para->vcodec;
    pkt.newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int divx3_data_prefeeding(am_packet_t& pkt, unsigned w, unsigned h)
{
    unsigned i = (w << 12) | (h & 0xfff);
    unsigned char divx311_add[10] = {
        0x00, 0x00, 0x00, 0x01,
        0x20, 0x00, 0x00, 0x00,
        0x00, 0x00
    };
    divx311_add[5] = (i >> 16) & 0xff;
    divx311_add[6] = (i >> 8) & 0xff;
    divx311_add[7] = i & 0xff;

    if (EnsurePacketHeader(pkt, sizeof(divx311_add)) != PLAYER_SUCCESS) {
        logM(LOGDEBUG, "Not enough memory!");
        return PLAYER_FAILED;
    }

    memcpy(pkt.hdr->data, divx311_add, sizeof(divx311_add));
    pkt.hdr->size = sizeof(divx311_add);

    return PLAYER_SUCCESS;
}

static int divx3_write_header(am_private_t *para, am_packet_t& pkt)
{
    CLog::Log(LOGDEBUG, "divx3_write_header");
    divx3_data_prefeeding(pkt, para->video_width, para->video_height);
    pkt.codec = &para->vcodec;
    pkt.newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int h264_add_header(unsigned char *buf, int size, am_packet_t& pkt)
{
    if (EnsurePacketHeader(pkt, size) != PLAYER_SUCCESS)
        return PLAYER_NOMEM;

    memcpy(pkt.hdr->data, buf, size);
    pkt.hdr->size = size;
    return PLAYER_SUCCESS;
}

static int h264_write_header(am_private_t *para, am_packet_t& pkt)
{
    int ret = h264_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    if (ret == PLAYER_SUCCESS) {
        pkt.codec = &para->vcodec;

        pkt.newflag = 1;
        ret = write_av_packet(para, pkt);
    }
    return ret;
}

static int hevc_add_header(unsigned char *buf, int size, am_packet_t& pkt)
{
    if (EnsurePacketHeader(pkt, size) != PLAYER_SUCCESS)
        return PLAYER_NOMEM;

    memcpy(pkt.hdr->data, buf, size);
    pkt.hdr->size = size;
    return PLAYER_SUCCESS;
}

static int hevc_write_header(am_private_t *para, am_packet_t& pkt)
{
    int ret = -1;

    if (para->extradata) {
      ret = hevc_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    }
    if (ret == PLAYER_SUCCESS) {
      pkt.codec = &para->vcodec;
      pkt.newflag = 1;
      ret = write_av_packet(para, pkt);
    }
    return ret;
}

int mpeg12_add_frame_dec_info(am_private_t *para)
{
  am_packet_t& pkt = para->am_pkt;
  const int originalSize = pkt.data_size;
  const int ret = CopyDataToPacketScratch(pkt, pkt.data, originalSize, originalSize + 4);
  if (ret != PLAYER_SUCCESS)
  {
    logM(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
    return ret;
  }

  uint8_t *fdata = pkt.data + pkt.data_size - 4;
  fdata[0] = 0x00;
  fdata[1] = 0x00;
  fdata[2] = 0x01;
  fdata[3] = 0x00;

  return PLAYER_SUCCESS;
}

char obu_type_name[16][32] = {
  "UNKNOWN",
  "OBU_SEQUENCE_HEADER",
  "OBU_TEMPORAL_DELIMITER",
  "OBU_FRAME_HEADER",
  "OBU_TILE_GROUP",
  "OBU_METADATA",
  "OBU_FRAME",
  "OBU_REDUNDANT_FRAME_HEADER",
  "OBU_TILE_LIST",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "UNKNOWN",
  "OBU_PADDING"
};

char meta_type_name[6][32] = {
  "OBU_METADATA_TYPE_RESERVED_0",
  "OBU_METADATA_TYPE_HDR_CLL",
  "OBU_METADATA_TYPE_HDR_MDCV",
  "OBU_METADATA_TYPE_SCALABILITY",
  "OBU_METADATA_TYPE_ITUT_T35",
  "OBU_METADATA_TYPE_TIMECODE"
};

typedef struct DataBuffer {
    const uint8_t *data;
    size_t size;
} DataBuffer;

int av1_parser_frame(
    int is_annexb,
    uint8_t *data,
    const uint8_t *data_end,
    uint8_t *dst_data,
    uint32_t *frame_len,
    uint8_t *meta_buf,
    uint32_t *meta_len)
{
    int frame_decoding_finished = 0;
    uint32_t obu_size = 0;
    ObuHeader obu_header;
    memset(&obu_header, 0, sizeof(obu_header));
    int seen_frame_header = 0;
    uint8_t header[20] = {
        0x00, 0x00, 0x01, 0x54,
        0xFF, 0xFF, 0xFE, 0xAB,
        0x00, 0x00, 0x00, 0x01,
        0x41, 0x4D, 0x4C, 0x56,
        0xD0, 0x82, 0x80, 0x00
    };
    uint8_t *p = nullptr;
    uint32_t rpu_size = 0;

    // decode frame as a series of OBUs
    while (!frame_decoding_finished) {
        //      struct read_bit_buffer rb;
        size_t payload_size = 0;
        size_t header_size = 0;
        size_t bytes_read = 0;
        size_t bytes_written = 0;
        const size_t bytes_available = data_end - data;
        unsigned int i;
        OBU_METADATA_TYPE meta_type;
        uint64_t type;

        if ((bytes_available == 0) && !seen_frame_header) break;

        int status = aom_read_obu_header_and_size(data, bytes_available, is_annexb,
                                                  &obu_header, &payload_size, &bytes_read);

        if (status != 0) return -1;

        // Note: aom_read_obu_header_and_size() takes care of checking that this
        // doesn't cause 'data' to advance past 'data_end'.

        if ((size_t)(data_end - data - bytes_read) < payload_size)
            return -1;

        CLog::Log(LOGDEBUG, "\tobu {} len {:d}+{:d}", obu_type_name[obu_header.type], bytes_read, payload_size);

        obu_size = bytes_read + payload_size + 4;

        if (!is_annexb) {
            obu_size = bytes_read + payload_size + 4;
            header_size = 20;
            aom_uleb_encode_fixed_size(obu_size, 4, 4, header + 16, &bytes_written);
        }
        else {
            obu_size = bytes_read + payload_size;
            header_size = 16;
        }
        header[0] = ((obu_size + 4) >> 24) & 0xff;
        header[1] = ((obu_size + 4) >> 16) & 0xff;
        header[2] = ((obu_size + 4) >> 8) & 0xff;
        header[3] = ((obu_size + 4) >> 0) & 0xff;
        header[4] = header[0] ^ 0xff;
        header[5] = header[1] ^ 0xff;
        header[6] = header[2] ^ 0xff;
        header[7] = header[3] ^ 0xff;
        memcpy(dst_data, header, header_size);
        dst_data += header_size;
        memcpy(dst_data, data, bytes_read + payload_size);
        dst_data += bytes_read + payload_size;

        data += bytes_read;
        *frame_len += 20 + bytes_read + payload_size;

        switch (obu_header.type)
        {
        case OBU_TEMPORAL_DELIMITER:
            seen_frame_header = 0;
            break;

        case OBU_SEQUENCE_HEADER:
            // The sequence header should not change in the middle of a frame.
            if (seen_frame_header) {
                return -1;
            }
            break;

        case OBU_FRAME_HEADER:
            if (data_end == data + payload_size) {
                frame_decoding_finished = 1;
            }
            else {
                seen_frame_header = 1;
            }
            break;

        case OBU_REDUNDANT_FRAME_HEADER:
        case OBU_FRAME:
            if (obu_header.type == OBU_REDUNDANT_FRAME_HEADER) {
                if (!seen_frame_header) {
                    return -1;
                }
            }
            else {
                // OBU_FRAME_HEADER or OBU_FRAME.
                if (seen_frame_header) {
                    return -1;
                }
            }
            if (obu_header.type == OBU_FRAME) {
                if (data_end == data + payload_size) {
                    frame_decoding_finished = 1;
                    seen_frame_header = 0;
                }
            }
            break;

        case OBU_TILE_GROUP:
            if (!seen_frame_header) {
                return -1;
            }
            if (data + payload_size == data_end)
                frame_decoding_finished = 1;
            if (frame_decoding_finished)
                seen_frame_header = 0;
            break;

        case OBU_METADATA:
            aom_uleb_decode(data, 8, &type, &bytes_read);

            if (type < 6)
                meta_type = static_cast<OBU_METADATA_TYPE>(type);
            else
                meta_type = OBU_METADATA_TYPE_AOM_RESERVED_0;

            p = data + bytes_read;
            CLog::Log(LOGDEBUG, "\tmeta type {} {:d}+{:d}", meta_type_name[type], bytes_read, payload_size - bytes_read);

            if (meta_type == OBU_METADATA_TYPE_ITUT_T35 && meta_buf != nullptr) {
                if ((p[0] == 0xb5) /* country code */
                    && ((p[1] == 0x00) && (p[2] == 0x3b)) /* terminal_provider_code */
                    && ((p[3] == 0x00) && (p[4] == 0x00) && (p[5] == 0x08) && (p[6] == 0x00))) { /* terminal_provider_oriented_code */
                    CLog::Log(LOGDEBUG, "\t\tdolbyvison rpu");
                    meta_buf[0] = meta_buf[1] = meta_buf[2] = 0;
                    meta_buf[3] = 0x01;
                    meta_buf[4] = 0x19;

                    if (p[11] & 0x10) {
                        rpu_size = 0x100;
                        rpu_size |= (p[11] & 0x0f) << 4;
                        rpu_size |= (p[12] >> 4) & 0x0f;
                        if (p[12] & 0x08) {
                            CLog::Log(LOGDEBUG, "\tmeta rpu in obu exceed 512 bytes");
                            break;
                        }
                        for (i = 0; i < rpu_size; i++) {
                            meta_buf[5 + i] = (p[12 + i] & 0x07) << 5;
                            meta_buf[5 + i] |= (p[13 + i] >> 3) & 0x1f;
                        }
                        rpu_size += 5;
                    }
                    else {
                        rpu_size = (p[10] & 0x1f) << 3;
                        rpu_size |= (p[11] >> 5) & 0x07;
                        for (i = 0; i < rpu_size; i++) {
                            meta_buf[5 + i] = (p[11 + i] & 0x0f) << 4;
                            meta_buf[5 + i] |= (p[12 + i] >> 4) & 0x0f;
                        }
                        rpu_size += 5;
                    }
                    *meta_len = rpu_size;
                }
            }
            else if (meta_type == OBU_METADATA_TYPE_HDR_CLL) {
                CLog::Log(LOGDEBUG, "\t\thdr10 cll:");
                CLog::Log(LOGDEBUG, "\t\tmax_cll = {:x}", (p[0] << 8) | p[1]);
                CLog::Log(LOGDEBUG, "\t\tmax_fall = {:x}", (p[2] << 8) | p[3]);
            }
            else if (meta_type == OBU_METADATA_TYPE_HDR_MDCV) {
                CLog::Log(LOGDEBUG, "\t\thdr10 primaries[r,g,b] =");
                for (i = 0; i < 3; i++) {
                    CLog::Log(LOGDEBUG, "\t\t {:x}, {:x}",
                        (p[i * 4] << 8) | p[i * 4 + 1],
                        (p[i * 4 + 2] << 8) | p[i * 4 + 3]);
                }
                CLog::Log(LOGDEBUG, "\t\twhite point = {:x}, {:x}", (p[12] << 8) | p[13], (p[14] << 8) | p[15]);
                CLog::Log(LOGDEBUG, "\t\tmaxl = {:x}", (p[16] << 24) | (p[17] << 16) | (p[18] << 8) | p[19]);
                CLog::Log(LOGDEBUG, "\t\tminl = {:x}", (p[20] << 24) | (p[21] << 16) | (p[22] << 8) | p[23]);
            }
                break;
        case OBU_TILE_LIST:
            break;
        case OBU_PADDING:
            break;
        default:
            // Skip unrecognized OBUs
            break;
        }

        data += payload_size;
    }

    return 0;
}

int av1_add_frame_dec_info(am_private_t *para)
{
  am_packet_t& pkt = para->am_pkt;

  const int originalSize = pkt.data_size;
  const int requiredSize = originalSize + 4096;
  const bool sourceIsScratch = (pkt.data == pkt.buf);

  const uint8_t* sourceData = pkt.data;
  if (sourceIsScratch)
  {
    para->av1_source_copy.assign(pkt.data, pkt.data + originalSize);
    sourceData = para->av1_source_copy.data();
  }

  int ret = EnsurePacketScratch(pkt, requiredSize);
  if (ret != PLAYER_SUCCESS)
  {
    logM(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
    return ret;
  }

  unsigned int dst_frame_size = 0;
  memset(pkt.buf, 0, requiredSize);
  av1_parser_frame(0,
                   const_cast<uint8_t*>(sourceData),
                   sourceData + originalSize,
                   pkt.buf,
                   &dst_frame_size,
                   nullptr,
                   nullptr);

  if (dst_frame_size - originalSize > 0)
  {
    pkt.data = pkt.buf;
    pkt.data_size = dst_frame_size;
  }

  return PLAYER_SUCCESS;
}

static bool VP9PacketHasOnePresentation(const uint8_t* data, const int* sizes, int count)
{
  int visible = 0;
  for (int i = 0; i < count; ++i)
  {
    const uint8_t header = *data;
    if ((header >> 6) != 2)
      return false;

    // Profile 3 has one additional reserved bit before show_existing_frame.
    const bool profile3 = (header & 0x30) == 0x30;
    const unsigned int showExistingBit = profile3 ? 2 : 3;
    const unsigned int showFrameBit = profile3 ? 0 : 1;
    if (header & ((1U << showExistingBit) | (1U << showFrameBit)))
      ++visible;
    data += sizes[i];
  }
  return visible == 1;
}

int vp9_update_frame_header(am_packet_t& pkt, bool* singlePresentation)
{
  int dsize = pkt.data_size;
  unsigned char *buf = pkt.data;
  unsigned char marker;
  int frame_number;
  int cur_frame, cur_mag, mag, index_sz, offset[9], size[8], tframesize[9];
  int mag_ptr;
  int ret;
  unsigned char *old_header = nullptr;
  int total_datasize = 0;

  if (buf == nullptr || dsize <= 0 || dsize > std::numeric_limits<int>::max() - 8 * 16)
    return PLAYER_SUCCESS; /*something error. skip add header*/

  marker = buf[dsize - 1];

  if ((marker & 0xe0) == 0xc0)
  {
    frame_number = (marker & 0x7) + 1;
    mag = ((marker >> 3) & 0x3) + 1;
    index_sz = 2 + mag * frame_number;
    CLog::Log(LOGDEBUG, " frame_number : {:d}, mag : {:d}; index_sz : {:d}", frame_number, mag, index_sz);
    offset[0] = 0;
    mag_ptr = dsize - index_sz;
    if (mag_ptr <= 0 || buf[mag_ptr] != marker)
    {
      CLog::Log(LOGDEBUG, "VP9 packet has an invalid superframe index");
      return PLAYER_SUCCESS;
    }

    mag_ptr++;

    for (cur_frame = 0; cur_frame < frame_number; cur_frame++)
    {
      uint32_t frameSize = 0;

      for (cur_mag = 0; cur_mag < mag; cur_mag++)
      {
        frameSize |= static_cast<uint32_t>(buf[mag_ptr]) << (cur_mag * 8);
        mag_ptr++;
      }
      if (frameSize == 0 || frameSize > static_cast<uint32_t>(dsize - index_sz - total_datasize))
        return PLAYER_SUCCESS;
      size[cur_frame] = static_cast<int>(frameSize);

      offset[cur_frame+1] = offset[cur_frame] + size[cur_frame];

      if (cur_frame == 0)
        tframesize[cur_frame] = size[cur_frame];
      else
        tframesize[cur_frame] = tframesize[cur_frame - 1] + size[cur_frame];

      total_datasize += size[cur_frame];
    }
    if (total_datasize != dsize - index_sz)
      return PLAYER_SUCCESS;
  }
  else
  {
    frame_number = 1;
    offset[0] = 0;
    size[0] = dsize; // or size[0] = bytes_in_buffer - 1; both OK
    total_datasize += dsize;
    tframesize[0] = dsize;
  }

  if (total_datasize > dsize)
  {
    CLog::Log(LOGDEBUG, "DATA overflow : 0x{:X} --> 0x{:X}", total_datasize, dsize);
    return PLAYER_SUCCESS;
  }

  if (singlePresentation)
    *singlePresentation = VP9PacketHasOnePresentation(buf, size, frame_number);

  if (frame_number >= 1)
  {
    /*
    if only one frame ,can used headers.
    */
    int need_more = total_datasize + frame_number * 16 - dsize;

    ret = CopyDataToPacketScratch(pkt, pkt.data, dsize, dsize + need_more);
    if (ret != PLAYER_SUCCESS)
    {
      logM(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
      return ret;
    }
  }

  for (cur_frame = frame_number - 1; cur_frame >= 0; cur_frame--)
  {
    int framesize = size[cur_frame];
    int oldframeoff = tframesize[cur_frame] - framesize;
    int outheaderoff = oldframeoff + cur_frame * 16;
    uint8_t *fdata = pkt.data + outheaderoff;
    uint8_t *old_framedata = pkt.data + oldframeoff;
    memmove(fdata + 16, old_framedata, framesize);
    framesize += 4;/*add 4. for shift.....*/

    /*add amlogic frame headers.*/
    fdata[0] = (framesize >> 24) & 0xff;
    fdata[1] = (framesize >> 16) & 0xff;
    fdata[2] = (framesize >> 8) & 0xff;
    fdata[3] = (framesize >> 0) & 0xff;
    fdata[4] = ((framesize >> 24) & 0xff) ^0xff;
    fdata[5] = ((framesize >> 16) & 0xff) ^0xff;
    fdata[6] = ((framesize >> 8) & 0xff) ^0xff;
    fdata[7] = ((framesize >> 0) & 0xff) ^0xff;
    fdata[8] = 0;
    fdata[9] = 0;
    fdata[10] = 0;
    fdata[11] = 1;
    fdata[12] = 'A';
    fdata[13] = 'M';
    fdata[14] = 'L';
    fdata[15] = 'V';
    framesize -= 4;/*del 4 to real framesize for check.....*/

    if (!old_header)
    {
      // nothing
    }
    else if (old_header > fdata + 16 + framesize)
    {
      CLog::Log(LOGDEBUG, "data has gaps,set to 0");
      memset(fdata + 16 + framesize, 0, (old_header - fdata + 16 + framesize));
    }
    else if (old_header < fdata + 16 + framesize)
      CLog::Log(LOGDEBUG, "ERROR!!! data over writed!!!! over write {:d}", fdata + 16 + framesize - old_header);

    old_header = fdata;
  }

  return PLAYER_SUCCESS;
}

static int wmv3_write_header(am_private_t *para, am_packet_t& pkt)
{
    logNoFormatM(LOGDEBUG);

    if (EnsurePacketHeader(pkt, para->extradata.GetSize() + 26) != PLAYER_SUCCESS)
      return PLAYER_NOMEM;

    unsigned i, check_sum = 0;
    unsigned data_len = para->extradata.GetSize() + 4;

    pkt.hdr->data[0] = 0;
    pkt.hdr->data[1] = 0;
    pkt.hdr->data[2] = 1;
    pkt.hdr->data[3] = 0x10;

    pkt.hdr->data[4] = 0;
    pkt.hdr->data[5] = (data_len >> 16) & 0xff;
    pkt.hdr->data[6] = 0x88;
    pkt.hdr->data[7] = (data_len >> 8) & 0xff;
    pkt.hdr->data[8] = data_len & 0xff;
    pkt.hdr->data[9] = 0x88;

    pkt.hdr->data[10] = 0xff;
    pkt.hdr->data[11] = 0xff;
    pkt.hdr->data[12] = 0x88;
    pkt.hdr->data[13] = 0xff;
    pkt.hdr->data[14] = 0xff;
    pkt.hdr->data[15] = 0x88;

    for (i = 4 ; i < 16 ; i++) {
        check_sum += pkt.hdr->data[i];
    }

    pkt.hdr->data[16] = (check_sum >> 8) & 0xff;
    pkt.hdr->data[17] =  check_sum & 0xff;
    pkt.hdr->data[18] = 0x88;
    pkt.hdr->data[19] = (check_sum >> 8) & 0xff;
    pkt.hdr->data[20] =  check_sum & 0xff;
    pkt.hdr->data[21] = 0x88;

    pkt.hdr->data[22] = (para->video_width >> 8) & 0xff;
    pkt.hdr->data[23] =  para->video_width & 0xff;
    pkt.hdr->data[24] = (para->video_height >> 8) & 0xff;
    pkt.hdr->data[25] =  para->video_height & 0xff;

    memcpy(pkt.hdr->data + 26, para->extradata.GetData(), para->extradata.GetSize());
    pkt.hdr->size = para->extradata.GetSize() + 26;
    pkt.codec = &para->vcodec;
    pkt.newflag = 1;
    return write_av_packet(para, pkt);
}

static int wvc1_write_header(am_private_t *para, am_packet_t& pkt)
{
    logNoFormatM(LOGDEBUG);

    if (para->extradata.GetSize() <= 1)
      return PLAYER_FAILED;

    if (EnsurePacketHeader(pkt, para->extradata.GetSize() - 1) != PLAYER_SUCCESS)
      return PLAYER_NOMEM;

    memcpy(pkt.hdr->data, para->extradata.GetData() + 1, para->extradata.GetSize() - 1);
    pkt.hdr->size = para->extradata.GetSize() - 1;
    pkt.codec = &para->vcodec;
    pkt.newflag = 1;
    return write_av_packet(para, pkt);
}

static int mpeg_add_header(am_private_t *para, am_packet_t& pkt)
{
    logNoFormatM(LOGDEBUG);
#define STUFF_BYTES_LENGTH     (256)
    int size;
    unsigned char packet_wrapper[] = {
        0x00, 0x00, 0x01, 0xe0,
        0x00, 0x00,                   // pes packet length
        0x81, 0xc0, 0x0d,
        0x20, 0x00, 0x00, 0x00, 0x00, // PTS
        0x1f, 0xff, 0xff, 0xff, 0xff, // DTS
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };

    if (EnsurePacketHeader(pkt, para->extradata.GetSize() + sizeof(packet_wrapper) + STUFF_BYTES_LENGTH) != PLAYER_SUCCESS)
      return PLAYER_NOMEM;

    size = para->extradata.GetSize() + sizeof(packet_wrapper);
    packet_wrapper[4] = size >> 8 ;
    packet_wrapper[5] = size & 0xff ;
    memcpy(pkt.hdr->data, packet_wrapper, sizeof(packet_wrapper));
    size = sizeof(packet_wrapper);
    memcpy(pkt.hdr->data + size, para->extradata.GetData(), para->extradata.GetSize());
    size += para->extradata.GetSize();
    memset(pkt.hdr->data + size, 0xff, STUFF_BYTES_LENGTH);
    size += STUFF_BYTES_LENGTH;
    pkt.hdr->size = size;
    pkt.codec = &para->vcodec;
    pkt.newflag = 1;
    return write_av_packet(para, pkt);
}

int pre_header_feeding(am_private_t *para, am_packet_t& pkt)
{
    int ret;
    if (para->video_format == VFORMAT_AVS2 || para->video_format == VFORMAT_AVS)
      return PLAYER_SUCCESS; // Sequence headers are submitted with the first picture.
    if (para->stream_type == AM_STREAM_ES) {
        if (para->video_format == VFORMAT_H264 ||
            para->video_format == VFORMAT_H264_4K2K ||
            para->video_format == VFORMAT_H264MVC) {
            ret = h264_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((VFORMAT_MPEG4 == para->video_format) && (VIDEO_DEC_FORMAT_MPEG4_3 == para->video_codec_type)) {
            ret = divx3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_M4S2 == para->video_codec_tag)
                || (CODEC_TAG_DX50 == para->video_codec_tag)
                || (CODEC_TAG_mp4v == para->video_codec_tag)) {
            ret = m4s2_dx50_mp4v_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (CODEC_TAG_WMV3 == para->video_codec_tag) {
            CLog::Log(LOGDEBUG, "CODEC_TAG_WMV3 == para->video_codec_tag");
            ret = wmv3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_WVC1 == para->video_codec_tag)
                || (CODEC_TAG_VC_1 == para->video_codec_tag)
                || (CODEC_TAG_WMVA == para->video_codec_tag)) {
            if (para->extradata.GetSize() > 4 && !para->extradata.GetData()[0] && !para->extradata.GetData()[1] &&
                para->extradata.GetData()[2] == 0x01 && para->extradata.GetData()[3] == 0x0f && ((para->extradata.GetData()[4] & 0x03) == 0x03))
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag, using wmv3_write_header");
                ret = wmv3_write_header(para, pkt);
            }
            else
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag");
                ret = wvc1_write_header(para, pkt);
            }
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (VFORMAT_MJPEG == para->video_format) {
            ret = mjpeg_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (VFORMAT_HEVC == para->video_format) {
            ret = hevc_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }
    }
    else if (para->stream_type == AM_STREAM_PS) {
        if (( AV_CODEC_ID_MPEG1VIDEO == para->video_codec_id)
          || (AV_CODEC_ID_MPEG2VIDEO == para->video_codec_id)) {
            ret = mpeg_add_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }
    }
    return PLAYER_SUCCESS;
}

int divx3_prefix(am_packet_t& pkt)
{
#define DIVX311_CHUNK_HEAD_SIZE 13
    const unsigned char divx311_chunk_prefix[DIVX311_CHUNK_HEAD_SIZE] = {
        0x00, 0x00, 0x00, 0x01, 0xb6, 'D', 'I', 'V', 'X', '3', '.', '1', '1'
    };
  if (EnsurePacketHeader(pkt, DIVX311_CHUNK_HEAD_SIZE + 4) != PLAYER_SUCCESS) {
        logM(LOGDEBUG, "[data] NOMEM!");
        return PLAYER_FAILED;
    }

    memcpy(pkt.hdr->data, divx311_chunk_prefix, DIVX311_CHUNK_HEAD_SIZE);

    pkt.hdr->data[DIVX311_CHUNK_HEAD_SIZE + 0] = (pkt.data_size >> 24) & 0xff;
    pkt.hdr->data[DIVX311_CHUNK_HEAD_SIZE + 1] = (pkt.data_size >> 16) & 0xff;
    pkt.hdr->data[DIVX311_CHUNK_HEAD_SIZE + 2] = (pkt.data_size >>  8) & 0xff;
    pkt.hdr->data[DIVX311_CHUNK_HEAD_SIZE + 3] = pkt.data_size & 0xff;

    pkt.hdr->size = DIVX311_CHUNK_HEAD_SIZE + 4;
    pkt.newflag = 1;

    return PLAYER_SUCCESS;
}

int set_header_info(am_private_t* para, bool* singleVp9Presentation)
{
  am_packet_t& pkt = para->am_pkt;

  if (para->video_format == VFORMAT_MPEG4)
  {
    if (para->video_codec_type == VIDEO_DEC_FORMAT_MPEG4_3)
    {
      return divx3_prefix(pkt);
    }
    else if (para->video_codec_type == VIDEO_DEC_FORMAT_H263)
    {
      return PLAYER_UNSUPPORT;
    }
  }
  else if (para->video_format == VFORMAT_VC1)
  {
      if (para->video_codec_type == VIDEO_DEC_FORMAT_WMV3) {
          unsigned i, check_sum = 0, data_len = 0;

          const size_t headerSize = pkt.avpkt.flags ? (para->extradata.GetSize() + 26 + 22) : 22;
          if (EnsurePacketHeader(pkt, headerSize) != PLAYER_SUCCESS)
              return PLAYER_FAILED;

          if (pkt.avpkt.flags) {
              pkt.hdr->data[0] = 0;
              pkt.hdr->data[1] = 0;
              pkt.hdr->data[2] = 1;
              pkt.hdr->data[3] = 0x10;

              data_len = para->extradata.GetSize() + 4;
              pkt.hdr->data[4] = 0;
              pkt.hdr->data[5] = (data_len >> 16) & 0xff;
              pkt.hdr->data[6] = 0x88;
              pkt.hdr->data[7] = (data_len >> 8) & 0xff;
              pkt.hdr->data[8] =  data_len & 0xff;
              pkt.hdr->data[9] = 0x88;

              pkt.hdr->data[10] = 0xff;
              pkt.hdr->data[11] = 0xff;
              pkt.hdr->data[12] = 0x88;
              pkt.hdr->data[13] = 0xff;
              pkt.hdr->data[14] = 0xff;
              pkt.hdr->data[15] = 0x88;

              for (i = 4 ; i < 16 ; i++) {
                  check_sum += pkt.hdr->data[i];
              }

              pkt.hdr->data[16] = (check_sum >> 8) & 0xff;
              pkt.hdr->data[17] =  check_sum & 0xff;
              pkt.hdr->data[18] = 0x88;
              pkt.hdr->data[19] = (check_sum >> 8) & 0xff;
              pkt.hdr->data[20] =  check_sum & 0xff;
              pkt.hdr->data[21] = 0x88;

              pkt.hdr->data[22] = (para->video_width  >> 8) & 0xff;
              pkt.hdr->data[23] =  para->video_width  & 0xff;
              pkt.hdr->data[24] = (para->video_height >> 8) & 0xff;
              pkt.hdr->data[25] =  para->video_height & 0xff;

              memcpy(pkt.hdr->data + 26, para->extradata.GetData(), para->extradata.GetSize());

              check_sum = 0;
              data_len = para->extradata.GetSize() + 26;
          }

          pkt.hdr->data[data_len + 0]  = 0;
          pkt.hdr->data[data_len + 1]  = 0;
          pkt.hdr->data[data_len + 2]  = 1;
          pkt.hdr->data[data_len + 3]  = 0xd;

          pkt.hdr->data[data_len + 4]  = 0;
          pkt.hdr->data[data_len + 5]  = (pkt.data_size >> 16) & 0xff;
          pkt.hdr->data[data_len + 6]  = 0x88;
          pkt.hdr->data[data_len + 7]  = (pkt.data_size >> 8) & 0xff;
          pkt.hdr->data[data_len + 8]  =  pkt.data_size & 0xff;
          pkt.hdr->data[data_len + 9]  = 0x88;

          pkt.hdr->data[data_len + 10] = 0xff;
          pkt.hdr->data[data_len + 11] = 0xff;
          pkt.hdr->data[data_len + 12] = 0x88;
          pkt.hdr->data[data_len + 13] = 0xff;
          pkt.hdr->data[data_len + 14] = 0xff;
          pkt.hdr->data[data_len + 15] = 0x88;

          for (i = data_len + 4 ; i < data_len + 16 ; i++) {
              check_sum += pkt.hdr->data[i];
          }

          pkt.hdr->data[data_len + 16] = (check_sum >> 8) & 0xff;
          pkt.hdr->data[data_len + 17] =  check_sum & 0xff;
          pkt.hdr->data[data_len + 18] = 0x88;
          pkt.hdr->data[data_len + 19] = (check_sum >> 8) & 0xff;
          pkt.hdr->data[data_len + 20] =  check_sum & 0xff;
          pkt.hdr->data[data_len + 21] = 0x88;

          pkt.hdr->size = data_len + 22;
          pkt.newflag = 1;
      }
      else if (para->video_codec_type == VIDEO_DEC_FORMAT_WVC1)
      {
          if (EnsurePacketHeader(pkt, 4) != PLAYER_SUCCESS) {
              logM(LOGDEBUG, "[wvc1] NOMEM!");
              return PLAYER_FAILED;
          }

          pkt.hdr->data[0] = 0;
          pkt.hdr->data[1] = 0;
          pkt.hdr->data[2] = 1;
          pkt.hdr->data[3] = 0xd;
          pkt.hdr->size = 4;
          pkt.newflag = 1;
      }
  }
  else if (para->video_format == VFORMAT_VP9)
    return vp9_update_frame_header(pkt, singleVp9Presentation);
  else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_AV1)
    av1_add_frame_dec_info(para);
  else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_MPEG12)
    mpeg12_add_frame_dec_info(para);

  return PLAYER_SUCCESS;
}

// calc padding if needed to match up pkt size
static inline int calc_chunk_size(int size)
{
// arch/arm64/include/asm/cache.h
#define L1_CACHE_SHIFT         (6)
#define L1_CACHE_BYTES         (1 << L1_CACHE_SHIFT)
//arch/arm64/include/asm/page-def.h
#define PAGE_SIZE              (4096)
//drivers/frame_provider/decoder/utils/vdec_input.c
#define MIN_FRAME_PADDING_SIZE ((int)(L1_CACHE_BYTES))

  int need_padding_size = MIN_FRAME_PADDING_SIZE;
  if (size < PAGE_SIZE) {
    need_padding_size += (-(size + need_padding_size)) & (PAGE_SIZE - 1);
  } else {
    /*to 64 bytes aligned;*/
    if (size & 0x3f)
      need_padding_size += 64 - (size & 0x3f);
  }
  return (size + need_padding_size);
}

/*************************************************************************/
CAMLCodec::CAMLCodec(CProcessInfo &processInfo, CDVDStreamInfo &hints, bool manageHdr)
  : m_opened(false)
  , m_manageHdr(manageHdr)
  , m_speed(DVD_PLAYSPEED_NORMAL)
  , m_cur_pts(DVD_NOPTS_VALUE)
  , m_last_pts(DVD_NOPTS_VALUE)
  , m_bufferIndex(-1)
  , m_state(0)
  , m_hints(hints)
  , m_processInfo(processInfo)
  , m_dataCacheCore(CServiceBroker::GetDataCacheCore())
{
  am_private = new am_private_t();
  m_dll = new DllLibAmCodec;
  if (!m_dll->Load())
    CLog::Log(LOGWARNING, "CAMLCodec::CAMLCodec libamcodec.so not found");
  am_private->m_dll = m_dll;
  am_private->vcodec.handle             = -1; //init to invalid
  am_private->vcodec.cntl_handle        = -1;
  am_private->vcodec.sub_handle         = -1;
  am_private->vcodec.audio_utils_handle = -1;
}

CAMLCodec::~CAMLCodec()
{
  CloseDecoder(false);
  delete am_private;
  am_private = nullptr;
  delete m_dll, m_dll = nullptr;
}

std::shared_ptr<CAMLCodec> CAMLCodec::CreateReplacement() const
{
  auto decoder = std::make_shared<CAMLCodec>(m_processInfo, m_hints, m_manageHdr);
  decoder->SetSpeed(m_speed);
  decoder->SetPvrSwitch(m_presentationPvrSwitch);
  return decoder;
}

float CAMLCodec::OMXPtsToSeconds(int omxpts)
{
  return static_cast<float>(omxpts) / PTS_FREQ;
}

int CAMLCodec::OMXDurationToNs(int duration)
{
  return static_cast<int>(static_cast<float>(duration) / PTS_FREQ * 1000000 );
}

int CAMLCodec::GetAmlDuration() const
{
  return am_private ? (am_private->video_rate * PTS_FREQ) / UNIT_FREQ : 0;
};

std::string CAMLCodec::IntToFourCCString(unsigned int value) const
{
  char bytes[4];
  bytes[0] = value & 0xFF;
  bytes[1] = (value >> 8) & 0xFF;
  bytes[2] = (value >> 16) & 0xFF;
  bytes[3] = (value >> 24) & 0xFF;

  std::string fourCCString(bytes, 4);

  for (auto& c : fourCCString) {
      c = std::tolower(c, std::locale());
  }

  return fourCCString;
}

std::string CAMLCodec::GetDoViCodecFourCC(unsigned int codec_tag) const
{
  auto fromCodecId = [this]() -> std::string {
    if (m_hints.codec == AV_CODEC_ID_HEVC) return "dvh1";
    if (m_hints.codec == AV_CODEC_ID_H264) return "dva1";
    if (m_hints.codec == AV_CODEC_ID_AV1)  return "dav1";
    return "----";
  };

  if (codec_tag == 0) return fromCodecId();

  std::string fourCC = IntToFourCCString(codec_tag);

  if (fourCC == "hev1") return "dvhe";
  if (fourCC == "hvc1") return "dvh1";
  if (fourCC == "avc3") return "dvav";
  if (fourCC == "avc1") return "dva1";
  if (fourCC == "vvc1") return "dvc1";
  if (fourCC == "vvi1") return "dvi1";
  if (fourCC == "av01") return "dav1";

  const bool printable = fourCC.size() == 4 &&
                         std::all_of(fourCC.begin(), fourCC.end(),
                                     [](unsigned char c) { return std::isprint(c); });
  if (!printable) return fromCodecId();

  return fourCC;
}

void CAMLCodec::ResetFrameTimeoutClock()
{
  m_tp_last_frame = std::chrono::steady_clock::now();
}

void CAMLCodec::SetProcessInfoVideoDetails()
{
  m_dataCacheCore.SetVideoHdrType(m_hints.hdrType);
  m_dataCacheCore.SetVideoColorSpace(m_hints.colorSpace);
  m_dataCacheCore.SetVideoColorRange(m_hints.colorRange);
  m_dataCacheCore.SetVideoColorPrimaries(m_hints.colorPrimaries);
  m_dataCacheCore.SetVideoColorTransferCharacteristic(m_hints.colorTransferCharacteristic);

  if (m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    m_dataCacheCore.SetVideoDoViCodecFourCC(GetDoViCodecFourCC(m_hints.codec_tag));

    DOVIStreamInfo info = m_dataCacheCore.GetVideoDoViStreamInfo();
    info.dovi = m_hints.dovi;
    info.dovi_el_type = m_hints.dovi_el_type;
    info.has_config = (memcmp(&m_hints.dovi, &CDVDStreamInfo::empty_dovi,
                              sizeof(AVDOVIDecoderConfigurationRecord)) != 0);
    info.is_dual_track = m_hints.is_dual_track;
    m_dataCacheCore.SetVideoDoViStreamInfo(info);

    if (m_hints.dovi_el_type == DOVIELType::TYPE_FEL)
      m_dataCacheCore.SetVideoBitDepth(12); // 12 bit for FEL (once DV processed)
    else
      m_dataCacheCore.SetVideoBitDepth(m_hints.bitdepth);
  }
  else
  {
    m_dataCacheCore.SetVideoBitDepth(m_hints.bitdepth);
  }
}

// The keeper's forced free must precede disable_video, including with no open provider.
AML::PlaybackResources CAMLCodec::CancelHeldFrame(uint64_t generation, const char* reason)
{
  auto resources = pvrHandoff.Cancel(generation, [] {
    videoVisibility.HideKeptFrame(
        [] { WriteVideoControl(FREE_KEEP_BUFFER, 1); }, WriteVideoVisibility);
  });
  if (resources)
  {
    activePvrSwitch = 0;
    if (primaryProvider && primaryProvider->m_incomingPvrSwitch == generation)
      primaryProvider->m_incomingPvrSwitch = 0;
    CLog::Log(LOGDEBUG, "PVR video handoff {} canceled ({})", generation, reason);
  }
  return resources.value_or(AML::PlaybackResources{});
}

uint64_t CAMLCodec::BeginPvrSwitch()
{
  AML::PlaybackResources playback;
  uint64_t generation;
  {
    std::scoped_lock lock(videoPlaneMutex);
    const uint64_t previous = pvrHandoff.ActiveGeneration();
    if (previous)
    {
      pvrHandoff.BlockPresentation(previous);
      playback = CheckPvrSwitchLocked(previous);
      if (pvrHandoff.IsActive(previous))
        playback = CancelHeldFrame(previous, "superseded");
    }
    generation = pvrHandoff.Begin(Handoff::Clock::now());
    activePvrSwitch = generation;
  }
  ReleasePlayback(playback, true);
  return generation;
}

void CAMLCodec::CancelPvrSwitch(uint64_t generation, const char* reason, bool stopPresenting)
{
  if (!generation)
    return;
  AML::PlaybackResources playback;
  {
    std::scoped_lock lock(videoPlaneMutex);
    if (stopPresenting)
      pvrHandoff.BlockPresentation(generation);
    playback = CancelHeldFrame(generation, reason);
  }
  ReleasePlayback(playback);
}

void CAMLCodec::PvrDisplayLost(uint64_t generation)
{
  AML::PlaybackResources playback;
  {
    std::scoped_lock lock(videoPlaneMutex);
    displayBlockedPvrSwitch = generation;
    videoVisibility.Invalidate();
    playback = CancelHeldFrame(generation, "display lost");
  }
  // OnLostDisplay runs with the window system's resource lock held.
  ReleasePlayback(playback, true);
}

void CAMLCodec::PvrDisplayReset()
{
  std::scoped_lock lock(videoPlaneMutex);
  displayBlockedPvrSwitch = 0;
  videoVisibility.Invalidate();
}

bool CAMLCodec::CheckPvrSwitch(uint64_t generation)
{
  if (!generation || activePvrSwitch.load() != generation)
    return false;
  AML::PlaybackResources playback;
  bool active;
  {
    std::scoped_lock lock(videoPlaneMutex);
    playback = CheckPvrSwitchLocked(generation);
    active = pvrHandoff.IsActive(generation);
  }
  ReleasePlayback(playback);
  return active;
}

AML::PlaybackResources CAMLCodec::CheckPvrSwitchLocked(uint64_t generation)
{
  const bool toggled = pvrHandoff.Is(generation, Handoff::Stage::Submitted) && PvrFrameToggled();
  const auto result = pvrHandoff.Check(generation, Handoff::Clock::now(), toggled);
  if (result == Handoff::Result::Complete)
  {
    pvrHandoff.Complete(generation);
    activePvrSwitch = 0;
    if (primaryProvider && primaryProvider->m_incomingPvrSwitch == generation)
    {
      primaryProvider->m_incomingPvrSwitch = 0;
      primaryProvider->m_awaitingFirstToggle = false;
    }
    CLog::Log(LOGDEBUG, "PVR video handoff {} completed at first frame", generation);
  }
  else if (result == Handoff::Result::Expired)
    return CancelHeldFrame(generation, "deadline expired");
  return {};
}

void CAMLCodec::SetPvrSwitch(uint64_t generation)
{
  std::scoped_lock lock(videoPlaneMutex);
  m_presentationPvrSwitch = generation;
}

bool CAMLCodec::CanKeepPvrFrame() const
{
  return CanKeepPvrFrame(m_hints, m_captureInterlaced);
}

bool CAMLCodec::CanKeepPvrFrame(const CDVDStreamInfo& hints, bool interlaced)
{
  const bool hevc = hints.codec == AV_CODEC_ID_HEVC;
  const auto transfer = hints.colorTransferCharacteristic;
  const auto* format = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(hints.pixelFormat));
  interlaced |= hints.interlaced || (hints.codecOptions & CODEC_INTERLACED);
  return (hints.codec == AV_CODEC_ID_H264 || hevc) &&
         (!interlaced || (!hevc && access(PVR_KEEP_STATE, F_OK) == 0)) && !hints.cryptoSession &&
         !hints.stills && !hints.orientation && !hints.is_dual_track &&
         (hints.stereo_mode.empty() || hints.stereo_mode == "mono") &&
         hints.codec_tag != CODEC_TAG_AMVC && hints.codec_tag != CODEC_TAG_MVC1 &&
         hints.hdrType == StreamHdrType::HDR_TYPE_NONE && !hints.dynamicHdrFormats &&
         !hints.masteringMetadata && !hints.contentLightMetadata && !hints.dovi.dv_profile &&
         !hints.dovi.el_present_flag &&
         (!format || (format->log2_chroma_w == 1 && format->log2_chroma_h == 1)) &&
         transfer != AVCOL_TRC_SMPTE2084 && transfer != AVCOL_TRC_ARIB_STD_B67 &&
         (hints.bitdepth == 0 || hints.bitdepth == 8 || (hevc && hints.bitdepth == 10));
}

bool CAMLCodec::CanKeepPvrOutput(uint64_t outputGeneration) const
{
  if (!CanKeepPvrFrame() || (m_manageHdr && !m_hdrSessionCookie && m_opened))
    return false;
  // Inputstream addons may leave bit depth unset. For unknown HEVC depth, require both
  // SDR policies to bypass until the SPS supplies the actual depth.
  const bool bt2020 = m_hints.colorPrimaries == AVCOL_PRI_BT2020;
  return aml_dv_can_keep_native_sdr(outputGeneration,
                                    m_hints.bitdepth > 0 ? m_hints.bitdepth : 8, bt2020,
                                    m_hdrSessionCookie) &&
         (m_hints.bitdepth > 0 || m_hints.codec != AV_CODEC_ID_HEVC ||
          aml_dv_can_keep_native_sdr(outputGeneration, 10, bt2020, m_hdrSessionCookie));
}

void CAMLCodec::ClosePlaybackResources()
{
  ReleasePlayback(m_playback.Take());
}

void CAMLCodec::OpenPlaybackOutput()
{
  const auto generation = aml_dv_open(m_hints.hdrType, m_hints.bitdepth, m_hints.colorPrimaries,
                                      false, m_hdrSessionCookie);
  if (generation)
    m_playback.outputGeneration = generation;
}

void CAMLCodec::RejectPvrFrame(StreamHdrType hdr,
                               AVColorTransferCharacteristic transfer,
                               std::optional<bool> bt2020)
{
  if (!HasPendingPvrSwitch())
    return;
  CancelPvrSwitch(m_presentationPvrSwitch, "incoming frame is incompatible with native SDR handoff");
  bool primariesChanged = false;
  if (bt2020 && *bt2020 != (m_hints.colorPrimaries == AVCOL_PRI_BT2020))
  {
    m_hints.colorPrimaries = *bt2020 ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
    primariesChanged = true;
  }
  if (hdr == StreamHdrType::HDR_TYPE_NONE && !primariesChanged)
    return;
  if (hdr != StreamHdrType::HDR_TYPE_NONE)
  {
    m_hints.hdrType = hdr;
    if (hdr == StreamHdrType::HDR_TYPE_HDR10PLUS)
      m_hints.dynamicHdrFormats |= STREAM_DYN_HDR_HDR10PLUS;
    else if (hdr == StreamHdrType::HDR_TYPE_HDR_VIVID)
      m_hints.dynamicHdrFormats |= STREAM_DYN_HDR_VIVID;
    m_dataCacheCore.SetVideoSourceHdrType(hdr);
  }
  if (transfer != AVCOL_TRC_UNSPECIFIED)
    m_hints.colorTransferCharacteristic = transfer;
  if (m_opened)
  {
    SetProcessInfoVideoDetails();
    if (m_hdrSessionCookie)
      RegisterHdrSession(m_hdrSessionCookie);
    OpenPlaybackOutput();
  }
}

bool CAMLCodec::HasPendingPvrSwitch() const
{
  return CheckPvrSwitch(m_presentationPvrSwitch);
}

bool CAMLCodec::OpenDecoder(bool restart, bool cavsFrameMode)
{
  if (m_opened)
    return true;
  const uint64_t pvrSwitch = m_presentationPvrSwitch;
  CheckPvrSwitch(pvrSwitch);
  bool retainedOutput = false;
  AML::PlaybackResources canceled;
  {
    std::scoped_lock lock(videoPlaneMutex);
    if (primaryProvider && primaryProvider != this)
    {
      CLog::Log(LOGERROR, "Amlogic video: primary decoder already in use");
      return false;
    }
    primaryProvider = this;
    const uint64_t activeGen = pvrHandoff.ActiveGeneration();
    if (activeGen && pvrHandoff.Is(pvrSwitch, Handoff::Stage::WaitingForOpen))
    {
      retainedOutput = KernelKeptPvrFrame() && MatchesHeldOutput() &&
                       CanKeepPvrOutput(pvrHandoff.RetainedOutput());
      if (retainedOutput)
        m_incomingPvrSwitch = pvrSwitch;
      else
        canceled = CancelHeldFrame(pvrSwitch, "incompatible decoder/output");
    }
    else if (activeGen)
    {
      canceled = CancelHeldFrame(activeGen, "superseded by non-handoff decoder open");
    }
    videoVisibility.Invalidate();
    if (!retainedOutput)
      ShowMainVideo(false, true);
    if (g_planeGapArmed)
      g_planeGapOpenTime = std::chrono::steady_clock::now();
  }
  if (!m_playback.perfGovernorsActive)
  {
    aml_set_perf_governors_for_playback();
    m_playback.perfGovernorsActive = true;
  }
  ReleasePlayback(canceled);
  g_writeHeaderFailRun.store(0, std::memory_order_relaxed);
  g_writeHeaderFailTotal.store(0, std::memory_order_relaxed);
  g_writeHeaderSuccessTotal.store(0, std::memory_order_relaxed);
  g_resetSinceOpen.store(0, std::memory_order_relaxed);
  logM(LOGDEBUG, "AMLCodec::OpenDecoder ENTER restart={}", restart);

  m_drain = false;
  m_pictureEmitted = false;
  m_stillEosSent = false;
  BDSTAGE::DecoderOpen();
  m_cur_pts = DVD_NOPTS_VALUE;
  m_dst_rect.SetRect(0, 0, 0, 0);
  m_zoom = -1.0f;
  m_contrast = -1;
  m_brightness = -1;
  m_vadj1_enabled = false;
  CDVDStreamInfo &hints = m_hints;  // Fudge to avoid large chnage delta renaming hints to m_hints.
  m_state = 0;
  ResetFrameTimeoutClock();

  auto advancedSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();

  m_decoder_timeout = advancedSettings->m_videoDecoderTimeout;
  m_decoder_bypass_buffer_ready = advancedSettings->m_videoDecoderBypassBufferReady;
  m_decoder_buffer = advancedSettings->m_videoDecoderBuffer;
  m_decoder_stream_buffer = advancedSettings->m_videoDecoderStreamBuffer;
  m_decoder_minimum_buffer = advancedSettings->m_videoDecoderMinimumBuffer;
  m_decoder_minimum_stream_buffer = advancedSettings->m_videoDecoderMinimumStreamBuffer;
  m_buffer_level_ready = false;
  m_starve_bypass = false;
  m_no_data_since_reset = true;
  m_canKeepCaptureFrame = false;
  m_captureInterlaced = false;
  m_cavsStreamWritten = 0;
  m_cavsStreamPtsChecked = false;
  m_cavsEndOfInput = false;

  if (!OpenAmlVideo())
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenDecoder - cannot open amlvideo device");
    CancelPvrSwitch(pvrSwitch, "amlvideo open failed");
    ClosePlaybackResources();
    ReleasePrimaryProvider();
    return false;
  }

  am_packet_init(am_private->am_pkt);

  // default stream type
  am_private->stream_type      = AM_STREAM_ES;

  // handle hints.
  am_private->video_width      = hints.width;
  am_private->video_height     = hints.height;
  am_private->video_codec_id   = hints.codec;
  am_private->video_codec_tag  = hints.codec_tag;

  am_private->video_pid        = -1;

  // handle video ratio
  AVRational video_ratio       = av_d2q(1, SHRT_MAX);

  am_private->video_ratio      = ((int32_t)video_ratio.num << 16) | video_ratio.den;
  am_private->video_ratio64    = ((int64_t)video_ratio.num << 32) | video_ratio.den;

  // handle video rate
  if (hints.fpsrate > 0 && hints.fpsscale != 0)
  {
    // then ffmpeg avg_frame_rate next
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * hints.fpsscale / hints.fpsrate;
  }
  else
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 30000;

  if (hints.width == 1920 && am_private->video_rate == 1920 &&
      hints.interlaced && !hints.fpsrate_doubled)
  {
    logM(LOGDEBUG, "video_rate exception");
    am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 25000;
  }

  if (hints.codec == AV_CODEC_ID_H264 && hints.codec_tag != 0 && hints.width <= 720)
  {
    if (am_private->video_rate == 1602)
    {
      logM(LOGDEBUG, "video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
    else if (am_private->video_rate >= 3200 && am_private->video_rate <= 3210)
    {
      logM(LOGDEBUG, "video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
  }

  // handle orientation
  am_private->video_rotation_degree = 0;
  if (hints.orientation == 90)
    am_private->video_rotation_degree = 1;
  else if (hints.orientation == 180)
    am_private->video_rotation_degree = 2;
  else if (hints.orientation == 270)
    am_private->video_rotation_degree = 3;
  // handle extradata
  am_private->video_format      = codecid_to_vformat(hints.codec);

  if ((am_private->video_format == VFORMAT_H264)
    && (hints.width > 1920 || hints.height > 1088)
    && (aml_support_h264_4k2k() == AML_HAS_H264_4K2K))
  {
    am_private->video_format = VFORMAT_H264_4K2K;
  }
  else if ((am_private->video_format == VFORMAT_H264) &&
          ((am_private->video_codec_tag == CODEC_TAG_AMVC) ||
           (am_private->video_codec_tag == CODEC_TAG_MVC1)))
  {
    am_private->video_format = VFORMAT_H264MVC;
  }

  switch (am_private->video_format)
  {
    default:
      am_private->extradata = hints.extradata;
      break;
    case VFORMAT_REAL:
    case VFORMAT_MPEG12:
    case VFORMAT_AVS:  // The current sequence and its extensions travel with the access unit.
    case VFORMAT_AVS2: // The current sequence and its extensions travel with the access unit.
      break;
  }

  if (am_private->stream_type == AM_STREAM_ES && am_private->video_codec_tag != 0)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_tag);

  if (am_private->video_codec_type == VIDEO_DEC_FORMAT_UNKNOW)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_id);

  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder "
    "hints.width({:d}), hints.height({:d}), hints.codec({:d}), hints.codec_tag({:d}), hints.bitdepth({:d})",
    hints.width, hints.height, hints.codec, hints.codec_tag, hints.bitdepth);
  const bool isVc1Codec = (m_hints.codec == AV_CODEC_ID_VC1 || m_hints.codec == AV_CODEC_ID_WMV3);
  const bool isInterlacedVc1 = (m_hints.codecOptions & CODEC_INTERLACED) == CODEC_INTERLACED;
  const auto vc1SettingsComponent = CServiceBroker::GetSettingsComponent();
  const auto vc1AdvancedSettings =
      vc1SettingsComponent ? vc1SettingsComponent->GetAdvancedSettings() : nullptr;
  const bool vc1RepairWanted = !vc1AdvancedSettings || vc1AdvancedSettings->m_vc1RepairTimestamps;

  m_repairTimestamps = isVc1Codec && vc1RepairWanted && !isInterlacedVc1;
  m_repairExcursionRun = 0;
  if (isVc1Codec)
    logM(LOGINFO, "VC-1 frame timing: {}",
         !vc1RepairWanted   ? "repair disabled by setting, decoder output untouched"
         : isInterlacedVc1  ? "interlaced, decoder emitting fields, left as delivered"
                            : "timeline rebuilt at nominal rate");

  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.fpsrate({:d}), hints.fpsscale({:d}), video_rate({:d})",
    hints.fpsrate, hints.fpsscale, am_private->video_rate);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.aspect({:f}), video_ratio.num({:d}), video_ratio.den({:d})",
    hints.aspect, video_ratio.num, video_ratio.den);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hints.orientation({:d}), hints.forced_aspect({:d}), hints.extrasize({:d})",
    hints.orientation, hints.forced_aspect, hints.extradata.GetSize());

  std::string hdrType = CStreamDetails::HdrTypeToString(hints.hdrType);
  if (hdrType.size())
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder hdr type: {}", hdrType);

  if (hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder DOVI: version {:d}.{:d}, profile {:d}, el type {:d}",
      hints.dovi.dv_version_major, hints.dovi.dv_version_minor, hints.dovi.dv_profile, hints.dovi_el_type);

  m_processInfo.SetVideoDAR(hints.aspect);
  CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder decoder timeout: {:d}s",
    m_decoder_timeout);

  // default video codec params
  am_private->gcodec.noblock     = 0;
  am_private->gcodec.video_pid   = am_private->video_pid;
  am_private->gcodec.video_type  = am_private->video_format;
  am_private->gcodec.stream_type = STREAM_TYPE_ES_VIDEO;
  am_private->gcodec.format      = am_private->video_codec_type;
  am_private->gcodec.width       = am_private->video_width;
  am_private->gcodec.height      = am_private->video_height;
  am_private->gcodec.rate        = am_private->video_rate;
  am_private->gcodec.ratio       = am_private->video_ratio;
  am_private->gcodec.ratio64     = am_private->video_ratio64;
  am_private->gcodec.param       = nullptr;
  am_private->gcodec.dec_mode    = STREAM_TYPE_FRAME;
  am_private->gcodec.video_path  = FRAME_BASE_PATH_AMLVIDEO_AMVIDEO;

  // GUI transfer/bypass selection needs this stream's DV profile and base-layer
  // compatibility before configuring the output, including the first open.
  SetProcessInfoVideoDetails();

  if (!restart && !m_manageHdr && !retainedOutput)
    OpenPlaybackOutput();

  // Setup Codec for DV Content
  const bool dolbySource = hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION ||
                           (m_manageHdr && (hints.dynamicHdrFormats & STREAM_DYN_HDR_DOVI));
  if (dolbySource && (m_manageHdr || aml_dv_decoder_enabled()))
  {
    am_private->gcodec.dv_enable = 1;
    if (!hints.interlaced && !m_dvblpathVfmMap.empty())
    {
      SetVfmMap("dvblpath", "dvbldec amlvideo amvideo");
      m_vfmDvblpathModified = true;
    }
    if (((hints.dovi.dv_profile == 4) || (hints.dovi.dv_profile == 7)) && (hints.dovi_el_type != DOVIELType::TYPE_MEL))
    {
      aml_dv_enable_fel();                              // Make sure enable fel is set.
      am_private->gcodec.dec_mode = STREAM_TYPE_STREAM; // Use stream path if FEL
    }
  }

  // DEC_CONTROL_FLAG_DISABLE_FAST_POC
  CSysfsPath("/sys/module/amvdec_h264/parameters/dec_control", 4);

  // HEVC increase dynamic buffer margin
  CSysfsPath("/sys/module/amvdec_h265/parameters/dynamic_buf_num_margin", 16);

  switch(am_private->video_format)
  {
    default:
      break;
    case VFORMAT_MPEG4:
      am_private->gcodec.param = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | KEYFRAME_PTS_ONLY);
      break;
    case VFORMAT_H264MVC:
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      [[fallthrough]];
    case VFORMAT_H264:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_H264_4K2K:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264_4K2K;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_REAL:
      am_private->stream_type = AM_STREAM_RM;
      am_private->gcodec.noblock = 1;
      am_private->gcodec.stream_type = STREAM_TYPE_RM;
      am_private->gcodec.ratio = 0x100;
      am_private->gcodec.ratio64 = 0;
      {
        static unsigned short tbl[9] = {0};
        if (VIDEO_DEC_FORMAT_REAL_8 == am_private->video_codec_type)
        {
          am_private->gcodec.extra = am_private->extradata.GetData()[1] & 7;
          tbl[0] = (((am_private->gcodec.width  >> 2) - 1) << 8)
                 | (((am_private->gcodec.height >> 2) - 1) & 0xff);
          unsigned int j;
          for (unsigned int i = 1; i <= am_private->gcodec.extra; i++)
          {
            j = 2 * (i - 1);
            tbl[i] = ((am_private->extradata.GetData()[8 + j] - 1) << 8) | ((am_private->extradata.GetData()[8 + j + 1] - 1) & 0xff);
          }
        }
        am_private->gcodec.param = &tbl;
      }
      break;
    case VFORMAT_VC1:
      // vc1 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)KEYFRAME_PTS_ONLY;
      if (m_hints.codecOptions & CODEC_INTERLACED)
        am_private->gcodec.param = (void*)(reinterpret_cast<uintptr_t>(am_private->gcodec.param) | VC1_PARAM_INTERLACED);
      else if (m_hints.codecOptions & CODEC_PROGRESSIVE)
        am_private->gcodec.param = (void*)(reinterpret_cast<uintptr_t>(am_private->gcodec.param) | VC1_PARAM_PROGRESSIVE);
      logComponentM(LOGDEBUG, LOGVIDEO,
        "CAMLCodec::OpenDecoder VC1 codecOptions=0x{:02x} gcodec.param=0x{:08x}",
        m_hints.codecOptions,
        static_cast<unsigned>(reinterpret_cast<uintptr_t>(am_private->gcodec.param)));
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      break;
    case VFORMAT_HEVC:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_HEVC;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      // aml_hevc_nal_skip_policy((am_private->gcodec.dec_mode == STREAM_TYPE_STREAM) ? 1 : 2);
      break;
    case VFORMAT_VP9:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_VP9;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_AVS:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_AVS;
      am_private->gcodec.ratio = 0x100;
      am_private->gcodec.ratio64 = 0;
      if (hints.fpsrate_doubled && hints.fpsrate > 0 && hints.fpsscale > 0)
        am_private->gcodec.rate =
            std::lround(2.0 * UNIT_FREQ * hints.fpsscale / hints.fpsrate);
      am_private->gcodec.dec_mode = cavsFrameMode ? STREAM_TYPE_FRAME : STREAM_TYPE_SINGLE;
      break;
    case VFORMAT_AVS2:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_AVS2;
      am_private->gcodec.ratio64 = 0;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
  }
  am_private->gcodec.param = (void *)((std::uintptr_t)am_private->gcodec.param | (am_private->video_rotation_degree << 16));

  // translate from generic to firmware version dependent
  m_dll->codec_init_para(&am_private->gcodec, &am_private->vcodec);

  SetDecoderConfig();

  if (retainedOutput && (am_private->gcodec.dec_mode != STREAM_TYPE_FRAME ||
                         am_private->gcodec.video_path != FRAME_BASE_PATH_AMLVIDEO_AMVIDEO))
  {
    CancelPvrSwitch(pvrSwitch, "incompatible decoder route");
    retainedOutput = false;
  }

  if (am_private->vcodec.dec_mode == STREAM_TYPE_SINGLE)
  {
    SetVfmMap("default", "decoder ppmgr amlvideo deinterlace amvideo");
    m_vfmDefaultModified = true;
  }

  int ret = m_dll->codec_init(&am_private->vcodec);
  if (ret != CODEC_ERROR_NONE)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder codec init failed, ret=0x{:x}", -ret);
    CancelPvrSwitch(pvrSwitch, "decoder open failed");
    CloseAmlVideo();
    am_packet_release(am_private->am_pkt);
    ClosePlaybackResources();
    ReleasePrimaryProvider();
    return false;
  }

  {
    std::scoped_lock lock(videoPlaneMutex);
    m_opened = true;
    m_awaitingFirstToggle = true;
  }
  RefreshHdrSession();
  if (retainedOutput)
  {
    AML::PlaybackResources redundantLease;
    {
      std::scoped_lock lock(videoPlaneMutex);
      retainedOutput =
          pvrHandoff.Is(pvrSwitch, Handoff::Stage::WaitingForOpen) &&
          am_private->gcodec.dec_mode == STREAM_TYPE_FRAME &&
          am_private->gcodec.video_path == FRAME_BASE_PATH_AMLVIDEO_AMVIDEO &&
          !m_vfmDefaultModified && !m_vfmDvblpathModified &&
          (!m_manageHdr || m_hdrSessionCookie) && MatchesHeldOutput() &&
          CanKeepPvrOutput(pvrHandoff.RetainedOutput()) &&
          ReadVideoControl(FIRST_FRAME) == 0 && KernelKeptPvrFrame();
      const auto now = Handoff::Clock::now();
      retainedOutput = retainedOutput &&
                       pvrHandoff.Check(pvrSwitch, now, false) != Handoff::Result::Expired;
      if (retainedOutput)
      {
        // RefreshHdrSession registered B's cookie with AMLUtils for the retained output.
        redundantLease = pvrHandoff.ProviderOpened(pvrSwitch, m_playback, now).value();
        CLog::Log(LOGDEBUG, "PVR video handoff {} adopted output generation {} with HDR cookie {}",
                  pvrSwitch, m_playback.outputGeneration, m_hdrSessionCookie);
      }
      else if (pvrHandoff.IsActive(pvrSwitch))
        canceled = CancelHeldFrame(pvrSwitch, "decoder/output changed during open");
    }
    ReleasePlayback(redundantLease);
    ReleasePlayback(canceled);
  }
  // Managed startup can select wire ownership only after decoder registration.
  if (!restart && !retainedOutput && (m_manageHdr || !m_playback.outputGeneration))
    OpenPlaybackOutput();
  am_private->dumpdemux = false;
  dumpfile_open(am_private);

  m_dll->codec_pause(&am_private->vcodec);

  m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, 1000);

  m_dll->codec_set_cntl_avthresh(&am_private->vcodec, AV_SYNC_THRESH);
  m_dll->codec_set_cntl_syncthresh(&am_private->vcodec, 0);

  // disable tsync, we are playing video disconnected from audio.
  CSysfsPath("/sys/class/tsync/enable", 0);

  am_private->am_pkt.codec = &am_private->vcodec;
  am_private->hdr_buf.size = 0;
  pre_header_feeding(am_private, am_private->am_pkt);

  m_display_rect = CRect(0, 0, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iWidth, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iHeight);

  auto strScaler = CSysfsPath("/sys/class/ppmgr/ppscaler").GetOrDefault<std::string>();

  if (strScaler.find("enabled") == std::string::npos)     // Scaler not enabled, use screen size
    m_display_rect = CRect(0, 0, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iScreenWidth, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iScreenHeight);

  CSysfsPath("/sys/class/video/freerun_mode", 1);

  {
    std::scoped_lock lock(videoPlaneMutex);
    std::scoped_lock ioLock(m_ioControlMutex);
    m_captureReleasesEnabled = true;
    m_presentable = true;
    m_fullSource = false;
  }
  logM(LOGDEBUG, "AMLCodec::OpenDecoder READY m_opened=true vcodec_handle={}",
       am_private->vcodec.cntl_handle);
  // vcodec is open, update speed if it was
  // changed before VideoPlayer called OpenDecoder.
  SetSpeed(m_speed, true);
  SetPollDevice(am_private->vcodec.cntl_handle);

  return true;
}

bool CAMLCodec::OpenAmlVideo()
{
  PosixFilePtr amlVideoFile = std::make_shared<PosixFile>();
  if (!amlVideoFile->Open("/dev/video10", O_RDONLY | O_NONBLOCK))
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenAmlVideo - cannot open V4L amlvideo device /dev/video10: {}", strerror(errno));
    return false;
  }

  {
    std::scoped_lock lock(m_ioControlMutex);
    m_amlVideoFile = amlVideoFile;
    m_releaseFrameIndexValid = false;
  }
  m_defaultVfmMap = GetVfmMap("default");
  m_dvblpathVfmMap = GetVfmMap("dvblpath");
  m_vfmDefaultModified = false;
  m_vfmDvblpathModified = false;

  return true;
}

bool CAMLCodec::Enable_vadj1(void)
{
  struct vpp_pq_ctrl_s vpp_pq_ctrl = {};
  struct pq_ctrl_s pq_ctrl = {};
  vpp_pq_ctrl.length = sizeof(struct pq_ctrl_s);
  vpp_pq_ctrl.ptr = (void *)&pq_ctrl;

  PosixFilePtr amvecm = std::make_shared<PosixFile>();
  if (!amvecm->Open("/dev/amvecm", O_RDWR))
  {
    CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - cannot open amvecm driver /dev/amvecm: {}", strerror(errno));
    return false;
  }

  if (amvecm->IOControl(AMVECM_IOC_G_PQ_CTRL, &vpp_pq_ctrl) < 0)
  {
    CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - AMVECM_IOC_G_PQ_CTRL failed: {}", strerror(errno));
    return false;
  }

  // enable vadj1 brightness and contrast control
  if (pq_ctrl.vadj1_en != 1)
  {
    pq_ctrl.vadj1_en = 1;

    if (amvecm->IOControl(AMVECM_IOC_S_PQ_CTRL, &vpp_pq_ctrl) < 0)
    {
      CLog::Log(LOGERROR, "CAMLCodec::Enable_vadj1 - AMVECM_IOC_S_PQ_CTRL failed: {}", strerror(errno));
      return false;
    }

    CLog::Log(LOGDEBUG, "CAMLCodec::Enable_vadj1 - vadj1 brightness/contrast control got enabled");
  }

  return true;
}

std::string CAMLCodec::GetVfmMap(const std::string &name) const
{
  auto vfmMap = CSysfsPath("/sys/class/vfm/map").GetOrDefault<std::string>();

  std::vector<std::string> sections = StringUtils::Split(vfmMap, '\n');
  std::string sectionMap;
  const std::string token = name + " {";
  for (const auto& section : sections)
  {
    const auto pos = section.find(token);
    if (pos != std::string::npos && (pos == 0 || section[pos - 1] == ' '))
    {
      sectionMap = section;
      break;
    }
  }

  const auto openingBracePos = sectionMap.find('{');
  if (openingBracePos == std::string::npos)
    return {};
  const auto closingBracePos = sectionMap.rfind('}');
  if (closingBracePos == std::string::npos || closingBracePos <= openingBracePos)
    return {};
  sectionMap = sectionMap.substr(openingBracePos + 1, closingBracePos - openingBracePos - 1);

  std::string cleaned;
  cleaned.reserve(sectionMap.size());
  for (std::size_t i = 0; i < sectionMap.size(); ++i)
  {
    if (sectionMap[i] == '(')
    {
      std::size_t j = i + 1;
      while (j < sectionMap.size() && sectionMap[j] >= '0' && sectionMap[j] <= '9')
        ++j;
      if (j < sectionMap.size() && sectionMap[j] == ')' && j > i + 1)
      {
        i = j;
        continue;
      }
    }
    cleaned += sectionMap[i];
  }

  return cleaned;
}

void CAMLCodec::SetVfmMap(const std::string &name, const std::string &map) const
{
  CSysfsPath vfm_map{"/sys/class/vfm/map"};
  if (vfm_map.Exists())
  {
    vfm_map.Set("rm " + name);
    vfm_map.Set("add " + name + " " + map);
  }
}

void CAMLCodec::CloseDecoder(bool restart)
{
  if (!m_opened)
  {
    CancelPvrSwitch(m_presentationPvrSwitch, "closed before decoder open");
    if (!restart)
      ClosePlaybackResources();
    CloseAmlVideo();
    ReleasePrimaryProvider();
    return;
  }

  CLog::Log(LOGDEBUG, "CAMLCodec::CloseDecoder");
  CancelPvrSwitch(m_presentationPvrSwitch, "decoder closed");
  CheckPvrSwitch(m_outgoingPvrSwitch);
  SetPollDevice(-1);
  bool keepFrame;
  AML::PlaybackResources canceled;
  {
    std::scoped_lock lock(videoPlaneMutex);
    {
      std::scoped_lock ioLock(m_ioControlMutex);
      m_captureReleasesEnabled = false;
    }
    m_presentable = false;
    m_incomingPvrSwitch = 0;
    m_awaitingFirstToggle = false;
    const int blackoutPolicy = ReadVideoControl(BLACKOUT);
    keepFrame = !restart && blackoutPolicy == 0 &&
                pvrHandoff.Is(m_outgoingPvrSwitch, Handoff::Stage::Held) &&
                MatchesHeldOutput() && CanKeepPvrOutput(m_playback.outputGeneration);

    g_planeGapDiag = PlaneGapDiagEnabled();
    if (g_planeGapDiag)
    {
      g_planeGapCloseTime = std::chrono::steady_clock::now();
      g_planeGapHideTime = {};
      g_planeGapShowTime = {};
      g_planeGapOpenTime = {};
      g_planeGapArmed = true;
      g_planeGapCloseBlackout = blackoutPolicy;
    }

    const bool blackedOut = !keepFrame && WriteVideoControl(BLACKOUT, 1);
    // Never leave vcodec ff/rw or paused.
    if (m_speed != DVD_PLAYSPEED_NORMAL)
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
    const int result = m_dll->codec_close(&am_private->vcodec);
    m_opened = false;
    videoVisibility.Invalidate();

    if (keepFrame && (result != CODEC_ERROR_NONE || ReadVideoControl(FIRST_FRAME) != 0 ||
                      !KernelKeptPvrFrame()))
      keepFrame = false;
    if (keepFrame)
    {
      pvrHandoff.ProviderClosed(m_outgoingPvrSwitch, m_playback);
    }
    else
    {
      if (blackedOut && result == CODEC_ERROR_NONE && pvrHandoff.FinishProbe(m_outgoingPvrSwitch))
        activePvrSwitch = 0;
      else
        canceled = CancelHeldFrame(m_outgoingPvrSwitch, "outgoing decoder closed without hold");
      ShowMainVideo(false, true);
      if (g_planeGapDiag)
        g_planeGapHideTime = std::chrono::steady_clock::now();
      if (blackedOut && blackoutPolicy >= 0)
        WriteVideoControl(BLACKOUT, blackoutPolicy);
    }
    m_outgoingPvrSwitch = 0;
  }
  ReleasePlayback(canceled);
  CloseDecoderSession(!keepFrame && !restart);
}

void CAMLCodec::CloseDecoderSession(bool releasePlayback)
{
  if (m_hdrSessionCookie)
  {
    aml_dv_hdr_session_end(m_hdrSessionCookie);
    m_hdrSessionCookie = 0;
    m_hdrSessionEpoch = 0;
  }
  dumpfile_close(am_private);

  am_packet_release(am_private->am_pkt);
  free(am_private->hdr_buf.data);
  am_private->hdr_buf.data = nullptr;
  am_private->hdr_buf.size = 0;
  am_private->hdr_buf.capacity = 0;
  am_private->extradata = {};
  am_private->vcodec.config = nullptr;
  am_private->vcodec.config_len = 0;
  m_decoderConfig.clear();

  CloseAmlVideo();

  // Return tsync to default while no decoder is active.
  CSysfsPath("/sys/class/tsync/enable", 1);
  if (releasePlayback)
  {
    aml_dv_wait_video_off(m_decoder_timeout);
    ClosePlaybackResources();
  }
  ReleasePrimaryProvider();
}

void CAMLCodec::ReleasePrimaryProvider()
{
  std::scoped_lock lock(videoPlaneMutex);
  if (primaryProvider == this)
    primaryProvider = nullptr;
}

void CAMLCodec::CloseAmlVideo()
{
  {
    std::scoped_lock lock(m_ioControlMutex);
    m_captureReleasesEnabled = false;
    m_amlVideoFile.reset();
  }

  if (m_vfmDefaultModified)
    SetVfmMap("default", m_defaultVfmMap);
  if (m_vfmDvblpathModified && !m_dvblpathVfmMap.empty())
    SetVfmMap("dvblpath", m_dvblpathVfmMap);

  m_vfmDefaultModified = false;
  m_vfmDvblpathModified = false;
}

void CAMLCodec::Abort()
{
  m_abort = true;
}

bool CAMLCodec::Reset(uint64_t pvrSwitch, bool allowPvrKeep)
{
  m_abort = false;
  const int resetIdx = g_resetSinceOpen.fetch_add(1, std::memory_order_relaxed) + 1;
  if (resetIdx <= 5)
  {
    logM(LOGDEBUG,
         "AMLCodec::Reset #{} m_opened={} m_state={} fail_run={} fail_total={} ok_total={} "
         "newflag={} isvalid={}",
              resetIdx, m_opened, m_state,
              g_writeHeaderFailRun.load(std::memory_order_relaxed),
              g_writeHeaderFailTotal.load(std::memory_order_relaxed),
              g_writeHeaderSuccessTotal.load(std::memory_order_relaxed),
              am_private ? am_private->am_pkt.newflag : -1,
              am_private ? am_private->am_pkt.isvalid : -1);
  }
  CLog::Log(LOGDEBUG, "CAMLCodec::Reset");

  if (!m_opened)
  {
    CancelPvrSwitch(pvrSwitch, "outgoing decoder never opened");
    return true;
  }

  if (pvrSwitch)
    CheckPvrSwitch(pvrSwitch);

  SetPollDevice(-1);

  // restore the speed (some amcodec versions require this)
  if (m_speed != DVD_PLAYSPEED_NORMAL)
  {
    m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  }
  m_dll->codec_pause(&am_private->vcodec);

  // libamcodec closes and initializes the decoder again with this config.
  if (am_private->video_format == VFORMAT_AVS2)
    SetDecoderConfig();
  int result;
  AML::PlaybackResources canceled;
  {
    std::scoped_lock lock(videoPlaneMutex);
    const bool previousOutgoingHold = m_outgoingPvrSwitch != 0;
    // The presentation generation survives cancellation. It still identifies a
    // replacement whose first presentation might have been fenced by supersession.
    const bool incomingBeforeFirstToggle =
        m_presentationPvrSwitch &&
        (pvrHandoff.IsActive(m_incomingPvrSwitch) || m_awaitingFirstToggle);
    const bool discardRequired =
        pvrHandoff.ResetNeedsBlackout(pvrSwitch, previousOutgoingHold, incomingBeforeFirstToggle);
    if (pvrHandoff.IsActive(m_incomingPvrSwitch))
      canceled = CancelHeldFrame(m_incomingPvrSwitch, "incoming decoder reset");
    else if (pvrHandoff.IsActive(m_outgoingPvrSwitch))
      canceled = CancelHeldFrame(m_outgoingPvrSwitch, "outgoing decoder reset again");
    m_incomingPvrSwitch = 0;
    m_outgoingPvrSwitch = 0;
    m_awaitingFirstToggle = false;
    m_presentable = false;
    videoVisibility.Invalidate();
    bool captureSdr = false;
    {
      std::scoped_lock ioLock(m_ioControlMutex);
      m_captureReleasesEnabled = false;
      if (pvrSwitch && !discardRequired && m_canKeepCaptureFrame && m_amlVideoFile)
      {
        const auto signal = ReadCaptureSignal(*m_amlVideoFile);
        captureSdr = signal.nativeSdr && signal.bt2020 == (m_hints.colorPrimaries == AVCOL_PRI_BT2020);
      }
    }
    const int blackoutPolicy = ReadVideoControl(BLACKOUT);
    const bool mayHold =
        pvrSwitch && allowPvrKeep && !discardRequired &&
        blackoutPolicy == 0 && m_speed == DVD_PLAYSPEED_NORMAL && m_fullSource &&
        captureSdr && m_pictureEmitted &&
        !m_vfmDefaultModified && !m_vfmDvblpathModified &&
        am_private->gcodec.dec_mode == STREAM_TYPE_FRAME &&
        am_private->gcodec.video_path == FRAME_BASE_PATH_AMLVIDEO_AMVIDEO &&
        CanKeepPvrOutput(m_playback.outputGeneration) && PrimaryVideoPath() &&
        access(FREE_KEEP_BUFFER, W_OK) == 0 &&
        ReadVideoControl(DISABLE_VIDEO) == 0 && ReadVideoControl(FIRST_FRAME) == 1;
    PvrVideoOutput output;
    bool keepFrame = false;
    if (mayHold)
    {
      const bool interlaced = m_hints.interlaced || (m_hints.codecOptions & CODEC_INTERLACED) ||
                              m_captureInterlaced;
      const auto state = ReadPvrKeepState();
      keepFrame = state ? state->CanHold(interlaced) : !interlaced && PvrKeepStateMissing();
    }
    if (keepFrame)
    {
      output.wire = aml_read_hdmi_tx_wire_state(false);
      keepFrame = NativeSdrWire(output.wire) && ReadVideoGeometry(output.geometry);
    }

    const bool resetWithBlackout = discardRequired && WriteVideoControl(BLACKOUT, 1);
    struct stat streamDevice{}, controlDevice{};
    auto& codec = am_private->vcodec;
    fstat(codec.handle, &streamDevice);
    fstat(codec.cntl_handle, &controlDevice);
    result = m_dll->codec_reset(&codec);

    const bool resetSucceeded = result == CODEC_ERROR_NONE;
    std::optional<bool> keepVerified;
    if (resetSucceeded && keepFrame)
      keepVerified = KernelKeptPvrFrame();
    const auto outcome = Handoff::AfterReset(pvrSwitch, discardRequired, resetSucceeded, keepVerified);
    if (outcome == Handoff::ResetResult::Hold)
    {
      heldOutput = std::move(output);
      m_outgoingPvrSwitch = pvrSwitch;
      pvrHandoff.Hold(pvrSwitch);
      CLog::Log(LOGDEBUG, "PVR video handoff {} keeping VD1 in {}", pvrSwitch,
                heldOutput.wire.modeName);
    }
    else if (outcome == Handoff::ResetResult::Probe)
    {
      pvrHandoff.Probe(pvrSwitch);
      m_outgoingPvrSwitch = pvrSwitch;
    }
    else if (outcome != Handoff::ResetResult::Continue)
    {
      bool blackoutOverridden = resetWithBlackout;
      if (!resetSucceeded)
      {
        if (!blackoutOverridden)
          blackoutOverridden = WriteVideoControl(BLACKOUT, 1);
        CloseResetHandle(codec.cntl_handle, controlDevice);
        CloseResetHandle(codec.handle, streamDevice);
        m_opened = false;
      }

      // The reset may have kept a frame even if we could not verify the keeper.
      const bool maybeKept = !resetWithBlackout;
      if (maybeKept)
        pvrHandoff.Probe(pvrSwitch);
      const bool cancelFreesFrame = pvrHandoff.HasKeptFrame(pvrSwitch);
      if (pvrHandoff.IsActive(pvrSwitch))
        canceled = CancelHeldFrame(pvrSwitch, resetSucceeded ? "outgoing frame could not be kept"
                                                            : "outgoing decoder reset failed");
      if (!cancelFreesFrame)
      {
        if (maybeKept)
          videoVisibility.HideKeptFrame(
              [] { WriteVideoControl(FREE_KEEP_BUFFER, 1); }, WriteVideoVisibility);
        else
          ShowMainVideo(false, true);
      }
      if (blackoutOverridden && blackoutPolicy >= 0)
        WriteVideoControl(BLACKOUT, blackoutPolicy);
    }
  }
  ReleasePlayback(canceled);
  if (result != CODEC_ERROR_NONE)
  {
    CLog::Log(LOGERROR, "Amlogic video: decoder reset failed ({})", result);
    CloseDecoderSession(true);
    return false;
  }
  if (!pvrSwitch)
    RefreshHdrSession();
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, 1000);

  dumpfile_close(am_private);
  dumpfile_open(am_private);

  // re-init our am_pkt
  am_packet_release(am_private->am_pkt);
  am_packet_init(am_private->am_pkt);
  am_private->am_pkt.codec = &am_private->vcodec;
  pre_header_feeding(am_private, am_private->am_pkt);

  // reset some internal vars
  m_cur_pts = DVD_NOPTS_VALUE;
  m_last_pts = DVD_NOPTS_VALUE;
  m_repairExcursionRun = 0;
  m_fieldRateHeld = false;
  m_state = 0;
  m_drain = false;
  m_stillEosSent = false;
  ResetFrameTimeoutClock();
  m_buffer_level_ready = false;
  m_starve_bypass = false;
  m_no_data_since_reset = true;
  m_cavsStreamWritten = 0;
  m_cavsStreamPtsChecked = false;
  m_cavsEndOfInput = false;
  if (am_private->video_format == VFORMAT_AVS)
    m_wrFailActive = false;

  SetSpeed(m_speed, true);

  if (!pvrSwitch)
  {
    {
      std::scoped_lock lock(videoPlaneMutex, m_ioControlMutex);
      m_captureReleasesEnabled = true;
      m_presentable = true;
    }
    SetPollDevice(am_private->vcodec.cntl_handle);
  }
  return true;
}

bool CAMLCodec::RegisterHdrSession(uint32_t cookie)
{
  if (!aml_dv_hdr_session_start(cookie, m_hints.dynamicHdrFormats, m_hdrSessionCookie,
                                m_doviSourceMaxPq, m_doviSourceProfile))
    return false;

  m_hdrSessionSourceMaxPq = m_doviSourceMaxPq;
  m_hdrSessionSourceProfile = m_doviSourceProfile;
  m_hdrSessionMetadataRetry = {};
  return true;
}

void CAMLCodec::RefreshHdrSession()
{
  if (!m_manageHdr)
    return;

  const int fd = am_private->vcodec.handle;
  const uint32_t cookie = ReadDecoderHdrProperty(fd, HDR_SESSION_COOKIE);
  const uint32_t epoch = cookie ? ReadDecoderHdrProperty(fd, HDR_SESSION_EPOCH) : 0;
  const uint32_t previousCookie = m_hdrSessionCookie;
  if (cookie && epoch && (cookie == previousCookie || RegisterHdrSession(cookie)))
  {
    m_hdrSessionCookie = cookie;
    m_hdrSessionEpoch = epoch;
  }
  else
  {
    m_hdrSessionCookie = 0;
    m_hdrSessionEpoch = 0;
    logM(LOGWARNING, "CAMLCodec: cannot register decoder HDR policy for cookie {}", cookie);
  }
  if (previousCookie && m_hdrSessionCookie != previousCookie)
    aml_dv_hdr_session_end(previousCookie);
}

void CAMLCodec::SetDoviSourceMetadata(uint16_t sourceMaxPq, uint8_t sourceProfile)
{
  if (!m_manageHdr)
    return;

  m_doviSourceMaxPq = sourceMaxPq;
  m_doviSourceProfile = m_hints.dovi.dv_profile ? m_hints.dovi.dv_profile : sourceProfile;

  if (!m_hdrSessionCookie || (m_hdrSessionSourceMaxPq == m_doviSourceMaxPq &&
                             m_hdrSessionSourceProfile == m_doviSourceProfile))
    return;

  // Keep the current policy if a late metadata update fails and retry on a later packet.
  const auto now = std::chrono::steady_clock::now();
  if (now < m_hdrSessionMetadataRetry || RegisterHdrSession(m_hdrSessionCookie))
    return;

  m_hdrSessionMetadataRetry = now + std::chrono::seconds(1);
  logM(LOGWARNING, "CAMLCodec: cannot update decoder HDR policy for cookie {}", m_hdrSessionCookie);
}

bool CAMLCodec::AddData(uint8_t* pData,
                        size_t iSize,
                        double dts,
                        double pts,
                        const uint8_t* hdr10plus,
                        size_t hdr10plusSize,
                        bool* needsReset)
{
  if (needsReset)
    *needsReset = false;
  const bool cavs = am_private->video_format == VFORMAT_AVS;
  const bool frameMode = am_private->gcodec.dec_mode == STREAM_TYPE_FRAME;
  const bool cavsStream = cavs && am_private->gcodec.dec_mode == STREAM_TYPE_SINGLE;
  if (cavsStream && m_cavsStreamWritten)
  {
    pData += m_cavsStreamWritten;
    iSize -= m_cavsStreamWritten;
  }
  int data_len, free_len;
  int chunk_size = calc_chunk_size(iSize);
  float new_buffer_level = GetBufferLevel(chunk_size, data_len, free_len);
  const bool streambuffer = am_private->gcodec.dec_mode == STREAM_TYPE_STREAM || cavsStream;

  if (!m_buffer_level_ready) {
    m_buffer_level_ready = m_decoder_bypass_buffer_ready ||
                           (streambuffer 
                              ? new_buffer_level > m_decoder_stream_buffer
                              : new_buffer_level > m_decoder_buffer);

    m_minimum_buffer_level = streambuffer 
                               ? m_decoder_minimum_stream_buffer
                               : m_decoder_minimum_buffer;
  }

  // vdec_input reports three nominal blocks even when the frame queue is empty.
  // The first large I picture must reach write() for the driver to grow its block.
  const bool canGrow =
      (am_private->video_format == VFORMAT_AVS2 || (cavs && frameMode)) &&
      data_len == 0 && free_len > 0;
  if (!m_opened || !pData || !iSize || free_len <= 0 ||
      (!canGrow && !cavsStream && new_buffer_level >= 100.0f))
  {
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
      "skip add data dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}",
      data_len,
      free_len,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      dts / DVD_TIME_BASE,
      pts / DVD_TIME_BASE);

    return false;
  }

  if (!cavs)
    m_no_data_since_reset = false;

  if (am_private->hdr_buf.size > 0)
  {
    logComponentM(LOGDEBUG, LOGVIDEO, "CAMLCodec::{}: feed extradata on first frame. extradata size: {:d}", __FUNCTION__,
      am_private->hdr_buf.size);

    am_packet_t& pkt = am_private->am_pkt;
    const int ret = CopyDataToPacketScratch(pkt,
                                            pData,
                                            iSize,
                                            iSize + am_private->hdr_buf.size,
                                            am_private->hdr_buf.size);
    if (ret != PLAYER_SUCCESS)
    {
      logComponentM(LOGDEBUG, LOGVIDEO, "ERROR!!! grow_packet for apk failed.!!!");
      return false;
    }

    memcpy(pkt.data, am_private->hdr_buf.data, am_private->hdr_buf.size);

    iSize += am_private->hdr_buf.size;
    am_private->hdr_buf.size = 0;
  }
  else
  {
    am_private->am_pkt.data = pData;
    am_private->am_pkt.data_size = iSize;
  }

  am_private->am_pkt.newflag    = !cavsStream || !m_cavsStreamPtsChecked;
  am_private->am_pkt.isvalid    = 1;
  am_private->am_pkt.avduration = 0;

  // handle pts
  if (m_hints.ptsinvalid || pts == DVD_NOPTS_VALUE || pts < 0)
    am_private->am_pkt.avpts = UINT64_0;
  else
  {
    am_private->am_pkt.avpts = pts;
    if (!cavs)
      m_state |= STATE_HASPTS;
  }

  // handle dts
  if (dts == DVD_NOPTS_VALUE || dts < 0)
    am_private->am_pkt.avdts = am_private->am_pkt.avpts;
  else
  {
    am_private->am_pkt.avdts = dts;

    // For VC1 AML decoder uses PTS only on I-Frames
    if (am_private->am_pkt.avpts == UINT64_0 && (((size_t)am_private->gcodec.param) & KEYFRAME_PTS_ONLY))
      am_private->am_pkt.avpts = am_private->am_pkt.avdts;
  }

  if (cavs)
  {
    // Raw streams can use the first DTS as a clock origin. The single-instance
    // stream port also needs an initial ptsserver check-in when available.
    // Later DTS values are in decode order and cannot anchor presentation.
    if (m_no_data_since_reset && am_private->am_pkt.avpts == UINT64_0 &&
        (m_hints.ptsinvalid || !frameMode))
      am_private->am_pkt.avpts = am_private->am_pkt.avdts;
  }
  else if (m_cur_pts == DVD_NOPTS_VALUE && (m_state & STATE_HASPTS) == 0)
    am_private->am_pkt.avpts = am_private->am_pkt.avdts;

  // some formats need header/data tweaks.
  // the actual write occurs once in write_av_packet
  // and is controlled by am_pkt.newflag.
  const bool managedVp9 = m_hdrSessionEpoch && am_private->video_format == VFORMAT_VP9;
  AmlFrameHdrData hdrData{hdr10plus, hdr10plusSize, managedVp9 ? m_hdrSessionEpoch : 0};
  const bool canAttachHdr10plus =
      managedVp9 && hdr10plus && m_hints.colorTransferCharacteristic != AVCOL_TRC_ARIB_STD_B67;
  if (set_header_info(am_private, canAttachHdr10plus ? &hdrData.unambiguous : nullptr) !=
      PLAYER_SUCCESS)
    return false;
  if (managedVp9 && hdr10plus && !hdrData.unambiguous)
  {
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
        "CAMLCodec: VP9 HDR10+ metadata has no unique visible frame in this packet");
  }
  const bool legacyHdrData =
      am_private->video_format != VFORMAT_AVS2 && !m_hdrSessionCookie && hdr10plus;
  AmlFrameHdrData* sideData = frameMode && (managedVp9 || legacyHdrData) ? &hdrData : nullptr;

  // loop until we write all into codec, am_pkt.isvalid
  // will get set to zero once everything is consumed.
  // PLAYER_SUCCESS means all is ok, not all bytes were written.
  int loop = 0;
  bool write_failed = false;
  while (am_private->am_pkt.isvalid && loop < 100)
  {
    if (m_abort)
    {
      am_private->am_pkt.data = nullptr;
      if (hdrData.armed)
        CancelDynamicHdrData(am_private->vcodec.handle, hdrData.epoch);
      logComponentM(LOGDEBUG, LOGVIDEO, "CAMLCodec::{}: write loop aborted by flush", __FUNCTION__);
      return false;
    }

    // abort on any errors.
    if (write_av_packet(am_private, am_private->am_pkt, sideData) != PLAYER_SUCCESS)
    {
      write_failed = true;
      break;
    }

    if ((am_private->video_format == VFORMAT_AVS2 || cavs) && am_private->am_pkt.isvalid)
    {
      // Frame ports retry the whole unit. The single-instance stream port can
      // accept a prefix, which must not be written or timestamped again.
      if (cavsStream)
      {
        m_cavsStreamWritten += iSize - am_private->am_pkt.data_size;
        m_cavsStreamPtsChecked = true;
      }
      am_private->am_pkt.data = nullptr;
      m_wrFailActive = false;
      return false;
    }
    loop++;
  }
  am_private->am_pkt.data = nullptr;
  if (hdrData.armed)
    CancelDynamicHdrData(am_private->vcodec.handle, hdrData.epoch);
  if (loop > 1)
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000, "CAMLCodec::{} Decode: write_av_packet looped {:d} times", __FUNCTION__, loop);
  if (am_private->am_pkt.isvalid && loop == 100)
  {
    if (needsReset)
    {
      *needsReset = true;
      return false;
    }
    // Decoder got stuck; Reset
    Reset();
    return false;
  }

  if (write_failed)
  {
    if (needsReset)
    {
      *needsReset = true;
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!m_wrFailActive)
    {
      m_wrFailActive = true;
      m_tpWrFailStart = now;
      m_tpWrFailLastReset = now;
    }
    else if (now - m_tpWrFailStart > std::chrono::milliseconds(2000))
    {
      logM(LOGERROR, "CAMLCodec::{}: persistent codec write failure, dropping packet pts:{:.3f}",
           __FUNCTION__, pts / DVD_TIME_BASE);
      m_wrFailActive = false;
      return true;
    }
    else if (now - m_tpWrFailLastReset > std::chrono::milliseconds(250))
    {
      if (now - m_tpWrFailLastWarn > std::chrono::milliseconds(1000))
      {
        m_tpWrFailLastWarn = now;
        logM(LOGWARNING, "CAMLCodec::{}: codec write failing for {:d}ms, resetting decoder",
             __FUNCTION__, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
               now - m_tpWrFailStart).count()));
      }
      if (!Reset())
        return false;
      m_tpWrFailLastReset = std::chrono::steady_clock::now();
    }
    usleep(RW_WAIT_TIME);
    return false;
  }
  m_wrFailActive = false;
  if (cavs)
  {
    m_cavsStreamWritten = 0;
    m_cavsStreamPtsChecked = false;
    m_no_data_since_reset = false;
    if (am_private->am_pkt.avpts != UINT64_0)
      m_state |= STATE_HASPTS;
  }
  if (iSize > 50000)
    usleep(2000);

  if (iSize > 0)
  {
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
      "dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}",
      static_cast<int64_t>(data_len) + chunk_size,
      free_len - chunk_size,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      dts / DVD_TIME_BASE,
      pts / DVD_TIME_BASE);
  }
  return true;
}

std::atomic_int CAMLCodec::m_pollDevice{-1};

int CAMLCodec::PollFrame()
{
  if (pollDeviceClosing.load(std::memory_order_acquire))
    return 0;

  std::lock_guard<std::mutex> lock(pollSyncMutex);

  if (m_pollDevice < 0)
    return 0;

  struct pollfd codecPollFd{m_pollDevice, POLLOUT, 0};

  std::chrono::time_point<std::chrono::steady_clock> now(std::chrono::steady_clock::now());
  const int ret = poll(&codecPollFd, 1, 50);
  g_aml_sync_event.Set();
  int elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now).count();
  LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGAVTIMING, 1000, "CAMLCodec::PollFrame elapsed:{:.3f}ms", elapsed / 1000.0);
  return ret > 0 && (codecPollFd.revents & POLLOUT);
}

void CAMLCodec::SetPollDevice(int dev)
{
  if (dev < 0)
  {
    if (pollOwner.load() != this)
      return;
    pollDeviceClosing.store(true, std::memory_order_release);
  }

  std::lock_guard<std::mutex> lock(pollSyncMutex);
  if (dev >= 0)
  {
    pollOwner = this;
    m_pollDevice = dev;
    pollDeviceClosing.store(false, std::memory_order_release);
  }
  else if (pollOwner.load() == this)
  {
    m_pollDevice = -1;
    pollOwner = nullptr;
  }
}

int CAMLCodec::ReleaseFrame(const uint32_t index, bool drop)
{
  int ret;
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  vbuf.memory = V4L2_MEMORY_MMAP;
  vbuf.index = index;

  if (drop)
    vbuf.flags |= V4L2_BUF_FLAG_DONE;

  LOG_THROTTLE_ONCHANGE(LOGDEBUG, LOGVIDEO, drop, 1000, "CAMLCodec::ReleaseFrame idx:{:d}, drop:{:d}", index, static_cast<int>(drop));

  {
    std::scoped_lock lock(m_ioControlMutex);
    if (!m_amlVideoFile || !m_captureReleasesEnabled)
      return ENODEV;
    // amlvideo QBUF releases every queued frame through the requested index.
    // An older render buffer can be discarded after a newer one was presented.
    // Sending that stale index would drain all future frames without finding it.
    // Indices are serial numbers; retain ordering across uint32_t wraparound.
    if (m_releaseFrameIndexValid &&
        static_cast<int32_t>(index - m_lastReleasedFrameIndex) <= 0)
    {
      logComponentM(LOGDEBUG, LOGVIDEO, "amlqbuf: ignore stale idx={} last={} drop={}",
                    index, m_lastReleasedFrameIndex, drop);
      return EALREADY;
    }
    ret = (m_amlVideoFile->IOControl(VIDIOC_QBUF, &vbuf) < 0) ? errno : 0;
    if (ret == 0)
    {
      m_lastReleasedFrameIndex = index;
      m_releaseFrameIndexValid = true;
    }
  }

  if (ret == ENOENT)
    logComponentM(LOGDEBUG, LOGVIDEO, "amlqbuf: ignore retired idx={} drop={}", index, drop);
  else if (ret != 0)
    LOG_THROTTLE_PERIODIC(LOGERROR, LOGVIDEO, 1000, "VIDIOC_QBUF failed: [{}] [{}]", ret,
                          strerror(ret));

  return ret;
}

float CAMLCodec::GetBufferLevel()
{
  int new_chunk = 0, data_len, free_len;
  return GetBufferLevel(new_chunk, data_len, free_len);
}

float CAMLCodec::GetBufferLevel(int new_chunk, int &data_len, int &free_len) const
{
  data_len = 0;
  free_len = 0;

  if (!m_opened || !am_private || am_private->vcodec.handle < 0)
    return 0.0f;

  struct buf_status bs;
  float level = 0.0f;
  if (m_dll->codec_get_vbuf_state(&am_private->vcodec, &bs) != 0)
    return 0.0f;

  data_len = bs.data_len;
  free_len = bs.free_len;

  if (bs.free_len > 0)
  {
    if (bs.size)
      level = 100.0f * static_cast<float>(static_cast<int64_t>(bs.data_len) + new_chunk) /
              static_cast<float>(bs.size);
  }
  else
    level = 100.0f;

  return level;
}

bool CAMLCodec::TryDequeueCaptureBuffer(v4l2_buffer& vbuf)
{
  vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  vbuf.memory = V4L2_MEMORY_MMAP;

  const bool checkHandoff = HasPendingPvrSwitch();
  std::unique_lock lock(m_ioControlMutex);
  if (!m_amlVideoFile) return false;
  if (m_amlVideoFile->IOControl(VIDIOC_DQBUF, &vbuf) < 0)
  {
    const int err = errno;
    if (err == EAGAIN || err == ENODEV) return false;

    logM(LOGERROR, "VIDIOC_DQBUF failed: [{}] [{}]", err, strerror(err));
    return false;
  }

  const bool interlaced = vbuf.field == V4L2_FIELD_INTERLACED;
  const bool fieldChanged = interlaced != m_captureInterlaced;
  m_captureInterlaced = interlaced;
  if (!m_pictureEmitted || checkHandoff || fieldChanged)
  {
    const bool eligible = CanKeepPvrFrame();
    if (!eligible && !checkHandoff)
    {
      m_canKeepCaptureFrame = false;
      return true;
    }
    const auto signal = ReadCaptureSignal(*m_amlVideoFile);
    lock.unlock();
    m_canKeepCaptureFrame = eligible && signal.nativeSdr &&
                            signal.bt2020 == (m_hints.colorPrimaries == AVCOL_PRI_BT2020);
    if (checkHandoff && !m_canKeepCaptureFrame)
      RejectPvrFrame(signal.hdr, signal.transfer, signal.bt2020);
  }
  return true;
}

bool CAMLCodec::GetNextDequeuedBuffer()
{
  v4l2_buffer vbuf;
  if (!TryDequeueCaptureBuffer(vbuf)) return false;

  auto pts = static_cast<uint64_t>(static_cast<uint32_t>(vbuf.timestamp.tv_sec)) << 32;
  pts += static_cast<uint32_t>(vbuf.timestamp.tv_usec);

  m_last_pts = m_cur_pts;
  m_cur_pts = pts;
  m_bufferIndex = vbuf.index;

  if (m_last_pts == DVD_NOPTS_VALUE)
    logComponentM(LOGDEBUG, LOGVIDEO,
                  "first picture after reset: pts:[{}] tv_sec:[{}] tv_usec:[{}] index:[{}]",
                  m_cur_pts, static_cast<uint32_t>(vbuf.timestamp.tv_sec),
                  static_cast<uint32_t>(vbuf.timestamp.tv_usec), m_bufferIndex);
  else if (m_cur_pts <= m_last_pts)
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                          "current pts:[{}] <= last pts:[{}] tv_sec:[{}] tv_usec:[{}] index:[{}]",
                          m_cur_pts, m_last_pts, static_cast<uint32_t>(vbuf.timestamp.tv_sec),
                          static_cast<uint32_t>(vbuf.timestamp.tv_usec), m_bufferIndex);

  return true;
}

CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(VideoPicture& videoPicture)
{
  if (!m_opened)
    return CDVDVideoCodec::VC_ERROR;
  if (m_outgoingPvrSwitch)
    return CDVDVideoCodec::VC_BUFFER;

  const auto now = std::chrono::steady_clock::now();
  const auto elapsed_since_last_frame = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_tp_last_frame);

  const float buffer_level = GetBufferLevel();

  const bool streambuffer = am_private->gcodec.dec_mode == STREAM_TYPE_STREAM ||
                            (am_private->video_format == VFORMAT_AVS &&
                             am_private->gcodec.dec_mode == STREAM_TYPE_SINGLE);

  const bool level_gate_open =
      (m_buffer_level_ready && (buffer_level > m_minimum_buffer_level)) || m_drain;

  const int frame_ms = std::max(1, static_cast<int>((am_private->video_rate * 1000 + UNIT_FREQ - 1) / UNIT_FREQ));
  const auto starve_probe_delay = std::max(std::chrono::milliseconds{100},
                                           std::chrono::milliseconds(frame_ms * 4));
  const bool starve_probe = !level_gate_open && !m_no_data_since_reset &&
                            (m_starve_bypass || elapsed_since_last_frame > starve_probe_delay);

  if ((level_gate_open || starve_probe) && GetNextDequeuedBuffer())
  {
    if (starve_probe)
    {
      m_starve_bypass = true;
      LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
        "starve probe dequeued a picture below the fill gate - streambuffer [{:d}] level [{:.1f}%] "
        "minimum [{:.1f}%] idle [{:d}ms] probe delay [{:d}ms]",
        streambuffer, buffer_level, m_minimum_buffer_level, elapsed_since_last_frame.count(),
        static_cast<int>(starve_probe_delay.count()));
    }

    ResetFrameTimeoutClock();
    BDSTAGE::PictureEmitted();
    if (!m_pictureEmitted)
    {
      std::scoped_lock lock(videoPlaneMutex);
      if (g_planeGapArmed)
      {
        g_planeGapArmed = false;
        const auto planeGapPicTime = std::chrono::steady_clock::now();
        logComponentM(LOGDEBUG, LOGVIDEO,
                    "planegap: closeToPicMs={} planeHiddenMs={} closeToOpenMs={} openToPicMs={} "
                    "blackoutOnClose={} stills={}",
                    PlaneGapMs(g_planeGapCloseTime, planeGapPicTime),
                    PlaneGapMs(g_planeGapHideTime, g_planeGapShowTime),
                    PlaneGapMs(g_planeGapCloseTime, g_planeGapOpenTime),
                    PlaneGapMs(g_planeGapOpenTime, planeGapPicTime),
                    g_planeGapCloseBlackout, m_hints.stills);
      }
    }
    m_pictureEmitted = true;
    if (m_drain) m_last_drain_buffer_level = buffer_level;

    videoPicture.iFlags = 0;

    m_minimum_buffer_level = (streambuffer ? m_minimum_buffer_level : 0.0f);


    const double rate_duration =
        static_cast<double>(am_private->video_rate) * DVD_TIME_BASE / UNIT_FREQ;
    const double picture_duration =
        static_cast<double>(m_cur_pts) - static_cast<double>(m_last_pts);
    const double duration_ratio = picture_duration / rate_duration;
    const uint64_t entry_pts = m_cur_pts;
    const uint64_t rewritten_pts = m_last_pts + static_cast<uint64_t>(rate_duration);
    constexpr uint64_t REWRITE_LEAD_LIMIT = 500000;
    const uint64_t rewrite_lead_limit =
        std::max(REWRITE_LEAD_LIMIT, 2 * static_cast<uint64_t>(rate_duration));
    const bool rewrite_within_lead =
        (rewritten_pts <= m_cur_pts) ||
        ((rewritten_pts - m_cur_pts) <= rewrite_lead_limit);
    const bool is_sel_25hz_interlaced = (((m_hints.codec == AV_CODEC_ID_VC1) ||
                                          (m_hints.codec == AV_CODEC_ID_WMV3) ||
                                          (m_hints.codec == AV_CODEC_ID_H264)) &&
                                         (m_processInfo.GetVideoFps() == 25.0f) &&
                                         m_processInfo.GetVideoInterlaced());

    if (m_last_pts == DVD_NOPTS_VALUE)
      videoPicture.iDuration = rate_duration;
    else if ((m_hints.codec == AV_CODEC_ID_VC1 || m_hints.codec == AV_CODEC_ID_WMV3) &&
             m_repairTimestamps)
    {
      const bool repair_speed = (m_speed == DVD_PLAYSPEED_NORMAL) ||
                                (m_speed == DVD_PLAYSPEED_PAUSE);
      const double step = (m_cur_pts < m_last_pts)
                              ? -static_cast<double>(m_last_pts - m_cur_pts)
                              : static_cast<double>(m_cur_pts - m_last_pts);
      const double step_frames = step / rate_duration;

      constexpr double TRUE_REORDER_FRAMES = 4.0;
      constexpr double REANCHOR_FRAMES = 32.0;
      constexpr size_t EXCURSION_RUN_LIMIT = 8;
      if (step_frames > -TRUE_REORDER_FRAMES && step_frames < TRUE_REORDER_FRAMES)
        m_repairExcursionRun = 0;
      else
        m_repairExcursionRun++;

      if (repair_speed &&
          (step_frames > -REANCHOR_FRAMES) && (step_frames < REANCHOR_FRAMES) &&
          m_repairExcursionRun <= EXCURSION_RUN_LIMIT)
      {
        m_cur_pts = rewritten_pts;
      }
      else
      {
        m_repairExcursionRun = 0;
      }
      videoPicture.iDuration = rate_duration;
    }
    else if ((m_speed == DVD_PLAYSPEED_NORMAL) &&
             !is_sel_25hz_interlaced &&
             (m_cur_pts < m_last_pts))
    {
      m_cur_pts = rewritten_pts;
      videoPicture.iDuration = rate_duration;
    }
    else if ((m_speed == DVD_PLAYSPEED_NORMAL) &&
             (((duration_ratio >= 0.0) && (duration_ratio < 0.2)) ||
              (m_hints.codec != AV_CODEC_ID_HEVC &&
               ((duration_ratio > 1.5) && (duration_ratio < 4.0)))))
    {
      m_cur_pts = rewritten_pts;
      videoPicture.iDuration = rate_duration;
    }
    else if (m_cur_pts >= m_last_pts)
      videoPicture.iDuration = picture_duration;
    else
      videoPicture.iDuration = rate_duration;

    if (entry_pts != m_cur_pts || m_repairExcursionRun > 0)
    {
      LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                            "picdur: vrate={} rateDurMs={:.2f} picDurMs={:.2f} ratio={:.3f} "
                            "outDurMs={:.2f} dPtsMs={:.2f} rawPtsMs={:.2f} leadMs={:.2f} "
                            "leadExceeded={} rewrote={} sel25={} repair={}",
                            am_private->video_rate, rate_duration / 1000.0,
                            picture_duration / 1000.0, duration_ratio,
                            videoPicture.iDuration / 1000.0,
                            m_last_pts == DVD_NOPTS_VALUE
                                ? 0.0
                                : (static_cast<double>(entry_pts) -
                                   static_cast<double>(m_last_pts)) / 1000.0,
                            static_cast<double>(entry_pts) / 1000.0,
                            (static_cast<double>(m_cur_pts) -
                             static_cast<double>(entry_pts)) / 1000.0,
                            (m_last_pts != DVD_NOPTS_VALUE) && !rewrite_within_lead,
                            entry_pts != m_cur_pts, is_sel_25hz_interlaced,
                            m_repairTimestamps);
    }

    if (entry_pts != m_cur_pts)
      LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 200,
                            "ptsrw: rawPtsMs={:.2f} newPtsMs={:.2f} leadMs={:.2f} limitMs={:.2f} "
                            "rateDurMs={:.2f} ratio={:.3f} leadExceeded={} sel25={} repair={}",
                            static_cast<double>(entry_pts) / 1000.0,
                            static_cast<double>(m_cur_pts) / 1000.0,
                            (static_cast<double>(rewritten_pts) -
                             static_cast<double>(entry_pts)) / 1000.0,
                            static_cast<double>(rewrite_lead_limit) / 1000.0,
                            rate_duration / 1000.0, duration_ratio,
                            !rewrite_within_lead, is_sel_25hz_interlaced, m_repairTimestamps);

    videoPicture.dts = DVD_NOPTS_VALUE;
    videoPicture.pts = static_cast<double>(m_cur_pts);

    if (am_private && am_private->vcodec.handle >= 0 &&
        am_private->video_format != VFORMAT_AVS2 &&
        !(am_private->video_format == VFORMAT_AVS &&
          (m_hints.forced_aspect || m_hints.aspect > 0.0)))
    {
      struct vdec_info vi{};
      if (m_dll->codec_get_vdec_info(&am_private->vcodec, &vi) == 0 && vi.ratio_control)
      {
        m_hints.aspect = 65536.0 / vi.ratio_control;
        m_processInfo.SetVideoDAR(m_hints.aspect);
      }
    }

    videoPicture.stereoMode = m_hints.stereo_mode;
    if ((videoPicture.stereoMode == "block_lr") && m_processInfo.GetVideoSettings().m_StereoInvert)
      videoPicture.stereoMode = "block_rl";
    else if ((videoPicture.stereoMode == "block_rl") && m_processInfo.GetVideoSettings().m_StereoInvert)
      videoPicture.stereoMode = "block_lr";

    return CDVDVideoCodec::VC_PICTURE;
  }

  if (am_private->video_format == VFORMAT_AVS &&
      elapsed_since_last_frame > std::chrono::milliseconds{100})
  {
    struct vdec_info status{};
    constexpr unsigned int fatalErrors = DECODER_FATAL_ERROR_SIZE_OVERFLOW |
                                         DECODER_FATAL_ERROR_UNKNOW |
                                         DECODER_FATAL_ERROR_NO_MEM;
    if (m_dll->codec_get_vdec_info(&am_private->vcodec, &status) == 0 &&
        (status.status & fatalErrors))
      return CDVDVideoCodec::VC_FATAL;
  }

  if (m_drain)
  {
    if (m_no_data_since_reset)
    {
      m_repairExcursionRun = 0;
      return CDVDVideoCodec::VC_EOF;
    }

    if (m_hints.stills && !m_pictureEmitted && !m_stillEosSent && buffer_level <= 0.0f)
    {
      static constexpr uint8_t eosNal[] = {0x00, 0x00, 0x00, 0x01, 0x48, 0x01};
      int written = 0;
      while (written < static_cast<int>(sizeof(eosNal)))
      {
        int w = m_dll->codec_write(&am_private->vcodec,
                                   const_cast<uint8_t*>(eosNal) + written,
                                   sizeof(eosNal) - written);
        if (w < 0)
        {
          if (-errno == AVERROR(EAGAIN))
            continue;
          break;
        }
        written += w;
      }
      m_stillEosSent = true;
      logComponentM(LOGDEBUG, LOGVIDEO,
                    "still-frame drain: wrote HEVC EOS NAL ({}/{} bytes) to flush the held picture",
                    written, sizeof(eosNal));
      ResetFrameTimeoutClock();
      return CDVDVideoCodec::VC_NONE;
    }

    if (buffer_level > 0.0f)
    {
      if ((buffer_level + 0.1f) < m_last_drain_buffer_level)
      {
        LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                              "drain progress - buffer_level {:.1f}% -> {:.1f}%",
                              m_last_drain_buffer_level, buffer_level);
        m_last_drain_buffer_level = buffer_level;
        ResetFrameTimeoutClock();
        return CDVDVideoCodec::VC_NONE;
      }

      const int poll_ms = std::max(1, static_cast<int>((am_private->video_rate * 1000 + UNIT_FREQ - 1) / UNIT_FREQ));
      const auto drain_idle_timeout = std::max(std::chrono::milliseconds{250}, std::chrono::milliseconds(poll_ms * 3));

      if (elapsed_since_last_frame < drain_idle_timeout)
        return CDVDVideoCodec::VC_NONE;

      logComponentM(LOGDEBUG, LOGVIDEO, "drain idle - no progress for [{:d}ms] with buffer level [{:.1f}%], ending drain",
                                    elapsed_since_last_frame.count(), buffer_level);
    }
    if (buffer_level <= 0.0f && m_cavsEndOfInput &&
        elapsed_since_last_frame < std::chrono::milliseconds{250})
      return CDVDVideoCodec::VC_NONE;
    if (buffer_level <= 0.0f)
      LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000, "drain clean exit - buffer empty");
    return CDVDVideoCodec::VC_EOF;
  }

  if (buffer_level > (streambuffer ? 100.0f : 10.0f))
    return CDVDVideoCodec::VC_NONE;

  if (elapsed_since_last_frame > std::chrono::seconds(m_decoder_timeout))
  {
    logM(LOGERROR, "decoder timeout - elf:[{:d}ms]", elapsed_since_last_frame.count());
    ResetFrameTimeoutClock();
    return CDVDVideoCodec::VC_FLUSHED;
  }

  return CDVDVideoCodec::VC_BUFFER;
}

void CAMLCodec::SetEof()
{
  if (!m_opened || !am_private)
    return;
  if (am_private->video_format != VFORMAT_AVS &&
      (!am_private->gcodec.dv_enable || am_private->gcodec.dec_mode != STREAM_TYPE_STREAM))
    return;

  const int result = m_dll->codec_set_eos(&am_private->vcodec, 1);
  if (am_private->video_format == VFORMAT_AVS && result == 0)
  {
    m_cavsEndOfInput = true;
    ResetFrameTimeoutClock();
  }
  logComponentM(LOGDEBUG, LOGVIDEO, "terminal decoder EOS result={}", result);
  if (result != 0)
    logM(LOGERROR, "failed to signal terminal decoder EOS: {}", result);
}

void CAMLCodec::SetDrain(bool drain)
{
  if (drain && !m_drain)
  {
    ResetFrameTimeoutClock();
    m_last_drain_buffer_level = GetBufferLevel();
    logComponentM(LOGDEBUG, LOGVIDEO, "SetDrain ENTER buffer_level={:.1f}%",
                  m_last_drain_buffer_level);
  }

  m_drain = drain;
}

void CAMLCodec::SetSpeed(int speed, bool force)
{
  if (m_speed == speed && !force)
    return;

  logComponentM(LOGDEBUG, LOGVIDEO, "speed({:d})", speed);

  // update internal vars regardless
  // of if we are open or not.
  m_speed = speed;

  if (!m_opened)
    return;

  switch(speed)
  {
    case DVD_PLAYSPEED_PAUSE:
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      break;
    case DVD_PLAYSPEED_NORMAL:
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      ResetFrameTimeoutClock();
      break;
    default:
      if ((am_private->video_format == VFORMAT_H264) || (am_private->video_format == VFORMAT_H264_4K2K))
      {
        // Tempo is paced by Kodi's render clock. The H.264 FFFB frame-done
        // handshake can throttle that path below the requested frame rate.
        const bool tempo = m_processInfo.IsTempoAllowed(
            static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);
        m_dll->codec_set_cntl_mode(&am_private->vcodec,
                                  tempo ? TRICKMODE_NONE : TRICKMODE_FFFB);
      }
      else
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_I);
      break;
  }
}

bool CAMLCodec::SubmitFrame(uint32_t index, const CRect& dst, bool fullSource)
{
  std::scoped_lock lock(videoPlaneMutex);
  if (!m_presentable || !pvrHandoff.CanPresent(m_presentationPvrSwitch) ||
      (m_presentationPvrSwitch && m_presentationPvrSwitch <= displayBlockedPvrSwitch))
  {
    ReleaseFrame(index, true);
    return false;
  }

  const uint64_t generation = m_incomingPvrSwitch;
  // A presentable decoder has already adopted the lease. A timeout here only
  // releases the kept VD1 frame, so there is no playback resource to close.
  CheckPvrSwitchLocked(generation);
  bool keeping = m_incomingPvrSwitch != 0;
  if (keeping)
  {
    const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    const auto& res = CDisplaySettings::GetInstance().GetResolutionInfo(gfx.GetVideoResolution());
    AML::VideoGeometry geometry;
    if (res.iWidth > 0 && res.iHeight > 0)
    {
      const float xScale = static_cast<float>(res.iScreenWidth) / res.iWidth;
      const float yScale = static_cast<float>(res.iScreenHeight) / res.iHeight;
      geometry.axis = {static_cast<int>(dst.x1 * xScale), static_cast<int>(dst.y1 * yScale),
                       static_cast<int>(dst.x2 * xScale - 1), static_cast<int>(dst.y2 * yScale - 1)};
      geometry.screenMode = CDisplaySettings::GetInstance().IsNonLinearStretched() ? 4 : 1;
    }
    if (!fullSource || gfx.GetStereoMode() != RENDER_STEREO_MODE_OFF ||
        (res.dwFlags & D3DPRESENTFLAG_MODE3DFP) != 0 || !heldOutput.geometry.Matches(geometry) ||
        !MatchesHeldOutput() ||
        ReadVideoControl(DISABLE_VIDEO) != 0)
    {
      // The decoder owns the output by this stage, so cancellation only touches VD1.
      CheckPvrSwitchLocked(generation);
      CancelHeldFrame(generation, "presentation geometry or output changed");
    }
    keeping = m_incomingPvrSwitch != 0;
  }

  if (ReleaseFrame(index) != 0)
    return false;
  m_fullSource = fullSource;
  if (keeping)
  {
    if (pvrHandoff.FrameSubmitted(generation))
      CheckPvrSwitchLocked(generation);
    if (m_incomingPvrSwitch)
      return true;
  }
  SetVideoRect(dst);
  const bool shown = ShowMainVideo(true);
  if (shown && !videoVisibility.AwaitingLayerEnabled())
    m_awaitingFirstToggle = false;
  if (g_planeGapDiag && g_planeGapShowTime.time_since_epoch().count() == 0)
    g_planeGapShowTime = std::chrono::steady_clock::now();
  return shown;
}

void CAMLCodec::SetVideoZoom(const float zoom)
{
  // input zoom range is 0.5 to 2.0 with a default of 1.0.
  // output zoom range is 2 to 300 with default of 100.
  // we limit that to a range of 50 to 200 with default of 100.
  int aml_zoom = 100 * zoom;
  CSysfsPath("/sys/class/video/zoom", aml_zoom);
}

void CAMLCodec::SetVideoContrast(const int contrast)
{
  // input contrast range is 0 to 100 with default of 50.
  // output contrast range is -127 to 127 with default of 0.
  int aml_contrast = (127 * (contrast - 50)) / 50;
  CSysfsPath("/sys/class/amvecm/contrast1", aml_contrast);
}
void CAMLCodec::SetVideoBrightness(const int brightness)
{
  // input brightness range is 0 to 100 with default of 50.
  // output brightness range is -255 to 255 with default of 0.
  int aml_brightness = (255 * (brightness - 50)) / 50;
  CSysfsPath("/sys/class/amvecm/brightness1", aml_brightness);
}
void CAMLCodec::SetVideoSaturation(const int saturation)
{
  // output saturation range is -127 to 127 with default of 127.
  CSysfsPath("/sys/class/video/saturation", saturation);
}

void CAMLCodec::SetVideoRect(const CRect& DestRect)
{
  // this routine gets called every video frame
  // and is in the context of the renderer thread so
  // do not do anything stupid here.
  bool update = false;

  const CVideoSettings videoSettings = m_processInfo.GetVideoSettings();

  // video zoom adjustment.
  float zoom = videoSettings.m_CustomZoomAmount;
  if ((int)(zoom * 1000) != (int)(m_zoom * 1000))
  {
    m_zoom = zoom;
  }
  // enable vadj1
  if (!m_vadj1_enabled)
    m_vadj1_enabled = Enable_vadj1();
  // video contrast adjustment.
  int contrast = videoSettings.m_Contrast;
  if (contrast != m_contrast)
  {
    SetVideoContrast(contrast);
    m_contrast = contrast;
  }
  // video brightness adjustment.
  int brightness = videoSettings.m_Brightness;
  if (brightness != m_brightness)
  {
    SetVideoBrightness(brightness);
    m_brightness = brightness;
  }
  // video rate adjustment.
  unsigned int video_rate = GetDecoderVideoRate();
  const bool field_rate_now = (video_rate > 0) && m_hints.interlaced &&
                              (((video_rate + 1) / 2) == am_private->video_rate);
  if (field_rate_now)
    m_fieldRateHeld = true;
  const bool field_rate_held = m_fieldRateHeld;

  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto advancedSettings =
      settingsComponent ? settingsComponent->GetAdvancedSettings() : nullptr;
  const bool field_rate_hold_enabled = !advancedSettings || advancedSettings->m_videoRateFieldHold;

  const unsigned int videorate_key = (field_rate_now ? 4u : 0u) |
                                    (field_rate_held ? 2u : 0u) |
                                    (field_rate_hold_enabled ? 1u : 0u);
  LOG_THROTTLE_ONCHANGE(LOGDEBUG, LOGVIDEO, videorate_key, 1000,
                        "videorate: kernel={:d} current={:d} interlaced={} doubled={} "
                        "now={} held={} knob={} speed={:d} poll={:d} opened={}",
                        video_rate, am_private ? am_private->video_rate : 0u, m_hints.interlaced,
                        m_hints.fpsrate_doubled, field_rate_now, field_rate_held,
                        field_rate_hold_enabled, m_speed, m_pollDevice.load(), m_opened);

  if (field_rate_held && field_rate_hold_enabled)
    video_rate = 0;

  if (video_rate > 0 && video_rate != am_private->video_rate)
  {
    logM(LOGDEBUG, "decoder fps has changed, video_rate adjusted from {:d} to {:d}", am_private->video_rate, video_rate);
    am_private->video_rate = video_rate;
  }

  // video view mode
  int view_mode = videoSettings.m_ViewMode;
  if (m_view_mode != view_mode)
  {
    m_view_mode = view_mode;
    update = true;
  }

  // GUI stereo mode/view.
  RENDER_STEREO_MODE guiStereoMode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  if (m_guiStereoMode != guiStereoMode)
  {
    m_guiStereoMode = guiStereoMode;
    update = true;
  }
  RENDER_STEREO_VIEW guiStereoView = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();
  if (m_guiStereoView != guiStereoView)
  {
    // left/right/top/bottom eye,
    // this might change every other frame.
    // we do not care but just track it.
    m_guiStereoView = guiStereoView;
  }

  // dest_rect
  CRect dst_rect = DestRect;

  // handle orientation
  switch (am_private->video_rotation_degree)
  {
    case 0:
    case 2:
      break;

    case 1:
    case 3:
      {
        float scale = static_cast<float>(dst_rect.Height()) / dst_rect.Width();
        int diff = (int) ((dst_rect.Height()*scale - dst_rect.Width()) / 2);
        dst_rect = CRect(DestRect.x1 - diff, DestRect.y1, DestRect.x2 + diff, DestRect.y2);
      }
  }

  if (m_dst_rect != dst_rect)
  {
    m_dst_rect  = dst_rect;
    update = true;
  }

  RESOLUTION video_res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  if (m_video_res != video_res)
  {
    m_video_res = video_res;
    update = true;
  }

  if (!update)
    return;

  CRect gui, display;

  const RESOLUTION_INFO& video_res_info = CDisplaySettings::GetInstance().GetResolutionInfo(video_res);
  display = m_display_rect = CRect(0, 0, video_res_info.iScreenWidth, video_res_info.iScreenHeight);
  gui = CRect(0, 0, video_res_info.iWidth, video_res_info.iHeight);

  if (gui != display)
  {
    float xscale = display.Width() / gui.Width();
    float yscale = display.Height() / gui.Height();
    dst_rect.x1 *= xscale;
    dst_rect.x2 *= xscale;
    dst_rect.y1 *= yscale;
    dst_rect.y2 *= yscale;
  }

  RENDER_STEREO_MODE effectiveStereoMode = m_guiStereoMode;
  const bool framePacking = (video_res_info.dwFlags & D3DPRESENTFLAG_MODE3DFP) != 0;
  if (effectiveStereoMode == RENDER_STEREO_MODE_HARDWAREBASED && !framePacking)
    effectiveStereoMode = RENDER_STEREO_MODE_OFF;
  if (effectiveStereoMode == RENDER_STEREO_MODE_OFF &&
      am_private->video_format == VFORMAT_H264MVC && framePacking)
    effectiveStereoMode = RENDER_STEREO_MODE_HARDWAREBASED;

  if (effectiveStereoMode == RENDER_STEREO_MODE_MONO)
  {
    std::string videoStereoMode = m_processInfo.GetVideoStereoMode();
    if (videoStereoMode == "left_right" || videoStereoMode == "right_left")
      dst_rect.x2 *= 2.0f;
    else if (videoStereoMode == "top_bottom" || videoStereoMode == "bottom_top")
      dst_rect.y2 *= 2.0f;
  }
  else if (effectiveStereoMode == RENDER_STEREO_MODE_SPLIT_VERTICAL)
  {
    dst_rect.x2 *= 2.0f;
  }
  else if (effectiveStereoMode == RENDER_STEREO_MODE_SPLIT_HORIZONTAL)
  {
    dst_rect.y2 *= 2.0f;
  }
  else if (effectiveStereoMode == RENDER_STEREO_MODE_HARDWAREBASED)
  {
    // 3D frame packed output: get the screen height from the graphic context
    // (will work in fullscreen mode only)
    RESOLUTION_INFO info = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
    dst_rect.y2 = info.iHeight * 2 + info.iBlanking;
  }

  if (am_private->video_format != VFORMAT_H264MVC)
  {
    // The video driver may still be in MVC mode after the HDMI sink changes.
    aml_set_3d_video_mode(MODE_3D_DISABLE, false, 3);
  }
  else if (aml_display_support_3d())
  {
    const int mvc_view_mode = m_processInfo.GetVideoStereoMode() == "block_lr" ? 3 : 2;
    switch (effectiveStereoMode)
    {
      case RENDER_STEREO_MODE_HARDWAREBASED:
        aml_set_3d_video_mode(MODE_3D_ENABLE | MODE_3D_FA, true, mvc_view_mode);
        break;
      case RENDER_STEREO_MODE_SPLIT_VERTICAL:
        aml_set_3d_video_mode(MODE_3D_OUT_LR | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
        break;
      case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
        aml_set_3d_video_mode(MODE_3D_OUT_TB | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
        break;
      default:
        aml_set_3d_video_mode(MODE_3D_TO_2D_R | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
        break;
    }
  }

  logM(LOGDEBUG, "display({:d},{:d},{:d},{:d})",
                 (int)m_display_rect.x1,      (int)m_display_rect.y1,
                 (int)m_display_rect.Width(), (int)m_display_rect.Height());

  logM(LOGDEBUG, "gui({:d},{:d},{:d},{:d})",
                 (int)gui.x1,      (int)gui.y1,
                 (int)gui.Width(), (int)gui.Height());

  logM(LOGDEBUG, "m_dst_rect({:d},{:d},{:d},{:d})",
                 (int)m_dst_rect.x1,      (int)m_dst_rect.y1,
                 (int)m_dst_rect.Width(), (int)m_dst_rect.Height());

  logM(LOGDEBUG, "dst_rect({:d},{:d},{:d},{:d})",
                 (int)dst_rect.x1,      (int)dst_rect.y1,
                 (int)dst_rect.Width(), (int)dst_rect.Height());

  logM(LOGDEBUG, "m_guiStereoMode({:d}) effective({:d})", m_guiStereoMode, effectiveStereoMode);
  logM(LOGDEBUG, "m_guiStereoView({:d})", m_guiStereoView);

  // goofy 0/1 based difference in aml axis coordinates.
  // fix them.
  dst_rect.x2--;
  dst_rect.y2--;

  char video_axis[256] = {};
  sprintf(video_axis, "%d %d %d %d", (int)dst_rect.x1, (int)dst_rect.y1, (int)dst_rect.x2, (int)dst_rect.y2);

  int screen_mode = CDisplaySettings::GetInstance().IsNonLinearStretched() ? 4 : 1;

  CSysfsPath("/sys/class/video/axis", video_axis);
  CSysfsPath("/sys/class/video/screen_mode", screen_mode);

}

void CAMLCodec::SetVideoRate(int videoRate) const {
  if (am_private)
    am_private->video_rate = videoRate;
}

unsigned int CAMLCodec::GetDecoderVideoRate() const {
  if (m_speed != DVD_PLAYSPEED_NORMAL || m_pollDevice < 0)
    return 0;

  if (!m_opened || !am_private || am_private->vcodec.handle < 0)
    return 0;

  struct vdec_info vi = {};
  if (m_dll->codec_get_vdec_info(&am_private->vcodec, &vi) == 0 && vi.frame_dur > 0)
    return vi.frame_dur;
  else
    return 0;
}

static bool ScaleHdrRational(AVRational value, int scale, int limit, int& result)
{
  if (value.num < 0 || value.den <= 0)
    return false;

  const int64_t scaled = static_cast<int64_t>(value.num) * scale;
  if (scaled > static_cast<int64_t>(limit) * value.den)
    return false;

  result = static_cast<int>((scaled + value.den / 2) / value.den);
  return true;
}

static bool ScaleHdrChromaticity(const AVRational (&xy)[2], int (&scaled)[2])
{
  if (!ScaleHdrRational(xy[0], 50000, 50000, scaled[0]) ||
      !ScaleHdrRational(xy[1], 50000, 50000, scaled[1]) ||
      (scaled[0] == 0 && scaled[1] == 0))
    return false;

  return static_cast<int64_t>(xy[0].num) * xy[1].den +
             static_cast<int64_t>(xy[1].num) * xy[0].den <=
         static_cast<int64_t>(xy[0].den) * xy[1].den;
}

static void AppendHdrStaticMetadata(std::ostream& stream,
                                    const CDVDStreamInfo& hints,
                                    bool sendBaseCicp = false)
{
  if (hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
    return;

  int primaries[3][2] = {};
  int white[2] = {};
  int peak = 0;
  int minimum = 0;
  const auto& mastering = hints.masteringMetadata;
  const bool avs2 = hints.codec == AV_CODEC_ID_AVS2;
  const bool pq = hints.colorTransferCharacteristic == AVCOL_TRC_SMPTE2084;
  const bool hasLuminance =
      mastering && mastering->has_luminance &&
      ScaleHdrRational(mastering->max_luminance, 10000, 100000000, peak) &&
      ScaleHdrRational(mastering->min_luminance, 10000, 65535, minimum) && peak > 0 &&
      static_cast<int64_t>(mastering->min_luminance.num) * mastering->max_luminance.den <=
          static_cast<int64_t>(mastering->max_luminance.num) * mastering->min_luminance.den;
  const bool hasMastering =
      hasLuminance && mastering->has_primaries &&
      ScaleHdrChromaticity(mastering->display_primaries[0], primaries[0]) &&
      ScaleHdrChromaticity(mastering->display_primaries[1], primaries[1]) &&
      ScaleHdrChromaticity(mastering->display_primaries[2], primaries[2]) &&
      ScaleHdrChromaticity(mastering->white_point, white);
  const auto& light = hints.contentLightMetadata;
  const unsigned int maxCll = light && light->MaxCLL <= 65535 ? light->MaxCLL : 0;
  const unsigned int maxFall = light && light->MaxFALL <= 65535 ? light->MaxFALL : 0;

  const bool sendLuminance = hasMastering || (avs2 && hasLuminance);
  const bool hasStaticHdr = sendLuminance || maxCll || maxFall;
  if (hasStaticHdr)
  {
    // Older vavs2 drivers interpret HDRStaticInfo as complete PQ mastering metadata.
    const bool legacy = !avs2 || (!hints.transferInferred && pq && hasMastering);
    stream << (legacy ? "HDRStaticInfo:1;" : "avs2_static_metadata:1;");
  }
  if (hasMastering)
  {
    static constexpr char names[] = "RGB";
    for (unsigned int i = 0; i < 3; ++i)
      stream << 'm' << names[i] << ".x:" << primaries[i][0] << ";m" << names[i]
             << ".y:" << primaries[i][1] << ';';
    stream << "mW.x:" << white[0] << ";mW.y:" << white[1] << ';';
  }
  if (sendLuminance)
    stream << "mMaxDL:" << peak << ";mMinDL:" << minimum << ';';
  if (maxCll || maxFall)
    stream << "mCLLPresent:1;mMaxCLL:" << maxCll << ";mMaxFALL:" << maxFall << ';';
  const bool hlg = hints.colorTransferCharacteristic == AVCOL_TRC_ARIB_STD_B67;
  if (!hints.transferInferred && (hasStaticHdr || sendBaseCicp) && (pq || (sendBaseCicp && hlg)) &&
      hints.colorPrimaries == AVCOL_PRI_BT2020 &&
      (hints.colorSpace == AVCOL_SPC_BT2020_NCL ||
       (sendBaseCicp && hints.colorSpace == AVCOL_SPC_BT2020_CL)))
  {
    stream << "mTransfer:" << static_cast<int>(hints.colorTransferCharacteristic)
           << ";mPrimaries:9;mMatrix:" << static_cast<int>(hints.colorSpace) << ';';
    if (avs2 && (hints.colorRange == AVCOL_RANGE_MPEG || hints.colorRange == AVCOL_RANGE_JPEG))
      stream << "mFullRange:" << (hints.colorRange == AVCOL_RANGE_JPEG ? 1 : 0) << ';';
  }
}

void CAMLCodec::SetDecoderConfig()
{
  if (am_private->video_format == VFORMAT_AVS2)
  {
    // vavs2 computes inverse DAR as height * ratio / width, in units of 1/256.
    // Values 1..4 have legacy meanings. Use square samples for unknown geometry.
    unsigned int ratio = 0x100;
    if (m_hints.width > 0 && m_hints.height > 0 && m_hints.aspect > 0.0)
    {
      const double scale = std::round(256.0 * m_hints.width / m_hints.height / m_hints.aspect);
      if (scale >= 5.0 && scale <= 65535.0)
        ratio = static_cast<unsigned int>(scale);
    }
    am_private->vcodec.am_sysinfo.ratio = ratio;
  }
  m_decoderConfig = GetHDRStaticMetadata();
  am_private->vcodec.config = m_decoderConfig.empty() ? nullptr : m_decoderConfig.data();
  am_private->vcodec.config_len = static_cast<int>(m_decoderConfig.size());
}

std::string CAMLCodec::GetHDRStaticMetadata() const
{
  std::stringstream stream;
  std::string config_data;

  switch(am_private->video_format)
  {
    case VFORMAT_HEVC:
      if (m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
          m_hints.dovi_el_type == DOVIELType::TYPE_FEL &&
          am_private->gcodec.dv_enable &&
          am_private->gcodec.dec_mode == STREAM_TYPE_STREAM)
        stream << "hevc_fel_preroll:1;";
      else if (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
               m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS ||
               (m_manageHdr && (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID ||
                                (m_hints.dynamicHdrFormats & STREAM_DYN_HDR_VIVID))))
        AppendHdrStaticMetadata(stream, m_hints);
      config_data = stream.str();
      break;
    // add static HDR metadata for VP9 content
    case VFORMAT_VP9:
      if (m_hints.masteringMetadata)
      {
        // for more information, see CTA+861.3-A standard document
        static const double MAX_CHROMATICITY = 50000;
        static const double MAX_LUMINANCE = 10000;
        stream << "HDRStaticInfo:1";
        stream << ";mR.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mR.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mMaxDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->max_luminance) * MAX_LUMINANCE + 0.5);
        stream << ";mMinDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->min_luminance) * MAX_LUMINANCE + 0.5);
        if (m_hints.contentLightMetadata)
        {
          stream << ";mCLLPresent:1";
          stream << ";mMaxCLL:" << m_hints.contentLightMetadata->MaxCLL;
          stream << ";mMaxFALL:" << m_hints.contentLightMetadata->MaxFALL;
        }
        if (m_hints.colorTransferCharacteristic != AVCOL_TRC_UNSPECIFIED)
          stream << ";mTransfer:" << static_cast<int>(m_hints.colorTransferCharacteristic);
        config_data = stream.str();
      }
      else if (m_manageHdr)
      {
        AppendHdrStaticMetadata(stream, m_hints, true);
        config_data = stream.str();
      }
      break;
    case VFORMAT_AV1:
      stream << "av1_max_pic_w:" << m_hints.width;
      stream << ";av1_max_pic_h:" << m_hints.height << ';';
      AppendHdrStaticMetadata(stream, m_hints, m_manageHdr);
      config_data = stream.str();
      break;
    case VFORMAT_AVS2:
      AppendHdrStaticMetadata(stream, m_hints, true);
      config_data = stream.str();
      break;
    case VFORMAT_H264:
      [[fallthrough]];
    case VFORMAT_H264_4K2K:
      config_data = stream.str();
      break;
    default:
      break;
  }
  if (!config_data.empty())
    CLog::Log(LOGDEBUG, "CAMLCodec::GetHDRStaticMetadata - Created the following config: {}", config_data);
  return config_data;
}
