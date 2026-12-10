// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_DNS_TEXT_H_
#define COMPONENTS_WARC_DNS_TEXT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/containers/span.h"
#include "base/time/time.h"

// The DNS lookups an archive records, in the forms other archiving tools
// read. Heritrix writes a `dns:` response record for each name it looks up,
// and this follows it, so that an archive's lookups mean the same to the tools
// that read Heritrix's.
namespace warc {

// The WARC-Target-URI of a lookup of `hostname`: "dns:" and the name, as
// Heritrix writes it.
std::string DnsTargetUri(std::string_view hostname);

// The content type of a `dns:` response record's block.
inline constexpr char kTextDnsContentType[] = "text/dns";

// The content type of a DNS message kept as it was received (RFC 8484).
inline constexpr char kDnsMessageContentType[] = "application/dns-message";

// The block of a `dns:` response record for the DNS answer `message` (a whole
// DNS message, as received), looked up at `time`: RFC 2540's form, as Heritrix
// writes it. The time as 14 digits, UTC, on a line of its own, then one line
// per record of the answer section, each as dnsjava (which Heritrix uses)
// prints a record. An answer with no records is the time alone. Null when
// `message` doesn't parse as a DNS response.
std::optional<std::string> DnsMessageToTextDns(
    base::span<const uint8_t> message,
    base::Time time);

// One resource record as dnsjava's Record.toString() prints it: the owner
// name, absolute, padded with tabs to the next stop at 8, 16 or 24; the TTL;
// the class; the type; and, unless empty, the data. `rdata_text` is the data
// in its text form.
std::string DnsRecordLine(std::string_view owner_name,
                          uint32_t ttl,
                          uint16_t klass,
                          uint16_t type,
                          std::string_view rdata_text);

// The mnemonic dnsjava gives a type ("A", "AAAA", "HTTPS"), or "TYPE" and its
// number for one it doesn't name.
std::string DnsTypeName(uint16_t type);

// A lookup the system's resolver answered, for which there is no DNS message
// to keep: only the addresses it gave, and the canonical name when it gave
// one.
struct SystemLookup {
  SystemLookup();
  SystemLookup(const SystemLookup&);
  SystemLookup& operator=(const SystemLookup&);
  ~SystemLookup();

  std::vector<std::string> addresses;
  std::string canonical_name;
  // Empty when it succeeded; otherwise the network error it failed with, by
  // name ("net::ERR_NAME_NOT_RESOLVED").
  std::string error;
};

// The block of the metadata record for `lookup`, application/warc-fields:
// "resolver: system", then an "address" field for each address, then
// "canonical-name" and "error" when there are any.
std::string SystemLookupFields(const SystemLookup& lookup);

}  // namespace warc

#endif  // COMPONENTS_WARC_DNS_TEXT_H_
