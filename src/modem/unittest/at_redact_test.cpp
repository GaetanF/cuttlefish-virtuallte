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

#include "cuttlefish/host/commands/modem_simulator/at_redact.h"

#include "gtest/gtest.h"

namespace cuttlefish {
namespace {

TEST(AtRedactTest, CommandsWithoutSecretsAreUnchanged) {
  for (const char* line :
       {"AT", "ATE0", "AT+CPIN?", "AT+CPIN=?", "AT+CPIN2?",
        "AT+CPINR=\"SIM PIN\"", "AT+CLCK=?", "AT+CFUN=1", "AT+COPS=0",
        "ATD0612345678;", "ATD*#06#", "ATD*21*0612345678#", "ATD#33#",
        "AT+CLCK=\"SC\",2", "", "AT+CMGS=\"+33612345678\"\r", "hello; world"}) {
    EXPECT_EQ(RedactAtCommand(line), line);
  }
}

TEST(AtRedactTest, Cpin) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN=1234"), "AT+CPIN=***");
  EXPECT_EQ(RedactAtCommand("AT+CPIN=12345678,1234"), "AT+CPIN=***,***");
  EXPECT_EQ(RedactAtCommand("AT+CPIN=\"1234\""), "AT+CPIN=***");
  EXPECT_EQ(RedactAtCommand("AT+CPIN=\"1234\",\"5678\""), "AT+CPIN=***,***");
  EXPECT_EQ(RedactAtCommand("AT+CPIN2=\"9999\""), "AT+CPIN2=***");
  EXPECT_EQ(RedactAtCommand("AT+CPIN2=12345678,0000"), "AT+CPIN2=***,***");
}

TEST(AtRedactTest, CaseAndSpaces) {
  EXPECT_EQ(RedactAtCommand("at+cpin=1234"), "at+cpin=***");
  EXPECT_EQ(RedactAtCommand("  AT +CPIN = 1234 "), "  AT +CPIN =***");
  EXPECT_EQ(RedactAtCommand("At+CpIn=\"12 34\" , 5678"), "At+CpIn=***,***");
  EXPECT_EQ(RedactAtCommand("AT+CLCK = \"SC\" , 1 , \"1234\""),
            "AT+CLCK = \"SC\" , 1 ,***");
}

TEST(AtRedactTest, CommaInsideQuotesDoesNotSplit) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN=\"12,34\",\"56;78\""), "AT+CPIN=***,***");
}

TEST(AtRedactTest, ShortSecretLengthIsNotRevealed) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN=1"), RedactAtCommand("AT+CPIN=12345678"));
}

TEST(AtRedactTest, Clck) {
  EXPECT_EQ(RedactAtCommand("AT+CLCK=\"SC\",1,\"1234\""),
            "AT+CLCK=\"SC\",1,***");
  EXPECT_EQ(RedactAtCommand("AT+CLCK=SC,0,1234,1"), "AT+CLCK=SC,0,***,1");
  EXPECT_EQ(RedactAtCommand("AT+CLCK=\"AO\",1,\"4321\",7"),
            "AT+CLCK=\"AO\",1,***,7");
  EXPECT_EQ(RedactAtCommand("AT+CLCK=\"SC\",2"), "AT+CLCK=\"SC\",2");
}

TEST(AtRedactTest, Cpwd) {
  EXPECT_EQ(RedactAtCommand("AT+CPWD=\"SC\",\"1234\",\"5678\""),
            "AT+CPWD=\"SC\",***,***");
  EXPECT_EQ(RedactAtCommand("AT+CPWD=P2,0000,1111"), "AT+CPWD=P2,***,***");
}

TEST(AtRedactTest, Pin2PasswordCommands) {
  EXPECT_EQ(RedactAtCommand("AT+CPUC=\"EUR\",\"0.10\",\"1234\""),
            "AT+CPUC=\"EUR\",\"0.10\",***");
  EXPECT_EQ(RedactAtCommand("AT+CACM=\"1234\""), "AT+CACM=***");
  EXPECT_EQ(RedactAtCommand("AT+CACM=1234"), "AT+CACM=***");
  EXPECT_EQ(RedactAtCommand("AT+CAMM=\"00001E\",\"1234\""),
            "AT+CAMM=\"00001E\",***");
  EXPECT_EQ(RedactAtCommand("AT+CACM?"), "AT+CACM?");
}

TEST(AtRedactTest, SimilarNamesAreNotSecretCommands) {
  EXPECT_EQ(RedactAtCommand("AT+CPINR=1234"), "AT+CPINR=1234");
  EXPECT_EQ(RedactAtCommand("AT+CLCKX=1,2,3"), "AT+CLCKX=1,2,3");
}

TEST(AtRedactTest, ConcatenatedCommands) {
  EXPECT_EQ(RedactAtCommand("AT+CFUN=1;+CPIN=1234;+CSQ"),
            "AT+CFUN=1;+CPIN=***;+CSQ");
  EXPECT_EQ(RedactAtCommand("AT+CPIN=1234;+CLCK=\"SC\",1,\"5678\""),
            "AT+CPIN=***;+CLCK=\"SC\",1,***");
  EXPECT_EQ(RedactAtCommand("AT+CSQ;AT+CPWD=\"SC\",1,2"),
            "AT+CSQ;AT+CPWD=\"SC\",***,***");
  EXPECT_EQ(RedactAtCommand("ATE0+CPIN=1234"), "ATE0+CPIN=***");
  EXPECT_EQ(RedactAtCommand("AT+CMGS=\"a;b\";+CPIN=1234"),
            "AT+CMGS=\"a;b\";+CPIN=***");
}

#define MASK "***"

TEST(AtRedactTest, PasswordChangeDialStrings) {
  EXPECT_EQ(RedactAtCommand("ATD**04*1234*5678*5678#"),
            "ATD**04*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD**042*1234*5678*5678#"),
            "ATD**042*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD**05*12345678*1234*1234#"),
            "ATD**05*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD**052*12345678*1234*1234#"),
            "ATD**052*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("atd**04*1234*5678*5678#"),
            "atd**04*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD **04*1234*5678*5678#;"),
            "ATD **04*" MASK "*" MASK "*" MASK "#;");
}

TEST(AtRedactTest, NetworkPasswordChangeKeepsTheFacilityCode) {
  EXPECT_EQ(RedactAtCommand("ATD**03*330*1234*5678*5678#"),
            "ATD**03*330*" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*03**1234*5678*5678#"),
            "ATD*03**" MASK "*" MASK "*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*03*330*1234*5678*5678#"),
            "ATD*03*330*" MASK "*" MASK "*" MASK "#");
}

TEST(AtRedactTest, CallBarringDialStrings) {
  EXPECT_EQ(RedactAtCommand("ATD*33*1234#"), "ATD*33*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*33*1234*11#"), "ATD*33*" MASK "*11#");
  EXPECT_EQ(RedactAtCommand("ATD#33*1234#"), "ATD#33*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*330*1234#"), "ATD*330*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD#330*1234#"), "ATD#330*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*35*1234#"), "ATD*35*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD#35*1234#"), "ATD#35*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD*353*1234#"), "ATD*353*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD#353*1234#"), "ATD#353*" MASK "#");
  EXPECT_EQ(RedactAtCommand("ATD#33#"), "ATD#33#");
}

TEST(AtRedactTest, UssdStringsCarryTheSameCodes) {
  EXPECT_EQ(RedactAtCommand("AT+CUSD=1,\"**04*1234*5678*5678#\",15"),
            "AT+CUSD=1,\"**04*" MASK "*" MASK "*" MASK "#\",15");
  EXPECT_EQ(RedactAtCommand("AT+CUSD=1,\"*100#\",15"),
            "AT+CUSD=1,\"*100#\",15");
}

TEST(AtRedactTest, UnterminatedQuoteStillHidesTheSecret) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN=\"1234"), "AT+CPIN=***");
}

TEST(AtRedactTest, NoSecretSurvivesInAnyForm) {
  for (const char* line :
       {"AT+CPIN=4242", "at+cpin=\"4242\"", "AT+CLCK=\"SC\",1,\"4242\"",
        "AT+CPWD=\"SC\",\"4242\",\"4242\"", "AT+CACM=4242",
        "ATD**04*4242*4242*4242#", "ATD*33*4242#", "AT+CFUN=1;+CPIN=4242"}) {
    EXPECT_EQ(RedactAtCommand(line).find("4242"), std::string::npos) << line;
  }
}

TEST(AtRedactTest, ApduData) {
  EXPECT_EQ(RedactAtCommand("AT+CSIM=20,\"0020000108313233343FFFFFFF\""),
            "AT+CSIM=20," MASK);
  EXPECT_EQ(RedactAtCommand("AT+CGLA=1,20,\"0020000108313233343FFFFFFF\""),
            "AT+CGLA=1,20," MASK);
  EXPECT_EQ(RedactAtCommand("at+csim=10,\"0024000110\""), "at+csim=10," MASK);
  EXPECT_EQ(RedactAtCommand("AT+CRSM=220,28474,1,4,15,\"0102\""),
            "AT+CRSM=220,28474,1,4,15," MASK);
  EXPECT_EQ(RedactAtCommand("AT+CRSM=176,28474"), "AT+CRSM=176,28474");
}

TEST(AtRedactTest, EmptyAndTestForms) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN="), "AT+CPIN=");
  EXPECT_EQ(RedactAtCommand("AT+CPIN =?"), "AT+CPIN =?");
  EXPECT_EQ(RedactAtCommand("AT+CLCK=\"SC\",1,"), "AT+CLCK=\"SC\",1,");
  EXPECT_EQ(RedactAtCommand("AT+CUSD=1,**04*1234*5678*5678#,15"),
            "AT+CUSD=1,**04*" MASK "*" MASK "*" MASK "#,15");
}

TEST(AtRedactTest, UnquotedSemicolonInASecret) {
  EXPECT_EQ(RedactAtCommand("AT+CPIN=12;34"), "AT+CPIN=" MASK ";" MASK);
  EXPECT_EQ(RedactAtCommand("AT+CPIN=12;34;+CSQ"),
            "AT+CPIN=" MASK ";" MASK ";+CSQ");
}

TEST(AtRedactTest, Responses) {
  EXPECT_EQ(RedactAtResponse("+CSIM: 4,9000\r"), "+CSIM: 4," MASK "\r");
  EXPECT_EQ(RedactAtResponse("+CGLA: 4,\"9000\""), "+CGLA: 4," MASK);
  EXPECT_EQ(RedactAtResponse("^MBAU: 0,8F2980FC3872FF89,E9620240\r"),
            "^MBAU: 0," MASK "\r");
  EXPECT_EQ(RedactAtResponse("^MBAU: 0,AAAA,BBBB\r+CSIM: 4,9000\rOK\r"),
            "^MBAU: 0," MASK "\r+CSIM: 4," MASK "\rOK\r");
  for (const char* line :
       {"OK\r", "+CPIN: SIM PIN\r", "+CPINR: \"SIM PIN\",3,3\r",
        "+CRSM: 144,0,62338202\r", "+CME ERROR: 16\r", "+CLCK: 1"}) {
    EXPECT_EQ(RedactAtResponse(line), line);
  }
}

#undef MASK

}  // namespace
}  // namespace cuttlefish
