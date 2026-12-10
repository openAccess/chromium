// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SERVICES_NETWORK_WARC_DNS_RECORDER_H_
#define SERVICES_NETWORK_WARC_DNS_RECORDER_H_

#include <optional>

#include "base/component_export.h"
#include "base/memory/weak_ptr.h"
#include "base/unguessable_token.h"
#include "net/dns/dns_recording_observer.h"

namespace network {

class NetworkService;
class WarcRecorder;

// Records into a capture the DNS lookups its pages needed. The
// DnsRecordingObserver of the network context of a tab archived on its own
// (NetworkContextParams::warc_capture_id); it writes through whichever
// recorder the capture has at the time, so lookups made while it isn't
// running, or is paused, are not recorded.
//
// - Each exchange with a DNS-over-HTTPS server is written as any exchange is,
//   request and response, and its answer again as a `dns:` response record
//   in Heritrix's form (text/dns), pointing at that response.
// - Each answer from a DNS server over plain DNS is a `metadata` record
//   "dns:<name>" holding the message as it came (application/dns-message).
// - Each answer from the system's resolver, which gives only addresses, is a
//   `metadata` record "dns:<name>" listing them (application/warc-fields).
//
// It also gives the context the capture's secure DNS mode: automatic when the
// capture looks names up over DNS over HTTPS, so that the archive does while
// nothing else does.
class COMPONENT_EXPORT(NETWORK_SERVICE) WarcDnsRecorder
    : public net::DnsRecordingObserver {
 public:
  WarcDnsRecorder(base::WeakPtr<NetworkService> service,
                  const base::UnguessableToken& capture_id);
  WarcDnsRecorder(const WarcDnsRecorder&) = delete;
  WarcDnsRecorder& operator=(const WarcDnsRecorder&) = delete;
  ~WarcDnsRecorder() override;

  // net::DnsRecordingObserver:
  std::optional<net::SecureDnsMode> GetSecureDnsModeOverride() override;
  void OnDohExchange(DohExchange exchange) override;
  void OnDnsAnswer(DnsAnswer answer) override;
  void OnSystemAnswer(SystemAnswer answer) override;

 private:
  // The capture's recorder, or null when it isn't running.
  WarcRecorder* Recorder();

  base::WeakPtr<NetworkService> service_;
  const base::UnguessableToken capture_id_;
};

}  // namespace network

#endif  // SERVICES_NETWORK_WARC_DNS_RECORDER_H_
