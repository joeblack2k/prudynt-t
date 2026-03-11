#include "RTSP.hpp"
#include "RuntimeGuard.hpp"
#include "BackchannelServerMediaSubsession.hpp"
#include "IMPBackchannel.hpp"
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <stdio.h>
#include <stdlib.h>

#undef MODULE
#define MODULE "RTSP"

namespace {

bool findAnnexBStartCode(const std::vector<uint8_t> &data, size_t from,
                         size_t &startOffset, size_t &startCodeSize) {
  for (size_t i = from; i + 3 < data.size(); ++i) {
    if (data[i] == 0x00 && data[i + 1] == 0x00) {
      if (data[i + 2] == 0x01) {
        startOffset = i;
        startCodeSize = 3;
        return true;
      }
      if (data[i + 2] == 0x00 && data[i + 3] == 0x01) {
        startOffset = i;
        startCodeSize = 4;
        return true;
      }
    }
  }
  return false;
}

void captureParameterSetsFromAccessUnit(const VideoAccessUnit &accessUnit,
                                        bool isH265, H264NALUnit &sps,
                                        H264NALUnit &pps, H264NALUnit *&vps,
                                        bool &haveSps, bool &havePps,
                                        bool &haveVps) {
  size_t nalOffset = 0;
  size_t startCodeSize = 0;

  while (findAnnexBStartCode(accessUnit.data, nalOffset, nalOffset,
                             startCodeSize)) {
    const size_t payloadStart = nalOffset + startCodeSize;
    size_t nextNalOffset = 0;
    const bool haveNext =
        findAnnexBStartCode(accessUnit.data, payloadStart, nextNalOffset,
                            startCodeSize);
    const size_t payloadEnd = haveNext ? nextNalOffset : accessUnit.data.size();

    if (payloadStart >= payloadEnd) {
      nalOffset = haveNext ? nextNalOffset : accessUnit.data.size();
      continue;
    }

    H264NALUnit unit;
    unit.time = accessUnit.time;
    unit.durationInMicroseconds = accessUnit.durationInMicroseconds;
    unit.data.insert(unit.data.end(), accessUnit.data.begin() + payloadStart,
                     accessUnit.data.begin() + payloadEnd);

    const uint8_t nalType =
        isH265 ? static_cast<uint8_t>((unit.data[0] & 0x7E) >> 1)
               : static_cast<uint8_t>(unit.data[0] & 0x1F);

    if (isH265) {
      if (!haveVps && nalType == 32) {
        vps = new H264NALUnit(unit);
        haveVps = true;
      } else if (!haveSps && nalType == 33) {
        sps = unit;
        haveSps = true;
      } else if (!havePps && nalType == 34) {
        pps = unit;
        havePps = true;
      }
    } else {
      if (!haveSps && nalType == 7) {
        sps = unit;
        haveSps = true;
      } else if (!havePps && nalType == 8) {
        pps = unit;
        havePps = true;
      }
    }

    nalOffset = haveNext ? nextNalOffset : accessUnit.data.size();
  }
}

} // namespace

bool RTSP::addSubsession(int chnNr, _stream &stream) {
  LOG_DEBUG("identify stream " << chnNr);
  auto deviceSource = IMPDeviceSource<VideoAccessUnit, video_stream>::createNew(
      *env, chnNr, global_video[chnNr], "video/pps/sps/vps");
  H264NALUnit sps;
  H264NALUnit pps;
  H264NALUnit *vps = nullptr;
  bool have_pps = false;
  bool have_sps = false;
  bool have_vps = false;
  bool is_h265 = strcmp(stream.format, "H265") == 0 ? true : false;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);

  IMP_Encoder_RequestIDR(chnNr);
  // Read from the stream until we capture the SPS and PPS. Only capture VPS if
  // needed.
  while (!have_pps || !have_sps || (is_h265 && !have_vps)) {
    VideoAccessUnit unit;
    if (!global_video[chnNr]->msgChannel->wait_read_for(
            &unit, std::chrono::milliseconds(250))) {
      if (!global_video[chnNr]->ready ||
          std::chrono::steady_clock::now() >= deadline) {
        LOG_ERROR("Timed out waiting for SPS/PPS on channel " << chnNr
                                                              << ", skipping RTSP subsession");
        delete deviceSource;
        return false;
      }
      IMP_Encoder_RequestIDR(chnNr);
      continue;
    }
    if (unit.data.empty()) {
      continue;
    }
    captureParameterSetsFromAccessUnit(unit, is_h265, sps, pps, vps, have_sps,
                                       have_pps, have_vps);
  }
  // deviceSource->deinit();
  delete deviceSource;
  LOG_DEBUG("Got necessary NAL Units.");

  ServerMediaSession *sms = ServerMediaSession::createNew(
      *env, stream.rtsp_endpoint, stream.rtsp_info, cfg->rtsp.name);
  IMPServerMediaSubsession *sub = IMPServerMediaSubsession::createNew(
      *env, (is_h265 ? vps : nullptr), sps, pps, chnNr // Conditional VPS
  );

  sms->addSubsession(sub);

#if defined(AUDIO_SUPPORT)
  if (cfg->audio.input_enabled && stream.audio_enabled) {
    IMPAudioServerMediaSubsession *audioSub =
        IMPAudioServerMediaSubsession::createNew(*env, 0, chnNr);
    sms->addSubsession(audioSub);
    LOG_INFO("Audio stream " << chnNr << " added to session");
  }

  if (cfg->audio.output_enabled && stream.audio_enabled) {
#define ADD_BACKCHANNEL_SUBSESSION(EnumName, NameString, PayloadType,          \
                                   Frequency, MimeType)                        \
  {                                                                            \
    BackchannelServerMediaSubsession *backchannelSub =                         \
        BackchannelServerMediaSubsession::createNew(                           \
            *env, IMPBackchannelFormat::EnumName);                             \
    sms->addSubsession(backchannelSub);                                        \
    LOG_INFO("Backchannel stream " << NameString << " added to session");      \
  }

    X_FOREACH_BACKCHANNEL_FORMAT(ADD_BACKCHANNEL_SUBSESSION)
#undef ADD_BACKCHANNEL_SUBSESSION
  }
#endif

  rtspServer->addServerMediaSession(sms);

  char *url = rtspServer->rtspURL(sms);
  LOG_INFO("stream " << chnNr << " available at: " << url);

  // Update RTSP status interface
  RTSPStatus::StreamInfo streamInfo;
  streamInfo.format = stream.format;
  streamInfo.fps = stream.fps;
  streamInfo.width = stream.width;
  streamInfo.height = stream.height;
  streamInfo.endpoint = stream.rtsp_endpoint;
  streamInfo.url = url;
  streamInfo.bitrate = stream.bitrate;
  streamInfo.mode = stream.mode;
  streamInfo.enabled = stream.enabled;

  std::string streamName = "stream" + std::to_string(chnNr);
  RTSPStatus::updateStreamStatus(streamName, streamInfo);

  delete[] url; // Free the URL string allocated by rtspURL()
  return true;
}

void RTSP::start() {
  // Initialize RTSP status interface
  if (!RTSPStatus::initialize()) {
    LOG_WARN("Failed to initialize RTSP status interface");
  }

  scheduler = BasicTaskScheduler::createNew();
  env = BasicUsageEnvironment::createNew(*scheduler);

  if (cfg->rtsp.auth_required) {
    UserAuthenticationDatabase *auth = new UserAuthenticationDatabase;
    auth->addUserRecord(cfg->rtsp.username, cfg->rtsp.password);
    rtspServer = RTSPServer::createNew(*env, cfg->rtsp.port, auth,
                                       cfg->rtsp.session_reclaim);
  } else {
    rtspServer = RTSPServer::createNew(*env, cfg->rtsp.port, nullptr,
                                       cfg->rtsp.session_reclaim);
  }
  if (rtspServer == NULL) {
    LOG_ERROR("Failed to create RTSP server: " << env->getResultMsg() << "\n");
    return;
  }
  OutPacketBuffer::maxSize =
      std::max(1024U * 1024U, static_cast<unsigned>(cfg->rtsp.out_buffer_size));

#if defined(USE_AUDIO_STREAM_REPLICATOR)
  if (cfg->audio.input_enabled) {
    audioSource = IMPDeviceSource<AudioFrame, audio_stream>::createNew(
        *env, 0, global_audio[audioChn], "audio");

    if (global_audio[audioChn]->imp_audio->format == IMPAudioFormat::PCM)
      audioSource =
          (IMPDeviceSource<AudioFrame, audio_stream> *)EndianSwap16::createNew(
              *env, audioSource);

    global_audio[audioChn]->streamReplicator =
        StreamReplicator::createNew(*env, audioSource, false);
  }
#endif

  if (cfg->stream0.enabled) {
    if (global_video[0]->ready) {
      addSubsession(0, cfg->stream0);
    } else {
      LOG_ERROR("Skipping RTSP stream 0 because video channel 0 is not ready");
    }
  }

  if (cfg->stream1.enabled) {
    if (global_video[1]->ready) {
      addSubsession(1, cfg->stream1);
    } else {
      LOG_ERROR("Skipping RTSP stream 1 because video channel 1 is not ready");
    }
  }

  global_rtsp_thread_signal = 0;
  env->taskScheduler().doEventLoop(&global_rtsp_thread_signal);

#if defined(USE_AUDIO_STREAM_REPLICATOR)
  if (cfg->audio.input_enabled) {
    if (global_audio[audioChn]->streamReplicator != nullptr) {
      global_audio[audioChn]->streamReplicator->detachInputSource();
    }
    if (audioSource != nullptr) {
      delete audioSource;
      audioSource = nullptr;
    }
  }
#endif

  // Clean up VPS if it was allocated
  /*
  if (vps) {
      delete vps;
      vps = nullptr;
  }
  */

  LOG_DEBUG("Stop RTSP Server.");

  // Cleanup RTSP status interface
  RTSPStatus::cleanup();

  // Cleanup RTSP server and environment
  Medium::close(rtspServer);
  env->reclaim();
  delete scheduler;
}

void *RTSP::run(void *arg) {
  try {
    ((RTSP *)arg)->start();
    return nullptr;
  } catch (...) {
    RuntimeGuard::logCaughtException("RTSP::run");
    global_rtsp_thread_signal = 1;
    RuntimeGuard::requestRestart(RuntimeGuard::RESTART_RTSP, "RTSP::run");
    return nullptr;
  }
}
