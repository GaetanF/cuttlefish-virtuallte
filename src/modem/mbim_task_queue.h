//
// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

#include "cuttlefish/host/commands/modem_simulator/thread_looper.h"

namespace cuttlefish {

// Marshals MBIM callbacks (backend thread, MbimRadio listeners) onto a
// service's looper. Copies share their state: capture a copy, never the
// service's `this`, in anything the backend may call after the service is
// gone. MbimRadio may still invoke a listener after RemoveListener returned.
class MbimTaskQueue {
 public:
  explicit MbimTaskQueue(ThreadLooper* looper)
      : state_(std::make_shared<State>()), looper_(looper) {}

  // Runs |task| on the looper unless Close() was called first. Safe from any
  // thread, including from a task of this queue.
  void Post(
      std::function<void()> task,
      std::chrono::milliseconds delay = std::chrono::milliseconds(0)) const {
    auto state = state_;
    std::lock_guard lock(state->mutex);
    if (!state->alive || looper_ == nullptr) {
      return;
    }
    auto guarded = [state, task = std::move(task)] {
      std::lock_guard lock(state->mutex);
      if (state->alive) {
        task();
      }
    };
    if (delay.count() > 0) {
      looper_->Post(std::move(guarded), delay);
    } else {
      looper_->Post(std::move(guarded));
    }
  }

  // Waits for a running task, then prevents any further one from running.
  void Close() {
    std::lock_guard lock(state_->mutex);
    state_->alive = false;
  }

 private:
  // Recursive: a task runs with the lock held and may post another task.
  struct State {
    std::recursive_mutex mutex;
    bool alive = true;
  };
  std::shared_ptr<State> state_;
  ThreadLooper* looper_;
};

}  // namespace cuttlefish
