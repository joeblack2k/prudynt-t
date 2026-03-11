#ifndef IMPDeviceSource_hpp
#define IMPDeviceSource_hpp

#include "AccessUnitBoundarySource.hh"
#include "Config.hpp"
#include "FramedSource.hh"
#include "globals.hpp"
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <type_traits>

template <typename FrameType, typename Stream>
class IMPDeviceSource : public FramedSource, public AccessUnitBoundarySource {
public:
  static IMPDeviceSource *createNew(UsageEnvironment &env, int encChn,
                                    std::shared_ptr<Stream> stream,
                                    const char *name);

  void on_data_available() {
    if (eventTriggerId != 0) {
      envir().taskScheduler().triggerEvent(eventTriggerId, this);
    }
  }
  IMPDeviceSource(UsageEnvironment &env, int encChn,
                  std::shared_ptr<Stream> stream, const char *name);
  virtual ~IMPDeviceSource();
  bool lastFrameEndsAccessUnit() const override {
    return lastDeliveredEndsAccessUnit;
  }
  void suspend() { deinit(); }
  unsigned maxFrameSize() const override {
    if constexpr (std::is_same_v<FrameType, VideoAccessUnit>) {
      const unsigned configured =
          cfg ? static_cast<unsigned>(cfg->rtsp.out_buffer_size) : 0U;
      return std::max(1024U * 1024U, configured);
    }
    return 0;
  }
private:
  virtual void doGetNextFrame() override;
  static void deliverFrame0(void *clientData);
  void deliverFrame();
  void deinit();
  int encChn;
  std::shared_ptr<Stream> stream;
  std::string name; // for printing
  EventTriggerId eventTriggerId;
  bool deinitialized{false};
  bool lastDeliveredEndsAccessUnit{false};
};

#endif
