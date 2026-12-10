// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/dns_text.h"

#include <utility>

#include "base/memory/scoped_refptr.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "net/base/io_buffer.h"
#include "net/base/ip_address.h"
#include "net/dns/dns_response.h"

namespace warc {

namespace {

// Record types whose data dnsjava prints as a name.
constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypeNs = 2;
constexpr uint16_t kTypeCname = 5;
constexpr uint16_t kTypePtr = 12;
constexpr uint16_t kTypeAaaa = 28;
constexpr uint16_t kTypeDname = 39;

std::string Fourteen(base::Time time) {
  base::Time::Exploded exploded;
  time.UTCExplode(&exploded);
  return base::StringPrintf("%04d%02d%02d%02d%02d%02d", exploded.year,
                            exploded.month, exploded.day_of_month,
                            exploded.hour, exploded.minute, exploded.second);
}

// A name in its absolute form, as dnsjava prints a Name.
std::string Absolute(std::string_view dotted) {
  std::string name(dotted);
  if (name.empty() || name.back() != '.') {
    name += '.';
  }
  return name;
}

std::string ClassName(uint16_t klass) {
  switch (klass) {
    case 1:
      return "IN";
    case 3:
      return "CH";
    case 4:
      return "HS";
    case 254:
      return "NONE";
    case 255:
      return "ANY";
  }
  return "CLASS" + base::NumberToString(klass);
}

// RFC 3597's generic form, as dnsjava's unknownToString() writes it: the
// length, then the data in upper-case hex (after a space even when empty).
std::string Generic(base::span<const uint8_t> rdata) {
  return "\\# " + base::NumberToString(rdata.size()) + " " +
         base::HexEncode(rdata);
}

// An IPv6 address as dnsjava prints one, through Java's
// Inet6Address.getHostAddress(): eight groups in lower-case hex, without
// leading zeros and without "::". An IPv4-mapped address, which Java turns
// into an IPv4 one, is "0:0:0:0:0:ffff:" and the dotted address.
std::string JavaIpv6(base::span<const uint8_t> bytes) {
  const net::IPAddress address(bytes);
  if (address.IsIPv4MappedIPv6()) {
    return "0:0:0:0:0:ffff:" +
           net::ConvertIPv4MappedIPv6ToIPv4(address).ToString();
  }
  std::string text;
  for (size_t i = 0; i < 16; i += 2) {
    if (i) {
      text += ':';
    }
    text += base::StringPrintf("%x", (bytes[i] << 8) | bytes[i + 1]);
  }
  return text;
}

// The text of `record`'s data, as dnsjava prints it for the types it is
// written out for here, and in the generic form for the rest.
std::string RdataText(const net::DnsRecordParser& parser,
                      const net::DnsResourceRecord& record) {
  const base::span<const uint8_t> rdata = record.rdata;
  switch (record.type) {
    case kTypeA:
      if (rdata.size() == 4) {
        return net::IPAddress(rdata).ToString();
      }
      break;
    case kTypeAaaa:
      if (rdata.size() == 16) {
        return JavaIpv6(rdata);
      }
      break;
    case kTypeNs:
    case kTypeCname:
    case kTypePtr:
    case kTypeDname: {
      // A name in the data may point back into the message, so it is read
      // through the parser, which holds the whole message.
      std::string name;
      if (!rdata.empty() && parser.ReadName(rdata.data(), &name) > 0) {
        return Absolute(name);
      }
      break;
    }
  }
  return Generic(rdata);
}

}  // namespace

std::string DnsTargetUri(std::string_view hostname) {
  return "dns:" + std::string(hostname);
}

std::string DnsTypeName(uint16_t type) {
  switch (type) {
    case 1:
      return "A";
    case 2:
      return "NS";
    case 5:
      return "CNAME";
    case 6:
      return "SOA";
    case 12:
      return "PTR";
    case 13:
      return "HINFO";
    case 15:
      return "MX";
    case 16:
      return "TXT";
    case 28:
      return "AAAA";
    case 33:
      return "SRV";
    case 35:
      return "NAPTR";
    case 39:
      return "DNAME";
    case 41:
      return "OPT";
    case 43:
      return "DS";
    case 46:
      return "RRSIG";
    case 47:
      return "NSEC";
    case 48:
      return "DNSKEY";
    case 50:
      return "NSEC3";
    case 52:
      return "TLSA";
    case 64:
      return "SVCB";
    case 65:
      return "HTTPS";
    case 255:
      return "ANY";
    case 257:
      return "CAA";
  }
  return "TYPE" + base::NumberToString(type);
}

std::string DnsRecordLine(std::string_view owner_name,
                          uint32_t ttl,
                          uint16_t klass,
                          uint16_t type,
                          std::string_view rdata_text) {
  // dnsjava's Record.toString(), step for step.
  std::string line = Absolute(owner_name);
  if (line.size() < 8) {
    line += '\t';
  }
  if (line.size() < 16) {
    line += '\t';
  }
  line += '\t';
  line += base::NumberToString(ttl);
  line += '\t';
  line += ClassName(klass);
  line += '\t';
  line += DnsTypeName(type);
  if (!rdata_text.empty()) {
    line += '\t';
    line += rdata_text;
  }
  return line;
}

std::optional<std::string> DnsMessageToTextDns(
    base::span<const uint8_t> message,
    base::Time time) {
  auto buffer = base::MakeRefCounted<net::IOBufferWithSize>(message.size());
  buffer->span().copy_from(message);
  net::DnsResponse response(std::move(buffer), message.size());
  if (!response.InitParseWithoutQuery(message.size())) {
    return std::nullopt;
  }

  std::string text = Fourteen(time) + "\n";
  net::DnsRecordParser parser = response.Parser();
  for (unsigned i = 0; i < response.answer_count(); ++i) {
    net::DnsResourceRecord record;
    if (!parser.ReadRecord(&record)) {
      return std::nullopt;
    }
    text += DnsRecordLine(record.name, record.ttl, record.klass, record.type,
                          RdataText(parser, record));
    text += '\n';
  }
  return text;
}

SystemLookup::SystemLookup() = default;
SystemLookup::SystemLookup(const SystemLookup&) = default;
SystemLookup& SystemLookup::operator=(const SystemLookup&) = default;
SystemLookup::~SystemLookup() = default;

std::string SystemLookupFields(const SystemLookup& lookup) {
  std::string fields = "resolver: system\r\n";
  for (const std::string& address : lookup.addresses) {
    fields += "address: " + address + "\r\n";
  }
  if (!lookup.canonical_name.empty()) {
    fields += "canonical-name: " + lookup.canonical_name + "\r\n";
  }
  if (!lookup.error.empty()) {
    fields += "error: " + lookup.error + "\r\n";
  }
  return fields;
}

}  // namespace warc
