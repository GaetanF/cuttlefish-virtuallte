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

#include "cuttlefish/host/commands/modem_simulator/data_service.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>

#include "absl/log/log.h"

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/device_config.h"

namespace cuttlefish {

DataService::DataService(int32_t service_id, ChannelMonitor* channel_monitor,
                         ThreadLooper* thread_looper)
    : ModemService(service_id, this->InitializeCommandHandlers(),
                   channel_monitor, thread_looper) {
  InitializeServiceState();
}

DataService::~DataService() {
  mbim_answers_.Close();
  mbim_tasks_.Close();
  if (mbim_radio_ && mbim_listener_id_ != 0) {
    mbim_radio_->RemoveListener(mbim_listener_id_);
  }
  mbim_radio_.reset();
}

void DataService::SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio) {
  mbim_radio_ = std::move(mbim_radio);
  if (!mbim_radio_) {
    return;
  }
  // Session teardown is driven by the modem: CONNECT deactivation, packet
  // service detach, radio off or loss of the MBIM connection.
  mbim_listener_id_ = mbim_radio_->AddListener(
      [this, tasks = mbim_tasks_](const MbimBackend::Result& result) {
        tasks.Post([this, result] { HandleMbimEvent(result); });
      });
}

bool DataService::IsMbimSessionAllowed() const {
  if (!mbim_radio_ || !mbim_radio_->Available()) {
    return false;
  }
  auto radio = mbim_radio_->State();
  auto registration = mbim_radio_->Registration();
  return radio && radio->IsOn() && registration && registration->IsRegistered();
}

std::optional<MbimBackend::IpConfiguration> DataService::MbimIpConfigurationFor(
    int cid) const {
  std::lock_guard lock(pdp_mutex_);
  for (const auto& context : pdp_context_) {
    if (context.cid == cid) {
      return context.mbim_ip;
    }
  }
  return std::nullopt;
}

void DataService::DeactivateFromNetwork(int cid) {
  {
    std::lock_guard lock(pdp_mutex_);
    auto it = std::find_if(pdp_context_.begin(), pdp_context_.end(),
                           [cid](const PDPContext& c) { return c.cid == cid; });
    if (it == pdp_context_.end() || it->state != PDPContext::ACTIVE) {
      return;
    }
    it->state = PDPContext::INACTIVE;
    it->mbim_ip.reset();
    mbim_sessions_.erase(cid);
  }
  LOG(INFO) << "MBIM session for cid " << cid << " released by the modem";
  // 3GPP TS 27.007 10.1.19: network-initiated PDN deactivation. The RIL
  // reacts to any +CGEV by refreshing the data call list.
  SendUnsolicitedCommand("+CGEV: NW PDN DEACT " + std::to_string(cid));
}

void DataService::HandleMbimEvent(const MbimBackend::Result& result) {
  std::vector<int> active;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& context : pdp_context_) {
      if (context.state == PDPContext::ACTIVE) {
        active.push_back(context.cid);
      }
    }
  }
  auto deactivate_all = [&] {
    for (int cid : active) {
      DeactivateFromNetwork(cid);
    }
  };

  switch (result.kind) {
    case MbimBackend::Kind::kRadio:
      if (result.error != MbimBackend::Error::kNone &&
          result.error != MbimBackend::Error::kStale &&
          result.error != MbimBackend::Error::kRejected) {
        deactivate_all();  // the MBIM connection is gone
      } else if (result.state && !result.state->IsOn()) {
        deactivate_all();
      }
      return;
    case MbimBackend::Kind::kPacketService:
      if (result.packet_service &&
          (result.packet_service->state == MbimBackend::PacketServiceDetached ||
           result.packet_service->state ==
               MbimBackend::PacketServiceDetaching)) {
        deactivate_all();
      }
      return;
    case MbimBackend::Kind::kConnect:
      if (result.connect && !result.connect->IsActivated() &&
          result.connect->activation_state !=
              MbimBackend::ActivationStateActivating) {
        for (int cid : active) {
          if (SessionIdForCid(cid) == result.connect->session_id) {
            DeactivateFromNetwork(cid);
          }
        }
      }
      return;
    case MbimBackend::Kind::kIpConfiguration:
      if (result.ip_configuration) {
        std::lock_guard lock(pdp_mutex_);
        for (auto& context : pdp_context_) {
          if (context.state == PDPContext::ACTIVE &&
              SessionIdForCid(context.cid) ==
                  result.ip_configuration->session_id) {
            context.mbim_ip = result.ip_configuration;
          }
        }
      }
      return;
    default:
      return;
  }
}

void DataService::HandleMbimActivateDataCall(const Client& client,
                                             bool activate,
                                             std::vector<int> cids,
                                             bool confirm) {
  {
    std::lock_guard lock(pdp_mutex_);
    if (cids.empty()) {
      // No <cid>: the command applies to every defined context.
      for (const auto& context : pdp_context_) {
        cids.push_back(context.cid);
      }
    }
    for (int cid : cids) {
      bool defined =
          std::any_of(pdp_context_.begin(), pdp_context_.end(),
                      [cid](const PDPContext& c) { return c.cid == cid; });
      if (!defined || cid < 1) {
        client.SendCommandResponse(kCmeErrorInvalidIndex);
        return;
      }
    }
    // Android has now acted on the context it defined: a later
    // AT+CGCONTRDP of it must not connect it (see HandleMbimReadDynamicParam).
    if (last_defined_cid_ &&
        std::find(cids.begin(), cids.end(), *last_defined_cid_) != cids.end()) {
      last_defined_cid_.reset();
    }
  }
  if (activate && !IsMbimSessionAllowed()) {
    client.SendCommandResponse(kCmeErrorNoNetworkService);
    return;
  }
  ContinueMbimActivation(client.Id(), activate, std::move(cids), 0, confirm);
}

MbimBackend::ConnectRequest DataService::ConnectRequestFor(
    const PDPContext& context, bool activate) {
  MbimBackend::ConnectRequest request;
  request.activate = activate;
  request.session_id = SessionIdForCid(context.cid);
  // AT+CGDCONT stores its string parameters verbatim, quotes included.
  auto unquote = [](std::string value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.substr(1, value.size() - 2);
    }
    return value;
  };
  request.access_string = unquote(context.apn);
  const std::string ip_type = unquote(context.conn_types);
  if (ip_type == "IPV6") {
    request.ip_type = MbimBackend::ContextIpTypeIpv6;
  } else if (ip_type == "IPV4V6") {
    request.ip_type = MbimBackend::ContextIpTypeIpv4v6;
  } else {
    request.ip_type = MbimBackend::ContextIpTypeIpv4;
  }
  return request;
}

// Processes cids[next...] one by one, then answers the AT command.
void DataService::ContinueMbimActivation(ClientId client_id, bool activate,
                                         std::vector<int> cids, size_t next,
                                         bool confirm) {
  if (next >= cids.size()) {
    channel_monitor_->SendCommandResponse(client_id, {"OK"});
    return;
  }
  const int cid = cids[next];
  MbimBackend::ConnectRequest request;
  request.activate = activate;
  request.session_id = SessionIdForCid(cid);
  bool already = false;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& context : pdp_context_) {
      if (context.cid != cid) {
        continue;
      }
      already = !confirm && activate == (context.state == PDPContext::ACTIVE);
      request = ConnectRequestFor(context, activate);
    }
  }
  if (already) {
    // Nothing to do for this context. Called inline: this may run inside a
    // looper task, which must not queue and wait for another one.
    ContinueMbimActivation(client_id, activate, std::move(cids), next + 1,
                           confirm);
    return;
  }
  auto backend = mbim_radio_->Backend();
  // Connect results are not fed to MbimRadio::Observe: listeners must only
  // see modem-initiated changes, never the outcome of our own request.
  backend->SetConnect(std::move(request), [this, tasks = mbim_tasks_, client_id,
                                           activate, cids, next, confirm](
                                              MbimBackend::Result result) {
    tasks.Post([this, client_id, activate, cids, next, confirm, result] {
      HandleMbimConnectResult(client_id, activate, cids, next, confirm, result);
    });
  });
}

void DataService::HandleMbimConnectResult(ClientId client_id, bool activate,
                                          std::vector<int> cids, size_t next,
                                          bool confirm,
                                          const MbimBackend::Result& result) {
  const int cid = cids[next];
  const bool answered = result.error == MbimBackend::Error::kNone ||
                        (result.error == MbimBackend::Error::kStale &&
                         result.connect.has_value());
  bool ok = false;
  if (activate && confirm) {
    // Android is told the data call is up: only an established session
    // counts.
    ok = answered && result.connect && result.connect->IsActivated();
  } else if (activate) {
    // An activating session is reported active: the modem only answers
    // ACTIVATING when the network has accepted the request.
    ok = answered && result.connect &&
         (result.connect->IsActivated() ||
          result.connect->activation_state ==
              MbimBackend::ActivationStateActivating);
  } else {
    // Without a modem connection there is no session left to tear down.
    ok = (answered && result.connect && !result.connect->IsActivated()) ||
         result.error == MbimBackend::Error::kUnavailable ||
         result.error == MbimBackend::Error::kFailed ||
         result.error == MbimBackend::Error::kTimeout;
  }
  if (!ok) {
    if (activate && confirm) {
      // The modem has no session: whatever we believed, the context is not
      // active and Android must not see it as such.
      std::lock_guard lock(pdp_mutex_);
      for (auto& context : pdp_context_) {
        if (context.cid == cid) {
          context.state = PDPContext::INACTIVE;
          context.mbim_ip.reset();
        }
      }
    }
    LOG(WARNING) << "MBIM " << (activate ? "activation" : "deactivation")
                 << " of cid " << cid << " failed: " << result.message
                 << " (status " << result.status << ")";
    channel_monitor_->SendCommandResponse(
        client_id,
        {activate ? kCmeErrorNoNetworkService : kCmeErrorOperationNotAllowed});
    return;
  }
  {
    std::lock_guard lock(pdp_mutex_);
    for (auto& context : pdp_context_) {
      if (context.cid == cid) {
        context.state = activate ? PDPContext::ACTIVE : PDPContext::INACTIVE;
        if (!activate) {
          context.mbim_ip.reset();
        }
      }
    }
  }
  if (activate) {
    RequestMbimIpConfiguration(cid);
  }
  ContinueMbimActivation(client_id, activate, std::move(cids), next + 1,
                         confirm);
}

// The modem's addressing is recorded for the host side (routing, SNAT) and
// diagnostics; it is not reported to Android, which keeps the Cuttlefish
// internal addressing. A failure here does not affect the session.
void DataService::RequestMbimIpConfiguration(int cid) {
  mbim_radio_->Backend()->QueryIpConfiguration(
      SessionIdForCid(cid),
      [this, tasks = mbim_tasks_, cid](MbimBackend::Result result) {
        if (!result.ip_configuration) {
          return;
        }
        tasks.Post([this, cid, result] {
          std::lock_guard lock(pdp_mutex_);
          for (auto& context : pdp_context_) {
            if (context.cid == cid && context.state == PDPContext::ACTIVE) {
              context.mbim_ip = result.ip_configuration;
            }
          }
        });
      });
}

void DataService::HandleMbimReadDynamicParam(
    ClientId client_id, std::chrono::steady_clock::time_point received,
    int cid) {
  std::optional<bool> active;  // unset: <cid> is not defined
  bool may_connect = false;
  std::string apn;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& context : pdp_context_) {
      if (context.cid == cid) {
        active = context.state == PDPContext::ACTIVE;
        apn = ConnectRequestFor(context, /*activate=*/true).access_string;
      }
    }
    if (active && last_defined_cid_ == cid) {
      // Consumed, as by ATD*99: the next read of this context is a read.
      may_connect = true;
      last_defined_cid_.reset();
    }
  }
  if (!active || cid < 1) {
    channel_monitor_->SendCommandResponse(client_id, {kCmeErrorInvalidIndex});
    return;
  }
  if (*active) {
    // Established through this path, AT+CGACT or ATD*99; a later release
    // by the modem is tracked by HandleMbimEvent.
    channel_monitor_->SendCommandResponse(client_id, ConfirmMbimSession(cid));
    return;
  }
  if (!IsMbimSessionAllowed()) {
    channel_monitor_->SendCommandResponse(client_id,
                                          {kCmeErrorNoNetworkService});
    return;
  }
  // The HAL accepts +CGCONTRDP or a CME error, and retries a failed setup.
  // At the deadline the context may still be connected by the request in
  // flight: it stays as AT+CGDCONT left it, so that the retry, which defines
  // it again and reads it, finds the session through the CONNECT query.
  auto at_deadline = [this, cid, may_connect] {
    std::lock_guard lock(pdp_mutex_);
    if (may_connect && !last_defined_cid_) {
      last_defined_cid_ = cid;
    }
  };
  const auto answer =
      mbim_answers_.Start(client_id, received, {kCmeErrorUnknown}, at_deadline);
  {
    std::lock_guard lock(pdp_mutex_);
    mbim_setups_[answer] = {cid, apn};
  }
  // The modem may already have this session (e.g. brought up on
  // registration): ask before connecting, so it is never activated twice.
  mbim_radio_->Backend()->QueryConnect(
      SessionIdForCid(cid), [this, tasks = mbim_tasks_, answer, cid,
                             may_connect](MbimBackend::Result result) {
        tasks.Post([this, answer, cid, may_connect, result] {
          HandleMbimSessionQuery(answer, cid, may_connect, result);
        });
      });
}

void DataService::HandleMbimSessionQuery(MbimBoundedAnswers::Id answer, int cid,
                                         bool may_connect,
                                         const MbimBackend::Result& result) {
  if (!mbim_answers_.Pending(answer)) {
    // Answered at the deadline: the setup failed for Android, and its retry
    // queries the session again.
    LOG(INFO) << "MBIM session query for cid " << cid
              << " answered after the deadline: setup not pursued";
    ForgetMbimSetup(answer);
    return;
  }
  const bool answered =
      result.error == MbimBackend::Error::kNone && result.connect.has_value();
  if (answered && result.connect->IsActivated()) {
    // A session this service activated on another APN (a late CONNECT of a
    // setup the HAL gave up, whose cid it then reused) is not this context.
    std::optional<MbimSession> known;
    std::string apn;
    {
      std::lock_guard lock(pdp_mutex_);
      for (const auto& context : pdp_context_) {
        if (context.cid == cid) {
          apn = ConnectRequestFor(context, /*activate=*/true).access_string;
        }
      }
      if (auto it = mbim_sessions_.find(cid); it != mbim_sessions_.end()) {
        known = it->second;
      }
    }
    if (known && (known->releasing || known->apn != apn)) {
      LOG(WARNING) << "MBIM session " << SessionIdForCid(cid) << " is up on "
                   << "another APN than cid " << cid << ": not used";
      if (!known->releasing) {
        ReleaseMbimSession(cid, known->apn);
      }
      mbim_answers_.Finish(answer, {kCmeErrorNoNetworkService});
      ForgetMbimSetup(answer);
      return;
    }
    LOG(INFO) << "MBIM session " << SessionIdForCid(cid)
              << " already active, used for cid " << cid;
    mbim_answers_.Finish(answer, ConfirmMbimSession(cid));
    ForgetMbimSetup(answer);
    return;
  }
  // Some modems answer a query for a session they never opened with
  // CONTEXT_NOT_ACTIVATED rather than a deactivated state.
  const bool inactive =
      (answered && (result.connect->activation_state ==
                        MbimBackend::ActivationStateDeactivated ||
                    result.connect->activation_state ==
                        MbimBackend::ActivationStateUnknown)) ||
      (result.error == MbimBackend::Error::kRejected &&
       result.status == MbimBackend::StatusContextNotActivated);
  if (inactive) {
    std::lock_guard lock(pdp_mutex_);
    mbim_sessions_.erase(cid);
  }
  if (inactive && !may_connect) {
    // Not part of a setup: the context is simply not active, as before.
    mbim_answers_.Finish(answer, {kCmeErrorInvalidIndex});
    ForgetMbimSetup(answer);
    return;
  }
  if (!inactive) {
    // Activating or deactivating: connecting now could activate it twice.
    // Query failures: the session state is unknown. Either way, nothing is
    // confirmed; the RIL retries the setup.
    LOG(WARNING) << "MBIM session for cid " << cid << " not usable: "
                 << (answered
                         ? "activation state " +
                               std::to_string(result.connect->activation_state)
                         : result.message);
    mbim_answers_.Finish(answer, {kCmeErrorNoNetworkService});
    ForgetMbimSetup(answer);
    return;
  }
  std::optional<MbimBackend::ConnectRequest> request;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& context : pdp_context_) {
      if (context.cid == cid) {
        request = ConnectRequestFor(context, /*activate=*/true);
      }
    }
  }
  if (!request) {
    mbim_answers_.Finish(answer, {kCmeErrorInvalidIndex});
    ForgetMbimSetup(answer);
    return;
  }
  const std::string apn = request->access_string;
  mbim_radio_->Backend()->SetConnect(
      std::move(*request), [this, tasks = mbim_tasks_, answer, cid,
                            apn](MbimBackend::Result result) {
        tasks.Post([this, answer, cid, apn, result] {
          HandleMbimSessionConnect(answer, cid, apn, result);
        });
      });
}

void DataService::HandleMbimSessionConnect(MbimBoundedAnswers::Id answer,
                                           int cid, const std::string& apn,
                                           const MbimBackend::Result& result) {
  ForgetMbimSetup(answer);  // its CONNECT is done
  const bool answered = result.error == MbimBackend::Error::kNone ||
                        (result.error == MbimBackend::Error::kStale &&
                         result.connect.has_value());
  // Only an established session is reported: ACTIVATING is not enough.
  if (!answered || !result.connect || !result.connect->IsActivated()) {
    LOG(WARNING) << "MBIM activation of cid " << cid
                 << " failed: " << result.message << " (status "
                 << result.status << ")";
    mbim_answers_.Finish(answer, {kCmeErrorNoNetworkService});
    return;
  }
  {
    std::lock_guard lock(pdp_mutex_);
    mbim_sessions_[cid] = MbimSession{apn};
  }
  if (!mbim_answers_.Pending(answer)) {
    // Android was told the setup failed. A retry of this context already
    // waiting finds the session through its CONNECT query; otherwise nothing
    // will use it, and the HAL may give the cid to another APN.
    if (HasPendingMbimSetup(cid, apn)) {
      LOG(INFO) << "MBIM session for cid " << cid
                << " activated after the deadline, kept for the setup"
                << " waiting for it";
    } else {
      LOG(INFO) << "MBIM session for cid " << cid
                << " activated after the deadline: released";
      ReleaseMbimSession(cid, apn);
    }
    return;
  }
  mbim_answers_.Finish(answer, ConfirmMbimSession(cid));
}

void DataService::ForgetMbimSetup(MbimBoundedAnswers::Id answer) {
  std::lock_guard lock(pdp_mutex_);
  mbim_setups_.erase(answer);
}

size_t DataService::MbimSetupCountForTesting() const {
  std::lock_guard lock(pdp_mutex_);
  return mbim_setups_.size();
}

bool DataService::HasPendingMbimSetup(int cid, const std::string& apn) {
  std::vector<MbimBoundedAnswers::Id> candidates;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& [id, setup] : mbim_setups_) {
      if (setup.first == cid && setup.second == apn) {
        candidates.push_back(id);
      }
    }
  }
  bool pending = false;
  std::vector<MbimBoundedAnswers::Id> stale;
  for (const auto id : candidates) {
    if (mbim_answers_.Pending(id)) {
      pending = true;
    } else {
      stale.push_back(id);
    }
  }
  std::lock_guard lock(pdp_mutex_);
  for (const auto id : stale) {
    mbim_setups_.erase(id);
  }
  return pending;
}

// A new request, never a Cancel(): the session is up on the modem.
void DataService::ReleaseMbimSession(int cid, const std::string& apn) {
  {
    std::lock_guard lock(pdp_mutex_);
    mbim_sessions_[cid] = MbimSession{apn, /*releasing=*/true};
  }
  MbimBackend::ConnectRequest request;
  request.activate = false;
  request.session_id = SessionIdForCid(cid);
  request.access_string = apn;
  mbim_radio_->Backend()->SetConnect(
      std::move(request),
      [this, tasks = mbim_tasks_, cid](MbimBackend::Result result) {
        tasks.Post([this, cid, result] {
          std::lock_guard lock(pdp_mutex_);
          auto it = mbim_sessions_.find(cid);
          if (it == mbim_sessions_.end() || !it->second.releasing) {
            return;
          }
          if (result.error == MbimBackend::Error::kNone) {
            mbim_sessions_.erase(it);
          } else {
            LOG(WARNING) << "MBIM release of the session of cid " << cid
                         << " failed: " << result.message;
            it->second.releasing = false;  // the next setup tries again
          }
        });
      });
}

std::vector<std::string> DataService::ConfirmMbimSession(int cid) {
  std::optional<std::string> line;
  bool newly_active = false;
  {
    std::lock_guard lock(pdp_mutex_);
    for (auto& context : pdp_context_) {
      if (context.cid == cid) {
        newly_active = context.state != PDPContext::ACTIVE;
        context.state = PDPContext::ACTIVE;
      }
    }
    line = DynamicParamLine(cid);
  }
  if (!line) {
    return {kCmeErrorInvalidIndex};
  }
  if (newly_active) {
    RequestMbimIpConfiguration(cid);
  }
  return {*line, "OK"};
}

std::optional<std::string> DataService::DynamicParamLine(int cid) const {
  for (const auto& context : pdp_context_) {
    if (context.cid == cid && context.state == PDPContext::ACTIVE) {
      std::stringstream ss;
      ss << "+CGCONTRDP: " << context.cid << ",5," << context.apn << ","
         << context.addresses << "," << context.gateways << ","
         << context.dnses;
      return ss.str();
    }
  }
  return std::nullopt;
}

std::vector<CommandHandler> DataService::InitializeCommandHandlers() {
  std::vector<CommandHandler> command_handlers = {
      CommandHandler("+CGACT=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleActivateDataCall(client, cmd);
                     }),
      CommandHandler("+CGACT?",
                     [this](const Client& client) {
                       this->HandleQueryDataCallList(client);
                     }),
      CommandHandler("+CGDCONT=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandlePDPContext(client, cmd);
                     }),
      CommandHandler("+CGDCONT?",
                     [this](const Client& client) {
                       this->HandleQueryPDPContextList(client);
                     }),
      CommandHandler("+CGQREQ=1",
                     [this](const Client& client) {
                       this->HandleCommandDefaultSupported(client);
                     }),
      CommandHandler("+CGQMIN=1",
                     [this](const Client& client) {
                       this->HandleCommandDefaultSupported(client);
                     }),
      CommandHandler("+CGEREP=1,0",
                     [this](const Client& client) {
                       this->HandleCommandDefaultSupported(client);
                     }),
      CommandHandler("+CGDATA",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleEnterDataState(client, cmd);
                     }),
      CommandHandler("D*99***1#",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleDialData(client, cmd);
                     }),
      CommandHandler("+CGCONTRDP",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleReadDynamicParam(client, cmd);
                     }),
  };
  return (command_handlers);
}

void DataService::InitializeServiceState() {
  // Initialize data connection config
}

/**
 * AT+CGACT
 *   The execution command is used to activate or deactivate the specified PDP
 * context(s).
 *
 * Command                            Possible response(s)
 * +CGACT=[<state>[,<cid>              OK
 *        [,<cid>[,...]]]]             +CME ERROR: <err>
 * +CGACT?                             [+CGACT: <cid>,<state>]
 *                                     [<CR><LF>+CGACT: <cid>,<state>[...]]
 * <state>: integer type; indicates the state of PDP context activation.
 *       0: deactivated
 *       1: activated
 * <cid>: (PDP Context Identifier) integer(1~15), specifies the PDP context ID.
 *
 * see RIL_REQUEST_SETUP_DATA_CALL in RIL
 */
void DataService::HandleActivateDataCall(const Client& client,
                                         const std::string& command) {
  if (!mbim_radio_) {
    client.SendCommandResponse("OK");
    return;
  }
  CommandParser cmd(command);
  cmd.SkipPrefix();
  const int state = cmd.GetNextInt();
  if (state != 0 && state != 1) {
    client.SendCommandResponse(kCmeErrorInCorrectParameters);
    return;
  }
  std::vector<int> cids;
  while (!cmd->empty()) {
    cids.push_back(cmd.GetNextInt());
  }
  HandleMbimActivateDataCall(client, state == 1, std::move(cids));
}

/**
 * see AT+CGACT
 */
void DataService::HandleQueryDataCallList(const Client& client) {
  std::vector<std::string> responses;
  std::lock_guard lock(pdp_mutex_);

  if (mbim_radio_) {
    // Every defined context, in cid order, with the 27.007 state (1
    // activated, 0 deactivated). The reference RIL reads line k as cid k+1
    // (it fails a setup when cid > number of lines) and forwards <state> as
    // the link status, where 0 means "PDN inactive" to Android: listing only
    // active contexts would break setups once the RIL skipped a cid, and
    // the legacy "0 = active" encoding would tear down live sessions.
    std::vector<const PDPContext*> contexts;
    for (const auto& context : pdp_context_) {
      contexts.push_back(&context);
    }
    std::sort(contexts.begin(), contexts.end(),
              [](const PDPContext* a, const PDPContext* b) {
                return a->cid < b->cid;
              });
    for (const auto* context : contexts) {
      responses.push_back("+CGACT: " + std::to_string(context->cid) + "," +
                          (context->state == PDPContext::ACTIVE ? "1" : "0"));
    }
    responses.push_back("OK");
    client.SendCommandResponse(responses);
    return;
  }

  std::stringstream ss;
  for (auto iter = pdp_context_.begin(); iter != pdp_context_.end(); ++iter) {
    if (iter->state == PDPContext::ACTIVE) {
      ss.clear();
      ss << "+CGACT: " << iter->cid << "," << iter->state;
      responses.push_back(ss.str());
      ss.str("");
    }
  }
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/**
 * AT+CGDCONT
 *   The set command specifies PDP context parameter values for a PDP context
 * identified by the (local) context identification parameter, <cid>.
 *
 * Command                            Possible response(s)
 * +CGDCONT=[<cid>[,<PDP_type>[,<APN>  OK
 * [,<PDP_addr>[,<d_comp> [,<h_comp>]  +CME ERROR: <err>
 * ]]]]]
 * +CGDCONT?                           +CGDCONT: <cid>,<pdp_type>,<APN>,
 *                                     <pdp_addr>,<d_comp>,<h_comp><CR><LF>
 *                                     [+CGDCONT: <cid>,<pdp_type>,<APN>,
 *                                     <pdp_addr>,<d_comp>,<h_comp><CR><LF>[...]]
 *                                     OK
 * <cid>: see AT+CGACT
 * <PDP_type>: string type; specifies the type of packet data protocol.
 *             Value: X.25, IP, IPV6, IPV4V6, OSPIH, PPP, Non-IP,Ethernet
 * <APN>: string type; a logical name that is used to select the GGSN or the
 *        external packet data network.If the value is null or omitted, then
 *        the subscription value will be requested
 * <PDP_addr>: string type; identifies the MT in the address space applicable
 *             to the PDP
 * <d_comp>: integer type; controls PDP data compression
 * <h_comp>: integer type; controls PDP header compression
 *
 * see RIL_REQUEST_SETUP_DATA_CALL in RIL
 */
void DataService::HandlePDPContext(const Client& client,
                                   const std::string& command) {
  CommandParser cmd(command);
  cmd.SkipPrefix(); /* skip +CGDCONT= */
  int cid = cmd.GetNextInt();

  std::string ip_type(cmd.GetNextStr(','));
  std::string apn(cmd.GetNextStr(','));

  auto address = cuttlefish::modem::DeviceConfig::ril_address_and_prefix();
  auto dnses = cuttlefish::modem::DeviceConfig::ril_dns();
  auto gateways = cuttlefish::modem::DeviceConfig::ril_gateway();

  // Without MBIM a defined context is immediately usable. With MBIM it only
  // becomes active once the modem has connected the session (AT+CGACT).
  PDPContext pdp_context = {
      cid,         mbim_radio_ ? PDPContext::INACTIVE : PDPContext::ACTIVE,
      ip_type,  // IPV4 or IPV6 or IPV4V6
      apn,         address,
      dnses,       gateways,
      std::nullopt};

  std::lock_guard lock(pdp_mutex_);
  // check cid
  auto iter = pdp_context_.begin();
  for (; iter != pdp_context_.end(); ++iter) {
    if (pdp_context.cid == iter->cid) {
      if (mbim_radio_) {
        // Redefining a context does not tear down its MBIM session.
        pdp_context.state = iter->state;
        pdp_context.mbim_ip = iter->mbim_ip;
      }
      *iter = pdp_context;
      break;
    }
  }

  if (iter == pdp_context_.end()) {
    pdp_context_.push_back(pdp_context);
  }
  last_defined_cid_ = cid;

  client.SendCommandResponse("OK");
}

/**
 * see AT+CGDCONT above
 */
void DataService::HandleQueryPDPContextList(const Client& client) {
  std::vector<std::string> responses;
  std::lock_guard lock(pdp_mutex_);

  std::stringstream ss;
  for (auto it = pdp_context_.begin(); it != pdp_context_.end(); ++it) {
    std::stringstream ss;
    ss << "+CGDCONT: " << it->cid << "," << it->conn_types << "," << it->apn
       << "," << it->addresses << ",0,0";
    responses.push_back(ss.str());
  }
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/**
 * AT+CGDATA
 *   The execution command causes the MT to perform whatever actions are
 * necessary to establish communication between the TE and the network using
 * one or more Packet Domain PDP types.
 *
 * Command                            Possible response(s)
 * +CGDATA[=<L2P>[,[,<cid>             CONNECT
 *          [,...]]]]                  ERROR
 *                                     +CME ERROR: <err>
 *
 * <L2P>: string type; indicates the layer 2 protocol to be used between the
 *        TE and MT NULL  none, for PDP type OSP:IHOSS (Obsolete)
 *        value: PPP, PAD, X25, M-xxxx
 * <cid>: see AT+CGACT
 *
 * see RIL_REQUEST_SETUP_DATA_CALL in RIL
 */
void DataService::HandleEnterDataState(const Client& client,
                                       const std::string& command) {
  std::string response;

  CommandParser cmd(command);
  cmd.SkipPrefix();
  cmd.SkipComma();
  int cid = cmd.GetNextInt();

  std::lock_guard lock(pdp_mutex_);
  // Check cid
  auto iter = pdp_context_.begin();
  for (; iter != pdp_context_.end(); ++iter) {
    if (cid == iter->cid && iter->state == PDPContext::ACTIVE) {
      response = "CONNECT";
      break;
    }
  }

  if (iter == pdp_context_.end()) {
    response = "ERROR";
  }

  client.SendCommandResponse(response);
}

/**
 * ATD*99***<cid>#
 *   Enters the data state for <cid> (3GPP TS 27.007 10.2.1.1), activating
 * the PDP context if needed. It is how the reference RIL starts a data call
 * (RIL_REQUEST_SETUP_DATA_CALL): AT+CGDCONT=<cid>,..., then ATD*99***1#,
 * then AT+CGACT? and AT+CGCONTRDP=<cid>. Its only AT+CGACT is AT+CGACT=1,0,
 * for the never defined cid 0, and it always dials cid 1.
 *
 * Without MBIM this answers OK, as before. With MBIM the context the RIL
 * just defined is connected, and the answer is OK only once the modem
 * reports the session activated: otherwise the RIL fails the setup and
 * Android never sees the data call as established.
 */
void DataService::HandleDialData(const Client& client,
                                 const std::string& command) {
  if (!mbim_radio_) {
    client.SendCommandResponse("OK");
    return;
  }
  int cid = 1;
  {
    std::lock_guard lock(pdp_mutex_);
    if (last_defined_cid_) {
      cid = *last_defined_cid_;
    } else {
      // ATD*99***<cid>#
      auto hash = command.rfind('#');
      auto stars = command.rfind("***");
      if (stars != std::string::npos && hash != std::string::npos &&
          hash > stars + 3) {
        cid = std::atoi(command.substr(stars + 3, hash - stars - 3).c_str());
      }
    }
    last_defined_cid_.reset();
  }
  HandleMbimActivateDataCall(client, /*activate=*/true, {cid},
                             /*confirm=*/true);
}

/**
 * AT+CGCONTRDP
 *   The execution command returns the relevant information for an active non
 * secondary PDP context with the context identifier <cid>.
 *
 * Command                          Possible response(s)
 * +CGCONTRDP[=<cid>]               [+CGCONTRDP: <cid>,<bearer_id>,<apn>
 *                                  [,<local_addr and subnet_mask>[,<gw_addr>
 *                                  [,<DNS_prim_addr>[<DNS_sec_addr>[...]]]]]]
 *                                  [<CR><LF>+CGCONTRDP: <cid>,<bearer_id>,<apn>
 *                                  [,<local_addr and subnet_mask>[,<gw_addr>
 *                                  [,<DNS_prim_addr>[<DNS_sec_addr>[...]]]]]]
 *
 * <cid>: see AT+CGACT
 * <bearer_id>: integer type; identifies the bearer, i.e. the EPS bearer and
 *              the NSAPI.
 * <local_addr and subnet_mask>: string type; shows the IP address and subnet
 *                               mask of the MT.
 * <gw_addr>: string type; shows the Gateway Address of the MT. The string is
 *            given as dot-separated numeric (0-255) parameters.
 * <DNS_prim_addr>: string type; shows the IP address of the primary DNS server.
 * <DNS_sec_addr>: string type; shows the IP address of the secondary DNS
 * server.
 *
 *
 * see RIL_REQUEST_SETUP_DATA_CALL in RIL
 */
void DataService::HandleReadDynamicParam(const Client& client,
                                         const std::string& command) {
  const auto received = std::chrono::steady_clock::now();
  std::vector<std::string> responses;

  CommandParser cmd(command);
  cmd.SkipPrefix(); /* skip prefix AT+CGCONTRDP= */

  int cid = cmd.GetNextInt();
  if (mbim_radio_) {
    HandleMbimReadDynamicParam(client.Id(), received, cid);
    return;
  }
  std::unique_lock lock(pdp_mutex_);
  auto line = DynamicParamLine(cid);
  if (!line) {
    responses.push_back(kCmeErrorInvalidIndex);  // number
  } else {
    responses.push_back(*line);
    responses.push_back("OK");
  }

  client.SendCommandResponse(responses);
}

void DataService::sendOnePhysChanCfgUpdate(int status, int bandwidth, int rat,
                                           int freq, int id) {
  std::stringstream ss;
  ss << "%CGFPCCFG: " << status << "," << bandwidth << "," << rat << "," << freq
     << "," << id;
  SendUnsolicitedCommand(ss.str());
}

void DataService::onUpdatePhysicalChannelconfigs(int modem_tech, int freq,
                                                 int cellBandwidthDownlink) {
  updatePhysicalChannelconfigs(modem_tech, freq, cellBandwidthDownlink, 3);
}

void DataService::updatePhysicalChannelconfigs(int modem_tech, int freq,
                                               int cellBandwidthDownlink,
                                               int count) {
  if (count <= 0) {
    return;
  }

  const int PRIMARY_SERVING = 1;
  const int SECONDARY_SERVING = 2;

  std::vector<int> active;
  {
    std::lock_guard lock(pdp_mutex_);
    for (const auto& iter : pdp_context_) {
      if (iter.state == PDPContext::ACTIVE) {
        active.push_back(iter.cid);
      }
    }
  }
  for (int cid : active) {
    sendOnePhysChanCfgUpdate(PRIMARY_SERVING, cellBandwidthDownlink, modem_tech,
                             freq, cid);
    sendOnePhysChanCfgUpdate(SECONDARY_SERVING, cellBandwidthDownlink,
                             modem_tech, freq, cid);
  }

  // call again after 1 sec delay
  count--;
  thread_looper_->Post(
      makeSafeCallback(this, &DataService::updatePhysicalChannelconfigs,
                       modem_tech, freq, cellBandwidthDownlink, count),
      std::chrono::seconds(1));
}

}  // namespace cuttlefish
