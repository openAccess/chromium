// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef NET_DNS_DNS_RECORDING_OBSERVER_H_
#define NET_DNS_DNS_RECORDING_OBSERVER_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/memory/scoped_refptr.h"
#include "base/time/time.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_export.h"
#include "net/dns/public/secure_dns_mode.h"
#include "net/http/http_raw_request_headers.h"
#include "url/gurl.h"

namespace net {

class HttpResponseHeaders;

// Told of every DNS lookup a resolve context makes, so that an archive can
// record the lookups its pages needed: each exchange with a DNS-over-HTTPS
// server, each answer from a DNS server, and each answer from the system's
// resolver. A context with one may also have a secure DNS mode of its own,
// rather than the network-wide one, so that an archive can look names up over
// DNS over HTTPS while nothing else does. Set with
// HostResolver::SetDnsRecordingObserver(); called on the resolver's sequence.
class NET_EXPORT DnsRecordingObserver {
 public:
  // One exchange with a DNS-over-HTTPS server: one query and its answer.
  struct NET_EXPORT DohExchange {
    DohExchange();
    DohExchange(DohExchange&&);
    DohExchange& operator=(DohExchange&&);
    ~DohExchange();

    GURL url;
    std::string method;
    // The request as it went to the wire; absent when it never got that far.
    std::optional<HttpRawRequestHeaders> request_headers;
    // The query, for a POST. A GET carries it in the URL.
    std::vector<uint8_t> request_body;
    // What the server sent; null when no response came.
    scoped_refptr<const HttpResponseHeaders> response_headers;
    std::vector<uint8_t> response_body;
    IPEndPoint remote_endpoint;
    // The negotiated protocol ("h2", "h3", "http/1.1").
    std::string protocol;
    base::Time time;
    // What was looked up.
    std::string hostname;
    uint16_t qtype = 0;
    int net_error = 0;
  };

  // An answer received from a DNS server over plain DNS, as it was received.
  struct NET_EXPORT DnsAnswer {
    DnsAnswer();
    DnsAnswer(DnsAnswer&&);
    DnsAnswer& operator=(DnsAnswer&&);
    ~DnsAnswer();

    std::string hostname;
    uint16_t qtype = 0;
    std::vector<uint8_t> message;
    base::Time time;
  };

  // An answer from the system's resolver, which gives no DNS message: only
  // the addresses, and the canonical name when it gives one.
  struct NET_EXPORT SystemAnswer {
    SystemAnswer();
    SystemAnswer(SystemAnswer&&);
    SystemAnswer& operator=(SystemAnswer&&);
    ~SystemAnswer();

    std::string hostname;
    std::vector<IPEndPoint> addresses;
    std::string canonical_name;
    int net_error = 0;
    base::Time time;
  };

  virtual ~DnsRecordingObserver() = default;

  // The secure DNS mode for this context's lookups, instead of the
  // network-wide one; nullopt for that. Asked as each lookup begins. A
  // context with a mode of its own counts its DNS-over-HTTPS servers as
  // available until they fail, rather than until a probe succeeds, so that
  // its first lookups use them too.
  virtual std::optional<SecureDnsMode> GetSecureDnsModeOverride() = 0;

  virtual void OnDohExchange(DohExchange exchange) = 0;
  // Not called for answers that came over DNS over HTTPS: OnDohExchange()
  // has those, with the exchange that carried them.
  virtual void OnDnsAnswer(DnsAnswer answer) = 0;
  virtual void OnSystemAnswer(SystemAnswer answer) = 0;
};

}  // namespace net

#endif  // NET_DNS_DNS_RECORDING_OBSERVER_H_
