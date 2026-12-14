// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef COMPONENTS_WARC_WACZ_SIGNER_H_
#define COMPONENTS_WARC_WACZ_SIGNER_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "base/containers/span.h"
#include "base/memory/ref_counted.h"
#include "base/time/time.h"
#include "base/values.h"

namespace crypto::keypair {
class PrivateKey;
}  // namespace crypto::keypair

namespace warc {

// How long a piece of an archive is, for the SHA-256 of each that an archive's
// signed records give (see PackageCapture()): what someone holding only part
// of an archive checks each piece they're sent against.
inline constexpr uint64_t kPieceSize = 256 * 1024;

// What an archive is signed with: an ECDSA P-384 key, as WACZ's signatures
// are made. ArchiveWeb.page makes them so, and ReplayWeb.page checks them so
// (wabac.js): the signature of the text of a SHA-256 label ("sha256:<hex>"),
// ECDSA with SHA-256, its r and s each 48 bytes, base64; the public key a
// SubjectPublicKeyInfo, base64.
//
// `maker` is what the embedder says of whoever holds the key, as a JSON
// object. It goes into each archive's records as it is, under the key's
// signature; the engine reads nothing of it.
//
// Immutable once made, so one can be handed to the threads archives are
// packaged on.
class ArchiveSigner : public base::RefCountedThreadSafe<ArchiveSigner> {
 public:
  // From a PKCS #8 PrivateKeyInfo, which has to be of an ECDSA P-384 key, and
  // `maker`, which has to be a JSON object. Null otherwise.
  static scoped_refptr<ArchiveSigner> Create(
      base::span<const uint8_t> private_key_info,
      std::string_view maker);

  ArchiveSigner(const ArchiveSigner&) = delete;
  ArchiveSigner& operator=(const ArchiveSigner&) = delete;

  // The public key: a SubjectPublicKeyInfo, base64.
  const std::string& public_key() const { return public_key_; }
  const base::DictValue& maker() const { return maker_; }

  // `data` signed, as above: base64 of r and s.
  std::string Sign(std::string_view data) const;

  // The file a WACZ gives a file's digest in -- "datapackage-digest.json" for
  // its manifest -- with the digest, `hash` ("sha256:<hex>"), signed:
  //
  //   {"path": ..., "hash": ...,
  //    "signedData": {"hash", "signature", "publicKey", "created",
  //                   "software"}}
  //
  // the fields ArchiveWeb.page writes for a key of its own. `name_field` is
  // the field that names the file: "path", as WACZ names it for the
  // manifest, or another for a digest the manifest lists. A Data Package
  // reader takes a listed JSON file with a "path" of its own for a resource
  // descriptor, and `wacz validate` then fails the archive.
  std::string SignedDigest(std::string_view name_field,
                           std::string_view path,
                           std::string_view hash,
                           std::string_view software,
                           base::Time now) const;

 private:
  friend class base::RefCountedThreadSafe<ArchiveSigner>;
  ArchiveSigner(std::unique_ptr<const crypto::keypair::PrivateKey> key,
                base::DictValue maker);
  ~ArchiveSigner();

  const std::unique_ptr<const crypto::keypair::PrivateKey> key_;
  const std::string public_key_;
  const base::DictValue maker_;
};

// Whether `signature` (base64 of r and s) is the signature of `data` by
// `public_key` (base64 of a SubjectPublicKeyInfo of an ECDSA P-384 key), as
// ArchiveSigner::Sign() makes one and wabac.js checks one.
bool VerifyArchiveSignature(std::string_view public_key,
                            std::string_view data,
                            std::string_view signature);

}  // namespace warc

#endif  // COMPONENTS_WARC_WACZ_SIGNER_H_
