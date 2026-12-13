/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "addons/addoninfo/AddonInfo.h"
#include "addons/addoninfo/AddonType.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDDemuxClient.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDDemuxFFmpeg.h"
#include "cores/VideoPlayer/DVDDemuxers/DemuxMultiSource.h"
#include "cores/VideoPlayer/DVDInputStreams/DVDInputStreamFFmpeg.h"
#include "cores/VideoPlayer/DVDInputStreams/InputStreamAddon.h"
#include "cores/VideoPlayer/VideoPlayerStreamLifecycle.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#ifdef KODI_STREAM_ABORT_STANDALONE
#include "LangInfo.h"
#include "ServiceBroker.h"
#include "Util.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDFactoryDemuxer.h"
#include "cores/VideoPlayer/DVDDemuxers/DVDDemuxUtils.h"
#include "cores/VideoPlayer/DVDInputStreams/DVDFactoryInputStream.h"
#include "cores/VideoPlayer/DVDInputStreams/DVDInputStreamNavigator.h"
#include "cores/VideoPlayer/IVideoPlayer.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/CurlFile.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "filesystem/IFile.h"
#include "filesystem/SpecialProtocol.h"
#include "filesystem/StackDirectory.h"
#include "guilib/GUIListItemLayout.h"
#include "guilib/LocalizeStrings.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/CharsetConverter.h"
#include "utils/FileExtensionProvider.h"
#include "utils/LangCodeExpander.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <netinet/in.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

extern "C"
{
#include <libavutil/dict.h>
}
#endif

using namespace std::chrono_literals;

namespace
{
class Gate
{
public:
  bool Enter()
  {
    std::unique_lock lock(m_mutex);
    m_entered = true;
    m_event.notify_all();
    return m_event.wait_for(lock, 5s, [this] { return m_released; });
  }

  bool WaitForEntry()
  {
    std::unique_lock lock(m_mutex);
    return m_event.wait_for(lock, 5s, [this] { return m_entered; });
  }

  void Release()
  {
    std::lock_guard lock(m_mutex);
    m_released = true;
    m_event.notify_all();
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_event;
  bool m_entered{false};
  bool m_released{false};
};

class Input : public CDVDInputStream
{
public:
  explicit Input(std::string path = "stream.bin") : CDVDInputStream(DVDSTREAM_TYPE_MEMORY, Item(path))
  {
  }

  int Read(uint8_t*, int) override { return 0; }
  int64_t Seek(int64_t, int whence) override { return whence == SEEK_POSSIBLE ? 0 : -1; }
  int64_t GetLength() override { return 0; }
  bool IsEOF() override { return false; }

  static CFileItem Item(const std::string& path)
  {
    CFileItem item;
    item.SetPath(path);
    return item;
  }
};

std::vector<uint8_t> WaveBytes()
{
  // Mono PCM at 8 kHz, 8192 bytes of samples.
  constexpr std::array<uint8_t, 44> header{
      'R', 'I', 'F', 'F', 0x24, 0x20, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
      16, 0, 0, 0, 1, 0, 1, 0, 0x40, 0x1f, 0, 0, 0x80, 0x3e, 0, 0, 2, 0, 16, 0,
      'd', 'a', 't', 'a', 0, 0x20, 0, 0};
  std::vector<uint8_t> data(header.begin(), header.end());
  data.resize(header.size() + 8192);
  return data;
}

class WaveInput : public Input
{
public:
  explicit WaveInput(Gate* readGate = nullptr)
    : Input("stream.wav"), m_bytes(WaveBytes()), m_readGate(readGate)
  {
  }

  int Read(uint8_t* buffer, int size) override
  {
    if (m_offset == 0 && m_readGate && !m_readGate->Enter())
      return 0;
    const auto count = std::min(static_cast<size_t>(size), m_bytes.size() - m_offset);
    std::copy_n(m_bytes.data() + m_offset, count, buffer);
    m_offset += count;
    return static_cast<int>(count);
  }

  int64_t GetLength() override { return m_bytes.size(); }

  void Abort() override
  {
    CDVDInputStream::Abort();
    if (m_readGate)
      m_readGate->Release();
  }

private:
  std::vector<uint8_t> m_bytes;
  size_t m_offset{0};
  Gate* m_readGate;
};

class L16Input : public Input
{
public:
  explicit L16Input(CDVDDemuxFFmpeg& demuxer) : m_demuxer(demuxer) { m_content = "audio/l16"; }

  CURL GetURL() override
  {
    // The L16 options are read after the custom AVIO context is attached.
    auto* io = m_demuxer.m_pFormatContext->pb;
    attached = io != nullptr;
    customIO = (m_demuxer.m_pFormatContext->flags & AVFMT_FLAG_CUSTOM_IO) != 0;
#ifdef KODI_STREAM_ABORT_STANDALONE
    if (io)
    {
      contextAddress = reinterpret_cast<uintptr_t>(io);
      bufferAddress = reinterpret_cast<uintptr_t>(io->buffer);
    }
#endif
    Abort();
    return CURL{};
  }

  bool attached{false};
  bool customIO{false};
#ifdef KODI_STREAM_ABORT_STANDALONE
  uintptr_t contextAddress{0};
  uintptr_t bufferAddress{0};
#endif

private:
  CDVDDemuxFFmpeg& m_demuxer;
};

class ClientInput : public Input, public CDVDInputStream::IDemux
{
public:
  ClientInput(std::string path, bool opened, Gate* openGate = nullptr, int blockOnCall = 1)
    : Input(std::move(path)), m_opened(opened), m_openGate(openGate), m_blockOnCall(blockOnCall)
  {
  }

  CDVDInputStream::IDemux* GetIDemux() override { return this; }
  bool OpenDemux() override
  {
    ++opens;
    if (m_openGate && opens == m_blockOnCall && !m_openGate->Enter())
      return false;
    return m_opened;
  }
  DemuxPacket* ReadDemux() override { return nullptr; }
  CDemuxStream* GetStream(int) const override { return nullptr; }
  std::vector<CDemuxStream*> GetStreams() const override { return {}; }
  int GetNrOfStreams() const override { return 0; }
  void SetSpeed(int) override {}
  bool SeekTime(double, bool, double*) override { return true; }
  void AbortDemux() override
  {
    ++aborts;
    if (m_openGate)
      m_openGate->Release();
  }
  void FlushDemux() override {}

  int opens{0};
  std::atomic<int> aborts{0};

private:
  bool m_opened;
  Gate* m_openGate;
  int m_blockOnCall;
};

class MultiInput : public CInputStreamMultiSource
{
public:
  MultiInput() : CInputStreamMultiSource(nullptr, Input::Item("main.wav"), {}) {}

  MultiInput(IVideoPlayer* player, const std::vector<std::string>& paths)
    : CInputStreamMultiSource(player, Input::Item(paths.front()), paths)
  {
  }

  void Add(InputStreamPtr input)
  {
    std::lock_guard lock(m_streamsMutex);
    m_InputStreams.push_back(std::move(input));
  }

  size_t Size() const
  {
    std::lock_guard lock(m_streamsMutex);
    return m_InputStreams.size();
  }
};

class LifetimeInput : public Input
{
public:
  explicit LifetimeInput(std::function<void()> destroyed) : m_destroyed(std::move(destroyed)) {}
  ~LifetimeInput() override { m_destroyed(); }

private:
  std::function<void()> m_destroyed;
};

class LifetimeDemuxer : public CDVDDemux
{
public:
  explicit LifetimeDemuxer(std::shared_ptr<CDVDInputStream> input,
                           std::function<void()> abort = {},
                           std::function<void()> destroyed = {})
    : m_input(std::move(input)), m_abort(std::move(abort)), m_destroyed(std::move(destroyed))
  {
  }
  ~LifetimeDemuxer() override
  {
    if (m_destroyed)
      m_destroyed();
  }

  void Abort() override
  {
    if (m_abort)
      m_abort();
  }
  bool Reset() override { return false; }
  void Flush() override {}
  DemuxPacket* Read() override { return nullptr; }
  bool SeekTime(double, bool, double*) override { return false; }
  std::vector<CDemuxStream*> GetStreams() const override { return {}; }
  int GetNrOfStreams() const override { return 0; }

protected:
  CDemuxStream* GetStream(int) const override { return nullptr; }

private:
  std::shared_ptr<CDVDInputStream> m_input;
  std::function<void()> m_abort;
  std::function<void()> m_destroyed;
};

class PlayerStreams : public CVideoPlayerStreamLifecycle
{
public:
  using CVideoPlayerStreamLifecycle::AbortActiveStreams;
  using CVideoPlayerStreamLifecycle::IsOpenCancelled;
  using CVideoPlayerStreamLifecycle::m_bAbortRequest;
  using CVideoPlayerStreamLifecycle::m_bCloseRequest;
  using CVideoPlayerStreamLifecycle::m_error;
  using CVideoPlayerStreamLifecycle::PublishDemuxer;
  using CVideoPlayerStreamLifecycle::PublishInputStream;
  using CVideoPlayerStreamLifecycle::PublishProbeDemuxer;
  using CVideoPlayerStreamLifecycle::PublishProbeInputStream;
  using CVideoPlayerStreamLifecycle::PublishSubtitleCatchupDemuxer;
  using CVideoPlayerStreamLifecycle::PublishSubtitleCatchupInput;
  using CVideoPlayerStreamLifecycle::PublishSubtitleDemuxer;
  using CVideoPlayerStreamLifecycle::RecordOpenFailure;
  using CVideoPlayerStreamLifecycle::RetireAllStreams;
  using CVideoPlayerStreamLifecycle::RetireDemuxer;
  using CVideoPlayerStreamLifecycle::RetireProbeStreams;
  using CVideoPlayerStreamLifecycle::RetireSubtitleCatchupStreams;
};

#ifdef KODI_STREAM_ABORT_STANDALONE
class HttpServer
{
public:
  struct Response
  {
    std::string body;
    bool failFirstRequest{false};
    Gate* gate{nullptr};
  };
  using Routes = std::map<std::string, Response>;

  struct Request
  {
    std::string path;
    std::string headers;
  };

  explicit HttpServer(Routes routes) : m_routes(std::move(routes))
  {
    m_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (m_socket < 0)
      throw std::runtime_error("Failed to create loopback HTTP socket");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t addressSize = sizeof(address);
    if (bind(m_socket, reinterpret_cast<sockaddr*>(&address), addressSize) < 0 ||
        getsockname(m_socket, reinterpret_cast<sockaddr*>(&address), &addressSize) < 0 ||
        listen(m_socket, 8) < 0)
    {
      close(m_socket);
      throw std::runtime_error("Failed to listen on loopback HTTP socket");
    }
    m_baseUrl = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    m_server = std::thread([this] { Serve(); });
  }

  ~HttpServer()
  {
    shutdown(m_socket, SHUT_RDWR);
    m_server.join();
    close(m_socket);
  }

  std::string Url(std::string_view path) const { return m_baseUrl + std::string(path); }

  std::vector<Request> Requests() const
  {
    std::lock_guard lock(m_mutex);
    return m_requests;
  }

  size_t Count(std::string_view path) const
  {
    std::lock_guard lock(m_mutex);
    return std::count_if(m_requests.begin(), m_requests.end(),
                         [path](const Request& request) { return request.path == path; });
  }

private:
  static bool SendAll(int client, std::string_view data)
  {
    while (!data.empty())
    {
      const auto sent = send(client, data.data(), data.size(), MSG_NOSIGNAL);
      if (sent <= 0)
        return false;
      data.remove_prefix(sent);
    }
    return true;
  }

  void Serve()
  {
    for (int client; (client = accept(m_socket, nullptr, nullptr)) >= 0; close(client))
    {
      const timeval timeout{5, 0};
      setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      Respond(client);
    }
  }

  void Respond(int client)
  {
    std::string request;
    char buffer[2048];
    while (request.size() < 8192 && request.find("\r\n\r\n") == std::string::npos)
    {
      const auto received = recv(client, buffer, sizeof(buffer), 0);
      if (received <= 0)
        return;
      request.append(buffer, received);
    }
    const auto pathStart = request.find(' ');
    const auto pathEnd = request.find(' ', pathStart + 1);
    if (pathStart == std::string::npos || pathEnd == std::string::npos)
      return;

    const auto path = request.substr(pathStart + 1, pathEnd - pathStart - 1);
    const bool first = Count(path) == 0;
    {
      std::lock_guard lock(m_mutex);
      m_requests.push_back({path, std::move(request)});
    }
    const auto route = m_routes.find(path);
    if (route == m_routes.end() || (first && route->second.failFirstRequest))
    {
      SendAll(client, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
      return;
    }

    const auto& response = route->second;
    if (response.gate && !response.gate->Enter())
      return;
    const std::string headers = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " +
                                std::to_string(response.body.size()) + "\r\n\r\n";
    if (SendAll(client, headers))
      SendAll(client, response.body);
  }

  const Routes m_routes;
  int m_socket;
  std::string m_baseUrl;
  mutable std::mutex m_mutex;
  std::vector<Request> m_requests;
  std::thread m_server;
};

constexpr std::array<std::string_view, 3> HLS_VARIANTS{"high", "low", "mid"};
constexpr std::array<int, 3> HLS_BANDWIDTHS{1800000, 400000, 900000};
constexpr std::array<std::string_view, 3> HLS_RESOLUTIONS{"320x180", "160x90", "240x136"};

std::string MediaPlaylist(std::string_view segment)
{
  return "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-PLAYLIST-TYPE:VOD\n"
         "#EXTINF:4.000,\n" +
         std::string(segment) + "\n#EXT-X-ENDLIST\n";
}

std::string ReadHLSSegment(std::string_view fileName)
{
  const std::string path = std::string(KODI_HLS_TEST_FIXTURES) + '/' + std::string(fileName);
  std::ifstream file(path, std::ios::binary);
  EXPECT_TRUE(file) << path;
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

HttpServer::Routes HLSRoutes(std::array<std::string_view, 3> resolutions = HLS_RESOLUTIONS,
                            size_t variants = HLS_VARIANTS.size())
{
  HttpServer::Routes routes;
  std::string master = "#EXTM3U\n";
  static const auto audio = ReadHLSSegment("audio.ts");
  static const std::array video{ReadHLSSegment("high.ts"), ReadHLSSegment("low.ts"),
                               ReadHLSSegment("mid.ts")};
  const auto addAudio = [&](const std::string& group, const std::string& name) {
    const std::string prefix = "/audio-" + name;
    master += "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"" + group + "\",NAME=\"" + name +
              "\",URI=\"" + prefix + ".m3u8\"\n";
    routes.emplace(prefix + ".m3u8", HttpServer::Response{MediaPlaylist(prefix + ".ts")});
    routes.emplace(prefix + ".ts", HttpServer::Response{audio});
  };

  for (size_t i = 0; i < HLS_VARIANTS.size(); ++i)
  {
    const std::string variant(HLS_VARIANTS[i]);
    const std::string prefix = "/video-" + variant;
    addAudio(variant, variant);
    if (i >= variants)
      continue;
    master += "#EXT-X-STREAM-INF:BANDWIDTH=" + std::to_string(HLS_BANDWIDTHS[i]);
    if (!resolutions[i].empty())
      master += ",RESOLUTION=" + std::string(resolutions[i]);
    master += ",AUDIO=\"" + variant + "\"\n" + prefix + ".m3u8\n";
    routes.emplace(prefix + ".m3u8", HttpServer::Response{MediaPlaylist(prefix + ".ts")});
    routes.emplace(prefix + ".ts", HttpServer::Response{video[i]});
  }
  addAudio("high", "high-alt");
  routes.emplace("/master.m3u8", HttpServer::Response{std::move(master)});
  return routes;
}

CFileItem HttpInputItem(const std::string& url)
{
  auto item = Input::Item(url + "|X-Request-ID=r10-open&Cookie=session%3Dr10&User-Agent=R10-test");
  item.SetProperty("mkv_edition", 2);
  return item;
}

void ExpectHttpOptions(const HttpServer& server, std::string_view path)
{
  for (const auto& request : server.Requests())
  {
    if (request.path != path)
      continue;
    EXPECT_NE(request.headers.find("\r\nX-Request-ID: r10-open\r\n"), std::string::npos);
    EXPECT_NE(request.headers.find("\r\nCookie: session=r10\r\n"), std::string::npos);
    EXPECT_NE(request.headers.find("\r\nUser-Agent: R10-test\r\n"), std::string::npos);
  }
}

void ExpectHLSSegmentRequests(const HttpServer& server, size_t selected)
{
  EXPECT_EQ(server.Count("/master.m3u8"), 1U);
  for (size_t i = 0; i < HLS_VARIANTS.size(); ++i)
  {
    const std::string variant(HLS_VARIANTS[i]);
    for (const auto* prefix : {"/video-", "/audio-"})
    {
      for (const auto* extension : {".m3u8", ".ts"})
      {
        const std::string path = prefix + variant + extension;
        if (i == selected)
          EXPECT_GT(server.Count(path), 0U) << path;
        else
          EXPECT_EQ(server.Count(path), 0U) << path;
      }
    }
  }
  EXPECT_EQ(server.Count("/audio-high-alt.m3u8") > 0, selected == 0);
  EXPECT_EQ(server.Count("/audio-high-alt.ts") > 0, selected == 0);
}

void ExpectProgramBandwidth(const AVProgram& program, int bandwidth)
{
  const auto* tag = av_dict_get(program.metadata, "variant_bitrate", nullptr, 0);
  ASSERT_NE(tag, nullptr);
  EXPECT_EQ(tag->value, std::to_string(bandwidth));
}

void ExpectAudioVideoPackets(CDVDDemuxFFmpeg& demuxer)
{
  bool audio = false;
  bool video = false;
  for (int i = 0; i < 128 && !(audio && video); ++i)
  {
    const std::unique_ptr<DemuxPacket, decltype(&CDVDDemuxUtils::FreeDemuxPacket)> packet(
        demuxer.Read(), CDVDDemuxUtils::FreeDemuxPacket);
    if (!packet)
      break;
    if (packet->iSize <= 0)
      continue;
    const auto* stream = demuxer.GetStream(packet->iStreamId);
    ASSERT_NE(stream, nullptr);
    audio |= stream->type == STREAM_AUDIO;
    video |= stream->type == STREAM_VIDEO;
  }
  EXPECT_TRUE(audio);
  EXPECT_TRUE(video);
}

struct FFmpegOpenCall
{
  std::string url;
  std::map<std::string, std::string> options;
  AVIOInterruptCB interrupt{};
  int result{0};
};

struct FFmpegCalls
{
  FFmpegCalls() { current = this; }
  ~FFmpegCalls() { current = nullptr; }

  static thread_local FFmpegCalls* current;
  int probeResult{0};
  int streamInfoResult{-1};
  std::string topLevelUrl;
  std::vector<FFmpegOpenCall> opens;
  int contextFrees{0};
  int bufferFrees{0};
  bool expireAfterOpen{false};
  bool clearOptionsOnFailure{false};
  bool exitOnOpenFailure{false};
  std::chrono::seconds clockAdvance{};
  CDVDInputStream* abortAfterOpen{nullptr};
  CDVDInputStream* abortAfterStreamInfo{nullptr};
  const L16Input* trackCustomIO{nullptr};
};

thread_local FFmpegCalls* FFmpegCalls::current = nullptr;
thread_local std::function<InputStreamPtr(const CFileItem&)> inputFactory;

class TestPlayer : public IVideoPlayer
{
  int OnDiscNavResult(void*, int) override { return 0; }
  void GetVideoResolution(unsigned int&, unsigned int&) override {}
};

class OpeningInput : public Input
{
public:
  explicit OpeningInput(Gate& gate) : m_gate(gate) {}

  bool Open() override { return m_gate.Enter(); }
  void Abort() override
  {
    CDVDInputStream::Abort();
    m_gate.Release();
  }

private:
  Gate& m_gate;
};
#endif
} // namespace

#ifdef KODI_STREAM_ABORT_STANDALONE
// Tap the real FFmpeg calls so cancellation can be injected at exact return boundaries.
extern "C" int __real_av_probe_input_buffer(AVIOContext*,
                                            const AVInputFormat**,
                                            const char*,
                                            void*,
                                            unsigned int,
                                            unsigned int);
extern "C" int __wrap_av_probe_input_buffer(AVIOContext* io,
                                            const AVInputFormat** format,
                                            const char* url,
                                            void* logContext,
                                            unsigned int offset,
                                            unsigned int maxProbeSize)
{
  const int result = __real_av_probe_input_buffer(io, format, url, logContext, offset, maxProbeSize);
  if (FFmpegCalls::current)
    FFmpegCalls::current->probeResult = result;
  return result;
}

extern "C" int __real_avformat_find_stream_info(AVFormatContext*, AVDictionary**);
extern "C" int __wrap_avformat_find_stream_info(AVFormatContext* format, AVDictionary** options)
{
  const int result = __real_avformat_find_stream_info(format, options);
  if (auto* calls = FFmpegCalls::current)
  {
    calls->streamInfoResult = result;
    if (calls->abortAfterStreamInfo)
      calls->abortAfterStreamInfo->Abort();
  }
  return result;
}

extern "C" int __real_avformat_open_input(AVFormatContext**,
                                          const char*,
                                          const AVInputFormat*,
                                          AVDictionary**);
extern "C" int __wrap_avformat_open_input(AVFormatContext** context,
                                          const char* url,
                                          const AVInputFormat* format,
                                          AVDictionary** options)
{
  auto* calls = FFmpegCalls::current;
  if (!calls || (!calls->topLevelUrl.empty() && (!url || calls->topLevelUrl != url)))
    return __real_avformat_open_input(context, url, format, options);

  FFmpegOpenCall open;
  if (url)
    open.url = url;
  if (*context)
    open.interrupt = (*context)->interrupt_callback;
  if (options)
    for (const AVDictionaryEntry* entry = nullptr; (entry = av_dict_iterate(*options, entry));)
      open.options.emplace(entry->key, entry->value);

  const int result = __real_avformat_open_input(context, url, format, options);
  open.result = result;
  calls->opens.emplace_back(std::move(open));
  if (calls->expireAfterOpen)
    calls->clockAdvance = 31s;
  if (calls->abortAfterOpen)
    calls->abortAfterOpen->Abort();
  if (result < 0)
  {
    if (calls->clearOptionsOnFailure)
      av_dict_free(options);
    if (calls->exitOnOpenFailure)
      return AVERROR_EXIT;
  }
  return result;
}

extern "C" void __real_av_free(void*);
extern "C" void __wrap_av_free(void* pointer)
{
  auto* calls = FFmpegCalls::current;
  if (pointer && calls && calls->trackCustomIO)
  {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (address == calls->trackCustomIO->contextAddress)
      ++calls->contextFrees;
    if (address == calls->trackCustomIO->bufferAddress)
      ++calls->bufferFrees;
  }
  __real_av_free(pointer);
}

extern "C" std::chrono::steady_clock::time_point __real__ZNSt6chrono3_V212steady_clock3nowEv();
extern "C" std::chrono::steady_clock::time_point __wrap__ZNSt6chrono3_V212steady_clock3nowEv()
{
  const auto now = __real__ZNSt6chrono3_V212steady_clock3nowEv();
  return FFmpegCalls::current ? now + FFmpegCalls::current->clockAdvance : now;
}

std::shared_ptr<CDVDInputStream> CDVDFactoryInputStream::CreateInputStream(IVideoPlayer*,
                                                                       const CFileItem& item,
                                                                       bool)
{
  return inputFactory(item);
}

CDVDDemux* CDVDFactoryDemuxer::CreateDemuxer(const std::shared_ptr<CDVDInputStream>& input, bool)
{
  auto demuxer = std::make_unique<CDVDDemuxClient>();
  return demuxer->Open(input) ? demuxer.release() : nullptr;
}

// Services for the stand-alone test executable. The regular Kodi test target uses its own.
CLog::CLog() = default;
CLog::~CLog() = default;
void CLog::OnSettingsLoaded() {}
void CLog::OnSettingChanged(const std::shared_ptr<const CSetting>&) {}
CLog& CLog::GetInstance()
{
  static CLog logger;
  return logger;
}
spdlog::level::level_enum CLog::MapLogLevel(int)
{
  return spdlog::level::off;
}
bool CLog::CanLogComponent(uint32_t) const
{
  return false;
}
bool CLog::IsLogLevelLogged(int) const
{
  return false;
}
void CLog::FormatAndLogInternal(spdlog::level::level_enum, uint32_t, fmt::string_view, fmt::format_args)
{
}

CServiceBroker::CServiceBroker() = default;
CServiceBroker::~CServiceBroker() = default;
CLog& CServiceBroker::GetLogging()
{
  static CLog logger;
  return logger;
}
std::shared_ptr<CSettingsComponent> CServiceBroker::GetSettingsComponent()
{
  static auto settings = std::make_shared<CSettingsComponent>();
  return settings;
}
bool CServiceBroker::IsAddonInterfaceUp()
{
  return false;
}

CSettingsComponent::CSettingsComponent() : m_advancedSettings(std::make_shared<CAdvancedSettings>())
{
}
CSettingsComponent::~CSettingsComponent() = default;
std::shared_ptr<CAdvancedSettings> CSettingsComponent::GetAdvancedSettings()
{
  return m_advancedSettings;
}
std::shared_ptr<CSettings> CSettingsComponent::GetSettings()
{
  return {};
}
CAdvancedSettings::CAdvancedSettings()
{
  m_videoFpsDetect = 1;
}
void CAdvancedSettings::OnSettingsLoaded() {}
void CAdvancedSettings::OnSettingsUnloaded() {}
void CAdvancedSettings::OnSettingChanged(const std::shared_ptr<const CSetting>&) {}
bool CSettings::GetBool(const std::string&) const
{
  return false;
}
int CSettingsBase::GetInt(const std::string&) const
{
  return 0;
}

CLangInfo::CRegion::CRegion() = default;
CLangInfo::CLangInfo() = default;
CLangInfo::~CLangInfo() = default;
void CLangInfo::OnSettingsLoaded() {}
void CLangInfo::OnSettingChanged(const std::shared_ptr<const CSetting>&) {}
std::string CLangCodeExpander::FindLanguageCodeWithSubtag(const std::string& code)
{
  return code;
}
CCharsetConverter::CCharsetConverter() = default;
void CCharsetConverter::OnSettingChanged(const std::shared_ptr<const CSetting>&) {}
bool CCharsetConverter::utf8ToW(const std::string&, std::wstring&, bool, bool, bool)
{
  return false;
}
void CGUIListItemLayout::FreeResources(bool)
{
  std::terminate();
}
KODI::GUILIB::GUIINFO::CGUIInfoBool::~CGUIInfoBool()
{
  std::terminate();
}
// Test items have no GUI layouts. Satisfy the reference in the inline layout destructor
// without bringing in the GUI control vtable and render system.
extern "C" void AbortTestDestroyGUIListGroup(void*) asm("_ZN13CGUIListGroupD1Ev");
void AbortTestDestroyGUIListGroup(void*)
{
  std::terminate();
}
CLocalizeStrings g_localizeStrings;
CLocalizeStrings::CLocalizeStrings() = default;
CLocalizeStrings::~CLocalizeStrings() = default;
const std::string& CLocalizeStrings::Get(uint32_t) const
{
  static const std::string empty;
  return empty;
}

CFileItem::CFileItem() : m_doContentLookup(false) {}
CFileItem::CFileItem(const std::string& path, bool folder) : CFileItem()
{
  SetPath(path);
  m_bIsFolder = folder;
}
CFileItem::CFileItem(const CFileItem& item) : CFileItem()
{
  *this = item;
}
CFileItem::~CFileItem() = default;
CFileItem& CFileItem::operator=(const CFileItem& item)
{
  CGUIListItem::operator=(item);
  m_strPath = item.m_strPath;
  m_strDynPath = item.m_strDynPath;
  m_mimetype = item.m_mimetype;
  m_doContentLookup = item.m_doContentLookup;
  return *this;
}
const std::string& CFileItem::GetDynPath() const
{
  return m_strDynPath.empty() ? m_strPath : m_strDynPath;
}
const CURL CFileItem::GetDynURL() const
{
  return CURL(GetDynPath());
}
void CFileItem::SetMimeTypeForInternetFile() {}
void CFileItem::Archive(CArchive&) {}
void CFileItem::Serialize(CVariant&) const {}
void CFileItem::ToSortable(SortItem&, Field) const {}
void CFileItem::SetLabel(const std::string&) {}

CFileItemList::CFileItemList() = default;
CFileItemList::~CFileItemList() = default;
void CFileItemList::Archive(CArchive&) {}
int CFileItemList::Size() const
{
  return 0;
}
CFileItemPtr CFileItemList::operator[](int)
{
  return {};
}

namespace XFILE
{
CFile::CFile() = default;
CFile::~CFile() = default;
void CFile::Close() {}
bool CFile::OpenForWrite(const std::string&, bool)
{
  return false;
}
bool CFile::Delete(const std::string&)
{
  return false;
}
int CFile::Stat(const std::string&, struct __stat64*)
{
  return -1;
}
ssize_t CFile::Read(void*, size_t) const
{
  return -1;
}
ssize_t CFile::Write(const void*, size_t) const
{
  return -1;
}
CFileStreamBuffer::~CFileStreamBuffer() = default;
CFileStreamBuffer::int_type CFileStreamBuffer::underflow()
{
  return traits_type::eof();
}
std::streamsize CFileStreamBuffer::showmanyc()
{
  return 0;
}
CFileStreamBuffer::pos_type CFileStreamBuffer::seekoff(off_type,
                                                      std::ios_base::seekdir,
                                                      std::ios_base::openmode)
{
  return pos_type(off_type(-1));
}
CFileStreamBuffer::pos_type CFileStreamBuffer::seekpos(pos_type, std::ios_base::openmode)
{
  return pos_type(off_type(-1));
}
bool CCurlFile::GetContentType(const CURL&, std::string&, const std::string&)
{
  return false;
}
bool CCurlFile::GetCookies(const CURL&, std::string&)
{
  return false;
}
bool CDirectory::Create(const std::string&)
{
  return false;
}
IDirectory::IDirectory() = default;
IDirectory::~IDirectory() = default;
bool IDirectory::IsAllowed(const CURL&) const
{
  return true;
}
CStackDirectory::CStackDirectory() = default;
CStackDirectory::~CStackDirectory() = default;
bool CStackDirectory::GetDirectory(const CURL&, CFileItemList&)
{
  return false;
}
bool CStackDirectory::ConstructStackPath(const std::vector<std::string>&, std::string&)
{
  return false;
}
std::string CStackDirectory::GetFirstStackedFile(const std::string& path)
{
  return path;
}
} // namespace XFILE

std::string CSpecialProtocol::TranslatePath(const std::string& path)
{
  return path;
}

CFileExtensionProvider& CServiceBroker::GetFileExtensionProvider()
{
  throw std::logic_error("unexpected file extension lookup in stream abort test");
}
bool CFileExtensionProvider::EncodedHostName(const std::string&) const
{
  return false;
}
void CResolutionUtils::GetMaxAllowedScreenResolution(unsigned int&, unsigned int&) {}
void CGUIDialogKaiToast::QueueNotification(eMessageType,
                                           const std::string&,
                                           const std::string&,
                                           unsigned int,
                                           bool,
                                           unsigned int)
{
}
ExternalStreamInfo CUtil::GetExternalStreamDetailsFromFilename(const std::string&, const std::string&)
{
  return {};
}
std::string CUtil::MakeLegalFileName(std::string path, int)
{
  return path;
}
std::string CUtil::ValidatePath(std::string path, bool)
{
  return path;
}
bool CDVDInputStreamNavigator::SelectMainTitle()
{
  return false;
}
bool aml_display_support_3d()
{
  return false;
}
bool aml_dolby_vision_enabled()
{
  return false;
}

namespace KODI::TIME
{
int SystemTimeToFileTime(const SystemTime*, FileTime*)
{
  return 0;
}
int FileTimeToSystemTime(const FileTime*, SystemTime*)
{
  return 0;
}
} // namespace KODI::TIME

namespace ADDON
{
IAddonInstanceHandler::IAddonInstanceHandler(ADDON_TYPE type,
                                             const AddonInfoPtr& info,
                                             AddonInstanceId instance,
                                             KODI_HANDLE parent,
                                             const std::string& work)
  : m_type(type), m_instanceId(instance), m_uniqueWorkID(work), m_parentInstance(parent),
    m_addonInfo(info)
{
}
IAddonInstanceHandler::~IAddonInstanceHandler() = default;
ADDON_STATUS IAddonInstanceHandler::CreateInstance()
{
  return ADDON_STATUS_UNKNOWN;
}
void IAddonInstanceHandler::DestroyInstance() {}
} // namespace ADDON
#endif

TEST(TestStreamAbort, BaseInputRemainsAbortedAcrossOpen)
{
  Input input;
  EXPECT_TRUE(input.Open());
  EXPECT_FALSE(input.Aborted());
  input.Abort();
  EXPECT_TRUE(input.Aborted());
  EXPECT_TRUE(input.Open());
  EXPECT_TRUE(input.Aborted());
}

TEST(TestStreamAbort, FFmpegInputRejectsReopeningAfterAbort)
{
  CDVDInputStreamFFmpeg input(Input::Item("udp://127.0.0.1:1234"));
  EXPECT_TRUE(input.Open());
  EXPECT_FALSE(input.IsEOF());
  input.Abort();
  EXPECT_TRUE(input.IsEOF());
  EXPECT_FALSE(input.Open());
  EXPECT_TRUE(input.Aborted());
}

TEST(TestStreamAbort, FFmpegDemuxerOpensRealMemoryInput)
{
  auto input = std::make_shared<WaveInput>();
  CDVDDemuxFFmpeg demuxer;
  ASSERT_TRUE(demuxer.Open(input));
  EXPECT_EQ(demuxer.GetNrOfStreams(), 1);
  demuxer.Abort();
  EXPECT_FALSE(demuxer.Reset());
  demuxer.Dispose();
  EXPECT_FALSE(demuxer.Open(input));
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
}

TEST(TestStreamAbort, FFmpegDisposesCustomIoAttachedBeforeOpen)
{
  CDVDDemuxFFmpeg demuxer;
  auto input = std::make_shared<L16Input>(demuxer);
#ifdef KODI_STREAM_ABORT_STANDALONE
  FFmpegCalls calls;
  calls.trackCustomIO = input.get();
#endif
  ASSERT_NE(av_find_input_format("s16be"), nullptr);
  EXPECT_FALSE(demuxer.Open(input));
  EXPECT_TRUE(input->attached);
  EXPECT_TRUE(input->customIO);
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
#ifdef KODI_STREAM_ABORT_STANDALONE
  EXPECT_TRUE(calls.opens.empty());
  EXPECT_EQ(calls.contextFrees, 1);
  EXPECT_EQ(calls.bufferFrees, 1);
#endif
}

TEST(TestStreamAbort, FFmpegCancelsBlockedProbe)
{
  Gate read;
  auto input = std::make_shared<WaveInput>(&read);
  CDVDDemuxFFmpeg demuxer;
  auto opened = std::async(std::launch::async, [&] {
#ifdef KODI_STREAM_ABORT_STANDALONE
    FFmpegCalls calls;
#endif
    const bool success = demuxer.Open(input);
#ifdef KODI_STREAM_ABORT_STANDALONE
    EXPECT_EQ(calls.probeResult, AVERROR_EXIT);
    EXPECT_TRUE(calls.opens.empty());
#endif
    return success;
  });
  EXPECT_TRUE(read.WaitForEntry());
  input->Abort();
  EXPECT_FALSE(opened.get());
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
}

#ifdef KODI_STREAM_ABORT_STANDALONE
TEST(TestStreamAbort, FFmpegFinishesPacketAfterSlowSuccessfulRead)
{
  class PcmInput : public Input
  {
  public:
    PcmInput() { m_content = "audio/l16"; }

    int Read(uint8_t* buffer, int size) override
    {
      // Force several callbacks per packet. Only the first one crosses the deadline.
      if (delay && ++reads == 1)
        FFmpegCalls::current->clockAdvance += 21s;
      const int count = std::min(size, 128);
      std::fill_n(buffer, count, 0x5a);
      return count;
    }

    bool delay{false};
    int reads{0};
  };

  FFmpegCalls calls;
  auto input = std::make_shared<PcmInput>();
  CDVDDemuxFFmpeg demuxer;
  ASSERT_TRUE(demuxer.Open(input));
  input->delay = true;
  // Drain any packets queued by avformat_find_stream_info.
  for (int i = 0; i < 512 && !input->reads; ++i)
  {
    const std::unique_ptr<DemuxPacket, decltype(&CDVDDemuxUtils::FreeDemuxPacket)> packet(
        demuxer.Read(), CDVDDemuxUtils::FreeDemuxPacket);
    ASSERT_NE(packet, nullptr);
    if (input->reads)
    {
      EXPECT_GT(input->reads, 1);
      EXPECT_EQ(packet->iSize, input->reads * 128);
      EXPECT_EQ(demuxer.m_pFormatContext->pb->error, 0);
    }
  }
  EXPECT_GT(input->reads, 0);
}

TEST(TestStreamAbort, FFmpegCancelsEvenWhenRealStreamInfoSucceeds)
{
  auto input = std::make_shared<WaveInput>();
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.abortAfterStreamInfo = input.get();
  EXPECT_FALSE(demuxer.Open(input));
  EXPECT_GE(calls.streamInfoResult, 0);
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(demuxer.GetNrOfStreams(), 0);
  EXPECT_EQ(input.use_count(), 1);
}

TEST(TestStreamAbort, FFmpegTimeoutSkipsProtocolReopen)
{
  const auto wave = WaveBytes();
  const auto closeFile = [](FILE* stream) { std::fclose(stream); };
  std::unique_ptr<FILE, decltype(closeFile)> file(std::tmpfile(), closeFile);
  ASSERT_NE(file, nullptr);
  ASSERT_EQ(std::fwrite(wave.data(), 1, wave.size(), file.get()), wave.size());
  ASSERT_EQ(std::fflush(file.get()), 0);
  const std::string path = "/proc/self/fd/" + std::to_string(fileno(file.get()));
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(Input::Item(path));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = path;
  ASSERT_TRUE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 1U);
  EXPECT_EQ(calls.opens[0].options.at("load_all_variants"), "0");
  EXPECT_EQ(calls.opens[0].options.at("max_bandwidth"), "0");
  demuxer.Dispose();

  calls.opens.clear();
  calls.expireAfterOpen = true;
  EXPECT_FALSE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 1U);
  EXPECT_EQ(calls.opens[0].result, 0);
  EXPECT_FALSE(input->Aborted());
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
}

TEST(TestStreamAbort, FFmpegRebuildsInputOptionsForFallback)
{
  const auto wave = WaveBytes();
  HttpServer server({{"/stream.wav", {std::string(wave.begin(), wave.end()), true}}});
  const auto url = server.Url("/stream.wav");
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = url;
  // Model an attempt that consumed the caller's options before failing.
  calls.clearOptionsOnFailure = true;

  ASSERT_TRUE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 2U);
  EXPECT_EQ(calls.opens[0].result, AVERROR_HTTP_NOT_FOUND);
  EXPECT_EQ(calls.opens[1].result, 0);

  auto expected = calls.opens[0].options;
  EXPECT_EQ(expected.at("load_all_variants"), "0");
  EXPECT_EQ(expected.at("max_bandwidth"), "0");
  EXPECT_EQ(expected.at("edition"), "2");
  EXPECT_EQ(expected.at("user_agent"), "R10-test");
  expected.erase("max_bandwidth");
  expected["load_all_variants"] = "1";
  EXPECT_EQ(calls.opens[1].options, expected);
  ASSERT_NE(calls.opens[0].interrupt.callback, nullptr);
  EXPECT_EQ(calls.opens[1].interrupt.callback, calls.opens[0].interrupt.callback);
  EXPECT_EQ(calls.opens[1].interrupt.opaque, &demuxer);
  EXPECT_EQ(server.Count("/stream.wav"), 2U);
  ExpectHttpOptions(server, "/stream.wav");
}

TEST(TestStreamAbort, FFmpegFailedOpenSkipsFallbackOnTimeoutAbortOrExit)
{
  enum class Stop { Timeout, Abort, Exit };
  for (const auto stop : {Stop::Timeout, Stop::Abort, Stop::Exit})
  {
    SCOPED_TRACE(static_cast<int>(stop));
    HttpServer server({});
    const auto url = server.Url("/missing.wav");
    auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
    CDVDDemuxFFmpeg demuxer;
    FFmpegCalls calls;
    calls.topLevelUrl = url;
    calls.expireAfterOpen = stop == Stop::Timeout;
    calls.abortAfterOpen = stop == Stop::Abort ? input.get() : nullptr;
    calls.exitOnOpenFailure = stop == Stop::Exit;

    EXPECT_FALSE(demuxer.Open(input));
    ASSERT_EQ(calls.opens.size(), 1U);
    EXPECT_EQ(calls.opens[0].options.at("load_all_variants"), "0");
    EXPECT_EQ(calls.opens[0].result, AVERROR_HTTP_NOT_FOUND);
    EXPECT_EQ(server.Count("/missing.wav"), 1U);
    EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
    EXPECT_EQ(input.use_count(), 1);
  }
}

TEST(TestStreamAbort, FFmpegMmsDoesNotRetryAfterMmst)
{
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(Input::Item("mms://127.0.0.1:1/test"));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;

  EXPECT_FALSE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 2U);
  EXPECT_EQ(calls.opens[0].url, "mmsh://127.0.0.1:1/test");
  EXPECT_EQ(calls.opens[1].url, "mmst://127.0.0.1:1/test");
  EXPECT_EQ(calls.opens[1].options.at("load_all_variants"), "1");
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
}

TEST(TestStreamAbort, FFmpegHlsOpensOnlySelectedVariantAndItsAudio)
{
  HttpServer server(HLSRoutes());
  const auto url = server.Url("/master.m3u8");
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = url;

  ASSERT_TRUE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 1U);
  EXPECT_EQ(calls.opens[0].options.at("load_all_variants"), "0");
  EXPECT_EQ(calls.opens[0].options.at("max_bandwidth"), "0");
  const auto* context = demuxer.m_pFormatContext;
  ASSERT_EQ(context->nb_programs, 1U);
  ExpectProgramBandwidth(*context->programs[0], HLS_BANDWIDTHS[0]);
  EXPECT_EQ(context->programs[0]->nb_stream_indexes, 3U);
  ExpectAudioVideoPackets(demuxer);
  ExpectHLSSegmentRequests(server, 0);
  ExpectHttpOptions(server, "/master.m3u8");
}

TEST(TestStreamAbort, FFmpegHlsExplicitProgramOpensAllVariantsOnce)
{
  HttpServer server(HLSRoutes());
  const auto url = server.Url("/master.m3u8");
  auto item = HttpInputItem(url);
  item.SetProperty("program", 0);
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(item);
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = url;

  ASSERT_TRUE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 1U);
  EXPECT_EQ(calls.opens[0].options.at("load_all_variants"), "1");
  EXPECT_EQ(calls.opens[0].options.count("max_bandwidth"), 0U);
  EXPECT_EQ(demuxer.m_pFormatContext->nb_programs, HLS_VARIANTS.size());
  EXPECT_EQ(server.Count("/master.m3u8"), 1U);
  for (const auto variant : HLS_VARIANTS)
    EXPECT_GT(server.Count("/video-" + std::string(variant) + ".ts"), 0U);
}

TEST(TestStreamAbort, HlsBandwidthLimitAndResolutionSelectTheVariant)
{
  struct Selection
  {
    int64_t limit;
    std::array<std::string_view, 3> resolutions;
    size_t selected;
    size_t variantCount{HLS_VARIANTS.size()};
  };
  const Selection cases[] = {{HLS_BANDWIDTHS[2], HLS_RESOLUTIONS, 2},
                             {HLS_BANDWIDTHS[1] - 1, HLS_RESOLUTIONS, 1},
                             {0, {"", "160x90", "240x136"}, 2},
                             {0, {}, 0},
                             {0, HLS_RESOLUTIONS, 0, 1}};
  for (size_t i = 0; i < std::size(cases); ++i)
  {
    SCOPED_TRACE(i);
    const auto& selection = cases[i];
    HttpServer server(HLSRoutes(selection.resolutions, selection.variantCount));
    const auto url = server.Url("/master.m3u8");
    AVDictionary* options = nullptr;
    av_dict_set_int(&options, "load_all_variants", 0, 0);
    av_dict_set_int(&options, "max_bandwidth", selection.limit, 0);
    AVFormatContext* context = nullptr;
    const int result = avformat_open_input(&context, url.c_str(), nullptr, &options);
    av_dict_free(&options);
    const auto closeFormat = [](AVFormatContext* format) { avformat_close_input(&format); };
    const std::unique_ptr<AVFormatContext, decltype(closeFormat)> format(context, closeFormat);

    ASSERT_EQ(result, 0);
    ASSERT_EQ(format->nb_programs, 1U);
    ExpectProgramBandwidth(*format->programs[0], HLS_BANDWIDTHS[selection.selected]);
    ExpectHLSSegmentRequests(server, selection.selected);
  }
}

TEST(TestStreamAbort, FFmpegHlsOpensMediaPlaylistOnce)
{
  HttpServer server({{"/media.m3u8", {MediaPlaylist("/media.ts")}},
                     {"/media.ts", {ReadHLSSegment("media.ts")}}});
  const auto url = server.Url("/media.m3u8");
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = url;

  ASSERT_TRUE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 1U);
  EXPECT_EQ(demuxer.m_pFormatContext->nb_programs, 1U);
  ExpectAudioVideoPackets(demuxer);
  EXPECT_EQ(server.Count("/media.m3u8"), 1U);
  EXPECT_GT(server.Count("/media.ts"), 0U);
}

TEST(TestStreamAbort, FFmpegHlsFallsBackFromBrokenVariantPlaylists)
{
  enum class Failure { NotFound, Empty, Partial };
  for (const auto failure : {Failure::NotFound, Failure::Empty, Failure::Partial})
  {
    SCOPED_TRACE(static_cast<int>(failure));
    auto routes = HLSRoutes();
    if (failure == Failure::NotFound)
      routes.erase("/video-high.m3u8");
    else if (failure == Failure::Empty)
      routes.at("/video-high.m3u8").body = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-ENDLIST\n";
    else
      // Parse one valid segment before the invalid byte range.
      routes.at("/video-high.m3u8").body =
          "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:1.0,\n/video-high.ts\n#EXT-X-BYTERANGE:-2\n";

    HttpServer server(std::move(routes));
    const auto url = server.Url("/master.m3u8");
    auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
    CDVDDemuxFFmpeg demuxer;
    FFmpegCalls calls;
    calls.topLevelUrl = url;

    ASSERT_TRUE(demuxer.Open(input));
    ASSERT_EQ(calls.opens.size(), 2U);
    EXPECT_EQ(calls.opens[0].options.at("load_all_variants"), "0");
    EXPECT_EQ(calls.opens[0].result,
              failure == Failure::NotFound ? AVERROR_HTTP_NOT_FOUND : AVERROR_INVALIDDATA);
    EXPECT_EQ(calls.opens[1].options.at("load_all_variants"), "1");
    EXPECT_EQ(calls.opens[1].result, 0);

    const auto* context = demuxer.m_pFormatContext;
    ASSERT_EQ(context->nb_programs, 2U);
    EXPECT_EQ(context->programs[0]->id, 1);
    EXPECT_EQ(context->programs[1]->id, 2);
    ExpectProgramBandwidth(*context->programs[0], HLS_BANDWIDTHS[1]);
    ExpectProgramBandwidth(*context->programs[1], HLS_BANDWIDTHS[2]);
    EXPECT_EQ(context->duration, 4 * AV_TIME_BASE);
    EXPECT_EQ(context->ctx_flags & AVFMTCTX_UNSEEKABLE, 0);
    ASSERT_EQ(av_seek_frame(demuxer.m_pFormatContext, -1, context->start_time, AVSEEK_FLAG_BACKWARD), 0);
    ExpectAudioVideoPackets(demuxer);

    EXPECT_EQ(server.Count("/master.m3u8"), 2U);
    ExpectHttpOptions(server, "/master.m3u8");
    for (const auto* path : {"/video-high.ts", "/audio-high.ts", "/audio-high-alt.ts"})
      EXPECT_EQ(server.Count(path), 0U) << path;
    EXPECT_GT(server.Count("/video-mid.ts"), 0U);
    EXPECT_GT(server.Count("/audio-mid.ts"), 0U);
  }
}

TEST(TestStreamAbort, FFmpegHlsRejectsAllBrokenVariantsAfterOneFallback)
{
  auto routes = HLSRoutes();
  for (const auto variant : HLS_VARIANTS)
    routes.erase("/video-" + std::string(variant) + ".m3u8");
  HttpServer server(std::move(routes));
  const auto url = server.Url("/master.m3u8");
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
  CDVDDemuxFFmpeg demuxer;
  FFmpegCalls calls;
  calls.topLevelUrl = url;

  EXPECT_FALSE(demuxer.Open(input));
  ASSERT_EQ(calls.opens.size(), 2U);
  EXPECT_EQ(calls.opens[1].options.at("load_all_variants"), "1");
  EXPECT_EQ(calls.opens[1].result, AVERROR_INVALIDDATA);
  EXPECT_EQ(server.Count("/master.m3u8"), 2U);
  EXPECT_EQ(server.Count("/audio-high.ts"), 0U);
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
}

TEST(TestStreamAbort, FFmpegHlsSkipsFallbackWhenChildLoadIsAborted)
{
  Gate playlist;
  auto routes = HLSRoutes();
  routes.at("/video-high.m3u8").gate = &playlist;
  HttpServer server(std::move(routes));
  const auto url = server.Url("/master.m3u8");
  auto input = std::make_shared<CDVDInputStreamFFmpeg>(HttpInputItem(url));
  CDVDDemuxFFmpeg demuxer;

  auto opened = std::async(std::launch::async, [&] {
    FFmpegCalls calls;
    calls.topLevelUrl = url;
    const bool success = demuxer.Open(input);
    EXPECT_EQ(calls.opens.size(), 1U);
    if (!calls.opens.empty())
    {
      EXPECT_EQ(calls.opens[0].result, AVERROR_EXIT);
    }
    return success;
  });
  EXPECT_TRUE(playlist.WaitForEntry());
  demuxer.Abort();
  EXPECT_FALSE(opened.get());
  playlist.Release();
  EXPECT_EQ(server.Count("/master.m3u8"), 1U);
  EXPECT_EQ(server.Count("/video-low.m3u8"), 0U);
  EXPECT_EQ(demuxer.m_pFormatContext, nullptr);
  EXPECT_EQ(input.use_count(), 1);
}

TEST(TestStreamAbort, MultiInputAbortReachesChildStillOpening)
{
  TestPlayer player;
  Gate opening;
  auto primary = std::make_shared<Input>("main.wav");
  auto child = std::make_shared<OpeningInput>(opening);
  MultiInput inputs(&player, {"main.wav", "slow.wav"});

  auto opened = std::async(std::launch::async, [&] {
    inputFactory = [&](const CFileItem& item) -> InputStreamPtr {
      return item.GetPath() == "main.wav" ? primary : child;
    };
    const bool success = inputs.Open();
    inputFactory = {};
    return success;
  });
  EXPECT_TRUE(opening.WaitForEntry());
  inputs.Abort();
  EXPECT_FALSE(opened.get());
  EXPECT_EQ(inputs.Size(), 1u);
  EXPECT_TRUE(primary->Aborted());
  EXPECT_TRUE(child->Aborted());
  EXPECT_FALSE(inputs.Open());
  inputs.Close();
  EXPECT_EQ(inputs.Size(), 0u);
}
#endif

TEST(TestStreamAbort, UnopenedAddonCanBeFlushedAbortedAndDestroyed)
{
  auto info = std::make_shared<ADDON::CAddonInfo>("inputstream.aborttest", ADDON::AddonType::INPUTSTREAM);
  auto input = std::make_unique<CInputStreamAddon>(info, nullptr, Input::Item("stream.bin"), "");
  input->Abort();
  input->AbortDemux();
  input->FlushDemux();
  input.reset();
}

TEST(TestStreamAbort, MultiDemuxKeepsInputsWhenSecondaryProbeIsCancelled)
{
  Gate probing;
  auto main = std::make_shared<ClientInput>("main.wav", true);
  auto secondary = std::make_shared<ClientInput>("secondary.wav", false, &probing);
  auto later = std::make_shared<ClientInput>("later.wav", true);
  auto inputs = std::make_shared<MultiInput>();
  inputs->Add(main);
  inputs->Add(secondary);
  inputs->Add(later);
  CDemuxMultiSource demuxer;

  auto opened = std::async(std::launch::async, [&] { return demuxer.Open(inputs); });
  EXPECT_TRUE(probing.WaitForEntry());
  demuxer.Abort();
  inputs->Abort();
  EXPECT_EQ(inputs->Size(), 3u);
  probing.Release();
  EXPECT_FALSE(opened.get());
  EXPECT_EQ(inputs->Size(), 3u);
  EXPECT_EQ(later->opens, 0);
  EXPECT_EQ(main->aborts, 1);
  EXPECT_EQ(demuxer.Read(), nullptr);
}

TEST(TestStreamAbort, MultiDemuxRemovesFailedSecondaryDuringNormalOpen)
{
  auto inputs = std::make_shared<MultiInput>();
  inputs->Add(std::make_shared<ClientInput>("main.wav", true));
  inputs->Add(std::make_shared<ClientInput>("secondary.wav", false));
  CDemuxMultiSource demuxer;
  EXPECT_TRUE(demuxer.Open(inputs));
  EXPECT_EQ(inputs->Size(), 1u);
}

TEST(TestStreamAbort, DemuxClientAbortReachesPluginDuringReset)
{
  Gate reopening;
  auto input = std::make_shared<ClientInput>("client.wav", true, &reopening, 2);
  CDVDDemuxClient demuxer;
  ASSERT_TRUE(demuxer.Open(input));
  auto reset = std::async(std::launch::async, [&] { return demuxer.Reset(); });
  EXPECT_TRUE(reopening.WaitForEntry());
  input->Abort();
  demuxer.Abort();
  EXPECT_FALSE(reset.get());
  EXPECT_EQ(input->aborts, 1);
  demuxer.Dispose();
  EXPECT_FALSE(demuxer.Reset());
}

TEST(TestStreamAbort, DemuxClientAbortConcurrentWithInterfaceReplacement)
{
  auto first = std::make_shared<ClientInput>("first.wav", true);
  auto second = std::make_shared<ClientInput>("second.wav", true);
  CDVDDemuxClient demuxer;
  ASSERT_TRUE(demuxer.Open(first));
  std::atomic<bool> done{false};
  std::thread aborter([&] {
    do
    {
      demuxer.Abort();
      std::this_thread::yield();
    } while (!done);
  });
  for (int i = 0; i < 128; ++i)
  {
    EXPECT_TRUE(demuxer.Open(i % 2 == 0 ? second : first));
    EXPECT_TRUE(demuxer.Reset());
  }
  done = true;
  aborter.join();
  EXPECT_GT(first->aborts + second->aborts, 128);
}

TEST(TestStreamAbort, CloseRequestWinsOverAnOpenFailureAndEofDrain)
{
  PlayerStreams player;
  EXPECT_FALSE(player.IsOpenCancelled());
  player.m_bCloseRequest = true;
  EXPECT_FALSE(player.m_bAbortRequest);
  EXPECT_FALSE(player.RecordOpenFailure());
  EXPECT_FALSE(player.m_error);
  EXPECT_TRUE(player.IsOpenCancelled());
  EXPECT_FALSE(player.PublishInputStream(std::make_shared<Input>()));

  PlayerStreams failed;
  EXPECT_TRUE(failed.RecordOpenFailure());
  EXPECT_TRUE(failed.m_error);
}

TEST(TestStreamAbort, RetiredDemuxerOutlivesAbortAndDiesBeforeInput)
{
  Gate aborting;
  std::vector<std::string> released;
  PlayerStreams player;
  auto input = std::make_shared<LifetimeInput>([&] { released.emplace_back("input"); });
  const std::weak_ptr<CDVDInputStream> weakInput = input;
  auto demuxer = std::make_unique<LifetimeDemuxer>(
      input, [&] { EXPECT_TRUE(aborting.Enter()); }, [&] { released.emplace_back("demuxer"); });
  ASSERT_TRUE(player.PublishInputStream(std::move(input)));
  ASSERT_TRUE(player.PublishDemuxer(std::move(demuxer)));

  auto stopped = std::async(std::launch::async, [&] {
    player.m_bCloseRequest = true;
    player.AbortActiveStreams();
  });
  EXPECT_TRUE(aborting.WaitForEntry());
  player.RetireDemuxer();
  EXPECT_NO_THROW(player.RetireAllStreams(true));
  EXPECT_FALSE(weakInput.expired());
  aborting.Release();
  stopped.get();
  EXPECT_TRUE(weakInput.expired());
  EXPECT_EQ(released, (std::vector<std::string>{"demuxer", "input"}));
}

TEST(TestStreamAbort, InputRetirementWaitsForEarlierDemuxerDestruction)
{
  PlayerStreams player;
  Gate aborting;
  Gate destroying;
  auto input = std::make_shared<Input>();
  const std::weak_ptr<CDVDInputStream> weakInput = input;
  auto demuxer = std::make_unique<LifetimeDemuxer>(
      input, [&] { EXPECT_TRUE(aborting.Enter()); }, [&] { EXPECT_TRUE(destroying.Enter()); });
  ASSERT_TRUE(player.PublishInputStream(std::move(input)));
  ASSERT_TRUE(player.PublishDemuxer(std::move(demuxer)));

  auto stopped = std::async(std::launch::async, [&] { player.AbortActiveStreams(); });
  EXPECT_TRUE(aborting.WaitForEntry());
  player.RetireDemuxer();
  aborting.Release();
  EXPECT_TRUE(destroying.WaitForEntry());
  EXPECT_NO_THROW(player.RetireAllStreams(true));
  EXPECT_FALSE(weakInput.expired());
  destroying.Release();
  stopped.get();
  EXPECT_TRUE(weakInput.expired());
}

TEST(TestStreamAbort, RetirementWaitsForAllConcurrentAbortCalls)
{
  PlayerStreams player;
  Gate first;
  Gate second;
  std::atomic<int> calls{0};
  auto input = std::make_shared<Input>();
  const std::weak_ptr<CDVDInputStream> weakInput = input;
  auto demuxer = std::make_unique<LifetimeDemuxer>(input, [&] {
    auto& gate = calls.fetch_add(1) == 0 ? first : second;
    EXPECT_TRUE(gate.Enter());
  });
  ASSERT_TRUE(player.PublishInputStream(std::move(input)));
  ASSERT_TRUE(player.PublishDemuxer(std::move(demuxer)));

  auto firstStop = std::async(std::launch::async, [&] { player.AbortActiveStreams(); });
  EXPECT_TRUE(first.WaitForEntry());
  auto secondStop = std::async(std::launch::async, [&] { player.AbortActiveStreams(); });
  EXPECT_TRUE(second.WaitForEntry());
  player.RetireAllStreams(true);
  first.Release();
  firstStop.get();
  EXPECT_FALSE(weakInput.expired());
  second.Release();
  secondStop.get();
  EXPECT_TRUE(weakInput.expired());
}

TEST(TestStreamAbort, ProbeAndCatchupStayAliveWhenAbortThrows)
{
  PlayerStreams player;
  Gate aborting;
  auto input = std::make_shared<Input>();
  auto probe = std::make_shared<LifetimeDemuxer>(input, [&] {
    EXPECT_TRUE(aborting.Enter());
    throw std::runtime_error("abort callback");
  });
  auto catchup = std::make_shared<LifetimeDemuxer>(input);
  const std::weak_ptr<CDVDDemux> weakProbe = probe;
  const std::weak_ptr<CDVDDemux> weakCatchup = catchup;
  ASSERT_TRUE(player.PublishProbeInputStream(input));
  ASSERT_TRUE(player.PublishSubtitleCatchupInput(std::move(input)));
  ASSERT_TRUE(player.PublishProbeDemuxer(std::move(probe)));
  ASSERT_TRUE(player.PublishSubtitleCatchupDemuxer(std::move(catchup)));

  auto stopped = std::async(std::launch::async, [&] {
    player.m_bCloseRequest = true;
    player.AbortActiveStreams();
  });
  EXPECT_TRUE(aborting.WaitForEntry());
  EXPECT_FALSE(player.RetireProbeStreams(true));
  player.RetireSubtitleCatchupStreams();
  EXPECT_FALSE(weakProbe.expired());
  EXPECT_FALSE(weakCatchup.expired());
  aborting.Release();
  EXPECT_THROW(stopped.get(), std::runtime_error);
  EXPECT_TRUE(weakProbe.expired());
  EXPECT_TRUE(weakCatchup.expired());
}

TEST(TestStreamAbort, SubtitleProbePublicationSurvivesBorrowUntilMapRetires)
{
  PlayerStreams player;
  Gate aborting;
  auto input = std::make_shared<Input>();
  auto demuxer = std::make_shared<LifetimeDemuxer>(input, [&] { EXPECT_TRUE(aborting.Enter()); });
  const auto id = demuxer->GetDemuxerId();
  const std::weak_ptr<CDVDDemux> weakDemuxer = demuxer;
  ASSERT_TRUE(player.PublishProbeInputStream(std::move(input)));
  ASSERT_TRUE(player.PublishProbeDemuxer(std::move(demuxer)));

  auto stopped = std::async(std::launch::async, [&] { player.AbortActiveStreams(); });
  EXPECT_TRUE(aborting.WaitForEntry());
  EXPECT_TRUE(player.RetireProbeStreams(true));
  EXPECT_TRUE(player.PublishSubtitleDemuxer(id));
  player.RetireAllStreams(true);
  EXPECT_FALSE(weakDemuxer.expired());
  aborting.Release();
  stopped.get();
  EXPECT_TRUE(weakDemuxer.expired());
}
