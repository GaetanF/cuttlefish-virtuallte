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

#include "cuttlefish/host/commands/modem_simulator/sms_service.h"

#include "absl/log/log.h"

#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/pdu_parser.h"

namespace cuttlefish {
namespace {

std::optional<std::vector<uint8_t>> HexToBytes(std::string_view hex) {
  while (!hex.empty() &&
         (hex.back() == '\r' || hex.back() == '\n' || hex.back() == 0x1a)) {
    hex.remove_suffix(1);  // trailing <ctrl-Z> or line terminator
  }
  if (hex.empty() || hex.size() % 2) {
    return std::nullopt;
  }
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::vector<uint8_t> bytes;
  for (size_t i = 0; i < hex.size(); i += 2) {
    int hi = nibble(hex[i]);
    int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) {
      return std::nullopt;
    }
    bytes.push_back(static_cast<uint8_t>(hi << 4 | lo));
  }
  return bytes;
}

std::string BytesToHex(const std::vector<uint8_t>& bytes) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string hex;
  for (uint8_t byte : bytes) {
    hex.push_back(kDigits[byte >> 4]);
    hex.push_back(kDigits[byte & 0xf]);
  }
  return hex;
}

std::string Unquote(std::string value) {
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    value = value.substr(1, value.size() - 2);
  }
  return value;
}

// 3GPP TS 23.040 TP-MTI of an incoming [SCA length][SCA][TPDU] PDU.
enum class IncomingType { kDeliver, kStatusReport, kOther, kMalformed };
IncomingType ClassifyIncoming(const std::vector<uint8_t>& pdu,
                              size_t* tpdu_length) {
  if (pdu.empty() || pdu.size() < 2u + pdu[0]) {
    return IncomingType::kMalformed;
  }
  const size_t tpdu = 1 + pdu[0];
  *tpdu_length = pdu.size() - tpdu;
  switch (pdu[tpdu] & 0x03) {
    case 0x00:
      return IncomingType::kDeliver;
    case 0x02:
      return IncomingType::kStatusReport;
    default:
      return IncomingType::kOther;
  }
}

}  // namespace

SmsService::SmsService(int32_t service_id, ChannelMonitor* channel_monitor,
                       ThreadLooper* thread_looper)
    : ModemService(service_id, this->InitializeCommandHandlers(),
                   channel_monitor, thread_looper) {
  InitializeServiceState();
}

std::vector<CommandHandler> SmsService::InitializeCommandHandlers() {
  std::vector<CommandHandler> command_handlers = {
      CommandHandler("+CMGS",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleSendSMS(client, cmd);
                     }),
      CommandHandler("+CNMA",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleSMSAcknowledge(client, cmd);
                     }),
      CommandHandler("+CMGW",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleWriteSMSToSim(client, cmd);
                     }),
      CommandHandler("+CMGD",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleDeleteSmsOnSim(client, cmd);
                     }),
      CommandHandler("+CSCB",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleBroadcastConfig(client, cmd);
                     }),
      CommandHandler(
          "+CSCA?",
          [this](const Client& client) { this->HandleGetSmscAddress(client); }),
      CommandHandler("+CSCA=",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleSetSmscAddress(client, cmd);
                     }),
      CommandHandler("+REMOTESMS",
                     [this](const Client& client, std::string& cmd) {
                       this->HandleReceiveRemoteSMS(client, cmd);
                     }),
  };
  return (command_handlers);
}

void SmsService::InitializeServiceState() {
  is_waiting_sms_pdu_ = false;
  is_waiting_sms_to_sim_ = false;
  message_id_ = 1;
  message_reference_ = 1;

  broadcast_config_ = {0, "", ""};
}

void SmsService::SetupDependency(SimService* sim) { sim_service_ = sim; }

SmsService::~SmsService() {
  mbim_answers_.Close();
  mbim_tasks_.Close();
  if (mbim_radio_ && mbim_listener_id_ != 0) {
    mbim_radio_->RemoveListener(mbim_listener_id_);
  }
  mbim_radio_.reset();
}

void SmsService::SetMbimRadio(std::shared_ptr<MbimRadio> mbim_radio) {
  mbim_radio_ = std::move(mbim_radio);
  if (!mbim_radio_) {
    return;
  }
  // Until Android sets an SMSC, the fallback answer of AT+CSCA? has an
  // empty address, of type 129: unknown numbering, ISDN plan (TS 24.008).
  sms_service_center_address_ = {"", 129};
  // Incoming SMS are handled as soon as the modem reports them, whether or
  // not Android is polling. Only modem-initiated results reach listeners:
  // this service never feeds its own request results to MbimRadio::Observe.
  mbim_listener_id_ = mbim_radio_->AddListener(
      [this, tasks = mbim_tasks_](const MbimBackend::Result& result) {
        tasks.Post([this, result] { HandleMbimEvent(result); });
      });
}

std::string SmsService::MbimStatusToCmsError(
    const MbimBackend::Result& result) {
  // 3GPP TS 27.005 3.2.5 <err> values.
  if (result.error != MbimBackend::Error::kRejected) {
    return "+CMS ERROR: 331";  // no network service (modem unavailable)
  }
  switch (result.status) {
    case MbimBackend::StatusNotRegistered:
      return "+CMS ERROR: 331";  // no network service
    case MbimBackend::StatusSmsUnknownSmscAddress:
      return "+CMS ERROR: 330";  // SMSC address unknown
    case MbimBackend::StatusSmsNetworkTimeout:
      return "+CMS ERROR: 332";  // network timeout
    case MbimBackend::StatusInvalidParameters:
    case MbimBackend::StatusSmsFormatNotSupported:
    case MbimBackend::StatusSmsEncodingNotSupported:
    case MbimBackend::StatusSmsLangNotSupported:
      return kCmsErrorInvalidPDUModeParam;
    case MbimBackend::StatusMemoryFull:
      return "+CMS ERROR: 322";  // memory full
    case MbimBackend::StatusNoDeviceSupport:
      return kCmsErrorOperationNotSupported;
    default:
      return "+CMS ERROR: 500";  // unknown error (e.g. RP-ERROR)
  }
}

void SmsService::HandleMbimEvent(const MbimBackend::Result& result) {
  if (result.kind == MbimBackend::Kind::kRadio) {
    // The first sign of a working MBIM connection starts the SMS service,
    // including the delivery of messages stored before we started.
    if (!mbim_initialized_ && mbim_radio_->Available()) {
      mbim_initialized_ = true;
      InitializeMbimSms();
    }
    return;
  }
  if (result.kind != MbimBackend::Kind::kSms || !result.sms) {
    return;
  }
  const auto& sms = *result.sms;
  if (result.error != MbimBackend::Error::kNone) {
    // A malformed indication: the store is the source of truth.
    ReadMbimStore(MbimBackend::SmsFlagAll, 0);
    return;
  }
  switch (sms.op) {
    case MbimBackend::SmsOp::kReadIndication:
      EnqueueMbimMessages(sms.records);
      break;
    case MbimBackend::SmsOp::kStoreStatusIndication:
      if (sms.status_flags & MbimBackend::SmsStatusFlagMessageStoreFull) {
        LOG(WARNING) << "Modem SMS store is full";
        ReadMbimStore(MbimBackend::SmsFlagAll, 0);
      } else if (sms.status_flags & MbimBackend::SmsStatusFlagNewMessage) {
        ReadMbimStore(MbimBackend::SmsFlagIndex, sms.message_index);
      }
      break;
    default:
      break;
  }
}

void SmsService::InitializeMbimSms() {
  // Ensure PDU format; keep the modem's SMSC. Then drain the store with
  // Flag=All: a message read but not acknowledged before a restart is no
  // longer "new" and would otherwise stay stranded in the store.
  MbimBackend::SmsRequest query;
  query.op = MbimBackend::SmsOp::kConfiguration;
  mbim_smsc_query_in_flight_ = true;
  mbim_radio_->Backend()->Sms(query, [this, tasks = mbim_tasks_](
                                         MbimBackend::Result result) {
    tasks.Post([this, result] {
      OnMbimSmscQuery(result);
      if (result.sms && result.sms->format != 0) {
        MbimBackend::SmsRequest set;
        set.op = MbimBackend::SmsOp::kConfiguration;
        set.set_configuration = true;
        set.sc_address = result.sms->sc_address;
        mbim_radio_->Backend()->Sms(set, [](MbimBackend::Result set_result) {
          if (set_result.error != MbimBackend::Error::kNone) {
            LOG(WARNING) << "MBIM SMS_CONFIGURATION set failed: "
                         << set_result.message;
          }
        });
      } else if (!result.sms) {
        LOG(WARNING) << "MBIM SMS_CONFIGURATION query failed: "
                     << result.message;
      }
      ReadMbimStore(MbimBackend::SmsFlagAll, 0);
    });
  });
}

void SmsService::ReadMbimStore(uint32_t flag, uint32_t index) {
  MbimBackend::SmsRequest read;
  read.op = MbimBackend::SmsOp::kRead;
  read.flag = flag;
  read.index = index;
  mbim_radio_->Backend()->Sms(read, [this, tasks = mbim_tasks_](
                                        MbimBackend::Result result) {
    if (!result.sms) {
      if (result.error != MbimBackend::Error::kRejected) {
        LOG(WARNING) << "MBIM SMS_READ failed: " << result.message;
      }
      return;
    }
    tasks.Post([this, result] { EnqueueMbimMessages(result.sms->records); });
  });
}

void SmsService::EnqueueMbimMessages(
    const std::vector<MbimBackend::SmsRecord>& records) {
  for (const auto& record : records) {
    if (record.status == MbimBackend::SmsStatusDraft ||
        record.status == MbimBackend::SmsStatusSent) {
      continue;  // mobile-originated copies, not for Android
    }
    if (!mbim_known_indexes_.insert(record.index).second) {
      continue;  // already queued, delivered or being deleted
    }
    mbim_incoming_.push_back(record);
  }
  DeliverNextMbimMessage();
}

void SmsService::DeliverNextMbimMessage() {
  while (!mbim_awaiting_ack_ && !mbim_incoming_.empty()) {
    MbimBackend::SmsRecord record = std::move(mbim_incoming_.front());
    mbim_incoming_.pop_front();
    size_t tpdu_length = 0;
    const IncomingType type = ClassifyIncoming(record.pdu, &tpdu_length);
    if (type != IncomingType::kDeliver && type != IncomingType::kStatusReport) {
      // Not something Android can be handed (and not ours to delete).
      LOG(WARNING) << "Skipping modem SMS " << record.index
                   << " with unsupported PDU type";
      continue;
    }
    // 3GPP TS 27.005 3.4.1: +CMT: [<alpha>],<length><CR><LF><pdu>, the PDU
    // passed through unchanged, <length> counting TPDU octets only.
    const std::string header =
        type == IncomingType::kDeliver ? "+CMT: ," : "+CDS: ";
    SendUnsolicitedCommand(header + std::to_string(tpdu_length));
    SendUnsolicitedCommand(BytesToHex(record.pdu));
    mbim_awaiting_ack_ = record.index;
    const uint64_t delivery = ++mbim_delivery_;
    QueueMbimTask(
        [this, delivery] { FinishMbimDelivery(delivery, false); },
        std::chrono::duration_cast<std::chrono::milliseconds>(kMbimAckTimeout));
  }
}

// Ends the delivery in progress, if |delivery| is still the current one.
// An acknowledged message is deleted from the modem store; otherwise it
// stays there (the network will not resend it, but it is not lost).
void SmsService::FinishMbimDelivery(uint64_t delivery, bool acknowledged) {
  if (!mbim_awaiting_ack_ || delivery != mbim_delivery_) {
    return;
  }
  const uint32_t index = *mbim_awaiting_ack_;
  mbim_awaiting_ack_.reset();
  if (acknowledged) {
    MbimBackend::SmsRequest remove;
    remove.op = MbimBackend::SmsOp::kDelete;
    remove.flag = MbimBackend::SmsFlagIndex;
    remove.index = index;
    mbim_radio_->Backend()->Sms(
        remove, [this, tasks = mbim_tasks_, index](MbimBackend::Result result) {
          if (result.error != MbimBackend::Error::kNone) {
            LOG(WARNING) << "MBIM SMS_DELETE of " << index
                         << " failed: " << result.message;
          }
          // The index may be reused by the modem for a future message.
          tasks.Post([this, index] { mbim_known_indexes_.erase(index); });
        });
  } else {
    LOG(WARNING) << "SMS " << index
                 << " not acknowledged by Android; kept in the modem store";
    mbim_known_indexes_.erase(index);
  }
  DeliverNextMbimMessage();
}

void SmsService::HandleMbimAcknowledge(int reply) {
  // +CNMA / +CNMA=0 / +CNMA=1: RP-ACK. +CNMA=2: RP-ERROR.
  const bool acknowledged = reply != 2;
  QueueMbimTask([this, acknowledged] {
    FinishMbimDelivery(mbim_delivery_, acknowledged);
  });
}

void SmsService::HandleMbimSendSMSPDU(const Client& client,
                                      const std::string& pdu) {
  auto bytes = HexToBytes(pdu);
  if (!bytes) {
    client.SendCommandResponse(kCmsErrorInvalidPDUModeParam);
    return;
  }
  MbimBackend::SmsRequest send;
  send.op = MbimBackend::SmsOp::kSend;
  send.pdu = std::move(*bytes);
  send.timeout = kMbimSendTimeout;
  ClientId client_id = client.Id();
  mbim_radio_->Backend()->Sms(std::move(send), [this, tasks = mbim_tasks_,
                                                client_id](
                                                   MbimBackend::Result result) {
    tasks.Post([this, client_id, result] {
      if (result.error == MbimBackend::Error::kNone && result.sms) {
        channel_monitor_->SendCommandResponse(
            client_id,
            {"+CMGS: " + std::to_string(result.sms->message_reference), "OK"});
        return;
      }
      LOG(WARNING) << "MBIM SMS_SEND failed: " << result.message << " (status "
                   << result.status << ")";
      channel_monitor_->SendCommandResponse(client_id,
                                            {MbimStatusToCmsError(result)});
    });
  });
}

// The HAL accepts only OK for AT+CSCA= (RadioMessaging.cpp:398-402): any
// other answer, or none within 3 s, resets its channel. So the answer is OK
// once the modem answered, refusal included, or at the deadline. AT+CSCA?
// then reports the SMSC the modem holds.
void SmsService::HandleMbimSetSmscAddress(
    const Client& client, std::chrono::steady_clock::time_point received,
    const std::string& sca, int tosca) {
  MbimBackend::SmsRequest set;
  set.op = MbimBackend::SmsOp::kConfiguration;
  set.set_configuration = true;
  set.sc_address = Unquote(sca);
  const auto answer = mbim_answers_.Start(client.Id(), received, {"OK"});
  mbim_radio_->Backend()->Sms(
      std::move(set), [this, tasks = mbim_tasks_, answer, sca,
                       tosca](MbimBackend::Result result) {
        tasks.Post([this, answer, sca, tosca, result] {
          if (result.error != MbimBackend::Error::kNone) {
            LOG(WARNING) << "MBIM SMS_CONFIGURATION set refused: "
                         << result.message << " (status " << result.status
                         << ")";
          } else {
            sms_service_center_address_.sca = sca;
            sms_service_center_address_.tosca = tosca;
            mbim_sc_address_ = Unquote(sca);
          }
          mbim_answers_.Finish(answer, {"OK"});
        });
      });
}

// The HAL accepts only +CSCA for AT+CSCA? (RadioMessaging.cpp:177-180), and
// an SMS_CONFIGURATION query may wait behind an SMS_SEND of up to 60 s on
// the SMS lane. So the answer never waits: it is the SMSC the modem last
// reported (read at start-up) or accepted. When the modem has none or it is
// not known yet, it is the last one Android set, as the simulated modem
// answers; the modem is then asked, for the next AT+CSCA?.
void SmsService::HandleMbimGetSmscAddress(const Client& client) {
  QueueMbimTask([this, client_id = client.Id()] {
    channel_monitor_->SendCommandResponse(client_id, MbimSmscAnswer());
    if (!mbim_sc_address_) {
      QueryMbimSmsc();
    }
  });
}

std::vector<std::string> SmsService::MbimSmscAnswer() const {
  std::stringstream ss;
  if (mbim_sc_address_ && !mbim_sc_address_->empty()) {
    const std::string& sca = *mbim_sc_address_;
    ss << "+CSCA: \"" << sca << "\"," << (sca[0] == '+' ? 145 : 129);
  } else {
    ss << "+CSCA: " << sms_service_center_address_.sca << ","
       << sms_service_center_address_.tosca;
  }
  return {ss.str(), "OK"};
}

void SmsService::QueryMbimSmsc() {
  if (mbim_smsc_query_in_flight_ || !mbim_radio_->Available()) {
    return;
  }
  mbim_smsc_query_in_flight_ = true;
  MbimBackend::SmsRequest query;
  query.op = MbimBackend::SmsOp::kConfiguration;
  mbim_radio_->Backend()->Sms(
      std::move(query),
      [this, tasks = mbim_tasks_](MbimBackend::Result result) {
        tasks.Post([this, result] { OnMbimSmscQuery(result); });
      });
}

void SmsService::OnMbimSmscQuery(const MbimBackend::Result& result) {
  mbim_smsc_query_in_flight_ = false;
  if (result.error == MbimBackend::Error::kNone && result.sms) {
    mbim_sc_address_ = result.sms->sc_address;
  }
}

/**
 * AT+CMGS
 *   This command sends message from a TE to the network (SMS-SUBMIT).
 *
 * Command                            Possible response(s)
 * +CMGS=<length><CR>                  "> "
 * PDU is given<ctrl-Z/ESC>            +CMGS: <mr>[,<ackpdu>]<CR>OK
 *                                     +CMS ERROR: <err>
 *
 * <length>:must indicate the number of octets coded in the TP
 *          layer data unit to be given.
 *
 * see RIL_REQUEST_SEND_SMS in RIL
 */
void SmsService::HandleSendSMS(const Client& client, std::string& /*command*/) {
  is_waiting_sms_pdu_ = true;

  std::vector<std::string> responses;
  responses.push_back("> ");
  client.SendCommandResponse(responses);
}

/**
 * AT+CNMA
 *   This command confirms reception of a new message (SMS-DELIVER or
 * SMS-STATUS-REPORT) which is routed directly to the TE.
 *
 * Command                            Possible response(s)
 * +CNMA [=<n>[, <length> [<CR>        OK
 * PDU is given<ctrl-Z/ESC>]]]         +CMS ERROR: <err>
 *
 * <n>: integer type
 *   0: command operates similarly as defined for the text mode
 *   1: send RP-ACK
 *   2: send RP-ERROR
 * <length>: ACKPDU length（octet)
 *
 * see RIL_REQUEST_SMS_ACKNOWLEDGE in RIL
 */
void SmsService::HandleSMSAcknowledge(const Client& client,
                                      std::string& command) {
  if (mbim_radio_) {
    CommandParser cmd(command);
    cmd.SkipPrefix();
    int reply = command.find('=') == std::string::npos ? 0 : cmd.GetNextInt();
    HandleMbimAcknowledge(reply);
  }
  client.SendCommandResponse("OK");
}

/*
 * AT+CMGW
 *   This command stores message (either SMS-DELIVER or SMS-SUBMIT)
 * to memory storage <mem2>.
 *
 * Command                            Possible response(s)
 * +CMGW=<length>[,<stat>]<CR>         "> "
 * PDU is given <ctrl-Z/ESC>           +CMGW: <index>
 *                                     +CMS ERROR: <err>
 * <length>: the length of TPDU(bit) with a range of 9-160
 * < stat >: integer:
 *        0: Unread Message. (MT)
 *        1: Read Message. (MT)
 *        2: Unsent Message. (MO)
 *        3: Sent Message. (MO)
 * < index>: index id of <mem2>
 *
 * see RIL_REQUEST_WRITE_SMS_TO_SIM in RIL
 */
void SmsService::HandleWriteSMSToSim(const Client& client, std::string& command) {
  is_waiting_sms_to_sim_ = true;

  CommandParser cmd(command);
  cmd.SkipPrefix();  // skip "AT+CMGW="
  cmd.SkipComma();
  sms_status_on_sim_ = (SmsMessage::SmsStatus)cmd.GetNextInt();
  client.SendCommandResponse("> ");
}

/**
 * AT+CMGD
 *   This command deletes message from preferred message storage <mem1>
 * location <index>.
 *
 * Command                            Possible response(s)
 * +CMGD=<index>[, <DelFlag>]          OK
 *                                     +CMS ERROR: <err>
 * < index>: index id of <mem2>
 *
 * see RIL_REQUEST_DELETE_SMS_ON_SIM in RIL
 */
void SmsService::HandleDeleteSmsOnSim(const Client& client, std::string& command) {
  CommandParser cmd(command);
  cmd.SkipPrefix();  // skip "AT+CMGD="

  int index = cmd.GetNextInt();
  auto iter = messages_on_sim_card_.find(index);
  if (iter == messages_on_sim_card_.end()) {
    client.SendCommandResponse(kCmeErrorInvalidIndex);  // No such message
    return;
  }

  messages_on_sim_card_.erase(iter);
  client.SendCommandResponse("OK");
}

/**
 * AT+CSCB
 *   Set command selects which types of CBMs are to be received by the ME.
 *
 * Command                            Possible response(s)
 * +CSCB=[<mode>[,<mids>[,<dcss>]]]    OK
 * +CSCB?                              +CSCB: <mode>,<mids>,<dcss>
 *
 * <mode>:
 *      0: message types specified in <mids> and <dcss> are accepted
 *      1: message types specified in <mids> and <dcss> are not accepted
 * <mids>: string type; all different possible combinations of CBM message
 *         identifiers (refer <mid>).
 * <dcss>: string type; all different possible combinations of CBM data coding
 *         schemes.
 *
 * see RIL_REQUEST_GSM_GET_BROADCAST_SMS_CONFIG &
 *     RIL_REQUEST_GSM_SET_BROADCAST_SMS_CONFIG in RIL
 * Notes: This command is allowed in TEXT mode.
 */
void SmsService::HandleBroadcastConfig(const Client& client, std::string& command) {
  std::vector<std::string> responses;

  CommandParser cmd(command);
  cmd.SkipPrefix();
  if (*cmd == "AT+CSCB?") {  // Query
    std::stringstream ss;
    ss << "+CSCB: " << broadcast_config_.mode << ","
                    << broadcast_config_.mids << ","
                    << broadcast_config_.dcss;
    responses.push_back(ss.str());
  } else {  // Set
    broadcast_config_.mode = cmd.GetNextInt();
    broadcast_config_.mids = cmd.GetNextStr();
    broadcast_config_.dcss = cmd.GetNextStr();
  }
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/**
 * AT+CSCA
 *   Set command updates the SMSC address, through which mobile originated
 * SMs are transmitted.
 *
 * Command                            Possible response(s)
 * +CSCA=<sca>[,<tosca>]               OK
 * +CSCA?                              +CSCA: <sca>,<tosca>
 *
 * <sca>: service center address, its maximum length is 20.
 * <tosca>: service center address format,protocol uses 8-bit address integer.
 *
 * see RIL_REQUEST_SET_SMSC_ADDRESS in RIL
 */
void SmsService::HandleGetSmscAddress(const Client& client) {
  if (mbim_radio_) {
    HandleMbimGetSmscAddress(client);
    return;
  }
  std::vector<std::string> responses;

  std::stringstream ss;
  ss << "+CSCA: " << sms_service_center_address_.sca << ","
                  << sms_service_center_address_.tosca;
  responses.push_back(ss.str());
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

void SmsService::HandleSetSmscAddress(const Client& client, std::string& command) {
  const auto received = std::chrono::steady_clock::now();
  CommandParser cmd(command);
  cmd.SkipPrefix();  // skip "AT+CSCA="

  std::string sca(cmd.GetNextStr());
  int tosca = cmd.GetNextInt();
  if (mbim_radio_) {
    HandleMbimSetSmscAddress(client, received, sca, tosca);
    return;
  }
  sms_service_center_address_.sca = sca;
  sms_service_center_address_.tosca = tosca;

  client.SendCommandResponse("OK");
}

void SmsService::SendSmsToRemote(std::string remote_port, PDUParser& sms_pdu) {
  auto remote_client = ConnectToRemoteCvd(remote_port);
  if (!remote_client->IsOpen()) {
    return;
  }

  auto local_host_id = GetHostId();
  auto pdu = sms_pdu.CreateRemotePDU(local_host_id);

  std::string command = "AT+REMOTESMS=" + pdu + "\r";
  std::string token = "REM0";
  // TODO(schuffelen): handle result values
  Result<uint64_t> unused = remote_client->Write(token.data(), token.size());
  unused = remote_client->Write(command.data(), command.size());
}

/* process AT+CMGS PDU */
void SmsService::HandleSendSMSPDU(const Client& client, std::string& command) {
  is_waiting_sms_pdu_ = false;

  std::vector<std::string> responses;
  std::string original_pdu = command;
  PDUParser sms_pdu(command);
  if (!sms_pdu.IsValidPDU()) {
    /* Invalid PDU mode parameter */
    client.SendCommandResponse(kCmsErrorInvalidPDUModeParam);
    return;
  }

  if (mbim_radio_) {
    // The network delivers it, status reports included: no local loopback
    // and no simulated acknowledgement.
    HandleMbimSendSMSPDU(client, original_pdu);
    return;
  }

  std::string phone_number = sms_pdu.GetPhoneNumberFromAddress();

  int port = 0;
  if (phone_number.length() == 11) {
    port = std::stoi(phone_number.substr(7));
  } else if (phone_number.length() == 4) {
    port = std::stoi(phone_number);
  }

  if (phone_number.empty()) {  /* Phone number unknown */
    LOG(ERROR) << "Failed to get phone number form address";
    client.SendCommandResponse(kCmsErrorSCAddressUnknown);
    return;
  } else if (port >= kRemotePortRange.first &&
             port <= kRemotePortRange.second) {
    auto remote_host_port = std::to_string(port);
    if (GetHostId() == remote_host_port) {  // Send SMS to local host port
      thread_looper_->Post(
          makeSafeCallback<SmsService>(
              this,
              [sms_pdu](SmsService* me) { me->HandleReceiveSMS(sms_pdu); }),
          std::chrono::seconds(1));
    } else {  // Send SMS to remote host port
      SendSmsToRemote(remote_host_port, sms_pdu);
    }
  } else if (sim_service_ && phone_number == sim_service_->GetPhoneNumber()) {
    /* Local phone number */
    thread_looper_->Post(
        makeSafeCallback<SmsService>(
            this, [sms_pdu](SmsService* me) { me->HandleReceiveSMS(sms_pdu); }),
        std::chrono::seconds(1));
  } /* else pretend send SMS success */

  std::stringstream ss;
  ss << "+CMGS: " << ++message_reference_;
  responses.push_back(ss.str());
  responses.push_back("OK");
  client.SendCommandResponse(responses);

  if (sms_pdu.IsNeededStatuReport()) {
    int ref = message_reference_;
    thread_looper_->Post(
        makeSafeCallback<SmsService>(this,
                                     [sms_pdu, ref](SmsService* me) {
                                       me->HandleSMSStatuReport(sms_pdu, ref);
                                     }),
        std::chrono::seconds(1));
  }
}

/* AT+CMGS callback function */
void SmsService::HandleReceiveSMS(PDUParser sms_pdu) {
  std::string pdu = sms_pdu.CreatePDU();
  if (!pdu.empty()) {
    SendUnsolicitedCommand("+CMT: 0");
    SendUnsolicitedCommand(pdu);
  }
}

/* Process AT+CMGW PDU */
void SmsService::HandleWriteSMSPduToSim(const Client& client, std::string& command) {
  is_waiting_sms_to_sim_ = false;

  SmsMessage message;
  message.status = sms_status_on_sim_;
  message.message = command;
  int index = message_id_++;
  messages_on_sim_card_[index] = message;

  std::vector<std::string> responses;
  std::stringstream ss;
  ss << "+CMGW: " << index;
  responses.push_back(ss.str());
  responses.push_back("OK");
  client.SendCommandResponse(responses);
}

/* SMS Status Report */
void SmsService::HandleSMSStatuReport(PDUParser sms_pdu, int message_reference) {
  std::string response;
  std::stringstream ss;

  auto pdu = sms_pdu.CreateStatuReport(message_reference);
  auto pdu_length = (pdu.size() - 2) / 2;  // Not Including SMSC Address
  if (!pdu.empty() && pdu_length > 0) {
    ss << "+CDS: " << pdu_length;
    SendUnsolicitedCommand(ss.str());
    SendUnsolicitedCommand(pdu);
  }
}

/* AT+REMOTESMS=PDU */
void SmsService::HandleReceiveRemoteSMS(const Client& /*client*/, std::string& command) {
  CommandParser cmd(command);
  cmd.SkipPrefix();

  std::string pdu(*cmd);
  PDUParser sms_pdu(pdu);
  if (!sms_pdu.IsValidPDU()) {
    LOG(ERROR) << "Failed to decode PDU";
    return;
  }
  pdu = sms_pdu.CreatePDU();
  if (!pdu.empty()) {
    SendUnsolicitedCommand("+CMT: 0");
    SendUnsolicitedCommand(pdu);
  }
}
}  // namespace cuttlefish
