#include "VideoWorker.hpp"

#include <chrono>

#include "Config.hpp"
#include "IMPEncoder.hpp"
#include "IMPFramesource.hpp"
#include "Logger.hpp"
#include "RuntimeGuard.hpp"
#include "TimestampManager.hpp"
#include "WorkerUtils.hpp"
#include "globals.hpp"

#undef MODULE
#define MODULE "VideoWorker"

namespace {

bool isH265Stream(const video_stream *stream) {
  return strcmp(stream->stream->format, "H265") == 0;
}

bool isH264BootstrapFrame(bool hasSps, bool hasPps, bool hasIdr) {
  return hasSps && hasPps && hasIdr;
}

bool isH265BootstrapFrame(bool hasVps, bool hasSps, bool hasPps, bool hasIdr) {
  return hasVps && hasSps && hasPps && hasIdr;
}

bool isH265IdrType(int nalType) {
  return nalType == 19 || nalType == 20 || nalType == 21;
}

bool isParameterSetNal(const std::vector<uint8_t> &nalData, bool isH265) {
  if (nalData.empty()) {
    return false;
  }

  const uint8_t nalType =
      isH265 ? static_cast<uint8_t>((nalData[0] & 0x7E) >> 1)
             : static_cast<uint8_t>(nalData[0] & 0x1F);
  return isH265 ? (nalType == 32 || nalType == 33 || nalType == 34)
                : (nalType == 7 || nalType == 8);
}

void appendAnnexBNalUnit(std::vector<uint8_t> &accessUnit,
                         const std::vector<uint8_t> &nalData) {
  static constexpr uint8_t kStartCode[] = {0x00, 0x00, 0x00, 0x01};
  accessUnit.insert(accessUnit.end(), kStartCode,
                    kStartCode + sizeof(kStartCode));
  accessUnit.insert(accessUnit.end(), nalData.begin(), nalData.end());
}

int64_t sanitizeFrameTimestampUs(int chn, int64_t rawTimestampUs,
                                 int64_t lastTimestampUs,
                                 unsigned frameDurationUs) {
  static auto lastWarnAt = std::chrono::steady_clock::time_point{};

  if (rawTimestampUs < 0) {
    return rawTimestampUs;
  }

  if (lastTimestampUs < 0 || frameDurationUs == 0) {
    return rawTimestampUs;
  }

  const int64_t expectedTimestampUs =
      lastTimestampUs + static_cast<int64_t>(frameDurationUs);
  const int64_t minAcceptedDeltaUs =
      std::max<int64_t>(1, static_cast<int64_t>(frameDurationUs) / 2);
  const int64_t maxAcceptedDeltaUs =
      static_cast<int64_t>(frameDurationUs) * 3;
  const int64_t rawDeltaUs = rawTimestampUs - lastTimestampUs;

  if (rawDeltaUs < minAcceptedDeltaUs || rawDeltaUs > maxAcceptedDeltaUs) {
    const auto now = std::chrono::steady_clock::now();
    if (lastWarnAt == std::chrono::steady_clock::time_point{} ||
        now - lastWarnAt >= std::chrono::seconds(2)) {
      LOG_WARN("video channel:" << chn
                                << ". correcting timestamp jitter"
                                << " raw_delta_us=" << rawDeltaUs
                                << " expected_delta_us=" << frameDurationUs
                                << " raw_ts_us=" << rawTimestampUs
                                << " corrected_ts_us="
                                << expectedTimestampUs);
      lastWarnAt = now;
    }
    return expectedTimestampUs;
  }

  return rawTimestampUs;
}

int64_t nextFrameTimestampUs(int chn, int64_t rawTimestampUs,
                             int64_t lastTimestampUs,
                             unsigned frameDurationUs) {
  const int64_t nowTimestampUs = static_cast<int64_t>(
      TimestampManager::getInstance().getTimestampUs());

  if (lastTimestampUs < 0) {
    if (rawTimestampUs >= 0) {
      return std::max(rawTimestampUs, nowTimestampUs);
    }
    return nowTimestampUs;
  }

  const int64_t expectedTimestampUs =
      lastTimestampUs + static_cast<int64_t>(frameDurationUs);
  int64_t candidateTimestampUs = nowTimestampUs;

  if (rawTimestampUs >= 0) {
    candidateTimestampUs = sanitizeFrameTimestampUs(
        chn, rawTimestampUs, lastTimestampUs, frameDurationUs);
  }

  // Keep the RTSP/RTP timeline strictly monotonic even when the encoder's
  // pack timestamp stalls or jumps backwards on this camera.
  if (candidateTimestampUs < expectedTimestampUs) {
    candidateTimestampUs = expectedTimestampUs;
  }

  return candidateTimestampUs;
}

} // namespace

VideoWorker::VideoWorker(int chn) : encChn(chn) {
  LOG_DEBUG("VideoWorker created for channel " << encChn);
}

VideoWorker::~VideoWorker() {
  LOG_DEBUG("VideoWorker destroyed for channel " << encChn);
}

void VideoWorker::run() {
  LOG_DEBUG("Start video processing run loop for stream " << encChn);

  uint32_t bps = 0;
  uint32_t fps = 0;
  uint32_t error_count = 0; // Keep track of polling errors
  unsigned long long ms = 0;
  bool run_for_jpeg = false;
  int64_t last_frame_timestamp_us = -1;
  size_t congestion_drop_count = 0;
  auto last_congestion_warn = std::chrono::steady_clock::time_point{};
  auto last_resync_request = std::chrono::steady_clock::time_point{};
  H264NALUnit cachedSps;
  H264NALUnit cachedPps;
  H264NALUnit cachedVps;

  while (global_video[encChn]->running) {
    const bool bootstrap_capture_active =
        global_video[encChn]->bootstrap_capture_active.load(
            std::memory_order_relaxed);
    /* bool helper to check if this is the active jpeg channel and a jpeg is
     * requested while the channel is inactive
     */
    run_for_jpeg = (encChn == global_jpeg[0]->streamChn &&
                    global_video[encChn]->run_for_jpeg);

    /* now we need to verify that
     * 1. a client is connected (hasDataCallback)
     * 2. a jpeg is requested
     */
    if (global_video[encChn]->hasDataCallback || run_for_jpeg ||
        bootstrap_capture_active) {
      if (IMP_Encoder_PollingStream(encChn, cfg->general.imp_polling_timeout) ==
          0) {
        IMPEncoderStream stream;
        if (IMP_Encoder_GetStream(encChn, &stream, GET_STREAM_BLOCKING) != 0) {
          LOG_ERROR("IMP_Encoder_GetStream(" << encChn << ") failed");
          error_count++;
          continue;
        }

        // Use the encoder-provided frame timestamp as the presentation time
        // for every NAL that belongs to this encoded frame. This keeps video
        // timestamps aligned to the hardware encoder timeline instead of the
        // wall-clock moment when we happened to poll the frame.
        int64_t raw_frame_timestamp =
            (stream.packCount > 0)
                ? static_cast<int64_t>(TimestampManager::getInstance()
                                           .normalizeTimestampUs(stream.pack[0]
                                                                     .timestamp))
                : -1;
        unsigned frame_duration_us = 33333;
        if (global_video[encChn]->stream->fps > 0) {
          frame_duration_us =
              1000000 / static_cast<unsigned>(global_video[encChn]->stream->fps);
        }

        int64_t frame_timestamp = nextFrameTimestampUs(
            encChn, raw_frame_timestamp, last_frame_timestamp_us,
            frame_duration_us);
        last_frame_timestamp_us = frame_timestamp;
        global_video[encChn]->latestFrameTimestampUs.store(
            frame_timestamp, std::memory_order_relaxed);

        struct timeval frame_time;
        frame_time.tv_sec = frame_timestamp / 1000000;
        frame_time.tv_usec = frame_timestamp % 1000000;

        LOG_DEBUG("VIDEO_TIMESTAMP_1_PROCESS: frame_timestamp="
                  << frame_timestamp << " frame_time.tv_sec="
                  << frame_time.tv_sec << " frame_time.tv_usec="
                  << frame_time.tv_usec << " duration_us="
                  << frame_duration_us << " raw_frame_timestamp="
                  << raw_frame_timestamp);

        const bool stream_is_h265 = isH265Stream(global_video[encChn].get());
        bool frame_has_sps = false;
        bool frame_has_pps = false;
        bool frame_has_vps = !stream_is_h265;
        bool frame_has_idr = false;
        std::vector<H264NALUnit> frame_nalus;
        frame_nalus.reserve(stream.packCount);

        for (uint32_t i = 0; i < stream.packCount; ++i) {
          fps++;
          bps += stream.pack[i].length;

          if (global_video[encChn]->hasDataCallback ||
              bootstrap_capture_active) {
#if defined(PLATFORM_T31) || defined(PLATFORM_T40) || defined(PLATFORM_T41) || \
    defined(PLATFORM_C100)
            uint8_t *start = (uint8_t *)stream.virAddr + stream.pack[i].offset;
            uint8_t *end = start + stream.pack[i].length;
#elif defined(PLATFORM_T10) || defined(PLATFORM_T20) ||                        \
    defined(PLATFORM_T21) || defined(PLATFORM_T23) || defined(PLATFORM_T30)
            uint8_t *start = (uint8_t *)stream.pack[i].virAddr;
            uint8_t *end =
                (uint8_t *)stream.pack[i].virAddr + stream.pack[i].length;
#endif

            H264NALUnit nalu;
            nalu.time = frame_time;
            nalu.durationInMicroseconds = frame_duration_us;
            nalu.endsAccessUnit = stream.pack[i].frameEnd;

            // We use start+4 because the encoder inserts 4-byte MPEG
            //'startcodes' at the beginning of each NAL. Live555 complains
            nalu.data.insert(nalu.data.end(), start + 4, end);

#if defined(PLATFORM_T31) || defined(PLATFORM_T40) || defined(PLATFORM_T41) || \
    defined(PLATFORM_C100)
            if (stream_is_h265) {
              const int nalType = stream.pack[i].nalType.h265NalType;
              frame_has_vps = frame_has_vps || nalType == 32;
              frame_has_sps = frame_has_sps || nalType == 33;
              frame_has_pps = frame_has_pps || nalType == 34;
              frame_has_idr = frame_has_idr || isH265IdrType(nalType);
              if (nalType == 32) {
                cachedVps = nalu;
              } else if (nalType == 33) {
                cachedSps = nalu;
              } else if (nalType == 34) {
                cachedPps = nalu;
              }
            } else {
              const int nalType = stream.pack[i].nalType.h264NalType;
              frame_has_sps = frame_has_sps || nalType == 7;
              frame_has_pps = frame_has_pps || nalType == 8;
              frame_has_idr = frame_has_idr || nalType == 5;
              if (nalType == 7) {
                cachedSps = nalu;
              } else if (nalType == 8) {
                cachedPps = nalu;
              }
            }
#elif defined(PLATFORM_T10) || defined(PLATFORM_T20) ||                        \
    defined(PLATFORM_T21) || defined(PLATFORM_T23)
            const int nalType = stream.pack[i].dataType.h264Type;
            frame_has_sps = frame_has_sps || nalType == 7;
            frame_has_pps = frame_has_pps || nalType == 8;
            frame_has_idr = frame_has_idr || nalType == 5;
            if (nalType == 7) {
              cachedSps = nalu;
            } else if (nalType == 8) {
              cachedPps = nalu;
            }
#elif defined(PLATFORM_T30)
            if (stream_is_h265) {
              const int nalType = stream.pack[i].dataType.h265Type;
              frame_has_vps = frame_has_vps || nalType == 32;
              frame_has_sps = frame_has_sps || nalType == 33;
              frame_has_pps = frame_has_pps || nalType == 34;
              frame_has_idr = frame_has_idr || isH265IdrType(nalType);
              if (nalType == 32) {
                cachedVps = nalu;
              } else if (nalType == 33) {
                cachedSps = nalu;
              } else if (nalType == 34) {
                cachedPps = nalu;
              }
            } else {
              const int nalType = stream.pack[i].dataType.h264Type;
              frame_has_sps = frame_has_sps || nalType == 7;
              frame_has_pps = frame_has_pps || nalType == 8;
              frame_has_idr = frame_has_idr || nalType == 5;
              if (nalType == 7) {
                cachedSps = nalu;
              } else if (nalType == 8) {
                cachedPps = nalu;
              }
            }
#endif
            frame_nalus.push_back(std::move(nalu));
#if defined(USE_AUDIO_STREAM_REPLICATOR)
            /* Since the audio stream is permanently in use by the stream
             * replicator, and the audio grabber and encoder standby is also
             * controlled by the video threads we need to wakeup the audio
             * thread
             */
            if (global_video[encChn]->hasDataCallback &&
                cfg->audio.input_enabled && !global_audio[0]->active &&
                !global_restart) {
              LOG_DDEBUG("NOTIFY AUDIO " << !global_audio[0]->active << " "
                                         << cfg->audio.input_enabled);
              global_audio[0]->should_grab_frames.notify_one();
            }
#endif
          }
        }

        if (global_video[encChn]->hasDataCallback ||
            bootstrap_capture_active) {
          const bool bootstrap_only =
              bootstrap_capture_active && !global_video[encChn]->hasDataCallback;
          const bool needBootstrapParameterSets =
              frame_has_idr &&
              (bootstrap_capture_active || global_video[encChn]->sync_required ||
               !global_video[encChn]->idr);
          if (needBootstrapParameterSets) {
            std::vector<H264NALUnit> injectedParameterSets;
            if (stream_is_h265) {
              if (!frame_has_vps && !cachedVps.data.empty()) {
                injectedParameterSets.push_back(cachedVps);
                frame_has_vps = true;
              }
              if (!frame_has_sps && !cachedSps.data.empty()) {
                injectedParameterSets.push_back(cachedSps);
                frame_has_sps = true;
              }
              if (!frame_has_pps && !cachedPps.data.empty()) {
                injectedParameterSets.push_back(cachedPps);
                frame_has_pps = true;
              }
            } else {
              if (!frame_has_sps && !cachedSps.data.empty()) {
                injectedParameterSets.push_back(cachedSps);
                frame_has_sps = true;
              }
              if (!frame_has_pps && !cachedPps.data.empty()) {
                injectedParameterSets.push_back(cachedPps);
                frame_has_pps = true;
              }
            }
            if (!injectedParameterSets.empty()) {
              frame_nalus.insert(frame_nalus.begin(),
                                 injectedParameterSets.begin(),
                                 injectedParameterSets.end());
            }
          }

          const bool frame_is_bootstrap =
              stream_is_h265
                  ? isH265BootstrapFrame(frame_has_vps, frame_has_sps,
                                         frame_has_pps, frame_has_idr)
                  : isH264BootstrapFrame(frame_has_sps, frame_has_pps,
                                         frame_has_idr);
          const bool frame_has_resync_point = frame_has_idr;

          if (!bootstrap_only &&
              (global_video[encChn]->sync_required ||
               !global_video[encChn]->idr)) {
            if (!frame_has_resync_point) {
              const auto now = std::chrono::steady_clock::now();
              if (last_resync_request ==
                      std::chrono::steady_clock::time_point{} ||
                  now - last_resync_request >= std::chrono::milliseconds(250)) {
                global_video[encChn]->msgChannel->clear();
                IMP_Encoder_RequestIDR(encChn);
                IMPEncoder::flush(encChn);
                last_resync_request = now;
              }
              IMP_Encoder_ReleaseStream(encChn, &stream);
              continue;
            }

            global_video[encChn]->msgChannel->clear();
            global_video[encChn]->idr = true;
            global_video[encChn]->sync_required = false;
            LOG_INFO("video channel:" << encChn
                                      << ". video sync restored on IDR"
                                      << ", bootstrap_only:" << bootstrap_only
                                      << ", frame_is_bootstrap:"
                                      << frame_is_bootstrap);
          }

          if (!frame_nalus.empty()) {
            VideoAccessUnit accessUnit;
            accessUnit.time = frame_time;
            accessUnit.durationInMicroseconds = frame_duration_us;
            for (const auto &nal : frame_nalus) {
              if (!needBootstrapParameterSets &&
                  isParameterSetNal(nal.data, stream_is_h265)) {
                continue;
              }
              appendAnnexBNalUnit(accessUnit.data, nal.data);
            }

            if (accessUnit.data.empty()) {
              IMP_Encoder_ReleaseStream(encChn, &stream);
              continue;
            }

            const bool queued_frame = global_video[encChn]->msgChannel->write_wait(
                std::move(accessUnit), std::chrono::milliseconds(5));
            if (!queued_frame) {
              congestion_drop_count += 1;
              const size_t cleared_backlog =
                  global_video[encChn]->msgChannel->clear();
              global_video[encChn]->sync_required = true;
              global_video[encChn]->idr = false;
              IMP_Encoder_RequestIDR(encChn);
              IMPEncoder::flush(encChn);

              const auto now = std::chrono::steady_clock::now();
              if (last_congestion_warn ==
                      std::chrono::steady_clock::time_point{} ||
                  now - last_congestion_warn >= std::chrono::seconds(1)) {
                LOG_WARN("video channel:" << encChn
                                          << ". sink congested, forcing resync"
                                          << ", dropped "
                                          << congestion_drop_count
                                          << " queued access unit(s) in the last interval"
                                          << ", cleared_backlog:"
                                          << cleared_backlog
                                          << ", frame nalus:"
                                          << frame_nalus.size()
                                          << ", packCount:" << stream.packCount
                                          << ", capacity:"
                                          << global_video[encChn]
                                                 ->msgChannel->capacity());
                congestion_drop_count = 0;
                last_congestion_warn = now;
              }
            } else {
              if (global_video[encChn]->hasDataCallback) {
                std::unique_lock<std::mutex> lock_stream{
                    global_video[encChn]->onDataCallbackLock};
                if (global_video[encChn]->onDataCallback)
                  global_video[encChn]->onDataCallback();
              }
            }
          }
        }

        IMP_Encoder_ReleaseStream(encChn, &stream);

        ms = WorkerUtils::getMonotonicTimeDiffInMs(
            &global_video[encChn]->stream->stats.ts);
        if (ms > 1000) {
          /* currently we write into osd and stream stats,
           * osd will be removed and redesigned in future
           */
          global_video[encChn]->stream->stats.bps = bps;
          global_video[encChn]->stream->osd.stats.bps = bps;
          global_video[encChn]->stream->stats.fps = fps;
          global_video[encChn]->stream->osd.stats.fps = fps;

          fps = 0;
          bps = 0;
          WorkerUtils::getMonotonicTimeOfDay(
              &global_video[encChn]->stream->stats.ts);
          global_video[encChn]->stream->osd.stats.ts =
              global_video[encChn]->stream->stats.ts;
          /*
          IMPEncoderCHNStat encChnStats;
          IMP_Encoder_Query(channel->encChn, &encChnStats);
          LOG_DEBUG("ChannelStats::" << channel->encChn <<
                      ", registered:" << encChnStats.registered <<
                      ", leftPics:" << encChnStats.leftPics <<
                      ", leftStreamBytes:" << encChnStats.leftStreamBytes <<
                      ", leftStreamFrames:" << encChnStats.leftStreamFrames <<
                      ", curPacks:" << encChnStats.curPacks <<
                      ", work_done:" << encChnStats.work_done);
          */
          if (global_video[encChn]->idr_fix) {
            IMP_Encoder_RequestIDR(encChn);
            global_video[encChn]->idr_fix--;
          }
        }
      } else {
        error_count++;
        LOG_DDEBUG("IMP_Encoder_PollingStream("
                   << encChn << ", " << cfg->general.imp_polling_timeout
                   << ") timeout !");
      }
    } else if (global_video[encChn]->onDataCallback == nullptr &&
               !global_restart_video && !global_video[encChn]->run_for_jpeg &&
               !bootstrap_capture_active) {
      LOG_DDEBUG("VIDEO LOCK"
                 << " channel:" << encChn << " hasCallbackIsNull:"
                 << (global_video[encChn]->onDataCallback == nullptr)
                 << " restartVideo:" << global_restart_video
                 << " runForJpeg:" << global_video[encChn]->run_for_jpeg);

      // A fresh client session after idle must restart the RTP/RTCP timeline
      // from the next hardware timestamp. Reusing the previous session's last
      // frame timestamp makes the next legitimate gap look like jitter and
      // causes stale-wallclock RTP timing on reconnect.
      last_frame_timestamp_us = -1;

      global_video[encChn]->stream->stats.bps = 0;
      global_video[encChn]->stream->stats.fps = 0;
      global_video[encChn]->stream->osd.stats.bps = 0;
      global_video[encChn]->stream->osd.stats.fps = 0;

      std::unique_lock<std::mutex> lock_stream{mutex_main};
      global_video[encChn]->active = false;
      while (global_video[encChn]->onDataCallback == nullptr &&
             !global_restart_video && !global_video[encChn]->run_for_jpeg &&
             !global_video[encChn]->bootstrap_capture_active.load(
                 std::memory_order_relaxed))
        global_video[encChn]->should_grab_frames.wait(lock_stream);

      global_video[encChn]->active = true;
      global_video[encChn]->is_activated.release();

      // unlock audio
      global_audio[0]->should_grab_frames.notify_one();

      LOG_DDEBUG("VIDEO UNLOCK" << " channel:" << encChn);
    }
  }
}

void *VideoWorker::thread_entry(void *arg) {
  StartHelper *sh = static_cast<StartHelper *>(arg);
  int encChn = sh->encChn;
  bool start_notified = false;

  LOG_DEBUG("Start stream_grabber thread for stream " << encChn);

  try {
    int ret;

    global_video[encChn]->ready = false;
    global_video[encChn]->running = false;
    global_video[encChn]->active = false;
    global_video[encChn]->imp_framesource = IMPFramesource::createNew(
        global_video[encChn]->stream, &cfg->sensor, encChn);
    global_video[encChn]->imp_encoder = IMPEncoder::createNew(
        global_video[encChn]->stream, encChn, encChn,
        global_video[encChn]->name);

    auto fail_init = [&]() {
      global_video[encChn]->ready = false;
      global_video[encChn]->running = false;
      global_video[encChn]->active = false;
      if (global_video[encChn]->imp_encoder) {
        global_video[encChn]->imp_encoder->deinit();
        delete global_video[encChn]->imp_encoder;
        global_video[encChn]->imp_encoder = nullptr;
      }
      if (global_video[encChn]->imp_framesource) {
        delete global_video[encChn]->imp_framesource;
        global_video[encChn]->imp_framesource = nullptr;
      }
      if (!start_notified) {
        sh->has_started.release();
        start_notified = true;
      }
      RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                   "VideoWorker::fail_init");
      return static_cast<void *>(nullptr);
    };

    ret = global_video[encChn]->imp_framesource->enable();
    if (ret != 0) {
      LOG_ERROR("Failed to enable frame source for stream " << encChn);
      return fail_init();
    }
    global_video[encChn]->run_for_jpeg = false;

    ret = IMP_Encoder_StartRecvPic(encChn);
    LOG_DEBUG_OR_ERROR(ret, "IMP_Encoder_StartRecvPic(" << encChn << ")");
    if (ret != 0) {
      return fail_init();
    }

    IMP_Encoder_RequestIDR(encChn);
    LOG_DEBUG("IMP_Encoder_RequestIDR(" << encChn << ")");
    global_video[encChn]->idr_fix = 2;

    global_video[encChn]->active = true;
    global_video[encChn]->running = true;
    global_video[encChn]->ready = true;

    sh->has_started.release();
    start_notified = true;

    VideoWorker worker(encChn);
    worker.run();

    global_video[encChn]->ready = false;
    ret = IMP_Encoder_StopRecvPic(encChn);
    LOG_DEBUG_OR_ERROR(ret, "IMP_Encoder_StopRecvPic(" << encChn << ")");

    if (global_video[encChn]->imp_framesource) {
      global_video[encChn]->imp_framesource->disable();

      if (global_video[encChn]->imp_encoder) {
        global_video[encChn]->imp_encoder->deinit();
        delete global_video[encChn]->imp_encoder;
        global_video[encChn]->imp_encoder = nullptr;
      }
    }

    return 0;
  } catch (...) {
    RuntimeGuard::logCaughtException("VideoWorker::thread_entry");
    if (!start_notified) {
      sh->has_started.release();
      start_notified = true;
    }
    global_video[encChn]->ready = false;
    global_video[encChn]->running = false;
    global_video[encChn]->active = false;
    if (global_video[encChn]->imp_encoder) {
      global_video[encChn]->imp_encoder->deinit();
      delete global_video[encChn]->imp_encoder;
      global_video[encChn]->imp_encoder = nullptr;
    }
    if (global_video[encChn]->imp_framesource) {
      delete global_video[encChn]->imp_framesource;
      global_video[encChn]->imp_framesource = nullptr;
    }
    RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                 "VideoWorker::thread_entry");
    return nullptr;
  }
}
