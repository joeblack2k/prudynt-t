#include "AudioReframer.hpp"
#include <algorithm>
#include <stdexcept>

AudioReframer::AudioReframer(unsigned int inputSampleRate,
                             unsigned int numChannels,
                             unsigned int maxInputSamplesPerFrame,
                             unsigned int outputSamplesPerFrame)
    : inputSampleRate(inputSampleRate),
      numChannels(numChannels),
      outputSamplesPerFrame(outputSamplesPerFrame), currentTimestamp(0),
      samplesAccumulatedPerChannel(0),
      buffer(4 * std::max(maxInputSamplesPerFrame, outputSamplesPerFrame) *
             numChannels * sizeof(uint16_t)) {
  if (numChannels == 0 || maxInputSamplesPerFrame == 0 ||
      outputSamplesPerFrame == 0) {
    throw std::invalid_argument(
        "Number of samples per frame must be greater than zero.");
  }
}

void AudioReframer::addFrame(const uint8_t *frameData,
                             unsigned int inputSamplesPerFrame,
                             int64_t timestamp) {
  if (frameData == nullptr) {
    throw std::invalid_argument("Frame data cannot be null.");
  }
  if (inputSamplesPerFrame == 0) {
    throw std::invalid_argument(
        "Input samples per frame must be greater than zero.");
  }

  size_t inputFrameSize =
      inputSamplesPerFrame * numChannels * sizeof(uint16_t);
  buffer.push(frameData, inputFrameSize);

  if (samplesAccumulatedPerChannel == 0) {
    currentTimestamp = timestamp;
  }

  samplesAccumulatedPerChannel += inputSamplesPerFrame;
}

void AudioReframer::getReframedFrame(uint8_t *frameData, int64_t &timestamp) {
  if (!hasMoreFrames()) {
    throw std::runtime_error(
        "Insufficient samples to generate a reframed output.");
  }

  if (frameData == nullptr) {
    throw std::invalid_argument("Output frame cannot be null.");
  }

  size_t outputFrameSize =
      outputSamplesPerFrame * numChannels * sizeof(uint16_t);
  buffer.fetch(frameData, outputFrameSize);
  samplesAccumulatedPerChannel -= outputSamplesPerFrame;

  timestamp = currentTimestamp;
  currentTimestamp +=
      (static_cast<int64_t>(outputSamplesPerFrame) * 1000000) / inputSampleRate;
}

bool AudioReframer::hasMoreFrames() const {
  return samplesAccumulatedPerChannel >= outputSamplesPerFrame;
}
