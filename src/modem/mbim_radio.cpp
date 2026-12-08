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

#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"

#include <algorithm>
#include <mutex>

namespace cuttlefish {

std::shared_ptr<MbimRadio> MbimRadio::Create(const std::string& device) {
  auto radio = std::shared_ptr<MbimRadio>(new MbimRadio);
  std::weak_ptr<MbimRadio> weak_radio = radio;
  auto backend = std::make_shared<MbimBackend>(
      device, [weak_radio](MbimBackend::Result result) {
        if (auto shared = weak_radio.lock()) {
          shared->HandleBackendResult(std::move(result));
        }
      });
  radio->AttachBackend(std::move(backend));
  return radio;
}

std::shared_ptr<MbimRadio> MbimRadio::FromTransportForTesting(
    std::unique_ptr<MbimBackend::Transport> transport,
    std::chrono::milliseconds timeout) {
  auto radio = std::shared_ptr<MbimRadio>(new MbimRadio);
  std::weak_ptr<MbimRadio> weak_radio = radio;
  auto backend = std::make_shared<MbimBackend>(
      std::move(transport),
      [weak_radio](MbimBackend::Result result) {
        if (auto shared = weak_radio.lock()) {
          shared->HandleBackendResult(std::move(result));
        }
      },
      timeout);
  radio->AttachBackend(std::move(backend));
  return radio;
}

MbimRadio::~MbimRadio() = default;

void MbimRadio::AttachBackend(std::shared_ptr<MbimBackend> backend) {
  std::lock_guard lock(mutex_);
  backend_ = std::move(backend);
}

std::shared_ptr<MbimBackend> MbimRadio::Backend() const {
  std::lock_guard lock(mutex_);
  return backend_;
}

std::optional<MbimBackend::RadioState> MbimRadio::State() const {
  std::lock_guard lock(mutex_);
  if (!state_.available) {
    return std::nullopt;
  }
  return state_.radio;
}

std::optional<MbimBackend::RegistrationState> MbimRadio::Registration() const {
  std::lock_guard lock(mutex_);
  if (!state_.available) {
    return std::nullopt;
  }
  return state_.registration;
}

std::optional<MbimBackend::PacketService> MbimRadio::PacketService() const {
  std::lock_guard lock(mutex_);
  if (!state_.available) {
    return std::nullopt;
  }
  return state_.packet_service;
}

std::optional<MbimBackend::SubscriberReadyStatus> MbimRadio::Subscriber()
    const {
  std::lock_guard lock(mutex_);
  return state_.subscriber;
}

MbimRadio::SimSnapshot MbimRadio::Sim() const {
  std::lock_guard lock(mutex_);
  return SimSnapshot{state_.available, state_.subscriber, state_.sim_epoch};
}

bool MbimRadio::Available() const {
  std::lock_guard lock(mutex_);
  return state_.available;
}

uint64_t MbimRadio::Revision() const {
  std::lock_guard lock(mutex_);
  return state_.revision;
}

std::string MbimRadio::Error() const {
  std::lock_guard lock(mutex_);
  return state_.error;
}

uint64_t MbimRadio::AddListener(Listener listener) {
  std::vector<Listener> notify;
  MbimBackend::Result snapshot;
  bool notify_snapshot = false;
  {
    std::lock_guard lock(mutex_);
    const uint64_t id = next_listener_id_++;
    listeners_.push_back(ListenerEntry{id, std::move(listener)});
    if (state_.available || !state_.error.empty()) {
      snapshot.error = state_.available ? MbimBackend::Error::kNone
                                        : MbimBackend::Error::kUnavailable;
      snapshot.state = state_.radio;
      snapshot.message = state_.available ? std::string{} : state_.error;
      snapshot.revision = state_.revision;
      notify_snapshot = true;
      notify = {listeners_.back().listener};
    }
  }
  if (notify_snapshot) {
    notify.front()(snapshot);
  }
  return next_listener_id_ - 1;
}

void MbimRadio::RemoveListener(uint64_t id) {
  std::lock_guard lock(mutex_);
  std::erase_if(listeners_,
                [id](const ListenerEntry& entry) { return entry.id == id; });
}

void MbimRadio::Observe(const MbimBackend::Result& result) {
  std::vector<Listener> notify;
  {
    std::lock_guard lock(mutex_);
    const bool sim = result.kind == MbimBackend::Kind::kSubscriber ||
                     result.kind == MbimBackend::Kind::kHomeProvider;
    if (sim && state_.lost) {
      // Asked for before the loss: the SIM is read again once the radio is
      // back.
      return;
    }
    Apply(result, notify);
  }
  for (const auto& listener : notify) {
    listener(result);
  }
}

void MbimRadio::HandleBackendResult(MbimBackend::Result result) {
  std::vector<Listener> notify;
  {
    std::lock_guard lock(mutex_);
    Apply(result, notify);
  }
  for (const auto& listener : notify) {
    listener(result);
  }
}

void MbimRadio::Apply(const MbimBackend::Result& result,
                      std::vector<Listener>& notify) {
  if (last_event_ && last_event_->error == result.error &&
      last_event_->message == result.message &&
      last_event_->revision == result.revision &&
      last_event_->kind == result.kind) {
    return;
  }

  // A result older than the state we already observed for its channel carries
  // no information.
  uint64_t* channel_revision = &state_.radio_revision;
  switch (result.kind) {
    case MbimBackend::Kind::kRadio:
      channel_revision = &state_.radio_revision;
      break;
    case MbimBackend::Kind::kRegistration:
      channel_revision = &state_.registration_revision;
      break;
    case MbimBackend::Kind::kPacketService:
      channel_revision = &state_.packet_service_revision;
      break;
    case MbimBackend::Kind::kConnect:
      channel_revision = &state_.connect_revision;
      break;
    case MbimBackend::Kind::kIpConfiguration:
      channel_revision = &state_.ip_configuration_revision;
      break;
    case MbimBackend::Kind::kSms:
      channel_revision = &state_.sms_revision;
      break;
    case MbimBackend::Kind::kVoice:
      channel_revision = &state_.voice_revision;
      break;
    case MbimBackend::Kind::kSubscriber:
      channel_revision = &state_.subscriber_revision;
      break;
    case MbimBackend::Kind::kHomeProvider:
      channel_revision = &state_.home_provider_revision;
      break;
    case MbimBackend::Kind::kPin:
      // PIN state is owned by the SIM service: nothing for the radio to track.
      return;
  }
  // A result older than the state we already observed for its channel carries
  // no information.
  if (result.revision < *channel_revision) {
    last_event_ = result;
    return;
  }
  *channel_revision = result.revision;
  state_.revision =
      std::max({state_.radio_revision, state_.registration_revision,
                state_.packet_service_revision, state_.connect_revision,
                state_.ip_configuration_revision});

  // Store the payload when there is one, regardless of the error class.
  switch (result.kind) {
    case MbimBackend::Kind::kRadio:
      if (result.state) {
        state_.radio = *result.state;
      }
      break;
    case MbimBackend::Kind::kRegistration:
      if (result.registration) {
        state_.registration = *result.registration;
      }
      break;
    case MbimBackend::Kind::kPacketService:
      if (result.packet_service) {
        state_.packet_service = *result.packet_service;
      }
      break;
    case MbimBackend::Kind::kConnect:
      // Session state is owned by the data service, not the radio. The radio
      // stays available; Android decides for itself what to do with it.
      break;
    case MbimBackend::Kind::kIpConfiguration:
    case MbimBackend::Kind::kSms:
    case MbimBackend::Kind::kVoice:
    case MbimBackend::Kind::kPin:
    case MbimBackend::Kind::kHomeProvider:
      // Owned by the data, SMS, call and SIM services (PIN, HOME_PROVIDER).
      break;
    case MbimBackend::Kind::kSubscriber:
      if (result.subscriber) {
        const auto& previous = state_.subscriber;
        const bool same_sim =
            previous &&
            previous->subscriber_id == result.subscriber->subscriber_id &&
            previous->sim_iccid == result.subscriber->sim_iccid;
        if (previous && !same_sim) {
          ++state_.sim_epoch;
        }
        state_.subscriber = *result.subscriber;
      }
      break;
  }

  // SIM queries say nothing about the health of the radio connection: a failed
  // or stale result must neither flip availability nor clear the cache.
  if (result.kind == MbimBackend::Kind::kSubscriber ||
      result.kind == MbimBackend::Kind::kHomeProvider) {
    last_event_ = result;
    notify.reserve(listeners_.size());
    for (const auto& entry : listeners_) {
      notify.push_back(entry.listener);
    }
    return;
  }

  switch (result.error) {
    case MbimBackend::Error::kNone:
      state_.available = true;
      state_.lost = false;
      state_.error.clear();
      break;
    case MbimBackend::Error::kStale:
      // A stale result still reports the newest state known to the backend,
      // which proves the connection is alive when a payload is attached.
      state_.available = state_.radio.has_value();
      if (state_.available) {
        state_.lost = false;
        state_.error.clear();
      }
      break;
    case MbimBackend::Error::kRejected:
      // The modem answered: the connection is healthy, only the request
      // failed. Availability is unchanged.
      break;
    case MbimBackend::Error::kCancelled:
    case MbimBackend::Error::kFailed:
    case MbimBackend::Error::kUnavailable:
    case MbimBackend::Error::kTimeout:
      // Connect/IP configuration failures do not tear down the whole radio;
      // the session is allowed to fail without affecting voice or registration.
      if (result.kind == MbimBackend::Kind::kRadio ||
          result.kind == MbimBackend::Kind::kRegistration ||
          result.kind == MbimBackend::Kind::kPacketService) {
        state_.available = false;
        state_.lost = true;
        state_.error = result.message;
        state_.subscriber.reset();
        ++state_.sim_epoch;
      }
      break;
  }

  last_event_ = result;

  notify.reserve(listeners_.size());
  for (const auto& entry : listeners_) {
    notify.push_back(entry.listener);
  }
}

}  // namespace cuttlefish
