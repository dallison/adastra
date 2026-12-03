// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#pragma once

#include "co/coroutine.h"
#include "toolbelt/triggerfd.h"

namespace adastra {

// A mutex for coroutines on the same scheduler.  A coroutine that can't take
// the lock waits on a trigger fd so other coroutines keep running.
class CoroutineMutex {
public:
  // Takes the lock, waiting for it if a coroutine is given.  Without a
  // coroutine there is no way to wait, so returns false if the lock is held.
  bool Lock(const co::Coroutine *c) {
    while (locked_) {
      if (c == nullptr || c->IsAborted()) {
        return false;
      }
      if (!trigger_.GetPollFd().Valid() && !trigger_.Open().ok()) {
        c->Millisleep(1);
        continue;
      }
      c->Wait(trigger_.GetPollFd().Fd());
    }
    locked_ = true;
    // Waiters that didn't get the lock wait for the next Unlock.
    if (trigger_.GetPollFd().Valid()) {
      trigger_.Clear();
    }
    return true;
  }

  void Unlock() {
    locked_ = false;
    if (trigger_.GetPollFd().Valid()) {
      trigger_.Trigger();
    }
  }

private:
  bool locked_ = false;
  // Only opened once a coroutine has had to wait.
  toolbelt::TriggerFd trigger_;
};

// Holds a CoroutineMutex for a scope.  Owns() is false if the lock couldn't be
// taken (see CoroutineMutex::Lock).
class CoroutineLock {
public:
  CoroutineLock(CoroutineMutex &mutex, const co::Coroutine *c)
      : mutex_(mutex), owns_(mutex.Lock(c)) {}
  ~CoroutineLock() {
    if (owns_) {
      mutex_.Unlock();
    }
  }
  CoroutineLock(const CoroutineLock &) = delete;
  CoroutineLock &operator=(const CoroutineLock &) = delete;

  bool Owns() const { return owns_; }

private:
  CoroutineMutex &mutex_;
  bool owns_;
};

} // namespace adastra
