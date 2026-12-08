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
#include <optional>
#include <string>
#include <vector>

typedef struct _GCancellable GCancellable;

namespace cuttlefish {

// Standalone MBIM radio backend. Callbacks run on the backend's thread and must
// not block, throw, or destroy the backend. No callback runs after destruction.
class MbimBackend {
 public:
  struct RadioState {
    bool hardware_on;
    bool software_on;
    bool IsOn() const { return hardware_on && software_on; }
  };

  // Mirrors MbimRegisterState (libmbim-glib). Kept in sync with libmbim-glib;
  // the numeric values match so transports can cast directly.
  enum RegisterState : int {
    RegisterStateUnknown = 0,
    RegisterStateDeregistered = 1,
    RegisterStateSearching = 2,
    RegisterStateHome = 3,
    RegisterStateRoaming = 4,
    RegisterStatePartner = 5,
    RegisterStateDenied = 6,
  };

  // Mirrors MbimRegisterMode (libmbim-glib).
  enum RegisterMode : int {
    RegisterModeUnknown = 0,
    RegisterModeAutomatic = 1,
    RegisterModeManual = 2,
  };

  // Mirrors MbimPacketServiceState (libmbim-glib).
  enum PacketServiceState : int {
    PacketServiceUnknown = 0,
    PacketServiceAttaching = 1,
    PacketServiceAttached = 2,
    PacketServiceDetaching = 3,
    PacketServiceDetached = 4,
  };

  // Mirrors MbimDataClass (libmbim-glib). Bitmask.
  enum DataClass : uint32_t {
    DataClassGprs = 1 << 0,
    DataClassEdge = 1 << 1,
    DataClassUmts = 1 << 2,
    DataClassHsdpa = 1 << 3,
    DataClassHsupa = 1 << 4,
    DataClassLte = 1 << 5,
    DataClass5gNsa = 1 << 6,
    DataClass5gSa = 1 << 7,
    DataClass1xRtt = 1 << 16,
    DataClass1xEvdo = 1 << 17,
    DataClass1xEvdoRevA = 1 << 18,
    DataClass1xEvdoRevB = 1 << 21,
  };

  struct RegistrationState {
    int register_state = RegisterStateUnknown;
    int register_mode = RegisterModeUnknown;
    uint32_t available_data_classes = 0;
    int cellular_class = 0;
    std::string provider_id;    // PLMN, e.g. "310260", when registered
    std::string provider_name;  // may be empty
    std::string roaming_text;   // may be empty

    bool IsRegistered() const {
      return register_state == RegisterStateHome ||
             register_state == RegisterStateRoaming ||
             register_state == RegisterStatePartner;
    }
  };

  struct PacketService {
    int state = PacketServiceUnknown;
    uint32_t highest_data_class = 0;  // DataClass bitmask
    uint64_t uplink_speed = 0;
    uint64_t downlink_speed = 0;

    // Treated as attached while attaching, to avoid churn across transitions.
    bool IsAttached() const {
      return state == PacketServiceAttached || state == PacketServiceAttaching;
    }
  };

  // Parameters for a REGISTER_STATE set, used to request manual network
  // registration. An empty provider_id with automatic mode asks the modem to
  // register automatically.
  struct RegistrationRequest {
    std::string provider_id;
    int action =
        RegisterModeAutomatic;  // RegisterModeAutomatic | RegisterModeManual
    uint32_t data_class = 0xffffffffu;  // bitmask of DataClass values
  };

  // Mirrors MbimActivationState (libmbim-glib).
  enum ActivationState : int {
    ActivationStateUnknown = 0,
    ActivationStateActivated = 1,
    ActivationStateActivating = 2,
    ActivationStateDeactivated = 3,
    ActivationStateDeactivating = 4,
  };

  // Mirrors MbimActivationCommand (libmbim-glib).
  enum ActivationCommand : int {
    ActivationCommandDeactivate = 0,
    ActivationCommandActivate = 1,
  };

  // Mirrors MbimContextIpType (libmbim-glib).
  enum ContextIpType : int {
    ContextIpTypeDefault = 0,
    ContextIpTypeIpv4 = 1,
    ContextIpTypeIpv6 = 2,
    ContextIpTypeIpv4v6 = 3,
    ContextIpTypeIpv4AndIpv6 = 4,
  };

  struct ConnectState {
    int activation_state = ActivationStateUnknown;
    int voice_call_state = 0;
    int ip_type = ContextIpTypeDefault;
    uint32_t session_id = 0;

    bool IsActivated() const {
      return activation_state == MbimBackend::ActivationStateActivated;
    }
  };

  // Parameters for a CONNECT set, carrying an activate or deactivate request.
  // access_string is the APN (e.g. "internet", "ims"); empty means the modem's
  // default.
  struct ConnectRequest {
    bool activate = true;
    uint32_t session_id = 0;
    std::string access_string;
    std::string user_name;
    std::string password;
    int ip_type = ContextIpTypeIpv4;
    int auth_protocol = 0;  // MBIM_AUTH_PROTOCOL_NONE
    int compression = 0;    // MBIM_COMPRESSION_NONE
  };

  struct IpConfiguration {
    uint32_t session_id = 0;
    uint32_t ipv4_available = 0;  // MbimIPConfigurationAvailableFlag bitmask
    uint32_t ipv4_address = 0;    // host byte order
    uint32_t ipv4_prefix_length = 24;
    uint32_t ipv4_gateway = 0;  // host byte order
    std::vector<uint32_t> ipv4_dns;
    uint32_t ipv4_mtu = 0;
  };

  // kRejected: the modem answered with a well-formed COMMAND_DONE carrying a
  // non-success status (or a network error). The request failed, but the
  // connection is healthy and stays available; Result::status has the code.
  enum class Error {
    kNone,
    kUnavailable,
    kFailed,
    kTimeout,
    kCancelled,
    kStale,
    kRejected,
  };

  enum class Kind {
    kRadio,
    kRegistration,
    kPacketService,
    kConnect,
    kIpConfiguration,
    kSms,
    kVoice,
    kSubscriber,
    kHomeProvider,
    kPin,
  };

  // Mirrors MbimStatusError (libmbim-glib), subset used by the services.
  enum StatusCode : uint32_t {
    StatusBusy = 1,
    StatusFailure = 2,
    StatusSimNotInserted = 3,
    StatusBadSim = 4,
    StatusPinRequired = 5,
    StatusPinDisabled = 6,
    StatusNotRegistered = 7,
    StatusNoDeviceSupport = 9,
    StatusContextNotActivated = 16,
    StatusInvalidParameters = 21,
    StatusInvalidMemoryIndex = 30,
    StatusMemoryFull = 31,
    StatusSmsUnknownSmscAddress = 100,
    StatusSmsNetworkTimeout = 101,
    StatusSmsLangNotSupported = 102,
    StatusSmsEncodingNotSupported = 103,
    StatusSmsFormatNotSupported = 104,
  };

  // ---- SMS service (MBIM_SERVICE_SMS) ----

  // Mirrors MbimSmsFlag (libmbim-glib).
  enum SmsFlag : uint32_t {
    SmsFlagAll = 0,
    SmsFlagIndex = 1,
    SmsFlagNew = 2,
    SmsFlagOld = 3,
    SmsFlagSent = 4,
    SmsFlagDraft = 5,
  };

  // Mirrors MbimSmsStatusFlag (libmbim-glib). Bitmask.
  enum SmsStatusFlag : uint32_t {
    SmsStatusFlagNone = 0,
    SmsStatusFlagMessageStoreFull = 1 << 0,
    SmsStatusFlagNewMessage = 1 << 1,
  };

  // Mirrors MbimSmsStatus (libmbim-glib).
  enum SmsStatus : uint32_t {
    SmsStatusNew = 0,
    SmsStatusOld = 1,
    SmsStatusDraft = 2,
    SmsStatusSent = 3,
  };

  enum class SmsOp {
    kConfiguration,  // query, or set when SmsRequest::set_configuration
    kSend,
    kRead,
    kDelete,
    kStoreStatus,
    // Only produced by indications.
    kReadIndication,
    kStoreStatusIndication,
  };

  struct SmsRecord {
    uint32_t index = 0;
    uint32_t status = SmsStatusNew;
    // 3GPP TS 27.005 PDU: [SCA length][SCA][TPDU], passed through unchanged.
    std::vector<uint8_t> pdu;
  };

  struct SmsRequest {
    SmsOp op = SmsOp::kConfiguration;
    bool set_configuration = false;  // kConfiguration: set PDU format
    std::string sc_address;          // kConfiguration set
    std::vector<uint8_t> pdu;        // kSend: [SCA length][SCA][TPDU]
    uint32_t flag = SmsFlagAll;      // kRead / kDelete
    uint32_t index = 0;              // kRead / kDelete with SmsFlagIndex
    // Zero means the backend default. A SEND completes only once the network
    // answered at the relay layer, which may take tens of seconds.
    std::chrono::milliseconds timeout{0};
  };

  struct SmsResult {
    SmsOp op = SmsOp::kConfiguration;
    uint32_t storage_state = 0;      // kConfiguration (MbimSmsStorageState)
    uint32_t format = 0;             // kConfiguration (MbimSmsFormat)
    uint32_t max_messages = 0;       // kConfiguration
    std::string sc_address;          // kConfiguration
    uint32_t message_reference = 0;  // kSend
    std::vector<SmsRecord> records;  // kRead / kReadIndication
    uint32_t status_flags = 0;       // kStoreStatus*: SmsStatusFlag bitmask
    uint32_t message_index = 0;      // kStoreStatus*
  };

  // ---- Voice service (VirtualLTE vendor extension, see
  // doc/virtuallte_voice_contract.md). MBIM has no standard call control. ----

  // 3GPP TS 27.007 +CLCC <stat> values.
  enum CallState : int {
    CallStateActive = 0,
    CallStateHeld = 1,
    CallStateDialing = 2,
    CallStateAlerting = 3,
    CallStateIncoming = 4,
    CallStateWaiting = 5,
    CallStateReleased = 6,  // terminal; the call no longer exists
  };

  enum class VoiceOp {
    kCapabilities,  // does the modem implement the voice service?
    kDial,
    kAnswer,
    kHangup,  // hang up / reject one call (call_id), or all when call_id == 0
    kDtmf,
    kList,
    kMute,  // uplink mute of the call audio (AT+CMUT)
    // Only produced by indications.
    kCallStateIndication,
  };

  struct VoiceCall {
    uint32_t call_id = 0;  // modem-assigned, non-zero
    int state = CallStateDialing;
    bool mobile_terminated = false;
    std::string number;
    uint32_t end_cause = 0;  // 3GPP TS 24.008 cause, when released
    // The modem explicitly reported early media for this call (in-band
    // ringback or announcements before it is answered): its audio is up
    // although the call is not active. Voice contract v1 cannot report it.
    bool early_media = false;
  };

  struct VoiceRequest {
    VoiceOp op = VoiceOp::kCapabilities;
    std::string number;             // kDial
    uint32_t call_id = 0;           // kAnswer / kHangup / kDtmf
    char dtmf = 0;                  // kDtmf: one of 0-9 * # A-D
    uint32_t dtmf_duration_ms = 0;  // kDtmf, 0 = modem default
    bool mute = false;              // kMute
  };

  struct VoiceResult {
    VoiceOp op = VoiceOp::kCapabilities;
    bool supported = false;        // kCapabilities: call control
    bool dtmf = false;             // kCapabilities: DTMF listed
    bool mute = false;             // kCapabilities: MUTE listed
    uint32_t audio_formats = 0;    // kCapabilities, see contract
    std::vector<VoiceCall> calls;  // kList, kCallStateIndication, kDial
  };

  // ---- SIM state (MBIM_SERVICE_BASIC_CONNECT) ----

  // Mirrors MbimSubscriberReadyState (libmbim-glib).
  enum SubscriberReadyState : int {
    ReadyStateNotInitialized = 0,
    ReadyStateInitialized = 1,
    ReadyStateSimNotInserted = 2,
    ReadyStateBadSim = 3,
    ReadyStateFailure = 4,
    ReadyStateNotActivated = 5,
    ReadyStateDeviceLocked = 6,
    ReadyStateNoEsimProfile = 7,
  };

  struct SubscriberReadyStatus {
    int ready_state = ReadyStateNotInitialized;
    std::string subscriber_id;  // IMSI
    std::string sim_iccid;
    uint32_t ready_info = 0;
    std::vector<std::string> telephone_numbers;
  };

  struct HomeProvider {
    std::string provider_id;  // MCC+MNC, 5 or 6 digits
    std::string provider_name;
    uint32_t provider_state = 0;
  };

  // Mirrors MbimPinType (libmbim-glib), subset.
  enum PinType : int {
    PinTypeUnknown = 0,
    PinTypePin1 = 2,
    PinTypePin2 = 3,
    PinTypePuk1 = 11,
    PinTypePuk2 = 12,
  };

  // Mirrors MbimPinState (libmbim-glib).
  enum PinState : int { PinStateUnlocked = 0, PinStateLocked = 1 };

  // Mirrors MbimPinOperation (libmbim-glib).
  enum PinOperation : int {
    PinOperationEnter = 0,
    PinOperationEnable = 1,
    PinOperationDisable = 2,
    PinOperationChange = 3,
  };

  // Mirrors MbimPinMode (libmbim-glib).
  enum PinMode : int {
    PinModeNotSupported = 0,
    PinModeEnabled = 1,
    PinModeDisabled = 2,
  };

  enum class PinOp { kQuery, kSet, kList };

  struct PinRequest {
    PinOp op = PinOp::kQuery;
    int pin_type = PinTypePin1;         // kSet
    int operation = PinOperationEnter;  // kSet
    std::string pin, new_pin;           // kSet
  };

  struct PinResult {
    PinOp op = PinOp::kQuery;
    int pin_type = PinTypeUnknown;              // kQuery / kSet
    int pin_state = PinStateUnlocked;           // kQuery / kSet
    uint32_t remaining_attempts = 0xffffffffu;  // kQuery / kSet
    int pin1_mode = PinModeNotSupported;        // kList
  };

  struct Result {
    Error error = Error::kNone;
    std::optional<RadioState> state;
    std::string message;
    // Monotonically increasing per payload kind. A consumer that marshals
    // callbacks from another thread must discard older revisions of that
    // kind.
    uint64_t revision = 0;
    Kind kind = Kind::kRadio;
    std::optional<RegistrationState> registration;
    std::optional<PacketService> packet_service;
    std::optional<ConnectState> connect;
    std::optional<IpConfiguration> ip_configuration;
    // MbimStatusError (or MbimNwError for CONNECT) when error == kRejected.
    uint32_t status = 0;
    std::optional<SmsResult> sms;
    std::optional<VoiceResult> voice;
    std::optional<SubscriberReadyStatus> subscriber;
    std::optional<HomeProvider> home_provider;
    std::optional<PinResult> pin;
  };
  using Callback = std::function<void(Result)>;
  using RequestId = uint64_t;

  // How a transport operation failed. An empty message means success.
  struct TransportError {
    std::string message;
    // A well-formed COMMAND_DONE with a failure status: not fatal.
    bool rejected = false;
    uint32_t status = 0;

    TransportError() = default;
    TransportError(std::string m) : message(std::move(m)) {}  // NOLINT
    TransportError(const char* m) : message(m) {}             // NOLINT
    static TransportError Rejected(uint32_t status, std::string message) {
      TransportError error(std::move(message));
      error.rejected = true;
      error.status = status;
      return error;
    }
  };

  // Test seam. All methods and callbacks must execute on the backend thread.
  // Close must cancel pending work and eventually invoke its callback.
  class Transport {
   public:
    using OpenCallback = std::function<void(std::string)>;
    using RadioCallback =
        std::function<void(std::optional<RadioState>, std::string)>;
    using RegistrationCallback =
        std::function<void(std::optional<RegistrationState>, std::string)>;
    using PacketServiceCallback =
        std::function<void(std::optional<PacketService>, std::string)>;
    using ConnectCallback =
        std::function<void(std::optional<ConnectState>, TransportError)>;
    using IpConfigurationCallback =
        std::function<void(std::optional<IpConfiguration>, TransportError)>;
    using SmsCallback =
        std::function<void(std::optional<SmsResult>, TransportError)>;
    using VoiceCallback =
        std::function<void(std::optional<VoiceResult>, TransportError)>;
    using SubscriberCallback = std::function<void(
        std::optional<SubscriberReadyStatus>, TransportError)>;
    using HomeProviderCallback =
        std::function<void(std::optional<HomeProvider>, TransportError)>;
    using PinCallback =
        std::function<void(std::optional<PinResult>, TransportError)>;
    // An unsolicited indication, carrying at most one payload.
    struct Indication {
      std::optional<RadioState> radio;
      std::optional<RegistrationState> registration;
      std::optional<PacketService> packet_service;
      std::optional<ConnectState> connect;
      std::optional<IpConfiguration> ip_configuration;
      std::optional<SmsResult> sms;
      std::optional<VoiceResult> voice;
      std::optional<SubscriberReadyStatus> subscriber;
      std::string
          error;  // non-empty if the indications payload failed to parse
      // The payload of an SMS indication could not be parsed. Not fatal: the
      // consumer re-reads the store instead.
      bool sms_parse_error = false;
      bool voice_parse_error = false;
      // The payload of a SUBSCRIBER_READY_STATUS indication could not be
      // parsed. Not fatal: the consumer queries the status again.
      bool subscriber_parse_error = false;
    };
    using IndicationCallback = std::function<void(Indication)>;

    virtual ~Transport() = default;
    virtual void Open(GCancellable* cancel, OpenCallback callback) = 0;
    virtual void Radio(std::optional<bool> set, GCancellable* cancel,
                       RadioCallback callback) = 0;
    virtual void QueryRegistration(GCancellable* cancel,
                                   RegistrationCallback callback) = 0;
    virtual void QueryPacketService(GCancellable* cancel,
                                    PacketServiceCallback callback) = 0;
    virtual void SetRegistration(RegistrationRequest request,
                                 GCancellable* cancel,
                                 RegistrationCallback callback) = 0;
    virtual void SetPacketService(bool attach, GCancellable* cancel,
                                  PacketServiceCallback callback) = 0;
    virtual void QueryConnect(uint32_t session_id, GCancellable* cancel,
                              ConnectCallback callback) = 0;
    virtual void SetConnect(const ConnectRequest& request, GCancellable* cancel,
                            ConnectCallback callback) = 0;
    virtual void QueryIpConfiguration(uint32_t session_id, GCancellable* cancel,
                                      IpConfigurationCallback callback) = 0;
    // Services a transport may not implement reject the request (not fatal).
    virtual void Sms(const SmsRequest& request, GCancellable* cancel,
                     SmsCallback callback) {
      (void)request;
      (void)cancel;
      callback(std::nullopt,
               TransportError::Rejected(StatusNoDeviceSupport,
                                        "SMS not supported by transport"));
    }
    virtual void Voice(const VoiceRequest& request, GCancellable* cancel,
                       VoiceCallback callback) {
      (void)cancel;
      if (request.op == VoiceOp::kCapabilities) {
        VoiceResult result;
        result.op = VoiceOp::kCapabilities;
        callback(result, {});
        return;
      }
      callback(std::nullopt,
               TransportError::Rejected(StatusNoDeviceSupport,
                                        "Voice not supported by transport"));
    }
    virtual void QuerySubscriberReadyStatus(GCancellable* cancel,
                                            SubscriberCallback callback) {
      (void)cancel;
      callback(std::nullopt,
               TransportError::Rejected(
                   StatusNoDeviceSupport,
                   "Subscriber ready status not supported by transport"));
    }
    virtual void QueryHomeProvider(GCancellable* cancel,
                                   HomeProviderCallback callback) {
      (void)cancel;
      callback(std::nullopt, TransportError::Rejected(
                                 StatusNoDeviceSupport,
                                 "Home provider not supported by transport"));
    }
    virtual void Pin(const PinRequest& request, GCancellable* cancel,
                     PinCallback callback) {
      (void)request;
      (void)cancel;
      callback(std::nullopt,
               TransportError::Rejected(StatusNoDeviceSupport,
                                        "PIN not supported by transport"));
    }
    virtual void SetIndicationHandler(IndicationCallback callback) = 0;
    virtual void SetDisconnectHandler(
        std::function<void(std::string)> callback) = 0;
    virtual void Close(std::function<void()> callback) = 0;
  };

  // Opening and the initial queries start immediately. The observer receives
  // the initial state or an error, and subsequent unsolicited state changes.
  explicit MbimBackend(
      std::string device, Callback observer,
      std::chrono::milliseconds timeout = std::chrono::seconds(10));
  MbimBackend(std::unique_ptr<Transport> transport, Callback observer,
              std::chrono::milliseconds timeout = std::chrono::seconds(10));
  ~MbimBackend();
  MbimBackend(const MbimBackend&) = delete;
  MbimBackend& operator=(const MbimBackend&) = delete;

  // Requests are serialized. Their deadlines include time spent in the queue.
  // An in-flight error, timeout or cancellation of a control or SMS request
  // makes the connection unavailable: create a new backend, since a SET may
  // have reached the modem. A voice or SIM request that times out ends with
  // kTimeout and the modem stays usable; its late reply is ignored.
  RequestId Query(Callback callback);
  RequestId Set(bool on, Callback callback);
  RequestId QueryRegistration(Callback callback);
  RequestId QueryPacketService(Callback callback);
  RequestId SetRegistration(RegistrationRequest request, Callback callback);
  RequestId SetPacketService(bool attach, Callback callback);
  RequestId QueryConnect(uint32_t session_id, Callback callback);
  RequestId SetConnect(ConnectRequest request, Callback callback);
  RequestId QueryIpConfiguration(uint32_t session_id, Callback callback);
  // SMS and voice requests run in their own serialized lanes so that a long
  // SMS_SEND (waiting for the network relay acknowledgement) or a call
  // operation never delays radio, registration or data requests.
  RequestId Sms(SmsRequest request, Callback callback);
  RequestId Voice(VoiceRequest request, Callback callback);
  // SIM requests run in their own lane: a slow SIM answer never delays radio,
  // registration or data requests. A rejection (SIM absent, PIN required...)
  // is a normal answer, not a connection failure.
  RequestId QuerySubscriberReadyStatus(Callback callback);
  RequestId QueryHomeProvider(Callback callback);
  RequestId Pin(PinRequest request, Callback callback);
  void Cancel(RequestId id);

 private:
  class Impl;
  std::shared_ptr<Impl> impl_;
};

// Turns off libmbim's message traces and shows no personal information in
// them. libmbim prints each message it sends or receives when traces are on,
// and a PIN set request carries the PIN and the new PIN. Called before the
// device is opened; the settings are process-wide.
void DisableLibmbimTraces();

}  // namespace cuttlefish
