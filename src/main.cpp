#include "AudioWorker.hpp"
#include "BackchannelWorker.hpp"
#include "Config.hpp"
#include "ConfigWatcher.hpp"
#include "IMPBackchannel.hpp"
#include "IMPSystem.hpp"
#include "JPEGWorker.hpp"
#include "Logger.hpp"
#include "Motion.hpp"
#include "RTSP.hpp"
#include "RuntimeGuard.hpp"
#include "TimestampManager.hpp"
#include "VideoWorker.hpp"
#include "WS.hpp"
#include "WorkerUtils.hpp"
#include "globals.hpp"
#include "version.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
using namespace std::chrono;

std::mutex mutex_main;
std::condition_variable global_cv_worker_restart;

bool startup = true;
bool global_restart = false;

bool global_restart_rtsp = false;
bool global_restart_video = false;
bool global_restart_audio = false;

bool global_osd_thread_signal = false;
bool global_main_thread_signal = false;
bool global_motion_thread_signal = false;
std::atomic<char> global_rtsp_thread_signal{1};

std::shared_ptr<jpeg_stream> global_jpeg[NUM_VIDEO_CHANNELS] = {nullptr};
std::shared_ptr<video_stream> global_video[NUM_VIDEO_CHANNELS] = {nullptr};
#if defined(AUDIO_SUPPORT)
std::shared_ptr<audio_stream> global_audio[NUM_AUDIO_CHANNELS] = {nullptr};
std::shared_ptr<backchannel_stream> global_backchannel = nullptr;
#endif

std::shared_ptr<CFG> cfg = std::make_shared<CFG>();

WS ws;
RTSP rtsp;
Motion motion;
IMPSystem *imp_system = nullptr;

bool timesync_wait() {
  // I don't really have a better way to do this than
  // a no-earlier-than time. The most common sync failure
  // is time() == 0
  int timeout = 0;
  while (time(NULL) < 1647489843) {
    std::this_thread::sleep_for(seconds(1));
    ++timeout;
    if (timeout == 60)
      return false;
  }
  return true;
}

void start_video(int encChn) {
  StartHelper sh{encChn};
  int ret = pthread_create(&global_video[encChn]->thread, nullptr,
                           VideoWorker::thread_entry, static_cast<void *>(&sh));
  LOG_DEBUG_OR_ERROR(ret, "create video[" << encChn << "] thread");
  if (ret != 0) {
    RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                 "main::start_video");
    return;
  }

  // wait for initialization done
  sh.has_started.acquire();
}

int main(int argc, const char *argv[]) {
  (void)argc;
  (void)argv;

  try {
    LOG_INFO("PRUDYNT-T Next-Gen Video Daemon: " << FULL_VERSION_STRING);

    pthread_t cw_thread{};
    pthread_t ws_thread{};
    pthread_t osd_thread{};
    pthread_t rtsp_thread{};
    pthread_t motion_thread{};
    pthread_t backchannel_thread{};

    if (Logger::init(cfg->general.loglevel)) {
      LOG_ERROR("Logger initialization failed.");
      return 1;
    }

    RuntimeGuard::installProcessGuards();
    LOG_INFO("Starting Prudynt Video Server.");

    if (!timesync_wait()) {
      LOG_ERROR("Time is not synchronized.");
      return 1;
    }

    if (!imp_system) {
      imp_system = IMPSystem::createNew();
    }

    if (TimestampManager::getInstance().initialize() != 0) {
      LOG_ERROR("Failed to initialize TimestampManager");
      return 1;
    }

    global_video[0] =
        std::make_shared<video_stream>(0, &cfg->stream0, "stream0");
    global_video[1] =
        std::make_shared<video_stream>(1, &cfg->stream1, "stream1");
    global_jpeg[0] = std::make_shared<jpeg_stream>(2, &cfg->stream2);

#if defined(AUDIO_SUPPORT)
    global_audio[0] = std::make_shared<audio_stream>(1, 0, 0);
    global_backchannel = std::make_shared<backchannel_stream>();
#endif

    int ret = pthread_create(&cw_thread, nullptr, ConfigWatcher::thread_entry,
                             nullptr);
    LOG_DEBUG_OR_ERROR(ret, "create config watcher thread");
    if (ret != 0) {
      LOG_ERROR("Unable to create config watcher thread.");
      return 1;
    }

    ret = pthread_create(&ws_thread, nullptr, WS::run, &ws);
    LOG_DEBUG_OR_ERROR(ret, "create websocket thread");
    if (ret != 0) {
      LOG_ERROR("Unable to create websocket thread.");
      return 1;
    }

    while (true) {
      const bool restart_audio = startup || global_restart_audio;
      const bool restart_video = startup || global_restart_video;
      const bool restart_rtsp = startup || global_restart_rtsp;

      global_restart = true;
      global_restart_audio = false;
      global_restart_video = false;
      global_restart_rtsp = false;

#if defined(AUDIO_SUPPORT)
      if (cfg->audio.output_enabled && restart_audio) {
        ret = pthread_create(&backchannel_thread, nullptr,
                             BackchannelWorker::thread_entry, nullptr);
        LOG_DEBUG_OR_ERROR(ret, "create backchannel thread");
        if (ret != 0) {
          RuntimeGuard::requestRestart(RuntimeGuard::RESTART_AUDIO,
                                       "main::create_backchannel_thread");
        }
      }

      if (cfg->audio.input_enabled && restart_audio) {
        StartHelper sh{0};
        ret = pthread_create(&global_audio[0]->thread, nullptr,
                             AudioWorker::thread_entry,
                             static_cast<void *>(&sh));
        LOG_DEBUG_OR_ERROR(ret, "create audio thread");
        if (ret == 0) {
          sh.has_started.acquire();
        } else {
          RuntimeGuard::requestRestart(RuntimeGuard::RESTART_AUDIO,
                                       "main::create_audio_thread");
        }
      }
#endif

      if (restart_video) {
        if (cfg->stream0.enabled) {
          start_video(0);
        }

        if (cfg->stream1.enabled) {
          start_video(1);
        }

        if (cfg->stream2.enabled) {
          StartHelper sh{2};
          ret = pthread_create(&global_jpeg[0]->thread, nullptr,
                               JPEGWorker::thread_entry,
                               static_cast<void *>(&sh));
          LOG_DEBUG_OR_ERROR(ret, "create jpeg thread");
          if (ret == 0) {
            sh.has_started.acquire();
          } else {
            RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                         "main::create_jpeg_thread");
          }
        }

        if (cfg->stream0.osd.enabled || cfg->stream1.osd.enabled) {
          ret = pthread_create(&osd_thread, nullptr, OSD::thread_entry, NULL);
          LOG_DEBUG_OR_ERROR(ret, "create osd thread");
          if (ret != 0) {
            RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                         "main::create_osd_thread");
          }
        }

        if (cfg->motion.enabled) {
          ret = pthread_create(&motion_thread, nullptr, Motion::run, &motion);
          LOG_DEBUG_OR_ERROR(ret, "create motion thread");
          if (ret != 0) {
            RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                         "main::create_motion_thread");
          }
        }
      }

      if (global_rtsp_thread_signal != 0 && restart_rtsp) {
        ret = pthread_create(&rtsp_thread, nullptr, RTSP::run, &rtsp);
        LOG_DEBUG_OR_ERROR(ret, "create rtsp thread");
        if (ret != 0) {
          RuntimeGuard::requestRestart(RuntimeGuard::RESTART_RTSP,
                                       "main::create_rtsp_thread");
        }
      }

      usleep(250000 + (cfg->stream0.osd.start_delay * 1000) +
             cfg->stream1.osd.start_delay * 1000);

      if (restart_video) {
        if (cfg->stream0.enabled && !global_video[0]->ready.load()) {
          RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                       "main::stream0_not_ready");
        }
        if (cfg->stream1.enabled && !global_video[1]->ready.load()) {
          RuntimeGuard::requestRestart(RuntimeGuard::RESTART_VIDEO,
                                       "main::stream1_not_ready");
        }
      }

      LOG_DEBUG("main thread is going to sleep");
      std::unique_lock lck(mutex_main);

      startup = false;
      global_restart = false;

      while (!global_restart_rtsp && !global_restart_video &&
             !global_restart_audio) {
        global_cv_worker_restart.wait(lck);
      }
      lck.unlock();

      global_restart = true;

      if (global_restart_rtsp) {
        if (global_rtsp_thread_signal == 0) {
          global_rtsp_thread_signal = 1;
          ret = pthread_join(rtsp_thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join rtsp thread");
        }
      }

#if defined(AUDIO_SUPPORT)
      if (global_audio[0]->imp_audio && global_restart_audio) {
        global_audio[0]->running = false;
        global_audio[0]->should_grab_frames.notify_one();
        ret = pthread_join(global_audio[0]->thread, NULL);
        LOG_DEBUG_OR_ERROR(ret, "join audio thread");
      }

      if (global_backchannel->imp_backchannel && global_restart_audio) {
        global_backchannel->running = false;
        global_backchannel->should_grab_frames.notify_one();
        ret = pthread_join(backchannel_thread, NULL);
        LOG_DEBUG_OR_ERROR(ret, "join backchannel thread");
      }
#endif

      if (global_restart_video) {
        if (global_motion_thread_signal) {
          global_motion_thread_signal = false;
          ret = pthread_join(motion_thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join motion thread");
        }

        if (global_osd_thread_signal) {
          global_osd_thread_signal = false;
          ret = pthread_join(osd_thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join osd thread");
        }

        if (global_jpeg[0]->imp_encoder) {
          global_jpeg[0]->running = false;
          global_jpeg[0]->should_grab_frames.notify_one();
          ret = pthread_join(global_jpeg[0]->thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join jpeg thread");
        }

        if (global_video[1]->imp_encoder) {
          global_video[1]->running = false;
          global_video[1]->should_grab_frames.notify_one();
          ret = pthread_join(global_video[1]->thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join stream1 thread");
        }

        if (global_video[0]->imp_encoder) {
          global_video[0]->running = false;
          global_video[0]->should_grab_frames.notify_one();
          ret = pthread_join(global_video[0]->thread, NULL);
          LOG_DEBUG_OR_ERROR(ret, "join stream0 thread");
        }
      }
    }
  } catch (...) {
    RuntimeGuard::logCaughtException("main");
    return 1;
  }

  return 0;
}
