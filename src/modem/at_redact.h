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

#include <string>
#include <string_view>

namespace cuttlefish {

// Returns `line`, an AT command line, with every PIN, PUK and SIM or call
// barring password replaced by "***". The command name and the other
// arguments (facility, mode, class...) are kept, and the replacement does not
// depend on the length of the secret.
//
// Covers AT+CPIN, AT+CPIN2, AT+CLCK, AT+CPWD, AT+CPUC, AT+CACM and AT+CAMM,
// the supplementary service strings that change or carry a password (SC 03,
// 04, 042, 05, 052, 33, 330, 35, 353), as a dial string or inside the string
// of AT+CUSD. Names are case-insensitive, spaces around names, '=' and
// arguments are accepted, arguments may be quoted, and ';'-concatenated
// commands are handled one by one. Anything else is returned unchanged.
//
// APDU data (AT+CSIM, AT+CGLA, AT+CRSM, AT+CRLA) is replaced as a whole: a
// VERIFY, CHANGE, ENABLE, DISABLE or UNBLOCK APDU holds the PIN or PUK. After
// a command that was redacted, a piece that does not start a command is
// replaced too (an unquoted secret holding a ';').
//
// Use it on any AT command line before it is logged.
std::string RedactAtCommand(std::string_view line);

// Returns `response`, one or more response lines, with the card data of
// +CSIM, +CGLA and ^MBAU (APDU answers, authentication results: RES, CK, IK,
// Kc, AUTS) replaced by "***", after the first field. Other responses are
// returned unchanged. Use it on any response before it is logged.
std::string RedactAtResponse(std::string_view response);

}  // namespace cuttlefish
