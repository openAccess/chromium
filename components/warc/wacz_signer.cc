// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_signer.h"

#include <optional>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/strcat.h"
#include "base/strings/stringprintf.h"
#include "crypto/ecdsa_utils.h"
#include "crypto/keypair.h"
#include "crypto/sign.h"

namespace warc {

namespace {

std::string JsonString(std::string_view text) {
  return base::WriteJson(base::Value(text)).value_or("\"\"");
}

std::string Rfc3339(base::Time time) {
  base::Time::Exploded exploded;
  time.UTCExplode(&exploded);
  return base::StringPrintf("%04d-%02d-%02dT%02d:%02d:%02dZ", exploded.year,
                            exploded.month, exploded.day_of_month,
                            exploded.hour, exploded.minute, exploded.second);
}

}  // namespace

// static
scoped_refptr<ArchiveSigner> ArchiveSigner::Create(
    base::span<const uint8_t> private_key_info,
    std::string_view maker) {
  std::optional<crypto::keypair::PrivateKey> key =
      crypto::keypair::PrivateKey::FromPrivateKeyInfo(private_key_info);
  if (!key || !key->IsEcP384()) {
    return nullptr;
  }
  std::optional<base::DictValue> said =
      base::JSONReader::ReadDict(maker, base::JSON_PARSE_RFC);
  if (!said) {
    return nullptr;
  }
  return base::WrapRefCounted(new ArchiveSigner(
      std::make_unique<const crypto::keypair::PrivateKey>(std::move(*key)),
      std::move(*said)));
}

ArchiveSigner::ArchiveSigner(
    std::unique_ptr<const crypto::keypair::PrivateKey> key,
    base::DictValue maker)
    : key_(std::move(key)),
      public_key_(base::Base64Encode(key_->ToSubjectPublicKeyInfo())),
      maker_(std::move(maker)) {}

ArchiveSigner::~ArchiveSigner() = default;

std::string ArchiveSigner::Sign(std::string_view data) const {
  const std::vector<uint8_t> der = crypto::sign::Sign(
      crypto::sign::ECDSA_SHA256, *key_, base::as_byte_span(data));
  // WebCrypto's form, which wabac.js passes its verify() as it is.
  std::optional<std::vector<uint8_t>> raw =
      crypto::ConvertEcdsaDerSignatureToRaw(
          crypto::keypair::PublicKey::FromPrivateKey(*key_), der);
  CHECK(raw);
  return base::Base64Encode(*raw);
}

std::string ArchiveSigner::SignedDigest(std::string_view name_field,
                                        std::string_view path,
                                        std::string_view hash,
                                        std::string_view software,
                                        base::Time now) const {
  return base::StrCat(
      {"{\n  ", JsonString(name_field), ": ", JsonString(path),
       ",\n  \"hash\": ", JsonString(hash),
       ",\n  \"signedData\": {\n    \"hash\": ", JsonString(hash),
       ",\n    \"signature\": ", JsonString(Sign(hash)),
       ",\n    \"publicKey\": ", JsonString(public_key_),
       ",\n    \"created\": ", JsonString(Rfc3339(now)),
       ",\n    \"software\": ", JsonString(software), "\n  }\n}"});
}

bool VerifyArchiveSignature(std::string_view public_key,
                            std::string_view data,
                            std::string_view signature) {
  std::optional<std::vector<uint8_t>> key_info = base::Base64Decode(public_key);
  std::optional<crypto::keypair::PublicKey> key =
      key_info
          ? crypto::keypair::PublicKey::FromSubjectPublicKeyInfo(*key_info)
          : std::nullopt;
  std::optional<std::vector<uint8_t>> raw = base::Base64Decode(signature);
  if (!key || !key->IsEcP384() || !raw) {
    return false;
  }
  std::optional<std::vector<uint8_t>> der =
      crypto::ConvertEcdsaRawSignatureToDer(*key, *raw);
  return der && crypto::sign::Verify(crypto::sign::ECDSA_SHA256, *key,
                                     base::as_byte_span(data), *der);
}

}  // namespace warc
