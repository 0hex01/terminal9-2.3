#pragma once

#include <gnutls/crypto.h>
#include <array>
#include <cstring>
#include <string>

namespace history_crypto {
using Key = std::array<unsigned char, 32>;
inline constexpr char magic[] = "T9H1";
inline constexpr size_t prefix = sizeof(magic) - 1, nonce = 12, tag = 16;

// Versioned, authenticated envelope. Never return plaintext on a failed check.
inline bool transform(const Key &key, const std::string &input, std::string &output, bool encrypt)
{
    output.clear();
    if (!encrypt && (input.size() < prefix + nonce + tag || input.compare(0, prefix, magic)))
        return false;
    std::string result;
    if (encrypt) {
        result.assign(magic, prefix);
        result.resize(prefix + nonce + input.size() + tag);
        if (gnutls_rnd(GNUTLS_RND_NONCE, result.data() + prefix, nonce) < 0)
            return false;
    } else {
        result.resize(input.size() - prefix - nonce - tag);
    }
    gnutls_datum_t k{const_cast<unsigned char *>(key.data()), static_cast<unsigned>(key.size())};
    gnutls_aead_cipher_hd_t handle;
    if (gnutls_aead_cipher_init(&handle, GNUTLS_CIPHER_AES_256_GCM, &k) < 0)
        return false;
    size_t len = encrypt ? input.size() + tag : result.size();
    int rc = encrypt
        ? gnutls_aead_cipher_encrypt(handle, result.data() + prefix, nonce, magic, prefix,
              tag, input.data(), input.size(), result.data() + prefix + nonce, &len)
        : gnutls_aead_cipher_decrypt(handle, input.data() + prefix, nonce, magic, prefix,
              tag, input.data() + prefix + nonce, input.size() - prefix - nonce, result.data(), &len);
    gnutls_aead_cipher_deinit(handle);
    if (rc < 0) {
        gnutls_memset(result.data(), 0, result.size());
        return false;
    }
    output.swap(result);
    return true;
}
}
