// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/dns/dns_recording_observer.h"

#include "net/http/http_response_headers.h"

namespace net {

DnsRecordingObserver::DohExchange::DohExchange() = default;
DnsRecordingObserver::DohExchange::DohExchange(DohExchange&&) = default;
DnsRecordingObserver::DohExchange& DnsRecordingObserver::DohExchange::operator=(
    DohExchange&&) = default;
DnsRecordingObserver::DohExchange::~DohExchange() = default;

DnsRecordingObserver::DnsAnswer::DnsAnswer() = default;
DnsRecordingObserver::DnsAnswer::DnsAnswer(DnsAnswer&&) = default;
DnsRecordingObserver::DnsAnswer& DnsRecordingObserver::DnsAnswer::operator=(
    DnsAnswer&&) = default;
DnsRecordingObserver::DnsAnswer::~DnsAnswer() = default;

DnsRecordingObserver::SystemAnswer::SystemAnswer() = default;
DnsRecordingObserver::SystemAnswer::SystemAnswer(SystemAnswer&&) = default;
DnsRecordingObserver::SystemAnswer&
DnsRecordingObserver::SystemAnswer::operator=(SystemAnswer&&) = default;
DnsRecordingObserver::SystemAnswer::~SystemAnswer() = default;

}  // namespace net
