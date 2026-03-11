#include "AudioWorker.hpp"

#include "Config.hpp"
#include "Logger.hpp"
#include "RTSPStatus.hpp"
#include "TimestampManager.hpp"
#include "WorkerUtils.hpp"
#include "globals.hpp"
#include <chrono>
#include <cstdlib>

#define MODULE "AudioWorker"

#if defined(AUDIO_SUPPORT)

AudioWorker::AudioWorker(int chn) : encChn(chn) {
  LOG_DEBUG("AudioWorker created for channel " << encChn);
}

AudioWorker::~AudioWorker() {
  LOG_DEBUG("AudioWorker destroyed for channel " << encChn);
}

void AudioWorker::process_audio_frame_direct(IMPAudioFrame &frame) {
  uint8_t *start = (uint8_t *)frame.virAddr;
  uint8_t *end = start + frame.len;

  const unsigned int inputChannels =
      frame.soundmode == AUDIO_SOUND_MODE_STEREO ? 2U : 1U;
  const unsigned int samplesPerChannel =
      inputChannels == 0 ? 0U
                         : (frame.len / sizeof(int16_t)) / inputChannels;
  const unsigned int sampleRate = global_audio[encChn]->imp_audio->sample_rate;
  const int64_t frameDurationUs =
      (sampleRate > 0 && samplesPerChannel > 0)
          ? (static_cast<int64_t>(samplesPerChannel) * 1000000LL) / sampleRate
          : 0;
  const bool useAacSampleClock =
      global_audio[encChn]->imp_audio->format == IMPAudioFormat::AAC &&
      frameDurationUs > 0;

  IMPAudioStream stream{};
  bool streamAcquired = false;
  if (global_audio[encChn]->imp_audio->format != IMPAudioFormat::PCM) {
    if (IMP_AENC_SendFrame(global_audio[encChn]->aeChn, &frame) != 0) {
      LOG_ERROR("IMP_AENC_SendFrame(" << global_audio[encChn]->devId << ", "
                                      << global_audio[encChn]->aeChn
                                      << ") failed");
    } else {
      if (useAacSampleClock) {
        const int64_t systemTimestampUs =
            TimestampManager::getInstance().getTimestampUs();
        const int64_t videoTimestampUs =
            global_video[0] != nullptr
                ? global_video[0]->latestFrameTimestampUs.load(
                      std::memory_order_relaxed)
                : 0;
        int64_t rawTimestampUs =
            videoTimestampUs > 0 ? videoTimestampUs : systemTimestampUs;
        if (frame.timeStamp > 0) {
          const int64_t frameTimestampUs =
              TimestampManager::getInstance().normalizeTimestampUs(
                  static_cast<int64_t>(frame.timeStamp));
          constexpr int64_t kAudioClockMismatchThresholdUs = 250000;
          if (std::llabs(frameTimestampUs - rawTimestampUs) <=
              kAudioClockMismatchThresholdUs) {
            rawTimestampUs = frameTimestampUs;
          } else {
            LOG_WARN("AudioWorker ignoring divergent audio frame timestamp on "
                     "channel "
                     << encChn << " frame_ts_us=" << frameTimestampUs
                     << " video_ts_us=" << videoTimestampUs
                     << " system_ts_us=" << systemTimestampUs);
          }
        }
        constexpr int64_t kAacClockResyncThresholdUs = 250000;

        if (aacNextInputTimestampUs <= 0 ||
            std::llabs(rawTimestampUs - aacNextInputTimestampUs) >
                kAacClockResyncThresholdUs) {
          if (aacNextInputTimestampUs > 0) {
            LOG_INFO("AudioWorker resyncing AAC sample clock on channel "
                     << encChn << " raw_ts_us=" << rawTimestampUs
                     << " expected_ts_us=" << aacNextInputTimestampUs
                     << " pending_frames=" << aacPendingTimestampsUs.size());
          }
          aacPendingTimestampsUs.clear();
          aacNextInputTimestampUs = rawTimestampUs;
        }

        if (aacNextInputTimestampUs <= 0) {
          aacNextInputTimestampUs = rawTimestampUs;
        }

        aacPendingTimestampsUs.push_back(aacNextInputTimestampUs);
        LOG_DEBUG("AUDIO_TIMESTAMP_AAC_INPUT: ts_us="
                  << aacNextInputTimestampUs
                  << " frame_duration_us=" << frameDurationUs
                  << " pending_frames=" << aacPendingTimestampsUs.size());
        aacNextInputTimestampUs += frameDurationUs;
      }

      if (IMP_AENC_PollingStream(global_audio[encChn]->aeChn,
                                      cfg->general.imp_polling_timeout) != 0) {
        LOG_ERROR("IMP_AENC_PollingStream(" << global_audio[encChn]->devId
                                            << ", "
                                            << global_audio[encChn]->aeChn
                                            << ") failed");
      } else if (IMP_AENC_GetStream(global_audio[encChn]->aeChn, &stream,
                                    IMPBlock::BLOCK) != 0) {
        LOG_ERROR("IMP_AENC_GetStream(" << global_audio[encChn]->devId << ", "
                                        << global_audio[encChn]->aeChn
                                        << ") failed");
      } else {
        start = (uint8_t *)stream.stream;
        end = start + stream.len;
        streamAcquired = true;
      }
    }
  }

  AudioFrame af;
  if (end > start) {
    af.data.insert(af.data.end(), start, end);
  }

  struct timeval encoder_time;
  bool haveEncoderTime = false;
  if (useAacSampleClock && !af.data.empty() && !aacPendingTimestampsUs.empty()) {
    const int64_t packetTimestampUs = aacPendingTimestampsUs.front();
    aacPendingTimestampsUs.pop_front();
    encoder_time.tv_sec = packetTimestampUs / 1000000;
    encoder_time.tv_usec = packetTimestampUs % 1000000;
    haveEncoderTime = true;
    LOG_DEBUG("AUDIO_TIMESTAMP_AAC_OUTPUT: ts_us="
              << packetTimestampUs << " pending_frames="
              << aacPendingTimestampsUs.size());
  }

  if (!haveEncoderTime && frame.timeStamp > 0) {
    TimestampManager::getInstance().timestampToTimeval(frame.timeStamp,
                                                       &encoder_time);
    LOG_DEBUG("AUDIO_TIMESTAMP_INPUT: using frame.timeStamp="
              << frame.timeStamp << " tv_sec=" << encoder_time.tv_sec
              << " tv_usec=" << encoder_time.tv_usec);
  } else if (!haveEncoderTime) {
    TimestampManager::getInstance().getTimestamp(&encoder_time);
    LOG_DEBUG("AUDIO_TIMESTAMP_DIRECT: fresh timestamp tv_sec="
              << encoder_time.tv_sec << " tv_usec=" << encoder_time.tv_usec);
  }

  af.time = encoder_time;
  af.durationInMicroseconds =
      frameDurationUs > 0 ? static_cast<unsigned>(frameDurationUs) : 0U;

  if (!af.data.empty() && global_audio[encChn]->hasDataCallback &&
      (global_video[0]->hasDataCallback || global_video[1]->hasDataCallback)) {
    const size_t audio_size = af.data.size();
    const bool queued_without_drop =
        global_audio[encChn]->msgChannel->write_wait_drop_oldest(
            std::move(af), std::chrono::milliseconds(5));
    (void)audio_size;
    if (!queued_without_drop) {
      static size_t drop_count = 0;
      static auto last_warn = std::chrono::steady_clock::time_point{};
      drop_count++;
      const auto now = std::chrono::steady_clock::now();
      if (last_warn == std::chrono::steady_clock::time_point{} ||
          now - last_warn >= std::chrono::seconds(1)) {
#if defined(USE_AUDIO_STREAM_REPLICATOR)
        LOG_DDEBUG("audio encChn:" << encChn << ", dropped " << drop_count
                                   << " frame(s) in the last interval"
                                   << ", last size:" << audio_size);
#else
        LOG_ERROR("audio encChn:" << encChn << ", dropped " << drop_count
                                  << " frame(s) in the last interval"
                                  << ", last size:" << audio_size);
#endif
        drop_count = 0;
        last_warn = now;
      }
    }
    std::unique_lock<std::mutex> lock_stream{
        global_audio[encChn]->onDataCallbackLock};
    if (global_audio[encChn]->onDataCallback)
      global_audio[encChn]->onDataCallback();
  } else if (useAacSampleClock && streamAcquired && af.data.empty()) {
    LOG_DEBUG("AUDIO_TIMESTAMP_AAC_BUFFERED: pending_frames="
              << aacPendingTimestampsUs.size());
  }

  if (streamAcquired &&
      IMP_AENC_ReleaseStream(global_audio[encChn]->aeChn, &stream) < 0) {
    LOG_ERROR("IMP_AENC_ReleaseStream(" << global_audio[encChn]->devId << ", "
                                        << global_audio[encChn]->aeChn
                                        << ", &stream) failed");
  }
}

void AudioWorker::process_frame(IMPAudioFrame &frame) {
  // Handle Opus frame accumulation (320 -> 960 samples) to fix timing drift
  if (global_audio[encChn]->imp_audio->format == IMPAudioFormat::OPUS &&
      targetSamplesPerChannel > 0) {
    int samplesPerChannel = (frame.len / sizeof(int16_t)) /
                            global_audio[encChn]->imp_audio->outChnCnt;

    // If this is the first frame in the buffer, save the timestamp
    if (frameBuffer.empty()) {
      bufferStartTimestamp =
          frame.timeStamp > 0
              ? TimestampManager::getInstance().normalizeTimestampUs(
                    static_cast<int64_t>(frame.timeStamp))
              : TimestampManager::getInstance().getTimestampUs();
      // AUDIO SYNC DEBUG: Always log frame accumulation start for sync
      // debugging
      LOG_DEBUG("AUDIO_SYNC_ACCUMULATION_START: "
                << samplesPerChannel
                << " samples per channel, timestamp=" << bufferStartTimestamp);
    }

    // Buffer safety: bound growth and drop oldest on overflow
    int outCh = global_audio[encChn]->imp_audio->outChnCnt;
    int16_t *samples = (int16_t *)frame.virAddr;
    int totalSamples = frame.len / sizeof(int16_t);
    int currentSamplesPerChannel = frameBuffer.size() / outCh;
    int incomingSamplesPerChannel = totalSamples / outCh;
    int predictedSamplesPerChannel =
        currentSamplesPerChannel + incomingSamplesPerChannel;

    if (warnBufferSamplesPerChannel > 0 &&
        predictedSamplesPerChannel >= warnBufferSamplesPerChannel) {
      // Rate-limit buffer capacity warnings to avoid log spam
      static auto lastWarnTime = std::chrono::steady_clock::now();
      auto now = std::chrono::steady_clock::now();
      auto timeSinceLastWarn =
          std::chrono::duration_cast<std::chrono::seconds>(now - lastWarnTime);

      if (timeSinceLastWarn.count() >= 5) { // Warn at most every 5 seconds
        LOG_WARN("AudioWorker buffer nearing capacity: "
                 << predictedSamplesPerChannel << "/"
                 << maxBufferSamplesPerChannel << " samples/ch ("
                 << bufferDropCount.load() << " drops so far)");
        lastWarnTime = now;
      }
    }

    // Drop oldest samples to keep within capacity
    while (maxBufferSamplesPerChannel > 0 &&
           predictedSamplesPerChannel > maxBufferSamplesPerChannel &&
           !frameBuffer.empty()) {
      int dropSamplesPerChannel =
          std::max(targetSamplesPerChannel,
                   predictedSamplesPerChannel - maxBufferSamplesPerChannel);
      int dropTotalSamples = dropSamplesPerChannel * outCh;
      dropTotalSamples = std::min(dropTotalSamples, (int)frameBuffer.size());
      frameBuffer.erase(frameBuffer.begin(),
                        frameBuffer.begin() + dropTotalSamples);
      predictedSamplesPerChannel -= dropSamplesPerChannel;
      bufferDropCount.fetch_add(1);
      // Advance buffer start PTS accordingly
      bufferStartTimestamp +=
          (int64_t)((dropSamplesPerChannel * 1000000LL) /
                    global_audio[encChn]->imp_audio->sample_rate);
      // Expose metrics via RTSPStatus
      {
        std::string streamName = std::string("audio") + std::to_string(encChn);
        RTSPStatus::writeCustomParameter(
            streamName, "buffer_drop_count",
            std::to_string(bufferDropCount.load()));
        RTSPStatus::writeCustomParameter(
            streamName, "buffer_level_samples_per_channel",
            std::to_string(predictedSamplesPerChannel));
      }
      LOG_WARN("AudioWorker dropped " << dropSamplesPerChannel
                                      << " samples/ch to bound buffer");
    }

    // Add samples to buffer
    frameBuffer.insert(frameBuffer.end(), samples, samples + totalSamples);

    currentSamplesPerChannel = frameBuffer.size() / outCh;

    // Check if we have enough samples for a complete Opus frame
    // CRITICAL FIX: Use while loop to process multiple accumulated frames
    while (currentSamplesPerChannel >= targetSamplesPerChannel) {
      // Create a new frame with exactly the right number of samples
      int targetTotalSamples =
          targetSamplesPerChannel * global_audio[encChn]->imp_audio->outChnCnt;
      int targetBytes = targetTotalSamples * sizeof(int16_t);

      IMPAudioFrame opusFrame = frame;
      opusFrame.virAddr = (uint32_t *)frameBuffer.data();
      opusFrame.len = targetBytes;
      // Keep original timestamp - the monotonic PTS will be applied in
      // process_audio_frame_direct
      opusFrame.timeStamp = bufferStartTimestamp;

      // AUDIO SYNC DEBUG: Always log frame ready for sync debugging
      LOG_DEBUG("AUDIO_SYNC_FRAME_READY: accumulated "
                << currentSamplesPerChannel << " samples per channel, sending "
                << targetSamplesPerChannel
                << ", timestamp=" << bufferStartTimestamp);

      // Analyze raw PCM data for corruption patterns
      static int analysis_count = 0;
      if (analysis_count < 5) {
        int16_t *samples = (int16_t *)frameBuffer.data();
        int16_t min_val = samples[0], max_val = samples[0];
        int zero_count = 0, clip_count = 0;

        for (int i = 0; i < targetTotalSamples; i++) {
          if (samples[i] == 0)
            zero_count++;
          if (samples[i] >= 32767 || samples[i] <= -32768)
            clip_count++;
          if (samples[i] < min_val)
            min_val = samples[i];
          if (samples[i] > max_val)
            max_val = samples[i];
        }

        LOG_DEBUG("Raw PCM analysis "
                  << analysis_count << ": min=" << min_val
                  << ", max=" << max_val << ", zeros=" << zero_count
                  << ", clipped=" << clip_count << "/" << targetTotalSamples);
        analysis_count++;
      }

      // Process the accumulated frame
      process_audio_frame_direct(opusFrame);

      // Remove processed samples from buffer
      frameBuffer.erase(frameBuffer.begin(),
                        frameBuffer.begin() + targetTotalSamples);

      // Update timestamp for next frame
      bufferStartTimestamp += (targetSamplesPerChannel * 1000000LL) /
                              global_audio[encChn]->imp_audio->sample_rate;

      // Recalculate remaining samples for next iteration
      currentSamplesPerChannel =
          frameBuffer.size() / global_audio[encChn]->imp_audio->outChnCnt;
    }

    return; // Don't process the original frame
  }

  if (global_audio[encChn]->imp_audio->outChnCnt == 2 &&
      frame.soundmode == AUDIO_SOUND_MODE_MONO) {
    size_t sample_size = frame.bitwidth / 8;
    size_t num_samples = frame.len / sample_size;
    size_t stereo_size = frame.len * 2;
    uint8_t *stereo_buffer = new uint8_t[stereo_size];

    for (size_t i = 0; i < num_samples; i++) {
      uint8_t *mono_sample = ((uint8_t *)frame.virAddr) + (i * sample_size);
      uint8_t *stereo_left = stereo_buffer + (i * sample_size * 2);
      uint8_t *stereo_right = stereo_left + sample_size;
      memcpy(stereo_left, mono_sample, sample_size);
      memcpy(stereo_right, mono_sample, sample_size);
    }

    IMPAudioFrame stereo_frame = frame;
    stereo_frame.virAddr = (uint32_t *)stereo_buffer;
    stereo_frame.len = stereo_size;
    stereo_frame.soundmode = AUDIO_SOUND_MODE_STEREO;

    process_audio_frame_direct(stereo_frame);
    delete[] stereo_buffer;
  } else {
    process_audio_frame_direct(frame);
  }
}

void AudioWorker::run() {
  LOG_DEBUG("Start audio processing run loop for channel " << encChn);

  // Using global TimestampManager for unified audio/video timeline
  LOG_DEBUG("AudioWorker using TimestampManager for unified timeline");

  if (global_audio[encChn]->imp_audio->format == IMPAudioFormat::AAC) {
    LOG_DEBUG("AudioReframer will be initialized from the first AAC PCM frame "
              "for channel "
              << encChn);
  } else {
    LOG_DEBUG("AudioReframer not needed or imp_audio not ready for channel "
              << encChn);
  }

  // Initialize frame accumulator for Opus
  // RFC 7587 COMPLIANCE NOTE: OPUS RTP timestamps MUST always use 48kHz clock
  // rate for signaling purposes, but the actual input sampling rate can be
  // different (8kHz, 16kHz, 24kHz, 48kHz, etc.). The frame accumulator must
  // collect samples based on the ACTUAL input sample rate, not the RTP clock
  // rate. For 20ms frames: required_samples = actual_input_rate * 0.020
  if (global_audio[encChn]->imp_audio->format == IMPAudioFormat::OPUS) {
    // Calculate samples for 20ms at the actual input sample rate
    targetSamplesPerChannel =
        global_audio[encChn]->imp_audio->sample_rate * 0.020;
    frameBuffer.clear();
    // Compute buffer bounds (configurable via cfg->audio.* if provided)
    int warnFrames = 3;
    int capFrames = 5;
    // Optional config overrides
    if (cfg && cfg->config_loaded) {
      warnFrames = std::max(1, cfg->audio.buffer_warn_frames);
      capFrames = std::max(warnFrames + 1, cfg->audio.buffer_cap_frames);
    }
    warnBufferSamplesPerChannel = targetSamplesPerChannel * warnFrames;
    maxBufferSamplesPerChannel = targetSamplesPerChannel * capFrames;
    LOG_DEBUG("Opus frame accumulator initialized: target="
              << targetSamplesPerChannel << " samples per channel (20ms at "
              << global_audio[encChn]->imp_audio->sample_rate << "Hz), "
              << "warn@" << warnBufferSamplesPerChannel << ", cap@"
              << maxBufferSamplesPerChannel);
    // Expose initial metrics and thresholds
    {
      std::string streamName = std::string("audio") + std::to_string(encChn);
      RTSPStatus::writeCustomParameter(
          streamName, "buffer_warn_samples_per_channel",
          std::to_string(warnBufferSamplesPerChannel));
      RTSPStatus::writeCustomParameter(
          streamName, "buffer_cap_samples_per_channel",
          std::to_string(maxBufferSamplesPerChannel));
      RTSPStatus::writeCustomParameter(streamName, "buffer_drop_count",
                                       std::to_string(bufferDropCount.load()));
    }
  }

  while (global_audio[encChn]->running) {
    if (global_audio[encChn]->hasDataCallback && cfg->audio.input_enabled &&
        (global_video[0]->hasDataCallback ||
         global_video[1]->hasDataCallback)) {
      if (IMP_AI_PollingFrame(global_audio[encChn]->devId,
                              global_audio[encChn]->aiChn,
                              cfg->general.imp_polling_timeout) == 0) {
        IMPAudioFrame frame;
        if (IMP_AI_GetFrame(global_audio[encChn]->devId,
                            global_audio[encChn]->aiChn, &frame,
                            IMPBlock::BLOCK) != 0) {
          LOG_ERROR("IMP_AI_GetFrame(" << global_audio[encChn]->devId << ", "
                                       << global_audio[encChn]->aiChn
                                       << ") failed");
        }

        // Hardware timestamps are already monotonic (from
        // IMP_System_RebaseTimeStamp) Use them directly - no conversion needed
        // with 64-bit approach DeepSeek's recommendation: use hardware
        // timestamps as-is since they're already monotonic

        if (global_audio[encChn]->imp_audio->format == IMPAudioFormat::AAC) {
          const unsigned int inputChannels =
              frame.soundmode == AUDIO_SOUND_MODE_STEREO ? 2U : 1U;
          const unsigned int inputSamplesPerChannel =
              (frame.len / sizeof(int16_t)) / inputChannels;

          if (inputSamplesPerChannel == 0) {
            LOG_WARN("Skipping empty AAC PCM frame on channel " << encChn);
          } else {
            if (!reframer || reframerInputChannels != inputChannels) {
              const unsigned int maxInputSamplesPerFrame = std::max(
                  static_cast<unsigned int>(
                      std::max(1, global_audio[encChn]
                                      ->imp_audio->input_samples_per_frame)),
                  inputSamplesPerChannel);
              reframer = std::make_unique<AudioReframer>(
                  global_audio[encChn]->imp_audio->sample_rate, inputChannels,
                  maxInputSamplesPerFrame,
                  /* outputSamplesPerFrame */ 1024);
              reframerInputChannels = inputChannels;
              LOG_INFO("AudioReframer created for channel "
                       << encChn
                       << " with inputChannels=" << inputChannels
                       << ", inputSamplesPerFrame="
                       << maxInputSamplesPerFrame
                       << ", outputSamplesPerFrame=1024");
            }

            const int64_t inputTimestamp =
                frame.timeStamp > 0
                    ? TimestampManager::getInstance().normalizeTimestampUs(
                          static_cast<int64_t>(frame.timeStamp))
                    : TimestampManager::getInstance().getTimestampUs();
            reframer->addFrame(reinterpret_cast<uint8_t *>(frame.virAddr),
                               inputSamplesPerChannel, inputTimestamp);
            while (reframer->hasMoreFrames()) {
              size_t frameLen =
                  1024 * sizeof(uint16_t) * reframerInputChannels;
              std::vector<uint8_t> frameData(frameLen, 0);
              int64_t audio_ts;
              reframer->getReframedFrame(frameData.data(), audio_ts);
              IMPAudioFrame reframed = {
                  .bitwidth = frame.bitwidth,
                  .soundmode = frame.soundmode,
                  .virAddr = reinterpret_cast<uint32_t *>(frameData.data()),
                  .phyAddr = frame.phyAddr,
                  .timeStamp = audio_ts,
                  .seq = frame.seq,
                  .len = static_cast<int>(frameLen)};
              process_frame(reframed);
            }
          }
        } else {
          process_frame(frame);
        }

        if (IMP_AI_ReleaseFrame(global_audio[encChn]->devId,
                                global_audio[encChn]->aiChn, &frame) < 0) {
          LOG_ERROR("IMP_AI_ReleaseFrame("
                    << global_audio[encChn]->devId << ", "
                    << global_audio[encChn]->aiChn << ", &frame) failed");
        }
      } else {
        LOG_DEBUG(global_audio[encChn]->devId
                  << ", " << global_audio[encChn]->aiChn << " POLLING TIMEOUT");
      }
    } else if (cfg->audio.input_enabled && !global_restart) {
      std::unique_lock<std::mutex> lock_stream{mutex_main};
      global_audio[encChn]->active = false;
      aacPendingTimestampsUs.clear();
      aacNextInputTimestampUs = 0;
      LOG_DDEBUG("AUDIO LOCK");

      /* Since the audio stream is permanently in use by the stream replicator,
       * we send the audio grabber and encoder to standby when no video is
       * requested.
       */
      while ((global_audio[encChn]->onDataCallback == nullptr ||
              (!global_video[0]->hasDataCallback &&
               !global_video[1]->hasDataCallback)) &&
             !global_restart_audio) {
        global_audio[encChn]->should_grab_frames.wait(lock_stream);
      }
      global_audio[encChn]->active = true;
      LOG_DDEBUG("AUDIO UNLOCK");
    } else {
      /* to prevent clogging on startup or while restarting the threads
       * we wait for 250ms
       */
      usleep(250 * 1000);
    }
  }
}

void *AudioWorker::thread_entry(void *arg) {
  StartHelper *sh = static_cast<StartHelper *>(arg);
  int encChn = sh->encChn;

  LOG_DEBUG("Start audio_grabber thread for device "
            << global_audio[encChn]->devId << " and channel "
            << global_audio[encChn]->aiChn << " and encoder "
            << global_audio[encChn]->aeChn);

  try {
    global_audio[encChn]->imp_audio = IMPAudio::createNew(
        global_audio[encChn]->devId, global_audio[encChn]->aiChn,
        global_audio[encChn]->aeChn);
    // Keep global devId in sync with actual initialized device (IMPAudio may
    // adjust devId on some platforms)
    if (global_audio[encChn]->imp_audio &&
        global_audio[encChn]->devId != global_audio[encChn]->imp_audio->devId) {
      LOG_INFO("AudioWorker: remapping devId from "
               << global_audio[encChn]->devId << " to "
               << global_audio[encChn]->imp_audio->devId
               << " based on hardware init");
      global_audio[encChn]->devId = global_audio[encChn]->imp_audio->devId;
    }
  } catch (const std::exception &e) {
    LOG_ERROR("Failed to initialize audio: " << e.what());
    global_audio[encChn]->imp_audio = nullptr;
    global_audio[encChn]->running = false;
    // inform main that initialization is complete (even though it failed)
    sh->has_started.release();
    return nullptr;
  }

  // inform main that initialization is complete
  sh->has_started.release();

  /* 'active' indicates, the thread is activly polling and grabbing images
   * 'running' describes the runlevel of the thread, if this value is set to
   * false the thread exits and cleanup all ressources
   */
  global_audio[encChn]->active = true;
  global_audio[encChn]->running = true;

  AudioWorker worker(encChn);
  worker.run();

  if (global_audio[encChn]->imp_audio) {
    delete global_audio[encChn]->imp_audio;
  }

  return 0;
}

#endif // AUDIO_SUPPORT
