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

#include "cuttlefish/host/commands/modem_simulator/mbim_sim_session.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <utility>

#include "absl/log/log.h"

#include "cuttlefish/host/commands/modem_simulator/modem_service.h"

namespace cuttlefish {
namespace {

std::string Unquote(std::string value) {
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    return value.substr(1, value.size() - 2);
  }
  return value;
}

// The answer to a refused PIN or PIN_LIST request.
std::string MbimPinErrorAnswer(const MbimBackend::Result& result) {
  if (result.error == MbimBackend::Error::kRejected &&
      result.status == MbimBackend::StatusNoDeviceSupport) {
    return ModemService::kCmeErrorOperationNotSupported;
  }
  return ModemService::kCmeErrorUnknown;
}

}  // namespace

MbimSimSession::MbimSimSession(ChannelMonitor* channel_monitor,
                               ThreadLooper* thread_looper,
                               std::shared_ptr<MbimRadio> mbim_radio)
    : channel_monitor_(channel_monitor),
      mbim_radio_(std::move(mbim_radio)),
      mbim_tasks_(thread_looper) {
  ListenToMbimRadio();
}

MbimSimSession::~MbimSimSession() {
  mbim_tasks_.Close();
  if (mbim_radio_ && mbim_listener_id_ != 0) {
    mbim_radio_->RemoveListener(mbim_listener_id_);
  }
  mbim_radio_.reset();
}

void MbimSimSession::ListenToMbimRadio() {
  mbim_listener_id_ = mbim_radio_->AddListener(
      [this, tasks = mbim_tasks_](const MbimBackend::Result& result) {
        tasks.Post([this, result] { HandleMbimEvent(result); });
      });
}

std::string MbimSimSession::PublishedHplmn() const {
  std::lock_guard lock(mbim_operator_mutex_);
  return mbim_operator_;
}

std::string MbimSimSession::PublishedMsisdn() const {
  std::lock_guard lock(mbim_operator_mutex_);
  return mbim_msisdn_;
}

MbimSimStatus MbimSimSession::PublishedSimStatus() const {
  std::lock_guard lock(mbim_operator_mutex_);
  return mbim_sim_status_;
}

// +CPIN?
void MbimSimSession::HandleSimStatusReq(const Client& client) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask([this, client_id = client.Id(), received] {
    AnswerMbimWhenKnown(
        client_id, received, [this] { return MbimCpinAnswer(); },
        MbimWait::kSimStatus);
  });
}

// +CPIN=
void MbimSimSession::HandleEnterPin(const Client& client,
                                    const std::string& command) {
  const auto received = std::chrono::steady_clock::now();
  CommandParser cmd(command);
  cmd.SkipPrefix();  // skip "AT+CPIN="
  QueueMbimTask(
      [this, client_id = client.Id(), received, args = std::string(*cmd)] {
        HandleMbimEnterPin(client_id, received, args);
      });
}

// +CIMI
void MbimSimSession::HandleGetImsi(const Client& client) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask([this, client_id = client.Id(), received] {
    AnswerMbimWhenKnown(client_id, received,
                        [this] { return MbimImsiAnswer(); });
  });
}

// +CICCID
void MbimSimSession::HandleGetIccId(const Client& client) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask([this, client_id = client.Id(), received] {
    AnswerMbimWhenKnown(client_id, received,
                        [this] { return MbimIccidAnswer(); });
  });
}

// +CLCK=
void MbimSimSession::HandleFacilityLock(const Client& client,
                                        const std::string& facility, int mode,
                                        const std::string& password) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask(
      [this, client_id = client.Id(), received, facility, mode, password] {
        HandleMbimFacilityLock(client_id, received, facility, mode, password);
      });
}

// +CPWD=
void MbimSimSession::HandleChangePassword(const Client& client,
                                          const std::string& facility,
                                          const std::string& old_password,
                                          const std::string& new_password) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask([this, client_id = client.Id(), received, facility,
                 old_password, new_password] {
    HandleMbimChangePassword(client_id, received, facility, old_password,
                             new_password);
  });
}

// +CPINR=: never blocks. The cached counters, then a PIN query for the next
// time.
void MbimSimSession::HandleQueryRemainTimes(const Client& client,
                                            const std::string& command) {
  CommandParser cmd(command);
  cmd.SkipPrefix();
  std::string type(*cmd);
  if (type.find('"') != std::string::npos) {
    type = std::string(cmd.GetNextStr());
  }
  QueueMbimTask([this, client_id = client.Id(), type] {
    RebuildMbimIdentity();
    channel_monitor_->SendCommandResponse(client_id,
                                          MbimRemainingAttemptsAnswer(type));
    RequestMbimPinQuery();
  });
}

// AT+CNUM: the numbers of EF_MSISDN, once the SIM state is known.
void MbimSimSession::HandleGetSubscriberNumber(const Client& client) {
  const auto received = std::chrono::steady_clock::now();
  QueueMbimTask([this, client_id = client.Id(), received] {
    AnswerMbimWhenKnown(
        client_id, received, [this] { return CnumAnswer(mbim_identity_); },
        MbimWait::kSimStatus);
  });
}

void MbimSimSession::RefuseUiccAccess(const Client& client) {
  client.SendCommandResponse(ModemService::kCmeErrorOperationNotSupported);
}

void MbimSimSession::HandleMbimEvent(const MbimBackend::Result& result) {
  RebuildMbimIdentity();
  if (result.kind == MbimBackend::Kind::kSubscriber &&
      result.error == MbimBackend::Error::kFailed) {
    // A malformed SUBSCRIBER_READY_STATUS indication: ask again.
    RequestMbimSubscriber();
  }
}

// Rebuilds the identity from what MbimRadio knows, then moves the cycle
// forward: first SUBSCRIBER_READY_STATUS once the modem is up, HOME_PROVIDER
// once per identity (a read of EF_AD asks again while it is unknown), answers
// to the commands waiting for the SIM state.
void MbimSimSession::RebuildMbimIdentity() {
  const auto sim = mbim_radio_->Sim();
  const bool available = sim.available;
  const bool became_available = available && !mbim_available_;
  const bool lost = !available && mbim_available_;
  mbim_available_ = available;

  MbimSimIdentity next;
  next.generation = mbim_identity_.generation;
  const auto& status = available ? sim.subscriber : std::nullopt;
  // Another SIM, or a loss, went through the cache since the last rebuild:
  // answers asked for the identity seen then (HOME_PROVIDER, PIN) may be
  // about another SIM.
  const bool sim_replaced = sim.sim_epoch != mbim_sim_epoch_;
  mbim_sim_epoch_ = sim.sim_epoch;
  if (status) {
    next.ready_state = status->ready_state;
    next.imsi = status->subscriber_id;
    next.iccid = status->sim_iccid;
    next.msisdns = StoredMsisdns(status->telephone_numbers);
    if (status->telephone_numbers != mbim_reported_numbers_) {
      mbim_reported_numbers_ = status->telephone_numbers;
      for (size_t i = 0; i < mbim_reported_numbers_.size(); ++i) {
        if (StoredMsisdns({mbim_reported_numbers_[i]}).empty()) {
          // Not the number itself: it is the subscriber's.
          LOG(WARNING) << "MBIM telephone number " << i + 1 << " of "
                       << mbim_reported_numbers_.size() << " ("
                       << mbim_reported_numbers_[i].size()
                       << " characters) is not up to 20 digits, '*' or "
                          "'#' with an optional leading '+': left out of "
                          "EF_MSISDN and +CNUM";
        }
      }
    }
  }
  const bool locked = next.ready_state &&
                      *next.ready_state == MbimBackend::ReadyStateDeviceLocked;
  const bool was_locked =
      mbim_identity_.ready_state &&
      *mbim_identity_.ready_state == MbimBackend::ReadyStateDeviceLocked;
  if (lost || sim_replaced || next.imsi != mbim_identity_.imsi ||
      next.iccid != mbim_identity_.iccid) {
    ++next.generation;
    home_provider_requested_ = false;
    hplmn_unknown_reason_ = "HOME_PROVIDER has not answered";
    pin_query_requested_ = false;
    mbim_pin1_mode_.reset();
  } else {
    next.hplmn = mbim_identity_.hplmn;
    if (locked && !was_locked) {
      // A new lock: the PIN it asks for is read again.
      pin_query_requested_ = false;
    } else {
      next.pin = mbim_identity_.pin;
    }
  }
  mbim_identity_ = std::move(next);
  PublishMbimIdentity();

  // Read the SIM when the modem comes up, or when a loss this service did not
  // see (the radio is already back) emptied the cache.
  if (available && !mbim_identity_.ready_state &&
      (became_available || sim_replaced)) {
    RequestMbimSubscriber();
  }
  if (available && MbimSimUsable() && !home_provider_requested_ &&
      !home_provider_in_flight_) {
    // Once per identity. A request still out for an older identity is
    // answered first; its answer brings the service back here.
    home_provider_requested_ = RequestMbimHomeProvider();
  }
  auto backend = mbim_radio_->Backend();
  if (backend && available && locked && !mbim_identity_.pin &&
      !pin_query_requested_) {
    // DeviceLocked: which PIN the SIM waits for. Once per lock: a refusal
    // leaves it unknown until a command asks again.
    pin_query_requested_ = true;
    RequestMbimPinQuery();
  }
  AnswerMbimWaiters();
}

bool MbimSimSession::RequestMbimSubscriber() {
  if (subscriber_in_flight_) {
    return true;
  }
  if (!mbim_radio_->Available()) {
    return false;
  }
  auto backend = mbim_radio_->Backend();
  if (!backend) {
    return false;
  }
  // Never cancelled: a late answer still updates the cache.
  subscriber_in_flight_ = true;
  backend->QuerySubscriberReadyStatus(
      [this, tasks = mbim_tasks_](MbimBackend::Result result) {
        tasks.Post([this, result] { OnMbimSubscriberResult(result); });
      });
  return true;
}

// At most one PIN query in flight. Never cancelled: cancelling an active
// request of the SIM lane drops the modem.
bool MbimSimSession::RequestMbimPinQuery() {
  if (pin_query_in_flight_) {
    return true;
  }
  if (!mbim_radio_->Available()) {
    return false;
  }
  auto backend = mbim_radio_->Backend();
  if (!backend) {
    return false;
  }
  pin_query_in_flight_ = true;
  const uint64_t generation = mbim_identity_.generation;
  MbimBackend::PinRequest request;
  request.op = MbimBackend::PinOp::kQuery;
  backend->Pin(std::move(request), [this, tasks = mbim_tasks_,
                                    generation](MbimBackend::Result result) {
    tasks.Post([this, generation, result] {
      OnMbimPinQueryResult(generation, result);
    });
  });
  return true;
}

// At most one HOME_PROVIDER request in flight. Never cancelled, as above.
bool MbimSimSession::RequestMbimHomeProvider() {
  if (home_provider_in_flight_) {
    return true;
  }
  if (!mbim_radio_->Available()) {
    return false;
  }
  auto backend = mbim_radio_->Backend();
  if (!backend) {
    return false;
  }
  home_provider_in_flight_ = true;
  const uint64_t generation = mbim_identity_.generation;
  backend->QueryHomeProvider(
      [this, tasks = mbim_tasks_, generation](MbimBackend::Result result) {
        tasks.Post([this, generation, result] {
          OnMbimHomeProviderResult(generation, result);
        });
      });
  return true;
}

bool MbimSimSession::MbimSimUsable() const {
  const auto& state = mbim_identity_.ready_state;
  return state && (*state == MbimBackend::ReadyStateInitialized ||
                   *state == MbimBackend::ReadyStateNotActivated);
}

void MbimSimSession::OnMbimPinQueryResult(uint64_t generation,
                                          const MbimBackend::Result& result) {
  pin_query_in_flight_ = false;
  const bool locked =
      mbim_identity_.ready_state &&
      *mbim_identity_.ready_state == MbimBackend::ReadyStateDeviceLocked;
  if (generation != mbim_identity_.generation) {
    // Asked for another SIM identity.
    if (locked && !mbim_identity_.pin && RequestMbimPinQuery()) {
      return;  // the waiters wait for the answer about this SIM
    }
  } else if (result.error == MbimBackend::Error::kNone && result.pin) {
    mbim_identity_.pin = result.pin;
    PublishMbimIdentity();
  } else {
    LOG(INFO) << "MBIM PIN query failed: " << result.message;
  }
  AnswerMbimWaiters();
}

void MbimSimSession::OnMbimSubscriberResult(const MbimBackend::Result& result) {
  subscriber_in_flight_ = false;
  if (result.error == MbimBackend::Error::kStale ||
      (result.error == MbimBackend::Error::kNone && !result.subscriber)) {
    // Superseded by an indication (possibly a malformed one): the waiting
    // commands keep waiting for a fresh answer.
    RebuildMbimIdentity();
    RequestMbimSubscriber();
    return;
  }
  if (result.error == MbimBackend::Error::kNone) {
    mbim_radio_->Observe(result);
  } else {
    LOG(WARNING) << "MBIM SUBSCRIBER_READY_STATUS failed: " << result.message;
  }
  RebuildMbimIdentity();
  // An answer, a refusal or a lost modem: the SIM state is as known as it
  // gets until the next command asks again.
  AnswerMbimWaiters(/*subscriber_settled=*/true);
}

// The HPLMN is the ProviderId only when it is a 5 or 6 digit prefix of the
// IMSI; its length gives the MNC length of EF_AD. Nothing else (registered or
// visited PLMN, configuration, MCC table) ever stands in for it.
void MbimSimSession::OnMbimHomeProviderResult(
    uint64_t generation, const MbimBackend::Result& result) {
  home_provider_in_flight_ = false;
  if (generation != mbim_identity_.generation) {
    // Asked for another SIM identity: the current one is asked now.
    RebuildMbimIdentity();
    return;
  }
  if (result.error != MbimBackend::Error::kNone || !result.home_provider) {
    hplmn_unknown_reason_ = "HOME_PROVIDER failed: " + result.message;
    LOG(WARNING) << "MBIM " << hplmn_unknown_reason_;
  } else {
    const std::string& provider_id = result.home_provider->provider_id;
    const std::string& imsi = mbim_identity_.imsi;
    if (MncLength(imsi, provider_id)) {
      // Only a validated HPLMN reaches the radio's listeners.
      mbim_radio_->Observe(result);
      mbim_identity_.hplmn = provider_id;
      hplmn_unknown_reason_.clear();
      PublishMbimIdentity();
    } else {
      // The first six digits of the IMSI only, not the whole IMSI.
      hplmn_unknown_reason_ = "HOME_PROVIDER ProviderId \"" + provider_id +
                              "\" is not a 5 or 6 digit prefix of the IMSI " +
                              imsi.substr(0, 6) + "...";
      LOG(ERROR) << "MBIM " << hplmn_unknown_reason_;
    }
  }
  AnswerMbimWaiters();
}

// Copies what other threads may read (HPLMN, the number of EF_MSISDN record
// 1, SIM state).
void MbimSimSession::PublishMbimIdentity() {
  const MbimSimStatus status = MbimSimStatusOf(mbim_identity_);
  std::lock_guard lock(mbim_operator_mutex_);
  mbim_operator_ = mbim_identity_.hplmn;  // validated, or empty
  // Only while EF_MSISDN can be read, as for +CNUM.
  mbim_msisdn_ =
      status == MbimSimStatus::kReady && !mbim_identity_.msisdns.empty()
          ? mbim_identity_.msisdns[0]
          : std::string();
  mbim_sim_status_ = status;
}

void MbimSimSession::AnswerMbimWhenKnown(
    ClientId client, std::chrono::steady_clock::time_point received,
    MbimAnswer answer, MbimWait wait) {
  RebuildMbimIdentity();
  if (wait == MbimWait::kSimStatus && mbim_identity_.ready_state &&
      *mbim_identity_.ready_state == MbimBackend::ReadyStateDeviceLocked &&
      !mbim_identity_.pin) {
    // SIM PIN or SIM PUK: the PIN query tells.
    RequestMbimPinQuery();
  }
  if (wait == MbimWait::kHomeProvider && MbimSimUsable() &&
      mbim_identity_.hplmn.empty() && !home_provider_in_flight_) {
    // Unknown after a failure, a late or an incoherent answer: this read
    // asks once more, and waits for that answer within its deadline.
    RequestMbimHomeProvider();
  }
  if (MbimWaiterReady(wait, /*subscriber_settled=*/false)) {
    channel_monitor_->SendCommandResponse(client, answer());
    return;
  }
  AddMbimWaiter(client, received, wait, std::move(answer));
  if (!mbim_identity_.ready_state) {
    RequestMbimSubscriber();
  }
}

// The client gets |answer| when what it waits for is known, or at the
// latest MbimBoundedAnswers::kDeadline after |received|.
uint64_t MbimSimSession::AddMbimWaiter(
    ClientId client, std::chrono::steady_clock::time_point received,
    MbimWait wait, MbimAnswer answer) {
  const uint64_t wait_id = next_wait_id_++;
  mbim_waiters_.push_back(MbimWaiter{wait_id, client, wait, std::move(answer)});
  const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - received);
  const auto remaining = std::max(std::chrono::milliseconds(0),
                                  MbimBoundedAnswers::kDeadline - waited);
  mbim_tasks_.Post([this, wait_id] { ExpireMbimWaiter(wait_id); }, remaining);
  return wait_id;
}

bool MbimSimSession::MbimWaiterReady(MbimWait wait,
                                     bool subscriber_settled) const {
  if (wait == MbimWait::kOperation) {
    return false;  // its own answer, or the deadline
  }
  if (!mbim_available_) {
    return true;
  }
  const auto& id = mbim_identity_;
  switch (wait) {
    case MbimWait::kSubscriber:
      return id.ready_state.has_value() || subscriber_settled;
    case MbimWait::kSimStatus:
      if (!id.ready_state) {
        return subscriber_settled;
      }
      return *id.ready_state != MbimBackend::ReadyStateDeviceLocked ||
             id.pin.has_value() || !pin_query_in_flight_;
    case MbimWait::kSubscriberAnswer:
      return subscriber_settled;
    case MbimWait::kPinQueryAnswer:
      return !pin_query_in_flight_;
    case MbimWait::kHomeProvider:
      if (!id.ready_state) {
        return subscriber_settled;
      }
      return !MbimSimUsable() || !id.hplmn.empty() || !home_provider_in_flight_;
    case MbimWait::kOperation:
      return false;
  }
  return false;
}

void MbimSimSession::AnswerMbimWaiters(bool subscriber_settled) {
  std::vector<MbimWaiter> ready;
  auto it = mbim_waiters_.begin();
  while (it != mbim_waiters_.end()) {
    if (MbimWaiterReady(it->wait, subscriber_settled)) {
      ready.push_back(std::move(*it));
      it = mbim_waiters_.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& waiter : ready) {
    channel_monitor_->SendCommandResponse(waiter.client, waiter.answer());
  }
}

void MbimSimSession::FinishMbimWaiter(uint64_t wait_id,
                                      std::vector<std::string> answer) {
  auto it = std::find_if(mbim_waiters_.begin(), mbim_waiters_.end(),
                         [wait_id](const MbimWaiter& waiter) {
                           return waiter.wait_id == wait_id;
                         });
  if (it == mbim_waiters_.end()) {
    return;  // already answered, at the deadline
  }
  const ClientId client = it->client;
  mbim_waiters_.erase(it);
  channel_monitor_->SendCommandResponse(client, answer);
}

bool MbimSimSession::RetargetMbimWaiter(uint64_t wait_id, MbimWait wait,
                                        std::vector<std::string> answer) {
  auto it = std::find_if(mbim_waiters_.begin(), mbim_waiters_.end(),
                         [wait_id](const MbimWaiter& waiter) {
                           return waiter.wait_id == wait_id;
                         });
  if (it == mbim_waiters_.end()) {
    return false;
  }
  it->wait = wait;
  it->answer = [answer = std::move(answer)] { return answer; };
  return true;
}

void MbimSimSession::ExpireMbimWaiter(uint64_t wait_id) {
  auto it = std::find_if(mbim_waiters_.begin(), mbim_waiters_.end(),
                         [wait_id](const MbimWaiter& waiter) {
                           return waiter.wait_id == wait_id;
                         });
  if (it == mbim_waiters_.end()) {
    return;  // already answered
  }
  MbimWaiter waiter = std::move(*it);
  mbim_waiters_.erase(it);
  channel_monitor_->SendCommandResponse(waiter.client, waiter.answer());
}

std::vector<std::string> MbimSimSession::MbimSimStatusAnswer() const {
  std::string line = CpinResponse(MbimSimStatusOf(mbim_identity_));
  if (line.rfind("+CME ERROR", 0) == 0) {
    return {line};
  }
  return {line, "OK"};
}

// +CPIN?, and the ICCID the HAL's next AT+CICCID must get.
std::vector<std::string> MbimSimSession::MbimCpinAnswer() {
  if (MbimSimStatusOf(mbim_identity_) == MbimSimStatus::kAbsent) {
    mbim_cpin_iccid_.clear();
  } else {
    mbim_cpin_iccid_ = mbim_identity_.iccid;  // never empty here
  }
  return MbimSimStatusAnswer();
}

// The value once the SIM is there, otherwise the error of +CPIN?.
std::vector<std::string> MbimSimSession::MbimIdentityAnswer(
    const std::string& value) const {
  const MbimSimStatus status = MbimSimStatusOf(mbim_identity_);
  if (status != MbimSimStatus::kAbsent && !value.empty()) {
    return {value, "OK"};
  }
  std::string line = CpinResponse(status);
  if (line.rfind("+CME ERROR", 0) != 0) {
    line = ModemService::kCmeErrorSimNotInserted;
  }
  return {line};
}

// +CIMI: as EF_IMSI, read under PIN1 (TS 31.102 §4.2.2): while the SIM is
// locked, the TS 27.007 error for its lock (SIM PIN or SIM PUK required, or
// the error of +CPIN? while the PIN state is unknown), which the HAL accepts.
std::vector<std::string> MbimSimSession::MbimImsiAnswer() const {
  const auto& state = mbim_identity_.ready_state;
  if (!state || *state != MbimBackend::ReadyStateDeviceLocked) {
    return MbimIdentityAnswer(mbim_identity_.imsi);
  }
  const MbimSimStatus status = MbimSimStatusOf(mbim_identity_);
  switch (status) {
    case MbimSimStatus::kPin:
      return {ModemService::kCmeErrorSimPinRequired};
    case MbimSimStatus::kPuk:
      return {ModemService::kCmeErrorSimPukRequired};
    case MbimSimStatus::kReady:
    case MbimSimStatus::kError:
    case MbimSimStatus::kAbsent:
      break;
  }
  return {CpinResponse(status)};
}

// +CICCID: the identity answer, even while the SIM is locked, except after a
// +CPIN? answer other than CME 10. The HAL then accepts only a string, so the
// ICCID that answer stood for is kept if the SIM has since gone (modem lost,
// identity cleared).
std::vector<std::string> MbimSimSession::MbimIccidAnswer() const {
  auto answer = MbimIdentityAnswer(mbim_identity_.iccid);
  if (answer.size() == 1 && !mbim_cpin_iccid_.empty()) {
    return {mbim_cpin_iccid_, "OK"};
  }
  return answer;
}

std::vector<std::string> MbimSimSession::MbimCrsmAnswer(
    const CrsmRequest& request) const {
  if (!mbim_identity_.ready_state) {
    // Nothing is known of the SIM: modem unavailable or no answer in time.
    return {ModemService::kCmeErrorSimNotInserted};
  }
  if (ReadsAdFile(request) && MbimSimUsable() && mbim_identity_.hplmn.empty()) {
    LOG(ERROR) << "EF_AD not found, the HPLMN is unknown: "
               << (home_provider_in_flight_
                       ? std::string("no HOME_PROVIDER answer within the wait")
                       : hplmn_unknown_reason_)
               << ". Android guesses the MNC length from its MCC table.";
  }
  return {AnswerIdentityCrsm(mbim_identity_, request), "OK"};
}

// +CRSM=
void MbimSimSession::HandleSimIo(const Client& client,
                                 const std::string& command) {
  const auto received = std::chrono::steady_clock::now();
  CommandParser cmd(command);
  cmd.SkipPrefix();
  CrsmRequest request;
  request.command = cmd.GetNextInt();
  request.file_id = cmd.GetNextInt();
  request.p1 = cmd.GetNextInt();
  request.p2 = cmd.GetNextInt();
  request.p3 = cmd.GetNextInt();
  cmd.GetNextStr(',');  // data
  request.path = std::string(cmd.GetNextStr());

  const bool identity_file = ReadsIdentityFile(request);
  QueueMbimTask([this, client_id = client.Id(), received, request,
                 identity_file] {
    if (!identity_file) {
      channel_monitor_->SendCommandResponse(
          client_id, {AnswerIdentityCrsm(mbim_identity_, request), "OK"});
      return;
    }
    // EF_AD holds the MNC length: reading it also waits for HOME_PROVIDER.
    AnswerMbimWhenKnown(
        client_id, received,
        [this, request] { return MbimCrsmAnswer(request); },
        ReadsAdFile(request) ? MbimWait::kHomeProvider : MbimWait::kSubscriber);
  });
}

// AT+CPIN=<pin>, AT+CPIN=<puk>,<newpin>, AT+CPIN=<old>,<new>.
void MbimSimSession::HandleMbimEnterPin(
    ClientId client, std::chrono::steady_clock::time_point received,
    const std::string& args) {
  RebuildMbimIdentity();
  const size_t comma = args.find(',');
  const std::string first = Unquote(args.substr(0, comma));
  const std::optional<std::string> second =
      comma == std::string::npos
          ? std::nullopt
          : std::optional<std::string>(Unquote(args.substr(comma + 1)));

  MbimBackend::PinRequest request;
  request.op = MbimBackend::PinOp::kSet;
  request.pin = first;
  switch (MbimSimStatusOf(mbim_identity_)) {
    case MbimSimStatus::kPin:
      request.pin_type = MbimBackend::PinTypePin1;
      request.operation = MbimBackend::PinOperationEnter;
      break;
    case MbimSimStatus::kPuk:
      if (!second) {
        channel_monitor_->SendCommandResponse(
            client, {ModemService::kCmeErrorOperationNotAllowed});
        return;
      }
      request.pin_type = MbimBackend::PinTypePuk1;
      request.operation = MbimBackend::PinOperationEnter;
      request.new_pin = *second;
      break;
    case MbimSimStatus::kReady:
      if (!second) {
        // PIN2 cannot be verified through MBIM.
        channel_monitor_->SendCommandResponse(
            client, {ModemService::kCmeErrorOperationNotSupported});
        return;
      }
      request.pin_type = MbimBackend::PinTypePin1;
      request.operation = MbimBackend::PinOperationChange;
      request.new_pin = *second;
      break;
    case MbimSimStatus::kError:
      channel_monitor_->SendCommandResponse(client,
                                            {ModemService::kCmeErrorSimBusy});
      return;
    case MbimSimStatus::kAbsent:
      channel_monitor_->SendCommandResponse(
          client, {ModemService::kCmeErrorSimNotInserted});
      return;
  }
  const uint64_t wait_id = AddMbimWaiter(
      client, received, MbimWait::kOperation,
      [] { return std::vector<std::string>{ModemService::kCmeErrorUnknown}; });
  SendMbimPinSet(wait_id, std::move(request));
}

// AT+CLCK="SC": PIN1 mode (PIN_LIST) and PIN1 enable/disable (PIN).
void MbimSimSession::HandleMbimFacilityLock(
    ClientId client, std::chrono::steady_clock::time_point received,
    const std::string& facility, int mode, const std::string& password) {
  RebuildMbimIdentity();
  if (facility != "SC") {
    // FDN and call barring are not reachable through MBIM.
    channel_monitor_->SendCommandResponse(
        client, {ModemService::kCmeErrorOperationNotSupported});
    return;
  }
  if (mode != kClckQuery && mode != kClckLock && mode != kClckUnlock) {
    channel_monitor_->SendCommandResponse(
        client, {ModemService::kCmeErrorInCorrectParameters});
    return;
  }
  if (mode != kClckQuery &&
      mbim_pin1_mode_ == MbimBackend::PinModeNotSupported) {
    // PIN_LIST said PIN1 cannot be enabled or disabled.
    channel_monitor_->SendCommandResponse(
        client, {ModemService::kCmeErrorOperationNotSupported});
    return;
  }
  const uint64_t wait_id = AddMbimWaiter(
      client, received, MbimWait::kOperation,
      [] { return std::vector<std::string>{ModemService::kCmeErrorUnknown}; });
  if (mode != kClckQuery) {
    MbimBackend::PinRequest request;
    request.op = MbimBackend::PinOp::kSet;
    request.pin_type = MbimBackend::PinTypePin1;
    request.operation = mode == kClckLock ? MbimBackend::PinOperationEnable
                                          : MbimBackend::PinOperationDisable;
    request.pin = password;
    SendMbimPinSet(wait_id, std::move(request));
    return;
  }
  auto backend = mbim_radio_->Available() ? mbim_radio_->Backend() : nullptr;
  if (!backend) {
    FinishMbimWaiter(wait_id, {ModemService::kCmeErrorSimNotInserted});
    return;
  }
  const uint64_t generation = mbim_identity_.generation;
  MbimBackend::PinRequest request;
  request.op = MbimBackend::PinOp::kList;
  // Never cancelled: the deadline answers the client instead.
  backend->Pin(std::move(request), [this, tasks = mbim_tasks_, wait_id,
                                    generation](MbimBackend::Result result) {
    tasks.Post([this, wait_id, generation, result] {
      if (result.error != MbimBackend::Error::kNone || !result.pin) {
        FinishMbimWaiter(wait_id, {MbimPinErrorAnswer(result)});
        return;
      }
      if (generation == mbim_identity_.generation) {
        mbim_pin1_mode_ = result.pin->pin1_mode;
      }
      const bool enabled = result.pin->pin1_mode == MbimBackend::PinModeEnabled;
      FinishMbimWaiter(wait_id, {enabled ? "+CLCK: 1" : "+CLCK: 0", "OK"});
    });
  });
}

// AT+CPWD="SC": PIN1 change.
void MbimSimSession::HandleMbimChangePassword(
    ClientId client, std::chrono::steady_clock::time_point received,
    const std::string& facility, const std::string& old_password,
    const std::string& new_password) {
  RebuildMbimIdentity();
  if (facility != "SC") {
    // PIN2, FDN and call barring are not reachable through MBIM.
    channel_monitor_->SendCommandResponse(
        client, {ModemService::kCmeErrorOperationNotSupported});
    return;
  }
  const uint64_t wait_id = AddMbimWaiter(
      client, received, MbimWait::kOperation,
      [] { return std::vector<std::string>{ModemService::kCmeErrorUnknown}; });
  MbimBackend::PinRequest request;
  request.op = MbimBackend::PinOp::kSet;
  request.pin_type = MbimBackend::PinTypePin1;
  request.operation = MbimBackend::PinOperationChange;
  request.pin = old_password;
  request.new_pin = new_password;
  SendMbimPinSet(wait_id, std::move(request));
}

// +CPINR: the cached PIN state; -1 for whatever the modem did not say.
std::vector<std::string> MbimSimSession::MbimRemainingAttemptsAnswer(
    const std::string& type) const {
  int remaining = -1;
  if (const auto& pin = mbim_identity_.pin) {
    // 0xffffffff: the modem does not know.
    const int attempts = pin->remaining_attempts > INT_MAX
                             ? -1
                             : static_cast<int>(pin->remaining_attempts);
    if (type == "SIM PIN") {
      if (pin->pin_type == MbimBackend::PinTypePin1) {
        remaining = attempts;
      } else if (pin->pin_type == MbimBackend::PinTypePuk1) {
        remaining = 0;  // PIN1 is blocked
      }
    } else if (type == "SIM PUK") {
      if (pin->pin_type == MbimBackend::PinTypePuk1) {
        remaining = attempts;
      }
    }
  }
  // MBIM never gives the initial number of attempts.
  return {"+CPINR: " + type + "," + std::to_string(remaining) + ",-1", "OK"};
}

void MbimSimSession::SendMbimPinSet(uint64_t wait_id,
                                    MbimBackend::PinRequest request) {
  auto backend = mbim_radio_->Available() ? mbim_radio_->Backend() : nullptr;
  if (!backend) {
    FinishMbimWaiter(wait_id, {ModemService::kCmeErrorSimNotInserted});
    return;
  }
  const uint64_t generation = mbim_identity_.generation;
  // Entering a PIN or PUK changes the SIM state.
  const bool refresh_subscriber =
      request.operation == MbimBackend::PinOperationEnter;
  // Never cancelled here: the SET may already have taken effect. The
  // backend ends it with kTimeout when the modem is too slow, and the SIM
  // state is then read again.
  backend->Pin(
      std::move(request), [this, tasks = mbim_tasks_, wait_id, generation,
                           refresh_subscriber](MbimBackend::Result result) {
        tasks.Post([this, wait_id, generation, refresh_subscriber, result] {
          OnMbimPinSetResult(wait_id, generation, refresh_subscriber, result);
        });
      });
}

// Success: OK, once the SIM state has been read again when it changed.
// Wrong password: +CME ERROR: 16, once the counters have been read again
// (the HAL asks +CPINR right after). The deadline answers with what is known.
void MbimSimSession::OnMbimPinSetResult(uint64_t wait_id, uint64_t generation,
                                        bool refresh_subscriber,
                                        const MbimBackend::Result& result) {
  const bool current = generation == mbim_identity_.generation;
  if (result.error == MbimBackend::Error::kNone && result.pin) {
    if (current && refresh_subscriber) {
      // The lock is gone or has changed: read again.
      mbim_identity_.pin.reset();
      pin_query_requested_ = false;
      PublishMbimIdentity();
    } else if (current) {
      mbim_identity_.pin = result.pin;
      PublishMbimIdentity();
    }
    if (refresh_subscriber && RequestMbimSubscriber()) {
      RetargetMbimWaiter(wait_id, MbimWait::kSubscriberAnswer, {"OK"});
    } else {
      FinishMbimWaiter(wait_id, {"OK"});
    }
    return;
  }
  if (result.error == MbimBackend::Error::kRejected &&
      result.status == MbimBackend::StatusFailure) {
    if (RequestMbimPinQuery()) {
      RetargetMbimWaiter(wait_id, MbimWait::kPinQueryAnswer,
                         {ModemService::kCmeErrorIncorrectPassword});
    } else {
      FinishMbimWaiter(wait_id, {ModemService::kCmeErrorIncorrectPassword});
    }
    return;
  }
  if (result.error == MbimBackend::Error::kTimeout && current) {
    // The modem may have applied the SET without answering in time: what is
    // known of the lock, and of the SIM state after an entry, is read again.
    mbim_identity_.pin.reset();
    pin_query_requested_ = false;
    PublishMbimIdentity();
    if (refresh_subscriber) {
      RequestMbimSubscriber();
    }
  }
  LOG(INFO) << "MBIM PIN operation failed: " << result.message;
  FinishMbimWaiter(wait_id, {MbimPinErrorAnswer(result)});
}

}  // namespace cuttlefish
