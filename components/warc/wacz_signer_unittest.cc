// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "components/warc/wacz_signer.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "base/base64.h"
#include "base/json/json_reader.h"
#include "base/time/time.h"
#include "base/values.h"
#include "crypto/keypair.h"
#include "crypto/sign.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace warc {
namespace {

constexpr char kMaker[] = R"({"member": "m1"})";
constexpr char kHash[] =
    "sha256:3dd0e3a4a11e2b18e1e1ac3a6a4e0bd5e1b1c53fcd5f0dd7d2b4e3c4f1a2b3c4";

scoped_refptr<ArchiveSigner> NewSigner() {
  return ArchiveSigner::Create(
      crypto::keypair::PrivateKey::GenerateEcP384().ToPrivateKeyInfo(), kMaker);
}

// WACZ's anonymous signatures are ECDSA P-384, as ArchiveWeb.page makes them
// and wabac.js checks them; no other key will do.
TEST(ArchiveSignerTest, TakesAP384KeyAndAJsonObjectOnly) {
  EXPECT_TRUE(NewSigner());
  for (const crypto::keypair::PrivateKey& key :
       {crypto::keypair::PrivateKey::GenerateEcP256(),
        crypto::keypair::PrivateKey::GenerateEd25519()}) {
    EXPECT_FALSE(ArchiveSigner::Create(key.ToPrivateKeyInfo(), kMaker));
  }
  const std::vector<uint8_t> nonsense = {1, 2, 3};
  EXPECT_FALSE(ArchiveSigner::Create(nonsense, kMaker));
  const std::vector<uint8_t> key =
      crypto::keypair::PrivateKey::GenerateEcP384().ToPrivateKeyInfo();
  EXPECT_FALSE(ArchiveSigner::Create(key, "[]"));
  EXPECT_FALSE(ArchiveSigner::Create(key, "not JSON"));
  scoped_refptr<ArchiveSigner> signer = ArchiveSigner::Create(key, kMaker);
  ASSERT_TRUE(signer);
  EXPECT_EQ("m1", *signer->maker().FindString("member"));
}

// A signature is r and s, 48 bytes each -- WebCrypto's form, not DER -- and
// checks out for what was signed, by the key that signed it, alone.
TEST(ArchiveSignerTest, SignsAsWebCryptoChecks) {
  scoped_refptr<ArchiveSigner> signer = NewSigner();
  scoped_refptr<ArchiveSigner> other = NewSigner();
  const std::string signature = signer->Sign(kHash);
  std::optional<std::vector<uint8_t>> raw = base::Base64Decode(signature);
  ASSERT_TRUE(raw);
  EXPECT_EQ(96u, raw->size());

  EXPECT_TRUE(VerifyArchiveSignature(signer->public_key(), kHash, signature));
  EXPECT_FALSE(VerifyArchiveSignature(signer->public_key(),
                                      std::string(kHash) + "0", signature));
  EXPECT_FALSE(VerifyArchiveSignature(other->public_key(), kHash, signature));
  EXPECT_FALSE(VerifyArchiveSignature(signer->public_key(), kHash, ""));
  EXPECT_FALSE(VerifyArchiveSignature("", kHash, signature));

  // The public key is a SubjectPublicKeyInfo, as WebCrypto imports one.
  std::optional<std::vector<uint8_t>> key_info =
      base::Base64Decode(signer->public_key());
  ASSERT_TRUE(key_info);
  std::optional<crypto::keypair::PublicKey> key =
      crypto::keypair::PublicKey::FromSubjectPublicKeyInfo(*key_info);
  ASSERT_TRUE(key);
  EXPECT_TRUE(key->IsEcP384());
  // And a DER signature, as other signers make, is not what's checked.
  EXPECT_FALSE(crypto::sign::Verify(crypto::sign::ECDSA_SHA256, *key,
                                    base::as_byte_span(std::string(kHash)),
                                    *raw));
}

// The digest file, signed, has the fields ArchiveWeb.page writes, and no
// others: the WACZ signing spec allows no others in "signedData".
TEST(ArchiveSignerTest, ASignedDigestHasArchiveWebPagesFields) {
  scoped_refptr<ArchiveSigner> signer = NewSigner();
  const std::string digest =
      signer->SignedDigest("path", "datapackage.json", kHash, "Chromium test",
                           base::Time::UnixEpoch() + base::Seconds(1794994215));
  std::optional<base::DictValue> dict =
      base::JSONReader::ReadDict(digest, base::JSON_PARSE_RFC);
  ASSERT_TRUE(dict);
  EXPECT_EQ("datapackage.json", *dict->FindString("path"));
  EXPECT_EQ(kHash, *dict->FindString("hash"));
  const base::DictValue* signed_data = dict->FindDict("signedData");
  ASSERT_TRUE(signed_data);
  std::vector<std::string> keys;
  for (const auto [name, value] : *signed_data) {
    keys.push_back(name);
  }
  std::ranges::sort(keys);
  EXPECT_EQ((std::vector<std::string>{"created", "hash", "publicKey",
                                      "signature", "software"}),
            keys);
  EXPECT_EQ(kHash, *signed_data->FindString("hash"));
  EXPECT_EQ(signer->public_key(), *signed_data->FindString("publicKey"));
  EXPECT_EQ("2026-11-18T09:30:15Z", *signed_data->FindString("created"));
  EXPECT_EQ("Chromium test", *signed_data->FindString("software"));
  EXPECT_TRUE(VerifyArchiveSignature(signer->public_key(), kHash,
                                     *signed_data->FindString("signature")));
}

}  // namespace
}  // namespace warc
