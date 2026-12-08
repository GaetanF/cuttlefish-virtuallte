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

#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/unittest/fake_mbim_transport.h"

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;
using namespace cuttlefish::testing;

using Result = MbimBackend::Result;
using Error = MbimBackend::Error;
using RadioState = MbimBackend::RadioState;
using RegistrationState = MbimBackend::RegistrationState;
using PacketService = MbimBackend::PacketService;

class ListenerLog {
 public:
  uint64_t Add(const std::shared_ptr<MbimRadio>& radio) {
    return radio->AddListener([this](const Result& result) {
      std::lock_guard lock(mutex_);
      results_.push_back(result);
      cv_.notify_all();
    });
  }

  bool WaitFor(size_t count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, 2s, [&] { return results_.size() >= count; });
  }

  std::vector<Result> Results() const {
    std::lock_guard lock(mutex_);
    return results_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<Result> results_;
};

bool WaitFor(const std::function<bool()>& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

RegistrationState SampleRegistration() {
  RegistrationState state;
  state.register_state = MbimBackend::RegisterStateHome;
  state.register_mode = MbimBackend::RegisterModeAutomatic;
  state.available_data_classes = MbimBackend::DataClassLte;
  state.provider_id = "310260";
  state.provider_name = "Test Operator";
  return state;
}

PacketService SamplePacketService() {
  PacketService service;
  service.state = MbimBackend::PacketServiceAttached;
  service.highest_data_class = MbimBackend::DataClassLte;
  return service;
}

// Completes the three initial queries with the given radio state. The
// backend dispatches one request at a time, so the queries must be finished
// in order.
void CompleteInitialSync(FakeControl* fake, RadioState radio) {
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, radio);
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));
  fake->FinishRegistration(0, SampleRegistration());
  ASSERT_TRUE(fake->WaitPacketServiceCalls(1));
  fake->FinishPacketService(0, SamplePacketService());
}

TEST(MbimRadioTest, TracksInitialStateAndIndications) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));

  ListenerLog listener;
  const uint64_t id = listener.Add(radio);

  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  auto state = radio->State();
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->IsOn());
  ASSERT_TRUE(listener.WaitFor(3));
  EXPECT_EQ(listener.Results().back().error, Error::kNone);

  fake->IndicateRadio({true, false});
  ASSERT_TRUE(listener.WaitFor(4));
  ASSERT_TRUE(radio->State().has_value());
  EXPECT_FALSE(radio->State()->IsOn());

  fake->IndicateRadio({true, true});
  ASSERT_TRUE(listener.WaitFor(5));
  EXPECT_TRUE(radio->State()->IsOn());

  radio->RemoveListener(id);
  fake->IndicateRadio({false, false});
  ASSERT_TRUE(WaitFor(
      [&] { return radio->State().has_value() && !radio->State()->IsOn(); }));
  EXPECT_EQ(listener.Results().size(), 5);
}

TEST(MbimRadioTest, TracksRegistrationAndPacketService) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));

  ListenerLog listener;
  listener.Add(radio);

  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));

  auto registration = radio->Registration();
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->register_state, MbimBackend::RegisterStateHome);
  EXPECT_TRUE(registration->IsRegistered());
  EXPECT_EQ(registration->provider_id, "310260");

  auto packet = radio->PacketService();
  ASSERT_TRUE(packet.has_value());
  EXPECT_TRUE(packet->IsAttached());

  RegistrationState roaming = SampleRegistration();
  roaming.register_state = MbimBackend::RegisterStateRoaming;
  roaming.provider_id = "310410";
  roaming.provider_name = "Roaming Operator";
  fake->IndicateRegistration(roaming);
  ASSERT_TRUE(listener.WaitFor(4));
  registration = radio->Registration();
  ASSERT_TRUE(registration.has_value());
  EXPECT_TRUE(registration->IsRegistered());
  EXPECT_EQ(registration->register_state, MbimBackend::RegisterStateRoaming);
  EXPECT_EQ(registration->provider_id, "310410");

  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->IndicatePacketService(detached);
  ASSERT_TRUE(listener.WaitFor(5));
  packet = radio->PacketService();
  ASSERT_TRUE(packet.has_value());
  EXPECT_FALSE(packet->IsAttached());
}

TEST(MbimRadioTest, QueryIsForwardedToBackend) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(fake->WaitRadioCalls(1));

  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  MbimBackend::Result result;
  radio->Backend()->Query([&](MbimBackend::Result r) {
    std::lock_guard lock(mutex);
    result = r;
    done = true;
    cv.notify_all();
  });
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  std::unique_lock lock(mutex);
  ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return done; }));
  EXPECT_EQ(result.error, Error::kNone);
  EXPECT_TRUE(result.state->IsOn());
}

TEST(MbimRadioTest, RegistrationQueryIsForwardedToBackend) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));

  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  MbimBackend::Result result;
  radio->Backend()->QueryRegistration([&](MbimBackend::Result r) {
    std::lock_guard lock(mutex);
    result = r;
    done = true;
    cv.notify_all();
  });
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  fake->FinishRegistration(1, SampleRegistration());
  std::unique_lock lock(mutex);
  ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return done; }));
  EXPECT_EQ(result.error, Error::kNone);
  ASSERT_TRUE(result.registration.has_value());
  EXPECT_EQ(result.registration->provider_id, "310260");
}

TEST(MbimRadioTest, DisconnectMarksRadioUnavailable) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  ListenerLog listener;
  listener.Add(radio);
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  fake->Disconnect();

  ASSERT_TRUE(listener.WaitFor(4));
  EXPECT_FALSE(radio->Available());
  EXPECT_FALSE(radio->State().has_value());
  EXPECT_FALSE(radio->Registration().has_value());
  EXPECT_FALSE(radio->PacketService().has_value());
  EXPECT_EQ(listener.Results().back().error, Error::kUnavailable);
}

TEST(MbimRadioTest, FailedInitialQueryLeavesRadioUnavailable) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));

  fake->FinishRadio(0, std::nullopt, "initial query failed");
  ASSERT_TRUE(WaitFor([&] { return !radio->Error().empty(); }));
  EXPECT_FALSE(radio->Available());
  EXPECT_EQ(radio->Error(), "initial query failed");
}

TEST(MbimRadioTest, FailedRegistrationInitialQueryLeavesRadioUnavailable) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));

  fake->FinishRadio(0, RadioState{true, true});
  fake->FinishRegistration(0, std::nullopt, "registration failed");
  ASSERT_TRUE(WaitFor([&] { return !radio->Available(); }));
  EXPECT_EQ(radio->Error(), "registration failed");
}

Result SubscriberResult(uint64_t revision, MbimBackend::SubscriberReadyStatus s,
                        Error error = Error::kNone) {
  Result result;
  result.kind = MbimBackend::Kind::kSubscriber;
  result.error = error;
  result.revision = revision;
  result.subscriber = std::move(s);
  return result;
}

Result HomeProviderResult(uint64_t revision, std::string provider_id) {
  Result result;
  result.kind = MbimBackend::Kind::kHomeProvider;
  result.revision = revision;
  MbimBackend::HomeProvider provider;
  provider.provider_id = std::move(provider_id);
  result.home_provider = std::move(provider);
  return result;
}

MbimBackend::SubscriberReadyStatus Srs(
    int state = MbimBackend::ReadyStateInitialized,
    std::string imsi = "208150000000001",
    std::string iccid = "8933150000000001") {
  MbimBackend::SubscriberReadyStatus status;
  status.ready_state = state;
  status.subscriber_id = std::move(imsi);
  status.sim_iccid = std::move(iccid);
  return status;
}

TEST(MbimRadioTest, OlderSubscriberRevisionDoesNotOverwriteNewer) {
  auto radio = MbimRadio::FromTransportForTesting(
      std::make_unique<FakeTransport>(std::make_shared<FakeControl>()));
  radio->Observe(SubscriberResult(
      5, Srs(MbimBackend::ReadyStateInitialized, "208150000000005")));
  radio->Observe(SubscriberResult(
      3, Srs(MbimBackend::ReadyStateInitialized, "208150000000003")));
  ASSERT_TRUE(radio->Subscriber().has_value());
  EXPECT_EQ(radio->Subscriber()->subscriber_id, "208150000000005");
}

TEST(MbimRadioTest, SubscriberNotReadyReplacesTheReadyOne) {
  auto radio = MbimRadio::FromTransportForTesting(
      std::make_unique<FakeTransport>(std::make_shared<FakeControl>()));
  radio->Observe(SubscriberResult(1, Srs()));
  radio->Observe(HomeProviderResult(1, "20815"));
  radio->Observe(
      SubscriberResult(2, Srs(MbimBackend::ReadyStateSimNotInserted)));
  ASSERT_TRUE(radio->Subscriber().has_value());
  EXPECT_EQ(radio->Subscriber()->ready_state,
            MbimBackend::ReadyStateSimNotInserted);
}

TEST(MbimRadioTest, BackendLossClearsSubscriber) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  ListenerLog listener;
  listener.Add(radio);
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  radio->Observe(SubscriberResult(1, Srs()));
  radio->Observe(HomeProviderResult(1, "20815"));
  ASSERT_TRUE(radio->Subscriber().has_value());

  fake->IndicateError("lost");
  ASSERT_TRUE(WaitFor([&] { return !radio->Available(); }));
  EXPECT_FALSE(radio->Subscriber().has_value());
}

TEST(MbimRadioTest, SimEpochTellsASwapAndBackFromTheSameSim) {
  auto radio = MbimRadio::FromTransportForTesting(
      std::make_unique<FakeTransport>(std::make_shared<FakeControl>()));
  radio->Observe(SubscriberResult(1, Srs()));
  const uint64_t first = radio->Sim().sim_epoch;
  radio->Observe(SubscriberResult(2, Srs(MbimBackend::ReadyStateNotActivated)));
  EXPECT_EQ(radio->Sim().sim_epoch, first);
  radio->Observe(SubscriberResult(
      3, Srs(MbimBackend::ReadyStateInitialized, "208150000000002")));
  const uint64_t swapped = radio->Sim().sim_epoch;
  EXPECT_NE(swapped, first);
  radio->Observe(SubscriberResult(4, Srs()));
  const auto sim = radio->Sim();
  const uint64_t back = sim.sim_epoch;
  ASSERT_TRUE(sim.subscriber.has_value());
  EXPECT_EQ(sim.subscriber->subscriber_id, "208150000000001");
  EXPECT_NE(back, first);
  EXPECT_NE(back, swapped);
}

// SIM answers of requests sent before the loss, handled after it, must not
// refill the SIM cache the loss cleared.
TEST(MbimRadioTest, LateSimResultsAfterBackendLossAreDropped) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  ListenerLog listener;
  listener.Add(radio);
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  radio->Observe(SubscriberResult(1, Srs()));

  fake->IndicateError("lost");
  ASSERT_TRUE(WaitFor([&] { return !radio->Available(); }));
  radio->Observe(SubscriberResult(2, Srs()));
  radio->Observe(HomeProviderResult(1, "20815"));
  EXPECT_FALSE(radio->Subscriber().has_value());
}

// The same after a loss the radio recovers from (a control request expired in
// the queue): what was dropped while down does not reappear once it is back.
TEST(MbimRadioTest, LateSimResultAfterRecoveredLossIsDropped) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  ListenerLog listener;
  listener.Add(radio);
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  radio->Observe(SubscriberResult(1, Srs()));

  Result expired;
  expired.kind = MbimBackend::Kind::kRegistration;
  expired.error = Error::kTimeout;
  expired.message = "MBIM request timed out in queue";
  expired.revision = radio->Revision();
  radio->Observe(expired);
  ASSERT_FALSE(radio->Available());
  EXPECT_FALSE(radio->Subscriber().has_value());
  radio->Observe(SubscriberResult(2, Srs()));
  EXPECT_FALSE(radio->Subscriber().has_value());

  fake->IndicateRegistration(SampleRegistration());
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  EXPECT_FALSE(radio->Subscriber().has_value());
  // A fresh SIM event is taken.
  fake->IndicateSubscriber(
      Srs(MbimBackend::ReadyStateInitialized, "208150000000009"));
  ASSERT_TRUE(WaitFor([&] { return radio->Subscriber().has_value(); }));
  EXPECT_EQ(radio->Subscriber()->subscriber_id, "208150000000009");
}

TEST(MbimRadioTest, PinAndFailedSubscriberDoNotAffectAvailabilityOrCache) {
  auto fake = std::make_shared<FakeControl>();
  auto radio =
      MbimRadio::FromTransportForTesting(std::make_unique<FakeTransport>(fake));
  ListenerLog listener;
  listener.Add(radio);
  CompleteInitialSync(fake.get(), RadioState{true, true});
  ASSERT_TRUE(listener.WaitFor(3));
  ASSERT_TRUE(WaitFor([&] { return radio->Available(); }));
  radio->Observe(SubscriberResult(1, Srs()));

  Result pin;
  pin.kind = MbimBackend::Kind::kPin;
  pin.error = Error::kFailed;
  pin.revision = 9;
  radio->Observe(pin);
  Result failed;
  failed.kind = MbimBackend::Kind::kSubscriber;
  failed.error = Error::kFailed;
  failed.revision = 2;
  failed.message = "malformed";
  radio->Observe(failed);
  Result stale = failed;
  stale.error = Error::kStale;
  stale.revision = 3;
  radio->Observe(stale);

  EXPECT_TRUE(radio->Available());
  ASSERT_TRUE(radio->Subscriber().has_value());
  EXPECT_EQ(radio->Subscriber()->subscriber_id, "208150000000001");
}

TEST(MbimRadioTest, SubscriberEventsReachListeners) {
  auto radio = MbimRadio::FromTransportForTesting(
      std::make_unique<FakeTransport>(std::make_shared<FakeControl>()));
  ListenerLog listener;
  listener.Add(radio);
  radio->Observe(SubscriberResult(1, Srs()));
  radio->Observe(HomeProviderResult(1, "20815"));
  ASSERT_TRUE(listener.WaitFor(2));
  EXPECT_EQ(listener.Results()[0].kind, MbimBackend::Kind::kSubscriber);
  EXPECT_EQ(listener.Results()[1].kind, MbimBackend::Kind::kHomeProvider);
}

}  // namespace
}  // namespace cuttlefish
