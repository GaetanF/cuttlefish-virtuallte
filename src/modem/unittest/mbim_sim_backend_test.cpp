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

#include <gio/gio.h>
#include <gtest/gtest.h>

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/fake_mbim_transport.h"

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;
using namespace cuttlefish::testing;
using Kind = MbimBackend::Kind;

struct Collected {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<Result> values;

  MbimBackend::Callback Callback() {
    return [this](Result result) {
      std::lock_guard lock(mutex);
      values.push_back(std::move(result));
      cv.notify_all();
    };
  }
  Result Wait(size_t count) {
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, 2s, [&] { return values.size() >= count; })) {
      ADD_FAILURE() << "Timed out waiting for callback " << count;
      return Result{};
    }
    return values[count - 1];
  }
  Result WaitForKind(size_t ordinal, Kind kind) {
    std::unique_lock lock(mutex);
    auto find = [&]() -> const Result* {
      size_t found = 0;
      for (const auto& value : values) {
        if (value.kind == kind && found++ == ordinal) return &value;
      }
      return nullptr;
    };
    if (!cv.wait_for(lock, 2s, [&] { return find() != nullptr; })) {
      ADD_FAILURE() << "Timed out waiting for kind " << static_cast<int>(kind);
      return Result{};
    }
    return *find();
  }
};

// Answers the three initial queries so the control lane becomes idle.
void CompleteInitialSync(FakeControl* fake) {
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, RadioState{true, true});
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));
  fake->FinishRegistration(0, RegistrationState{});
  ASSERT_TRUE(fake->WaitPacketServiceCalls(1));
  fake->FinishPacketService(0, PacketService{});
}

TEST(MbimSimBackendTest, SubscriberReadyStatusIsQueriedAndRevisioned) {
  auto fake = std::make_shared<FakeControl>();
  fake->subscriber_answer.telephone_numbers = {"+33612345678"};
  Collected observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  backend.QuerySubscriberReadyStatus(replies.Callback());
  backend.QuerySubscriberReadyStatus(replies.Callback());
  auto first = replies.Wait(1);
  auto second = replies.Wait(2);
  EXPECT_EQ(first.kind, Kind::kSubscriber);
  EXPECT_EQ(first.error, Error::kNone);
  ASSERT_TRUE(first.subscriber.has_value());
  EXPECT_EQ(first.subscriber->ready_state, MbimBackend::ReadyStateInitialized);
  EXPECT_EQ(first.subscriber->subscriber_id, "208901234567890");
  EXPECT_EQ(first.subscriber->sim_iccid, "8933012345678901234");
  ASSERT_EQ(first.subscriber->telephone_numbers.size(), 1u);
  EXPECT_EQ(first.subscriber->telephone_numbers[0], "+33612345678");
  EXPECT_GT(second.revision, first.revision);
}

TEST(MbimSimBackendTest, HeldSubscriberQueryDoesNotBlockRadio) {
  auto fake = std::make_shared<FakeControl>();
  fake->hold_subscriber = true;
  Collected observer, srs, radio;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get());
  backend.QuerySubscriberReadyStatus(srs.Callback());
  ASSERT_TRUE(fake->WaitSubscriberCalls(1));
  backend.Query(radio.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  EXPECT_EQ(radio.Wait(1).error, Error::kNone);
  {
    std::lock_guard lock(srs.mutex);
    EXPECT_TRUE(srs.values.empty());
  }
  fake->FinishSubscriber(0, DefaultSubscriberAnswer());
  EXPECT_EQ(srs.Wait(1).error, Error::kNone);
}

TEST(MbimSimBackendTest, HomeProviderRejectionKeepsConnection) {
  auto fake = std::make_shared<FakeControl>();
  Collected observer, replies, radio;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  backend.QueryHomeProvider(replies.Callback());
  auto rejected = replies.Wait(1);
  EXPECT_EQ(rejected.kind, Kind::kHomeProvider);
  EXPECT_EQ(rejected.error, Error::kRejected);
  EXPECT_EQ(rejected.status, 2u);
  CompleteInitialSync(fake.get());
  backend.Query(radio.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  EXPECT_EQ(radio.Wait(1).error, Error::kNone);
}

TEST(MbimSimBackendTest, HomeProviderIsReported) {
  auto fake = std::make_shared<FakeControl>();
  MbimBackend::HomeProvider provider;
  provider.provider_id = "20801";
  provider.provider_name = "Orange";
  provider.provider_state = 1;
  fake->home_provider_answer = provider;
  Collected observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  backend.QueryHomeProvider(replies.Callback());
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kNone);
  ASSERT_TRUE(reply.home_provider.has_value());
  EXPECT_EQ(reply.home_provider->provider_id, "20801");
  EXPECT_EQ(reply.home_provider->provider_name, "Orange");
}

TEST(MbimSimBackendTest, PinSetRejectionKeepsConnection) {
  auto fake = std::make_shared<FakeControl>();
  Collected observer, replies, radio;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  MbimBackend::PinRequest request;
  request.op = MbimBackend::PinOp::kSet;
  request.pin = "0000";
  backend.Pin(request, replies.Callback());
  auto rejected = replies.Wait(1);
  EXPECT_EQ(rejected.kind, Kind::kPin);
  EXPECT_EQ(rejected.error, Error::kRejected);
  EXPECT_EQ(rejected.status, MbimBackend::StatusNoDeviceSupport);
  ASSERT_TRUE(fake->WaitPinCalls(1));
  EXPECT_EQ(fake->pin_calls[0].pin, "0000");
  CompleteInitialSync(fake.get());
  backend.Query(radio.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  EXPECT_EQ(radio.Wait(1).error, Error::kNone);
}

TEST(MbimSimBackendTest, PinQueryAndListResultsAreReported) {
  auto fake = std::make_shared<FakeControl>();
  MbimBackend::PinResult answer;
  answer.pin_type = MbimBackend::PinTypePin1;
  answer.pin_state = MbimBackend::PinStateLocked;
  answer.remaining_attempts = 3;
  fake->pin_answer = answer;
  Collected observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  backend.Pin(MbimBackend::PinRequest{}, replies.Callback());
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kNone);
  ASSERT_TRUE(reply.pin.has_value());
  EXPECT_EQ(reply.pin->pin_state, MbimBackend::PinStateLocked);
  EXPECT_EQ(reply.pin->remaining_attempts, 3u);
}

TEST(MbimSimBackendTest, SubscriberIndicationIsObserved) {
  auto fake = std::make_shared<FakeControl>();
  Collected observer;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get());
  observer.WaitForKind(0, Kind::kRadio);
  auto status = DefaultSubscriberAnswer();
  status.subscriber_id = "310260000000001";
  fake->IndicateSubscriber(status);
  auto indication = observer.WaitForKind(0, Kind::kSubscriber);
  EXPECT_EQ(indication.error, Error::kNone);
  ASSERT_TRUE(indication.subscriber.has_value());
  EXPECT_EQ(indication.subscriber->subscriber_id, "310260000000001");
}

TEST(MbimSimBackendTest, SubscriberParseErrorIsNotFatal) {
  auto fake = std::make_shared<FakeControl>();
  Collected observer, radio;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get());
  fake->IndicateSubscriberParseError();
  auto indication = observer.WaitForKind(0, Kind::kSubscriber);
  EXPECT_EQ(indication.error, Error::kFailed);
  EXPECT_EQ(indication.message, "Malformed SUBSCRIBER_READY_STATUS indication");
  backend.Query(radio.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  EXPECT_EQ(radio.Wait(1).error, Error::kNone);
}

// Two queued SUBSCRIBER_READY_STATUS requests: each is compared with the
// indications that arrive while it is on the wire, not since it was queued.
TEST(MbimSimBackendTest, QueuedSubscriberAnswerSupersededByIndicationIsStale) {
  auto fake = std::make_shared<FakeControl>();
  fake->hold_subscriber = true;
  Collected observer, first, second;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get());
  backend.QuerySubscriberReadyStatus(first.Callback());
  backend.QuerySubscriberReadyStatus(second.Callback());
  ASSERT_TRUE(fake->WaitSubscriberCalls(1));
  auto old_sim = DefaultSubscriberAnswer();
  fake->FinishSubscriber(0, old_sim);
  const Result answered = first.Wait(1);
  EXPECT_EQ(answered.error, Error::kNone);
  ASSERT_TRUE(fake->WaitSubscriberCalls(2));

  auto new_sim = DefaultSubscriberAnswer();
  new_sim.subscriber_id = "208150000000002";
  new_sim.sim_iccid = "8933150000000000002";
  fake->IndicateSubscriber(new_sim);
  fake->FinishSubscriber(1, old_sim);  // the old SIM, answered late
  const Result indication = observer.WaitForKind(0, Kind::kSubscriber);
  const Result late = second.Wait(1);
  EXPECT_GT(indication.revision, answered.revision);
  EXPECT_EQ(late.error, Error::kStale);
  EXPECT_EQ(late.revision, indication.revision);
  ASSERT_TRUE(late.subscriber.has_value());
  EXPECT_EQ(late.subscriber->subscriber_id, "208150000000002");
}

// A transport that overrides none of the SIM methods.
class BareTransport : public MbimBackend::Transport {
 public:
  void Open(GCancellable*, OpenCallback callback) override { callback(""); }
  void Radio(std::optional<bool>, GCancellable*, RadioCallback) override {}
  void QueryRegistration(GCancellable*, RegistrationCallback) override {}
  void QueryPacketService(GCancellable*, PacketServiceCallback) override {}
  void SetRegistration(MbimBackend::RegistrationRequest, GCancellable*,
                       RegistrationCallback) override {}
  void SetPacketService(bool, GCancellable*, PacketServiceCallback) override {}
  void QueryConnect(uint32_t, GCancellable*, ConnectCallback) override {}
  void SetConnect(const MbimBackend::ConnectRequest&, GCancellable*,
                  ConnectCallback) override {}
  void QueryIpConfiguration(uint32_t, GCancellable*,
                            IpConfigurationCallback) override {}
  void SetIndicationHandler(IndicationCallback) override {}
  void SetDisconnectHandler(std::function<void(std::string)>) override {}
  void Close(std::function<void()> callback) override { callback(); }
};

TEST(MbimSimBackendTest, DefaultTransportRejectsSimRequests) {
  Collected observer, replies;
  MbimBackend backend(std::make_unique<BareTransport>(), observer.Callback());
  backend.QuerySubscriberReadyStatus(replies.Callback());
  backend.QueryHomeProvider(replies.Callback());
  backend.Pin(MbimBackend::PinRequest{}, replies.Callback());
  for (size_t i = 1; i <= 3; ++i) {
    auto reply = replies.Wait(i);
    EXPECT_EQ(reply.error, Error::kRejected);
    EXPECT_EQ(reply.status, MbimBackend::StatusNoDeviceSupport);
  }
}

// A SIM request the modem does not answer in time ends with kTimeout but
// leaves the modem usable, as a voice request does: one slow SIM answer must
// not drop the modem for the life of the process.
enum class SimKind { kSubscriber, kHomeProvider, kPin };

class MbimSimTimeoutTest : public ::testing::TestWithParam<SimKind> {
 protected:
  void Send(MbimBackend& backend, Collected& replies) {
    switch (GetParam()) {
      case SimKind::kSubscriber:
        backend.QuerySubscriberReadyStatus(replies.Callback());
        break;
      case SimKind::kHomeProvider:
        backend.QueryHomeProvider(replies.Callback());
        break;
      case SimKind::kPin: {
        MbimBackend::PinRequest query;
        query.op = MbimBackend::PinOp::kQuery;
        backend.Pin(query, replies.Callback());
        break;
      }
    }
  }
  bool WaitCalls(FakeControl* fake, size_t count) {
    switch (GetParam()) {
      case SimKind::kSubscriber:
        return fake->WaitSubscriberCalls(count);
      case SimKind::kHomeProvider:
        return fake->WaitHomeProviderCalls(count);
      case SimKind::kPin:
        return fake->WaitPinCalls(count);
    }
    return false;
  }
  // Completes request |index| late, with an answer or a transport failure
  // (what a cancelled libmbim command reports).
  void FinishLate(FakeControl* fake, size_t index, bool answer) {
    TransportError failure("Operation was cancelled");
    switch (GetParam()) {
      case SimKind::kSubscriber:
        if (answer) {
          fake->FinishSubscriber(index, DefaultSubscriberAnswer());
        } else {
          fake->FinishSubscriber(index, std::nullopt, failure);
        }
        break;
      case SimKind::kHomeProvider:
        if (answer) {
          fake->FinishHomeProvider(index, HomeProvider{"20801", "Op"});
        } else {
          fake->FinishHomeProvider(index, std::nullopt, failure);
        }
        break;
      case SimKind::kPin: {
        if (answer) {
          PinResult pin;
          pin.op = MbimBackend::PinOp::kQuery;
          fake->FinishPin(index, pin);
        } else {
          fake->FinishPin(index, std::nullopt, failure);
        }
        break;
      }
    }
  }
  static void SetHold(FakeControl* fake, bool hold) {
    std::lock_guard lock(fake->mutex);
    fake->hold_subscriber = fake->hold_home_provider = fake->hold_pin = hold;
  }
};

TEST_P(MbimSimTimeoutTest, TimeoutIsNotFatal) {
  for (bool late_answer : {true, false}) {
    SCOPED_TRACE(late_answer ? "late answer" : "late failure");
    auto fake = std::make_shared<FakeControl>();
    SetHold(fake.get(), true);
    Collected observer, replies, radio, next;
    MbimBackend backend(std::make_unique<FakeTransport>(fake),
                        observer.Callback(), 200ms);
    CompleteInitialSync(fake.get());
    observer.Wait(3);
    Send(backend, replies);
    ASSERT_TRUE(WaitCalls(fake.get(), 1));
    EXPECT_EQ(replies.Wait(1).error, Error::kTimeout);

    // The modem's late reply is ignored, whatever it is.
    FinishLate(fake.get(), 0, late_answer);

    // The control lane keeps working.
    backend.Query(radio.Callback());
    ASSERT_TRUE(fake->WaitRadioCalls(2));
    fake->FinishRadio(1, RadioState{true, true});
    EXPECT_EQ(radio.Wait(1).error, Error::kNone);

    // So does the SIM lane.
    SetHold(fake.get(), false);
    Send(backend, next);
    EXPECT_NE(next.Wait(1).error, Error::kUnavailable);
    EXPECT_NE(next.Wait(1).error, Error::kTimeout);
    {
      std::lock_guard lock(replies.mutex);
      EXPECT_EQ(replies.values.size(), 1u);
    }
    std::lock_guard lock(observer.mutex);
    for (const auto& value : observer.values) {
      EXPECT_EQ(value.error, Error::kNone);  // the modem was never lost
    }
  }
}

// The cancellation of an abandoned request may complete it before
// g_cancellable_cancel returns: that reply is ignored too.
TEST(MbimSimBackendTest, SynchronousCancellationIsIgnored) {
  auto fake = std::make_shared<FakeControl>();
  {
    std::lock_guard lock(fake->mutex);
    fake->hold_subscriber = true;
    fake->complete_subscriber_on_cancel = true;
  }
  Collected observer, replies, radio;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback(), 200ms);
  CompleteInitialSync(fake.get());
  observer.Wait(3);
  backend.QuerySubscriberReadyStatus(replies.Callback());
  ASSERT_TRUE(fake->WaitSubscriberCalls(1));
  EXPECT_EQ(replies.Wait(1).error, Error::kTimeout);

  backend.Query(radio.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  EXPECT_EQ(radio.Wait(1).error, Error::kNone);
  std::lock_guard lock(observer.mutex);
  for (const auto& value : observer.values) {
    EXPECT_EQ(value.error, Error::kNone);  // the modem was never lost
  }
}

INSTANTIATE_TEST_SUITE_P(Sim, MbimSimTimeoutTest,
                         ::testing::Values(SimKind::kSubscriber,
                                           SimKind::kHomeProvider,
                                           SimKind::kPin));

}  // namespace
}  // namespace cuttlefish
