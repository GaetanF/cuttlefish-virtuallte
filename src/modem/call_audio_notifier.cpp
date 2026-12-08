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

#include "cuttlefish/host/commands/modem_simulator/call_audio_notifier.h"

#include <fcntl.h>

#include <algorithm>
#include <utility>

#include "absl/log/log.h"

namespace cuttlefish {

CallAudioNotifier::CallAudioNotifier(SharedFD fd,
                                     std::chrono::milliseconds heartbeat)
    : fd_(std::move(fd)), heartbeat_(heartbeat) {
  if (fd_->Fcntl(F_SETFL, fd_->Fcntl(F_GETFL, 0) | O_NONBLOCK) < 0) {
    LOG(ERROR) << "Failed to make the call audio state socket non-blocking: "
               << fd_->StrError();
  }
  // No call is known yet: say so at once, so that a frontend that saw a
  // previous modem_simulator with a call releases its audio now.
  looper_.Post([this] { Heartbeat(); });
}

CallAudioNotifier::~CallAudioNotifier() {
  looper_.Stop();
  // Release the call audio now rather than after the frontend's timeout.
  const auto message = modem_call_audio::Encode(false);
  (void)fd_->Write(message.data(), message.size());
}

bool CallAudioNotifier::AudioRequired(
    const std::vector<MbimBackend::VoiceCall>& calls) {
  return std::any_of(calls.begin(), calls.end(), [](const auto& call) {
    return call.state == MbimBackend::CallStateActive ||
           (call.early_media && call.state != MbimBackend::CallStateReleased);
  });
}

void CallAudioNotifier::OnCalls(
    const std::vector<MbimBackend::VoiceCall>& calls) {
  Set(AudioRequired(calls));
}

bool CallAudioNotifier::OnMbimEvent(const MbimBackend::Result& result) {
  if (result.kind == MbimBackend::Kind::kRadio) {
    const bool lost = result.error != MbimBackend::Error::kNone &&
                      result.error != MbimBackend::Error::kStale &&
                      result.error != MbimBackend::Error::kRejected;
    if (lost || (result.state && !result.state->IsOn())) {
      Set(false);
    }
    return false;
  }
  if (result.kind != MbimBackend::Kind::kVoice || !result.voice ||
      result.voice->op != MbimBackend::VoiceOp::kCallStateIndication) {
    return false;
  }
  if (result.error != MbimBackend::Error::kNone) {
    return true;  // malformed CALL_LIST: keep the state until re-listed
  }
  OnCalls(result.voice->calls);
  return false;
}

void CallAudioNotifier::Set(bool audio_required) {
  {
    std::lock_guard lock(mutex_);
    if (audio_required_ == audio_required) {
      return;
    }
    audio_required_ = audio_required;
  }
  LOG(INFO) << "Modem call audio " << (audio_required ? "required" : "idle");
  looper_.Post([this] { Send(); });
}

void CallAudioNotifier::Send() {
  bool audio_required = false;
  {
    std::lock_guard lock(mutex_);
    audio_required = audio_required_;
  }
  const auto message = modem_call_audio::Encode(audio_required);
  if (!fd_->Write(message.data(), message.size()).has_value()) {
    // EAGAIN: the frontend is not reading. Anything else: it is gone. Either
    // way the next heartbeat tries again.
    if (!send_failure_logged_) {
      LOG(WARNING) << "Failed to send the call audio state: "
                   << fd_->StrError();
      send_failure_logged_ = true;
    }
    return;
  }
  send_failure_logged_ = false;
}

void CallAudioNotifier::Heartbeat() {
  Send();
  looper_.Post([this] { Heartbeat(); }, heartbeat_);
}

}  // namespace cuttlefish
