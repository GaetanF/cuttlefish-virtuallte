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

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/client.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_bounded_answers.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_sim_identity.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_task_queue.h"
#include "cuttlefish/host/commands/modem_simulator/thread_looper.h"

namespace cuttlefish {

// The SIM of an MBIM modem, as the SIM commands of the AT channel see it.
//
// It holds the identity the modem reported (SUBSCRIBER_READY_STATUS,
// HOME_PROVIDER, the PIN state), rebuilt on every MbimRadio event and every
// command, with a generation that changes with the SIM. Commands that need
// what is not known yet wait for it, up to MbimBoundedAnswers::kDeadline from
// their arrival, without blocking the looper. The XML profile is never read
// nor written.
//
// The Handle* methods are called by the SIM service on the AT handler thread;
// they answer at once or queue a task on the looper. Everything else runs on
// the looper, except the Published* getters, safe from any thread.
class MbimSimSession {
 public:
  MbimSimSession(ChannelMonitor* channel_monitor, ThreadLooper* thread_looper,
                 std::shared_ptr<MbimRadio> mbim_radio);
  // No task of this session runs after it returns.
  ~MbimSimSession();

  MbimSimSession(const MbimSimSession&) = delete;
  MbimSimSession& operator=(const MbimSimSession&) = delete;

  // AT+CLCK <mode>.
  static constexpr int kClckUnlock = 0;
  static constexpr int kClckLock = 1;
  static constexpr int kClckQuery = 2;

  // The validated HPLMN; empty while unknown.
  std::string PublishedHplmn() const;
  // The number of EF_MSISDN record 1, while the SIM is ready; empty otherwise.
  std::string PublishedMsisdn() const;
  MbimSimStatus PublishedSimStatus() const;

  // +CPIN?
  void HandleSimStatusReq(const Client& client);
  // +CPIN=
  void HandleEnterPin(const Client& client, const std::string& command);
  // +CRSM=
  void HandleSimIo(const Client& client, const std::string& command);
  // +CIMI
  void HandleGetImsi(const Client& client);
  // +CICCID
  void HandleGetIccId(const Client& client);
  // +CLCK=, with its parsed arguments.
  void HandleFacilityLock(const Client& client, const std::string& facility,
                          int mode, const std::string& password);
  // +CPWD=, with its parsed arguments.
  void HandleChangePassword(const Client& client, const std::string& facility,
                            const std::string& old_password,
                            const std::string& new_password);
  // +CPINR=
  void HandleQueryRemainTimes(const Client& client, const std::string& command);
  // +CNUM
  void HandleGetSubscriberNumber(const Client& client);
  // +CSIM, +CEID, +CATR, +CCHO, +CCHC, +CGLA, ^MBAU: no low-level UICC access
  // through MBIM.
  static void RefuseUiccAccess(const Client& client);

 private:
  using MbimAnswer = std::function<std::vector<std::string>()>;
  // What a deferred answer waits for.
  enum class MbimWait {
    kSubscriber,        // the SIM state (SUBSCRIBER_READY_STATUS)
    kSimStatus,         // +CPIN?: the SIM state, and the PIN type if locked
    kSubscriberAnswer,  // the answer to the SUBSCRIBER_READY_STATUS request
    kPinQueryAnswer,    // the answer to the PIN query in flight
    kHomeProvider,      // EF_AD: the SIM state, then the HPLMN
    kOperation,         // its own MBIM request: answered by FinishMbimWaiter
  };
  struct MbimWaiter {
    uint64_t wait_id;
    ClientId client;
    MbimWait wait;
    // The answer when what it waits for is known, or at the deadline.
    MbimAnswer answer;
  };
  void ListenToMbimRadio();
  void QueueMbimTask(std::function<void()> task) {
    mbim_tasks_.Post(std::move(task));
  }
  void HandleMbimEvent(const MbimBackend::Result& result);
  void RebuildMbimIdentity();
  // Returns true when a request is in flight.
  bool RequestMbimSubscriber();
  bool RequestMbimPinQuery();
  bool RequestMbimHomeProvider();
  // Initialized or NotActivated: the SIM has an identity and an HPLMN.
  bool MbimSimUsable() const;
  void OnMbimPinQueryResult(uint64_t generation,
                            const MbimBackend::Result& result);
  void OnMbimSubscriberResult(const MbimBackend::Result& result);
  void OnMbimHomeProviderResult(uint64_t generation,
                                const MbimBackend::Result& result);
  // Answers at once when what |wait| needs is known or cannot become known;
  // otherwise waits for it, up to MbimBoundedAnswers::kDeadline from
  // |received|.
  void AnswerMbimWhenKnown(ClientId client,
                           std::chrono::steady_clock::time_point received,
                           MbimAnswer answer,
                           MbimWait wait = MbimWait::kSubscriber);
  uint64_t AddMbimWaiter(ClientId client,
                         std::chrono::steady_clock::time_point received,
                         MbimWait wait, MbimAnswer answer);
  bool MbimWaiterReady(MbimWait wait, bool subscriber_settled) const;
  // |subscriber_settled|: the SUBSCRIBER_READY_STATUS request has ended.
  void AnswerMbimWaiters(bool subscriber_settled = false);
  void ExpireMbimWaiter(uint64_t wait_id);
  // Answers |wait_id| now, if it is still waiting.
  void FinishMbimWaiter(uint64_t wait_id, std::vector<std::string> answer);
  // Makes |wait_id| wait for |wait| instead; false if it was answered.
  bool RetargetMbimWaiter(uint64_t wait_id, MbimWait wait,
                          std::vector<std::string> answer);

  // PIN operations: each answers its waiter |wait_id|.
  void HandleMbimEnterPin(ClientId client,
                          std::chrono::steady_clock::time_point received,
                          const std::string& args);
  void HandleMbimFacilityLock(ClientId client,
                              std::chrono::steady_clock::time_point received,
                              const std::string& facility, int mode,
                              const std::string& password);
  void HandleMbimChangePassword(ClientId client,
                                std::chrono::steady_clock::time_point received,
                                const std::string& facility,
                                const std::string& old_password,
                                const std::string& new_password);
  std::vector<std::string> MbimRemainingAttemptsAnswer(
      const std::string& type) const;
  void SendMbimPinSet(uint64_t wait_id, MbimBackend::PinRequest request);
  void OnMbimPinSetResult(uint64_t wait_id, uint64_t generation,
                          bool refresh_subscriber,
                          const MbimBackend::Result& result);
  std::vector<std::string> MbimSimStatusAnswer() const;
  std::vector<std::string> MbimCpinAnswer();
  std::vector<std::string> MbimIdentityAnswer(const std::string& value) const;
  std::vector<std::string> MbimImsiAnswer() const;
  std::vector<std::string> MbimIccidAnswer() const;
  std::vector<std::string> MbimCrsmAnswer(const CrsmRequest& request) const;
  void PublishMbimIdentity();

  ChannelMonitor* channel_monitor_;
  std::shared_ptr<MbimRadio> mbim_radio_;
  MbimTaskQueue mbim_tasks_;
  uint64_t mbim_listener_id_ = 0;
  // Looper only.
  MbimSimIdentity mbim_identity_;
  // The telephone numbers of the last SUBSCRIBER_READY_STATUS, as reported:
  // numbers EF_MSISDN cannot hold are logged once per change.
  std::vector<std::string> mbim_reported_numbers_;
  bool mbim_available_ = false;
  // MbimRadio's SIM epoch at the last rebuild: a change is a new identity
  // (and a new generation) even when the IMSI and ICCID are back to the
  // ones seen last.
  uint64_t mbim_sim_epoch_ = 0;
  bool subscriber_in_flight_ = false;
  // The request sent by itself once per generation.
  bool home_provider_requested_ = false;
  // At most one HOME_PROVIDER request, of any generation, is in flight.
  bool home_provider_in_flight_ = false;
  // Why the HPLMN of the current generation is unknown, for the log.
  std::string hplmn_unknown_reason_ = "HOME_PROVIDER has not answered";
  bool pin_query_in_flight_ = false;
  // The PIN query was sent for the current lock of the current identity.
  bool pin_query_requested_ = false;
  // PIN1 mode from the last PIN_LIST of the current identity.
  std::optional<int> mbim_pin1_mode_;
  // The ICCID implied by the last +CPIN? answer; empty after a CME 10.
  std::string mbim_cpin_iccid_;
  uint64_t next_wait_id_ = 1;
  std::vector<MbimWaiter> mbim_waiters_;
  // The validated HPLMN, for PublishedHplmn() callers off the looper.
  mutable std::mutex mbim_operator_mutex_;
  std::string mbim_operator_;
  std::string mbim_msisdn_;                                 // same lock
  MbimSimStatus mbim_sim_status_ = MbimSimStatus::kAbsent;  // same lock
};

}  // namespace cuttlefish
