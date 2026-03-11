#ifndef MsgChannel_hpp
#define MsgChannel_hpp

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <iterator>
#include <mutex>
#include <thread>

/* Implementation of the MsgChannel API, except that it keeps
 * the most recent bsize elements in the queue.
 */
template <class T> class MsgChannel {
public:
  MsgChannel(unsigned int bsize) : buffer_size{bsize} {
  }

  bool write(T msg) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    msg_buffer.push_front(std::move(msg));
    if (msg_buffer.size() > buffer_size) {
      msg_buffer.pop_back();
      // Still notify readers: newest data was enqueued and oldest dropped.
      write_cv.notify_all();
      return false;
    }
    write_cv.notify_all();
    return true;
  }

  bool write_wait(T msg, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    if (buffer_size == 0) {
      msg_buffer.push_front(std::move(msg));
      write_cv.notify_all();
      return true;
    }

    if (!space_cv.wait_for(lck, timeout,
                           [&] { return msg_buffer.size() < buffer_size; })) {
      return false;
    }

    msg_buffer.push_front(std::move(msg));
    write_cv.notify_all();
    return true;
  }

  // Try to wait briefly for queue space. If still full, drop the oldest entry
  // and enqueue the newest message to keep latency bounded.
  // Returns false when an oldest entry had to be dropped.
  bool write_wait_drop_oldest(T msg, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    if (buffer_size == 0) {
      msg_buffer.push_front(std::move(msg));
      write_cv.notify_all();
      return true;
    }

    if (!space_cv.wait_for(lck, timeout,
                           [&] { return msg_buffer.size() < buffer_size; })) {
      if (!msg_buffer.empty()) {
        msg_buffer.pop_back();
      }
      msg_buffer.push_front(std::move(msg));
      write_cv.notify_all();
      return false;
    }

    msg_buffer.push_front(std::move(msg));
    write_cv.notify_all();
    return true;
  }

  template <typename InputIt>
  bool write_batch_wait_all(InputIt begin, InputIt end,
                            std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    const size_t count = static_cast<size_t>(std::distance(begin, end));

    if (buffer_size == 0) {
      for (auto it = begin; it != end; ++it) {
        msg_buffer.push_front(std::move(*it));
      }
      write_cv.notify_all();
      return true;
    }

    if (count > buffer_size) {
      return false;
    }

    if (!space_cv.wait_for(lck, timeout, [&] {
          return msg_buffer.size() + count <= buffer_size;
        })) {
      return false;
    }

    for (auto it = begin; it != end; ++it) {
      msg_buffer.push_front(std::move(*it));
    }
    write_cv.notify_all();
    return true;
  }

  bool read(T *out) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    if (can_read()) {
      *out = msg_buffer.back();
      msg_buffer.pop_back();
      space_cv.notify_one();
      return true;
    }
    return false;
  }

  T wait_read() {
    std::unique_lock<std::mutex> lck(cv_mtx);
    while (!can_read()) {
      write_cv.wait(lck);
    };
    T val = msg_buffer.back();
    msg_buffer.pop_back();
    space_cv.notify_one();
    return val;
  }

  bool wait_read_for(T *out, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lck(cv_mtx);
    if (!write_cv.wait_for(lck, timeout, [&] { return can_read(); })) {
      return false;
    }

    *out = msg_buffer.back();
    msg_buffer.pop_back();
    space_cv.notify_one();
    return true;
  }

  size_t clear() {
    std::unique_lock<std::mutex> lck(cv_mtx);
    const size_t dropped = msg_buffer.size();
    msg_buffer.clear();
    space_cv.notify_all();
    return dropped;
  }

  size_t size() {
    std::unique_lock<std::mutex> lck(cv_mtx);
    return msg_buffer.size();
  }

  size_t capacity() const {
    return buffer_size;
  }

private:
  bool can_read() {
    return !msg_buffer.empty();
  }

  std::deque<T> msg_buffer;
  std::mutex cv_mtx;
  std::condition_variable write_cv;
  std::condition_variable space_cv;
  unsigned int buffer_size;
};

#endif
