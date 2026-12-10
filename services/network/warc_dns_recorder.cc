// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "services/network/warc_dns_recorder.h"

#include <memory>
#include <string>
#include <utility>

#include "base/containers/span.h"
#include "components/warc/dns_text.h"
#include "components/warc/warc_record.h"
#include "net/base/net_errors.h"
#include "net/http/http_response_headers.h"
#include "services/network/network_service.h"
#include "services/network/warc_recorder.h"

namespace network {

namespace {

// No page made these: they are the browser's own, made for the pages. Their
// records belong to the warcinfo that says so.
constexpr char kNoPage[] = "";

warc::RecordHeader DnsMetadataHeader(const std::string& hostname,
                                     base::Time time,
                                     const char* content_type) {
  warc::RecordHeader header;
  header.type = warc::RecordType::kMetadata;
  header.target_uri = warc::DnsTargetUri(hostname);
  header.date = time;
  header.content_type = content_type;
  return header;
}

}  // namespace

WarcDnsRecorder::WarcDnsRecorder(base::WeakPtr<NetworkService> service,
                                 const base::UnguessableToken& capture_id)
    : service_(std::move(service)), capture_id_(capture_id) {}

WarcDnsRecorder::~WarcDnsRecorder() = default;

WarcRecorder* WarcDnsRecorder::Recorder() {
  return service_ ? service_->GetWarcRecorder(capture_id_) : nullptr;
}

std::optional<net::SecureDnsMode> WarcDnsRecorder::GetSecureDnsModeOverride() {
  if (service_ && service_->WarcCaptureUsesDnsOverHttps(capture_id_)) {
    return net::SecureDnsMode::kAutomatic;
  }
  return std::nullopt;
}

void WarcDnsRecorder::OnDohExchange(DohExchange exchange) {
  WarcRecorder* recorder = Recorder();
  if (!recorder) {
    return;
  }
  std::unique_ptr<WarcExchangeRecorder> exchange_recorder =
      recorder->CreateExchangeRecorder(kNoPage);
  if (!exchange_recorder) {
    return;  // Paused.
  }

  exchange_recorder->SetTargetUrl(exchange.url);
  if (exchange.request_headers) {
    exchange_recorder->SetRequestHeaders(*exchange.request_headers,
                                         exchange.method);
    if (!exchange.request_body.empty()) {
      exchange_recorder->SetRequestBody(
          std::string(base::as_string_view(exchange.request_body)));
    }
  }
  if (exchange.response_headers) {
    exchange_recorder->SetResponseHeaders(exchange.response_headers);
    if (exchange.remote_endpoint.address().IsValid()) {
      exchange_recorder->SetRemoteEndpoint(exchange.remote_endpoint);
    }
    if (!exchange.protocol.empty()) {
      exchange_recorder->SetProtocol(exchange.protocol);
    }
    // DNS over HTTPS asks for no encoding ("Accept-Encoding: identity"), so
    // the body is as the server sent it, unless the server encoded it anyway
    // and the network stack undid that.
    exchange_recorder->SetBodyIsWireFormat(
        !exchange.response_headers->HasHeader("Content-Encoding"));
    exchange_recorder->AddBodyBytes(exchange.response_body);

    // The answer again, in Heritrix's form, for the tools that read it.
    if (exchange.response_headers->response_code() == 200) {
      std::optional<std::string> text =
          warc::DnsMessageToTextDns(exchange.response_body, exchange.time);
      if (text) {
        warc::RecordHeader header;
        header.type = warc::RecordType::kResponse;
        header.target_uri = warc::DnsTargetUri(exchange.hostname);
        header.date = exchange.time;
        header.content_type = warc::kTextDnsContentType;
        // The whole block is the payload: there are no headers before it.
        exchange_recorder->AddConcurrentRecord(std::move(header),
                                               std::move(*text),
                                               /*payload_offset=*/0);
      }
    }
  }
  exchange_recorder->Finish();
}

void WarcDnsRecorder::OnDnsAnswer(DnsAnswer answer) {
  WarcRecorder* recorder = Recorder();
  if (!recorder) {
    return;
  }
  recorder->WriteRecord(DnsMetadataHeader(answer.hostname, answer.time,
                                          warc::kDnsMessageContentType),
                        answer.message, answer.message.size(), kNoPage);
}

void WarcDnsRecorder::OnSystemAnswer(SystemAnswer answer) {
  WarcRecorder* recorder = Recorder();
  if (!recorder) {
    return;
  }
  warc::SystemLookup lookup;
  for (const net::IPEndPoint& endpoint : answer.addresses) {
    lookup.addresses.push_back(endpoint.ToStringWithoutPort());
  }
  lookup.canonical_name = answer.canonical_name;
  if (answer.net_error != net::OK) {
    lookup.error = net::ErrorToString(answer.net_error);
  }
  const std::string fields = warc::SystemLookupFields(lookup);
  recorder->WriteRecord(DnsMetadataHeader(answer.hostname, answer.time,
                                          "application/warc-fields"),
                        base::as_byte_span(fields), fields.size(), kNoPage);
}

}  // namespace network
