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

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_bounded_answers.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_task_queue.h"
#include "cuttlefish/host/commands/modem_simulator/modem_service.h"

namespace cuttlefish {

class DataService : public ModemService,
                    public std::enable_shared_from_this<DataService> {
 public:
  DataService(int32_t service_id, ChannelMonitor* channel_monitor,
              ThreadLooper* thread_looper);
  ~DataService();

  DataService(const DataService&) = delete;
  DataService& operator=(const DataService&) = delete;

  // Attach the MBIM radio once it exists. When set, data session activation
  // and state are driven by MBIM instead of the simulated static state.
  void SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio);

  void HandleActivateDataCall(const Client& client, const std::string& command);
  void HandleQueryDataCallList(const Client& client);
  void HandlePDPContext(const Client& client, const std::string& command);
  void HandleQueryPDPContextList(const Client& client);
  void HandleEnterDataState(const Client& client, const std::string& command);
  void HandleReadDynamicParam(const Client& client, const std::string& command);
  // ATD*99***<cid>#: how the reference RIL starts a data call.
  void HandleDialData(const Client& client, const std::string& command);

  void onUpdatePhysicalChannelconfigs(int modem_tech, int freq,
                                      int cellBandwidthDownlink);

  // Test/observability hook: the real MBIM IP configuration of a session, if
  // any has been received from the modem (never reported to Android).
  std::optional<cuttlefish::MbimBackend::IpConfiguration>
  MbimIpConfigurationFor(int cid) const;
  // AT+CGCONTRDP setups this service still tracks.
  size_t MbimSetupCountForTesting() const;

 private:
  std::vector<CommandHandler> InitializeCommandHandlers();
  void InitializeServiceState();
  void sendOnePhysChanCfgUpdate(int status, int bandwidth, int rat, int freq,
                                int id);
  void updatePhysicalChannelconfigs(int modem_tech, int freq,
                                    int cellBandwidthDownlink, int count);

  // A PDP context <cid> maps to the MBIM session <cid - 1>, so the default
  // context (cid 1) uses MBIM session 0, the one carried by the host's
  // primary wwan interface. Android keeps the Cuttlefish internal addressing;
  // the modem's IP configuration is only recorded (routing and SNAT to the
  // modem interface happen on the host).
  struct PDPContext {
    enum CidState { ACTIVE, INACTIVE };

    int cid;
    CidState state;
    std::string conn_types;
    std::string apn;
    std::string addresses;
    std::string dnses;
    std::string gateways;
    // MBIM only: the modem's IP configuration for the session, if known.
    std::optional<MbimBackend::IpConfiguration> mbim_ip;
  };

  // Callbacks the backend may run after destruction capture a copy of
  // mbim_tasks_ rather than calling this.
  void QueueMbimTask(std::function<void()> task) {
    mbim_tasks_.Post(std::move(task));
  }

  static MbimBackend::ConnectRequest ConnectRequestFor(
      const PDPContext& context, bool activate);
  static uint32_t SessionIdForCid(int cid) {
    return static_cast<uint32_t>(cid - 1);
  }
  // |confirm|: send CONNECT even for a context believed to be in the
  // requested state, so the answer reflects the modem's actual session.
  void HandleMbimActivateDataCall(const Client& client, bool activate,
                                  std::vector<int> cids, bool confirm = false);
  void ContinueMbimActivation(ClientId client_id, bool activate,
                              std::vector<int> cids, size_t next, bool confirm);
  void HandleMbimConnectResult(ClientId client_id, bool activate,
                               std::vector<int> cids, size_t next, bool confirm,
                               const MbimBackend::Result& result);
  void RequestMbimIpConfiguration(int cid);
  // AT+CGCONTRDP=<cid> for a defined context not known to be active.
  // Reconciles the context with the modem's session (CONNECT query) and
  // answers only for a session the modem reports activated. The Android 17
  // RIL sets up a data call with AT+CGDCONT then AT+CGCONTRDP, without
  // AT+CGACT or ATD*99: only right after AT+CGDCONT=<cid> is a session the
  // modem does not have connected (|may_connect|), so that reading a
  // context released by Android or the network never brings it back.
  // The answer waits for the modem at most MbimBoundedAnswers::kDeadline
  // after |received|: then +CME ERROR: 100, and the setup is not pursued.
  void HandleMbimReadDynamicParam(
      ClientId client_id, std::chrono::steady_clock::time_point received,
      int cid);
  void HandleMbimSessionQuery(MbimBoundedAnswers::Id answer, int cid,
                              bool may_connect,
                              const MbimBackend::Result& result);
  void HandleMbimSessionConnect(MbimBoundedAnswers::Id answer, int cid,
                                const std::string& apn,
                                const MbimBackend::Result& result);
  // Whether an AT+CGCONTRDP of <cid> on <apn> still waits for the modem.
  bool HasPendingMbimSetup(int cid, const std::string& apn);
  // Stops tracking setup |answer|: answered, and its CONNECT, if any, done.
  void ForgetMbimSetup(MbimBoundedAnswers::Id answer);
  // Deactivates the session of <cid>, which this service activated on
  // <apn>, with a new CONNECT request.
  void ReleaseMbimSession(int cid, const std::string& apn);
  // Marks <cid> active and fetches its IP configuration. Returns the answer
  // to AT+CGCONTRDP, with the Cuttlefish internal addressing.
  std::vector<std::string> ConfirmMbimSession(int cid);
  // The +CGCONTRDP line of an active context. Requires pdp_mutex_.
  std::optional<std::string> DynamicParamLine(int cid) const;
  void HandleMbimEvent(const MbimBackend::Result& result);
  // Marks the context inactive and tells Android, if it was active.
  void DeactivateFromNetwork(int cid);
  bool IsMbimSessionAllowed() const;

  // Guards pdp_context_: AT handlers, the looper and MBIM callbacks all
  // access it.
  std::vector<PDPContext> pdp_context_;
  // The context defined by the last AT+CGDCONT=: the reference RIL defines
  // the context it sets up right before dialing, and always dials cid 1.
  std::optional<int> last_defined_cid_;
  // AT+CGCONTRDP setups started, by answer: cid and APN. Guarded by
  // pdp_mutex_; an entry whose answer was sent is stale.
  std::map<MbimBoundedAnswers::Id, std::pair<int, std::string>> mbim_setups_;
  // Sessions this service activated through AT+CGCONTRDP: cid to APN, and
  // whether a deactivation was sent. Guarded by pdp_mutex_.
  struct MbimSession {
    std::string apn;
    bool releasing = false;
  };
  std::map<int, MbimSession> mbim_sessions_;
  mutable std::mutex pdp_mutex_;

  std::shared_ptr<MbimRadio> mbim_radio_;
  MbimTaskQueue mbim_tasks_{thread_looper_};
  MbimBoundedAnswers mbim_answers_{channel_monitor_, thread_looper_};
  uint64_t mbim_listener_id_ = 0;
};

}  // namespace cuttlefish
