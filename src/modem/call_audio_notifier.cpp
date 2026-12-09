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
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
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

CallAudioNotifier::CallAudioNotifier(SocketPath socket_path,
                                     std::chrono::milliseconds heartbeat,
                                     std::chrono::milliseconds backoff_start,
                                     std::chrono::milliseconds backoff_cap,
                                     SocketFactory socket_factory)
    : heartbeat_(heartbeat),
      socket_path_(std::move(socket_path.path)),
      backoff_start_(backoff_start),
      backoff_cap_(std::max(backoff_start, backoff_cap)),
      socket_factory_(socket_factory ? std::move(socket_factory)
                                     : SocketFactory([] {
        // Non-blocking, so that a frontend with a full backlog cannot stall
        // the looper: the connection then fails with EAGAIN and is retried.
        return ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        0);
      })),
      backoff_(backoff_start) {
  // A frontend that does not listen yet is normal: it may start later.
  LOG(INFO) << "Sending the call audio state to " << socket_path_
            << " whenever the WebRTC frontend listens there";
  looper_.Post([this] { Connect(); });
  looper_.Post([this] { Heartbeat(); }, heartbeat_);
}

CallAudioNotifier::~CallAudioNotifier() {
  looper_.Stop();
  // Release the call audio now rather than after the frontend's timeout.
  const auto message = modem_call_audio::Encode(false);
  if (socket_path_.empty()) {
    (void)fd_->Write(message.data(), message.size());
  } else if (fd_->IsOpen()) {
    (void)fd_->Send(message.data(), message.size(),
                    MSG_NOSIGNAL | MSG_DONTWAIT);
  }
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
  if (!socket_path_.empty()) {
    if (!fd_->IsOpen()) {
      return;  // sent on the next connection
    }
    if (!CheckFrontendVersion()) {
      return;
    }
    const ssize_t sent = fd_->Send(message.data(), message.size(),
                                   MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == static_cast<ssize_t>(message.size())) {
      send_failure_logged_ = false;
      delivered_ = true;
      backoff_ = backoff_start_;
      return;
    }
    const int error = sent < 0 ? fd_->GetErrno() : EMSGSIZE;
    if (error == EAGAIN || error == EWOULDBLOCK) {
      // The frontend is not reading: dropped, the next heartbeat tries again.
      if (!send_failure_logged_) {
        LOG(WARNING) << "Failed to send the call audio state: "
                     << std::strerror(error);
        send_failure_logged_ = true;
      }
      return;
    }
    Disconnect(std::strerror(error));
    return;
  }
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

void CallAudioNotifier::Connect() {
  errno = 0;
  const int raw_fd = socket_factory_();
  if (raw_fd < 0) {
    // errno is read at once: nothing in between may change it. A factory
    // that sets no errno still gets its failure logged.
    ConnectFailed("socket()", errno != 0 ? errno : kUnknownError);
    return;
  }
  SharedFD fd = SharedFD::Dup(raw_fd);
  close(raw_fd);
  if (!fd->IsOpen()) {
    ConnectFailed("dup()", fd->GetErrno() != 0 ? fd->GetErrno()
                                               : kUnknownError);
    return;
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  // The path fits: CallAudioStateSocketError() checked it at startup.
  socket_path_.copy(address.sun_path, sizeof(address.sun_path) - 1);
  if (fd->Connect(reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) != 0) {
    ConnectFailed("connect()", fd->GetErrno());
    return;
  }
  fd_ = std::move(fd);
  delivered_ = false;
  send_failure_logged_ = false;
  connect_error_ = 0;
  LOG(INFO) << "Connected to the call audio state socket " << socket_path_;
  Send();  // the current state, at once
}

bool CallAudioNotifier::CheckFrontendVersion() {
  // The frontend sends one hello on each connection it accepts, and
  // nothing else; a frontend of the first V1 builds sends none. Reads never
  // block (the socket is non-blocking).
  for (;;) {
    uint8_t packet[modem_call_audio::kMessageSize + 1];
    // read(2), which the modem's sandbox allows (recv is not needed).
    const auto read = fd_->Read(packet, sizeof(packet));
    if (!read.has_value() || *read == 0) {
      return true;  // nothing (EAGAIN), or a loss the next send reports
    }
    const auto size = static_cast<ssize_t>(*read);
    const auto version =
        modem_call_audio::VersionOf(packet, static_cast<size_t>(size));
    if (!version || !modem_call_audio::IsHello(packet, static_cast<size_t>(size))) {
      LOG(ERROR) << "Ignoring a packet of " << size << " bytes from the "
                 << "call audio state socket " << socket_path_
                 << ": the frontend sends only its hello";
      continue;
    }
    if (*version == modem_call_audio::kVersion) {
      if (refused_version_ != 0) {
        LOG(INFO) << "The frontend at " << socket_path_ << " speaks call "
                  << "audio state version " << *version << " again";
        refused_version_ = 0;
      }
      continue;
    }
    if (refused_version_ != *version) {
      LOG(ERROR) << "Refusing the frontend at " << socket_path_
                 << ": it speaks call audio state protocol version "
                 << *version << ", this modem_simulator version "
                 << modem_call_audio::kVersion
                 << "; no call state is sent to it";
      refused_version_ = *version;
    }
    delivered_ = false;  // back off: the same frontend refuses again
    Disconnect("call audio state protocol version " +
               std::to_string(*version) + ", not " +
               std::to_string(modem_call_audio::kVersion));
    return false;
  }
}

bool CallAudioNotifier::ListenerAbsent(int error) {
  // No socket file yet, a file nobody listens on, or a full backlog.
  return error == ENOENT || error == ECONNREFUSED || error == EAGAIN ||
         error == EWOULDBLOCK;
}

void CallAudioNotifier::ConnectFailed(const char* call, int error) {
  if (error == 0) {
    error = kUnknownError;  // a failure is never taken for "no error"
  }
  // A frontend that does not listen yet is normal and is not logged on each
  // attempt. Any other error (permissions, sandbox, a socket of another type,
  // no descriptors left) is logged when it first appears and whenever it
  // changes; the frontend may still fix it, so it is retried all the same.
  if (error != connect_error_) {
    if (!ListenerAbsent(error)) {
      LOG(ERROR) << "Cannot connect to the call audio state socket "
                 << socket_path_ << ": " << call << " failed: "
                 << (error == kUnknownError ? std::string("unknown error")
                                            : std::strerror(error))
                 << "; retrying";
    } else if (!ListenerAbsent(connect_error_) && connect_error_ != 0) {
      LOG(INFO) << "The call audio state socket " << socket_path_
                << " has no listener now (" << std::strerror(error)
                << "); retrying";
    }
    connect_error_ = error;
  }
  looper_.Post([this] { Connect(); }, backoff_);
  backoff_ = std::min(backoff_ * 2, backoff_cap_);
}

void CallAudioNotifier::Disconnect(const std::string& reason) {
  LOG(WARNING) << "Disconnected from the call audio state socket "
               << socket_path_ << ": " << reason;
  fd_->Close();
  fd_ = SharedFD();
  // A frontend that restarted may already listen again: after a connection
  // that delivered a message, try at once. A connection that delivered
  // nothing backs off, so that a listener that drops every connection cannot
  // make this loop.
  auto delay = std::chrono::milliseconds(0);
  if (!delivered_) {
    delay = backoff_;
    backoff_ = std::min(backoff_ * 2, backoff_cap_);
  }
  looper_.Post([this] { Connect(); }, delay);
}

}  // namespace cuttlefish
