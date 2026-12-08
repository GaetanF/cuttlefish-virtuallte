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
#include <libmbim-glib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <thread>
#include <utility>

#include "cuttlefish/host/commands/modem_simulator/mbim_voice_codec.h"

namespace cuttlefish {

void DisableLibmbimTraces() {
  mbim_utils_set_traces_enabled(FALSE);
  mbim_utils_set_show_personal_info(FALSE);
}

namespace {

using State = MbimBackend::RadioState;
using RegistrationState = MbimBackend::RegistrationState;
using PacketService = MbimBackend::PacketService;
using RegistrationRequest = MbimBackend::RegistrationRequest;
using ConnectState = MbimBackend::ConnectState;
using IpConfiguration = MbimBackend::IpConfiguration;
using ConnectRequest = MbimBackend::ConnectRequest;
using Indication = MbimBackend::Transport::Indication;
using Transport = MbimBackend::Transport;

using TransportError = MbimBackend::TransportError;
using SmsRequest = MbimBackend::SmsRequest;
using SmsResult = MbimBackend::SmsResult;
using SmsOp = MbimBackend::SmsOp;
using VoiceRequest = MbimBackend::VoiceRequest;
using VoiceResult = MbimBackend::VoiceResult;
using SubscriberReadyStatus = MbimBackend::SubscriberReadyStatus;
using HomeProvider = MbimBackend::HomeProvider;
using PinRequest = MbimBackend::PinRequest;
using PinResult = MbimBackend::PinResult;
using PinOp = MbimBackend::PinOp;

std::string TakeError(GError* error) {
  if (!error) {
    return "Unknown MBIM error";
  }
  std::string message = error->message;
  g_error_free(error);
  return message;
}

// A COMMAND_DONE with a failure status is a request-level rejection; every
// other error (transport, timeout, malformed payload) is a connection failure.
TransportError ClassifyError(GError* error) {
  if (error && error->domain == MBIM_STATUS_ERROR) {
    const uint32_t status = static_cast<uint32_t>(error->code);
    return TransportError::Rejected(status, TakeError(error));
  }
  return TransportError(TakeError(error));
}

// Parses the various radio/register/packet messages. Exactly one of the
// indication/response parsers is used depending on the message type. When
// |error| is set on failure it is owned by the caller.
bool ParseRadio(const MbimMessage* message, bool is_indication, GError** error,
                State* out) {
  MbimRadioSwitchState hw = MBIM_RADIO_SWITCH_STATE_OFF;
  MbimRadioSwitchState sw = MBIM_RADIO_SWITCH_STATE_OFF;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_radio_state_notification_parse(message, &hw, &sw, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_radio_state_response_parse(message, &hw, &sw, error);
  }
  if (!ok) {
    return false;
  }
  if ((hw == MBIM_RADIO_SWITCH_STATE_ON || hw == MBIM_RADIO_SWITCH_STATE_OFF) &&
      (sw == MBIM_RADIO_SWITCH_STATE_ON || sw == MBIM_RADIO_SWITCH_STATE_OFF)) {
    *out = State{hw == MBIM_RADIO_SWITCH_STATE_ON,
                 sw == MBIM_RADIO_SWITCH_STATE_ON};
    return true;
  }
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                      "Invalid MBIM radio switch state");
  return false;
}

bool ParseRegistration(const MbimMessage* message, bool is_indication,
                       GError** error, RegistrationState* out) {
  MbimNwError nw_error = MBIM_NW_ERROR_NONE;
  MbimRegisterState register_state = MBIM_REGISTER_STATE_UNKNOWN;
  MbimRegisterMode register_mode = MBIM_REGISTER_MODE_UNKNOWN;
  // No data class. MBIM_DATA_CLASS_NONE is missing from libmbim 1.28
  // (Debian bookworm); zero is the same value in every version.
  MbimDataClass available_data_classes = static_cast<MbimDataClass>(0);
  MbimCellularClass current_cellular_class = MBIM_CELLULAR_CLASS_CDMA;
  MbimRegistrationFlag registration_flag = MBIM_REGISTRATION_FLAG_NONE;
  gchar* provider_id = nullptr;
  gchar* provider_name = nullptr;
  gchar* roaming_text = nullptr;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_register_state_notification_parse(
        message, &nw_error, &register_state, &register_mode,
        &available_data_classes, &current_cellular_class, &provider_id,
        &provider_name, &roaming_text, &registration_flag, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_register_state_response_parse(
        message, &nw_error, &register_state, &register_mode,
        &available_data_classes, &current_cellular_class, &provider_id,
        &provider_name, &roaming_text, &registration_flag, error);
    if (ok && nw_error != MBIM_NW_ERROR_NONE) {
      g_set_error(error, MBIM_CORE_ERROR, MBIM_CORE_ERROR_FAILED,
                  "Network registration failed (error %u)",
                  static_cast<unsigned>(nw_error));
      ok = FALSE;
    }
  }
  if (ok) {
    out->register_state = static_cast<int>(register_state);
    out->register_mode = static_cast<int>(register_mode);
    out->available_data_classes = static_cast<uint32_t>(available_data_classes);
    out->cellular_class = static_cast<int>(current_cellular_class);
    out->provider_id = provider_id ? provider_id : "";
    out->provider_name = provider_name ? provider_name : "";
    out->roaming_text = roaming_text ? roaming_text : "";
  }
  g_free(provider_id);
  g_free(provider_name);
  g_free(roaming_text);
  return ok;
}

bool ParseConnect(const MbimMessage* message, bool is_indication,
                  GError** error, ConnectState* out,
                  uint32_t* out_nw_error = nullptr) {
  guint32 session_id = 0;
  MbimActivationState activation_state = MBIM_ACTIVATION_STATE_UNKNOWN;
  MbimVoiceCallState voice_call_state = MBIM_VOICE_CALL_STATE_NONE;
  MbimContextIpType ip_type = MBIM_CONTEXT_IP_TYPE_DEFAULT;
  const MbimUuid* context_type = nullptr;
  guint32 nw_error = 0;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_connect_notification_parse(
        message, &session_id, &activation_state, &voice_call_state, &ip_type,
        &context_type, &nw_error, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_connect_response_parse(
        message, &session_id, &activation_state, &voice_call_state, &ip_type,
        &context_type, &nw_error, error);
    if (ok && nw_error != MBIM_NW_ERROR_NONE) {
      g_set_error(error, MBIM_CORE_ERROR, MBIM_CORE_ERROR_FAILED,
                  "Connect failed (network error %u)", nw_error);
      if (out_nw_error) {
        *out_nw_error = nw_error;
      }
      ok = FALSE;
    }
  }
  if (!ok) {
    return false;
  }
  out->session_id = session_id;
  out->activation_state = static_cast<int>(activation_state);
  out->voice_call_state = static_cast<int>(voice_call_state);
  out->ip_type = static_cast<int>(ip_type);
  return true;
}

bool ParseIpConfiguration(const MbimMessage* message, bool is_indication,
                          GError** error, IpConfiguration* out) {
  guint32 session_id = 0;
  MbimIPConfigurationAvailableFlag ipv4_available =
      MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_NONE;
  MbimIPConfigurationAvailableFlag ipv6_available =
      MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_NONE;
  guint32 ipv4_address_count = 0;
  MbimIPv4ElementArray* ipv4_address = nullptr;
  guint32 ipv6_address_count = 0;
  MbimIPv6ElementArray* ipv6_address = nullptr;
  const MbimIPv4* ipv4_gateway = nullptr;
  const MbimIPv6* ipv6_gateway = nullptr;
  guint32 ipv4_dns_count = 0;
  MbimIPv4* ipv4_dns = nullptr;
  guint32 ipv6_dns_count = 0;
  MbimIPv6* ipv6_dns = nullptr;
  guint32 ipv4_mtu = 0;
  guint32 ipv6_mtu = 0;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_ip_configuration_notification_parse(
        message, &session_id, &ipv4_available, &ipv6_available,
        &ipv4_address_count, &ipv4_address, &ipv6_address_count, &ipv6_address,
        &ipv4_gateway, &ipv6_gateway, &ipv4_dns_count, &ipv4_dns,
        &ipv6_dns_count, &ipv6_dns, &ipv4_mtu, &ipv6_mtu, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_ip_configuration_response_parse(
        message, &session_id, &ipv4_available, &ipv6_available,
        &ipv4_address_count, &ipv4_address, &ipv6_address_count, &ipv6_address,
        &ipv4_gateway, &ipv6_gateway, &ipv4_dns_count, &ipv4_dns,
        &ipv6_dns_count, &ipv6_dns, &ipv4_mtu, &ipv6_mtu, error);
  }
  if (!ok) {
    return false;
  }
  auto ip_to_u32 = [](const unsigned char* addr) {
    return (static_cast<uint32_t>(addr[0]) << 24) |
           (static_cast<uint32_t>(addr[1]) << 16) |
           (static_cast<uint32_t>(addr[2]) << 8) |
           static_cast<uint32_t>(addr[3]);
  };
  out->session_id = session_id;
  out->ipv4_available = static_cast<uint32_t>(ipv4_available);
  if (ipv4_address && ipv4_address_count > 0 && ipv4_address[0]) {
    out->ipv4_address = ip_to_u32(ipv4_address[0]->ipv4_address.addr);
    out->ipv4_prefix_length = ipv4_address[0]->on_link_prefix_length;
  }
  if (ipv4_gateway) {
    out->ipv4_gateway = ip_to_u32(ipv4_gateway->addr);
  }
  for (guint32 i = 0; i < ipv4_dns_count && ipv4_dns; ++i) {
    out->ipv4_dns.push_back(ip_to_u32(ipv4_dns[i].addr));
  }
  out->ipv4_mtu = ipv4_mtu;
  if (ipv4_address) {
    mbim_ipv4_element_array_free(ipv4_address);
  }
  if (ipv6_address) {
    mbim_ipv6_element_array_free(ipv6_address);
  }
  g_free(ipv4_dns);
  g_free(ipv6_dns);
  return true;
}

bool ParsePacketService(const MbimMessage* message, bool is_indication,
                        GError** error, PacketService* out) {
  guint32 nw_error = 0;
  MbimPacketServiceState state = MBIM_PACKET_SERVICE_STATE_UNKNOWN;
  MbimDataClass highest_data_class = static_cast<MbimDataClass>(0);
  guint64 uplink_speed = 0;
  guint64 downlink_speed = 0;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_packet_service_notification_parse(
        message, &nw_error, &state, &highest_data_class, &uplink_speed,
        &downlink_speed, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_packet_service_response_parse(
        message, &nw_error, &state, &highest_data_class, &uplink_speed,
        &downlink_speed, error);
    if (ok && nw_error != 0) {
      g_set_error(error, MBIM_CORE_ERROR, MBIM_CORE_ERROR_FAILED,
                  "Packet service failed (error %u)", nw_error);
      ok = FALSE;
    }
  }
  if (ok) {
    out->state = static_cast<int>(state);
    out->highest_data_class = static_cast<uint32_t>(highest_data_class);
    out->uplink_speed = uplink_speed;
    out->downlink_speed = downlink_speed;
  }
  return ok;
}

// SMS_READ response or indication. Only the PDU format is supported; the
// PDU bytes are passed through unchanged.
bool ParseSmsRead(const MbimMessage* message, bool is_indication,
                  GError** error, SmsResult* out) {
  MbimSmsFormat format = MBIM_SMS_FORMAT_PDU;
  guint32 count = 0;
  MbimSmsPduReadRecordArray* pdu_messages = nullptr;
  MbimSmsCdmaReadRecordArray* cdma_messages = nullptr;
  gboolean ok =
      is_indication
          ? mbim_message_sms_read_notification_parse(
                message, &format, &count, &pdu_messages, &cdma_messages, error)
          : mbim_message_sms_read_response_parse(
                message, &format, &count, &pdu_messages, &cdma_messages, error);
  if (ok && format != MBIM_SMS_FORMAT_PDU) {
    g_set_error(error, MBIM_CORE_ERROR, MBIM_CORE_ERROR_FAILED,
                "Unsupported SMS format %u", static_cast<unsigned>(format));
    ok = FALSE;
  }
  if (ok) {
    out->op = is_indication ? SmsOp::kReadIndication : SmsOp::kRead;
    for (guint32 i = 0; pdu_messages && i < count && pdu_messages[i]; ++i) {
      MbimBackend::SmsRecord record;
      record.index = pdu_messages[i]->message_index;
      record.status = pdu_messages[i]->message_status;
      record.pdu.assign(
          pdu_messages[i]->pdu_data,
          pdu_messages[i]->pdu_data + pdu_messages[i]->pdu_data_size);
      out->records.push_back(std::move(record));
    }
  }
  if (pdu_messages) {
    mbim_sms_pdu_read_record_array_free(pdu_messages);
  }
  if (cdma_messages) {
    mbim_sms_cdma_read_record_array_free(cdma_messages);
  }
  return ok;
}

bool ParseSmsStoreStatus(const MbimMessage* message, bool is_indication,
                         GError** error, SmsResult* out) {
  MbimSmsStatusFlag flag = MBIM_SMS_STATUS_FLAG_NONE;
  guint32 index = 0;
  gboolean ok = is_indication
                    ? mbim_message_sms_message_store_status_notification_parse(
                          message, &flag, &index, error)
                    : mbim_message_sms_message_store_status_response_parse(
                          message, &flag, &index, error);
  if (ok) {
    out->op =
        is_indication ? SmsOp::kStoreStatusIndication : SmsOp::kStoreStatus;
    out->status_flags = static_cast<uint32_t>(flag);
    out->message_index = index;
  }
  return ok;
}

bool ParseSubscriber(const MbimMessage* message, bool is_indication,
                     GError** error, SubscriberReadyStatus* out) {
  MbimSubscriberReadyState ready_state =
      MBIM_SUBSCRIBER_READY_STATE_NOT_INITIALIZED;
  gchar* subscriber_id = nullptr;
  gchar* sim_iccid = nullptr;
  MbimReadyInfoFlag ready_info = MBIM_READY_INFO_FLAG_NONE;
  guint32 count = 0;
  gchar** numbers = nullptr;
  gboolean ok;
  if (is_indication) {
    ok = mbim_message_subscriber_ready_status_notification_parse(
        message, &ready_state, &subscriber_id, &sim_iccid, &ready_info, &count,
        &numbers, error);
  } else {
    if (!mbim_message_response_get_result(
            message, MBIM_MESSAGE_TYPE_COMMAND_DONE, error)) {
      return false;
    }
    ok = mbim_message_subscriber_ready_status_response_parse(
        message, &ready_state, &subscriber_id, &sim_iccid, &ready_info, &count,
        &numbers, error);
  }
  if (ok) {
    out->ready_state = static_cast<int>(ready_state);
    out->subscriber_id = subscriber_id ? subscriber_id : "";
    out->sim_iccid = sim_iccid ? sim_iccid : "";
    out->ready_info = static_cast<uint32_t>(ready_info);
    for (guint32 i = 0; numbers && i < count && numbers[i]; ++i) {
      out->telephone_numbers.push_back(numbers[i]);
    }
  }
  g_free(subscriber_id);
  g_free(sim_iccid);
  g_strfreev(numbers);
  return ok;
}

bool ParseHomeProvider(const MbimMessage* message, GError** error,
                       HomeProvider* out) {
  if (!mbim_message_response_get_result(message, MBIM_MESSAGE_TYPE_COMMAND_DONE,
                                        error)) {
    return false;
  }
  MbimProvider* provider = nullptr;
  if (!mbim_message_home_provider_response_parse(message, &provider, error)) {
    return false;
  }
  if (provider) {
    out->provider_id = provider->provider_id ? provider->provider_id : "";
    out->provider_name = provider->provider_name ? provider->provider_name : "";
    out->provider_state = provider->provider_state;
    mbim_provider_free(provider);
  }
  return true;
}

// Only the PIN1 descriptor of PIN_LIST is retained.
bool ParsePin(const MbimMessage* message, PinOp op, GError** error,
              PinResult* out) {
  if (!mbim_message_response_get_result(message, MBIM_MESSAGE_TYPE_COMMAND_DONE,
                                        error)) {
    return false;
  }
  out->op = op;
  if (op == PinOp::kList) {
    MbimPinDesc* pin1 = nullptr;
    if (!mbim_message_pin_list_response_parse(
            message, &pin1, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, error)) {
      return false;
    }
    if (pin1) {
      out->pin1_mode = static_cast<int>(pin1->pin_mode);
      mbim_pin_desc_free(pin1);
    }
    return true;
  }
  MbimPinType pin_type = MBIM_PIN_TYPE_UNKNOWN;
  MbimPinState pin_state = MBIM_PIN_STATE_UNLOCKED;
  guint32 remaining = 0;
  if (!mbim_message_pin_response_parse(message, &pin_type, &pin_state,
                                       &remaining, error)) {
    return false;
  }
  out->pin_type = static_cast<int>(pin_type);
  out->pin_state = static_cast<int>(pin_state);
  out->remaining_attempts = remaining;
  return true;
}

guint TimeoutSeconds(std::chrono::milliseconds timeout) {
  if (timeout.count() <= 0) {
    return 30;
  }
  // The libmbim timeout must not fire before the backend deadline does.
  return static_cast<guint>((timeout.count() + 999) / 1000 + 1);
}

// Each libmbim completion is accounted for before closing the device. This
// keeps both the transport and GLib context alive until cancellation completes.
class LibmbimTransport final : public Transport {
 public:
  explicit LibmbimTransport(std::string path) : path_(std::move(path)) {}
  ~LibmbimTransport() override {
    if (device_) {
      g_object_unref(device_);
    }
  }

  void Open(GCancellable* cancel, OpenCallback callback) override {
    open_callback_ = std::move(callback);
    ++pending_;
    DisableLibmbimTraces();
    GFile* file = g_file_new_for_path(path_.c_str());
    mbim_device_new(file, cancel, &DeviceCreated, this);
    g_object_unref(file);
    open_cancel_ = G_CANCELLABLE(g_object_ref(cancel));
  }

  void SetIndicationHandler(IndicationCallback callback) override {
    indication_ = std::move(callback);
  }

  void SetDisconnectHandler(
      std::function<void(std::string)> callback) override {
    disconnect_ = std::move(callback);
  }

  void Radio(std::optional<bool> set, GCancellable* cancel,
             RadioCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = set.has_value()
                               ? mbim_message_radio_state_set_new(
                                     *set ? MBIM_RADIO_SWITCH_STATE_ON
                                          : MBIM_RADIO_SWITCH_STATE_OFF,
                                     &error)
                               : mbim_message_radio_state_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(
        message, cancel,
        [callback = std::move(callback)](MbimMessage* response,
                                         GError* error) mutable {
          State state;
          if (ParseRadio(response, /*is_notification=*/false, &error, &state)) {
            callback(state, "");
          } else {
            callback(std::nullopt, TakeError(error));
          }
        });
  }

  void QueryRegistration(GCancellable* cancel,
                         RegistrationCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_register_state_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              RegistrationState registration;
              if (ParseRegistration(response, /*is_notification=*/false, &error,
                                    &registration)) {
                callback(registration, "");
              } else {
                callback(std::nullopt, TakeError(error));
              }
            });
  }

  void SetRegistration(RegistrationRequest request, GCancellable* cancel,
                       RegistrationCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_register_state_set_new(
        request.provider_id.c_str(),
        static_cast<MbimRegisterAction>(request.action),
        static_cast<MbimDataClass>(request.data_class), &error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              RegistrationState registration;
              if (ParseRegistration(response, /*is_notification=*/false, &error,
                                    &registration)) {
                callback(registration, "");
              } else {
                callback(std::nullopt, TakeError(error));
              }
            });
  }

  void QueryPacketService(GCancellable* cancel,
                          PacketServiceCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_packet_service_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              PacketService packet;
              if (ParsePacketService(response, /*is_notification=*/false,
                                     &error, &packet)) {
                callback(packet, "");
              } else {
                callback(std::nullopt, TakeError(error));
              }
            });
  }

  void SetPacketService(bool attach, GCancellable* cancel,
                        PacketServiceCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_packet_service_set_new(
        attach ? MBIM_PACKET_SERVICE_ACTION_ATTACH
               : MBIM_PACKET_SERVICE_ACTION_DETACH,
        &error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              PacketService packet;
              if (ParsePacketService(response, /*is_notification=*/false,
                                     &error, &packet)) {
                callback(packet, "");
              } else {
                callback(std::nullopt, TakeError(error));
              }
            });
  }

  void QueryConnect(uint32_t session_id, GCancellable* cancel,
                    ConnectCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_connect_query_new(
        session_id, MBIM_ACTIVATION_STATE_UNKNOWN, MBIM_VOICE_CALL_STATE_NONE,
        MBIM_CONTEXT_IP_TYPE_DEFAULT,
        mbim_uuid_from_context_type(MBIM_CONTEXT_TYPE_INTERNET),
        /*nw_error=*/0, &error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              ConnectState connect;
              uint32_t nw_error = 0;
              if (ParseConnect(response, /*is_notification=*/false, &error,
                               &connect, &nw_error)) {
                callback(connect, {});
              } else if (nw_error != 0) {
                callback(std::nullopt,
                         TransportError::Rejected(nw_error, TakeError(error)));
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void SetConnect(const MbimBackend::ConnectRequest& request,
                  GCancellable* cancel, ConnectCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_connect_set_new(
        request.session_id,
        request.activate ? MBIM_ACTIVATION_COMMAND_ACTIVATE
                         : MBIM_ACTIVATION_COMMAND_DEACTIVATE,
        request.access_string.c_str(), request.user_name.c_str(),
        request.password.c_str(),
        static_cast<MbimCompression>(request.compression),
        static_cast<MbimAuthProtocol>(request.auth_protocol),
        static_cast<MbimContextIpType>(request.ip_type),
        mbim_uuid_from_context_type(MBIM_CONTEXT_TYPE_INTERNET), &error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              ConnectState connect;
              uint32_t nw_error = 0;
              if (ParseConnect(response, /*is_notification=*/false, &error,
                               &connect, &nw_error)) {
                callback(connect, {});
              } else if (nw_error != 0) {
                callback(std::nullopt,
                         TransportError::Rejected(nw_error, TakeError(error)));
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void QueryIpConfiguration(uint32_t session_id, GCancellable* cancel,
                            IpConfigurationCallback callback) override {
    GError* error = nullptr;
    // Query the full IPv4 configuration: address, gateway, DNS and MTU.
    MbimMessage* message = mbim_message_ip_configuration_query_new(
        session_id,
        static_cast<MbimIPConfigurationAvailableFlag>(
            MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_ADDRESS |
            MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_GATEWAY |
            MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_DNS |
            MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_MTU),
        MBIM_IP_CONFIGURATION_AVAILABLE_FLAG_NONE, /*ipv4_address_count=*/0,
        nullptr, /*ipv6_address_count=*/0, nullptr, nullptr, nullptr,
        /*ipv4_dns_server_count=*/0, nullptr,
        /*ipv6_dns_server_count=*/0, nullptr, /*ipv4_mtu=*/0,
        /*ipv6_mtu=*/0, &error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              IpConfiguration configuration;
              if (ParseIpConfiguration(response, /*is_notification=*/false,
                                       &error, &configuration)) {
                callback(configuration, {});
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void Sms(const SmsRequest& request, GCancellable* cancel,
           SmsCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = nullptr;
    switch (request.op) {
      case SmsOp::kConfiguration:
        message =
            request.set_configuration
                ? mbim_message_sms_configuration_set_new(
                      MBIM_SMS_FORMAT_PDU, request.sc_address.c_str(), &error)
                : mbim_message_sms_configuration_query_new(&error);
        break;
      case SmsOp::kSend: {
        MbimSmsPduSendRecord record;
        record.pdu_data_size = static_cast<guint32>(request.pdu.size());
        record.pdu_data = const_cast<guint8*>(request.pdu.data());
        message = mbim_message_sms_send_set_new(MBIM_SMS_FORMAT_PDU, &record,
                                                nullptr, &error);
        break;
      }
      case SmsOp::kRead:
        message = mbim_message_sms_read_query_new(
            MBIM_SMS_FORMAT_PDU, static_cast<MbimSmsFlag>(request.flag),
            request.index, &error);
        break;
      case SmsOp::kDelete:
        message = mbim_message_sms_delete_set_new(
            static_cast<MbimSmsFlag>(request.flag), request.index, &error);
        break;
      case SmsOp::kStoreStatus:
        message = mbim_message_sms_message_store_status_query_new(&error);
        break;
      case SmsOp::kReadIndication:
      case SmsOp::kStoreStatusIndication:
        break;
    }
    if (!message) {
      // Nothing reached the modem: an encoding error is not fatal.
      callback(std::nullopt,
               TransportError::Rejected(
                   MbimBackend::StatusInvalidParameters,
                   error ? TakeError(error) : "Invalid SMS request"));
      return;
    }
    Command(
        message, cancel,
        [op = request.op, callback = std::move(callback)](
            MbimMessage* response, GError* error) mutable {
          if (!response ||
              !mbim_message_response_get_result(
                  response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error)) {
            callback(std::nullopt, ClassifyError(error));
            return;
          }
          SmsResult result;
          result.op = op;
          bool ok = true;
          switch (op) {
            case SmsOp::kConfiguration: {
              MbimSmsStorageState storage =
                  MBIM_SMS_STORAGE_STATE_NOT_INITIALIZED;
              MbimSmsFormat format = MBIM_SMS_FORMAT_PDU;
              guint32 max_messages = 0;
              guint32 cdma_size = 0;
              gchar* sc_address = nullptr;
              ok = mbim_message_sms_configuration_response_parse(
                  response, &storage, &format, &max_messages, &cdma_size,
                  &sc_address, &error);
              if (ok) {
                result.storage_state = static_cast<uint32_t>(storage);
                result.format = static_cast<uint32_t>(format);
                result.max_messages = max_messages;
                result.sc_address = sc_address ? sc_address : "";
              }
              g_free(sc_address);
              break;
            }
            case SmsOp::kSend: {
              guint32 reference = 0;
              ok = mbim_message_sms_send_response_parse(response, &reference,
                                                        &error);
              result.message_reference = reference;
              break;
            }
            case SmsOp::kRead:
              ok = ParseSmsRead(response, /*is_indication=*/false, &error,
                                &result);
              break;
            case SmsOp::kDelete:
              break;
            case SmsOp::kStoreStatus:
              ok = ParseSmsStoreStatus(response, /*is_indication=*/false,
                                       &error, &result);
              break;
            case SmsOp::kReadIndication:
            case SmsOp::kStoreStatusIndication:
              break;
          }
          if (ok) {
            callback(std::move(result), {});
          } else {
            callback(std::nullopt, TakeError(error));
          }
        },
        TimeoutSeconds(request.timeout));
  }

  void Voice(const VoiceRequest& request, GCancellable* cancel,
             VoiceCallback callback) override {
    using namespace virtuallte_voice;
    if (request.op == MbimBackend::VoiceOp::kCapabilities) {
      QueryVoiceCapabilities(cancel, std::move(callback));
      return;
    }
    if (voice_service_ == 0) {
      callback(std::nullopt,
               TransportError::Rejected(MbimBackend::StatusNoDeviceSupport,
                                        "Modem has no voice service"));
      return;
    }
    uint32_t cid = 0;
    MbimMessageCommandType type = MBIM_MESSAGE_COMMAND_TYPE_SET;
    std::vector<uint8_t> payload;
    switch (request.op) {
      case MbimBackend::VoiceOp::kDial:
        cid = kCidDial;
        payload = EncodeDial(request.number);
        break;
      case MbimBackend::VoiceOp::kAnswer:
        cid = kCidAnswer;
        payload = EncodeCallId(request.call_id);
        break;
      case MbimBackend::VoiceOp::kHangup:
        cid = kCidHangup;
        payload = EncodeCallId(request.call_id);
        break;
      case MbimBackend::VoiceOp::kDtmf:
        cid = kCidDtmf;
        payload =
            EncodeDtmf(request.call_id, request.dtmf, request.dtmf_duration_ms);
        break;
      case MbimBackend::VoiceOp::kList:
        cid = kCidCallList;
        type = MBIM_MESSAGE_COMMAND_TYPE_QUERY;
        break;
      case MbimBackend::VoiceOp::kMute:
        cid = kCidMute;
        payload = EncodeMute(request.mute);
        break;
      default:
        callback(std::nullopt,
                 TransportError::Rejected(MbimBackend::StatusInvalidParameters,
                                          "Invalid voice request"));
        return;
    }
    MbimMessage* message = mbim_message_command_new(
        0, static_cast<MbimService>(voice_service_), cid, type);
    if (!payload.empty()) {
      mbim_message_command_append(message, payload.data(),
                                  static_cast<guint32>(payload.size()));
    }
    Command(message, cancel,
            [op = request.op, callback = std::move(callback)](
                MbimMessage* response, GError* error) mutable {
              if (!response ||
                  !mbim_message_response_get_result(
                      response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error)) {
                callback(std::nullopt, ClassifyError(error));
                return;
              }
              VoiceResult result;
              result.op = op;
              if (op == MbimBackend::VoiceOp::kDial ||
                  op == MbimBackend::VoiceOp::kList) {
                guint32 length = 0;
                const guint8* buffer =
                    mbim_message_command_done_get_raw_information_buffer(
                        response, &length);
                auto calls = DecodeCallList(buffer, buffer ? length : 0);
                if (!calls) {
                  callback(std::nullopt, "Malformed voice CALL_LIST");
                  return;
                }
                result.calls = std::move(*calls);
              }
              callback(std::move(result), {});
            });
  }

  void QuerySubscriberReadyStatus(GCancellable* cancel,
                                  SubscriberCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message =
        mbim_message_subscriber_ready_status_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              SubscriberReadyStatus status;
              if (response && ParseSubscriber(response, /*is_indication=*/false,
                                              &error, &status)) {
                callback(std::move(status), {});
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void QueryHomeProvider(GCancellable* cancel,
                         HomeProviderCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_home_provider_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(message, cancel,
            [callback = std::move(callback)](MbimMessage* response,
                                             GError* error) mutable {
              HomeProvider provider;
              if (response && ParseHomeProvider(response, &error, &provider)) {
                callback(std::move(provider), {});
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void Pin(const PinRequest& request, GCancellable* cancel,
           PinCallback callback) override {
    GError* error = nullptr;
    MbimMessage* message = nullptr;
    switch (request.op) {
      case PinOp::kQuery:
        message = mbim_message_pin_query_new(&error);
        break;
      case PinOp::kSet:
        message = mbim_message_pin_set_new(
            static_cast<MbimPinType>(request.pin_type),
            static_cast<MbimPinOperation>(request.operation),
            request.pin.c_str(), request.new_pin.c_str(), &error);
        break;
      case PinOp::kList:
        message = mbim_message_pin_list_query_new(&error);
        break;
    }
    if (!message) {
      // Nothing reached the modem: an encoding error is not fatal.
      callback(std::nullopt,
               TransportError::Rejected(
                   MbimBackend::StatusInvalidParameters,
                   error ? TakeError(error) : "Invalid PIN request"));
      return;
    }
    Command(message, cancel,
            [op = request.op, callback = std::move(callback)](
                MbimMessage* response, GError* error) mutable {
              PinResult result;
              if (response && ParsePin(response, op, &error, &result)) {
                callback(std::move(result), {});
              } else {
                callback(std::nullopt, ClassifyError(error));
              }
            });
  }

  void Close(std::function<void()> callback) override {
    closing_ = true;
    indication_ = {};
    disconnect_ = {};
    close_callback_ = std::move(callback);
    MaybeClose();
  }

 private:
  // The voice service is optional: it exists only when the modem lists the
  // VirtualLTE voice UUID in DEVICE_SERVICES, with the CIDs of call control.
  // A standard MBIM modem does not: the capability is then reported as
  // unsupported and every call operation is rejected. DTMF and MUTE are
  // offered only when their CIDs are listed too.
  void QueryVoiceCapabilities(GCancellable* cancel, VoiceCallback callback) {
    GError* error = nullptr;
    MbimMessage* message = mbim_message_device_services_query_new(&error);
    if (!message) {
      callback(std::nullopt, TakeError(error));
      return;
    }
    Command(
        message, cancel,
        [this, cancel, callback = std::move(callback)](MbimMessage* response,
                                                       GError* error) mutable {
          guint32 count = 0;
          guint32 max_dss = 0;
          MbimDeviceServiceElementArray* services = nullptr;
          if (!response ||
              !mbim_message_response_get_result(
                  response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error) ||
              !mbim_message_device_services_response_parse(
                  response, &count, &max_dss, &services, &error)) {
            callback(std::nullopt, ClassifyError(error));
            return;
          }
          MbimUuid voice_uuid;
          memcpy(voice_uuid.a, virtuallte_voice::kServiceUuid, 16);
          bool listed = false;
          virtuallte_voice::ListedOperations operations;
          for (guint32 i = 0; services && i < count && services[i]; ++i) {
            if (mbim_uuid_cmp(&services[i]->device_service_id, &voice_uuid)) {
              listed = true;
              operations = virtuallte_voice::OperationsFromCids(
                  services[i]->cids, services[i]->cids_count);
            }
          }
          mbim_device_service_element_array_free(services);
          if (!listed || !operations.call_control) {
            VoiceResult result;
            result.op = MbimBackend::VoiceOp::kCapabilities;
            // Listed without the CIDs of call control: no more usable than
            // absent. CallService logs that the modem has no voice service.
            callback(std::move(result), {});
            return;
          }
          if (voice_service_ == 0) {
            voice_service_ =
                mbim_register_custom_service(&voice_uuid, "virtuallte-voice");
          }
          QueryVoiceFormats(cancel, operations, std::move(callback));
        });
  }

  void QueryVoiceFormats(GCancellable* cancel,
                         virtuallte_voice::ListedOperations operations,
                         VoiceCallback callback) {
    MbimMessage* message = mbim_message_command_new(
        0, static_cast<MbimService>(voice_service_),
        virtuallte_voice::kCidCapabilities, MBIM_MESSAGE_COMMAND_TYPE_QUERY);
    Command(message, cancel,
            [operations, callback = std::move(callback)](
                MbimMessage* response, GError* error) mutable {
              if (!response ||
                  !mbim_message_response_get_result(
                      response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error)) {
                callback(std::nullopt, ClassifyError(error));
                return;
              }
              guint32 length = 0;
              const guint8* buffer =
                  mbim_message_command_done_get_raw_information_buffer(response,
                                                                       &length);
              auto formats = virtuallte_voice::DecodeCapabilities(
                  buffer, buffer ? length : 0);
              VoiceResult result;
              result.op = MbimBackend::VoiceOp::kCapabilities;
              // An unknown contract version is reported as unsupported
              // rather than guessed at.
              result.supported = formats.has_value();
              result.dtmf = result.supported && operations.dtmf;
              result.mute = result.supported && operations.mute;
              result.audio_formats = formats.value_or(0);
              callback(std::move(result), {});
            });
  }

  // Sends |message| and invokes |handle| with the response (or null on
  // transport failure). |handle| owns any GError passed to it.
  template <typename Callback>
  void Command(MbimMessage* message, GCancellable* cancel, Callback handle,
               guint timeout_seconds = 30) {
    struct Trampoline {
      LibmbimTransport* self;
      Callback handle;
    };
    auto* trampoline = new Trampoline{this, std::move(handle)};
    ++pending_;
    mbim_device_command(
        device_, message, timeout_seconds, cancel,
        [](GObject* object, GAsyncResult* result, gpointer data) {
          std::unique_ptr<Trampoline> trampoline(
              static_cast<Trampoline*>(data));
          GError* error = nullptr;
          MbimMessage* response =
              mbim_device_command_finish(MBIM_DEVICE(object), result, &error);
          trampoline->handle(response, error);
          if (response) {
            mbim_message_unref(response);
          }
          trampoline->self->Finished();
        },
        trampoline);
    mbim_message_unref(message);
  }

  static void DeviceCreated(GObject*, GAsyncResult* result, gpointer data) {
    auto* self = static_cast<LibmbimTransport*>(data);
    GError* error = nullptr;
    self->device_ = mbim_device_new_finish(result, &error);
    if (!self->device_) {
      g_clear_object(&self->open_cancel_);
      self->open_callback_(TakeError(error));
      self->Finished();
      return;
    }
    g_signal_connect(self->device_, MBIM_DEVICE_SIGNAL_INDICATE_STATUS,
                     G_CALLBACK(Indication), self);
    g_signal_connect(self->device_, MBIM_DEVICE_SIGNAL_REMOVED,
                     G_CALLBACK(+[](MbimDevice*, gpointer data) {
                       auto* self = static_cast<LibmbimTransport*>(data);
                       if (self->disconnect_)
                         self->disconnect_("MBIM device removed");
                     }),
                     self);
    g_signal_connect(
        self->device_, MBIM_DEVICE_SIGNAL_ERROR,
        G_CALLBACK(+[](MbimDevice*, GError* error, gpointer data) {
          auto* self = static_cast<LibmbimTransport*>(data);
          if (self->disconnect_) {
            self->disconnect_(error ? error->message : "MBIM device error");
          }
        }),
        self);
    ++self->pending_;
    mbim_device_open(
        self->device_, 30, self->open_cancel_,
        [](GObject* object, GAsyncResult* result, gpointer data) {
          auto* self = static_cast<LibmbimTransport*>(data);
          GError* error = nullptr;
          bool ok =
              mbim_device_open_finish(MBIM_DEVICE(object), result, &error);
          g_clear_object(&self->open_cancel_);
          self->opened_ = ok;
          self->open_callback_(ok ? "" : TakeError(error));
          self->Finished();
        },
        self);
    self->Finished();
  }

  static void Indication(MbimDevice*, MbimMessage* message, gpointer data) {
    auto* self = static_cast<LibmbimTransport*>(data);
    if (!self->indication_) {
      return;
    }
    const guint service = mbim_message_indicate_status_get_service(message);
    if (service == MBIM_SERVICE_SMS) {
      self->SmsIndication(message);
      return;
    }
    if (self->voice_service_ != 0 && service == self->voice_service_) {
      self->VoiceIndication(message);
      return;
    }
    if (service != MBIM_SERVICE_BASIC_CONNECT) {
      return;
    }
    GError* error = nullptr;
    Transport::Indication indication;
    switch (mbim_message_indicate_status_get_cid(message)) {
      case MBIM_CID_BASIC_CONNECT_RADIO_STATE: {
        State state;
        if (ParseRadio(message, /*is_notification=*/true, &error, &state)) {
          indication.radio = state;
        }
        break;
      }
      case MBIM_CID_BASIC_CONNECT_REGISTER_STATE: {
        RegistrationState registration;
        if (ParseRegistration(message, /*is_notification=*/true, &error,
                              &registration)) {
          indication.registration = std::move(registration);
        }
        break;
      }
      case MBIM_CID_BASIC_CONNECT_PACKET_SERVICE: {
        PacketService packet;
        if (ParsePacketService(message, /*is_notification=*/true, &error,
                               &packet)) {
          indication.packet_service = std::move(packet);
        }
        break;
      }
      case MBIM_CID_BASIC_CONNECT_CONNECT: {
        ConnectState connect;
        if (ParseConnect(message, /*is_notification=*/true, &error, &connect)) {
          indication.connect = std::move(connect);
        }
        break;
      }
      case MBIM_CID_BASIC_CONNECT_IP_CONFIGURATION: {
        IpConfiguration configuration;
        if (ParseIpConfiguration(message, /*is_notification=*/true, &error,
                                 &configuration)) {
          indication.ip_configuration = std::move(configuration);
        }
        break;
      }
      case MBIM_CID_BASIC_CONNECT_SUBSCRIBER_READY_STATUS: {
        SubscriberReadyStatus status;
        if (ParseSubscriber(message, /*is_indication=*/true, &error, &status)) {
          indication.subscriber = std::move(status);
        } else {
          // Not fatal: the consumer queries the status again.
          g_clear_error(&error);
          indication.subscriber_parse_error = true;
        }
        break;
      }
      default:
        return;
    }
    if (error) {
      indication.error = TakeError(error);
    }
    self->indication_(std::move(indication));
  }

  // A malformed SMS indication is not fatal: the consumer re-reads the store.
  void SmsIndication(MbimMessage* message) {
    GError* error = nullptr;
    Transport::Indication indication;
    SmsResult sms;
    bool ok = false;
    switch (mbim_message_indicate_status_get_cid(message)) {
      case MBIM_CID_SMS_READ:
        sms.op = SmsOp::kReadIndication;
        ok = ParseSmsRead(message, /*is_indication=*/true, &error, &sms);
        break;
      case MBIM_CID_SMS_MESSAGE_STORE_STATUS:
        sms.op = SmsOp::kStoreStatusIndication;
        ok = ParseSmsStoreStatus(message, /*is_indication=*/true, &error, &sms);
        break;
      default:
        return;
    }
    if (!ok) {
      g_clear_error(&error);
      sms.records.clear();
      indication.sms_parse_error = true;
    }
    indication.sms = std::move(sms);
    indication_(std::move(indication));
  }

  void VoiceIndication(MbimMessage* message) {
    if (mbim_message_indicate_status_get_cid(message) !=
        virtuallte_voice::kCidCallList) {
      return;
    }
    guint32 length = 0;
    const guint8* buffer =
        mbim_message_indicate_status_get_raw_information_buffer(message,
                                                                &length);
    Transport::Indication indication;
    auto calls = virtuallte_voice::DecodeCallList(buffer, buffer ? length : 0);
    VoiceResult voice;
    voice.op = MbimBackend::VoiceOp::kCallStateIndication;
    if (!calls) {
      // Not fatal: the consumer re-lists the calls instead.
      indication.voice_parse_error = true;
    } else {
      voice.calls = std::move(*calls);
    }
    indication.voice = std::move(voice);
    indication_(std::move(indication));
  }

  void Finished() {
    --pending_;
    MaybeClose();
  }

  void MaybeClose() {
    if (!closing_ || pending_ || close_started_) {
      return;
    }
    close_started_ = true;
    if (!device_ || !opened_) {
      close_callback_();
      return;
    }
    mbim_device_close(
        device_, 3, nullptr,
        [](GObject* object, GAsyncResult* result, gpointer data) {
          auto* self = static_cast<LibmbimTransport*>(data);
          GError* error = nullptr;
          mbim_device_close_finish(MBIM_DEVICE(object), result, &error);
          g_clear_error(&error);
          self->close_callback_();
        },
        this);
  }

  std::string path_;
  guint voice_service_ = 0;
  MbimDevice* device_ = nullptr;
  GCancellable* open_cancel_ = nullptr;
  OpenCallback open_callback_;
  IndicationCallback indication_;
  std::function<void(std::string)> disconnect_;
  std::function<void()> close_callback_;
  int pending_ = 0;
  bool opened_ = false;
  bool closing_ = false;
  bool close_started_ = false;
};

}  // namespace

// The Impl is shared with the backend thread: an MbimBackend may be
// destroyed from any thread, including the backend thread itself (e.g. when
// the last reference to the owning MbimRadio is dropped inside a backend
// callback). The backend thread keeps the Impl alive until its loop exits,
// so members stay valid no matter which thread destroys MbimBackend.
class MbimBackend::Impl : public std::enable_shared_from_this<Impl> {
 public:
  Impl(std::unique_ptr<Transport> transport, Callback observer,
       std::chrono::milliseconds timeout)
      : transport_(std::move(transport)),
        observer_(std::move(observer)),
        timeout_(std::max(timeout, std::chrono::milliseconds(1))),
        context_(g_main_context_new()),
        loop_(g_main_loop_new(context_, false)),
        open_cancel_(g_cancellable_new()) {}

  // Starts the backend thread. Must be called once, right after creation.
  void StartThread() {
    std::shared_ptr<Impl> self = shared_from_this();
    thread_ = std::thread([self] {
      g_main_context_push_thread_default(self->context_);
      self->Start();
      g_main_loop_run(self->loop_);
      g_main_context_pop_thread_default(self->context_);
    });
  }

  // Requests the loop to stop and joins it, unless called from the backend
  // thread itself. Idempotent and safe to call from any thread.
  void Shutdown() {
    if (shutdown_started_.exchange(true)) {
      return;
    }
    Post([this] { Stop(); });
    if (thread_.joinable() && thread_.get_id() == std::this_thread::get_id()) {
      // Destroying from the backend thread: the thread will exit once Stop()
      // makes the loop quit; the thread's own shared_ptr keeps this object
      // alive until then. Leave it detached.
      thread_.detach();
      return;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  ~Impl() {
    Shutdown();
    g_object_unref(open_cancel_);
    g_main_loop_unref(loop_);
    g_main_context_unref(context_);
  }

  struct RequestOptions {
    std::optional<bool> set;
    std::optional<RegistrationRequest> register_set;
    std::optional<ConnectRequest> connect_set;
    std::optional<SmsRequest> sms;
    std::optional<VoiceRequest> voice;
    std::optional<PinRequest> pin;
    uint32_t session_id = 0;
    std::chrono::milliseconds timeout{0};  // zero: backend default
    bool initial = false;
  };

  RequestId Request(std::optional<bool> set, Callback callback) {
    RequestOptions options;
    options.set = std::move(set);
    return Queue(std::move(callback), Kind::kRadio, std::move(options));
  }

  RequestId RequestRegistration(std::optional<RegistrationRequest> request,
                                Callback callback) {
    RequestOptions options;
    options.register_set = std::move(request);
    return Queue(std::move(callback), Kind::kRegistration, std::move(options));
  }

  RequestId RequestPacketService(std::optional<bool> attach,
                                 Callback callback) {
    RequestOptions options;
    options.set = std::move(attach);
    return Queue(std::move(callback), Kind::kPacketService, std::move(options));
  }

  RequestId RequestConnect(uint32_t session_id,
                           std::optional<ConnectRequest> request,
                           Callback callback) {
    RequestOptions options;
    options.connect_set = std::move(request);
    options.session_id = session_id;
    return Queue(std::move(callback), Kind::kConnect, std::move(options));
  }

  RequestId RequestIpConfiguration(uint32_t session_id, Callback callback) {
    RequestOptions options;
    options.session_id = session_id;
    return Queue(std::move(callback), Kind::kIpConfiguration,
                 std::move(options));
  }

  RequestId RequestSms(SmsRequest request, Callback callback) {
    RequestOptions options;
    options.timeout = request.timeout;
    options.sms = std::move(request);
    return Queue(std::move(callback), Kind::kSms, std::move(options));
  }

  RequestId RequestVoice(VoiceRequest request, Callback callback) {
    RequestOptions options;
    options.voice = std::move(request);
    return Queue(std::move(callback), Kind::kVoice, std::move(options));
  }

  RequestId RequestSubscriber(Callback callback) {
    return Queue(std::move(callback), Kind::kSubscriber, RequestOptions());
  }

  RequestId RequestHomeProvider(Callback callback) {
    return Queue(std::move(callback), Kind::kHomeProvider, RequestOptions());
  }

  RequestId RequestPin(PinRequest request, Callback callback) {
    RequestOptions options;
    options.pin = std::move(request);
    return Queue(std::move(callback), Kind::kPin, std::move(options));
  }

  void Cancel(RequestId id) {
    Post([this, id] {
      auto it = requests_.find(id);
      if (it == requests_.end()) {
        return;
      }
      const Kind kind = it->second->command;
      if (active_[LaneOf(kind)] == id) {
        // An in-flight SET may already have taken effect.
        Fail(Error::kCancelled, "MBIM operation cancelled");
      } else {
        Complete(id, ErrorResultFor(kind, Error::kCancelled,
                                    "MBIM operation cancelled"));
      }
    });
  }

 private:
  static constexpr size_t kKinds = 10;
  static constexpr size_t kLanes = 4;

  static int KindIndex(Kind kind) {
    switch (kind) {
      case Kind::kRadio:
        return 0;
      case Kind::kRegistration:
        return 1;
      case Kind::kPacketService:
        return 2;
      case Kind::kConnect:
        return 3;
      case Kind::kIpConfiguration:
        return 4;
      case Kind::kSms:
        return 5;
      case Kind::kVoice:
        return 6;
      case Kind::kSubscriber:
        return 7;
      case Kind::kHomeProvider:
        return 8;
      case Kind::kPin:
        return 9;
    }
    return 0;
  }

  // Radio, registration and data share the control lane. SMS, voice and SIM
  // each have their own lane, so a long SMS_SEND cannot starve radio requests.
  static size_t LaneOf(Kind kind) {
    switch (kind) {
      case Kind::kSms:
        return 1;
      case Kind::kVoice:
        return 2;
      case Kind::kSubscriber:
      case Kind::kHomeProvider:
      case Kind::kPin:
        return 3;
      default:
        return 0;
    }
  }

  // SMS, voice and PIN results are request/response pairs, not observations
  // of a single state: the stale/revision rule does not apply to them.
  static bool IsStateKind(Kind kind) {
    return kind != Kind::kSms && kind != Kind::kVoice && kind != Kind::kPin;
  }

  Result ErrorResultFor(Kind kind, Error error, const std::string& message,
                        uint32_t status = 0) {
    Result result;
    result.kind = kind;
    result.error = error;
    result.message = message;
    result.status = status;
    result.revision = revisions_[KindIndex(kind)];
    return result;
  }

  RequestId Queue(Callback callback, Kind kind, RequestOptions options) {
    RequestId id = ++next_id_;
    Post([this, id, options = std::move(options),
          callback = std::move(callback), kind]() mutable {
      if (unavailable_ || stopping_) {
        callback(ErrorResultFor(kind, Error::kUnavailable,
                                "MBIM backend unavailable"));
        return;
      }
      auto request = std::make_unique<Pending>();
      request->command = kind;
      request->set = std::move(options.set);
      request->register_set = std::move(options.register_set);
      request->connect_set = std::move(options.connect_set);
      request->sms = std::move(options.sms);
      request->voice = std::move(options.voice);
      request->pin = std::move(options.pin);
      request->session_id = options.session_id;
      request->callback = std::move(callback);
      request->cancel = g_cancellable_new();
      request->timer = Timer([this, id] { Expire(id); }, options.timeout);
      request->revision = revisions_[KindIndex(kind)];
      request->initial = options.initial;
      requests_.emplace(id, std::move(request));
      queues_[LaneOf(kind)].push_back(id);
      Pump();
    });
    return id;
  }

  struct Pending {
    Kind command = Kind::kRadio;
    std::optional<bool> set;  // radio on/off or packet attach
    std::optional<RegistrationRequest> register_set;
    std::optional<ConnectRequest> connect_set;
    std::optional<SmsRequest> sms;
    std::optional<VoiceRequest> voice;
    std::optional<PinRequest> pin;
    uint32_t session_id = 0;
    Callback callback;
    GCancellable* cancel = nullptr;
    GSource* timer = nullptr;
    uint64_t revision = 0;
    bool initial = false;
    ~Pending() {
      if (timer) {
        g_source_destroy(timer);
        g_source_unref(timer);
      }
      g_clear_object(&cancel);
    }
  };

  void Post(std::function<void()> fn) {
    GSource* source = g_idle_source_new();
    auto* task = new std::function<void()>(std::move(fn));
    g_source_set_callback(
        source,
        [](gpointer p) -> gboolean {
          auto fn = *static_cast<std::function<void()>*>(p);
          fn();
          return G_SOURCE_REMOVE;
        },
        task,
        [](gpointer p) { delete static_cast<std::function<void()>*>(p); });
    // Attaching a source does not wake a context blocked in poll(), so wake
    // it explicitly. Requests are posted from non-backend threads.
    g_source_attach(source, context_);
    g_main_context_wakeup(context_);
    g_source_unref(source);
  }

  GSource* Timer(std::function<void()> fn, std::chrono::milliseconds timeout =
                                               std::chrono::milliseconds(0)) {
    if (timeout.count() <= 0) {
      timeout = timeout_;
    }
    auto count = std::min<int64_t>(timeout.count(), G_MAXUINT);
    GSource* source = g_timeout_source_new(static_cast<guint>(count));
    auto* task = new std::function<void()>(std::move(fn));
    g_source_set_callback(
        source,
        [](gpointer p) -> gboolean {
          auto fn = *static_cast<std::function<void()>*>(p);
          fn();
          return G_SOURCE_REMOVE;
        },
        task,
        [](gpointer p) { delete static_cast<std::function<void()>*>(p); });
    g_source_attach(source, context_);
    g_main_context_wakeup(context_);
    return source;
  }

  void Start() {
    transport_->SetDisconnectHandler(
        [this](std::string message) { Fail(Error::kUnavailable, message); });
    transport_->SetIndicationHandler([this](Indication indication) {
      if (stopping_ || unavailable_) return;
      if (!indication.error.empty()) {
        Fail(Error::kFailed, indication.error);
        return;
      }
      if (indication.radio) {
        last_state_ = indication.radio;
        observer_({Error::kNone, indication.radio, "", ++revisions_[0],
                   Kind::kRadio, std::nullopt, std::nullopt});
      }
      if (indication.registration) {
        last_registration_ = indication.registration;
        Result result;
        result.kind = Kind::kRegistration;
        result.registration = indication.registration;
        result.revision = ++revisions_[1];
        observer_(std::move(result));
      }
      if (indication.packet_service) {
        last_packet_service_ = indication.packet_service;
        Result result;
        result.kind = Kind::kPacketService;
        result.packet_service = indication.packet_service;
        result.revision = ++revisions_[2];
        observer_(std::move(result));
      }
      if (indication.connect) {
        last_connect_[indication.connect->session_id] = *indication.connect;
        Result result;
        result.kind = Kind::kConnect;
        result.connect = indication.connect;
        result.revision = ++revisions_[3];
        observer_(std::move(result));
      }
      if (indication.ip_configuration) {
        last_ip_configuration_[indication.ip_configuration->session_id] =
            *indication.ip_configuration;
        Result result;
        result.kind = Kind::kIpConfiguration;
        result.ip_configuration = indication.ip_configuration;
        result.revision = ++revisions_[4];
        observer_(std::move(result));
      }
      if (indication.sms) {
        // A malformed SMS indication is reported as kFailed with the op set,
        // so the SMS consumer re-reads the store; the radio stays available.
        Result result;
        result.kind = Kind::kSms;
        result.sms = indication.sms;
        if (indication.sms_parse_error) {
          result.error = Error::kFailed;
          result.message = "Malformed SMS indication";
        }
        result.revision = ++revisions_[5];
        observer_(std::move(result));
      }
      if (indication.voice) {
        Result result;
        result.kind = Kind::kVoice;
        result.voice = indication.voice;
        if (indication.voice_parse_error) {
          result.error = Error::kFailed;
          result.message = "Malformed voice indication";
        }
        result.revision = ++revisions_[6];
        observer_(std::move(result));
      }
      if (indication.subscriber || indication.subscriber_parse_error) {
        // A malformed indication is reported as kFailed: the consumer queries
        // the status again. The connection stays available.
        Result result;
        result.kind = Kind::kSubscriber;
        if (indication.subscriber_parse_error) {
          result.error = Error::kFailed;
          result.message = "Malformed SUBSCRIBER_READY_STATUS indication";
        } else {
          last_subscriber_ = indication.subscriber;
          result.subscriber = indication.subscriber;
        }
        result.revision = ++revisions_[7];
        observer_(std::move(result));
      }
    });
    open_timer_ = Timer([this] {
      g_cancellable_cancel(open_cancel_);
      Fail(Error::kTimeout, "MBIM open timed out");
    });
    transport_->Open(open_cancel_, [this](std::string error) {
      if (open_timer_) {
        g_source_destroy(open_timer_);
        g_source_unref(open_timer_);
        open_timer_ = nullptr;
      }
      if (stopping_ || unavailable_) return;
      if (!error.empty()) {
        Fail(Error::kUnavailable, std::move(error));
        return;
      }
      opened_ = true;
      // The initial queries always precede client requests.
      for (Kind kind :
           {Kind::kRadio, Kind::kRegistration, Kind::kPacketService}) {
        auto initial = std::make_unique<Pending>();
        const RequestId id = ++next_id_;
        initial->command = kind;
        initial->callback = observer_;
        initial->cancel = g_cancellable_new();
        initial->timer = Timer([this, id] { Expire(id); });
        initial->revision = revisions_[KindIndex(kind)];
        initial->initial = true;
        requests_.emplace(id, std::move(initial));
        queues_[0].push_back(id);
      }
      Pump();
    });
  }

  // Failure handling shared by every in-flight completion: a rejection
  // completes only the request, anything else tears the connection down.
  void Failed(RequestId id, const TransportError& error) {
    auto it = requests_.find(id);
    if (it == requests_.end() || active_[LaneOf(it->second->command)] != id) {
      // No longer the lane's active request: abandoned. Its reply, or its
      // cancellation, is ignored, even when it comes from within
      // g_cancellable_cancel, before the request is completed.
      return;
    }
    if (error.rejected) {
      Reject(id, error);
    } else {
      Fail(Error::kFailed, error.message);
    }
  }

  void Reject(RequestId id, const TransportError& error) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    const Kind kind = it->second->command;
    const size_t lane = LaneOf(kind);
    if (active_[lane] != id) return;
    active_[lane].reset();
    Complete(id, ErrorResultFor(kind, Error::kRejected, error.message,
                                error.status));
    Pump();
  }

  void Pump() {
    for (size_t lane = 0; lane < kLanes; ++lane) {
      PumpLane(lane);
    }
  }

  void PumpLane(size_t lane) {
    if (!opened_ || unavailable_ || stopping_ || active_[lane].has_value()) {
      return;
    }
    auto& queue = queues_[lane];
    while (!queue.empty() && !requests_.count(queue.front())) queue.pop_front();
    if (queue.empty()) return;
    RequestId id = queue.front();
    queue.pop_front();
    active_[lane] = id;
    auto& request = *requests_.at(id);
    request.revision = revisions_[KindIndex(request.command)];
    switch (request.command) {
      case Kind::kRadio:
        transport_->Radio(
            request.set, request.cancel,
            [this, id](std::optional<RadioState> state, std::string error) {
              if (!state) {
                Fail(Error::kFailed, error);
                return;
              }
              Result result;
              result.kind = Kind::kRadio;
              result.state = state;
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kRegistration: {
        auto callback = [this, id](
                            std::optional<RegistrationState> registration,
                            std::string error) {
          if (!registration) {
            Fail(Error::kFailed, error);
            return;
          }
          Result result;
          result.kind = Kind::kRegistration;
          result.registration = std::move(registration);
          FinishActive(id, std::move(result));
        };
        if (request.register_set.has_value()) {
          transport_->SetRegistration(*request.register_set, request.cancel,
                                      std::move(callback));
        } else {
          transport_->QueryRegistration(request.cancel, std::move(callback));
        }
        break;
      }
      case Kind::kPacketService: {
        auto callback = [this, id](std::optional<PacketService> packet,
                                   std::string error) {
          if (!packet) {
            Fail(Error::kFailed, error);
            return;
          }
          Result result;
          result.kind = Kind::kPacketService;
          result.packet_service = std::move(packet);
          FinishActive(id, std::move(result));
        };
        if (request.set.has_value()) {
          transport_->SetPacketService(*request.set, request.cancel,
                                       std::move(callback));
        } else {
          transport_->QueryPacketService(request.cancel, std::move(callback));
        }
        break;
      }
      case Kind::kConnect: {
        auto callback = [this, id](std::optional<ConnectState> state,
                                   TransportError error) {
          if (!state) {
            Failed(id, error);
            return;
          }
          Result result;
          result.kind = Kind::kConnect;
          result.connect = std::move(state);
          FinishActive(id, std::move(result));
        };
        if (request.connect_set.has_value()) {
          transport_->SetConnect(*request.connect_set, request.cancel,
                                 std::move(callback));
        } else {
          transport_->QueryConnect(request.session_id, request.cancel,
                                   std::move(callback));
        }
        break;
      }
      case Kind::kIpConfiguration:
        transport_->QueryIpConfiguration(
            request.session_id, request.cancel,
            [this, id](std::optional<IpConfiguration> configuration,
                       TransportError error) {
              if (!configuration) {
                Failed(id, error);
                return;
              }
              Result result;
              result.kind = Kind::kIpConfiguration;
              result.ip_configuration = std::move(configuration);
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kSms:
        transport_->Sms(
            *request.sms, request.cancel,
            [this, id](std::optional<SmsResult> sms, TransportError error) {
              if (!sms) {
                Failed(id, error);
                return;
              }
              Result result;
              result.kind = Kind::kSms;
              result.sms = std::move(sms);
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kVoice:
        transport_->Voice(
            *request.voice, request.cancel,
            [this, id](std::optional<VoiceResult> voice, TransportError error) {
              if (!voice) {
                if (error.rejected) {
                  Reject(id, error);
                } else {
                  Abandon(id, Error::kFailed, error.message);
                }
                return;
              }
              Result result;
              result.kind = Kind::kVoice;
              result.voice = std::move(voice);
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kSubscriber:
        transport_->QuerySubscriberReadyStatus(
            request.cancel,
            [this, id](std::optional<SubscriberReadyStatus> status,
                       TransportError error) {
              if (!status) {
                Failed(id, error);
                return;
              }
              Result result;
              result.kind = Kind::kSubscriber;
              result.subscriber = std::move(status);
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kHomeProvider:
        transport_->QueryHomeProvider(
            request.cancel, [this, id](std::optional<HomeProvider> provider,
                                       TransportError error) {
              if (!provider) {
                Failed(id, error);
                return;
              }
              Result result;
              result.kind = Kind::kHomeProvider;
              result.home_provider = std::move(provider);
              FinishActive(id, std::move(result));
            });
        break;
      case Kind::kPin:
        transport_->Pin(
            *request.pin, request.cancel,
            [this, id](std::optional<PinResult> pin, TransportError error) {
              if (!pin) {
                Failed(id, error);
                return;
              }
              Result result;
              result.kind = Kind::kPin;
              result.pin = std::move(pin);
              FinishActive(id, std::move(result));
            });
        break;
    }
  }

  // Completes an in-flight request. Shared by all command kinds; applies
  // per-kind revision tracking and the kStale rule: a result that was in
  // flight when an indication landed carries the last known state instead of
  // the (now outdated) response payload.
  void FinishActive(RequestId id, Result&& result) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    const Kind kind = it->second->command;
    const size_t lane = LaneOf(kind);
    if (active_[lane] != id) return;
    active_[lane].reset();
    const int index = KindIndex(kind);
    if (IsStateKind(kind) && it->second->revision != revisions_[index]) {
      Result stale;
      stale.kind = result.kind;
      stale.error = Error::kStale;
      stale.message = "MBIM response superseded by an indication";
      switch (kind) {
        case Kind::kRadio:
          stale.state = last_state_;
          break;
        case Kind::kRegistration:
          stale.registration = last_registration_;
          break;
        case Kind::kPacketService:
          stale.packet_service = last_packet_service_;
          break;
        case Kind::kConnect: {
          auto cached = last_connect_.find(it->second->session_id);
          if (cached != last_connect_.end()) {
            stale.connect = cached->second;
          }
          break;
        }
        case Kind::kIpConfiguration: {
          auto cached = last_ip_configuration_.find(it->second->session_id);
          if (cached != last_ip_configuration_.end()) {
            stale.ip_configuration = cached->second;
          }
          break;
        }
        case Kind::kSubscriber:
          stale.subscriber = last_subscriber_;
          break;
        case Kind::kHomeProvider:
          stale.home_provider = last_home_provider_;
          break;
        case Kind::kSms:
        case Kind::kVoice:
        case Kind::kPin:
          break;
      }
      stale.revision = revisions_[index];
      Complete(id, std::move(stale));
      Pump();
      return;
    }
    switch (kind) {
      case Kind::kRadio:
        if (result.state) {
          last_state_ = *result.state;
        }
        break;
      case Kind::kRegistration:
        if (result.registration) {
          last_registration_ = *result.registration;
        }
        break;
      case Kind::kPacketService:
        if (result.packet_service) {
          last_packet_service_ = *result.packet_service;
        }
        break;
      case Kind::kConnect:
        if (result.connect) {
          // Keyed by the requested session: some modems echo
          // session 0 whatever was asked for.
          result.connect->session_id = it->second->session_id;
          last_connect_[it->second->session_id] = *result.connect;
        }
        break;
      case Kind::kIpConfiguration:
        if (result.ip_configuration) {
          result.ip_configuration->session_id = it->second->session_id;
          last_ip_configuration_[it->second->session_id] =
              *result.ip_configuration;
        }
        break;
      case Kind::kSubscriber:
        if (result.subscriber) {
          last_subscriber_ = *result.subscriber;
        }
        break;
      case Kind::kHomeProvider:
        if (result.home_provider) {
          last_home_provider_ = *result.home_provider;
        }
        break;
      case Kind::kSms:
      case Kind::kVoice:
      case Kind::kPin:
        break;
    }
    result.revision = ++revisions_[index];
    Complete(id, std::move(result));
    Pump();
  }

  void Complete(RequestId id, Result result) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    auto callback = std::move(it->second->callback);
    requests_.erase(it);
    callback(std::move(result));
  }

  // The voice and SIM lanes end a request that times out with an error but
  // leave the modem usable. The voice service is a vendor extension: a
  // malformed or failed voice reply is abandoned the same way, so a faulty
  // voice implementation cannot take data sessions down. A SIM can be slow
  // to answer (PIN check, SIM busy): one slow answer must not drop the modem
  // for the life of the process. The request is cancelled, so its late
  // reply is ignored. Losing the device is still detected by the control
  // lane and the transport's disconnect notification.
  void Abandon(RequestId id, Error error, const std::string& message) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    const Kind kind = it->second->command;
    const size_t lane = LaneOf(kind);
    if (active_[lane] != id) return;
    active_[lane].reset();
    if (it->second->cancel) {
      g_cancellable_cancel(it->second->cancel);  // a late reply is ignored
    }
    Complete(id, ErrorResultFor(kind, error, message));
    Pump();
  }

  static bool IsAbandonedOnTimeout(Kind kind) {
    return kind == Kind::kVoice || LaneOf(kind) == LaneOf(Kind::kSubscriber);
  }

  void Expire(RequestId id) {
    auto it = requests_.find(id);
    if (it == requests_.end()) return;
    const Kind kind = it->second->command;
    if (IsAbandonedOnTimeout(kind) && active_[LaneOf(kind)] == id) {
      Abandon(id, Error::kTimeout,
              kind == Kind::kVoice ? "MBIM voice request timed out"
                                   : "MBIM SIM request timed out");
    } else if (active_[LaneOf(kind)] == id) {
      Fail(Error::kTimeout, "MBIM operation timed out");
    } else {
      Complete(id, ErrorResultFor(kind, Error::kTimeout,
                                  "MBIM request timed out in queue"));
    }
  }

  void Fail(Error error, const std::string& message) {
    if (unavailable_ || stopping_) return;
    unavailable_ = true;
    g_cancellable_cancel(open_cancel_);
    bool initial_failed = false;
    for (auto& active : active_) {
      auto id = active;
      active.reset();
      if (!id || !requests_.count(*id)) {
        continue;
      }
      auto& request = requests_.at(*id);
      initial_failed = initial_failed || request->initial;
      const Kind kind = request->command;
      g_cancellable_cancel(request->cancel);
      Complete(*id, ErrorResultFor(kind, error, message));
    }
    if (!initial_failed) {
      observer_(Result{error, std::nullopt, message, revisions_[0],
                       Kind::kRadio, std::nullopt, std::nullopt});
    }
    while (!requests_.empty()) {
      auto id = requests_.begin()->first;
      const Kind kind = requests_.at(id)->command;
      Complete(id, ErrorResultFor(kind, Error::kUnavailable, message));
    }
    for (auto& queue : queues_) {
      queue.clear();
    }
  }

  void Stop() {
    stopping_ = true;
    if (open_timer_) {
      g_source_destroy(open_timer_);
      g_source_unref(open_timer_);
      open_timer_ = nullptr;
    }
    g_cancellable_cancel(open_cancel_);
    for (auto& active : active_) {
      active.reset();
    }
    while (!requests_.empty()) {
      auto id = requests_.begin()->first;
      const Kind kind = requests_.at(id)->command;
      g_cancellable_cancel(requests_.begin()->second->cancel);
      Complete(id,
               ErrorResultFor(kind, Error::kCancelled, "MBIM backend closing"));
    }
    transport_->SetIndicationHandler({});
    transport_->SetDisconnectHandler({});
    transport_->Close([this] { g_main_loop_quit(loop_); });
  }

  std::unique_ptr<Transport> transport_;
  Callback observer_;
  std::chrono::milliseconds timeout_;
  GMainContext* context_;
  GMainLoop* loop_;
  GCancellable* open_cancel_;
  GSource* open_timer_ = nullptr;
  std::thread thread_;
  std::atomic<bool> shutdown_started_{false};
  std::atomic<RequestId> next_id_{0};
  std::map<RequestId, std::unique_ptr<Pending>> requests_;
  std::array<std::deque<RequestId>, kLanes> queues_;
  std::array<std::optional<RequestId>, kLanes> active_;
  std::optional<RadioState> last_state_;
  std::optional<RegistrationState> last_registration_;
  std::optional<PacketService> last_packet_service_;
  std::optional<SubscriberReadyStatus> last_subscriber_;
  std::optional<HomeProvider> last_home_provider_;
  std::map<uint32_t, ConnectState> last_connect_;
  std::map<uint32_t, IpConfiguration> last_ip_configuration_;
  uint64_t revisions_[kKinds] = {};  // indexed by KindIndex()
  bool opened_ = false;
  bool unavailable_ = false;
  bool stopping_ = false;
};

MbimBackend::MbimBackend(std::string device, Callback observer,
                         std::chrono::milliseconds timeout)
    : MbimBackend(std::make_unique<LibmbimTransport>(std::move(device)),
                  std::move(observer), timeout) {}

MbimBackend::MbimBackend(std::unique_ptr<Transport> transport,
                         Callback observer, std::chrono::milliseconds timeout)
    : impl_(std::make_shared<Impl>(std::move(transport), std::move(observer),
                                   timeout)) {
  impl_->StartThread();
}

MbimBackend::~MbimBackend() { impl_->Shutdown(); }

MbimBackend::RequestId MbimBackend::Query(Callback callback) {
  return impl_->Request(std::nullopt, std::move(callback));
}

MbimBackend::RequestId MbimBackend::Set(bool on, Callback callback) {
  return impl_->Request(on, std::move(callback));
}

MbimBackend::RequestId MbimBackend::QueryRegistration(Callback callback) {
  return impl_->RequestRegistration(std::nullopt, std::move(callback));
}

MbimBackend::RequestId MbimBackend::QueryPacketService(Callback callback) {
  return impl_->RequestPacketService(std::nullopt, std::move(callback));
}

MbimBackend::RequestId MbimBackend::SetRegistration(RegistrationRequest request,
                                                    Callback callback) {
  return impl_->RequestRegistration(std::move(request), std::move(callback));
}

MbimBackend::RequestId MbimBackend::SetPacketService(bool attach,
                                                     Callback callback) {
  return impl_->RequestPacketService(attach, std::move(callback));
}

MbimBackend::RequestId MbimBackend::QueryConnect(uint32_t session_id,
                                                 Callback callback) {
  return impl_->RequestConnect(session_id, std::nullopt, std::move(callback));
}

MbimBackend::RequestId MbimBackend::SetConnect(ConnectRequest request,
                                               Callback callback) {
  return impl_->RequestConnect(request.session_id, std::move(request),
                               std::move(callback));
}

MbimBackend::RequestId MbimBackend::QueryIpConfiguration(uint32_t session_id,
                                                         Callback callback) {
  return impl_->RequestIpConfiguration(session_id, std::move(callback));
}

MbimBackend::RequestId MbimBackend::Sms(SmsRequest request, Callback callback) {
  return impl_->RequestSms(std::move(request), std::move(callback));
}

MbimBackend::RequestId MbimBackend::Voice(VoiceRequest request,
                                          Callback callback) {
  return impl_->RequestVoice(std::move(request), std::move(callback));
}

MbimBackend::RequestId MbimBackend::QuerySubscriberReadyStatus(
    Callback callback) {
  return impl_->RequestSubscriber(std::move(callback));
}

MbimBackend::RequestId MbimBackend::QueryHomeProvider(Callback callback) {
  return impl_->RequestHomeProvider(std::move(callback));
}

MbimBackend::RequestId MbimBackend::Pin(PinRequest request, Callback callback) {
  return impl_->RequestPin(std::move(request), std::move(callback));
}

void MbimBackend::Cancel(RequestId id) { impl_->Cancel(id); }

}  // namespace cuttlefish
