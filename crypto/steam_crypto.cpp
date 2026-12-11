#include "crypto/steam_crypto.h"

#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/buffer.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <chrono>
#include <cctype>

namespace {

constexpr char kGuardAlphabet[] = "23456789BCDFGHJKMNPQRTVWXY";

struct BioChain {
    BIO* bio = nullptr;
    ~BioChain() {
        if (bio) BIO_free_all(bio);
    }
};

std::vector<std::uint8_t> hmac_sha1(const std::vector<std::uint8_t>& key, const std::vector<std::uint8_t>& message) {
    std::vector<std::uint8_t> result(EVP_MAX_MD_SIZE);
    unsigned int length = 0;
    if (HMAC(EVP_sha1(), key.data(), static_cast<int>(key.size()), message.data(), message.size(), result.data(),
             &length) == nullptr) {
        return {};
    }
    result.resize(length);
    return result;
}

std::vector<std::uint8_t> big_endian_64(std::uint64_t value) {
    std::vector<std::uint8_t> bytes(8);
    for (int i = 7; i >= 0; --i) {
        bytes[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(value & 0xff);
        value >>= 8;
    }
    return bytes;
}

bool is_hex(std::string_view value) {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isxdigit(ch) != 0;
    });
}

}  // namespace

std::int64_t unix_seconds() {
    const auto now = std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::system_clock::now());
    return static_cast<std::int64_t>(now.time_since_epoch().count());
}

std::vector<std::uint8_t> decode_base64(std::string_view text) {
    if (text.empty()) return {};
    BioChain chain;
    BIO* filter = BIO_new(BIO_f_base64());
    if (!filter) return {};
    BIO_set_flags(filter, BIO_FLAGS_BASE64_NO_NL);
    BIO* source = BIO_new_mem_buf(text.data(), static_cast<int>(text.size()));
    if (!source) {
        BIO_free(filter);
        return {};
    }
    chain.bio = BIO_push(filter, source);
    std::vector<std::uint8_t> buffer(text.size());
    const int decoded = BIO_read(chain.bio, buffer.data(), static_cast<int>(buffer.size()));
    if (decoded <= 0) return {};
    buffer.resize(static_cast<std::size_t>(decoded));
    return buffer;
}

std::string encode_base64(const std::vector<std::uint8_t>& bytes) {
    if (bytes.empty()) return {};
    BioChain chain;
    BIO* filter = BIO_new(BIO_f_base64());
    if (!filter) return {};
    BIO_set_flags(filter, BIO_FLAGS_BASE64_NO_NL);
    BIO* sink = BIO_new(BIO_s_mem());
    if (!sink) {
        BIO_free(filter);
        return {};
    }
    chain.bio = BIO_push(filter, sink);
    BIO_write(chain.bio, bytes.data(), static_cast<int>(bytes.size()));
    (void)BIO_flush(chain.bio);
    BUF_MEM* memory = nullptr;
    BIO_get_mem_ptr(chain.bio, &memory);
    if (!memory || !memory->data) return {};
    return {memory->data, memory->length};
}

std::string url_encode(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size());
    for (const unsigned char ch : value) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            encoded.push_back(static_cast<char>(ch));
        } else {
            encoded.push_back('%');
            encoded.push_back(hex[ch >> 4]);
            encoded.push_back(hex[ch & 0x0f]);
        }
    }
    return encoded;
}

std::string random_hex(std::size_t byte_count) {
    if (byte_count == 0) return {};
    std::vector<std::uint8_t> bytes(byte_count);
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string output(byte_count * 2, '\0');
    for (std::size_t i = 0; i < byte_count; ++i) {
        output[i * 2] = hex[bytes[i] >> 4];
        output[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    return output;
}

std::string sha1_hex(std::string_view value) {
    std::uint8_t digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(value.data(), value.size(), digest, &length, EVP_sha1(), nullptr) != 1) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string output(length * 2, '\0');
    for (unsigned int i = 0; i < length; ++i) {
        output[i * 2] = hex[digest[i] >> 4];
        output[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    return output;
}

std::string confirmation_hash(std::string_view identity_secret_base64, std::string_view tag,
                              std::int64_t unix_time) {
    if (identity_secret_base64.empty() || unix_time < 0) return {};
    const auto secret = decode_base64(identity_secret_base64);
    if (secret.empty()) return {};
    auto message = big_endian_64(static_cast<std::uint64_t>(unix_time));
    message.insert(message.end(), tag.begin(), tag.end());
    const auto digest = hmac_sha1(secret, message);
    if (digest.empty()) return {};
    return encode_base64(digest);
}

std::string steam_device_id(std::string_view steam_id64) {
    const auto hex = sha1_hex(steam_id64);
    if (hex.size() < 32) return {};
    return "android:" + hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
           hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

std::string steam_guard_code(std::string_view shared_secret_base64, std::int64_t unix_time) {
    if (shared_secret_base64.empty() || unix_time < 0) return {};
    const auto secret = decode_base64(shared_secret_base64);
    if (secret.empty()) return {};
    const auto digest = hmac_sha1(secret, big_endian_64(static_cast<std::uint64_t>(unix_time) / 30));
    if (digest.size() < 20) return {};
    const std::uint8_t offset = digest.back() & 0x0f;
    std::uint32_t full = (static_cast<std::uint32_t>(digest[offset] & 0x7f) << 24) |
                         (static_cast<std::uint32_t>(digest[offset + 1] & 0xff) << 16) |
                         (static_cast<std::uint32_t>(digest[offset + 2] & 0xff) << 8) |
                         static_cast<std::uint32_t>(digest[offset + 3] & 0xff);
    std::string code;
    code.reserve(5);
    for (int i = 0; i < 5; ++i) {
        code.push_back(kGuardAlphabet[full % 26]);
        full /= 26;
    }
    return code;
}

std::string rsa_encrypt_password_base64(std::string_view modulus_hex, std::string_view exponent_hex,
                                        std::string_view password, std::string& error) {
    error.clear();
    if (password.empty() || password.size() > 245 || !is_hex(modulus_hex) || !is_hex(exponent_hex)) {
        error = "пароль или ключ Steam не подходят для шифрования";
        return {};
    }
    BIGNUM* modulus = nullptr;
    BIGNUM* exponent = nullptr;
    if (BN_hex2bn(&modulus, std::string(modulus_hex).c_str()) <= 0 ||
        BN_hex2bn(&exponent, std::string(exponent_hex).c_str()) <= 0) {
        BN_free(modulus);
        BN_free(exponent);
        error = "Steam прислал нечитаемый ключ";
        return {};
    }
    RSA* rsa = RSA_new();
    if (!rsa || RSA_set0_key(rsa, modulus, exponent, nullptr) != 1) {
        BN_free(modulus);
        BN_free(exponent);
        RSA_free(rsa);
        error = "не удалось собрать ключ шифрования";
        return {};
    }
    std::vector<std::uint8_t> encrypted(static_cast<std::size_t>(RSA_size(rsa)));
    const int written = RSA_public_encrypt(static_cast<int>(password.size()),
                                           reinterpret_cast<const unsigned char*>(password.data()), encrypted.data(),
                                           rsa, RSA_PKCS1_PADDING);
    RSA_free(rsa);
    if (written <= 0) {
        error = "пароль не зашифровался";
        return {};
    }
    encrypted.resize(static_cast<std::size_t>(written));
    return encode_base64(encrypted);
}
