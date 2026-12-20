/*
  tls_trust_anchors_test.cpp - the built-in trust anchors against their certificates, for
  test_tls_client.py

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tls_trust_anchors_test.cpp
 * @brief Compares each firmware trust anchor with the DER certificate named on the command line.
 *
 * Usage: tls-trust-anchors-test CERTIFICATE.der..., in table order and complete.
 */
#include "tls_trust_anchors.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using Bytes = std::vector<unsigned char>;

bool equal(const unsigned char* left, std::size_t left_size, const unsigned char* right,
    std::size_t right_size) {
    return left_size == right_size && std::memcmp(left, right, left_size) == 0;
}

/** @brief Returns what differs, or nullptr. */
const char* difference(const br_x509_trust_anchor& anchor, const char* path) {
    auto* file = std::fopen(path, "rb");
    if (file == nullptr)
        return "file";
    Bytes der(8192U);
    der.resize(std::fread(der.data(), 1U, der.size(), file));
    std::fclose(file);
    Bytes name;
    static br_x509_decoder_context decoder;
    br_x509_decoder_init(
        &decoder,
        [](void* context, const void* data, std::size_t size) {
            const auto* bytes = static_cast<const unsigned char*>(data);
            auto& output = *static_cast<Bytes*>(context);
            output.insert(output.end(), bytes, bytes + size);
        },
        &name, nullptr, nullptr);
    br_x509_decoder_push(&decoder, der.data(), der.size());
    const auto* key = br_x509_decoder_get_pkey(&decoder);
    if (key == nullptr || !br_x509_decoder_isCA(&decoder))
        return "certificate";
    if (!equal(anchor.dn.data, anchor.dn.len, name.data(), name.size()))
        return "name";
    if (anchor.flags != BR_X509_TA_CA || anchor.pkey.key_type != key->key_type)
        return "type";
    if (key->key_type == BR_KEYTYPE_RSA) {
        const auto &have = anchor.pkey.key.rsa, &want = key->key.rsa;
        return equal(have.n, have.nlen, want.n, want.nlen) &&
                       equal(have.e, have.elen, want.e, want.elen)
                   ? nullptr
                   : "key";
    }
    const auto &have = anchor.pkey.key.ec, &want = key->key.ec;
    return have.curve == want.curve && equal(have.q, have.qlen, want.q, want.qlen) ? nullptr
                                                                                   : "key";
}

} // namespace

int main(const int argc, char** const argv) {
    std::size_t count{};
    const auto* anchors = newmota::platform::tls_trust_anchors(count);
    if (count != static_cast<std::size_t>(argc - 1)) {
        std::printf("%zu anchors, %d certificates\n", count, argc - 1);
        return 1;
    }
    for (std::size_t i = 0U; i < count; ++i) {
        if (const auto* what = difference(anchors[i], argv[i + 1U])) {
            std::printf("%s: %s differs\n", argv[i + 1U], what);
            return 1;
        }
    }
    return 0;
}
