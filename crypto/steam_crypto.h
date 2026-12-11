#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

[[nodiscard]] std::int64_t unix_seconds();
[[nodiscard]] std::string encode_base64(const std::vector<std::uint8_t>& bytes);
[[nodiscard]] std::vector<std::uint8_t> decode_base64(std::string_view text);
[[nodiscard]] std::string url_encode(std::string_view value);
[[nodiscard]] std::string random_hex(std::size_t byte_count);
[[nodiscard]] std::string sha1_hex(std::string_view value);
[[nodiscard]] std::string steam_guard_code(std::string_view shared_secret_base64, std::int64_t unix_seconds);
[[nodiscard]] std::string rsa_encrypt_password_base64(std::string_view modulus_hex, std::string_view exponent_hex,
                                                      std::string_view password, std::string& error);
/// Mobile confirmation HMAC (identity_secret + tag + unix time).
[[nodiscard]] std::string confirmation_hash(std::string_view identity_secret_base64, std::string_view tag,
                                            std::int64_t unix_seconds);
/// Стабильный device id для /mobileconf (android:… из SHA1 steamid).
[[nodiscard]] std::string steam_device_id(std::string_view steam_id64);
