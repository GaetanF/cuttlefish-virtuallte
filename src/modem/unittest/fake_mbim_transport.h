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

#include <gio/gio.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

namespace cuttlefish::testing {

using namespace std::chrono_literals;

using Result = MbimBackend::Result;
using Error = MbimBackend::Error;
using RadioState = MbimBackend::RadioState;
using RegistrationState = MbimBackend::RegistrationState;
using PacketService = MbimBackend::PacketService;
using RegistrationRequest = MbimBackend::RegistrationRequest;
using ConnectState = MbimBackend::ConnectState;
using ConnectRequest = MbimBackend::ConnectRequest;
using IpConfiguration = MbimBackend::IpConfiguration;
using TransportError = MbimBackend::TransportError;
using SmsRequest = MbimBackend::SmsRequest;
using SmsResult = MbimBackend::SmsResult;
using SmsRecord = MbimBackend::SmsRecord;
using SmsOp = MbimBackend::SmsOp;
using VoiceRequest = MbimBackend::VoiceRequest;
using VoiceResult = MbimBackend::VoiceResult;
using VoiceCall = MbimBackend::VoiceCall;
using VoiceOp = MbimBackend::VoiceOp;
using SubscriberReadyStatus = MbimBackend::SubscriberReadyStatus;
using HomeProvider = MbimBackend::HomeProvider;
using PinRequest = MbimBackend::PinRequest;
using PinResult = MbimBackend::PinResult;

inline SubscriberReadyStatus DefaultSubscriberAnswer() {
  SubscriberReadyStatus status;
  status.ready_state = MbimBackend::ReadyStateInitialized;
  status.subscriber_id = "208901234567890";
  status.sim_iccid = "8933012345678901234";
  return status;
}

struct FakeControl {
  using RadioCallback = MbimBackend::Transport::RadioCallback;
  using RegistrationCallback = MbimBackend::Transport::RegistrationCallback;
  using PacketServiceCallback = MbimBackend::Transport::PacketServiceCallback;
  using ConnectCallback = MbimBackend::Transport::ConnectCallback;
  using IpConfigurationCallback =
      MbimBackend::Transport::IpConfigurationCallback;
  using IndicationCallback = MbimBackend::Transport::IndicationCallback;
  using SmsCallback = MbimBackend::Transport::SmsCallback;
  using VoiceCallback = MbimBackend::Transport::VoiceCallback;
  using SubscriberCallback = MbimBackend::Transport::SubscriberCallback;
  using HomeProviderCallback = MbimBackend::Transport::HomeProviderCallback;
  using PinCallback = MbimBackend::Transport::PinCallback;

  std::mutex mutex;
  std::condition_variable cv;
  GMainContext* context = nullptr;
  // Commands seen so far, in order. Radio queries/sets carry the requested
  // value (nullopt for a query); registration entries carry the requested
  // set (nullopt for a query); packet service entries carry the attach flag
  // (nullopt for a query).
  std::vector<std::optional<bool>> radio_calls;
  std::vector<std::optional<RegistrationRequest>> registration_calls;
  std::vector<std::optional<bool>> packet_service_calls;
  // CONNECT queries and sets share connect_completions, in order; a query
  // is listed with activate = true, and its session also in connect_queries.
  std::vector<std::optional<ConnectRequest>> connect_calls;
  std::vector<uint32_t> connect_queries;
  std::vector<uint32_t> ip_configuration_calls;
  std::vector<RadioCallback> radio_completions;
  std::vector<RegistrationCallback> registration_completions;
  std::vector<PacketServiceCallback> packet_service_completions;
  std::vector<ConnectCallback> connect_completions;
  std::vector<IpConfigurationCallback> ip_configuration_completions;
  std::vector<SmsRequest> sms_calls;
  std::vector<SmsCallback> sms_completions;
  std::vector<VoiceRequest> voice_calls;
  std::vector<VoiceCallback> voice_completions;
  // SIM requests seen so far. Unless held, each is answered at once with the
  // matching *_answer / *_error below, so no lane waits in existing tests.
  std::vector<bool> subscriber_calls;  // one entry per request
  std::vector<bool> home_provider_calls;
  std::vector<PinRequest> pin_calls;
  std::vector<SubscriberCallback> subscriber_completions;
  // When set, cancelling a held SUBSCRIBER_READY_STATUS completes it at once,
  // from within g_cancellable_cancel, with a transport error: the order a
  // GIO task may use.
  bool complete_subscriber_on_cancel = false;
  std::vector<HomeProviderCallback> home_provider_completions;
  std::vector<PinCallback> pin_completions;
  SubscriberReadyStatus subscriber_answer = DefaultSubscriberAnswer();
  TransportError subscriber_error;
  std::optional<HomeProvider> home_provider_answer;
  TransportError home_provider_error =
      TransportError::Rejected(MbimBackend::StatusFailure, "no home provider");
  std::optional<PinResult> pin_answer;
  TransportError pin_error = TransportError::Rejected(
      MbimBackend::StatusNoDeviceSupport, "no PIN support");
  bool hold_subscriber = false;
  bool hold_home_provider = false;
  bool hold_pin = false;
  // When set, answers each PIN request that is not held, in place of
  // pin_answer / pin_error. Called with |mutex| held.
  std::function<std::pair<std::optional<PinResult>, TransportError>(
      const PinRequest&)>
      pin_responder;
  IndicationCallback indication;
  std::function<void(std::string)> disconnected;
  std::string open_error;
  bool hold_open = false;
  bool closed = false;

  ~FakeControl() {
    if (context) g_main_context_unref(context);
  }

  template <typename Predicate>
  bool WaitFor(Predicate predicate) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, 2s, predicate);
  }
  bool WaitCalls(size_t count) {
    return WaitFor([&] {
      return radio_calls.size() + registration_calls.size() +
                 packet_service_calls.size() >=
             count;
    });
  }
  bool WaitRadioCalls(size_t count) {
    return WaitFor([&] { return radio_calls.size() >= count; });
  }
  bool WaitRegistrationCalls(size_t count) {
    return WaitFor([&] { return registration_calls.size() >= count; });
  }
  bool WaitPacketServiceCalls(size_t count) {
    return WaitFor([&] { return packet_service_calls.size() >= count; });
  }
  bool WaitConnectCalls(size_t count) {
    return WaitFor([&] { return connect_calls.size() >= count; });
  }
  bool WaitIpConfigurationCalls(size_t count) {
    return WaitFor([&] { return ip_configuration_calls.size() >= count; });
  }
  bool WaitSmsCalls(size_t count) {
    return WaitFor([&] { return sms_calls.size() >= count; });
  }
  bool WaitVoiceCalls(size_t count) {
    return WaitFor([&] { return voice_calls.size() >= count; });
  }
  bool WaitSubscriberCalls(size_t count) {
    return WaitFor([&] { return subscriber_calls.size() >= count; });
  }
  bool WaitHomeProviderCalls(size_t count) {
    return WaitFor([&] { return home_provider_calls.size() >= count; });
  }
  bool WaitPinCalls(size_t count) {
    return WaitFor([&] { return pin_calls.size() >= count; });
  }
  SmsRequest SmsCall(size_t index) {
    std::lock_guard lock(mutex);
    return sms_calls.at(index);
  }
  VoiceRequest VoiceCallAt(size_t index) {
    std::lock_guard lock(mutex);
    return voice_calls.at(index);
  }
  std::vector<PinRequest> PinCalls() {
    std::lock_guard lock(mutex);
    return pin_calls;
  }
  size_t SmsCallCount() {
    std::lock_guard lock(mutex);
    return sms_calls.size();
  }
  size_t VoiceCallCount() {
    std::lock_guard lock(mutex);
    return voice_calls.size();
  }

  void Post(std::function<void()> fn) {
    GSource* source = g_idle_source_new();
    auto* task = new std::function<void()>(std::move(fn));
    g_source_set_callback(
        source,
        [](gpointer data) -> gboolean {
          auto fn = *static_cast<std::function<void()>*>(data);
          fn();
          return G_SOURCE_REMOVE;
        },
        task,
        [](gpointer data) {
          delete static_cast<std::function<void()>*>(data);
        });
    g_source_attach(source, context);
    g_main_context_wakeup(context);
    g_source_unref(source);
  }

  void FinishRadio(size_t index, std::optional<RadioState> state,
                   std::string error = "") {
    // Wait until the backend has actually dispatched the request so the
    // completion can never be delivered to an unrelated or missing callback.
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s, [&] { return radio_completions.size() > index; });
    }
    Post([this, index, state, error = std::move(error)] {
      RadioCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = radio_completions.at(index);
      }
      cb(state, error);
    });
  }

  void FinishRegistration(size_t index, std::optional<RegistrationState> state,
                          std::string error = "") {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s,
                  [&] { return registration_completions.size() > index; });
    }
    Post([this, index, state, error = std::move(error)] {
      RegistrationCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = registration_completions.at(index);
      }
      cb(state, error);
    });
  }

  void FinishPacketService(size_t index, std::optional<PacketService> state,
                           std::string error = "") {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s,
                  [&] { return packet_service_completions.size() > index; });
    }
    Post([this, index, state, error = std::move(error)] {
      PacketServiceCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = packet_service_completions.at(index);
      }
      cb(state, error);
    });
  }

  void FinishConnect(size_t index, std::optional<ConnectState> state,
                     TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s, [&] { return connect_completions.size() > index; });
    }
    Post([this, index, state, error = std::move(error)] {
      ConnectCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = connect_completions.at(index);
      }
      cb(state, error);
    });
  }

  void FinishIpConfiguration(size_t index, std::optional<IpConfiguration> state,
                             TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s,
                  [&] { return ip_configuration_completions.size() > index; });
    }
    Post([this, index, state, error = std::move(error)] {
      IpConfigurationCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = ip_configuration_completions.at(index);
      }
      cb(state, error);
    });
  }

  void FinishSms(size_t index, std::optional<SmsResult> result,
                 TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s, [&] { return sms_completions.size() > index; });
    }
    Post([this, index, result, error = std::move(error)] {
      SmsCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = sms_completions.at(index);
      }
      cb(result, error);
    });
  }

  void FinishVoice(size_t index, std::optional<VoiceResult> result,
                   TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s, [&] { return voice_completions.size() > index; });
    }
    Post([this, index, result, error = std::move(error)] {
      VoiceCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = voice_completions.at(index);
      }
      cb(result, error);
    });
  }

  void FinishSubscriber(size_t index,
                        std::optional<SubscriberReadyStatus> result,
                        TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s,
                  [&] { return subscriber_completions.size() > index; });
    }
    Post([this, index, result, error = std::move(error)] {
      SubscriberCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = subscriber_completions.at(index);
      }
      cb(result, error);
    });
  }

  void FinishHomeProvider(size_t index, std::optional<HomeProvider> result,
                          TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s,
                  [&] { return home_provider_completions.size() > index; });
    }
    Post([this, index, result, error = std::move(error)] {
      HomeProviderCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = home_provider_completions.at(index);
      }
      cb(result, error);
    });
  }

  void FinishPin(size_t index, std::optional<PinResult> result,
                 TransportError error = {}) {
    {
      std::unique_lock lock(mutex);
      cv.wait_for(lock, 2s, [&] { return pin_completions.size() > index; });
    }
    Post([this, index, result, error = std::move(error)] {
      PinCallback cb;
      {
        std::lock_guard lock(mutex);
        cb = pin_completions.at(index);
      }
      cb(result, error);
    });
  }

  void IndicateSubscriber(SubscriberReadyStatus status) {
    MbimBackend::Transport::Indication indication;
    indication.subscriber = std::move(status);
    Indicate(std::move(indication));
  }

  void IndicateSubscriberParseError() {
    MbimBackend::Transport::Indication indication;
    indication.subscriber_parse_error = true;
    Indicate(std::move(indication));
  }

  void IndicateSms(SmsResult sms, bool parse_error = false) {
    MbimBackend::Transport::Indication indication;
    indication.sms = std::move(sms);
    indication.sms_parse_error = parse_error;
    Indicate(std::move(indication));
  }

  void IndicateCalls(std::vector<VoiceCall> calls) {
    MbimBackend::Transport::Indication indication;
    VoiceResult voice;
    voice.op = VoiceOp::kCallStateIndication;
    voice.calls = std::move(calls);
    indication.voice = std::move(voice);
    Indicate(std::move(indication));
  }

  void Indicate(MbimBackend::Transport::Indication indication) {
    // Indications are delivered on the backend's context, like the real
    // transport delivers them on the GLib main context of the modem thread.
    Post([this, indication = std::move(indication)] {
      auto cb = this->indication;
      if (cb) cb(std::move(indication));
    });
  }
  void IndicateRadio(RadioState state) {
    MbimBackend::Transport::Indication indication;
    indication.radio = state;
    Indicate(std::move(indication));
  }
  void IndicateConnect(ConnectState state) {
    MbimBackend::Transport::Indication indication;
    indication.connect = std::move(state);
    Indicate(std::move(indication));
  }
  void IndicateIpConfiguration(IpConfiguration configuration) {
    MbimBackend::Transport::Indication indication;
    indication.ip_configuration = std::move(configuration);
    Indicate(std::move(indication));
  }
  void IndicateRegistration(RegistrationState state) {
    MbimBackend::Transport::Indication indication;
    indication.registration = std::move(state);
    Indicate(std::move(indication));
  }
  void IndicatePacketService(PacketService service) {
    MbimBackend::Transport::Indication indication;
    indication.packet_service = std::move(service);
    Indicate(std::move(indication));
  }
  void IndicateError(std::string error) {
    MbimBackend::Transport::Indication indication;
    indication.error = std::move(error);
    Indicate(std::move(indication));
  }
  void Disconnect(std::string message = "disconnected") {
    Post([this, message = std::move(message)] {
      if (disconnected) disconnected(message);
    });
  }
};

class FakeTransport : public MbimBackend::Transport {
 public:
  explicit FakeTransport(std::shared_ptr<FakeControl> control)
      : control_(std::move(control)) {}

  void Open(GCancellable*, OpenCallback callback) override {
    control_->context = g_main_context_ref_thread_default();
    if (!control_->hold_open) callback(control_->open_error);
  }
  void Radio(std::optional<bool> set, GCancellable*,
             RadioCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->radio_calls.push_back(set);
      control_->radio_completions.push_back(std::move(cb));
      control_->cv.notify_all();
    }
  }
  void QueryRegistration(GCancellable*, RegistrationCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->registration_calls.push_back(std::nullopt);
      control_->registration_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void QueryPacketService(GCancellable*, PacketServiceCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->packet_service_calls.push_back(std::nullopt);
      control_->packet_service_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void SetRegistration(RegistrationRequest request, GCancellable*,
                       RegistrationCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->registration_calls.push_back(std::move(request));
      control_->registration_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void SetPacketService(bool attach, GCancellable*,
                        PacketServiceCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->packet_service_calls.push_back(attach);
      control_->packet_service_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void QueryConnect(uint32_t session_id, GCancellable*,
                    ConnectCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      ConnectRequest request;
      request.session_id = session_id;
      control_->connect_calls.push_back(std::move(request));
      control_->connect_queries.push_back(session_id);
      control_->connect_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void SetConnect(const MbimBackend::ConnectRequest& request, GCancellable*,
                  ConnectCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->connect_calls.push_back(request);
      control_->connect_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void QueryIpConfiguration(uint32_t session_id, GCancellable*,
                            IpConfigurationCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->ip_configuration_calls.push_back(session_id);
      control_->ip_configuration_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void Sms(const SmsRequest& request, GCancellable*, SmsCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->sms_calls.push_back(request);
      control_->sms_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void Voice(const VoiceRequest& request, GCancellable*,
             VoiceCallback cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->voice_calls.push_back(request);
      control_->voice_completions.push_back(std::move(cb));
    }
    control_->cv.notify_all();
  }
  void QuerySubscriberReadyStatus(GCancellable* cancel,
                                  SubscriberCallback cb) override {
    std::optional<SubscriberReadyStatus> answer;
    TransportError error;
    bool held = false;
    std::optional<size_t> complete_on_cancel;  // index of the held request
    {
      std::lock_guard lock(control_->mutex);
      control_->subscriber_calls.push_back(true);
      if (control_->hold_subscriber) {
        held = true;
        control_->subscriber_completions.push_back(std::move(cb));
        if (control_->complete_subscriber_on_cancel && cancel) {
          complete_on_cancel = control_->subscriber_completions.size() - 1;
        }
      }
    }
    if (held) {
      // Outside the mutex: on a cancellable already cancelled, GLib runs the
      // handler at once, and the handler takes the mutex.
      if (complete_on_cancel) {
        struct Held {
          std::shared_ptr<FakeControl> control;
          size_t index;
        };
        g_cancellable_connect(
            cancel, G_CALLBACK(+[](GCancellable*, gpointer data) {
              auto* held = static_cast<Held*>(data);
              SubscriberCallback completion;
              {
                std::lock_guard lock(held->control->mutex);
                std::swap(completion, held->control->subscriber_completions.at(
                                          held->index));
              }
              if (completion) {
                completion(std::nullopt,
                           TransportError("Operation was cancelled"));
              }
            }),
            new Held{control_, *complete_on_cancel},
            [](gpointer data) { delete static_cast<Held*>(data); });
      }
      control_->cv.notify_all();
      return;
    }
    {
      std::lock_guard lock(control_->mutex);
      error = control_->subscriber_error;
      if (error.message.empty()) answer = control_->subscriber_answer;
    }
    control_->cv.notify_all();
    cb(answer, error);
  }
  void QueryHomeProvider(GCancellable*, HomeProviderCallback cb) override {
    std::optional<HomeProvider> answer;
    TransportError error;
    {
      std::lock_guard lock(control_->mutex);
      control_->home_provider_calls.push_back(true);
      if (control_->hold_home_provider) {
        control_->home_provider_completions.push_back(std::move(cb));
        control_->cv.notify_all();
        return;
      }
      answer = control_->home_provider_answer;
      error = answer ? TransportError() : control_->home_provider_error;
    }
    control_->cv.notify_all();
    cb(answer, error);
  }
  void Pin(const PinRequest& request, GCancellable*, PinCallback cb) override {
    std::optional<PinResult> answer;
    TransportError error;
    {
      std::lock_guard lock(control_->mutex);
      control_->pin_calls.push_back(request);
      if (control_->hold_pin) {
        control_->pin_completions.push_back(std::move(cb));
        control_->cv.notify_all();
        return;
      }
      if (control_->pin_responder) {
        std::tie(answer, error) = control_->pin_responder(request);
      } else {
        answer = control_->pin_answer;
        error = answer ? TransportError() : control_->pin_error;
      }
    }
    control_->cv.notify_all();
    cb(answer, error);
  }
  void SetIndicationHandler(IndicationCallback cb) override {
    control_->indication = std::move(cb);
  }
  void SetDisconnectHandler(std::function<void(std::string)> cb) override {
    control_->disconnected = std::move(cb);
  }
  void Close(std::function<void()> cb) override {
    {
      std::lock_guard lock(control_->mutex);
      control_->closed = true;
      control_->radio_completions.clear();
      control_->registration_completions.clear();
      control_->packet_service_completions.clear();
      control_->connect_completions.clear();
      control_->ip_configuration_completions.clear();
      control_->sms_completions.clear();
      control_->voice_completions.clear();
      control_->subscriber_completions.clear();
      control_->home_provider_completions.clear();
      control_->pin_completions.clear();
    }
    cb();
  }

 private:
  std::shared_ptr<FakeControl> control_;
};

}  // namespace cuttlefish::testing
