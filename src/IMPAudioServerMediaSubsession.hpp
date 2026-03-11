#ifndef IMPAudioServerMediaSubsession_hpp
#define IMPAudioServerMediaSubsession_hpp

#include "OnDemandServerMediaSubsession.hh"

class IMPAudioServerMediaSubsession : public OnDemandServerMediaSubsession {
public:
  static IMPAudioServerMediaSubsession *createNew(UsageEnvironment &env,
                                                  int audioChn,
                                                  int videoChn);

protected:
  IMPAudioServerMediaSubsession(UsageEnvironment &env, int audioChn,
                                int videoChn);
  virtual ~IMPAudioServerMediaSubsession();

  virtual FramedSource *createNewStreamSource(unsigned clientSessionId,
                                              unsigned &estBitrate);
  virtual RTPSink *createNewRTPSink(Groupsock *rtpGroupsock,
                                    unsigned char rtpPayloadTypeIfDynamic,
                                    FramedSource *inputSource);
  virtual void startStream(
      unsigned clientSessionId, void *streamToken, TaskFunc *rtcpRRHandler,
      void *rtcpRRHandlerClientData, unsigned short &rtpSeqNum,
      unsigned &rtpTimestamp,
      ServerRequestAlternativeByteHandler *serverRequestAlternativeByteHandler,
      void *serverRequestAlternativeByteHandlerClientData);

protected:
  virtual char const *getAuxSDPLine(RTPSink *rtpSink,
                                    FramedSource *inputSource);

private:
  int audioChn;
  int videoChn;
  char *fAuxSDPLine = nullptr;
};

#endif // IMPAudioServerMediaSubsession_hpp
