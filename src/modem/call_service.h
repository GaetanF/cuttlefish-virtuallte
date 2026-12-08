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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_bounded_answers.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_task_queue.h"
#include "cuttlefish/host/commands/modem_simulator/modem_service.h"
#include "cuttlefish/host/commands/modem_simulator/network_service.h"
#include "cuttlefish/host/commands/modem_simulator/sim_service.h"

namespace cuttlefish {

class CallService : public ModemService, public std::enable_shared_from_this<CallService>  {
 public:
  CallService(int32_t service_id, ChannelMonitor* channel_monitor,
              ThreadLooper* thread_looper);
  ~CallService();

  CallService(const CallService &) = delete;
  CallService &operator=(const CallService &) = delete;

  void SetupDependency(SimService* sim, NetworkService* net);

  // When set, calls are controlled by the modem's voice service (VirtualLTE
  // vendor extension, doc/virtuallte_voice_contract.md) and their state
  // comes only from the modem. Without that service every call operation
  // fails: nothing is simulated.
  void SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio);

  void HandleDial(const Client& client, const std::string& command);
  void HandleAcceptCall(const Client& client);
  void HandleRejectCall(const Client& client);
  void HandleCurrentCalls(const Client& client);
  void HandleHangup(const Client& client, const std::string& command);
  void HandleMute(const Client& client, const std::string& command);
  void HandleSendDtmf(const Client& client, const std::string& command);
  void HandleCancelUssd(const Client& client, const std::string& command);
  void HandleEmergencyMode(const Client& client, const std::string& command);
  void HandleRemoteCall(const Client& client, const std::string& command);
  int FindFreeCallIndex() const {
    for (int index = 1; true; index++) {
      if (active_calls_.find(index) == active_calls_.end()) {
        return index;
      }
    }
  }

 private:
  void InitializeServiceState();
  std::vector<CommandHandler> InitializeCommandHandlers();
  void SimulatePendingCallsAnswered();
  void CallStateUpdate();

  struct CallStatus {
    enum CallState {
      CALL_STATE_ACTIVE = 0,
      CALL_STATE_HELD,
      CALL_STATE_DIALING,
      CALL_STATE_ALERTING,
      CALL_STATE_INCOMING,
      CALL_STATE_WAITING,
      CALL_STATE_HANGUP
    };

    // ctors
    CallStatus()
      : call_state(CALL_STATE_ACTIVE),
        is_mobile_terminated(true),
        is_international(false),
        is_voice_mode(true),
        is_multi_party(false),
        can_present_number(true) {}

    CallStatus(const std::string_view number)
        : call_state(CALL_STATE_INCOMING),
          is_mobile_terminated(true),
          is_international(false),
          is_voice_mode(true),
          is_multi_party(false),
          number(number),
          can_present_number(true) {}

    bool isCallBackground() {
      return call_state == CALL_STATE_HELD;
    }

    bool isCallActive() {
      return call_state == CALL_STATE_ACTIVE;
    }

    bool isCallDialing() {
      return call_state == CALL_STATE_DIALING;
    }

    bool isCallIncoming() {
      return call_state == CALL_STATE_INCOMING;
    }

    bool isCallWaiting() {
      return call_state == CALL_STATE_WAITING;
    }

    bool isCallAlerting() {
      return call_state == CALL_STATE_ALERTING;
    }

    bool SetCallBackground() {
      if (call_state == CALL_STATE_ACTIVE) {
        call_state = CALL_STATE_HELD;
        return true;
      }

      return false;
    }

    bool SetCallActive() {
      if (call_state == CALL_STATE_INCOMING || call_state == CALL_STATE_WAITING ||
          call_state == CALL_STATE_DIALING || call_state == CALL_STATE_HELD) {
        call_state = CALL_STATE_ACTIVE;
        return true;
      }

      return false;
    }

    // date member public
    CallState call_state;
    bool is_mobile_terminated;
    bool is_international;
    bool is_voice_mode;
    bool is_multi_party;
    bool is_remote_call;
    std::optional<ClientId> remote_client;
    std::optional<int32_t> timeout_serial;
    // MBIM only: the modem's identifier for this call.
    std::optional<uint32_t> modem_call_id;
    std::string number;
    bool can_present_number;
  };
  using CallToken = std::pair<int, std::string>;

  // ---- MBIM ----
  void QueueMbimTask(std::function<void()> task) {
    mbim_tasks_.Post(std::move(task));
  }
  // Calls |then| on the looper with whether the modem offers |op|, once its
  // capabilities are known. Call control alone is also proven by a call
  // indication; DTMF and MUTE need the CIDs the modem listed.
  void WithVoiceCapability(MbimBackend::VoiceOp op,
                           std::function<void(bool)> then);
  // Asks the modem for its voice capabilities, unless they are known or
  // asked already. Runs on the looper.
  void QueryMbimVoiceCapabilities();
  static bool VoiceOpAllowed(const MbimBackend::VoiceResult& capabilities,
                             MbimBackend::VoiceOp op);
  // Sends |request| if voice is supported, answering the AT command with OK
  // or an error once the modem answered, or with +CME ERROR: 100
  // MbimBoundedAnswers::kDeadline after |received|. Runs on the looper.
  void SendMbimVoiceRequest(ClientId client_id,
                            std::chrono::steady_clock::time_point received,
                            MbimBackend::VoiceRequest request);
  void HandleMbimDial(const Client& client,
                      std::chrono::steady_clock::time_point received,
                      const std::string& command);
  // Sends |request| if voice is supported, with no AT command waiting for
  // it: a failure is logged, and the outcome comes with CALL_LIST
  // indications. Runs on the looper.
  void SendMbimVoiceRequestUnanswered(MbimBackend::VoiceRequest request);
  // ATA, ATH, AT+CHLD, AT+VTS: answers |client_id| at once, then sends
  // |requests| unanswered.
  void AnswerAndSendMbimVoiceRequest(
      ClientId client_id, std::vector<MbimBackend::VoiceRequest> requests);
  void HandleMbimHangup(ClientId client_id, int action, int index);
  void HandleMbimDtmf(ClientId client_id, const std::string& command);
  void HandleMbimMute(ClientId client_id,
                      std::chrono::steady_clock::time_point received,
                      bool mute);
  bool HasMbimCall() const;
  // Sends |mute| to the modem with no AT command waiting for it. On failure
  // AT+CMUT? goes back to what the modem last confirmed.
  void ApplyMbimMute(bool mute);
  void HandleMbimEvent(const MbimBackend::Result& result);
  // Replaces the call table with the modem's view, then notifies Android.
  void ApplyMbimCalls(const std::vector<MbimBackend::VoiceCall>& calls);
  void ClearMbimCalls();
  std::optional<uint32_t> MbimCallIdForIndex(int index) const;
  static std::string MbimVoiceError(const MbimBackend::Result& result);

  std::shared_ptr<MbimRadio> mbim_radio_;
  MbimTaskQueue mbim_tasks_{thread_looper_};
  MbimBoundedAnswers mbim_answers_{channel_monitor_, thread_looper_};
  uint64_t mbim_listener_id_ = 0;
  // Looper only. The modem's answer to the capability query, once definite.
  std::optional<MbimBackend::VoiceResult> mbim_voice_capabilities_;
  // A call indication arrived: the modem implements call control.
  bool mbim_call_control_proven_ = false;
  std::vector<std::function<void(const MbimBackend::VoiceResult&)>>
      mbim_capability_waiters_;
  bool mbim_capability_query_in_flight_ = false;
  // Looper only. The uplink mute the modem last confirmed; unknown until it
  // confirmed one since it became available.
  std::optional<bool> mbim_modem_mute_;

  void SendCallStatusToRemote(CallStatus& call, CallStatus::CallState state);
  void TimerWaitingRemoteCallResponse(CallToken token);

  // private data members
  SimService* sim_service_;
  NetworkService* network_service_;
  std::map<int, CallStatus> active_calls_;
  bool in_emergency_mode_;
  // Read by AT+CMUT?. In MBIM mode, written on the looper: the mute Android
  // asked for, applied to the modem during a call (doc/external_modem.md §2).
  std::atomic<bool> mute_on_ = false;
};

}  // namespace
