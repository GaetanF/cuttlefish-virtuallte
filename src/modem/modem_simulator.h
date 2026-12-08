//
// Copyright (C) 2020 The Android Open Source Project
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

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/modem_service.h"
#include "cuttlefish/host/commands/modem_simulator/nvram_config.h"
#include "cuttlefish/host/commands/modem_simulator/thread_looper.h"
#include "cuttlefish/host/commands/modem_simulator/virtual_modem_simulator.h"

namespace cuttlefish {

class SimService;
class MiscService;
class NetworkService;
class SmsService;
class DataService;

class ModemSimulator : public VirtualModemSimulator {
 public:
  ModemSimulator(int32_t modem_id,
                 std::shared_ptr<MbimRadio> mbim_radio = nullptr);
  ~ModemSimulator();

  ModemSimulator(const ModemSimulator&) = delete;
  ModemSimulator& operator=(const ModemSimulator&) = delete;

  void Initialize(std::unique_ptr<ChannelMonitor>&& channel_monitor);

  void DispatchCommand(const Client& client, std::string& command) override;

  void OnFirstClientConnected() override;
  void SaveModemState();
  bool IsWaitingSmsPdu() override;
  bool IsRadioOn() const;
  void SetRemoteClient(cuttlefish::SharedFD client, bool is_accepted) {
    channel_monitor_->SetRemoteClient(client, is_accepted);
  }

  void SetTimeZone(std::string timezone);
  bool SetPhoneNumber(std::string_view number);
  SimService* sim_service_for_testing() const { return sim_service_; }
  DataService* data_service_for_testing() const { return data_service_; }
  ThreadLooper* thread_looper_for_testing() const {
    return thread_looper_.get();
  }

 private:
  int32_t modem_id_;
  std::unique_ptr<ChannelMonitor> channel_monitor_;
  std::unique_ptr<ThreadLooper> thread_looper_;

  SmsService* sms_service_{nullptr};
  SimService* sim_service_{nullptr};
  MiscService* misc_service_{nullptr};
  NetworkService* network_service_{nullptr};
  DataService* data_service_{nullptr};

  std::map<ModemServiceType, std::unique_ptr<ModemService>> modem_services_;
  std::shared_ptr<MbimRadio> mbim_radio_;

  static void LoadNvramConfig();

  void RegisterModemService();
};

}  // namespace cuttlefish
