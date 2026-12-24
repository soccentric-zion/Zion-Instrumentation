// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file test/support/signer.h
 * @brief An Ed25519 key standing in for HQ's.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <string>

#include <openssl/evp.h>

namespace instr_test
{

/// @brief HQ's signing key, made for this run.
struct Signer
{
    EVP_PKEY* key = nullptr;
    std::string public_key;

    Signer()
    {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
        EVP_PKEY_keygen_init(ctx);
        EVP_PKEY_keygen(ctx, &key);
        EVP_PKEY_CTX_free(ctx);
        size_t len = 32;
        public_key.resize(len);
        EVP_PKEY_get_raw_public_key(key, reinterpret_cast<unsigned char*>(&public_key[0]), &len);
    }
    ~Signer()
    {
        EVP_PKEY_free(key);
    }
    Signer(const Signer&) = delete;
    Signer& operator=(const Signer&) = delete;
    std::string sign(const std::string& m) const
    {
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        std::string sig(64, '\0');
        size_t len = sig.size();
        EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key);
        EVP_DigestSign(ctx, reinterpret_cast<unsigned char*>(&sig[0]), &len, reinterpret_cast<const unsigned char*>(m.data()), m.size());
        EVP_MD_CTX_free(ctx);
        return sig;
    }
};

} // namespace instr_test
