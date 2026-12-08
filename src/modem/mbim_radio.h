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
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

namespace cuttlefish {

class MbimRadio : public std::enable_shared_from_this<MbimRadio> {
 public:
  using Listener = std::function<void(const MbimBackend::Result&)>;

  ~MbimRadio();

  static std::shared_ptr<MbimRadio> Create(const std::string& device);
  static std::shared_ptr<MbimRadio> FromTransportForTesting(
      std::unique_ptr<MbimBackend::Transport> transport,
      std::chrono::milliseconds timeout = std::chrono::seconds(10));

  std::shared_ptr<MbimBackend> Backend() const;
  std::optional<MbimBackend::RadioState> State() const;
  std::optional<MbimBackend::RegistrationState> Registration() const;
  std::optional<MbimBackend::PacketService> PacketService() const;
  std::optional<MbimBackend::SubscriberReadyStatus> Subscriber() const;
  // Availability, SIM status and SIM epoch, read under one lock. The epoch
  // changes whenever the cached SIM identity (IMSI or ICCID) is replaced by
  // another one, and when the loss of the radio clears it: A -> B -> A ends
  // on another epoch than the first A even if nobody saw B.
  struct SimSnapshot {
    bool available = false;
    std::optional<MbimBackend::SubscriberReadyStatus> subscriber;
    uint64_t sim_epoch = 0;
  };
  SimSnapshot Sim() const;
  bool Available() const;
  uint64_t Revision() const;
  std::string Error() const;

  // Called for results of commands that this service issued. Results are
  // applied at most once and newer observations win. A SIM answer handled
  // while the radio is down after a loss was asked for before the loss: it is
  // dropped, so it cannot refill the SIM cache the loss cleared.
  void Observe(const MbimBackend::Result& result);

  uint64_t AddListener(Listener listener);
  void RemoveListener(uint64_t id);

 private:
  struct ListenerEntry {
    uint64_t id;
    Listener listener;
  };

  struct StateValue {
    std::optional<MbimBackend::RadioState> radio;
    std::optional<MbimBackend::RegistrationState> registration;
    std::optional<MbimBackend::PacketService> packet_service;
    std::optional<MbimBackend::SubscriberReadyStatus> subscriber;
    bool available = false;
    uint64_t revision = 0;
    uint64_t radio_revision = 0;
    uint64_t registration_revision = 0;
    uint64_t packet_service_revision = 0;
    uint64_t connect_revision = 0;
    uint64_t ip_configuration_revision = 0;
    uint64_t sms_revision = 0;
    uint64_t voice_revision = 0;
    uint64_t subscriber_revision = 0;
    uint64_t home_provider_revision = 0;
    uint64_t sim_epoch = 0;
    // Down since a loss (radio, registration or packet service failure).
    bool lost = false;
    std::string error;
  };

  MbimRadio() = default;
  void AttachBackend(std::shared_ptr<MbimBackend> backend);
  void HandleBackendResult(MbimBackend::Result result);
  void Apply(const MbimBackend::Result& result, std::vector<Listener>& notify);

  mutable std::mutex mutex_;
  std::shared_ptr<MbimBackend> backend_;
  StateValue state_;
  std::optional<MbimBackend::Result> last_event_;
  std::vector<ListenerEntry> listeners_;
  uint64_t next_listener_id_ = 1;
};

}  // namespace cuttlefish
