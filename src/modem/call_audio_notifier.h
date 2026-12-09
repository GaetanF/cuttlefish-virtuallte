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
#include <mutex>
#include <string>
#include <vector>

#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/thread_looper.h"
#include "cuttlefish/host/libs/modem_call_audio/call_audio_state.h"

namespace cuttlefish {

// Tells the WebRTC frontend whether the external modem has a call that needs
// audio (cuttlefish/host/libs/modem_call_audio/call_audio_state.h). Fed with
// the MBIM radio's events: call lists from the modem's voice service, and
// radio events, since no call survives the radio. Never blocks: a message the
// frontend does not read in time is dropped and resent with the next
// heartbeat.
class CallAudioNotifier {
 public:
  // Sends on |fd|, a connected SOCK_SEQPACKET socket.
  CallAudioNotifier(SharedFD fd, std::chrono::milliseconds heartbeat =
                                     modem_call_audio::kHeartbeat);

  static constexpr std::chrono::milliseconds kBackoffStart{100};
  static constexpr std::chrono::milliseconds kBackoffCap =
      modem_call_audio::kHeartbeat;

  // Connects to the frontend's listening SOCK_SEQPACKET socket at
  // |socket_path| (docs/call-audio-state.md). While there is no connection,
  // it tries again after |backoff_start|, doubling the delay up to
  // |backoff_cap|. On every connection it sends the current state at once.
  // When a send fails other than for a full socket, it drops the connection
  // and connects again, at once if the connection had delivered a message.
  struct SocketPath {
    std::string path;
  };
  // Creates the socket of each connection attempt: a new non-blocking
  // AF_UNIX SOCK_SEQPACKET descriptor, or -1 with errno set. Tests replace
  // it; by default it calls socket().
  using SocketFactory = std::function<int()>;
  CallAudioNotifier(
      SocketPath socket_path,
      std::chrono::milliseconds heartbeat = modem_call_audio::kHeartbeat,
      std::chrono::milliseconds backoff_start = kBackoffStart,
      std::chrono::milliseconds backoff_cap = kBackoffCap,
      SocketFactory socket_factory = nullptr);
  ~CallAudioNotifier();

  CallAudioNotifier(const CallAudioNotifier&) = delete;
  CallAudioNotifier& operator=(const CallAudioNotifier&) = delete;

  // MbimRadio listener; may be called from any thread. Returns true when a
  // call list could not be decoded: the caller must then list the calls
  // (VoiceOp::kList) and pass them to OnCalls, as the state is unknown.
  bool OnMbimEvent(const MbimBackend::Result& result);
  // The modem's complete call list; may be called from any thread.
  void OnCalls(const std::vector<MbimBackend::VoiceCall>& calls);

  // Whether |calls|, the modem's complete list, need audio.
  static bool AudioRequired(const std::vector<MbimBackend::VoiceCall>& calls);

 private:
  void Set(bool audio_required);
  void Send();
  void Heartbeat();
  // Socket path mode only, on the looper.
  void Connect();
  void ConnectFailed(const char* call, int error);
  // Reads what the frontend sent on the connection (its hello): false, and
  // disconnected, when it speaks another version of the protocol.
  bool CheckFrontendVersion();
  void Disconnect(const std::string& reason);
  // Stands for a failure that reported no errno.
  static constexpr int kUnknownError = -1;
  // Whether a connect() error means only that nobody listens yet.
  static bool ListenerAbsent(int error);

  // In socket path mode, the current connection: closed while there is none.
  SharedFD fd_;
  const std::chrono::milliseconds heartbeat_;
  const std::string socket_path_;  // empty: fd_ was given
  const std::chrono::milliseconds backoff_start_{};
  const std::chrono::milliseconds backoff_cap_{};
  const SocketFactory socket_factory_;  // socket path mode only
  std::chrono::milliseconds backoff_{};  // looper only
  // Whether the current connection delivered a message. Looper only.
  bool delivered_ = false;
  // The errno of the last failed connection attempt, 0 after a connection.
  // Looper only.
  int connect_error_ = 0;
  // A frontend's version this modem refused (logged once per version), 0.
  uint32_t refused_version_ = 0;  // looper only
  std::mutex mutex_;
  bool audio_required_ = false;       // guarded by mutex_
  bool send_failure_logged_ = false;  // looper only
  // Last: stopped first, so no callback runs on a destroyed notifier.
  ThreadLooper looper_;
};

}  // namespace cuttlefish
