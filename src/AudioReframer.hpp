#ifndef AUDIO_REFRAMER_HPP
#define AUDIO_REFRAMER_HPP

#include "RingBuffer.hpp"
#include <cstddef>
#include <cstdint>

class AudioReframer {
public:
  AudioReframer(unsigned int inputSampleRate, unsigned int numChannels,
                unsigned int maxInputSamplesPerFrame,
                unsigned int outputSamplesPerFrame);

  void addFrame(const uint8_t *frameData, unsigned int inputSamplesPerFrame,
                int64_t timestamp);

  void getReframedFrame(uint8_t *frameData, int64_t &timestamp);

  bool hasMoreFrames() const;

private:
  unsigned int inputSampleRate;
  unsigned int numChannels;
  unsigned int outputSamplesPerFrame;
  int64_t currentTimestamp;
  size_t samplesAccumulatedPerChannel;

  RingBuffer buffer;
};

#endif // AUDIO_REFRAMER_HPP
