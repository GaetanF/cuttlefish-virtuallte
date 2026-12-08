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

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_bounded_answers.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_task_queue.h"
#include "cuttlefish/host/commands/modem_simulator/modem_service.h"
#include "cuttlefish/host/commands/modem_simulator/pdu_parser.h"
#include "cuttlefish/host/commands/modem_simulator/sim_service.h"

namespace cuttlefish {

class SmsService : public ModemService , public std::enable_shared_from_this<SmsService> {
 public:
  SmsService(int32_t service_id, ChannelMonitor* channel_monitor,
             ThreadLooper* thread_looper);
  ~SmsService();

  SmsService(const SmsService &) = delete;
  SmsService &operator=(const SmsService &) = delete;

  void SetupDependency(SimService* sim);

  // When set, SMS go through the modem's MBIM SMS service: SMS_SEND for
  // AT+CMGS, SMS_CONFIGURATION for AT+CSCA, and incoming messages are pushed
  // to Android from SMS_READ / MESSAGE_STORE_STATUS indications, then
  // deleted from the modem store once Android acknowledged them (AT+CNMA).
  void SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio);

  // A send completes only once the network answered at the relay layer
  // (e.g. RP-ACK/RP-ERROR, or a 40 s TR1M timer).
  static constexpr std::chrono::seconds kMbimSendTimeout{60};
  // Android acknowledges each +CMT/+CDS; without an answer the next message
  // is delivered and the unacknowledged one stays in the modem store.
  static constexpr std::chrono::seconds kMbimAckTimeout{30};

  void HandleSendSMS(const Client& client, std::string& command);
  void HandleSendSMSPDU(const Client& client, std::string& command);
  void HandleSMSAcknowledge(const Client& client, std::string& command);
  void HandleWriteSMSToSim(const Client& client, std::string& command);
  void HandleDeleteSmsOnSim(const Client& client, std::string& command);
  void HandleBroadcastConfig(const Client& client, std::string& command);
  void HandleGetSmscAddress(const Client& client);
  void HandleSetSmscAddress(const Client& client, std::string& command);
  void HandleWriteSMSPduToSim(const Client& client, std::string& command);
  void HandleReceiveRemoteSMS(const Client& client, std::string& command);

  bool IsWaitingSmsPdu() { return is_waiting_sms_pdu_; }
  bool IsWaitingSmsToSim() { return is_waiting_sms_to_sim_; }

 private:
  void InitializeServiceState();
  std::vector<CommandHandler> InitializeCommandHandlers();

  void HandleReceiveSMS(PDUParser sms_pdu);
  void HandleSMSStatuReport(PDUParser sms_pdu, int message_reference);
  void SendSmsToRemote(std::string remote_port, PDUParser& sms_pdu);

  SimService* sim_service_;

  // ---- MBIM ----
  // Runs |task| on the looper, unless the service is gone. Callbacks that
  // the backend may run after destruction capture a copy of mbim_tasks_
  // instead of calling this.
  void QueueMbimTask(
      std::function<void()> task,
      std::chrono::milliseconds delay = std::chrono::milliseconds(0)) {
    mbim_tasks_.Post(std::move(task), delay);
  }
  void HandleMbimSendSMSPDU(const Client& client, const std::string& pdu);
  void HandleMbimSetSmscAddress(const Client& client,
                                std::chrono::steady_clock::time_point received,
                                const std::string& sca, int tosca);
  void HandleMbimGetSmscAddress(const Client& client);
  // Looper only. The answer to AT+CSCA? from what is known, without waiting.
  std::vector<std::string> MbimSmscAnswer() const;
  // Looper only. Reads the modem's SMSC into mbim_sc_address_; at most one
  // query in flight.
  void QueryMbimSmsc();
  void OnMbimSmscQuery(const MbimBackend::Result& result);
  void HandleMbimAcknowledge(int reply);
  // The following run on the looper only.
  void HandleMbimEvent(const MbimBackend::Result& result);
  void InitializeMbimSms();
  void ReadMbimStore(uint32_t flag, uint32_t index);
  void EnqueueMbimMessages(const std::vector<MbimBackend::SmsRecord>& records);
  void DeliverNextMbimMessage();
  void FinishMbimDelivery(uint64_t delivery, bool acknowledged);
  static std::string MbimStatusToCmsError(const MbimBackend::Result& result);

  std::shared_ptr<MbimRadio> mbim_radio_;
  MbimTaskQueue mbim_tasks_{thread_looper_};
  // AT+CSCA= waits for the modem at most MbimBoundedAnswers::kDeadline.
  MbimBoundedAnswers mbim_answers_{channel_monitor_, thread_looper_};
  uint64_t mbim_listener_id_ = 0;
  bool mbim_initialized_ = false;
  // Looper only. The SMSC the modem last reported or accepted, empty if it
  // has none; unset until known.
  std::optional<std::string> mbim_sc_address_;
  bool mbim_smsc_query_in_flight_ = false;
  // Incoming messages waiting to be pushed to Android, in arrival order.
  std::deque<MbimBackend::SmsRecord> mbim_incoming_;
  // Modem store indexes queued or delivered and not yet deleted. A message
  // can be reported by both an indication and a later read.
  std::set<uint32_t> mbim_known_indexes_;
  // The message delivered to Android and waiting for AT+CNMA.
  std::optional<uint32_t> mbim_awaiting_ack_;
  uint64_t mbim_delivery_ = 0;  // identifies the delivery an ack timer is for

  struct SmsMessage {
    enum SmsStatus { kUnread = 0, kRead = 1, kUnsent = 2, kSent = 3 };

    std::string message;
    SmsStatus status;
  };

  struct BroadcastConfig {
    int mode;
    std::string mids;
    std::string dcss;
  };

  struct SmsServiceCenterAddress {
    std::string sca;
    int tosca;
  };

  bool is_waiting_sms_pdu_;
  bool is_waiting_sms_to_sim_;
  int message_id_;
  int message_reference_;
  SmsMessage::SmsStatus sms_status_on_sim_;

  BroadcastConfig broadcast_config_;
  SmsServiceCenterAddress sms_service_center_address_;

  std::map<int, SmsMessage> messages_on_sim_card_;
};

}  // namespace cuttlefish
