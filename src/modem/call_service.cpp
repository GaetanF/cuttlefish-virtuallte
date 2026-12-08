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

#include "cuttlefish/host/commands/modem_simulator/call_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <iostream>
#include <set>
#include <thread>

#include "absl/log/log.h"

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/nvram_config.h"

namespace cuttlefish {

CallService::CallService(int32_t service_id, ChannelMonitor* channel_monitor,
                         ThreadLooper* thread_looper)
    : ModemService(service_id, this->InitializeCommandHandlers(),
                   channel_monitor, thread_looper) {
  InitializeServiceState();
}

void CallService::InitializeServiceState() {
  auto nvram_config = NvramConfig::Get();
  auto instance = nvram_config->ForInstance(service_id_);
  in_emergency_mode_ = instance.emergency_mode();

  mute_on_ = false;
}

CallService::~CallService() {
  mbim_answers_.Close();
  mbim_tasks_.Close();
  if (mbim_radio_ && mbim_listener_id_ != 0) {
    mbim_radio_->RemoveListener(mbim_listener_id_);
  }
  mbim_radio_.reset();
}

void CallService::SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio) {
  mbim_radio_ = std::move(mbim_radio);
  if (!mbim_radio_) {
    return;
  }
  mbim_listener_id_ = mbim_radio_->AddListener(
      [this, tasks = mbim_tasks_](const MbimBackend::Result& result) {
        tasks.Post([this, result] { HandleMbimEvent(result); });
      });
  // The modem may be available already: no radio event will tell.
  QueueMbimTask([this] { QueryMbimVoiceCapabilities(); });
}

std::string CallService::MbimVoiceError(const MbimBackend::Result& result) {
  if (result.error != MbimBackend::Error::kRejected) {
    return kCmeErrorNoNetworkService;  // the modem is unavailable
  }
  switch (result.status) {
    case MbimBackend::StatusNotRegistered:
      return kCmeErrorNoNetworkService;
    case MbimBackend::StatusNoDeviceSupport:
      return kCmeErrorOperationNotSupported;
    case MbimBackend::StatusInvalidParameters:
      return kCmeErrorInCorrectParameters;
    default:
      return kCmeErrorOperationNotAllowed;
  }
}

bool CallService::VoiceOpAllowed(const MbimBackend::VoiceResult& capabilities,
                                 MbimBackend::VoiceOp op) {
  switch (op) {
    case MbimBackend::VoiceOp::kDtmf:
      return capabilities.dtmf;
    case MbimBackend::VoiceOp::kMute:
      return capabilities.mute;
    default:
      return capabilities.supported;
  }
}

void CallService::WithVoiceCapability(MbimBackend::VoiceOp op,
                                      std::function<void(bool)> then) {
  if (mbim_voice_capabilities_) {
    then(VoiceOpAllowed(*mbim_voice_capabilities_, op));
    return;
  }
  if (mbim_call_control_proven_ && op != MbimBackend::VoiceOp::kDtmf &&
      op != MbimBackend::VoiceOp::kMute) {
    then(true);
    return;
  }
  mbim_capability_waiters_.push_back(
      [op, then = std::move(then)](const MbimBackend::VoiceResult& caps) {
        then(VoiceOpAllowed(caps, op));
      });
  QueryMbimVoiceCapabilities();
}

// Asked when the modem becomes available, so that the first call command
// does not wait for two requests in a row. A query that ended without a
// definite answer is asked again by the next command that needs it. Before
// the modem is available the waiters wait for that query, each within the
// deadline of its own command.
void CallService::QueryMbimVoiceCapabilities() {
  if (mbim_voice_capabilities_ || mbim_capability_query_in_flight_ ||
      !mbim_radio_->Available()) {
    return;
  }
  mbim_capability_query_in_flight_ = true;
  MbimBackend::VoiceRequest request;
  request.op = MbimBackend::VoiceOp::kCapabilities;
  mbim_radio_->Backend()->Voice(
      request, [this, tasks = mbim_tasks_](MbimBackend::Result result) {
        tasks.Post([this, result] {
          mbim_capability_query_in_flight_ = false;
          MbimBackend::VoiceResult caps;  // nothing supported
          if (result.error == MbimBackend::Error::kNone && result.voice) {
            caps = *result.voice;
            // Only a definite answer is cached; a lost modem is asked again.
            mbim_voice_capabilities_ = caps;
          }
          if (!caps.supported) {
            LOG(WARNING) << "MBIM modem has no voice service"
                         << (result.message.empty() ? "" : ": ")
                         << result.message;
          } else {
            LOG(INFO) << "MBIM modem voice service: call control"
                      << (caps.dtmf ? ", DTMF" : "")
                      << (caps.mute ? ", mute" : "");
          }
          auto waiters = std::move(mbim_capability_waiters_);
          mbim_capability_waiters_.clear();
          for (auto& waiter : waiters) {
            waiter(caps);
          }
        });
      });
}

// ATD and AT+CMUT=1: the HAL waits for OK or a CME error
// (hals/radio/RadioVoice.cpp:99-101, 169-171, 715-722), so +CME ERROR: 100
// answers a modem too slow for its 3 s. A request whose capability answer
// comes after that is not sent: the HAL took the command as failed. One sent
// is not cancelled; what it changes comes back with CALL_LIST indications.
void CallService::SendMbimVoiceRequest(
    ClientId client_id, std::chrono::steady_clock::time_point received,
    MbimBackend::VoiceRequest request) {
  const auto answer =
      mbim_answers_.Start(client_id, received, {kCmeErrorUnknown});
  WithVoiceCapability(request.op, [this, answer, request](bool supported) {
    if (!mbim_answers_.Pending(answer)) {
      LOG(WARNING) << "MBIM voice request " << static_cast<int>(request.op)
                   << " not sent: answered at the deadline";
      return;
    }
    if (!supported) {
      mbim_answers_.Finish(answer, {kCmeErrorOperationNotSupported});
      return;
    }
    mbim_radio_->Backend()->Voice(
        request, [this, tasks = mbim_tasks_, answer, op = request.op,
                  mute = request.mute](MbimBackend::Result result) {
          tasks.Post([this, answer, op, mute, result] {
            if (result.error != MbimBackend::Error::kNone || !result.voice) {
              LOG(WARNING) << "MBIM voice request " << static_cast<int>(op)
                           << " failed: " << result.message << " (status "
                           << result.status << ")";
              mbim_answers_.Finish(answer, {MbimVoiceError(result)});
              return;
            }
            if (op == MbimBackend::VoiceOp::kMute) {
              mute_on_ = mute;  // only once the modem applied it
              mbim_modem_mute_ = mute;
            }
            if (op == MbimBackend::VoiceOp::kDial) {
              // The new call, as the modem created it. Later changes come
              // with CALL_LIST indications.
              std::vector<MbimBackend::VoiceCall> calls;
              for (const auto& [index, call] : active_calls_) {
                if (call.modem_call_id) {
                  MbimBackend::VoiceCall known;
                  known.call_id = *call.modem_call_id;
                  known.state = call.call_state;
                  known.mobile_terminated = call.is_mobile_terminated;
                  known.number =
                      (call.is_international ? "+" : "") + call.number;
                  calls.push_back(known);
                }
              }
              for (const auto& call : result.voice->calls) {
                std::erase_if(calls, [&](const MbimBackend::VoiceCall& c) {
                  return c.call_id == call.call_id;
                });
                calls.push_back(call);
              }
              ApplyMbimCalls(calls);
            }
            mbim_answers_.Finish(answer, {"OK"});
          });
        });
  });
}

// ATA, ATH, AT+CHLD and AT+VTS: the HAL writes them without waiting for an
// answer (hals/radio/RadioVoice.cpp:37, 484-526, 559, 586, 782), so a late
// final answer would be taken by its next conversation, AT+CLCC included.
// They are answered at once: +CME ERROR: 4 when the modem is known not to
// support the operation, OK otherwise, and the request goes on alone.
void CallService::AnswerAndSendMbimVoiceRequest(
    ClientId client_id, std::vector<MbimBackend::VoiceRequest> requests) {
  if (!requests.empty() && mbim_voice_capabilities_ &&
      !VoiceOpAllowed(*mbim_voice_capabilities_, requests.front().op)) {
    channel_monitor_->SendCommandResponse(client_id,
                                          {kCmeErrorOperationNotSupported});
    return;
  }
  channel_monitor_->SendCommandResponse(client_id, {"OK"});
  for (auto& request : requests) {
    SendMbimVoiceRequestUnanswered(std::move(request));
  }
}

void CallService::SendMbimVoiceRequestUnanswered(
    MbimBackend::VoiceRequest request) {
  WithVoiceCapability(request.op, [this, request](bool supported) {
    if (!supported) {
      LOG(WARNING) << "MBIM voice request " << static_cast<int>(request.op)
                   << " not sent: not supported by the modem";
      return;
    }
    mbim_radio_->Backend()->Voice(
        request, [op = request.op](MbimBackend::Result result) {
          if (result.error != MbimBackend::Error::kNone || !result.voice) {
            LOG(WARNING) << "MBIM voice request " << static_cast<int>(op)
                         << " failed: " << result.message << " (status "
                         << result.status << ")";
          }
        });
  });
}

void CallService::HandleMbimEvent(const MbimBackend::Result& result) {
  if (result.kind == MbimBackend::Kind::kRadio) {
    const bool lost = result.error != MbimBackend::Error::kNone &&
                      result.error != MbimBackend::Error::kStale &&
                      result.error != MbimBackend::Error::kRejected;
    if (lost) {
      mbim_voice_capabilities_.reset();
      mbim_call_control_proven_ = false;
      mbim_modem_mute_.reset();
      auto waiters = std::move(mbim_capability_waiters_);
      mbim_capability_waiters_.clear();
      for (auto& waiter : waiters) {
        waiter(MbimBackend::VoiceResult{});  // no modem, no voice
      }
    }
    if (lost || (result.state && !result.state->IsOn())) {
      ClearMbimCalls();  // no call survives the radio
    }
    if (!lost && mbim_radio_->Available()) {
      QueryMbimVoiceCapabilities();
    }
    return;
  }
  if (result.kind != MbimBackend::Kind::kVoice || !result.voice) {
    return;
  }
  // Only a modem implementing the voice service sends call indications.
  mbim_call_control_proven_ = true;
  if (result.error != MbimBackend::Error::kNone) {
    // Malformed CALL_LIST: ask for the whole list again.
    MbimBackend::VoiceRequest list;
    list.op = MbimBackend::VoiceOp::kList;
    mbim_radio_->Backend()->Voice(
        list, [this, tasks = mbim_tasks_](MbimBackend::Result listed) {
          if (listed.error == MbimBackend::Error::kNone && listed.voice) {
            tasks.Post([this, listed] { ApplyMbimCalls(listed.voice->calls); });
          }
        });
    return;
  }
  if (result.voice->op == MbimBackend::VoiceOp::kCallStateIndication) {
    ApplyMbimCalls(result.voice->calls);
  }
}

void CallService::ApplyMbimCalls(
    const std::vector<MbimBackend::VoiceCall>& calls) {
  const bool had_call = HasMbimCall();
  bool changed = false;
  std::set<uint32_t> present;
  for (const auto& call : calls) {
    auto entry = std::find_if(
        active_calls_.begin(), active_calls_.end(), [&](const auto& item) {
          return item.second.modem_call_id == call.call_id;
        });
    if (call.state == MbimBackend::CallStateReleased) {
      if (entry != active_calls_.end()) {
        active_calls_.erase(entry);
        changed = true;
      }
      continue;
    }
    present.insert(call.call_id);
    const bool international = !call.number.empty() && call.number[0] == '+';
    const std::string number =
        international ? call.number.substr(1) : call.number;
    const auto state = static_cast<CallStatus::CallState>(call.state);
    if (entry == active_calls_.end()) {
      CallStatus status(number);
      status.call_state = state;
      status.is_mobile_terminated = call.mobile_terminated;
      status.is_international = international;
      status.is_remote_call = false;
      status.modem_call_id = call.call_id;
      active_calls_[FindFreeCallIndex()] = status;
      changed = true;
    } else if (entry->second.call_state != state) {
      entry->second.call_state = state;
      changed = true;
    }
  }
  // CALL_LIST is the complete list: anything else has ended.
  for (auto it = active_calls_.begin(); it != active_calls_.end();) {
    if (it->second.modem_call_id && !present.count(*it->second.modem_call_id)) {
      it = active_calls_.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  if (changed) {
    CallStateUpdate();
  }
  // A mute set while no call was up applies to this call. A modem this
  // process never muted is taken as unmuted, as when AT+CMUT? reads 0 at
  // startup: nothing is sent before the first ATA.
  const bool mute = mute_on_;
  if (!had_call && HasMbimCall() && mbim_modem_mute_.value_or(false) != mute) {
    ApplyMbimMute(mute);
  }
}

bool CallService::HasMbimCall() const {
  return std::any_of(active_calls_.begin(), active_calls_.end(),
                     [](const auto& item) {
                       return item.second.modem_call_id.has_value();
                     });
}

void CallService::ApplyMbimMute(bool mute) {
  WithVoiceCapability(MbimBackend::VoiceOp::kMute, [this, mute](
                                                       bool supported) {
    if (!supported) {
      LOG(WARNING) << "MBIM modem has no MUTE: AT+CMUT=" << mute
                   << " not applied";
      if (mute_on_ == mute) {
        mute_on_ = mbim_modem_mute_.value_or(false);
      }
      return;
    }
    MbimBackend::VoiceRequest request;
    request.op = MbimBackend::VoiceOp::kMute;
    request.mute = mute;
    mbim_radio_->Backend()->Voice(
        request, [this, tasks = mbim_tasks_, mute](MbimBackend::Result result) {
          tasks.Post([this, mute, result] {
            if (result.error == MbimBackend::Error::kNone && result.voice) {
              mbim_modem_mute_ = mute;
              return;
            }
            LOG(WARNING) << "MBIM MUTE " << mute
                         << " failed: " << result.message;
            if (mute_on_ == mute) {
              mute_on_ = mbim_modem_mute_.value_or(false);
            }
          });
        });
  });
}

// The ranchu HAL sends AT+CMUT=0 in the init sequence it runs on every
// (re)connection, mid-call included. That sequence accepts only OK, and any
// other answer, or none within 3 s, aborts the HAL. So AT+CMUT=0 is answered
// OK at once and the modem is unmuted without the HAL waiting. Without a call
// there is no uplink: the value is kept, reported by AT+CMUT?, and applied to
// the next call. Only muting a call in progress waits for the modem.
void CallService::HandleMbimMute(
    ClientId client_id, std::chrono::steady_clock::time_point received,
    bool mute) {
  const bool in_call = HasMbimCall();
  if (mute && in_call && !mute_on_) {
    MbimBackend::VoiceRequest request;
    request.op = MbimBackend::VoiceOp::kMute;
    request.mute = true;
    SendMbimVoiceRequest(client_id, received, request);
    return;
  }
  mute_on_ = mute;
  channel_monitor_->SendCommandResponse(client_id, {"OK"});
  if (!mute && in_call && mbim_modem_mute_.value_or(false)) {
    ApplyMbimMute(false);
  }
}

void CallService::ClearMbimCalls() {
  if (std::erase_if(active_calls_, [](const auto& item) {
        return item.second.modem_call_id.has_value();
      }) > 0) {
    CallStateUpdate();
  }
}

std::optional<uint32_t> CallService::MbimCallIdForIndex(int index) const {
  auto it = active_calls_.find(index);
  if (it == active_calls_.end()) {
    return std::nullopt;
  }
  return it->second.modem_call_id;
}

void CallService::HandleMbimDial(
    const Client& client, std::chrono::steady_clock::time_point received,
    const std::string& command) {
  auto registration_state = NetworkService::NET_REGISTRATION_UNKNOWN;
  if (network_service_) {
    registration_state = network_service_->GetVoiceRegistrationState();
  }
  if (registration_state != NetworkService::NET_REGISTRATION_HOME &&
      registration_state != NetworkService::NET_REGISTRATION_ROAMING &&
      registration_state != NetworkService::NET_REGISTRATION_EMERGENCY) {
    client.SendCommandResponse(kCmeErrorNoNetworkService);
    return;
  }
  const bool emergency_only =
      registration_state == NetworkService::NET_REGISTRATION_EMERGENCY;
  // ATD<number>[I|i][;] or ATD<number>@<category>,#[clir]
  CommandParser cmd(command);
  cmd.SkipPrefixAT();
  std::string_view dial = *cmd;
  if (!dial.empty() && (dial[0] == 'D' || dial[0] == 'd')) {
    dial.remove_prefix(1);
  }
  std::string number(dial.substr(0, dial.find_first_of("@;iI")));
  const bool emergency = dial.find('@') != std::string_view::npos;
  // A real network accepts international numbers and service codes.
  if (number.empty() ||
      strspn(number.c_str(), "+1234567890*#") != number.size()) {
    client.SendCommandResponse(kCmeErrorInCorrectParameters);
    return;
  }
  if (emergency_only && !emergency) {
    client.SendCommandResponse(kCmeErrorNetworkNotAllowedEmergencyCallsOnly);
    return;
  }
  if (!emergency && sim_service_ && sim_service_->IsFDNEnabled() &&
      !sim_service_->IsFixedDialNumber(number)) {
    client.SendCommandResponse(kCmeErrorFixedDialNumberOnlyAllowed);
    return;
  }
  MbimBackend::VoiceRequest request;
  request.op = MbimBackend::VoiceOp::kDial;
  request.number = number;
  ClientId client_id = client.Id();
  QueueMbimTask([this, client_id, received, request] {
    SendMbimVoiceRequest(client_id, received, request);
  });
}

// AT+CHLD for the modem's voice service. Contract v1 has no hold, swap or
// conference: those requests fail instead of pretending to succeed.
void CallService::HandleMbimHangup(ClientId client_id, int action,
                                   int index) {
  std::vector<uint32_t> targets;
  switch (action) {
    case 0:  // release held calls, or UDUB for a waiting/incoming call
      for (const auto& [i, call] : active_calls_) {
        if (call.modem_call_id &&
            (call.call_state == CallStatus::CALL_STATE_HELD ||
             call.call_state == CallStatus::CALL_STATE_WAITING ||
             call.call_state == CallStatus::CALL_STATE_INCOMING)) {
          targets.push_back(*call.modem_call_id);
        }
      }
      break;
    case 1:
      if (index < 0) {  // release active calls
        for (const auto& [i, call] : active_calls_) {
          if (call.modem_call_id &&
              (call.call_state == CallStatus::CALL_STATE_ACTIVE ||
               call.call_state == CallStatus::CALL_STATE_DIALING ||
               call.call_state == CallStatus::CALL_STATE_ALERTING)) {
            targets.push_back(*call.modem_call_id);
          }
        }
      } else if (auto id = MbimCallIdForIndex(index)) {  // release call x
        targets.push_back(*id);
      }
      break;
    default:
      channel_monitor_->SendCommandResponse(client_id,
                                            {kCmeErrorOperationNotSupported});
      return;
  }
  if (targets.empty()) {
    // Nothing to release: that is the actual outcome, not a simulation.
    channel_monitor_->SendCommandResponse(client_id, {"OK"});
    return;
  }
  // One HANGUP per call. Each call's end is reported by CALL_LIST
  // indications.
  std::vector<MbimBackend::VoiceRequest> requests;
  for (const uint32_t target : targets) {
    MbimBackend::VoiceRequest request;
    request.op = MbimBackend::VoiceOp::kHangup;
    request.call_id = target;
    requests.push_back(request);
  }
  AnswerAndSendMbimVoiceRequest(client_id, std::move(requests));
}

void CallService::HandleMbimDtmf(ClientId client_id,
                                 const std::string& command) {
  CommandParser cmd(command);
  cmd.SkipPrefix();
  std::string digit(cmd.GetNextStr(','));
  int duration = cmd.GetNextInt();  // in 1/10 s (+VTD units), -1 if absent
  if (digit.size() >= 2 && digit.front() == '"' && digit.back() == '"') {
    digit = digit.substr(1, digit.size() - 2);
  }
  std::optional<uint32_t> active;
  for (const auto& [i, call] : active_calls_) {
    if (call.modem_call_id &&
        call.call_state == CallStatus::CALL_STATE_ACTIVE) {
      active = call.modem_call_id;
      break;
    }
  }
  if (digit.size() != 1) {
    channel_monitor_->SendCommandResponse(client_id,
                                          {kCmeErrorInCorrectParameters});
    return;
  }
  const char tone = static_cast<char>(toupper(digit[0]));
  if (!(isdigit(tone) || tone == '*' || tone == '#' ||
        (tone >= 'A' && tone <= 'D'))) {
    channel_monitor_->SendCommandResponse(client_id,
                                          {kCmeErrorInCorrectParameters});
    return;
  }
  if (!active) {
    channel_monitor_->SendCommandResponse(client_id,
                                          {kCmeErrorOperationNotAllowed});
    return;
  }
  MbimBackend::VoiceRequest request;
  request.op = MbimBackend::VoiceOp::kDtmf;
  request.call_id = *active;
  request.dtmf = tone;
  request.dtmf_duration_ms = duration > 0 ? 100u * duration : 0u;
  AnswerAndSendMbimVoiceRequest(client_id, {request});
}

void CallService::SetupDependency(SimService* sim, NetworkService* net) {
  sim_service_ = sim;
  network_service_ = net;
}

std::vector<CommandHandler> CallService::InitializeCommandHandlers() {
  std::vector<CommandHandler> command_handlers = {
      CommandHandler("D",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleDial(client, cmd);
                     }),
      CommandHandler(
          "A",
          [this](const Client& client) { this->HandleAcceptCall(client); }),
      CommandHandler(
          "H",
          [this](const Client& client) { this->HandleRejectCall(client); }),
      CommandHandler(
          "+CLCC",
          [this](const Client& client) { this->HandleCurrentCalls(client); }),
      CommandHandler("+CHLD=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleHangup(client, cmd);
                     }),
      CommandHandler("+CMUT",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleMute(client, cmd);
                     }),
      CommandHandler("+VTS=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleSendDtmf(client, cmd);
                     }),
      CommandHandler("+CUSD=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleCancelUssd(client, cmd);
                     }),
      CommandHandler("+WSOS=0",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleEmergencyMode(client, cmd);
                     }),
      CommandHandler("+REMOTECALL",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleRemoteCall(client, cmd);
                     }),
  };
  return (command_handlers);
}

// This also resumes held calls
void CallService::SimulatePendingCallsAnswered() {
  for (auto& iter : active_calls_) {
    if (iter.second.isCallDialing()) {
      iter.second.SetCallActive();
    }
  }
}

void CallService::TimerWaitingRemoteCallResponse(CallToken call_token) {
  VLOG(0) << "Dialing id: " << call_token.first
          << ", number: " << call_token.second << "timeout, cancel";
  auto iter = active_calls_.find(call_token.first);
  if (iter != active_calls_.end() && iter->second.number == call_token.second) {
    if (iter->second.remote_client != std::nullopt) {
      CloseRemoteConnection(*(iter->second.remote_client));
    }
    active_calls_.erase(iter);  // match
    CallStateUpdate();
  }  // else not match, ignore
}

/* ATD */
void CallService::HandleDial(const Client& client, const std::string& command) {
  if (mbim_radio_) {
    HandleMbimDial(client, std::chrono::steady_clock::now(), command);
    return;
  }
  // Check the network registration state
  auto registration_state = NetworkService::NET_REGISTRATION_UNKNOWN;
  if (network_service_) {
    registration_state = network_service_->GetVoiceRegistrationState();
  }

  bool emergency_only = false;
  if (registration_state == NetworkService::NET_REGISTRATION_HOME ||
      registration_state == NetworkService::NET_REGISTRATION_ROAMING) {
    emergency_only = false;
  } else if (registration_state == NetworkService::NET_REGISTRATION_EMERGENCY) {
    emergency_only = true;
  } else {
    client.SendCommandResponse(kCmeErrorNoNetworkService);
    return;
  }

  CommandParser cmd(command);
  cmd.SkipPrefixAT();

  std::string number;
  bool emergency_number = false;
  /**
   * Normal dial:     ATDnumber[clir];
   * Emergency dial:  ATDnumber@[category],#[clir];
   */
  auto pos = cmd->find_last_of('@');
  if (pos != std::string_view::npos) {
    emergency_number = true;
    number = cmd->substr(1, pos -1); // Skip 'D' and ignore category, clir
  } else {  // Remove 'i' or 'I' or ';'
    pos = cmd->find_last_of('i');
    if (pos == std::string_view::npos) {
      pos = cmd->find_last_of('I');
      if (pos == std::string_view::npos) {
        pos = cmd->find_last_of(';');
      }
    }
    if (pos == std::string_view::npos) {
      number = cmd->substr(1);
    } else {
      number = cmd->substr(1, pos -1);
    }
  }

  // Check the number is valid digits or not
  if (strspn(number.c_str(), "1234567890") != number.size()) {
    client.SendCommandResponse(kCmeErrorInCorrectParameters);
    return;
  }

  if (emergency_only && !emergency_number) {
    client.SendCommandResponse(kCmeErrorNetworkNotAllowedEmergencyCallsOnly);
    return;
  }

  // If the number is not emergency number, FDN enabled and the number is not in
  // the fdn list, return kCmeErrorFixedDialNumberOnlyAllowed.
  if (!emergency_number && sim_service_->IsFDNEnabled() &&
      !sim_service_->IsFixedDialNumber(number)) {
    client.SendCommandResponse(kCmeErrorFixedDialNumberOnlyAllowed);
    return;
  }

  int port = 0;
  if (number.length() == 11) {
    port = std::stoi(number.substr(7));
  } else if (number.length() == 4) {
    port = std::stoi(number);
  }

  if (port >= kRemotePortRange.first &&
      port <= kRemotePortRange.second) {  // May be a remote call
    std::stringstream ss;
    ss << port;
    auto remote_port = ss.str();
    auto remote_client = ConnectToRemoteCvd(remote_port);
    auto client_id = ClientId();
    if (!remote_client->IsOpen()) {
      client.SendCommandResponse(kCmeErrorNoNetworkService);
      return;
    }
    auto local_host_port = GetHostId();
    if (local_host_port == remote_port) {
      client.SendCommandResponse(kCmeErrorOperationNotAllowed);
      return;
    }

    if (channel_monitor_) {
      client_id = channel_monitor_->SetRemoteClient(remote_client, false);
    }

    ss.clear();
    ss.str("");
    ss << "AT+REMOTECALL=4,0,0,\"" << local_host_port << "\",129";

    SendCommandToRemote(client_id, "REM0");
    SendCommandToRemote(client_id, ss.str());

    CallStatus call_status(remote_port);
    call_status.is_remote_call = true;
    call_status.is_mobile_terminated = false;
    call_status.call_state = CallStatus::CALL_STATE_DIALING;
    call_status.remote_client = client_id;
    auto index = FindFreeCallIndex();

    auto call_token = std::make_pair(index, call_status.number);
    call_status.timeout_serial = thread_looper_->Post(
        makeSafeCallback<CallService>(this,
                                      [call_token](CallService* me) {
                                        me->TimerWaitingRemoteCallResponse(
                                            call_token);
                                      }),
        std::chrono::minutes(1));

    active_calls_[index] = call_status;
  } else {
    CallStatus call_status(number);
    call_status.is_mobile_terminated = false;
    call_status.call_state = CallStatus::CALL_STATE_DIALING;
    auto index = FindFreeCallIndex();
    active_calls_[index] = call_status;

    if (emergency_number) {
      in_emergency_mode_ = true;
      SendUnsolicitedCommand("+WSOS: 1");
    }
    thread_looper_->Post(
        makeSafeCallback(this, &CallService::SimulatePendingCallsAnswered),
        std::chrono::seconds(1));
  }

  client.SendCommandResponse("OK");
  std::this_thread::sleep_for(std::chrono::seconds(2));
}

void CallService::SendCallStatusToRemote(CallStatus& call,
                                         CallStatus::CallState state) {
  if (call.is_remote_call && call.remote_client != std::nullopt) {
    std::stringstream ss;
    ss << "AT+REMOTECALL=" << state << "," << call.is_voice_mode << ","
       << call.is_multi_party << ",\"" << GetHostId() << "\","
       << call.is_international;

    SendCommandToRemote(*(call.remote_client), ss.str());
    if (state == CallStatus::CALL_STATE_HANGUP) {
      CloseRemoteConnection(*(call.remote_client));
    }
  }
}

/* ATA */
void CallService::HandleAcceptCall(const Client& client) {
  if (mbim_radio_) {
    QueueMbimTask([this, client_id = client.Id()] {
      for (const auto& [index, call] : active_calls_) {
        if (call.modem_call_id &&
            (call.call_state == CallStatus::CALL_STATE_INCOMING ||
             call.call_state == CallStatus::CALL_STATE_WAITING)) {
          MbimBackend::VoiceRequest request;
          request.op = MbimBackend::VoiceOp::kAnswer;
          request.call_id = *call.modem_call_id;
          AnswerAndSendMbimVoiceRequest(client_id, {request});
          return;
        }
      }
      channel_monitor_->SendCommandResponse(client_id,
                                            {kCmeErrorOperationNotAllowed});
    });
    return;
  }
  for (auto& iter : active_calls_) {
    if (iter.second.isCallIncoming()) {
      iter.second.SetCallActive();
      SendCallStatusToRemote(iter.second, CallStatus::CALL_STATE_ACTIVE);
    } else if (iter.second.isCallActive()) {
      iter.second.SetCallBackground();
      SendCallStatusToRemote(iter.second, CallStatus::CALL_STATE_HELD);
    }
  }

  client.SendCommandResponse("OK");
}

/* ATH */
void CallService::HandleRejectCall(const Client& client) {
  if (mbim_radio_) {
    // ATH rejects the incoming call, as in the simulated modem.
    QueueMbimTask([this, client_id = client.Id()] {
      for (const auto& [index, call] : active_calls_) {
        if (call.modem_call_id &&
            (call.call_state == CallStatus::CALL_STATE_INCOMING ||
             call.call_state == CallStatus::CALL_STATE_WAITING)) {
          MbimBackend::VoiceRequest request;
          request.op = MbimBackend::VoiceOp::kHangup;
          request.call_id = *call.modem_call_id;
          AnswerAndSendMbimVoiceRequest(client_id, {request});
          return;
        }
      }
      channel_monitor_->SendCommandResponse(client_id, {"OK"});
    });
    return;
  }
  for (auto iter = active_calls_.begin(); iter != active_calls_.end();) {
    /* ATH: hangup, since user is busy */
    if (iter->second.isCallIncoming()) {
      SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_HANGUP);
      iter = active_calls_.erase(iter);
    } else {
      ++iter;
    }
  }

  client.SendCommandResponse("OK");
}

/**
 * AT+CLCC
 *   Returns list of current calls of MT. If command succeeds but no
 *   calls are available, no information response is sent to TE.
 *
 *   command             Possible response(s)
 *   AT+CLCC               [+CLCC: <ccid1>,<dir>,<stat>,<mode>,<mpty>
 *                         [,<number>,<type>[,<alpha>[,<priority>
 *                         [,<CLI validity>]]]][<CR><LF>
 *                         +CLCC: <ccid2>,<dir>,<stat>,<mode>,<mpty>
 *                         [,<number>,<type>[,<alpha>[,<priority>[,<CLI validity>]]]]
 *                         +CME ERROR: <err>
 *
 * <ccidx>: integer type. This number can be used in +CHLD command
 * operations. Value range is from 1 to N. N, the maximum number of
 * simultaneous call control processes is implementation specific.
 * <dir>: integer type
 *       0 mobile originated (MO) call
         1 mobile terminated (MT) call
 * <stat>: integer type (state of the call)
 *       0 active
 *       1 held
 *       2 dialing (MO call)
 *       3 alerting (MO call)
 *       4 incoming (MT call)
 *       5 waiting (MT call)
 * <mode>: integer type (bearer/teleservice)
 *       0 voice
 *       1 data
 *       2 fax
 *       3 voice followed by data, voice mode
 *       4 alternating voice/data, voice mode
 *       5 alternating voice/fax, voice mode
 *       6 voice followed by data, data mode
 *       7 alternating voice/data, data mode
 *       8 alternating voice/fax, fax mode
 *       9 unknown
 * <mpty>: integer type
 *       0 call is not one of multiparty (conference) call parties
 *       1 call is one of multiparty (conference) call parties
 * <number>: string type phone number in format specified by <type>.
 * <type>: type of address octet in integer format
 *
 *see RIL_REQUEST_GET_CURRENT_CALLS in RIL
 */
void CallService::HandleCurrentCalls(const Client& client) {
  if (mbim_radio_) {
    // The call table is only touched on the looper in MBIM mode.
    QueueMbimTask([this, client_id = client.Id()] {
      std::vector<std::string> responses;
      for (const auto& [index, call] : active_calls_) {
        std::stringstream ss;
        ss << "+CLCC: " << index << "," << call.is_mobile_terminated << ","
           << call.call_state << "," << call.is_voice_mode << ","
           << call.is_multi_party << "," << call.number << ","
           << (call.is_international ? 145 : 129);
        responses.push_back(ss.str());
      }
      responses.push_back("OK");
      channel_monitor_->SendCommandResponse(client_id, responses);
    });
    return;
  }
  std::vector<std::string> responses;
  std::stringstream ss;

  // AT+CLCC
  // [+CLCC: <ccid1>,<dir>,<stat>,<mode>,<mpty>[,<number>,<type>[,<alpha>[,<priority>[,<CLI validity>]]]]
  // [+CLCC: <ccid2>,<dir>,<stat>,<mode>,<mpty>[,<number>,<type>[,<alpha>[,<priority>[,<CLI validity>]]]]
  // [...]]]
  for (auto iter = active_calls_.begin(); iter != active_calls_.end(); ++iter) {
    int index = iter->first;
    int dir = iter->second.is_mobile_terminated;
    CallStatus::CallState call_state = iter->second.call_state;
    int mode = iter->second.is_voice_mode;
    int mpty = iter->second.is_multi_party;
    int type = iter->second.is_international ? 145 : 129;
    std::string number = iter->second.number;

    ss.clear();
    ss << "+CLCC: " << index << "," << dir << "," << call_state << ","
        << mode << "," << mpty << "," << number<<  "," << type;
    responses.push_back(ss.str());
    ss.str("");
  }

  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/**
 * AT+CHLD
 *   This command allows the control of the following call related services:
 *   1) a call can be temporarily disconnected from the MT but the connection
 *      is retained by the network;
 *   2) multiparty conversation (conference calls);
 *   3) the served subscriber who has two calls (one held and the other
 *     either active or alerting) can connect the other parties and release
 *     the served subscriber's own connection.
 *
 *   Calls can be put on hold, recovered, released, added to conversation,
 *   and transferred similarly.
 *
 *   command             Possible response(s)
 *   +CHLD=<n>           +CME ERROR: <err>
 *
 *   +CHLD=?             +CHLD: (list of supported <n>s)
 *   e.g. +CHLD: (0,1,1x,2,2x,3,4)
 *
 *
 * see RIL_REQUEST_HANGUP_WAITING_OR_BACKGROUND
 *     RIL_REQUEST_HANGUP_FOREGROUND_RESUME_BACKGROUND
 *     RIL_REQUEST_SWITCH_WAITING_OR_HOLDING_AND_ACTIVE
 *     RIL_REQUEST_CONFERENCE
 *     RIL_REQUEST_SEPARATE_CONNECTION
 *     RIL_REQUEST_HANGUP
 *     RIL_REQUEST_UDUB in RIL
 */
void CallService::HandleHangup(const Client& client,
                               const std::string& command) {
  std::vector<std::string> responses;
  CommandParser cmd(command);
  cmd.SkipPrefix();

  const std::string action(*cmd);
  const int n = action.empty() ? -1 : (action[0] - '0');
  int index = -1;
  if (cmd->length() > 1) {
    index = std::stoi(action.substr(1));
  }

  if (mbim_radio_) {
    QueueMbimTask([this, client_id = client.Id(), n, index] {
      HandleMbimHangup(client_id, n, index);
    });
    return;
  }

  switch (n) {
    case 0:  // Release all held calls or set User Determined User Busy(UDUB) for a waiting call
      for (auto iter = active_calls_.begin(); iter != active_calls_.end();) {
        if (iter->second.isCallIncoming() ||
            iter->second.isCallBackground() ||
            iter->second.isCallWaiting()) {
          SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_HANGUP);
          iter = active_calls_.erase(iter);
        } else {
          ++iter;
        }
      }
      break;
    case 1:
      if (index == -1) {  // Release all active calls and accepts the other(hold or waiting) call
        for (auto iter = active_calls_.begin(); iter != active_calls_.end();) {
          if (iter->second.isCallActive()) {
            SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_HANGUP);
            iter = active_calls_.erase(iter);
            continue;
          } else if (iter->second.isCallBackground() ||
              iter->second.isCallWaiting()) {
            iter->second.SetCallActive();
            SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_ACTIVE);
          }
          ++iter;
        }
      } else {  // Release a specific active call
        auto iter = active_calls_.find(index);
        if (iter != active_calls_.end()) {
          SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_HANGUP);
          active_calls_.erase(iter);
        }
      }
      break;
    case 2:
      if (index == -1) {  // Place all active calls and the waiting calls, activates all held calls
        for (auto& iter : active_calls_) {
          if (iter.second.isCallActive() || iter.second.isCallWaiting()) {
            iter.second.SetCallBackground();
            SendCallStatusToRemote(iter.second, CallStatus::CALL_STATE_HELD);
          } else if (iter.second.isCallBackground()) {
            iter.second.SetCallActive();
            SendCallStatusToRemote(iter.second, CallStatus::CALL_STATE_ACTIVE);
          }
        }
      } else {  // Disconnect a call from the conversation
        auto iter = active_calls_.find(index);
        if (iter != active_calls_.end()) {
          SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_HANGUP);
          active_calls_.erase(iter);
        }
      }
      break;
    case 3:  // Adds an held call to the conversation
      for (auto iter = active_calls_.begin(); iter != active_calls_.end(); ++iter) {
        if (iter->second.isCallBackground()) {
          iter->second.SetCallActive();
          SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_ACTIVE);
        }
      }
      break;
    case 4:  // Connect the two calls
      for (auto iter = active_calls_.begin(); iter != active_calls_.end(); ++iter) {
        if (iter->second.isCallBackground()) {
          iter->second.SetCallActive();
          SendCallStatusToRemote(iter->second, CallStatus::CALL_STATE_ACTIVE);
        }
      }
      break;
    default:
      client.SendCommandResponse(kCmeErrorOperationNotAllowed);
      return;
  }
  client.SendCommandResponse("OK");
}

/**
 * AT+CMUT
 *   This command is used to enable and disable the uplink voice muting
 * during a voice call.
 *   Read command returns the current value of <n>.
 *
 * Command          Possible response(s)
 * +CMUT=[<n>]        +CME ERROR: <err>
 * +CMUT?             +CMUT: <n>
 *                    +CME ERROR: <err>
 *
 * <n>: integer type
 *   0 mute off
 *   1 mute on
 *
 * see RIL_REQUEST_SET_MUTE or RIL_REQUEST_GET_MUTE in RIL
 */
void CallService::HandleMute(const Client& client, const std::string& command) {
  const auto received = std::chrono::steady_clock::now();
  std::vector<std::string> responses;
  std::stringstream ss;

  CommandParser cmd(command);
  cmd.SkipPrefix();  // If AT+CMUT?, it remains AT+CMUT?

  if (cmd == "AT+CMUT?") {
    ss << "+CMUT: " << mute_on_;
    responses.push_back(ss.str());
  } else if (mbim_radio_) {  // AT+CMUT=<n>: the modem mutes the uplink
    int n = cmd.GetNextInt();
    if (n != 0 && n != 1) {
      client.SendCommandResponse(kCmeErrorInCorrectParameters);
      return;
    }
    QueueMbimTask([this, client_id = client.Id(), received, mute = n == 1] {
      HandleMbimMute(client_id, received, mute);
    });
    return;
  } else {  // AT+CMUT = <n>
    int n = cmd.GetNextInt();
    switch (n) {
      case 0:  // Mute off
        mute_on_ = false;
        break;
      case 1:  // Mute on
        mute_on_ = true;
        break;
      default:
        client.SendCommandResponse(kCmeErrorInCorrectParameters);
        return;
    }
  }
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/**
 * AT+VTS
 *   This command transmits DTMF, after a successful call connection.
 * Setting Command is used to send one or more ASCII characters which make
 * MSC (Mobile Switching Center) send DTMF tone to remote User.
 *
 * Command                         Possible response(s)
 * AT+VTS=<dtmf>[,<duration>]        +CME ERROR: <err>
 *
 * <dtmf>
 *   A single ASCII character in the set { 0 -9, #, *, A – D}.
 * <duration>
 *   Refer to duration value range of +VTD command
 *
 * see RIL_REQUEST_DTMF in RIL
 */
void CallService::HandleSendDtmf(const Client& client,
                                 const std::string& command) {
  if (mbim_radio_) {
    QueueMbimTask([this, client_id = client.Id(), command] {
      HandleMbimDtmf(client_id, command);
    });
    return;
  }
  client.SendCommandResponse("OK");
}

void CallService::HandleCancelUssd(const Client& client,
                                   const std::string& /*command*/) {
  client.SendCommandResponse("OK");
}

/**
 * AT+WSOS
 *
 * Command          Possible response(s)
 * +WSOS=[<n>]        +CME ERROR: <err>
 * +WSOS?             +WSOS: <n>
 *                    +CME ERROR: <err>
 *
 * <n>: integer type
 *   0 enter emergency mode
 *   1 exit emergency mode
 *
 * see RIL_REQUEST_EXIT_EMERGENCY_CALLBACK_MODE
 *     RIL_UNSOL_ENTER_EMERGENCY_CALLBACK_MODE
 *     RIL_UNSOL_EXIT_EMERGENCY_CALLBACK_MODE in RIL
 */
void CallService::HandleEmergencyMode(const Client& client,
                                      const std::string& command) {
  std::vector<std::string> responses;
  CommandParser cmd(command);
  cmd.SkipPrefix();

  if (cmd == "AT+WSOS?") {
    std::stringstream ss;
    ss << "+WSOS: " << in_emergency_mode_;
    responses.push_back(ss.str());
  } else {
    int n = cmd.GetNextInt();
    switch (n) {
      case 0:  // Exit
        in_emergency_mode_ = false;
        break;
      case 1:  // Enter
        in_emergency_mode_ = true;
        break;
      default:
        client.SendCommandResponse(kCmeErrorInCorrectParameters);
        return;
    }
    auto nvram_config = NvramConfig::Get();
    auto instance = nvram_config->ForInstance(service_id_);
    instance.set_emergency_mode(in_emergency_mode_);
    NvramConfig::SaveToFile();
  }
  client.SendCommandResponse("OK");
}

void CallService::CallStateUpdate() {
  SendUnsolicitedCommand("RING");
}

/**
 * AT+REMOTECALL=<dir>,<stat>,<mode>,<mpty>,<number>,<num_type>
 *   This command allows to dial a remote voice call with another cuttlefish
 * emulator. If request is successful, the remote emulator can simulate hold on,
 * hang up, reject and so on.
 *
 * e.g. AT+REMOTECALL=4,0,0,6521,129
 *
 * <stat>: integer type (state of the call)
 *       0 active
 *       1 held
 *       2 dialing (MO call)
 *       3 alerting (MO call)
 *       4 incoming (MT call)
 *       5 waiting (MT call)
 * <mode>: integer type
 *       0 voice
 *       1 data
 *       2 fax
 *       3 voice followed by data, voice mode
 *       4 alternating voice/data, voice mode
 *       5 alternating voice/fax, voice mode
 *       6 voice followed by data, data mode
 *       7 alternating voice/data, data mode
 *       8 alternating voice/fax, fax mode
 *       9 unknown
 * <mpty>: integer type
 *       0 call is not one of multiparty (conference) call parties
 *       1 call is one of multiparty (conference) call parties
 * <number>: string here maybe remote port
 * <num_type>: type of address octet in integer format
 *
 * Note: reason should be added to indicate why hang up. Since not realizing
 *       RIL_LAST_CALL_FAIL_CAUSE, delay to be implemented.
 */
void CallService::HandleRemoteCall(const Client& client,
                                   const std::string& command) {
  if (mbim_radio_) {
    // Calls come only from the modem: a call between two simulated devices
    // would be a fake call next to the real ones.
    LOG(WARNING) << "Ignoring simulated remote call while the MBIM modem "
                    "controls calls";
    if (client.Type() == Client::REMOTE) {
      CloseRemoteConnection(client.Id());
    }
    return;
  }
  CommandParser cmd(command);
  cmd.SkipPrefix();

  int state = cmd.GetNextInt();
  int mode = cmd.GetNextInt();
  int mpty = cmd.GetNextInt();
  auto number = cmd.GetNextStr();
  int num_type = cmd.GetNextInt();

  // According to the number to determine whether it is a existing call
  auto iter = active_calls_.begin();
  for (; iter != active_calls_.end(); ++iter) {
    if (iter->second.number == number) {
      break;
    }
  }

  switch (state) {
    case CallStatus::CALL_STATE_ACTIVE: {
      if (iter != active_calls_.end()) {
        iter->second.SetCallActive();
        if (iter->second.timeout_serial != std::nullopt) {
          thread_looper_->CancelSerial(*(iter->second.timeout_serial));
        }
      }
      break;
    }
    case CallStatus::CALL_STATE_HELD:
      if (iter != active_calls_.end()) {
        iter->second.SetCallBackground();
        if (iter->second.timeout_serial != std::nullopt) {
          thread_looper_->CancelSerial(*(iter->second.timeout_serial));
        }
      }
      break;
    case CallStatus::CALL_STATE_HANGUP:
      if (iter != active_calls_.end()) {
        auto client = iter->second.remote_client;
        if (client != std::nullopt) {
          CloseRemoteConnection(*client);
        }
        if (iter->second.timeout_serial != std::nullopt) {
          thread_looper_->CancelSerial(*(iter->second.timeout_serial));
        }
        active_calls_.erase(iter);
      }
      break;
    case CallStatus::CALL_STATE_INCOMING: {
      if (network_service_) {
        if (network_service_->isRadioOff()) {
          VLOG(0) << " radio is off, reject incoming call from: " << number;
          network_service_->CloseRemoteConnection(client.Id());
          return;
        }
      }
      CallStatus call_status(number);
      call_status.is_remote_call = true;
      call_status.is_voice_mode = mode;
      call_status.is_multi_party = mpty;
      call_status.is_mobile_terminated = true;
      call_status.is_international = (num_type == 145);
      call_status.remote_client = client.Id();
      call_status.call_state = CallStatus::CALL_STATE_INCOMING;

      auto index = FindFreeCallIndex();
      active_calls_[index] = call_status;
      break;
    }
    default:  // Unsupported call state
      return;
  }
  thread_looper_->Post(makeSafeCallback(this, &CallService::CallStateUpdate));
}

}  // namespace cuttlefish
