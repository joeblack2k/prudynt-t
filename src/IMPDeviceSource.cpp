#include "IMPDeviceSource.hpp"
#include "GroupsockHelper.hh"
#include "WorkerUtils.hpp"
#include <iostream>
static unsigned frameDurationUs(const AudioFrame &frame) {
  return frame.durationInMicroseconds;
}

static unsigned frameDurationUs(const VideoAccessUnit &accessUnit) {
  return accessUnit.durationInMicroseconds;
}

static bool endsAccessUnit(const AudioFrame &) {
  return false;
}

static bool endsAccessUnit(const VideoAccessUnit &) {
  return true;
}

// explicit instantiation
template class IMPDeviceSource<VideoAccessUnit, video_stream>;
template class IMPDeviceSource<AudioFrame, audio_stream>;

template <typename FrameType, typename Stream>
IMPDeviceSource<FrameType, Stream> *
IMPDeviceSource<FrameType, Stream>::createNew(UsageEnvironment &env, int encChn,
                                              std::shared_ptr<Stream> stream,
                                              const char *name) {
  return new IMPDeviceSource<FrameType, Stream>(env, encChn, stream, name);
}

template <typename FrameType, typename Stream>
IMPDeviceSource<FrameType, Stream>::IMPDeviceSource(
    UsageEnvironment &env, int encChn, std::shared_ptr<Stream> stream,
    const char *name)
    : FramedSource(env), encChn(encChn), stream{stream}, name{name},
      eventTriggerId(0) {
  std::lock_guard lock_stream{mutex_main};
  std::lock_guard lock_callback{stream->onDataCallbackLock};
  stream->onDataCallback = [this]() { this->on_data_available(); };
  stream->hasDataCallback = true;

  eventTriggerId = envir().taskScheduler().createEventTrigger(deliverFrame0);
  stream->should_grab_frames.notify_one();
  LOG_DEBUG("IMPDeviceSource " << name
                               << " constructed, encoder channel:" << encChn);
}

template <typename FrameType, typename Stream>
void IMPDeviceSource<FrameType, Stream>::deinit() {
  if (deinitialized) {
    return;
  }
  deinitialized = true;

  std::lock_guard lock_stream{mutex_main};
  std::lock_guard lock_callback{stream->onDataCallbackLock};
  if (eventTriggerId != 0) {
    envir().taskScheduler().deleteEventTrigger(eventTriggerId);
    eventTriggerId = 0;
  }
  stream->hasDataCallback = false;
  stream->onDataCallback = nullptr;
  LOG_DEBUG("IMPDeviceSource " << name
                               << " destructed, encoder channel:" << encChn);
}

template <typename FrameType, typename Stream>
IMPDeviceSource<FrameType, Stream>::~IMPDeviceSource() {
  deinit();
}

template <typename FrameType, typename Stream>
void IMPDeviceSource<FrameType, Stream>::doGetNextFrame() {
  deliverFrame();
}

template <typename FrameType, typename Stream>
void IMPDeviceSource<FrameType, Stream>::deliverFrame0(void *clientData) {
  ((IMPDeviceSource<FrameType, Stream> *)clientData)->deliverFrame();
}

template <typename FrameType, typename Stream>
void IMPDeviceSource<FrameType, Stream>::deliverFrame() {
  if (!isCurrentlyAwaitingData())
    return;

  FrameType nal;
  if (stream->msgChannel->read(&nal)) {
    if (fTo == nullptr || nal.data.empty()) {
      fFrameSize = 0;
      lastDeliveredEndsAccessUnit = false;
      return;
    }

    if (nal.data.size() > fMaxSize) {
      fFrameSize = fMaxSize;
      fNumTruncatedBytes = nal.data.size() - fMaxSize;
    } else {
      fFrameSize = nal.data.size();
    }

    fPresentationTime = nal.time;
    fDurationInMicroseconds = frameDurationUs(nal);
    lastDeliveredEndsAccessUnit = endsAccessUnit(nal);

    // TIMESTAMP DEBUG: Log RTP presentation time assignment
    LOG_DEBUG("RTP_TIMESTAMP_3_PRESENTATION: fPresentationTime.tv_sec="
              << fPresentationTime.tv_sec
              << " fPresentationTime.tv_usec=" << fPresentationTime.tv_usec);

    memcpy(fTo, &nal.data[0], fFrameSize);

    if (fFrameSize > 0) {
      FramedSource::afterGetting(this);
    }
  } else {
    fFrameSize = 0;
    lastDeliveredEndsAccessUnit = false;
  }
}
