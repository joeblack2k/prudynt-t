#ifndef IMPDeviceSource_hpp
#define IMPDeviceSource_hpp

#include "AccessUnitBoundarySource.hh"
#include "FramedSource.hh"
#include "globals.hpp"
#include <condition_variable>
#include <mutex>
#include <queue>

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
