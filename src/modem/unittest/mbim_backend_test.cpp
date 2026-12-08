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

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

#include <gio/gio.h>
#include <gtest/gtest.h>
#include <libmbim-glib.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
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

struct Results {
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
      return {Error::kTimeout, {}, "test timed out", 0};
    }
    return values[count - 1];
  }
  Result WaitForKind(size_t ordinal, MbimBackend::Kind kind) {
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, 2s, [&] {
          size_t found = 0;
          for (const auto& value : values) {
            if (value.kind == kind) {
              ++found;
            }
          }
          return found > ordinal;
        })) {
      ADD_FAILURE() << "Timed out waiting for " << static_cast<int>(kind)
                    << " callback " << ordinal;
      Result result;
      result.error = Error::kTimeout;
      result.message = "test timed out";
      return result;
    }
    size_t found = 0;
    for (const auto& value : values) {
      if (value.kind == kind && found++ == ordinal) {
        return value;
      }
    }
    ADD_FAILURE() << "unreachable";
    return Result{};
  }
};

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

TEST(MbimBackendTest, InitialQueriesAreIssuedAndReportedPerKind) {
  auto fake = std::make_shared<FakeControl>();
  Results observer;
  {
    MbimBackend backend(std::make_unique<FakeTransport>(fake),
                        observer.Callback());
    // The backend dispatches one request at a time, starting with the radio
    // query; registration and packet service follow once radio answers.
    ASSERT_TRUE(fake->WaitRadioCalls(1));
    EXPECT_EQ(fake->registration_calls.size(), 0u);
    EXPECT_EQ(fake->packet_service_calls.size(), 0u);
    CompleteInitialSync(fake.get(), RadioState{true, true});
    EXPECT_EQ(fake->radio_calls.size(), 1u);
    EXPECT_EQ(fake->registration_calls.size(), 1u);
    EXPECT_EQ(fake->packet_service_calls.size(), 1u);
    auto radio = observer.WaitForKind(0, MbimBackend::Kind::kRadio);
    EXPECT_EQ(radio.error, Error::kNone);
    EXPECT_TRUE(radio.state.has_value());
    EXPECT_TRUE(radio.state->IsOn());
    auto registration =
        observer.WaitForKind(0, MbimBackend::Kind::kRegistration);
    EXPECT_EQ(registration.error, Error::kNone);
    ASSERT_TRUE(registration.registration.has_value());
    EXPECT_EQ(registration.registration->provider_id, "310260");
    EXPECT_TRUE(registration.registration->IsRegistered());
    auto packet = observer.WaitForKind(0, MbimBackend::Kind::kPacketService);
    EXPECT_EQ(packet.error, Error::kNone);
    ASSERT_TRUE(packet.packet_service.has_value());
    EXPECT_TRUE(packet.packet_service->IsAttached());
  }
  EXPECT_TRUE(fake->closed);
}

TEST(MbimBackendTest, InitialQueryAndSerializedSetAndQuery) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  {
    MbimBackend backend(std::make_unique<FakeTransport>(fake),
                        observer.Callback());
    auto set_id = backend.Set(true, replies.Callback());
    auto query_id = backend.Query(replies.Callback());
    EXPECT_NE(set_id, query_id);
    CompleteInitialSync(fake.get(), RadioState{true, false});
    EXPECT_FALSE(
        observer.WaitForKind(0, MbimBackend::Kind::kRadio).state->IsOn());
    ASSERT_TRUE(fake->WaitRadioCalls(2));
    ASSERT_EQ(fake->radio_calls[1], true);
    fake->FinishRadio(1, RadioState{true, true});
    EXPECT_TRUE(replies.Wait(1).state->IsOn());
    ASSERT_TRUE(fake->WaitRadioCalls(3));
    EXPECT_FALSE(fake->radio_calls[2].has_value());
    fake->FinishRadio(2, RadioState{true, true});
    EXPECT_GT(replies.Wait(2).revision, replies.Wait(1).revision);
  }
  EXPECT_TRUE(fake->closed);
}

TEST(MbimBackendTest, IndicationSupersedesOutstandingResponse) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, false});
  observer.WaitForKind(0, MbimBackend::Kind::kRadio);
  backend.Set(true, replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->IndicateRadio({true, false});
  auto indication = observer.WaitForKind(1, MbimBackend::Kind::kRadio);
  fake->FinishRadio(1, RadioState{true, true});
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kStale);
  ASSERT_TRUE(reply.state.has_value());
  EXPECT_EQ(reply.state->software_on, indication.state->software_on);
  EXPECT_EQ(reply.revision, indication.revision);
}

TEST(MbimBackendTest,
     RegistrationIndicationSupersedesOutstandingRegistrationResponse) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, true});
  observer.WaitForKind(0, MbimBackend::Kind::kRegistration);
  backend.QueryRegistration(replies.Callback());
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  RegistrationState roaming = SampleRegistration();
  roaming.register_state = MbimBackend::RegisterStateRoaming;
  fake->IndicateRegistration(roaming);
  auto indication = observer.WaitForKind(1, MbimBackend::Kind::kRegistration);
  ASSERT_TRUE(indication.registration.has_value());
  EXPECT_EQ(indication.registration->register_state,
            MbimBackend::RegisterStateRoaming);
  RegistrationState home = SampleRegistration();
  fake->FinishRegistration(1, home);
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kStale);
  ASSERT_TRUE(reply.registration.has_value());
  EXPECT_EQ(reply.registration->register_state,
            MbimBackend::RegisterStateRoaming);
}

TEST(MbimBackendTest, RegistrationIndicationDoesNotAffectRadioRevision) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, true});
  observer.WaitForKind(0, MbimBackend::Kind::kRegistration);
  backend.Query(replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  RegistrationState roaming = SampleRegistration();
  roaming.register_state = MbimBackend::RegisterStateRoaming;
  fake->IndicateRegistration(roaming);
  // A registration indication must not supersede an in-flight radio query.
  fake->FinishRadio(1, RadioState{true, true});
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kNone);
}

TEST(MbimBackendTest, PacketServiceQueryAndSet) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, true});
  observer.WaitForKind(0, MbimBackend::Kind::kPacketService);
  backend.QueryPacketService(replies.Callback());
  ASSERT_TRUE(fake->WaitPacketServiceCalls(2));
  ASSERT_FALSE(fake->packet_service_calls[1].has_value());
  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->FinishPacketService(1, detached);
  auto query = replies.Wait(1);
  ASSERT_TRUE(query.packet_service.has_value());
  EXPECT_FALSE(query.packet_service->IsAttached());

  backend.SetPacketService(/*attach=*/true, replies.Callback());
  ASSERT_TRUE(fake->WaitPacketServiceCalls(3));
  ASSERT_TRUE(fake->packet_service_calls[2].has_value());
  EXPECT_TRUE(*fake->packet_service_calls[2]);
  fake->FinishPacketService(2, SamplePacketService());
  auto reply = replies.Wait(2);
  EXPECT_EQ(reply.error, Error::kNone);
  ASSERT_TRUE(reply.packet_service.has_value());
  EXPECT_TRUE(reply.packet_service->IsAttached());
}

TEST(MbimBackendTest, SetRegistrationSendsActionAndProvider) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, true});
  MbimBackend::RegistrationRequest request;
  request.provider_id = "310260";
  request.action = MbimBackend::RegisterModeManual;
  backend.SetRegistration(std::move(request), replies.Callback());
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  ASSERT_TRUE(fake->registration_calls[1].has_value());
  EXPECT_EQ(fake->registration_calls[1]->provider_id, "310260");
  EXPECT_EQ(fake->registration_calls[1]->action,
            MbimBackend::RegisterModeManual);
  RegistrationState home = SampleRegistration();
  fake->FinishRegistration(1, home);
  auto reply = replies.Wait(1);
  EXPECT_EQ(reply.error, Error::kNone);
  ASSERT_TRUE(reply.registration.has_value());
  EXPECT_EQ(reply.registration->provider_id, "310260");
}

TEST(MbimBackendTest, TimeoutInvalidatesConnectionAndIgnoresLateReply) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback(), 100ms);
  CompleteInitialSync(fake.get(), RadioState{true, false});
  backend.Set(true, replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  EXPECT_EQ(replies.Wait(1).error, Error::kTimeout);
  fake->FinishRadio(1, RadioState{true, true});
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(2).error, Error::kUnavailable);
}

TEST(MbimBackendTest, FailedRegistrationInitialQueryInvalidatesConnection) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, RadioState{true, true});
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));
  fake->FinishRegistration(0, std::nullopt, "registration failed");
  EXPECT_EQ(observer.WaitForKind(0, MbimBackend::Kind::kRegistration).error,
            Error::kFailed);
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(1).error, Error::kUnavailable);
}

TEST(MbimBackendTest, CancelQueuedRequestAndDisconnect) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, false});
  observer.WaitForKind(0, MbimBackend::Kind::kRadio);
  backend.Set(true, replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  auto queued = backend.Query(replies.Callback());
  backend.Cancel(queued);
  EXPECT_EQ(replies.Wait(1).error, Error::kCancelled);
  fake->Disconnect();
  EXPECT_EQ(replies.Wait(2).error, Error::kUnavailable);
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(3).error, Error::kUnavailable);
}

TEST(MbimBackendTest, OpenFailureAndShutdownPendingRequest) {
  auto fake = std::make_shared<FakeControl>();
  fake->open_error = "open failed";
  Results observer, replies;
  {
    MbimBackend backend(std::make_unique<FakeTransport>(fake),
                        observer.Callback());
    EXPECT_EQ(observer.Wait(1).error, Error::kUnavailable);
    backend.Query(replies.Callback());
    EXPECT_EQ(replies.Wait(1).error, Error::kUnavailable);
  }
  EXPECT_TRUE(fake->closed);

  auto second = std::make_shared<FakeControl>();
  Results initial;
  {
    MbimBackend backend(std::make_unique<FakeTransport>(second),
                        initial.Callback());
    ASSERT_TRUE(second->WaitRadioCalls(1));
  }
  EXPECT_EQ(initial.Wait(1).error, Error::kCancelled);
  EXPECT_TRUE(second->closed);
}

TEST(MbimBackendTest, ActiveCancellationInvalidatesConnection) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, false});
  auto id = backend.Set(true, replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  backend.Cancel(id);
  EXPECT_EQ(replies.Wait(1).error, Error::kCancelled);
  EXPECT_EQ(observer.Wait(4).error, Error::kCancelled);
  fake->FinishRadio(1, RadioState{true, true});
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(2).error, Error::kUnavailable);
}

TEST(MbimBackendTest, FailedOperationInvalidatesConnection) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback());
  CompleteInitialSync(fake.get(), RadioState{true, false});
  observer.WaitForKind(0, MbimBackend::Kind::kRadio);
  backend.Set(true, replies.Callback());
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, std::nullopt, "I/O error");
  EXPECT_EQ(replies.Wait(1).error, Error::kFailed);
  EXPECT_EQ(observer.Wait(4).error, Error::kFailed);
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(2).error, Error::kUnavailable);
}

TEST(MbimBackendTest, RealTransportReportsMissingDevice) {
  Results observer;
  {
    MbimBackend backend("/dev/cuttlefish-nonexistent-mbim-device",
                        observer.Callback(), 1s);
    auto result = observer.Wait(1);
    EXPECT_EQ(result.error, Error::kUnavailable);
    EXPECT_FALSE(result.message.empty());
  }
}

TEST(MbimBackendTest, OpeningHasDeadline) {
  auto fake = std::make_shared<FakeControl>();
  fake->hold_open = true;
  Results observer, replies;
  MbimBackend backend(std::make_unique<FakeTransport>(fake),
                      observer.Callback(), 50ms);
  EXPECT_EQ(observer.Wait(1).error, Error::kTimeout);
  backend.Query(replies.Callback());
  EXPECT_EQ(replies.Wait(1).error, Error::kUnavailable);
}

TEST(MbimBackendTest, ShutdownCancelsPendingOperation) {
  auto fake = std::make_shared<FakeControl>();
  Results observer, replies;
  {
    MbimBackend backend(std::make_unique<FakeTransport>(fake),
                        observer.Callback());
    CompleteInitialSync(fake.get(), RadioState{true, false});
    observer.WaitForKind(0, MbimBackend::Kind::kRadio);
    backend.Set(true, replies.Callback());
    ASSERT_TRUE(fake->WaitRadioCalls(2));
  }
  EXPECT_EQ(replies.Wait(1).error, Error::kCancelled);
  EXPECT_TRUE(fake->closed);
}

TEST(MbimBackendTest, LibmbimTracesAndPersonalInfoAreOff) {
  mbim_utils_set_traces_enabled(TRUE);
  mbim_utils_set_show_personal_info(TRUE);
  DisableLibmbimTraces();
  EXPECT_FALSE(mbim_utils_get_traces_enabled());
  EXPECT_FALSE(mbim_utils_get_show_personal_info());
}

}  // namespace
}  // namespace cuttlefish
