// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/dns_text.h"

#include <cstdint>
#include <vector>

#include "base/time/time.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace warc {
namespace {

base::Time LookupTime() {
  base::Time::Exploded exploded = {};
  exploded.year = 2026;
  exploded.month = 12;
  exploded.day_of_month = 10;
  exploded.hour = 22;
  exploded.minute = 15;
  exploded.second = 30;
  base::Time time;
  EXPECT_TRUE(base::Time::FromUTCExploded(exploded, &time));
  return time;
}

// A response to "www.example.com A", built by hand so that its names are
// compressed as a server's are: the alias's target and every later owner
// point back into the question.
std::vector<uint8_t> Answer(std::vector<std::vector<uint8_t>> records) {
  // clang-format off
  std::vector<uint8_t> message = {
      0x12, 0x34,  // id
      0x81, 0x80,  // a response, recursion desired and available, NOERROR
      0x00, 0x01,  // one question
      0x00, static_cast<uint8_t>(records.size()),  // answers
      0x00, 0x00,  // authority
      0x00, 0x00,  // additional
      // www.example.com, at 12; "example" starts at 16.
      0x03, 'w', 'w', 'w', 0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0x03, 'c',
      'o', 'm', 0x00,
      0x00, 0x01,  // A
      0x00, 0x01,  // IN
  };
  // clang-format on
  for (const auto& record : records) {
    message.insert(message.end(), record.begin(), record.end());
  }
  return message;
}

std::vector<uint8_t> Cname() {
  return {
      0xc0, 0x0c,              // www.example.com
      0x00, 0x05, 0x00, 0x01,  // CNAME IN
      0x00, 0x00, 0x0e, 0x10,  // 3600
      0x00, 0x02, 0xc0, 0x10,  // example.com, by pointer
  };
}
std::vector<uint8_t> ARecord() {
  return {
      0xc0, 0x10,              // example.com
      0x00, 0x01, 0x00, 0x01,  // A IN
      0x00, 0x00, 0x01, 0x2c,  // 300
      0x00, 0x04, 192,  0,    2, 1,
  };
}
std::vector<uint8_t> Aaaa() {
  return {
      0xc0, 0x10, 0x00, 0x1c, 0x00, 0x01, 0x00, 0x00, 0x01, 0x2c,
      0x00, 0x10, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
  };
}
std::vector<uint8_t> Https() {
  return {
      0xc0, 0x10, 0x00, 0x41, 0x00, 0x01, 0x00, 0x00,
      0x01, 0x2c, 0x00, 0x03, 0x00, 0x01, 0x00,
  };
}

TEST(DnsTextTest, TargetUriIsHeritrixs) {
  EXPECT_EQ("dns:www.example.com", DnsTargetUri("www.example.com"));
}

TEST(DnsTextTest, WritesTheTimeThenEachAnswerAsDnsjavaPrintsIt) {
  std::optional<std::string> text = DnsMessageToTextDns(
      Answer({Cname(), ARecord(), Aaaa(), Https()}), LookupTime());
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ(
      "20261210221530\n"
      // 16 characters: a tab only after the name.
      "www.example.com.\t3600\tIN\tCNAME\texample.com.\n"
      // 12: to the next stop at 16, then one more.
      "example.com.\t\t300\tIN\tA\t192.0.2.1\n"
      // Java's form of an IPv6 address: every group, none shortened.
      "example.com.\t\t300\tIN\tAAAA\t2001:db8:0:0:0:0:0:1\n"
      // No text form here for an HTTPS record's data: RFC 3597's.
      "example.com.\t\t300\tIN\tHTTPS\t\\# 3 000100\n",
      *text);
}

TEST(DnsTextTest, AnAnswerWithNoRecordsIsTheTimeAlone) {
  std::optional<std::string> text =
      DnsMessageToTextDns(Answer({}), LookupTime());
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ("20261210221530\n", *text);
}

TEST(DnsTextTest, RefusesWhatIsNoDnsMessage) {
  const std::vector<uint8_t> short_message = {0x12, 0x34, 0x81};
  EXPECT_FALSE(DnsMessageToTextDns(short_message, LookupTime()).has_value());

  // Claims an answer it doesn't hold.
  std::vector<uint8_t> missing = Answer({ARecord()});
  missing.resize(missing.size() - 6);
  EXPECT_FALSE(DnsMessageToTextDns(missing, LookupTime()).has_value());
}

TEST(DnsTextTest, PadsAShortNameToTheStopsAt8And16) {
  EXPECT_EQ("a.io.\t\t\t60\tIN\tA\t192.0.2.7",
            DnsRecordLine("a.io", 60, 1, 1, "192.0.2.7"));
  EXPECT_EQ("example.com.\t\t60\tIN\tA\t192.0.2.7",
            DnsRecordLine("example.com.", 60, 1, 1, "192.0.2.7"));
  EXPECT_EQ("a-much-longer-name.example.\t60\tCH\tTYPE999",
            DnsRecordLine("a-much-longer-name.example", 60, 3, 999, ""));
}

TEST(DnsTextTest, AnIpv4MappedAddressIsWrittenAsJavaDoes) {
  const std::vector<uint8_t> mapped = {
      0xc0, 0x10, 0x00, 0x1c, 0x00, 0x01, 0x00, 0x00, 0x01, 0x2c,
      0x00, 0x10, 0,    0,    0,    0,    0,    0,    0,    0,
      0,    0,    0xff, 0xff, 192,  0,    2,    9,
  };
  std::optional<std::string> text =
      DnsMessageToTextDns(Answer({mapped}), LookupTime());
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ(
      "20261210221530\n"
      "example.com.\t\t300\tIN\tAAAA\t0:0:0:0:0:ffff:192.0.2.9\n",
      *text);
}

TEST(DnsTextTest, SystemLookupFields) {
  SystemLookup lookup;
  lookup.addresses = {"192.0.2.1", "2001:db8::1"};
  lookup.canonical_name = "example.com";
  EXPECT_EQ(
      "resolver: system\r\n"
      "address: 192.0.2.1\r\n"
      "address: 2001:db8::1\r\n"
      "canonical-name: example.com\r\n",
      SystemLookupFields(lookup));

  SystemLookup failed;
  failed.error = "net::ERR_NAME_NOT_RESOLVED";
  EXPECT_EQ(
      "resolver: system\r\n"
      "error: net::ERR_NAME_NOT_RESOLVED\r\n",
      SystemLookupFields(failed));
}

}  // namespace
}  // namespace warc
