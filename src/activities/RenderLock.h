#pragma once

class Activity;  // forward declaration

// RAII helper to hold the render lock for the duration of a scope. A binary
// semaphore, not a mutex: ActivityManager.h, renderingSemaphore, has why.
class RenderLock {
  bool isLocked = false;

 public:
  explicit RenderLock();
  explicit RenderLock(Activity&);  // unused for now, but keep for compatibility
  RenderLock(const RenderLock&) = delete;
  RenderLock& operator=(const RenderLock&) = delete;
  ~RenderLock();
  void unlock();
  static bool peek();
};
