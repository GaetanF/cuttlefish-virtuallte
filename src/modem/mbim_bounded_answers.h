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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_task_queue.h"
#include "cuttlefish/host/commands/modem_simulator/thread_looper.h"

namespace cuttlefish {

// Answers AT commands that wait for the modem exactly once, within the time
// the ranchu HAL waits. The HAL gives every command 3 s from its write
// (hals/radio/AtChannel.cpp:280-286); with no answer of a type its filter
// accepts by then, it resets the channel. A command is answered with the
// outcome of its MBIM request when that comes first, otherwise with its
// fallback kDeadline after the command arrived. The fallback must be an
// answer the HAL filter of that command accepts. The MBIM request is never
// cancelled: a later outcome still updates the service's state, but its
// answer is dropped.
class MbimBoundedAnswers {
 public:
  // Measured from the handler entry, which follows the HAL's write: the rest
  // of the 3 s covers looper latency and transit.
  static constexpr std::chrono::milliseconds kDeadline{2000};
  using Id = uint64_t;

  MbimBoundedAnswers(ChannelMonitor* channel_monitor, ThreadLooper* looper)
      : channel_monitor_(channel_monitor), tasks_(looper) {}
  ~MbimBoundedAnswers() { Close(); }

  MbimBoundedAnswers(const MbimBoundedAnswers&) = delete;
  MbimBoundedAnswers& operator=(const MbimBoundedAnswers&) = delete;

  // Any thread. Registers a command received at |received| (taken at the
  // handler entry). At kDeadline after it, if still unanswered, the client
  // gets |fallback| and |at_deadline| runs on the looper.
  Id Start(ClientId client, std::chrono::steady_clock::time_point received,
           std::vector<std::string> fallback,
           std::function<void()> at_deadline = nullptr) {
    Id id;
    {
      std::lock_guard lock(mutex_);
      id = next_id_++;
      pending_.emplace(
          id, Entry{client, std::move(fallback), std::move(at_deadline)});
    }
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - received);
    tasks_.Post([this, id] { Expire(id); },
                std::max(std::chrono::milliseconds(0), kDeadline - waited));
    return id;
  }

  // Any thread. Sends |answer| if |id| is still unanswered; false if the
  // deadline answered it already.
  bool Finish(Id id, std::vector<std::string> answer) {
    auto node = Take(id);
    if (node.empty()) {
      return false;  // answered at the deadline
    }
    channel_monitor_->SendCommandResponse(node.mapped().client, answer);
    return true;
  }

  // Any thread. Whether |id| still waits for its answer.
  bool Pending(Id id) const {
    std::lock_guard lock(mutex_);
    return pending_.count(id) > 0;
  }

  // Waits for a running expiry, then prevents any further one. Called by the
  // owning service before the state an |at_deadline| touches goes away.
  void Close() { tasks_.Close(); }

 private:
  struct Entry {
    ClientId client;
    std::vector<std::string> fallback;
    std::function<void()> at_deadline;
  };

  // Removes |id|; the answer is sent without the lock held.
  std::map<Id, Entry>::node_type Take(Id id) {
    std::lock_guard lock(mutex_);
    auto it = pending_.find(id);
    if (it == pending_.end()) {
      return {};
    }
    return pending_.extract(it);
  }

  void Expire(Id id) {
    auto node = Take(id);
    if (node.empty()) {
      return;  // answered by its MBIM request
    }
    auto& expired = node.mapped();
    channel_monitor_->SendCommandResponse(expired.client, expired.fallback);
    if (expired.at_deadline) {
      expired.at_deadline();
    }
  }

  ChannelMonitor* channel_monitor_;
  MbimTaskQueue tasks_;
  mutable std::mutex mutex_;
  Id next_id_ = 1;
  std::map<Id, Entry> pending_;
};

}  // namespace cuttlefish
